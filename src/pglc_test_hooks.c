/* SPDX-License-Identifier: MIT */
#define PGLC_NO_PALLOC_WRAPPER
#include "postgres.h"

#include <string.h>

#include "mb/pg_wchar.h"
#include "miscadmin.h"
#include "storage/lmgr.h"
#include "storage/lock.h"
#include "storage/lwlock.h"
#include "utils/builtins.h"
#include "utils/hsearch.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"

#include "key_codec.h"
#include "pglc_internal.h"
#include "pglc_worker_internal.h"

#ifdef PGLC_TEST_HOOKS
int			pglc_test_dirty_marker_limit = 0;
int			pglc_test_max_dirty_keys = 0;
int			pglc_test_occupied_entry_free_head = 0;
int			pglc_test_occupied_marker_free_head = 0;
bool		pglc_test_abort_after_reservation = false;
int			pglc_test_partition_lock_depth = 0;

PG_FUNCTION_INFO_V1(pg_local_cache_test_collect_key);
PG_FUNCTION_INFO_V1(pg_local_cache_test_partition);
PG_FUNCTION_INFO_V1(pg_local_cache_test_hash_bucket);
PG_FUNCTION_INFO_V1(pg_local_cache_test_cache_bucket_count);
PG_FUNCTION_INFO_V1(pg_local_cache_test_relation_incarnation);
PG_FUNCTION_INFO_V1(pg_local_cache_test_relation_identity_pins);
PG_FUNCTION_INFO_V1(pg_local_cache_test_recreate_relation_state);
PG_FUNCTION_INFO_V1(pg_local_cache_test_collect_global);
PG_FUNCTION_INFO_V1(pg_local_cache_test_abort_after_reservation);
PG_FUNCTION_INFO_V1(pg_local_cache_test_corrupt_value_len);
PG_FUNCTION_INFO_V1(pg_local_cache_test_partition_lock_violations);
PG_FUNCTION_INFO_V1(pg_local_cache_test_set_pause);
PG_FUNCTION_INFO_V1(pg_local_cache_test_clear_pause);
PG_FUNCTION_INFO_V1(pg_local_cache_test_key_scan_matches);

static PgLocalCacheTestPausePoint
pglc_test_pause_point_from_name(const char *name)
{
	static const struct
	{
		const char *name;
		PgLocalCacheTestPausePoint point;
	} points[] =
	{
		{"before_partition_acquire", PGLC_TEST_PAUSE_BEFORE_PARTITION_ACQUIRE},
		{"before_lookup_lock", PGLC_TEST_PAUSE_BEFORE_LOOKUP_LOCK},
		{"after_lookup_unlock", PGLC_TEST_PAUSE_AFTER_LOOKUP_UNLOCK},
		{"after_token", PGLC_TEST_PAUSE_AFTER_TOKEN},
		{"before_store", PGLC_TEST_PAUSE_BEFORE_STORE},
		{"before_store_lock", PGLC_TEST_PAUSE_BEFORE_STORE_LOCK},
		{"after_store_unlock", PGLC_TEST_PAUSE_AFTER_STORE_UNLOCK},
		{"before_claim", PGLC_TEST_PAUSE_BEFORE_CLAIM},
		{"before_claim_lock", PGLC_TEST_PAUSE_BEFORE_CLAIM_LOCK},
		{"after_claim_unlock", PGLC_TEST_PAUSE_AFTER_CLAIM_UNLOCK},
		{"after_relation_begin", PGLC_TEST_PAUSE_AFTER_RELATION_BEGIN},
		{"after_global_begin", PGLC_TEST_PAUSE_AFTER_GLOBAL_BEGIN},
		{"after_publish", PGLC_TEST_PAUSE_AFTER_PUBLISH},
		{"after_publish_abort", PGLC_TEST_PAUSE_AFTER_PUBLISH_ABORT},
		{"after_global_finish", PGLC_TEST_PAUSE_AFTER_GLOBAL_FINISH},
		{"after_relation_finish", PGLC_TEST_PAUSE_AFTER_RELATION_FINISH}
	};
	Size		index;

	for (index = 0; index < lengthof(points); index++)
		if (strcmp(name, points[index].name) == 0)
			return points[index].point;
	return PGLC_TEST_PAUSE_NONE;
}

