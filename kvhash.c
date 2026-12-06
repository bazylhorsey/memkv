/*-------------------------------------------------------------------------
 *
 * kvhash.c
 *	  memkv's copy of PostgreSQL's dshash: a concurrent hash table in a
 *	  dynamic shared memory area.
 *
 * This is src/backend/lib/dshash.c from PostgreSQL 19 with every name
 * changed (dshash_ to kvh_), so that it can't clash with the server's own
 * dshash. PostgreSQL 17 and 18 have a dshash too, but there an insert that
 * runs out of memory always raises an error; memkv needs it to return NULL
 * instead, so that it can evict and try again. Changes from the original:
 *
 *	- the names, and no dshash_destroy() or convenience hash functions;
 *	- kvh_seq_init_partition(), a scan of one lock partition, so that a
 *	  backend can look at a slice of the table without holding up the rest;
 *	- kvh_count_approx() and kvh_partition_of_key();
 *	- allocation through optional callbacks, so that memkv can count the
 *	  bytes it uses and reuse freed blocks.
 *
 * It is an open hashing hash table, with a linked list at each bucket. It
 * grows by doubling and never shrinks. A fixed set of partitions is locked
 * independently, and each bucket belongs to one of them, so finds, inserts and
 * scans normally take one lock. A resize takes all of them for a moment.
 *
 * Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 * Portions Copyright (c) 2026, Bazyl Horsey
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include <limits.h>

#include "compat.h"
#include "kvhash.h"
#include "storage/lwlock.h"
#include "utils/dsa.h"

/*
 * An item in the hash table: the user's entry, preceded by a pointer to the
 * next item in the same bucket.
 */
struct kvh_table_item
{
	/* The next item in the same bucket. */
	dsa_pointer next;
	/* The hashed key, to avoid having to recompute it. */
	kvh_hash	hash;
	/* The user's entry object follows here.  See ENTRY_FROM_ITEM(item). */
};

/* A magic value used to identify our hash tables. */
#define KVH_MAGIC 0x6b766831

/*
 * Tracking information for each lock partition.  Initially, each partition
 * corresponds to one bucket, but each time the hash table grows, the buckets
 * covered by each partition split so the number of buckets covered doubles.
 */
typedef struct kvh_partition
{
	LWLock		lock;			/* Protects all buckets in this partition. */
	size_t		count;			/* # of items in this partition's buckets */
} kvh_partition;

/* The head object for a hash table, in dynamic shared memory. */
typedef struct kvh_table_control
{
	kvh_handle	handle;
	uint32		magic;
	kvh_partition partitions[KVH_NUM_PARTITIONS];
	int			lwlock_tranche_id;

	/*
	 * The following members are written to only when ALL partitions locks are
	 * held.  They can be read when any one partition lock is held.
	 */

	/* Number of buckets expressed as power of 2 (8 = 256 buckets). */
	size_t		size_log2;		/* log2(number of buckets) */
	dsa_pointer buckets;		/* current bucket array */
} kvh_table_control;

/* Per-backend state for a hash table. */
struct kvh_table
{
	dsa_area   *area;			/* Backing dynamic shared memory area. */
	kvh_parameters params;		/* Parameters. */
	void	   *arg;			/* User-supplied data pointer. */
	kvh_table_control *control; /* Control object in DSM. */
	dsa_pointer *buckets;		/* Current bucket pointers in DSM. */
	size_t		size_log2;		/* log2(number of buckets) */
	bool		resize_failed;	/* the last insert failed growing the table */
};

/* Given a pointer to an item, find the entry (user data) it holds. */
#define ENTRY_FROM_ITEM(item) \
	((char *)(item) + MAXALIGN(sizeof(kvh_table_item)))

/* Given a pointer to an entry, find the item that holds it. */
#define ITEM_FROM_ENTRY(entry)											\
	((kvh_table_item *)((char *)(entry) -								\
						MAXALIGN(sizeof(kvh_table_item))))

/* How many resize operations (bucket splits) have there been? */
#define NUM_SPLITS(size_log2)					\
	(size_log2 - KVH_NUM_PARTITIONS_LOG2)

/* How many buckets are there in a given size? */
#define NUM_BUCKETS(size_log2)		\
	(((size_t) 1) << (size_log2))

/* How many buckets are there in each partition at a given size? */
#define BUCKETS_PER_PARTITION(size_log2)		\
	(((size_t) 1) << NUM_SPLITS(size_log2))

/* Max entries before we need to grow.  Half + quarter = 75% load factor. */
#define MAX_COUNT_PER_PARTITION(hash_table)				\
	(BUCKETS_PER_PARTITION(hash_table->size_log2) / 2 + \
	 BUCKETS_PER_PARTITION(hash_table->size_log2) / 4)

