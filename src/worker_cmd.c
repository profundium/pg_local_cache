/* SPDX-License-Identifier: MIT */
#include "postgres.h"

#include <ctype.h>
#include <limits.h>

#include "access/detoast.h"
#include "access/htup_details.h"
#include "access/table.h"
#include "access/xact.h"
#include "catalog/pg_type_d.h"
#include "executor/spi.h"
#include "lib/stringinfo.h"
#include "mb/pg_wchar.h"
#include "miscadmin.h"
#include "storage/latch.h"
#include "storage/lmgr.h"
#include "utils/array.h"
#include "utils/builtins.h"
#include "utils/fmgroids.h"
#include "utils/jsonb.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/numeric.h"
#include "utils/rel.h"
#include "utils/snapmgr.h"
#include "utils/timeout.h"
#include "utils/timestamp.h"
#include "utils/wait_event.h"
#include "tcop/tcopprot.h"

#include "key_codec.h"
#include "pglc_worker_internal.h"
#include "row_payload.h"

typedef struct PgLocalCacheMgetItem
{
	PgLocalCacheMapping *mapping;
	char	   *canonical;
	Datum		key_values[PGLC_MAX_KEY_COLUMNS];
	PgLocalCacheReadToken token;
	char	   *json;
	Size		json_length;
	char	   *payload;
	Size		payload_length;
	char	   *response_element;
	Size		response_element_length;
	TransactionId database_xmin;
	Size		response_slots;
	uint64		load_id;
	bool		cache_enabled;
	bool		result_ready;
	bool		null_result;
	bool		deferred;
	bool		owns_load;
	bool		payload_cacheable;
	bool		database_read;
} PgLocalCacheMgetItem;

typedef struct PgLocalCacheHitScratch
{
	PgLocalCacheMapping *mapping;
	PgLocalCacheReadToken token;
	char		canonical[PGLC_KEY_MAX];
	char		value[PGLC_VALUE_MAX];
} PgLocalCacheHitScratch;

typedef enum PgLocalCacheFastPathFallbackReason
{
	PGLC_FAST_PATH_FALLBACK_KEY_FORM,
	PGLC_FAST_PATH_FALLBACK_MAPPING_SHAPE,
	PGLC_FAST_PATH_FALLBACK_MULTI_KEY,
	PGLC_FAST_PATH_FALLBACK_CACHE_STATE
} PgLocalCacheFastPathFallbackReason;

static PgLocalCacheHitScratch worker_hit_scratch;


static void note_resp_cache_lookup(bool hit, bool negative);
static char *execute_command_inner(PgLocalCacheClient *client,
								   PgLocalCacheRespArg *args, int argc,
								   Size request_length,
								   Size *response_length, bool *close_after);
static bool resolve_wire_key(const PgLocalCacheRespArg *wire_key,
								 PgLocalCacheMapping **mapping, char **raw_key,
								 char **error);
static bool row_json_validate(PgLocalCacheMapping *mapping, Jsonb *row,
							  Datum *key_values, char **error);
static bool cached_row_json(PgLocalCacheMapping *mapping,
							const char *payload, Size payload_length,
							char **json, Size *json_length);
static void ensure_mapping_current(const PgLocalCacheMapping *mapping);
static char *command_mget_one(PgLocalCacheMapping *mapping,
								  const char *canonical, Datum *key_values,
								  TimestampTz deadline,
								  const char *deadline_error,
								  bool waiter_already_counted,
								  bool *relation_locked,
								  Size *response_length);
static char *command_mget(PgLocalCacheClient *client,
						  PgLocalCacheRespArg *args, int argc,
						  Size request_length,
						  Size *response_length,
						  bool single_reply);
static char *command_set(PgLocalCacheMapping *mapping, const char *raw_key,
							 const PgLocalCacheRespArg *value_arg,
							 Size *response_length);
static char *command_delete(PgLocalCacheMapping *mapping, const char *raw_key,
								Size *response_length);

char *
execute_command(PgLocalCacheClient *client, PgLocalCacheRespArg *args, int argc,
				Size request_length, Size *response_length,
				bool *close_after)
{
	MemoryContext error_context = CurrentMemoryContext;
	char	   *response = NULL;

	PG_TRY();
	{
		response = execute_command_inner(client, args, argc, request_length,
											 response_length, close_after);
	}
	PG_CATCH();
	{
		ErrorData  *error_data;
		char	   *message;

		MemoryContextSwitchTo(error_context);
		error_data = CopyErrorData();
		FlushErrorState();
		if (error_data->elevel >= FATAL || ProcDiePending)
			ReThrowError(error_data);
		disable_all_timeouts(false);
		QueryCancelPending = false;
		abort_spi_transaction(error_context);
		message = psprintf("ERR PostgreSQL: %s", error_data->message);
		response = pglc_resp_error(message, response_length);
		FreeErrorData(error_data);
	}
	PG_END_TRY();
	return response;
}

static bool
constant_time_token_equals(const PgLocalCacheRespArg *argument)
{
	Size		expected_length = strlen(worker_auth_token);
	Size		max_length = Max(expected_length, argument->len);
	Size		difference = expected_length ^ argument->len;
	Size		i;

	for (i = 0; i < max_length; i++)
	{
		unsigned char expected = i < expected_length ?
			(unsigned char) worker_auth_token[i] : 0;
		unsigned char actual = i < argument->len ?
			(unsigned char) argument->data[i] : 0;

		difference |= expected ^ actual;
	}
	return difference == 0;
}

static char *
raw_response(const char *value, Size *length)
{
	char	   *response = pstrdup(value);

	*length = strlen(value);
	return response;
}

static char *
worker_stats_json(void)
{
	char	   *base = pglc_stats_json();
	Size		base_length = strlen(base);
	StringInfoData expanded;

	if (base_length == 0 || base[base_length - 1] != '}')
		return base;
	initStringInfo(&expanded);
	appendBinaryStringInfo(&expanded, base, (int) base_length - 1);
	appendStringInfo(&expanded,
					 ",\"deferred_misses_total\":" UINT64_FORMAT
					 ",\"deferred_misses_current\":%d"
					 ",\"deferred_timeouts_total\":" UINT64_FORMAT
					 ",\"deferred_rejections_total\":" UINT64_FORMAT,
					 deferred_misses_total, deferred_misses_count,
					 deferred_timeouts_total, deferred_rejections_total);
	appendStringInfoChar(&expanded, '}');
	return expanded.data;
}

