/* SPDX-License-Identifier: MIT */
#include "postgres.h"

#include <stddef.h>

#include "catalog/pg_type_d.h"
#include "executor/spi.h"
#include "funcapi.h"
#include "lib/stringinfo.h"
#include "miscadmin.h"
#include "storage/lmgr.h"
#include "storage/lwlock.h"
#include "utils/builtins.h"
#include "utils/hsearch.h"
#include "utils/lsyscache.h"
#include "utils/timestamp.h"

#include "pglc_internal.h"

PG_FUNCTION_INFO_V1(pg_local_cache_lock_relation);
PG_FUNCTION_INFO_V1(pg_local_cache_reload);
PG_FUNCTION_INFO_V1(pg_local_cache_invalidate);
PG_FUNCTION_INFO_V1(pg_local_cache_stats);
PG_FUNCTION_INFO_V1(pg_local_cache_metrics_json);
PG_FUNCTION_INFO_V1(pg_local_cache_forget);

Datum
pg_local_cache_lock_relation(PG_FUNCTION_ARGS)
{
	Oid			relation_oid = PG_GETARG_OID(0);

	/*
	 * Administrative SQL must address tables by their already-resolved OID.
	 * Holding the same lock mode used by CREATE TRIGGER closes rename/drop and
	 * catalog-shape races until the surrounding transaction finishes.
	 */
	if (!OidIsValid(relation_oid))
		PG_RETURN_BOOL(false);
	LockRelationOid(relation_oid, ShareRowExclusiveLock);
	if (get_rel_name(relation_oid) == NULL)
	{
		UnlockRelationOid(relation_oid, ShareRowExclusiveLock);
		PG_RETURN_BOOL(false);
	}

	PG_RETURN_BOOL(true);
}

Datum
pg_local_cache_reload(PG_FUNCTION_ARGS)
{
	if (!superuser())
		ereport(ERROR,
				(errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
				 errmsg("must be superuser to reload pg_local_cache mappings")));
	pglc_collect_global(true);
	PG_RETURN_VOID();
}

Datum
pg_local_cache_forget(PG_FUNCTION_ARGS)
{
	text	   *namespace_text = PG_GETARG_TEXT_PP(0);
	char	   *nspace = text_to_cstring(namespace_text);
	Oid			relation_oid = PG_GETARG_OID(1);

	if (!superuser())
		ereport(ERROR,
				(errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
				 errmsg("must be superuser to unregister pg_local_cache mappings")));
	if (strlen(nspace) >= PGLC_NAMESPACE_MAX)
		ereport(ERROR,
				(errcode(ERRCODE_NAME_TOO_LONG),
				 errmsg("pg_local_cache namespace is too long")));

	pglc_collect_forget_relation(MyDatabaseId, relation_oid, nspace);
	PG_RETURN_VOID();
}

static uint64
count_namespace_entries(Oid database_oid, const char *nspace)
{
	uint32		partition;
	uint64		count = 0;
	PgLocalCacheRelationKey relation_key;
	PgLocalCacheRelationState *relation_state;
	uint32		relation_slot = UINT32_MAX;
	uint64		slot_generation = 0;

	make_relation_key(&relation_key, database_oid, nspace);
	LWLockAcquire(pglc_shared->registry_lock, LW_SHARED);
	relation_state = hash_search(pglc_relation_hash, &relation_key,
								 HASH_FIND, NULL);
	if (relation_state != NULL)
	{
		relation_slot = relation_state->slot;
		slot_generation = relation_state->slot_generation;
	}
	LWLockRelease(pglc_shared->registry_lock);
	if (relation_slot == UINT32_MAX)
		return 0;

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
				entry->relation_slot == relation_slot &&
				entry->slot_generation == slot_generation &&
				cache_entry_is_current_slot_locked(entry))
				count++;
		}
		pglc_partition_lock_release(partition);
	}
	return count;
}

