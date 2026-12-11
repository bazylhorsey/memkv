/*
 * zset.c - sorted sets: members with scores, kept in score order.
 *
 * A sorted set is a skiplist with spans, as in Redis, plus a hash table from
 * member to node:
 *
 *	- zadd, zincrby and zrem find the member through the hash table, and add,
 *	  move or remove its node in O(log n);
 *	- zscore is a hash lookup;
 *	- zrank and zrevrank sum the spans on the way down to the node, so a rank
 *	  is O(log n), not a count;
 *	- zrange by rank goes down to the first rank in O(log n), and by score to
 *	  the first score, then walks; zcount is two descents.
 *
 * The key's entry holds a small header (KVZSet), and every node, the skiplist's
 * head and the bucket array are allocations of their own, so a set has no size
 * limit but memkv.max_memory. Everything is done under the key's lock in the
 * index (exclusive to change the set, shared to read it), so operations on one
 * set are serialized and different sets don't touch each other: there is no
 * global sorted-set lock.
 *
 * Scores are float8; NaN is refused. Members are text, compared bytewise when
 * scores tie. Ranks are 0-based, as in Valkey.
 *
 * A set (sadd and the rest, at the end) is a sorted set of a type of its own,
 * KV_SET, whose scores are all 0: its members are kept in bytewise order, and
 * smembers returns them so.
 *
 * Copyright (c) 2026, Bazyl Horsey. PostgreSQL License; see LICENSE.
 */
#include "memkv.h"

#include <math.h>

#include "access/htup_details.h"
#include "catalog/pg_type.h"
#include "common/hashfn.h"
#include "common/pg_prng.h"
#include "funcapi.h"
#include "utils/array.h"
#include "utils/builtins.h"
#include "utils/float.h"
#include "utils/tuplestore.h"

PG_FUNCTION_INFO_V1(kv_zadd);
PG_FUNCTION_INFO_V1(kv_zadd_many);
PG_FUNCTION_INFO_V1(kv_zincrby);
PG_FUNCTION_INFO_V1(kv_zrem);
PG_FUNCTION_INFO_V1(kv_zscore);
PG_FUNCTION_INFO_V1(kv_zrank);
PG_FUNCTION_INFO_V1(kv_zrevrank);
PG_FUNCTION_INFO_V1(kv_zcard);
PG_FUNCTION_INFO_V1(kv_zcount);
PG_FUNCTION_INFO_V1(kv_zrange);
PG_FUNCTION_INFO_V1(kv_zrange_by_score);
PG_FUNCTION_INFO_V1(kv_zremrange_by_score);
PG_FUNCTION_INFO_V1(kv_sadd);
PG_FUNCTION_INFO_V1(kv_srem);
PG_FUNCTION_INFO_V1(kv_sismember);
PG_FUNCTION_INFO_V1(kv_scard);
PG_FUNCTION_INFO_V1(kv_smembers);
PG_FUNCTION_INFO_V1(kv_zrevrange);
PG_FUNCTION_INFO_V1(kv_zrem_many);
PG_FUNCTION_INFO_V1(kv_zremrange_by_rank);
PG_FUNCTION_INFO_V1(kv_zpopmin);
PG_FUNCTION_INFO_V1(kv_zpopmax);
PG_FUNCTION_INFO_V1(kv_zmscore);
PG_FUNCTION_INFO_V1(kv_zrandmember);
PG_FUNCTION_INFO_V1(kv_sadd_many);
PG_FUNCTION_INFO_V1(kv_srem_many);
PG_FUNCTION_INFO_V1(kv_spop);
PG_FUNCTION_INFO_V1(kv_smismember);
PG_FUNCTION_INFO_V1(kv_srandmember);
PG_FUNCTION_INFO_V1(kv_sinter);
PG_FUNCTION_INFO_V1(kv_sunion);
PG_FUNCTION_INFO_V1(kv_sdiff);
PG_FUNCTION_INFO_V1(kv_sintercard);

#define KV_ZMAXLEVEL    32          /* enough for 4^32 members */
#define KV_ZHEAD_LEVELS 4           /* a new set's head; it grows with the set */
#define KV_ZBUCKETS     8           /* a new set's hash table */

typedef struct KVZLevel
{
    dsa_pointer forward;
    uint64      span;               /* level-0 steps to forward */
} KVZLevel;

/* A node: this, then nlevel KVZLevels, then the member's bytes. */
typedef struct KVZNode
{
    double      score;
    dsa_pointer backward;           /* the previous node, or invalid for the first */
    dsa_pointer hnext;              /* the next node in its hash bucket */
    uint64      mhash;              /* the member's hash */
    uint32      mlen;
    uint16      nlevel;
    uint16      unused;
} KVZNode;

/* The header in the key's entry (copied in and out: it isn't aligned there). */
typedef struct KVZSet
{
    uint64      count;
    dsa_pointer head;               /* a node with no member, levels for all */
    dsa_pointer tail;               /* the last node, or invalid */
    dsa_pointer buckets;            /* dsa_pointer[nbuckets] */
    uint32      nbuckets;           /* a power of two */
    int32       level;              /* levels in use */
} KVZSet;

#define ZN(p)   ((KVZNode *) dsa_get_address(kv_dsa, (p)))

static inline KVZLevel *
zn_levels(KVZNode *n)
{
    return (KVZLevel *) ((char *) n + MAXALIGN(sizeof(KVZNode)));
}

static inline char *
zn_member(KVZNode *n)
{
    return (char *) (zn_levels(n) + n->nlevel);
}

static inline Size
zn_size(int nlevel, Size mlen)
{
    return MAXALIGN(sizeof(KVZNode)) + nlevel * sizeof(KVZLevel) + mlen;
}

static inline Size
zn_size_of(KVZNode *n)
{
    return zn_size(n->nlevel, n->mlen);
}

static uint64
kv_z_hash(const char *m, Size mlen)
{
    return hash_bytes_extended((const unsigned char *) m, (int) mlen,
                               kv_shared->hash_seed ^ UINT64CONST(0x5bd1e9955bd1e995));
}

/* A new node's level: 1, and one more with probability 1/4 each time. */
static int
kv_z_random_level(void)
{
    uint64      r = pg_prng_uint64(&pg_global_prng_state);
    int         level = 1;

    while ((r & 3) == 0 && level < KV_ZMAXLEVEL)
    {
        level++;
        r >>= 2;
    }
    return level;
}

/* Order of a node against (score, member): <0 if it comes first. */
static inline int
kv_z_cmp(KVZNode *n, double score, const char *m, Size mlen)
{
    int         c;

    if (n->score < score)
        return -1;
    if (n->score > score)
        return 1;
    c = memcmp(zn_member(n), m, Min(n->mlen, mlen));
    if (c != 0)
        return c;
    return (n->mlen > mlen) - (n->mlen < mlen);
}

static void
kv_z_check_score(double score, const char *what)
{
    if (isnan(score))
        ereport(ERROR,
                (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                 errmsg("memkv sorted set %s cannot be NaN", what)));
}

/* ---------------------------------------------------------------------
 * The skiplist and the hash table, on a copy of the header. The caller holds
 * the key's lock, and writes the header back.
 * ---------------------------------------------------------------------
 */

static dsa_pointer
kv_z_find(KVZSet *zs, uint64 h, const char *m, Size mlen)
{
    dsa_pointer *b = dsa_get_address(kv_dsa, zs->buckets);
    dsa_pointer p = b[h & (zs->nbuckets - 1)];

    while (DsaPointerIsValid(p))
    {
        KVZNode    *n = ZN(p);

        if (n->mhash == h && n->mlen == mlen &&
            memcmp(zn_member(n), m, mlen) == 0)
            return p;
        p = n->hnext;
    }
    return InvalidDsaPointer;
}

static void
kv_z_hash_add(KVZSet *zs, dsa_pointer np)
{
    dsa_pointer *b = dsa_get_address(kv_dsa, zs->buckets);
    KVZNode    *n = ZN(np);
    uint32      i = n->mhash & (zs->nbuckets - 1);

    n->hnext = b[i];
    b[i] = np;
}

static void
kv_z_hash_remove(KVZSet *zs, dsa_pointer np)
{
    dsa_pointer *b = dsa_get_address(kv_dsa, zs->buckets);
    KVZNode    *n = ZN(np);
    dsa_pointer *link = &b[n->mhash & (zs->nbuckets - 1)];

    while (DsaPointerIsValid(*link))
    {
        if (*link == np)
        {
            *link = n->hnext;
            return;
        }
        link = &ZN(*link)->hnext;
    }
    Assert(false);
}

/* Move every node into a new, bigger bucket array (already allocated). */
static void
kv_z_rehash(KVZSet *zs, dsa_pointer newbuckets, uint32 newn)
{
    dsa_pointer old = zs->buckets;
    uint32      oldn = zs->nbuckets;
    dsa_pointer p;

    memset(dsa_get_address(kv_dsa, newbuckets), 0, sizeof(dsa_pointer) * newn);
    zs->buckets = newbuckets;
    zs->nbuckets = newn;
    for (p = zn_levels(ZN(zs->head))[0].forward; DsaPointerIsValid(p);
         p = zn_levels(ZN(p))[0].forward)
        kv_z_hash_add(zs, p);
    kv_raw_free(old, sizeof(dsa_pointer) * oldn);
}

/* Give the head more levels (a new one, already allocated with newlevels). */
static void
kv_z_grow_head(KVZSet *zs, dsa_pointer newhead, int newlevels)
{
    KVZNode    *old = ZN(zs->head);
    KVZNode    *nh = ZN(newhead);
    int         i;

    memset(nh, 0, zn_size(newlevels, 0));
    nh->nlevel = (uint16) newlevels;
    nh->backward = InvalidDsaPointer;
    for (i = 0; i < newlevels; i++)
    {
        zn_levels(nh)[i].forward = i < old->nlevel ? zn_levels(old)[i].forward : InvalidDsaPointer;
        zn_levels(nh)[i].span = i < old->nlevel ? zn_levels(old)[i].span : 0;
    }
    kv_raw_free(zs->head, zn_size_of(old));
    zs->head = newhead;
}

