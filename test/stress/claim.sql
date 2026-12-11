-- pgbench script: every client tries to claim tokens with getdel, and counts
-- the ones it got. A token must go to exactly one client, however many ask
-- for it at once.
\set k random(1, 2000)
SELECT CASE WHEN memkv.getdel('tok' || :k::text) IS NOT NULL THEN memkv.incr('claimed') END;
