/*
 * hashes.c - hashes: one compact blob of fields per key
 *
 * Copyright (c) 2026, Bazyl Horsey. PostgreSQL License; see LICENSE.
 */
#include "memkv.h"

#include "catalog/pg_type.h"
#include "funcapi.h"
#include "common/int.h"
#include "lib/stringinfo.h"
#include "utils/builtins.h"
#include "utils/tuplestore.h"

PG_FUNCTION_INFO_V1(kv_hset);
PG_FUNCTION_INFO_V1(kv_hget);
PG_FUNCTION_INFO_V1(kv_hdel);
PG_FUNCTION_INFO_V1(kv_hlen);
PG_FUNCTION_INFO_V1(kv_hincr);
PG_FUNCTION_INFO_V1(kv_hgetall);
PG_FUNCTION_INFO_V1(kv_hset_many);
PG_FUNCTION_INFO_V1(kv_hdel_many);
PG_FUNCTION_INFO_V1(kv_hexists);
PG_FUNCTION_INFO_V1(kv_hstrlen);
PG_FUNCTION_INFO_V1(kv_hmget);
PG_FUNCTION_INFO_V1(kv_hkeys);
PG_FUNCTION_INFO_V1(kv_hvals);

/* ---------------------------------------------------------------------
 * Hashes
 *
 * A hash value is one blob: uint32 field count, then for each field a
 * KVHField header followed by the field bytes and the value bytes. Like
 * Valkey's listpack encoding it's compact and fast for small hashes, but
 * every write rewrites the whole blob, so keep hashes modest in size.
 *
 * Writes are optimistic: read the blob under a shared lock, build the new
 * one in local memory, allocate it with no lock held, then take the
 * exclusive lock and commit only if the entry's version hasn't changed.
 * ---------------------------------------------------------------------
 */

typedef struct KVHField
{
    uint32      flen;
    uint32      vlen;
} KVHField;

#define KV_H_HDR    sizeof(uint32)

uint32
kv_h_count(const char *b, Size len)
{
    uint32      n = 0;

    if (len >= KV_H_HDR)
        memcpy(&n, b, KV_H_HDR);
    return n;
}

/* Step through a hash blob; *pos starts at KV_H_HDR. */
static bool
kv_h_next(const char *b, Size len, Size *pos,
          const char **f, uint32 *flen, const char **v, uint32 *vlen)
{
    KVHField    h;

    if (*pos + sizeof(h) > len)
        return false;
    memcpy(&h, b + *pos, sizeof(h));
    *f = b + *pos + sizeof(h);
    *flen = h.flen;
    *v = *f + h.flen;
    *vlen = h.vlen;
    *pos += sizeof(h) + (Size) h.flen + h.vlen;
    return true;
}

bool
kv_h_lookup(const char *b, Size len, const char *field, uint32 flen,
            const char **v, uint32 *vlen)
{
    Size        pos = KV_H_HDR;
    const char *f;
    uint32      fl;

    while (kv_h_next(b, len, &pos, &f, &fl, v, vlen))
        if (fl == flen && memcmp(f, field, flen) == 0)
            return true;
    return false;
}

static void
kv_h_append(StringInfo buf, const char *f, uint32 flen,
            const char *v, uint32 vlen)
{
    KVHField    h = {flen, vlen};

    appendBinaryStringInfo(buf, (const char *) &h, sizeof(h));
    appendBinaryStringInfo(buf, f, flen);
    appendBinaryStringInfo(buf, v, vlen);
}

/*
 * Build a copy of blob b (may be NULL) with field set to v, or removed if
 * v is NULL. *existed says whether the field was there before.
 */
