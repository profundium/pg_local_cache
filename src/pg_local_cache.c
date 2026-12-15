/* SPDX-License-Identifier: MIT */
#include "postgres.h"

#include <limits.h>
#include <stddef.h>
#include <stdlib.h>

#include "access/htup_details.h"
#include "access/xact.h"
#include "catalog/objectaccess.h"
#include "catalog/pg_class.h"
#include "catalog/pg_extension.h"
#include "catalog/pg_namespace.h"
#include "catalog/pg_trigger.h"
#include "catalog/pg_type_d.h"
#include "commands/dbcommands.h"
#include "commands/extension.h"
#include "commands/trigger.h"
#include "common/hashfn.h"
#include "executor/spi.h"
#include "funcapi.h"
#include "lib/stringinfo.h"
#include "miscadmin.h"
#include "postmaster/bgworker.h"
#include "storage/ipc.h"
#include "storage/lmgr.h"
#include "storage/proc.h"
#include "storage/shmem.h"
#include "utils/acl.h"
#include "utils/builtins.h"
#include "utils/guc.h"
#include "utils/hsearch.h"
#include "utils/jsonb.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/rel.h"
#include "utils/syscache.h"
#include "utils/timestamp.h"

#include "dirty_key_limit.h"
#include "key_codec.h"
#include "pg_local_cache.h"
#include "pglc_internal.h"

PG_MODULE_MAGIC;

StaticAssertDecl(sizeof(PgLocalCacheCacheEntry) <= 128,
				 "pg_local_cache cache descriptor must not exceed 128 bytes");

int			pglc_port = 6380;
int			pglc_worker_count = 4;
int			pglc_cache_entries = 262144;
int			pglc_dirty_marker_entries = -1;
int			pglc_dirty_marker_memory_mb = -1;
int			pglc_lock_partitions = 64;
int			pglc_active_lock_partitions = 0;
int			pglc_effective_dirty_marker_entries = 0;
int			pglc_effective_dirty_marker_memory_mb = 0;
int			pglc_relation_states = 1024;
int			pglc_max_clients = 256;
int			pglc_max_clients_per_worker = 64;
int			pglc_max_deferred_misses = PGLC_DEFERRED_MISSES_DEFAULT;
int			pglc_memory_budget_mb = 384;
int			pglc_idle_timeout_ms = 300000;
int			pglc_statement_timeout_ms = 2000;
int			pglc_lock_timeout_ms = 250;
int			pglc_singleflight_wait_ms = 25;
int			pglc_max_pipeline_commands = 256;
int			pglc_max_dirty_keys = 4096;
char	   *pglc_bind_address = NULL;
char	   *pglc_database = NULL;
char	   *pglc_role = NULL;
char	   *pglc_auth_token = NULL;
char	   *pglc_auth_token_file = NULL;
bool		pglc_allow_superuser = false;
bool		pglc_enabled = true;
bool		pglc_allow_plaintext_network = false;
bool		pglc_tls = false;
int			pglc_tls_min_protocol_version = 0;
char	   *pglc_tls_cert_file = NULL;
char	   *pglc_tls_key_file = NULL;
char	   *pglc_tls_ca_file = NULL;

PgLocalCacheSharedState *pglc_shared = NULL;
HTAB	   *pglc_relation_hash = NULL;
PgLocalCacheRelationSlot *pglc_relation_slots = NULL;
static char *pglc_cache_storage = NULL;
int			pglc_worker_slot = -1;

static char *pglc_binary_version = NULL;
static char *pglc_binary_build_id = NULL;
static const struct config_enum_entry pglc_tls_protocol_options[] =
{
	{"TLSv1.2", 12, false},
	{"TLSv1.3", 13, false},
	{NULL, 0, false}
};

#if PG_VERSION_NUM >= 150000
static shmem_request_hook_type previous_shmem_request_hook = NULL;
#endif
static shmem_startup_hook_type previous_shmem_startup_hook = NULL;
static object_access_hook_type previous_object_access_hook = NULL;
bool		pglc_was_preloaded = false;


void		_PG_init(void);

static void pglc_shmem_request(void);
static void pglc_shmem_startup(void);
static void pglc_object_access_hook(ObjectAccessType access, Oid classId,
									Oid objectId, int subId, void *arg);
static void pglc_validate_startup_limits(void);
static Size pglc_cache_entries_per_partition(int partitions);
static int pglc_derive_default_cache_entries(void);
static bool pglc_check_dirty_marker_entries(int *newval, void **extra,
										 GucSource source);
static bool pglc_check_dirty_marker_memory_mb(int *newval, void **extra,
										GucSource source);
static void pglc_resolve_dirty_marker_settings(void);

static void
pglc_define_tls_and_metadata_gucs(void)
{
	DefineCustomBoolVariable("pg_local_cache.enabled",
							 "Enable RESP cache lookups and fills.",
							 NULL,
							 &pglc_enabled,
							 true,
							 PGC_SIGHUP,
							 0,
							 NULL,
							 NULL,
							 NULL);

	DefineCustomBoolVariable("pg_local_cache.allow_plaintext_network",
							 "Allow plaintext RESP on non-loopback IPv4 addresses when TLS is disabled.",
							 NULL,
							 &pglc_allow_plaintext_network,
							 false,
							 PGC_POSTMASTER,
							 0,
							 NULL,
							 NULL,
							 NULL);

	DefineCustomBoolVariable("pg_local_cache.tls",
							 "Enable native TLS for the RESP listener.",
							 NULL,
							 &pglc_tls,
							 false,
							 PGC_POSTMASTER,
							 0,
							 NULL,
							 NULL,
							 NULL);

	DefineCustomStringVariable("pg_local_cache.tls_cert_file",
							   "PEM certificate chain file for native RESP TLS.",
							   NULL,
							   &pglc_tls_cert_file,
							   "",
							   PGC_POSTMASTER,
							   0,
							   NULL,
							   NULL,
							   NULL);

	DefineCustomStringVariable("pg_local_cache.tls_key_file",
							   "PEM private key file for native RESP TLS.",
							   NULL,
							   &pglc_tls_key_file,
							   "",
							   PGC_POSTMASTER,
							   0,
							   NULL,
							   NULL,
							   NULL);

	DefineCustomStringVariable("pg_local_cache.tls_ca_file",
							   "CA file used to require and verify RESP TLS client certificates.",
							   NULL,
							   &pglc_tls_ca_file,
							   "",
							   PGC_POSTMASTER,
							   0,
							   NULL,
							   NULL,
							   NULL);

	DefineCustomEnumVariable("pg_local_cache.tls_min_protocol_version",
							  "Minimum protocol version accepted by the RESP TLS listener.",
							  NULL,
							  &pglc_tls_min_protocol_version,
							  12,
							  pglc_tls_protocol_options,
							  PGC_POSTMASTER,
							  0,
							  NULL,
							  NULL,
							  NULL);

	DefineCustomStringVariable("pg_local_cache.binary_version",
							   "Version compiled into the active pg_local_cache library.",
							   NULL,
							   &pglc_binary_version,
							   PGLC_VERSION,
							   PGC_INTERNAL,
							   GUC_NOT_IN_SAMPLE | GUC_DISALLOW_IN_FILE,
							   NULL,
							   NULL,
							   NULL);

	DefineCustomStringVariable("pg_local_cache.binary_build_id",
							   "Build identifier compiled into the active pg_local_cache library.",
							   NULL,
							   &pglc_binary_build_id,
							   PGLC_BUILD_ID,
							   PGC_INTERNAL,
							   GUC_NOT_IN_SAMPLE | GUC_DISALLOW_IN_FILE,
							   NULL,
							   NULL,
							   NULL);

}