static bool
pglc_mapping_exists(const char *nspace)
{
	Oid			argument_types[1] = {TEXTOID};
	Datum		arguments[1];
	int			result;
	bool		exists;

	arguments[0] = CStringGetTextDatum(nspace);
	if (SPI_connect() != SPI_OK_CONNECT)
		elog(ERROR, "pg_local_cache could not connect to SPI");
	result = SPI_execute_with_args(
		"SELECT 1 FROM local_cache.mapping WHERE namespace = $1",
		1, argument_types, arguments, NULL, true, 1);
	if (result != SPI_OK_SELECT)
		elog(ERROR, "pg_local_cache could not validate a namespace");
	exists = SPI_processed == 1;
	if (SPI_finish() != SPI_OK_FINISH)
		elog(ERROR, "pg_local_cache could not finish SPI");
	return exists;
}

Datum
pg_local_cache_invalidate(PG_FUNCTION_ARGS)
{
	text	   *namespace_text = PG_GETARG_TEXT_PP(0);
	char	   *nspace = text_to_cstring(namespace_text);
	uint64		count;

	if (!superuser())
		ereport(ERROR,
				(errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
				 errmsg("must be superuser to invalidate pg_local_cache")));
	if (strlen(nspace) >= PGLC_NAMESPACE_MAX)
		ereport(ERROR,
				(errcode(ERRCODE_NAME_TOO_LONG),
				 errmsg("pg_local_cache namespace is too long")));

	pglc_require_preload();
	if (!pglc_mapping_exists(nspace))
		ereport(ERROR,
				(errcode(ERRCODE_UNDEFINED_OBJECT),
				 errmsg("unknown pg_local_cache namespace \"%s\"", nspace)));
	count = count_namespace_entries(MyDatabaseId, nspace);
	pglc_collect_relation(MyDatabaseId, InvalidOid, nspace);
	PG_RETURN_INT64((int64) count);
}

static uint64
pglc_worker_stat_total(pg_atomic_uint64 *fallback, Size offset)
{
	uint64		total = fallback != NULL ? pg_atomic_read_u64(fallback) : 0;
	int			worker_index;

	for (worker_index = 0; worker_index < PGLC_MAX_STATS_SHARDS;
		 worker_index++)
	{
		pg_atomic_uint64 *counter = (pg_atomic_uint64 *)
			((char *) &pglc_shared->stats_shards[worker_index] + offset);

		total += pg_atomic_read_u64(counter);
	}
	return total;
}

