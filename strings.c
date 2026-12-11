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
#include "mb/pg_wchar.h"
#include "utils/array.h"
#include "utils/builtins.h"
#include "utils/fmgrprotos.h"
#include "utils/jsonb.h"

PG_FUNCTION_INFO_V1(kv_set);
PG_FUNCTION_INFO_V1(kv_set_bytea);
PG_FUNCTION_INFO_V1(kv_set_jsonb);
PG_FUNCTION_INFO_V1(kv_get);
PG_FUNCTION_INFO_V1(kv_get_bytea);
PG_FUNCTION_INFO_V1(kv_get_jsonb);
PG_FUNCTION_INFO_V1(kv_del);
PG_FUNCTION_INFO_V1(kv_exists);
PG_FUNCTION_INFO_V1(kv_incr);
PG_FUNCTION_INFO_V1(kv_expire);
PG_FUNCTION_INFO_V1(kv_ttl);
PG_FUNCTION_INFO_V1(kv_persist);
PG_FUNCTION_INFO_V1(kv_mget);
PG_FUNCTION_INFO_V1(kv_mset);
PG_FUNCTION_INFO_V1(kv_mset_bytea);
PG_FUNCTION_INFO_V1(kv_mset_jsonb);
PG_FUNCTION_INFO_V1(kv_setnx);
PG_FUNCTION_INFO_V1(kv_setnx_bytea);
PG_FUNCTION_INFO_V1(kv_setnx_jsonb);
PG_FUNCTION_INFO_V1(kv_setex);
PG_FUNCTION_INFO_V1(kv_setex_bytea);
PG_FUNCTION_INFO_V1(kv_setex_jsonb);
PG_FUNCTION_INFO_V1(kv_decr);
PG_FUNCTION_INFO_V1(kv_del_many);
PG_FUNCTION_INFO_V1(kv_exists_many);
PG_FUNCTION_INFO_V1(kv_touch_many);
PG_FUNCTION_INFO_V1(kv_touch_one);
PG_FUNCTION_INFO_V1(kv_type);
PG_FUNCTION_INFO_V1(kv_strlen);
PG_FUNCTION_INFO_V1(kv_idle_time);
PG_FUNCTION_INFO_V1(kv_expire_at);
PG_FUNCTION_INFO_V1(kv_expire_time);
PG_FUNCTION_INFO_V1(kv_getdel);
PG_FUNCTION_INFO_V1(kv_getex);
PG_FUNCTION_INFO_V1(kv_getset);

/* ---------------------------------------------------------------------
 * Strings
 * ---------------------------------------------------------------------
 */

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

/*
 * Set one string key to len bytes of data, stored as fmt. Returns false if
 * cond stopped the write. prealloc, if valid, is an allocation of the key and
 * value already made (by kv_alloc_copy, before a commit) for this to use or
 * free: either way it is this function's from here on, error or not.
 */
bool
kv_set_one(const KVKey *key, const char *data, Size len, KVFormat fmt,
           TimestampTz expires_at, KVSetCond cond, dsa_pointer prealloc)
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
        {
            if (DsaPointerIsValid(prealloc))
                kv_free(prealloc, KV_BLOB_LEN(key, len));
            return false;
        }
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
            if (DsaPointerIsValid(prealloc))
                kv_free(prealloc, KV_BLOB_LEN(key, len));
            return false;
        }
        if (found && kv_fits(e->vcap, len))
        {
            memcpy(kv_entry_value(e), data, len);
            e->len = (uint32) len;
            e->type = KV_STRING;
            e->fmt = (uint8) fmt;
            e->version = kv_next_version();
            e->expires_at = expires_at;
            kv_touch(e, now);
            kvh_release_lock(kv_index, e);
            if (DsaPointerIsValid(prealloc))
                kv_free(prealloc, KV_BLOB_LEN(key, len));
            return true;
        }
        if (DsaPointerIsValid(prealloc))
        {
            newval = prealloc;          /* already holds the key and value */
            prealloc = InvalidDsaPointer;
        }
        else if (KV_BLOB_LEN(key, len) <= KV_SMALL_ALLOC)
        {
            /*
             * Only a small block is taken under the lock: a large one could
             * fail with an error, not just come back empty, and is the slow
             * path's to check and make room for.
             */
            newval = kv_raw_alloc(KV_BLOB_LEN(key, len), DSA_ALLOC_NO_OOM);
            if (DsaPointerIsValid(newval))
                memcpy(kv_blob_init(dsa_get_address(kv_dsa, newval), key), data, len);
        }
        else
            newval = InvalidDsaPointer;
        if (DsaPointerIsValid(newval))
        {
            old = kv_store(e, found, newval, key, len, len, KV_STRING, fmt, now);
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
    newval = DsaPointerIsValid(prealloc) ? prealloc : kv_alloc_copy(key, data, len);
    now = GetCurrentTimestamp();

    if (cond == KV_SET_XX)
    {
        e = kv_find(key, true);
        found = (e != NULL);
        if (!found || kv_expired(e, now))
        {
            if (found)
                kvh_release_lock(kv_index, e);
            kv_free(newval, KV_BLOB_LEN(key, len));
            return false;
        }
    }
    else
    {
        e = kv_insert(key, newval, KV_BLOB_LEN(key, len), &found);
        if (cond == KV_SET_NX && found && !kv_expired(e, now))
        {
            kvh_release_lock(kv_index, e);
            kv_free(newval, KV_BLOB_LEN(key, len));
            return false;
        }
    }

    old = kv_store(e, found, newval, key, len, len, KV_STRING, fmt, now);
    e->expires_at = expires_at;
    kvh_release_lock(kv_index, e);

    kv_blob_free(old);
    return true;
}

