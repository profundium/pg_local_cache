/* SPDX-License-Identifier: MIT */
#ifndef PGLC_WORKER_INTERNAL_H
#define PGLC_WORKER_INTERNAL_H

#include <sys/types.h>

#ifdef USE_OPENSSL
#include <openssl/ssl.h>
#endif

#include "utils/jsonb.h"
#include "utils/timestamp.h"

#include "pg_local_cache.h"
#include "resp.h"

#if defined(PGLC_TEST_HOOKS)
extern void *pglc_test_count_palloc(Size size);
extern void pglc_test_begin_request_palloc_count(void);
extern uint64 pglc_test_end_request_palloc_count(bool complete_request);

#if !defined(PGLC_NO_PALLOC_WRAPPER)
#undef palloc
#define palloc(size) pglc_test_count_palloc(size)
#endif
#endif

#define PGLC_OUTPUT_BATCH_BYTES (16 * 1024)
#define PGLC_OUTPUT_BUFFER_MAX \
	(PGLC_RESPONSE_MAX + PGLC_OUTPUT_BATCH_BYTES)
#define PGLC_READY_CLIENTS_PER_TURN 8
#define PGLC_AUTH_TOKEN_FILE_MAX 256
#define PGLC_TLS_READ_MAX 8192
#define PGLC_MAX_LOAD_RETRIES 3
#define PGLC_DEFERRED_REQUEST_BYTES_MAX (512 * 1024)
#define PGLC_DEFERRED_RETRIES_PER_TURN 8
#define PGLC_HANDSHAKE_TIMEOUT_MS 10000
#define PGLC_AUTH_TIMEOUT_MS 10000

typedef struct PgLocalCacheDeferredMiss PgLocalCacheDeferredMiss;

typedef struct PgLocalCacheClient
{
	int			fd;
	bool		authenticated;
	bool		close_after_flush;
	bool		input_ready;
	bool		read_activity_pending;
	bool		output_ready;
	bool		output_backpressure_reported;
	bool		input_eof;
	bool		peer_hung_up;
	uint8		authentication_failures;
	Size		input_start;
	Size		used;
	Size		output_used;
	Size		output_sent;
	PgLocalCacheDeferredMiss *deferred_miss;
	TimestampTz deferred_deadline;
	bool		deferred_deadline_expired;
	bool		retrying_deferred_miss;
#ifdef PGLC_TEST_HOOKS
	uint64		test_last_request_palloc_count;
#endif
	TimestampTz last_activity;
	TimestampTz connected_at;
#ifdef USE_OPENSSL
	SSL		   *ssl;
	bool		tls_ready;
	bool		tls_skip_shutdown;
	bool		tls_handshake_failure_counted;
	TimestampTz tls_accepted_at;
	/* Handshake wait is separate; SSL_read and SSL_write waits never alias. */
	int			tls_handshake_wait;
	int			tls_read_wait;
	int			tls_write_wait;
	Size		tls_write_retry_offset;
	Size		tls_write_retry_length;
#endif
	char	   *input;
	char	   *output;
} PgLocalCacheClient;

struct PgLocalCacheDeferredMiss
{
	PgLocalCacheDeferredMiss *next;
	PgLocalCacheClient *client;
	Size		request_offset;
	Size		request_length;
	TimestampTz deadline;
	uint64		mapping_generation;
	bool		is_get;
};

typedef enum PgLocalCacheDeferredResult
{
	PGLC_DEFERRED_QUEUED,
	PGLC_DEFERRED_QUEUE_FULL,
	PGLC_DEFERRED_EXPIRED
} PgLocalCacheDeferredResult;


extern MemoryContext mapping_context;
extern MemoryContext reload_context;
extern MemoryContext command_context;
extern PgLocalCacheMapping *worker_mappings;
extern int	worker_mapping_count;
extern uint64 worker_mapping_generation;
extern int	worker_slot;
extern char *worker_auth_token;
extern uint64 worker_client_reservations;
extern int	deferred_misses_count;
extern uint64 deferred_misses_total;
extern uint64 deferred_timeouts_total;
extern uint64 deferred_rejections_total;
#ifdef USE_OPENSSL
extern SSL_CTX *worker_ssl_ctx;
#endif

/* Worker lifecycle & network setup (pg_local_cache_worker.c) */
extern void worker_process_config_reload(void);

/* Network I/O loop & deferred miss queue (worker_io.c) */
extern void run_server(int listener);
extern PgLocalCacheDeferredResult enqueue_deferred_miss(
	PgLocalCacheClient *client, Size request_length, TimestampTz deadline,
	bool is_get);

/* Command execution, fast path & SPI (worker_cmd.c) */
extern char *execute_command(PgLocalCacheClient *client,
							 PgLocalCacheRespArg *args, int argc,
							 Size request_length,
							 Size *response_length, bool *close_after);
extern bool canonicalize_key(PgLocalCacheMapping *mapping, const char *raw_key,
							 Datum *key_values, char **canonical,
							 char **error);
extern bool try_fast_read_hit(PgLocalCacheClient *client,
							  PgLocalCacheRespArg *args, int argc);
extern void abort_spi_transaction(MemoryContext caller_context);
extern MemoryContext begin_spi_transaction(int statement_timeout_ms);
extern void commit_spi_transaction(MemoryContext caller_context);

/* Mapping reload (worker_mappings.c) */
extern void maybe_reload_mappings(void);
extern void set_worker_mapping_generation(uint64 generation);
extern void set_worker_mappings_incomplete(bool incomplete);

#endif