static void
pglc_test_pause_snapshot(PgLocalCacheTestPausePoint *point,
						 Oid *barrier_relation, uint64 *generation)
{
	Assert(pglc_shared != NULL);
	SpinLockAcquire(&pglc_shared->test_pause.lock);
	*point = pglc_shared->test_pause.point;
	*barrier_relation = pglc_shared->test_pause.barrier_relation;
	*generation = pglc_shared->test_pause.generation;
	SpinLockRelease(&pglc_shared->test_pause.lock);
}

bool
pglc_test_pause_is_point(PgLocalCacheTestPausePoint expected)
{
	PgLocalCacheTestPausePoint point;
	Oid			barrier_relation;
	uint64		generation;

	pglc_test_pause_snapshot(&point, &barrier_relation, &generation);
	return point == expected && OidIsValid(barrier_relation) && generation != 0;
}

bool
pglc_test_pause_configured(void)
{
	PgLocalCacheTestPausePoint point;
	Oid			barrier_relation;
	uint64		generation;

	pglc_test_pause_snapshot(&point, &barrier_relation, &generation);
	return point != PGLC_TEST_PAUSE_NONE && OidIsValid(barrier_relation) &&
		generation != 0;
}

bool
pglc_test_pause_at(const char *point)
{
	LOCKTAG		tag;
	PgLocalCacheTestPausePoint point_id;
	PgLocalCacheTestPausePoint configured_point;
	Oid			barrier_relation;
	uint64		generation;
	uint32		partition;

	Assert(pglc_shared != NULL);
	Assert(!LWLockHeldByMe(pglc_shared->registry_lock));
	for (partition = 0; partition < (uint32) pglc_active_lock_partitions;
		 partition++)
		Assert(!LWLockHeldByMe(pglc_shared->partitions[partition].lock));

	point_id = pglc_test_pause_point_from_name(point);
	if (point_id == PGLC_TEST_PAUSE_NONE)
		return false;
	pglc_test_pause_snapshot(&configured_point, &barrier_relation, &generation);
	if (configured_point != point_id || !OidIsValid(barrier_relation) ||
		generation == 0)
		return false;

	SET_LOCKTAG_RELATION(tag, MyDatabaseId, barrier_relation);
	(void) LockAcquire(&tag, AccessShareLock, true, false);
	LockRelease(&tag, AccessShareLock, true);
	return true;
}

static void
pglc_test_set_pause_state(PgLocalCacheTestPausePoint point,
						  Oid barrier_relation)
{
	SpinLockAcquire(&pglc_shared->test_pause.lock);
	pglc_shared->test_pause.point = point;
	pglc_shared->test_pause.barrier_relation = barrier_relation;
	pglc_shared->test_pause.generation++;
	if (pglc_shared->test_pause.generation == 0)
		pglc_shared->test_pause.generation = 1;
	SpinLockRelease(&pglc_shared->test_pause.lock);
}

Datum
pg_local_cache_test_partition_lock_violations(PG_FUNCTION_ARGS)
{
	pglc_require_preload();
	PG_RETURN_INT64((int64) pg_atomic_read_u64(
		&pglc_shared->test_partition_lock_violations));
}

Datum
pg_local_cache_test_set_pause(PG_FUNCTION_ARGS)
{
	char	   *name = text_to_cstring(PG_GETARG_TEXT_PP(0));
	Oid			barrier_relation = PG_GETARG_OID(1);
	PgLocalCacheTestPausePoint point;

	pglc_require_preload();
	if (!superuser())
		ereport(ERROR,
				(errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
				 errmsg("must be superuser to set pg_local_cache test pause")));
	point = pglc_test_pause_point_from_name(name);
	if (point == PGLC_TEST_PAUSE_NONE)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("unknown pg_local_cache test pause point: %s", name)));
	if (!OidIsValid(barrier_relation) || get_rel_name(barrier_relation) == NULL)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("invalid pg_local_cache test pause barrier relation")));
	pglc_test_set_pause_state(point, barrier_relation);
	PG_RETURN_VOID();
}

