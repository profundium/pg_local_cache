/* SPDX-License-Identifier: MIT */
#include "postgres.h"

#include <limits.h>
#include <stddef.h>

#include "common/hashfn.h"
#include "miscadmin.h"
#include "storage/lwlock.h"
#include "storage/proc.h"
#include "utils/builtins.h"
#include "utils/hsearch.h"
#include "utils/timestamp.h"

#include "pglc_internal.h"

static uint32 pglc_cache_partition(const PgLocalCacheCacheKey *key);
static int evict_cache_entries(uint32 partition, uint32 required_class,
							   uint32 excluded_entry_id);
static bool rebuild_cache_index(uint32 partition);
static bool cache_entry_remove_locked(uint32 partition, uint32 entry_id);
static bool reserve_cache_entry(void);
static void release_cache_entry(void);
static uint32 cache_marker_find(uint32 partition, uint64 hash,
								const char *key, uint16 key_len,
								uint32 relation_slot,
								uint64 relation_slot_generation);
static bool rebuild_marker_index(uint32 partition);

void
pglc_require_preload(void)
{
	if (!pglc_was_preloaded || pglc_shared == NULL ||
		pglc_shared->partitions[0].entries == NULL ||
		pglc_relation_hash == NULL ||
		pglc_relation_slots == NULL)
		ereport(ERROR,
				(errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
				 errmsg("pg_local_cache must be loaded through shared_preload_libraries")));
}

uint64
pglc_config_generation(void)
{
	pglc_require_preload();
	return pg_atomic_read_u64(&pglc_shared->config_generation);
}

void
pglc_worker_stat_add(pg_atomic_uint64 *fallback, Size offset, uint64 amount)
{
	int			shard;

	if (pglc_worker_slot >= 0 && pglc_worker_slot < PGLC_MAX_WORKERS)
		shard = pglc_worker_slot;
	else if (MyProc != NULL)
		shard = PGLC_MAX_WORKERS;
	else
	{
		(void) pg_atomic_fetch_add_u64(fallback, amount);
		return;
	}
	(void) pg_atomic_fetch_add_u64(
		(pg_atomic_uint64 *) ((char *) &pglc_shared->stats_shards[shard] + offset),
		amount);
}

uint64_t
cache_key_hash64(Oid database_oid, const char *nspace,
				 const char *key, uint16 key_len)
{
	Size		namespace_len = strnlen(nspace, PGLC_NAMESPACE_MAX);
	uint64_t	hash = hash_bytes_extended((const unsigned char *) &database_oid,
										 sizeof(database_oid), 0);

	hash = hash_bytes_extended((const unsigned char *) nspace, namespace_len,
								hash);
	return hash_bytes_extended((const unsigned char *) key, key_len, hash);
}

uint32
pglc_cache_partition_for_hash(uint64 hash)
{
	uint32		partition_bits = 0;
	uint32		partition_count = (uint32) pglc_cache_partition_count();

	Assert(partition_count >= 16 &&
		   (partition_count & (partition_count - 1)) == 0);
	while (partition_count > 1)
	{
		partition_bits++;
		partition_count >>= 1;
	}
	/* Keep partition routing on high hash bits to distribute related hash lanes. */
	return (uint32) (hash >> (64 - partition_bits));
}

static uint32
pglc_cache_partition(const PgLocalCacheCacheKey *key)
{
	uint64		hash = cache_key_hash64(key->database_oid, key->nspace,
										  key->key,
										  (uint16) strnlen(key->key,
													   sizeof(key->key)));

	return pglc_cache_partition_for_hash(hash);
}

static void
make_cache_key(PgLocalCacheCacheKey *result, Oid database_oid,
				   const char *nspace, const char *key, bool initialize_padding)
{
	/* New shared entries must never retain uninitialized backend memory. */
	if (initialize_padding)
		memset(result, 0, sizeof(*result));
	result->database_oid = database_oid;
	strlcpy(result->nspace, nspace, sizeof(result->nspace));
	strlcpy(result->key, key, sizeof(result->key));
}

uint32
cache_partition_for(Oid database_oid, const char *nspace, const char *key)
{
	PgLocalCacheCacheKey cache_key;

	make_cache_key(&cache_key, database_oid, nspace, key, false);
	return pglc_cache_partition(&cache_key);
}

void
make_relation_key(PgLocalCacheRelationKey *result, Oid database_oid,
				  const char *nspace)
{
	memset(result, 0, sizeof(*result));
	result->database_oid = database_oid;
	strlcpy(result->nspace, nspace, sizeof(result->nspace));
}

/* Compare/exchange is a full-barrier RMW, with overflow checked before change. */
uint64
pglc_atomic_fetch_add_checked(pg_atomic_uint64 *counter, uint64 amount)
{
	uint64		observed = pg_atomic_read_u64(counter);

	for (;;)
	{
		uint64		expected = observed;

		if (observed > (uint64) -1 - amount)
			ereport(ERROR,
					(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
					 errmsg("pg_local_cache fence counter overflow")));
		if (pg_atomic_compare_exchange_u64(counter, &expected,
										 observed + amount))
			return observed;
		observed = expected;
	}
}

uint64
pglc_atomic_fetch_sub_checked(pg_atomic_uint64 *counter, uint64 amount)
{
	uint64		observed = pg_atomic_read_u64(counter);

	for (;;)
	{
		uint64		expected = observed;

		if (observed < amount)
			ereport(ERROR,
					(errcode(ERRCODE_INTERNAL_ERROR),
					 errmsg("pg_local_cache fence counter underflow")));
		if (pg_atomic_compare_exchange_u64(counter, &expected,
										 observed - amount))
			return observed;
		observed = expected;
	}
}

/* Called under registry_lock.  Reused slots keep advancing both tags. */
static bool
initialize_relation_slot(PgLocalCacheRelationState *state, bool reuse)
{
	uint32		slot_index;
	PgLocalCacheRelationSlot *slot;
	uint64		generation;
	uint64		incarnation;
	uint64		previous_incarnation;
	uint64		version;

	if (reuse)
		slot_index = state->slot;
	else
	{
		for (slot_index = 0; slot_index < (uint32) pglc_relation_states;
			 slot_index++)
			if (!pglc_relation_slots[slot_index].in_use)
				break;
		if (slot_index == (uint32) pglc_relation_states)
			return false;
	}

	slot = &pglc_relation_slots[slot_index];
	generation = pglc_atomic_fetch_add_checked(&slot->generation, 1) + 1;
	incarnation = pglc_atomic_fetch_add_checked(
		&pglc_shared->relation_incarnation_counter, 1) + 1;
	previous_incarnation = pg_atomic_read_u64(&slot->incarnation);
	if (incarnation <= previous_incarnation)
		ereport(ERROR,
				(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
				 errmsg("pg_local_cache relation incarnation overflow")));
	(void) pglc_atomic_fetch_add_checked(&slot->incarnation,
									 incarnation - previous_incarnation);
	if (!reuse)
		slot->in_use = true;
	if (generation == 0 || incarnation == 0)
	{
		/* Exhausted identity slots stay poisoned and can never be reused. */
		slot->in_use = true;
		return false;
	}
	version = pg_atomic_read_u64(&slot->version);
	if (pg_atomic_read_u64(&slot->dirty_writers) != 0)
	{
		/* A slot with an outstanding fence cannot be safely recycled. */
		slot->in_use = true;
		return false;
	}
	if (version != 0)
		(void) pglc_atomic_fetch_sub_checked(&slot->version, version);
	state->slot = slot_index;
	state->slot_generation = generation;
	return true;
}

void
release_relation_slot(PgLocalCacheRelationState *state)
{
	if (state->slot < (uint32) pglc_relation_states)
	{
		PgLocalCacheRelationSlot *slot = &pglc_relation_slots[state->slot];

		uint64		previous = pglc_atomic_fetch_add_checked(&slot->generation, 1);

		/* A wrapped generation poisons the slot instead of permitting ABA. */
		slot->in_use = previous == (uint64) -1;
	}
}

PgLocalCacheRelationState *
get_relation_state(Oid database_oid, Oid relation_oid,
				   const char *nspace, bool create)
{
	PgLocalCacheRelationKey key;
	PgLocalCacheRelationState *state;
	bool		found;

	make_relation_key(&key, database_oid, nspace);
	state = hash_search(pglc_relation_hash, &key, HASH_FIND, NULL);
	found = state != NULL;
	if (state != NULL && create && state->pending_forget)
	{
		/* A forgotten identity stays reserved until every publisher releases it. */
		if (state->identity_pins != 0 ||
			pg_atomic_read_u64(
				&pglc_relation_slots[state->slot].dirty_writers) != 0)
			return NULL;
		release_relation_slot(state);
		(void) hash_search(pglc_relation_hash, &key, HASH_REMOVE, NULL);
		state = NULL;
		found = false;
	}
	if (state == NULL && create)
	{
		/*
		 * dynahash's max_size is a sizing hint unless callers enforce it.
		 * Keep the configured memory estimate true at runtime by refusing a
		 * new namespace before HASH_ENTER can grow the shared hash.
		 */
		if (hash_get_num_entries(pglc_relation_hash) >=
			(uint64) pglc_relation_states)
		{
			pg_atomic_fetch_add_u64(
				&pglc_shared->relation_state_admission_rejections, 1);
			return NULL;
		}
		state = hash_search(pglc_relation_hash, &key, HASH_ENTER_NULL,
							&found);
		if (state == NULL)
			pg_atomic_fetch_add_u64(
				&pglc_shared->relation_state_admission_rejections, 1);
	}
	if (state != NULL && !found)
	{
		PgLocalCacheRelationKey saved_key = state->key;

		memset(state, 0, sizeof(*state));
		state->key = saved_key;
		state->relation_oid = relation_oid;
		if (!initialize_relation_slot(state, false))
		{
			(void) hash_search(pglc_relation_hash, &key, HASH_REMOVE, NULL);
			return NULL;
		}
	}
	else if (state != NULL && create && OidIsValid(relation_oid) &&
			 state->relation_oid != relation_oid)
	{
		/* Published handles own this identity until their finish callback. */
		if (state->identity_pins != 0 ||
			!initialize_relation_slot(state, true))
			return NULL;

		state->relation_oid = relation_oid;
		state->pending_forget = false;
	}
	return state;
}

/* Called under registry_lock.  Every acquired identity pin has one release. */
void
release_relation_identity_pin(PgLocalCacheRelationState *state)
{
	Assert(state != NULL);
	Assert(state->identity_pins > 0);
	if (state->identity_pins == 0)
		ereport(ERROR,
				(errcode(ERRCODE_INTERNAL_ERROR),
				 errmsg("pg_local_cache relation identity pin underflow")));
	state->identity_pins--;
}

void
pglc_cache_forget_database_relations_locked(Oid database_oid)
{
	for (;;)
	{
		PgLocalCacheRelationKey keys[64];
		Size		count = 0;
		HASH_SEQ_STATUS seq;
		PgLocalCacheRelationState *state;
		Size		index;

		hash_seq_init(&seq, pglc_relation_hash);
		while ((state = hash_seq_search(&seq)) != NULL)
		{
			if (state->key.database_oid != database_oid)
				continue;
			state->pending_forget = true;
			if (state->identity_pins == 0 &&
				pg_atomic_read_u64(
					&pglc_relation_slots[state->slot].dirty_writers) == 0)
			{
				keys[count++] = state->key;
				if (count == lengthof(keys))
				{
					hash_seq_term(&seq);
					break;
				}
			}
		}
		if (count == 0)
			break;
		for (index = 0; index < count; index++)
		{
			state = hash_search(pglc_relation_hash, &keys[index],
								HASH_FIND, NULL);
			if (state != NULL && state->pending_forget &&
				state->identity_pins == 0 &&
				pg_atomic_read_u64(
					&pglc_relation_slots[state->slot].dirty_writers) == 0)
			{
				release_relation_slot(state);
				(void) hash_search(pglc_relation_hash, &keys[index],
								   HASH_REMOVE, NULL);
			}
		}
	}
}

