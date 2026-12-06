/*
 * fetch.c - get a key, or compute it with a query and keep it (fetch,
 * fetch_jsonb), and mget_rows.
 *
 * fetch(key, query, ttl, args) returns the key's value; if it is missing, it
 * runs the query (with args as $1, $2, ... text parameters), stores the first
 * column of its first row with the TTL, and returns that. A query that gives
 * no row, or NULL, stores nothing and returns NULL.
 *
 * Only one session computes a missing key at a time: the others wait, and
 * then read what it stored (single flight, so a popular key expiring doesn't
 * set off a stampede of identical queries). The wait is on a heavyweight lock,
 * like an advisory lock, so it can be cancelled, honours lock_timeout, and a
 * deadlock between two fetches that wait on each other is detected. With
 * memkv.transactional on, the value is stored when the transaction commits,
 * and the lock is held until then too, so the others wait for the value
 * rather than compute it again.
 *
 * Copyright (c) 2026, Bazyl Horsey. PostgreSQL License; see LICENSE.
 */
#include "memkv.h"

#include "access/htup_details.h"
#include "catalog/pg_type.h"
#include "executor/spi.h"
#include "funcapi.h"
#include "storage/lock.h"
#include "utils/array.h"
#include "utils/builtins.h"
#include "utils/fmgrprotos.h"
#include "utils/jsonb.h"
#include "utils/lsyscache.h"
#include "utils/tuplestore.h"

PG_FUNCTION_INFO_V1(kv_fetch);
PG_FUNCTION_INFO_V1(kv_fetch_jsonb);
PG_FUNCTION_INFO_V1(kv_mget_rows);

/* The fourth field of memkv's lock tags; user advisory locks use 1 and 2. */
#define KV_FETCH_LOCK_CLASS 0x6b76  /* "kv" */

/*
 * The lock that one session computing a key holds: an advisory lock tag, of
 * the key's database (0 for the server scope) and hash.
 */
static void
kv_fetch_locktag(LOCKTAG *tag, const KVKey *key)
{
    SET_LOCKTAG_ADVISORY(*tag, key->dboid,
                         (uint32) (key->hash.w[0] >> 32),
                         (uint32) key->hash.w[0],
                         KV_FETCH_LOCK_CLASS);
}

/*
 * Run the query with args as text parameters, and return the first column of
 * its first row, as text, or (for want_jsonb) as jsonb in its binary form,
 * in the caller's memory. NULL if there is no row or the value is NULL.
 */
static struct varlena *
kv_fetch_compute(text *query, ArrayType *args, bool want_jsonb)
{
    Datum      *argv = NULL;
    bool       *argnull = NULL;
    int         nargs = 0;
    Oid        *argtypes;
    char       *nulls;
    int         i;
    int         ret;
    struct varlena *result = NULL;

    if (args != NULL)
    {
        if (ARR_NDIM(args) > 1)
            ereport(ERROR,
                    (errcode(ERRCODE_ARRAY_SUBSCRIPT_ERROR),
                     errmsg("memkv fetch args must be a one-dimensional array")));
        deconstruct_array_builtin(args, TEXTOID, &argv, &argnull, &nargs);
    }
    argtypes = palloc(sizeof(Oid) * Max(nargs, 1));
    nulls = palloc(nargs + 1);
    for (i = 0; i < nargs; i++)
    {
        argtypes[i] = TEXTOID;
        nulls[i] = argnull[i] ? 'n' : ' ';
    }
    nulls[nargs] = '\0';

    SPI_connect();
    ret = SPI_execute_with_args(text_to_cstring(query), nargs, argtypes, argv,
                                nulls, false, 1);
    if (ret < 0)
        elog(ERROR, "memkv fetch query failed: %s", SPI_result_code_string(ret));
    if (SPI_tuptable == NULL || SPI_tuptable->tupdesc->natts < 1)
        ereport(ERROR,
                (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                 errmsg("memkv fetch query must return a column")));

    if (SPI_processed > 0)
    {
        HeapTuple   tuple = SPI_tuptable->vals[0];
        TupleDesc   tupdesc = SPI_tuptable->tupdesc;
        bool        isnull;
        Datum       d = SPI_getbinval(tuple, tupdesc, 1, &isnull);

        if (!isnull)
        {
            struct varlena *v;

            if (want_jsonb && SPI_gettypeid(tupdesc, 1) == JSONBOID)
                v = (struct varlena *) DatumGetJsonbP(d);
            else if (want_jsonb)
                v = (struct varlena *)
                    DatumGetJsonbP(DirectFunctionCall1(jsonb_in,
                                                       CStringGetDatum(SPI_getvalue(tuple, tupdesc, 1))));
            else
                v = (struct varlena *) cstring_to_text(SPI_getvalue(tuple, tupdesc, 1));
            result = SPI_palloc(VARSIZE(v));    /* in the caller's memory */
            memcpy(result, v, VARSIZE(v));
        }
    }
    SPI_finish();
    return result;
}