static void
pglc_define_capacity_gucs(int default_cache_entries)
{
	DefineCustomIntVariable("pg_local_cache.port",
							"TCP port for the RESP2 listener; 0 disables it.",
							NULL,
							&pglc_port,
							6380,
							0,
							65535,
							PGC_POSTMASTER,
							0,
							NULL,
							NULL,
							NULL);

	DefineCustomIntVariable("pg_local_cache.workers",
							"Number of RESP background workers.",
							NULL,
							&pglc_worker_count,
							4,
							1,
							PGLC_MAX_WORKERS,
							PGC_POSTMASTER,
							0,
							NULL,
							NULL,
							NULL);

	DefineCustomIntVariable("pg_local_cache.cache_entries",
							"Maximum number of compact shared row-cache descriptors.",
							NULL,
							&pglc_cache_entries,
							default_cache_entries,
							128,
							16777216,
							PGC_POSTMASTER,
							0,
							NULL,
							NULL,
							NULL);

	DefineCustomIntVariable("pg_local_cache.dirty_marker_entries",
							"Maximum shared dirty-key markers; -1 selects an automatic limit.",
							NULL,
							&pglc_dirty_marker_entries,
							-1,
							-1,
							1048576,
							PGC_POSTMASTER,
							0,
							pglc_check_dirty_marker_entries,
							NULL,
							NULL);

	DefineCustomIntVariable("pg_local_cache.dirty_marker_memory_mb",
							"Memory bound for dirty-marker keys; -1 selects an automatic limit.",
							NULL,
							&pglc_dirty_marker_memory_mb,
							-1,
							-1,
							1024,
							PGC_POSTMASTER,
							GUC_UNIT_MB,
							pglc_check_dirty_marker_memory_mb,
							NULL,
							NULL);

	DefineCustomIntVariable("pg_local_cache.lock_partitions",
							"Maximum independent shared cache lock partitions; small caches use fewer.",
							NULL,
							&pglc_lock_partitions,
							64,
							16,
							PGLC_MAX_LOCK_PARTITIONS,
							PGC_POSTMASTER,
							0,
							NULL,
							NULL,
							NULL);

	DefineCustomIntVariable("pg_local_cache.relation_states",
							"Maximum number of shared namespace relation states.",
							NULL,
							&pglc_relation_states,
							1024,
							128,
							8192,
							PGC_POSTMASTER,
							0,
							NULL,
							NULL,
							NULL);

}

static void
pglc_define_timeout_and_limit_gucs(void)
{
	DefineCustomIntVariable("pg_local_cache.max_clients",
							"Global maximum number of concurrent RESP clients.",
							NULL,
							&pglc_max_clients,
							256,
							1,
							4096,
							PGC_POSTMASTER,
							0,
							NULL,
							NULL,
							NULL);

	DefineCustomIntVariable("pg_local_cache.max_clients_per_worker",
							"Preallocated RESP client slots in each worker.",
							NULL,
							&pglc_max_clients_per_worker,
							64,
							1,
							PGLC_MAX_CLIENTS_PER_WORKER,
							PGC_POSTMASTER,
							0,
							NULL,
							NULL,
							NULL);

	DefineCustomIntVariable("pg_local_cache.memory_budget_mb",
							"Hard startup budget for deterministic pg_local_cache shared memory and RESP buffers.",
							NULL,
							&pglc_memory_budget_mb,
							384,
							64,
							8192,
							PGC_POSTMASTER,
							GUC_UNIT_MB,
							NULL,
							NULL,
							NULL);

	DefineCustomIntVariable("pg_local_cache.idle_timeout_ms",
							"Close idle RESP clients after this interval.",
							NULL,
							&pglc_idle_timeout_ms,
							300000,
							1000,
							86400000,
							PGC_POSTMASTER,
							GUC_UNIT_MS,
							NULL,
							NULL,
							NULL);

	DefineCustomIntVariable("pg_local_cache.statement_timeout_ms",
							"Maximum duration of a database operation issued by a RESP worker.",
							NULL,
							&pglc_statement_timeout_ms,
							2000,
							100,
							60000,
							PGC_POSTMASTER,
							GUC_UNIT_MS,
							NULL,
							NULL,
							NULL);

	DefineCustomIntVariable("pg_local_cache.lock_timeout_ms",
							"Maximum lock wait for a database operation issued by a RESP worker.",
							NULL,
							&pglc_lock_timeout_ms,
							250,
							10,
							60000,
							PGC_POSTMASTER,
							GUC_UNIT_MS,
							NULL,
							NULL,
							NULL);

	DefineCustomIntVariable("pg_local_cache.singleflight_wait_ms",
							"Maximum time a RESP MGET waits for another worker loading the same key.",
							NULL,
							&pglc_singleflight_wait_ms,
							25,
							0,
							1000,
							PGC_POSTMASTER,
							GUC_UNIT_MS,
							NULL,
							NULL,
							NULL);

	DefineCustomIntVariable("pg_local_cache.max_pipeline_commands",
							"Maximum RESP commands processed for one client per event-loop turn.",
							NULL,
							&pglc_max_pipeline_commands,
							256,
							1,
							4096,
							PGC_POSTMASTER,
							0,
							NULL,
							NULL,
							NULL);

	DefineCustomIntVariable("pg_local_cache.max_deferred_misses",
							"Maximum relation-locked MGET requests deferred per RESP worker.",
							NULL,
							&pglc_max_deferred_misses,
							PGLC_DEFERRED_MISSES_DEFAULT,
							1,
							PGLC_DEFERRED_MISSES_MAX,
							PGC_POSTMASTER,
							0,
							NULL,
							NULL,
							NULL);

	DefineCustomIntVariable("pg_local_cache.max_dirty_keys",
							"Maximum per-key invalidations collected by one transaction before falling back to relation invalidation.",
							NULL,
							&pglc_max_dirty_keys,
							4096,
							128,
							16384,
							PGC_POSTMASTER,
							0,
							NULL,
							NULL,
							NULL);

}

