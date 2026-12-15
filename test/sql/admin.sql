\set ECHO none
\set QUIET 1
\pset format unaligned
\pset tuples_only on
\pset fieldsep '|'

CREATE EXTENSION pg_local_cache;
SELECT 'create-extension=', EXISTS (
    SELECT 1 FROM pg_catalog.pg_extension WHERE extname = 'pg_local_cache'
);
SELECT 'enabled-guc-context=', (
    SELECT context = 'sighup' AND setting = 'on'
      FROM pg_catalog.pg_settings
     WHERE name = 'pg_local_cache.enabled'
);
SELECT 'tls-guc-contexts=', (
    SELECT count(*) = 5 AND bool_and(context = 'postmaster')
      FROM pg_catalog.pg_settings
     WHERE name = ANY (ARRAY[
         'pg_local_cache.tls',
         'pg_local_cache.tls_cert_file',
         'pg_local_cache.tls_key_file',
         'pg_local_cache.tls_ca_file',
         'pg_local_cache.tls_min_protocol_version'
     ])
);

WITH old_versions(version) AS (
    VALUES ('1.0.0'), ('1.1.0'), ('1.2.0'), ('1.2.1'), ('1.3.0'),
           ('2.0.0'), ('2.0.1'), ('2.0.2'), ('2.0.3'),
           ('2.0.4'), ('3.0.0'), ('3.1.0'), ('3.1.1')
), target_version AS (
    SELECT default_version
      FROM pg_catalog.pg_available_extensions
     WHERE name = 'pg_local_cache'
), paths AS (
    SELECT * FROM pg_catalog.pg_extension_update_paths('pg_local_cache')
)
SELECT 'update-paths=', (
    SELECT count(paths.source) = (SELECT count(*) FROM old_versions)
       AND (SELECT count(*) FROM target_version) = 1
       AND bool_and(paths.path IS NOT NULL)
      FROM old_versions
      CROSS JOIN target_version
      LEFT JOIN paths ON paths.source = old_versions.version
                     AND paths.target = target_version.default_version
                     AND target_version.default_version <> old_versions.version
);

SET client_min_messages = warning;
CREATE ROLE regress_pglc_worker LOGIN NOINHERIT NOSUPERUSER
    NOCREATEDB NOCREATEROLE NOREPLICATION NOBYPASSRLS;
GRANT CONNECT ON DATABASE contrib_regression TO regress_pglc_worker;
GRANT USAGE ON SCHEMA local_cache TO regress_pglc_worker;
GRANT SELECT ON TABLE local_cache.mapping TO regress_pglc_worker;

SELECT 'worker-role-and-grants=', (
    SELECT r.rolcanlogin AND NOT r.rolsuper AND NOT r.rolinherit
       AND NOT r.rolcreatedb AND NOT r.rolcreaterole
       AND NOT r.rolreplication AND NOT r.rolbypassrls
       AND pg_catalog.has_database_privilege(r.oid, 'contrib_regression', 'CONNECT')
       AND pg_catalog.has_schema_privilege(r.oid, 'local_cache', 'USAGE')
       AND pg_catalog.has_table_privilege(r.oid, 'local_cache.mapping', 'SELECT')
      FROM pg_catalog.pg_roles AS r
     WHERE r.rolname = 'regress_pglc_worker'
);

CREATE FUNCTION pg_temp.attach_error_contains(
    p_relation regclass,
    p_fragment text,
    p_namespace text DEFAULT 'admin_rejected'
)
RETURNS boolean
LANGUAGE plpgsql
AS $function$
BEGIN
    PERFORM local_cache.attach_table(p_relation, false, p_namespace);
    RETURN false;
EXCEPTION WHEN OTHERS THEN
    RETURN pg_catalog.strpos(SQLERRM, p_fragment) > 0;
END
$function$;

CREATE FUNCTION pg_temp.monitor_write_denied()
RETURNS boolean
LANGUAGE plpgsql
AS $function$
DECLARE
    v_attach_denied boolean := false;
    v_detach_denied boolean := false;
    v_invalidate_denied boolean := false;