static char *
execute_command_inner(PgLocalCacheClient *client, PgLocalCacheRespArg *args, int argc,
					  Size request_length, Size *response_length,
					  bool *close_after)
{
	char	   *raw_key;
	char	   *key_error;
	PgLocalCacheMapping *mapping;
	bool		is_delete;
	bool		is_set;

	if (argc == 0)
		return pglc_resp_error("ERR empty command", response_length);

	if (pglc_resp_arg_equals(&args[0], "AUTH"))
	{
		const PgLocalCacheRespArg *token;
		bool		username_matches = true;

		if (argc != 2 && argc != 3)
			return pglc_resp_error("ERR wrong number of arguments for AUTH",
								  response_length);
		if (argc == 3)
		{
			const char *expected_username =
				(pglc_role != NULL && pglc_role[0] != '\0') ?
				pglc_role : "default";
			Size		expected_length = strlen(expected_username);

			username_matches =
				args[1].len == expected_length &&
				memcmp(args[1].data, expected_username, expected_length) == 0;
		}
		token = &args[argc - 1];
		if (username_matches && constant_time_token_equals(token))
		{
			client->authenticated = true;
			client->authentication_failures = 0;
			return pglc_resp_simple("OK", response_length);
		}
		client->authenticated = false;
		client->authentication_failures++;
		pg_atomic_fetch_add_u64(&pglc_shared->authentication_failures, 1);
		if (client->authentication_failures >= PGLC_MAX_AUTH_FAILURES)
			*close_after = true;
		return pglc_resp_error("WRONGPASS invalid authentication token",
							  response_length);
	}

	if (!client->authenticated)
		return pglc_resp_error("NOAUTH Authentication required",
							  response_length);

#ifdef PGLC_TEST_HOOKS
	if (argc == 1 &&
		pglc_resp_arg_equals(&args[0],
							 "PGLC_TEST_LAST_REQUEST_PALLOC_COUNT"))
		return pglc_resp_integer((int64) client->test_last_request_palloc_count,
							 response_length);
#endif

	/* Keep the dominant cache commands at the front of the dispatch path. */
	is_set = pglc_resp_arg_equals(&args[0], "SET");
	is_delete = !is_set && pglc_resp_arg_equals(&args[0], "DEL");
	if (is_set || is_delete)
	{
		if ((is_set && argc != 3) ||
			(is_delete && argc != 2))
			return pglc_resp_error("ERR wrong number of arguments",
								  response_length);
		if (!resolve_wire_key(&args[1], &mapping, &raw_key, &key_error))
			return pglc_resp_error(key_error, response_length);
		if (is_set)
		{
			pg_atomic_fetch_add_u64(
				&pglc_shared->stats_shards[worker_slot].client_sets, 1);
			return command_set(mapping, raw_key, &args[2], response_length);
		}
		pg_atomic_fetch_add_u64(
			&pglc_shared->stats_shards[worker_slot].client_dels, 1);
		return command_delete(mapping, raw_key, response_length);
	}
	if (pglc_resp_arg_equals(&args[0], "GET"))
	{
		if (argc != 2)
			return pglc_resp_error("ERR wrong number of arguments",
								  response_length);
		return command_mget(client, args, argc, request_length,
						response_length, true);
	}
	if (pglc_resp_arg_equals(&args[0], "MGET"))
	{
		if (argc < 2)
			return pglc_resp_error("ERR wrong number of arguments",
								  response_length);
		if (argc > PGLC_MGET_MAX_KEYS + 1)
			return pglc_resp_error("ERR MGET accepts at most 1024 keys",
								  response_length);
		return command_mget(client, args, argc, request_length,
						response_length, false);
	}

	if (pglc_resp_arg_equals(&args[0], "PING"))
	{
		if (argc == 1)
			return pglc_resp_simple("PONG", response_length);
		if (argc == 2)
		{
			if (args[1].len > PGLC_VALUE_MAX)
				return pglc_resp_error("ERR PING payload is too large",
									  response_length);
			return pglc_resp_bulk(args[1].data, args[1].len, response_length);
		}
		return pglc_resp_error("ERR wrong number of arguments for PING",
							  response_length);
	}
	if (pglc_resp_arg_equals(&args[0], "ECHO"))
	{
		if (argc != 2)
			return pglc_resp_error("ERR wrong number of arguments for ECHO",
							  response_length);
		if (args[1].len > PGLC_VALUE_MAX)
			return pglc_resp_error("ERR ECHO payload is too large",
								  response_length);
		return pglc_resp_bulk(args[1].data, args[1].len, response_length);
	}
	if (pglc_resp_arg_equals(&args[0], "HELLO"))
	{
		if (argc != 2 || args[1].len != 1 || args[1].data[0] != '2')
			return pglc_resp_error("NOPROTO only RESP2 is supported",
								  response_length);
		return raw_response(
			"*14\r\n"
			"$6\r\nserver\r\n$14\r\npg_local_cache\r\n"
			"$7\r\nversion\r\n$" PGLC_VERSION_LENGTH "\r\n" PGLC_VERSION "\r\n"
			"$5\r\nproto\r\n:2\r\n"
			"$2\r\nid\r\n:0\r\n"
			"$4\r\nmode\r\n$10\r\nstandalone\r\n"
			"$4\r\nrole\r\n$6\r\nmaster\r\n"
			"$7\r\nmodules\r\n*0\r\n",
			response_length);
	}
	if (pglc_resp_arg_equals(&args[0], "INFO"))
	{
		const char *info =
			"# Server\r\n"
			"server:pg_local_cache\r\n"
			"pg_local_cache_version:" PGLC_VERSION "\r\n"
			"redis_mode:standalone\r\n";

		if (argc != 1 && argc != 2)
			return pglc_resp_error("ERR wrong number of arguments for INFO",
								  response_length);
		return pglc_resp_bulk(info, strlen(info), response_length);
	}
	if (pglc_resp_arg_equals(&args[0], "QUIT"))
	{
		*close_after = true;
		return pglc_resp_simple("OK", response_length);
	}
	if (pglc_resp_arg_equals(&args[0], "CLIENT"))
	{
		if (argc == 4 && pglc_resp_arg_equals(&args[1], "SETINFO"))
			return pglc_resp_simple("OK", response_length);
		if (argc == 3 && pglc_resp_arg_equals(&args[1], "SETNAME"))
			return pglc_resp_simple("OK", response_length);
		if (argc == 2 && pglc_resp_arg_equals(&args[1], "GETNAME"))
			return pglc_resp_null(response_length);
		if (argc == 2 && pglc_resp_arg_equals(&args[1], "ID"))
			return pglc_resp_integer((int64) MyProcPid, response_length);
		return pglc_resp_error("ERR unsupported CLIENT subcommand",
							  response_length);
	}
	if (pglc_resp_arg_equals(&args[0], "COMMAND"))
		return raw_response("*0\r\n", response_length);
	if (pglc_resp_arg_equals(&args[0], "SELECT"))
	{
		if (argc == 2 && args[1].len == 1 && args[1].data[0] == '0')
			return pglc_resp_simple("OK", response_length);
		return pglc_resp_error("ERR only RESP database 0 is supported",
							  response_length);
	}
	if (pglc_resp_arg_equals(&args[0], "STAT") ||
		pglc_resp_arg_equals(&args[0], "STATS"))
	{
		char	   *json;

		if (argc != 1)
			return pglc_resp_error("ERR wrong number of arguments for STAT",
								  response_length);
		json = worker_stats_json();
		return pglc_resp_bulk(json, strlen(json), response_length);
	}
	if (pglc_resp_arg_equals(&args[0], "INVALIDATE"))
	{
		char	   *scope;
		const char *database_name = pglc_database;
		char	   *raw_invalidate_key = NULL;
		char	   *invalidate_error = NULL;
		char	   *canonical = NULL;
		Datum		key_values[PGLC_MAX_KEY_COLUMNS];
		PgLocalCacheMapping *invalidate_mapping = NULL;
		uint64		count;

		if (argc != 2 || args[1].len == 0 ||
			args[1].len >= PGLC_REQUEST_MAX ||
			memchr(args[1].data, '\0', args[1].len) != NULL)
			return pglc_resp_error("ERR INVALIDATE expects one cache scope",
								  response_length);
		scope = pnstrdup(args[1].data, args[1].len);
		pg_verifymbstr(scope, args[1].len, false);
		if (strcmp(scope, "CRUD") == 0)
			count = pglc_cache_invalidate_all();
		else if (strcmp(scope, psprintf("CRUD:%s", database_name)) == 0)
			count = pglc_cache_invalidate_database(MyDatabaseId);
		else if (strncmp(scope, "CRUD:", 5) == 0)
		{
			if (resolve_wire_key(&args[1], &invalidate_mapping,
								 &raw_invalidate_key, &invalidate_error))
			{
				if (!canonicalize_key(invalidate_mapping, raw_invalidate_key,
									  key_values, &canonical,
									  &invalidate_error))
					return pglc_resp_error(invalidate_error, response_length);
				count = pglc_cache_invalidate_key(invalidate_mapping, canonical);
			}
			else
			{
				int			i;

				count = 0;
				for (i = 0; i < worker_mapping_count; i++)
				{
					char	   *table_scope;

					table_scope = psprintf("CRUD:%s.%s.%s",
							database_name, worker_mappings[i].schema_name,
							worker_mappings[i].relation_name);

					if (strcmp(scope, table_scope) == 0)
					{
						invalidate_mapping = &worker_mappings[i];
						break;
					}
				}
				if (invalidate_mapping == NULL)
					return pglc_resp_error(invalidate_error != NULL ?
						invalidate_error : "ERR unknown cache scope",
						response_length);
				count = pglc_cache_invalidate_namespace(MyDatabaseId,
											   invalidate_mapping->nspace);
			}
		}
		else
			return pglc_resp_error("ERR invalid CRUD cache scope",
								  response_length);
		return pglc_resp_integer((int64) count, response_length);
	}

	return pglc_resp_error("ERR unsupported command", response_length);
}

static bool
resolve_wire_key(const PgLocalCacheRespArg *wire_key,
				 PgLocalCacheMapping **mapping, char **raw_key,
				 char **error)
{
	Size		key_length;
	const char *database_name = pglc_database;
	int			i;

	*mapping = NULL;
	*raw_key = NULL;
	if (wire_key->len == 0 || wire_key->len >= PGLC_REQUEST_MAX)
	{
		*error = "ERR invalid key";
		return false;
	}
	if (memchr(wire_key->data, '\0', wire_key->len) != NULL)
	{
		*error = "ERR NUL bytes are not supported in keys";
		return false;
	}

	pg_verifymbstr(wire_key->data, wire_key->len, false);
	if (wire_key->len > 5 && memcmp(wire_key->data, "CRUD:", 5) == 0)
	{
		for (i = 0; i < worker_mapping_count; i++)
		{
			PgLocalCacheMapping *candidate = &worker_mappings[i];
			char	   *prefix = psprintf("CRUD:%s.%s.%s:", database_name,
									  candidate->schema_name,
									  candidate->relation_name);
			Size		prefix_length = strlen(prefix);

			if (wire_key->len <= prefix_length ||
				memcmp(wire_key->data, prefix, prefix_length) != 0)
				continue;
			key_length = wire_key->len - prefix_length;
			if (wire_key->data[prefix_length] != '{' ||
				wire_key->data[wire_key->len - 1] != '}')
			{
				*error = "ERR key must end with a primary-key JSON object";
				return false;
			}
			*mapping = candidate;
			*raw_key = pnstrdup(wire_key->data + prefix_length, key_length);
			return true;
		}
		{
			char	   *database_prefix = psprintf("CRUD:%s.", database_name);
			Size		database_prefix_length = strlen(database_prefix);

			if (wire_key->len < database_prefix_length ||
				memcmp(wire_key->data, database_prefix,
					   database_prefix_length) != 0)
				*error = "ERR key targets a different database";
			else
				*error = "ERR unknown table mapping";
		}
		return false;
	}

	*error = "ERR key must use CRUD:database.schema.table:{primary-key-json}";
	return false;
}