/* Insert a node (its score, member and level already set) in order. */
static void
kv_z_insert(KVZSet *zs, dsa_pointer np)
{
    dsa_pointer update[KV_ZMAXLEVEL];
    uint64      rank[KV_ZMAXLEVEL];
    KVZNode    *n = ZN(np);
    dsa_pointer x = zs->head;
    int         level = n->nlevel;
    int         i;

    Assert(level <= ZN(zs->head)->nlevel);
    for (i = zs->level - 1; i >= 0; i--)
    {
        KVZLevel   *lx;

        rank[i] = (i == zs->level - 1) ? 0 : rank[i + 1];
        lx = zn_levels(ZN(x));
        while (DsaPointerIsValid(lx[i].forward) &&
               kv_z_cmp(ZN(lx[i].forward), n->score, zn_member(n), n->mlen) < 0)
        {
            rank[i] += lx[i].span;
            x = lx[i].forward;
            lx = zn_levels(ZN(x));
        }
        update[i] = x;
    }
    if (level > zs->level)
    {
        for (i = zs->level; i < level; i++)
        {
            rank[i] = 0;
            update[i] = zs->head;
            zn_levels(ZN(zs->head))[i].span = zs->count;
        }
        zs->level = level;
    }
    for (i = 0; i < level; i++)
    {
        KVZLevel   *lu = zn_levels(ZN(update[i]));

        zn_levels(n)[i].forward = lu[i].forward;
        lu[i].forward = np;
        zn_levels(n)[i].span = lu[i].span - (rank[0] - rank[i]);
        lu[i].span = (rank[0] - rank[i]) + 1;
    }
    for (i = level; i < zs->level; i++)
        zn_levels(ZN(update[i]))[i].span++;

    n->backward = (update[0] == zs->head) ? InvalidDsaPointer : update[0];
    if (DsaPointerIsValid(zn_levels(n)[0].forward))
        ZN(zn_levels(n)[0].forward)->backward = np;
    else
        zs->tail = np;
    zs->count++;
}

/* Unlink a node from the skiplist (not the hash table); it isn't freed. */
static void
kv_z_unlink(KVZSet *zs, dsa_pointer np)
{
    dsa_pointer update[KV_ZMAXLEVEL];
    KVZNode    *n = ZN(np);
    dsa_pointer x = zs->head;
    int         i;

    for (i = zs->level - 1; i >= 0; i--)
    {
        KVZLevel   *lx = zn_levels(ZN(x));

        while (DsaPointerIsValid(lx[i].forward) && lx[i].forward != np &&
               kv_z_cmp(ZN(lx[i].forward), n->score, zn_member(n), n->mlen) < 0)
        {
            x = lx[i].forward;
            lx = zn_levels(ZN(x));
        }
        update[i] = x;
    }
    for (i = 0; i < zs->level; i++)
    {
        KVZLevel   *lu = zn_levels(ZN(update[i]));

        if (lu[i].forward == np)
        {
            lu[i].span += zn_levels(n)[i].span - 1;
            lu[i].forward = zn_levels(n)[i].forward;
        }
        else
            lu[i].span -= 1;
    }
    if (DsaPointerIsValid(zn_levels(n)[0].forward))
        ZN(zn_levels(n)[0].forward)->backward = n->backward;
    else
        zs->tail = n->backward;
    while (zs->level > 1 && !DsaPointerIsValid(zn_levels(ZN(zs->head))[zs->level - 1].forward))
        zs->level--;
    zs->count--;
}

/* A member's new score: move its node, unless it stays in place. */
static void
kv_z_rescore(KVZSet *zs, dsa_pointer np, double score)
{
    KVZNode    *n = ZN(np);
    dsa_pointer fwd = zn_levels(n)[0].forward;

    if ((!DsaPointerIsValid(n->backward) || ZN(n->backward)->score < score) &&
        (!DsaPointerIsValid(fwd) || ZN(fwd)->score > score))
    {
        n->score = score;           /* still between its neighbours */
        return;
    }
    kv_z_unlink(zs, np);
    n->score = score;
    kv_z_insert(zs, np);
}

/* 1-based rank of a node in the set. */
static uint64
kv_z_rank(KVZSet *zs, dsa_pointer np)
{
    KVZNode    *n = ZN(np);
    dsa_pointer x = zs->head;
    uint64      rank = 0;
    int         i;

    for (i = zs->level - 1; i >= 0; i--)
    {
        KVZLevel   *lx = zn_levels(ZN(x));

        while (DsaPointerIsValid(lx[i].forward) &&
               (lx[i].forward == np ||
                kv_z_cmp(ZN(lx[i].forward), n->score, zn_member(n), n->mlen) < 0))
        {
            rank += lx[i].span;
            x = lx[i].forward;
            if (x == np)
                return rank;
            lx = zn_levels(ZN(x));
        }
    }
    return 0;                       /* not reached for a node in the set */
}

/* The node with this 1-based rank, or invalid. */
static dsa_pointer
kv_z_by_rank(KVZSet *zs, uint64 rank)
{
    dsa_pointer x = zs->head;
    uint64      traversed = 0;
    int         i;

    for (i = zs->level - 1; i >= 0; i--)
    {
        KVZLevel   *lx = zn_levels(ZN(x));

        while (DsaPointerIsValid(lx[i].forward) && traversed + lx[i].span <= rank)
        {
            traversed += lx[i].span;
            x = lx[i].forward;
            lx = zn_levels(ZN(x));
        }
        if (traversed == rank)
            return x == zs->head ? InvalidDsaPointer : x;
    }
    return InvalidDsaPointer;
}

/*
 * The first node with score >= min, and its 1-based rank; invalid if none.
 */
static dsa_pointer
kv_z_first_ge(KVZSet *zs, double min, uint64 *rank)
{
    dsa_pointer x = zs->head;
    uint64      r = 0;
    int         i;
    dsa_pointer next;

    for (i = zs->level - 1; i >= 0; i--)
    {
        KVZLevel   *lx = zn_levels(ZN(x));

        while (DsaPointerIsValid(lx[i].forward) && ZN(lx[i].forward)->score < min)
        {
            r += lx[i].span;
            x = lx[i].forward;
            lx = zn_levels(ZN(x));
        }
    }
    next = zn_levels(ZN(x))[0].forward;
    *rank = r + 1;
    return next;
}

/* The last node with score <= max, and its 1-based rank; invalid if none. */
static dsa_pointer
kv_z_last_le(KVZSet *zs, double max, uint64 *rank)
{
    dsa_pointer x = zs->head;
    uint64      r = 0;
    int         i;

    for (i = zs->level - 1; i >= 0; i--)
    {
        KVZLevel   *lx = zn_levels(ZN(x));

        while (DsaPointerIsValid(lx[i].forward) && ZN(lx[i].forward)->score <= max)
        {
            r += lx[i].span;
            x = lx[i].forward;
            lx = zn_levels(ZN(x));
        }
    }
    *rank = r;
    return x == zs->head ? InvalidDsaPointer : x;
}

/*
 * Free a set's nodes, head and buckets, given the header in its entry's value.
 * Nothing may be using it: it has left the index.
 */
void
kv_z_free(const char *value)
{
    KVZSet      zs;
    dsa_pointer p;

    memcpy(&zs, value, sizeof(zs));
    if (!DsaPointerIsValid(zs.head))
        return;
    p = zn_levels(ZN(zs.head))[0].forward;
    while (DsaPointerIsValid(p))
    {
        KVZNode    *n = ZN(p);
        dsa_pointer next = zn_levels(n)[0].forward;

        kv_raw_free(p, zn_size_of(n));
        p = next;
    }
    kv_raw_free(zs.head, zn_size_of(ZN(zs.head)));
    kv_raw_free(zs.buckets, sizeof(dsa_pointer) * zs.nbuckets);
}

/* ---------------------------------------------------------------------
 * Getting at a set
 * ---------------------------------------------------------------------
 */

/*
 * Lock a key's live set of this type (KV_ZSET, or KV_SET: a set is a sorted
 * set whose scores are all 0) and copy its header out; NULL (with nothing
 * locked) if the key is missing or expired. Another kind of value is an
 * error.
 */
static KVEntry *
kv_z_open(const KVKey *key, bool exclusive, KVZSet *zs, KVType type)
{
    KVEntry    *e = kv_find(key, exclusive);

    if (e == NULL)
        return NULL;
    if (kv_expired(e, GetCurrentTimestamp()))
    {
        kvh_release_lock(kv_index, e);
        if (exclusive)
            kv_remove_expired(key);
        return NULL;
    }
    if (e->type != type)
    {
        kvh_release_lock(kv_index, e);
        kv_wrongtype();
    }
    memcpy(zs, kv_entry_value(e), sizeof(KVZSet));
    return e;
}

/* Write a changed header back, and note the change. */
static void
kv_z_save(KVEntry *e, const KVZSet *zs)
{
    memcpy(kv_entry_value(e), zs, sizeof(KVZSet));
    e->version = kv_next_version();
    kv_touch(e, GetCurrentTimestamp());
}

/*
 * Make the key a new, empty set of this type, unless it is one already (then
 * do nothing), with no lock held on return. Everything is allocated before the
 * key is locked, so this may evict, and an error leaves nothing behind.
 */
static void
kv_z_create(const KVKey *key, KVType type)
{
    Size        hsize = zn_size(KV_ZHEAD_LEVELS, 0);
    Size        bsize = sizeof(dsa_pointer) * KV_ZBUCKETS;
    Size        blen = KV_BLOB_LEN(key, sizeof(KVZSet));
    volatile dsa_pointer head = InvalidDsaPointer;
    volatile dsa_pointer buckets = InvalidDsaPointer;
    volatile dsa_pointer blob = InvalidDsaPointer;
    volatile bool handed = false;   /* blob is kv_insert's now */
    KVEntry    *e = NULL;
    bool        found;
    TimestampTz now;
    KVZSet      zs;

    PG_TRY();
    {
        head = kv_alloc(hsize);
        buckets = kv_alloc(bsize);
        blob = kv_alloc_blob(key, sizeof(KVZSet));

        memset(ZN(head), 0, hsize);
        ZN(head)->nlevel = KV_ZHEAD_LEVELS;
        ZN(head)->backward = InvalidDsaPointer;
        memset(dsa_get_address(kv_dsa, buckets), 0, bsize);
        memset(&zs, 0, sizeof(zs));
        zs.head = head;
        zs.tail = InvalidDsaPointer;
        zs.buckets = buckets;
        zs.nbuckets = KV_ZBUCKETS;
        zs.level = 1;
        memcpy((char *) dsa_get_address(kv_dsa, blob) + KV_KEY_PREFIX + key->len,
               &zs, sizeof(zs));

        handed = true;
        e = kv_insert(key, blob, blen, &found);  /* frees blob if it fails */
    }
    PG_CATCH();
    {
        LWLockReleaseAll();
        if (DsaPointerIsValid(head))
            kv_free(head, hsize);
        if (DsaPointerIsValid(buckets))
            kv_free(buckets, bsize);
        if (DsaPointerIsValid(blob) && !handed)
            kv_free(blob, blen);
        PG_RE_THROW();
    }
    PG_END_TRY();

    now = GetCurrentTimestamp();
    if (found && !kv_expired(e, now))
    {
        /* someone else made the key meanwhile */
        bool        zset = (e->type == type);

        kvh_release_lock(kv_index, e);
        kv_free(blob, blen);
        kv_free(head, hsize);
        kv_free(buckets, bsize);
        if (!zset)
            kv_wrongtype();
        return;
    }
    {
        KVBlob      old = kv_store(e, found, blob, key, sizeof(KVZSet), sizeof(KVZSet),
                                   type, KV_FMT_TEXT, now);

        e->expires_at = KV_NEVER;
        kvh_release_lock(kv_index, e);
        kv_blob_free(old);
    }
}

