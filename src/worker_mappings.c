/* SPDX-License-Identifier: MIT */
#include "postgres.h"

#include "access/table.h"
#include "access/xact.h"
#include "catalog/namespace.h"
#include "catalog/pg_attribute.h"
#include "catalog/pg_type_d.h"
#include "executor/spi.h"
#include "miscadmin.h"
#include "utils/builtins.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/rel.h"
#include "utils/syscache.h"
#include "utils/timeout.h"
#include "utils/timestamp.h"

#include "key_codec.h"
#include "pglc_worker_internal.h"
#include "row_payload.h"

PgLocalCacheMapping *worker_mappings = NULL;
int			worker_mapping_count = 0;
uint64		worker_mapping_generation = 0;
static TimestampTz worker_next_mapping_retry = 0;
static uint64 worker_retry_generation = 0;
static bool worker_mappings_incomplete = false;

static bool reload_mappings(uint64 target_generation);
static bool local_cache_mapping_exists(void);
static void finish_mapping_reload(uint64 target_generation,
								  uint64 mapping_count,
								  uint64 configured_mapping_count);
static void load_active_mappings(uint64 target_generation,
								 uint64 *mapping_count_out,
								 uint64 *configured_mapping_count_out);

void
maybe_reload_mappings(void)
{
	uint64		generation = pglc_config_generation();
	int			mapping_index;

	if (generation == worker_mapping_generation && !worker_mappings_incomplete)
	{
		/* Keep serviceable mappings uncached while relation-slot pressure clears. */
		for (mapping_index = 0; mapping_index < worker_mapping_count;
			 mapping_index++)
			if (!pglc_mapping_slot_is_current(&worker_mappings[mapping_index]))
				(void) pglc_resolve_mapping_slot(
					&worker_mappings[mapping_index]);
		return;
	}
	if (worker_next_mapping_retry != 0 &&
		generation == worker_retry_generation &&
		GetCurrentTimestamp() < worker_next_mapping_retry)
		return;
	(void) reload_mappings(generation);
}

void
set_worker_mapping_generation(uint64 generation)
{
	if (pglc_shared == NULL || worker_slot < 0 ||
		worker_slot >= PGLC_MAX_WORKERS)
		return;
	pg_atomic_write_u64(
		&pglc_shared->worker_mapping_generations[worker_slot], generation);
}

void
set_worker_mappings_incomplete(bool incomplete)
{
	worker_mappings_incomplete = incomplete;
}

static void
free_mapping_plans(void)
{
	int			i;

	for (i = 0; i < worker_mapping_count; i++)
	{
		if (worker_mappings[i].get_plan)
			SPI_freeplan(worker_mappings[i].get_plan);
		if (worker_mappings[i].set_plan)
			SPI_freeplan(worker_mappings[i].set_plan);
		if (worker_mappings[i].delete_plan)
			SPI_freeplan(worker_mappings[i].delete_plan);
	}
}

static SPIPlanPtr
prepare_kept_plan(const char *query, int nargs, Oid *types)
{
	SPIPlanPtr	plan = SPI_prepare(query, nargs, types);

	if (plan == NULL)
		elog(ERROR, "could not prepare pg_local_cache query: %s", query);
	if (SPI_keepplan(plan) != 0)
		elog(ERROR, "could not retain pg_local_cache query plan");
	return plan;
}

static bool
local_cache_mapping_exists(void)
{
	Oid			ns_oid = get_namespace_oid("local_cache", true);

	return OidIsValid(ns_oid) &&
		OidIsValid(get_relname_relid("mapping", ns_oid));
}

static void
finish_mapping_reload(uint64 target_generation, uint64 mapping_count,
					  uint64 configured_mapping_count)
{
	worker_mapping_generation = target_generation;
	if (mapping_count != configured_mapping_count)
	{
		pg_atomic_fetch_add_u64(
			&pglc_shared->mapping_reload_incomplete_retries, 1);
		set_worker_mapping_generation(0);
		worker_retry_generation = target_generation;
	}
	else
	{
		set_worker_mapping_generation(target_generation);
		worker_retry_generation = 0;
	}
	set_worker_mappings_incomplete(mapping_count != configured_mapping_count);
	worker_next_mapping_retry = worker_mappings_incomplete ?
		TimestampTzPlusMilliseconds(GetCurrentTimestamp(), 1000) : 0;
}

