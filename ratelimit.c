/*
 * ratelimit.c - rate limiting (GCRA)
 *
 * Copyright (c) 2026, Bazyl Horsey. PostgreSQL License; see LICENSE.
 */
#include "memkv.h"

#include "access/htup_details.h"
#include "funcapi.h"
#include "utils/builtins.h"

PG_FUNCTION_INFO_V1(kv_rate_limit);
PG_FUNCTION_INFO_V1(kv_rate_limit_info);
PG_FUNCTION_INFO_V1(kv_rate_limit_check);

/* ---------------------------------------------------------------------
 * Rate limiting
 *
 * A limiter is one int64 per key: the "theoretical arrival time" of GCRA, in
 * microseconds. A request of cost n pushes it forward by n/capacity of the
 * period, and is allowed if that leaves it no more than one period ahead of
 * now. An absent bucket is a full one, and a bucket's TTL is the moment it
 * would be full again, so idle buckets expire by themselves. The whole
 * decision is made under the entry's exclusive lock, so it is exact: any
 * number of sessions on one bucket together get exactly its capacity.
 *
 * A bucket is never more than one period ahead of now: one that is (because
 * the period was made shorter, or the clock went backwards) is pulled back
 * and stored that way. Otherwise it would stay shut for as long as the old
 * state or the clock step was.
 * ---------------------------------------------------------------------
 */

typedef struct KVLimit
{
    bool        allowed;
    int64       remaining;          /* requests of cost 1 still allowed now */
    int64       retry_after;        /* microseconds until this one would pass */
    int64       reset_after;        /* microseconds until the bucket is full */
} KVLimit;

/* a * b / c, rounded down, without overflowing 64 bits on the way */
static int64
kv_muldiv(int64 a, int64 b, int64 c)
{
#ifdef HAVE_INT128
    return (int64) (((int128) a * b) / c);
#else
    return (int64) ((double) a * (double) b / (double) c);
#endif
}

/*
 * How many microseconds an interval is, counted forward from now. '-infinity'
 * comes back as -1, which the caller rejects like any other non-positive
 * period, and 'infinity' as the largest value, which the caller clamps.
 */
static int64
kv_interval_micros(Datum interval)
{
    TimestampTz now = GetCurrentTimestamp();
    TimestampTz at;

    at = DatumGetTimestampTz(DirectFunctionCall2(timestamptz_pl_interval,
                                                 TimestampTzGetDatum(now),
                                                 interval));
    if (TIMESTAMP_IS_NOBEGIN(at))
        return -1;
    if (TIMESTAMP_IS_NOEND(at))
        return PG_INT64_MAX;
    return at - now;
}

static void
kv_rate_limit_core(const KVKey *key, int64 capacity, int64 period, int64 cost,
                   KVLimit *out)
{
    int64       inc = kv_muldiv(cost, period, capacity);
    KVEntry    *e;
    TimestampTz now;
    int64       tat;
    int64       base;
    int64       new_tat;
    int64       delay;
    bool        pulled_back;

    e = kv_find(key, true);
    if (e != NULL)
    {
        now = GetCurrentTimestamp();
        if (kv_expired(e, now))
        {
            kvh_release_lock(kv_index, e);
            e = NULL;
        }
    }
    if (e == NULL)
    {
        /* A new bucket. Its allocation can't be made while we hold the entry. */
        dsa_pointer newval = kv_alloc_blob(key, sizeof(int64));
        bool        found;

        e = kv_insert(key, newval, KV_BLOB_LEN(key, sizeof(int64)), &found);
        now = GetCurrentTimestamp();
        if (found && !kv_expired(e, now))
        {
            /* someone else made it while we allocated: use theirs */
            kv_free(newval, KV_BLOB_LEN(key, sizeof(int64)));
        }
        else
        {
            KVBlob      oldval = kv_store(e, found, newval, key, sizeof(int64),
                                          sizeof(int64), KV_BUCKET, KV_FMT_TEXT,
                                          now);

            tat = 0;                    /* long ago, so the bucket is full */
            memcpy(kv_entry_value(e), &tat, sizeof(tat));
            e->expires_at = now;        /* provisional, set below */
            kv_blob_free(oldval);       /* only an expired key's: small */
        }
    }
    if (e->type != KV_BUCKET)
    {
        kvh_release_lock(kv_index, e);
        kv_wrongtype();
    }

    memcpy(&tat, kv_entry_value(e), sizeof(tat));
    base = Max(tat, (int64) now);
    pulled_back = base > (int64) now + period;
    if (pulled_back)
        base = (int64) now + period;
    new_tat = base + inc;               /* can't overflow: see the clamp on period */
    delay = new_tat - now;

    if (delay <= period)
    {
        out->allowed = true;
        memcpy(kv_entry_value(e), &new_tat, sizeof(new_tat));
        e->expires_at = new_tat;        /* full again at that moment */
        out->remaining = kv_muldiv(period - delay, capacity, period);
        out->retry_after = 0;
        out->reset_after = delay;
    }
    else
    {
        out->allowed = false;
        out->remaining = kv_muldiv(Max(period - (base - now), 0), capacity, period);
        out->retry_after = delay - period;
        out->reset_after = base - now;
        if (pulled_back)
        {
            /* store it, or every later call would be pulled back from the same place */
            memcpy(kv_entry_value(e), &base, sizeof(base));
            e->expires_at = base;
        }
    }
    kv_touch(e, now);
    kvh_release_lock(kv_index, e);
}