static void
pglc_define_network_and_auth_gucs(void)
{
	DefineCustomStringVariable("pg_local_cache.bind_address",
							   "IPv4 address for the RESP2 listener.",
							   NULL,
							   &pglc_bind_address,
							   "127.0.0.1",
							   PGC_POSTMASTER,
							   0,
							   NULL,
							   NULL,
							   NULL);

	DefineCustomStringVariable("pg_local_cache.database",
							   "Database served by this pg_local_cache instance.",
							   NULL,
							   &pglc_database,
							   "postgres",
							   PGC_POSTMASTER,
							   0,
							   NULL,
							   NULL,
							   NULL);

	DefineCustomStringVariable("pg_local_cache.role",
							   "Dedicated LOGIN role used by RESP workers.",
							   NULL,
							   &pglc_role,
							   "local_cache_worker",
							   PGC_POSTMASTER,
							   GUC_SUPERUSER_ONLY,
							   NULL,
							   NULL,
							   NULL);

	DefineCustomStringVariable("pg_local_cache.auth_token",
							   "Inline RESP AUTH token for development; prefer auth_token_file.",
							   NULL,
							   &pglc_auth_token,
							   "",
							   PGC_POSTMASTER,
							   GUC_SUPERUSER_ONLY | GUC_NO_SHOW_ALL,
							   NULL,
							   NULL,
							   NULL);

	DefineCustomStringVariable("pg_local_cache.auth_token_file",
							   "PostgreSQL OS-user-owned mode-0400/0600 file containing the RESP AUTH token.",
							   NULL,
							   &pglc_auth_token_file,
							   "",
							   PGC_POSTMASTER,
							   GUC_SUPERUSER_ONLY | GUC_NO_SHOW_ALL,
							   NULL,
							   NULL,
							   NULL);

	DefineCustomBoolVariable("pg_local_cache.allow_superuser",
							 "Allow RESP workers to run as a superuser (development only).",
							 NULL,
							 &pglc_allow_superuser,
							 false,
							 PGC_POSTMASTER,
							 GUC_SUPERUSER_ONLY,
							 NULL,
							 NULL,
							 NULL);
}

#ifdef PGLC_TEST_HOOKS
static void
pglc_define_test_hook_gucs(void)
{
	DefineCustomIntVariable("pg_local_cache.test_dirty_marker_limit",
							"Test-only dirty-marker admission cap; zero disables it.",
							NULL,
							&pglc_test_dirty_marker_limit,
							0,
							0,
							16777216,
							PGC_SIGHUP,
							GUC_SUPERUSER_ONLY,
							NULL,
							NULL,
							NULL);

	DefineCustomIntVariable("pg_local_cache.test_max_dirty_keys",
							"Test-only transaction dirty-key cap; zero uses max_dirty_keys.",
							NULL,
							&pglc_test_max_dirty_keys,
							0,
							0,
							16384,
							PGC_SIGHUP,
							GUC_SUPERUSER_ONLY,
							NULL,
							NULL,
							NULL);

	DefineCustomIntVariable("pg_local_cache.test_occupied_entry_free_head",
							"Test-only cache descriptor free-list corruption injection.",
							NULL,
							&pglc_test_occupied_entry_free_head,
							0,
							0,
							1,
							PGC_SIGHUP,
							GUC_SUPERUSER_ONLY,
							NULL,
							NULL,
							NULL);

	DefineCustomIntVariable("pg_local_cache.test_occupied_marker_free_head",
							"Test-only dirty marker free-list corruption injection.",
							NULL,
							&pglc_test_occupied_marker_free_head,
							0,
							0,
							1,
							PGC_SIGHUP,
							GUC_SUPERUSER_ONLY,
							NULL,
							NULL,
							NULL);
}
#endif

static void
pglc_define_gucs(void)
{
	int			default_cache_entries = pglc_derive_default_cache_entries();

	pglc_cache_entries = default_cache_entries;
	pglc_define_tls_and_metadata_gucs();
	pglc_define_capacity_gucs(default_cache_entries);
	pglc_define_timeout_and_limit_gucs();
	pglc_define_network_and_auth_gucs();
#ifdef PGLC_TEST_HOOKS
	pglc_define_test_hook_gucs();
#endif

#if PG_VERSION_NUM >= 150000
	MarkGUCPrefixReserved("pg_local_cache");
#else
	EmitWarningsOnPlaceholders("pg_local_cache");
#endif
}


void
pglc_partition_lock_acquire(uint32 partition, LWLockMode mode)
{
#ifdef PGLC_TEST_HOOKS
	pglc_test_pause_at("before_partition_acquire");
	if (pglc_test_partition_lock_depth != 0)
		(void) pg_atomic_fetch_add_u64(
			&pglc_shared->test_partition_lock_violations, 1);
#endif
	LWLockAcquire(pglc_shared->partitions[partition].lock, mode);
#ifdef PGLC_TEST_HOOKS
	pglc_test_partition_lock_depth++;
#endif
}

void
pglc_partition_lock_release(uint32 partition)
{
	LWLockRelease(pglc_shared->partitions[partition].lock);
#ifdef PGLC_TEST_HOOKS
	if (pglc_test_partition_lock_depth <= 0)
		(void) pg_atomic_fetch_add_u64(
			&pglc_shared->test_partition_lock_violations, 1);
	else
		pglc_test_partition_lock_depth--;
#endif
}

static bool
pglc_check_dirty_marker_entries(int *newval, void **extra, GucSource source)
{
	(void) extra;
	(void) source;
	return *newval == -1 || (*newval >= 128 && *newval <= 1048576);
}

static bool
pglc_check_dirty_marker_memory_mb(int *newval, void **extra, GucSource source)
{
	(void) extra;
	(void) source;
	return *newval == -1 || (*newval >= 1 && *newval <= 1024);
}

static void
pglc_resolve_dirty_marker_settings(void)
{
	pglc_effective_dirty_marker_entries = pglc_dirty_marker_entries == -1 ?
		Min(16384, Max(1024, pglc_cache_entries / 4)) :
		pglc_dirty_marker_entries;
	pglc_effective_dirty_marker_memory_mb =
		pglc_dirty_marker_memory_mb == -1 ?
		Min(16, Max(1, pglc_memory_budget_mb / 25)) :
		pglc_dirty_marker_memory_mb;
}

void
_PG_init(void)
{
	BackgroundWorker worker;
	int			i;

	pglc_define_gucs();
	RegisterXactCallback(pglc_xact_callback, NULL);
	RegisterSubXactCallback(pglc_subxact_callback, NULL);
	before_shmem_exit(pglc_backend_exit, (Datum) 0);

	if (!process_shared_preload_libraries_in_progress)
		return;

	pglc_was_preloaded = true;
	pglc_resolve_dirty_marker_settings();
	pglc_validate_startup_limits();

#if PG_VERSION_NUM >= 150000
	previous_shmem_request_hook = shmem_request_hook;
	shmem_request_hook = pglc_shmem_request;
#else
	pglc_shmem_request();
#endif
	previous_shmem_startup_hook = shmem_startup_hook;
	shmem_startup_hook = pglc_shmem_startup;
	previous_object_access_hook = object_access_hook;
	object_access_hook = pglc_object_access_hook;

	if (pglc_port == 0)
		return;

	for (i = 0; i < pglc_worker_count; i++)
	{
		memset(&worker, 0, sizeof(worker));
		snprintf(worker.bgw_name, BGW_MAXLEN, "pg_local_cache RESP worker %d", i);
		strlcpy(worker.bgw_type, "pg_local_cache RESP worker", BGW_MAXLEN);
		worker.bgw_flags = BGWORKER_SHMEM_ACCESS |
			BGWORKER_BACKEND_DATABASE_CONNECTION;
		worker.bgw_start_time = BgWorkerStart_RecoveryFinished;
		worker.bgw_restart_time = 1;
		strlcpy(worker.bgw_library_name, "pg_local_cache", BGW_MAXLEN);
		strlcpy(worker.bgw_function_name, "pg_local_cache_worker_main", BGW_MAXLEN);
		worker.bgw_main_arg = Int32GetDatum(i);
		worker.bgw_notify_pid = 0;
		RegisterBackgroundWorker(&worker);
	}
}