/* Choose partition based on the highest order bits of the hash. */
#define PARTITION_FOR_HASH(hash)										\
	(hash >> ((sizeof(kvh_hash) * CHAR_BIT) - KVH_NUM_PARTITIONS_LOG2))

/*
 * Find the bucket index for a given hash and table size.  Each time the table
 * doubles in size, the appropriate bucket for a given hash value doubles and
 * possibly adds one, depending on the newly revealed bit, so that all buckets
 * are split.
 */
#define BUCKET_INDEX_FOR_HASH_AND_SIZE(hash, size_log2)		\
	(hash >> ((sizeof(kvh_hash) * CHAR_BIT) - (size_log2)))

/* The index of the first bucket in a given partition. */
#define BUCKET_INDEX_FOR_PARTITION(partition, size_log2)	\
	(((size_t) (partition)) << NUM_SPLITS(size_log2))

/* Choose partition based on bucket index. */
#define PARTITION_FOR_BUCKET_INDEX(bucket_idx, size_log2)				\
	((bucket_idx) >> NUM_SPLITS(size_log2))

/* The head of the active bucket for a given hash value (lvalue). */
#define BUCKET_FOR_HASH(hash_table, hash)								\
	(hash_table->buckets[												\
		BUCKET_INDEX_FOR_HASH_AND_SIZE(hash,							\
									   hash_table->size_log2)])

static void delete_item(kvh_table *hash_table, kvh_table_item *item);
static bool resize(kvh_table *hash_table, size_t new_size_log2, int flags);
static inline void ensure_valid_bucket_pointers(kvh_table *hash_table);
static inline kvh_table_item *find_in_bucket(kvh_table *hash_table,
											 const void *key,
											 dsa_pointer item_pointer);
static void insert_item_into_bucket(kvh_table *hash_table,
									dsa_pointer item_pointer,
									kvh_table_item *item,
									dsa_pointer *bucket);
static kvh_table_item *insert_into_bucket(kvh_table *hash_table,
										  const void *key,
										  dsa_pointer *bucket,
										  int flags);
static bool delete_key_from_bucket(kvh_table *hash_table,
								   const void *key,
								   dsa_pointer *bucket_head);
static bool delete_item_from_bucket(kvh_table *hash_table,
									kvh_table_item *item,
									dsa_pointer *bucket_head);
static inline kvh_hash hash_key(kvh_table *hash_table, const void *key);
static inline bool equal_keys(kvh_table *hash_table,
							  const void *a, const void *b);
static inline void copy_key(kvh_table *hash_table, void *dest,
							const void *src);

/* Allocate and free through the user's functions, if it gave any. */
static inline dsa_pointer
kvh_alloc(kvh_table *hash_table, size_t size, int flags)
{
	if (hash_table->params.alloc_function)
		return hash_table->params.alloc_function(size, flags, hash_table->arg);
	return dsa_allocate_extended(hash_table->area, size, flags);
}

static inline void
kvh_free(kvh_table *hash_table, dsa_pointer dp, size_t size)
{
	if (hash_table->params.free_function)
		hash_table->params.free_function(dp, size, hash_table->arg);
	else
		dsa_free(hash_table->area, dp);
}

/* The size of an item: the entry, after the item's header. */
#define ITEM_SIZE(hash_table) \
	((hash_table)->params.entry_size + MAXALIGN(sizeof(kvh_table_item)))

#define PARTITION_LOCK(hash_table, i)			\
	(&(hash_table)->control->partitions[(i)].lock)

#define ASSERT_NO_PARTITION_LOCKS_HELD_BY_ME(hash_table) \
	Assert(!LWLockAnyHeldByMe(&(hash_table)->control->partitions[0].lock, \
		   KVH_NUM_PARTITIONS, sizeof(kvh_partition)))

/*
 * Create a new hash table backed by the given dynamic shared area, with the
 * given parameters.  The returned object is allocated in backend-local memory
 * using the current MemoryContext.  'arg' will be passed through to the
 * compare, hash, and copy functions.
 */
