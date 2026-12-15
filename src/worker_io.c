/* SPDX-License-Identifier: MIT */
#include "postgres.h"

#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#ifdef USE_OPENSSL
#include <openssl/err.h>
#include <openssl/ssl.h>
#endif

#include "miscadmin.h"
#include "postmaster/interrupt.h"
#include "storage/ipc.h"
#include "storage/latch.h"
#include "utils/memutils.h"
#include "utils/timestamp.h"
#include "utils/wait_event.h"

#include "pglc_worker_internal.h"

static TimestampTz worker_turn_timestamp = 0;
static PgLocalCacheDeferredMiss *deferred_misses_head = NULL;
static PgLocalCacheDeferredMiss *deferred_misses_tail = NULL;
int			deferred_misses_count = 0;
static Size deferred_misses_bytes = 0;
uint64		deferred_misses_total = 0;
uint64		deferred_timeouts_total = 0;
uint64		deferred_rejections_total = 0;

static void close_client(PgLocalCacheClient *client);

static int
poll_timeout_until(int current_timeout, TimestampTz now, TimestampTz deadline)
{
	int64		remaining_us = deadline - now;
	int64		remaining_ms;

	if (remaining_us <= 0)
		return 0;
	remaining_ms = (remaining_us + 999) / 1000;
	return Min(current_timeout, (int) Min(remaining_ms, INT_MAX));
}

static TimestampTz
auth_deadline_for(const PgLocalCacheClient *client)
{
	int			timeout_ms = Min(pglc_idle_timeout_ms, PGLC_AUTH_TIMEOUT_MS);

	return client->connected_at + (int64) timeout_ms * 1000;
}
static void compact_client_input(PgLocalCacheClient *client);
static void record_client_output_backpressure(PgLocalCacheClient *client);
static bool flush_client_output(PgLocalCacheClient *client);
static void flush_ready_client_outputs(PgLocalCacheClient *clients,
									   int client_slots);
static void refresh_client_read_activity(PgLocalCacheClient *clients,
										 int client_slots);
static bool queue_response(PgLocalCacheClient *client,
						   const char *response, Size response_length,
						   bool close_after);
static bool process_client(PgLocalCacheClient *client,
						   bool retry_tls_read);
static void retry_deferred_misses(void);
static int	deferred_miss_poll_timeout(int current_timeout);
static void remove_deferred_miss(PgLocalCacheClient *client);
#ifdef USE_OPENSSL
static bool drive_tls_handshake(PgLocalCacheClient *client);
static bool client_has_tls_input(PgLocalCacheClient *client);
static void count_tls_handshake_failure(PgLocalCacheClient *client);
#endif
static ssize_t client_recv(PgLocalCacheClient *client, void *buffer,
						   Size length);
static ssize_t client_send(PgLocalCacheClient *client, const void *buffer,
						   Size length);

static ssize_t
client_recv(PgLocalCacheClient *client, void *buffer, Size length)
{
#ifdef USE_OPENSSL
	if (client->ssl != NULL)
	{
		int			result;
		int			ssl_error;
		int			read_length;

		Assert(length <= INT_MAX);
		Assert(client->tls_read_wait == 0 ||
			   client->tls_read_wait == POLLIN ||
			   client->tls_read_wait == POLLOUT);
		read_length = length > PGLC_TLS_READ_MAX ?
			PGLC_TLS_READ_MAX : (int) length;
		ERR_clear_error();
		result = SSL_read(client->ssl, buffer, read_length);
		ssl_error = SSL_get_error(client->ssl, result);
		if (result > 0)
		{
			client->tls_read_wait = 0;
			return result;
		}
		if (ssl_error == SSL_ERROR_WANT_READ ||
			ssl_error == SSL_ERROR_WANT_WRITE)
		{
			client->tls_read_wait = ssl_error == SSL_ERROR_WANT_WRITE ?
				POLLOUT : POLLIN;
			errno = EAGAIN;
			return -1;
		}
		if (ssl_error == SSL_ERROR_ZERO_RETURN)
		{
			client->tls_read_wait = 0;
			return 0;
		}
		client->tls_skip_shutdown = true;
		errno = ECONNRESET;
		return -1;
	}
#endif
	return recv(client->fd, buffer, length, 0);
}

static ssize_t
client_send(PgLocalCacheClient *client, const void *buffer, Size length)
{
#ifdef USE_OPENSSL
	if (client->ssl != NULL)
	{
		int			result;
		int			ssl_error;

		Assert(length <= INT_MAX);
		Assert(client->tls_write_wait == 0 ||
			   client->tls_write_wait == POLLIN ||
			   client->tls_write_wait == POLLOUT);
		if (client->tls_write_wait != 0)
		{
			Assert(buffer == client->output + client->tls_write_retry_offset);
			Assert(length == client->tls_write_retry_length);
		}
		ERR_clear_error();
		result = SSL_write(client->ssl, buffer, (int) length);
		ssl_error = SSL_get_error(client->ssl, result);
		if (result > 0)
		{
			client->tls_write_wait = 0;
			client->tls_write_retry_length = 0;
			return result;
		}
		if (ssl_error == SSL_ERROR_WANT_READ ||
			ssl_error == SSL_ERROR_WANT_WRITE)
		{
			client->tls_write_wait = ssl_error == SSL_ERROR_WANT_WRITE ?
				POLLOUT : POLLIN;
			client->tls_write_retry_offset =
				(Size) ((const char *) buffer - client->output);
			client->tls_write_retry_length = length;
			errno = EAGAIN;
			return -1;
		}
		client->tls_skip_shutdown = true;
		errno = ECONNRESET;
		return -1;
	}
#endif
	{
		int			flags = 0;

#ifdef MSG_DONTWAIT
		flags |= MSG_DONTWAIT;
#endif
#ifdef MSG_NOSIGNAL
		flags |= MSG_NOSIGNAL;
#endif
		return send(client->fd, buffer, length, flags);
	}
}

#ifdef USE_OPENSSL
static bool
client_has_tls_input(PgLocalCacheClient *client)
{
	return client->ssl != NULL && client->tls_ready &&
		client->tls_read_wait == 0 && client->tls_write_wait == 0 &&
		client->used < PGLC_REQUEST_MAX && !client->input_eof &&
		SSL_pending(client->ssl) > 0;
}

