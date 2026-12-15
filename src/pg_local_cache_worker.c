/* SPDX-License-Identifier: MIT */
#include "postgres.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <unistd.h>

#ifdef USE_OPENSSL
#include <openssl/err.h>
#include <openssl/ssl.h>
#endif

#include "miscadmin.h"
#include "postmaster/bgworker.h"
#include "postmaster/interrupt.h"
#include "storage/fd.h"
#include "storage/ipc.h"
#include "storage/latch.h"
#include "storage/proc.h"
#include "utils/guc.h"
#include "utils/memutils.h"
#include "tcop/tcopprot.h"

#include "pglc_worker_internal.h"

MemoryContext mapping_context = NULL;
MemoryContext reload_context = NULL;
MemoryContext command_context = NULL;
int			worker_slot = -1;
char	   *worker_auth_token = NULL;
uint64		worker_client_reservations = 0;
static bool worker_counted_active = false;
#ifdef USE_OPENSSL
SSL_CTX	   *worker_ssl_ctx = NULL;
#endif

static bool bind_address_is_loopback(const char *address);
static void load_auth_token(void);
static void worker_before_exit(int code, Datum arg);
static void validate_file_descriptor_limit(void);
static int	create_listener(void);
static void initialize_tls_server(void);

PGDLLEXPORT void
pg_local_cache_worker_main(Datum main_arg)
{
	int			listener;
	const char *role;
	int			requested_slot = DatumGetInt32(main_arg);

	if (requested_slot < 0 || requested_slot >= PGLC_MAX_WORKERS)
		ereport(FATAL,
				(errmsg("invalid pg_local_cache worker slot %d", requested_slot)));
	worker_slot = requested_slot;
	pglc_set_worker_slot(worker_slot);

	pqsignal(SIGHUP, SignalHandlerForConfigReload);
	pqsignal(SIGTERM, die);
	BackgroundWorkerUnblockSignals();

	pglc_require_preload();
	role = (pglc_role != NULL && pglc_role[0] != '\0') ? pglc_role : NULL;
	BackgroundWorkerInitializeConnection(pglc_database, role, 0);
	if (superuser() && !pglc_allow_superuser)
		ereport(FATAL,
				(errmsg("pg_local_cache refuses to run RESP workers as a superuser"),
				 errhint("Create a dedicated LOGIN role and set pg_local_cache.role, or enable pg_local_cache.allow_superuser only for development.")));
	load_auth_token();
	validate_file_descriptor_limit();
	before_shmem_exit(worker_before_exit, (Datum) 0);
	set_worker_mapping_generation(0);
	set_worker_mappings_incomplete(true);

	mapping_context = AllocSetContextCreate(TopMemoryContext,
										"pg_local_cache mappings",
										ALLOCSET_DEFAULT_SIZES);
	reload_context = AllocSetContextCreate(TopMemoryContext,
									   "pg_local_cache mapping reload scratch",
									   ALLOCSET_SMALL_SIZES);
	command_context = AllocSetContextCreate(TopMemoryContext,
										"pg_local_cache command",
										ALLOCSET_SMALL_SIZES);
	maybe_reload_mappings();

	initialize_tls_server();
	listener = create_listener();
	/* Count the worker only once it accepts connections: health() reads this. */
	pglc_note_worker_start();
	worker_counted_active = true;
	ereport(LOG,
			(errmsg("pg_local_cache worker %d listening on %s:%d for database \"%s\"",
					DatumGetInt32(main_arg), pglc_bind_address, pglc_port,
					pglc_database)));
	run_server(listener);
	close(listener);
	proc_exit(0);
}

void
worker_process_config_reload(void)
{
	if (ConfigReloadPending)
	{
		ConfigReloadPending = false;
		ProcessConfigFile(PGC_SIGHUP);
	}
	pglc_sync_cache_enabled();
}