kvh_table *
kvh_create(dsa_area *area, const kvh_parameters *params, void *arg)
{
	kvh_table  *hash_table;
	dsa_pointer control;

	/* Allocate the backend-local object representing the hash table. */
	hash_table = palloc_object(kvh_table);

	/* Set up the local hash table struct. */
	hash_table->area = area;
	hash_table->params = *params;
	hash_table->arg = arg;
	hash_table->resize_failed = false;

	/* Allocate the control object in shared memory. */
	control = kvh_alloc(hash_table, sizeof(kvh_table_control), 0);

	hash_table->control = dsa_get_address(area, control);
	hash_table->control->handle = control;
	hash_table->control->magic = KVH_MAGIC;
	hash_table->control->lwlock_tranche_id = params->tranche_id;

	/* Set up the array of lock partitions. */
	{
		kvh_partition *partitions = hash_table->control->partitions;
		int			tranche_id = hash_table->control->lwlock_tranche_id;
		int			i;

		for (i = 0; i < KVH_NUM_PARTITIONS; ++i)
		{
			LWLockInitialize(&partitions[i].lock, tranche_id);
			partitions[i].count = 0;
		}
	}

	/*
	 * Set up the initial array of buckets.  Our initial size is the same as
	 * the number of partitions.
	 */
	hash_table->control->size_log2 = KVH_NUM_PARTITIONS_LOG2;
	hash_table->control->buckets =
		kvh_alloc(hash_table, sizeof(dsa_pointer) * KVH_NUM_PARTITIONS,
				  DSA_ALLOC_NO_OOM | DSA_ALLOC_ZERO);
	if (!DsaPointerIsValid(hash_table->control->buckets))
	{
		kvh_free(hash_table, control, sizeof(kvh_table_control));
		ereport(ERROR,
				(errcode(ERRCODE_OUT_OF_MEMORY),
				 errmsg("out of memory"),
				 errdetail("Failed on DSA request of size %zu.",
						   sizeof(dsa_pointer) * KVH_NUM_PARTITIONS)));
	}
	hash_table->buckets = dsa_get_address(area,
										  hash_table->control->buckets);
	hash_table->size_log2 = hash_table->control->size_log2;

	return hash_table;
}

/*
 * Attach to an existing hash table using a handle.  The returned object is
 * allocated in backend-local memory using the current MemoryContext.  'arg'
 * will be passed through to the compare and hash functions.
 */
kvh_table *
kvh_attach(dsa_area *area, const kvh_parameters *params,
		   kvh_handle handle, void *arg)
{
	kvh_table  *hash_table;
	dsa_pointer control;

	/* Allocate the backend-local object representing the hash table. */
	hash_table = palloc_object(kvh_table);

	/* Find the control object in shared memory. */
	control = handle;

	/* Set up the local hash table struct. */
	hash_table->area = area;
	hash_table->params = *params;
	hash_table->arg = arg;
	hash_table->control = dsa_get_address(area, control);
	Assert(hash_table->control->magic == KVH_MAGIC);

	/*
	 * These will later be set to the correct values by
	 * ensure_valid_bucket_pointers(), at which time we'll be holding a
	 * partition lock for interlocking against concurrent resizing.
	 */
	hash_table->buckets = NULL;
	hash_table->size_log2 = 0;
	hash_table->resize_failed = false;

	return hash_table;
}

/*
 * Detach from a hash table.  This frees backend-local resources associated
 * with the hash table, but the hash table will continue to exist until the
 * area that backs it is returned to the operating system.
 */
void
kvh_detach(kvh_table *hash_table)
{
	ASSERT_NO_PARTITION_LOCKS_HELD_BY_ME(hash_table);

	pfree(hash_table);
}

/*
 * Get a handle that can be used by other processes to attach to this hash
 * table.
 */
kvh_handle
kvh_get_handle(kvh_table *hash_table)
{
	Assert(hash_table->control->magic == KVH_MAGIC);

	return hash_table->control->handle;
}

/*
 * Look up an entry, given a key.  Returns a pointer to an entry if one can be
 * found with the given key.  Returns NULL if the key is not found.  If a
 * non-NULL value is returned, the entry is locked and must be released by
 * calling kvh_release_lock.  If an error is raised before
 * kvh_release_lock is called, the lock will be released automatically, but
 * the caller must take care to ensure that the entry is not left corrupted.
 * The lock mode is either shared or exclusive depending on 'exclusive'.
 *
 * The caller must not hold a lock already.
 *
 * Note that the lock held is in fact an LWLock, so interrupts will be held on
 * return from this function, and not resumed until kvh_release_lock is
 * called.  It is a very good idea for the caller to release the lock quickly.
 */
void *
kvh_find(kvh_table *hash_table, const void *key, bool exclusive)
{
	kvh_hash	hash;
	size_t		partition;
	kvh_table_item *item;

	hash = hash_key(hash_table, key);
	partition = PARTITION_FOR_HASH(hash);

	Assert(hash_table->control->magic == KVH_MAGIC);
	ASSERT_NO_PARTITION_LOCKS_HELD_BY_ME(hash_table);

	LWLockAcquire(PARTITION_LOCK(hash_table, partition),
				  exclusive ? LW_EXCLUSIVE : LW_SHARED);
	ensure_valid_bucket_pointers(hash_table);

	/* Search the active bucket. */
	item = find_in_bucket(hash_table, key, BUCKET_FOR_HASH(hash_table, hash));

	if (!item)
	{
		/* Not found. */
		LWLockRelease(PARTITION_LOCK(hash_table, partition));
		return NULL;
	}
	else
	{
		/* The caller will free the lock by calling kvh_release_lock. */
		return ENTRY_FROM_ITEM(item);
	}
}

