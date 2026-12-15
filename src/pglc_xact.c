/* SPDX-License-Identifier: MIT */
#include "postgres.h"

#include <stdlib.h>

#include "access/htup_details.h"
#include "access/xact.h"
#include "catalog/pg_trigger.h"
#include "commands/trigger.h"
#include "common/hashfn.h"
#include "miscadmin.h"
#include "storage/lwlock.h"
#include "utils/builtins.h"
#include "utils/hsearch.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/rel.h"

#include "dirty_key_limit.h"
#include "key_codec.h"
#include "pglc_internal.h"

typedef struct PgLocalCacheTriggerKeyMetadata
{
	Oid			trigger_oid;
	Oid			relation_oid;
	TupleDesc	descriptor;
	Oid			descriptor_type;
	int32		descriptor_typmod;
	int16		descriptor_natts;
	int16		key_count;
	AttrNumber	attribute_numbers[PGLC_MAX_KEY_COLUMNS];
	Oid			key_types[PGLC_MAX_KEY_COLUMNS];
	FmgrInfo	output_functions[PGLC_MAX_KEY_COLUMNS];
} PgLocalCacheTriggerKeyMetadata;

static HTAB *local_dirty_hash = NULL;
static PgLocalCacheLocalDirtyEntry **local_dirty_ordered = NULL;
static Size local_dirty_ordered_count = 0;
static Size local_dirty_ordered_capacity = 0;
static bool local_dirty_ordered_sorted = true;
static Size local_dirty_count = 0;
static Size local_dirty_key_count = 0;
static bool local_dirty_published = false;
static bool local_global_fallback = false;
static bool local_bump_config = false;
static bool local_attached_table_touched = false;
static bool local_has_global_dirty_record = false;
static bool local_forget_database_relations = false;
static Oid	local_forget_database_oid = InvalidOid;
static SubTransactionId local_forget_database_subid = InvalidSubTransactionId;

#define PGLC_LOCAL_DIRTY_HASH_INITIAL_SIZE 64
#define PGLC_LOCAL_DIRTY_HASH_RECREATE_ENTRY_THRESHOLD \
	(4 * PGLC_LOCAL_DIRTY_HASH_INITIAL_SIZE)

PG_FUNCTION_INFO_V1(pg_local_cache_row_invalidate);
PG_FUNCTION_INFO_V1(pg_local_cache_truncate_invalidate);
PG_FUNCTION_INFO_V1(pg_local_cache_statement_guard);

static void pglc_publish_dirty(void);
static void pglc_finish_dirty(bool committed);

bool
pglc_current_transaction_is_dirty(void)
{
	return local_attached_table_touched || local_dirty_count > 0 ||
		local_global_fallback;
}

static uint32
pglc_local_dirty_hash_value(const void *key, Size keysize)
{
	const PgLocalCacheLocalDirtyKey *dirty_key = key;
	struct
	{
		Oid			database_oid;
		Oid			relation_oid;
		uint16		nspace_len;
		uint16		key_len;
		uint8		kind;
	} hash_header;
	uint64		hash;

	(void) keysize;
	MemSet(&hash_header, 0, sizeof(hash_header));
	hash_header.database_oid = dirty_key->database_oid;
	hash_header.relation_oid = dirty_key->relation_oid;
	hash_header.nspace_len = dirty_key->nspace_len;
	hash_header.key_len = dirty_key->key_len;
	hash_header.kind = dirty_key->kind;
	hash = hash_bytes_extended((const unsigned char *) &hash_header,
								 sizeof(hash_header), 0);
	if (dirty_key->nspace_len > 0)
		hash = hash_bytes_extended((const unsigned char *) dirty_key->nspace,
								dirty_key->nspace_len, hash);
	if (dirty_key->key_len > 0)
		hash = hash_bytes_extended((const unsigned char *) dirty_key->key,
								dirty_key->key_len, hash);
	return (uint32) (hash ^ (hash >> 32));
}

static int
pglc_local_dirty_key_matches(const void *left, const void *right,
							 Size keysize)
{
	const PgLocalCacheLocalDirtyKey *l = left;
	const PgLocalCacheLocalDirtyKey *r = right;

	(void) keysize;
	return l->kind != r->kind ||
		l->database_oid != r->database_oid ||
		l->relation_oid != r->relation_oid ||
		l->nspace_len != r->nspace_len ||
		l->key_len != r->key_len ||
		(l->nspace_len > 0 &&
		 memcmp(l->nspace, r->nspace, l->nspace_len) != 0) ||
		(l->key_len > 0 &&
		 memcmp(l->key, r->key, l->key_len) != 0);
}

static HTAB *
get_local_dirty_hash(void)
{
	HASHCTL		control;

	if (local_dirty_hash != NULL)
		return local_dirty_hash;

	memset(&control, 0, sizeof(control));
	control.keysize = sizeof(PgLocalCacheLocalDirtyKey);
	control.entrysize = sizeof(PgLocalCacheLocalDirtyEntry);
	control.hash = pglc_local_dirty_hash_value;
	control.match = pglc_local_dirty_key_matches;
	control.hcxt = TopMemoryContext;
	local_dirty_hash = hash_create("pg_local_cache transaction dirty keys",
								   PGLC_LOCAL_DIRTY_HASH_INITIAL_SIZE,
								   &control,
								   HASH_ELEM | HASH_FUNCTION | HASH_COMPARE |
								   HASH_CONTEXT);
	return local_dirty_hash;
}