/* Delete a key whose set has just become empty (still locked; released). */
static void
kv_z_drop(KVEntry *e)
{
    KVBlob      val = kv_entry_blob(e);

    kvh_delete_entry(kv_index, e);  /* also releases the lock */
    kv_blob_free(val);
}

/* ---------------------------------------------------------------------
 * Writes, straight to the store
 * ---------------------------------------------------------------------
 */

/*
 * zadd and zincrby of one member. Returns true if the member is new; *result
 * is its score after, or NaN if the flags stopped the write. Allocations made
 * under the key's lock can't evict, so when one fails the lock is let go, room
 * is made, and the whole thing is tried again.
 */
bool
kv_z_add_one(const KVKey *key, const char *m, Size mlen, double score,
             int flags, double *result, KVType type)
{
    uint64      h = kv_z_hash(m, mlen);

    *result = get_float8_nan();
    for (;;)
    {
        KVZSet      zs;
        KVEntry    *e = kv_z_open(key, true, &zs, type);
        dsa_pointer np;
        dsa_pointer newbuckets = InvalidDsaPointer;
        dsa_pointer newhead = InvalidDsaPointer;
        Size        need;
        int         level;
        uint32      newn = 0;
        int         newheadlevels = 0;
        bool        ok;

        if (e == NULL)
        {
            if (flags & KV_Z_XX)
                return false;       /* xx: nothing to update */
            kv_z_create(key, type);
            continue;
        }

        np = kv_z_find(&zs, h, m, mlen);
        if (DsaPointerIsValid(np))
        {
            KVZNode    *n = ZN(np);
            double      ns = (flags & KV_Z_INCR) ? n->score + score : score;

            if (isnan(ns))
            {
                kvh_release_lock(kv_index, e);
                ereport(ERROR,
                        (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                         errmsg("memkv sorted set score would be NaN")));
            }
            if ((flags & KV_Z_NX) ||
                ((flags & KV_Z_GT) && !(ns > n->score)) ||
                ((flags & KV_Z_LT) && !(ns < n->score)))
            {
                *result = (flags & KV_Z_NX) ? get_float8_nan() : n->score;
                kvh_release_lock(kv_index, e);
                return false;
            }
            if (ns != n->score)
            {
                kv_z_rescore(&zs, np, ns);
                kv_z_save(e, &zs);
            }
            *result = ns;
            kvh_release_lock(kv_index, e);
            return false;
        }

        if (flags & KV_Z_XX)
        {
            kvh_release_lock(kv_index, e);
            return false;
        }

        /*
         * A new member: a node, and maybe a bigger head or hash table. Each is
         * allocated under the lock without evicting; if one can't be had, we
         * give back the others, let go, make room, and start again.
         */
        level = kv_z_random_level();
        need = zn_size(level, mlen);
        np = kv_raw_alloc(need, DSA_ALLOC_NO_OOM | DSA_ALLOC_HUGE);
        ok = DsaPointerIsValid(np);
        if (ok && level > ZN(zs.head)->nlevel)
        {
            newheadlevels = Min(Max(level, ZN(zs.head)->nlevel * 2), KV_ZMAXLEVEL);
            newhead = kv_raw_alloc(zn_size(newheadlevels, 0), DSA_ALLOC_NO_OOM);
            if (!DsaPointerIsValid(newhead))
            {
                ok = false;
                need = zn_size(newheadlevels, 0);
            }
        }
        if (ok && zs.count + 1 > zs.nbuckets)
        {
            newn = zs.nbuckets * 2;
            newbuckets = kv_raw_alloc(sizeof(dsa_pointer) * newn,
                                      DSA_ALLOC_NO_OOM | DSA_ALLOC_HUGE);
            if (!DsaPointerIsValid(newbuckets))
            {
                ok = false;
                need = sizeof(dsa_pointer) * newn;
            }
        }
        if (!ok)
        {
            /*
             * Should making room fail, don't leave behind the empty set that
             * kv_z_create made for this member: drop it (it is made again on
             * the next try).
             */
            if (zs.count == 0)
                kv_z_drop(e);
            else
                kvh_release_lock(kv_index, e);
            if (DsaPointerIsValid(np))
                kv_raw_free(np, zn_size(level, mlen));
            if (DsaPointerIsValid(newhead))
                kv_raw_free(newhead, zn_size(newheadlevels, 0));
            kv_make_room_for(need);
            continue;
        }

        /* nothing can fail from here */
        if (DsaPointerIsValid(newhead))
            kv_z_grow_head(&zs, newhead, newheadlevels);
        if (DsaPointerIsValid(newbuckets))
            kv_z_rehash(&zs, newbuckets, newn);
        memset(ZN(np), 0, MAXALIGN(sizeof(KVZNode)) + level * sizeof(KVZLevel));
        ZN(np)->score = (flags & KV_Z_INCR) ? 0 + score : score;
        ZN(np)->mhash = h;
        ZN(np)->mlen = (uint32) mlen;
        ZN(np)->nlevel = (uint16) level;
        memcpy(zn_member(ZN(np)), m, mlen);
        kv_z_insert(&zs, np);
        kv_z_hash_add(&zs, np);
        kv_z_save(e, &zs);
        *result = ZN(np)->score;
        kvh_release_lock(kv_index, e);
        return true;
    }
}

/* zrem of one member; true if it was there. The last member takes the key. */
bool
kv_z_rem_one(const KVKey *key, const char *m, Size mlen, KVType type)
{
    KVZSet      zs;
    KVEntry    *e = kv_z_open(key, true, &zs, type);
    dsa_pointer np;
    KVZNode    *n;

    if (e == NULL)
        return false;
    np = kv_z_find(&zs, kv_z_hash(m, mlen), m, mlen);
    if (!DsaPointerIsValid(np))
    {
        kvh_release_lock(kv_index, e);
        return false;
    }
    n = ZN(np);
    kv_z_unlink(&zs, np);
    kv_z_hash_remove(&zs, np);
    kv_raw_free(np, zn_size_of(n));
    if (zs.count == 0)
    {
        kv_z_save(e, &zs);
        kv_z_drop(e);
        return true;
    }
    kv_z_save(e, &zs);
    kvh_release_lock(kv_index, e);
    return true;
}

/* zremrange_by_score: remove members with min <= score <= max; how many. */
int64
kv_z_remrange_one(const KVKey *key, double min, double max)
{
    KVZSet      zs;
    KVEntry    *e = kv_z_open(key, true, &zs, KV_ZSET);
    uint64      rank;
    dsa_pointer p;
    int64       n = 0;

    if (e == NULL)
        return 0;
    p = kv_z_first_ge(&zs, min, &rank);
    while (DsaPointerIsValid(p) && ZN(p)->score <= max)
    {
        KVZNode    *node = ZN(p);
        dsa_pointer next = zn_levels(node)[0].forward;

        kv_z_unlink(&zs, p);
        kv_z_hash_remove(&zs, p);
        kv_raw_free(p, zn_size_of(node));
        p = next;
        n++;
    }
    if (n > 0 && zs.count == 0)
    {
        kv_z_save(e, &zs);
        kv_z_drop(e);
        return n;
    }
    if (n > 0)
        kv_z_save(e, &zs);
    kvh_release_lock(kv_index, e);
    return n;
}

/* ---------------------------------------------------------------------
 * SQL: writes
 * ---------------------------------------------------------------------
 */

/*
 * zadd's nx, xx, gt and lt, the four boolean arguments from first on (if the
 * function was declared with them), as KV_Z_ flags.
 */
static int
kv_z_flags(FunctionCallInfo fcinfo, int first)
{
    int         flags = 0;

    if (PG_NARGS() < first + 4)
        return 0;
    if (!PG_ARGISNULL(first) && PG_GETARG_BOOL(first))
        flags |= KV_Z_NX;
    if (!PG_ARGISNULL(first + 1) && PG_GETARG_BOOL(first + 1))
        flags |= KV_Z_XX;
    if (!PG_ARGISNULL(first + 2) && PG_GETARG_BOOL(first + 2))
        flags |= KV_Z_GT;
    if (!PG_ARGISNULL(first + 3) && PG_GETARG_BOOL(first + 3))
        flags |= KV_Z_LT;
    if ((flags & KV_Z_NX) && (flags & (KV_Z_XX | KV_Z_GT | KV_Z_LT)))
        ereport(ERROR,
                (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                 errmsg("memkv zadd nx cannot be combined with xx, gt or lt")));
    if ((flags & KV_Z_GT) && (flags & KV_Z_LT))
        ereport(ERROR,
                (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                 errmsg("memkv zadd gt and lt cannot both be true")));
    return flags;
}

/* zadd(key, member, score, nx, xx, gt, lt) -> true if the member is new */
Datum
kv_zadd(PG_FUNCTION_ARGS)
{
    KVKey       key;
    text       *member;
    double      score;
    int         flags;
    double      result;

    if (PG_ARGISNULL(0) || PG_ARGISNULL(1) || PG_ARGISNULL(2))
        ereport(ERROR,
                (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
                 errmsg("memkv key, member and score cannot be null")));
    member = PG_GETARG_TEXT_PP(1);
    score = PG_GETARG_FLOAT8(2);
    kv_z_check_score(score, "score");
    flags = kv_z_flags(fcinfo, 3);

    kv_key(PG_GETARG_TEXT_PP(0), &key);
    if (kv_tx_enabled())
        PG_RETURN_BOOL(kv_tx_zwrite(&key, KV_ZW_ADD, VARDATA_ANY(member),
                                    VARSIZE_ANY_EXHDR(member), score, flags, &result,
                                    KV_ZSET));
    PG_RETURN_BOOL(kv_z_add_one(&key, VARDATA_ANY(member), VARSIZE_ANY_EXHDR(member),
                                score, flags, &result, KV_ZSET));
}

