/*
 * strings.c - strings and counters: set, get, incr and the rest
 *
 * Copyright (c) 2026, Bazyl Horsey. PostgreSQL License; see LICENSE.
 */
#include "memkv.h"

#include "access/htup_details.h"
#include "catalog/pg_type.h"
#include "common/int.h"
#include "funcapi.h"
#include "utils/array.h"
#include "utils/builtins.h"

PG_FUNCTION_INFO_V1(kv_set);
PG_FUNCTION_INFO_V1(kv_get);
PG_FUNCTION_INFO_V1(kv_del);
PG_FUNCTION_INFO_V1(kv_exists);
PG_FUNCTION_INFO_V1(kv_incr);
PG_FUNCTION_INFO_V1(kv_expire);
PG_FUNCTION_INFO_V1(kv_ttl);
PG_FUNCTION_INFO_V1(kv_persist);
PG_FUNCTION_INFO_V1(kv_mget);
PG_FUNCTION_INFO_V1(kv_mset);

/* ---------------------------------------------------------------------
 * Strings
 * ---------------------------------------------------------------------
 */

typedef enum KVSetCond
{
    KV_SET_ALWAYS,
    KV_SET_NX,                      /* only if the key doesn't exist */
    KV_SET_XX                       /* only if the key exists */
} KVSetCond;

/*
 * Can a value of len bytes go where one of vcap bytes was? Not if it would
 * leave more than half the space unused, or the key could keep a big
 * allocation for good after one big value.
 */
static inline bool
kv_fits(Size vcap, Size len)
{
    return len <= vcap && vcap - len <= Max(32, vcap / 2);
}

/* Set one string key. Returns false if cond stopped the write. */
static bool
kv_set_one(const KVKey *key, const char *data, Size len,
           TimestampTz expires_at, KVSetCond cond)
{
    dsa_pointer newval;
    KVBlob      old;
    KVEntry    *e;
    bool        found;
    TimestampTz now;

    /*
     * Look the key up and, unless XX says not to, insert an entry for it if
     * it's missing, in one go. The common cases need nothing more than that
     * entry's own lock: overwriting a value of about the same size in place
     * (no allocation at all), or taking a block for a new value from the free
     * lists. Only when the store has to make room does the write let go of
     * the lock and do it the slow way below, holding nothing while it evicts.
     */
    if (cond == KV_SET_XX)
    {
        e = kv_find(key, true);
        found = (e != NULL);
        if (!found)
            return false;
    }
    else
        e = kvh_find_or_insert(kv_index, &key->hash, &found, KVH_INSERT_NO_OOM);

    if (e != NULL && (!found || kv_entry_is(e, key)))
    {
        now = GetCurrentTimestamp();
        if (found &&
            ((cond == KV_SET_NX && !kv_expired(e, now)) ||
             (cond == KV_SET_XX && kv_expired(e, now))))
        {
            kvh_release_lock(kv_index, e);
            return false;
        }
        if (found && kv_fits(e->vcap, len))
        {
            memcpy(kv_entry_value(e), data, len);
            e->len = (uint32) len;
            e->type = KV_STRING;
            e->version = kv_next_version();
            e->expires_at = expires_at;
            kv_touch(e, now);
            kvh_release_lock(kv_index, e);
            return true;
        }
        newval = kv_raw_alloc(key->len + len, DSA_ALLOC_NO_OOM);
        if (DsaPointerIsValid(newval))
        {
            char       *p = dsa_get_address(kv_dsa, newval);

            memcpy(p, key->data, key->len);
            memcpy(p + key->len, data, len);
            old = kv_store(e, found, newval, key, len, len, KV_STRING, now);
            e->expires_at = expires_at;
            kvh_release_lock(kv_index, e);
            kv_blob_free(old);
            return true;
        }
        /* no memory to hand: drop the entry if we just made it, and make room */
        if (found)
            kvh_release_lock(kv_index, e);
        else
            kvh_delete_entry(kv_index, e);
    }
    else if (e != NULL)
        kvh_release_lock(kv_index, e);  /* another key's hash: kv_insert sorts it out */

    /* The slow way: no room to hand, or another key in the way. */

    /* Copy the key and value into shared memory before taking any lock. */
    newval = kv_alloc_copy(key, data, len);
    now = GetCurrentTimestamp();

    if (cond == KV_SET_XX)
    {
        e = kv_find(key, true);
        found = (e != NULL);
        if (!found || kv_expired(e, now))
        {
            if (found)
                kvh_release_lock(kv_index, e);
            kv_free(newval, key->len + len);
            return false;
        }
    }
    else
    {
        e = kv_insert(key, newval, key->len + len, &found);
        if (cond == KV_SET_NX && found && !kv_expired(e, now))
        {
            kvh_release_lock(kv_index, e);
            kv_free(newval, key->len + len);
            return false;
        }
    }

    old = kv_store(e, found, newval, key, len, len, KV_STRING, now);
    e->expires_at = expires_at;
    kvh_release_lock(kv_index, e);

    kv_blob_free(old);
    return true;
}