static void
ensure_local_dirty_vector_capacity(Size required)
{
	MemoryContext old_context;
	Size		capacity;

	if (required <= local_dirty_ordered_capacity)
		return;
	capacity = Max(local_dirty_ordered_capacity, (Size) 64);
	while (capacity < required)
		capacity *= 2;
	old_context = MemoryContextSwitchTo(TopMemoryContext);
	if (local_dirty_ordered == NULL)
		local_dirty_ordered = palloc(capacity * sizeof(*local_dirty_ordered));
	else
		local_dirty_ordered = repalloc(local_dirty_ordered,
									   capacity * sizeof(*local_dirty_ordered));
	MemoryContextSwitchTo(old_context);
	local_dirty_ordered_capacity = capacity;
}

static void
make_local_dirty_key(PgLocalCacheLocalDirtyKey *dirty_key,
					 PgLocalCacheDirtyKind kind, Oid database_oid,
					 Oid relation_oid, const char *nspace, const char *key)
{
	memset(dirty_key, 0, sizeof(*dirty_key));
	dirty_key->kind = (uint8) kind;
	dirty_key->database_oid = database_oid;
	dirty_key->relation_oid = relation_oid;
	if (nspace)
	{
		strlcpy(dirty_key->nspace, nspace, sizeof(dirty_key->nspace));
		dirty_key->nspace_len = (uint16) strnlen(
			dirty_key->nspace, sizeof(dirty_key->nspace));
	}
	if (key)
	{
		strlcpy(dirty_key->key, key, sizeof(dirty_key->key));
		dirty_key->key_len = (uint16) strnlen(
			dirty_key->key, sizeof(dirty_key->key));
	}
}

static PgLocalCacheLocalDirtyEntry *
collect_dirty(PgLocalCacheDirtyKind kind, Oid database_oid, Oid relation_oid,
			  const char *nspace, const char *key)
{
	PgLocalCacheLocalDirtyKey dirty_key;
	PgLocalCacheLocalDirtyEntry *entry;
	uint32		dirty_hash;
	bool		found;

	pglc_require_preload();
	make_local_dirty_key(&dirty_key, kind, database_oid, relation_oid,
						 nspace, key);
	ensure_local_dirty_vector_capacity(local_dirty_count + 1);

	dirty_hash = pglc_local_dirty_hash_value(&dirty_key, sizeof(dirty_key));
	entry = hash_search_with_hash_value(get_local_dirty_hash(), &dirty_key,
										dirty_hash,
										HASH_ENTER, &found);
	if (!found)
	{
		entry->dirty_hash = dirty_hash;
		entry->cache_key_hash = 0;
		entry->partition = UINT32_MAX;
		if (kind == PGLC_DIRTY_KEY)
		{
			entry->cache_key_hash = cache_key_hash64(
				database_oid, entry->key.nspace, entry->key.key,
				entry->key.key_len);
			entry->partition = pglc_cache_partition_for_hash(
				entry->cache_key_hash);
		}
		entry->relation_oid = relation_oid;
		entry->shared_marker_reserved = false;
		entry->shared_entry_reserved = false;
		entry->shared_relation_reserved = false;
		entry->shared_relation_fence_published = false;
		entry->shared_identity_pin = false;
		entry->shared_slot = UINT32_MAX;
		entry->shared_slot_generation = 0;
		entry->shared_relation_incarnation = 0;
		entry->target_relation_incarnation = 0;
		entry->shared_marker_id = 0;
		entry->shared_marker_generation = 0;
		local_dirty_count++;
		local_dirty_ordered[local_dirty_ordered_count++] = entry;
		local_dirty_ordered_sorted = false;
		local_dirty_key_count = pglc_dirty_key_count_after_entry(
			local_dirty_key_count, kind == PGLC_DIRTY_KEY);
		if (kind == PGLC_DIRTY_GLOBAL)
			local_has_global_dirty_record = true;
	}
	return entry;
}

static int
pglc_effective_max_dirty_keys(void)
{
#ifdef PGLC_TEST_HOOKS
	if (pglc_test_max_dirty_keys > 0)
		return pglc_test_max_dirty_keys;
#endif
	return pglc_max_dirty_keys;
}

void
pglc_collect_key(Oid database_oid, Oid relation_oid,
				const char *nspace, const char *key)
{
	PgLocalCacheLocalDirtyKey relation_key;
	PgLocalCacheLocalDirtyKey dirty_key;
	bool		key_already_collected;
	HTAB	   *dirty = get_local_dirty_hash();

	memset(&relation_key, 0, sizeof(relation_key));
	relation_key.kind = (uint8) PGLC_DIRTY_RELATION;
	relation_key.database_oid = database_oid;
	relation_key.relation_oid = relation_oid;
	strlcpy(relation_key.nspace, nspace, sizeof(relation_key.nspace));
	relation_key.nspace_len = (uint16) strnlen(
		relation_key.nspace, sizeof(relation_key.nspace));
	if (hash_search_with_hash_value(
			dirty, &relation_key,
			pglc_local_dirty_hash_value(&relation_key, sizeof(relation_key)),
			HASH_FIND, NULL) != NULL)
		return;

	relation_key.kind = (uint8) PGLC_DIRTY_FORGET_RELATION;
	if (hash_search_with_hash_value(
			dirty, &relation_key,
			pglc_local_dirty_hash_value(&relation_key, sizeof(relation_key)),
			HASH_FIND, NULL) != NULL)
		return;

	make_local_dirty_key(&dirty_key, PGLC_DIRTY_KEY, database_oid,
						 relation_oid, nspace, key);
	key_already_collected = hash_search_with_hash_value(
		dirty, &dirty_key,
		pglc_local_dirty_hash_value(&dirty_key, sizeof(dirty_key)),
		HASH_FIND, NULL) != NULL;
	if (pglc_dirty_key_limit_requires_fallback(
			key_already_collected, local_dirty_key_count,
			(Size) pglc_effective_max_dirty_keys()))
	{
		pg_atomic_fetch_add_u64(&pglc_shared->dirty_key_limit_fallbacks, 1);
		pglc_collect_relation(database_oid, relation_oid, nspace);
		return;
	}
	if (!key_already_collected)
		(void) collect_dirty(PGLC_DIRTY_KEY, database_oid, relation_oid,
							 nspace, key);
}