static char *
jsonb_key_value_as_cstring(const JsonbValue *value, const char *column_name,
						   char **error)
{
	switch (value->type)
	{
		case jbvString:
			return pnstrdup(value->val.string.val, value->val.string.len);
		case jbvNumeric:
			return DatumGetCString(DirectFunctionCall1(
				numeric_out, NumericGetDatum(value->val.numeric)));
		case jbvBool:
			return pstrdup(value->val.boolean ? "true" : "false");
		case jbvNull:
			*error = psprintf("ERR primary-key field \"%s\" cannot be null",
							  column_name);
			return NULL;
		default:
			*error = psprintf(
				"ERR primary-key field \"%s\" must be a JSON scalar",
				column_name);
			return NULL;
	}
}

bool
canonicalize_key(PgLocalCacheMapping *mapping, const char *raw_key,
				 Datum *key_values, char **canonical, char **error)
{
	Jsonb	   *key_object = NULL;
	bool		nulls[PGLC_MAX_KEY_COLUMNS] = {false};
	char	   *result;
	Size		result_length;
	int			i;

	key_object = DatumGetJsonbP(DirectFunctionCall1(
		jsonb_in, CStringGetDatum(raw_key)));
	if (!JB_ROOT_IS_OBJECT(key_object))
	{
		*error = "ERR primary key must be a JSON object";
		return false;
	}
	if (JB_ROOT_COUNT(key_object) != mapping->key_count)
	{
		*error = psprintf(
			"ERR primary-key JSON must contain exactly %d field%s",
			mapping->key_count, mapping->key_count == 1 ? "" : "s");
		return false;
	}

	for (i = 0; i < mapping->key_count; i++)
	{
		char	   *input;
		JsonbValue found;
		JsonbValue *value = getKeyJsonValueFromContainer(
			&key_object->root, mapping->key_columns[i],
			strlen(mapping->key_columns[i]), &found);

		if (value == NULL)
		{
			*error = psprintf("ERR missing primary-key field \"%s\"",
							  mapping->key_columns[i]);
			return false;
		}
		input = jsonb_key_value_as_cstring(
			value, mapping->key_columns[i], error);
		if (input == NULL)
			return false;

		key_values[i] = InputFunctionCall(&mapping->key_inputs[i], input,
										 mapping->key_ioparams[i],
										 mapping->key_typmods[i]);
	}
	result = palloc(PGLC_KEY_MAX);
	if (!pglc_canonical_key(key_values, nulls, mapping->key_count,
						 mapping->key_outputs, result, PGLC_KEY_MAX,
						 &result_length))
	{
		*error = "ERR canonical primary key is too long";
		return false;
	}
	*canonical = result;
	return true;
}

static bool
row_json_validate(PgLocalCacheMapping *mapping, Jsonb *row,
				  Datum *key_values, char **error)
{
	JsonbIterator *iterator;
	JsonbIteratorToken token;
	JsonbValue value;
	int			i;

	if (!JB_ROOT_IS_OBJECT(row))
	{
		*error = "ERR whole-row SET value must be a JSON object";
		return false;
	}

	iterator = JsonbIteratorInit(&row->root);
	token = JsonbIteratorNext(&iterator, &value, true);
	Assert(token == WJB_BEGIN_OBJECT);
	while ((token = JsonbIteratorNext(&iterator, &value, true)) != WJB_DONE)
	{
		if (token == WJB_END_OBJECT)
			break;
		if (token == WJB_KEY)
		{
			char	   *column_name;

			if (value.val.string.len >= NAMEDATALEN)
			{
				*error = "ERR row JSON contains an unknown column";
				return false;
			}
			column_name = pnstrdup(value.val.string.val,
								 value.val.string.len);
			if (get_attnum(mapping->relation_oid, column_name) <= 0)
			{
				*error = psprintf("ERR row JSON contains unknown column \"%s\"",
								  column_name);
				return false;
			}
		}
	}

	for (i = 0; i < mapping->key_count; i++)
	{
		JsonbValue found;
		JsonbValue *json_value = getKeyJsonValueFromContainer(
			&row->root, mapping->key_columns[i],
			strlen(mapping->key_columns[i]), &found);
		char	   *input;
		Datum		row_key;
		char	   *expected;
		char	   *actual;

		/* Wire payloads may omit PK fields; the wire key supplies them. */
		if (json_value == NULL)
			continue;
		input = jsonb_key_value_as_cstring(
			json_value, mapping->key_columns[i], error);
		if (input == NULL)
			return false;
		row_key = InputFunctionCall(&mapping->key_inputs[i], input,
								mapping->key_ioparams[i],
								mapping->key_typmods[i]);
		expected = OutputFunctionCall(&mapping->key_outputs[i], key_values[i]);
		actual = OutputFunctionCall(&mapping->key_outputs[i], row_key);
		if (strcmp(expected, actual) != 0)
		{
			*error = psprintf(
				"ERR row primary-key field \"%s\" does not match the wire key",
				mapping->key_columns[i]);
			return false;
		}
	}
	return true;
}

static bool
cached_row_json(PgLocalCacheMapping *mapping,
				const char *payload, Size payload_length,
				char **json, Size *json_length)
{
	const char *cached_json;

	if (!pglc_row_payload_get_json_checked(payload, payload_length,
										mapping->row_desc->tdtypeid,
										mapping->row_desc->tdtypmod,
										mapping->row_desc->natts,
										mapping->row_descriptor_fingerprint,
										&cached_json, json_length))
		return false;
	*json = (char *) cached_json;
	return true;
}

static void
note_fast_path_fallback(PgLocalCacheFastPathFallbackReason reason)
{
	PgLocalCacheWorkerStats *stats =
		&pglc_shared->stats_shards[worker_slot];
	pg_atomic_uint64 *counter;

	switch (reason)
	{
		case PGLC_FAST_PATH_FALLBACK_KEY_FORM:
			counter = &stats->fast_path_fallback_key_form;
			break;
		case PGLC_FAST_PATH_FALLBACK_MAPPING_SHAPE:
			counter = &stats->fast_path_fallback_mapping_shape;
			break;
		case PGLC_FAST_PATH_FALLBACK_MULTI_KEY:
			counter = &stats->fast_path_fallback_multi_key;
			break;
		case PGLC_FAST_PATH_FALLBACK_CACHE_STATE:
		default:
			counter = &stats->fast_path_fallback_cache_state;
			break;
	}
	pg_atomic_fetch_add_u64(counter, 1);
}

static bool
fast_path_mapping_shape_supported(const PgLocalCacheMapping *mapping)
{
	Oid			key_type;

	if (mapping->key_count != 1 || mapping->key_typmods[0] != -1)
		return false;
	key_type = mapping->key_types[0];
	return key_type == PGLC_KEY_SCAN_INT2OID ||
		key_type == PGLC_KEY_SCAN_INT4OID ||
		key_type == PGLC_KEY_SCAN_INT8OID ||
		key_type == PGLC_KEY_SCAN_TEXTOID ||
		key_type == PGLC_KEY_SCAN_VARCHAROID;
}