bool
pglc_resolve_mapping_slot(PgLocalCacheMapping *mapping)
{
	PgLocalCacheRelationState *state;
	bool		resolved = false;

	pglc_require_preload();
	mapping->relation_slot = UINT32_MAX;
	mapping->relation_slot_generation = 0;
	LWLockAcquire(pglc_shared->registry_lock, LW_EXCLUSIVE);
	state = get_relation_state(MyDatabaseId, mapping->relation_oid,
							   mapping->nspace, true);
	if (state != NULL && state->relation_oid == mapping->relation_oid &&
		!state->pending_forget)
	{
		mapping->relation_slot = state->slot;
		mapping->relation_slot_generation = state->slot_generation;
		resolved = true;
	}
	LWLockRelease(pglc_shared->registry_lock);
	return resolved;
}

bool
pglc_mapping_slot_is_current(const PgLocalCacheMapping *mapping)
{
	return mapping->relation_slot < (uint32) pglc_relation_states &&
		mapping->relation_slot_generation == pg_atomic_read_u64(
			&pglc_relation_slots[mapping->relation_slot].generation);
}

bool
cache_entry_is_current_slot_locked(PgLocalCacheCacheEntry *entry)
{
	PgLocalCacheRelationSlot *slot;

	if (entry->relation_slot >= (uint32) pglc_relation_states)
		return false;
	slot = &pglc_relation_slots[entry->relation_slot];
	return entry->valid &&
		entry->slot_generation == pg_atomic_read_u64(&slot->generation) &&
		entry->global_epoch ==
		pg_atomic_read_u64(&pglc_shared->global_epoch) &&
		entry->relation_incarnation ==
		pg_atomic_read_u64(&slot->incarnation) &&
		entry->relation_version == pg_atomic_read_u64(&slot->version);
}

typedef struct PgLocalCacheFenceSnapshot
{
	uint64		global_version;
	uint64		global_epoch;
	uint64		global_dirty_writers;
	uint64		relation_version;
	uint64		relation_incarnation;
	uint64		relation_dirty_writers;
	uint64		config_generation;
	uint64		slot_generation;
	uint64		key_version;
	uint64		key_dirty_writers;
	uint64		entry_global_epoch;
	uint64		entry_relation_version;
	uint64		entry_relation_incarnation;
	uint64		entry_slot_generation;
	uint32		relation_slot;
} PgLocalCacheFenceSnapshot;

/* Caller holds key's partition lock, shared or exclusive. */
static bool
read_fence_snapshot(const PgLocalCacheMapping *mapping,
					PgLocalCacheCacheEntry *entry,
					PgLocalCacheFenceSnapshot *snapshot)
{
	PgLocalCacheRelationSlot *slot;
	uint64		global_version_after;
	uint64		relation_version_after;
	uint64		config_generation_after;
	uint64		slot_generation_after;
	uint64		relation_incarnation_after;

	if (mapping->relation_slot >= (uint32) pglc_relation_states)
		return false;
	memset(snapshot, 0, sizeof(*snapshot));
	slot = &pglc_relation_slots[mapping->relation_slot];
	snapshot->global_version =
		pg_atomic_read_u64(&pglc_shared->global_version);
	snapshot->relation_version = pg_atomic_read_u64(&slot->version);
	snapshot->config_generation =
		pg_atomic_read_u64(&pglc_shared->config_generation);
	snapshot->slot_generation = pg_atomic_read_u64(&slot->generation);
	snapshot->relation_incarnation = pg_atomic_read_u64(&slot->incarnation);
	pg_read_barrier();
	snapshot->global_dirty_writers =
		pg_atomic_read_u64(&pglc_shared->global_dirty_writers);
	snapshot->relation_dirty_writers =
		pg_atomic_read_u64(&slot->dirty_writers);
	snapshot->global_epoch = pg_atomic_read_u64(&pglc_shared->global_epoch);
	snapshot->relation_slot = mapping->relation_slot;
	snapshot->key_version = entry != NULL ? entry->version : 0;
	snapshot->key_dirty_writers = entry != NULL ? entry->dirty_writers : 0;
	snapshot->entry_global_epoch = entry != NULL ? entry->global_epoch : 0;
	snapshot->entry_relation_version =
		entry != NULL ? entry->relation_version : 0;
	snapshot->entry_relation_incarnation =
		entry != NULL ? entry->relation_incarnation : 0;
	snapshot->entry_slot_generation =
		entry != NULL ? entry->slot_generation : 0;
	pg_read_barrier();
	global_version_after = pg_atomic_read_u64(&pglc_shared->global_version);
	relation_version_after = pg_atomic_read_u64(&slot->version);
	config_generation_after =
		pg_atomic_read_u64(&pglc_shared->config_generation);
	slot_generation_after = pg_atomic_read_u64(&slot->generation);
	relation_incarnation_after = pg_atomic_read_u64(&slot->incarnation);
	return snapshot->global_version == global_version_after &&
		snapshot->relation_version == relation_version_after &&
		snapshot->config_generation == config_generation_after &&
		snapshot->slot_generation == slot_generation_after &&
		snapshot->relation_incarnation == relation_incarnation_after &&
		snapshot->config_generation == mapping->config_generation &&
		snapshot->slot_generation == mapping->relation_slot_generation &&
		snapshot->relation_incarnation != 0 &&
		snapshot->global_dirty_writers == 0 &&
		snapshot->relation_dirty_writers == 0 &&
		snapshot->key_dirty_writers == 0;
}

static bool
fence_snapshots_equal(const PgLocalCacheFenceSnapshot *left,
				  const PgLocalCacheFenceSnapshot *right)
{
	return memcmp(left, right, sizeof(*left)) == 0;
}

static bool
fence_snapshot_matches_token(const PgLocalCacheFenceSnapshot *snapshot,
							 const PgLocalCacheReadToken *token)
{
	return snapshot->config_generation == token->config_generation &&
		snapshot->global_version == token->global_version &&
		snapshot->global_epoch == token->global_epoch &&
		snapshot->relation_version == token->relation_version &&
		snapshot->relation_incarnation == token->relation_incarnation &&
		snapshot->slot_generation == token->slot_generation &&
		snapshot->relation_slot == token->relation_slot &&
		snapshot->key_version == token->key_version;
}

static bool
fence_snapshot_fences_match_token(const PgLocalCacheFenceSnapshot *snapshot,
								 const PgLocalCacheReadToken *token)
{
	return snapshot->config_generation == token->config_generation &&
		snapshot->global_version == token->global_version &&
		snapshot->global_epoch == token->global_epoch &&
		snapshot->relation_version == token->relation_version &&
		snapshot->relation_incarnation == token->relation_incarnation &&
		snapshot->slot_generation == token->slot_generation &&
		snapshot->relation_slot == token->relation_slot;
}

void
advance_global_version_locked(void)
{
	(void) pglc_atomic_fetch_add_checked(&pglc_shared->global_version, 1);
}

uint64
next_entry_generation(uint32 partition)
{
	PgLocalCachePartition *cache_partition =
		&pglc_shared->partitions[partition];

	/* Only called under this partition's exclusive lock. */
	if (cache_partition->entry_generation == (uint64) -1)
		ereport(ERROR,
				(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
				 errmsg("pg_local_cache key generation overflow")));
	return ++cache_partition->entry_generation;
}

int
cache_load_lease_ms(void)
{
	return Max(1000, pglc_statement_timeout_ms * 2);
}

/*
 * Return true only while the current owner still has a valid lease.  Revoking
 * an orphaned lease also changes the entry generation, fencing a late owner
 * from filling an entry that another worker has subsequently reclaimed.
 */
static bool
cache_load_is_active_locked(PgLocalCacheCacheEntry *entry, TimestampTz now,
								uint32 partition)
{
	if (!entry->loading)
		return false;
	if (!TimestampDifferenceExceeds(entry->load_started, now,
								cache_load_lease_ms()))
		return true;

	entry->loading = false;
	entry->load_id++;
	entry->version = next_entry_generation(partition);
	return false;
}

typedef struct PgLocalCacheEntryQuery
{
	PgLocalCachePartition *partition;
	uint64_t	hash;
	const char *key;
	uint16		key_len;
	Oid			database_oid;
	Oid			relation_oid;
	uint32		relation_slot;
	uint64		slot_generation;
	uint32		expected_id;
	uint32		corrupt_entry_id;
	bool		corrupt;
} PgLocalCacheEntryQuery;

static bool
cache_entry_block(PgLocalCachePartition *partition,
				  PgLocalCacheCacheEntry *entry, const char **block_out)
{
	uint32		class_size;
	uint32		request_size;
	const char *block;

	if (partition == NULL || entry == NULL || !entry->in_use ||
		entry->key_len > PGLC_KEY_MAX || entry->value_len > PGLC_VALUE_MAX ||
		(entry->negative && entry->value_len != 0))
		return false;
	if (entry->value_len > UINT32_MAX - (uint32) entry->key_len)
		return false;
	request_size = (uint32) entry->key_len + (uint32) entry->value_len;
	if (request_size != entry->block_len)
		return false;
	class_size = pglc_arena_block_class(&partition->arena, entry->block_ref);
	if (class_size == 0 || entry->block_len > class_size)
		return false;
	block = (const char *) pglc_arena_block(&partition->arena, entry->block_ref);
	if (block == NULL)
		return false;
	if (block_out != NULL)
		*block_out = block;
	return true;
}

static uint64_t
cache_entry_hash_by_id(uint32 entry_id, void *opaque)
{
	PgLocalCacheEntryQuery *query = (PgLocalCacheEntryQuery *) opaque;
	PgLocalCachePartition *partition = query->partition;

	if (entry_id == 0 || entry_id > partition->capacity ||
		!partition->entries[entry_id - 1].in_use)
	{
		query->corrupt = true;
		return 0;
	}

	return partition->entries[entry_id - 1].key_hash;
}

static bool
cache_entry_matches_query(uint32 entry_id, void *opaque)
{
	PgLocalCacheEntryQuery *query = (PgLocalCacheEntryQuery *) opaque;
	PgLocalCacheCacheEntry *entry;
	const char *entry_key;

	if (entry_id == 0 || entry_id > query->partition->capacity)
	{
		query->corrupt = true;
		return false;
	}
	entry = &query->partition->entries[entry_id - 1];
	if (!entry->in_use)
	{
		query->corrupt = true;
		return false;
	}
	if (!cache_entry_block(query->partition, entry, &entry_key))
	{
		query->corrupt = true;
		query->corrupt_entry_id = entry_id;
		return false;
	}
	if (entry->database_oid != query->database_oid ||
		entry->relation_oid != query->relation_oid ||
		entry->relation_slot != query->relation_slot ||
		entry->slot_generation != query->slot_generation ||
		entry->key_len != query->key_len)
		return false;
	return memcmp(entry_key, query->key, query->key_len) == 0;
}

static bool
cache_entry_matches_id(uint32 entry_id, void *opaque)
{
	PgLocalCacheEntryQuery *query = (PgLocalCacheEntryQuery *) opaque;

	if (entry_id == 0 || entry_id > query->partition->capacity)
	{
		query->corrupt = true;
		return false;
	}
	return entry_id == query->expected_id;
}

static bool
rebuild_cache_index(uint32 partition)
{
	PgLocalCachePartition *cache_partition =
		&pglc_shared->partitions[partition];
	PgLocalCacheEntryQuery query;
	bool		ok;

	memset(&query, 0, sizeof(query));
	query.partition = cache_partition;
	if (!pglc_partition_index_valid(cache_partition, false))
		return false;
	ok = pglc_index_rebuild_existing(&cache_partition->index,
									 cache_entry_hash_by_id, &query);
	return ok && !query.corrupt;
}