Size
pglc_worker_memory_bytes_per_worker(void)
{
	Size		slots;
	Size		bytes;
	Size		mapping_bytes;
	Size		descriptor_bytes;

	if (pglc_port == 0)
		return 0;
	slots = (Size) pglc_max_clients_per_worker;
	bytes = mul_size(slots, sizeof(PgLocalCacheClient));
	bytes = add_size(bytes,
				 mul_size((Size) pglc_max_deferred_misses,
						  MAXALIGN(sizeof(PgLocalCacheDeferredMiss))));
	bytes = add_size(bytes,
				 mul_size(slots + 1, sizeof(struct pollfd)));
	bytes = add_size(bytes, mul_size(slots + 1, sizeof(int)));
	/*
	 * Whole-row mappings retain a copied TupleDesc so cache hits never need a
	 * catalog transaction.  Budget the supported maximum shape for every
	 * mapping; actual tables are normally much narrower, but startup OOM
	 * protection must not depend on that assumption.
	 */
	descriptor_bytes = add_size(sizeof(TupleDescData),
		mul_size((Size) MaxTupleAttributeNumber,
				 sizeof(FormData_pg_attribute)));
	mapping_bytes = add_size(sizeof(PgLocalCacheMapping), descriptor_bytes);
	bytes = add_size(bytes,
				 mul_size((Size) PGLC_MAX_MAPPINGS, mapping_bytes));
	return bytes;
}

Size
pglc_worker_memory_bytes(void)
{
	Size		total_slots;
	Size		active_clients;
	Size		worker_bytes;
	Size		client_buffer_bytes;

	if (pglc_port == 0)
		return 0;
	total_slots = mul_size((Size) pglc_worker_count,
						   (Size) pglc_max_clients_per_worker);
	active_clients = Min((Size) pglc_max_clients, total_slots);
	worker_bytes = mul_size((Size) pglc_worker_count,
							pglc_worker_memory_bytes_per_worker());
	client_buffer_bytes = mul_size(active_clients,
									 (Size) PGLC_REQUEST_MAX +
									 PGLC_OUTPUT_BUFFER_MAX);
	return add_size(worker_bytes, client_buffer_bytes);
}

static void
worker_before_exit(int code, Datum arg)
{
	set_worker_mapping_generation(0);
	set_worker_mappings_incomplete(false);
	if (worker_client_reservations > 0)
	{
		pglc_release_clients(worker_client_reservations);
		worker_client_reservations = 0;
	}
	if (worker_counted_active)
	{
		pglc_note_worker_stop();
		worker_counted_active = false;
	}
}

static void
validate_file_descriptor_limit(void)
{
	struct rlimit descriptor_limit;
	rlim_t		required = (rlim_t) Min(pglc_max_clients_per_worker,
										pglc_max_clients) + 33;

	if (getrlimit(RLIMIT_NOFILE, &descriptor_limit) != 0)
		ereport(FATAL,
				(errmsg("could not read the pg_local_cache worker file descriptor limit: %m")));
	if (descriptor_limit.rlim_cur != RLIM_INFINITY &&
		descriptor_limit.rlim_cur < required)
		ereport(FATAL,
				(errmsg("file descriptor limit is too low for pg_local_cache"),
				 errdetail("Each RESP worker needs at least %llu descriptors; the soft RLIMIT_NOFILE is %llu.",
						   (unsigned long long) required,
						   (unsigned long long) descriptor_limit.rlim_cur),
					 errhint("Raise the container/process nofile limit or lower pg_local_cache.max_clients or pg_local_cache.max_clients_per_worker.")));
}

static bool
bind_address_is_loopback(const char *address)
{
	struct in_addr ipv4_address;

	return address != NULL && inet_pton(AF_INET, address, &ipv4_address) == 1 &&
		(ntohl(ipv4_address.s_addr) & 0xff000000U) == 0x7f000000U;
}

static void
validate_private_file_permissions(const struct stat *file_stat,
								  const char *label,
								  FILE *open_file)
{
	uid_t		server_uid = geteuid();
	mode_t		mode;

	if (!S_ISREG(file_stat->st_mode))
	{
		if (open_file != NULL)
			FreeFile(open_file);
		ereport(FATAL,
				(errmsg("pg_local_cache %s must be a regular file", label),
				 errhint("Use a regular file owned by the PostgreSQL server user or root.")));
	}
	if (file_stat->st_uid != server_uid && file_stat->st_uid != 0)
	{
		if (open_file != NULL)
			FreeFile(open_file);
		ereport(FATAL,
				(errmsg("pg_local_cache %s must be owned by the PostgreSQL server user or root",
						label),
				 errhint("Change the file owner to the PostgreSQL server user or root.")));
	}
	mode = file_stat->st_mode;
	if ((file_stat->st_uid == server_uid && (mode & (S_IRWXG | S_IRWXO)) != 0) ||
		(file_stat->st_uid == 0 && (mode & (S_IWGRP | S_IXGRP | S_IRWXO)) != 0))
	{
		if (open_file != NULL)
			FreeFile(open_file);
		ereport(FATAL,
				(errmsg("pg_local_cache %s permissions are too broad", label),
				 errhint("Use mode 0600 or 0400 for a server-owned file, or 0440 for a root-owned file.")));
	}
}