BEGIN
    BEGIN
        PERFORM local_cache.attach_table('public.pglc_admin_attach'::regclass, false);
    EXCEPTION WHEN insufficient_privilege THEN
        v_attach_denied := true;
    END;
    BEGIN
        PERFORM local_cache.detach_table('public.pglc_admin_attach'::regclass);
    EXCEPTION WHEN insufficient_privilege THEN
        v_detach_denied := true;
    END;
    BEGIN
        PERFORM local_cache.invalidate('admin_attached');
    EXCEPTION WHEN insufficient_privilege THEN
        v_invalidate_denied := true;
    END;
    RETURN v_attach_denied AND v_detach_denied AND v_invalidate_denied;
END
$function$;

DROP TABLE IF EXISTS public.pglc_admin_attach CASCADE;
DROP TABLE IF EXISTS public.pglc_admin_no_pk CASCADE;
DROP TABLE IF EXISTS public.pglc_admin_partitioned CASCADE;
DROP TABLE IF EXISTS public.pglc_admin_partition CASCADE;
DROP TABLE IF EXISTS public.pglc_admin_parent CASCADE;
DROP TABLE IF EXISTS public.pglc_admin_child CASCADE;
DROP TABLE IF EXISTS public.pglc_admin_rls CASCADE;
DROP TABLE IF EXISTS public.pglc_admin_unlogged CASCADE;
CREATE TABLE public.pglc_admin_attach (id bigint PRIMARY KEY, value text);
CREATE TABLE public.pglc_admin_no_pk (id bigint, value text);
CREATE TABLE public.pglc_admin_partitioned (id bigint PRIMARY KEY, value text)
    PARTITION BY RANGE (id);
CREATE TABLE public.pglc_admin_partition PARTITION OF public.pglc_admin_partitioned
    FOR VALUES FROM (0) TO (100);
CREATE TABLE public.pglc_admin_parent (id bigint PRIMARY KEY, value text);
CREATE TABLE public.pglc_admin_child (extra text)
    INHERITS (public.pglc_admin_parent);
CREATE TABLE public.pglc_admin_rls (id bigint PRIMARY KEY, value text);
ALTER TABLE public.pglc_admin_rls ENABLE ROW LEVEL SECURITY;
CREATE UNLOGGED TABLE public.pglc_admin_unlogged (id bigint PRIMARY KEY, value text);
CREATE TEMP TABLE pglc_admin_temp (id bigint PRIMARY KEY, value text);

SELECT 'reject-no-primary-key=', pg_temp.attach_error_contains(
    'public.pglc_admin_no_pk'::regclass, 'has no primary key'
);
SELECT 'reject-partitioned=', pg_temp.attach_error_contains(
    'public.pglc_admin_partitioned'::regclass, 'supports only permanent ordinary tables'
);
SELECT 'reject-inherited=', pg_temp.attach_error_contains(
    'public.pglc_admin_parent'::regclass, 'table inheritance is not supported'
);
SELECT 'reject-rls=', pg_temp.attach_error_contains(
    'public.pglc_admin_rls'::regclass, 'row-level security is not supported'
);
SELECT 'reject-unlogged=', pg_temp.attach_error_contains(
    'public.pglc_admin_unlogged'::regclass, 'supports only permanent ordinary tables'
);
SELECT 'reject-temporary=', pg_temp.attach_error_contains(
    'pg_temp.pglc_admin_temp'::regclass, 'supports only permanent ordinary tables'
);
SELECT 'reject-mapping-table=', pg_temp.attach_error_contains(
    'local_cache.mapping'::regclass, 'cannot attach extension or system table'
);
SELECT 'reject-reserved-crud-namespace=', pg_temp.attach_error_contains(
    'public.pglc_admin_attach'::regclass, 'invalid pg_local_cache namespace', 'CRUD'
);