char *
pglc_stats_json(void)
{
	StringInfoData expanded;
	uint32		partition;
	uint64		positive = 0;
	uint64		negative = 0;
	uint64		dirty = 0;
	uint64		loading = 0;
	uint64		expired_loading = 0;
	uint64		dirty_relations = 0;
	uint64		relation_states = 0;
	uint64		pending_forget = 0;
	uint64		total;
	uint64		cache_hits;
	uint64		cache_misses;
	uint64		negative_hits;
	uint64		database_reads;
	uint64		database_writes;
	uint64		invalidations;
	uint64		evictions;
	uint64		singleflight_leaders;
	uint64		singleflight_waiters;
	uint64		singleflight_reuses;
	uint64		singleflight_timeouts;
	uint64		fast_path_hits;
	uint64		fast_path_fallback_key_form;
	uint64		fast_path_fallback_mapping_shape;
	uint64		fast_path_fallback_multi_key;
	uint64		fast_path_fallback_cache_state;
	uint64		fast_path_fallbacks;
	uint64		active_clients;
	uint64		rejected_connections;
	uint64		authentication_failures;
	uint64		protocol_errors;
	uint64		output_backpressure_events;
	uint64		slow_client_drops;
	uint64		worker_starts;
	uint64		workers_with_incomplete_mappings = 0;
	HASH_SEQ_STATUS relation_sequence;
	PgLocalCacheRelationState *relation_state;
	uint64		global_dirty_writers;
	uint64		arena_used = 0;
	uint64		arena_slack = 0;
	uint64		arena_capacity = 0;
	uint64		marker_entries;
	Size		marker_key_capacity;
	TimestampTz now = GetCurrentTimestamp();

	pglc_require_preload();
	total = pg_atomic_read_u64(&pglc_shared->cache_entry_count);
	if (total > (uint64) pglc_cache_entries)
		total = (uint64) pglc_cache_entries;
	for (partition = 0; partition < (uint32) pglc_cache_partition_count();
		 partition++)
	{
		PgLocalCachePartition *cache_partition =
			&pglc_shared->partitions[partition];
		uint32		entry_index;

		pglc_partition_lock_acquire(partition, LW_SHARED);
		arena_used += cache_partition->arena.used_bytes;
		arena_slack += cache_partition->arena.class_slack_bytes;
		arena_capacity += (uint64) cache_partition->arena.page_count *
			PGLC_ARENA_PAGE_SIZE;
		for (entry_index = 0; entry_index < cache_partition->capacity;
			 entry_index++)
		{
			PgLocalCacheCacheEntry *entry =
				&cache_partition->entries[entry_index];

			if (!entry->in_use)
				continue;
			if (cache_entry_is_current_slot_locked(entry) && entry->negative)
				negative++;
			else if (cache_entry_is_current_slot_locked(entry))
				positive++;
			if (entry->dirty_writers > 0)
				dirty++;
			if (entry->loading)
			{
				if (TimestampDifferenceExceeds(entry->load_started, now,
										   cache_load_lease_ms()))
					expired_loading++;
				else
					loading++;
			}
		}
		pglc_partition_lock_release(partition);
	}
	LWLockAcquire(pglc_shared->registry_lock, LW_SHARED);
	hash_seq_init(&relation_sequence, pglc_relation_hash);
	while ((relation_state = hash_seq_search(&relation_sequence)) != NULL)
	{
		relation_states++;
		if (pg_atomic_read_u64(
				&pglc_relation_slots[relation_state->slot].dirty_writers) > 0)
			dirty_relations++;
		if (relation_state->pending_forget)
			pending_forget++;
	}
	global_dirty_writers =
		pg_atomic_read_u64(&pglc_shared->global_dirty_writers);
	LWLockRelease(pglc_shared->registry_lock);
	cache_hits = pglc_worker_stat_total(&pglc_shared->cache_hits,
										  offsetof(PgLocalCacheWorkerStats,
										   cache_hits));
	cache_misses = pglc_worker_stat_total(&pglc_shared->cache_misses,
											offsetof(PgLocalCacheWorkerStats,
												 cache_misses));
	negative_hits = pglc_worker_stat_total(&pglc_shared->negative_hits,
										 offsetof(PgLocalCacheWorkerStats,
											  negative_hits));
	database_reads = pglc_worker_stat_total(&pglc_shared->database_reads,
											offsetof(PgLocalCacheWorkerStats,
												 database_reads));
	database_writes = pglc_worker_stat_total(&pglc_shared->database_writes,
											 offsetof(PgLocalCacheWorkerStats,
											  database_writes));
	invalidations = pglc_worker_stat_total(&pglc_shared->invalidations,
										  offsetof(PgLocalCacheWorkerStats,
										   invalidations));
	evictions = pglc_worker_stat_total(&pglc_shared->evictions,
									   offsetof(PgLocalCacheWorkerStats,
										evictions));
	singleflight_leaders =
		pglc_worker_stat_total(&pglc_shared->singleflight_leaders,
							  offsetof(PgLocalCacheWorkerStats,
								   singleflight_leaders));
	singleflight_waiters =
		pglc_worker_stat_total(&pglc_shared->singleflight_waiters,
							  offsetof(PgLocalCacheWorkerStats,
								   singleflight_waiters));
	singleflight_reuses =
		pglc_worker_stat_total(&pglc_shared->singleflight_reuses,
							  offsetof(PgLocalCacheWorkerStats,
								   singleflight_reuses));
	singleflight_timeouts =
		pglc_worker_stat_total(&pglc_shared->singleflight_timeouts,
							  offsetof(PgLocalCacheWorkerStats,
								   singleflight_timeouts));
	fast_path_hits =
		pglc_worker_stat_total(NULL,
							  offsetof(PgLocalCacheWorkerStats, fast_path_hits));
	fast_path_fallback_key_form =
		pglc_worker_stat_total(NULL,
							  offsetof(PgLocalCacheWorkerStats,
								   fast_path_fallback_key_form));
	fast_path_fallback_mapping_shape =
		pglc_worker_stat_total(NULL,
							  offsetof(PgLocalCacheWorkerStats,
								   fast_path_fallback_mapping_shape));
	fast_path_fallback_multi_key =
		pglc_worker_stat_total(NULL,
							  offsetof(PgLocalCacheWorkerStats,
								   fast_path_fallback_multi_key));
	fast_path_fallback_cache_state =
		pglc_worker_stat_total(NULL,
							  offsetof(PgLocalCacheWorkerStats,
								   fast_path_fallback_cache_state));
	fast_path_fallbacks = fast_path_fallback_key_form +
		fast_path_fallback_mapping_shape + fast_path_fallback_multi_key +
		fast_path_fallback_cache_state;
	active_clients = pg_atomic_read_u64(&pglc_shared->active_clients);
	rejected_connections =
		pg_atomic_read_u64(&pglc_shared->rejected_connections);
	authentication_failures =
		pg_atomic_read_u64(&pglc_shared->authentication_failures);
	protocol_errors = pg_atomic_read_u64(&pglc_shared->protocol_errors);
	output_backpressure_events =
		pg_atomic_read_u64(&pglc_shared->output_backpressure_events);
	slow_client_drops =
		pg_atomic_read_u64(&pglc_shared->slow_client_drops);
	worker_starts = pg_atomic_read_u64(&pglc_shared->worker_starts);
	workers_with_incomplete_mappings =
		pglc_workers_without_current_mappings();
	marker_entries = pg_atomic_read_u64(&pglc_shared->dirty_marker_entries);
	marker_key_capacity = mul_size(
		Min((Size) pglc_effective_dirty_marker_entries,
			mul_size((Size) pglc_effective_dirty_marker_memory_mb,
					 (Size) 1024 * 1024) / PGLC_KEY_MAX),
		PGLC_KEY_MAX);

	expanded.data = psprintf(
		"{\"entries\":" UINT64_FORMAT
		",\"positive_entries\":" UINT64_FORMAT
		",\"negative_entries\":" UINT64_FORMAT
		",\"dirty_entries\":" UINT64_FORMAT
		",\"loading_entries\":" UINT64_FORMAT
		",\"expired_loading_entries\":" UINT64_FORMAT
		",\"dirty_relations\":" UINT64_FORMAT
		",\"relation_states\":" UINT64_FORMAT
		",\"pending_forget\":" UINT64_FORMAT
		",\"global_dirty_writers\":" UINT64_FORMAT
		",\"store_size\":" UINT64_FORMAT
		",\"cache_hits\":" UINT64_FORMAT
		",\"cache_misses\":" UINT64_FORMAT
		",\"negative_hits\":" UINT64_FORMAT
		",\"database_reads\":" UINT64_FORMAT
		",\"database_writes\":" UINT64_FORMAT
		",\"invalidations\":" UINT64_FORMAT
		",\"evictions\":" UINT64_FORMAT
		",\"singleflight_leaders\":" UINT64_FORMAT
		",\"singleflight_waiters\":" UINT64_FORMAT
		",\"singleflight_reuses\":" UINT64_FORMAT
		",\"singleflight_timeouts\":" UINT64_FORMAT
		",\"active_clients\":" UINT64_FORMAT
		",\"rejected_connections\":" UINT64_FORMAT
		",\"authentication_failures\":" UINT64_FORMAT
		",\"protocol_errors\":" UINT64_FORMAT
		",\"output_backpressure_events\":" UINT64_FORMAT
		",\"slow_client_drops\":" UINT64_FORMAT
		",\"worker_starts\":" UINT64_FORMAT
		",\"cache_memory_capacity_bytes\":%zu"
		",\"cache_memory_used_bytes\":%zu"
		",\"cache_fragmentation_bytes\":%zu"
		",\"arena_admission_rejections_total\":" UINT64_FORMAT
		",\"dirty_marker_entries\":" UINT64_FORMAT
		",\"dirty_marker_highwater\":" UINT64_FORMAT
		",\"dirty_marker_fallbacks_total\":" UINT64_FORMAT
		",\"cache_hit\":" UINT64_FORMAT
		",\"cache_miss\":" UINT64_FORMAT
		",\"cache_evict\":" UINT64_FORMAT
		",\"sql_gets\":" UINT64_FORMAT "}",
		total, positive, negative, dirty, loading, expired_loading,
		dirty_relations,
		relation_states, pending_forget,
		global_dirty_writers, positive + negative,
		cache_hits, cache_misses, negative_hits,
		database_reads, database_writes, invalidations, evictions,
		singleflight_leaders, singleflight_waiters,
		singleflight_reuses, singleflight_timeouts,
		active_clients, rejected_connections, authentication_failures,
		protocol_errors, output_backpressure_events, slow_client_drops,
		worker_starts, (Size) arena_capacity, (Size) arena_used,
		(Size) arena_slack,
		pg_atomic_read_u64(&pglc_shared->arena_admission_rejections_total),
		marker_entries,
		pg_atomic_read_u64(&pglc_shared->dirty_marker_highwater),
		pg_atomic_read_u64(&pglc_shared->dirty_marker_fallbacks_total),
		cache_hits, cache_misses, evictions, database_reads);
	expanded.len = strlen(expanded.data);
	expanded.maxlen = expanded.len + 1;
	expanded.cursor = 0;
	Assert(expanded.len > 0 && expanded.data[expanded.len - 1] == '}');
	expanded.data[--expanded.len] = '\0';
	appendStringInfo(
		&expanded,
		",\"cache_capacity\":%d"
		",\"dirty_marker_capacity\":%d"
		",\"dirty_marker_entries_effective\":%d"
		",\"dirty_marker_memory_mb_effective\":%d"
		",\"dirty_marker_memory_capacity_bytes\":%zu"
		",\"lock_partitions\":%d"
		",\"relation_state_capacity\":%d"
		",\"max_clients\":%d"
		",\"max_clients_per_worker\":%d"
		",\"client_slots\":%d"
		",\"resp_enabled\":%d"
		",\"peak_active_clients\":" UINT64_FORMAT
		",\"client_limit_rejections\":" UINT64_FORMAT
		",\"workers_configured\":%d"
		",\"workers_running\":" UINT64_FORMAT
		",\"workers_with_incomplete_mappings\":" UINT64_FORMAT
		",\"shared_memory_bytes\":%zu"
		",\"worker_memory_bytes\":%zu"
		",\"estimated_memory_bytes\":%zu"
		",\"memory_budget_bytes\":%zu"
		",\"dirty_memory_limit_bytes\":%zu"
		",\"cache_admission_rejections\":" UINT64_FORMAT
		",\"relation_state_admission_rejections\":" UINT64_FORMAT
		",\"dirty_key_limit_fallbacks\":" UINT64_FORMAT
		",\"mapping_reload_attempts\":" UINT64_FORMAT
		",\"mapping_reload_failures\":" UINT64_FORMAT
		",\"mapping_reload_incomplete_retries\":" UINT64_FORMAT
		/* RESP STAT aliases retained for client compatibility. */
		",\"store_memory\":%zu"
		",\"client_connect\":" UINT64_FORMAT
		",\"client_disconnect\":" UINT64_FORMAT
		",\"client_requests\":" UINT64_FORMAT
		",\"client_request_errors\":" UINT64_FORMAT
		",\"client_mget_keys\":" UINT64_FORMAT
		",\"fast_path_hits\":" UINT64_FORMAT
		",\"fast_path_fallbacks\":" UINT64_FORMAT
		",\"fast_path_fallback_key_form\":" UINT64_FORMAT
		",\"fast_path_fallback_mapping_shape\":" UINT64_FORMAT
		",\"fast_path_fallback_multi_key\":" UINT64_FORMAT
		",\"fast_path_fallback_cache_state\":" UINT64_FORMAT
		",\"client_sets\":" UINT64_FORMAT
		",\"client_dels\":" UINT64_FORMAT
		",\"cache_hit_in_main\":" UINT64_FORMAT
		",\"cache_neg_write_count\":" UINT64_FORMAT
		",\"cache_invalidate_entry\":" UINT64_FORMAT
		",\"cache_invalidate_table\":" UINT64_FORMAT
		",\"pass_to_main\":" UINT64_FORMAT
		",\"sql_meta\":" UINT64_FORMAT
		",\"sql_sets\":" UINT64_FORMAT
		",\"sql_dels\":" UINT64_FORMAT
		",\"sql_result_reuses\":" UINT64_FORMAT
		",\"tls_handshakes_total\":" UINT64_FORMAT
		",\"tls_handshake_failures_total\":" UINT64_FORMAT "}",
		pglc_cache_entries, pglc_effective_dirty_marker_entries,
		pglc_effective_dirty_marker_entries,
		pglc_effective_dirty_marker_memory_mb,
		marker_key_capacity,
		pglc_cache_partition_count(), pglc_relation_states,
		pglc_port == 0 ? 0 : pglc_max_clients,
		pglc_port == 0 ? 0 : pglc_max_clients_per_worker,
		pglc_port == 0 ? 0 :
			pglc_worker_count * pglc_max_clients_per_worker,
		pglc_port == 0 ? 0 : 1,
		pg_atomic_read_u64(&pglc_shared->peak_active_clients),
		pg_atomic_read_u64(&pglc_shared->client_limit_rejections),
		pglc_port == 0 ? 0 : pglc_worker_count,
		pg_atomic_read_u64(&pglc_shared->active_workers),
		workers_with_incomplete_mappings,
		pglc_shared_memory_bytes(), pglc_worker_memory_bytes(),
		pglc_estimated_memory_bytes(),
		mul_size((Size) pglc_memory_budget_mb, (Size) 1024 * 1024),
		hash_estimate_size(pglc_max_dirty_keys,
						   sizeof(PgLocalCacheLocalDirtyEntry)),
		pglc_worker_stat_total(&pglc_shared->cache_admission_rejections,
							  offsetof(PgLocalCacheWorkerStats,
								   cache_admission_rejections)),
		pg_atomic_read_u64(
			&pglc_shared->relation_state_admission_rejections),
		pg_atomic_read_u64(&pglc_shared->dirty_key_limit_fallbacks),
		pg_atomic_read_u64(&pglc_shared->mapping_reload_attempts),
		pg_atomic_read_u64(&pglc_shared->mapping_reload_failures),
		pg_atomic_read_u64(
			&pglc_shared->mapping_reload_incomplete_retries),
		(Size) arena_used,
		pg_atomic_read_u64(&pglc_shared->client_connects),
		pg_atomic_read_u64(&pglc_shared->client_disconnects),
		pglc_worker_stat_total(&pglc_shared->client_requests,
							  offsetof(PgLocalCacheWorkerStats, client_requests)),
		pglc_worker_stat_total(&pglc_shared->client_request_errors,
							  offsetof(PgLocalCacheWorkerStats,
								   client_request_errors)),
		pglc_worker_stat_total(&pglc_shared->client_mget_keys,
							  offsetof(PgLocalCacheWorkerStats, client_mget_keys)),
		fast_path_hits, fast_path_fallbacks,
		fast_path_fallback_key_form,
		fast_path_fallback_mapping_shape, fast_path_fallback_multi_key,
		fast_path_fallback_cache_state,
		pglc_worker_stat_total(&pglc_shared->client_sets,
							  offsetof(PgLocalCacheWorkerStats, client_sets)),
		pglc_worker_stat_total(&pglc_shared->client_dels,
							  offsetof(PgLocalCacheWorkerStats, client_dels)),
		/* Every RESP hit comes from the shared/global hash in this design. */
		cache_hits,
		pglc_worker_stat_total(&pglc_shared->negative_writes,
							  offsetof(PgLocalCacheWorkerStats, negative_writes)),
		pglc_worker_stat_total(&pglc_shared->key_invalidations,
							  offsetof(PgLocalCacheWorkerStats,
								   key_invalidations)),
		pglc_worker_stat_total(&pglc_shared->table_invalidations,
							  offsetof(PgLocalCacheWorkerStats,
								   table_invalidations)),
		pglc_worker_stat_total(&pglc_shared->pass_to_main,
							  offsetof(PgLocalCacheWorkerStats, pass_to_main)),
		pg_atomic_read_u64(&pglc_shared->mapping_reload_attempts),
		pglc_worker_stat_total(&pglc_shared->sql_sets,
							  offsetof(PgLocalCacheWorkerStats, sql_sets)),
		pglc_worker_stat_total(&pglc_shared->sql_dels,
							  offsetof(PgLocalCacheWorkerStats, sql_dels)),
		pglc_worker_stat_total(&pglc_shared->singleflight_reuses,
							  offsetof(PgLocalCacheWorkerStats,
								   singleflight_reuses)),
		pg_atomic_read_u64(&pglc_shared->tls_handshakes),
		pg_atomic_read_u64(&pglc_shared->tls_handshake_failures));
	return expanded.data;
}

