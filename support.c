/*
 * support.c - row estimates for memkv's set-returning functions.
 *
 * PostgreSQL plans a set-returning function as returning 1000 rows unless the
 * function has a support function that says otherwise. memkv's are joined to
 * tables, and how many rows come out of zrange(key, 0, 9) or smembers(key)
 * decides what kind of join that is. So this tells the planner:
 *
 *	- what the arguments say, where they are constants: a range of ranks or
 *	  positions, a lim, a count, the length of an array of keys;
 *	- how large the key's value is right now, where the key is a constant: one
 *	  lookup in the index, and a read of the collection's header.
 *
 * The size is an estimate like any other the planner uses: the value can
 * change before the query runs, and a cached plan keeps the number it was
 * made with. A transaction's own writes that wait for the commit aren't
 * counted. Looking a key up here is not a use of it (for the LRU) and not a
 * hit or a miss (for stats()).
 *
 * Copyright (c) 2026, Bazyl Horsey. PostgreSQL License; see LICENSE.
 */
#include "memkv.h"

#include <math.h>

#include "catalog/pg_type.h"
#include "nodes/nodeFuncs.h"
#include "nodes/supportnodes.h"
#include "optimizer/optimizer.h"
#include "utils/array.h"
#include "utils/builtins.h"
#include "utils/lsyscache.h"

PG_FUNCTION_INFO_V1(kv_srf_support);

/* Argument n of a call as a constant, if the planner can tell what it is. */
static Const *
kv_arg_const(PlannerInfo *root, List *args, int n)
{
    Node       *node;

    if (list_length(args) <= n)
        return NULL;
    node = (Node *) list_nth(args, n);
    if (root != NULL)
        node = estimate_expression_value(root, node);
    return IsA(node, Const) ? (Const *) node : NULL;
}

/* A non-null bigint argument. */
static bool
kv_arg_int64(PlannerInfo *root, List *args, int n, int64 *v)
{
    Const      *c = kv_arg_const(root, args, n);

    if (c == NULL || c->constisnull || c->consttype != INT8OID)
        return false;
    *v = DatumGetInt64(c->constvalue);
    return true;
}

static bool
kv_arg_float8(PlannerInfo *root, List *args, int n, double *v)
{
    Const      *c = kv_arg_const(root, args, n);

    if (c == NULL || c->constisnull || c->consttype != FLOAT8OID)
        return false;
    *v = DatumGetFloat8(c->constvalue);
    return true;
}

/*
 * The key argument (the first) as a KVKey, if it is a constant: true, with
 * the size of what the key holds in *n (-1 if it is missing or isn't a
 * collection of this kind; kind2 is a second kind to accept, or the same).
 */
static bool
kv_arg_key(PlannerInfo *root, List *args, KVKey *key, KVType kind, KVType kind2,
           int64 *n)
{
    Const      *c = kv_arg_const(root, args, 0);
    uint8       type = 0;

    if (c == NULL || c->constisnull || c->consttype != TEXTOID)
        return false;
    kv_key(DatumGetTextPP(c->constvalue), key);
    *n = kv_cardinality(key, &type);
    if (*n >= 0 && type != kind && type != kind2)
        *n = -1;
    return true;
}

/* Rows start..stop select out of n, as zrange and lrange count them. */
static double
kv_range_rows(int64 start, int64 stop, int64 n)
{
    if (start < 0)
        start += n;
    if (stop < 0)
        stop += n;
    start = Max(start, 0);
    stop = Min(stop, n - 1);
    return (double) Max(stop - start + 1, 0);
}