static bool
reload_mappings(uint64 target_generation)
{
	MemoryContext old_context = CurrentMemoryContext;
	MemoryContext transaction_context;
	bool		success = false;

	MemoryContextReset(reload_context);
	pg_atomic_fetch_add_u64(&pglc_shared->mapping_reload_attempts, 1);
	set_worker_mappings_incomplete(true);

	PG_TRY();
	{
		uint64		mapping_count = 0;
		uint64		configured_mapping_count = 0;

		transaction_context = begin_spi_transaction(pglc_statement_timeout_ms);
		free_mapping_plans();
		worker_mappings = NULL;
		worker_mapping_count = 0;
		MemoryContextReset(mapping_context);

		if (local_cache_mapping_exists())
			load_active_mappings(target_generation, &mapping_count,
								 &configured_mapping_count);

		commit_spi_transaction(transaction_context);
		finish_mapping_reload(target_generation, mapping_count,
							  configured_mapping_count);
		success = true;
	}
	PG_CATCH();
	{
		ErrorData  *error_data;

		MemoryContextSwitchTo(old_context);
		error_data = CopyErrorData();
		FlushErrorState();
		if (error_data->elevel >= FATAL || ProcDiePending)
			ReThrowError(error_data);
		disable_all_timeouts(false);
		QueryCancelPending = false;
		abort_spi_transaction(old_context);
		pg_atomic_fetch_add_u64(&pglc_shared->mapping_reload_failures, 1);
		free_mapping_plans();
		MemoryContextReset(mapping_context);
		worker_mappings = NULL;
		worker_mapping_count = 0;
		set_worker_mapping_generation(0);
		set_worker_mappings_incomplete(true);
		worker_retry_generation = target_generation;
		worker_next_mapping_retry =
			TimestampTzPlusMilliseconds(GetCurrentTimestamp(), 1000);
		ereport(LOG,
				(errmsg("pg_local_cache mappings are unavailable: %s",
						error_data->message)));
		FreeErrorData(error_data);
	}
	PG_END_TRY();
	MemoryContextReset(reload_context);
	return success;
}

static uint64
count_configured_mappings(void)
{
	int			result;
	uint64		configured_mapping_count;
	HeapTuple	count_tuple;
	TupleDesc	count_desc;
	bool		count_is_null;

	result = SPI_execute(
		"SELECT count(*) FROM ("
		"SELECT 1 FROM local_cache.mapping LIMIT 129"
		") AS bounded_mappings", true, 1);
	if (result != SPI_OK_SELECT || SPI_processed != 1)
		elog(ERROR, "could not count pg_local_cache mappings");
	count_tuple = SPI_tuptable->vals[0];
	count_desc = SPI_tuptable->tupdesc;
	configured_mapping_count = DatumGetInt64(
		SPI_getbinval(count_tuple, count_desc, 1, &count_is_null));
	if (count_is_null || configured_mapping_count > PGLC_MAX_MAPPINGS)
		elog(ERROR, "too many pg_local_cache mappings");
	return configured_mapping_count;
}

