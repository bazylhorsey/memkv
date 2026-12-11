#!/usr/bin/env python3
"""The same commands to a real Valkey and to memkv: do they answer the same?

A seed makes a random run of commands over a few keys of every kind. Each
command is sent to Valkey as it is, and to memkv as the call it corresponds to;
both replies are brought to one form (see norm_valkey and the SQL each command
carries) and compared, in order. The first difference ends the run, with the
seed, the step, the command and both replies.

    test/valkey/diff.py --valkey 127.0.0.1:6379 --psql "psql -X" [--seed N] [--steps N]

It empties both stores first: use a scratch Valkey and a scratch database.
test/valkey/run.sh starts a Valkey in Docker and runs this for several seeds.

What is brought to one form, because memkv answers in SQL's terms:

  - nil and NULL; 1/0 and true/false; OK and a call that returns nothing useful.
  - A reply of several things is a list here whether Valkey sent an array and
    memkv rows, or both an array. Where Valkey promises no order (SMEMBERS,
    HGETALL, KEYS), both are sorted.
  - TTL: -2, -1, or "some time" (Valkey counts seconds, memkv gives an interval).
  - TYPE of a missing key: "none" in Valkey, NULL in memkv.
  - Errors: WRONGTYPE and SQLSTATE 42809; "not an integer or out of range" and
    22P02 / 22003. Any other error is compared as its text, so it shows up.
  - LPOP and RPOP with a count on a missing key: nil in Valkey, no rows in memkv.
  - LTRIM: OK in Valkey, how many elements went in memkv (the lists are compared
    by the reads that follow).

Commands with a known difference in what they do, not only in how they answer,
are not generated; the README's table of commands says which those are.

Copyright (c) 2026, Bazyl Horsey. PostgreSQL License; see LICENSE.
"""
import argparse
import random
import shlex
import socket
import subprocess
import sys

NIL = "(nil)"


# ---------------------------------------------------------------------------
# Valkey: a minimal client for its protocol
# ---------------------------------------------------------------------------
class Valkey:
    def __init__(self, host, port):
        self.sock = socket.create_connection((host, port), timeout=30)
        self.buf = self.sock.makefile("rb")

    def send(self, argv):
        out = [b"*%d\r\n" % len(argv)]
        for a in argv:
            b = str(a).encode()
            out.append(b"$%d\r\n%s\r\n" % (len(b), b))
        self.sock.sendall(b"".join(out))

    def read(self):
        line = self.buf.readline()
        kind, rest = line[:1], line[1:-2]
        if kind == b"+":
            return rest.decode()
        if kind == b"-":
            return ("error", rest.decode())
        if kind == b":":
            return int(rest)
        if kind == b"$":
            n = int(rest)
            if n < 0:
                return None
            data = self.buf.read(n + 2)[:-2]
            return data.decode()
        if kind == b"*":
            n = int(rest)
            if n < 0:
                return None
            return [self.read() for _ in range(n)]
        raise RuntimeError("unexpected reply from Valkey: %r" % line)

    def call(self, argv):
        self.send(argv)
        return self.read()


def num(x):
    """A score as PostgreSQL prints a float8."""
    f = float(x)
    if f != f:
        return "NaN"
    if f in (float("inf"), float("-inf")):
        return "Infinity" if f > 0 else "-Infinity"
    if f == int(f) and abs(f) < 1e15:
        return str(int(f))
    return repr(f)


def norm_valkey(reply, kind):
    """Valkey's reply in the form the memkv side of each command produces."""
    if isinstance(reply, tuple):
        text = reply[1]
        if text.startswith("WRONGTYPE"):
            return "ERR wrongtype"
        if "not an integer" in text or "out of range" in text or "would overflow" in text:
            return "ERR integer"
        if "not a valid float" in text or "not a number (NaN)" in text:
            return "ERR float"
        return "ERR " + text
    if kind == "ok":            # OK, or nil when a condition stopped it
        return NIL if reply is None else "OK"
    if kind == "ttl":
        return str(reply) if reply < 0 else "some"
    if kind == "type":
        return reply
    if kind == "score":
        return NIL if reply is None else num(reply)
    if kind == "scores":
        return "[" + ",".join(NIL if r is None else num(r) for r in reply) + "]"
    if kind == "list":          # in order; nil for a missing key is no rows
        if reply is None:
            return "[]"
        return "[" + ",".join(NIL if r is None else str(r) for r in reply) + "]"
    if kind == "sorted":        # no order promised: sort both
        return "[" + ",".join(sorted(str(r) for r in (reply or []))) + "]"
    if kind == "pairs":         # field value field value ..., sorted by field
        it = reply or []
        pairs = sorted((it[i], it[i + 1]) for i in range(0, len(it), 2))
        return "[" + ",".join("%s=%s" % p for p in pairs) + "]"
    if kind == "zlist":         # member score member score ..., in order
        it = reply or []
        return "[" + ",".join("%s=%s" % (it[i], num(it[i + 1])) for i in range(0, len(it), 2)) + "]"
    if kind == "zsorted":
        it = reply or []
        return "[" + ",".join(sorted("%s=%s" % (it[i], num(it[i + 1])) for i in range(0, len(it), 2))) + "]"
    if reply is None:
        return NIL
    return str(reply)