/*
 * The value of a key read as text or jsonb, through the string functions'
 * view (so a transaction sees its own writes). NULL if missing.
 */
static struct varlena *
kv_fetch_get(const KVKey *key, bool want_jsonb)
{
    return want_jsonb ? (struct varlena *) kv_get_jsonb_value(key) :
        (struct varlena *) kv_get_text_value(key);
}

static Datum
kv_fetch_common(FunctionCallInfo fcinfo, bool want_jsonb)
{
    KVKey       key;
    text       *query;
    ArrayType  *args = PG_ARGISNULL(3) ? NULL : PG_GETARG_ARRAYTYPE_P(3);
    struct varlena *v;
    LOCKTAG     tag;
    bool        session;
    bool        locked = false;

    if (PG_ARGISNULL(0) || PG_ARGISNULL(1))
        ereport(ERROR,
                (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
                 errmsg("memkv key and query cannot be null")));
    kv_key(PG_GETARG_TEXT_PP(0), &key);
    query = PG_GETARG_TEXT_PP(1);
    if (!PG_ARGISNULL(2))
        (void) kv_expiry(PG_GETARG_DATUM(2));   /* a bad TTL errors before the query runs */

    v = kv_fetch_get(&key, want_jsonb);
    if (v != NULL)
        PG_RETURN_POINTER(v);

    /*
     * A miss. Take the key's lock; whoever had it has stored the value by
     * the time we get it, unless its query failed or found nothing. With
     * transactional writes the value is only stored at commit, so the lock
     * lasts as long as the transaction does; otherwise it is let go as soon
     * as the value is in.
     */
    session = !kv_tx_enabled();
    kv_fetch_locktag(&tag, &key);
    PG_TRY();
    {
        (void) LockAcquire(&tag, ExclusiveLock, session, false);
        locked = true;
        v = kv_fetch_get(&key, want_jsonb);
        if (v == NULL)
        {
            v = kv_fetch_compute(query, args, want_jsonb);
            if (v != NULL)
            {
                TimestampTz at = PG_ARGISNULL(2) ? KV_NEVER : kv_expiry(PG_GETARG_DATUM(2));
                KVFormat    fmt = want_jsonb ? KV_FMT_JSONB : KV_FMT_TEXT;

                if (kv_tx_enabled())
                    kv_tx_set(&key, VARDATA(v), VARSIZE(v) - VARHDRSZ, fmt, at,
                              KV_SET_ALWAYS);
                else
                    kv_set_one(&key, VARDATA(v), VARSIZE(v) - VARHDRSZ, fmt, at,
                               KV_SET_ALWAYS, InvalidDsaPointer);
            }
        }
    }
    PG_FINALLY();
    {
        if (locked && session)
            LockRelease(&tag, ExclusiveLock, true);
    }
    PG_END_TRY();

    if (v == NULL)
        PG_RETURN_NULL();
    PG_RETURN_POINTER(v);
}

/* fetch(key, query, ttl DEFAULT NULL, args text[] DEFAULT '{}') -> text */
Datum
kv_fetch(PG_FUNCTION_ARGS)
{
    return kv_fetch_common(fcinfo, false);
}

/* fetch_jsonb(key, query, ttl DEFAULT NULL, args text[] DEFAULT '{}') -> jsonb */
Datum
kv_fetch_jsonb(PG_FUNCTION_ARGS)
{
    return kv_fetch_common(fcinfo, true);
}

/*
 * mget_rows(keys text[]) -> SETOF (key, value): mget as rows, one per key in
 * the order given, with a NULL value where mget has one. For joining:
 *   SELECT ... FROM posts p LEFT JOIN memkv.mget_rows(...) c ON c.key = ...
 */
Datum
kv_mget_rows(PG_FUNCTION_ARGS)
{
    ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
    ArrayType  *arr = PG_GETARG_ARRAYTYPE_P(0);
    Datum      *keys;
    bool       *knulls;
    int         n;
    int         i;

    InitMaterializedSRF(fcinfo, 0);
    if (ARR_NDIM(arr) > 1)
        ereport(ERROR,
                (errcode(ERRCODE_ARRAY_SUBSCRIPT_ERROR),
                 errmsg("memkv keys must be a one-dimensional array")));
    deconstruct_array_builtin(arr, TEXTOID, &keys, &knulls, &n);
    for (i = 0; i < n; i++)
    {
        Datum       values[2];
        bool        nulls[2] = {false, false};
        KVKey       key;
        text       *v;

        if (knulls[i])
            ereport(ERROR,
                    (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
                     errmsg("memkv keys cannot contain nulls")));
        kv_key(DatumGetTextPP(keys[i]), &key);
        v = kv_get_text_lenient(&key);
        values[0] = keys[i];
        values[1] = v ? PointerGetDatum(v) : (Datum) 0;
        nulls[1] = (v == NULL);
        tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, values, nulls);
    }
    return (Datum) 0;
}
