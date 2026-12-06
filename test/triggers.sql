-- Counters and rate limits where they are most useful: in triggers and in
-- row-level security policies. Run it as a superuser. Every check is an ASSERT:
--   psql -X -v ON_ERROR_STOP=1 -f test/triggers.sql
CREATE EXTENSION IF NOT EXISTS memkv;
SELECT memkv.flush() \gset
DROP TABLE IF EXISTS memkv_t_orders, memkv_t_docs;
DROP FUNCTION IF EXISTS memkv_t_count(), memkv_t_count_stmt(), memkv_t_limit(), memkv_t_may_read();
DO $$
BEGIN
    IF EXISTS (SELECT 1 FROM pg_roles WHERE rolname = 'memkv_t_app') THEN
        DROP OWNED BY memkv_t_app;
        DROP ROLE memkv_t_app;
    END IF;
END $$;

CREATE TABLE memkv_t_orders (id serial PRIMARY KEY, customer int, amount int);

-- 1. A counting trigger, commit-coupled: the trigger function sets
-- memkv.transactional for itself, so its increments happen when the order
-- commits, and not at all when it rolls back. Callers need not know.
CREATE FUNCTION memkv_t_count() RETURNS trigger LANGUAGE plpgsql
SET memkv.transactional = on AS $$
BEGIN
    IF TG_OP = 'INSERT' THEN
        PERFORM memkv.incr('orders:' || NEW.customer);
        PERFORM memkv.incr('revenue:' || NEW.customer, NEW.amount);
    ELSE
        PERFORM memkv.incr('orders:' || OLD.customer, -1);
        PERFORM memkv.incr('revenue:' || OLD.customer, -OLD.amount);
    END IF;
    RETURN NULL;
END $$;
CREATE TRIGGER count_orders AFTER INSERT OR DELETE ON memkv_t_orders
FOR EACH ROW EXECUTE FUNCTION memkv_t_count();

INSERT INTO memkv_t_orders (customer, amount) VALUES (1, 10), (1, 20), (2, 5);
BEGIN;
INSERT INTO memkv_t_orders (customer, amount) VALUES (1, 1000);
DO $$ BEGIN ASSERT memkv.get('orders:1') = '3', 'the transaction sees its own count'; END $$;
ROLLBACK;
DO $$
BEGIN
    ASSERT memkv.get('orders:1') = '2' AND memkv.get('revenue:1') = '30', 'a rolled back order is not counted';
    ASSERT memkv.get('orders:2') = '1';
END $$;
-- an error in a later statement of the transaction undoes the count too
DO $$
BEGIN
    BEGIN
        INSERT INTO memkv_t_orders (customer, amount) VALUES (2, 7);
        PERFORM 1 / 0;
    EXCEPTION WHEN division_by_zero THEN NULL;
    END;
    ASSERT memkv.get('orders:2') = '1', 'the failed block''s order is not counted';
END $$;
DELETE FROM memkv_t_orders WHERE customer = 2;
DO $$ BEGIN ASSERT memkv.get('orders:2') = '0' AND memkv.get('revenue:2') = '0'; END $$;

-- 2. A statement-level trigger with a transition table: one increment for the
-- whole statement, however many rows.
CREATE FUNCTION memkv_t_count_stmt() RETURNS trigger LANGUAGE plpgsql
SET memkv.transactional = on AS $$
BEGIN
    PERFORM memkv.incr('orders:total', (SELECT count(*) FROM new_rows));
    RETURN NULL;
END $$;
CREATE TRIGGER count_orders_stmt AFTER INSERT ON memkv_t_orders
REFERENCING NEW TABLE AS new_rows FOR EACH STATEMENT EXECUTE FUNCTION memkv_t_count_stmt();
INSERT INTO memkv_t_orders (customer, amount) SELECT 3, g FROM generate_series(1, 250) g;
DO $$
BEGIN
    ASSERT memkv.get('orders:total') = '250' AND memkv.get('orders:3') = '250', 'per statement and per row';
END $$;

-- 3. A rate limit in a BEFORE trigger: rate_limit_check raises, and its error
-- carries how long to wait. Rate limits are never deferred, so a rolled back
-- attempt still counts, as an attempt should.
CREATE FUNCTION memkv_t_limit() RETURNS trigger LANGUAGE plpgsql AS $$
BEGIN
    PERFORM memkv.rate_limit_check('orders-per-customer:' || NEW.customer, 3, interval '1 hour',
                                   sqlstate => 'PT429');
    RETURN NEW;
END $$;
CREATE TRIGGER limit_orders BEFORE INSERT ON memkv_t_orders
FOR EACH ROW EXECUTE FUNCTION memkv_t_limit();
DO $$
DECLARE
    detail text;