# ---------------------------------------------------------------------------
# memkv: every command as a SQL expression that returns its reply as text
# ---------------------------------------------------------------------------
def q(s):
    return "'" + str(s).replace("'", "''") + "'"


def arr(items):
    return "ARRAY[" + ",".join(q(i) for i in items) + "]::text[]"


def text_or_nil(expr):
    return "coalesce((%s)::text, '%s')" % (expr, NIL)


def as_int(expr):
    return "((%s)::int)::text" % expr


def ok_if(expr):
    return "CASE WHEN %s THEN 'OK' ELSE '%s' END" % (expr, NIL)


def array_text(expr):
    """A text[] (or other array) with nil for NULL, in order."""
    return ("(SELECT '[' || coalesce(string_agg(coalesce(v::text, '%s'), ',' ORDER BY o), '') || ']' "
            "FROM unnest(%s) WITH ORDINALITY t(v, o))" % (NIL, expr))


def rows(col, frm, order):
    return "(SELECT '[' || coalesce(string_agg(%s, ',' ORDER BY %s), '') || ']' FROM %s)" % (col, order, frm)


def inf(x):
    return {"-inf": "'-infinity'", "+inf": "'infinity'"}.get(x, str(x))


def sc(x):
    """A score as a SQL float8: a number, or 'inf', '-inf' or 'nan'."""
    return "'%s'::float8" % x if isinstance(x, str) else str(x)


TTL_SQL = ("(SELECT CASE WHEN t IS NULL THEN '-2' WHEN t = 'infinity' THEN '-1' ELSE 'some' END "
           "FROM (SELECT memkv.ttl(%s) AS t) x)")