/* The arguments of rate_limit() and rate_limit_info() are the same. */
static void
kv_rate_limit_args(FunctionCallInfo fcinfo, KVLimit *out)
{
    KVKey       key;
    int64       capacity;
    int64       cost;
    int64       period;

    /*
     * rate_limit_check isn't strict (a strict function with a NULL argument
     * isn't called at all, which for a check would mean letting everything
     * through), so the NULLs are refused here.
     */
    if (PG_ARGISNULL(0) || PG_ARGISNULL(1) || PG_ARGISNULL(2) || PG_ARGISNULL(3))
        ereport(ERROR,
                (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
                 errmsg("memkv rate limit key, capacity, period and cost cannot be null")));
    capacity = PG_GETARG_INT64(1);
    cost = PG_GETARG_INT64(3);

    kv_key(PG_GETARG_TEXT_PP(0), &key);
    period = kv_interval_micros(PG_GETARG_DATUM(2));
    if (capacity < 1)
        ereport(ERROR,
                (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                 errmsg("memkv rate limit capacity must be positive")));
    if (period < 1)
        ereport(ERROR,
                (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                 errmsg("memkv rate limit period must be positive")));
    if (cost < 1)
        ereport(ERROR,
                (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                 errmsg("memkv rate limit cost must be positive")));
    if (cost > capacity)
        ereport(ERROR,
                (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                 errmsg("memkv rate limit cost is larger than the capacity, so it can never be allowed")));

    /*
     * An endless period is clamped to about 73,000 years. That keeps every
     * time we add to it, including the stored one, far from overflowing, and
     * it is as good as forever for a limiter.
     */
    period = Min(period, PG_INT64_MAX / 4);

    /*
     * The limiter counts in microseconds, and a request of cost 1 moves it
     * forward by period / capacity of them, rounded down. Below one
     * microsecond that is nothing, and the limiter would never refuse.
     */
    if (capacity > period)
        ereport(ERROR,
                (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                 errmsg("memkv rate limit capacity is more than one request per microsecond")));
    kv_rate_limit_core(&key, capacity, period, cost, out);
}

/* rate_limit(key, capacity, period, cost DEFAULT 1) -> allowed */
Datum
kv_rate_limit(PG_FUNCTION_ARGS)
{
    KVLimit     r;

    kv_rate_limit_args(fcinfo, &r);
    PG_RETURN_BOOL(r.allowed);
}

/* microseconds to milliseconds, rounded up */
static int64
kv_ceil_ms(int64 us)
{
    return us / 1000 + (us % 1000 != 0);
}

/*
 * rate_limit_info(key, capacity, period, cost DEFAULT 1)
 *   -> allowed, remaining, retry_after_ms, reset_after_ms
 */
Datum
kv_rate_limit_info(PG_FUNCTION_ARGS)
{
    TupleDesc   tupdesc;
    Datum       values[4];
    bool        nulls[4] = {false, false, false, false};
    KVLimit     r;

    if (get_call_result_type(fcinfo, NULL, &tupdesc) != TYPEFUNC_COMPOSITE)
        elog(ERROR, "return type must be a row type");
    kv_rate_limit_args(fcinfo, &r);

    values[0] = BoolGetDatum(r.allowed);
    values[1] = Int64GetDatum(r.remaining);
    values[2] = Int64GetDatum(kv_ceil_ms(r.retry_after));
    values[3] = Int64GetDatum(kv_ceil_ms(r.reset_after));
    tupdesc = BlessTupleDesc(tupdesc);
    PG_RETURN_DATUM(HeapTupleGetDatum(heap_form_tuple(tupdesc, values, nulls)));
}

/*
 * rate_limit_check(key, capacity, period, cost DEFAULT 1, sqlstate DEFAULT
 * 'P0001') -> nothing, or an error when the call isn't allowed: for triggers
 * and row-level security policies, which would otherwise test rate_limit()'s
 * result and raise their own. The error's DETAIL says when the call would
 * pass. sqlstate picks its SQLSTATE: PostgREST answers 'PT429' with HTTP 429.
 */
Datum
kv_rate_limit_check(PG_FUNCTION_ARGS)
{
    KVLimit     r;
    const char *state = "P0001";

    if (!PG_ARGISNULL(4))
    {
        int         i;

        state = text_to_cstring(PG_GETARG_TEXT_PP(4));
        for (i = 0; state[i]; i++)
            if (!((state[i] >= '0' && state[i] <= '9') || (state[i] >= 'A' && state[i] <= 'Z')))
                break;
        if (i != 5 || state[i] != '\0')
            ereport(ERROR,
                    (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                     errmsg("memkv rate limit sqlstate must be 5 digits or upper-case letters")));
    }
    kv_rate_limit_args(fcinfo, &r);
    if (!r.allowed)
        ereport(ERROR,
                (errcode(MAKE_SQLSTATE(state[0], state[1], state[2], state[3], state[4])),
                 errmsg("rate limit exceeded"),
                 errdetail("Try again in %lld ms.", (long long) kv_ceil_ms(r.retry_after))));
    PG_RETURN_VOID();
}