WITH attached AS (
    SELECT local_cache.attach_table(
        'public.pglc_admin_attach'::regclass, true, 'admin_attached'
    ) AS payload
)
SELECT 'attach-shape=', (
    payload ?& ARRAY['relation', 'namespace', 'primary_key_columns', 'whole_row',
                     'writable', 'worker_role', 'templates']
    AND payload ->> 'namespace' = 'admin_attached'
)
FROM attached;
SELECT 'mapping-row=', (
    SELECT count(*) = 1 AND bool_and(key_columns = ARRAY['id']::name[] AND writable)
      FROM local_cache.mapping
     WHERE namespace = 'admin_attached'
       AND relation = 'public.pglc_admin_attach'::regclass
);
SELECT 'triggers-installed=', (
    SELECT count(*) = 3 AND bool_and(tgenabled = 'A')
      FROM pg_catalog.pg_trigger
     WHERE tgrelid = 'public.pglc_admin_attach'::regclass
       AND tgname IN ('pg_local_cache_statement_guard',
                      'pg_local_cache_row_invalidate',
                      'pg_local_cache_truncate_invalidate')
);
SELECT 'reconcile-table=', (
    local_cache.reconcile_table('public.pglc_admin_attach'::regclass)
        ->> 'namespace' = 'admin_attached'
);
SELECT 'reconcile-all=', (local_cache.reconcile_all() >= 1);
SELECT 'health-shape=', (
    jsonb_typeof(local_cache.health()) = 'object'
    AND local_cache.health() ?& ARRAY['ready', 'resp_enabled', 'cache_enabled',
                                      'tls_enabled',
                                      'workers_configured', 'workers_running',
                                      'active_clients', 'max_clients']
    AND jsonb_typeof(local_cache.health() -> 'ready') = 'boolean'
    AND jsonb_typeof(local_cache.health() -> 'cache_enabled') = 'boolean'
);
SELECT 'stats-shape=', (
    jsonb_typeof(local_cache.stats()) = 'object'
    AND local_cache.stats() ?& ARRAY['cache_hits', 'cache_misses', 'database_reads',
                                     'invalidations', 'tls_handshakes_total',
                                     'tls_handshake_failures_total']
    AND NOT (local_cache.stats() ?| ARRAY[
        'sql_cache_hits', 'sql_cache_misses', 'sql_cache_fills', 'sql_cache_bypasses'
    ])
);
SELECT 'metrics-shape=', (
    (SELECT count(*) = 1 AND bool_and(up = 1 AND cache_capacity > 0
                                      AND workers_running = workers_configured)
       FROM local_cache.metrics())
    AND (SELECT pg_catalog.jsonb_typeof(pg_catalog.to_jsonb(m)) = 'object'
                AND pg_catalog.to_jsonb(m) ?& ARRAY['up', 'cache_capacity', 'workers_running']
                AND pg_catalog.to_jsonb(m) ?& ARRAY[
                    'tls_handshakes_total', 'tls_handshake_failures_total'
                ]
                AND NOT (pg_catalog.to_jsonb(m) ?| ARRAY[
                    'sql_cache_hits_total', 'sql_cache_misses_total',
                    'sql_cache_fills_total', 'sql_cache_bypasses_total'
                ])
           FROM local_cache.metrics() AS m)
);
SELECT 'invalidate-namespace=', (local_cache.invalidate('admin_attached') >= 0);
ALTER TABLE public.pglc_admin_attach ADD COLUMN added text;
SELECT 'alter-keeps-mapping=', (
    local_cache.reconcile_table('public.pglc_admin_attach'::regclass) ->> 'namespace'
        = 'admin_attached'
    AND EXISTS (SELECT 1 FROM local_cache.mapping WHERE namespace = 'admin_attached')
);
ALTER TRIGGER pg_local_cache_row_invalidate ON public.pglc_admin_attach
    RENAME TO pg_local_cache_row_renamed;