/*
 * Read one string key. Returns NULL if it's missing, expired, or (when
 * !strict) not a string. With strict, a non-string is an error.
 */
static text *
kv_get_one(const KVKey *key, bool strict)
{
    KVEntry    *e;
    text       *result;
    TimestampTz now;

    e = kv_find(key, false);
    if (e == NULL)
    {
        kv_count_miss();
        return NULL;
    }
    now = GetCurrentTimestamp();
    if (kv_expired(e, now))
    {
        kvh_release_lock(kv_index, e);
        kv_remove_expired(key);         /* lazy expiry, like Valkey */
        kv_count_miss();
        return NULL;
    }
    if (e->type != KV_STRING)
    {
        kvh_release_lock(kv_index, e);
        if (strict)
            kv_wrongtype();
        kv_count_miss();
        return NULL;
    }
    kv_touch(e, now);
    result = cstring_to_text_with_len(kv_entry_value(e), (int) e->len);
    kvh_release_lock(kv_index, e);
    kv_count_hit();
    return result;
}

/* kv_set(key, value, ttl DEFAULT NULL, nx DEFAULT false, xx DEFAULT false) */
Datum
kv_set(PG_FUNCTION_ARGS)
{
    KVKey       key;
    text       *val;
    TimestampTz expires_at = KV_NEVER;
    bool        nx = !PG_ARGISNULL(3) && PG_GETARG_BOOL(3);
    bool        xx = !PG_ARGISNULL(4) && PG_GETARG_BOOL(4);

    if (PG_ARGISNULL(0) || PG_ARGISNULL(1))
        ereport(ERROR,
                (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
                 errmsg("memkv key and value cannot be null")));
    if (nx && xx)
        ereport(ERROR,
                (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                 errmsg("memkv nx and xx cannot both be true")));

    kv_key(PG_GETARG_TEXT_PP(0), &key);
    val = PG_GETARG_TEXT_PP(1);
    if (!PG_ARGISNULL(2))
        expires_at = kv_expiry(PG_GETARG_DATUM(2));

    PG_RETURN_BOOL(kv_set_one(&key, VARDATA_ANY(val), VARSIZE_ANY_EXHDR(val),
                              expires_at,
                              nx ? KV_SET_NX : xx ? KV_SET_XX : KV_SET_ALWAYS));
}

/* kv_get(key) -> value, or NULL if missing or expired */
Datum
kv_get(PG_FUNCTION_ARGS)
{
    KVKey       key;
    text       *result;

    kv_key(PG_GETARG_TEXT_PP(0), &key);

    result = kv_get_one(&key, true);
    if (result == NULL)
        PG_RETURN_NULL();
    PG_RETURN_TEXT_P(result);
}