char *
pglc_metrics_json(void)
{
	StringInfoData result;
	uint64		entries;
	uint64		relation_states;
	uint64		global_dirty_writers;
	uint64		workers_with_incomplete_mappings;

	pglc_require_preload();
	entries = pg_atomic_read_u64(&pglc_shared->cache_entry_count);
	if (entries > (uint64) pglc_cache_entries)
		entries = (uint64) pglc_cache_entries;
	LWLockAcquire(pglc_shared->registry_lock, LW_SHARED);
	relation_states = hash_get_num_entries(pglc_relation_hash);
	LWLockRelease(pglc_shared->registry_lock);
	global_dirty_writers =
		pg_atomic_read_u64(&pglc_shared->global_dirty_writers);
	workers_with_incomplete_mappings =
		pglc_workers_without_current_mappings();
	initStringInfo(&result);
	appendStringInfo(
		&result,
		"{\"up\":1"
		",\"cache_capacity\":%d"
		",\"entries\":" UINT64_FORMAT
		",\"relation_states\":" UINT64_FORMAT
		",\"relation_state_capacity\":%d"
		",\"global_dirty_writers\":" UINT64_FORMAT
		",\"active_clients\":" UINT64_FORMAT
		",\"peak_active_clients\":" UINT64_FORMAT
		",\"max_clients\":%d"
		",\"client_slots\":%d"
		",\"workers_configured\":%d"
		",\"workers_running\":" UINT64_FORMAT
		",\"workers_with_incomplete_mappings\":" UINT64_FORMAT
		",\"shared_memory_bytes\":%zu"
		",\"worker_memory_bytes\":%zu"
		",\"estimated_memory_bytes\":%zu"
		",\"memory_budget_bytes\":%zu",
		pglc_cache_entries, entries, relation_states, pglc_relation_states,
		global_dirty_writers,
		pg_atomic_read_u64(&pglc_shared->active_clients),
		pg_atomic_read_u64(&pglc_shared->peak_active_clients),
		pglc_port == 0 ? 0 : pglc_max_clients,
		pglc_port == 0 ? 0 :
			pglc_worker_count * pglc_max_clients_per_worker,
		pglc_port == 0 ? 0 : pglc_worker_count,
		pg_atomic_read_u64(&pglc_shared->active_workers),
		workers_with_incomplete_mappings,
		pglc_shared_memory_bytes(), pglc_worker_memory_bytes(),
		pglc_estimated_memory_bytes(),
		mul_size((Size) pglc_memory_budget_mb, (Size) 1024 * 1024));
	appendStringInfo(&result, ",\"cache_enabled\":%s,\"tls_enabled\":%s",
					 pglc_cache_is_enabled() ? "true" : "false",
					 pglc_tls ? "true" : "false");

#define PGLC_APPEND_METRIC_COUNTER(json_name, field_name) \
	appendStringInfo(&result, ",\"" json_name "\":" UINT64_FORMAT, \
					 pg_atomic_read_u64(&pglc_shared->field_name))
	appendStringInfo(&result, ",\"cache_hits_total\":" UINT64_FORMAT,
					 pglc_worker_stat_total(&pglc_shared->cache_hits,
									   offsetof(PgLocalCacheWorkerStats,
										cache_hits)));
	appendStringInfo(&result, ",\"cache_misses_total\":" UINT64_FORMAT,
					 pglc_worker_stat_total(&pglc_shared->cache_misses,
									   offsetof(PgLocalCacheWorkerStats,
										cache_misses)));
	appendStringInfo(&result, ",\"negative_hits_total\":" UINT64_FORMAT,
					 pglc_worker_stat_total(&pglc_shared->negative_hits,
									   offsetof(PgLocalCacheWorkerStats,
										negative_hits)));
	appendStringInfo(&result, ",\"database_reads_total\":" UINT64_FORMAT,
					 pglc_worker_stat_total(&pglc_shared->database_reads,
									   offsetof(PgLocalCacheWorkerStats,
										database_reads)));
	appendStringInfo(&result, ",\"database_writes_total\":" UINT64_FORMAT,
					 pglc_worker_stat_total(&pglc_shared->database_writes,
									   offsetof(PgLocalCacheWorkerStats,
										database_writes)));
	appendStringInfo(&result, ",\"invalidations_total\":" UINT64_FORMAT,
					 pglc_worker_stat_total(&pglc_shared->invalidations,
									   offsetof(PgLocalCacheWorkerStats,
										invalidations)));
	appendStringInfo(&result, ",\"evictions_total\":" UINT64_FORMAT,
					 pglc_worker_stat_total(&pglc_shared->evictions,
									   offsetof(PgLocalCacheWorkerStats,
										evictions)));
	appendStringInfo(&result, ",\"singleflight_leaders_total\":" UINT64_FORMAT,
					 pglc_worker_stat_total(&pglc_shared->singleflight_leaders,
									   offsetof(PgLocalCacheWorkerStats,
											singleflight_leaders)));
	appendStringInfo(&result, ",\"singleflight_waiters_total\":" UINT64_FORMAT,
					 pglc_worker_stat_total(&pglc_shared->singleflight_waiters,
									   offsetof(PgLocalCacheWorkerStats,
											singleflight_waiters)));
	appendStringInfo(&result, ",\"singleflight_reuses_total\":" UINT64_FORMAT,
					 pglc_worker_stat_total(&pglc_shared->singleflight_reuses,
									   offsetof(PgLocalCacheWorkerStats,
											singleflight_reuses)));
	appendStringInfo(&result, ",\"singleflight_timeouts_total\":" UINT64_FORMAT,
					 pglc_worker_stat_total(&pglc_shared->singleflight_timeouts,
									   offsetof(PgLocalCacheWorkerStats,
											singleflight_timeouts)));
	PGLC_APPEND_METRIC_COUNTER("rejected_connections_total", rejected_connections);
	PGLC_APPEND_METRIC_COUNTER("client_limit_rejections_total", client_limit_rejections);
	PGLC_APPEND_METRIC_COUNTER("authentication_failures_total", authentication_failures);
	PGLC_APPEND_METRIC_COUNTER("protocol_errors_total", protocol_errors);
	PGLC_APPEND_METRIC_COUNTER("output_backpressure_events_total", output_backpressure_events);
	PGLC_APPEND_METRIC_COUNTER("slow_client_drops_total", slow_client_drops);
	PGLC_APPEND_METRIC_COUNTER("worker_starts_total", worker_starts);
	PGLC_APPEND_METRIC_COUNTER("dirty_key_limit_fallbacks_total", dirty_key_limit_fallbacks);
	PGLC_APPEND_METRIC_COUNTER("mapping_reload_failures_total", mapping_reload_failures);
	PGLC_APPEND_METRIC_COUNTER("mapping_reload_incomplete_retries_total", mapping_reload_incomplete_retries);
	PGLC_APPEND_METRIC_COUNTER("tls_handshakes_total", tls_handshakes);
	PGLC_APPEND_METRIC_COUNTER("tls_handshake_failures_total", tls_handshake_failures);
#undef PGLC_APPEND_METRIC_COUNTER
	appendStringInfoChar(&result, '}');
	return result.data;
}

Datum
pg_local_cache_stats(PG_FUNCTION_ARGS)
{
	char	   *json = pglc_stats_json();

	PG_RETURN_DATUM(DirectFunctionCall1(jsonb_in, CStringGetDatum(json)));
}

Datum
pg_local_cache_metrics_json(PG_FUNCTION_ARGS)
{
	char	   *json = pglc_metrics_json();

	PG_RETURN_DATUM(DirectFunctionCall1(jsonb_in, CStringGetDatum(json)));
}