class Gen:
    """Random commands. Each is (valkey argv, memkv SQL, kind of reply)."""

    def __init__(self, rng):
        self.r = rng
        # two keys of each kind; a command mostly gets a key of its own kind
        self.keys = {"s": ["s1", "s2"], "h": ["h1", "h2"], "l": ["l1", "l2"],
                     "t": ["t1", "t2"], "z": ["z1", "z2"]}

    def key(self, kind):
        if self.r.random() < 0.08:
            kind = self.r.choice("shltz")       # a key of another kind: WRONGTYPE
        return self.r.choice(self.keys[kind])

    def anykey(self):
        return self.r.choice(self.keys[self.r.choice("shltz")] + ["nope"])

    def val(self):
        # integers, things that aren't, and things that only look like integers
        return self.r.choice(["1", "7", "40", "-3", "0", "x", "hello", "", "9223372036854775807", "12abc",
                              "007", "+5", " 9", "9 ", "-0", "1.0", "0x10", "-", "1e3",
                              "-9223372036854775808", "9223372036854775808"])

    def mem(self):
        return "m%d" % self.r.randint(1, 5)

    def score(self):
        if self.r.random() < 0.06:
            return self.r.choice(["inf", "-inf", "nan"])
        return self.r.choice([-2, -1, 0, 1, 1.5, 2, 2.5, 3, 10])

    def idx(self):
        return self.r.randint(-7, 7)

    def one(self):
        r = self.r
        fam = r.choice("ssshhhlllttzzzzk")
        return getattr(self, "fam_" + fam)()

    # --- strings and counters
    def fam_s(self):
        r, k, v = self.r, self.key("s"), self.val()
        c = r.randint(1, 22)
        if c == 1:
            return ["SET", k, v], ok_if("memkv.set(%s, %s)" % (q(k), q(v))), "ok"
        if c == 2:
            return ["SET", k, v, "NX"], ok_if("memkv.set(%s, %s, nx => true)" % (q(k), q(v))), "ok"
        if c == 3:
            return ["SET", k, v, "XX"], ok_if("memkv.set(%s, %s, xx => true)" % (q(k), q(v))), "ok"
        if c == 4:
            return (["SET", k, v, "EX", 1000],
                    ok_if("memkv.set(%s, %s, interval '1000 seconds')" % (q(k), q(v))), "ok")
        if c == 5:
            return ["GET", k], text_or_nil("memkv.get(%s)" % q(k)), "value"
        if c == 6:
            return ["GETDEL", k], text_or_nil("memkv.getdel(%s)" % q(k)), "value"
        if c == 7:
            return ["GETSET", k, v], text_or_nil("memkv.getset(%s, %s)" % (q(k), q(v))), "value"
        if c == 8:
            return (["SET", k, v, "GET", "EX", 1000],
                    text_or_nil("memkv.getset(%s, %s, interval '1000 seconds')" % (q(k), q(v))), "value")
        if c == 9:
            return (["GETEX", k, "EX", 1000],
                    text_or_nil("memkv.getex(%s, interval '1000 seconds')" % q(k)), "value")
        if c == 10:
            return ["GETEX", k, "PERSIST"], text_or_nil("memkv.getex(%s, persist => true)" % q(k)), "value"
        if c == 11:
            return ["GETEX", k], text_or_nil("memkv.getex(%s)" % q(k)), "value"
        if c == 12:
            return ["STRLEN", k], "memkv.strlen(%s)::text" % q(k), "int"
        if c == 13:
            return ["SETNX", k, v], as_int("memkv.setnx(%s, %s)" % (q(k), q(v))), "int"
        if c == 14:
            return (["SETEX", k, 1000, v],
                    "'OK' || memkv.setex(%s, interval '1000 seconds', %s)::text" % (q(k), q(v)), "ok")
        if c == 15:
            return ["INCR", k], "memkv.incr(%s)::text" % q(k), "int"
        if c == 16:
            n = r.choice([1, 2, 5, -4, 9223372036854775807])
            return ["INCRBY", k, n], "memkv.incrby(%s, %d)::text" % (q(k), n), "int"
        if c == 17:
            return ["DECR", k], "memkv.decr(%s)::text" % q(k), "int"
        if c == 18:
            n = r.choice([1, 3, -2, 9223372036854775807])
            return ["DECRBY", k, n], "memkv.decrby(%s, %d)::text" % (q(k), n), "int"
        if c == 19:
            ks = [self.anykey() for _ in range(3)]
            return ["MGET"] + ks, array_text("memkv.mget(%s)" % arr(ks)), "list"
        if c == 20:
            k2, v2 = self.key("s"), self.val()
            return (["MSET", k, v, k2, v2],
                    "'OK' || memkv.mset(%s, %s)::text" % (arr([k, k2]), arr([v, v2])), "ok")
        return self.fam_k()

    # --- keys of any kind: existence, type, expiry
    def fam_k(self):
        r, k = self.r, self.anykey()
        c = r.randint(1, 15)
        if c == 1:
            ks = [k, self.anykey()]
            return ["DEL"] + ks, "memkv.del(%s)::text" % arr(ks), "int"
        if c == 2:
            return ["UNLINK", k], as_int("memkv.unlink(%s)" % q(k)), "int"
        if c == 3:
            ks = [k, self.anykey(), k]
            return ["EXISTS"] + ks, "memkv.exists(%s)::text" % arr(ks), "int"
        if c == 4:
            ks = [k, self.anykey()]
            return ["TOUCH"] + ks, "memkv.touch(%s)::text" % arr(ks), "int"
        if c == 5:
            return ["TYPE", k], "coalesce(memkv.type(%s), 'none')" % q(k), "type"
        if c == 6:
            return ["EXPIRE", k, 1000], as_int("memkv.expire(%s, interval '1000 seconds')" % q(k)), "int"
        if c == 7:      # no time left: the key is deleted
            n = r.choice([0, -5])
            return ["EXPIRE", k, n], as_int("memkv.expire(%s, interval '%d seconds')" % (q(k), n)), "int"
        if c == 8:
            return (["EXPIREAT", k, 4102444800],
                    as_int("memkv.expire_at(%s, to_timestamp(4102444800))" % q(k)), "int")
        if c == 9:
            return ["EXPIREAT", k, 1], as_int("memkv.expire_at(%s, to_timestamp(1))" % q(k)), "int"
        if c == 10:
            return ["PERSIST", k], as_int("memkv.persist(%s)" % q(k)), "int"
        if c in (11, 12):
            return ["TTL", k], TTL_SQL % q(k), "ttl"
        if c == 13:
            return (["EXPIRETIME", k],
                    "(SELECT CASE WHEN t IS NULL THEN '-2' WHEN t = 'infinity' THEN '-1' ELSE 'some' END "
                    "FROM (SELECT memkv.expire_time(%s) AS t) x)" % q(k), "ttl")
        if c == 14:
            pat = r.choice(["*", "s*", "?1", "[hz]*", "*2", "l[12]", "t?", "nope", "[^s]1"])
            return ["KEYS", pat], rows("key", "memkv.keys(%s) AS t(key)" % q(pat), "key COLLATE \"C\""), "sorted"
        return ["DBSIZE"], "memkv.dbsize()::text", "int"

    # --- hashes
    def fam_h(self):
        r, k = self.r, self.key("h")
        f = "f%d" % r.randint(1, 4)
        c = r.randint(1, 13)
        if c in (1, 2):
            v = self.val()
            return ["HSET", k, f, v], as_int("memkv.hset(%s, %s, %s)" % (q(k), q(f), q(v))), "int"
        if c == 3:
            fs = ["f%d" % r.randint(1, 4) for _ in range(3)]
            vs = [self.val() for _ in fs]
            argv = ["HSET", k]
            for a, b in zip(fs, vs):
                argv += [a, b]
            return argv, "memkv.hset(%s, %s, %s)::text" % (q(k), arr(fs), arr(vs)), "int"
        if c == 4:
            return ["HGET", k, f], text_or_nil("memkv.hget(%s, %s)" % (q(k), q(f))), "value"
        if c == 5:
            fs = ["f%d" % r.randint(1, 5) for _ in range(3)]
            return ["HMGET", k] + fs, array_text("memkv.hmget(%s, %s)" % (q(k), arr(fs))), "list"
        if c == 6:
            return ["HDEL", k, f], as_int("memkv.hdel(%s, %s)" % (q(k), q(f))), "int"
        if c == 7:
            fs = ["f%d" % r.randint(1, 5) for _ in range(3)]
            return ["HDEL", k] + fs, "memkv.hdel(%s, %s)::text" % (q(k), arr(fs)), "int"
        if c == 8:
            return ["HEXISTS", k, f], as_int("memkv.hexists(%s, %s)" % (q(k), q(f))), "int"
        if c == 9:
            return ["HLEN", k], "memkv.hlen(%s)::text" % q(k), "int"
        if c == 10:
            return ["HSTRLEN", k, f], "memkv.hstrlen(%s, %s)::text" % (q(k), q(f)), "int"
        if c == 11:
            n = r.choice([1, 3, -2, 9223372036854775807])
            return ["HINCRBY", k, f, n], "memkv.hincrby(%s, %s, %d)::text" % (q(k), q(f), n), "int"
        if c == 12:
            return (["HGETALL", k],
                    rows("field || '=' || value", "memkv.hgetall(%s)" % q(k), "field COLLATE \"C\""), "pairs")
        which = r.choice(["HKEYS", "HVALS"])
        fn = which.lower()
        return [which, k], rows("v", "memkv.%s(%s) AS t(v)" % (fn, q(k)), "v COLLATE \"C\""), "sorted"

    # --- lists
    def fam_l(self):
        r, k = self.r, self.key("l")
        c = r.randint(1, 13)
        es = ["e%d" % r.randint(1, 9) for _ in range(r.randint(1, 3))]
        if c in (1, 2):
            which = r.choice(["LPUSH", "RPUSH"])
            return [which, k] + es, "memkv.%s(%s, %s)::text" % (which.lower(), q(k), arr(es)), "int"
        if c == 3:
            which = r.choice(["LPUSH", "RPUSH"])
            return [which, k, es[0]], "memkv.%s(%s, %s)::text" % (which.lower(), q(k), q(es[0])), "int"
        if c in (4, 5):
            which = r.choice(["LPOP", "RPOP"])
            return [which, k], text_or_nil("memkv.%s(%s)" % (which.lower(), q(k))), "value"
        if c in (6, 7):
            which, n = r.choice(["LPOP", "RPOP"]), r.randint(0, 4)
            return ([which, k, n],
                    rows("e", "memkv.%s(%s, %d) WITH ORDINALITY t(e, o)" % (which.lower(), q(k), n), "o"), "list")
        if c == 8:
            return ["LLEN", k], "memkv.llen(%s)::text" % q(k), "int"
        if c in (9, 10):
            a, b = self.idx(), self.idx()
            return (["LRANGE", k, a, b],
                    rows("element", "memkv.lrange(%s, %d, %d)" % (q(k), a, b), "pos"), "list")
        if c in (11, 12):
            i = self.idx()
            return ["LINDEX", k, i], text_or_nil("memkv.lindex(%s, %d)" % (q(k), i)), "value"
        a, b = self.idx(), self.idx()
        return (["LTRIM", k, a, b],
                "'OK' || left(memkv.ltrim(%s, %d, %d)::text, 0)" % (q(k), a, b), "ok")

    # --- sets
    def fam_t(self):
        r, k = self.r, self.key("t")
        ms = [self.mem() for _ in range(r.randint(1, 3))]
        c = r.randint(1, 15)
        if c in (1, 2):
            return ["SADD", k] + ms, "memkv.sadd(%s, %s)::text" % (q(k), arr(ms)), "int"
        if c == 3:
            return ["SADD", k, ms[0]], as_int("memkv.sadd(%s, %s)" % (q(k), q(ms[0]))), "int"
        if c == 4:
            return ["SREM", k] + ms, "memkv.srem(%s, %s)::text" % (q(k), arr(ms)), "int"
        if c == 5:
            return ["SISMEMBER", k, ms[0]], as_int("memkv.sismember(%s, %s)" % (q(k), q(ms[0]))), "int"
        if c == 6:
            return (["SMISMEMBER", k] + ms,
                    "(SELECT '[' || string_agg(v::int::text, ',' ORDER BY o) || ']' "
                    "FROM unnest(memkv.smismember(%s, %s)) WITH ORDINALITY t(v, o))" % (q(k), arr(ms)), "list")
        if c == 7:
            return ["SCARD", k], "memkv.scard(%s)::text" % q(k), "int"
        if c == 8:
            return ["SMEMBERS", k], rows("member", "memkv.smembers(%s)" % q(k), "member COLLATE \"C\""), "sorted"
        if c in (9, 10, 11):
            which = {9: "SINTER", 10: "SUNION", 11: "SDIFF"}[c]
            ks = [k] + [self.key("t") for _ in range(r.randint(1, 2))]
            if r.random() < 0.2:
                ks.insert(r.randint(0, len(ks)), "nope")
            return ([which] + ks,
                    rows("member", "memkv.%s(%s)" % (which.lower(), arr(ks)), "member COLLATE \"C\""), "sorted")
        if c == 12:
            ks = [k, self.key("t")]
            if r.random() < 0.5:
                n = r.randint(1, 3)
                return (["SINTERCARD", 2] + ks + ["LIMIT", n],
                        "memkv.sintercard(%s, %d)::text" % (arr(ks), n), "int")
            return ["SINTERCARD", 2] + ks, "memkv.sintercard(%s)::text" % arr(ks), "int"
        if c == 13:     # every member, so that which ones come out isn't a matter of chance
            return (["SPOP", k, 100],
                    rows("member", "memkv.spop(%s, 100)" % q(k), "member COLLATE \"C\""), "sorted")
        if c == 14:
            return (["SRANDMEMBER", k, 100],
                    rows("member", "memkv.srandmember(%s, 100)" % q(k), "member COLLATE \"C\""), "sorted")
        return ["SPOP", k, 0], rows("member", "memkv.spop(%s, 0)" % q(k), "member"), "sorted"

    # --- sorted sets
    def fam_z(self):
        r, k, m, s = self.r, self.key("z"), self.mem(), self.score()
        zrow = "member || '=' || score"
        c = r.randint(1, 26)
        if c in (1, 2, 3):
            return ["ZADD", k, s, m], as_int("memkv.zadd(%s, %s, %s)" % (q(k), q(m), sc(s))), "int"
        if c == 4:
            flag = r.choice(["NX", "XX", "GT", "LT"])
            return (["ZADD", k, flag, s, m],
                    as_int("memkv.zadd(%s, %s, %s, %s => true)" % (q(k), q(m), sc(s), flag.lower())), "int")
        if c == 5:
            ms = ["m%d" % i for i in r.sample(range(1, 7), 3)]
            ss = [self.score() for _ in ms]
            argv = ["ZADD", k]
            for a, b in zip(ss, ms):
                argv += [a, b]
            return (argv, "memkv.zadd_many(%s, %s, ARRAY[%s]::float8[])::text"
                    % (q(k), arr(ms), ",".join(sc(x) for x in ss)), "int")
        if c == 6:
            return ["ZINCRBY", k, s, m], "memkv.zincrby(%s, %s, %s)::text" % (q(k), q(m), sc(s)), "score"
        if c == 7:
            ms = [self.mem() for _ in range(3)]
            return ["ZREM", k] + ms, "memkv.zrem(%s, %s)::text" % (q(k), arr(ms)), "int"
        if c == 8:
            return ["ZREM", k, m], as_int("memkv.zrem(%s, %s)" % (q(k), q(m))), "int"
        if c == 9:
            return ["ZSCORE", k, m], text_or_nil("memkv.zscore(%s, %s)" % (q(k), q(m))), "score"
        if c == 10:
            ms = [self.mem() for _ in range(3)]
            return ["ZMSCORE", k] + ms, array_text("memkv.zmscore(%s, %s)" % (q(k), arr(ms))), "scores"
        if c == 11:
            which = r.choice(["ZRANK", "ZREVRANK"])
            return [which, k, m], text_or_nil("memkv.%s(%s, %s)" % (which.lower(), q(k), q(m))), "value"
        if c == 12:
            return ["ZCARD", k], "memkv.zcard(%s)::text" % q(k), "int"
        lo = r.choice(["-inf", -1, 0, 1, 1.5, 2])
        hi = r.choice(["+inf", 0, 1, 2, 2.5, 10])
        if c == 13:
            return ["ZCOUNT", k, lo, hi], "memkv.zcount(%s, %s, %s)::text" % (q(k), inf(lo), inf(hi)), "int"
        a, b = self.idx(), self.idx()
        if c in (14, 15):
            return (["ZRANGE", k, a, b, "WITHSCORES"],
                    rows(zrow, "memkv.zrange(%s, %d, %d)" % (q(k), a, b), "rank"), "zlist")
        if c == 16:
            return (["ZREVRANGE", k, a, b, "WITHSCORES"],
                    rows(zrow, "memkv.zrevrange(%s, %d, %d)" % (q(k), a, b), "rank"), "zlist")
        if c == 17:
            return (["ZRANGE", k, a, b, "REV", "WITHSCORES"],
                    rows(zrow, "memkv.zrange(%s, %d, %d, rev => true)" % (q(k), a, b), "rank"), "zlist")
        if c == 18:
            return (["ZRANGEBYSCORE", k, lo, hi, "WITHSCORES"],
                    rows(zrow, "memkv.zrangebyscore(%s, %s, %s)" % (q(k), inf(lo), inf(hi)), "rank"), "zlist")
        if c == 19:
            off, lim = r.randint(0, 2), r.randint(0, 3)
            return (["ZRANGEBYSCORE", k, lo, hi, "WITHSCORES", "LIMIT", off, lim],
                    rows(zrow, "memkv.zrange_by_score(%s, %s, %s, lim => %d, off => %d)"
                         % (q(k), inf(lo), inf(hi), lim, off), "rank"), "zlist")
        if c == 20:
            return (["ZREVRANGEBYSCORE", k, hi, lo, "WITHSCORES"],
                    rows(zrow, "memkv.zrange_by_score(%s, %s, %s, rev => true)" % (q(k), inf(lo), inf(hi)),
                         "rank"), "zlist")
        if c == 21:
            return (["ZREMRANGEBYSCORE", k, lo, hi],
                    "memkv.zremrangebyscore(%s, %s, %s)::text" % (q(k), inf(lo), inf(hi)), "int")
        if c == 22:
            return ["ZREMRANGEBYRANK", k, a, b], "memkv.zremrangebyrank(%s, %d, %d)::text" % (q(k), a, b), "int"
        if c in (23, 24):
            which, n = r.choice(["ZPOPMIN", "ZPOPMAX"]), r.randint(0, 3)
            return ([which, k, n],
                    rows(zrow, "memkv.%s(%s, %d) WITH ORDINALITY t(member, score, o)" % (which.lower(), q(k), n),
                         "o"), "zlist")
        if c == 25:
            which = r.choice(["ZPOPMIN", "ZPOPMAX"])
            return ([which, k],
                    rows(zrow, "memkv.%s(%s) WITH ORDINALITY t(member, score, o)" % (which.lower(), q(k)), "o"),
                    "zlist")
        return (["ZRANDMEMBER", k, 100, "WITHSCORES"],
                rows(zrow, "memkv.zrandmember(%s, 100)" % q(k), "member COLLATE \"C\""), "zsorted")