/*
 * Find an existing entry in a kvh_table, or insert a new one.
 *
 * KVH_INSERT_NO_OOM causes this function to return NULL when no memory is
 * available for the new entry, or for a bigger bucket array when the table
 * is due to grow. Otherwise, such allocations will result in an ERROR.
 *
 * Any entry returned by this function is exclusively locked, and the caller
 * must release that lock using kvh_release_lock. Notes above kvh_find()
 * regarding locking and error handling equally apply here.
 *
 * On return, *found is set to true if an existing entry was found in the
 * hash table, and otherwise false.
 */
void *
kvh_find_or_insert(kvh_table *hash_table, const void *key, bool *found,
				   int flags)
{
	kvh_hash	hash;
	size_t		partition_index;
	kvh_partition *partition;
	kvh_table_item *item;

	hash = hash_key(hash_table, key);
	partition_index = PARTITION_FOR_HASH(hash);
	partition = &hash_table->control->partitions[partition_index];

	Assert(hash_table->control->magic == KVH_MAGIC);
	ASSERT_NO_PARTITION_LOCKS_HELD_BY_ME(hash_table);
	hash_table->resize_failed = false;

restart:
	LWLockAcquire(PARTITION_LOCK(hash_table, partition_index),
				  LW_EXCLUSIVE);
	ensure_valid_bucket_pointers(hash_table);

	/* Search the active bucket. */
	item = find_in_bucket(hash_table, key, BUCKET_FOR_HASH(hash_table, hash));

	if (item)
		*found = true;
	else
	{
		*found = false;

		/* Check if we are getting too full. */
		if (partition->count > MAX_COUNT_PER_PARTITION(hash_table))
		{
			/*
			 * The load factor (= keys / buckets) for all buckets protected by
			 * this partition is > 0.75.  Presumably the same applies
			 * generally across the whole hash table (though we don't attempt
			 * to track that directly to avoid contention on some kind of
			 * central counter; we just assume that this partition is
			 * representative).  This is a good time to resize.
			 *
			 * Give up our existing lock first, because resizing needs to
			 * reacquire all the locks in the right order to avoid deadlocks.
			 */
			LWLockRelease(PARTITION_LOCK(hash_table, partition_index));
			if (!resize(hash_table, hash_table->size_log2 + 1, flags))
			{
				Assert((flags & KVH_INSERT_NO_OOM) != 0);
				hash_table->resize_failed = true;
				return NULL;
			}

			goto restart;
		}

		/* Finally we can try to insert the new item. */
		item = insert_into_bucket(hash_table, key,
								  &BUCKET_FOR_HASH(hash_table, hash),
								  flags);
		if (item == NULL)
		{
			Assert((flags & KVH_INSERT_NO_OOM) != 0);
			LWLockRelease(PARTITION_LOCK(hash_table, partition_index));
			return NULL;
		}
		item->hash = hash;
		/* Adjust per-lock-partition counter for load factor knowledge. */
		++partition->count;
	}

	/* The caller must release the lock with kvh_release_lock. */
	return ENTRY_FROM_ITEM(item);
}

/*
 * Remove an entry by key.  Returns true if the key was found and the
 * corresponding entry was removed.
 *
 * To delete an entry that you already have a pointer to, see
 * kvh_delete_entry.
 */
bool
kvh_delete_key(kvh_table *hash_table, const void *key)
{
	kvh_hash	hash;
	size_t		partition;
	bool		found;

	Assert(hash_table->control->magic == KVH_MAGIC);
	ASSERT_NO_PARTITION_LOCKS_HELD_BY_ME(hash_table);

	hash = hash_key(hash_table, key);
	partition = PARTITION_FOR_HASH(hash);

	LWLockAcquire(PARTITION_LOCK(hash_table, partition), LW_EXCLUSIVE);
	ensure_valid_bucket_pointers(hash_table);

	if (delete_key_from_bucket(hash_table, key,
							   &BUCKET_FOR_HASH(hash_table, hash)))
	{
		Assert(hash_table->control->partitions[partition].count > 0);
		found = true;
		--hash_table->control->partitions[partition].count;
	}
	else
		found = false;

	LWLockRelease(PARTITION_LOCK(hash_table, partition));

	return found;
}