BEGIN
    INSERT INTO memkv_t_orders (customer, amount) VALUES (4, 1);
    BEGIN
        INSERT INTO memkv_t_orders (customer, amount) VALUES (4, 2);
        RAISE EXCEPTION 'undo';
    EXCEPTION WHEN raise_exception THEN NULL;
    END;
    INSERT INTO memkv_t_orders (customer, amount) VALUES (4, 3);
    BEGIN
        INSERT INTO memkv_t_orders (customer, amount) VALUES (4, 4);
        ASSERT false, 'the fourth order in an hour must be refused';
    EXCEPTION WHEN SQLSTATE 'PT429' THEN
        GET STACKED DIAGNOSTICS detail = PG_EXCEPTION_DETAIL;
        ASSERT detail ~ '^Try again in \d+ ms\.$', format('detail: %s', detail);
    END;
    ASSERT (SELECT count(*) FROM memkv_t_orders WHERE customer = 4) = 2, 'two orders went in';
END $$;
-- the default SQLSTATE, and NULLs refused rather than let through
DO $$
BEGIN
    BEGIN
        PERFORM memkv.rate_limit_check('x', 1, interval '1 hour');
        PERFORM memkv.rate_limit_check('x', 1, interval '1 hour');
        ASSERT false;
    EXCEPTION WHEN raise_exception THEN NULL;
    END;
    BEGIN
        PERFORM memkv.rate_limit_check(NULL, 1, interval '1 hour');
        ASSERT false, 'a NULL key must not pass';
    EXCEPTION WHEN null_value_not_allowed THEN NULL;
    END;
    BEGIN
        PERFORM memkv.rate_limit_check('x', 1, interval '1 hour', sqlstate => 'nope');
        ASSERT false;
    EXCEPTION WHEN invalid_parameter_value THEN NULL;
    END;
END $$;
DROP TRIGGER limit_orders ON memkv_t_orders;

-- 4. Row-level security. A policy is evaluated per row, so a rate limit in it
-- would count every row; in a scalar subquery it becomes an InitPlan, run once
-- per query. The role needs nothing of memkv: the check is in a SECURITY
-- DEFINER function owned by the table's owner.
CREATE TABLE memkv_t_docs (id int, body text);
INSERT INTO memkv_t_docs SELECT g, 'doc ' || g FROM generate_series(1, 5) g;
CREATE FUNCTION memkv_t_may_read() RETURNS boolean LANGUAGE sql SECURITY DEFINER
SET search_path = pg_catalog AS $$
    SELECT memkv.rate_limit('reads:' || session_user, 3, interval '1 hour')
$$;
ALTER TABLE memkv_t_docs ENABLE ROW LEVEL SECURITY;
CREATE POLICY rate_limited ON memkv_t_docs FOR SELECT USING ((SELECT memkv_t_may_read()));
CREATE ROLE memkv_t_app;
GRANT SELECT ON memkv_t_docs TO memkv_t_app;
-- no USAGE on schema memkv for memkv_t_app

SET SESSION AUTHORIZATION memkv_t_app;
DO $$
DECLARE
    n int;
    i int;
BEGIN
    FOR i IN 1..3 LOOP
        SELECT count(*) INTO n FROM memkv_t_docs;
        ASSERT n = 5, format('query %s sees all five rows, not %s', i, n);
    END LOOP;
    SELECT count(*) INTO n FROM memkv_t_docs;
    ASSERT n = 0, 'the fourth query in an hour sees nothing';
    BEGIN
        PERFORM memkv.get('x');
        ASSERT false, 'the role itself can''t use memkv';
    EXCEPTION WHEN insufficient_privilege THEN NULL;
    END;
END $$;
RESET SESSION AUTHORIZATION;
DO $$
BEGIN
    -- three queries used three calls: one each, not one per row
    ASSERT (SELECT remaining FROM memkv.rate_limit_info('reads:memkv_t_app', 3, interval '1 hour', cost => 1)) = 0;
END $$;

-- and a policy that refuses with an error instead of hiding the rows
CREATE OR REPLACE FUNCTION memkv_t_may_read() RETURNS boolean LANGUAGE plpgsql SECURITY DEFINER
SET search_path = pg_catalog AS $$
BEGIN
    PERFORM memkv.rate_limit_check('reads2:' || session_user, 2, interval '1 hour', sqlstate => 'PT429');
    RETURN true;
END $$;
SET SESSION AUTHORIZATION memkv_t_app;
DO $$
DECLARE
    n int;
BEGIN
    SELECT count(*) INTO n FROM memkv_t_docs;
    SELECT count(*) INTO n FROM memkv_t_docs;
    ASSERT n = 5;
    BEGIN
        SELECT count(*) INTO n FROM memkv_t_docs;
        ASSERT false, 'the third query must fail';
    EXCEPTION WHEN SQLSTATE 'PT429' THEN NULL;
    END;
END $$;
RESET SESSION AUTHORIZATION;

DROP TABLE memkv_t_orders, memkv_t_docs;
DROP FUNCTION memkv_t_count(), memkv_t_count_stmt(), memkv_t_limit(), memkv_t_may_read();
DROP OWNED BY memkv_t_app;
DROP ROLE memkv_t_app;
SELECT memkv.flush() \gset