/* kv_del(key) -> true if a live key was removed */
Datum
kv_del(PG_FUNCTION_ARGS)
{
    KVKey       key;
    KVEntry    *e;
    KVBlob      val;
    bool        live;

    kv_key(PG_GETARG_TEXT_PP(0), &key);

    e = kv_find(&key, true);
    if (e == NULL)
        PG_RETURN_BOOL(false);
    live = !kv_expired(e, GetCurrentTimestamp());
    val = kv_entry_blob(e);
    kvh_delete_entry(kv_index, e);
    kv_blob_free(val);
    if (!live)
        kv_count(&kv_shared->expired, 1);
    PG_RETURN_BOOL(live);
}

/* kv_exists(key) -> true if the key is live; doesn't count as a use */
Datum
kv_exists(PG_FUNCTION_ARGS)
{
    KVKey       key;
    KVEntry    *e;
    bool        live;

    kv_key(PG_GETARG_TEXT_PP(0), &key);

    e = kv_find(&key, false);
    if (e == NULL)
        PG_RETURN_BOOL(false);
    live = !kv_expired(e, GetCurrentTimestamp());
    kvh_release_lock(kv_index, e);
    if (!live)
        kv_remove_expired(&key);
    PG_RETURN_BOOL(live);
}

pg_noreturn static void
kv_incr_error(bool not_int)
{
    if (not_int)
        ereport(ERROR,
                (errcode(ERRCODE_INVALID_TEXT_REPRESENTATION),
                 errmsg("memkv value is not an integer")));
    ereport(ERROR,
            (errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE),
             errmsg("memkv increment would overflow")));
}

/* kv_incr(key, amount DEFAULT 1) -> new value; keeps an existing TTL */
Datum
kv_incr(PG_FUNCTION_ARGS)
{
    KVKey       key;
    int64       amount = PG_GETARG_INT64(1);
    int64       cur = 0;
    int64       result = 0;
    bool        found;
    bool        live = false;
    bool        not_int = false;
    dsa_pointer newval;
    KVBlob      old;
    KVEntry    *e;
    TimestampTz now;
    Size        len;
    char        digits[KV_INT_BUF];

    kv_key(PG_GETARG_TEXT_PP(0), &key);

    /*
     * The common case is a counter that exists and whose new number fits where
     * the old one was: update it under the entry's own lock, with no
     * allocation. A new counter takes its block from the free lists under that
     * lock too. As in kv_set_one, only making room is done the slow way.
     */
    e = kvh_find_or_insert(kv_index, &key.hash, &found, KVH_INSERT_NO_OOM);
    if (e != NULL && (!found || kv_entry_is(e, &key)))
    {
        now = GetCurrentTimestamp();
        live = found && !kv_expired(e, now);
        if (live)
        {
            if (e->type != KV_STRING)
            {
                kvh_release_lock(kv_index, e);
                kv_wrongtype();
            }
            if (!kv_parse_int64(kv_entry_value(e), e->len, &cur))
                not_int = true;
        }
        if (not_int || pg_add_s64_overflow(cur, amount, &result))
        {
            kvh_release_lock(kv_index, e);  /* live, so not a fresh entry */
            kv_incr_error(not_int);
        }
        len = pg_lltoa(result, digits);
        if (found && len <= e->vcap)
        {
            memcpy(kv_entry_value(e), digits, len);
            e->len = (uint32) len;
            e->type = KV_STRING;
            e->version = kv_next_version();
            if (!live)
                e->expires_at = KV_NEVER;   /* expired counts as missing */
            kv_touch(e, now);
            kvh_release_lock(kv_index, e);
            PG_RETURN_INT64(result);
        }
        newval = kv_raw_alloc(key.len + KV_INT_BUF, DSA_ALLOC_NO_OOM);
        if (DsaPointerIsValid(newval))
        {
            char       *p = dsa_get_address(kv_dsa, newval);

            memcpy(p, key.data, key.len);
            memcpy(p + key.len, digits, len);
            old = kv_store(e, found, newval, &key, len, KV_INT_BUF, KV_STRING, now);
            if (!live)
                e->expires_at = KV_NEVER;   /* new, or expired counts as missing */
            kvh_release_lock(kv_index, e);
            kv_blob_free(old);
            PG_RETURN_INT64(result);
        }
        if (found)
            kvh_release_lock(kv_index, e);
        else
            kvh_delete_entry(kv_index, e);
        live = false;
        not_int = false;
        cur = 0;
    }
    else if (e != NULL)
        kvh_release_lock(kv_index, e);  /* another key's hash: kv_insert sorts it out */

    /* A new counter, or a number that has outgrown its space. */

    /* Allocate before locking; any int64 fits in KV_INT_BUF bytes. */
    newval = kv_alloc_blob(&key, KV_INT_BUF);

    e = kv_insert(&key, newval, key.len + KV_INT_BUF, &found);
    now = GetCurrentTimestamp();
    if (found && !kv_expired(e, now))
    {
        live = true;
        if (e->type != KV_STRING)
        {
            kvh_release_lock(kv_index, e);
            kv_free(newval, key.len + KV_INT_BUF);
            kv_wrongtype();
        }
        if (!kv_parse_int64(kv_entry_value(e), e->len, &cur))
            not_int = true;
    }

    if (not_int || pg_add_s64_overflow(cur, amount, &result))
    {
        /* Leave the stored value alone; report after unlocking. */
        kvh_release_lock(kv_index, e);
        kv_free(newval, key.len + KV_INT_BUF);
        kv_incr_error(not_int);
    }

    len = pg_lltoa(result, (char *) dsa_get_address(kv_dsa, newval) + key.len);
    old = kv_store(e, found, newval, &key, len, KV_INT_BUF, KV_STRING, now);
    if (!live)
        e->expires_at = KV_NEVER;       /* new, or expired counts as missing */
    kvh_release_lock(kv_index, e);

    kv_blob_free(old);
    PG_RETURN_INT64(result);
}