static TimestampTz
tls_handshake_deadline(PgLocalCacheClient *client)
{
	int			timeout_ms = Min(pglc_idle_timeout_ms, PGLC_HANDSHAKE_TIMEOUT_MS);

	Assert(client->ssl != NULL && !client->tls_ready);
	return client->tls_accepted_at + (int64) timeout_ms * 1000;
}

static void
count_tls_handshake_failure(PgLocalCacheClient *client)
{
	if (client->ssl == NULL || client->tls_ready ||
		client->tls_handshake_failure_counted)
		return;
	client->tls_handshake_failure_counted = true;
	pg_atomic_fetch_add_u64(&pglc_shared->tls_handshake_failures, 1);
	ereport(DEBUG1,
			(errmsg("pg_local_cache TLS handshake failed or timed out")));
}

static bool
drive_tls_handshake(PgLocalCacheClient *client)
{
	int			result;
	int			ssl_error;

	Assert(client->ssl != NULL && !client->tls_ready);
	Assert(client->tls_handshake_wait == 0 ||
		   client->tls_handshake_wait == POLLIN ||
		   client->tls_handshake_wait == POLLOUT);
	if (GetCurrentTimestamp() > tls_handshake_deadline(client))
	{
		client->tls_skip_shutdown = true;
		count_tls_handshake_failure(client);
		return false;
	}
	ERR_clear_error();
	result = SSL_do_handshake(client->ssl);
	ssl_error = SSL_get_error(client->ssl, result);
	if (result == 1)
	{
		TimestampTz handshake_completed_at = GetCurrentTimestamp();

		if (handshake_completed_at > tls_handshake_deadline(client))
		{
			client->tls_skip_shutdown = true;
			count_tls_handshake_failure(client);
			return false;
		}
		client->tls_ready = true;
		client->tls_handshake_wait = 0;
		/* Probe once for application data buffered with the handshake. */
		client->input_ready = true;
		client->connected_at = handshake_completed_at;
		client->last_activity = handshake_completed_at;
		pg_atomic_fetch_add_u64(&pglc_shared->tls_handshakes, 1);
		return true;
	}
	if (ssl_error == SSL_ERROR_WANT_READ ||
		ssl_error == SSL_ERROR_WANT_WRITE)
	{
		client->tls_handshake_wait = ssl_error == SSL_ERROR_WANT_WRITE ?
			POLLOUT : POLLIN;
		return true;
	}
	client->tls_skip_shutdown = true;
	count_tls_handshake_failure(client);
	return false;
}
#endif