static void
load_auth_token(void)
{
	const char *inline_token =
		(pglc_auth_token != NULL) ? pglc_auth_token : "";
	const char *token_file =
		(pglc_auth_token_file != NULL) ? pglc_auth_token_file : "";

	if (inline_token[0] != '\0' && token_file[0] != '\0')
		ereport(FATAL,
				(errmsg("set only one of pg_local_cache.auth_token and pg_local_cache.auth_token_file")));

	if (token_file[0] != '\0')
	{
		struct stat file_stat;
		FILE	   *file;
		char	   *buffer;
		Size		length;
		Size		i;
		int			extra;

		if (token_file[0] != '/')
			ereport(FATAL,
					(errmsg("pg_local_cache.auth_token_file must be an absolute path")));
		if (stat(token_file, &file_stat) != 0)
			ereport(FATAL,
					(errmsg("could not stat pg_local_cache auth token file \"%s\": %m",
							token_file)));
		validate_private_file_permissions(&file_stat, "auth token file", NULL);

		file = AllocateFile(token_file, "r");
		if (file == NULL)
			ereport(FATAL,
					(errmsg("could not open pg_local_cache auth token file \"%s\": %m",
							token_file)));
		if (fstat(fileno(file), &file_stat) != 0)
		{
			FreeFile(file);
			ereport(FATAL,
					(errmsg("could not stat opened pg_local_cache auth token file \"%s\": %m",
							token_file)));
		}
		validate_private_file_permissions(&file_stat, "auth token file", file);
		buffer = palloc0(PGLC_AUTH_TOKEN_FILE_MAX + 3);
		length = fread(buffer, 1, PGLC_AUTH_TOKEN_FILE_MAX + 2, file);
		if (length == 0)
		{
			FreeFile(file);
			ereport(FATAL,
					(errmsg("pg_local_cache auth token file is empty")));
		}
		extra = fgetc(file);
		if (extra != EOF)
		{
			FreeFile(file);
			ereport(FATAL,
					(errmsg("pg_local_cache auth token file must contain exactly one token of at most %d bytes",
							PGLC_AUTH_TOKEN_FILE_MAX)));
		}
		if (ferror(file))
		{
			FreeFile(file);
			ereport(FATAL,
					(errmsg("could not read pg_local_cache auth token file \"%s\": %m",
							token_file)));
		}
		if (FreeFile(file) != 0)
			ereport(FATAL,
					(errmsg("could not close pg_local_cache auth token file \"%s\": %m",
							token_file)));

		if (memchr(buffer, '\0', length) != NULL)
			ereport(FATAL,
					(errmsg("pg_local_cache auth token contains a non-base64url byte")));
		if (length > 0 && buffer[length - 1] == '\n')
		{
			buffer[--length] = '\0';
			if (length > 0 && buffer[length - 1] == '\r')
				buffer[--length] = '\0';
		}
		else if (length > 0 && buffer[length - 1] == '\r')
			ereport(FATAL,
					(errmsg("pg_local_cache auth token permits only one terminal LF or CRLF")));
		if (length < 32 || length > PGLC_AUTH_TOKEN_FILE_MAX)
			ereport(FATAL,
					(errmsg("pg_local_cache auth token must contain 32-256 base64url bytes")));
		for (i = 0; i < length; i++)
		{
			if (!((buffer[i] >= 'A' && buffer[i] <= 'Z') ||
				  (buffer[i] >= 'a' && buffer[i] <= 'z') ||
				  (buffer[i] >= '0' && buffer[i] <= '9') ||
				  buffer[i] == '_' || buffer[i] == '-'))
				ereport(FATAL,
						(errmsg("pg_local_cache auth token contains a non-base64url byte")));
		}
		worker_auth_token = buffer;
	}
	else
	{
		if (strlen(inline_token) > PGLC_AUTH_TOKEN_MAX)
			ereport(FATAL,
					(errmsg("pg_local_cache.auth_token exceeds %d bytes",
							PGLC_AUTH_TOKEN_MAX)));
		worker_auth_token = pstrdup(inline_token);
		if (inline_token[0] != '\0')
			ereport(WARNING,
					(errmsg("pg_local_cache.auth_token is configured inline"),
					 errhint("Use pg_local_cache.auth_token_file in production.")));
	}

}