typedef struct PgLocalCacheMemoryBreakdown
{
	Size		workers;
	Size		descriptors;
	Size		buckets;
	Size		scratch;
	Size		markers;
	Size		marker_buckets;
	Size		marker_scratch;
	Size		marker_keys;
	Size		marker_key_free_list;
	Size		registry;
	Size		shared_state_and_locks;
	Size		page_descriptors;
	Size		arena;
	Size		layout_overhead;
	Size		total;
} PgLocalCacheMemoryBreakdown;

static Size
pglc_align_append(Size *offset, Size bytes)
{
	Size		start = MAXALIGN(*offset);

	*offset = add_size(start, MAXALIGN(bytes));
	return start;
}

static void *
pglc_storage_take(Size *offset, Size bytes)
{
	Size		start = pglc_align_append(offset, bytes);

	return pglc_cache_storage + start;
}

static uint32
pglc_next_power_of_two(uint32 requested)
{
	uint32		result = 1;

	while (result < requested)
		result <<= 1;
	return result;
}

static uint32
pglc_partition_capacity(uint32 total, uint32 partition, uint32 partitions)
{
	return total / partitions + (partition < total % partitions ? 1U : 0U);
}

static uint32
pglc_index_buckets_for(uint32 capacity)
{
	uint32		minimum = Max(16U, capacity * 2U);

	return pglc_next_power_of_two(minimum);
}

bool
pglc_partition_index_valid(PgLocalCachePartition *partition, bool markers)
{
	PglcCacheIndex *index = markers ? &partition->marker_index :
		&partition->index;
	uint32		capacity = markers ? partition->marker_capacity :
			partition->capacity;

	return pglc_index_valid(index, pglc_index_buckets_for(capacity));
}

int
pglc_cache_partition_count(void)
{
	int			partitions;

	if (pglc_active_lock_partitions != 0)
		return pglc_active_lock_partitions;
	partitions = pglc_lock_partitions;
	while (partitions > 16 &&
		   pglc_cache_entries_per_partition(partitions) < 32)
		partitions >>= 1;
	pglc_active_lock_partitions = partitions;
	return partitions;
}

static Size
pglc_cache_entries_per_partition(int partitions)
{
	return add_size((Size) pglc_cache_entries, (Size) partitions - 1) /
		(Size) partitions;
}

static Size
pglc_cache_storage_fixed_bytes(void)
{
	Size		offset = 0;
	uint32		partitions = (uint32) pglc_cache_partition_count();
	uint32		partition;
	uint32		marker_key_slots = (uint32) Min(
			(Size) pglc_effective_dirty_marker_entries,
			mul_size((Size) pglc_effective_dirty_marker_memory_mb,
					 (Size) 1024 * 1024) /
			PGLC_KEY_MAX);

	for (partition = 0; partition < partitions; partition++)
	{
		uint32		capacity = pglc_partition_capacity(
			(uint32) pglc_cache_entries, partition, partitions);
		uint32		buckets = pglc_index_buckets_for(capacity);
		uint32		marker_capacity = pglc_partition_capacity(
			(uint32) pglc_effective_dirty_marker_entries, partition, partitions);
		uint32		marker_buckets = pglc_index_buckets_for(marker_capacity);
		uint32		key_slots = pglc_partition_capacity(
			marker_key_slots, partition, partitions);

		(void) pglc_align_append(&offset,
								mul_size((Size) capacity,
										 sizeof(PgLocalCacheCacheEntry)));
		(void) pglc_align_append(&offset,
								mul_size((Size) buckets, sizeof(uint32)));
		(void) pglc_align_append(&offset,
								mul_size((Size) buckets, sizeof(uint32)));
		(void) pglc_align_append(&offset,
								mul_size((Size) marker_capacity,
										 sizeof(PgLocalCacheDirtyMarker)));
		(void) pglc_align_append(&offset,
								mul_size((Size) marker_buckets, sizeof(uint32)));
		(void) pglc_align_append(&offset,
								mul_size((Size) marker_buckets, sizeof(uint32)));
		(void) pglc_align_append(&offset,
								mul_size((Size) key_slots, PGLC_KEY_MAX));
		(void) pglc_align_append(&offset,
								mul_size((Size) key_slots, sizeof(uint32)));
	}
	return add_size(offset, MAXALIGN(64));
}

static Size
pglc_common_memory_bytes(void)
{
	Size		size = MAXALIGN(sizeof(PgLocalCacheSharedState));
	int			partitions = pglc_cache_partition_count();

	size = add_size(size,
					hash_estimate_size(pglc_relation_states,
									   sizeof(PgLocalCacheRelationState)));
	size = add_size(size,
					mul_size((Size) pglc_relation_states,
							 sizeof(PgLocalCacheRelationSlot)));
	size = add_size(size,
					mul_size((Size) partitions + 1,
							 sizeof(LWLockPadded)));
	return size;
}

static Size
pglc_cache_storage_bytes(uint32 pages_per_partition)
{
	Size		offset = pglc_cache_storage_fixed_bytes();
	uint32		partitions = (uint32) pglc_cache_partition_count();
	Size		page_count = mul_size((Size) pages_per_partition, partitions);

	(void) pglc_align_append(&offset,
							mul_size(page_count, sizeof(PglcArenaPage)));
	(void) pglc_align_append(&offset,
							mul_size(page_count, PGLC_ARENA_PAGE_SIZE));
	return offset;
}

static uint32
pglc_arena_pages_per_partition(void)
{
	Size		budget = mul_size((Size) pglc_memory_budget_mb,
								(Size) 1024 * 1024);
	Size		non_cache = add_size(pglc_common_memory_bytes(),
								 pglc_worker_memory_bytes());
	Size		fixed;
	Size		per_page = add_size(PGLC_ARENA_PAGE_SIZE,
								MAXALIGN(sizeof(PglcArenaPage)));
	Size		available;
	uint32		pages;

	fixed = add_size(non_cache, pglc_cache_storage_fixed_bytes());
	if (fixed >= budget)
		return 0;
	available = budget - fixed;
	pages = (uint32) (available /
		((Size) pglc_cache_partition_count() * per_page));
	while (pages > 0 &&
		   add_size(non_cache, pglc_cache_storage_bytes(pages)) > budget)
		pages--;
	return pages;
}

static Size
pglc_addin_shmem_bytes(void)
{
	return add_size(MAXALIGN(sizeof(PgLocalCacheSharedState)),
				add_size(hash_estimate_size(pglc_relation_states,
											 sizeof(PgLocalCacheRelationState)),
					add_size(mul_size((Size) pglc_relation_states,
										 sizeof(PgLocalCacheRelationSlot)),
						 pglc_cache_storage_bytes(
							 pglc_arena_pages_per_partition()))));
}