bool
try_fast_read_hit(PgLocalCacheClient *client, PgLocalCacheRespArg *args,
				  int argc)
{
	const PgLocalCacheRespArg *wire_key;
	Size		database_length;
	Size		database_prefix_length;
	bool		database_prefix_matches;
	bool		is_get;
	bool		is_mget;
	int			i;

#ifdef PGLC_TEST_HOOKS
	/* Pause-hook race tests need the general lookup path and its hook points. */
	if (pglc_test_pause_configured())
		return false;
#endif
	if (argc <= 0)
		return false;
	is_get = pglc_resp_arg_equals(&args[0], "GET");
	is_mget = !is_get && pglc_resp_arg_equals(&args[0], "MGET");
	if (!is_get && !is_mget)
		return false;
	if (argc != 2)
	{
		if (is_mget)
			note_fast_path_fallback(PGLC_FAST_PATH_FALLBACK_MULTI_KEY);
		return false;
	}
	if (!client->authenticated || !pglc_cache_is_enabled() ||
		pglc_database == NULL)
	{
		note_fast_path_fallback(PGLC_FAST_PATH_FALLBACK_CACHE_STATE);
		return false;
	}
	wire_key = &args[1];
	if (wire_key->len == 0 || wire_key->len >= PGLC_REQUEST_MAX ||
		memchr(wire_key->data, '\0', wire_key->len) != NULL)
	{
		note_fast_path_fallback(PGLC_FAST_PATH_FALLBACK_KEY_FORM);
		return false;
	}
	database_length = strlen(pglc_database);
	database_prefix_length = 5 + database_length + 1;
	database_prefix_matches = wire_key->len >= database_prefix_length &&
		memcmp(wire_key->data, "CRUD:", 5) == 0 &&
		memcmp(wire_key->data + 5, pglc_database, database_length) == 0 &&
		wire_key->data[5 + database_length] == '.';

	for (i = 0; i < worker_mapping_count; i++)
	{
		PgLocalCacheMapping *mapping = &worker_mappings[i];
		Size		schema_length = strlen(mapping->schema_name);
		Size		relation_length = strlen(mapping->relation_name);
		Size		prefix_length = 5 + database_length + 1 + schema_length +
			1 + relation_length + 1;
		Size		position = 0;
		const char *raw_json;
		Size		raw_json_length;
		char		prefix[PGLC_NAMESPACE_MAX + 3 * NAMEDATALEN + 8];
		Size		prefix_used = 0;
		char	   *json = NULL;
		Size		json_length = 0;
		Size		cached_length;
		bool		negative;
		TransactionId source_xmin;
		bool		hit;
		Size		response_length = 0;
		Size		available;

		if (wire_key->len < prefix_length)
			continue;
		memcpy(prefix + prefix_used, "CRUD:", 5);
		prefix_used += 5;
		memcpy(prefix + prefix_used, pglc_database, database_length);
		prefix_used += database_length;
		prefix[prefix_used++] = '.';
		memcpy(prefix + prefix_used, mapping->schema_name, schema_length);
		prefix_used += schema_length;
		prefix[prefix_used++] = '.';
		memcpy(prefix + prefix_used, mapping->relation_name, relation_length);
		prefix_used += relation_length;
		prefix[prefix_used++] = ':';
		Assert(prefix_used == prefix_length);
		if (memcmp(wire_key->data, prefix, prefix_length) != 0)
			continue;
		if (!fast_path_mapping_shape_supported(mapping))
		{
			note_fast_path_fallback(
				PGLC_FAST_PATH_FALLBACK_MAPPING_SHAPE);
			return false;
		}
		if (wire_key->len <= prefix_length)
		{
			note_fast_path_fallback(PGLC_FAST_PATH_FALLBACK_KEY_FORM);
			return false;
		}
		raw_json = wire_key->data + prefix_length;
		raw_json_length = wire_key->len - prefix_length;
		if (raw_json_length < 2 || raw_json[0] != '{' ||
			raw_json[raw_json_length - 1] != '}')
		{
			note_fast_path_fallback(PGLC_FAST_PATH_FALLBACK_KEY_FORM);
			return false;
		}
		if (!pglc_key_scan_json_single(raw_json, raw_json_length,
									   mapping->key_columns[0],
									   strlen(mapping->key_columns[0]),
									   mapping->key_types[0],
									   mapping->key_typmods[0],
									   GetDatabaseEncoding() == PG_UTF8,
									   worker_hit_scratch.canonical,
									   sizeof(worker_hit_scratch.canonical),
									   &position))
		{
			note_fast_path_fallback(PGLC_FAST_PATH_FALLBACK_KEY_FORM);
			return false;
		}

		worker_hit_scratch.mapping = mapping;
		hit = pglc_cache_lookup_quiet(mapping,
									 worker_hit_scratch.canonical,
									 worker_hit_scratch.value,
									 sizeof(worker_hit_scratch.value),
									 &cached_length, &negative,
									 &source_xmin,
									 &worker_hit_scratch.token);
		if (!hit)
		{
			note_fast_path_fallback(
				PGLC_FAST_PATH_FALLBACK_CACHE_STATE);
			return false;
		}
		if (!negative && !cached_row_json(mapping, worker_hit_scratch.value,
										 cached_length, &json, &json_length))
		{
			(void) pglc_cache_invalidate_key(mapping,
											 worker_hit_scratch.canonical);
			note_fast_path_fallback(
				PGLC_FAST_PATH_FALLBACK_CACHE_STATE);
			return false;
		}
		if (client->output_sent != 0 ||
			client->output_used > PGLC_OUTPUT_BUFFER_MAX)
		{
			note_fast_path_fallback(
				PGLC_FAST_PATH_FALLBACK_CACHE_STATE);
			return false;
		}
		available = PGLC_OUTPUT_BUFFER_MAX - client->output_used;
		if ((!is_get &&
			 !pglc_resp_write_array(client->output + client->output_used,
									available, &response_length, 1,
									PGLC_RESPONSE_MAX)) ||
			(negative ? !pglc_resp_write_null(
				 client->output + client->output_used, available,
				 &response_length, PGLC_RESPONSE_MAX) :
			 !pglc_resp_write_bulk(client->output + client->output_used,
								available, &response_length, json,
								json_length, PGLC_RESPONSE_MAX)))
		{
			note_fast_path_fallback(
				PGLC_FAST_PATH_FALLBACK_CACHE_STATE);
			return false;
		}
		client->output_used += response_length;
		client->output_ready = true;
		pg_atomic_fetch_add_u64(
			&pglc_shared->stats_shards[worker_slot].fast_path_hits, 1);
		if (!client->retrying_deferred_miss)
			pg_atomic_fetch_add_u64(
				&pglc_shared->stats_shards[worker_slot].client_mget_keys, 1);
		note_resp_cache_lookup(true, negative);
		return true;
	}
	note_fast_path_fallback(database_prefix_matches ?
		PGLC_FAST_PATH_FALLBACK_MAPPING_SHAPE :
		PGLC_FAST_PATH_FALLBACK_KEY_FORM);
	return false;
}

/*
 * A source row may be wider than one fixed-size cache entry.  An MGET element
 * must still return it from PostgreSQL, so render it in a bounded temporary
 * context and simply skip cache admission.  Inspect every source attribute
 * before row_to_json: a composite can contain tiny external TOAST pointers
 * whose referenced values are much larger than the top-level record Datum.
 */
static bool
source_row_json(TupleTableSlot *slot, TupleDesc descriptor, Datum row,
				MemoryContext result_context,
				char **json, Size *json_length)
{
	MemoryContext old_context = CurrentMemoryContext;
	MemoryContext temporary_context;
	char	   *copy = NULL;
	Size		raw_attribute_bytes = 0;
	int		attribute_number;

	*json = NULL;
	*json_length = 0;
	if (slot == NULL || descriptor == NULL ||
		slot->tts_tupleDescriptor == NULL ||
		slot->tts_tupleDescriptor->natts != descriptor->natts)
		return false;
	slot_getallattrs(slot);
	for (attribute_number = 0; attribute_number < descriptor->natts;
		 attribute_number++)
	{
		Form_pg_attribute attribute;
		Size		attribute_size;

		if (slot->tts_isnull[attribute_number])
			continue;
		attribute = TupleDescAttr(descriptor, attribute_number);
		if (attribute->attlen > 0)
			attribute_size = attribute->attlen;
		else if (attribute->attlen == -1)
			attribute_size = toast_raw_datum_size(
				slot->tts_values[attribute_number]);
		else
			attribute_size = strlen(DatumGetCString(
				slot->tts_values[attribute_number])) + 1;
		if (attribute_size > PGLC_RESPONSE_VALUE_MAX ||
			raw_attribute_bytes > PGLC_RESPONSE_VALUE_MAX - attribute_size)
			return false;
		raw_attribute_bytes += attribute_size;
	}

	temporary_context = AllocSetContextCreate(old_context,
		"pg_local_cache source row json",
		ALLOCSET_SMALL_SIZES);
	PG_TRY();
	{
		Datum		json_datum;
		text	   *json_text;
		const char *rendered;
		Size		rendered_length;

		MemoryContextSwitchTo(temporary_context);
		json_datum = OidFunctionCall1(F_ROW_TO_JSON_RECORD, row);
		json_text = DatumGetTextPP(json_datum);
		rendered = VARDATA_ANY(json_text);
		rendered_length = VARSIZE_ANY_EXHDR(json_text);
		if (rendered_length <= PGLC_RESPONSE_VALUE_MAX)
		{
			MemoryContextSwitchTo(result_context);
			copy = palloc(rendered_length + 1);
			memcpy(copy, rendered, rendered_length);
			copy[rendered_length] = '\0';
			*json = copy;
			*json_length = rendered_length;
		}
		MemoryContextSwitchTo(old_context);
	}
	PG_CATCH();
	{
		MemoryContextSwitchTo(old_context);
		MemoryContextDelete(temporary_context);
		PG_RE_THROW();
	}
	PG_END_TRY();
	MemoryContextDelete(temporary_context);
	return copy != NULL;
}