char *
kv_h_rewrite(const char *b, Size len, const char *field, uint32 flen,
             const char *v, uint32 vlen, Size *newlen, bool *existed)
{
    StringInfoData buf;
    uint32      n = 0;
    Size        pos = KV_H_HDR;
    const char *f;
    const char *ov;
    uint32      fl;
    uint32      ovl;

    *existed = false;
    initStringInfo(&buf);
    appendBinaryStringInfo(&buf, (const char *) &n, KV_H_HDR);
    if (b != NULL)
    {
        while (kv_h_next(b, len, &pos, &f, &fl, &ov, &ovl))
        {
            if (fl == flen && memcmp(f, field, flen) == 0)
            {
                *existed = true;
                continue;
            }
            kv_h_append(&buf, f, fl, ov, ovl);
            n++;
        }
    }
    if (v != NULL)
    {
        kv_h_append(&buf, field, flen, v, vlen);
        n++;
    }
    memcpy(buf.data, &n, KV_H_HDR);
    *newlen = buf.len;
    return buf.data;
}

/*
 * Copy a live hash's blob into local memory. Returns NULL if the key is
 * missing or expired; errors if it isn't a hash. *version gets the
 * entry's version and *present whether any entry (even expired) exists.
 */
static char *
kv_h_snapshot(const KVKey *key, bool touch, Size *len, bool *present,
              uint64 *version)
{
    KVEntry    *e = kv_find(key, false);
    TimestampTz now;
    char       *copy = NULL;
    bool        expired;

    *present = (e != NULL);
    *len = 0;
    if (e == NULL)
        return NULL;
    *version = e->version;
    now = GetCurrentTimestamp();
    expired = kv_expired(e, now);
    if (!expired)
    {
        if (e->type != KV_HASH)
        {
            kvh_release_lock(kv_index, e);
            kv_wrongtype();
        }
        *len = e->len;
        copy = palloc(Max(e->len, 1));
        memcpy(copy, kv_entry_value(e), e->len);
        if (touch)
            kv_touch(e, now);
    }
    kvh_release_lock(kv_index, e);
    if (expired)
        kv_remove_expired(key);
    return copy;
}

/*
 * A hash's blob as this session sees it, for reading: the store's, or, if this
 * transaction has writes pending for the key, what it will be at commit.
 */
static char *
kv_h_read(const KVKey *key, bool touch, Size *len)
{
    KVView      view;
    bool        present;
    uint64      version;

    if (kv_tx_lookup(key, &view))
    {
        *len = 0;
        if (!view.exists)
            return NULL;
        if (view.type != KV_HASH)
            kv_wrongtype();
        *len = view.len;
        return view.data;
    }
    return kv_h_snapshot(key, touch, len, &present, &version);
}

static uint32
kv_field_len(text *t)
{
    Size        len = VARSIZE_ANY_EXHDR(t);

    /* text is under 1GB, so this always fits; keep the check honest */
    if (len > PG_UINT32_MAX)
        ereport(ERROR,
                (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
                 errmsg("memkv hash field or value is too long")));
    return (uint32) len;
}

/*
 * Put a hash's new blob (nb, built from a snapshot of the key) in the store,
 * or delete the key if the blob has no fields left; had_old, present and
 * version are what the snapshot saw. The blob's memory is allocated with no
 * lock held. Returns false, with nothing changed, if the key has been written
 * since the snapshot: the caller takes a new one and tries again.
 */
static bool
kv_h_commit(const KVKey *key, const char *nb, Size nlen, bool had_old,
            bool present, uint64 version)
{
    dsa_pointer np = InvalidDsaPointer;
    KVEntry    *e;
    bool        found;
    TimestampTz now;

    if (kv_h_count(nb, nlen) > 0)
    {
        np = kv_alloc_copy(key, nb, nlen);
        e = kv_insert(key, np, KV_BLOB_LEN(key, nlen), &found);
    }
    else
    {
        e = kv_find(key, true);
        found = (e != NULL);
    }
    now = GetCurrentTimestamp();

    if (found != present ||
        (found && e->version != version) ||
        (found && had_old && kv_expired(e, now)))
    {
        /* Someone changed the key since our snapshot. */
        if (e != NULL && !found)
            kvh_delete_entry(kv_index, e);    /* our fresh insert */
        else if (e != NULL)
            kvh_release_lock(kv_index, e);
        if (DsaPointerIsValid(np))
            kv_free(np, KV_BLOB_LEN(key, nlen));
        return false;
    }

    if (!DsaPointerIsValid(np))
    {
        /* Last field removed: drop the key (there if it had fields to lose). */
        if (e != NULL)
        {
            KVBlob      val = kv_entry_blob(e);

            kvh_delete_entry(kv_index, e);
            kv_blob_free(val);
        }
    }
    else
    {
        KVBlob      oldval = kv_store(e, found, np, key, nlen, nlen, KV_HASH,
                                      KV_FMT_TEXT, now);

        if (!had_old)
            e->expires_at = KV_NEVER;   /* new, or replacing an expired key */
        kvh_release_lock(kv_index, e);
        kv_blob_free(oldval);
    }
    return true;
}