/*
 * zadd_many(key, members text[], scores float8[], nx, xx, gt, lt) -> how many
 * members are new. (0.2.0 declared it without the flags: kv_z_flags copes.)
 */
Datum
kv_zadd_many(PG_FUNCTION_ARGS)
{
    KVKey       key;
    ArrayType  *ma = PG_GETARG_ARRAYTYPE_P(1);
    ArrayType  *sa = PG_GETARG_ARRAYTYPE_P(2);
    Datum      *members;
    bool       *mnulls;
    Datum      *scores;
    bool       *snulls;
    int         nm;
    int         ns;
    int         i;
    int64       added = 0;
    double      result;
    int         flags = kv_z_flags(fcinfo, 3);

    if (ARR_NDIM(ma) > 1 || ARR_NDIM(sa) > 1)
        ereport(ERROR,
                (errcode(ERRCODE_ARRAY_SUBSCRIPT_ERROR),
                 errmsg("memkv members and scores must be one-dimensional arrays")));
    deconstruct_array_builtin(ma, TEXTOID, &members, &mnulls, &nm);
    deconstruct_array_builtin(sa, FLOAT8OID, &scores, &snulls, &ns);
    if (nm != ns)
        ereport(ERROR,
                (errcode(ERRCODE_ARRAY_SUBSCRIPT_ERROR),
                 errmsg("memkv members and scores must have the same length")));
    for (i = 0; i < nm; i++)
    {
        if (mnulls[i] || snulls[i])
            ereport(ERROR,
                    (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
                     errmsg("memkv members and scores cannot contain nulls")));
        kv_z_check_score(DatumGetFloat8(scores[i]), "score");
    }

    kv_key(PG_GETARG_TEXT_PP(0), &key);
    for (i = 0; i < nm; i++)
    {
        text       *m = DatumGetTextPP(members[i]);
        bool        isnew;

        if (kv_tx_enabled())
            isnew = kv_tx_zwrite(&key, KV_ZW_ADD, VARDATA_ANY(m), VARSIZE_ANY_EXHDR(m),
                                 DatumGetFloat8(scores[i]), flags, &result, KV_ZSET);
        else
            isnew = kv_z_add_one(&key, VARDATA_ANY(m), VARSIZE_ANY_EXHDR(m),
                                 DatumGetFloat8(scores[i]), flags, &result, KV_ZSET);
        if (isnew)
            added++;
    }
    PG_RETURN_INT64(added);
}

/* zincrby(key, member, increment) -> the new score */
Datum
kv_zincrby(PG_FUNCTION_ARGS)
{
    KVKey       key;
    text       *member = PG_GETARG_TEXT_PP(1);
    double      incr = PG_GETARG_FLOAT8(2);
    double      result;

    kv_z_check_score(incr, "increment");
    kv_key(PG_GETARG_TEXT_PP(0), &key);
    if (kv_tx_enabled())
        kv_tx_zwrite(&key, KV_ZW_ADD, VARDATA_ANY(member), VARSIZE_ANY_EXHDR(member),
                     incr, KV_Z_INCR, &result, KV_ZSET);
    else
        kv_z_add_one(&key, VARDATA_ANY(member), VARSIZE_ANY_EXHDR(member), incr,
                     KV_Z_INCR, &result, KV_ZSET);
    PG_RETURN_FLOAT8(result);
}

/* zrem(key, member) -> true if it was there */
Datum
kv_zrem(PG_FUNCTION_ARGS)
{
    KVKey       key;
    text       *member = PG_GETARG_TEXT_PP(1);
    double      unused;

    kv_key(PG_GETARG_TEXT_PP(0), &key);
    if (kv_tx_enabled())
        PG_RETURN_BOOL(kv_tx_zwrite(&key, KV_ZW_REM, VARDATA_ANY(member),
                                    VARSIZE_ANY_EXHDR(member), 0, 0, &unused, KV_ZSET));
    PG_RETURN_BOOL(kv_z_rem_one(&key, VARDATA_ANY(member), VARSIZE_ANY_EXHDR(member),
                                KV_ZSET));
}

/* zremrange_by_score(key, min, max) -> how many members went */
Datum
kv_zremrange_by_score(PG_FUNCTION_ARGS)
{
    KVKey       key;
    double      min = PG_GETARG_FLOAT8(1);
    double      max = PG_GETARG_FLOAT8(2);
    double      count;

    kv_z_check_score(min, "min");
    kv_z_check_score(max, "max");
    kv_key(PG_GETARG_TEXT_PP(0), &key);
    if (kv_tx_enabled())
    {
        kv_tx_zremrange(&key, min, max, &count);
        PG_RETURN_INT64((int64) count);
    }
    PG_RETURN_INT64(kv_z_remrange_one(&key, min, max));
}

/* ---------------------------------------------------------------------
 * SQL: reads
 *
 * A key this transaction has written sorted-set writes to is read from a copy
 * with those writes applied (tx.c), as KVZItems; any other from the store,
 * under a shared lock.
 * ---------------------------------------------------------------------
 */

/* zscore(key, member) -> score, or NULL */
Datum
kv_zscore(PG_FUNCTION_ARGS)
{
    KVKey       key;
    text       *member = PG_GETARG_TEXT_PP(1);
    KVZSet      zs;
    KVEntry    *e;
    dsa_pointer np;
    double      score;
    bool        found;

    kv_key(PG_GETARG_TEXT_PP(0), &key);
    if (kv_tx_zprobe(&key, KV_ZSET, VARDATA_ANY(member), VARSIZE_ANY_EXHDR(member),
                     &found, &score))
    {
        if (!found)
            PG_RETURN_NULL();
        PG_RETURN_FLOAT8(score);
    }
    e = kv_z_open(&key, false, &zs, KV_ZSET);
    if (e == NULL)
    {
        kv_count_miss();
        PG_RETURN_NULL();
    }
    np = kv_z_find(&zs, kv_z_hash(VARDATA_ANY(member), VARSIZE_ANY_EXHDR(member)),
                   VARDATA_ANY(member), VARSIZE_ANY_EXHDR(member));
    score = DsaPointerIsValid(np) ? ZN(np)->score : 0;
    kv_touch(e, GetCurrentTimestamp());
    kvh_release_lock(kv_index, e);
    if (!DsaPointerIsValid(np))
    {
        kv_count_miss();
        PG_RETURN_NULL();
    }
    kv_count_hit();
    PG_RETURN_FLOAT8(score);
}

static Datum
kv_zrank_common(FunctionCallInfo fcinfo, bool rev)
{
    KVKey       key;
    text       *member = PG_GETARG_TEXT_PP(1);
    KVZSet      zs;
    KVEntry    *e;
    KVZView     view;
    dsa_pointer np;
    int64       rank = -1;
    int         i;

    kv_key(PG_GETARG_TEXT_PP(0), &key);
    if (kv_tx_zlookup(&key, &view, KV_ZSET))
    {
        for (i = 0; i < view.count; i++)
            if (view.items[i].mlen == VARSIZE_ANY_EXHDR(member) &&
                memcmp(view.items[i].member, VARDATA_ANY(member), view.items[i].mlen) == 0)
                PG_RETURN_INT64(rev ? view.count - 1 - i : i);
        PG_RETURN_NULL();
    }
    e = kv_z_open(&key, false, &zs, KV_ZSET);
    if (e == NULL)
        PG_RETURN_NULL();
    np = kv_z_find(&zs, kv_z_hash(VARDATA_ANY(member), VARSIZE_ANY_EXHDR(member)),
                   VARDATA_ANY(member), VARSIZE_ANY_EXHDR(member));
    if (DsaPointerIsValid(np))
    {
        uint64      r = kv_z_rank(&zs, np);    /* 1-based */

        rank = rev ? (int64) (zs.count - r) : (int64) (r - 1);
    }
    kv_touch(e, GetCurrentTimestamp());
    kvh_release_lock(kv_index, e);
    if (rank < 0)
        PG_RETURN_NULL();
    PG_RETURN_INT64(rank);
}

/* zrank(key, member) -> 0-based rank by ascending score, or NULL */
Datum
kv_zrank(PG_FUNCTION_ARGS)
{
    return kv_zrank_common(fcinfo, false);
}

/* zrevrank(key, member) -> 0-based rank by descending score, or NULL */
Datum
kv_zrevrank(PG_FUNCTION_ARGS)
{
    return kv_zrank_common(fcinfo, true);
}

/* zcard(key) -> how many members, 0 if missing */
Datum
kv_zcard(PG_FUNCTION_ARGS)
{
    KVKey       key;
    KVZSet      zs;
    KVEntry    *e;
    KVZView     view;

    kv_key(PG_GETARG_TEXT_PP(0), &key);
    if (kv_tx_zlookup(&key, &view, KV_ZSET))
        PG_RETURN_INT64(view.count);
    e = kv_z_open(&key, false, &zs, KV_ZSET);
    if (e == NULL)
        PG_RETURN_INT64(0);
    kvh_release_lock(kv_index, e);
    PG_RETURN_INT64((int64) zs.count);
}

/* zcount(key, min, max) -> members with min <= score <= max */
Datum
kv_zcount(PG_FUNCTION_ARGS)
{
    KVKey       key;
    double      min = PG_GETARG_FLOAT8(1);
    double      max = PG_GETARG_FLOAT8(2);
    KVZSet      zs;
    KVEntry    *e;
    KVZView     view;
    uint64      first;
    uint64      last;
    int64       n = 0;
    int         i;

    kv_z_check_score(min, "min");
    kv_z_check_score(max, "max");
    kv_key(PG_GETARG_TEXT_PP(0), &key);
    if (kv_tx_zlookup(&key, &view, KV_ZSET))
    {
        for (i = 0; i < view.count; i++)
            if (view.items[i].score >= min && view.items[i].score <= max)
                n++;
        PG_RETURN_INT64(n);
    }
    e = kv_z_open(&key, false, &zs, KV_ZSET);
    if (e == NULL)
        PG_RETURN_INT64(0);
    if (DsaPointerIsValid(kv_z_first_ge(&zs, min, &first)) &&
        DsaPointerIsValid(kv_z_last_le(&zs, max, &last)) && last >= first)
        n = (int64) (last - first + 1);
    kvh_release_lock(kv_index, e);
    PG_RETURN_INT64(n);
}