void
pglc_collect_relation(Oid database_oid, Oid relation_oid,
					 const char *nspace)
{
	(void) collect_dirty(PGLC_DIRTY_RELATION, database_oid, relation_oid,
						 nspace, NULL);
}

void
pglc_collect_forget_relation(Oid database_oid, Oid relation_oid,
							 const char *nspace)
{
	(void) collect_dirty(PGLC_DIRTY_FORGET_RELATION,
						 database_oid, relation_oid, nspace, NULL);
}

void
pglc_collect_global(bool bump_config)
{
	(void) collect_dirty(PGLC_DIRTY_GLOBAL, MyDatabaseId, InvalidOid,
						 NULL, NULL);
	if (bump_config)
		local_bump_config = true;
}

void
pglc_collect_database_drop(Oid database_oid)
{
	pglc_collect_global(true);
	if (!local_forget_database_relations)
	{
		local_forget_database_relations = true;
		local_forget_database_oid = database_oid;
		local_forget_database_subid = GetCurrentSubTransactionId();
	}
}

static bool
local_has_global_dirty(void)
{
	return local_has_global_dirty_record;
}

static uint32
local_dirty_partition(const PgLocalCacheLocalDirtyEntry *local)
{
	return local->partition;
}

static int
compare_local_dirty_partitions(const void *left, const void *right)
{
	const PgLocalCacheLocalDirtyEntry *l =
		*(PgLocalCacheLocalDirtyEntry *const *) left;
	const PgLocalCacheLocalDirtyEntry *r =
		*(PgLocalCacheLocalDirtyEntry *const *) right;
	uint32		lp = l->partition;
	uint32		rp = r->partition;

	return lp < rp ? -1 : lp > rp ? 1 : 0;
}

static PgLocalCacheLocalDirtyEntry **
ordered_local_dirty_entries(Size *count)
{
	Assert(local_dirty_ordered_count == local_dirty_count);
	if (!local_dirty_ordered_sorted)
	{
		qsort(local_dirty_ordered, local_dirty_ordered_count,
			  sizeof(*local_dirty_ordered),
			  compare_local_dirty_partitions);
		local_dirty_ordered_sorted = true;
	}
	*count = local_dirty_ordered_count;
	return local_dirty_ordered;
}

static void
reset_local_dirty(void)
{
	Size		count = local_dirty_ordered_count;
	Size		index;

	if (local_dirty_count > 0)
	{
		Assert(count == local_dirty_count);
		for (index = 0; index < count; index++)
		{
			PgLocalCacheLocalDirtyEntry *local = local_dirty_ordered[index];
			void	   *removed;

			removed = hash_search_with_hash_value(local_dirty_hash, &local->key,
												 local->dirty_hash,
												 HASH_REMOVE, NULL);
			Assert(removed != NULL);
			if (removed == NULL)
				elog(ERROR, "pg_local_cache dirty-key reset lost an entry");
		}
		/* HTAB hides bucket count; entry count detects large-table growth. */
		if (count > PGLC_LOCAL_DIRTY_HASH_RECREATE_ENTRY_THRESHOLD)
		{
			hash_destroy(local_dirty_hash);
			local_dirty_hash = NULL;
		}
	}
	local_dirty_count = 0;
	local_dirty_key_count = 0;
	local_dirty_ordered_count = 0;
	local_dirty_ordered_sorted = true;
	local_dirty_published = false;
	local_global_fallback = false;
	local_bump_config = false;
	local_attached_table_touched = false;
	local_has_global_dirty_record = false;
	local_forget_database_relations = false;
	local_forget_database_oid = InvalidOid;
	local_forget_database_subid = InvalidSubTransactionId;
}

static PgLocalCacheRelationState *
local_relation_state_locked(PgLocalCacheLocalDirtyEntry *local)
{
	PgLocalCacheRelationKey key;

	make_relation_key(&key, local->key.database_oid, local->key.nspace);
	return hash_search(pglc_relation_hash, &key, HASH_FIND, NULL);
}

static bool
reserve_relation_handle_locked(PgLocalCacheLocalDirtyEntry *local)
{
	PgLocalCacheRelationState *state = local_relation_state_locked(local);
	PgLocalCacheRelationSlot *slot;

	if (state == NULL || local->shared_slot >= (uint32) pglc_relation_states ||
		state->slot != local->shared_slot ||
		state->slot_generation != local->shared_slot_generation ||
		state->pending_forget || state->identity_pins == 0)
		return false;
	slot = &pglc_relation_slots[state->slot];
	if (pg_atomic_read_u64(&slot->generation) !=
		local->shared_slot_generation ||
		pg_atomic_read_u64(&slot->incarnation) !=
		local->shared_relation_incarnation)
		return false;
	local->shared_relation_reserved = true;
	return true;
}

