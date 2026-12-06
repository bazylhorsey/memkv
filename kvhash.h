/*-------------------------------------------------------------------------
 *
 * kvhash.h
 *	  memkv's copy of PostgreSQL's dshash: a concurrent hash table in a
 *	  dynamic shared memory area.
 *
 * This is lib/dshash.h from PostgreSQL 19 with every name changed, so that
 * memkv gets the same hash table on PostgreSQL 17 and 18, whose dshash
 * can't insert without raising an error when memory runs out. memkv also adds
 * scans of a single lock partition and an approximate entry count.
 *
 * Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 * Portions Copyright (c) 2026, Bazyl Horsey
 *
 *-------------------------------------------------------------------------
 */
#ifndef MEMKV_KVHASH_H
#define MEMKV_KVHASH_H

#include "utils/dsa.h"

/* The opaque type representing a hash table. */
struct kvh_table;
typedef struct kvh_table kvh_table;

/* A handle for a kvh_table which can be shared with other processes. */
typedef dsa_pointer kvh_handle;

/* The type for hash values. */
typedef uint32 kvh_hash;

typedef int (*kvh_compare_function) (const void *a, const void *b,
									 size_t size, void *arg);
typedef kvh_hash (*kvh_hash_function) (const void *v, size_t size, void *arg);
typedef void (*kvh_copy_function) (void *dest, const void *src, size_t size,
								   void *arg);

/*
 * Allocate and free the table's memory. They default to dsa_allocate_extended
 * and dsa_free on the table's area; memkv supplies its own, which count the
 * bytes and keep freed blocks for reuse. The size given to free is the size
 * the block was allocated with.
 */
typedef dsa_pointer (*kvh_alloc_function) (size_t size, int flags, void *arg);
typedef void (*kvh_free_function) (dsa_pointer dp, size_t size, void *arg);

/*
 * What's needed to create or attach to a hash table. tranche_id needn't be
 * set when attaching. The functions must be given when attaching too,
 * because function pointers can't be shared between backends in general.
 */
typedef struct kvh_parameters
{
	size_t		key_size;		/* size of the key (first bytes of entry) */
	size_t		entry_size;		/* total size of an entry */
	kvh_compare_function compare_function;
	kvh_hash_function hash_function;
	kvh_copy_function copy_function;
	kvh_alloc_function alloc_function;	/* may be NULL */
	kvh_free_function free_function;	/* may be NULL */
	int			tranche_id;		/* the tranche ID to use for locks */
} kvh_parameters;

/*
 * Number of lock partitions. A resize takes every partition lock at once, so
 * this must stay well below MAX_SIMUL_LWLOCKS (200).
 */
#define KVH_NUM_PARTITIONS_LOG2 7
#define KVH_NUM_PARTITIONS (1 << KVH_NUM_PARTITIONS_LOG2)

struct kvh_table_item;
typedef struct kvh_table_item kvh_table_item;

/*
 * Sequential scan state: of the whole table, or of one partition. Treat it as
 * opaque; it is exposed only so that callers know its size.
 */
typedef struct kvh_seq_status
{
	kvh_table  *hash_table;
	size_t		curbucket;		/* bucket number we are at */
	size_t		nbuckets;		/* end of the scan (one past its last bucket) */
	kvh_table_item *curitem;	/* item we are currently at */
	dsa_pointer pnextitem;		/* the item after it */
	int			curpartition;	/* partition we hold the lock of, or -1 */
	int			onlypartition;	/* the one partition to scan, or -1 for all */
	bool		exclusive;		/* lock mode */
} kvh_seq_status;

/* Creating and sharing hash tables. */
extern kvh_table *kvh_create(dsa_area *area, const kvh_parameters *params,
							 void *arg);
extern kvh_table *kvh_attach(dsa_area *area, const kvh_parameters *params,
							 kvh_handle handle, void *arg);
extern void kvh_detach(kvh_table *hash_table);
extern kvh_handle kvh_get_handle(kvh_table *hash_table);

/* Flags for kvh_find_or_insert. */
#define KVH_INSERT_NO_OOM	0x01	/* return NULL if out of memory */

/* Finding, creating, deleting entries. */
extern void *kvh_find(kvh_table *hash_table, const void *key, bool exclusive);
extern void *kvh_find_or_insert(kvh_table *hash_table, const void *key,
								bool *found, int flags);
extern bool kvh_delete_key(kvh_table *hash_table, const void *key);
extern void kvh_delete_entry(kvh_table *hash_table, void *entry);
extern void kvh_release_lock(kvh_table *hash_table, void *entry);

/* Sequential scans. */
extern void kvh_seq_init(kvh_seq_status *status, kvh_table *hash_table,
						 bool exclusive);
extern void kvh_seq_init_partition(kvh_seq_status *status,
								   kvh_table *hash_table, int partition,
								   bool exclusive);
extern void *kvh_seq_next(kvh_seq_status *status);
extern void kvh_seq_term(kvh_seq_status *status);
extern void kvh_delete_current(kvh_seq_status *status);

/* Entries in the table, summed over partitions without taking any lock. */
extern size_t kvh_count_approx(kvh_table *hash_table);

/* Whether the last failed insert failed to grow the bucket array. */
extern bool kvh_last_insert_needed_resize(kvh_table *hash_table);

/* The partition an entry's key belongs to. */
extern int	kvh_partition_of_key(kvh_table *hash_table, const void *key);

/* Debugging support. */
extern void kvh_dump(kvh_table *hash_table);

#endif							/* MEMKV_KVHASH_H */