#ifdef USE_OPENSSL
static int
reject_ssl_passphrase(char *buffer, int size, int rwflag, void *userdata)
{
	/* This worker must never prompt for, or retain, a private-key passphrase. */
	(void) buffer;
	(void) size;
	(void) rwflag;
	(void) userdata;
	return 0;
}

static void
report_ssl_configuration_error(const char *operation)
{
	unsigned long error_code = ERR_get_error();
	char		ssl_error[256];

	if (error_code != 0)
		ERR_error_string_n(error_code, ssl_error, sizeof(ssl_error));
	else
		strlcpy(ssl_error, "no OpenSSL error details", sizeof(ssl_error));
	ereport(FATAL,
			(errmsg("pg_local_cache TLS %s failed: %s", operation, ssl_error),
			 errhint("Check the RESP TLS certificate, key, CA files, protocol version, and key permissions.")));
}

static char *
resolve_tls_path(const char *path)
{
	if (path[0] == '/')
		return pstrdup(path);
	return psprintf("%s/%s", DataDir, path);
}

static void
check_tls_key_file_permissions(const char *path)
{
	struct stat statbuf;

	if (stat(path, &statbuf) < 0)
		ereport(FATAL,
				(errcode_for_file_access(),
				 errmsg("could not stat pg_local_cache TLS private key file: %m"),
				 errhint("Set pg_local_cache.tls_key_file to a regular file readable by the PostgreSQL server user.")));
	validate_private_file_permissions(&statbuf, "TLS private key file", NULL);
}

static void
initialize_tls_server(void)
{
	char	   *certificate_path;
	char	   *key_path;
	int			protocol_version;

	if (!pglc_tls)
		return;
	if (pglc_tls_cert_file == NULL || pglc_tls_cert_file[0] == '\0' ||
		pglc_tls_key_file == NULL || pglc_tls_key_file[0] == '\0')
		ereport(FATAL,
				(errmsg("pg_local_cache.tls requires tls_cert_file and tls_key_file"),
				 errhint("Set pg_local_cache.tls_cert_file and pg_local_cache.tls_key_file to PEM files.")));

	ERR_clear_error();
	worker_ssl_ctx = SSL_CTX_new(TLS_server_method());
	if (worker_ssl_ctx == NULL)
		report_ssl_configuration_error("context creation");

	SSL_CTX_set_options(worker_ssl_ctx, SSL_OP_NO_COMPRESSION);
#ifdef SSL_OP_NO_RENEGOTIATION
	SSL_CTX_set_options(worker_ssl_ctx, SSL_OP_NO_RENEGOTIATION);
#endif
	protocol_version = pglc_tls_min_protocol_version == 13 ?
		TLS1_3_VERSION : TLS1_2_VERSION;
	if (SSL_CTX_set_min_proto_version(worker_ssl_ctx, protocol_version) != 1)
		report_ssl_configuration_error("minimum protocol configuration");
	if (SSL_CTX_set_session_id_context(worker_ssl_ctx,
									  (const unsigned char *) "pg_local_cache",
									  strlen("pg_local_cache")) != 1)
		report_ssl_configuration_error("session ID context configuration");

	certificate_path = resolve_tls_path(pglc_tls_cert_file);
	key_path = resolve_tls_path(pglc_tls_key_file);
	ERR_clear_error();
	if (SSL_CTX_use_certificate_chain_file(worker_ssl_ctx, certificate_path) != 1)
		report_ssl_configuration_error("certificate chain loading");
	check_tls_key_file_permissions(key_path);
	SSL_CTX_set_default_passwd_cb(worker_ssl_ctx, reject_ssl_passphrase);
	ERR_clear_error();
	if (SSL_CTX_use_PrivateKey_file(worker_ssl_ctx, key_path,
									SSL_FILETYPE_PEM) != 1)
		report_ssl_configuration_error("private key loading");
	ERR_clear_error();
	if (SSL_CTX_check_private_key(worker_ssl_ctx) != 1)
		report_ssl_configuration_error("certificate and private key validation");

	if (pglc_tls_ca_file != NULL && pglc_tls_ca_file[0] != '\0')
	{
		char *ca_path = resolve_tls_path(pglc_tls_ca_file);

		ERR_clear_error();
		if (SSL_CTX_load_verify_locations(worker_ssl_ctx, ca_path, NULL) != 1)
			report_ssl_configuration_error("client CA loading");
		SSL_CTX_set_verify(worker_ssl_ctx,
						   SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT,
						   NULL);
	}
}
#else
static void
initialize_tls_server(void)
{
	if (pglc_tls)
		ereport(FATAL,
				(errmsg("pg_local_cache.tls requires PostgreSQL built with OpenSSL"),
				 errhint("Install or build PostgreSQL with OpenSSL support, or set pg_local_cache.tls = off.")));
}
#endif