static uint64
execute_active_mappings_query(void)
{
	const char *mapping_query;
	int			result;

	mapping_query =
		"WITH pglc_mapping AS ("
		"SELECT source_mapping.namespace, source_mapping.relation, "
		"       source_mapping.key_columns, source_mapping.writable "
		"  FROM local_cache.mapping AS source_mapping) "
		"SELECT m.namespace, c.oid, n.nspname, c.relname, "
		"       m.key_columns, m.writable "
		"  FROM pglc_mapping AS m "
		"  JOIN pg_catalog.pg_class AS c ON c.oid = m.relation "
		"  JOIN pg_catalog.pg_namespace AS n ON n.oid = c.relnamespace "
		"  JOIN pg_catalog.pg_trigger AS gt "
		"    ON gt.tgrelid = c.oid "
		"   AND gt.tgname = 'pg_local_cache_statement_guard' "
		"   AND gt.tgenabled = 'A' AND NOT gt.tgisinternal "
		"   AND gt.tgparentid = 0 AND NOT gt.tgdeferrable "
		"   AND NOT gt.tginitdeferred AND gt.tgconstraint = 0 "
		"   AND gt.tgconstrrelid = 0 AND gt.tgconstrindid = 0 "
		"   AND pg_catalog.cardinality(gt.tgattr) = 0 "
		"   AND gt.tgqual IS NULL "
		"   AND gt.tgoldtable IS NULL AND gt.tgnewtable IS NULL "
		"   AND gt.tgtype = 62 AND gt.tgnargs = 0 "
		"   AND pg_catalog.octet_length(gt.tgargs) = 0 "
		"   AND gt.tgfoid = 'local_cache._statement_guard()'::regprocedure "
		"   AND EXISTS ("
		"       SELECT 1 FROM pg_catalog.pg_depend AS gd "
		"       JOIN pg_catalog.pg_extension AS ge ON ge.oid = gd.refobjid "
		"        AND ge.extname = 'pg_local_cache' "
		"        WHERE gd.classid = 'pg_catalog.pg_trigger'::regclass "
		"          AND gd.objid = gt.oid AND gd.objsubid = 0 "
		"          AND gd.refclassid = 'pg_catalog.pg_extension'::regclass "
		"          AND gd.refobjsubid = 0 AND gd.deptype = 'x') "
		"  JOIN pg_catalog.pg_trigger AS rt "
		"    ON rt.tgrelid = c.oid "
		"   AND rt.tgname = 'pg_local_cache_row_invalidate' "
		"   AND rt.tgenabled = 'A' AND NOT rt.tgisinternal "
		"   AND rt.tgparentid = 0 AND NOT rt.tgdeferrable "
		"   AND NOT rt.tginitdeferred AND rt.tgconstraint = 0 "
		"   AND rt.tgconstrrelid = 0 AND rt.tgconstrindid = 0 "
		"   AND pg_catalog.cardinality(rt.tgattr) = 0 "
		"   AND rt.tgqual IS NULL "
		"   AND rt.tgoldtable IS NULL AND rt.tgnewtable IS NULL "
		"   AND rt.tgtype = 29 "
		"   AND rt.tgnargs = 1 + pg_catalog.cardinality(m.key_columns) "
		"   AND rt.tgfoid = 'local_cache._row_invalidate()'::regprocedure "
		"   AND rt.tgargs = "
		"       convert_to(m.namespace, current_setting('server_encoding')) "
		"       || decode('00', 'hex') "
		"       || COALESCE((SELECT pg_catalog.string_agg("
		"              convert_to(k.column_name::text, current_setting('server_encoding')) "
		"              || decode('00', 'hex'), ''::bytea "
		"              ORDER BY k.ordinality) "
		"            FROM pg_catalog.unnest(m.key_columns) WITH ORDINALITY "
		"              AS k(column_name, ordinality)), ''::bytea) "
		"   AND EXISTS ("
		"       SELECT 1 FROM pg_catalog.pg_depend AS rd "
		"       JOIN pg_catalog.pg_extension AS re ON re.oid = rd.refobjid "
		"        AND re.extname = 'pg_local_cache' "
		"        WHERE rd.classid = 'pg_catalog.pg_trigger'::regclass "
		"          AND rd.objid = rt.oid AND rd.objsubid = 0 "
		"          AND rd.refclassid = 'pg_catalog.pg_extension'::regclass "
		"          AND rd.refobjsubid = 0 AND rd.deptype = 'x') "
		"  JOIN pg_catalog.pg_trigger AS tt "
		"    ON tt.tgrelid = c.oid "
		"   AND tt.tgname = 'pg_local_cache_truncate_invalidate' "
		"   AND tt.tgenabled = 'A' AND NOT tt.tgisinternal "
		"   AND tt.tgparentid = 0 AND NOT tt.tgdeferrable "
		"   AND NOT tt.tginitdeferred AND tt.tgconstraint = 0 "
		"   AND tt.tgconstrrelid = 0 AND tt.tgconstrindid = 0 "
		"   AND pg_catalog.cardinality(tt.tgattr) = 0 "
		"   AND tt.tgqual IS NULL "
		"   AND tt.tgoldtable IS NULL AND tt.tgnewtable IS NULL "
		"   AND tt.tgtype = 32 AND tt.tgnargs = 1 "
		"   AND tt.tgfoid = 'local_cache._truncate_invalidate()'::regprocedure "
		"   AND tt.tgargs = "
		"       convert_to(m.namespace, current_setting('server_encoding')) "
		"       || decode('00', 'hex') "
		"   AND EXISTS ("
		"       SELECT 1 FROM pg_catalog.pg_depend AS td "
		"       JOIN pg_catalog.pg_extension AS te ON te.oid = td.refobjid "
		"        AND te.extname = 'pg_local_cache' "
		"        WHERE td.classid = 'pg_catalog.pg_trigger'::regclass "
		"          AND td.objid = tt.oid AND td.objsubid = 0 "
		"          AND td.refclassid = 'pg_catalog.pg_extension'::regclass "
		"          AND td.refobjsubid = 0 AND td.deptype = 'x') "
		" WHERE c.relkind = 'r' AND c.relpersistence = 'p' "
		"   AND n.nspname !~ '^pg_' "
		"   AND n.nspname <> 'information_schema' "
		"   AND c.relowner <> CURRENT_USER::pg_catalog.regrole "
		"   AND EXISTS ("
		"       SELECT 1 FROM pg_catalog.pg_roles AS worker_role "
		"        WHERE worker_role.rolname = CURRENT_USER "
		"          AND worker_role.rolcanlogin "
		"          AND NOT worker_role.rolsuper "
		"          AND NOT worker_role.rolinherit "
		"          AND NOT worker_role.rolcreatedb "
		"          AND NOT worker_role.rolcreaterole "
		"          AND NOT worker_role.rolreplication "
		"          AND NOT worker_role.rolbypassrls) "
		"   AND NOT EXISTS ("
		"       SELECT 1 FROM pg_catalog.pg_extension AS source_ext "
		"        WHERE source_ext.extname = 'pg_local_cache' "
		"          AND source_ext.extnamespace = n.oid) "
		"   AND NOT EXISTS ("
		"       SELECT 1 FROM pg_catalog.pg_depend AS source_dep "
		"        WHERE source_dep.classid = 'pg_catalog.pg_class'::regclass "
		"          AND source_dep.objid = c.oid AND source_dep.objsubid = 0 "
		"          AND source_dep.refclassid = 'pg_catalog.pg_extension'::regclass "
		"          AND source_dep.refobjsubid = 0 "
		"          AND source_dep.deptype = 'e') "
		"   AND m.namespace <> 'CRUD' "
		"   AND current_database() !~ '[.:]' "
		"   AND n.nspname !~ '[.:]' AND c.relname !~ '[.:]' "
		"   AND pg_catalog.cardinality(m.key_columns) BETWEEN 1 AND 16 "
		"   AND NOT c.relispartition "
		"   AND NOT EXISTS ("
		"       SELECT 1 FROM pg_catalog.pg_inherits AS inh "
		"        WHERE inh.inhparent = c.oid) "
		"   AND NOT EXISTS ("
		"       SELECT 1 FROM pg_catalog.pg_inherits AS inh "
		"        WHERE inh.inhrelid = c.oid) "
		"   AND NOT c.relrowsecurity AND NOT c.relforcerowsecurity "
		"   AND pg_catalog.has_schema_privilege(n.oid, 'USAGE') "
		"   AND pg_catalog.has_table_privilege(c.oid, 'SELECT') "
		"   AND (NOT m.writable OR ("
		"       pg_catalog.has_table_privilege(c.oid, 'INSERT') "
		"       AND pg_catalog.has_table_privilege(c.oid, 'UPDATE') "
		"       AND pg_catalog.has_table_privilege(c.oid, 'DELETE'))) "
		"   AND (m.writable OR ("
		"       NOT pg_catalog.has_table_privilege(c.oid, 'INSERT') "
		"       AND NOT pg_catalog.has_table_privilege(c.oid, 'UPDATE') "
		"       AND NOT pg_catalog.has_table_privilege(c.oid, 'DELETE'))) "
		"   AND NOT EXISTS ("
		"       SELECT 1 "
		"         FROM pg_catalog.unnest(m.key_columns) WITH ORDINALITY "
		"           AS k(column_name, ordinality) "
		"         LEFT JOIN pg_catalog.pg_attribute AS ka "
		"           ON ka.attrelid = c.oid AND ka.attname = k.column_name "
		"          AND ka.attnum > 0 AND NOT ka.attisdropped "
		"        WHERE ka.attnum IS NULL OR NOT ka.attnotnull "
		"           OR ka.atttypid NOT IN "
		"              ('int2'::regtype, 'int4'::regtype, 'int8'::regtype, "
		"               'text'::regtype, 'varchar'::regtype, 'bpchar'::regtype, "
		"               'uuid'::regtype) "
		"           OR (ka.attcollation <> 0 AND NOT EXISTS ("
		"               SELECT 1 FROM pg_catalog.pg_collation AS coll "
		"                WHERE coll.oid = ka.attcollation "
		"                  AND coll.collisdeterministic))) "
		"   AND EXISTS ("
		"       SELECT 1 FROM pg_catalog.pg_index AS i "
		"        WHERE i.indrelid = c.oid "
		"          AND i.indisprimary "
		"          AND i.indisunique AND i.indimmediate "
		"          AND i.indisvalid AND i.indisready "
		"          AND i.indpred IS NULL AND i.indexprs IS NULL "
		"          AND EXISTS ("
		"              SELECT 1 FROM pg_catalog.pg_class AS ic "
		"              JOIN pg_catalog.pg_am AS am ON am.oid = ic.relam "
		"               WHERE ic.oid = i.indexrelid AND am.amname = 'btree') "
		"          AND i.indnkeyatts = pg_catalog.cardinality(m.key_columns) "
		"          AND NOT EXISTS ("
		"              SELECT 1 "
		"                FROM pg_catalog.unnest(m.key_columns) WITH ORDINALITY "
		"                  AS k(column_name, ordinality) "
		"                JOIN pg_catalog.pg_attribute AS ka "
		"                  ON ka.attrelid = c.oid AND ka.attname = k.column_name "
		"               WHERE i.indkey[k.ordinality::integer - 1] <> ka.attnum) "
		"          AND NOT EXISTS ("
		"              SELECT 1 "
		"                FROM pg_catalog.unnest(m.key_columns) WITH ORDINALITY "
		"                  AS k(column_name, ordinality) "
		"                JOIN pg_catalog.pg_attribute AS ka "
		"                  ON ka.attrelid = c.oid AND ka.attname = k.column_name "
		"                LEFT JOIN pg_catalog.pg_opclass AS opc "
		"                  ON opc.oid = i.indclass[k.ordinality::integer - 1] "
		"               WHERE opc.oid IS NULL OR NOT opc.opcdefault "
		"                  OR NOT (opc.opcintype = ka.atttypid OR EXISTS ("
		"                      SELECT 1 FROM pg_catalog.pg_cast AS pc "
		"                       WHERE pc.castsource = ka.atttypid "
		"                         AND pc.casttarget = opc.opcintype "
		"                         AND pc.castmethod = 'b')))) "
		"   AND NOT (m.writable AND EXISTS ("
		"       SELECT 1 FROM pg_catalog.pg_attribute AS wa "
		"        WHERE wa.attrelid = c.oid AND wa.attnum > 0 "
		"          AND NOT wa.attisdropped "
		"          AND wa.attname = ANY (m.key_columns) "
		"          AND wa.attgenerated <> '')) "
		" ORDER BY m.namespace LIMIT 129";
	result = SPI_execute(mapping_query, true, PGLC_MAX_MAPPINGS + 1);
	if (result != SPI_OK_SELECT)
		elog(ERROR, "could not load pg_local_cache mappings");
	if (SPI_processed > PGLC_MAX_MAPPINGS)
		elog(ERROR, "too many pg_local_cache mappings");
	return SPI_processed;
}