static void
cache_admission_rejected(bool arena)
{
	pglc_worker_stat_add(&pglc_shared->cache_admission_rejections,
						 offsetof(PgLocalCacheWorkerStats,
								  cache_admission_rejections), 1);
	if (arena)
		(void) pg_atomic_fetch_add_u64(
			&pglc_shared->arena_admission_rejections_total, 1);
}

static bool
cache_entry_remove_locked(uint32 partition, uint32 entry_id)
{
	PgLocalCachePartition *cache_partition =
		&pglc_shared->partitions[partition];
	PgLocalCacheCacheEntry *entry;
	PgLocalCacheEntryQuery query;
	uint32		removed;
	uint32		request_size;

	if (entry_id == 0 || entry_id > cache_partition->capacity)
		return false;
	entry = &cache_partition->entries[entry_id - 1];
	if (!entry->in_use)
		return false;
	if (!pglc_partition_index_valid(cache_partition, false) ||
		cache_partition->free_entry_head > cache_partition->capacity ||
		!cache_entry_block(cache_partition, entry, NULL))
		return false;
	memset(&query, 0, sizeof(query));
	query.partition = cache_partition;
	query.hash = entry->key_hash;
	query.expected_id = entry_id;
	removed = pglc_index_remove(&cache_partition->index, entry->key_hash,
								cache_entry_hash_by_id,
								cache_entry_matches_id, &query);
	if (removed != entry_id)
		ereport(ERROR,
				(errcode(ERRCODE_INTERNAL_ERROR),
				 errmsg("pg_local_cache cache descriptor missing from index")));
	request_size = entry->block_len;
	if (!pglc_arena_free(&cache_partition->arena, entry->block_ref,
						 request_size))
		ereport(ERROR,
				(errcode(ERRCODE_INTERNAL_ERROR),
				 errmsg("pg_local_cache slab block metadata is inconsistent")));
	entry->in_use = false;
	entry->valid = false;
	entry->loading = false;
	entry->dirty_writers = 0;
	entry->key_len = 0;
	entry->value_len = 0;
	entry->block_len = 0;
	entry->block_ref = PGLC_ARENA_NO_BLOCK;
	entry->free_next = cache_partition->free_entry_head;
	cache_partition->free_entry_head = entry_id;
	Assert(cache_partition->entry_count > 0);
	cache_partition->entry_count--;
	release_cache_entry();
	if (pglc_index_needs_rebuild(&cache_partition->index))
		(void) rebuild_cache_index(partition);
	return true;
}

static int
evict_cache_entries(uint32 partition, uint32 required_class,
					uint32 excluded_entry_id)
{
	PgLocalCachePartition *cache_partition =
		&pglc_shared->partitions[partition];
	uint32		victims[PGLC_EVICTION_BATCH];
	uint32		candidate_ids[PGLC_EVICTION_BATCH];
	uint64		candidate_access[PGLC_EVICTION_BATCH];
	uint32		victim_count = 0;
	uint32		candidate_count = 0;
	uint32		scan_count = Min(cache_partition->capacity,
								(uint32) PGLC_EVICTION_SAMPLE);
	uint32		start = cache_partition->eviction_bucket_cursor;
	uint32		scanned;
	int			removed = 0;
	TimestampTz now = GetCurrentTimestamp();

	for (scanned = 0; scanned < scan_count; scanned++)
	{
		uint32		entry_index = (start + scanned) % cache_partition->capacity;
		uint32		entry_id = entry_index + 1;
		PgLocalCacheCacheEntry *entry = &cache_partition->entries[entry_index];
		uint32		class_size;
		uint64		last_access;
		uint32		position;

		if (!entry->in_use || entry_id == excluded_entry_id ||
			entry->dirty_writers != 0 ||
			cache_load_is_active_locked(entry, now, partition))
			continue;
		class_size = pglc_arena_block_class(&cache_partition->arena,
											entry->block_ref);
		if (required_class != 0 && class_size != required_class)
			continue;
		if (!cache_entry_is_current_slot_locked(entry))
		{
			if (victim_count < PGLC_EVICTION_BATCH)
				victims[victim_count++] = entry_id;
			continue;
		}
		last_access = pg_atomic_read_u64(&entry->last_access);
		if (candidate_count == PGLC_EVICTION_BATCH &&
			last_access >= candidate_access[candidate_count - 1])
			continue;
		position = candidate_count < PGLC_EVICTION_BATCH ?
			candidate_count++ : PGLC_EVICTION_BATCH - 1;
		while (position > 0 && candidate_access[position - 1] > last_access)
		{
			candidate_access[position] = candidate_access[position - 1];
			candidate_ids[position] = candidate_ids[position - 1];
			position--;
		}
		candidate_access[position] = last_access;
		candidate_ids[position] = entry_id;
	}
	cache_partition->eviction_bucket_cursor = cache_partition->capacity == 0 ?
		0 : (start + scan_count) % cache_partition->capacity;
	for (scanned = 0; scanned < candidate_count &&
		 victim_count < PGLC_EVICTION_BATCH; scanned++)
		victims[victim_count++] = candidate_ids[scanned];
	for (scanned = 0; scanned < victim_count; scanned++)
		if (cache_entry_remove_locked(partition, victims[scanned]))
		{
			pglc_worker_stat_add(&pglc_shared->evictions,
								 offsetof(PgLocalCacheWorkerStats, evictions), 1);
			removed++;
		}
	return removed;
}

/*
 * Reserve one global cache slot before inserting. fetch_add is a full-barrier
 * RMW; undo reservations that observed a full cache before trying local
 * eviction. The count may briefly include concurrent reservations, so stats
 * clamp their reported value to cache_entries.
 */
static bool
reserve_cache_entry(void)
{
	uint64		previous = pg_atomic_fetch_add_u64(
			&pglc_shared->cache_entry_count, 1);

	if (previous < (uint64) pglc_cache_entries)
		return true;

	(void) pg_atomic_fetch_sub_u64(&pglc_shared->cache_entry_count, 1);
	return false;
}

static void
release_cache_entry(void)
{
	Assert(pg_atomic_read_u64(&pglc_shared->cache_entry_count) > 0);
	(void) pg_atomic_fetch_sub_u64(&pglc_shared->cache_entry_count, 1);
}

static PgLocalCacheCacheEntry *
cache_find_entry_locked(PgLocalCacheEntryQuery *query, uint32 *corrupt_entry_id)
{
	PgLocalCachePartition *cache_partition = query->partition;
	uint32		entry_id;

	if (!pglc_partition_index_valid(cache_partition, false))
	{
		query->corrupt = true;
		entry_id = PGLC_INDEX_TOMBSTONE;
	}
	else
		entry_id = pglc_index_find(&cache_partition->index, query->hash,
								   cache_entry_hash_by_id,
								   cache_entry_matches_query, query);
	if (query->corrupt || entry_id > cache_partition->capacity)
	{
		query->corrupt = true;
		if (corrupt_entry_id != NULL)
			*corrupt_entry_id = query->corrupt_entry_id != 0 ?
				query->corrupt_entry_id : PGLC_INDEX_TOMBSTONE;
		return NULL;
	}
	return entry_id == 0 ? NULL : &cache_partition->entries[entry_id - 1];
}

static bool
cache_alloc_entry_resources_locked(uint32 partition,
								   const PgLocalCacheEntryQuery *query,
								   uint32 *block_ref)
{
	PgLocalCachePartition *cache_partition = query->partition;
	uint16		key_len = query->key_len;
	uint32		class_size;

	if (pglc_index_needs_rebuild(&cache_partition->index) &&
		!rebuild_cache_index(partition))
		return false;
	if (cache_marker_find(partition, query->hash, query->key, key_len,
						  query->relation_slot, query->slot_generation) != 0)
		return false;
	while (!pglc_arena_alloc(&cache_partition->arena, key_len,
							 block_ref, &class_size))
	{
		if (evict_cache_entries(partition, pglc_arena_class_size(key_len), 0) == 0)
		{
			cache_admission_rejected(true);
			return false;
		}
	}
	if (cache_partition->free_entry_head == 0 &&
		evict_cache_entries(partition, 0, 0) == 0)
	{
		if (!pglc_arena_free(&cache_partition->arena, *block_ref, key_len))
			ereport(ERROR,
					(errcode(ERRCODE_INTERNAL_ERROR),
					 errmsg("pg_local_cache failed to release unindexed key block")));
		cache_admission_rejected(false);
		return false;
	}
	while (!reserve_cache_entry())
	{
		if (evict_cache_entries(partition, 0, 0) == 0)
		{
			if (!pglc_arena_free(&cache_partition->arena, *block_ref, key_len))
				ereport(ERROR,
						(errcode(ERRCODE_INTERNAL_ERROR),
						 errmsg("pg_local_cache failed to release unindexed key block")));
			cache_admission_rejected(false);
			return false;
		}
	}
	return true;
}

static uint32
cache_take_free_entry_locked(PgLocalCachePartition *cache_partition,
							 uint32 block_ref, uint16 key_len)
{
	PgLocalCacheCacheEntry *entry;
	uint32		entry_id;
#ifdef PGLC_TEST_HOOKS
	bool		test_occupied_head_injected = false;
	uint32		test_saved_free_head = 0;
#endif

#ifdef PGLC_TEST_HOOKS
	if (pglc_test_occupied_entry_free_head > 0 &&
		cache_partition->entry_count > 0)
	{
		uint32		candidate_id;

		for (candidate_id = 1; candidate_id <= cache_partition->capacity;
			 candidate_id++)
			if (cache_partition->entries[candidate_id - 1].in_use)
			{
				test_saved_free_head = cache_partition->free_entry_head;
				cache_partition->free_entry_head = candidate_id;
				pglc_test_occupied_entry_free_head = 0;
				test_occupied_head_injected = true;
				break;
			}
	}
#endif
	entry_id = cache_partition->free_entry_head;
	if (entry_id == 0 || entry_id > cache_partition->capacity)
	{
		(void) pglc_arena_free(&cache_partition->arena, block_ref, key_len);
		release_cache_entry();
		cache_admission_rejected(false);
		return 0;
	}
	entry = &cache_partition->entries[entry_id - 1];
	if (entry->in_use ||
		entry->free_next > cache_partition->capacity)
	{
#ifdef PGLC_TEST_HOOKS
		if (test_occupied_head_injected)
			cache_partition->free_entry_head = test_saved_free_head;
#endif
		(void) pglc_arena_free(&cache_partition->arena, block_ref, key_len);
		release_cache_entry();
		cache_admission_rejected(false);
		return 0;
	}
	cache_partition->free_entry_head = entry->free_next;
	return entry_id;
}