/* kv_expire(key, ttl) -> true if the key exists and now has this TTL */
Datum
kv_expire(PG_FUNCTION_ARGS)
{
    KVKey       key;
    TimestampTz at;
    TimestampTz now;
    KVEntry    *e;
    bool        ok;

    kv_key(PG_GETARG_TEXT_PP(0), &key);
    at = kv_expiry(PG_GETARG_DATUM(1));

    e = kv_find(&key, true);
    if (e == NULL)
        PG_RETURN_BOOL(false);
    now = GetCurrentTimestamp();
    ok = !kv_expired(e, now);
    if (ok)
    {
        e->expires_at = at;
        kv_touch(e, now);
    }
    kvh_release_lock(kv_index, e);
    PG_RETURN_BOOL(ok);
}

/* kv_ttl(key) -> time left, 'infinity' if no TTL, NULL if missing */
Datum
kv_ttl(PG_FUNCTION_ARGS)
{
    KVKey       key;
    KVEntry    *e;
    TimestampTz now;
    TimestampTz at;
    Interval   *result;

    kv_key(PG_GETARG_TEXT_PP(0), &key);

    e = kv_find(&key, false);
    if (e == NULL)
        PG_RETURN_NULL();
    now = GetCurrentTimestamp();
    at = e->expires_at;
    kvh_release_lock(kv_index, e);
    if (at <= now)
    {
        kv_remove_expired(&key);
        PG_RETURN_NULL();
    }

    result = (Interval *) palloc0(sizeof(Interval));
    if (at == KV_NEVER)
        INTERVAL_NOEND(result);
    else
        result->time = at - now;        /* microseconds */
    PG_RETURN_INTERVAL_P(result);
}