static int
create_listener(void)
{
	int			fd;
	int			enabled = 1;
	int			flags;
	struct sockaddr_in address;
	struct in_addr bind_address;
	bool		loopback;

	if (pglc_bind_address == NULL ||
		inet_pton(AF_INET, pglc_bind_address, &bind_address) != 1)
		ereport(FATAL,
				(errmsg("pg_local_cache.bind_address must be an IPv4 literal")));
	loopback = bind_address_is_loopback(pglc_bind_address);
	if (!loopback && !pglc_tls && !pglc_allow_plaintext_network)
		ereport(FATAL,
				(errmsg("pg_local_cache refuses a non-TLS RESP listener on non-loopback address %s",
						pglc_bind_address),
				 errhint("Enable pg_local_cache.tls, or set pg_local_cache.allow_plaintext_network = on only on a trusted network.")));

	if (!loopback &&
		(worker_auth_token == NULL || worker_auth_token[0] == '\0'))
		ereport(FATAL,
				(errmsg("pg_local_cache refuses a non-loopback listener without authentication")));
	if (!loopback && strlen(worker_auth_token) < 32)
		ereport(FATAL,
				(errmsg("a non-loopback pg_local_cache listener requires an auth token of at least 32 bytes")));

	fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0)
		ereport(FATAL,
				(errcode_for_socket_access(),
				 errmsg("could not create pg_local_cache listener socket: %m")));

	if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &enabled, sizeof(enabled)) < 0)
		ereport(FATAL,
				(errcode_for_socket_access(),
				 errmsg("could not set SO_REUSEADDR on pg_local_cache socket: %m")));

	if (pglc_worker_count > 1)
	{
#ifdef SO_REUSEPORT
		if (setsockopt(fd, SOL_SOCKET, SO_REUSEPORT,
					   &enabled, sizeof(enabled)) < 0)
			ereport(FATAL,
					(errcode_for_socket_access(),
					 errmsg("could not set SO_REUSEPORT on pg_local_cache socket: %m")));
#else
		ereport(FATAL,
				(errmsg("pg_local_cache.workers > 1 requires SO_REUSEPORT")));
#endif
	}

	memset(&address, 0, sizeof(address));
	address.sin_family = AF_INET;
	address.sin_port = htons((uint16) pglc_port);
	address.sin_addr = bind_address;

	if (bind(fd, (struct sockaddr *) &address, sizeof(address)) < 0)
		ereport(FATAL,
				(errcode_for_socket_access(),
				 errmsg("could not bind pg_local_cache to %s:%d: %m",
						pglc_bind_address, pglc_port)));
	if (listen(fd, SOMAXCONN) < 0)
		ereport(FATAL,
				(errcode_for_socket_access(),
				 errmsg("could not listen on pg_local_cache socket: %m")));

	flags = fcntl(fd, F_GETFL, 0);
	if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0)
		ereport(FATAL,
				(errcode_for_socket_access(),
				 errmsg("could not make pg_local_cache socket nonblocking: %m")));
	return fd;
}