void
run_server(int listener)
{
	PgLocalCacheClient *clients;
	struct pollfd *poll_fds;
	int		   *poll_to_client;
	int			client_slots = pglc_max_clients_per_worker;
	int			next_ready_client = 0;
	int			i;

	/*
	 * Each client owns a bounded 64 KiB request buffer.  Keep the client
	 * array out of the background worker's small process stack.
	 */
	clients = MemoryContextAllocZero(TopMemoryContext,
									 sizeof(PgLocalCacheClient) *
									 client_slots);
	poll_fds = MemoryContextAlloc(TopMemoryContext,
								  sizeof(struct pollfd) * (client_slots + 1));
	poll_to_client = MemoryContextAlloc(TopMemoryContext,
									   sizeof(int) * (client_slots + 1));
	for (i = 0; i < client_slots; i++)
		clients[i].fd = -1;

	for (;;)
	{
		bool		have_buffered_ready = false;
		int			poll_timeout = 250;
		int			poll_count = 1;
		int			poll_result;
		int			ready_clients_processed = 0;
		int			ready_scan_start = next_ready_client;
		int			latch_result;
		int			step;
		TimestampTz now = GetCurrentTimestamp();

		worker_turn_timestamp = now;

		worker_process_config_reload();
		maybe_reload_mappings();
		retry_deferred_misses();
		poll_timeout = deferred_miss_poll_timeout(poll_timeout);

		/*
		 * A fairness yield leaves complete requests in the client buffer.  Give
		 * a bounded round-robin set of runnable clients one turn before waiting
		 * for more socket events; TCP does not generate another POLLIN edge for
		 * bytes which are already in userspace.
		 */
		for (step = 0; step < client_slots; step++)
		{
			int			client_index =
				(ready_scan_start + step) % client_slots;
			PgLocalCacheClient *client = &clients[client_index];
#ifdef USE_OPENSSL
			bool		buffered_tls_input = client_has_tls_input(client);
#else
			bool		buffered_tls_input = false;
#endif

			if (client->fd < 0 ||
				(!client->input_ready && !buffered_tls_input) ||
				client->output_sent < client->output_used)
				continue;
#ifdef USE_OPENSSL
			Assert(client->tls_handshake_wait == 0 ||
				   client->tls_handshake_wait == POLLIN ||
				   client->tls_handshake_wait == POLLOUT);
			Assert(client->tls_read_wait == 0 ||
				   client->tls_read_wait == POLLIN ||
				   client->tls_read_wait == POLLOUT);
			Assert(client->tls_write_wait == 0 ||
				   client->tls_write_wait == POLLIN ||
				   client->tls_write_wait == POLLOUT);
			if (client->tls_handshake_wait != 0 ||
				client->tls_write_wait != 0 ||
				(client->tls_read_wait != 0 && !client->input_ready))
				continue;
#endif
			client->input_ready = false;
			if (!process_client(client, false))
				close_client(client);
			next_ready_client =
				(client_index + 1) % client_slots;
			if (++ready_clients_processed >= PGLC_READY_CLIENTS_PER_TURN)
				break;
		}
		if (ready_clients_processed == 0)
			next_ready_client =
				(next_ready_client + 1) % client_slots;
		refresh_client_read_activity(clients, client_slots);
		flush_ready_client_outputs(clients, client_slots);

		poll_fds[0].fd = listener;
		poll_fds[0].events = POLLIN;
		poll_fds[0].revents = 0;
		poll_to_client[0] = -1;

		for (i = 0; i < client_slots; i++)
		{
			if (clients[i].fd >= 0)
			{
#ifdef USE_OPENSSL
				if (clients[i].ssl != NULL && !clients[i].tls_ready)
				{
					TimestampTz deadline =
						tls_handshake_deadline(&clients[i]);

					if (now > deadline)
					{
						clients[i].tls_skip_shutdown = true;
						count_tls_handshake_failure(&clients[i]);
						close_client(&clients[i]);
						continue;
					}
					poll_timeout = poll_timeout_until(poll_timeout, now,
													  deadline);
				}
				else
#endif
				if (!clients[i].authenticated)
				{
					TimestampTz auth_deadline = auth_deadline_for(&clients[i]);

					if (now > auth_deadline)
					{
						close_client(&clients[i]);
						continue;
					}
					poll_timeout = poll_timeout_until(poll_timeout, now,
													  auth_deadline);
				}
				else if (TimestampDifferenceExceeds(clients[i].last_activity,
										  now,
										  pglc_idle_timeout_ms))
				{
					if (clients[i].output_sent < clients[i].output_used)
						pg_atomic_fetch_add_u64(
							&pglc_shared->slow_client_drops, 1);
					close_client(&clients[i]);
					continue;
				}
				poll_fds[poll_count].fd = clients[i].fd;
#ifdef USE_OPENSSL
				if (clients[i].ssl != NULL)
				{
					poll_fds[poll_count].events = 0;
					Assert(clients[i].tls_read_wait == 0 ||
						   clients[i].tls_read_wait == POLLIN ||
						   clients[i].tls_read_wait == POLLOUT);
					Assert(clients[i].tls_write_wait == 0 ||
						   clients[i].tls_write_wait == POLLIN ||
						   clients[i].tls_write_wait == POLLOUT);
					if (!clients[i].tls_ready)
						poll_fds[poll_count].events =
							clients[i].tls_handshake_wait != 0 ?
							clients[i].tls_handshake_wait : POLLIN;
					else
					{
						if (clients[i].output_sent < clients[i].output_used &&
							clients[i].tls_write_wait == 0)
							poll_fds[poll_count].events |= POLLOUT;
						poll_fds[poll_count].events |=
							clients[i].tls_write_wait |
							clients[i].tls_read_wait;
						if (clients[i].tls_read_wait == 0 &&
							clients[i].output_sent == clients[i].output_used &&
							clients[i].used < PGLC_REQUEST_MAX &&
							!clients[i].input_eof)
							poll_fds[poll_count].events |= POLLIN;
					}
				}
				else
#endif
				poll_fds[poll_count].events =
					(clients[i].output_sent < clients[i].output_used) ?
					POLLOUT :
					(clients[i].used < PGLC_REQUEST_MAX &&
					 !clients[i].input_eof ? POLLIN : 0);
				if ((clients[i].input_ready
#ifdef USE_OPENSSL
					 || client_has_tls_input(&clients[i])
#endif
					) &&
					clients[i].output_sent == clients[i].output_used)
				{
#ifdef USE_OPENSSL
					if (clients[i].tls_handshake_wait == 0 &&
						clients[i].tls_write_wait == 0 &&
						(clients[i].tls_read_wait == 0 ||
						 clients[i].input_ready))
#endif
						have_buffered_ready = true;
				}
				if (poll_fds[poll_count].events == 0)
					continue;
				poll_fds[poll_count].revents = 0;
				poll_to_client[poll_count] = i;
				poll_count++;
			}
		}

		poll_result = poll(poll_fds, poll_count,
						   have_buffered_ready ? 0 : poll_timeout);
		if (poll_result < 0 && errno != EINTR)
			ereport(LOG,
					(errcode_for_socket_access(),
					 errmsg("pg_local_cache poll failed: %m")));

#ifdef USE_POSTMASTER_DEATH_SIGNAL
		if (poll_result <= 0)
#endif
		{
			latch_result = WaitLatch(MyLatch,
								 WL_LATCH_SET | WL_TIMEOUT |
								 WL_POSTMASTER_DEATH,
								 0,
								 PG_WAIT_EXTENSION);
			ResetLatch(MyLatch);
			if (latch_result & WL_POSTMASTER_DEATH)
				proc_exit(1);
		}
#ifdef USE_POSTMASTER_DEATH_SIGNAL
		else if (!PostmasterIsAlive())
			proc_exit(1);
#endif
		CHECK_FOR_INTERRUPTS();

		if (poll_result <= 0)
			continue;
		worker_turn_timestamp = GetCurrentTimestamp();

		if (poll_fds[0].revents & POLLIN)
		{
			int			accepted = 0;

			while (accepted++ < 32)
			{
				int			client_fd;
				int			slot = -1;
				int			flags;
				int			enabled = 1;
				TimestampTz accepted_at;
#ifdef USE_OPENSSL
				SSL		   *ssl = NULL;
#endif

				client_fd = accept(listener, NULL, NULL);
				if (client_fd < 0)
				{
					if (errno == EAGAIN || errno == EWOULDBLOCK)
						break;
					if (errno == EINTR)
						continue;
					ereport(LOG,
							(errcode_for_socket_access(),
							 errmsg("pg_local_cache accept failed: %m")));
					break;
				}
				accepted_at = worker_turn_timestamp;

				for (i = 0; i < client_slots; i++)
				{
					if (clients[i].fd < 0)
					{
						slot = i;
						break;
					}
				}
				if (slot < 0)
				{
					pglc_note_client_limit_rejection();
					close(client_fd);
					continue;
				}
				if (!pglc_try_reserve_client())
				{
					close(client_fd);
					continue;
				}
				worker_client_reservations++;

				flags = fcntl(client_fd, F_GETFL, 0);
				if (flags < 0 ||
					fcntl(client_fd, F_SETFL, flags | O_NONBLOCK) < 0)
				{
					pg_atomic_fetch_add_u64(
						&pglc_shared->rejected_connections, 1);
					pglc_release_clients(1);
					worker_client_reservations--;
					close(client_fd);
					continue;
				}
				if (setsockopt(client_fd, IPPROTO_TCP, TCP_NODELAY,
							   &enabled, sizeof(enabled)) < 0 ||
					setsockopt(client_fd, SOL_SOCKET, SO_KEEPALIVE,
							   &enabled, sizeof(enabled)) < 0)
				{
					pg_atomic_fetch_add_u64(
						&pglc_shared->rejected_connections, 1);
					pglc_release_clients(1);
					worker_client_reservations--;
					close(client_fd);
					continue;
				}
#ifdef USE_OPENSSL
				if (pglc_tls)
				{
					ERR_clear_error();
					ssl = SSL_new(worker_ssl_ctx);
					if (ssl == NULL || SSL_set_fd(ssl, client_fd) != 1)
					{
						if (ssl != NULL)
							SSL_free(ssl);
						pg_atomic_fetch_add_u64(
							&pglc_shared->rejected_connections, 1);
						pglc_release_clients(1);
						worker_client_reservations--;
						close(client_fd);
						continue;
					}
					SSL_set_accept_state(ssl);
					SSL_set_mode(ssl, SSL_MODE_ENABLE_PARTIAL_WRITE);
				}
#endif

				clients[slot].input = MemoryContextAlloc(
					TopMemoryContext, PGLC_REQUEST_MAX);
				clients[slot].output = MemoryContextAlloc(
					TopMemoryContext, PGLC_OUTPUT_BUFFER_MAX);
				clients[slot].fd = client_fd;
				clients[slot].input_start = 0;
				clients[slot].used = 0;
				clients[slot].output_used = 0;
				clients[slot].output_sent = 0;
				clients[slot].close_after_flush = false;
				clients[slot].input_ready = false;
				clients[slot].read_activity_pending = false;
				clients[slot].output_ready = false;
				clients[slot].output_backpressure_reported = false;
				clients[slot].input_eof = false;
				clients[slot].peer_hung_up = false;
				clients[slot].authentication_failures = 0;
				clients[slot].connected_at = accepted_at;
#ifdef USE_OPENSSL
				clients[slot].last_activity = ssl == NULL ? accepted_at : 0;
				clients[slot].ssl = ssl;
				clients[slot].tls_ready = ssl == NULL;
				clients[slot].tls_accepted_at = ssl != NULL ?
					accepted_at : 0;
				clients[slot].tls_skip_shutdown = false;
				clients[slot].tls_handshake_failure_counted = false;
				clients[slot].tls_handshake_wait =
					ssl == NULL ? 0 : POLLIN;
				clients[slot].tls_read_wait = 0;
				clients[slot].tls_write_wait = 0;
				clients[slot].tls_write_retry_offset = 0;
				clients[slot].tls_write_retry_length = 0;
#else
				clients[slot].last_activity = accepted_at;
#endif
				clients[slot].authenticated =
					worker_auth_token == NULL || worker_auth_token[0] == '\0';
#ifdef PGLC_TEST_HOOKS
				clients[slot].test_last_request_palloc_count = 0;
#endif
				pg_atomic_fetch_add_u64(&pglc_shared->client_connects, 1);
			}
		}

		for (i = 1; i < poll_count; i++)
		{
			int			client_index = poll_to_client[i];

			if (client_index < 0 || clients[client_index].fd < 0)
				continue;
			if (poll_fds[i].revents & (POLLERR | POLLNVAL))
			{
#ifdef USE_OPENSSL
				clients[client_index].tls_skip_shutdown = true;
#endif
				close_client(&clients[client_index]);
				continue;
			}
#ifdef USE_OPENSSL
			if (clients[client_index].ssl != NULL)
			{
				short		revents = poll_fds[i].revents;
				bool		operation_ok = true;
				bool		read_retry_ready;
				bool		write_retry_ready;

				Assert(clients[client_index].tls_read_wait == 0 ||
					   clients[client_index].tls_read_wait == POLLIN ||
					   clients[client_index].tls_read_wait == POLLOUT);
				Assert(clients[client_index].tls_write_wait == 0 ||
					   clients[client_index].tls_write_wait == POLLIN ||
					   clients[client_index].tls_write_wait == POLLOUT);
				if (!clients[client_index].tls_ready)
				{
					short		required_event =
						clients[client_index].tls_handshake_wait != 0 ?
						clients[client_index].tls_handshake_wait : POLLIN;

					if (revents & (required_event | POLLHUP))
						operation_ok =
							drive_tls_handshake(&clients[client_index]);
					if (!operation_ok || (revents & POLLHUP))
					{
						clients[client_index].tls_skip_shutdown = true;
						close_client(&clients[client_index]);
					}
					continue;
				}

				read_retry_ready =
					clients[client_index].tls_read_wait != 0 &&
					(revents & clients[client_index].tls_read_wait) != 0;
				write_retry_ready =
					clients[client_index].tls_write_wait != 0 &&
					(revents & clients[client_index].tls_write_wait) != 0;
				if (write_retry_ready)
				{
					operation_ok = flush_client_output(&clients[client_index]);
					if (operation_ok && clients[client_index].close_after_flush &&
						clients[client_index].output_sent ==
						clients[client_index].output_used)
						operation_ok = false;
					if (operation_ok &&
						clients[client_index].output_sent ==
						clients[client_index].output_used &&
						(clients[client_index].input_start <
						 clients[client_index].used ||
						 clients[client_index].input_eof))
						clients[client_index].input_ready = true;
				}
				if (operation_ok && read_retry_ready &&
					clients[client_index].fd >= 0)
					operation_ok =
						process_client(&clients[client_index], true);
				if (!operation_ok)
				{
					close_client(&clients[client_index]);
					continue;
				}
				if (clients[client_index].fd < 0)
					continue;

				if (clients[client_index].output_sent <
					clients[client_index].output_used &&
					clients[client_index].tls_write_wait == 0 &&
					(revents & POLLOUT))
				{
					if (!flush_client_output(&clients[client_index]) ||
						(clients[client_index].close_after_flush &&
						 clients[client_index].output_sent ==
						 clients[client_index].output_used))
					{
						close_client(&clients[client_index]);
						continue;
					}
					if (clients[client_index].output_sent ==
						clients[client_index].output_used &&
						(clients[client_index].input_start <
						 clients[client_index].used ||
						 clients[client_index].input_eof))
						clients[client_index].input_ready = true;
				}
				if (clients[client_index].fd >= 0 &&
					clients[client_index].output_sent ==
					clients[client_index].output_used &&
					clients[client_index].tls_read_wait == 0 &&
					(revents & POLLIN))
				{
					if (!process_client(&clients[client_index], false))
						close_client(&clients[client_index]);
				}
				if (clients[client_index].fd < 0)
					continue;
				if (revents & POLLHUP)
				{
					if (clients[client_index].tls_read_wait != 0 ||
						clients[client_index].tls_write_wait != 0 ||
						clients[client_index].output_sent <
						clients[client_index].output_used)
					{
						clients[client_index].tls_skip_shutdown = true;
						close_client(&clients[client_index]);
						continue;
					}
					if (!(revents & POLLIN))
					{
						if (!process_client(&clients[client_index], false))
						{
							close_client(&clients[client_index]);
							continue;
						}
						if (clients[client_index].fd < 0)
							continue;
					}
					if (clients[client_index].tls_read_wait != 0 ||
						clients[client_index].tls_write_wait != 0 ||
						clients[client_index].output_sent <
						clients[client_index].output_used)
					{
						clients[client_index].tls_skip_shutdown = true;
						close_client(&clients[client_index]);
						continue;
					}
					clients[client_index].input_ready = true;
				}
				continue;
			}
#endif
			if (poll_fds[i].revents & POLLOUT)
				clients[client_index].output_ready = true;
			if (poll_fds[i].revents & POLLIN)
			{
				if (!process_client(&clients[client_index], false))
					close_client(&clients[client_index]);
			}
			if (clients[client_index].fd < 0)
				continue;
			if (poll_fds[i].revents & POLLHUP)
				clients[client_index].peer_hung_up = true;
		}
		refresh_client_read_activity(clients, client_slots);
		flush_ready_client_outputs(clients, client_slots);
	}

	for (i = 0; i < client_slots; i++)
		close_client(&clients[i]);
	pfree(poll_to_client);
	pfree(poll_fds);
	pfree(clients);
}