static void
kv_z_emit(ReturnSetInfo *rsinfo, int64 rank, const char *m, Size mlen, double score)
{
    Datum       values[3];
    bool        nulls[3] = {false, false, false};

    values[0] = Int64GetDatum(rank);
    values[1] = PointerGetDatum(cstring_to_text_with_len(m, (int) mlen));
    values[2] = Float8GetDatum(score);
    tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, values, nulls);
}

/*
 * zrange(key, start, stop, rev DEFAULT false) -> SETOF (rank, member, score):
 * members by rank, 0-based and inclusive at both ends, negative counting from
 * the end (-1 is the last), as Valkey's ZRANGE. With rev, ranks count from the
 * highest score.
 */
static Datum
kv_zrange_common(FunctionCallInfo fcinfo, bool rev)
{
    ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
    KVKey       key;
    int64       start;
    int64       stop;
    KVZSet      zs;
    KVEntry    *e;
    KVZView     view;
    int64       count;
    int64       r;

    if (PG_ARGISNULL(0) || PG_ARGISNULL(1) || PG_ARGISNULL(2))
        ereport(ERROR,
                (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
                 errmsg("memkv key, start and stop cannot be null")));
    start = PG_GETARG_INT64(1);
    stop = PG_GETARG_INT64(2);
    InitMaterializedSRF(fcinfo, 0);
    kv_key(PG_GETARG_TEXT_PP(0), &key);
    if (kv_tx_zlookup(&key, &view, KV_ZSET))
    {
        count = view.count;
        if (start < 0)
            start += count;
        if (stop < 0)
            stop += count;
        start = Max(start, 0);
        stop = Min(stop, count - 1);
        for (r = start; r <= stop; r++)
        {
            KVZItem    *it = &view.items[rev ? count - 1 - r : r];

            kv_z_emit(rsinfo, r, it->member, it->mlen, it->score);
        }
        return (Datum) 0;
    }

    e = kv_z_open(&key, false, &zs, KV_ZSET);
    if (e == NULL)
        return (Datum) 0;
    count = (int64) zs.count;
    if (start < 0)
        start += count;
    if (stop < 0)
        stop += count;
    start = Max(start, 0);
    stop = Min(stop, count - 1);
    if (start <= stop)
    {
        dsa_pointer p = kv_z_by_rank(&zs, (uint64) (rev ? count - start : start + 1));

        for (r = start; r <= stop && DsaPointerIsValid(p); r++)
        {
            KVZNode    *n = ZN(p);

            kv_z_emit(rsinfo, r, zn_member(n), n->mlen, n->score);
            p = rev ? n->backward : zn_levels(n)[0].forward;
        }
    }
    kv_touch(e, GetCurrentTimestamp());
    kvh_release_lock(kv_index, e);
    return (Datum) 0;
}

Datum
kv_zrange(PG_FUNCTION_ARGS)
{
    return kv_zrange_common(fcinfo, !PG_ARGISNULL(3) && PG_GETARG_BOOL(3));
}

/* zrevrange(key, start, stop): zrange with rev, under Valkey's old name */
Datum
kv_zrevrange(PG_FUNCTION_ARGS)
{
    return kv_zrange_common(fcinfo, true);
}

/*
 * zrange_by_score(key, min, max, rev DEFAULT false, lim DEFAULT NULL,
 * off DEFAULT 0) -> SETOF (rank, member, score): members with
 * min <= score <= max, lowest first (highest with rev), skipping off of them
 * and returning at most lim. rank is as zrange's.
 */
Datum
kv_zrange_by_score(PG_FUNCTION_ARGS)
{
    ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
    KVKey       key;
    double      min = PG_GETARG_FLOAT8(1);
    double      max = PG_GETARG_FLOAT8(2);
    bool        rev = !PG_ARGISNULL(3) && PG_GETARG_BOOL(3);
    int64       lim = PG_ARGISNULL(4) ? PG_INT64_MAX : PG_GETARG_INT64(4);
    int64       off = PG_ARGISNULL(5) ? 0 : PG_GETARG_INT64(5);
    KVZSet      zs;
    KVEntry    *e;
    KVZView     view;
    int64       emitted = 0;

    if (PG_ARGISNULL(0) || PG_ARGISNULL(1) || PG_ARGISNULL(2))
        ereport(ERROR,
                (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
                 errmsg("memkv key, min and max cannot be null")));
    kv_z_check_score(min, "min");
    kv_z_check_score(max, "max");
    if (lim < 0 || off < 0)
        ereport(ERROR,
                (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                 errmsg("memkv zrange_by_score lim and off cannot be negative")));
    InitMaterializedSRF(fcinfo, 0);
    kv_key(PG_GETARG_TEXT_PP(0), &key);
    if (kv_tx_zlookup(&key, &view, KV_ZSET))
    {
        int64       i;
        int64       seen = 0;

        for (i = 0; i < view.count && emitted < lim; i++)
        {
            int64       idx = rev ? view.count - 1 - i : i;
            KVZItem    *it = &view.items[idx];

            if (it->score < min || it->score > max)
                continue;
            if (seen++ < off)
                continue;
            kv_z_emit(rsinfo, i, it->member, it->mlen, it->score);
            emitted++;
        }
        return (Datum) 0;
    }

    e = kv_z_open(&key, false, &zs, KV_ZSET);
    if (e == NULL)
        return (Datum) 0;
    if (!rev)
    {
        uint64      rank;
        dsa_pointer p = kv_z_first_ge(&zs, min, &rank);

        for (; DsaPointerIsValid(p) && ZN(p)->score <= max && emitted < lim;
             p = zn_levels(ZN(p))[0].forward, rank++)
        {
            KVZNode    *n = ZN(p);

            if (off > 0)
            {
                off--;
                continue;
            }
            kv_z_emit(rsinfo, (int64) rank - 1, zn_member(n), n->mlen, n->score);
            emitted++;
        }
    }
    else
    {
        uint64      rank;
        dsa_pointer p = kv_z_last_le(&zs, max, &rank);

        for (; DsaPointerIsValid(p) && ZN(p)->score >= min && emitted < lim;
             p = ZN(p)->backward, rank--)
        {
            KVZNode    *n = ZN(p);

            if (off > 0)
            {
                off--;
                continue;
            }
            kv_z_emit(rsinfo, (int64) (zs.count - rank), zn_member(n), n->mlen, n->score);
            emitted++;
        }
    }
    kv_touch(e, GetCurrentTimestamp());
    kvh_release_lock(kv_index, e);
    return (Datum) 0;
}

/* ---------------------------------------------------------------------
 * SQL: sets
 * ---------------------------------------------------------------------
 */

/* sadd(key, member) -> true if the member is new */
Datum
kv_sadd(PG_FUNCTION_ARGS)
{
    KVKey       key;
    text       *member = PG_GETARG_TEXT_PP(1);
    double      unused;

    kv_key(PG_GETARG_TEXT_PP(0), &key);
    if (kv_tx_enabled())
        PG_RETURN_BOOL(kv_tx_zwrite(&key, KV_ZW_ADD, VARDATA_ANY(member),
                                    VARSIZE_ANY_EXHDR(member), 0, 0, &unused, KV_SET));
    PG_RETURN_BOOL(kv_z_add_one(&key, VARDATA_ANY(member), VARSIZE_ANY_EXHDR(member),
                                0, 0, &unused, KV_SET));
}

/* srem(key, member) -> true if it was there */
Datum
kv_srem(PG_FUNCTION_ARGS)
{
    KVKey       key;
    text       *member = PG_GETARG_TEXT_PP(1);
    double      unused;

    kv_key(PG_GETARG_TEXT_PP(0), &key);
    if (kv_tx_enabled())
        PG_RETURN_BOOL(kv_tx_zwrite(&key, KV_ZW_REM, VARDATA_ANY(member),
                                    VARSIZE_ANY_EXHDR(member), 0, 0, &unused, KV_SET));
    PG_RETURN_BOOL(kv_z_rem_one(&key, VARDATA_ANY(member), VARSIZE_ANY_EXHDR(member),
                                KV_SET));
}

/* sismember(key, member) -> true if it is there */
Datum
kv_sismember(PG_FUNCTION_ARGS)
{
    KVKey       key;
    text       *member = PG_GETARG_TEXT_PP(1);
    KVZSet      zs;
    KVEntry    *e;
    bool        found;
    double      unused;

    kv_key(PG_GETARG_TEXT_PP(0), &key);
    if (kv_tx_zprobe(&key, KV_SET, VARDATA_ANY(member), VARSIZE_ANY_EXHDR(member),
                     &found, &unused))
        PG_RETURN_BOOL(found);
    e = kv_z_open(&key, false, &zs, KV_SET);
    if (e == NULL)
    {
        kv_count_miss();
        PG_RETURN_BOOL(false);
    }
    found = DsaPointerIsValid(kv_z_find(&zs, kv_z_hash(VARDATA_ANY(member),
                                                       VARSIZE_ANY_EXHDR(member)),
                                        VARDATA_ANY(member), VARSIZE_ANY_EXHDR(member)));
    kv_touch(e, GetCurrentTimestamp());
    kvh_release_lock(kv_index, e);
    if (found)
        kv_count_hit();
    else
        kv_count_miss();
    PG_RETURN_BOOL(found);
}

/* scard(key) -> how many members, 0 if missing */
Datum
kv_scard(PG_FUNCTION_ARGS)
{
    KVKey       key;
    KVZSet      zs;
    KVEntry    *e;
    KVZView     view;

    kv_key(PG_GETARG_TEXT_PP(0), &key);
    if (kv_tx_zlookup(&key, &view, KV_SET))
        PG_RETURN_INT64(view.count);
    e = kv_z_open(&key, false, &zs, KV_SET);
    if (e == NULL)
        PG_RETURN_INT64(0);
    kvh_release_lock(kv_index, e);
    PG_RETURN_INT64((int64) zs.count);
}