Size
pglc_shared_memory_bytes(void)
{
	return add_size(pglc_addin_shmem_bytes(),
					mul_size((Size) pglc_cache_partition_count() + 1,
							 sizeof(LWLockPadded)));
}

Size
pglc_estimated_memory_bytes(void)
{
	return add_size(pglc_shared_memory_bytes(), pglc_worker_memory_bytes());
}

static void
pglc_memory_breakdown(PgLocalCacheMemoryBreakdown *breakdown)
{
	uint32		partitions = (uint32) pglc_cache_partition_count();
	uint32		pages = pglc_arena_pages_per_partition();
	uint32		marker_key_slots = (uint32) Min(
			(Size) pglc_effective_dirty_marker_entries,
			mul_size((Size) pglc_effective_dirty_marker_memory_mb,
					 (Size) 1024 * 1024) /
			PGLC_KEY_MAX);
	uint32		partition;
	Size		cache_bucket_total = 0;
	Size		marker_bucket_total = 0;
	Size		marker_key_total = 0;
	Size		marker_key_free_total = 0;
	Size		marker_desc_total = 0;

	memset(breakdown, 0, sizeof(*breakdown));
	breakdown->workers = pglc_worker_memory_bytes();
	breakdown->descriptors = mul_size((Size) pglc_cache_entries,
									  sizeof(PgLocalCacheCacheEntry));
	for (partition = 0; partition < partitions; partition++)
	{
		uint32		capacity = pglc_partition_capacity(
			(uint32) pglc_cache_entries, partition, partitions);
		uint32		buckets = pglc_index_buckets_for(capacity);
		uint32		marker_capacity = pglc_partition_capacity(
			(uint32) pglc_effective_dirty_marker_entries, partition, partitions);
		uint32		marker_buckets = pglc_index_buckets_for(marker_capacity);
		uint32		key_slots = pglc_partition_capacity(
			marker_key_slots, partition, partitions);

		cache_bucket_total = add_size(cache_bucket_total,
									  mul_size((Size) buckets, sizeof(uint32)));
		marker_bucket_total = add_size(marker_bucket_total,
									   mul_size((Size) marker_buckets,
											 sizeof(uint32)));
		marker_desc_total = add_size(marker_desc_total,
									  mul_size((Size) marker_capacity,
											 sizeof(PgLocalCacheDirtyMarker)));
		marker_key_total = add_size(marker_key_total,
									 mul_size((Size) key_slots, PGLC_KEY_MAX));
		marker_key_free_total = add_size(marker_key_free_total,
									  mul_size((Size) key_slots, sizeof(uint32)));
	}
	breakdown->buckets = cache_bucket_total;
	breakdown->scratch = cache_bucket_total;
	breakdown->markers = marker_desc_total;
	breakdown->marker_buckets = marker_bucket_total;
	breakdown->marker_scratch = marker_bucket_total;
	breakdown->marker_keys = marker_key_total;
	breakdown->marker_key_free_list = marker_key_free_total;
	breakdown->registry = add_size(
		hash_estimate_size(pglc_relation_states,
						   sizeof(PgLocalCacheRelationState)),
		mul_size((Size) pglc_relation_states,
				 sizeof(PgLocalCacheRelationSlot)));
	breakdown->shared_state_and_locks = add_size(
		MAXALIGN(sizeof(PgLocalCacheSharedState)),
		mul_size((Size) partitions + 1, sizeof(LWLockPadded)));
	breakdown->page_descriptors = mul_size(
		mul_size((Size) pages, partitions), sizeof(PglcArenaPage));
	breakdown->arena = mul_size(mul_size((Size) pages, partitions),
								 PGLC_ARENA_PAGE_SIZE);
	breakdown->total = pglc_estimated_memory_bytes();
	{
		Size		components = 0;

		components = add_size(components, breakdown->workers);
		components = add_size(components, breakdown->descriptors);
		components = add_size(components, breakdown->buckets);
		components = add_size(components, breakdown->scratch);
		components = add_size(components, breakdown->markers);
		components = add_size(components, breakdown->marker_buckets);
		components = add_size(components, breakdown->marker_scratch);
		components = add_size(components, breakdown->marker_keys);
		components = add_size(components, breakdown->marker_key_free_list);
		components = add_size(components, breakdown->registry);
		components = add_size(components, breakdown->shared_state_and_locks);
		components = add_size(components, breakdown->page_descriptors);
		components = add_size(components, breakdown->arena);
		Assert(components <= breakdown->total);
		breakdown->layout_overhead = breakdown->total - components;
	}
}

static int
pglc_derive_default_cache_entries(void)
{
	Size		budget = (Size) 384 * 1024 * 1024;
	uint32		partitions = (uint32) pglc_lock_partitions;
	uint32		minimum_pages = (uint32) (((budget / 2) +
			((Size) partitions * PGLC_ARENA_PAGE_SIZE) - 1) /
			((Size) partitions * PGLC_ARENA_PAGE_SIZE));
	int			best = 128;
	int			candidate;

	for (candidate = 128; candidate <= 16777216; candidate <<= 1)
	{
		int			previous_entries = pglc_cache_entries;
		int			previous_partitions = pglc_active_lock_partitions;
		int			previous_marker_entries =
				pglc_effective_dirty_marker_entries;
		int			previous_marker_memory_mb =
				pglc_effective_dirty_marker_memory_mb;
		Size		need;
		Size		arena_bytes;

		pglc_cache_entries = candidate;
		pglc_active_lock_partitions = 0;
		pglc_resolve_dirty_marker_settings();
		need = add_size(pglc_common_memory_bytes(), pglc_worker_memory_bytes());
		need = add_size(need, pglc_cache_storage_bytes(minimum_pages));
		arena_bytes = mul_size(
			mul_size((Size) minimum_pages, partitions),
			PGLC_ARENA_PAGE_SIZE);
		pglc_cache_entries = previous_entries;
		pglc_active_lock_partitions = previous_partitions;
		pglc_effective_dirty_marker_entries = previous_marker_entries;
		pglc_effective_dirty_marker_memory_mb = previous_marker_memory_mb;
		if (need > budget || arena_bytes < budget / 2)
			break;
		best = candidate;
	}
	return best;
}