Datum
pg_local_cache_test_clear_pause(PG_FUNCTION_ARGS)
{
	pglc_require_preload();
	if (!superuser())
		ereport(ERROR,
				(errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
				 errmsg("must be superuser to clear pg_local_cache test pause")));
	pglc_test_set_pause_state(PGLC_TEST_PAUSE_NONE, InvalidOid);
	PG_RETURN_VOID();
}

Datum
pg_local_cache_test_partition(PG_FUNCTION_ARGS)
{
	Oid			database_oid = PG_GETARG_OID(0);
	char	   *nspace = text_to_cstring(PG_GETARG_TEXT_PP(1));
	char	   *key = text_to_cstring(PG_GETARG_TEXT_PP(2));

	pglc_require_preload();
	PG_RETURN_INT32((int32) cache_partition_for(database_oid, nspace, key));
}

Datum
pg_local_cache_test_hash_bucket(PG_FUNCTION_ARGS)
{
	Oid			database_oid = PG_GETARG_OID(0);
	char	   *nspace = text_to_cstring(PG_GETARG_TEXT_PP(1));
	char	   *key = text_to_cstring(PG_GETARG_TEXT_PP(2));
	uint32		partition;
	uint32		bucket_count;
	uint64		hash;

	pglc_require_preload();
	partition = cache_partition_for(database_oid, nspace, key);
	bucket_count = pglc_shared->partitions[partition].index.bucket_count;
	hash = cache_key_hash64(database_oid, nspace, key,
							(uint16) strnlen(key, PGLC_KEY_MAX));
	PG_RETURN_INT32((int32) (hash & (bucket_count - 1U)));
}

Datum
pg_local_cache_test_cache_bucket_count(PG_FUNCTION_ARGS)
{
	Oid			database_oid = PG_GETARG_OID(0);
	char	   *nspace = text_to_cstring(PG_GETARG_TEXT_PP(1));
	char	   *key = text_to_cstring(PG_GETARG_TEXT_PP(2));
	uint32		partition;

	pglc_require_preload();
	partition = cache_partition_for(database_oid, nspace, key);
	PG_RETURN_INT32((int32) pglc_shared->partitions[partition].index.bucket_count);
}

Datum
pg_local_cache_test_collect_key(PG_FUNCTION_ARGS)
{
	Oid			relation_oid = PG_GETARG_OID(0);
	char	   *nspace = text_to_cstring(PG_GETARG_TEXT_PP(1));
	char	   *key = text_to_cstring(PG_GETARG_TEXT_PP(2));

	pglc_collect_key(MyDatabaseId, relation_oid, nspace, key);
	PG_RETURN_VOID();
}

Datum
pg_local_cache_test_relation_incarnation(PG_FUNCTION_ARGS)
{
	Oid			relation_oid = PG_GETARG_OID(0);
	char	   *nspace = text_to_cstring(PG_GETARG_TEXT_PP(1));
	PgLocalCacheRelationState *state;
	uint64		incarnation;

	pglc_require_preload();
	LWLockAcquire(pglc_shared->registry_lock, LW_EXCLUSIVE);
	state = get_relation_state(MyDatabaseId, relation_oid, nspace, true);
	incarnation = state != NULL ? pg_atomic_read_u64(
		&pglc_relation_slots[state->slot].incarnation) : 0;
	LWLockRelease(pglc_shared->registry_lock);
	PG_RETURN_INT64((int64) incarnation);
}

Datum
pg_local_cache_test_relation_identity_pins(PG_FUNCTION_ARGS)
{
	Oid			relation_oid = PG_GETARG_OID(0);
	char	   *nspace = text_to_cstring(PG_GETARG_TEXT_PP(1));
	PgLocalCacheRelationState *state;
	int64		pins;

	pglc_require_preload();
	LWLockAcquire(pglc_shared->registry_lock, LW_SHARED);
	state = get_relation_state(MyDatabaseId, relation_oid, nspace, false);
	/* Missing state means no outstanding pins for this relation identity. */
	pins = state != NULL && state->relation_oid == relation_oid ?
		(int64) state->identity_pins : 0;
	LWLockRelease(pglc_shared->registry_lock);
	PG_RETURN_INT64(pins);
}