void
abort_spi_transaction(MemoryContext caller_context)
{
	if (IsTransactionState())
		AbortCurrentTransaction();
	MemoryContextSwitchTo(caller_context);
}

MemoryContext
begin_spi_transaction(int statement_timeout_ms)
{
	MemoryContext caller_context = CurrentMemoryContext;
	char		timeout[32];

	Assert(statement_timeout_ms > 0);
	PG_TRY();
	{
		StartTransactionCommand();
		if (SPI_connect() != SPI_OK_CONNECT)
			elog(ERROR, "pg_local_cache could not connect to SPI");
		PushActiveSnapshot(GetTransactionSnapshot());

		snprintf(timeout, sizeof(timeout), "%d", statement_timeout_ms);
		(void) set_config_option("statement_timeout", timeout,
							 PGC_USERSET, PGC_S_SESSION,
							 GUC_ACTION_LOCAL, true, ERROR, false);
		snprintf(timeout, sizeof(timeout), "%d", pglc_lock_timeout_ms);
		(void) set_config_option("lock_timeout", timeout,
							 PGC_USERSET, PGC_S_SESSION,
							 GUC_ACTION_LOCAL, true, ERROR, false);
		enable_timeout_after(STATEMENT_TIMEOUT, statement_timeout_ms);
	}
	PG_CATCH();
	{
		abort_spi_transaction(caller_context);
		PG_RE_THROW();
	}
	PG_END_TRY();
	return caller_context;
}

/*
 * Begin a source-read transaction only after all source relations have been
 * conditionally locked.  A failed conditional lock aborts the empty
 * transaction, which releases only the AccessShareLocks acquired by this
 * request, without entering SPI or waiting on the relation lock.
 */
static MemoryContext
begin_mget_spi_transaction(int statement_timeout_ms,
							 PgLocalCacheMgetItem *items, int item_count,
							 PgLocalCacheMapping *single_mapping,
							 bool *relation_locked)
{
	MemoryContext caller_context = CurrentMemoryContext;
	Oid			relation_oids[PGLC_MGET_MAX_KEYS];
	int			relation_count = 0;
	int			item_index;
	char		timeout[32];

	Assert(statement_timeout_ms > 0);
	*relation_locked = false;
	PG_TRY();
	{
		StartTransactionCommand();
		if (single_mapping != NULL)
		{
			relation_oids[relation_count++] = single_mapping->relation_oid;
		}
		else
		{
			for (item_index = 0; item_index < item_count; item_index++)
			{
				PgLocalCacheMgetItem *item = &items[item_index];
				int			prior;
				bool		already_locked = false;

				if (item->result_ready || item->deferred)
					continue;
				for (prior = 0; prior < relation_count; prior++)
				{
					if (relation_oids[prior] == item->mapping->relation_oid)
					{
						already_locked = true;
						break;
					}
				}
				if (!already_locked)
					relation_oids[relation_count++] =
						item->mapping->relation_oid;
			}
		}

		for (item_index = 0; item_index < relation_count; item_index++)
		{
			if (!ConditionalLockRelationOid(relation_oids[item_index],
											AccessShareLock))
			{
				abort_spi_transaction(caller_context);
				*relation_locked = true;
				break;
			}
		}
		if (!*relation_locked)
		{
			if (SPI_connect() != SPI_OK_CONNECT)
				elog(ERROR, "pg_local_cache could not connect to SPI");
			PushActiveSnapshot(GetTransactionSnapshot());

			snprintf(timeout, sizeof(timeout), "%d", statement_timeout_ms);
			(void) set_config_option("statement_timeout", timeout,
								 PGC_USERSET, PGC_S_SESSION,
								 GUC_ACTION_LOCAL, true, ERROR, false);
			snprintf(timeout, sizeof(timeout), "%d", pglc_lock_timeout_ms);
			(void) set_config_option("lock_timeout", timeout,
								 PGC_USERSET, PGC_S_SESSION,
								 GUC_ACTION_LOCAL, true, ERROR, false);
			enable_timeout_after(STATEMENT_TIMEOUT, statement_timeout_ms);
		}
	}
	PG_CATCH();
	{
		abort_spi_transaction(caller_context);
		PG_RE_THROW();
	}
	PG_END_TRY();
	if (*relation_locked)
		return NULL;
	return caller_context;
}

static void
ensure_mapping_current(const PgLocalCacheMapping *mapping)
{
	if (mapping->config_generation != pglc_config_generation())
		ereport(ERROR,
				(errcode(ERRCODE_T_R_SERIALIZATION_FAILURE),
				 errmsg("pg_local_cache mapping changed while the command was running"),
				 errhint("Retry the command.")));
}

void
commit_spi_transaction(MemoryContext caller_context)
{
	PG_TRY();
	{
		PopActiveSnapshot();
		if (SPI_finish() != SPI_OK_FINISH)
			elog(ERROR, "pg_local_cache could not finish SPI");
		if (get_timeout_active(STATEMENT_TIMEOUT))
			disable_timeout(STATEMENT_TIMEOUT, false);
		(void) get_timeout_indicator(STATEMENT_TIMEOUT, true);
		CommitTransactionCommand();
	}
	PG_CATCH();
	{
		abort_spi_transaction(caller_context);
		PG_RE_THROW();
	}
	PG_END_TRY();
	MemoryContextSwitchTo(caller_context);
}

static void
note_resp_cache_lookup(bool hit, bool negative)
{
	if (hit)
	{
		pg_atomic_fetch_add_u64(
			&pglc_shared->stats_shards[worker_slot].cache_hits, 1);
		if (negative)
			pg_atomic_fetch_add_u64(
				&pglc_shared->stats_shards[worker_slot].negative_hits, 1);
	}
	else
		pg_atomic_fetch_add_u64(
			&pglc_shared->stats_shards[worker_slot].cache_misses, 1);
}

static bool
mget_quiet_lookup(PgLocalCacheMgetItem *item, bool count_lookup)
{
	char		cached_value[PGLC_VALUE_MAX];
	Size		cached_length;
	bool		negative;
	TransactionId source_xmin;
	bool		hit;

	hit = pglc_cache_lookup_quiet(item->mapping, item->canonical,
								 cached_value, sizeof(cached_value),
								 &cached_length, &negative, &source_xmin,
								 &item->token);
	if (hit)
	{
		if (negative)
		{
			if (count_lookup)
				note_resp_cache_lookup(true, true);
			else
				pglc_note_singleflight_reuse();
			item->null_result = true;
			item->result_ready = true;
			item->response_element = pglc_resp_null(
				&item->response_element_length);
			return true;
		}
		if (cached_row_json(item->mapping, cached_value, cached_length,
							&item->json,
							&item->json_length))
		{
			if (count_lookup)
				note_resp_cache_lookup(true, false);
			else
				pglc_note_singleflight_reuse();
			item->result_ready = true;
			item->response_element = pglc_resp_bulk(item->json,
				item->json_length, &item->response_element_length);
			return true;
		}

		/* Corrupt or descriptor-stale payloads are never exposed. */
		(void) pglc_cache_invalidate_key(item->mapping, item->canonical);
		(void) pglc_cache_lookup_quiet(item->mapping, item->canonical,
									cached_value, sizeof(cached_value),
									&cached_length, &negative, &source_xmin,
									&item->token);
	}
	if (count_lookup)
		note_resp_cache_lookup(false, false);
	return false;
}

static void
mget_release_claims(PgLocalCacheMgetItem *items, int item_count)
{
	int			i;

	for (i = 0; i < item_count; i++)
	{
		if (items[i].owns_load)
		{
			pglc_cache_release_load(items[i].mapping, items[i].canonical,
								&items[i].token, items[i].load_id);
			items[i].owns_load = false;
		}
	}
}

static Size
mget_decimal_digits(Size value)
{
	Size		digits = 1;

	while (value >= 10)
	{
		value /= 10;
		digits++;
	}
	return digits;
}

static bool
mget_account_result(PgLocalCacheMgetItem *item, Size *response_size)
{
	Size		element_length;

	if (item->response_element != NULL)
		element_length = item->response_element_length;
	else if (item->null_result)
		element_length = 5; /* $-1\r\n */
	else
		element_length = 1 + mget_decimal_digits(item->json_length) + 2 +
			item->json_length + 2;

	if (element_length > PGLC_RESPONSE_MAX ||
		item->response_slots >
		(PGLC_RESPONSE_MAX - *response_size) / element_length)
		return false;
	*response_size += element_length * item->response_slots;
	return true;
}