/*
 * Copy one string value out: its bytes in a fresh varlena (with a 4-byte
 * header, so jsonb can be read straight from it), and what it was stored as.
 * Returns NULL if the key is missing, expired, or (when !strict) not a
 * string. With strict, a non-string is an error.
 */
static struct varlena *
kv_get_value(const KVKey *key, bool strict, KVFormat *fmt)
{
    KVEntry    *e;
    struct varlena *result;
    TimestampTz now;
    KVView      view;

    /* a key this transaction has written reads as it will be at commit */
    if (kv_tx_lookup(key, &view))
    {
        if (!view.exists)
            return NULL;
        if (view.type != KV_STRING)
        {
            if (strict)
                kv_wrongtype();
            return NULL;
        }
        *fmt = (KVFormat) view.fmt;
        result = (struct varlena *) palloc(VARHDRSZ + view.len);
        SET_VARSIZE(result, VARHDRSZ + view.len);
        memcpy(VARDATA(result), view.data, view.len);
        return result;
    }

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
    *fmt = (KVFormat) e->fmt;
    result = (struct varlena *) palloc(VARHDRSZ + e->len);
    SET_VARSIZE(result, VARHDRSZ + e->len);
    memcpy(VARDATA(result), kv_entry_value(e), e->len);
    kvh_release_lock(kv_index, e);
    kv_count_hit();
    return result;
}

/*
 * A string value as text. A bytea value has to be valid in the database's
 * encoding: if it isn't, that's an error when strict, and NULL otherwise.
 * jsonb is printed.
 */
static text *
kv_as_text(struct varlena *v, KVFormat fmt, bool strict)
{
    switch (fmt)
    {
        case KV_FMT_TEXT:
            return (text *) v;
        case KV_FMT_BYTEA:
            if (!pg_verify_mbstr(GetDatabaseEncoding(), VARDATA(v),
                                 VARSIZE(v) - VARHDRSZ, !strict))
                return NULL;
            return (text *) v;
        case KV_FMT_JSONB:
            return cstring_to_text(JsonbToCString(NULL, &((Jsonb *) v)->root,
                                                  VARSIZE(v)));
    }
    return (text *) v;
}

/* A string value as bytea: its bytes, or for jsonb the bytes of its text. */
static bytea *
kv_as_bytea(struct varlena *v, KVFormat fmt)
{
    if (fmt == KV_FMT_JSONB)
        return (bytea *) kv_as_text(v, fmt, true);
    return (bytea *) v;
}

/*
 * A string value as jsonb: as it was stored, or text (and bytea valid in the
 * database's encoding) parsed as JSON, which may raise an error.
 */
static Jsonb *
kv_as_jsonb(struct varlena *v, KVFormat fmt)
{
    if (fmt == KV_FMT_JSONB)
        return (Jsonb *) v;
    return DatumGetJsonbP(DirectFunctionCall1(jsonb_in,
                                              CStringGetDatum(text_to_cstring(kv_as_text(v, fmt, true)))));
}

/* A key's value as text: NULL if missing; errors as get() does. */
text *
kv_get_text_value(const KVKey *key)
{
    KVFormat    fmt;
    struct varlena *v = kv_get_value(key, true, &fmt);

    return v ? kv_as_text(v, fmt, true) : NULL;
}

/* The same as jsonb (a Jsonb), as get_jsonb() reads it. */
struct varlena *
kv_get_jsonb_value(const KVKey *key)
{
    KVFormat    fmt;
    struct varlena *v = kv_get_value(key, true, &fmt);

    return v ? (struct varlena *) kv_as_jsonb(v, fmt) : NULL;
}

/* A key's value as text, or NULL if it is missing or isn't text: as mget(). */
text *
kv_get_text_lenient(const KVKey *key)
{
    KVFormat    fmt;
    struct varlena *v = kv_get_value(key, false, &fmt);

    return v ? kv_as_text(v, fmt, false) : NULL;
}

/*
 * Set a key to a value given as a datum of the type fmt names (text, bytea or
 * jsonb), now or at commit. Returns false if cond stopped the write.
 */
static bool
kv_set_datum(text *k, Datum value, KVFormat fmt, TimestampTz expires_at,
             KVSetCond cond)
{
    KVKey       key;
    struct varlena *val;
    const char *data;
    Size        len;

    kv_key(k, &key);
    if (fmt == KV_FMT_JSONB)
    {
        /* jsonb is kept in its binary form, which needs a 4-byte header */
        val = (struct varlena *) DatumGetJsonbP(value);
        data = VARDATA(val);
        len = VARSIZE(val) - VARHDRSZ;
    }
    else
    {
        val = PG_DETOAST_DATUM_PACKED(value);
        data = VARDATA_ANY(val);
        len = VARSIZE_ANY_EXHDR(val);
    }
    if (kv_tx_enabled())
        return kv_tx_set(&key, data, len, fmt, expires_at, cond);
    return kv_set_one(&key, data, len, fmt, expires_at, cond, InvalidDsaPointer);
}

/*
 * set(key, value, ttl DEFAULT NULL, nx DEFAULT false, xx DEFAULT false), for
 * a value of text, bytea or jsonb.
 */
static Datum
kv_set_common(FunctionCallInfo fcinfo, KVFormat fmt)
{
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
    if (!PG_ARGISNULL(2))
        expires_at = kv_expiry(PG_GETARG_DATUM(2));

    PG_RETURN_BOOL(kv_set_datum(PG_GETARG_TEXT_PP(0), PG_GETARG_DATUM(1), fmt,
                                expires_at,
                                nx ? KV_SET_NX : xx ? KV_SET_XX : KV_SET_ALWAYS));
}