Datum
pg_local_cache_test_recreate_relation_state(PG_FUNCTION_ARGS)
{
	Oid			relation_oid = PG_GETARG_OID(0);
	char	   *nspace = text_to_cstring(PG_GETARG_TEXT_PP(1));
	PgLocalCacheRelationKey key;
	PgLocalCacheRelationState *state;
	uint64		version;
	uint64		incarnation;
	PgLocalCacheRelationSlot *slot;

	pglc_require_preload();
	LWLockAcquire(pglc_shared->registry_lock, LW_EXCLUSIVE);
	state = get_relation_state(MyDatabaseId, relation_oid, nspace, false);
	if (state == NULL || state->relation_oid != relation_oid ||
		state->pending_forget || state->identity_pins != 0 ||
		pg_atomic_read_u64(
			&pglc_relation_slots[state->slot].dirty_writers) != 0)
	{
		LWLockRelease(pglc_shared->registry_lock);
		ereport(ERROR,
				(errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
				 errmsg("test relation state cannot be recreated while pinned")));
	}
	slot = &pglc_relation_slots[state->slot];
	version = pg_atomic_read_u64(&slot->version);
	make_relation_key(&key, MyDatabaseId, nspace);
	release_relation_slot(state);
	(void) hash_search(pglc_relation_hash, &key, HASH_REMOVE, NULL);
	state = get_relation_state(MyDatabaseId, relation_oid, nspace, true);
	if (state == NULL)
	{
		LWLockRelease(pglc_shared->registry_lock);
		ereport(ERROR,
				(errcode(ERRCODE_INTERNAL_ERROR),
				 errmsg("test relation state could not be recreated")));
	}
	/* Keep relation version stable; slot generation also fences old tokens. */
	pg_atomic_write_u64(&pglc_relation_slots[state->slot].version, version);
	incarnation = pg_atomic_read_u64(
		&pglc_relation_slots[state->slot].incarnation);
	LWLockRelease(pglc_shared->registry_lock);
	PG_RETURN_INT64((int64) incarnation);
}

Datum
pg_local_cache_test_collect_global(PG_FUNCTION_ARGS)
{
	pglc_collect_global(false);
	PG_RETURN_VOID();
}

Datum
pg_local_cache_test_abort_after_reservation(PG_FUNCTION_ARGS)
{
	pglc_test_abort_after_reservation = true;
	PG_RETURN_VOID();
}

Datum
pg_local_cache_test_corrupt_value_len(PG_FUNCTION_ARGS)
{
	Oid			relation_oid = PG_GETARG_OID(0);
	char	   *nspace = text_to_cstring(PG_GETARG_TEXT_PP(1));
	char	   *key = text_to_cstring(PG_GETARG_TEXT_PP(2));
	PgLocalCacheCacheEntry *entry;
	PgLocalCacheRelationState *state;
	uint32		relation_slot = UINT32_MAX;
	uint64		slot_generation = 0;
	uint32		partition;
	bool		corrupted = false;

	pglc_require_preload();
	LWLockAcquire(pglc_shared->registry_lock, LW_SHARED);
	state = get_relation_state(MyDatabaseId, relation_oid, nspace, false);
	if (state != NULL && state->relation_oid == relation_oid)
	{
		relation_slot = state->slot;
		slot_generation = state->slot_generation;
	}
	LWLockRelease(pglc_shared->registry_lock);
	if (relation_slot == UINT32_MAX)
		PG_RETURN_BOOL(false);
	partition = cache_partition_for(MyDatabaseId, nspace, key);
	pglc_partition_lock_acquire(partition, LW_EXCLUSIVE);
	entry = get_cache_entry(MyDatabaseId, relation_oid, nspace, key,
							relation_slot, slot_generation, false);
	if (entry != NULL && entry->relation_oid == relation_oid && entry->valid)
	{
		entry->value_len = PGLC_VALUE_MAX + 1;
		corrupted = true;
	}
	pglc_partition_lock_release(partition);
	PG_RETURN_BOOL(corrupted);
}

/* Request-scoped test probe; worker maintenance stays outside this window. */
static uint64 pglc_test_current_request_palloc_count = 0;
static bool pglc_test_tracking_request_palloc = false;