static void
release_relation_handles_locked(bool committed)
{
	PgLocalCacheLocalDirtyEntry **ordered;
	Size		count;
	Size		index;

	ordered = ordered_local_dirty_entries(&count);

	if (committed)
	{
		for (index = 0; index < count; index++)
		{
			PgLocalCacheLocalDirtyEntry *local = ordered[index];

			if (local->key.kind == PGLC_DIRTY_FORGET_RELATION)
			{
				PgLocalCacheRelationState *state =
					local_relation_state_locked(local);

				if (state != NULL && state->slot == local->shared_slot &&
					state->slot_generation == local->shared_slot_generation &&
					pg_atomic_read_u64(
						&pglc_relation_slots[state->slot].incarnation) ==
					local->target_relation_incarnation)
					state->pending_forget = true;
			}
		}
	}

	for (index = 0; index < count; index++)
	{
		PgLocalCacheLocalDirtyEntry *local = ordered[index];
		PgLocalCacheRelationState *state;
		bool		identity_matches;

		if (!local->shared_identity_pin && !local->shared_relation_reserved)
			continue;
		state = local_relation_state_locked(local);
		identity_matches = state != NULL && local->shared_slot <
			(uint32) pglc_relation_states &&
			state->slot == local->shared_slot &&
			state->slot_generation == local->shared_slot_generation &&
			pg_atomic_read_u64(
				&pglc_relation_slots[state->slot].incarnation) ==
			local->shared_relation_incarnation;
		Assert(!local->shared_identity_pin || identity_matches);
		if (identity_matches)
		{
			if (local->shared_identity_pin)
				release_relation_identity_pin(state);
			if (state->identity_pins == 0 &&
				pg_atomic_read_u64(
					&pglc_relation_slots[state->slot].dirty_writers) == 0 &&
				state->pending_forget)
			{
				release_relation_slot(state);
				(void) hash_search(pglc_relation_hash, &state->key,
								   HASH_REMOVE, NULL);
			}
		}
		local->shared_identity_pin = false;
		local->shared_relation_reserved = false;
		local->shared_relation_fence_published = false;
	}
}

static bool
resolve_and_pin_relations(void)
{
	PgLocalCacheLocalDirtyEntry **ordered;
	Size		count;
	Size		index;
	bool		ok = true;

	ordered = ordered_local_dirty_entries(&count);
	LWLockAcquire(pglc_shared->registry_lock, LW_EXCLUSIVE);
	for (index = 0; index < count; index++)
	{
		PgLocalCacheLocalDirtyEntry *local = ordered[index];
		PgLocalCacheRelationState *state;

		if (local->key.kind == PGLC_DIRTY_GLOBAL ||
			local->key.kind == PGLC_DIRTY_FORGET_RELATION)
			continue;
		state = get_relation_state(local->key.database_oid,
								   local->relation_oid,
								   local->key.nspace, true);
		/* Namespace INVALIDATE uses InvalidOid; its namespace slot is exact. */
		if (state == NULL ||
			(OidIsValid(local->relation_oid) &&
			 state->relation_oid != local->relation_oid) ||
			state->pending_forget || state->identity_pins == (uint64) -1)
		{
			ok = false;
			break;
		}
		state->identity_pins++;
		local->shared_identity_pin = true;
		local->shared_slot = state->slot;
		local->shared_slot_generation = state->slot_generation;
		local->shared_relation_incarnation = pg_atomic_read_u64(
			&pglc_relation_slots[state->slot].incarnation);
		if (local->key.kind == PGLC_DIRTY_RELATION)
			if (!reserve_relation_handle_locked(local))
			{
				ok = false;
				break;
			}
	}
	if (!ok)
		release_relation_handles_locked(false);
	LWLockRelease(pglc_shared->registry_lock);
	return ok;
}

/*
 * Forget records carry an identity to retire at commit.  Capture them in a
 * separate pass so global publication fallback cannot skip them and a failed
 * reservation for another dirty record cannot discard their identity.
 */
static void
resolve_and_pin_forget_relations(void)
{
	PgLocalCacheLocalDirtyEntry **ordered;
	Size		count;
	Size		index;

	ordered = ordered_local_dirty_entries(&count);
	LWLockAcquire(pglc_shared->registry_lock, LW_EXCLUSIVE);
	for (index = 0; index < count; index++)
	{
		PgLocalCacheLocalDirtyEntry *local = ordered[index];
		PgLocalCacheRelationState *state;

		if (local->key.kind != PGLC_DIRTY_FORGET_RELATION)
			continue;
		state = local_relation_state_locked(local);
		if (state == NULL || state->relation_oid != local->relation_oid ||
			state->pending_forget)
			continue;
		if (state->slot >= (uint32) pglc_relation_states)
			ereport(ERROR,
					(errcode(ERRCODE_INTERNAL_ERROR),
					 errmsg("invalid pg_local_cache forget identity slot")));
		if (state->identity_pins == (uint64) -1)
			ereport(ERROR,
					(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
					 errmsg("pg_local_cache relation identity pin overflow")));

		state->identity_pins++;
		local->shared_identity_pin = true;
		local->shared_slot = state->slot;
		local->shared_slot_generation = state->slot_generation;
		local->shared_relation_incarnation = pg_atomic_read_u64(
			&pglc_relation_slots[state->slot].incarnation);
		local->target_relation_incarnation =
			local->shared_relation_incarnation;
		if (!reserve_relation_handle_locked(local))
			ereport(ERROR,
					(errcode(ERRCODE_INTERNAL_ERROR),
					 errmsg("could not preserve pg_local_cache forget identity")));
	}
	LWLockRelease(pglc_shared->registry_lock);
}