PgLocalCacheDeferredResult
enqueue_deferred_miss(PgLocalCacheClient *client, Size request_length,
					  TimestampTz deadline, bool is_get)
{
	PgLocalCacheDeferredMiss *miss;
	MemoryContext old_context;

	if (GetCurrentTimestamp() >= deadline)
		return PGLC_DEFERRED_EXPIRED;
	if (client->deferred_miss != NULL ||
		deferred_misses_count >= pglc_max_deferred_misses ||
		request_length > PGLC_DEFERRED_REQUEST_BYTES_MAX -
		deferred_misses_bytes)
	{
		if (!client->retrying_deferred_miss)
			deferred_rejections_total++;
		return PGLC_DEFERRED_QUEUE_FULL;
	}

	old_context = MemoryContextSwitchTo(TopMemoryContext);
	miss = MemoryContextAllocZero(TopMemoryContext, sizeof(*miss));
	MemoryContextSwitchTo(old_context);
	miss->client = client;
	miss->request_offset = client->input_start;
	miss->request_length = request_length;
	miss->deadline = deadline;
	miss->mapping_generation = worker_mapping_generation;
	miss->is_get = is_get;
	if (deferred_misses_tail == NULL)
		deferred_misses_head = miss;
	else
		deferred_misses_tail->next = miss;
	deferred_misses_tail = miss;
	client->deferred_miss = miss;
	client->deferred_deadline = deadline;
	client->deferred_deadline_expired = false;
	deferred_misses_count++;
	deferred_misses_bytes += request_length;
	if (!client->retrying_deferred_miss)
		deferred_misses_total++;
	return PGLC_DEFERRED_QUEUED;
}