static void
init_mapping_key_columns(PgLocalCacheMapping *mapping, Datum key_array_datum)
{
	ArrayType  *key_array;
	Datum	   *key_names;
	bool	   *key_nulls;
	int			key_count;
	int			key_index;

	key_array = DatumGetArrayTypeP(key_array_datum);
	deconstruct_array(key_array, NAMEOID, NAMEDATALEN, false, 'c',
					  &key_names, &key_nulls, &key_count);
	if (key_count < 1 || key_count > PGLC_MAX_KEY_COLUMNS)
		elog(ERROR, "invalid pg_local_cache primary-key column count");
	mapping->key_count = key_count;
	for (key_index = 0; key_index < key_count; key_index++)
	{
		HeapTuple	attribute_tuple;
		Form_pg_attribute attribute;
		Oid			input_function;
		Oid			output_function;
		bool		is_varlena;

		if (key_nulls[key_index])
			elog(ERROR, "pg_local_cache primary-key column cannot be NULL");
		strlcpy(mapping->key_columns[key_index],
				NameStr(*DatumGetName(key_names[key_index])), NAMEDATALEN);
		attribute_tuple = SearchSysCache2(ATTNAME,
			ObjectIdGetDatum(mapping->relation_oid),
			CStringGetDatum(mapping->key_columns[key_index]));
		if (!HeapTupleIsValid(attribute_tuple))
			elog(ERROR, "could not load pg_local_cache primary-key column");
		attribute = (Form_pg_attribute) GETSTRUCT(attribute_tuple);
		mapping->key_attnos[key_index] = attribute->attnum;
		mapping->key_types[key_index] = attribute->atttypid;
		mapping->key_typmods[key_index] = attribute->atttypmod;
		ReleaseSysCache(attribute_tuple);

		getTypeInputInfo(mapping->key_types[key_index], &input_function,
						 &mapping->key_ioparams[key_index]);
		getTypeOutputInfo(mapping->key_types[key_index], &output_function,
						  &is_varlena);
		fmgr_info_cxt(input_function, &mapping->key_inputs[key_index],
					  mapping_context);
		fmgr_info_cxt(output_function, &mapping->key_outputs[key_index],
					  mapping_context);
	}
}