static void
mget_read_one(PgLocalCacheMgetItem *item, MemoryContext result_context)
{
	char		cached_value[PGLC_VALUE_MAX];
	Size		database_payload_length = 0;
	bool		database_payload_cacheable = false;

	ensure_mapping_current(item->mapping);
	pg_atomic_fetch_add_u64(
		&pglc_shared->stats_shards[worker_slot].pass_to_main, 1);
	if (SPI_execute_plan(item->mapping->get_plan, item->key_values,
						 NULL, true, 1) != SPI_OK_SELECT)
		elog(ERROR, "pg_local_cache MGET plan failed");
	ensure_mapping_current(item->mapping);
	item->database_read = true;
	if (SPI_processed != 1)
	{
		item->null_result = true;
		item->result_ready = true;
		return;
	}
	{
		bool		xmin_is_null;
		Datum		xmin_value;
		Datum		row_value;
		bool		row_is_null;
		TupleTableSlot *row_slot;
		char	   *rendered_json;
		Size		rendered_json_length;

		row_value = SPI_getbinval(SPI_tuptable->vals[0], SPI_tuptable->tupdesc,
								 1, &row_is_null);
		if (row_is_null)
			elog(ERROR, "pg_local_cache whole row unexpectedly became NULL");
		row_slot = MakeSingleTupleTableSlot(item->mapping->row_desc,
											&TTSOpsVirtual);
		ExecStoreHeapTupleDatum(row_value, row_slot);
		if (!source_row_json(row_slot, item->mapping->row_desc,
							 row_value, result_context,
							 &rendered_json, &rendered_json_length))
			ereport(ERROR,
					(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
					 errmsg("row JSON exceeds the RESP limit of %d bytes",
							PGLC_RESPONSE_VALUE_MAX)));
		database_payload_cacheable = pglc_row_payload_encode(
			item->mapping->row_desc->tdtypeid,
			item->mapping->row_desc->tdtypmod,
			(uint32) item->mapping->row_desc->natts,
			item->mapping->row_descriptor_fingerprint,
			rendered_json, rendered_json_length,
			cached_value, sizeof(cached_value), &database_payload_length);
		ExecDropSingleTupleTableSlot(row_slot);
		if (database_payload_cacheable)
		{
			item->payload = MemoryContextAlloc(result_context,
										 database_payload_length);
			memcpy(item->payload, cached_value, database_payload_length);
			item->payload_length = database_payload_length;
			item->payload_cacheable = true;
		}
		item->json = MemoryContextAlloc(result_context,
										 rendered_json_length + 1);
		memcpy(item->json, rendered_json, rendered_json_length);
		item->json[rendered_json_length] = '\0';
		item->json_length = rendered_json_length;
		xmin_value = SPI_getbinval(SPI_tuptable->vals[0], SPI_tuptable->tupdesc,
								  2, &xmin_is_null);
		if (xmin_is_null)
			elog(ERROR, "pg_local_cache row xmin unexpectedly became NULL");
		item->database_xmin = (TransactionId) DatumGetUInt32(xmin_value);
		item->result_ready = true;
	}
}

static char *
command_mget_one(PgLocalCacheMapping *mapping, const char *canonical,
					Datum *key_values, TimestampTz deadline,
					const char *deadline_error,
					bool waiter_already_counted,
					bool *relation_locked,
					Size *response_length)
{
	char		cached_value[PGLC_VALUE_MAX];
	Size		cached_length;
	bool		negative;
	TransactionId source_xmin;
	PgLocalCacheReadToken token;
	bool		cache_enabled;
	bool		hit;
	bool		owns_load = false;
	bool		waiter_counted = waiter_already_counted;
	uint64		load_id = 0;
	TimestampTz wait_started;
	int			retry_count = 0;
	char	   *database_value = NULL;
	Size		database_value_length = 0;
	Size		database_payload_length = 0;
	bool		database_payload_cacheable = false;
	TransactionId database_xmin = InvalidTransactionId;
	MemoryContext transaction_context;
	MemoryContext result_context = CurrentMemoryContext;
	int			statement_timeout_ms = pglc_statement_timeout_ms;

	if (deadline != 0 && GetCurrentTimestamp() >= deadline)
		return pglc_resp_error(deadline_error, response_length);

	cache_enabled = pglc_cache_is_enabled();
	if (cache_enabled)
	{
		hit = pglc_cache_lookup_quiet(mapping, canonical,
									 cached_value, sizeof(cached_value),
									 &cached_length, &negative, &source_xmin,
									 &token);
		if (hit)
		{
			if (negative)
			{
				note_resp_cache_lookup(true, true);
				return pglc_resp_null(response_length);
			}
			{
				char	   *json;
				Size		json_length;

				if (cached_row_json(mapping, cached_value, cached_length,
									&json, &json_length))
				{
					note_resp_cache_lookup(true, false);
					return pglc_resp_bulk(json, json_length, response_length);
				}

				/* Corrupt or descriptor-stale payloads are never exposed. */
				(void) pglc_cache_invalidate_key(mapping, canonical);
				(void) pglc_cache_lookup_quiet(mapping, canonical,
										  cached_value, sizeof(cached_value),
										  &cached_length, &negative, &source_xmin,
										  &token);
			}
		}
		note_resp_cache_lookup(false, false);

		wait_started = GetCurrentTimestamp();
		for (;;)
		{
			PgLocalCacheLoadClaim claim;

			if (deadline != 0 && GetCurrentTimestamp() >= deadline)
				return pglc_resp_error(deadline_error, response_length);
			claim = pglc_cache_claim_load(mapping, canonical, &token, &load_id);

			if (claim == PGLC_LOAD_OWNER)
			{
				owns_load = true;
				break;
			}
			if (claim == PGLC_LOAD_BYPASS)
				break;
			if (claim == PGLC_LOAD_WAIT && !waiter_counted)
			{
				pglc_note_singleflight_waiter();
				waiter_counted = true;
			}
			if (claim == PGLC_LOAD_RETRY &&
				++retry_count >= PGLC_MAX_LOAD_RETRIES)
				break;

			hit = pglc_cache_lookup_quiet(mapping, canonical,
										 cached_value, sizeof(cached_value),
										 &cached_length, &negative, &source_xmin,
										 &token);
			if (hit)
			{
				if (negative)
				{
					pglc_note_singleflight_reuse();
					return pglc_resp_null(response_length);
				}
				{
					char	   *json;
					Size		json_length;

					if (cached_row_json(mapping, cached_value, cached_length,
										&json, &json_length))
					{
						pglc_note_singleflight_reuse();
						return pglc_resp_bulk(json, json_length,
										  response_length);
					}
					(void) pglc_cache_invalidate_key(mapping, canonical);
					(void) pglc_cache_lookup_quiet(mapping, canonical,
										  cached_value, sizeof(cached_value),
										  &cached_length, &negative,
										  &source_xmin, &token);
					if (deadline != 0 && GetCurrentTimestamp() >= deadline)
						break;
					if (TimestampDifferenceExceeds(wait_started,
											   GetCurrentTimestamp(),
											   pglc_singleflight_wait_ms))
					{
						if (claim == PGLC_LOAD_WAIT)
							pglc_note_singleflight_timeout();
						break;
					}
					continue;
				}
			}
			if (TimestampDifferenceExceeds(wait_started, GetCurrentTimestamp(),
									   pglc_singleflight_wait_ms))
			{
				if (claim == PGLC_LOAD_WAIT)
				{
					pglc_note_singleflight_timeout();
				}
				break;
			}
			if (claim == PGLC_LOAD_RETRY)
				continue;
			(void) WaitLatch(MyLatch,
							 WL_LATCH_SET | WL_TIMEOUT | WL_EXIT_ON_PM_DEATH,
							 1L, PG_WAIT_EXTENSION);
			ResetLatch(MyLatch);
			CHECK_FOR_INTERRUPTS();
		}
	}
	if (deadline != 0)
	{
		long		remaining_ms = TimestampDifferenceMilliseconds(
			GetCurrentTimestamp(), deadline);

		if (remaining_ms <= 0)
		{
			if (owns_load)
				pglc_cache_release_load(mapping, canonical, &token, load_id);
			return pglc_resp_error(deadline_error, response_length);
		}
		statement_timeout_ms = (int) Min((long) pglc_statement_timeout_ms,
										 remaining_ms);
	}

	*relation_locked = false;
	PG_TRY();
	{
		transaction_context = begin_mget_spi_transaction(statement_timeout_ms,
												 NULL, 0, mapping,
												 relation_locked);
		if (transaction_context == NULL)
		{
			if (owns_load)
			{
				pglc_cache_release_load(mapping, canonical, &token, load_id);
				owns_load = false;
			}
		}
		else
		{
		ensure_mapping_current(mapping);
		pg_atomic_fetch_add_u64(
			&pglc_shared->stats_shards[worker_slot].pass_to_main, 1);
		if (SPI_execute_plan(mapping->get_plan, key_values, NULL, true, 1) !=
			SPI_OK_SELECT)
			elog(ERROR, "pg_local_cache MGET plan failed");
		ensure_mapping_current(mapping);
		if (SPI_processed == 1)
		{
			bool		xmin_is_null;
			Datum		xmin_value;
			int			xmin_column = 2;

			{
				bool		row_is_null;
				Datum		row_value = SPI_getbinval(SPI_tuptable->vals[0],
					SPI_tuptable->tupdesc, 1, &row_is_null);
				TupleTableSlot *row_slot;
				char	   *rendered_json;
				Size		rendered_json_length;

				if (row_is_null)
					elog(ERROR, "pg_local_cache whole row unexpectedly became NULL");
				row_slot = MakeSingleTupleTableSlot(mapping->row_desc,
												&TTSOpsVirtual);
				ExecStoreHeapTupleDatum(row_value, row_slot);
				if (!source_row_json(row_slot, mapping->row_desc,
								  row_value, result_context,
								  &rendered_json, &rendered_json_length))
					ereport(ERROR,
							(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
							 errmsg("row JSON exceeds the RESP limit of %d bytes",
									PGLC_RESPONSE_VALUE_MAX)));
				database_payload_cacheable = pglc_row_payload_encode(
					mapping->row_desc->tdtypeid,
					mapping->row_desc->tdtypmod,
					(uint32) mapping->row_desc->natts,
					mapping->row_descriptor_fingerprint,
					rendered_json, rendered_json_length,
					cached_value, sizeof(cached_value),
					&database_payload_length);
				ExecDropSingleTupleTableSlot(row_slot);
				database_value_length = rendered_json_length;
				database_value = MemoryContextAlloc(
					result_context, database_value_length + 1);
				memcpy(database_value, rendered_json, database_value_length);
				database_value[database_value_length] = '\0';
			}
			xmin_value = SPI_getbinval(SPI_tuptable->vals[0],
									   SPI_tuptable->tupdesc, xmin_column,
									   &xmin_is_null);
			if (xmin_is_null)
				elog(ERROR, "pg_local_cache row xmin unexpectedly became NULL");
			database_xmin = (TransactionId) DatumGetUInt32(xmin_value);
		}
		commit_spi_transaction(transaction_context);
		pglc_note_database_read();

		/* Only a load owner can publish this read. */
		if (cache_enabled && owns_load)
		{
			if (database_value == NULL)
				pglc_cache_store(mapping, canonical, &token, NULL, 0, true,
								 load_id,
								 InvalidTransactionId);
			else if (database_payload_cacheable)
				pglc_cache_store(mapping, canonical, &token,
								 cached_value, database_payload_length, false,
								 load_id,
								 database_xmin);
		}
		if (owns_load)
		{
			pglc_cache_release_load(mapping, canonical, &token, load_id);
			owns_load = false;
		}
		}
	}
	PG_CATCH();
	{
		if (owns_load)
			pglc_cache_release_load(mapping, canonical, &token, load_id);
		PG_RE_THROW();
	}
	PG_END_TRY();
	if (*relation_locked)
		return NULL;

	if (database_value == NULL)
		return pglc_resp_null(response_length);

	return pglc_resp_bulk(database_value, database_value_length,
						 response_length);
}