static bool
reserve_key_entries(PgLocalCacheLocalDirtyEntry **ordered, Size count)
{
	Size		index = 0;
	bool		ok = true;

	while (index < count)
	{
		uint32		partition = local_dirty_partition(ordered[index]);
		Size		end = index;

		if (partition == UINT32_MAX)
			break;
		while (end < count && local_dirty_partition(ordered[end]) == partition)
			end++;
		pglc_partition_lock_acquire(partition, LW_EXCLUSIVE);
		for (; index < end; index++)
		{
			PgLocalCacheLocalDirtyEntry *local = ordered[index];
			PgLocalCacheCacheEntry *entry = get_cache_entry_with_cached_hash(
				local->key.database_oid, local->relation_oid,
				local->key.nspace, local->key.key,
				local->shared_slot, local->shared_slot_generation, false,
				local->key.key_len, local->cache_key_hash,
				local->partition);

			if (entry == NULL)
			{
				if (!reserve_cache_marker(partition, local,
									 &local->shared_marker_id,
									 &local->shared_marker_generation))
				{
					(void) pg_atomic_fetch_add_u64(
						&pglc_shared->dirty_marker_fallbacks_total, 1);
					ok = false;
					break;
				}
				local->shared_marker_reserved = true;
			}
			else
			{
				if (entry->dirty_writers == (uint32) -1)
				{
					ok = false;
					break;
				}
				if (entry->valid)
				{
					pglc_worker_stat_add(&pglc_shared->invalidations,
										 offsetof(PgLocalCacheWorkerStats,
										  invalidations), 1);
					pglc_worker_stat_add(&pglc_shared->key_invalidations,
										 offsetof(PgLocalCacheWorkerStats,
										  key_invalidations), 1);
				}
				entry->valid = false;
				entry->loading = false;
				entry->load_id++;
				entry->version = next_entry_generation(partition);
				entry->source_xmin = InvalidTransactionId;
				entry->source_observed_full_xid = 0;
				entry->dirty_writers++;
				local->shared_entry_reserved = true;
				local->shared_marker_reserved = true;
			}
#ifdef PGLC_TEST_HOOKS
			if (pglc_test_abort_after_reservation)
			{
				pglc_test_abort_after_reservation = false;
				pglc_partition_lock_release(partition);
				ereport(ERROR,
						(errcode(ERRCODE_INTERNAL_ERROR),
						 errmsg("test abort after dirty reservation")));
			}
#endif
		}
		pglc_partition_lock_release(partition);
		if (!ok)
			break;
	}
	return ok;
}

static void
begin_relation_fence(PgLocalCacheLocalDirtyEntry *local)
{
	PgLocalCacheRelationSlot *slot =
		&pglc_relation_slots[local->shared_slot];

	(void) pglc_atomic_fetch_add_checked(&slot->dirty_writers, 1);
	(void) pglc_atomic_fetch_add_checked(&slot->version, 1);
	local->shared_relation_fence_published = true;
#ifdef PGLC_TEST_HOOKS
	pglc_test_pause_at("after_relation_begin");
#endif
}

static void
begin_global_fence(void)
{
	(void) pglc_atomic_fetch_add_checked(&pglc_shared->global_dirty_writers, 1);
	advance_global_version_locked();
	(void) pglc_atomic_fetch_add_checked(&pglc_shared->global_epoch, 1);
#ifdef PGLC_TEST_HOOKS
	pglc_test_pause_at("after_global_begin");
#endif
}

static bool
fallback_unreserved_keys_to_relations(
	PgLocalCacheLocalDirtyEntry **ordered, Size count)
{
	Size		index;
	bool		fallback_ok = true;

	LWLockAcquire(pglc_shared->registry_lock, LW_EXCLUSIVE);
	for (index = 0; index < count; index++)
	{
		PgLocalCacheLocalDirtyEntry *local = ordered[index];

		if (local->key.kind == PGLC_DIRTY_KEY &&
			!local->shared_marker_reserved &&
			!reserve_relation_handle_locked(local))
		{
			fallback_ok = false;
			break;
		}
	}
	LWLockRelease(pglc_shared->registry_lock);
	return fallback_ok;
}

static uint64
publish_dirty_partition_entries(PgLocalCacheLocalDirtyEntry **ordered,
								Size count)
{
	Size		index;
	uint64		invalidated = 0;

	for (index = 0; index < count; index++)
		if (ordered[index]->shared_relation_reserved)
			begin_relation_fence(ordered[index]);

	index = 0;
	while (index < count)
	{
		uint32		partition = local_dirty_partition(ordered[index]);
		Size		end = index;

		if (partition == UINT32_MAX)
			break;
		while (end < count &&
			   local_dirty_partition(ordered[end]) == partition)
			end++;
		pglc_partition_lock_acquire(partition, LW_EXCLUSIVE);
		for (; index < end; index++)
		{
			PgLocalCacheLocalDirtyEntry *local = ordered[index];
			PgLocalCacheCacheEntry *entry;

			if (!local->shared_entry_reserved)
				continue;
			entry = get_cache_entry_with_cached_hash(local->key.database_oid,
											local->relation_oid,
											local->key.nspace,
											local->key.key,
											local->shared_slot,
											local->shared_slot_generation,
											false,
											local->key.key_len,
											local->cache_key_hash,
											local->partition);
			Assert(entry != NULL && entry->dirty_writers > 0);
			if (entry != NULL)
			{
				entry->valid = false;
				entry->loading = false;
				entry->load_id++;
				entry->version = next_entry_generation(partition);
			}
		}
		pglc_partition_lock_release(partition);
	}
	for (index = 0; index < count; index++)
		if (ordered[index]->shared_relation_fence_published)
			invalidated++;

	return invalidated;
}