Datum
kv_set(PG_FUNCTION_ARGS)
{
    return kv_set_common(fcinfo, KV_FMT_TEXT);
}

Datum
kv_set_bytea(PG_FUNCTION_ARGS)
{
    return kv_set_common(fcinfo, KV_FMT_BYTEA);
}

Datum
kv_set_jsonb(PG_FUNCTION_ARGS)
{
    return kv_set_common(fcinfo, KV_FMT_JSONB);
}

/* get(key) -> the value as text, or NULL if missing or expired */
Datum
kv_get(PG_FUNCTION_ARGS)
{
    KVKey       key;
    struct varlena *v;
    KVFormat    fmt;

    kv_key(PG_GETARG_TEXT_PP(0), &key);
    v = kv_get_value(&key, true, &fmt);
    if (v == NULL)
        PG_RETURN_NULL();
    PG_RETURN_TEXT_P(kv_as_text(v, fmt, true));
}

/* get_bytea(key) -> the value's bytes, or NULL */
Datum
kv_get_bytea(PG_FUNCTION_ARGS)
{
    KVKey       key;
    struct varlena *v;
    KVFormat    fmt;

    kv_key(PG_GETARG_TEXT_PP(0), &key);
    v = kv_get_value(&key, true, &fmt);
    if (v == NULL)
        PG_RETURN_NULL();
    PG_RETURN_BYTEA_P(kv_as_bytea(v, fmt));
}

/* get_jsonb(key) -> the value as jsonb, or NULL */
Datum
kv_get_jsonb(PG_FUNCTION_ARGS)
{
    KVKey       key;
    struct varlena *v;
    KVFormat    fmt;

    kv_key(PG_GETARG_TEXT_PP(0), &key);
    v = kv_get_value(&key, true, &fmt);
    if (v == NULL)
        PG_RETURN_NULL();
    PG_RETURN_JSONB_P(kv_as_jsonb(v, fmt));
}

/* Delete a key; true if it was live. */
bool
kv_del_one(const KVKey *key)
{
    KVEntry    *e;
    KVBlob      val;
    bool        live;

    e = kv_find(key, true);
    if (e == NULL)
        return false;
    live = !kv_expired(e, GetCurrentTimestamp());
    val = kv_entry_blob(e);
    kvh_delete_entry(kv_index, e);
    kv_blob_free(val);
    if (!live)
        kv_count(&kv_shared->expired, 1);
    return live;
}

/* del(key) -> true if a live key was removed */
Datum
kv_del(PG_FUNCTION_ARGS)
{
    KVKey       key;

    kv_key(PG_GETARG_TEXT_PP(0), &key);
    if (kv_tx_enabled())
        PG_RETURN_BOOL(kv_tx_del(&key));
    PG_RETURN_BOOL(kv_del_one(&key));
}

/* Is the key live, as this session sees it? Doesn't count as a use. */
static bool
kv_exists_key(const KVKey *key)
{
    KVEntry    *e;
    bool        live;
    KVView      view;

    if (kv_tx_lookup(key, &view))
        return view.exists;

    e = kv_find(key, false);
    if (e == NULL)
        return false;
    live = !kv_expired(e, GetCurrentTimestamp());
    kvh_release_lock(kv_index, e);
    if (!live)
        kv_remove_expired(key);
    return live;
}