void
pglc_test_record_palloc(void)
{
	if (pglc_test_tracking_request_palloc)
		pglc_test_current_request_palloc_count++;
}

void *
pglc_test_count_palloc(Size size)
{
	pglc_test_record_palloc();
	return MemoryContextAlloc(CurrentMemoryContext, size);
}

void
pglc_test_begin_request_palloc_count(void)
{
	pglc_test_current_request_palloc_count = 0;
	pglc_test_tracking_request_palloc = true;
}

uint64
pglc_test_end_request_palloc_count(bool complete_request)
{
	pglc_test_tracking_request_palloc = false;
	return complete_request ? pglc_test_current_request_palloc_count : 0;
}


static bool
pglc_test_key_parse(PgLocalCacheMapping *mapping, const char *input,
					Size input_length, char *canonical, Size *canonical_length)
{
	MemoryContext old_context = CurrentMemoryContext;
	volatile bool accepted = false;
	char	   *raw_key;

	*canonical_length = 0;
	if (memchr(input, '\0', input_length) != NULL)
		return false;
	raw_key = pnstrdup(input, input_length);
	PG_TRY();
	{
		Datum		values[PGLC_MAX_KEY_COLUMNS];
		char	   *parsed_key = NULL;
		char	   *error = NULL;

		pg_verifymbstr(input, input_length, false);
		if (canonicalize_key(mapping, raw_key, values, &parsed_key, &error))
		{
			*canonical_length = strlen(parsed_key);
			memcpy(canonical, parsed_key, *canonical_length + 1);
			accepted = true;
		}
	}
	PG_CATCH();
	{
		MemoryContextSwitchTo(old_context);
		FlushErrorState();
	}
	PG_END_TRY();
	MemoryContextSwitchTo(old_context);
	return accepted;
}

Datum
pg_local_cache_test_key_scan_matches(PG_FUNCTION_ARGS)
{
	bytea	   *raw = PG_GETARG_BYTEA_PP(0);
	text	   *column_text = PG_GETARG_TEXT_PP(1);
	Oid			key_type = PG_GETARG_OID(2);
	int32		typmod = PG_GETARG_INT32(3);
	const char *input = VARDATA_ANY(raw);
	Size		input_length = VARSIZE_ANY_EXHDR(raw);
	char	   *column = text_to_cstring(column_text);
	Size		column_length = strlen(column);
	PgLocalCacheMapping mapping;
	Oid			input_function;
	Oid			output_function;
	bool		output_is_varlena;
	char		reference[PGLC_KEY_MAX];
	char		optimized[PGLC_KEY_MAX];
	Size		reference_length = 0;
	Size		optimized_length = 0;
	bool		reference_accepted;
	bool		optimized_accepted;

	if (column_length == 0 || column_length >= NAMEDATALEN)
		PG_RETURN_BOOL(false);
	memset(&mapping, 0, sizeof(mapping));
	mapping.key_count = 1;
	strlcpy(mapping.key_columns[0], column, sizeof(mapping.key_columns[0]));
	mapping.key_types[0] = key_type;
	mapping.key_typmods[0] = typmod;
	getTypeInputInfo(key_type, &input_function, &mapping.key_ioparams[0]);
	fmgr_info(input_function, &mapping.key_inputs[0]);
	getTypeOutputInfo(key_type, &output_function, &output_is_varlena);
	fmgr_info(output_function, &mapping.key_outputs[0]);

	reference_accepted = pglc_test_key_parse(&mapping, input, input_length,
											reference, &reference_length);
	optimized_accepted = pglc_key_scan_json_single(
		input, input_length, column, column_length, key_type, typmod,
		GetDatabaseEncoding() == PG_UTF8, optimized, sizeof(optimized),
		&optimized_length);
	if (!optimized_accepted)
		optimized_accepted = pglc_test_key_parse(&mapping, input, input_length,
												optimized, &optimized_length);
	PG_RETURN_BOOL(reference_accepted == optimized_accepted &&
		(!reference_accepted ||
		 (reference_length == optimized_length &&
		  memcmp(reference, optimized, reference_length + 1) == 0)));
}
#else
typedef int pglc_test_hooks_unused_tu_anchor;
#endif