static void
remove_deferred_miss(PgLocalCacheClient *client)
{
	PgLocalCacheDeferredMiss *miss = client->deferred_miss;
	PgLocalCacheDeferredMiss *previous = NULL;
	PgLocalCacheDeferredMiss *current;

	if (miss == NULL)
		return;
	for (current = deferred_misses_head; current != NULL;
		 current = current->next)
	{
		if (current == miss)
			break;
		previous = current;
	}
	Assert(current == miss);
	if (previous == NULL)
		deferred_misses_head = miss->next;
	else
		previous->next = miss->next;
	if (deferred_misses_tail == miss)
		deferred_misses_tail = previous;
	Assert(deferred_misses_count > 0);
	Assert(deferred_misses_bytes >= miss->request_length);
	deferred_misses_count--;
	deferred_misses_bytes -= miss->request_length;
	client->deferred_miss = NULL;
	pfree(miss);
}

static void
rotate_deferred_miss_head(void)
{
	PgLocalCacheDeferredMiss *miss = deferred_misses_head;

	if (miss == NULL || miss->next == NULL)
		return;
	deferred_misses_head = miss->next;
	miss->next = NULL;
	deferred_misses_tail->next = miss;
	deferred_misses_tail = miss;
}

static void
retry_deferred_misses(void)
{
	int			attempts = Min(deferred_misses_count,
								 PGLC_DEFERRED_RETRIES_PER_TURN);
	int			attempt;

	for (attempt = 0; attempt < attempts && deferred_misses_head != NULL;
		 attempt++)
	{
		PgLocalCacheDeferredMiss *miss = deferred_misses_head;
		PgLocalCacheClient *client = miss->client;

		if (GetCurrentTimestamp() >= miss->deadline)
			client->deferred_deadline_expired = true;
		if (client->output_sent < client->output_used)
		{
			rotate_deferred_miss_head();
			continue;
		}
#ifdef USE_OPENSSL
		if (client->ssl != NULL && client->tls_write_wait != 0)
		{
			rotate_deferred_miss_head();
			continue;
		}
#endif
		if (client->deferred_deadline_expired)
		{
			MemoryContext old_context =
				MemoryContextSwitchTo(command_context);
			Size		response_length;
			char	   *response = pglc_resp_error(
				miss->is_get ? "ERR GET deadline exceeded" :
				"ERR MGET deadline exceeded", &response_length);
			bool		queued = queue_response(client, response,
											 response_length, false);

			MemoryContextSwitchTo(old_context);
			MemoryContextReset(command_context);
			if (!queued)
			{
				rotate_deferred_miss_head();
				continue;
			}
			Assert(client->input_start == miss->request_offset);
			client->input_start += miss->request_length;
			client->deferred_miss = NULL;
			client->deferred_deadline = 0;
			client->deferred_deadline_expired = false;
			client->retrying_deferred_miss = false;
			client->input_ready = client->input_start < client->used ||
				client->input_eof;
			deferred_timeouts_total++;
			deferred_misses_head = miss->next;
			deferred_misses_count--;
			deferred_misses_bytes -= miss->request_length;
			if (deferred_misses_head == NULL)
				deferred_misses_tail = NULL;
			pfree(miss);
			continue;
		}

		/* The input cursor retains wire bytes, never mapping pointers. */
		if (miss->mapping_generation != worker_mapping_generation)
			maybe_reload_mappings();
		Assert(miss->request_offset + miss->request_length <= client->used);
		deferred_misses_head = miss->next;
		if (deferred_misses_head == NULL)
			deferred_misses_tail = NULL;
		miss->next = NULL;
		deferred_misses_count--;
		deferred_misses_bytes -= miss->request_length;
		client->deferred_miss = NULL;
		client->retrying_deferred_miss = true;
		client->deferred_deadline = miss->deadline;
		client->deferred_deadline_expired = false;
		pfree(miss);
		if (!process_client(client, false))
			close_client(client);
	}
}