static void
init_mapping_row_descriptor(PgLocalCacheMapping *mapping)
{
	int			attribute_index;
	Relation	relation;
	LOCKMODE	relation_lockmode;
	TupleDesc	source_desc;
	MemoryContext mapping_old_context;

	mapping_old_context = MemoryContextSwitchTo(mapping_context);
	relation_lockmode = mapping->writable ? RowExclusiveLock : AccessShareLock;
	relation = table_open(mapping->relation_oid, relation_lockmode);
	/* Constraints are not needed for decoding and are not size-bounded. */
	source_desc = RelationGetDescr(relation);
	mapping->row_desc = CreateTupleDescCopy(source_desc);
	/*
	 * CreateTupleDescCopy deliberately clears these two constraint flags.
	 * Keep only the fixed-size metadata needed to omit generated columns
	 * from writable plans and to fingerprint row-shape semantics.
	 */
	for (attribute_index = 0;
		 attribute_index < mapping->row_desc->natts;
		 attribute_index++)
	{
		Form_pg_attribute source_attribute =
			TupleDescAttr(source_desc, attribute_index);
		Form_pg_attribute copied_attribute =
			TupleDescAttr(mapping->row_desc, attribute_index);

		copied_attribute->attgenerated = source_attribute->attgenerated;
		copied_attribute->attidentity = source_attribute->attidentity;
	}
	mapping->row_type_oid = mapping->row_desc->tdtypeid;
	mapping->row_typmod = mapping->row_desc->tdtypmod;
	mapping->row_natts = mapping->row_desc->natts;
	mapping->row_descriptor_fingerprint =
		pglc_row_payload_tupledesc_fingerprint(mapping->row_desc);
	/* Hold the relation lock through plan preparation and commit. */
	table_close(relation, NoLock);
	MemoryContextSwitchTo(mapping_old_context);
}