/* How many rows a call of the function called name returns, if we can say. */
static bool
kv_estimate_rows(PlannerInfo *root, const char *name, List *args, double *rows)
{
    KVKey       key;
    int64       n = -1;
    int64       start;
    int64       stop;
    int64       count;

    if (strcmp(name, "zrange") == 0 || strcmp(name, "zrevrange") == 0 ||
        strcmp(name, "lrange") == 0)
    {
        KVType      kind = (name[0] == 'l') ? KV_LIST : KV_ZSET;
        bool        keyed = kv_arg_key(root, args, &key, kind, kind, &n);
        bool        ranged = kv_arg_int64(root, args, 1, &start) &&
            kv_arg_int64(root, args, 2, &stop);

        if (keyed && n < 0)
            *rows = 0;                  /* no such key: no rows */
        else if (keyed && ranged)
            *rows = kv_range_rows(start, stop, n);
        else if (keyed)
            *rows = (double) n;
        else if (ranged && (start < 0) == (stop < 0))
            *rows = (double) Max(stop - start + 1, 0);  /* at most this many */
        else
            return false;
        return true;
    }
    if (strcmp(name, "zrange_by_score") == 0 || strcmp(name, "zrangebyscore") == 0)
    {
        bool        keyed = kv_arg_key(root, args, &key, KV_ZSET, KV_ZSET, &n);
        double      min;
        double      max;
        int64       lim;
        int64       off;
        double      est;

        if (keyed && n < 0)
            est = 0;
        else if (keyed && kv_arg_float8(root, args, 1, &min) &&
                 kv_arg_float8(root, args, 2, &max) && !isnan(min) && !isnan(max))
            est = (double) Max(kv_z_count_between(&key, min, max), 0);
        else if (keyed)
            est = (double) n;
        else
            est = -1;
        if (est >= 0 && kv_arg_int64(root, args, 5, &off) && off > 0)
            est = Max(est - (double) off, 0);
        if (kv_arg_int64(root, args, 4, &lim) && lim >= 0)
            est = (est < 0) ? (double) lim : Min(est, (double) lim);
        if (est < 0)
            return false;
        *rows = est;
        return true;
    }
    if (strcmp(name, "smembers") == 0 || strcmp(name, "hgetall") == 0 ||
        strcmp(name, "hkeys") == 0 || strcmp(name, "hvals") == 0)
    {
        KVType      kind = (name[0] == 's') ? KV_SET : KV_HASH;

        if (!kv_arg_key(root, args, &key, kind, kind, &n))
            return false;
        *rows = (double) Max(n, 0);
        return true;
    }
    if (strcmp(name, "mget_rows") == 0)
    {
        Const      *c = kv_arg_const(root, args, 0);
        ArrayType  *arr;

        if (c == NULL || c->constisnull)
            return false;
        arr = DatumGetArrayTypeP(c->constvalue);
        *rows = (double) ArrayGetNItems(ARR_NDIM(arr), ARR_DIMS(arr));
        return true;
    }
    if (strcmp(name, "lpop") == 0 || strcmp(name, "rpop") == 0 ||
        strcmp(name, "zpopmin") == 0 || strcmp(name, "zpopmax") == 0 ||
        strcmp(name, "spop") == 0 || strcmp(name, "srandmember") == 0 ||
        strcmp(name, "zrandmember") == 0)
    {
        KVType      kind = (name[0] == 'l' || name[0] == 'r') ? KV_LIST :
            (name[0] == 'z') ? KV_ZSET : KV_SET;
        bool        keyed = kv_arg_key(root, args, &key, kind, kind, &n);
        bool        counted = kv_arg_int64(root, args, 1, &count) && count >= 0;

        if (keyed && n < 0)
            *rows = 0;
        else if (keyed && counted)
            *rows = (double) Min(n, count);
        else if (keyed)
            *rows = (double) n;
        else if (counted)
            *rows = (double) count;
        else
            return false;
        return true;
    }
    return false;
}

/*
 * srf_support(internal): the planner support function of the set-returning
 * functions. It answers one kind of request, how many rows a call returns.
 */
Datum
kv_srf_support(PG_FUNCTION_ARGS)
{
    Node       *rawreq = (Node *) PG_GETARG_POINTER(0);

    if (IsA(rawreq, SupportRequestRows))
    {
        SupportRequestRows *req = (SupportRequestRows *) rawreq;

        if (is_funcclause(req->node))
        {
            FuncExpr   *fe = (FuncExpr *) req->node;
            char       *name = get_func_name(fe->funcid);
            double      rows;

            if (name != NULL && kv_estimate_rows(req->root, name, fe->args, &rows))
            {
                req->rows = rows;
                PG_RETURN_POINTER(req);
            }
        }
    }
    PG_RETURN_POINTER(NULL);
}