/*
 * Remove an entry.  The entry must already be exclusively locked, and must
 * have been obtained by kvh_find or kvh_find_or_insert.  Note that this
 * function releases the lock just like kvh_release_lock.
 *
 * To delete an entry by key, see kvh_delete_key.
 */
void
kvh_delete_entry(kvh_table *hash_table, void *entry)
{
	kvh_table_item *item = ITEM_FROM_ENTRY(entry);
	size_t		partition = PARTITION_FOR_HASH(item->hash);

	Assert(hash_table->control->magic == KVH_MAGIC);
	Assert(LWLockHeldByMeInMode(PARTITION_LOCK(hash_table, partition),
								LW_EXCLUSIVE));

	delete_item(hash_table, item);
	LWLockRelease(PARTITION_LOCK(hash_table, partition));
}

/*
 * Unlock an entry which was locked by kvh_find or kvh_find_or_insert.
 */
void
kvh_release_lock(kvh_table *hash_table, void *entry)
{
	kvh_table_item *item = ITEM_FROM_ENTRY(entry);
	size_t		partition_index = PARTITION_FOR_HASH(item->hash);

	Assert(hash_table->control->magic == KVH_MAGIC);

	LWLockRelease(PARTITION_LOCK(hash_table, partition_index));
}

/*
 * Sequentially scan through the hash table and return all the elements one
 * by one, return NULL when all elements have been returned.
 *
 * kvh_seq_term needs to be called when a scan finished.  The caller may
 * delete returned elements midst of a scan by using kvh_delete_current()
 * if exclusive = true.
 */
void
kvh_seq_init(kvh_seq_status *status, kvh_table *hash_table, bool exclusive)
{
	status->hash_table = hash_table;
	status->curbucket = 0;
	status->nbuckets = 0;
	status->curitem = NULL;
	status->pnextitem = InvalidDsaPointer;
	status->curpartition = -1;
	status->onlypartition = -1;
	status->exclusive = exclusive;
}

/*
 * Like kvh_seq_init, but the scan covers only the buckets of one lock
 * partition, a 1/KVH_NUM_PARTITIONS slice of the table, and holds only that
 * partition's lock.
 */
void
kvh_seq_init_partition(kvh_seq_status *status, kvh_table *hash_table,
					   int partition, bool exclusive)
{
	Assert(partition >= 0 && partition < KVH_NUM_PARTITIONS);
	kvh_seq_init(status, hash_table, exclusive);
	status->onlypartition = partition;
}

/*
 * Returns the next element.
 *
 * Returned elements are locked and the caller may not release the lock. It is
 * released by future calls to kvh_seq_next() or kvh_seq_term().
 */
void *
kvh_seq_next(kvh_seq_status *status)
{
	kvh_table  *hash_table = status->hash_table;
	dsa_pointer next_item_pointer;

	/*
	 * Not yet holding any partition locks. Need to determine the size of the
	 * hash table, it could have been resized since we were looking last.
	 * Since we iterate in partition order, we can start by unconditionally
	 * lock the first partition.
	 *
	 * Once we hold the lock, no resizing can happen until the scan ends. So
	 * we don't need to repeatedly call ensure_valid_bucket_pointers().
	 */
	if (status->curpartition == -1)
	{
		int			first = Max(status->onlypartition, 0);

		Assert(status->curbucket == 0);
		ASSERT_NO_PARTITION_LOCKS_HELD_BY_ME(hash_table);

		status->curpartition = first;

		LWLockAcquire(PARTITION_LOCK(hash_table, first),
					  status->exclusive ? LW_EXCLUSIVE : LW_SHARED);

		ensure_valid_bucket_pointers(hash_table);

		if (status->onlypartition >= 0)
		{
			status->curbucket =
				BUCKET_INDEX_FOR_PARTITION(first, hash_table->size_log2);
			status->nbuckets =
				BUCKET_INDEX_FOR_PARTITION(first + 1, hash_table->size_log2);
		}
		else
			status->nbuckets = NUM_BUCKETS(hash_table->size_log2);
		next_item_pointer = hash_table->buckets[status->curbucket];
	}
	else
		next_item_pointer = status->pnextitem;

	Assert(LWLockHeldByMeInMode(PARTITION_LOCK(hash_table,
											   status->curpartition),
								status->exclusive ? LW_EXCLUSIVE : LW_SHARED));

	/* Move to the next bucket if we finished the current bucket */
	while (!DsaPointerIsValid(next_item_pointer))
	{
		int			next_partition;

		if (++status->curbucket >= status->nbuckets)
		{
			/* all buckets have been scanned. finish. */
			return NULL;
		}

		/* Check if move to the next partition */
		next_partition =
			PARTITION_FOR_BUCKET_INDEX(status->curbucket,
									   hash_table->size_log2);

		if (status->curpartition != next_partition)
		{
			/*
			 * Move to the next partition. Lock the next partition then
			 * release the current, not in the reverse order to avoid
			 * concurrent resizing.  Avoid dead lock by taking lock in the
			 * same order with resize().  A scan of one partition never gets
			 * here: its buckets end where the partition does.
			 */
			Assert(status->onlypartition < 0);
			LWLockAcquire(PARTITION_LOCK(hash_table, next_partition),
						  status->exclusive ? LW_EXCLUSIVE : LW_SHARED);
			LWLockRelease(PARTITION_LOCK(hash_table, status->curpartition));
			status->curpartition = next_partition;
		}

		next_item_pointer = hash_table->buckets[status->curbucket];
	}

	status->curitem = dsa_get_address(hash_table->area, next_item_pointer);

	/*
	 * The caller may delete the item. Store the next item in case of
	 * deletion.
	 */
	status->pnextitem = status->curitem->next;

	return ENTRY_FROM_ITEM(status->curitem);
}