static PgLocalCacheCacheEntry *
cache_init_and_insert_entry_locked(uint32 partition, PgLocalCacheEntryQuery *query,
								   uint32 block_ref)
{
	PgLocalCachePartition *cache_partition = query->partition;
	PgLocalCacheCacheEntry *entry;
	uint16		key_len = query->key_len;
	uint32		entry_id;
	void	   *block;
	PglcIndexInsertResult insert_result = PGLC_INDEX_PROBE_LIMIT;

	entry_id = cache_take_free_entry_locked(cache_partition, block_ref, key_len);
	if (entry_id == 0)
		return NULL;

	entry = &cache_partition->entries[entry_id - 1];
	memset(entry, 0, sizeof(*entry));
	pg_atomic_init_u64(&entry->last_access, 0);
	entry->in_use = true;
	entry->key_hash = query->hash;
	entry->database_oid = query->database_oid;
	entry->block_ref = block_ref;
	entry->key_len = key_len;
	entry->block_len = key_len;
	entry->relation_oid = query->relation_oid;
	entry->relation_slot = query->relation_slot;
	entry->slot_generation = query->slot_generation;
	entry->version = next_entry_generation(partition);
	block = pglc_arena_block(&cache_partition->arena, block_ref);
	if (block == NULL)
	{
		entry->in_use = false;
		entry->free_next = cache_partition->free_entry_head;
		cache_partition->free_entry_head = entry_id;
		cache_partition->entry_count--;
		release_cache_entry();
		cache_admission_rejected(true);
		return NULL;
	}
	memcpy(block, query->key, key_len);
	cache_partition->entry_count++;
	query->expected_id = entry_id;
	if (!pglc_index_needs_rebuild(&cache_partition->index) ||
		rebuild_cache_index(partition))
		insert_result = pglc_index_insert(&cache_partition->index, query->hash,
										  entry_id, cache_entry_hash_by_id,
										  cache_entry_matches_query, query);
	if (insert_result == PGLC_INDEX_PROBE_LIMIT &&
		rebuild_cache_index(partition))
		insert_result = pglc_index_insert(&cache_partition->index, query->hash,
										  entry_id, cache_entry_hash_by_id,
										  cache_entry_matches_query, query);
	if (insert_result != PGLC_INDEX_INSERTED || query->corrupt)
	{
		if (!pglc_arena_free(&cache_partition->arena, block_ref, key_len))
			ereport(ERROR,
					(errcode(ERRCODE_INTERNAL_ERROR),
					 errmsg("pg_local_cache failed to release rejected key block")));
		entry->in_use = false;
		entry->key_len = 0;
		entry->block_len = 0;
		entry->block_ref = PGLC_ARENA_NO_BLOCK;
		entry->free_next = cache_partition->free_entry_head;
		cache_partition->free_entry_head = entry_id;
		Assert(cache_partition->entry_count > 0);
		cache_partition->entry_count--;
		release_cache_entry();
		cache_admission_rejected(false);
		return NULL;
	}
	return entry;
}

static PgLocalCacheCacheEntry *
get_cache_entry_internal(Oid database_oid, Oid relation_oid,
						 const char *nspace, const char *key,
						 uint32 relation_slot, uint64 slot_generation,
						 bool create, uint32 *corrupt_entry_id,
						 bool have_cached_hash, uint16 cached_key_len,
						 uint64 cached_hash, uint32 cached_partition)
{
	PgLocalCacheCacheEntry *entry;
	PgLocalCachePartition *cache_partition;
	PgLocalCacheEntryQuery query;
	uint32		partition;
	uint16		key_len;
	uint64		hash;
	uint32		block_ref;

	if (corrupt_entry_id != NULL)
		*corrupt_entry_id = 0;
	if (have_cached_hash)
	{
		key_len = cached_key_len;
		hash = cached_hash;
		partition = cached_partition;
	}
	else
	{
		key_len = (uint16) strnlen(key, PGLC_KEY_MAX);
		if (key_len == PGLC_KEY_MAX)
			return NULL;
		hash = cache_key_hash64(database_oid, nspace, key, key_len);
		partition = pglc_cache_partition_for_hash(hash);
	}
	cache_partition = &pglc_shared->partitions[partition];
	memset(&query, 0, sizeof(query));
	query.partition = cache_partition;
	query.hash = hash;
	query.key = key;
	query.key_len = key_len;
	query.database_oid = database_oid;
	query.relation_oid = relation_oid;
	query.relation_slot = relation_slot;
	query.slot_generation = slot_generation;
	entry = cache_find_entry_locked(&query, corrupt_entry_id);
	if (entry != NULL || query.corrupt || !create)
		return entry;
	if (!cache_alloc_entry_resources_locked(partition, &query, &block_ref))
		return NULL;
	return cache_init_and_insert_entry_locked(partition, &query, block_ref);
}

PgLocalCacheCacheEntry *
get_cache_entry(Oid database_oid, Oid relation_oid,
				const char *nspace, const char *key,
				uint32 relation_slot, uint64 slot_generation, bool create)
{
	return get_cache_entry_internal(database_oid, relation_oid, nspace, key,
									relation_slot, slot_generation, create, NULL,
									false, 0, 0, 0);
}

PgLocalCacheCacheEntry *
get_cache_entry_with_cached_hash(Oid database_oid, Oid relation_oid,
								 const char *nspace, const char *key,
								 uint32 relation_slot,
								 uint64 slot_generation, bool create,
								 uint16 key_len, uint64 hash,
								 uint32 partition)
{
	return get_cache_entry_internal(database_oid, relation_oid, nspace, key,
									relation_slot, slot_generation, create, NULL,
									true, key_len, hash, partition);
}

typedef struct PgLocalCacheMarkerQuery
{
	PgLocalCachePartition *partition;
	uint64_t	hash;
	const char *key;
	uint16		key_len;
	uint64	relation_slot_generation;
	uint32	relation_slot;
	uint32		expected_id;
    bool corrupt;
} PgLocalCacheMarkerQuery;

static bool
marker_key_offset(PgLocalCachePartition *partition, uint32 key_slot,
				  Size *offset)
{
	if (partition == NULL || offset == NULL || key_slot == 0 ||
		key_slot > partition->marker_key_capacity ||
		partition->marker_key_arena == NULL)
		return false;
#if SIZE_MAX < UINT64_MAX
	if (partition->marker_key_capacity > SIZE_MAX / PGLC_KEY_MAX)
		return false;
#endif
	*offset = (Size) (key_slot - 1) * PGLC_KEY_MAX;
	return *offset <= SIZE_MAX - PGLC_KEY_MAX;
}

static uint64_t
marker_hash_by_id(uint32 marker_id, void *opaque)
{
	PgLocalCacheMarkerQuery *query = (PgLocalCacheMarkerQuery *) opaque;
	PgLocalCacheDirtyMarker *marker;

	if (marker_id == 0 || marker_id > query->partition->marker_capacity)
	{
		query->corrupt = true;
		return 0;
	}
	marker = &query->partition->markers[marker_id - 1];
	if (!marker->in_use)
	{
		query->corrupt = true;
		return 0;
	}
	return marker->key_hash;
}

static bool
marker_matches_query(uint32 marker_id, void *opaque)
{
	PgLocalCacheMarkerQuery *query = (PgLocalCacheMarkerQuery *) opaque;
	PgLocalCacheDirtyMarker *marker;
	const char *marker_key;
	Size		offset;

	if (marker_id == 0 || marker_id > query->partition->marker_capacity)
	{
		query->corrupt = true;
		return false;
	}
	marker = &query->partition->markers[marker_id - 1];
	if (!marker->in_use)
	{
		query->corrupt = true;
		return false;
	}
	if (marker->key_len > PGLC_KEY_MAX || query->key_len > PGLC_KEY_MAX ||
		!marker_key_offset(query->partition, marker->key_slot, &offset))
	{
		query->corrupt = true;
		return false;
	}
	if (marker->key_hash != query->hash ||
		marker->relation_slot != query->relation_slot ||
		marker->relation_slot_generation != query->relation_slot_generation ||
		marker->key_len != query->key_len)
		return false;
	marker_key = query->partition->marker_key_arena + offset;
	return memcmp(marker_key, query->key, query->key_len) == 0;
}

static bool
marker_matches_id(uint32 marker_id, void *opaque)
{
	PgLocalCacheMarkerQuery *query = (PgLocalCacheMarkerQuery *) opaque;

	if (marker_id == 0 || marker_id > query->partition->marker_capacity)
	{
		query->corrupt = true;
		return false;
	}
	return marker_id == query->expected_id;
}

static bool
rebuild_marker_index(uint32 partition)
{
	PgLocalCachePartition *cache_partition =
		&pglc_shared->partitions[partition];
	PgLocalCacheMarkerQuery query;
	bool		ok;

	memset(&query, 0, sizeof(query));
	query.partition = cache_partition;
	if (!pglc_partition_index_valid(cache_partition, true))
		return false;
	ok = pglc_index_rebuild_existing(&cache_partition->marker_index,
									 marker_hash_by_id, &query);
	return ok && !query.corrupt;
}

static uint32
cache_marker_find(uint32 partition, uint64 hash, const char *key,
				  uint16 key_len, uint32 relation_slot,
				  uint64 relation_slot_generation)
{
	PgLocalCachePartition *cache_partition =
		&pglc_shared->partitions[partition];
	PgLocalCacheMarkerQuery query;

	memset(&query, 0, sizeof(query));
	query.partition = cache_partition;
	query.hash = hash;
	query.key = key;
	query.key_len = key_len;
	query.relation_slot = relation_slot;
	query.relation_slot_generation = relation_slot_generation;
	if (!pglc_partition_index_valid(cache_partition, true))
		query.corrupt = true;
	if (query.corrupt)
		return PGLC_INDEX_TOMBSTONE;
	{
		uint32		marker_id = pglc_index_find(&cache_partition->marker_index,
										 hash, marker_hash_by_id,
										 marker_matches_query, &query);

		return query.corrupt ? PGLC_INDEX_TOMBSTONE : marker_id;
	}
}