static void
pglc_publish_dirty(void)
{
	PgLocalCacheLocalDirtyEntry **ordered;
	Size		count;
	uint64		invalidated = 0;
	uint64		table_invalidated = 0;
	bool		global_fallback;

	if (local_dirty_count == 0 || local_dirty_published)
		return;
	ordered = ordered_local_dirty_entries(&count);
	global_fallback = local_has_global_dirty();
	if (!global_fallback && !resolve_and_pin_relations())
		global_fallback = true;
	if (!global_fallback && !reserve_key_entries(ordered, count) &&
		!fallback_unreserved_keys_to_relations(ordered, count))
		global_fallback = true;
	resolve_and_pin_forget_relations();

	if (global_fallback)
	{
		begin_global_fence();
		local_global_fallback = true;
	}
	else
	{
		invalidated = publish_dirty_partition_entries(ordered, count);
		table_invalidated = invalidated;
	}

	local_dirty_published = true;
	pglc_worker_stat_add(&pglc_shared->invalidations,
						 offsetof(PgLocalCacheWorkerStats, invalidations),
						 invalidated);
	pglc_worker_stat_add(&pglc_shared->table_invalidations,
						 offsetof(PgLocalCacheWorkerStats, table_invalidations),
						 table_invalidated);
#ifdef PGLC_TEST_HOOKS
	pglc_test_pause_at("after_publish");
	if (pglc_test_pause_is_point(PGLC_TEST_PAUSE_AFTER_PUBLISH_ABORT))
		ereport(ERROR,
				(errcode(ERRCODE_INTERNAL_ERROR),
				 errmsg("test abort after dirty publication")));
#endif
}

static void
finish_dirty_fences(PgLocalCacheLocalDirtyEntry **ordered, Size count)
{
	Size		index;

	if (local_global_fallback)
	{
		advance_global_version_locked();
		(void) pg_atomic_fetch_sub_u64(
			&pglc_shared->global_dirty_writers, 1);
#ifdef PGLC_TEST_HOOKS
		pglc_test_pause_at("after_global_finish");
#endif
	}
	for (index = 0; index < count; index++)
		if (ordered[index]->shared_relation_fence_published)
		{
			PgLocalCacheRelationSlot *slot =
				&pglc_relation_slots[ordered[index]->shared_slot];

			(void) pglc_atomic_fetch_add_checked(&slot->version, 1);
			(void) pglc_atomic_fetch_sub_checked(&slot->dirty_writers, 1);
#ifdef PGLC_TEST_HOOKS
			pglc_test_pause_at("after_relation_finish");
#endif
		}
}

static void
release_dirty_key_reservations(PgLocalCacheLocalDirtyEntry **ordered,
							   Size count, bool committed)
{
	Size		index = 0;

	while (index < count)
	{
		uint32		partition = local_dirty_partition(ordered[index]);
		Size		end = index;

		if (partition == UINT32_MAX)
			break;
		while (end < count &&
			   local_dirty_partition(ordered[end]) == partition)
			end++;
		pglc_partition_lock_acquire(partition, LW_EXCLUSIVE);
		for (; index < end; index++)
		{
			PgLocalCacheLocalDirtyEntry *local = ordered[index];
			PgLocalCacheCacheEntry *entry;

			if (!local->shared_marker_reserved)
				continue;
			if (local->shared_entry_reserved)
			{
				entry = get_cache_entry_with_cached_hash(
										local->key.database_oid,
										local->relation_oid,
										local->key.nspace,
										local->key.key,
										local->shared_slot,
										local->shared_slot_generation,
										false,
										local->key.key_len,
										local->cache_key_hash,
										local->partition);
				if (entry != NULL && entry->dirty_writers > 0)
				{
					entry->valid = false;
					entry->dirty_writers--;
				}
			}
			else if (local->shared_marker_id != 0)
				release_cache_marker(partition,
									 local->shared_marker_id,
									 local->shared_marker_generation);
			local->shared_marker_reserved = false;
			local->shared_entry_reserved = false;
			local->shared_marker_id = 0;
			local->shared_marker_generation = 0;
		}
		pglc_partition_lock_release(partition);
	}
	LWLockAcquire(pglc_shared->registry_lock, LW_EXCLUSIVE);
	release_relation_handles_locked(local_dirty_published &&
									committed);
	LWLockRelease(pglc_shared->registry_lock);
}

static void
pglc_finish_dirty(bool committed)
{
	PgLocalCacheLocalDirtyEntry **ordered = NULL;
	Size		count = 0;
	bool		bump_config = committed && local_bump_config;

	if (local_dirty_count == 0 && !local_global_fallback && !local_bump_config)
	{
		reset_local_dirty();
		return;
	}
	if (local_dirty_published || !committed)
	{
		ordered = ordered_local_dirty_entries(&count);
		if (local_dirty_published && committed &&
			local_forget_database_relations &&
			OidIsValid(local_forget_database_oid))
		{
			LWLockAcquire(pglc_shared->registry_lock, LW_EXCLUSIVE);
			pglc_cache_forget_database_relations_locked(
				local_forget_database_oid);
			LWLockRelease(pglc_shared->registry_lock);
		}
		if (local_dirty_published && bump_config)
		{
			(void) pglc_atomic_fetch_add_checked(
				&pglc_shared->config_generation, 1);
			bump_config = false;
		}
		finish_dirty_fences(ordered, count);
		release_dirty_key_reservations(ordered, count, committed);
	}
	if (bump_config)
		(void) pglc_atomic_fetch_add_checked(
			&pglc_shared->config_generation, 1);

	reset_local_dirty();
}

