/* SPDX-License-Identifier: MIT */
#ifndef PGLC_INTERNAL_H
#define PGLC_INTERNAL_H

#include "access/xact.h"

#include "pg_local_cache.h"

typedef enum PgLocalCacheDirtyKind
{
	PGLC_DIRTY_KEY = 1,
	PGLC_DIRTY_RELATION = 2,
	PGLC_DIRTY_GLOBAL = 3,
	PGLC_DIRTY_FORGET_RELATION = 4
} PgLocalCacheDirtyKind;

typedef struct PgLocalCacheLocalDirtyKey
{
	uint8		kind;
	Oid			database_oid;
	Oid			relation_oid;
	uint16		nspace_len;
	uint16		key_len;
	char		nspace[PGLC_NAMESPACE_MAX];
	char		key[PGLC_KEY_MAX];
} PgLocalCacheLocalDirtyKey;

typedef struct PgLocalCacheLocalDirtyEntry
{
	PgLocalCacheLocalDirtyKey key;
	uint64		cache_key_hash;
	uint32		dirty_hash;
	uint32		partition;
	Oid			relation_oid;
	bool		shared_marker_reserved;
	bool		shared_entry_reserved;
	bool		shared_relation_reserved;
	bool		shared_relation_fence_published;
	bool		shared_identity_pin;
	uint32		shared_slot;
	uint64		shared_slot_generation;
	uint64		shared_relation_incarnation;
	uint64		target_relation_incarnation;
	uint32		shared_marker_id;
	uint64		shared_marker_generation;
} PgLocalCacheLocalDirtyEntry;


extern int	pglc_active_lock_partitions;
extern int	pglc_effective_dirty_marker_entries;
extern int	pglc_effective_dirty_marker_memory_mb;
extern PgLocalCacheRelationSlot *pglc_relation_slots;
extern int	pglc_worker_slot;
extern bool pglc_was_preloaded;
#ifdef PGLC_TEST_HOOKS
extern int	pglc_test_dirty_marker_limit;
extern int	pglc_test_max_dirty_keys;
extern int	pglc_test_occupied_entry_free_head;
extern int	pglc_test_occupied_marker_free_head;
extern bool pglc_test_abort_after_reservation;
extern int	pglc_test_partition_lock_depth;
#endif

/* Core setup & partition locking (pg_local_cache.c) */
extern void pglc_partition_lock_acquire(uint32 partition, LWLockMode mode);
extern void pglc_partition_lock_release(uint32 partition);
extern bool pglc_partition_index_valid(PgLocalCachePartition *partition,
									   bool markers);
extern int	pglc_cache_partition_count(void);

/* Shared cache, markers & relation registry (pglc_cache.c) */
extern void pglc_worker_stat_add(pg_atomic_uint64 *fallback, Size offset,
								 uint64 amount);
extern uint64_t cache_key_hash64(Oid database_oid, const char *nspace,
								 const char *key, uint16 key_len);
extern uint32 pglc_cache_partition_for_hash(uint64 hash);
extern uint32 cache_partition_for(Oid database_oid, const char *nspace,
								  const char *key);
extern void make_relation_key(PgLocalCacheRelationKey *result,
							  Oid database_oid, const char *nspace);
extern uint64 pglc_atomic_fetch_add_checked(pg_atomic_uint64 *counter,
											uint64 amount);
extern uint64 pglc_atomic_fetch_sub_checked(pg_atomic_uint64 *counter,
											uint64 amount);
extern void release_relation_slot(PgLocalCacheRelationState *state);
extern PgLocalCacheRelationState *get_relation_state(Oid database_oid,
													 Oid relation_oid,
													 const char *nspace,
													 bool create);
extern void release_relation_identity_pin(PgLocalCacheRelationState *state);
extern void pglc_cache_forget_database_relations_locked(Oid database_oid);
extern bool cache_entry_is_current_slot_locked(PgLocalCacheCacheEntry *entry);
extern void advance_global_version_locked(void);
extern uint64 next_entry_generation(uint32 partition);
extern int	cache_load_lease_ms(void);
extern PgLocalCacheCacheEntry *get_cache_entry(Oid database_oid,
											   Oid relation_oid,
											   const char *nspace,
											   const char *key,
											   uint32 relation_slot,
											   uint64 slot_generation,
											   bool create);
extern PgLocalCacheCacheEntry *get_cache_entry_with_cached_hash(
	Oid database_oid, Oid relation_oid, const char *nspace, const char *key,
	uint32 relation_slot, uint64 slot_generation, bool create,
	uint16 key_len, uint64 hash, uint32 partition);
extern bool reserve_cache_marker(uint32 partition,
								 const PgLocalCacheLocalDirtyEntry *local,
								 uint32 *marker_id, uint64 *marker_generation);
extern void release_cache_marker(uint32 partition, uint32 marker_id,
								 uint64 generation);
extern uint64 pglc_workers_without_current_mappings(void);

/* Transaction dirty-tracking & lifecycle (pglc_xact.c) */
extern void pglc_collect_key(Oid database_oid, Oid relation_oid,
							 const char *nspace, const char *key);
extern void pglc_collect_relation(Oid database_oid, Oid relation_oid,
								  const char *nspace);
extern void pglc_collect_forget_relation(Oid database_oid, Oid relation_oid,
										 const char *nspace);
extern void pglc_collect_global(bool bump_config);
extern void pglc_collect_database_drop(Oid database_oid);
extern void pglc_xact_callback(XactEvent event, void *arg);
extern void pglc_subxact_callback(SubXactEvent event, SubTransactionId mySubid,
								  SubTransactionId parentSubid, void *arg);
extern void pglc_backend_exit(int code, Datum arg);

#ifdef PGLC_TEST_HOOKS
extern bool pglc_test_pause_is_point(PgLocalCacheTestPausePoint expected);
extern bool pglc_test_pause_at(const char *point);
#endif

#endif