bool
reserve_cache_marker(uint32 partition,
					 const PgLocalCacheLocalDirtyEntry *local,
					 uint32 *marker_id, uint64 *marker_generation)
{
	PgLocalCachePartition *cache_partition =
		&pglc_shared->partitions[partition];
	PgLocalCacheMarkerQuery query;
	uint16		key_len = local->key.key_len;
	uint64		hash = local->cache_key_hash;
	uint32		found_id;
	uint32		id;
	uint32		key_slot;
	Size		key_offset;
	PgLocalCacheDirtyMarker *marker;
	PglcIndexInsertResult insert_result;
	uint64		observed;
	uint64		current_count;
#ifdef PGLC_TEST_HOOKS
	bool		test_occupied_head_injected = false;
	uint32		test_saved_free_head = 0;
#endif

	if (local->key.kind != PGLC_DIRTY_KEY ||
		(Size) key_len >= sizeof(local->key.key))
		return false;
	memset(&query, 0, sizeof(query));
	query.partition = cache_partition;
	query.hash = hash;
	query.key = local->key.key;
	query.key_len = key_len;
	query.relation_slot = local->shared_slot;
	query.relation_slot_generation = local->shared_slot_generation;
	if (!pglc_partition_index_valid(cache_partition, true))
		return false;
	found_id = pglc_index_find(&cache_partition->marker_index, hash,
							  marker_hash_by_id, marker_matches_query, &query);
	if (query.corrupt || found_id > cache_partition->marker_capacity)
		return false;
	if (found_id != 0)
	{
		marker = &cache_partition->markers[found_id - 1];
		if (marker->writer_count == (uint32) -1)
			return false;
		marker->writer_count++;
		*marker_id = found_id;
		*marker_generation = marker->generation;
		return true;
	}
#ifdef PGLC_TEST_HOOKS
	if (pglc_test_dirty_marker_limit > 0 &&
		pg_atomic_read_u64(&pglc_shared->dirty_marker_entries) >=
		(uint64) pglc_test_dirty_marker_limit)
		return false;
#endif
	if (cache_partition->marker_free_head == 0 ||
		cache_partition->marker_free_head > cache_partition->marker_capacity ||
		cache_partition->marker_key_free_head == 0 ||
		cache_partition->marker_key_free_head >
		cache_partition->marker_key_capacity ||
		cache_partition->marker_key_free_next == NULL ||
		cache_partition->marker_key_arena == NULL ||
		cache_partition->marker_generation == (uint64) -1)
		return false;
	if (pglc_index_needs_rebuild(&cache_partition->marker_index) &&
		!rebuild_marker_index(partition))
		return false;
#ifdef PGLC_TEST_HOOKS
	if (pglc_test_occupied_marker_free_head > 0 &&
		cache_partition->marker_count > 0)
	{
		uint32		candidate_id;

		for (candidate_id = 1;
			 candidate_id <= cache_partition->marker_capacity; candidate_id++)
			if (cache_partition->markers[candidate_id - 1].in_use)
			{
				test_saved_free_head = cache_partition->marker_free_head;
				cache_partition->marker_free_head = candidate_id;
				pglc_test_occupied_marker_free_head = 0;
				test_occupied_head_injected = true;
				break;
			}
	}
#endif
	id = cache_partition->marker_free_head;
	marker = &cache_partition->markers[id - 1];
	if (marker->in_use ||
		marker->free_next > cache_partition->marker_capacity)
	{
#ifdef PGLC_TEST_HOOKS
		if (test_occupied_head_injected)
			cache_partition->marker_free_head = test_saved_free_head;
#endif
		return false;
	}
	cache_partition->marker_free_head = marker->free_next;
	key_slot = cache_partition->marker_key_free_head;
	if (!marker_key_offset(cache_partition, key_slot, &key_offset))
	{
		cache_partition->marker_free_head = id;
		return false;
	}
	if (cache_partition->marker_key_free_next[key_slot - 1] >
		cache_partition->marker_key_capacity)
	{
		cache_partition->marker_free_head = id;
		return false;
	}
	cache_partition->marker_key_free_head =
		cache_partition->marker_key_free_next[key_slot - 1];
	memset(marker, 0, sizeof(*marker));
	marker->key_hash = hash;
	marker->key_slot = key_slot;
	marker->key_len = key_len;
	marker->relation_slot = local->shared_slot;
	marker->relation_slot_generation = local->shared_slot_generation;
	marker->relation_incarnation = local->shared_relation_incarnation;
	marker->generation = ++cache_partition->marker_generation;
	marker->writer_count = 1;
	marker->in_use = true;
	memcpy(cache_partition->marker_key_arena + key_offset,
		   local->key.key, key_len);
	query.expected_id = id;
	insert_result = pglc_index_insert(&cache_partition->marker_index, hash,
									  id, marker_hash_by_id,
									  marker_matches_id, &query);
	if (insert_result == PGLC_INDEX_PROBE_LIMIT)
	{
		if (rebuild_marker_index(partition))
			insert_result = pglc_index_insert(&cache_partition->marker_index,
										  hash, id, marker_hash_by_id,
										  marker_matches_id, &query);
	}
	if (insert_result != PGLC_INDEX_INSERTED)
	{
		marker->in_use = false;
		marker->free_next = cache_partition->marker_free_head;
		cache_partition->marker_free_head = id;
		cache_partition->marker_key_free_next[key_slot - 1] =
			cache_partition->marker_key_free_head;
		cache_partition->marker_key_free_head = key_slot;
		return false;
	}
	cache_partition->marker_count++;
	current_count = pg_atomic_fetch_add_u64(
		&pglc_shared->dirty_marker_entries, 1) + 1;
	observed = pg_atomic_read_u64(&pglc_shared->dirty_marker_highwater);
	while (current_count > observed &&
		   !pg_atomic_compare_exchange_u64(
			   &pglc_shared->dirty_marker_highwater, &observed,
			   current_count))
		;
	*marker_id = id;
	*marker_generation = marker->generation;
	return true;
}

void
release_cache_marker(uint32 partition, uint32 marker_id, uint64 generation)
{
	PgLocalCachePartition *cache_partition =
		&pglc_shared->partitions[partition];
	PgLocalCacheDirtyMarker *marker;
	PgLocalCacheMarkerQuery query;
	uint32		removed;
	uint32		key_slot;

	if (marker_id == 0 || marker_id > cache_partition->marker_capacity)
		return;
	marker = &cache_partition->markers[marker_id - 1];
	if (!marker->in_use || marker->generation != generation ||
		marker->writer_count == 0 || marker->key_slot == 0 ||
		marker->key_slot > cache_partition->marker_key_capacity ||
		marker->key_len > PGLC_KEY_MAX ||
		cache_partition->marker_key_free_next == NULL ||
		!pglc_partition_index_valid(cache_partition, true) ||
		cache_partition->marker_free_head > cache_partition->marker_capacity ||
		cache_partition->marker_key_free_head >
		cache_partition->marker_key_capacity)
		return;
	marker->writer_count--;
	if (marker->writer_count != 0)
		return;
	memset(&query, 0, sizeof(query));
	query.partition = cache_partition;
	query.expected_id = marker_id;
	removed = pglc_index_remove(&cache_partition->marker_index,
								marker->key_hash, marker_hash_by_id,
								marker_matches_id, &query);
	if (removed != marker_id)
		ereport(ERROR,
				(errcode(ERRCODE_INTERNAL_ERROR),
				 errmsg("pg_local_cache dirty marker missing from index")));
	key_slot = marker->key_slot;
	marker->in_use = false;
	marker->key_len = 0;
	marker->key_slot = 0;
	marker->free_next = cache_partition->marker_free_head;
	cache_partition->marker_free_head = marker_id;
	cache_partition->marker_key_free_next[key_slot - 1] =
		cache_partition->marker_key_free_head;
	cache_partition->marker_key_free_head = key_slot;
	cache_partition->marker_count--;
	(void) pg_atomic_fetch_sub_u64(&pglc_shared->dirty_marker_entries, 1);
	if (pglc_index_needs_rebuild(&cache_partition->marker_index))
		(void) rebuild_marker_index(partition);
}

static uint64
invalidate_all_locked(void)
{
	(void) pglc_atomic_fetch_add_checked(&pglc_shared->global_epoch, 1);
	return 1;
}

/* Caller holds key's partition lock exclusively. */
static bool
cache_retire_malformed_entry_locked(const PgLocalCacheMapping *mapping,
									const char *canonical_key,
									uint32 partition,
									uint32 corrupt_entry_id)
{
	PgLocalCacheCacheEntry *entry;
	PgLocalCacheFenceSnapshot snapshot;
	PgLocalCachePartition *cache_partition = &pglc_shared->partitions[partition];
	uint64		expected_hash;

	if (corrupt_entry_id == 0 ||
		corrupt_entry_id > cache_partition->capacity)
		return false;
	entry = &cache_partition->entries[corrupt_entry_id - 1];
	expected_hash = cache_key_hash64(MyDatabaseId, mapping->nspace,
									canonical_key,
									strnlen(canonical_key, PGLC_KEY_MAX));
	if (!entry->in_use || entry->database_oid != MyDatabaseId ||
		entry->key_hash != expected_hash ||
		entry->relation_oid != mapping->relation_oid ||
		entry->relation_slot != mapping->relation_slot ||
		entry->slot_generation != mapping->relation_slot_generation ||
		!read_fence_snapshot(mapping, entry, &snapshot) ||
		!cache_entry_is_current_slot_locked(entry))
		return false;

	if (entry->valid)
	{
		pglc_worker_stat_add(&pglc_shared->invalidations,
							 offsetof(PgLocalCacheWorkerStats, invalidations), 1);
		pglc_worker_stat_add(&pglc_shared->key_invalidations,
							 offsetof(PgLocalCacheWorkerStats, key_invalidations), 1);
	}
	entry->valid = false;
	entry->loading = false;
	entry->load_id++;
	entry->version = next_entry_generation(partition);
	entry->source_xmin = InvalidTransactionId;
	entry->source_observed_full_xid = 0;
	return true;
}

typedef struct PgLocalCacheLookupOutput
{
	char	   *value;
	Size		value_capacity;
	Size	   *value_len;
	bool	   *negative;
	TransactionId *source_xmin;
	PgLocalCacheReadToken *token;
} PgLocalCacheLookupOutput;

static void
cache_populate_read_token(const PgLocalCacheMapping *mapping,
						  const PgLocalCacheCacheEntry *entry,
						  const PgLocalCacheFenceSnapshot *before,
						  PgLocalCacheReadToken *token)
{
	token->config_generation = before->config_generation;
	token->global_version = before->global_version;
	token->global_epoch = before->global_epoch;
	token->relation_version = before->relation_version;
	token->relation_incarnation = before->relation_incarnation;
	token->slot_generation = before->slot_generation;
	token->relation_slot = mapping->relation_slot;
	token->key_version = entry != NULL ? entry->version : 0;
	token->source_observed_full_xid = entry != NULL ?
		entry->source_observed_full_xid : 0;
	token->has_entry = entry != NULL;
}

static bool
cache_copy_hit_locked(const PgLocalCacheMapping *mapping,
					  PgLocalCacheCacheEntry *entry,
					  PgLocalCachePartition *cache_partition,
					  const PgLocalCacheFenceSnapshot *before,
					  const PgLocalCacheLookupOutput *output, bool *malformed)
{
	PgLocalCacheFenceSnapshot after;
	const char *entry_block;
	uint64		access_clock;
	bool		hit = false;

	if (!cache_entry_block(cache_partition, entry, &entry_block))
		*malformed = true;
	else if (entry->negative)
	{
		*output->negative = true;
		hit = true;
	}
	else if (entry->value_len <= output->value_capacity)
	{
		const char *payload = entry_block + entry->key_len;

		memcpy(output->value, payload, entry->value_len);
		hit = true;
	}
	if (hit)
	{
		hit = read_fence_snapshot(mapping, entry, &after) &&
			fence_snapshots_equal(before, &after);
		if (hit && !entry->negative)
		{
			*output->value_len = entry->value_len;
			*output->source_xmin = entry->source_xmin;
		}
		else if (!hit)
		{
			*output->negative = false;
			*output->value_len = 0;
			*output->source_xmin = InvalidTransactionId;
			output->token->cacheable = false;
		}
	}
	/*
	 * Eviction only runs when admitting a new entry, and admission advances
	 * the clock.  Marking a hit with the current admission epoch gives the
	 * entry a second chance without a globally contended fetch-add on every
	 * lookup.
	 */
	access_clock = pg_atomic_read_u64(&pglc_shared->clock);
	if (pg_atomic_read_u64(&entry->last_access) != access_clock)
		pg_atomic_write_u64(&entry->last_access, access_clock);
	return hit;
}

static bool
cache_lookup_locked(const PgLocalCacheMapping *mapping,
					const char *canonical_key, uint32 partition,
					const PgLocalCacheLookupOutput *output,
					bool create, bool *complete, bool *malformed,
					uint32 *corrupt_entry_id)
{
	PgLocalCacheCacheEntry *entry;
	PgLocalCacheFenceSnapshot before;
	PgLocalCacheReadToken *token = output->token;
	bool		stable;
	bool		mapping_matches;

	*malformed = false;
	*corrupt_entry_id = 0;
	if (mapping->relation_slot >= (uint32) pglc_relation_states)
	{
		*complete = true;
		token->cacheable = false;
		return false;
	}
	entry = get_cache_entry_internal(MyDatabaseId, mapping->relation_oid,
									 mapping->nspace, canonical_key,
									 mapping->relation_slot,
									 mapping->relation_slot_generation,
									 create, corrupt_entry_id, false, 0, 0, 0);
	if (*corrupt_entry_id != 0)
		*malformed = true;
	mapping_matches = entry != NULL &&
		entry->relation_oid == mapping->relation_oid &&
		entry->relation_slot == mapping->relation_slot &&
		entry->slot_generation == mapping->relation_slot_generation;
	*complete = mapping_matches;
	stable = read_fence_snapshot(mapping, entry, &before);
	cache_populate_read_token(mapping, entry, &before, token);
	token->cacheable = stable && mapping_matches;
	if (!token->cacheable || !cache_entry_is_current_slot_locked(entry))
		return false;

	return cache_copy_hit_locked(mapping, entry, &pglc_shared->partitions[partition],
								 &before, output, malformed);
}