/* exists(key) -> true if the key is live; doesn't count as a use */
Datum
kv_exists(PG_FUNCTION_ARGS)
{
    KVKey       key;

    kv_key(PG_GETARG_TEXT_PP(0), &key);
    PG_RETURN_BOOL(kv_exists_key(&key));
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

/* Add amount to a counter, making it if need be; returns the new value. */
int64
kv_incr_one(const KVKey *key_in, int64 amount)
{
    KVKey       key = *key_in;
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
            if (e->type != KV_STRING || e->fmt == KV_FMT_JSONB)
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
            e->fmt = KV_FMT_TEXT;
            e->version = kv_next_version();
            if (!live)
                e->expires_at = KV_NEVER;   /* expired counts as missing */
            kv_touch(e, now);
            kvh_release_lock(kv_index, e);
            return result;
        }
        newval = KV_BLOB_LEN(&key, KV_INT_BUF) <= KV_SMALL_ALLOC ?
            kv_raw_alloc(KV_BLOB_LEN(&key, KV_INT_BUF), DSA_ALLOC_NO_OOM) :
            InvalidDsaPointer;
        if (DsaPointerIsValid(newval))
        {
            memcpy(kv_blob_init(dsa_get_address(kv_dsa, newval), &key), digits, len);
            old = kv_store(e, found, newval, &key, len, KV_INT_BUF, KV_STRING,
                           KV_FMT_TEXT, now);
            if (!live)
                e->expires_at = KV_NEVER;   /* new, or expired counts as missing */
            kvh_release_lock(kv_index, e);
            kv_blob_free(old);
            return result;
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

    e = kv_insert(&key, newval, KV_BLOB_LEN(&key, KV_INT_BUF), &found);
    now = GetCurrentTimestamp();
    if (found && !kv_expired(e, now))
    {
        live = true;
        if (e->type != KV_STRING || e->fmt == KV_FMT_JSONB)
        {
            kvh_release_lock(kv_index, e);
            kv_free(newval, KV_BLOB_LEN(&key, KV_INT_BUF));
            kv_wrongtype();
        }
        if (!kv_parse_int64(kv_entry_value(e), e->len, &cur))
            not_int = true;
    }

    if (not_int || pg_add_s64_overflow(cur, amount, &result))
    {
        /* Leave the stored value alone; report after unlocking. */
        kvh_release_lock(kv_index, e);
        kv_free(newval, KV_BLOB_LEN(&key, KV_INT_BUF));
        kv_incr_error(not_int);
    }

    len = pg_lltoa(result, (char *) dsa_get_address(kv_dsa, newval) +
                   KV_KEY_PREFIX + key.len);
    old = kv_store(e, found, newval, &key, len, KV_INT_BUF, KV_STRING,
                   KV_FMT_TEXT, now);
    if (!live)
        e->expires_at = KV_NEVER;       /* new, or expired counts as missing */
    kvh_release_lock(kv_index, e);

    kv_blob_free(old);
    return result;
}

/* incr(key, amount DEFAULT 1) -> new value; keeps an existing TTL */
Datum
kv_incr(PG_FUNCTION_ARGS)
{
    KVKey       key;
    int64       amount = PG_GETARG_INT64(1);

    kv_key(PG_GETARG_TEXT_PP(0), &key);
    if (kv_tx_enabled())
        PG_RETURN_INT64(kv_tx_incr(&key, amount));
    PG_RETURN_INT64(kv_incr_one(&key, amount));
}

/* Give a live key a new expiry; false if there is none. */
bool
kv_expire_one(const KVKey *key, TimestampTz at)
{
    TimestampTz now;
    KVEntry    *e;
    bool        ok;

    e = kv_find(key, true);
    if (e == NULL)
        return false;
    now = GetCurrentTimestamp();
    ok = !kv_expired(e, now);
    if (ok)
    {
        e->expires_at = at;
        kv_touch(e, now);
    }
    kvh_release_lock(kv_index, e);
    return ok;
}

/*
 * Have a key expire at a time, now or at commit; true if the key exists. A
 * time that has passed deletes the key, as Valkey's EXPIRE and EXPIREAT do.
 */
static bool
kv_expire_key(const KVKey *key, TimestampTz at)
{
    if (at <= GetCurrentTimestamp())
        return kv_tx_enabled() ? kv_tx_del(key) : kv_del_one(key);
    return kv_tx_enabled() ? kv_tx_expire(key, at) : kv_expire_one(key, at);
}

/*
 * expire(key, ttl) -> true if the key exists and now has this TTL. A TTL of
 * zero or less deletes the key.
 */
Datum
kv_expire(PG_FUNCTION_ARGS)
{
    KVKey       key;
    TimestampTz at;

    kv_key(PG_GETARG_TEXT_PP(0), &key);
    at = DatumGetTimestampTz(DirectFunctionCall2(timestamptz_pl_interval,
                                                 TimestampTzGetDatum(GetCurrentTimestamp()),
                                                 PG_GETARG_DATUM(1)));
    PG_RETURN_BOOL(kv_expire_key(&key, at));
}

/* expire_at(key, at) -> the same, with the time given outright */
Datum
kv_expire_at(PG_FUNCTION_ARGS)
{
    KVKey       key;

    kv_key(PG_GETARG_TEXT_PP(0), &key);
    PG_RETURN_BOOL(kv_expire_key(&key, PG_GETARG_TIMESTAMPTZ(1)));
}

/*
 * When a key expires, as this session sees it: KV_NEVER (which is the
 * timestamp 'infinity') with no TTL; false if the key is missing.
 */
static bool
kv_expires_at(const KVKey *key, TimestampTz now, TimestampTz *at)
{
    KVEntry    *e;
    KVView      view;

    if (kv_tx_lookup(key, &view))
    {
        *at = view.expires_at;
        return view.exists;
    }
    e = kv_find(key, false);
    if (e == NULL)
        return false;
    *at = e->expires_at;
    kvh_release_lock(kv_index, e);
    if (*at <= now)
    {
        kv_remove_expired(key);
        return false;
    }
    return true;
}

/* expire_time(key) -> when it expires, 'infinity' if no TTL, NULL if missing */
Datum
kv_expire_time(PG_FUNCTION_ARGS)
{
    KVKey       key;
    TimestampTz at;

    kv_key(PG_GETARG_TEXT_PP(0), &key);
    if (!kv_expires_at(&key, GetCurrentTimestamp(), &at))
        PG_RETURN_NULL();
    PG_RETURN_TIMESTAMPTZ(at);
}

/* ttl(key) -> time left, 'infinity' if no TTL, NULL if missing */
Datum
kv_ttl(PG_FUNCTION_ARGS)
{
    KVKey       key;
    TimestampTz now;
    TimestampTz at;
    Interval   *result;

    kv_key(PG_GETARG_TEXT_PP(0), &key);
    now = GetCurrentTimestamp();
    if (!kv_expires_at(&key, now, &at))
        PG_RETURN_NULL();

    result = (Interval *) palloc0(sizeof(Interval));
    if (at == KV_NEVER)
        INTERVAL_NOEND(result);
    else
        result->time = at - now;        /* microseconds */
    PG_RETURN_INTERVAL_P(result);
}

/* Take a live key's TTL away; true if it had one. */
bool
kv_persist_one(const KVKey *key)
{
    KVEntry    *e;
    TimestampTz now;
    bool        ok;

    e = kv_find(key, true);
    if (e == NULL)
        return false;
    now = GetCurrentTimestamp();
    ok = !kv_expired(e, now) && e->expires_at != KV_NEVER;
    if (ok)
    {
        e->expires_at = KV_NEVER;
        kv_touch(e, now);
    }
    kvh_release_lock(kv_index, e);
    return ok;
}

/* persist(key) -> true if the key had a TTL and now doesn't */
Datum
kv_persist(PG_FUNCTION_ARGS)
{
    KVKey       key;

    kv_key(PG_GETARG_TEXT_PP(0), &key);
    if (kv_tx_enabled())
        PG_RETURN_BOOL(kv_tx_persist(&key));
    PG_RETURN_BOOL(kv_persist_one(&key));
}

/* Unpack a 1-D array of varlenas (text, bytea, jsonb) with no NULL elements. */
int
kv_varlena_array(ArrayType *arr, const char *what, Oid elmtype, Datum **elems)
{
    bool       *nulls;
    int         n;
    int         i;

    if (ARR_NDIM(arr) > 1)
        ereport(ERROR,
                (errcode(ERRCODE_ARRAY_SUBSCRIPT_ERROR),
                 errmsg("memkv %s must be a one-dimensional array", what)));
    deconstruct_array(arr, elmtype, -1, false, TYPALIGN_INT, elems, &nulls, &n);
    for (i = 0; i < n; i++)
        if (nulls[i])
            ereport(ERROR,
                    (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
                     errmsg("memkv %s cannot contain nulls", what)));
    return n;
}

/* mget(keys text[]) -> text[] of values, NULL where missing or not text */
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

    n = kv_varlena_array(PG_GETARG_ARRAYTYPE_P(0), "keys", TEXTOID, &keys);
    if (n == 0)
        PG_RETURN_ARRAYTYPE_P(construct_empty_array(TEXTOID));
    kv_attach();

    vals = palloc(sizeof(Datum) * n);
    nulls = palloc(sizeof(bool) * n);
    for (i = 0; i < n; i++)
    {
        struct varlena *v;
        KVFormat    fmt;
        text       *t = NULL;

        kv_key(DatumGetTextPP(keys[i]), &key);
        v = kv_get_value(&key, false, &fmt);
        if (v != NULL)
            t = kv_as_text(v, fmt, false);
        nulls[i] = (t == NULL);
        vals[i] = t ? PointerGetDatum(t) : (Datum) 0;
    }
    dims[0] = n;
    PG_RETURN_ARRAYTYPE_P(construct_md_array(vals, nulls, 1, dims, lbs,
                                             TEXTOID, -1, false, TYPALIGN_INT));
}