static void
populate_mapping_from_tuple(PgLocalCacheMapping *mapping, HeapTuple tuple,
							TupleDesc desc, uint64 target_generation)
{
	bool		is_null;
	Datum		key_array_datum;

	strlcpy(mapping->nspace, SPI_getvalue(tuple, desc, 1),
			sizeof(mapping->nspace));
	mapping->relation_oid =
		DatumGetObjectId(SPI_getbinval(tuple, desc, 2, &is_null));
	Assert(!is_null);
	strlcpy(mapping->schema_name, SPI_getvalue(tuple, desc, 3),
			sizeof(mapping->schema_name));
	strlcpy(mapping->relation_name, SPI_getvalue(tuple, desc, 4),
			sizeof(mapping->relation_name));
	key_array_datum = SPI_getbinval(tuple, desc, 5, &is_null);
	if (is_null)
		elog(ERROR, "pg_local_cache key_columns unexpectedly became NULL");
	init_mapping_key_columns(mapping, key_array_datum);
	mapping->writable =
		DatumGetBool(SPI_getbinval(tuple, desc, 6, &is_null));
	Assert(!is_null);
	mapping->config_generation = target_generation;
	/* Slot pressure disables caching for this mapping, not SQL service. */
	(void) pglc_resolve_mapping_slot(mapping);
	init_mapping_row_descriptor(mapping);
}