static char *
command_mget(PgLocalCacheClient *client, PgLocalCacheRespArg *args, int argc,
			Size request_length, Size *response_length, bool single_reply)
{
	int			key_count = argc - 1;
	const char *deadline_error = single_reply ?
		"ERR GET deadline exceeded" : "ERR MGET deadline exceeded";
	TimestampTz deadline = client->retrying_deferred_miss ?
		client->deferred_deadline : TimestampTzPlusMilliseconds(
			GetCurrentTimestamp(), pglc_statement_timeout_ms);
	PgLocalCacheMgetItem *items;
	int		   *slot_items;
	int			item_count = 0;
	int			key_index;
	Size		response_size;
	volatile bool failed = false;
	volatile bool relation_blocked = false;
	volatile int failure_code = 0; /* 1 = deadline, 2 = response limit */
	char	   * volatile command_error = NULL;
	volatile Size command_error_length = 0;
	MemoryContext volatile transaction_context = NULL;
	MemoryContext result_context = CurrentMemoryContext;
	StringInfoData response;

	items = palloc0(mul_size(sizeof(*items), (Size) key_count));
	slot_items = palloc(mul_size(sizeof(*slot_items), (Size) key_count));
	for (key_index = 0; key_index < key_count; key_index++)
	{
		PgLocalCacheMapping *mapping;
		char	   *raw_key;
		char	   *canonical;
		char	   *key_error = NULL;
		Datum		key_values[PGLC_MAX_KEY_COLUMNS];
		int			item_index;

		if (!resolve_wire_key(&args[key_index + 1], &mapping,
							  &raw_key, &key_error) ||
			!canonicalize_key(mapping, raw_key, key_values, &canonical,
							  &key_error))
			return pglc_resp_error(key_error, response_length);

		for (item_index = 0; item_index < item_count; item_index++)
		{
			if (items[item_index].mapping->relation_oid == mapping->relation_oid &&
				strcmp(items[item_index].mapping->nspace, mapping->nspace) == 0 &&
				strcmp(items[item_index].canonical, canonical) == 0)
				break;
		}
		if (item_index == item_count)
		{
			items[item_index].mapping = mapping;
			items[item_index].canonical = canonical;
			memcpy(items[item_index].key_values, key_values,
				   sizeof(items[item_index].key_values));
			items[item_index].cache_enabled = pglc_cache_is_enabled();
			item_count++;
		}
		slot_items[key_index] = item_index;
		items[item_index].response_slots++;
	}

	if (!client->retrying_deferred_miss)
		pg_atomic_fetch_add_u64(
			&pglc_shared->stats_shards[worker_slot].client_mget_keys,
			(uint64) key_count);
	response_size = single_reply ?
		0 : (1 + mget_decimal_digits((Size) key_count) + 2);
	for (key_index = 0; key_index < item_count; key_index++)
	{
		PgLocalCacheMgetItem *item = &items[key_index];

		if (item->cache_enabled && mget_quiet_lookup(item, true) &&
			!mget_account_result(item, &response_size))
		{
			mget_release_claims(items, item_count);
			return pglc_resp_error("ERR response exceeds limit", response_length);
		}
	}

	PG_TRY();
	{
		int			item_index;
		bool		have_database_reads = false;

		/* Claim every miss first. WAIT entries are deferred; never wait here. */
		for (item_index = 0; item_index < item_count && !failed; item_index++)
		{
			PgLocalCacheMgetItem *item = &items[item_index];
			TimestampTz claim_started = GetCurrentTimestamp();
			int			retry_count = 0;

			if (item->result_ready || !item->cache_enabled)
				continue;
			for (;;)
			{
				PgLocalCacheLoadClaim claim;

				if (GetCurrentTimestamp() >= deadline)
				{
					failed = true;
					failure_code = 1;
					break;
				}
				if (retry_count > 0 &&
					TimestampDifferenceExceeds(claim_started,
											   GetCurrentTimestamp(),
											   pglc_singleflight_wait_ms))
					break;
				claim = pglc_cache_claim_load(item->mapping, item->canonical,
												&item->token, &item->load_id);
				if (claim == PGLC_LOAD_OWNER)
				{
					item->owns_load = true;
					break;
				}
				if (claim == PGLC_LOAD_BYPASS)
					break;
				if (claim == PGLC_LOAD_WAIT)
				{
					item->deferred = true;
					pglc_note_singleflight_waiter();
					break;
				}
				if (++retry_count >= PGLC_MAX_LOAD_RETRIES)
					break;

				/* RETRY only: refresh quietly, then retry the non-blocking claim. */
				if (mget_quiet_lookup(item, false))
				{
					if (!mget_account_result(item, &response_size))
					{
						failed = true;
						failure_code = 2;
					}
					break;
				}
			}
		}

		for (item_index = 0; item_index < item_count; item_index++)
			if (!items[item_index].result_ready && !items[item_index].deferred)
				have_database_reads = true;

		if (!failed && have_database_reads)
		{
			long		remaining_ms = TimestampDifferenceMilliseconds(
				GetCurrentTimestamp(), deadline);

			if (remaining_ms <= 0)
			{
				failed = true;
				failure_code = 1;
			}
			else
			{
				int			statement_timeout_ms = (int) Min(
					(long) pglc_statement_timeout_ms, remaining_ms);
				bool		lock_failed = false;

				transaction_context = begin_mget_spi_transaction(
					statement_timeout_ms, items, item_count, NULL,
					&lock_failed);
				relation_blocked = lock_failed;
				if (transaction_context == NULL)
					relation_blocked = true;
				else
				{
					for (item_index = 0; item_index < item_count; item_index++)
					{
						PgLocalCacheMgetItem *item = &items[item_index];

						if (item->result_ready || item->deferred)
							continue;
						if (GetCurrentTimestamp() >= deadline)
						{
							failed = true;
							failure_code = 1;
							break;
						}
						mget_read_one(item, result_context);
						if (!mget_account_result(item, &response_size))
						{
							failed = true;
							failure_code = 2;
							break;
						}
					}
					{
						MemoryContext commit_context =
							(MemoryContext) transaction_context;

						/* commit_spi_transaction aborts internally before rethrowing. */
						transaction_context = NULL;
						commit_spi_transaction(commit_context);
					}
					for (item_index = 0; item_index < item_count; item_index++)
					{
						PgLocalCacheMgetItem *item = &items[item_index];

						if (!item->database_read)
							continue;
						pglc_note_database_read();
						if (!failed)
						{
							if (item->null_result)
								item->response_element = pglc_resp_null(
										&item->response_element_length);
							else
								item->response_element = pglc_resp_bulk(
										item->json, item->json_length,
										&item->response_element_length);
						}
					}
					if (!failed && GetCurrentTimestamp() >= deadline)
					{
						failed = true;
						failure_code = 1;
					}
				}
			}
		}

		if (!failed)
		{
			for (item_index = 0; item_index < item_count; item_index++)
			{
				PgLocalCacheMgetItem *item = &items[item_index];
				bool		stored = false;

				if (!item->owns_load)
					continue;
				if (item->null_result)
					stored = pglc_cache_store(item->mapping,
						item->canonical, &item->token, NULL, 0, true,
						item->load_id, InvalidTransactionId);
				else if (item->payload_cacheable)
					stored = pglc_cache_store(item->mapping,
						item->canonical, &item->token, item->payload,
						item->payload_length, false, item->load_id,
						item->database_xmin);
				if (!stored)
					pglc_cache_release_load(item->mapping, item->canonical,
										&item->token, item->load_id);
				item->owns_load = false;
			}
		}

		/* WAIT handling starts only after every owner claim is stored/released. */
		for (item_index = 0; item_index < item_count && !failed &&
			 !relation_blocked; item_index++)
		{
			PgLocalCacheMgetItem *item = &items[item_index];
			bool		single_relation_locked = false;

			if (!item->deferred)
				continue;
			if (GetCurrentTimestamp() >= deadline)
			{
				failed = true;
				failure_code = 1;
				break;
			}
			item->response_element = command_mget_one(
				item->mapping, item->canonical, item->key_values,
				deadline, deadline_error, true, &single_relation_locked,
				&item->response_element_length);
			if (single_relation_locked)
			{
				relation_blocked = true;
				break;
			}
			if (item->response_element_length > 0 &&
				item->response_element[0] == '-')
			{
				command_error = item->response_element;
				command_error_length = item->response_element_length;
				failed = true;
				break;
			}
			item->result_ready = true;
			if (!mget_account_result(item, &response_size))
			{
				failed = true;
				failure_code = 2;
			}
		}
	}
	PG_CATCH();
	{
		if (transaction_context != NULL)
			abort_spi_transaction((MemoryContext) transaction_context);
		mget_release_claims(items, item_count);
		PG_RE_THROW();
	}
	PG_END_TRY();
	if (relation_blocked)
	{
		PgLocalCacheDeferredResult deferred_result;

		mget_release_claims(items, item_count);
		deferred_result = enqueue_deferred_miss(client, request_length,
											deadline, single_reply);
		if (deferred_result == PGLC_DEFERRED_QUEUED)
		{
			*response_length = 0;
			return NULL;
		}
		if (deferred_result == PGLC_DEFERRED_EXPIRED)
			return pglc_resp_error(deadline_error, response_length);
		return pglc_resp_error("ERR busy: relation locked, retry",
							  response_length);
	}

	if (failed)
	{
		mget_release_claims(items, item_count);
		if (command_error != NULL)
		{
			*response_length = command_error_length;
			return command_error;
		}
		return pglc_resp_error(failure_code == 2 ?
							   "ERR response exceeds limit" :
							   deadline_error,
							   response_length);
	}
	if (GetCurrentTimestamp() >= deadline)
	{
		mget_release_claims(items, item_count);
		return pglc_resp_error(deadline_error, response_length);
	}

	initStringInfo(&response);
	if (!single_reply)
		appendStringInfo(&response, "*%d\r\n", key_count);
	for (key_index = 0; key_index < key_count; key_index++)
	{
		PgLocalCacheMgetItem *item = &items[slot_items[key_index]];

		if (!item->result_ready || item->response_element == NULL)
			elog(ERROR, "pg_local_cache MGET result was not prepared");
		if (item->response_element_length > PGLC_RESPONSE_MAX ||
			(Size) response.len > PGLC_RESPONSE_MAX -
			item->response_element_length)
		{
			mget_release_claims(items, item_count);
			return pglc_resp_error("ERR response exceeds limit",
							  response_length);
		}
		appendBinaryStringInfo(&response, item->response_element,
							   (int) item->response_element_length);
	}
	*response_length = (Size) response.len;
	return response.data;
}

