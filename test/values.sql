-- Values of text, bytea and jsonb, and reading each as the others. Every check
-- is an ASSERT:
--   psql -X -v ON_ERROR_STOP=1 -f test/values.sql
CREATE EXTENSION IF NOT EXISTS memkv;
SELECT memkv.flush() \gset

DO $$
DECLARE
    big jsonb := (SELECT jsonb_agg(jsonb_build_object('i', g, 'name', 'n' || g, 'tags', ARRAY['a', 'b']))
                  FROM generate_series(1, 2000) g);
    raw bytea := '\x00ff10e2'::bytea;
BEGIN
    -- each comes back as it went in
    ASSERT memkv.set('t', 'plain text') AND memkv.get('t') = 'plain text';
    ASSERT memkv.set('b', raw) AND memkv.get_bytea('b') = raw, 'bytea with a zero byte';
    ASSERT memkv.set('j', '{"a": [1, 2.5, "x"], "b": null}'::jsonb)
       AND memkv.get_jsonb('j') = '{"a": [1, 2.5, "x"], "b": null}'::jsonb, 'jsonb';
    ASSERT memkv.set('big', big) AND memkv.get_jsonb('big') = big, 'a 100 kB jsonb document';
    ASSERT memkv.get_jsonb('big') -> 1999 ->> 'name' = 'n2000', 'and its operators work on what comes back';
    ASSERT memkv.set('e', ''::bytea) AND memkv.get_bytea('e') = ''::bytea, 'empty bytea';

    -- an untyped literal is text, as for any function with a text overload
    ASSERT memkv.set('u', '{"looks": "like json"}') AND memkv.get('u') = '{"looks": "like json"}';
    ASSERT memkv.get_jsonb('u') = '{"looks": "like json"}'::jsonb, 'text read as jsonb is parsed';

    -- jsonb read as text is printed; text and bytea read as bytes are their bytes
    ASSERT memkv.get('j') = '{"a": [1, 2.5, "x"], "b": null}', 'jsonb as text';
    ASSERT memkv.get_bytea('t') = convert_to('plain text', current_setting('server_encoding')), 'text as bytea';
    ASSERT memkv.get_bytea('j') = convert_to('{"a": [1, 2.5, "x"], "b": null}', current_setting('server_encoding')),
           'jsonb as bytea: its text';

    -- bytea read as text must be valid in the database encoding
    PERFORM memkv.set('valid', convert_to('héllo', current_setting('server_encoding')));
    ASSERT memkv.get('valid') = 'héllo', 'bytea that is valid text reads as text';
    BEGIN
        PERFORM memkv.get('b');
        ASSERT false, 'bytea that is not valid text must not read as text';
    EXCEPTION WHEN character_not_in_repertoire THEN NULL;
    END;
    ASSERT memkv.mget(ARRAY['t', 'b', 'j']) = ARRAY['plain text', NULL, '{"a": [1, 2.5, "x"], "b": null}'],
           'mget gives NULL for bytea that is not text, and prints jsonb';
    BEGIN
        PERFORM memkv.get_jsonb('t');
        ASSERT false, 'text that is not JSON must not read as jsonb';
    EXCEPTION WHEN invalid_text_representation THEN NULL;
    END;

    -- the format follows the latest write, in place or not
    PERFORM memkv.set('k', 'text first');
    PERFORM memkv.set('k', '\x0102'::bytea);
    ASSERT memkv.get_bytea('k') = '\x0102'::bytea;
    PERFORM memkv.set('k', '[1]'::jsonb);
    ASSERT memkv.get('k') = '[1]' AND memkv.get_jsonb('k') = '[1]'::jsonb;
    PERFORM memkv.set('k', 'text again');
    ASSERT memkv.get('k') = 'text again';

    -- counters are text: incr works on digits stored as text or bytea, not on jsonb
    PERFORM memkv.set('c', convert_to('41', 'UTF8'));
    ASSERT memkv.incr('c') = 42 AND memkv.get('c') = '42', 'incr on bytea digits';
    PERFORM memkv.set('cj', '41'::jsonb);
    BEGIN
        PERFORM memkv.incr('cj');
        ASSERT false, 'incr on jsonb';
    EXCEPTION WHEN wrong_object_type THEN NULL;
    END;

    -- the other kinds are still the other kinds
    PERFORM memkv.hset('h', 'f', 'v');
    BEGIN
        PERFORM memkv.get_jsonb('h');
        ASSERT false, 'get_jsonb on a hash';
    EXCEPTION WHEN wrong_object_type THEN NULL;
    END;
    BEGIN
        PERFORM memkv.get_bytea('h');
        ASSERT false, 'get_bytea on a hash';
    EXCEPTION WHEN wrong_object_type THEN NULL;
    END;
    ASSERT memkv.get_bytea('missing') IS NULL AND memkv.get_jsonb('missing') IS NULL;

    -- mset takes each type, with a TTL
    PERFORM memkv.mset(ARRAY['m1', 'm2'], ARRAY['\x01'::bytea, '\x02'::bytea], interval '1 hour');
    PERFORM memkv.mset(ARRAY['m3', 'm4'], ARRAY['{"x": 1}'::jsonb, '[]'::jsonb]);
    ASSERT memkv.get_bytea('m2') = '\x02'::bytea AND memkv.ttl('m1') <= interval '1 hour';
    ASSERT memkv.get_jsonb('m3') ->> 'x' = '1' AND memkv.get('m4') = '[]';

    -- TTL, NX and XX work the same for every type
    ASSERT NOT memkv.set('j', '{}'::jsonb, nx => true), 'nx';
    ASSERT memkv.set('j', '{}'::jsonb, interval '1 hour', xx => true) AND memkv.ttl('j') <= interval '1 hour', 'xx';
    ASSERT NOT memkv.set('nope', '\x00'::bytea, xx => true) AND NOT memkv.exists('nope');

    ASSERT (SELECT count(*) FROM memkv.verify()) = 0, 'the store is sound';
END $$;

SELECT memkv.flush() \gset