void
pglc_xact_callback(XactEvent event, void *arg)
{
#ifdef PGLC_TEST_HOOKS
	if (event == XACT_EVENT_ABORT || event == XACT_EVENT_PARALLEL_ABORT)
	{
		if (pglc_test_partition_lock_depth != 0)
			(void) pg_atomic_fetch_add_u64(
				&pglc_shared->test_partition_lock_violations, 1);
		pglc_test_partition_lock_depth = 0;
	}
#endif
	if (!local_attached_table_touched && local_dirty_count == 0 &&
		!local_global_fallback && !local_bump_config)
		return;
	switch (event)
	{
		case XACT_EVENT_PRE_COMMIT:
		case XACT_EVENT_PARALLEL_PRE_COMMIT:
			pglc_publish_dirty();
			break;
		case XACT_EVENT_COMMIT:
		case XACT_EVENT_PARALLEL_COMMIT:
			pglc_finish_dirty(true);
			break;
		case XACT_EVENT_ABORT:
		case XACT_EVENT_PARALLEL_ABORT:
			pglc_finish_dirty(false);
			break;
		case XACT_EVENT_PRE_PREPARE:
			if (local_attached_table_touched || local_dirty_count > 0)
				ereport(ERROR,
						(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						 errmsg("PREPARE TRANSACTION is not supported after modifying a pg_local_cache mapping")));
			break;
		default:
			break;
	}
}

void
pglc_subxact_callback(SubXactEvent event, SubTransactionId mySubid,
					  SubTransactionId parentSubid, void *arg)
{
	if (!local_forget_database_relations)
		return;
	if (event == SUBXACT_EVENT_COMMIT_SUB &&
		local_forget_database_subid == mySubid)
		local_forget_database_subid = parentSubid;
	else if (event == SUBXACT_EVENT_ABORT_SUB &&
			 local_forget_database_subid == mySubid)
	{
		local_forget_database_relations = false;
		local_forget_database_oid = InvalidOid;
		local_forget_database_subid = InvalidSubTransactionId;
	}
}

void
pglc_backend_exit(int code, Datum arg)
{
	if ((local_dirty_count > 0 || local_global_fallback) &&
		pglc_shared != NULL)
		pglc_finish_dirty(false);
}

static PgLocalCacheTriggerKeyMetadata *
trigger_key_metadata(FunctionCallInfo fcinfo, TriggerData *trigger_data,
					 int key_count, char **column_names)
{
	TupleDesc	descriptor = RelationGetDescr(trigger_data->tg_relation);
	Oid			relation_oid = RelationGetRelid(trigger_data->tg_relation);
	PgLocalCacheTriggerKeyMetadata *metadata = fcinfo->flinfo->fn_extra;
	MemoryContext old_context;
	bool		rebuild;
	int			key_index;

	rebuild = metadata == NULL ||
		metadata->trigger_oid != trigger_data->tg_trigger->tgoid ||
		metadata->relation_oid != relation_oid ||
		metadata->descriptor != descriptor ||
		metadata->descriptor_type != descriptor->tdtypeid ||
		metadata->descriptor_typmod != descriptor->tdtypmod ||
		metadata->descriptor_natts != descriptor->natts ||
		metadata->key_count != key_count;
	if (!rebuild)
		return metadata;

	old_context = MemoryContextSwitchTo(fcinfo->flinfo->fn_mcxt);
	if (metadata == NULL)
	{
		metadata = palloc0(sizeof(*metadata));
		fcinfo->flinfo->fn_extra = metadata;
	}
	else
		MemSet(metadata, 0, sizeof(*metadata));
	metadata->trigger_oid = trigger_data->tg_trigger->tgoid;
	metadata->relation_oid = relation_oid;
	metadata->descriptor = descriptor;
	metadata->descriptor_type = descriptor->tdtypeid;
	metadata->descriptor_typmod = descriptor->tdtypmod;
	metadata->descriptor_natts = descriptor->natts;
	metadata->key_count = (int16) key_count;
	for (key_index = 0; key_index < key_count; key_index++)
	{
		AttrNumber	attribute_number;
		Form_pg_attribute attribute;
		Oid			output_function;
		bool		type_is_varlena;

		attribute_number = get_attnum(
			relation_oid, column_names[key_index]);
		if (attribute_number == InvalidAttrNumber)
			ereport(ERROR,
					(errcode(ERRCODE_UNDEFINED_COLUMN),
						 errmsg("pg_local_cache key column \"%s\" no longer exists",
							column_names[key_index])));

		attribute = TupleDescAttr(descriptor, attribute_number - 1);
		metadata->attribute_numbers[key_index] = attribute_number;
		metadata->key_types[key_index] = attribute->atttypid;
		if (attribute->atttypid == INT2OID ||
			attribute->atttypid == INT4OID ||
			attribute->atttypid == INT8OID)
			continue;
		getTypeOutputInfo(attribute->atttypid, &output_function,
						  &type_is_varlena);
		fmgr_info(output_function, &metadata->output_functions[key_index]);
	}
	MemoryContextSwitchTo(old_context);
	return metadata;
}

static void
collect_tuple_key(FunctionCallInfo fcinfo, TriggerData *trigger_data,
				  HeapTuple tuple, const char *nspace, int key_count,
				  char **column_names)
{
	TupleDesc	descriptor = RelationGetDescr(trigger_data->tg_relation);
	PgLocalCacheTriggerKeyMetadata *metadata = trigger_key_metadata(
		fcinfo, trigger_data, key_count, column_names);
	char		canonical[PGLC_KEY_MAX];
	Datum		key_values[PGLC_MAX_KEY_COLUMNS];
	bool		key_nulls[PGLC_MAX_KEY_COLUMNS];
	Size		canonical_len;
	int			key_index;
	Oid			relation_oid = RelationGetRelid(trigger_data->tg_relation);

	MemSet(key_values, 0, sizeof(key_values));
	MemSet(key_nulls, 0, sizeof(key_nulls));
	for (key_index = 0; key_index < key_count; key_index++)
	{
		AttrNumber attribute_number = metadata->attribute_numbers[key_index];

		key_values[key_index] = heap_getattr(
			tuple, attribute_number, descriptor, &key_nulls[key_index]);
	}
	if (!pglc_canonical_key_typed(key_values, key_nulls, key_count,
								  metadata->key_types,
								  metadata->output_functions,
								  canonical, sizeof(canonical), &canonical_len))
	{
		pglc_collect_relation(MyDatabaseId, relation_oid, nspace);
		return;
	}

	pglc_collect_key(MyDatabaseId,
					relation_oid, nspace, canonical);
}