static int
deferred_miss_poll_timeout(int current_timeout)
{
	PgLocalCacheDeferredMiss *miss;
	TimestampTz now = GetCurrentTimestamp();
	int64		remaining_us;
	int64		remaining_ms;

	for (miss = deferred_misses_head; miss != NULL; miss = miss->next)
	{
		PgLocalCacheClient *client = miss->client;
		bool		transport_blocked =
			client->output_sent < client->output_used;

#ifdef USE_OPENSSL
		transport_blocked |= client->ssl != NULL &&
			client->tls_write_wait != 0;
#endif
		remaining_us = miss->deadline - now;
		if (remaining_us <= 0)
		{
			client->deferred_deadline_expired = true;
			if (!transport_blocked)
				return 0;
			continue;
		}
		remaining_ms = (remaining_us + 999) / 1000;
		current_timeout = Min(current_timeout,
							  (int) Min(remaining_ms, INT_MAX));
	}
	return current_timeout;
}

static void
close_client(PgLocalCacheClient *client)
{
	remove_deferred_miss(client);
	if (client->fd >= 0)
	{
#ifdef USE_OPENSSL
		if (client->ssl != NULL)
		{
			if (!client->tls_ready)
				count_tls_handshake_failure(client);
			if (client->tls_ready && !client->tls_skip_shutdown &&
				client->tls_read_wait == 0 &&
				client->tls_write_wait == 0)
			{
				int			shutdown_result;
				int			ssl_error;

				ERR_clear_error();
				shutdown_result = SSL_shutdown(client->ssl);
				ssl_error = SSL_get_error(client->ssl, shutdown_result);
				(void) ssl_error;
			}
			SSL_free(client->ssl);
			client->ssl = NULL;
		}
#endif
		close(client->fd);
		pg_atomic_fetch_add_u64(&pglc_shared->client_disconnects, 1);
		pglc_release_clients(1);
		Assert(worker_client_reservations > 0);
		worker_client_reservations--;
	}
	if (client->input != NULL)
	{
		pfree(client->input);
		client->input = NULL;
	}
	if (client->output != NULL)
	{
		pfree(client->output);
		client->output = NULL;
	}
	client->fd = -1;
	client->input_start = 0;
	client->used = 0;
	client->output_used = 0;
	client->output_sent = 0;
	client->deferred_deadline = 0;
	client->deferred_deadline_expired = false;
	client->retrying_deferred_miss = false;
	client->close_after_flush = false;
	client->input_ready = false;
	client->read_activity_pending = false;
	client->output_ready = false;
	client->output_backpressure_reported = false;
	client->input_eof = false;
	client->peer_hung_up = false;
	client->authentication_failures = 0;
	client->authenticated = false;
#ifdef USE_OPENSSL
	client->tls_ready = false;
	client->tls_accepted_at = 0;
	client->tls_skip_shutdown = false;
	client->tls_handshake_failure_counted = false;
	client->tls_handshake_wait = 0;
	client->tls_read_wait = 0;
	client->tls_write_wait = 0;
	client->tls_write_retry_offset = 0;
	client->tls_write_retry_length = 0;
#endif
}

static void
compact_client_input(PgLocalCacheClient *client)
{
	if (client->input_start == 0)
		return;
	if (client->input_start < client->used)
	{
		memmove(client->input, client->input + client->input_start,
				client->used - client->input_start);
		client->used -= client->input_start;
	}
	else
		client->used = 0;
	client->input_start = 0;
}

static void
record_client_output_backpressure(PgLocalCacheClient *client)
{
	if (!client->output_backpressure_reported)
	{
		pg_atomic_fetch_add_u64(
			&pglc_shared->output_backpressure_events, 1);
		client->output_backpressure_reported = true;
	}
}