/*
 * mset(keys text[], values text[] | bytea[] | jsonb[], ttl DEFAULT NULL)
 * Sets each pair in turn; other sessions may see some pairs before others.
 */
static Datum
kv_mset_common(FunctionCallInfo fcinfo, KVFormat fmt)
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
    nkeys = kv_varlena_array(PG_GETARG_ARRAYTYPE_P(0), "keys", TEXTOID, &keys);
    nvals = kv_varlena_array(PG_GETARG_ARRAYTYPE_P(1), "values",
                             fmt == KV_FMT_JSONB ? JSONBOID :
                             fmt == KV_FMT_BYTEA ? BYTEAOID : TEXTOID, &vals);
    if (nkeys != nvals)
        ereport(ERROR,
                (errcode(ERRCODE_ARRAY_SUBSCRIPT_ERROR),
                 errmsg("memkv keys and values must have the same length")));
    if (!PG_ARGISNULL(2))
        expires_at = kv_expiry(PG_GETARG_DATUM(2));

    for (i = 0; i < nkeys; i++)
    {
        struct varlena *v;
        const char *data;
        Size        len;

        kv_key(DatumGetTextPP(keys[i]), &key);
        if (fmt == KV_FMT_JSONB)
        {
            v = (struct varlena *) DatumGetJsonbP(vals[i]);
            data = VARDATA(v);
            len = VARSIZE(v) - VARHDRSZ;
        }
        else
        {
            v = PG_DETOAST_DATUM_PACKED(vals[i]);
            data = VARDATA_ANY(v);
            len = VARSIZE_ANY_EXHDR(v);
        }
        if (kv_tx_enabled())
            kv_tx_set(&key, data, len, fmt, expires_at, KV_SET_ALWAYS);
        else
            kv_set_one(&key, data, len, fmt, expires_at, KV_SET_ALWAYS,
                       InvalidDsaPointer);
    }
    PG_RETURN_VOID();
}

Datum
kv_mset(PG_FUNCTION_ARGS)
{
    return kv_mset_common(fcinfo, KV_FMT_TEXT);
}

Datum
kv_mset_bytea(PG_FUNCTION_ARGS)
{
    return kv_mset_common(fcinfo, KV_FMT_BYTEA);
}

Datum
kv_mset_jsonb(PG_FUNCTION_ARGS)
{
    return kv_mset_common(fcinfo, KV_FMT_JSONB);
}

/* ---------------------------------------------------------------------
 * Valkey's other names for set and incr
 * ---------------------------------------------------------------------
 */

/* setnx(key, value) -> true if the key was set: set(..., nx => true) */
Datum
kv_setnx(PG_FUNCTION_ARGS)
{
    PG_RETURN_BOOL(kv_set_datum(PG_GETARG_TEXT_PP(0), PG_GETARG_DATUM(1),
                                KV_FMT_TEXT, KV_NEVER, KV_SET_NX));
}

Datum
kv_setnx_bytea(PG_FUNCTION_ARGS)
{
    PG_RETURN_BOOL(kv_set_datum(PG_GETARG_TEXT_PP(0), PG_GETARG_DATUM(1),
                                KV_FMT_BYTEA, KV_NEVER, KV_SET_NX));
}

Datum
kv_setnx_jsonb(PG_FUNCTION_ARGS)
{
    PG_RETURN_BOOL(kv_set_datum(PG_GETARG_TEXT_PP(0), PG_GETARG_DATUM(1),
                                KV_FMT_JSONB, KV_NEVER, KV_SET_NX));
}