static void
pglc_validate_startup_limits(void)
{
	Size		budget_bytes;
	Size		estimated_bytes;
	uint64		client_slots;
	PgLocalCacheMemoryBreakdown breakdown;

	if (pglc_port != 0)
	{
		client_slots = (uint64) pglc_worker_count *
			(uint64) pglc_max_clients_per_worker;
		if ((uint64) pglc_max_clients > client_slots)
			ereport(FATAL,
					(errmsg("pg_local_cache.max_clients exceeds allocated RESP client slots"),
					 errdetail("max_clients is %d, but %d workers x %d slots provides " UINT64_FORMAT " slots.",
							   pglc_max_clients, pglc_worker_count,
							   pglc_max_clients_per_worker, client_slots),
					 errhint("Increase pg_local_cache.workers or pg_local_cache.max_clients_per_worker, or lower pg_local_cache.max_clients.")));
	}
	if (pglc_cache_entries < 128 || pglc_cache_entries > 16777216 ||
		pglc_effective_dirty_marker_entries < 128 ||
		pglc_effective_dirty_marker_memory_mb < 1)
		ereport(FATAL,
				(errmsg("pg_local_cache capacity settings are outside supported bounds")));
	if (pglc_lock_partitions < 16 ||
		pglc_lock_partitions > PGLC_MAX_LOCK_PARTITIONS ||
		(pglc_lock_partitions & (pglc_lock_partitions - 1)) != 0)
		ereport(FATAL,
				(errmsg("pg_local_cache.lock_partitions must be a power of two from 16 through 256")));

	budget_bytes = mul_size((Size) pglc_memory_budget_mb,
							(Size) 1024 * 1024);
	estimated_bytes = pglc_estimated_memory_bytes();
	pglc_memory_breakdown(&breakdown);
	if (estimated_bytes > budget_bytes ||
		pglc_arena_pages_per_partition() == 0)
		ereport(FATAL,
				 (errmsg("pg_local_cache configuration does not fit its memory budget"),
				  errdetail("workers=%zu; descriptors=%zu; buckets=%zu; index scratch=%zu; markers=%zu; marker buckets=%zu; marker scratch=%zu; marker keys=%zu; marker key free list=%zu; registry=%zu; shared state and locks=%zu; page descriptors=%zu; slab arena=%zu; layout alignment=%zu; total=%zu; budget=%zu bytes.",
							breakdown.workers, breakdown.descriptors,
							breakdown.buckets, breakdown.scratch,
							breakdown.markers, breakdown.marker_buckets,
							breakdown.marker_scratch, breakdown.marker_keys,
							breakdown.marker_key_free_list,
							breakdown.registry,
							breakdown.shared_state_and_locks,
							breakdown.page_descriptors, breakdown.arena,
							breakdown.layout_overhead, breakdown.total,
							budget_bytes),
				 errhint("Lower cache_entries, marker limits, workers, or client slots; or raise memory_budget_mb.")));
}

static bool
current_database_matches_pglc_database(void)
{
	char	   *db_name;
	bool		matches;

	if (!OidIsValid(MyDatabaseId) || pglc_database == NULL ||
		pglc_database[0] == '\0')
		return false;
	db_name = get_database_name(MyDatabaseId);
	if (db_name == NULL)
		return false;
	matches = strcmp(db_name, pglc_database) == 0;
	pfree(db_name);
	return matches;
}

static Oid
extension_schema_oid(Oid ext_oid)
{
	HeapTuple	tuple;
	Oid			schema_oid;

	tuple = SearchSysCache1(EXTENSIONOID, ObjectIdGetDatum(ext_oid));
	if (!HeapTupleIsValid(tuple))
		return InvalidOid;
	schema_oid = ((Form_pg_extension) GETSTRUCT(tuple))->extnamespace;
	ReleaseSysCache(tuple);
	return schema_oid;
}

static bool
is_pglc_dropped_object(Oid classId, Oid objectId)
{
	if (!current_database_matches_pglc_database())
		return false;

	if (classId == ExtensionRelationId)
	{
		char	   *ext_name = get_extension_name(objectId);
		bool		match;

		if (ext_name == NULL)
			return false;
		match = strcmp(ext_name, "pg_local_cache") == 0;
		pfree(ext_name);
		return match;
	}

	if (classId == NamespaceRelationId || classId == RelationRelationId)
	{
		Oid			ext_oid = get_extension_oid("pg_local_cache", true);
		Oid			ext_schema;

		if (!OidIsValid(ext_oid))
			return false;
		ext_schema = extension_schema_oid(ext_oid);
		if (!OidIsValid(ext_schema))
			return false;
		if (classId == NamespaceRelationId)
			return objectId == ext_schema;
		if (get_rel_namespace(objectId) == ext_schema)
		{
			char	   *rel_name = get_rel_name(objectId);
			bool		match;

			if (rel_name == NULL)
				return false;
			match = strcmp(rel_name, "mapping") == 0;
			pfree(rel_name);
			return match;
		}
	}

	return false;
}

static void
pglc_object_access_hook(ObjectAccessType access, Oid classId, Oid objectId,
						int subId, void *arg)
{
	if (previous_object_access_hook != NULL)
		previous_object_access_hook(access, classId, objectId, subId, arg);

	if (access != OAT_DROP || subId != 0 || pglc_shared == NULL)
		return;

	if (is_pglc_dropped_object(classId, objectId))
		pglc_collect_database_drop(MyDatabaseId);
}

static void
pglc_shmem_request(void)
{
#if PG_VERSION_NUM >= 150000
	if (previous_shmem_request_hook)
		previous_shmem_request_hook();
#endif

	RequestAddinShmemSpace(pglc_addin_shmem_bytes());
	RequestNamedLWLockTranche("pg_local_cache",
						  pglc_cache_partition_count() + 1);
}

static void
pglc_init_worker_stats_shards(void)
{
	int			worker_index;
	for (worker_index = 0; worker_index < PGLC_MAX_STATS_SHARDS;
		 worker_index++)
	{
		PgLocalCacheWorkerStats *stats =
			&pglc_shared->stats_shards[worker_index];

		pg_atomic_init_u64(&stats->cache_hits, 0);
		pg_atomic_init_u64(&stats->cache_misses, 0);
		pg_atomic_init_u64(&stats->negative_hits, 0);
		pg_atomic_init_u64(&stats->negative_writes, 0);
		pg_atomic_init_u64(&stats->database_reads, 0);
		pg_atomic_init_u64(&stats->client_requests, 0);
		pg_atomic_init_u64(&stats->client_request_errors, 0);
		pg_atomic_init_u64(&stats->client_mget_keys, 0);
		pg_atomic_init_u64(&stats->fast_path_hits, 0);
		pg_atomic_init_u64(&stats->fast_path_fallback_key_form, 0);
		pg_atomic_init_u64(&stats->fast_path_fallback_mapping_shape, 0);
		pg_atomic_init_u64(&stats->fast_path_fallback_multi_key, 0);
		pg_atomic_init_u64(&stats->fast_path_fallback_cache_state, 0);
		pg_atomic_init_u64(&stats->client_sets, 0);
		pg_atomic_init_u64(&stats->client_dels, 0);
		pg_atomic_init_u64(&stats->pass_to_main, 0);
		pg_atomic_init_u64(&stats->database_writes, 0);
		pg_atomic_init_u64(&stats->sql_sets, 0);
		pg_atomic_init_u64(&stats->sql_dels, 0);
		pg_atomic_init_u64(&stats->cache_admission_rejections, 0);
		pg_atomic_init_u64(&stats->invalidations, 0);
		pg_atomic_init_u64(&stats->key_invalidations, 0);
		pg_atomic_init_u64(&stats->table_invalidations, 0);
		pg_atomic_init_u64(&stats->evictions, 0);
		pg_atomic_init_u64(&stats->singleflight_leaders, 0);
		pg_atomic_init_u64(&stats->singleflight_waiters, 0);
		pg_atomic_init_u64(&stats->singleflight_reuses, 0);
		pg_atomic_init_u64(&stats->singleflight_timeouts, 0);
	}
}