static bool
flush_client_output(PgLocalCacheClient *client)
{
	bool		wrote = false;
#ifdef USE_OPENSSL
	bool		retry_partial = client->ssl != NULL;
#else
	bool		retry_partial = false;
#endif

	client->output_ready = false;

	while (client->output_sent < client->output_used)
	{
		ssize_t		written = client_send(
			client, client->output + client->output_sent,
			client->output_used - client->output_sent);

		if (written > 0)
		{
			client->output_sent += (Size) written;
			wrote = true;
			/* A short nonblocking write is backpressure too.  The old flush loop
			 * immediately retried until EAGAIN; the readiness loop must record the
			 * same episode without issuing another write in this turn.
			 */
			if (!retry_partial &&
				client->output_sent < client->output_used)
				record_client_output_backpressure(client);
			if (retry_partial)
				continue;
			break;
		}
		if (written < 0 && errno == EINTR && retry_partial)
			continue;
		if (written < 0 && errno == EINTR)
			return true;
		if (written < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
		{
			record_client_output_backpressure(client);
			if (wrote)
			{
#ifdef USE_OPENSSL
				client->last_activity = client->ssl != NULL ?
					GetCurrentTimestamp() : worker_turn_timestamp;
#else
				client->last_activity = worker_turn_timestamp;
#endif
			}
			return true;
		}
		return false;
	}
	if (wrote)
	{
#ifdef USE_OPENSSL
		client->last_activity = client->ssl != NULL ?
			GetCurrentTimestamp() : worker_turn_timestamp;
#else
		client->last_activity = worker_turn_timestamp;
#endif
	}
	if (client->output_sent == client->output_used)
	{
		client->output_used = 0;
		client->output_sent = 0;
		client->output_backpressure_reported = false;
	}
	return true;
}

static void
refresh_client_read_activity(PgLocalCacheClient *clients, int client_slots)
{
	int			i;
	bool		have_pending_read = false;
	TimestampTz activity_timestamp;

	for (i = 0; i < client_slots; i++)
	{
		if (clients[i].fd >= 0 && clients[i].read_activity_pending)
		{
			have_pending_read = true;
			break;
		}
	}
	if (!have_pending_read)
		return;

	activity_timestamp = GetCurrentTimestamp();
	for (i = 0; i < client_slots; i++)
	{
		if (!clients[i].read_activity_pending)
			continue;
		if (clients[i].fd >= 0)
			clients[i].last_activity = activity_timestamp;
		clients[i].read_activity_pending = false;
	}
}

static void
flush_ready_client_outputs(PgLocalCacheClient *clients, int client_slots)
{
	int			i;
	bool		have_flush_timestamp = false;

	for (i = 0; i < client_slots; i++)
	{
		PgLocalCacheClient *client = &clients[i];

		if (client->fd < 0)
			continue;
#ifdef USE_OPENSSL
		/* TLS retains its existing write/retry path. */
		if (client->ssl != NULL)
			continue;
#endif
		if (client->output_ready &&
			client->output_sent < client->output_used)
		{
			if (!have_flush_timestamp)
			{
				worker_turn_timestamp = GetCurrentTimestamp();
				have_flush_timestamp = true;
			}
			if (!flush_client_output(client))
			{
				close_client(client);
				continue;
			}
			if (client->close_after_flush &&
				client->output_sent == client->output_used)
			{
				close_client(client);
				continue;
			}
			if (client->output_sent == client->output_used &&
				(client->input_start < client->used || client->input_eof))
				client->input_ready = true;
		}

		if (client->fd < 0)
			continue;
		if (client->close_after_flush &&
			client->output_sent == client->output_used)
		{
			close_client(client);
			continue;
		}
		if (client->peer_hung_up)
		{
			if (client->output_sent < client->output_used)
				close_client(client);
			else if (client->deferred_miss != NULL)
			{
				if (!client->input_eof &&
					client->used < PGLC_REQUEST_MAX)
					client->input_ready = true;
			}
			else if (client->input_start < client->used)
				client->input_ready = true;
			else
				close_client(client);
		}
	}
}

static bool
queue_response(PgLocalCacheClient *client,
			   const char *response, Size response_length,
			   bool close_after)
{
	if (client->output_sent != 0 ||
		response_length > PGLC_OUTPUT_BUFFER_MAX - client->output_used)
		return false;
	memcpy(client->output + client->output_used, response, response_length);
	client->output_used += response_length;
	client->output_ready = true;
	client->close_after_flush |= close_after;
	return true;
}

static bool
finish_client_turn(PgLocalCacheClient *client)
{
	if (client->input_start == client->used
#ifdef USE_OPENSSL
		&& (client->ssl == NULL || client->tls_write_wait != 0 ||
			client->tls_read_wait == 0)
#endif
		)
	{
		client->input_start = 0;
		client->used = 0;
	}
	if (client->input_eof && client->deferred_miss == NULL &&
		client->input_start == client->used)
		client->close_after_flush = true;
#ifdef USE_OPENSSL
	if (client->ssl != NULL && client->tls_write_wait != 0)
		return true;
	if (client->ssl != NULL)
	{
		if (!flush_client_output(client))
			return false;
		return !(client->close_after_flush &&
				 client->output_sent == client->output_used);
	}
#endif
	return true;
}

static bool
process_client(PgLocalCacheClient *client, bool retry_tls_read)
{
	bool		read_attempted = false;
	int			commands_processed = 0;

	(void) retry_tls_read;
#ifdef USE_OPENSSL
	Assert(client->tls_read_wait == 0 ||
		   client->tls_read_wait == POLLIN ||
		   client->tls_read_wait == POLLOUT);
#endif
	if (client->output_sent < client->output_used
#ifdef USE_OPENSSL
		&& (client->ssl == NULL || client->tls_read_wait == 0)
#endif
		)
		return true;
	client->input_ready = false;
	if (client->deferred_miss != NULL)
	{
		ssize_t		received = -1;

		if (client->used < PGLC_REQUEST_MAX && !client->input_eof
#ifdef USE_OPENSSL
			&& (client->ssl == NULL || client->tls_read_wait == 0 ||
				retry_tls_read)
#endif
			)
			received = client_recv(client, client->input + client->used,
								   PGLC_REQUEST_MAX - client->used);
		else
			return finish_client_turn(client);
		if (received < 0 && errno == EINTR)
			return finish_client_turn(client);
		if (received == 0)
		{
			client->input_eof = true;
			return finish_client_turn(client);
		}
		if (received > 0)
		{
			client->used += (Size) received;
			client->read_activity_pending = true;
			return finish_client_turn(client);
		}
		if (errno == EAGAIN || errno == EWOULDBLOCK)
			return finish_client_turn(client);
		return false;
	}
	maybe_reload_mappings();

	for (;;)
	{
		while (client->input_start < client->used)
		{
			PgLocalCacheRespArg args[PGLC_RESP_MAX_ARGS];
			int			argc;
			Size		consumed;
			const char *protocol_error;
			int			parse_result;
			MemoryContext previous_context;
			char	   *response;
			Size		response_length;
			bool		close_after = false;
			bool		queued;

			/*
			 * Reserve room for the largest possible response before executing a
			 * command.  SET and DEL must never be replayed merely because a
			 * nonblocking send could not accept their response.
			 */
			if (PGLC_OUTPUT_BUFFER_MAX - client->output_used <
				PGLC_RESPONSE_MAX)
			{
#ifdef USE_OPENSSL
				if (client->ssl != NULL)
				{
					if (client->tls_write_wait != 0)
					{
						client->input_ready = true;
						return true;
					}
					if (!flush_client_output(client))
						return false;
				}
				else
				{
					client->input_ready = true;
					return finish_client_turn(client);
				}
#else
				client->input_ready = true;
				return finish_client_turn(client);
#endif
				if (client->output_sent < client->output_used)
				{
					client->input_ready = true;
					return true;
				}
			}

			worker_process_config_reload();
			CHECK_FOR_INTERRUPTS();
#ifdef PGLC_TEST_HOOKS
			pglc_test_begin_request_palloc_count();
#endif
			parse_result = pglc_resp_parse(
				client->input + client->input_start,
				client->used - client->input_start,
				args, &argc, &consumed, &protocol_error);
			if (parse_result == 0)
			{
#ifdef PGLC_TEST_HOOKS
				(void) pglc_test_end_request_palloc_count(false);
#endif
#ifdef USE_OPENSSL
				if (client->ssl == NULL || client->tls_read_wait == 0)
					compact_client_input(client);
#else
				compact_client_input(client);
#endif
				if (client->input_eof)
				{
					client->input_start = client->used;
					break;
				}
				if (client->used == PGLC_REQUEST_MAX)
				{
					client->close_after_flush = true;
					return finish_client_turn(client);
				}
				break;
			}
			if (parse_result < 0)
			{
				Size		error_length;
				char	   *error_response;

				pg_atomic_fetch_add_u64(&pglc_shared->protocol_errors, 1);
				pg_atomic_fetch_add_u64(
					&pglc_shared->stats_shards[worker_slot].client_request_errors, 1);
				error_response = pglc_resp_error(protocol_error, &error_length);
				queued = queue_response(client, error_response,
										error_length, true);
				pfree(error_response);
				if (!queued)
				{
#ifdef PGLC_TEST_HOOKS
					client->test_last_request_palloc_count =
						pglc_test_end_request_palloc_count(true);
#endif
					return false;
				}
#ifdef PGLC_TEST_HOOKS
				client->test_last_request_palloc_count =
					pglc_test_end_request_palloc_count(true);
#endif
				client->input_start = client->used;
				return finish_client_turn(client);
			}

			if (!client->retrying_deferred_miss)
				pg_atomic_fetch_add_u64(
					&pglc_shared->stats_shards[worker_slot].client_requests, 1);
			if (try_fast_read_hit(client, args, argc))
			{
#ifdef PGLC_TEST_HOOKS
				client->test_last_request_palloc_count =
					pglc_test_end_request_palloc_count(true);
#endif
				if (client->retrying_deferred_miss)
				{
					client->retrying_deferred_miss = false;
					client->deferred_deadline = 0;
					client->deferred_deadline_expired = false;
				}
				client->input_start += consumed;
				commands_processed++;
				if (commands_processed >= pglc_max_pipeline_commands)
				{
					client->input_ready = client->input_start < client->used;
					return finish_client_turn(client);
				}
				continue;
			}
			if (!client->authenticated &&
				GetCurrentTimestamp() > auth_deadline_for(client))
			{
				client->input_start = client->used;
				return false;
			}
			previous_context = MemoryContextSwitchTo(command_context);
			response = execute_command(client, args, argc, consumed,
							   &response_length, &close_after);
			if (response == NULL && client->deferred_miss != NULL)
			{
#ifdef PGLC_TEST_HOOKS
				client->test_last_request_palloc_count =
					pglc_test_end_request_palloc_count(true);
#endif
				Assert(CurrentMemoryContext == command_context);
				MemoryContextSwitchTo(previous_context);
				MemoryContextReset(command_context);
				return finish_client_turn(client);
			}
			if (response == NULL)
				elog(ERROR, "pg_local_cache deferred MGET lost its queue entry");
			if (response_length > 0 && response[0] == '-')
				pg_atomic_fetch_add_u64(
					&pglc_shared->stats_shards[worker_slot].client_request_errors, 1);
			queued = queue_response(client, response, response_length,
								close_after);
#ifdef PGLC_TEST_HOOKS
			client->test_last_request_palloc_count =
				pglc_test_end_request_palloc_count(true);
#endif
			if (queued)
				client->input_start += consumed;
			if (queued && client->retrying_deferred_miss)
			{
				client->retrying_deferred_miss = false;
				client->deferred_deadline = 0;
				client->deferred_deadline_expired = false;
			}
			Assert(CurrentMemoryContext == command_context);
			MemoryContextSwitchTo(previous_context);
			MemoryContextReset(command_context);

			if (!queued)
				return false;
			if (close_after)
			{
				client->input_start = client->used;
				return finish_client_turn(client);
			}

			commands_processed++;
			if (commands_processed >= pglc_max_pipeline_commands)
			{
				client->input_ready = client->input_start < client->used;
				return finish_client_turn(client);
			}
		}

		if (read_attempted)
			break;
		if (client->input_eof)
			break;
#ifdef USE_OPENSSL
		if (client->ssl != NULL && client->tls_read_wait != 0 &&
			!retry_tls_read)
			break;
#endif

#ifdef USE_OPENSSL
		if (client->tls_read_wait == 0)
#endif
			compact_client_input(client);
		for (;;)
		{
			ssize_t		received;

#ifdef USE_OPENSSL
			if (client->ssl != NULL && client->tls_read_wait == 0 &&
				client->output_sent < client->output_used)
			{
				if (client->tls_write_wait != 0)
					return finish_client_turn(client);
				if (!flush_client_output(client))
					return false;
				if (client->output_sent < client->output_used)
				{
					client->input_ready = true;
					return true;
				}
			}
			Assert(client->ssl == NULL || client->output_sent ==
				   client->output_used || client->tls_read_wait != 0);
#endif
			received = client_recv(client, client->input + client->used,
							   PGLC_REQUEST_MAX - client->used);
			if (received < 0 && errno == EINTR)
				continue;
			read_attempted = true;
			if (received == 0)
			{
				client->input_eof = true;
				break;
			}
			if (received > 0)
			{
				client->used += (Size) received;
				client->read_activity_pending = true;
#ifdef USE_OPENSSL
				if (client->ssl != NULL &&
					client->output_sent < client->output_used)
				{
					client->input_ready = true;
					return true;
				}
#endif
				break;
			}
			if (errno == EAGAIN || errno == EWOULDBLOCK)
				return finish_client_turn(client);
			return false;
		}
	}
	return finish_client_turn(client);
}