/* smembers(key) -> SETOF member, in bytewise order */
Datum
kv_smembers(PG_FUNCTION_ARGS)
{
    ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
    KVKey       key;
    KVZSet      zs;
    KVEntry    *e;
    KVZView     view;
    dsa_pointer p;
    Datum       value;
    bool        isnull = false;
    int64       i;

    InitMaterializedSRF(fcinfo, MAT_SRF_USE_EXPECTED_DESC);
    kv_key(PG_GETARG_TEXT_PP(0), &key);
    if (kv_tx_zlookup(&key, &view, KV_SET))
    {
        for (i = 0; i < view.count; i++)
        {
            value = PointerGetDatum(cstring_to_text_with_len(view.items[i].member,
                                                             (int) view.items[i].mlen));
            tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, &value, &isnull);
        }
        return (Datum) 0;
    }
    e = kv_z_open(&key, false, &zs, KV_SET);
    if (e == NULL)
        return (Datum) 0;
    for (p = zn_levels(ZN(zs.head))[0].forward; DsaPointerIsValid(p);
         p = zn_levels(ZN(p))[0].forward)
    {
        KVZNode    *n = ZN(p);

        value = PointerGetDatum(cstring_to_text_with_len(zn_member(n), (int) n->mlen));
        tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, &value, &isnull);
    }
    kv_touch(e, GetCurrentTimestamp());
    kvh_release_lock(kv_index, e);
    return (Datum) 0;
}

/* ---------------------------------------------------------------------
 * For tx.c: a set's members, in order, copied out
 * ---------------------------------------------------------------------
 */

/*
 * One member's score in a key's sorted set in the store: true and *score if
 * it is there. A missing key is an empty set; another kind is an error.
 */
bool
kv_z_member(const KVKey *key, const char *m, Size mlen, double *score, KVType type)
{
    KVZSet      zs;
    KVEntry    *e = kv_z_open(key, false, &zs, type);
    dsa_pointer np;

    if (e == NULL)
        return false;
    np = kv_z_find(&zs, kv_z_hash(m, mlen), m, mlen);
    if (DsaPointerIsValid(np))
        *score = ZN(np)->score;
    kvh_release_lock(kv_index, e);
    return DsaPointerIsValid(np);
}

/*
 * How many members a key's set of this type has in the store: 0 if it is
 * missing or holds another kind of value (no error).
 */
int64
kv_z_count(const KVKey *key, KVType type)
{
    KVEntry    *e = kv_find(key, false);
    KVZSet      zs;
    int64       n = 0;

    if (e == NULL)
        return 0;
    if (e->type == type && !kv_expired(e, GetCurrentTimestamp()))
    {
        memcpy(&zs, kv_entry_value(e), sizeof(KVZSet));
        n = (int64) zs.count;
    }
    kvh_release_lock(kv_index, e);
    return n;
}

/*
 * Copy a key's live sorted set into view (in score order). Returns false if
 * the key is missing; another kind of value is an error.
 */
bool
kv_z_copy(const KVKey *key, KVZView *view, KVType type)
{
    KVZSet      zs;
    KVEntry    *e = kv_z_open(key, false, &zs, type);
    dsa_pointer p;
    int64       i = 0;

    view->count = 0;
    view->items = NULL;
    if (e == NULL)
        return false;
    view->items = palloc(sizeof(KVZItem) * Max(zs.count, 1));
    for (p = zn_levels(ZN(zs.head))[0].forward; DsaPointerIsValid(p);
         p = zn_levels(ZN(p))[0].forward)
    {
        KVZNode    *n = ZN(p);

        view->items[i].score = n->score;
        view->items[i].mlen = n->mlen;
        view->items[i].member = palloc(Max(n->mlen, 1));
        memcpy(view->items[i].member, zn_member(n), n->mlen);
        i++;
    }
    view->count = i;
    kvh_release_lock(kv_index, e);
    return true;
}

/* ---------------------------------------------------------------------
 * verify()
 * ---------------------------------------------------------------------
 */

/*
 * Check one set: its order, its backward links, the spans at every level, its
 * count, and that every node is in the hash table exactly once (and for a set,
 * KV_SET, that every score is 0). Reports each problem through report, and
 * every allocation through node (so that verify can check no two things share
 * one).
 */
void
kv_z_verify(const char *value, Size len, KVType type,
            void (*report) (void *arg, const char *problem), void *arg,
            void (*node) (void *arg, dsa_pointer p), void *nodearg)
{
    KVZSet      zs;
    dsa_pointer *order;
    uint64      n = 0;
    uint64      cap;
    dsa_pointer p;
    dsa_pointer prev = InvalidDsaPointer;
    int         i;
    uint64      inhash = 0;
    dsa_pointer *b;

    if (len != sizeof(KVZSet))
    {
        report(arg, "a sorted set's header is the wrong size");
        return;
    }
    memcpy(&zs, value, sizeof(zs));
    if (!DsaPointerIsValid(zs.head) || !DsaPointerIsValid(zs.buckets) ||
        zs.nbuckets == 0 || (zs.nbuckets & (zs.nbuckets - 1)) != 0 ||
        zs.level < 1 || zs.level > ZN(zs.head)->nlevel || ZN(zs.head)->nlevel > KV_ZMAXLEVEL)
    {
        report(arg, "a sorted set's header is not valid");
        return;
    }
    node(nodearg, zs.head);
    node(nodearg, zs.buckets);

    /* level 0, in order: position i + 1 is rank i + 1 */
    cap = zs.count + 2;
    order = palloc(sizeof(dsa_pointer) * cap);
    order[0] = zs.head;
    for (p = zn_levels(ZN(zs.head))[0].forward; DsaPointerIsValid(p);
         p = zn_levels(ZN(p))[0].forward)
    {
        KVZNode    *nd = ZN(p);

        if (++n >= cap)
        {
            report(arg, "a sorted set has more members than it counts");
            pfree(order);
            return;
        }
        order[n] = p;
        node(nodearg, p);
        if (nd->nlevel < 1 || nd->nlevel > KV_ZMAXLEVEL)
            report(arg, "a sorted set node has a bad level");
        if (nd->backward != prev)
            report(arg, "a sorted set node's backward link is wrong");
        if (DsaPointerIsValid(prev) &&
            kv_z_cmp(ZN(prev), nd->score, zn_member(nd), nd->mlen) >= 0)
            report(arg, "a sorted set is out of order");
        if (nd->mhash != kv_z_hash(zn_member(nd), nd->mlen))
            report(arg, "a sorted set member's hash is wrong");
        if (kv_z_find(&zs, nd->mhash, zn_member(nd), nd->mlen) != p)
            report(arg, "a sorted set member is not in its hash table");
        if (type == KV_SET && nd->score != 0)
            report(arg, "a set member has a score");
        prev = p;
    }
    if (n != zs.count)
        report(arg, "a sorted set's count is wrong");
    if (zs.tail != prev)
        report(arg, "a sorted set's tail is wrong");

    /* every level: each span is the distance in ranks to the next node */
    for (i = 0; i < zs.level; i++)
    {
        dsa_pointer x = zs.head;
        uint64      r = 0;

        for (;;)
        {
            KVZLevel   *lx = zn_levels(ZN(x));

            if (!DsaPointerIsValid(lx[i].forward))
                break;
            r += lx[i].span;
            if (r > n || order[r] != lx[i].forward || ZN(lx[i].forward)->nlevel <= i)
            {
                report(arg, "a sorted set's spans are wrong");
                break;
            }
            x = lx[i].forward;
        }
    }

    /* the hash table holds the members and nothing else */
    b = dsa_get_address(kv_dsa, zs.buckets);
    for (i = 0; i < (int) zs.nbuckets; i++)
        for (p = b[i]; DsaPointerIsValid(p) && inhash <= n; p = ZN(p)->hnext)
            inhash++;
    if (inhash != n)
        report(arg, "a sorted set's hash table doesn't hold its members");
    pfree(order);
}

/* ---------------------------------------------------------------------
 * Several members at once, and trimming by rank
 * ---------------------------------------------------------------------
 */

/* A text[] of members, detoasted; no NULLs. */
static int
kv_z_texts(ArrayType *arr, text ***out)
{
    Datum      *elems;
    int         n = kv_varlena_array(arr, "members", TEXTOID, &elems);
    int         i;

    *out = palloc(sizeof(text *) * Max(n, 1));
    for (i = 0; i < n; i++)
        (*out)[i] = DatumGetTextPP(elems[i]);
    return n;
}

/* sadd, srem and zrem of several members: how many were added or removed. */
static Datum
kv_z_write_many(FunctionCallInfo fcinfo, int what, KVType type)
{
    KVKey       key;
    text      **members;
    int         n = kv_z_texts(PG_GETARG_ARRAYTYPE_P(1), &members);
    int         i;
    int64       changed = 0;
    double      unused;

    kv_key(PG_GETARG_TEXT_PP(0), &key);
    for (i = 0; i < n; i++)
    {
        const char *m = VARDATA_ANY(members[i]);
        Size        mlen = VARSIZE_ANY_EXHDR(members[i]);
        bool        did;

        if (kv_tx_enabled())
            did = kv_tx_zwrite(&key, what, m, mlen, 0, 0, &unused, type);
        else if (what == KV_ZW_ADD)
            did = kv_z_add_one(&key, m, mlen, 0, 0, &unused, type);
        else
            did = kv_z_rem_one(&key, m, mlen, type);
        if (did)
            changed++;
    }
    PG_RETURN_INT64(changed);
}

/* sadd(key, members text[]) -> how many are new */
Datum
kv_sadd_many(PG_FUNCTION_ARGS)
{
    return kv_z_write_many(fcinfo, KV_ZW_ADD, KV_SET);
}

/* srem(key, members text[]) -> how many were there */
Datum
kv_srem_many(PG_FUNCTION_ARGS)
{
    return kv_z_write_many(fcinfo, KV_ZW_REM, KV_SET);
}

/* zrem(key, members text[]) -> how many were there */
Datum
kv_zrem_many(PG_FUNCTION_ARGS)
{
    return kv_z_write_many(fcinfo, KV_ZW_REM, KV_ZSET);
}

/*
 * zremrange_by_rank(key, start, stop) -> how many members went: those at
 * ranks start..stop, counted as zrange counts them. It acts on the set as it
 * is when it runs, so like a pop it is refused with memkv.transactional on.
 */
