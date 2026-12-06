-- pgbench script: insert an order through a trigger that counts it with
-- memkv.transactional on, and roll back a quarter of the transactions. The
-- counters must equal the committed rows exactly. Run through test/stress/run.sh.
\set c random(1, 8)
\set r random(1, 4)
BEGIN;
INSERT INTO memkv_stress_orders (customer) VALUES (:c);
\if :r = 1
ROLLBACK;
\else
COMMIT;
\endif