static void
prepare_writable_mapping_plans(PgLocalCacheMapping *mapping,
							   const char *qualified_relation,
							   const char *where_clause,
							   const char *conflict_columns)
{
	StringInfoData insert_columns;
	StringInfoData insert_values;
	StringInfoData updates;
	char	   *set_query;
	Oid			set_types[PGLC_MAX_KEY_COLUMNS + 1];
	char	   *delete_query;
	Oid			delete_types[PGLC_MAX_KEY_COLUMNS];
	int			attribute_index;
	int			key_index;

	memcpy(set_types, mapping->key_types, mapping->key_count * sizeof(Oid));
	memcpy(delete_types, mapping->key_types, mapping->key_count * sizeof(Oid));
	initStringInfo(&insert_columns);
	initStringInfo(&insert_values);
	initStringInfo(&updates);
	for (attribute_index = 0;
		 attribute_index < mapping->row_desc->natts;
		 attribute_index++)
	{
		Form_pg_attribute attribute =
			TupleDescAttr(mapping->row_desc, attribute_index);
		const char *quoted_column;
		int			component = -1;

		if (attribute->attisdropped || attribute->attgenerated != '\0')
			continue;
		quoted_column = quote_identifier(NameStr(attribute->attname));
		if (insert_columns.len > 0)
		{
			appendStringInfoString(&insert_columns, ", ");
			appendStringInfoString(&insert_values, ", ");
		}
		appendStringInfoString(&insert_columns, quoted_column);
		for (key_index = 0; key_index < mapping->key_count;
			 key_index++)
		{
			if (mapping->key_attnos[key_index] == attribute->attnum)
			{
				component = key_index;
				break;
			}
		}
		if (component >= 0)
			appendStringInfo(&insert_values, "$%d", component + 1);
		else
		{
			appendStringInfo(&insert_values, "pglc_input.%s",
							 quoted_column);
			if (updates.len > 0)
				appendStringInfoString(&updates, ", ");
			appendStringInfo(&updates, "%s = EXCLUDED.%s",
						 quoted_column, quoted_column);
		}
	}
	set_types[mapping->key_count] = JSONBOID;
	set_query = psprintf(
		"INSERT INTO %s (%s) OVERRIDING SYSTEM VALUE SELECT %s FROM "
		"pg_catalog.jsonb_populate_record(NULL::%s, $%d) "
		"AS pglc_input ON CONFLICT (%s) %s",
		qualified_relation, insert_columns.data,
		insert_values.data, qualified_relation,
		mapping->key_count + 1, conflict_columns,
		updates.len > 0 ? psprintf("DO UPDATE SET %s", updates.data) :
		"DO NOTHING");
	mapping->set_plan = prepare_kept_plan(
		set_query, mapping->key_count + 1, set_types);
	delete_query = psprintf(
		"DELETE FROM ONLY %s AS pglc_source WHERE %s",
		qualified_relation, where_clause);
	mapping->delete_plan = prepare_kept_plan(delete_query,
							 mapping->key_count,
							 delete_types);
}