Datum
kv_zremrange_by_rank(PG_FUNCTION_ARGS)
{
    KVKey       key;
    int64       start = PG_GETARG_INT64(1);
    int64       stop = PG_GETARG_INT64(2);
    KVZSet      zs;
    KVEntry    *e;
    int64       count;
    int64       n = 0;
    dsa_pointer p;

    if (kv_tx_enabled())
        kv_refuse_in_tx("trim a sorted set by rank");
    kv_key(PG_GETARG_TEXT_PP(0), &key);
    e = kv_z_open(&key, true, &zs, KV_ZSET);
    if (e == NULL)
        PG_RETURN_INT64(0);
    count = (int64) zs.count;
    if (start < 0)
        start += count;
    if (stop < 0)
        stop += count;
    start = Max(start, 0);
    stop = Min(stop, count - 1);
    if (start > stop)
    {
        kvh_release_lock(kv_index, e);
        PG_RETURN_INT64(0);
    }
    p = kv_z_by_rank(&zs, (uint64) start + 1);
    while (DsaPointerIsValid(p) && n < stop - start + 1)
    {
        KVZNode    *node = ZN(p);
        dsa_pointer next = zn_levels(node)[0].forward;

        kv_z_unlink(&zs, p);
        kv_z_hash_remove(&zs, p);
        kv_raw_free(p, zn_size_of(node));
        p = next;
        n++;
    }
    kv_z_save(e, &zs);
    if (zs.count == 0)
        kv_z_drop(e);
    else
        kvh_release_lock(kv_index, e);
    PG_RETURN_INT64(n);
}

/* ---------------------------------------------------------------------
 * Pops and random members
 *
 * A pop takes what it returns when it runs, under the key's lock, so two
 * sessions never get the same member; with memkv.transactional on, where
 * writes wait for the commit, it is refused as lpop and rpop are.
 * ---------------------------------------------------------------------
 */

static int
kv_uint64_cmp(const void *a, const void *b)
{
    uint64      x = *(const uint64 *) a;
    uint64      y = *(const uint64 *) b;

    return (x > y) - (x < y);
}

/* k distinct numbers from 1..n (k <= n), chosen at random, in ascending order. */
static uint64 *
kv_random_ranks(uint64 n, uint64 k)
{
    uint64     *r = palloc(sizeof(uint64) * Max(k, 1));
    uint64      have = 0;
    uint64      i;

    if (k * 2 >= n)
    {
        /* most of them: walk 1..n, taking each with the chance that's left */
        for (i = 1; i <= n && have < k; i++)
            if (pg_prng_uint64_range(&pg_global_prng_state, 0, n - i) < k - have)
                r[have++] = i;
        return r;
    }
    /* a few of many: draw, and draw again for any that came up twice */
    while (have < k)
    {
        uint64      j;

        for (i = have; i < k; i++)
            r[i] = pg_prng_uint64_range(&pg_global_prng_state, 1, n);
        qsort(r, k, sizeof(uint64), kv_uint64_cmp);
        for (i = 1, j = 1; i < k; i++)
            if (r[i] != r[j - 1])
                r[j++] = r[i];
        have = (k == 0) ? 0 : j;
    }
    return r;
}

/*
 * One row of (member, score), or of member alone: the result's tuple
 * descriptor has one column or two, and takes as many of the values.
 */
static void
kv_z_emit_member(ReturnSetInfo *rsinfo, const char *m, Size mlen, double score)
{
    Datum       values[2];
    bool        nulls[2] = {false, false};

    values[0] = PointerGetDatum(cstring_to_text_with_len(m, (int) mlen));
    values[1] = Float8GetDatum(score);
    tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, values, nulls);
}

/*
 * Take members out of a locked set: the count lowest (which < 0), highest
 * (which > 0), or random ones (which == 0); for the first two only while the
 * score is within bound, if bounded. They are copied out first, and only then
 * is the set changed, so running out of memory changes nothing. Returns how
 * many were taken, in *items. Releases the lock (and drops an emptied key).
 */
static int64
kv_z_take(KVEntry *e, KVZSet *zs, int which, int64 count, bool bounded,
          double bound, KVZItem **items)
{
    int64       k = Min(count, (int64) zs->count);
    dsa_pointer *nodes = palloc(sizeof(dsa_pointer) * Max(k, 1));
    int64       n = 0;
    int64       i;

    *items = palloc(sizeof(KVZItem) * Max(k, 1));
    if (which == 0)
    {
        uint64     *ranks = kv_random_ranks(zs->count, (uint64) k);

        for (i = 0; i < k; i++)
            nodes[n++] = kv_z_by_rank(zs, ranks[i]);
    }
    else
    {
        dsa_pointer p = which > 0 ? zs->tail : zn_levels(ZN(zs->head))[0].forward;

        while (n < k && DsaPointerIsValid(p))
        {
            KVZNode    *node = ZN(p);

            if (bounded && (which > 0 ? node->score < bound : node->score > bound))
                break;
            nodes[n++] = p;
            p = which > 0 ? node->backward : zn_levels(node)[0].forward;
        }
    }
    for (i = 0; i < n; i++)
    {
        KVZNode    *node = ZN(nodes[i]);

        (*items)[i].score = node->score;
        (*items)[i].mlen = node->mlen;
        (*items)[i].member = palloc(Max(node->mlen, 1));
        memcpy((*items)[i].member, zn_member(node), node->mlen);
    }

    /* nothing below can fail */
    for (i = 0; i < n; i++)
    {
        KVZNode    *node = ZN(nodes[i]);

        kv_z_unlink(zs, nodes[i]);
        kv_z_hash_remove(zs, nodes[i]);
        kv_raw_free(nodes[i], zn_size_of(node));
    }
    if (n > 0)
        kv_z_save(e, zs);
    if (n > 0 && zs->count == 0)
        kv_z_drop(e);
    else
        kvh_release_lock(kv_index, e);
    return n;
}

/*
 * zpopmin(key, count DEFAULT 1, max_score DEFAULT NULL) and zpopmax(key, count
 * DEFAULT 1, min_score DEFAULT NULL) -> SETOF (member, score): the members
 * with the lowest (highest) scores, taken out of the set. With a bound, only
 * members whose score is within it: a worker pops the jobs that are due.
 * spop(key, count DEFAULT 1) -> SETOF member: random members, taken out.
 */
static Datum
kv_z_pop_common(FunctionCallInfo fcinfo, int which, KVType type)
{
    ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
    KVKey       key;
    int64       count;
    bool        bounded = (which != 0 && !PG_ARGISNULL(2));
    double      bound = 0;
    KVZSet      zs;
    KVEntry    *e;
    KVZItem    *items;
    int64       n;
    int64       i;

    if (PG_ARGISNULL(0) || PG_ARGISNULL(1))
        ereport(ERROR,
                (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
                 errmsg("memkv key and count cannot be null")));
    count = PG_GETARG_INT64(1);
    if (count < 0)
        ereport(ERROR,
                (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                 errmsg("memkv count cannot be negative")));
    if (bounded)
    {
        bound = PG_GETARG_FLOAT8(2);
        kv_z_check_score(bound, which > 0 ? "min_score" : "max_score");
    }
    if (kv_tx_enabled())
        kv_refuse_in_tx(type == KV_SET ? "pop from a set" : "pop from a sorted set");

    InitMaterializedSRF(fcinfo, type == KV_SET ? MAT_SRF_USE_EXPECTED_DESC : 0);
    kv_key(PG_GETARG_TEXT_PP(0), &key);
    e = kv_z_open(&key, true, &zs, type);
    if (e == NULL)
        return (Datum) 0;
    n = kv_z_take(e, &zs, which, count, bounded, bound, &items);
    for (i = 0; i < n; i++)
        kv_z_emit_member(rsinfo, items[i].member, items[i].mlen, items[i].score);
    return (Datum) 0;
}

Datum
kv_zpopmin(PG_FUNCTION_ARGS)
{
    return kv_z_pop_common(fcinfo, -1, KV_ZSET);
}

Datum
kv_zpopmax(PG_FUNCTION_ARGS)
{
    return kv_z_pop_common(fcinfo, 1, KV_ZSET);
}

Datum
kv_spop(PG_FUNCTION_ARGS)
{
    return kv_z_pop_common(fcinfo, 0, KV_SET);
}

/*
 * srandmember(key, count DEFAULT 1) -> SETOF member, and zrandmember(key,
 * count DEFAULT 1) -> SETOF (member, score): up to count different members,
 * chosen at random, left where they are.
 */
static Datum
kv_z_random_common(FunctionCallInfo fcinfo, KVType type)
{
    ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
    KVKey       key;
    int64       count = PG_GETARG_INT64(1);
    KVZSet      zs;
    KVEntry    *e;
    KVZView     view;
    uint64     *ranks;
    int64       k;
    int64       i;

    if (count < 0)
        ereport(ERROR,
                (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                 errmsg("memkv count cannot be negative")));
    InitMaterializedSRF(fcinfo, type == KV_SET ? MAT_SRF_USE_EXPECTED_DESC : 0);
    kv_key(PG_GETARG_TEXT_PP(0), &key);
    if (kv_tx_zlookup(&key, &view, type))
    {
        k = Min(count, view.count);
        ranks = kv_random_ranks((uint64) view.count, (uint64) k);
        for (i = 0; i < k; i++)
        {
            KVZItem    *it = &view.items[ranks[i] - 1];

            kv_z_emit_member(rsinfo, it->member, it->mlen, it->score);
        }
        return (Datum) 0;
    }
    e = kv_z_open(&key, false, &zs, type);
    if (e == NULL)
        return (Datum) 0;
    k = Min(count, (int64) zs.count);
    ranks = kv_random_ranks(zs.count, (uint64) k);
    for (i = 0; i < k; i++)
    {
        KVZNode    *node = ZN(kv_z_by_rank(&zs, ranks[i]));

        kv_z_emit_member(rsinfo, zn_member(node), node->mlen, node->score);
    }
    kv_touch(e, GetCurrentTimestamp());
    kvh_release_lock(kv_index, e);
    return (Datum) 0;
}

Datum
kv_srandmember(PG_FUNCTION_ARGS)
{
    return kv_z_random_common(fcinfo, KV_SET);
}

Datum
kv_zrandmember(PG_FUNCTION_ARGS)
{
    return kv_z_random_common(fcinfo, KV_ZSET);
}

/* ---------------------------------------------------------------------
 * Several members asked about at once
 * ---------------------------------------------------------------------
 */

/*
 * smismember(key, members text[]) -> boolean[], and zmscore(key, members
 * text[]) -> float8[] with NULL for a member that isn't there: in the order
 * of the members given, under one lock.
 */
