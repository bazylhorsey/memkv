/*
 * compat.h - what differs between the PostgreSQL releases memkv supports.
 *
 * memkv runs on PostgreSQL 17, 18 and 19 without shared_preload_libraries:
 * the DSM registry (new in 17) lets it find its shared memory by name the
 * first time it is used. The differences it has to smooth over are small:
 *
 *	- PostgreSQL 19 passes an argument through to GetNamedDSMSegment()'s
 *	  initialization callback; 17 and 18 don't.
 *	- PostgreSQL 19 names an LWLock tranche once, in shared memory, when it is
 *	  created; before that each backend registers the name for itself.
 *	- pg_noreturn is new in 18.
 *
 * The hash table that indexes the keys is memkv's own copy of PostgreSQL 19's
 * dshash (kvhash.c), because the dshash of 17 and 18 can't report running
 * out of memory without raising an error.
 *
 * Copyright (c) 2026, Bazyl Horsey. PostgreSQL License; see LICENSE.
 */
#ifndef MEMKV_COMPAT_H
#define MEMKV_COMPAT_H

#if PG_VERSION_NUM < 170000 && !defined(MEMKV_COMPILE_CHECK_SHIM)
#error "memkv needs PostgreSQL 17 or later"
#endif

/* type-checking against PostgreSQL 16: test/compat stands in for 17's APIs */
#ifdef MEMKV_COMPILE_CHECK_SHIM
#include "storage/dsm_registry.h"
#endif

/* Put it first in a declaration: pg_noreturn static void f(void). */
#ifndef pg_noreturn
#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
#define pg_noreturn _Noreturn
#elif defined(__GNUC__) || defined(__SUNPRO_C)
#define pg_noreturn __attribute__((noreturn))
#else
#define pg_noreturn
#endif
#endif

/*
 * kv_new_tranche() makes a tranche once, for the whole server.
 * kv_name_tranche() must then run in every backend that uses it, before
 * PostgreSQL 19, for its waits to show up under its name.
 */
#if PG_VERSION_NUM >= 190000
#define kv_new_tranche(name) LWLockNewTrancheId(name)
#define kv_name_tranche(id, name) ((void) 0)
#else
#define kv_new_tranche(name) LWLockNewTrancheId()
#define kv_name_tranche(id, name) LWLockRegisterTranche((id), (name))
#endif

/*
 * GetNamedDSMSegment's callback, declared as
 *		static void f(KV_SEGMENT_INIT_ARGS)
 * and called through kv_named_segment().
 */
#if PG_VERSION_NUM >= 190000
#define KV_SEGMENT_INIT_ARGS void *ptr, void *arg
#define kv_named_segment(name, size, init, found) \
	GetNamedDSMSegment((name), (size), (init), (found), NULL)
#else
#define KV_SEGMENT_INIT_ARGS void *ptr
#define kv_named_segment(name, size, init, found) \
	GetNamedDSMSegment((name), (size), (init), (found))
#endif

#endif							/* MEMKV_COMPAT_H */