/*
 * Terminates the seqscan and release all locks.
 *
 * Needs to be called after finishing or when exiting a seqscan.
 */
void
kvh_seq_term(kvh_seq_status *status)
{
	if (status->curpartition >= 0)
		LWLockRelease(PARTITION_LOCK(status->hash_table,
									 status->curpartition));
	status->curpartition = -1;
}

/*
 * Remove the current entry of the seq scan.
 */
void
kvh_delete_current(kvh_seq_status *status)
{
	kvh_table  *hash_table = status->hash_table;
	kvh_table_item *item = status->curitem;
	size_t		partition PG_USED_FOR_ASSERTS_ONLY;

	partition = PARTITION_FOR_HASH(item->hash);

	Assert(status->exclusive);
	Assert(hash_table->control->magic == KVH_MAGIC);
	Assert(LWLockHeldByMeInMode(PARTITION_LOCK(hash_table, partition),
								LW_EXCLUSIVE));

	delete_item(hash_table, item);
}

/*
 * How many entries the table holds, summing the partitions' counters without
 * locking them. Good enough for sizing and statistics; it can be off while
 * other backends insert and delete.
 */
size_t
kvh_count_approx(kvh_table *hash_table)
{
	size_t		n = 0;
	int			i;

	for (i = 0; i < KVH_NUM_PARTITIONS; i++)
		n += ((volatile kvh_partition *) &hash_table->control->partitions[i])->count;
	return n;
}

/*
 * Whether the last kvh_find_or_insert() that returned NULL did so because the
 * bucket array couldn't grow (a large allocation), not for want of room for
 * the entry itself.
 */
bool
kvh_last_insert_needed_resize(kvh_table *hash_table)
{
	return hash_table->resize_failed;
}

/* The lock partition a key belongs to. */
int
kvh_partition_of_key(kvh_table *hash_table, const void *key)
{
	return (int) PARTITION_FOR_HASH(hash_key(hash_table, key));
}

/*
 * Print debugging information about the internal state of the hash table to
 * stderr.  The caller must hold no partition locks.
 */
void
kvh_dump(kvh_table *hash_table)
{
	size_t		i;
	size_t		j;

	Assert(hash_table->control->magic == KVH_MAGIC);
	ASSERT_NO_PARTITION_LOCKS_HELD_BY_ME(hash_table);

	for (i = 0; i < KVH_NUM_PARTITIONS; ++i)
	{
		Assert(!LWLockHeldByMe(PARTITION_LOCK(hash_table, i)));
		LWLockAcquire(PARTITION_LOCK(hash_table, i), LW_SHARED);
	}

	ensure_valid_bucket_pointers(hash_table);

	fprintf(stderr,
			"hash table size = %zu\n", (size_t) 1 << hash_table->size_log2);
	for (i = 0; i < KVH_NUM_PARTITIONS; ++i)
	{
		kvh_partition *partition = &hash_table->control->partitions[i];
		size_t		begin = BUCKET_INDEX_FOR_PARTITION(i, hash_table->size_log2);
		size_t		end = BUCKET_INDEX_FOR_PARTITION(i + 1, hash_table->size_log2);

		fprintf(stderr, "  partition %zu\n", i);
		fprintf(stderr,
				"    active buckets (key count = %zu)\n", partition->count);

		for (j = begin; j < end; ++j)
		{
			size_t		count = 0;
			dsa_pointer bucket = hash_table->buckets[j];

			while (DsaPointerIsValid(bucket))
			{
				kvh_table_item *item;

				item = dsa_get_address(hash_table->area, bucket);

				bucket = item->next;
				++count;
			}
			fprintf(stderr, "      bucket %zu (key count = %zu)\n", j, count);
		}
	}

	for (i = 0; i < KVH_NUM_PARTITIONS; ++i)
		LWLockRelease(PARTITION_LOCK(hash_table, i));
}