/* setex(key, ttl, value): set with a TTL, in Valkey's argument order */
Datum
kv_setex(PG_FUNCTION_ARGS)
{
    TimestampTz at = kv_expiry(PG_GETARG_DATUM(1));

    kv_set_datum(PG_GETARG_TEXT_PP(0), PG_GETARG_DATUM(2), KV_FMT_TEXT, at,
                 KV_SET_ALWAYS);
    PG_RETURN_VOID();
}

Datum
kv_setex_bytea(PG_FUNCTION_ARGS)
{
    TimestampTz at = kv_expiry(PG_GETARG_DATUM(1));

    kv_set_datum(PG_GETARG_TEXT_PP(0), PG_GETARG_DATUM(2), KV_FMT_BYTEA, at,
                 KV_SET_ALWAYS);
    PG_RETURN_VOID();
}

Datum
kv_setex_jsonb(PG_FUNCTION_ARGS)
{
    TimestampTz at = kv_expiry(PG_GETARG_DATUM(1));

    kv_set_datum(PG_GETARG_TEXT_PP(0), PG_GETARG_DATUM(2), KV_FMT_JSONB, at,
                 KV_SET_ALWAYS);
    PG_RETURN_VOID();
}

/* decr(key, amount DEFAULT 1) -> new value: incr by the amount negated */
Datum
kv_decr(PG_FUNCTION_ARGS)
{
    KVKey       key;
    int64       amount = PG_GETARG_INT64(1);

    if (amount == PG_INT64_MIN)
        kv_incr_error(false);           /* its negation doesn't fit */
    kv_key(PG_GETARG_TEXT_PP(0), &key);
    if (kv_tx_enabled())
        PG_RETURN_INT64(kv_tx_incr(&key, -amount));
    PG_RETURN_INT64(kv_incr_one(&key, -amount));
}

/* ---------------------------------------------------------------------
 * Several keys at once
 * ---------------------------------------------------------------------
 */

/* del(keys text[]) -> how many live keys were removed */
Datum
kv_del_many(PG_FUNCTION_ARGS)
{
    Datum      *keys;
    int         n;
    int         i;
    int64       gone = 0;
    KVKey       key;

    n = kv_varlena_array(PG_GETARG_ARRAYTYPE_P(0), "keys", TEXTOID, &keys);
    for (i = 0; i < n; i++)
    {
        kv_key(DatumGetTextPP(keys[i]), &key);
        if (kv_tx_enabled() ? kv_tx_del(&key) : kv_del_one(&key))
            gone++;
    }
    PG_RETURN_INT64(gone);
}

/* exists(keys text[]) -> how many are live; a key named twice counts twice */
Datum
kv_exists_many(PG_FUNCTION_ARGS)
{
    Datum      *keys;
    int         n;
    int         i;
    int64       live = 0;
    KVKey       key;

    n = kv_varlena_array(PG_GETARG_ARRAYTYPE_P(0), "keys", TEXTOID, &keys);
    for (i = 0; i < n; i++)
    {
        kv_key(DatumGetTextPP(keys[i]), &key);
        if (kv_exists_key(&key))
            live++;
    }
    PG_RETURN_INT64(live);
}

/*
 * Count a key as just used, if it is live (as this session sees it): the
 * opposite of exists(), which leaves a key's place in the LRU alone.
 */
static bool
kv_touch_key(const KVKey *key, TimestampTz now)
{
    KVEntry    *e;
    KVView      view;
    bool        pending = kv_tx_lookup(key, &view);
    bool        live = false;
    bool        expired = false;

    if (pending && !view.exists)
        return false;                   /* deleted in this transaction */
    e = kv_find(key, false);
    if (e != NULL)
    {
        if (kv_expired(e, now))
            expired = true;
        else
        {
            kv_touch(e, now);
            live = true;
        }
        kvh_release_lock(kv_index, e);
        if (expired)
            kv_remove_expired(key);
    }
    return live || pending;
}

/* touch(key) -> true if the key is live; it now counts as just used */
Datum
kv_touch_one(PG_FUNCTION_ARGS)
{
    KVKey       key;

    kv_key(PG_GETARG_TEXT_PP(0), &key);
    PG_RETURN_BOOL(kv_touch_key(&key, GetCurrentTimestamp()));
}

/* touch(keys text[]) -> how many are live, each now counted as just used */
Datum
kv_touch_many(PG_FUNCTION_ARGS)
{
    Datum      *keys;
    int         n;
    int         i;
    int64       live = 0;
    KVKey       key;
    TimestampTz now = GetCurrentTimestamp();

    n = kv_varlena_array(PG_GETARG_ARRAYTYPE_P(0), "keys", TEXTOID, &keys);
    for (i = 0; i < n; i++)
    {
        kv_key(DatumGetTextPP(keys[i]), &key);
        if (kv_touch_key(&key, now))
            live++;
    }
    PG_RETURN_INT64(live);
}

/* ---------------------------------------------------------------------
 * Asking about a key
 * ---------------------------------------------------------------------
 */

/* Valkey's names for the kinds of value, and one of our own for a limiter. */
const char *
kv_type_name(uint8 type)
{
    switch ((KVType) type)
    {
        case KV_STRING:
            return "string";
        case KV_HASH:
            return "hash";
        case KV_BUCKET:
            return "ratelimit";
        case KV_ZSET:
            return "zset";
        case KV_SET:
            return "set";
        case KV_LIST:
            return "list";
    }
    return "unknown";
}