static bool
pglc_init_shared_state(int partitions)
{
	int			worker_index;
	int			partition;
	bool		shared_found;

	pglc_shared = ShmemInitStruct("pg_local_cache shared state",
								 sizeof(PgLocalCacheSharedState),
								 &shared_found);
	if (!shared_found)
	{
		memset(pglc_shared, 0, sizeof(PgLocalCacheSharedState));
		pglc_shared->registry_lock =
			&(GetNamedLWLockTranche("pg_local_cache"))[0].lock;
		for (partition = 0; partition < partitions; partition++)
		{
			pglc_shared->partitions[partition].lock =
				&(GetNamedLWLockTranche("pg_local_cache"))[partition + 1].lock;
		}
		pg_atomic_init_u64(&pglc_shared->clock, 0);
		pg_atomic_init_u64(&pglc_shared->relation_incarnation_counter, 0);
		pg_atomic_init_u64(&pglc_shared->global_version, 0);
		pg_atomic_init_u64(&pglc_shared->global_epoch, 0);
		pg_atomic_init_u64(&pglc_shared->global_dirty_writers, 0);
		pg_atomic_init_u64(&pglc_shared->cache_entry_count, 0);
		pg_atomic_init_u64(&pglc_shared->config_generation, 1);
		pg_atomic_init_u64(&pglc_shared->cache_hits, 0);
		pg_atomic_init_u64(&pglc_shared->cache_misses, 0);
		pg_atomic_init_u64(&pglc_shared->negative_hits, 0);
		pg_atomic_init_u64(&pglc_shared->negative_writes, 0);
		pg_atomic_init_u64(&pglc_shared->database_reads, 0);
		pg_atomic_init_u64(&pglc_shared->database_writes, 0);
		pg_atomic_init_u64(&pglc_shared->invalidations, 0);
		pg_atomic_init_u64(&pglc_shared->key_invalidations, 0);
		pg_atomic_init_u64(&pglc_shared->table_invalidations, 0);
		pg_atomic_init_u64(&pglc_shared->evictions, 0);
		pg_atomic_init_u64(&pglc_shared->singleflight_leaders, 0);
		pg_atomic_init_u64(&pglc_shared->singleflight_waiters, 0);
		pg_atomic_init_u64(&pglc_shared->singleflight_reuses, 0);
		pg_atomic_init_u64(&pglc_shared->singleflight_timeouts, 0);
		pg_atomic_init_u64(&pglc_shared->active_clients, 0);
		pg_atomic_init_u64(&pglc_shared->peak_active_clients, 0);
		pg_atomic_init_u64(&pglc_shared->rejected_connections, 0);
		pg_atomic_init_u64(&pglc_shared->tls_handshakes, 0);
		pg_atomic_init_u64(&pglc_shared->tls_handshake_failures, 0);
		pg_atomic_init_u64(&pglc_shared->client_limit_rejections, 0);
		pg_atomic_init_u64(&pglc_shared->authentication_failures, 0);
		pg_atomic_init_u64(&pglc_shared->protocol_errors, 0);
		pg_atomic_init_u64(&pglc_shared->output_backpressure_events, 0);
		pg_atomic_init_u64(&pglc_shared->slow_client_drops, 0);
		pg_atomic_init_u64(&pglc_shared->worker_starts, 0);
		pg_atomic_init_u64(&pglc_shared->active_workers, 0);
		for (worker_index = 0; worker_index < PGLC_MAX_WORKERS;
			 worker_index++)
			pg_atomic_init_u64(
				&pglc_shared->worker_mapping_generations[worker_index], 0);
		pg_atomic_init_u64(&pglc_shared->cache_admission_rejections, 0);
		pg_atomic_init_u64(&pglc_shared->arena_admission_rejections_total, 0);
		pg_atomic_init_u64(&pglc_shared->dirty_marker_entries, 0);
		pg_atomic_init_u64(&pglc_shared->dirty_marker_highwater, 0);
		pg_atomic_init_u64(&pglc_shared->dirty_marker_fallbacks_total, 0);
		pg_atomic_init_u64(&pglc_shared->relation_state_admission_rejections, 0);
		pg_atomic_init_u64(&pglc_shared->dirty_key_limit_fallbacks, 0);
		pg_atomic_init_u64(&pglc_shared->mapping_reload_attempts, 0);
		pg_atomic_init_u64(&pglc_shared->mapping_reload_failures, 0);
		pg_atomic_init_u64(&pglc_shared->mapping_reload_incomplete_retries, 0);
		pg_atomic_init_u64(&pglc_shared->client_connects, 0);
		pg_atomic_init_u64(&pglc_shared->client_disconnects, 0);
		pg_atomic_init_u64(&pglc_shared->client_requests, 0);
		pg_atomic_init_u64(&pglc_shared->client_request_errors, 0);
		pg_atomic_init_u64(&pglc_shared->client_mget_keys, 0);
		pg_atomic_init_u64(&pglc_shared->client_sets, 0);
		pg_atomic_init_u64(&pglc_shared->client_dels, 0);
		pg_atomic_init_u64(&pglc_shared->pass_to_main, 0);
		pg_atomic_init_u64(&pglc_shared->sql_sets, 0);
		pg_atomic_init_u64(&pglc_shared->sql_dels, 0);
#ifdef PGLC_TEST_HOOKS
		SpinLockInit(&pglc_shared->test_pause.lock);
		pglc_shared->test_pause.point = PGLC_TEST_PAUSE_NONE;
		pglc_shared->test_pause.barrier_relation = InvalidOid;
		pglc_shared->test_pause.generation = 0;
		pg_atomic_init_u64(&pglc_shared->test_partition_lock_violations, 0);
#endif
		pglc_init_worker_stats_shards();
	}
	return shared_found;
}