/*
 * Change one field of a hash, creating the key if needed and deleting it
 * when its last field goes. SET returns true if the field is new, DEL true
 * if it existed, INCR true (with the new value in *incr_result).
 */
bool
kv_h_write(const KVKey *key, KVHashOp op, const char *field, uint32 flen,
           const char *v, uint32 vlen, int64 amount, int64 *incr_result)
{
    for (;;)
    {
        Size        oldlen;
        bool        present;
        uint64      version = 0;
        char       *old;
        char       *nb;
        Size        nlen;
        bool        existed;
        char        numbuf[KV_INT_BUF];

        old = kv_h_snapshot(key, false, &oldlen, &present, &version);

        if (op == KV_H_DEL && old == NULL)
            return false;
        if (op == KV_H_INCR)
        {
            const char *cv;
            uint32      cvl;
            int64       cur = 0;

            if (old != NULL && kv_h_lookup(old, oldlen, field, flen, &cv, &cvl) &&
                !kv_parse_int64(cv, cvl, &cur))
                ereport(ERROR,
                        (errcode(ERRCODE_INVALID_TEXT_REPRESENTATION),
                         errmsg("memkv hash field value is not an integer")));
            if (pg_add_s64_overflow(cur, amount, incr_result))
                ereport(ERROR,
                        (errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE),
                         errmsg("memkv increment would overflow")));
            vlen = pg_lltoa(*incr_result, numbuf);
            v = numbuf;
        }

        nb = kv_h_rewrite(old, oldlen, field, flen,
                          op == KV_H_DEL ? NULL : v, vlen, &nlen, &existed);
        if (op == KV_H_DEL && !existed)
            return false;

        if (kv_h_commit(key, nb, nlen, old != NULL, present, version))
            return op == KV_H_SET ? !existed : true;

        pfree(nb);
        if (old)
            pfree(old);
        CHECK_FOR_INTERRUPTS();
    }
}

/*
 * Set (vals given) or delete (vals NULL) several fields of a hash with one
 * write to the store: the new blob is built here from one snapshot, however
 * many fields there are, where a kv_h_write for each would copy the hash
 * into the store once per field. Returns how many fields were new (set) or
 * were there (delete).
 */
static int64
kv_h_write_many(const KVKey *key, int n, text **fields, text **vals)
{
    bool        del = (vals == NULL);

    if (n == 0)
        return 0;
    for (;;)
    {
        Size        oldlen;
        bool        present;
        uint64      version = 0;
        char       *old;
        char       *cur;
        Size        curlen;
        int64       count = 0;
        int         i;

        old = kv_h_snapshot(key, false, &oldlen, &present, &version);
        if (del && old == NULL)
            return 0;
        cur = old;
        curlen = oldlen;
        for (i = 0; i < n; i++)
        {
            char       *nb;
            Size        nlen;
            bool        existed;

            nb = kv_h_rewrite(cur, curlen,
                              VARDATA_ANY(fields[i]), kv_field_len(fields[i]),
                              del ? NULL : VARDATA_ANY(vals[i]),
                              del ? 0 : kv_field_len(vals[i]), &nlen, &existed);
            if (existed == del)
                count++;
            if (cur != old)
                pfree(cur);
            cur = nb;
            curlen = nlen;
        }
        if (del && count == 0)
            return 0;                   /* none of them was there */

        if (kv_h_commit(key, cur, curlen, old != NULL, present, version))
            return count;

        pfree(cur);
        if (old)
            pfree(old);
        CHECK_FOR_INTERRUPTS();
    }
}