static bool
cache_lookup_pass(const PgLocalCacheMapping *mapping, const char *canonical_key,
				  uint32 partition, const PgLocalCacheLookupOutput *output)
{
	bool		complete = false;
	bool		malformed = false;
	uint32		corrupt_entry_id = 0;
	bool		hit;

	pglc_partition_lock_acquire(partition, LW_SHARED);
	hit = cache_lookup_locked(mapping, canonical_key, partition, output,
							  false, &complete, &malformed, &corrupt_entry_id);
	pglc_partition_lock_release(partition);

	if (malformed)
	{
		/* Recheck, retire and refresh the token while holding the write lock. */
		*output->negative = false;
		*output->value_len = 0;
		pglc_partition_lock_acquire(partition, LW_EXCLUSIVE);
		(void) cache_retire_malformed_entry_locked(mapping, canonical_key,
												   partition, corrupt_entry_id);
		hit = cache_lookup_locked(mapping, canonical_key, partition, output,
								  false, &complete, &malformed, &corrupt_entry_id);
		pglc_partition_lock_release(partition);
	}
	else if (!complete)
	{
		*output->negative = false;
		*output->value_len = 0;
		pglc_partition_lock_acquire(partition, LW_EXCLUSIVE);
		hit = cache_lookup_locked(mapping, canonical_key, partition, output,
								  true, &complete, &malformed, &corrupt_entry_id);
		pglc_partition_lock_release(partition);
	}

	return hit;
}

static bool
pglc_cache_lookup_internal(const PgLocalCacheMapping *mapping,
						   const char *canonical_key,
						   char *value, Size value_capacity,
						   Size *value_len, bool *negative,
						   TransactionId *source_xmin,
						   PgLocalCacheReadToken *token,
						   bool count_stats)
{
	const PgLocalCacheLookupOutput output = {
		.value = value,
		.value_capacity = value_capacity,
		.value_len = value_len,
		.negative = negative,
		.source_xmin = source_xmin,
		.token = token
	};
	PgLocalCacheCacheKey cache_key;
	uint32		partition;
	bool		hit;
#ifdef PGLC_TEST_HOOKS
	bool		rechecked_after_pause = false;
#endif

	pglc_require_preload();
	make_cache_key(&cache_key, MyDatabaseId, mapping->nspace,
				   canonical_key, false);
	partition = pglc_cache_partition(&cache_key);
	for (;;)
	{
		memset(token, 0, sizeof(*token));
		*negative = false;
		*value_len = 0;
		*source_xmin = InvalidTransactionId;

#ifdef PGLC_TEST_HOOKS
		if (!rechecked_after_pause)
			(void) pglc_test_pause_at("before_lookup_lock");
#endif
		hit = cache_lookup_pass(mapping, canonical_key, partition, &output);
#ifdef PGLC_TEST_HOOKS
		if (!rechecked_after_pause &&
			pglc_test_pause_at("after_lookup_unlock"))
		{
			rechecked_after_pause = true;
			continue;
		}
		if (token->cacheable)
			pglc_test_pause_at("after_token");
#endif
		break;
	}

	if (count_stats && hit)
	{
		pglc_worker_stat_add(&pglc_shared->cache_hits,
						 offsetof(PgLocalCacheWorkerStats, cache_hits), 1);
		if (*negative)
			pglc_worker_stat_add(&pglc_shared->negative_hits,
							 offsetof(PgLocalCacheWorkerStats, negative_hits), 1);
	}
	else if (count_stats)
		pglc_worker_stat_add(&pglc_shared->cache_misses,
						 offsetof(PgLocalCacheWorkerStats, cache_misses), 1);
	return hit;
}

bool
pglc_cache_lookup(const PgLocalCacheMapping *mapping, const char *canonical_key,
				 char *value, Size value_capacity, Size *value_len,
				 bool *negative, TransactionId *source_xmin,
				 PgLocalCacheReadToken *token)
{
	return pglc_cache_lookup_internal(mapping, canonical_key,
								  value, value_capacity, value_len,
								  negative, source_xmin, token, true);
}

bool
pglc_cache_lookup_quiet(const PgLocalCacheMapping *mapping,
						const char *canonical_key,
						char *value, Size value_capacity, Size *value_len,
						bool *negative, TransactionId *source_xmin,
						PgLocalCacheReadToken *token)
{
	return pglc_cache_lookup_internal(mapping, canonical_key,
								  value, value_capacity, value_len,
									  negative, source_xmin, token, false);
}

bool
pglc_cache_retire_positive(const PgLocalCacheMapping *mapping,
						   const char *canonical_key,
						   const PgLocalCacheReadToken *token,
						   TransactionId expected_xmin)
{
	PgLocalCacheCacheEntry *entry;
	PgLocalCacheFenceSnapshot snapshot;
	uint32		partition;
	bool		retired = false;

	pglc_require_preload();
	if (!token->cacheable || !token->has_entry ||
		mapping->config_generation != token->config_generation)
		return false;

	partition = cache_partition_for(MyDatabaseId, mapping->nspace,
									 canonical_key);
	pglc_partition_lock_acquire(partition, LW_EXCLUSIVE);
	entry = get_cache_entry(MyDatabaseId, mapping->relation_oid,
							mapping->nspace, canonical_key,
							mapping->relation_slot,
							mapping->relation_slot_generation, false);
	if (entry != NULL && read_fence_snapshot(mapping, entry, &snapshot) &&
		fence_snapshot_matches_token(&snapshot, token) &&
		entry->relation_oid == mapping->relation_oid &&
		entry->relation_slot == mapping->relation_slot &&
		entry->slot_generation == mapping->relation_slot_generation &&
		cache_entry_is_current_slot_locked(entry) &&
		!entry->negative &&
		TransactionIdEquals(entry->source_xmin, expected_xmin) &&
		entry->source_observed_full_xid == token->source_observed_full_xid)
	{
		entry->valid = false;
		entry->loading = false;
		entry->load_id++;
		entry->version = next_entry_generation(partition);
		entry->source_xmin = InvalidTransactionId;
		entry->source_observed_full_xid = 0;
		retired = true;
	}
	pglc_partition_lock_release(partition);
	return retired;
}

static void
cache_store_abort_load_locked(PgLocalCacheCacheEntry *entry)
{
	entry->loading = false;
	entry->load_id++;
}

static void
cache_store_invalidate_load_locked(PgLocalCacheCacheEntry *entry)
{
	entry->valid = false;
	cache_store_abort_load_locked(entry);
}

static bool
cache_store_grow_block_locked(uint32 partition, PgLocalCacheCacheEntry *entry,
							  uint32 new_block_len, uint32 requested_class)
{
	PgLocalCachePartition *cache_partition = &pglc_shared->partitions[partition];
	uint32		entry_id = (uint32) (entry - cache_partition->entries) + 1;
	uint32		old_block_ref = entry->block_ref;
	uint32		old_block_len = entry->block_len;
	uint32		new_block_ref = old_block_ref;
	uint32		new_class;
	char	   *block;
	const char *old_block;

	while (!pglc_arena_alloc(&cache_partition->arena, new_block_len,
							 &new_block_ref, &new_class))
	{
		if (evict_cache_entries(partition, requested_class, entry_id) == 0)
		{
			/* The old payload is still intact. */
			cache_store_abort_load_locked(entry);
			cache_admission_rejected(true);
			return false;
		}
	}
	block = (char *) pglc_arena_block(&cache_partition->arena, new_block_ref);
	old_block = (const char *) pglc_arena_block(&cache_partition->arena,
											   old_block_ref);
	if (block == NULL || old_block == NULL || new_class < new_block_len)
	{
		(void) pglc_arena_free(&cache_partition->arena, new_block_ref,
							  new_block_len);
		cache_store_invalidate_load_locked(entry);
		cache_admission_rejected(true);
		return false;
	}
	memcpy(block, old_block, entry->key_len);
	entry->block_ref = new_block_ref;
	entry->block_len = (uint16) new_block_len;
	if (!pglc_arena_free(&cache_partition->arena, old_block_ref, old_block_len))
	{
		cache_store_invalidate_load_locked(entry);
		cache_admission_rejected(true);
		return false;
	}
	return true;
}

static bool
cache_store_prepare_block_locked(uint32 partition, PgLocalCacheCacheEntry *entry,
								 uint32 new_value_len, char **block_out)
{
	PgLocalCachePartition *cache_partition = &pglc_shared->partitions[partition];
	uint32		old_block_ref = entry->block_ref;
	uint32		old_block_len = entry->block_len;
	uint32		old_class = pglc_arena_block_class(&cache_partition->arena,
												  old_block_ref);
	uint32		new_block_len;
	uint32		requested_class;
	char	   *block;

	if (entry->key_len > UINT32_MAX - new_value_len ||
		entry->key_len > UINT16_MAX - new_value_len)
	{
		cache_store_invalidate_load_locked(entry);
		cache_admission_rejected(true);
		return false;
	}
	new_block_len = (uint32) entry->key_len + new_value_len;
	requested_class = pglc_arena_class_size(new_block_len);
	if (requested_class == 0 || old_class == 0 ||
		old_block_len != entry->key_len + entry->value_len ||
		old_block_len > old_class ||
		entry->key_len > new_block_len ||
		new_value_len > new_block_len - entry->key_len)
	{
		cache_store_invalidate_load_locked(entry);
		cache_admission_rejected(true);
		return false;
	}
	if (requested_class > old_class)
	{
		if (!cache_store_grow_block_locked(partition, entry, new_block_len,
										   requested_class))
			return false;
	}
	else
	{
		if (!pglc_arena_resize(&cache_partition->arena, old_block_ref,
							   old_block_len, new_block_len))
		{
			cache_store_invalidate_load_locked(entry);
			cache_admission_rejected(true);
			return false;
		}
		entry->block_len = (uint16) new_block_len;
	}
	block = (char *) pglc_arena_block(&cache_partition->arena, entry->block_ref);
	if (block == NULL ||
		pglc_arena_block_class(&cache_partition->arena,
							 entry->block_ref) < new_block_len)
	{
		cache_store_invalidate_load_locked(entry);
		cache_admission_rejected(true);
		return false;
	}
	*block_out = block;
	return true;
}

typedef struct PgLocalCacheStore
{
	const PgLocalCacheMapping *mapping;
	const char *canonical_key;
	const PgLocalCacheReadToken *token;
	const char *value;
	Size		value_len;
	bool		negative;
	uint64		load_id;
	TransactionId source_xmin;
	uint64		observed_full_xid;
	uint32		partition;
} PgLocalCacheStore;