PREAMBLE = r"""
\set QUIET on
\pset format unaligned
\pset tuples_only on
CREATE EXTENSION IF NOT EXISTS memkv;
SELECT memkv.flush() \gset
CREATE FUNCTION pg_temp.reply(stmt text) RETURNS text LANGUAGE plpgsql AS $f$
DECLARE
    result text;
BEGIN
    EXECUTE 'SELECT ' || stmt INTO result;
    RETURN replace(replace(result, E'\n', '\n'), E'\r', '\r');
EXCEPTION WHEN OTHERS THEN
    RETURN CASE SQLSTATE WHEN '42809' THEN 'ERR wrongtype'
                         WHEN '22P02' THEN 'ERR integer'
                         WHEN '22003' THEN 'ERR integer'
                         WHEN '22023' THEN CASE WHEN SQLERRM LIKE '%NaN%' THEN 'ERR float'
                                                ELSE 'ERR ' || SQLSTATE || ' ' || SQLERRM END
                         ELSE 'ERR ' || SQLSTATE || ' ' || SQLERRM END;
END $f$;
"""


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--valkey", default="127.0.0.1:6379", help="host:port of a scratch Valkey")
    ap.add_argument("--psql", default="psql -X", help="how to run psql against a scratch database")
    ap.add_argument("--seed", type=int, default=None)
    ap.add_argument("--steps", type=int, default=3000)
    ap.add_argument("--show", action="store_true", help="print every command and its replies")
    args = ap.parse_args()

    seed = args.seed if args.seed is not None else random.SystemRandom().randint(1, 10**9)
    gen = Gen(random.Random(seed))
    steps = [gen.one() for _ in range(args.steps)]

    # memkv: one script, one line of output per command
    script = [PREAMBLE]
    for _, sql, _ in steps:
        script.append("SELECT pg_temp.reply($memkv$%s$memkv$);" % sql)
    script.append("SELECT 'verify ' || count(*) FROM memkv.verify();")
    script.append("SELECT memkv.flush() \\gset")
    proc = subprocess.run(shlex.split(args.psql) + ["-v", "ON_ERROR_STOP=1", "-f", "-"],
                          input="\n".join(script), capture_output=True, text=True)
    if proc.returncode != 0:
        sys.exit("psql failed:\n" + proc.stderr[-2000:])
    mine = proc.stdout.split("\n")
    if mine and mine[-1] == "":
        mine.pop()
    if len(mine) != len(steps) + 1:
        sys.exit("memkv gave %d replies to %d commands:\n%s" % (len(mine) - 1, len(steps), proc.stderr[-2000:]))

    # Valkey
    host, port = args.valkey.rsplit(":", 1)
    vk = Valkey(host, int(port))
    vk.call(["FLUSHALL"])
    for i, (argv, sql, kind) in enumerate(steps):
        theirs = norm_valkey(vk.call(argv), kind)
        if args.show:
            print("%5d  %-40s  %s" % (i + 1, " ".join(str(a) for a in argv), theirs))
        if theirs != mine[i]:
            print("seed %d, step %d of %d: %s" % (seed, i + 1, len(steps), " ".join(str(a) for a in argv)))
            print("  Valkey: %s" % theirs)
            print("  memkv:  %s" % mine[i])
            print("  as:     %s" % sql)
            sys.exit(1)
    vk.call(["FLUSHALL"])
    if mine[-1] != "verify 0":
        sys.exit("seed %d: every reply matched, but verify() found problems: %s" % (seed, mine[-1]))
    print("seed %d: %d commands, the same replies from Valkey and memkv" % (seed, len(steps)))


if __name__ == "__main__":
    main()