/* type(key) -> what kind of value it holds, NULL if missing; not a use */
Datum
kv_type(PG_FUNCTION_ARGS)
{
    KVKey       key;
    KVEntry    *e;
    KVView      view;
    uint8       type;
    bool        live;

    kv_key(PG_GETARG_TEXT_PP(0), &key);
    if (kv_tx_lookup(&key, &view))
    {
        if (!view.exists)
            PG_RETURN_NULL();
        PG_RETURN_TEXT_P(cstring_to_text(kv_type_name(view.type)));
    }
    e = kv_find(&key, false);
    if (e == NULL)
        PG_RETURN_NULL();
    live = !kv_expired(e, GetCurrentTimestamp());
    type = e->type;
    kvh_release_lock(kv_index, e);
    if (!live)
    {
        kv_remove_expired(&key);
        PG_RETURN_NULL();
    }
    PG_RETURN_TEXT_P(cstring_to_text(kv_type_name(type)));
}

/*
 * strlen(key) -> the length in bytes of what get() returns (for jsonb, of its
 * text), 0 if the key is missing
 */
Datum
kv_strlen(PG_FUNCTION_ARGS)
{
    KVKey       key;
    struct varlena *v;
    KVFormat    fmt;

    kv_key(PG_GETARG_TEXT_PP(0), &key);
    v = kv_get_value(&key, true, &fmt);
    if (v == NULL)
        PG_RETURN_INT64(0);
    if (fmt == KV_FMT_JSONB)
        v = (struct varlena *) kv_as_text(v, fmt, true);
    PG_RETURN_INT64((int64) VARSIZE_ANY_EXHDR(v));
}

/*
 * idle_time(key) -> how long since the key was last used, NULL if missing;
 * asking is not a use. A key this transaction has made, not yet in the store,
 * has been idle for no time.
 */
Datum
kv_idle_time(PG_FUNCTION_ARGS)
{
    KVKey       key;
    KVEntry    *e;
    KVView      view;
    TimestampTz now = GetCurrentTimestamp();
    TimestampTz atime = now;
    bool        pending;
    bool        live = false;
    Interval   *result;

    kv_key(PG_GETARG_TEXT_PP(0), &key);
    pending = kv_tx_lookup(&key, &view);
    if (pending && !view.exists)
        PG_RETURN_NULL();
    e = kv_find(&key, false);
    if (e != NULL)
    {
        live = !kv_expired(e, now);
        if (live)
            atime = kv_atime(e);
        kvh_release_lock(kv_index, e);
        if (!live)
            kv_remove_expired(&key);
    }
    if (!live && !pending)
        PG_RETURN_NULL();

    result = (Interval *) palloc0(sizeof(Interval));
    result->time = Max(now - atime, 0);
    PG_RETURN_INTERVAL_P(result);
}

/* ---------------------------------------------------------------------
 * Read and change in one step: getdel, getex, getset
 *
 * Straight to the store, each is done under the key's exclusive lock, so no
 * other session can read the value in between. With memkv.transactional on,
 * the value is what the transaction sees and the change waits for the commit
 * like any other write.
 * ---------------------------------------------------------------------
 */

/*
 * Copy a locked, live string entry's value out, as kv_get_value does. *bad is
 * set if it is bytea that isn't valid text, which the caller reports (with
 * kv_as_text) once it has let go of the lock and changed nothing. NULL if
 * there is no memory for the copy.
 */
static struct varlena *
kv_copy_locked(KVEntry *e, KVFormat *fmt, bool *bad)
{
    struct varlena *v = palloc_extended(VARHDRSZ + e->len, MCXT_ALLOC_NO_OOM);

    *fmt = (KVFormat) e->fmt;
    *bad = false;
    if (v == NULL)
        return NULL;
    SET_VARSIZE(v, VARHDRSZ + e->len);
    memcpy(VARDATA(v), kv_entry_value(e), e->len);
    if (e->fmt == KV_FMT_BYTEA &&
        !pg_verify_mbstr(GetDatabaseEncoding(), VARDATA(v), e->len, true))
        *bad = true;
    return v;
}

pg_noreturn static void
kv_copy_failed(struct varlena *v, KVFormat fmt)
{
    if (v != NULL)
        (void) kv_as_text(v, fmt, true);    /* raises: bytea that isn't text */
    ereport(ERROR,
            (errcode(ERRCODE_OUT_OF_MEMORY),
             errmsg("out of memory")));
}

/*
 * What getdel and getex do to a key in the store: return its value, and
 * delete it (del), or give it a new expiry (unless at is 0: leave it be).
 */
static struct varlena *
kv_get_and_change(const KVKey *key, bool del, TimestampTz at, KVFormat *fmt)
{
    KVEntry    *e = kv_find(key, true);
    struct varlena *v;
    TimestampTz now;
    bool        bad;

    if (e == NULL)
    {
        kv_count_miss();
        return NULL;
    }
    now = GetCurrentTimestamp();
    if (kv_expired(e, now))
    {
        KVBlob      val = kv_entry_blob(e);

        kvh_delete_entry(kv_index, e);
        kv_blob_free(val);
        kv_count(&kv_shared->expired, 1);
        kv_count_miss();
        return NULL;
    }
    if (e->type != KV_STRING)
    {
        kvh_release_lock(kv_index, e);
        kv_wrongtype();
    }
    v = kv_copy_locked(e, fmt, &bad);
    if (v == NULL || bad)
    {
        kvh_release_lock(kv_index, e);
        kv_copy_failed(v, *fmt);
    }
    if (del)
    {
        KVBlob      val = kv_entry_blob(e);

        kvh_delete_entry(kv_index, e);
        kv_blob_free(val);
    }
    else
    {
        if (at != 0)
            e->expires_at = at;
        kv_touch(e, now);
        kvh_release_lock(kv_index, e);
    }
    kv_count_hit();
    return v;
}