static bool
cache_store_locked(const PgLocalCacheStore *store, bool *copied_out)
{
	const PgLocalCacheMapping *mapping = store->mapping;
	const PgLocalCacheReadToken *token = store->token;
	PgLocalCacheCacheEntry *entry;
	PgLocalCacheFenceSnapshot before;
	PgLocalCacheFenceSnapshot after;
	uint32		new_value_len;
	char	   *block;
	bool		stored;

	entry = get_cache_entry(MyDatabaseId, mapping->relation_oid,
							mapping->nspace, store->canonical_key,
							mapping->relation_slot,
							mapping->relation_slot_generation, false);
	if (entry == NULL || !read_fence_snapshot(mapping, entry, &before) ||
		!fence_snapshot_matches_token(&before, token) ||
		entry->relation_oid != mapping->relation_oid ||
		entry->relation_slot != mapping->relation_slot ||
		entry->slot_generation != mapping->relation_slot_generation ||
		store->load_id == 0 || !entry->loading || entry->load_id != store->load_id ||
		entry->global_epoch != token->global_epoch ||
		entry->relation_version != token->relation_version ||
		entry->relation_incarnation != token->relation_incarnation ||
		entry->version != token->key_version)
		return false;

	new_value_len = store->negative ? 0 : (uint32) store->value_len;
	if (!cache_store_prepare_block_locked(store->partition, entry, new_value_len,
										  &block))
		return false;
	if (!store->negative && store->value_len > 0)
	{
		memcpy(block + entry->key_len, store->value, store->value_len);
		if (copied_out != NULL)
			*copied_out = true;
	}
	entry->negative = store->negative;
	entry->value_len = (uint16) new_value_len;
	entry->source_xmin = store->negative ?
		InvalidTransactionId : store->source_xmin;
	entry->source_observed_full_xid = store->observed_full_xid;
	entry->global_epoch = token->global_epoch;
	entry->relation_version = token->relation_version;
	entry->relation_incarnation = token->relation_incarnation;
	entry->relation_slot = token->relation_slot;
	entry->slot_generation = token->slot_generation;
	/*
	 * The first successful fill wins.  Moving to a fresh generation
	 * prevents a timed-out or orphaned former loader from overwriting it.
	 * The successful owner fill also completes its outstanding lease.
	 */
	entry->version = next_entry_generation(store->partition);
	cache_store_abort_load_locked(entry);
	pg_write_barrier();
	entry->valid = true;
	stored = read_fence_snapshot(mapping, entry, &after) &&
		fence_snapshot_fences_match_token(&after, token) &&
		entry->valid;
	if (!stored)
		cache_store_invalidate_load_locked(entry);
	pg_atomic_write_u64(
		&entry->last_access,
		pg_atomic_fetch_add_u64(&pglc_shared->clock, 1) + 1);
	return stored;
}

bool
pglc_cache_store(const PgLocalCacheMapping *mapping, const char *canonical_key,
				const PgLocalCacheReadToken *token, const char *value,
				Size value_len, bool negative, uint64 load_id,
				TransactionId source_xmin)
{
	PgLocalCacheStore store = {
		.mapping = mapping,
		.canonical_key = canonical_key,
		.token = token,
		.value = value,
		.value_len = value_len,
		.negative = negative,
		.load_id = load_id,
		.source_xmin = source_xmin
	};
	bool		stored;
#ifdef PGLC_TEST_HOOKS
	bool		copied = false;
#endif

	if (!token->cacheable || !token->has_entry || value_len > PGLC_VALUE_MAX ||
		mapping->config_generation != token->config_generation ||
		pg_atomic_read_u64(&pglc_shared->config_generation) !=
		token->config_generation)
		return false;

	/*
	 * Read PostgreSQL's FullTransactionId horizon before taking our cache
	 * LWLock.  ReadNextFullTransactionId() takes XidGenLock, so this ordering
	 * avoids nesting PostgreSQL's transaction lock inside the extension lock.
	 * The horizon lets SQL readers reject an entry before a 32-bit heap xmin
	 * can become ambiguous after wraparound.
	 */
	store.observed_full_xid =
		U64FromFullTransactionId(ReadNextFullTransactionId());

#ifdef PGLC_TEST_HOOKS
	pglc_test_pause_at("before_store");
#endif

	store.partition = cache_partition_for(MyDatabaseId, mapping->nspace,
									 canonical_key);
#ifdef PGLC_TEST_HOOKS
	pglc_test_pause_at("before_store_lock");
#endif
	pglc_partition_lock_acquire(store.partition, LW_EXCLUSIVE);
#ifdef PGLC_TEST_HOOKS
	stored = cache_store_locked(&store, &copied);
#else
	stored = cache_store_locked(&store, NULL);
#endif
	pglc_partition_lock_release(store.partition);
#ifdef PGLC_TEST_HOOKS
	if (copied)
		pglc_test_pause_at("after_store_unlock");
#endif
	if (stored && negative)
		pglc_worker_stat_add(&pglc_shared->negative_writes,
						 offsetof(PgLocalCacheWorkerStats, negative_writes), 1);
	return stored;
}

static bool
cache_claim_can_start_locked(const PgLocalCacheMapping *mapping,
							 const char *canonical_key, uint32 partition,
							 const PgLocalCacheCacheEntry *entry,
							 const PgLocalCacheFenceSnapshot *before)
{
	uint32		marker_id;
	uint16		key_len;

	if (before->config_generation != mapping->config_generation ||
		before->slot_generation != mapping->relation_slot_generation ||
		before->relation_incarnation == 0 ||
		(entry != NULL &&
		 (entry->relation_oid != mapping->relation_oid ||
		  entry->relation_slot != mapping->relation_slot ||
		  entry->slot_generation != mapping->relation_slot_generation)))
		return false;

	key_len = (uint16) strnlen(canonical_key, PGLC_KEY_MAX);
	if (key_len == PGLC_KEY_MAX)
		return false;
	marker_id = cache_marker_find(partition,
								  cache_key_hash64(MyDatabaseId, mapping->nspace,
											   canonical_key, key_len),
								  canonical_key, key_len, mapping->relation_slot,
								  mapping->relation_slot_generation);
	return pg_atomic_read_u64(&pglc_shared->global_dirty_writers) == 0 &&
		pg_atomic_read_u64(
			&pglc_relation_slots[mapping->relation_slot].dirty_writers) == 0 &&
		(entry == NULL || entry->dirty_writers == 0) && marker_id == 0;
}

static PgLocalCacheLoadClaim
cache_claim_load_locked(const PgLocalCacheMapping *mapping,
						const char *canonical_key,
						const PgLocalCacheReadToken *token,
						uint64 *load_id, uint32 partition, TimestampTz now)
{
	PgLocalCacheCacheEntry *entry;
	PgLocalCacheFenceSnapshot before;
	PgLocalCacheFenceSnapshot after;
	bool		snapshot_stable;

	if (mapping->relation_slot >= (uint32) pglc_relation_states)
		return PGLC_LOAD_BYPASS;
	entry = get_cache_entry(MyDatabaseId, mapping->relation_oid,
							mapping->nspace, canonical_key,
							mapping->relation_slot,
							mapping->relation_slot_generation, false);
	snapshot_stable = read_fence_snapshot(mapping, entry, &before);
	if (!cache_claim_can_start_locked(mapping, canonical_key, partition, entry,
									  &before))
		return PGLC_LOAD_BYPASS;

	/* A quiet stale token must refresh before any lease state can change. */
	if (!snapshot_stable || entry == NULL ||
		!fence_snapshot_matches_token(&before, token))
		return PGLC_LOAD_RETRY;

	/* A current value wins; never let a follower replace it with another read. */
	if (cache_entry_is_current_slot_locked(entry))
		return PGLC_LOAD_RETRY;
	if (entry->loading &&
		(entry->global_epoch != token->global_epoch ||
		 entry->relation_version != token->relation_version ||
		 entry->relation_incarnation !=
		 token->relation_incarnation ||
		 entry->version != token->key_version))
	{
		entry->loading = false;
		entry->load_id++;
	}

	if (cache_load_is_active_locked(entry, now, partition))
		return PGLC_LOAD_WAIT;
	/* An expired lease revokes this token; retry with the new entry version. */
	if (entry->version != token->key_version)
		return PGLC_LOAD_RETRY;

	entry->loading = true;
	entry->load_started = now;
	/* Lease tags replace payload fences; old bytes must become ineligible first. */
	entry->valid = false;
	entry->global_epoch = token->global_epoch;
	entry->relation_version = token->relation_version;
	entry->relation_incarnation = token->relation_incarnation;
	entry->load_id++;
	if (entry->load_id == 0)
		entry->load_id = 1;
	*load_id = entry->load_id;
	pg_read_barrier();
	if (!read_fence_snapshot(mapping, entry, &after) ||
		!fence_snapshot_matches_token(&after, token))
	{
		if (entry->loading && entry->load_id == *load_id)
		{
			entry->loading = false;
			entry->load_id++;
		}
		*load_id = 0;
		return PGLC_LOAD_RETRY;
	}
	pglc_worker_stat_add(&pglc_shared->singleflight_leaders,
						 offsetof(PgLocalCacheWorkerStats, singleflight_leaders), 1);
	return PGLC_LOAD_OWNER;
}

PgLocalCacheLoadClaim
pglc_cache_claim_load(const PgLocalCacheMapping *mapping,
					  const char *canonical_key,
					  const PgLocalCacheReadToken *token,
					  uint64 *load_id)
{
	PgLocalCacheLoadClaim result;
	TimestampTz now = GetCurrentTimestamp();
	uint32		partition;

	*load_id = 0;
	if (!token->cacheable || !token->has_entry)
		return PGLC_LOAD_BYPASS;

#ifdef PGLC_TEST_HOOKS
	pglc_test_pause_at("before_claim");
#endif

	partition = cache_partition_for(MyDatabaseId, mapping->nspace,
									 canonical_key);
#ifdef PGLC_TEST_HOOKS
	pglc_test_pause_at("before_claim_lock");
#endif
	pglc_partition_lock_acquire(partition, LW_EXCLUSIVE);
	result = cache_claim_load_locked(mapping, canonical_key, token, load_id,
									 partition, now);
	pglc_partition_lock_release(partition);
#ifdef PGLC_TEST_HOOKS
	if (result == PGLC_LOAD_OWNER)
		pglc_test_pause_at("after_claim_unlock");
#endif
	return result;
}

void
pglc_cache_release_load(const PgLocalCacheMapping *mapping,
						const char *canonical_key,
						const PgLocalCacheReadToken *claim_token,
						uint64 load_id)
{
	PgLocalCacheCacheEntry *entry;
	uint32		partition;

	pglc_require_preload();
	if (load_id == 0 || claim_token == NULL ||
		!claim_token->cacheable || !claim_token->has_entry)
		return;
	partition = cache_partition_for(MyDatabaseId, mapping->nspace,
									 canonical_key);
	pglc_partition_lock_acquire(partition, LW_EXCLUSIVE);
	entry = get_cache_entry(MyDatabaseId, mapping->relation_oid,
							mapping->nspace, canonical_key,
							mapping->relation_slot,
							mapping->relation_slot_generation, false);
	if (entry != NULL &&
		entry->relation_oid == mapping->relation_oid &&
		entry->relation_slot == mapping->relation_slot &&
		entry->slot_generation == mapping->relation_slot_generation &&
		entry->version == claim_token->key_version &&
		entry->loading && entry->load_id == load_id &&
		entry->global_epoch == claim_token->global_epoch &&
		entry->relation_version == claim_token->relation_version &&
		entry->relation_incarnation == claim_token->relation_incarnation)
		entry->loading = false;
	pglc_partition_lock_release(partition);
}

void
pglc_note_singleflight_waiter(void)
{
	pglc_worker_stat_add(&pglc_shared->singleflight_waiters,
					 offsetof(PgLocalCacheWorkerStats, singleflight_waiters), 1);
}

void
pglc_note_singleflight_reuse(void)
{
	pglc_worker_stat_add(&pglc_shared->singleflight_reuses,
					 offsetof(PgLocalCacheWorkerStats, singleflight_reuses), 1);
}

void
pglc_note_singleflight_timeout(void)
{
	pglc_worker_stat_add(&pglc_shared->singleflight_timeouts,
					 offsetof(PgLocalCacheWorkerStats, singleflight_timeouts), 1);
}