/* kv_hset(key, field, value) -> true if the field is new */
Datum
kv_hset(PG_FUNCTION_ARGS)
{
    KVKey       key;
    text       *field = PG_GETARG_TEXT_PP(1);
    text       *val = PG_GETARG_TEXT_PP(2);

    kv_key(PG_GETARG_TEXT_PP(0), &key);
    if (kv_tx_enabled())
        PG_RETURN_BOOL(kv_tx_hwrite(&key, KV_H_SET,
                                    VARDATA_ANY(field), kv_field_len(field),
                                    VARDATA_ANY(val), kv_field_len(val), 0, NULL));
    PG_RETURN_BOOL(kv_h_write(&key, KV_H_SET,
                              VARDATA_ANY(field), kv_field_len(field),
                              VARDATA_ANY(val), kv_field_len(val), 0, NULL));
}

/* kv_hget(key, field) -> value, or NULL */
Datum
kv_hget(PG_FUNCTION_ARGS)
{
    KVKey       key;
    text       *field = PG_GETARG_TEXT_PP(1);
    char       *b;
    Size        len;
    const char *v;
    uint32      vlen;

    kv_key(PG_GETARG_TEXT_PP(0), &key);

    b = kv_h_read(&key, true, &len);
    if (b == NULL ||
        !kv_h_lookup(b, len, VARDATA_ANY(field), kv_field_len(field), &v, &vlen))
    {
        kv_count_miss();
        PG_RETURN_NULL();
    }
    kv_count_hit();
    PG_RETURN_TEXT_P(cstring_to_text_with_len(v, (int) vlen));
}

/* kv_hdel(key, field) -> true if the field was removed */
Datum
kv_hdel(PG_FUNCTION_ARGS)
{
    KVKey       key;
    text       *field = PG_GETARG_TEXT_PP(1);

    kv_key(PG_GETARG_TEXT_PP(0), &key);
    if (kv_tx_enabled())
        PG_RETURN_BOOL(kv_tx_hwrite(&key, KV_H_DEL,
                                    VARDATA_ANY(field), kv_field_len(field),
                                    NULL, 0, 0, NULL));
    PG_RETURN_BOOL(kv_h_write(&key, KV_H_DEL,
                              VARDATA_ANY(field), kv_field_len(field),
                              NULL, 0, 0, NULL));
}

/* kv_hlen(key) -> number of fields, 0 if missing */
Datum
kv_hlen(PG_FUNCTION_ARGS)
{
    KVKey       key;
    char       *b;
    Size        len;

    kv_key(PG_GETARG_TEXT_PP(0), &key);

    b = kv_h_read(&key, false, &len);
    PG_RETURN_INT64(b == NULL ? 0 : (int64) kv_h_count(b, len));
}

/* kv_hincr(key, field, amount DEFAULT 1) -> new value */
Datum
kv_hincr(PG_FUNCTION_ARGS)
{
    KVKey       key;
    text       *field = PG_GETARG_TEXT_PP(1);
    int64       amount = PG_GETARG_INT64(2);
    int64       result = 0;

    kv_key(PG_GETARG_TEXT_PP(0), &key);
    if (kv_tx_enabled())
        kv_tx_hwrite(&key, KV_H_INCR, VARDATA_ANY(field), kv_field_len(field),
                     NULL, 0, amount, &result);
    else
        kv_h_write(&key, KV_H_INCR, VARDATA_ANY(field), kv_field_len(field),
                   NULL, 0, amount, &result);
    PG_RETURN_INT64(result);
}