Datum
pg_local_cache_statement_guard(PG_FUNCTION_ARGS)
{
	TriggerData *trigger_data;
	int16		expected_type;

	if (!CALLED_AS_TRIGGER(fcinfo))
		ereport(ERROR,
				(errcode(ERRCODE_E_R_I_E_TRIGGER_PROTOCOL_VIOLATED),
				 errmsg("pg_local_cache statement guard must be called as a trigger")));

	trigger_data = (TriggerData *) fcinfo->context;
	expected_type = TRIGGER_TYPE_BEFORE | TRIGGER_TYPE_INSERT |
		TRIGGER_TYPE_UPDATE | TRIGGER_TYPE_DELETE | TRIGGER_TYPE_TRUNCATE;
	if (!TRIGGER_FIRED_BEFORE(trigger_data->tg_event) ||
		!TRIGGER_FIRED_FOR_STATEMENT(trigger_data->tg_event) ||
		trigger_data->tg_trigger->tgtype != expected_type ||
		trigger_data->tg_trigger->tgnargs != 0)
		ereport(ERROR,
				(errcode(ERRCODE_E_R_I_E_TRIGGER_PROTOCOL_VIOLATED),
				 errmsg("invalid pg_local_cache statement guard definition")));

	/* Track attached-table statements without allocating transaction state. */
	local_attached_table_touched = true;
	PG_RETURN_POINTER(NULL);
}

Datum
pg_local_cache_row_invalidate(PG_FUNCTION_ARGS)
{
	TriggerData *trigger_data;
	const char *nspace;
	int			key_count;
	char	  **column_names;

	if (!CALLED_AS_TRIGGER(fcinfo))
		ereport(ERROR,
				(errcode(ERRCODE_E_R_I_E_TRIGGER_PROTOCOL_VIOLATED),
				 errmsg("pg_local_cache row invalidator must be called as a trigger")));

	trigger_data = (TriggerData *) fcinfo->context;
	if (!TRIGGER_FIRED_AFTER(trigger_data->tg_event) ||
		!TRIGGER_FIRED_FOR_ROW(trigger_data->tg_event) ||
		trigger_data->tg_trigger->tgnargs < 2 ||
		trigger_data->tg_trigger->tgnargs > PGLC_MAX_KEY_COLUMNS + 1)
		ereport(ERROR,
				(errcode(ERRCODE_E_R_I_E_TRIGGER_PROTOCOL_VIOLATED),
				 errmsg("invalid pg_local_cache row trigger definition")));

	nspace = trigger_data->tg_trigger->tgargs[0];
	key_count = trigger_data->tg_trigger->tgnargs - 1;
	column_names = &trigger_data->tg_trigger->tgargs[1];

	if (TRIGGER_FIRED_BY_INSERT(trigger_data->tg_event))
		collect_tuple_key(fcinfo, trigger_data, trigger_data->tg_trigtuple,
						  nspace, key_count, column_names);
	else if (TRIGGER_FIRED_BY_DELETE(trigger_data->tg_event))
		collect_tuple_key(fcinfo, trigger_data, trigger_data->tg_trigtuple,
						  nspace, key_count, column_names);
	else if (TRIGGER_FIRED_BY_UPDATE(trigger_data->tg_event))
	{
		collect_tuple_key(fcinfo, trigger_data, trigger_data->tg_trigtuple,
						  nspace, key_count, column_names);
		collect_tuple_key(fcinfo, trigger_data, trigger_data->tg_newtuple,
						  nspace, key_count, column_names);
	}

	if (TRIGGER_FIRED_BY_INSERT(trigger_data->tg_event) ||
		TRIGGER_FIRED_BY_DELETE(trigger_data->tg_event))
		PG_RETURN_POINTER(trigger_data->tg_trigtuple);
	PG_RETURN_POINTER(trigger_data->tg_newtuple);
}

Datum
pg_local_cache_truncate_invalidate(PG_FUNCTION_ARGS)
{
	TriggerData *trigger_data;
	const char *nspace;

	if (!CALLED_AS_TRIGGER(fcinfo))
		ereport(ERROR,
				(errcode(ERRCODE_E_R_I_E_TRIGGER_PROTOCOL_VIOLATED),
				 errmsg("pg_local_cache truncate invalidator must be called as a trigger")));

	trigger_data = (TriggerData *) fcinfo->context;
	if (!TRIGGER_FIRED_AFTER(trigger_data->tg_event) ||
		!TRIGGER_FIRED_FOR_STATEMENT(trigger_data->tg_event) ||
		!TRIGGER_FIRED_BY_TRUNCATE(trigger_data->tg_event) ||
		trigger_data->tg_trigger->tgnargs != 1)
		ereport(ERROR,
				(errcode(ERRCODE_E_R_I_E_TRIGGER_PROTOCOL_VIOLATED),
				 errmsg("invalid pg_local_cache truncate trigger definition")));

	nspace = trigger_data->tg_trigger->tgargs[0];
	pglc_collect_relation(MyDatabaseId,
						 RelationGetRelid(trigger_data->tg_relation),
						 nspace);
	PG_RETURN_POINTER(NULL);
}