/*
 * Delete a locked item to which we have a pointer.
 */
static void
delete_item(kvh_table *hash_table, kvh_table_item *item)
{
	size_t		hash = item->hash;
	size_t		partition = PARTITION_FOR_HASH(hash);

	Assert(LWLockHeldByMe(PARTITION_LOCK(hash_table, partition)));

	if (delete_item_from_bucket(hash_table, item,
								&BUCKET_FOR_HASH(hash_table, hash)))
	{
		Assert(hash_table->control->partitions[partition].count > 0);
		--hash_table->control->partitions[partition].count;
	}
	else
	{
		Assert(false);
	}
}

/*
 * Grow the hash table if necessary to the requested number of buckets.  The
 * requested size must be double some previously observed size.
 *
 * If an out-of-memory condition is observed, this function returns false if
 * flags includes KVH_INSERT_NO_OOM, and otherwise throws an ERROR. In all
 * other cases, it returns true.
 *
 * Must be called without any partition lock held.
 */
static bool
resize(kvh_table *hash_table, size_t new_size_log2, int flags)
{
	dsa_pointer old_buckets;
	dsa_pointer new_buckets_shared;
	dsa_pointer *new_buckets;
	size_t		size;
	size_t		new_size = ((size_t) 1) << new_size_log2;
	size_t		i;
	int			dsa_flags = DSA_ALLOC_HUGE | DSA_ALLOC_ZERO;

	/*
	 * Acquire the locks for all lock partitions.  This is expensive, but we
	 * shouldn't have to do it many times.
	 */
	for (i = 0; i < KVH_NUM_PARTITIONS; ++i)
	{
		Assert(!LWLockHeldByMe(PARTITION_LOCK(hash_table, i)));

		LWLockAcquire(PARTITION_LOCK(hash_table, i), LW_EXCLUSIVE);
		if (i == 0 && hash_table->control->size_log2 >= new_size_log2)
		{
			/*
			 * Another backend has already increased the size; we can avoid
			 * obtaining all the locks and return early.
			 */
			LWLockRelease(PARTITION_LOCK(hash_table, 0));
			return true;
		}
	}

	Assert(new_size_log2 == hash_table->control->size_log2 + 1);

	/* Allocate the space for the new table. */
	if (flags & KVH_INSERT_NO_OOM)
		dsa_flags |= DSA_ALLOC_NO_OOM;
	new_buckets_shared = kvh_alloc(hash_table, sizeof(dsa_pointer) * new_size,
								   dsa_flags);

	/* If KVH_INSERT_NO_OOM was specified, allocation may have failed. */
	if (!DsaPointerIsValid(new_buckets_shared))
	{
		/* Release all the locks and return without resizing. */
		for (i = 0; i < KVH_NUM_PARTITIONS; ++i)
			LWLockRelease(PARTITION_LOCK(hash_table, i));
		return false;
	}

	/*
	 * We've allocated the new bucket array; all that remains to do now is to
	 * reinsert all items, which amounts to adjusting all the pointers.
	 */
	new_buckets = dsa_get_address(hash_table->area, new_buckets_shared);
	size = ((size_t) 1) << hash_table->control->size_log2;
	for (i = 0; i < size; ++i)
	{
		dsa_pointer item_pointer = hash_table->buckets[i];

		while (DsaPointerIsValid(item_pointer))
		{
			kvh_table_item *item;
			dsa_pointer next_item_pointer;

			item = dsa_get_address(hash_table->area, item_pointer);
			next_item_pointer = item->next;
			insert_item_into_bucket(hash_table, item_pointer, item,
									&new_buckets[BUCKET_INDEX_FOR_HASH_AND_SIZE(item->hash,
																				new_size_log2)]);
			item_pointer = next_item_pointer;
		}
	}

	/* Swap the hash table into place and free the old one. */
	old_buckets = hash_table->control->buckets;
	hash_table->control->buckets = new_buckets_shared;
	hash_table->control->size_log2 = new_size_log2;
	hash_table->buckets = new_buckets;
	kvh_free(hash_table, old_buckets, sizeof(dsa_pointer) * size);

	/* Release all the locks. */
	for (i = 0; i < KVH_NUM_PARTITIONS; ++i)
		LWLockRelease(PARTITION_LOCK(hash_table, i));

	return true;
}