uint64
pglc_cache_invalidate_namespace(Oid database_oid, const char *nspace)
{
	PgLocalCacheRelationState *state;
	uint32		slot_index = UINT32_MAX;
	uint64		slot_generation = 0;
	uint64		relation_incarnation = 0;
	uint64		relation_version = 0;
	uint64		global_epoch = 0;
	uint64		count;

	pglc_require_preload();
	LWLockAcquire(pglc_shared->registry_lock, LW_EXCLUSIVE);
	state = get_relation_state(database_oid, InvalidOid, nspace, false);
	if (state != NULL)
	{
		if (state->identity_pins == (uint64) -1)
			state = NULL;
		else
			state->identity_pins++;
	}
	if (state != NULL)
	{
		slot_index = state->slot;
		slot_generation = state->slot_generation;
	}
	LWLockRelease(pglc_shared->registry_lock);
	if (slot_index != UINT32_MAX)
	{
		PgLocalCacheRelationSlot *slot = &pglc_relation_slots[slot_index];

		if (pg_atomic_read_u64(&slot->generation) == slot_generation)
		{
			relation_incarnation = pg_atomic_read_u64(&slot->incarnation);
			global_epoch = pg_atomic_read_u64(&pglc_shared->global_epoch);
			(void) pglc_atomic_fetch_add_checked(&slot->dirty_writers, 1);
			relation_version =
				pglc_atomic_fetch_add_checked(&slot->version, 1);
		}
	}
	count = 0;
	{
		uint32		partition;

		for (partition = 0; partition < (uint32) pglc_cache_partition_count();
			 partition++)
		{
			PgLocalCachePartition *cache_partition =
				&pglc_shared->partitions[partition];
			uint32		entry_index;

			pglc_partition_lock_acquire(partition, LW_SHARED);
			for (entry_index = 0; entry_index < cache_partition->capacity;
				 entry_index++)
			{
				PgLocalCacheCacheEntry *entry =
					&cache_partition->entries[entry_index];

				if (entry->in_use && entry->database_oid == database_oid &&
					slot_index != UINT32_MAX && entry->valid &&
					entry->relation_slot == slot_index &&
					entry->slot_generation == slot_generation &&
					entry->global_epoch == global_epoch &&
					entry->relation_incarnation == relation_incarnation &&
					entry->relation_version == relation_version)
					count++;
			}
			pglc_partition_lock_release(partition);
		}
	}
	if (slot_index != UINT32_MAX)
	{
		PgLocalCacheRelationSlot *slot = &pglc_relation_slots[slot_index];

		if (pg_atomic_read_u64(&slot->generation) == slot_generation)
		{
			(void) pglc_atomic_fetch_add_checked(&slot->version, 1);
			(void) pglc_atomic_fetch_sub_checked(&slot->dirty_writers, 1);
		}
		LWLockAcquire(pglc_shared->registry_lock, LW_EXCLUSIVE);
		state = get_relation_state(database_oid, InvalidOid, nspace, false);
		if (state != NULL && state->slot == slot_index &&
			state->slot_generation == slot_generation)
		{
			release_relation_identity_pin(state);
			if (state->identity_pins == 0 &&
				pg_atomic_read_u64(&slot->dirty_writers) == 0 &&
				state->pending_forget)
			{
				release_relation_slot(state);
				(void) hash_search(pglc_relation_hash, &state->key,
								   HASH_REMOVE, NULL);
			}
		}
		LWLockRelease(pglc_shared->registry_lock);
	}
	pglc_worker_stat_add(&pglc_shared->invalidations,
						 offsetof(PgLocalCacheWorkerStats, invalidations), 1);
	pglc_worker_stat_add(&pglc_shared->table_invalidations,
						 offsetof(PgLocalCacheWorkerStats, table_invalidations), 1);
	return count;
}

uint64
pglc_cache_invalidate_key(const PgLocalCacheMapping *mapping,
						  const char *canonical_key)
{
	PgLocalCacheCacheEntry *entry;
	uint64		count = 0;
	uint32		partition;

	pglc_require_preload();
	partition = cache_partition_for(MyDatabaseId, mapping->nspace,
									 canonical_key);
	pglc_partition_lock_acquire(partition, LW_EXCLUSIVE);
	entry = get_cache_entry(MyDatabaseId, mapping->relation_oid,
						mapping->nspace, canonical_key,
						mapping->relation_slot,
							mapping->relation_slot_generation, false);
	if (entry != NULL && cache_entry_is_current_slot_locked(entry))
		count = 1;
	if (entry != NULL)
	{
		entry->valid = false;
		entry->loading = false;
		entry->load_id++;
		entry->version = next_entry_generation(partition);
		entry->source_xmin = InvalidTransactionId;
		entry->source_observed_full_xid = 0;
	}
	pglc_partition_lock_release(partition);
	pglc_worker_stat_add(&pglc_shared->invalidations,
						 offsetof(PgLocalCacheWorkerStats, invalidations), count);
	pglc_worker_stat_add(&pglc_shared->key_invalidations,
						 offsetof(PgLocalCacheWorkerStats, key_invalidations), count);
	return count;
}

uint64
pglc_cache_invalidate_database(Oid database_oid)
{
	HASH_SEQ_STATUS relation_sequence;
	PgLocalCacheRelationState *relation_state;
	uint32		partition;
	uint64		count = 0;

	pglc_require_preload();
	for (partition = 0; partition < (uint32) pglc_cache_partition_count();
		 partition++)
	{
		PgLocalCachePartition *cache_partition =
			&pglc_shared->partitions[partition];
		uint32		entry_index;

		pglc_partition_lock_acquire(partition, LW_SHARED);
		for (entry_index = 0; entry_index < cache_partition->capacity;
			 entry_index++)
		{
			PgLocalCacheCacheEntry *entry =
				&cache_partition->entries[entry_index];

			if (entry->in_use && entry->database_oid == database_oid &&
				cache_entry_is_current_slot_locked(entry))
				count++;
		}
		pglc_partition_lock_release(partition);
	}
	LWLockAcquire(pglc_shared->registry_lock, LW_EXCLUSIVE);
	hash_seq_init(&relation_sequence, pglc_relation_hash);
	while ((relation_state = hash_seq_search(&relation_sequence)) != NULL)
	{
		if (relation_state->key.database_oid == database_oid)
		{
			PgLocalCacheRelationSlot *slot =
				&pglc_relation_slots[relation_state->slot];

			(void) pglc_atomic_fetch_add_checked(&slot->dirty_writers, 1);
			(void) pglc_atomic_fetch_add_checked(&slot->version, 1);
			(void) pglc_atomic_fetch_add_checked(&slot->version, 1);
			(void) pglc_atomic_fetch_sub_checked(&slot->dirty_writers, 1);
		}
	}
	LWLockRelease(pglc_shared->registry_lock);
	pglc_worker_stat_add(&pglc_shared->invalidations,
						 offsetof(PgLocalCacheWorkerStats, invalidations), count);
	pglc_worker_stat_add(&pglc_shared->table_invalidations,
						 offsetof(PgLocalCacheWorkerStats, table_invalidations), 1);
	return count;
}

uint64
pglc_cache_invalidate_all(void)
{
	uint32		partition;
	uint64		count = 0;

	pglc_require_preload();
	(void) pglc_atomic_fetch_add_checked(&pglc_shared->global_dirty_writers, 1);
	advance_global_version_locked();
	for (partition = 0; partition < (uint32) pglc_cache_partition_count();
		 partition++)
	{
		PgLocalCachePartition *cache_partition =
			&pglc_shared->partitions[partition];
		uint32		entry_index;

		pglc_partition_lock_acquire(partition, LW_SHARED);
		for (entry_index = 0; entry_index < cache_partition->capacity;
			 entry_index++)
		{
			PgLocalCacheCacheEntry *entry =
				&cache_partition->entries[entry_index];

			if (entry->in_use && cache_entry_is_current_slot_locked(entry))
				count++;
		}
		pglc_partition_lock_release(partition);
	}
	(void) invalidate_all_locked();
	advance_global_version_locked();
	(void) pglc_atomic_fetch_sub_checked(&pglc_shared->global_dirty_writers, 1);
	pglc_worker_stat_add(&pglc_shared->invalidations,
						 offsetof(PgLocalCacheWorkerStats, invalidations), count);
	pglc_worker_stat_add(&pglc_shared->table_invalidations,
						 offsetof(PgLocalCacheWorkerStats, table_invalidations), 1);
	return count;
}

bool
pglc_cache_is_enabled(void)
{
	return pglc_enabled;
}

/*
 * Called by each RESP worker after it reloads its configuration.  The switch is
 * process-local on purpose: every worker applies pg_local_cache.enabled when it
 * processes SIGHUP, and a worker that turns caching back on discards everything
 * cached before it serves cached reads again.  Several workers may each
 * invalidate once; that only costs refills.  Trigger invalidation keeps running
 * while the cache is off.
 */
void
pglc_sync_cache_enabled(void)
{
	static bool applied_enabled = true;

	if (pglc_enabled && !applied_enabled)
		(void) pglc_cache_invalidate_all();
	applied_enabled = pglc_enabled;
}

void
pglc_note_database_read(void)
{
	pglc_worker_stat_add(&pglc_shared->database_reads,
					 offsetof(PgLocalCacheWorkerStats, database_reads), 1);
}

void
pglc_set_worker_slot(int worker_slot)
{
	pglc_worker_slot =
		worker_slot >= 0 && worker_slot < PGLC_MAX_WORKERS ? worker_slot : -1;
}

void
pglc_note_database_write(void)
{
	pglc_worker_stat_add(&pglc_shared->database_writes,
						 offsetof(PgLocalCacheWorkerStats, database_writes), 1);
}

void
pglc_note_client_limit_rejection(void)
{
	pg_atomic_fetch_add_u64(&pglc_shared->client_limit_rejections, 1);
	pg_atomic_fetch_add_u64(&pglc_shared->rejected_connections, 1);
}

bool
pglc_try_reserve_client(void)
{
	uint64		active = pg_atomic_read_u64(&pglc_shared->active_clients);

	while (active < (uint64) pglc_max_clients)
	{
		uint64		desired = active + 1;

		if (pg_atomic_compare_exchange_u64(&pglc_shared->active_clients,
										   &active, desired))
		{
			uint64		peak =
				pg_atomic_read_u64(&pglc_shared->peak_active_clients);

			while (desired > peak &&
				   !pg_atomic_compare_exchange_u64(
					   &pglc_shared->peak_active_clients, &peak, desired))
				;
			return true;
		}
	}
	pglc_note_client_limit_rejection();
	return false;
}

void
pglc_release_clients(uint64 count)
{
	uint64		active;

	if (count == 0 || pglc_shared == NULL)
		return;
	active = pg_atomic_read_u64(&pglc_shared->active_clients);
	for (;;)
	{
		uint64		desired;

		Assert(active >= count);
		desired = active >= count ? active - count : 0;
		if (pg_atomic_compare_exchange_u64(&pglc_shared->active_clients,
										   &active, desired))
			return;
	}
}

void
pglc_note_worker_start(void)
{
	pg_atomic_fetch_add_u64(&pglc_shared->worker_starts, 1);
	pg_atomic_fetch_add_u64(&pglc_shared->active_workers, 1);
}

void
pglc_note_worker_stop(void)
{
	uint64		previous;

	if (pglc_shared == NULL)
		return;
	previous = pg_atomic_fetch_sub_u64(&pglc_shared->active_workers, 1);
	Assert(previous > 0);
	if (previous == 0)
		pg_atomic_write_u64(&pglc_shared->active_workers, 0);
}

uint64
pglc_workers_without_current_mappings(void)
{
	uint64		generation;
	uint64		observed_generation;
	uint64		workers = 0;
	int		worker_index;

	if (pglc_port == 0)
		return 0;
	generation = pglc_config_generation();
	for (worker_index = 0; worker_index < pglc_worker_count; worker_index++)
	{
		if (pg_atomic_read_u64(
				&pglc_shared->worker_mapping_generations[worker_index]) !=
			generation)
			workers++;
	}
	observed_generation = pglc_config_generation();
	if (observed_generation != generation)
		return (uint64) pglc_worker_count;
	return workers;
}