/* getdel(key) -> the value, and the key is deleted */
Datum
kv_getdel(PG_FUNCTION_ARGS)
{
    KVKey       key;
    struct varlena *v;
    KVFormat    fmt;

    kv_key(PG_GETARG_TEXT_PP(0), &key);
    if (kv_tx_enabled())
    {
        v = kv_get_value(&key, true, &fmt);
        if (v != NULL)
        {
            v = (struct varlena *) kv_as_text(v, fmt, true);
            kv_tx_del(&key);
        }
    }
    else
    {
        v = kv_get_and_change(&key, true, 0, &fmt);
        if (v != NULL)
            v = (struct varlena *) kv_as_text(v, fmt, true);
    }
    if (v == NULL)
        PG_RETURN_NULL();
    PG_RETURN_TEXT_P(v);
}

/*
 * getex(key, ttl DEFAULT NULL, persist DEFAULT false) -> the value, with its
 * TTL set to ttl, or taken away with persist; with neither, a plain get
 */
Datum
kv_getex(PG_FUNCTION_ARGS)
{
    KVKey       key;
    struct varlena *v;
    KVFormat    fmt;
    bool        persist = !PG_ARGISNULL(2) && PG_GETARG_BOOL(2);
    TimestampTz at = 0;

    if (PG_ARGISNULL(0))
        ereport(ERROR,
                (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
                 errmsg("memkv key cannot be null")));
    if (persist && !PG_ARGISNULL(1))
        ereport(ERROR,
                (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                 errmsg("memkv getex takes a ttl or persist, not both")));
    if (!PG_ARGISNULL(1))
        at = kv_expiry(PG_GETARG_DATUM(1));
    else if (persist)
        at = KV_NEVER;

    kv_key(PG_GETARG_TEXT_PP(0), &key);
    if (kv_tx_enabled())
    {
        v = kv_get_value(&key, true, &fmt);
        if (v != NULL)
        {
            v = (struct varlena *) kv_as_text(v, fmt, true);
            if (persist)
                kv_tx_persist(&key);
            else if (at != 0)
                kv_tx_expire(&key, at);
        }
    }
    else
    {
        v = kv_get_and_change(&key, false, at, &fmt);
        if (v != NULL)
            v = (struct varlena *) kv_as_text(v, fmt, true);
    }
    if (v == NULL)
        PG_RETURN_NULL();
    PG_RETURN_TEXT_P(v);
}

/*
 * Set a string key in the store and return what it held before (NULL if
 * nothing), under one lock. Unlike kv_set_one this always takes a new
 * allocation, made before the key is locked.
 */
static struct varlena *
kv_swap_one(const KVKey *key, const char *data, Size len, TimestampTz expires_at,
            KVFormat *oldfmt)
{
    dsa_pointer newval = kv_alloc_copy(key, data, len);
    Size        blen = KV_BLOB_LEN(key, len);
    struct varlena *oldv = NULL;
    KVBlob      old;
    KVEntry    *e;
    bool        found;
    TimestampTz now;

    e = kv_insert(key, newval, blen, &found);   /* frees newval if it fails */
    now = GetCurrentTimestamp();
    if (found && !kv_expired(e, now))
    {
        bool        bad;

        if (e->type != KV_STRING)
        {
            kvh_release_lock(kv_index, e);
            kv_free(newval, blen);
            kv_wrongtype();
        }
        oldv = kv_copy_locked(e, oldfmt, &bad);
        if (oldv == NULL || bad)
        {
            kvh_release_lock(kv_index, e);
            kv_free(newval, blen);
            kv_copy_failed(oldv, *oldfmt);
        }
    }
    old = kv_store(e, found, newval, key, len, len, KV_STRING, KV_FMT_TEXT, now);
    e->expires_at = expires_at;
    kvh_release_lock(kv_index, e);
    kv_blob_free(old);
    if (oldv != NULL)
        kv_count_hit();
    else
        kv_count_miss();
    return oldv;
}

/*
 * getset(key, value, ttl DEFAULT NULL) -> the value the key held (NULL if
 * none), which is replaced by this one: Valkey's SET ... GET
 */
Datum
kv_getset(PG_FUNCTION_ARGS)
{
    KVKey       key;
    text       *val;
    struct varlena *v;
    KVFormat    fmt;
    TimestampTz at = KV_NEVER;

    if (PG_ARGISNULL(0) || PG_ARGISNULL(1))
        ereport(ERROR,
                (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
                 errmsg("memkv key and value cannot be null")));
    if (!PG_ARGISNULL(2))
        at = kv_expiry(PG_GETARG_DATUM(2));
    val = PG_GETARG_TEXT_PP(1);

    kv_key(PG_GETARG_TEXT_PP(0), &key);
    if (kv_tx_enabled())
    {
        v = kv_get_value(&key, true, &fmt);
        if (v != NULL)
            v = (struct varlena *) kv_as_text(v, fmt, true);
        kv_tx_set(&key, VARDATA_ANY(val), VARSIZE_ANY_EXHDR(val), KV_FMT_TEXT, at,
                  KV_SET_ALWAYS);
    }
    else
    {
        v = kv_swap_one(&key, VARDATA_ANY(val), VARSIZE_ANY_EXHDR(val), at, &fmt);
        if (v != NULL)
            v = (struct varlena *) kv_as_text(v, fmt, true);
    }
    if (v == NULL)
        PG_RETURN_NULL();
    PG_RETURN_TEXT_P(v);
}