/* kv_hgetall(key) -> SETOF (field, value) */
Datum
kv_hgetall(PG_FUNCTION_ARGS)
{
    ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
    KVKey       key;
    char       *b;
    Size        len;
    Size        pos = KV_H_HDR;
    const char *f;
    const char *v;
    uint32      flen;
    uint32      vlen;

    kv_key(PG_GETARG_TEXT_PP(0), &key);
    InitMaterializedSRF(fcinfo, 0);

    b = kv_h_read(&key, true, &len);
    if (b == NULL)
    {
        kv_count_miss();
        return (Datum) 0;
    }
    kv_count_hit();
    while (kv_h_next(b, len, &pos, &f, &flen, &v, &vlen))
    {
        Datum       values[2];
        bool        nulls[2] = {false, false};

        values[0] = PointerGetDatum(cstring_to_text_with_len(f, (int) flen));
        values[1] = PointerGetDatum(cstring_to_text_with_len(v, (int) vlen));
        tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, values, nulls);
    }
    return (Datum) 0;
}

/* Unpack a text[] of fields or values into detoasted texts. */
static int
kv_h_texts(ArrayType *arr, const char *what, text ***out)
{
    Datum      *elems;
    int         n = kv_varlena_array(arr, what, TEXTOID, &elems);
    int         i;

    *out = palloc(sizeof(text *) * Max(n, 1));
    for (i = 0; i < n; i++)
        (*out)[i] = DatumGetTextPP(elems[i]);
    return n;
}

/* hset(key, fields text[], values text[]) -> how many fields are new */
Datum
kv_hset_many(PG_FUNCTION_ARGS)
{
    KVKey       key;
    text      **fields;
    text      **vals;
    int         n = kv_h_texts(PG_GETARG_ARRAYTYPE_P(1), "fields", &fields);
    int         i;
    int64       added = 0;

    if (kv_h_texts(PG_GETARG_ARRAYTYPE_P(2), "values", &vals) != n)
        ereport(ERROR,
                (errcode(ERRCODE_ARRAY_SUBSCRIPT_ERROR),
                 errmsg("memkv fields and values must have the same length")));
    kv_key(PG_GETARG_TEXT_PP(0), &key);
    if (!kv_tx_enabled())
        PG_RETURN_INT64(kv_h_write_many(&key, n, fields, vals));
    for (i = 0; i < n; i++)
        if (kv_tx_hwrite(&key, KV_H_SET,
                         VARDATA_ANY(fields[i]), kv_field_len(fields[i]),
                         VARDATA_ANY(vals[i]), kv_field_len(vals[i]), 0, NULL))
            added++;
    PG_RETURN_INT64(added);
}

/* hdel(key, fields text[]) -> how many fields were removed */
Datum
kv_hdel_many(PG_FUNCTION_ARGS)
{
    KVKey       key;
    text      **fields;
    int         n = kv_h_texts(PG_GETARG_ARRAYTYPE_P(1), "fields", &fields);
    int         i;
    int64       gone = 0;

    kv_key(PG_GETARG_TEXT_PP(0), &key);
    if (!kv_tx_enabled())
        PG_RETURN_INT64(kv_h_write_many(&key, n, fields, NULL));
    for (i = 0; i < n; i++)
        if (kv_tx_hwrite(&key, KV_H_DEL,
                         VARDATA_ANY(fields[i]), kv_field_len(fields[i]),
                         NULL, 0, 0, NULL))
            gone++;
    PG_RETURN_INT64(gone);
}

/* hexists(key, field) -> true if the hash has the field; not a use */
Datum
kv_hexists(PG_FUNCTION_ARGS)
{
    KVKey       key;
    text       *field = PG_GETARG_TEXT_PP(1);
    char       *b;
    Size        len;
    const char *v;
    uint32      vlen;

    kv_key(PG_GETARG_TEXT_PP(0), &key);
    b = kv_h_read(&key, false, &len);
    PG_RETURN_BOOL(b != NULL &&
                   kv_h_lookup(b, len, VARDATA_ANY(field), kv_field_len(field),
                               &v, &vlen));
}