static Datum
kv_z_lookup_many(FunctionCallInfo fcinfo, KVType type)
{
    KVKey       key;
    text      **members;
    int         n = kv_z_texts(PG_GETARG_ARRAYTYPE_P(1), &members);
    Datum      *vals = palloc(sizeof(Datum) * Max(n, 1));
    bool       *nulls = palloc0(sizeof(bool) * Max(n, 1));
    KVZSet      zs;
    KVEntry    *e = NULL;
    bool        pending = false;
    int         i;
    int         dims[1];
    int         lbs[1] = {1};

    kv_key(PG_GETARG_TEXT_PP(0), &key);
    if (n == 0)
        PG_RETURN_ARRAYTYPE_P(construct_empty_array(type == KV_SET ? BOOLOID : FLOAT8OID));

    for (i = 0; i < n; i++)
    {
        const char *m = VARDATA_ANY(members[i]);
        Size        mlen = VARSIZE_ANY_EXHDR(members[i]);
        bool        found = false;
        double      score = 0;

        if (i == 0)
        {
            /* a key this transaction has written is read from its view */
            pending = kv_tx_zprobe(&key, type, m, mlen, &found, &score);
            if (!pending)
                e = kv_z_open(&key, false, &zs, type);
        }
        else if (pending)
            (void) kv_tx_zprobe(&key, type, m, mlen, &found, &score);
        if (!pending)
        {
            dsa_pointer np = e ? kv_z_find(&zs, kv_z_hash(m, mlen), m, mlen) :
                InvalidDsaPointer;

            found = DsaPointerIsValid(np);
            if (found)
                score = ZN(np)->score;
            if (found)
                kv_count_hit();
            else
                kv_count_miss();
        }
        if (type == KV_SET)
            vals[i] = BoolGetDatum(found);
        else
        {
            vals[i] = Float8GetDatum(score);
            nulls[i] = !found;
        }
    }
    if (e != NULL)
    {
        kv_touch(e, GetCurrentTimestamp());
        kvh_release_lock(kv_index, e);
    }
    dims[0] = n;
    if (type == KV_SET)
        PG_RETURN_ARRAYTYPE_P(construct_md_array(vals, nulls, 1, dims, lbs, BOOLOID,
                                                 1, true, TYPALIGN_CHAR));
    PG_RETURN_ARRAYTYPE_P(construct_md_array(vals, nulls, 1, dims, lbs, FLOAT8OID,
                                             sizeof(float8), FLOAT8PASSBYVAL,
                                             TYPALIGN_DOUBLE));
}

Datum
kv_smismember(PG_FUNCTION_ARGS)
{
    return kv_z_lookup_many(fcinfo, KV_SET);
}

Datum
kv_zmscore(PG_FUNCTION_ARGS)
{
    return kv_z_lookup_many(fcinfo, KV_ZSET);
}

/* ---------------------------------------------------------------------
 * Sets combined: sinter, sunion, sdiff, sintercard
 *
 * A set's members are kept in bytewise order, and that is the order these
 * work in and return. Each set is read under its own lock, one after another,
 * so the result is not a snapshot of all of them at one moment.
 * ---------------------------------------------------------------------
 */

static int
kv_member_cmp(const char *a, Size alen, const char *b, Size blen)
{
    int         c = memcmp(a, b, Min(alen, blen));

    if (c != 0)
        return c;
    return (alen > blen) - (alen < blen);
}

static int
kv_zitem_cmp(const void *a, const void *b)
{
    const KVZItem *x = a;
    const KVZItem *y = b;

    return kv_member_cmp(x->member, x->mlen, y->member, y->mlen);
}

/* A set as this session sees it, copied out; empty if the key is missing. */
static void
kv_s_view(const KVKey *key, KVZView *view)
{
    if (!kv_tx_zlookup(key, view, KV_SET))
        (void) kv_z_copy(key, view, KV_SET);
}

/* How many members a set has, as this session sees it (0 for another kind). */
static int64
kv_s_size(const KVKey *key)
{
    KVZView     view;

    if (kv_tx_zlookup(key, &view, KV_SET))
        return view.count;
    return kv_z_count(key, KV_SET);
}

/*
 * Keep of cand only the members that are in the key's set (keep_members), or
 * only those that aren't. cand stays in order.
 */
static void
kv_s_filter(const KVKey *key, KVZView *cand, bool keep_members)
{
    KVZView     other;
    KVZSet      zs;
    KVEntry    *e;
    int64       i;
    int64       j = 0;
    int64       o = 0;

    if (kv_tx_zlookup(key, &other, KV_SET))
    {
        /* two ordered lists: walk them together */
        for (i = 0; i < cand->count; i++)
        {
            KVZItem    *it = &cand->items[i];
            int         c = 1;

            while (o < other.count &&
                   (c = kv_member_cmp(other.items[o].member, other.items[o].mlen,
                                      it->member, it->mlen)) < 0)
                o++;
            if ((o < other.count && c == 0) == keep_members)
                cand->items[j++] = *it;
        }
        cand->count = j;
        return;
    }
    e = kv_z_open(key, false, &zs, KV_SET);
    if (e == NULL)
    {
        if (keep_members)
            cand->count = 0;
        return;
    }
    for (i = 0; i < cand->count; i++)
    {
        KVZItem    *it = &cand->items[i];
        bool        found = DsaPointerIsValid(kv_z_find(&zs, kv_z_hash(it->member, it->mlen),
                                                        it->member, it->mlen));

        if (found == keep_members)
            cand->items[j++] = *it;
    }
    cand->count = j;
    kv_touch(e, GetCurrentTimestamp());
    kvh_release_lock(kv_index, e);
}

#define KV_S_INTER  0
#define KV_S_UNION  1
#define KV_S_DIFF   2

/* The members of sets combined, in order. */
static void
kv_s_combine(ArrayType *arr, int how, KVZView *result)
{
    Datum      *elems;
    int         n = kv_varlena_array(arr, "keys", TEXTOID, &elems);
    KVKey      *keys;
    int         base = 0;
    int         i;

    if (n == 0)
        ereport(ERROR,
                (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                 errmsg("memkv needs at least one set")));
    keys = palloc(sizeof(KVKey) * n);
    for (i = 0; i < n; i++)
        kv_key(DatumGetTextPP(elems[i]), &keys[i]);

    if (how == KV_S_UNION)
    {
        int64       total = 0;
        int64       j = 0;
        KVZView    *views = palloc(sizeof(KVZView) * n);
        int64       k;

        for (i = 0; i < n; i++)
        {
            kv_s_view(&keys[i], &views[i]);
            total += views[i].count;
        }
        result->items = palloc(sizeof(KVZItem) * Max(total, 1));
        for (i = 0; i < n; i++)
            for (k = 0; k < views[i].count; k++)
                result->items[j++] = views[i].items[k];
        qsort(result->items, total, sizeof(KVZItem), kv_zitem_cmp);
        for (k = 0, j = 0; k < total; k++)
            if (j == 0 || kv_zitem_cmp(&result->items[j - 1], &result->items[k]) != 0)
                result->items[j++] = result->items[k];
        result->count = j;
        return;
    }

    /*
     * An intersection starts from the smallest set, so that a small set
     * against a large one never copies the large one; a difference from the
     * first. The others are then only asked about its members.
     */
    if (how == KV_S_INTER)
    {
        int64       least = PG_INT64_MAX;

        for (i = 0; i < n; i++)
        {
            int64       size = kv_s_size(&keys[i]);

            if (size < least)
            {
                least = size;
                base = i;
            }
        }
    }
    kv_s_view(&keys[base], result);
    for (i = 0; i < n; i++)
        if (i != base)
            kv_s_filter(&keys[i], result, how == KV_S_INTER);
}

static Datum
kv_s_combine_rows(FunctionCallInfo fcinfo, int how)
{
    ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
    KVZView     result;
    int64       i;

    InitMaterializedSRF(fcinfo, MAT_SRF_USE_EXPECTED_DESC);
    kv_s_combine(PG_GETARG_ARRAYTYPE_P(0), how, &result);
    for (i = 0; i < result.count; i++)
        kv_z_emit_member(rsinfo, result.items[i].member, result.items[i].mlen, 0);
    return (Datum) 0;
}

/* sinter(keys text[]) -> SETOF member: the members every set has */
Datum
kv_sinter(PG_FUNCTION_ARGS)
{
    return kv_s_combine_rows(fcinfo, KV_S_INTER);
}

/* sunion(keys text[]) -> SETOF member: the members any of the sets has */
Datum
kv_sunion(PG_FUNCTION_ARGS)
{
    return kv_s_combine_rows(fcinfo, KV_S_UNION);
}

/* sdiff(keys text[]) -> SETOF member: the first set's that no other set has */
Datum
kv_sdiff(PG_FUNCTION_ARGS)
{
    return kv_s_combine_rows(fcinfo, KV_S_DIFF);
}

/* sintercard(keys text[], lim DEFAULT NULL) -> how many sinter returns, at most lim */
Datum
kv_sintercard(PG_FUNCTION_ARGS)
{
    KVZView     result;
    int64       lim = PG_ARGISNULL(1) ? PG_INT64_MAX : PG_GETARG_INT64(1);

    if (PG_ARGISNULL(0))
        ereport(ERROR,
                (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
                 errmsg("memkv keys cannot be null")));
    if (lim < 0)
        ereport(ERROR,
                (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                 errmsg("memkv lim cannot be negative")));
    kv_s_combine(PG_GETARG_ARRAYTYPE_P(0), KV_S_INTER, &result);
    PG_RETURN_INT64(Min(result.count, lim));
}

/* ---------------------------------------------------------------------
 * For the planner (support.c): sizes, without errors or side effects
 * ---------------------------------------------------------------------
 */

/*
 * How many members of a key's sorted set in the store have min <= score <=
 * max; -1 if the key holds something else, 0 if it is missing.
 */
int64
kv_z_count_between(const KVKey *key, double min, double max)
{
    KVEntry    *e = kv_find(key, false);
    KVZSet      zs;
    uint64      first;
    uint64      last;
    int64       n = 0;

    if (e == NULL)
        return 0;
    if (kv_expired(e, GetCurrentTimestamp()))
        n = 0;
    else if (e->type != KV_ZSET)
        n = -1;
    else
    {
        memcpy(&zs, kv_entry_value(e), sizeof(KVZSet));
        if (DsaPointerIsValid(kv_z_first_ge(&zs, min, &first)) &&
            DsaPointerIsValid(kv_z_last_le(&zs, max, &last)) && last >= first)
            n = (int64) (last - first + 1);
    }
    kvh_release_lock(kv_index, e);
    return n;
}