SELECT 'reconcile-after-rename-runs=', (
    local_cache.reconcile_table('public.pglc_admin_attach'::regclass) ->> 'namespace'
        = 'admin_attached'
);
-- Separate statement so trigger catalog checks see post-reconcile state.
SELECT 'reconcile-repairs-renamed-trigger=', (
    NOT EXISTS (
        SELECT 1 FROM pg_catalog.pg_trigger
         WHERE tgrelid = 'public.pglc_admin_attach'::regclass
           AND tgname = 'pg_local_cache_row_renamed'
    )
    AND (
        SELECT count(*) = 3 AND bool_and(tgenabled = 'A')
          FROM pg_catalog.pg_trigger
         WHERE tgrelid = 'public.pglc_admin_attach'::regclass
           AND tgname IN ('pg_local_cache_statement_guard',
                          'pg_local_cache_row_invalidate',
                          'pg_local_cache_truncate_invalidate')
    )
);

CREATE ROLE regress_pglc_monitor NOLOGIN NOSUPERUSER NOCREATEDB NOCREATEROLE
    NOINHERIT NOREPLICATION NOBYPASSRLS;
GRANT USAGE ON SCHEMA local_cache TO regress_pglc_monitor;
GRANT EXECUTE ON FUNCTION local_cache.health() TO regress_pglc_monitor;
GRANT EXECUTE ON FUNCTION local_cache.stats() TO regress_pglc_monitor;
GRANT EXECUTE ON FUNCTION local_cache.metrics() TO regress_pglc_monitor;
SET ROLE regress_pglc_monitor;
SELECT 'monitor-least-privilege-acl=', (
    (local_cache.health() ? 'ready')
    AND (SELECT count(*) = 1 FROM local_cache.metrics())
    AND jsonb_typeof(local_cache.stats()) = 'object'
    AND NOT pg_catalog.has_table_privilege(current_user, 'local_cache.mapping', 'SELECT')
    AND pg_temp.monitor_write_denied()
);
RESET ROLE;
-- Separate statements: subqueries in the detaching statement would still see
-- the pre-detach snapshot.
SELECT 'detach-returns-true=', local_cache.detach_table('public.pglc_admin_attach'::regclass);
SELECT 'detach-removes-trigger-and-mapping=', (
    NOT EXISTS (SELECT 1 FROM local_cache.mapping WHERE namespace = 'admin_attached')
    AND NOT EXISTS (SELECT 1 FROM pg_catalog.pg_trigger
                     WHERE tgrelid = 'public.pglc_admin_attach'::regclass
                       AND tgname LIKE 'pg_local_cache_%')
);
CREATE TABLE public.pglc_admin_drop (id bigint PRIMARY KEY);
SELECT 'drop-fixture-attached=', (
    local_cache.attach_table(
        'public.pglc_admin_drop'::regclass, false, 'admin_drop'
    ) IS NOT NULL
);
BEGIN;
DROP TABLE public.pglc_admin_drop;
ROLLBACK;
SELECT 'drop-rollback-keeps-mapping=', (
    EXISTS (SELECT 1 FROM local_cache.mapping WHERE namespace = 'admin_drop')
    AND (
        SELECT count(*) = 3
          FROM pg_catalog.pg_trigger
         WHERE tgrelid = 'public.pglc_admin_drop'::regclass
           AND tgname LIKE 'pg_local_cache_%'
    )
);
DROP TABLE public.pglc_admin_drop;
SELECT 'drop-removes-mapping=', NOT EXISTS (
    SELECT 1 FROM local_cache.mapping WHERE namespace = 'admin_drop'
);

DROP TABLE public.pglc_admin_attach CASCADE;
DROP TABLE public.pglc_admin_no_pk CASCADE;
DROP TABLE public.pglc_admin_partitioned CASCADE;
DROP TABLE public.pglc_admin_parent CASCADE;
DROP TABLE public.pglc_admin_rls CASCADE;
DROP TABLE public.pglc_admin_unlogged CASCADE;
DROP OWNED BY regress_pglc_worker;
DROP ROLE regress_pglc_worker;
DROP OWNED BY regress_pglc_monitor;
DROP ROLE regress_pglc_monitor;