/* hstrlen(key, field) -> the field's value's length in bytes, 0 if missing */
Datum
kv_hstrlen(PG_FUNCTION_ARGS)
{
    KVKey       key;
    text       *field = PG_GETARG_TEXT_PP(1);
    char       *b;
    Size        len;
    const char *v;
    uint32      vlen = 0;

    kv_key(PG_GETARG_TEXT_PP(0), &key);
    b = kv_h_read(&key, false, &len);
    if (b == NULL ||
        !kv_h_lookup(b, len, VARDATA_ANY(field), kv_field_len(field), &v, &vlen))
        PG_RETURN_INT64(0);
    PG_RETURN_INT64((int64) vlen);
}

/*
 * hmget(key, fields text[]) -> text[] of values in field order, NULL where the
 * hash has no such field: one copy of the hash for all of them
 */
Datum
kv_hmget(PG_FUNCTION_ARGS)
{
    KVKey       key;
    text      **fields;
    int         n = kv_h_texts(PG_GETARG_ARRAYTYPE_P(1), "fields", &fields);
    Datum      *vals;
    bool       *nulls;
    char       *b;
    Size        len;
    int         i;
    int         dims[1];
    int         lbs[1] = {1};

    kv_key(PG_GETARG_TEXT_PP(0), &key);
    if (n == 0)
        PG_RETURN_ARRAYTYPE_P(construct_empty_array(TEXTOID));
    b = kv_h_read(&key, true, &len);

    vals = palloc(sizeof(Datum) * n);
    nulls = palloc(sizeof(bool) * n);
    for (i = 0; i < n; i++)
    {
        const char *v;
        uint32      vlen;

        nulls[i] = (b == NULL ||
                    !kv_h_lookup(b, len, VARDATA_ANY(fields[i]),
                                 kv_field_len(fields[i]), &v, &vlen));
        if (nulls[i])
        {
            kv_count_miss();
            vals[i] = (Datum) 0;
        }
        else
        {
            kv_count_hit();
            vals[i] = PointerGetDatum(cstring_to_text_with_len(v, (int) vlen));
        }
    }
    dims[0] = n;
    PG_RETURN_ARRAYTYPE_P(construct_md_array(vals, nulls, 1, dims, lbs,
                                             TEXTOID, -1, false, TYPALIGN_INT));
}

/* hkeys(key) -> SETOF field; hvals(key) -> SETOF value */
static Datum
kv_h_column(FunctionCallInfo fcinfo, bool values)
{
    ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
    KVKey       key;
    char       *b;
    Size        len;
    Size        pos = KV_H_HDR;
    const char *f;
    const char *v;
    uint32      flen;
    uint32      vlen;

    kv_key(PG_GETARG_TEXT_PP(0), &key);
    InitMaterializedSRF(fcinfo, MAT_SRF_USE_EXPECTED_DESC);

    b = kv_h_read(&key, true, &len);
    if (b == NULL)
    {
        kv_count_miss();
        return (Datum) 0;
    }
    kv_count_hit();
    while (kv_h_next(b, len, &pos, &f, &flen, &v, &vlen))
    {
        Datum       value;
        bool        isnull = false;

        value = PointerGetDatum(values ? cstring_to_text_with_len(v, (int) vlen) :
                                cstring_to_text_with_len(f, (int) flen));
        tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, &value, &isnull);
    }
    return (Datum) 0;
}

Datum
kv_hkeys(PG_FUNCTION_ARGS)
{
    return kv_h_column(fcinfo, false);
}

Datum
kv_hvals(PG_FUNCTION_ARGS)
{
    return kv_h_column(fcinfo, true);
}

/* Does a hash's blob parse exactly, with the number of fields it states? */
bool
kv_h_wellformed(const char *b, Size len)
{
    uint32      n = kv_h_count(b, len);
    Size        pos = KV_H_HDR;
    uint32      seen = 0;

    if (len < KV_H_HDR || n == 0)
        return false;
    while (pos < len)
    {
        KVHField    h;

        if (len - pos < sizeof(h))
            return false;
        memcpy(&h, b + pos, sizeof(h));
        pos += sizeof(h);
        if ((Size) h.flen + h.vlen > len - pos)
            return false;
        pos += (Size) h.flen + h.vlen;
        seen++;
    }
    return seen == n;
}