static bool
pglc_init_partition_storage(Size *offset, bool shared_found,
							uint32 pages_per_partition,
							uint32 marker_key_slots, int partitions)
{
	bool		storage_found;
	int			partition;

	pglc_cache_storage = ShmemInitStruct("pg_local_cache cache storage",
										pglc_cache_storage_bytes(pages_per_partition),
										&storage_found);
	if (shared_found != storage_found)
		ereport(FATAL,
				(errmsg("pg_local_cache shared-memory layout is incomplete")));
	for (partition = 0; partition < partitions; partition++)
	{
		PgLocalCachePartition *cache_partition =
			&pglc_shared->partitions[partition];
		uint32		capacity = pglc_partition_capacity(
			(uint32) pglc_cache_entries, (uint32) partition,
			(uint32) partitions);
		uint32		bucket_count = pglc_index_buckets_for(capacity);
		uint32		marker_capacity = pglc_partition_capacity(
			(uint32) pglc_effective_dirty_marker_entries, (uint32) partition,
			(uint32) partitions);
		uint32		marker_bucket_count = pglc_index_buckets_for(marker_capacity);
		uint32		key_capacity = pglc_partition_capacity(
			marker_key_slots, (uint32) partition, (uint32) partitions);
		uint32		entry_index;

		cache_partition->entries = pglc_storage_take(
			offset, mul_size((Size) capacity,
							 sizeof(PgLocalCacheCacheEntry)));
		cache_partition->index.buckets = pglc_storage_take(
			offset, mul_size((Size) bucket_count, sizeof(uint32)));
		cache_partition->index.scratch = pglc_storage_take(
			offset, mul_size((Size) bucket_count, sizeof(uint32)));
		cache_partition->markers = pglc_storage_take(
			offset, mul_size((Size) marker_capacity,
							 sizeof(PgLocalCacheDirtyMarker)));
		cache_partition->marker_index.buckets = pglc_storage_take(
			offset, mul_size((Size) marker_bucket_count, sizeof(uint32)));
		cache_partition->marker_index.scratch = pglc_storage_take(
			offset, mul_size((Size) marker_bucket_count, sizeof(uint32)));
		cache_partition->marker_key_arena = pglc_storage_take(
			offset, mul_size((Size) key_capacity, PGLC_KEY_MAX));
		cache_partition->marker_key_free_next = pglc_storage_take(
			offset, mul_size((Size) key_capacity, sizeof(uint32)));
		cache_partition->capacity = capacity;
		cache_partition->marker_capacity = marker_capacity;
		cache_partition->marker_key_capacity = key_capacity;
		cache_partition->lock =
			&(GetNamedLWLockTranche("pg_local_cache"))[partition + 1].lock;
		if (!storage_found)
		{
			pglc_index_init(&cache_partition->index,
							cache_partition->index.buckets,
							cache_partition->index.scratch, bucket_count);
			pglc_index_init(&cache_partition->marker_index,
							cache_partition->marker_index.buckets,
							cache_partition->marker_index.scratch,
							marker_bucket_count);
			memset(cache_partition->entries, 0,
				   mul_size((Size) capacity, sizeof(PgLocalCacheCacheEntry)));
			for (entry_index = 0; entry_index < capacity; entry_index++)
			{
				cache_partition->entries[entry_index].free_next =
					entry_index + 1 < capacity ? entry_index + 2 : 0;
				pg_atomic_init_u64(
					&cache_partition->entries[entry_index].last_access, 0);
			}
			cache_partition->free_entry_head = capacity > 0 ? 1 : 0;
			memset(cache_partition->markers, 0,
				   mul_size((Size) marker_capacity,
							 sizeof(PgLocalCacheDirtyMarker)));
			for (entry_index = 0; entry_index < marker_capacity; entry_index++)
				cache_partition->markers[entry_index].free_next =
					entry_index + 1 < marker_capacity ? entry_index + 2 : 0;
			cache_partition->marker_free_head = marker_capacity > 0 ? 1 : 0;
			for (entry_index = 0; entry_index < key_capacity; entry_index++)
				cache_partition->marker_key_free_next[entry_index] =
					entry_index + 1 < key_capacity ? entry_index + 2 : 0;
			cache_partition->marker_key_free_head = key_capacity > 0 ? 1 : 0;
			cache_partition->entry_count = 0;
			cache_partition->marker_count = 0;
		}
	}
	return storage_found;
}

static void
pglc_init_partition_arenas(Size *offset, bool storage_found,
						   uint32 pages_per_partition, int partitions)
{
	int			partition;
	PglcArenaPage *all_pages;
	char	   *all_arena_memory;

	(void) pglc_storage_take(offset, MAXALIGN(64));
	all_pages = pglc_storage_take(
		offset, mul_size(mul_size((Size) pages_per_partition,
									  (Size) partitions), sizeof(PglcArenaPage)));
	all_arena_memory = pglc_storage_take(
		offset, mul_size(mul_size((Size) pages_per_partition,
								  (Size) partitions),
						PGLC_ARENA_PAGE_SIZE));
	for (partition = 0; partition < partitions; partition++)
	{
		PgLocalCachePartition *cache_partition =
			&pglc_shared->partitions[partition];
		PglcArenaPage *partition_pages = all_pages +
			(Size) partition * pages_per_partition;
		char	   *partition_memory = all_arena_memory +
			(Size) partition * pages_per_partition * PGLC_ARENA_PAGE_SIZE;

		if (!storage_found &&
			!pglc_arena_init(&cache_partition->arena, partition_memory,
							 partition_pages, pages_per_partition))
			ereport(FATAL,
					(errmsg("pg_local_cache arena exceeds its 32-bit block-reference limit"),
					 errdetail("partition_pages=%u; page_size=%u; partition_capacity_bytes=%llu.",
							   pages_per_partition, PGLC_ARENA_PAGE_SIZE,
							   (unsigned long long) pages_per_partition *
							   PGLC_ARENA_PAGE_SIZE)));
		else
		{
			cache_partition->arena.memory = (uint8 *) partition_memory;
			cache_partition->arena.pages = partition_pages;
			cache_partition->arena.page_count = pages_per_partition;
		}
	}
}

static void
pglc_init_relation_registry(void)
{
	bool		found;
	HASHCTL		control;
	int			partition;

	pglc_relation_slots = ShmemInitStruct("pg_local_cache relation slots",
											 mul_size((Size) pglc_relation_states,
											  sizeof(PgLocalCacheRelationSlot)),
											 &found);
	if (!found)
	{
		memset(pglc_relation_slots, 0,
			   mul_size((Size) pglc_relation_states,
						 sizeof(PgLocalCacheRelationSlot)));
		for (partition = 0; partition < pglc_relation_states; partition++)
		{
			pg_atomic_init_u64(&pglc_relation_slots[partition].generation, 0);
			pg_atomic_init_u64(&pglc_relation_slots[partition].incarnation, 0);
			pg_atomic_init_u64(&pglc_relation_slots[partition].version, 0);
			pg_atomic_init_u64(&pglc_relation_slots[partition].dirty_writers, 0);
		}
	}

	memset(&control, 0, sizeof(control));
	control.keysize = sizeof(PgLocalCacheRelationKey);
	control.entrysize = sizeof(PgLocalCacheRelationState);
	pglc_relation_hash = ShmemInitHash("pg_local_cache relation state",
									  pglc_relation_states,
#if PG_VERSION_NUM < 190000
									  pglc_relation_states,
#endif
									  &control,
									  HASH_ELEM | HASH_BLOBS);
}

static void
pglc_shmem_startup(void)
{
	bool		shared_found;
	bool		storage_found;
	int			partitions = pglc_cache_partition_count();
	uint32		pages_per_partition = pglc_arena_pages_per_partition();
	uint32		marker_key_slots = (uint32) Min(
			(Size) pglc_effective_dirty_marker_entries,
			mul_size((Size) pglc_effective_dirty_marker_memory_mb,
					 (Size) 1024 * 1024) /
			PGLC_KEY_MAX);
	Size		offset = 0;

	if (previous_shmem_startup_hook)
		previous_shmem_startup_hook();

	LWLockAcquire(AddinShmemInitLock, LW_EXCLUSIVE);
	shared_found = pglc_init_shared_state(partitions);
	storage_found = pglc_init_partition_storage(&offset, shared_found,
											   pages_per_partition,
											   marker_key_slots, partitions);
	pglc_init_partition_arenas(&offset, storage_found, pages_per_partition,
						partitions);
	pglc_init_relation_registry();
	LWLockRelease(AddinShmemInitLock);
}