static void
prepare_mapping_plans(PgLocalCacheMapping *mapping)
{
	MemoryContext query_old_context;
	char	   *qualified_relation;
	StringInfoData where_clause;
	StringInfoData conflict_columns;
	char	   *get_query;
	Oid			get_types[PGLC_MAX_KEY_COLUMNS];
	int			key_index;

	query_old_context = MemoryContextSwitchTo(reload_context);
	qualified_relation = quote_qualified_identifier(
		mapping->schema_name, mapping->relation_name);
	initStringInfo(&where_clause);
	initStringInfo(&conflict_columns);
	for (key_index = 0; key_index < mapping->key_count; key_index++)
	{
		const char *quoted_key = quote_identifier(
			mapping->key_columns[key_index]);

		if (key_index > 0)
		{
			appendStringInfoString(&where_clause, " AND ");
			appendStringInfoString(&conflict_columns, ", ");
		}
		appendStringInfo(&where_clause, "pglc_source.%s = $%d",
						 quoted_key, key_index + 1);
		appendStringInfoString(&conflict_columns, quoted_key);
		get_types[key_index] = mapping->key_types[key_index];
	}

	get_query = psprintf(
		"SELECT pglc_source, pglc_source.xmin "
		"FROM ONLY %s AS pglc_source "
		"WHERE %s LIMIT 1", qualified_relation, where_clause.data);
	mapping->get_plan = prepare_kept_plan(
		get_query, mapping->key_count, get_types);

	if (mapping->writable)
		prepare_writable_mapping_plans(mapping, qualified_relation,
									   where_clause.data, conflict_columns.data);
	MemoryContextSwitchTo(query_old_context);
}

static void
load_active_mappings(uint64 target_generation, uint64 *mapping_count_out,
					 uint64 *configured_mapping_count_out)
{
	uint64		row;
	uint64		configured_mapping_count;
	uint64		mapping_count;
	PgLocalCacheMapping *new_mappings;

	configured_mapping_count = count_configured_mappings();
	mapping_count = execute_active_mappings_query();

	new_mappings = MemoryContextAllocZero(mapping_context,
									  sizeof(PgLocalCacheMapping) *
									  Max((uint64) 1, mapping_count));

	for (row = 0; row < mapping_count; row++)
		populate_mapping_from_tuple(&new_mappings[row], SPI_tuptable->vals[row],
									SPI_tuptable->tupdesc, target_generation);

	worker_mappings = new_mappings;
	worker_mapping_count = (int) mapping_count;

	/* SPI_prepare changes SPI_tuptable, so plans are built in a second pass. */
	for (row = 0; row < mapping_count; row++)
		prepare_mapping_plans(&new_mappings[row]);

*mapping_count_out = mapping_count;
*configured_mapping_count_out = configured_mapping_count;
}