/* kv_persist(key) -> true if the key had a TTL and now doesn't */
Datum
kv_persist(PG_FUNCTION_ARGS)
{
    KVKey       key;
    KVEntry    *e;
    TimestampTz now;
    bool        ok;

    kv_key(PG_GETARG_TEXT_PP(0), &key);

    e = kv_find(&key, true);
    if (e == NULL)
        PG_RETURN_BOOL(false);
    now = GetCurrentTimestamp();
    ok = !kv_expired(e, now) && e->expires_at != KV_NEVER;
    if (ok)
    {
        e->expires_at = KV_NEVER;
        kv_touch(e, now);
    }
    kvh_release_lock(kv_index, e);
    PG_RETURN_BOOL(ok);
}

/* Unpack a 1-D text[] with no NULL elements. */
static int
kv_text_array(ArrayType *arr, const char *what, Datum **elems)
{
    bool       *nulls;
    int         n;
    int         i;

    if (ARR_NDIM(arr) > 1)
        ereport(ERROR,
                (errcode(ERRCODE_ARRAY_SUBSCRIPT_ERROR),
                 errmsg("memkv %s must be a one-dimensional array", what)));
    deconstruct_array_builtin(arr, TEXTOID, elems, &nulls, &n);
    for (i = 0; i < n; i++)
        if (nulls[i])
            ereport(ERROR,
                    (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
                     errmsg("memkv %s cannot contain nulls", what)));
    return n;
}

/* kv_mget(keys text[]) -> text[] of values, NULL where missing */
Datum
kv_mget(PG_FUNCTION_ARGS)
{
    Datum      *keys;
    Datum      *vals;
    bool       *nulls;
    int         n;
    int         i;
    int         dims[1];
    int         lbs[1] = {1};
    KVKey       key;

    n = kv_text_array(PG_GETARG_ARRAYTYPE_P(0), "keys", &keys);
    if (n == 0)
        PG_RETURN_ARRAYTYPE_P(construct_empty_array(TEXTOID));
    kv_attach();

    vals = palloc(sizeof(Datum) * n);
    nulls = palloc(sizeof(bool) * n);
    for (i = 0; i < n; i++)
    {
        text       *v;

        kv_key(DatumGetTextPP(keys[i]), &key);
        v = kv_get_one(&key, false);
        nulls[i] = (v == NULL);
        vals[i] = v ? PointerGetDatum(v) : (Datum) 0;
    }
    dims[0] = n;
    PG_RETURN_ARRAYTYPE_P(construct_md_array(vals, nulls, 1, dims, lbs,
                                             TEXTOID, -1, false, TYPALIGN_INT));
}

/*
 * kv_mset(keys text[], values text[], ttl DEFAULT NULL)
 * Sets each pair in turn; other sessions may see some pairs before others.
 */
Datum
kv_mset(PG_FUNCTION_ARGS)
{
    Datum      *keys;
    Datum      *vals;
    int         nkeys;
    int         nvals;
    int         i;
    TimestampTz expires_at = KV_NEVER;
    KVKey       key;

    if (PG_ARGISNULL(0) || PG_ARGISNULL(1))
        ereport(ERROR,
                (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
                 errmsg("memkv keys and values cannot be null")));
    nkeys = kv_text_array(PG_GETARG_ARRAYTYPE_P(0), "keys", &keys);
    nvals = kv_text_array(PG_GETARG_ARRAYTYPE_P(1), "values", &vals);
    if (nkeys != nvals)
        ereport(ERROR,
                (errcode(ERRCODE_ARRAY_SUBSCRIPT_ERROR),
                 errmsg("memkv keys and values must have the same length")));
    if (!PG_ARGISNULL(2))
        expires_at = kv_expiry(PG_GETARG_DATUM(2));

    for (i = 0; i < nkeys; i++)
    {
        text       *v = DatumGetTextPP(vals[i]);

        kv_key(DatumGetTextPP(keys[i]), &key);
        kv_set_one(&key, VARDATA_ANY(v), VARSIZE_ANY_EXHDR(v), expires_at,
                   KV_SET_ALWAYS);
    }
    PG_RETURN_VOID();
}