static char *
command_set(PgLocalCacheMapping *mapping, const char *raw_key,
			const PgLocalCacheRespArg *value_arg,
			Size *response_length)
{
	Datum		key_values[PGLC_MAX_KEY_COLUMNS];
	Datum		values[PGLC_MAX_KEY_COLUMNS + 1];
	Jsonb	   *row = NULL;
	char	   *canonical;
	char	   *key_error = NULL;
	char	   *value_text;
	MemoryContext transaction_context;
	int			i;

	if (!mapping->writable)
		return pglc_resp_error("ERR namespace is read-only", response_length);
	if (value_arg->len >= PGLC_REQUEST_MAX ||
		memchr(value_arg->data, '\0', value_arg->len) != NULL)
		return pglc_resp_error("ERR value is too large or contains NUL",
							  response_length);
	pg_verifymbstr(value_arg->data, value_arg->len, false);

	if (!canonicalize_key(mapping, raw_key, key_values,
						  &canonical, &key_error))
		return pglc_resp_error(key_error, response_length);
	value_text = pnstrdup(value_arg->data, value_arg->len);
	for (i = 0; i < mapping->key_count; i++)
		values[i] = key_values[i];
	row = DatumGetJsonbP(DirectFunctionCall1(jsonb_in,
										 CStringGetDatum(value_text)));
	transaction_context = begin_spi_transaction(pglc_statement_timeout_ms);
	ensure_mapping_current(mapping);
	if (!row_json_validate(mapping, row, key_values, &key_error))
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg_internal("%s",
							 key_error != NULL && strncmp(key_error, "ERR ", 4) == 0 ?
							 key_error + 4 : key_error)));
	values[mapping->key_count] = JsonbPGetDatum(row);

	pg_atomic_fetch_add_u64(
		&pglc_shared->stats_shards[worker_slot].pass_to_main, 1);
	pg_atomic_fetch_add_u64(&pglc_shared->stats_shards[worker_slot].sql_sets, 1);
	if (SPI_execute_plan(mapping->set_plan, values, NULL, false, 0) !=
		SPI_OK_INSERT)
		elog(ERROR, "pg_local_cache SET plan failed");
	ensure_mapping_current(mapping);
	commit_spi_transaction(transaction_context);
	pglc_note_database_write();
	return pglc_resp_simple("OK", response_length);
}

static char *
command_delete(PgLocalCacheMapping *mapping, const char *raw_key,
			   Size *response_length)
{
	Datum		values[PGLC_MAX_KEY_COLUMNS];
	char	   *canonical;
	char	   *key_error = NULL;
	MemoryContext transaction_context;
	uint64		deleted;

	if (!mapping->writable)
		return pglc_resp_error("ERR namespace is read-only", response_length);
	if (!canonicalize_key(mapping, raw_key, values,
						  &canonical, &key_error))
		return pglc_resp_error(key_error, response_length);
	(void) canonical;

	transaction_context = begin_spi_transaction(pglc_statement_timeout_ms);
	ensure_mapping_current(mapping);
	pg_atomic_fetch_add_u64(
		&pglc_shared->stats_shards[worker_slot].pass_to_main, 1);
	pg_atomic_fetch_add_u64(&pglc_shared->stats_shards[worker_slot].sql_dels, 1);
	if (SPI_execute_plan(mapping->delete_plan, values, NULL, false, 0) !=
		SPI_OK_DELETE)
		elog(ERROR, "pg_local_cache DEL plan failed");
	ensure_mapping_current(mapping);
	deleted = SPI_processed;
	commit_spi_transaction(transaction_context);
	pglc_note_database_write();
	return pglc_resp_integer((int64) deleted, response_length);
}