/*
 * Make sure that our backend-local bucket pointers are up to date.  The
 * caller must have locked one lock partition, which prevents resize() from
 * running concurrently.
 */
static inline void
ensure_valid_bucket_pointers(kvh_table *hash_table)
{
	if (hash_table->size_log2 != hash_table->control->size_log2)
	{
		hash_table->buckets = dsa_get_address(hash_table->area,
											  hash_table->control->buckets);
		hash_table->size_log2 = hash_table->control->size_log2;
	}
}

/*
 * Scan a locked bucket for a match, using the provided compare function.
 */
static inline kvh_table_item *
find_in_bucket(kvh_table *hash_table, const void *key,
			   dsa_pointer item_pointer)
{
	while (DsaPointerIsValid(item_pointer))
	{
		kvh_table_item *item;

		item = dsa_get_address(hash_table->area, item_pointer);
		if (equal_keys(hash_table, key, ENTRY_FROM_ITEM(item)))
			return item;
		item_pointer = item->next;
	}
	return NULL;
}

/*
 * Insert an already-allocated item into a bucket.
 */
static void
insert_item_into_bucket(kvh_table *hash_table,
						dsa_pointer item_pointer,
						kvh_table_item *item,
						dsa_pointer *bucket)
{
	Assert(item == dsa_get_address(hash_table->area, item_pointer));

	item->next = *bucket;
	*bucket = item_pointer;
}

/*
 * Allocate space for an entry with the given key and insert it into the
 * provided bucket.  Returns NULL if out of memory and KVH_INSERT_NO_OOM
 * was specified in flags.
 */
static kvh_table_item *
insert_into_bucket(kvh_table *hash_table,
				   const void *key,
				   dsa_pointer *bucket,
				   int flags)
{
	dsa_pointer item_pointer;
	kvh_table_item *item;
	int			dsa_flags;

	/*
	 * Zeroed, so that an entry its caller hasn't filled in yet (or never
	 * will, if it errors first) holds nothing that looks like a value.
	 */
	dsa_flags = (flags & KVH_INSERT_NO_OOM) ? DSA_ALLOC_NO_OOM : 0;
	dsa_flags |= DSA_ALLOC_ZERO;
	item_pointer = kvh_alloc(hash_table, ITEM_SIZE(hash_table), dsa_flags);
	if (!DsaPointerIsValid(item_pointer))
		return NULL;
	item = dsa_get_address(hash_table->area, item_pointer);
	copy_key(hash_table, ENTRY_FROM_ITEM(item), key);
	insert_item_into_bucket(hash_table, item_pointer, item, bucket);
	return item;
}

/*
 * Search a bucket for a matching key and delete it.
 */
static bool
delete_key_from_bucket(kvh_table *hash_table,
					   const void *key,
					   dsa_pointer *bucket_head)
{
	while (DsaPointerIsValid(*bucket_head))
	{
		kvh_table_item *item;

		item = dsa_get_address(hash_table->area, *bucket_head);

		if (equal_keys(hash_table, key, ENTRY_FROM_ITEM(item)))
		{
			dsa_pointer next;

			next = item->next;
			kvh_free(hash_table, *bucket_head, ITEM_SIZE(hash_table));
			*bucket_head = next;

			return true;
		}
		bucket_head = &item->next;
	}
	return false;
}

/*
 * Delete the specified item from the bucket.
 */
static bool
delete_item_from_bucket(kvh_table *hash_table,
						kvh_table_item *item,
						dsa_pointer *bucket_head)
{
	while (DsaPointerIsValid(*bucket_head))
	{
		kvh_table_item *bucket_item;

		bucket_item = dsa_get_address(hash_table->area, *bucket_head);

		if (bucket_item == item)
		{
			dsa_pointer next;

			next = item->next;
			kvh_free(hash_table, *bucket_head, ITEM_SIZE(hash_table));
			*bucket_head = next;
			return true;
		}
		bucket_head = &bucket_item->next;
	}
	return false;
}

/*
 * Compute the hash value for a key.
 */
static inline kvh_hash
hash_key(kvh_table *hash_table, const void *key)
{
	return hash_table->params.hash_function(key,
											hash_table->params.key_size,
											hash_table->arg);
}

/*
 * Check whether two keys compare equal.
 */
static inline bool
equal_keys(kvh_table *hash_table, const void *a, const void *b)
{
	return hash_table->params.compare_function(a, b,
											   hash_table->params.key_size,
											   hash_table->arg) == 0;
}

/*
 * Copy a key.
 */
static inline void
copy_key(kvh_table *hash_table, void *dest, const void *src)
{
	hash_table->params.copy_function(dest, src,
									 hash_table->params.key_size,
									 hash_table->arg);
}
