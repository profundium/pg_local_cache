package integration

import (
	"bytes"
	"context"
	"crypto/rand"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"net"
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"strconv"
	"strings"
	"testing"
	"time"

	"github.com/jackc/pgx/v5"
)

const smokePrefix = "PG_LOCAL_CACHE_SMOKE_"

const smokeTriggerNames = `('pg_local_cache_statement_guard', 'pg_local_cache_row_invalidate', 'pg_local_cache_truncate_invalidate')`

type dockerSmoke struct {
	Config
	root, project, override, tokenFile string
	hostPGPort, hostRESPPort           string
	buildID, major, variant            string
	mismatchDB, adminRole              string
	cacheEntries, maxClients           int
	clientsPerWorker, prepared         int
}

func TestDockerSmoke(t *testing.T) {
	if os.Getenv("PG_LOCAL_CACHE_SMOKE") != "1" && !strings.Contains(flag.Lookup("test.run").Value.String(), "TestDockerSmoke") {
		t.Skip("select TestDockerSmoke or set PG_LOCAL_CACHE_SMOKE=1")
	}
	t.Setenv("PGOPTIONS", "")
	t.Setenv("PGSERVICE", "")
	t.Setenv("PGSSLMODE", "disable")
	s := startDockerSmoke(t)
	for _, check := range []struct {
		name string
		run  func(*testing.T)
	}{
		{"attach CLI and dump", s.attachCLI},
		{"native attach privileges", s.nativeAttach},
		{"managed trigger ownership", s.triggerOwnership},
		{"schema rename and rollback", s.schemaRename},
		{"worker catalog drift", s.workerDrift},
		{"attach retains the original relation OID", s.relationRace},
		{"token framing across restarts", s.tokenFraming},
		{"configured capacity", s.configuredCapacity},
		{"pipeline", func(t *testing.T) { runPipelineTests(t, s.Config) }},
		{"whole-row", func(t *testing.T) { runWholeRowTests(t, s.Config) }},
		{"monitoring and global client limit", s.monitoring},
		{"binary identity", s.binaryIdentity},
		{"entrypoint token permissions", s.entrypointPermissions},
		{"extension drop and rollback", s.dropExtension},
	} {
		if !t.Run(check.name, check.run) {
			return
		}
	}
}

func startDockerSmoke(t *testing.T) *dockerSmoke {
	t.Helper()
	root, err := filepath.Abs("../..")
	if err != nil {
		t.Fatal(err)
	}
	s := &dockerSmoke{
		root: root, major: envOr("POSTGRES_MAJOR", "16"), variant: envOr("POSTGRES_VARIANT", "bookworm"),
		mismatchDB: "postgres", adminRole: smokeIdentifier(t, "ADMIN_ROLE", "local_cache_admin"),
		cacheEntries: smokeNumber(t, "CACHE_ENTRIES", "65536"), maxClients: smokeNumber(t, "MAX_CLIENTS", "32"),
		clientsPerWorker: smokeNumber(t, "MAX_CLIENTS_PER_WORKER", "16"), prepared: smokeNumber(t, "MAX_PREPARED_TRANSACTIONS", "0"),
		Config: Config{
			PGHost: "127.0.0.1", PGUser: "postgres", PGDatabase: smokeIdentifier(t, "DATABASE", "app"),
			PGPassword: rand.Text(), RESPHost: "127.0.0.1", AuthToken: rand.Text() + rand.Text(),
			TestRole:    smokeIdentifier(t, "ROLE", "local_cache_worker"),
			TestAppRole: smokeIdentifier(t, "APP_ROLE", "app_user"), TestAppHost: "127.0.0.1",
			TestAppPassword: envOr(smokePrefix+"APP_PASSWORD", rand.Text()),
			TestWriterHost:  "127.0.0.1", TestHooksRequired: true,
		},
	}
	s.TestWriterRole, s.TestWriterPassword = s.TestAppRole, s.TestAppPassword
	if len(s.TestAppPassword) < 16 {
		t.Fatal(smokePrefix + "APP_PASSWORD must contain at least 16 bytes")
	}
	if s.PGDatabase == s.mismatchDB {
		s.mismatchDB = "template1"
	}
	if !regexp.MustCompile(`^(14|15|16|17|18|19)$`).MatchString(s.major) {
		t.Fatalf("unsupported POSTGRES_MAJOR %q", s.major)
	}
	if s.variant != "bookworm" && s.variant != "alpine3.23" {
		t.Fatalf("unsupported POSTGRES_VARIANT %q", s.variant)
	}
	cmd := exec.Command("git", "rev-parse", "--verify", "HEAD")
	cmd.Dir = s.root
	out, err := cmd.CombinedOutput()
	if err != nil {
		t.Fatalf("resolve build identity: %v\n%s", err, out)
	}
	s.buildID = strings.TrimSpace(string(out))
	if !regexp.MustCompile(`^[0-9a-f]{40}$`).MatchString(s.buildID) {
		t.Fatalf("unexpected Git commit identity %q", s.buildID)
	}

	keep := smokeFlag(t, "KEEP")
	s.hostPGPort = envOr("POSTGRES_HOST_PORT", strconv.Itoa(freeLoopbackPort(t)))
	s.hostRESPPort = envOr("PG_LOCAL_CACHE_HOST_PORT", strconv.Itoa(freeLoopbackPort(t)))
	dir, err := os.MkdirTemp("", "pglc_smoke_")
	if err != nil {
		t.Fatal(err)
	}
	s.project = filepath.Base(dir)
	s.override = filepath.Join(dir, "compose.override.yaml")
	s.tokenFile = filepath.Join(dir, "pg_local_cache_auth_token")
	passwordFile := filepath.Join(dir, "postgres_password")
	// Retained Compose projects still need the mounted files for later restarts.
	t.Cleanup(func() {
		if keep {
			t.Logf("kept Compose project %s and secret directory %s", s.project, dir)
			return
		}
		if err := os.RemoveAll(dir); err != nil {
			t.Errorf("remove smoke directory: %v", err)
		}
	})
	smokeWrite(t, passwordFile, s.PGPassword+"\n")
	smokeWrite(t, s.tokenFile, s.AuthToken+"\n")
	smokeWrite(t, s.override, fmt.Sprintf(`services:
  postgres:
    image: %s:smoke
    build:
      args:
        PGLC_TEST_HOOKS: "1"
    environment:
      POSTGRES_DB: %q
      PG_LOCAL_CACHE_DATABASE: %q
      PG_LOCAL_CACHE_ROLE: %q
      PG_LOCAL_CACHE_CACHE_ENTRIES: %q
      PG_LOCAL_CACHE_MAX_CLIENTS: %q
      PG_LOCAL_CACHE_MAX_CLIENTS_PER_WORKER: %q
    command: [postgres, -c, max_prepared_transactions=%d]
secrets:
  postgres_password:
    file: %q
  pg_local_cache_auth_token:
    file: %q
`, s.project, s.PGDatabase, s.PGDatabase, s.TestRole, strconv.Itoa(s.cacheEntries), strconv.Itoa(s.maxClients),
		strconv.Itoa(s.clientsPerWorker), s.prepared, passwordFile, s.tokenFile))
	t.Cleanup(func() {
		if t.Failed() {
			logs, err := s.compose("", "logs", "--no-color", "postgres")
			t.Logf("PostgreSQL container logs (%v)\n%s", err, logs)
		}
		if !keep {
			if output, err := s.compose("", "down", "--volumes", "--remove-orphans", "--rmi", "all"); err != nil {
				t.Errorf("remove Compose project %s: %v\n%s", s.project, err, output)
			}
		}
	})
	s.composeOK(t, "", "up", "--detach", "--build", "--wait")
	s.PGPort = s.publishedPort(t, "5432")
	s.RESPPort = s.publishedPort(t, "6380")
	t.Logf("PostgreSQL %s %s on port %d, RESP on port %d", s.major, s.variant, s.PGPort, s.RESPPort)

	db := ConnectPG(t, s.Config)
	RequireTestHooks(t, db, s.Config)
	app := QuoteIdent(s.TestAppRole)
	ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
	defer cancel()
	defer db.Close(ctx)
	if _, err := db.Exec(ctx, "CREATE ROLE "+app+" LOGIN PASSWORD "+QuoteLiteral(s.TestAppPassword)+
		" NOSUPERUSER NOCREATEDB NOCREATEROLE NOINHERIT NOREPLICATION NOBYPASSRLS"); err != nil {
		t.Fatalf("create application role: %v", err)
	}
	ExecMultiSQL(t, db, "GRANT CONNECT ON DATABASE "+QuoteIdent(s.PGDatabase)+" TO "+app+"; GRANT USAGE ON SCHEMA public TO "+app)
	return s
}

func smokeIdentifier(t *testing.T, setting, fallback string) string {
	t.Helper()
	value := envOr(smokePrefix+setting, fallback)
	if !regexp.MustCompile(`^[A-Za-z_][A-Za-z0-9_$]{0,62}$`).MatchString(value) {
		t.Fatalf("%s%s must be a PostgreSQL identifier", smokePrefix, setting)
	}
	return value
}

func smokeNumber(t *testing.T, setting, fallback string) int {
	t.Helper()
	value, err := strconv.ParseUint(envOr(smokePrefix+setting, fallback), 10, 31)
	if err != nil {
		t.Fatalf("%s%s must be a nonnegative integer", smokePrefix, setting)
	}
	return int(value)
}

func smokeFlag(t *testing.T, setting string) bool {
	t.Helper()
	value := envOr(smokePrefix+setting, "0")
	if value != "0" && value != "1" {
		t.Fatalf("%s%s must be 0 or 1", smokePrefix, setting)
	}
	return value == "1"
}

func smokeWrite(t *testing.T, path, value string) {
	t.Helper()
	if err := os.WriteFile(path, []byte(value), 0600); err != nil {
		t.Fatal(err)
	}
}

func freeLoopbackPort(t *testing.T) int {
	t.Helper()
	ln, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatalf("allocate loopback port: %v", err)
	}
	port := ln.Addr().(*net.TCPAddr).Port
	ln.Close()
	return port
}

func (s *dockerSmoke) compose(input string, args ...string) (string, error) {
	ctx, cancel := context.WithTimeout(context.Background(), 8*time.Minute)
	defer cancel()
	cmd := exec.CommandContext(ctx, "docker", append([]string{"compose", "--project-name", s.project,
		"--file", filepath.Join(s.root, "compose.yaml"), "--file", s.override}, args...)...)
	cmd.Dir = s.root
	cmd.Env = append(cmd.Environ(), "POSTGRES_MAJOR="+s.major, "POSTGRES_VARIANT="+s.variant,
		"PGLC_BUILD_ID="+s.buildID, "POSTGRES_HOST_PORT="+s.hostPGPort,
		"PG_LOCAL_CACHE_HOST_PORT="+s.hostRESPPort, "PGPASSWORD="+s.TestAppPassword)
	cmd.Stdin = strings.NewReader(input)
	output, err := cmd.CombinedOutput()
	return string(output), err
}

func (s dockerSmoke) composeOK(t *testing.T, input string, args ...string) string {
	t.Helper()
	output, err := s.compose(input, args...)
	if err != nil {
		t.Fatalf("docker compose %s: %v\n%s", strings.Join(args, " "), err, output)
	}
	return output
}

func (s dockerSmoke) publishedPort(t *testing.T, port string) int {
	t.Helper()
	binding := strings.TrimSpace(s.composeOK(t, "", "port", "postgres", port))
	host, published, err := net.SplitHostPort(binding)
	if err != nil || host != "127.0.0.1" {
		t.Fatalf("port %s must have a loopback binding, got %q", port, binding)
	}
	result, err := strconv.Atoi(published)
	if err != nil || result < 1 || result > 65535 {
		t.Fatalf("invalid published port %q", binding)
	}
	return result
}

func smokeEqual[T comparable](t *testing.T, got, want T) {
	t.Helper()
	if got != want {
		t.Fatalf("got %v, want %v", got, want)
	}
}

func smokeSQLWant(t *testing.T, db *pgx.Conn, want, query string, args ...any) {
	t.Helper()
	got := QueryString(t, db, query, args...)
	if got != want {
		t.Fatalf("query returned %q, want %q\n%s", got, want, query)
	}
}

func smokeExecError(t *testing.T, db *pgx.Conn, query, want string) {
	t.Helper()
	ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
	defer cancel()
	if _, err := db.Exec(ctx, query); err == nil || !strings.Contains(err.Error(), want) {
		t.Fatalf("%s returned %v, want an error containing %q", query, err, want)
	}
}

func (s dockerSmoke) attachCLI(t *testing.T) {
	db := ConnectPG(t, s.Config)
	appCfg := s.Config
	appCfg.PGUser, appCfg.PGPassword = s.TestAppRole, s.TestAppPassword
	app := ConnectPG(t, appCfg)
	smokeSQLWant(t, app, s.TestAppRole+"|"+s.TestAppRole+"|f|f|f|f|f", `
		SELECT concat_ws('|', current_user, session_user, rolsuper, rolcreatedb, rolcreaterole, rolreplication, rolbypassrls)
		FROM pg_catalog.pg_roles WHERE rolname = current_user`)
	smokeSQLWant(t, app, "f|f|f|f|f", `
		SELECT concat_ws('|', has_schema_privilege(current_user, 'local_cache', 'USAGE'),
			(SELECT has_table_privilege(current_user, c.oid, 'SELECT') FROM pg_catalog.pg_class AS c
			 JOIN pg_catalog.pg_namespace AS n ON n.oid = c.relnamespace WHERE n.nspname = 'local_cache' AND c.relname = 'mapping'),
			bool_or(has_function_privilege(current_user, p.oid, 'EXECUTE')) FILTER (WHERE p.proname = 'detach_table'),
			bool_or(has_function_privilege(current_user, p.oid, 'EXECUTE')) FILTER (WHERE p.proname = 'invalidate'),
			bool_or(has_function_privilege(current_user, p.oid, 'EXECUTE')) FILTER (WHERE p.proname = 'attach_table'))
		FROM pg_catalog.pg_proc AS p JOIN pg_catalog.pg_namespace AS n ON n.oid = p.pronamespace
		WHERE n.nspname = 'local_cache'`)

	ExecMultiSQL(t, db, `
		CREATE TABLE public.pglc_attach_smoke (id bigint PRIMARY KEY, value text NOT NULL);
		INSERT INTO public.pglc_attach_smoke VALUES (1, 'attached');
		CREATE TABLE public.pglc_attach_other_smoke (id bigint PRIMARY KEY, value text NOT NULL);
		CREATE TABLE public.pglc_attach_composite_smoke (
			tenant_id bigint NOT NULL, id bigint NOT NULL, value text NOT NULL, PRIMARY KEY (tenant_id, id));`)
	const cli = "pg_local_cache_attach"
	const table = "public.pglc_attach_smoke"
	const other = "public.pglc_attach_other_smoke"
	const composite = "public.pglc_attach_composite_smoke"
	const namespace = "pglc_attach_smoke"
	attachError := func(want string, args ...string) {
		t.Helper()
		out, err := s.compose("", args...)
		var status *exec.ExitError
		if !errors.As(err, &status) || !regexp.MustCompile(want).MatchString(out) {
			t.Fatalf("attach command returned %v, want failure matching %q\n%s", err, want, out)
		}
	}
	attachError("is not served by pg_local_cache workers", "exec", "-T", "postgres", cli,
		"--database", s.mismatchDB, "--table", table)
	attachError("permission denied|must be superuser or (a member of|have privileges of) pg_read_all_settings",
		"exec", "-T", "--env", "POSTGRES_USER="+s.TestAppRole, "--env", "PGPASSWORD", "postgres", cli,
		"--database", s.PGDatabase, "--table", table)
	const relationQuery = `SELECT relation::oid::bigint FROM local_cache.mapping WHERE namespace = $1`
	smokeEqual(t, QueryInt64(t, db, "SELECT count(*) FROM local_cache.mapping WHERE namespace = $1", namespace), int64(0))

	type cliMapping struct {
		wholeRowMapping
		Namespace string `json:"namespace"`
		Relation  string `json:"relation"`
	}
	attach := func(relation, namespace string, options ...string) cliMapping {
		t.Helper()
		args := []string{"exec", "-T", "postgres", cli, "--database", s.PGDatabase, "--table", relation, "--namespace", namespace}
		out := s.composeOK(t, "", append(args, options...)...)
		var result cliMapping
		// The CLI can emit a detach result before the mapping JSON on --replace.
		_, payload, _ := strings.Cut(out, "{")
		if err := json.Unmarshal([]byte("{"+payload), &result); err != nil {
			t.Fatalf("decode attach JSON: %v\n%s", err, out)
		}
		return result
	}
	attached := attach(table, namespace, "--writable")
	if attached.Namespace != namespace || !attached.WholeRow || !attached.Writable || strings.Join(attached.PrimaryKeyColumns, ",") != "id" {
		t.Fatalf("unexpected writable attach response %+v", attached)
	}
	smokeSQLWant(t, db, "{id}|t|3|t|t", `
		SELECT concat_ws('|', m.key_columns::text, m.writable,
			(SELECT count(*) FROM pg_catalog.pg_trigger WHERE tgrelid = m.relation AND tgenabled = 'A' AND tgname IN `+smokeTriggerNames+`),
			has_schema_privilege($1, 'public', 'USAGE'),
			has_table_privilege($1, m.relation, 'SELECT') AND has_table_privilege($1, m.relation, 'INSERT')
				AND has_table_privilege($1, m.relation, 'UPDATE') AND has_table_privilege($1, m.relation, 'DELETE'))
		FROM local_cache.mapping AS m WHERE m.namespace = $2`, s.TestRole, namespace)

	attachedOID := QueryInt64(t, db, "SELECT $1::regclass::oid::bigint", table)
	attachError("pass --replace to remap it", "exec", "-T", "postgres", cli, "--database", s.PGDatabase,
		"--namespace", namespace, "--table", other)
	smokeEqual(t, QueryInt64(t, db, relationQuery, namespace), attachedOID)
	replaced := attach(other, namespace, "--replace")
	smokeEqual(t, replaced.Relation, other)
	smokeEqual(t, QueryInt64(t, db, relationQuery, namespace), QueryInt64(t, db, "SELECT $1::regclass::oid::bigint", other))

	const compositeNamespace = "pglc_attach_composite_smoke"
	compositeMapping := attach(composite, compositeNamespace)
	if !compositeMapping.WholeRow || strings.Join(compositeMapping.PrimaryKeyColumns, ",") != "tenant_id,id" {
		t.Fatalf("unexpected composite attach response %+v", compositeMapping)
	}
	smokeSQLWant(t, db, "{tenant_id,id}|f", `
		SELECT concat_ws('|', key_columns::text, writable) FROM local_cache.mapping WHERE namespace = $1`, compositeNamespace)

	dump := s.composeOK(t, "", "exec", "-T", "postgres", "pg_dump", "--username", "postgres", "--dbname", s.PGDatabase,
		"--data-only", "--no-owner", "--no-privileges")
	if !strings.Contains(dump, "COPY local_cache.mapping") || !strings.Contains(dump, compositeNamespace) {
		t.Fatal("pg_dump omitted the mapping data")
	}
	ExecMultiSQL(t, db, "DROP TABLE "+table+", "+other+", "+composite)
}

func (s dockerSmoke) waitMappingHealth(t *testing.T, db *pgx.Conn, expected string) {
	t.Helper()
	waitUntil(t, "mapping health "+expected, 10*time.Second, func() bool {
		health := ReadHealth(t, db)
		incomplete, ok := health["workers_with_incomplete_mappings"].(float64)
		if expected == "incomplete" {
			return ok && incomplete > 0 && health["ready"] == false
		}
		return ok && incomplete == 0 && health["ready"] == true
	})
}

func smokeUnknownMapping(err error) bool {
	var response *RespError
	return errors.As(err, &response) && strings.Contains(response.Msg, "unknown table mapping")
}

func (s dockerSmoke) schemaRename(t *testing.T) {
	db := ConnectPG(t, s.Config)
	ExecMultiSQL(t, db, `
		CREATE SCHEMA pglc_schema_rename_smoke;
		CREATE TABLE pglc_schema_rename_smoke.pglc_schema_table_smoke (id bigint PRIMARY KEY, value text NOT NULL);
		INSERT INTO pglc_schema_rename_smoke.pglc_schema_table_smoke VALUES (1, 'schema-row');
		SELECT local_cache.attach_table('pglc_schema_rename_smoke.pglc_schema_table_smoke'::regclass, false, 'schema-rename-smoke');`)
	oid := QueryInt64(t, db, `SELECT 'pglc_schema_rename_smoke.pglc_schema_table_smoke'::regclass::oid::bigint`)
	const triggerOIDs = `SELECT string_agg(oid::text, ',' ORDER BY tgname) FROM pg_catalog.pg_trigger
		WHERE tgrelid = $1::oid AND tgname IN ` + smokeTriggerNames
	original := QueryString(t, db, triggerOIDs, oid)
	client := OpenRESP(t, s.Config)
	wireKey := func(schema string) string { return CrudKey(s.PGDatabase+"."+schema+".pglc_schema_table_smoke", 1) }
	checkWire := func(schema string) {
		t.Helper()
		assertWholeRow(t, WaitForMapping(t, client, wireKey(schema)), map[string]any{"id": float64(1), "value": "schema-row"})
	}
	checkRejection := func(schema string) {
		t.Helper()
		waitUntil(t, "obsolete wire name "+schema+" to be rejected", 10*time.Second, func() bool {
			_, err := client.MGet(wireKey(schema))
			return smokeUnknownMapping(err)
		})
	}
	checkWire("pglc_schema_rename_smoke")
	ExecSQL(t, db, "ALTER SCHEMA pglc_schema_rename_smoke RENAME TO pglc_schema_renamed_smoke")
	checkWire("pglc_schema_renamed_smoke")
	checkRejection("pglc_schema_rename_smoke")
	s.waitMappingHealth(t, db, "ready")

	smokeSQLWant(t, db, "t|t|3|3|3|t|t|true|0", `
		SELECT concat_ws('|', m.relation::oid = $1::oid,
			to_regclass('pglc_schema_renamed_smoke.pglc_schema_table_smoke')::oid = $1::oid,
			(SELECT count(*) FROM pg_catalog.pg_trigger WHERE tgrelid = $1::oid AND tgname IN `+smokeTriggerNames+`),
			(SELECT count(*) FROM pg_catalog.pg_trigger WHERE tgrelid = $1::oid AND tgname IN `+smokeTriggerNames+` AND tgenabled = 'A'),
			(SELECT count(*) FROM pg_catalog.pg_trigger AS t JOIN pg_catalog.pg_depend AS d
				ON d.classid = 'pg_catalog.pg_trigger'::regclass AND d.objid = t.oid AND d.deptype = 'x'
				JOIN pg_catalog.pg_extension AS e ON e.oid = d.refobjid AND e.extname = 'pg_local_cache' WHERE t.tgrelid = $1::oid),
			has_schema_privilege($2, 'pglc_schema_renamed_smoke', 'USAGE'),
			has_table_privilege($2, $1::oid, 'SELECT'),
			local_cache.health()->>'ready', local_cache.health()->>'workers_with_incomplete_mappings')
		FROM local_cache.mapping AS m WHERE m.namespace = 'schema-rename-smoke'`, oid, s.TestRole)
	smokeSQLWant(t, db, "pglc_schema_renamed_smoke.pglc_schema_table_smoke",
		`SELECT local_cache.reconcile_table($1::oid::regclass)->>'relation'`, oid)
	ExecMultiSQL(t, db, "BEGIN; ALTER SCHEMA pglc_schema_renamed_smoke RENAME TO pglc_schema_rollback_smoke; ROLLBACK")
	checkWire("pglc_schema_renamed_smoke")
	checkRejection("pglc_schema_rollback_smoke")
	s.waitMappingHealth(t, db, "ready")
	smokeSQLWant(t, db, original, triggerOIDs, oid)
	smokeSQLWant(t, db, "t|t|t|t|t|true|0", `
		SELECT concat_ws('|', to_regnamespace('pglc_schema_renamed_smoke') IS NOT NULL,
			to_regnamespace('pglc_schema_rollback_smoke') IS NULL,
			(SELECT relation::oid = $1::oid FROM local_cache.mapping WHERE namespace = 'schema-rename-smoke'),
			has_schema_privilege($2, 'pglc_schema_renamed_smoke', 'USAGE'), has_table_privilege($2, $1::oid, 'SELECT'),
			local_cache.health()->>'ready', local_cache.health()->>'workers_with_incomplete_mappings')`, oid, s.TestRole)
	ExecSQL(t, db, "SELECT local_cache.detach_table($1::oid::regclass)", oid)
	ExecMultiSQL(t, db, "DROP TABLE pglc_schema_renamed_smoke.pglc_schema_table_smoke; DROP SCHEMA pglc_schema_renamed_smoke")
}

func (s dockerSmoke) workerDrift(t *testing.T) {
	db := ConnectPG(t, s.Config)
	const table = "public.pglc_worker_drift_smoke"
	const reconcile = `SELECT local_cache.reconcile_table('public.pglc_worker_drift_smoke'::regclass)`
	const namespace = "worker-drift-smoke"
	role := QuoteIdent(s.TestRole)
	ExecSQL(t, db, "CREATE TABLE "+table+" (id bigint PRIMARY KEY, value text NOT NULL)")
	ExecSQL(t, db, "SELECT local_cache.attach_table($1::regclass, false, $2)", table, namespace)
	s.waitMappingHealth(t, db, "ready")

	for _, check := range []struct{ name, change, observed, repair string }{
		{"read-only privileges", "GRANT INSERT ON " + table + " TO " + role,
			`SELECT has_table_privilege($1, relation, 'INSERT')::text FROM local_cache.mapping WHERE namespace = $2`, reconcile},
		{"worker owns table", "ALTER TABLE " + table + " OWNER TO " + role,
			`SELECT (c.relowner = $1::regrole)::text FROM local_cache.mapping AS m
				JOIN pg_catalog.pg_class AS c ON c.oid = m.relation WHERE m.namespace = $2`,
			"ALTER TABLE " + table + " OWNER TO postgres; " + reconcile},
		{"extension membership", "ALTER EXTENSION plpgsql ADD TABLE " + table,
			`SELECT EXISTS (SELECT 1 FROM pg_catalog.pg_depend AS d JOIN pg_catalog.pg_extension AS e
				ON e.oid = d.refobjid AND e.extname = 'plpgsql'
				WHERE d.classid = 'pg_catalog.pg_class'::regclass AND d.objid = m.relation AND d.deptype = 'e')::text
				FROM local_cache.mapping AS m WHERE m.namespace = $1`, "ALTER EXTENSION plpgsql DROP TABLE " + table},
	} {
		if !t.Run(check.name, func(t *testing.T) {
			ExecSQL(t, db, check.change)
			s.waitMappingHealth(t, db, "incomplete")
			if check.name == "extension membership" {
				smokeSQLWant(t, db, "true", check.observed, namespace)
			} else {
				smokeSQLWant(t, db, "true", check.observed, s.TestRole, namespace)
			}
			ExecMultiSQL(t, db, check.repair)
			s.waitMappingHealth(t, db, "ready")
		}) {
			return
		}
	}
	ExecSQL(t, db, "SELECT local_cache.detach_table($1::regclass)", table)
	ExecSQL(t, db, "DROP TABLE "+table)
}

func (s dockerSmoke) relationRace(t *testing.T) {
	db := ConnectPG(t, s.Config)
	locker := NewConcurrentPGConn(t, s.Config)
	attacher := NewConcurrentPGConn(t, s.Config)
	const relation = "public.pglc_oid_race_smoke"
	ExecSQL(t, db, "CREATE TABLE "+relation+" (id bigint PRIMARY KEY, value text NOT NULL)")
	oid := QueryInt64(t, db, "SELECT $1::regclass::oid::bigint", relation)
	ctx, cancel := context.WithTimeout(context.Background(), 20*time.Second)
	defer cancel()
	tx, err := locker.Begin(ctx)
	if err != nil {
		t.Fatal(err)
	}
	defer tx.Rollback(ctx)
	if _, err := tx.Exec(ctx, "ALTER TABLE "+relation+" RENAME TO pglc_oid_race_original_smoke; CREATE TABLE "+relation+
		" (id bigint PRIMARY KEY, value text NOT NULL)"); err != nil {
		t.Fatal(err)
	}
	var attachErr error
	attached := make(chan struct{})
	pid := attacher.PgConn().PID()
	go func() {
		_, attachErr = attacher.Exec(ctx, `SELECT local_cache.attach_table($1::oid::regclass, false, 'oid-race-smoke')`, oid)
		close(attached)
	}()
	defer func() {
		cancel()
		<-attached
	}()
	waitUntil(t, "attach to wait on the renamed relation lock", 5*time.Second, func() bool {
		return QueryInt64(t, db, `SELECT count(*) FROM pg_catalog.pg_locks WHERE relation = $1::oid AND pid = $2 AND NOT granted`, oid, pid) > 0
	})
	if err := tx.Commit(ctx); err != nil {
		t.Fatal(err)
	}
	<-attached
	if attachErr != nil {
		t.Fatalf("concurrent attach failed: %v", attachErr)
	}
	smokeSQLWant(t, db, "t|3|t|0|f", `
		SELECT concat_ws('|', m.relation::oid = $1::oid,
			(SELECT count(*) FROM pg_catalog.pg_trigger WHERE tgrelid = $1::oid AND tgname IN `+smokeTriggerNames+`),
			has_table_privilege($2, $1::oid, 'SELECT'),
			(SELECT count(*) FROM pg_catalog.pg_trigger WHERE tgrelid = 'public.pglc_oid_race_smoke'::regclass AND tgname IN `+smokeTriggerNames+`),
			has_table_privilege($2, 'public.pglc_oid_race_smoke', 'SELECT'))
		FROM local_cache.mapping AS m WHERE m.namespace = 'oid-race-smoke'`, oid, s.TestRole)
	ExecSQL(t, db, "SELECT local_cache.detach_table($1::oid::regclass)", oid)
	ExecMultiSQL(t, db, "DROP TABLE public.pglc_oid_race_original_smoke, public.pglc_oid_race_smoke")
}

func (s dockerSmoke) checkAuthFraming(t *testing.T) {
	t.Helper()
	client := OpenRESP(t, s.Config)
	client.Close()
	changed := byte('A')
	if s.AuthToken[len(s.AuthToken)-1] == changed {
		changed = 'B'
	}
	wrong, err := dialRESPConfig(s.Config)
	if err != nil {
		t.Fatal(err)
	}
	defer wrong.Close()
	var response *RespError
	if err := wrong.Auth(s.AuthToken[:len(s.AuthToken)-1] + string(changed)); !errors.As(err, &response) || !strings.HasPrefix(response.Msg, "WRONGPASS ") {
		t.Fatalf("changed token returned %v, want WRONGPASS", err)
	}
}

func (s *dockerSmoke) tokenFraming(t *testing.T) {
	id := strings.TrimSpace(s.composeOK(t, "", "ps", "-q", "postgres"))
	ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
	defer cancel()
	restarts, err := exec.CommandContext(ctx, "docker", "inspect", "--format", "{{.RestartCount}}", id).CombinedOutput()
	if err != nil {
		t.Fatalf("inspect PostgreSQL container %s: %v\n%s", id, err, restarts)
	}
	smokeEqual(t, strings.TrimSpace(string(restarts)), "0")
	s.checkAuthFraming(t)
	for _, suffix := range []string{"\r\n", ""} {
		smokeWrite(t, s.tokenFile, s.AuthToken+suffix)
		s.composeOK(t, "", "restart", "postgres")
		s.composeOK(t, "", "up", "--detach", "--wait")
		s.PGPort = s.publishedPort(t, "5432")
		s.RESPPort = s.publishedPort(t, "6380")
		waitUntil(t, "RESP listener after restart", 15*time.Second, func() bool {
			conn, err := dialRESPConfig(s.Config)
			if err != nil {
				return false
			}
			conn.Close()
			return true
		})
		s.checkAuthFraming(t)
	}
	db := ConnectPG(t, s.Config)
	smokeEqual(t, QueryInt64(t, db, "SELECT count(*) FROM pg_catalog.pg_stat_activity WHERE "+respWorkerFilter), int64(8))
}

func (s dockerSmoke) configuredCapacity(t *testing.T) {
	db := ConnectPG(t, s.Config)
	smokeEqual(t, GUCInt(t, db, "pg_local_cache.cache_entries"), int64(s.cacheEntries))
	smokeEqual(t, GUCInt(t, db, "pg_local_cache.max_clients"), int64(s.maxClients))
	smokeEqual(t, GUCInt(t, db, "pg_local_cache.max_clients_per_worker"), int64(s.clientsPerWorker))
	smokeEqual(t, GUCInt(t, db, "max_prepared_transactions"), int64(s.prepared))
	if smokeFlag(t, "REQUIRE_2PC") && s.prepared == 0 {
		t.Fatal("2PC smoke configuration requires max_prepared_transactions greater than zero")
	}
	if smokeFlag(t, "REQUIRE_SMALL_CACHE") && s.cacheEntries > 128 {
		t.Fatalf("small-cache smoke configuration requires at most 128 entries, got %d", s.cacheEntries)
	}
}

func (s dockerSmoke) monitoring(t *testing.T) {
	db := ConnectPG(t, s.Config)
	ExecMultiSQL(t, db, `
		CREATE ROLE local_cache_monitor_test NOLOGIN NOSUPERUSER NOCREATEDB NOCREATEROLE NOINHERIT NOREPLICATION NOBYPASSRLS;
		GRANT USAGE ON SCHEMA local_cache TO local_cache_monitor_test;
		GRANT EXECUTE ON FUNCTION local_cache.stats(), local_cache.metrics(), local_cache.health() TO local_cache_monitor_test;`)
	s.waitMappingHealth(t, db, "ready")
	ExecSQL(t, db, "SET ROLE local_cache_monitor_test")
	smokeSQLWant(t, db, "true|t|t|f", `
		SELECT concat_ws('|', local_cache.health()->>'ready',
			(SELECT count(*) FROM local_cache.metrics()) = 1,
			jsonb_typeof(local_cache.stats()) = 'object',
			has_table_privilege(current_user, 'local_cache.mapping', 'SELECT'))`)
	ExecMultiSQL(t, db, "RESET ROLE; DROP OWNED BY local_cache_monitor_test; DROP ROLE local_cache_monitor_test")
	s.waitMappingHealth(t, db, "ready")
	smokeSQLWant(t, db, "f|f|f|f", `
		SELECT concat_ws('|', has_schema_privilege($1, 'local_cache', 'USAGE'),
			has_function_privilege($1, 'local_cache.stats()', 'EXECUTE'),
			has_function_privilege($1, 'local_cache.metrics()', 'EXECUTE'),
			has_function_privilege($1, 'local_cache.health()', 'EXECUTE'))`, s.TestAppRole)

	checkMetrics := func() {
		t.Helper()
		metrics := decodeCounters(t, QueryString(t, db, `SELECT row_to_json(m)::text FROM local_cache.metrics() AS m`))
		for _, key := range strings.Fields(`up cache_capacity entries active_clients peak_active_clients max_clients client_slots
			workers_configured workers_running shared_memory_bytes worker_memory_bytes estimated_memory_bytes memory_budget_bytes
			client_limit_rejections_total worker_starts_total dirty_key_limit_fallbacks_total mapping_reload_failures_total
			workers_with_incomplete_mappings mapping_reload_incomplete_retries_total`) {
			if _, present := metrics[key]; !present {
				t.Errorf("metrics() omitted %s", key)
			}
		}
		if metrics["up"] != 1 || metrics["entries"] > metrics["cache_capacity"] ||
			metrics["active_clients"] > metrics["max_clients"] || metrics["max_clients"] > metrics["client_slots"] ||
			metrics["workers_running"] != metrics["workers_configured"] || metrics["estimated_memory_bytes"] > metrics["memory_budget_bytes"] {
			t.Errorf("metrics() violated configured capacity or readiness: %v", metrics)
		}
	}
	checkMetrics()
	if t.Run("client limit and restart recovery", func(t *testing.T) { runGlobalClientLimitTests(t, s.Config) }) {
		checkMetrics()
	}
}

func (s dockerSmoke) binaryIdentity(t *testing.T) {
	s.composeOK(t, "", "exec", "-T", "postgres", "/usr/local/bin/pg_local_cache_healthcheck")
	control, err := os.ReadFile(filepath.Join(s.root, "pg_local_cache.control"))
	if err != nil {
		t.Fatal(err)
	}
	match := regexp.MustCompile(`(?m)^default_version\s*=\s*'([^']+)'`).FindSubmatch(control)
	if match == nil {
		t.Fatal("pg_local_cache.control has no default_version")
	}
	db := ConnectPG(t, s.Config)
	version := string(match[1])
	smokeSQLWant(t, db, version, "SELECT extversion FROM pg_catalog.pg_extension WHERE extname = 'pg_local_cache'")
	smokeEqual(t, GUCStr(t, db, "pg_local_cache.binary_version"), version)
	smokeEqual(t, GUCStr(t, db, "pg_local_cache.binary_build_id"), s.buildID)
	smokeExecError(t, db, "SET pg_local_cache.binary_version = 'spoof'", "cannot be changed")
	smokeExecError(t, db, "ALTER SYSTEM SET pg_local_cache.binary_build_id = 'spoof'", "pg_local_cache.binary_build_id")
	output, err := s.compose("", "exec", "-T", "--env", "PGOPTIONS=-c pg_local_cache.binary_version=spoof", "postgres",
		"psql", "--username", "postgres", "--dbname", s.PGDatabase, "--no-psqlrc", "--command", "SELECT 1")
	var status *exec.ExitError
	if !errors.As(err, &status) || !strings.Contains(output, "pg_local_cache.binary_version") {
		t.Fatalf("PGOPTIONS returned %v, expected rejection of the identity override\n%s", err, output)
	}
	const restore = `cp /tmp/postgresql.auto.conf.smoke "$PGDATA/postgresql.auto.conf"
rm /tmp/postgresql.auto.conf.smoke`
	s.composeOK(t, `cp "$PGDATA/postgresql.auto.conf" /tmp/postgresql.auto.conf.smoke
printf "pg_local_cache.binary_version = 'spoof'\n" >> "$PGDATA/postgresql.auto.conf"`,
		"exec", "-T", "--user", "postgres", "postgres", "sh", "-eu")
	defer func() {
		s.composeOK(t, restore, "exec", "-T", "--user", "postgres", "postgres", "sh", "-eu")
		smokeSQLWant(t, db, "true", `SELECT pg_reload_conf()::text`)
	}()
	smokeSQLWant(t, db, "true", `SELECT pg_reload_conf()::text`)
	smokeEqual(t, QueryInt64(t, db, `SELECT count(*) FROM pg_catalog.pg_file_settings
		WHERE name = 'pg_local_cache.binary_version' AND error IS NOT NULL`), int64(1))
	s.checkAuthFraming(t)
}

func (s dockerSmoke) entrypointPermissions(t *testing.T) {
	// Stub the upstream entrypoint so the real wrapper can prepare secrets without launching PostgreSQL.
	s.composeOK(t, `
printf '#!/bin/sh\nexit 0\n' > /usr/local/bin/docker-entrypoint.sh
chmod +x /usr/local/bin/docker-entrypoint.sh

token='smoke_entrypoint_token_abcdefghijklmnopqrstuvwxyz012345'
printf '%s\n' "$token" > /tmp/root_440.tok
chown root:root /tmp/root_440.tok
chmod 0440 /tmp/root_440.tok
ln -sf /tmp/root_440.tok /tmp/root_440.link

check_entrypoint() {
    env -u PGPASSWORD -u PGHOST -u PGPORT -u PGDATABASE \
        PG_LOCAL_CACHE_AUTH_TOKEN_FILE="$1" \
        PG_LOCAL_CACHE_ALLOW_PLAINTEXT_NETWORK=on \
        /usr/local/bin/pg_local_cache_entrypoint postgres
}
check_runtime_token() {
    [ ! -L /run/pg_local_cache/auth_token ]
    [ "$(stat -c '%a:%U' /run/pg_local_cache/auth_token)" = '600:postgres' ]
    [ "$(cat /run/pg_local_cache/auth_token)" = "$token" ]
}

check_entrypoint /tmp/root_440.link
check_runtime_token

cp /tmp/root_440.tok /tmp/host_600.tok
chown 1001:1001 /tmp/host_600.tok
chmod 0600 /tmp/host_600.tok
check_entrypoint /tmp/host_600.tok
check_runtime_token

cp /tmp/root_440.tok /tmp/pg_440.tok
chown postgres:postgres /tmp/pg_440.tok
chmod 0440 /tmp/pg_440.tok
ln -sf /tmp/pg_440.tok /tmp/pg_440.link
if check_entrypoint /tmp/pg_440.link; then
    echo 'entrypoint accepted a non-root 0440 token symlink' >&2
    exit 1
fi
`, "run", "--rm", "-T", "--no-deps", "--entrypoint", "bash", "postgres", "-eu")
}

func (s dockerSmoke) dropExtension(t *testing.T) {
	db := ConnectPG(t, s.Config)
	mismatch := s.Config
	mismatch.PGDatabase = s.mismatchDB
	unrelated := ConnectPG(t, mismatch)
	const table = "public.pglc_drop_ext_smoke"
	const drop = "DROP EXTENSION pg_local_cache"
	ExecMultiSQL(t, db, `CREATE TABLE public.pglc_drop_ext_smoke (id bigint PRIMARY KEY, value text NOT NULL);
		INSERT INTO public.pglc_drop_ext_smoke VALUES (1, 'before-drop');
		GRANT SELECT ON public.pglc_drop_ext_smoke TO `+QuoteIdent(s.TestRole)+`;
		SELECT local_cache.attach_table('public.pglc_drop_ext_smoke'::regclass, false, 'drop-ext-smoke');`)
	client := OpenRESP(t, s.Config)
	key := CrudKey(s.PGDatabase+"."+table, 1)
	want := RowBytes(1, "before-drop")
	waitRow := func() {
		t.Helper()
		if got := WaitForMapping(t, client, key); !bytes.Equal(got, want) {
			t.Fatalf("mapped row = %s, want %s", got, want)
		}
	}
	checkRow := func() {
		t.Helper()
		reply, err := client.Get(key)
		if err != nil {
			t.Fatal(err)
		}
		if got := RequireBulk(t, reply); !bytes.Equal(got, want) {
			t.Fatalf("GET = %s, want %s", got, want)
		}
	}
	const states = "SELECT relation_states FROM local_cache.metrics()"
	const hits = "SELECT cache_hits_total FROM local_cache.metrics()"
	waitRow()
	checkRow()
	before := QueryInt64(t, db, hits)
	ExecMultiSQL(t, unrelated, "CREATE SCHEMA IF NOT EXISTS local_cache; DROP SCHEMA local_cache CASCADE")
	checkRow()
	if after := QueryInt64(t, db, hits); after <= before {
		t.Fatalf("unrelated database schema drop prevented a cache hit (%d → %d)", before, after)
	}

	ExecMultiSQL(t, db, "BEGIN; "+drop+"; ROLLBACK")
	checkRow()
	ExecMultiSQL(t, db, "BEGIN; SAVEPOINT sp_drop; "+drop+"; ROLLBACK TO SAVEPOINT sp_drop; COMMIT")
	if n := QueryInt64(t, db, states); n < 1 {
		t.Fatal("rolling back DROP EXTENSION discarded the active relation state")
	}
	checkRow()

	ExecSQL(t, db, drop)
	for _, command := range []string{"GET", "MGET"} {
		waitUntil(t, command+" to reject dropped mapping", 5*time.Second, func() bool {
			_, err := client.Do(command, key)
			return smokeUnknownMapping(err)
		})
	}

	for cycle := range 4 {
		role := QuoteIdent(s.TestRole)
		ExecMultiSQL(t, db, "CREATE EXTENSION pg_local_cache; GRANT USAGE ON SCHEMA local_cache TO "+role+
			"; GRANT SELECT ON local_cache.mapping TO "+role)
		if n := QueryInt64(t, db, states); n != 0 {
			t.Fatalf("cycle %d started with %d leaked relation states", cycle, n)
		}
		if cycle == 3 {
			ExecSQL(t, db, drop)
			break
		}
		ExecSQL(t, db, "SELECT local_cache.attach_table($1::regclass, false, $2)", table, fmt.Sprintf("drop-ext-cycle-%d", cycle))
		waitRow()
		if n := QueryInt64(t, db, states); n < 1 {
			t.Fatalf("cycle %d did not allocate a relation state", cycle)
		}
		ExecSQL(t, db, drop)
	}
}

func (s dockerSmoke) nativeAttach(t *testing.T) {
	db := ConnectPG(t, s.Config)
	const protected = `SELECT concat_ws('|',
		(SELECT count(*) FROM local_cache.mapping),
		has_table_privilege($1, 'local_cache.mapping', 'SELECT'), has_table_privilege($1, 'local_cache.mapping', 'INSERT'),
		has_table_privilege($1, 'local_cache.mapping', 'UPDATE'), has_table_privilege($1, 'local_cache.mapping', 'DELETE'),
		count(*) FILTER (WHERE tgname IN ` + smokeTriggerNames + `), string_agg(oid::text || ':' || tgname, ',' ORDER BY oid))
		FROM pg_catalog.pg_trigger WHERE tgrelid = 'local_cache.mapping'::regclass`
	before := QueryString(t, db, protected, s.TestRole)
	if !strings.HasPrefix(before, "0|t|f|f|f|0|") || !strings.Contains(before, ":pg_local_cache_mapping_reload") {
		t.Fatalf("extension mapping table privileges or triggers = %s", before)
	}
	smokeExecError(t, db, `SELECT local_cache.attach_table('local_cache.mapping'::regclass, true, 'forbidden-system-whole')`,
		"cannot attach extension or system table")
	smokeSQLWant(t, db, before, protected, s.TestRole)

	admin := QuoteIdent(s.adminRole)
	ExecMultiSQL(t, db, `CREATE ROLE `+admin+` NOLOGIN NOSUPERUSER NOCREATEDB NOCREATEROLE NOINHERIT NOREPLICATION NOBYPASSRLS;
		GRANT USAGE ON SCHEMA local_cache TO `+admin+`;
		GRANT EXECUTE ON FUNCTION local_cache.attach_table(regclass, boolean, text) TO `+admin+`;
		CREATE TABLE public.pglc_native_smoke (id bigint PRIMARY KEY);
		CREATE TABLE public.pglc_native_bare_smoke (id bigint PRIMARY KEY);
		CREATE TABLE public.pglc_native_no_pk_smoke (id bigint);
		CREATE TABLE public.pglc_native_rls_smoke (id bigint PRIMARY KEY);
		ALTER TABLE public.pglc_native_rls_smoke ENABLE ROW LEVEL SECURITY;`)
	defer ExecMultiSQL(t, db, "RESET ROLE; DROP OWNED BY "+admin+"; DROP ROLE "+admin)
	ExecSQL(t, db, "SET ROLE "+admin)
	ExecSQL(t, db, `SELECT local_cache.attach_table('public.pglc_native_smoke'::regclass)`)
	smokeExecError(t, db, `SELECT local_cache.attach_table('public.pglc_native_no_pk_smoke'::regclass)`, "has no primary key")
	smokeExecError(t, db, `SELECT local_cache.attach_table('public.pglc_native_rls_smoke'::regclass)`, "row-level security is not supported")
	ExecSQL(t, db, "RESET ROLE")
	smokeSQLWant(t, db, "{id}|f|3|t", `SELECT concat_ws('|', m.key_columns::text, m.writable,
		(SELECT count(*) FROM pg_catalog.pg_trigger AS t WHERE t.tgrelid = m.relation AND t.tgname IN `+smokeTriggerNames+` AND t.tgenabled = 'A'),
		has_table_privilege($1, m.relation, 'SELECT')) FROM local_cache.mapping AS m WHERE namespace = 'public.pglc_native_smoke'`, s.TestRole)
	smokeSQLWant(t, db, "0|f|f", `SELECT concat_ws('|',
		(SELECT count(*) FROM local_cache.mapping WHERE relation IN ('public.pglc_native_no_pk_smoke'::regclass, 'public.pglc_native_rls_smoke'::regclass)),
		has_table_privilege($1, 'public.pglc_native_no_pk_smoke', 'SELECT'), has_table_privilege($1, 'public.pglc_native_rls_smoke', 'SELECT'))`, s.TestRole)
	smokeExecError(t, db, `SELECT local_cache.attach_table('public.pglc_native_bare_smoke'::regclass, false, 'CRUD')`, "invalid pg_local_cache namespace")
	smokeSQLWant(t, db, "0|0|f", `SELECT concat_ws('|',
		(SELECT count(*) FROM local_cache.mapping WHERE relation = 'public.pglc_native_bare_smoke'::regclass),
		(SELECT count(*) FROM pg_catalog.pg_trigger WHERE tgrelid = 'public.pglc_native_bare_smoke'::regclass AND tgname IN `+smokeTriggerNames+`),
		has_table_privilege($1, 'public.pglc_native_bare_smoke', 'SELECT'))`, s.TestRole)

	const detach = `SELECT local_cache.detach_table('public.pglc_native_bare_smoke'::regclass)::text`
	smokeSQLWant(t, db, "true|false", `SELECT concat_ws('|', m->>'whole_row', m->>'writable')
		FROM local_cache.attach_table('public.pglc_native_bare_smoke'::regclass, false) AS m`)
	smokeSQLWant(t, db, "true", detach)
	smokeSQLWant(t, db, "true|whole-three|true", `SELECT concat_ws('|', m->>'whole_row', m->>'namespace', m->>'writable')
		FROM local_cache.attach_table('public.pglc_native_bare_smoke'::regclass, p_writable => true, p_namespace => 'whole-three') AS m`)
	smokeSQLWant(t, db, "true", detach)
	smokeSQLWant(t, db, "false", detach)
	ExecMultiSQL(t, db, `DROP TABLE public.pglc_native_smoke, public.pglc_native_bare_smoke,
		public.pglc_native_no_pk_smoke, public.pglc_native_rls_smoke`)
}

func (s dockerSmoke) triggerOwnership(t *testing.T) {
	db := ConnectPG(t, s.Config)
	const managed = "public.pglc_managed_trigger_smoke"
	const foreign = "public.pglc_trigger_conflict_smoke"
	const triggerOIDs = `SELECT string_agg(oid::text, ',' ORDER BY tgname) FROM pg_catalog.pg_trigger
		WHERE tgrelid = $1::regclass AND tgname IN ` + smokeTriggerNames
	const dependencyJoin = ` JOIN pg_catalog.pg_depend AS d ON d.classid = 'pg_catalog.pg_trigger'::regclass
		AND d.objid = t.oid AND d.objsubid = 0 AND d.refclassid = 'pg_catalog.pg_extension'::regclass
		AND d.refobjsubid = 0 AND d.deptype = 'x'
		JOIN pg_catalog.pg_extension AS e ON e.oid = d.refobjid AND e.extname = 'pg_local_cache' `
	const dependencyCount = `SELECT count(*) FROM pg_catalog.pg_trigger AS t` + dependencyJoin + `WHERE t.tgrelid = $1::regclass`
	const attach = `SELECT local_cache.attach_table($1::regclass, false, $2)`
	const detach = `SELECT local_cache.detach_table($1::regclass)::text`
	const repair = `SELECT local_cache.reconcile_table($1::regclass)->>'namespace'`
	const triggerOID = `SELECT oid::bigint FROM pg_catalog.pg_trigger WHERE tgrelid = $1::regclass AND tgname = $2`
	const guard = "pg_local_cache_statement_guard"
	ExecMultiSQL(t, db, `CREATE TABLE public.pglc_managed_trigger_smoke (id bigint PRIMARY KEY);
		CREATE TABLE public.pglc_trigger_conflict_smoke (id bigint PRIMARY KEY);
		CREATE FUNCTION public.pglc_foreign_reserved_trigger() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN RETURN NULL; END $$;
		CREATE TRIGGER pg_local_cache_statement_guard BEFORE INSERT OR UPDATE OR DELETE OR TRUNCATE
			ON public.pglc_trigger_conflict_smoke FOR EACH STATEMENT EXECUTE FUNCTION public.pglc_foreign_reserved_trigger();`)
	ExecSQL(t, db, attach, managed, "managed-trigger-smoke")
	before := QueryString(t, db, triggerOIDs, managed)
	ExecSQL(t, db, attach, managed, "managed-trigger-smoke")
	smokeSQLWant(t, db, before, triggerOIDs, managed)
	smokeEqual(t, QueryInt64(t, db, dependencyCount, managed), int64(3))

	foreignOID := QueryInt64(t, db, triggerOID, foreign, guard)
	smokeExecError(t, db, `SELECT local_cache.attach_table('public.pglc_trigger_conflict_smoke'::regclass, false, 'trigger-conflict-smoke')`,
		"reserved pg_local_cache trigger name")
	smokeSQLWant(t, db, "0|t|t|f", `SELECT concat_ws('|',
		(SELECT count(*) FROM local_cache.mapping WHERE relation = t.tgrelid), t.oid = $1::oid,
		t.tgfoid = 'public.pglc_foreign_reserved_trigger()'::regprocedure, has_table_privilege($2, t.tgrelid, 'SELECT'))
		FROM pg_catalog.pg_trigger AS t WHERE tgrelid = $3::regclass AND tgname = $4`, foreignOID, s.TestRole, foreign, guard)
	smokeEqual(t, QueryInt64(t, db, dependencyCount, foreign), int64(0))

	ExecMultiSQL(t, db, `DROP TRIGGER pg_local_cache_statement_guard ON public.pglc_trigger_conflict_smoke;
		SELECT local_cache.attach_table('public.pglc_trigger_conflict_smoke'::regclass, false, 'trigger-conflict-smoke');
		DROP TRIGGER pg_local_cache_statement_guard ON public.pglc_trigger_conflict_smoke;
		CREATE TRIGGER pg_local_cache_statement_guard BEFORE INSERT OR UPDATE OR DELETE OR TRUNCATE
			ON public.pglc_trigger_conflict_smoke FOR EACH STATEMENT EXECUTE FUNCTION local_cache._statement_guard();`)
	unmarked := QueryInt64(t, db, triggerOID, foreign, guard)
	smokeExecError(t, db, `SELECT local_cache.reconcile_table('public.pglc_trigger_conflict_smoke'::regclass)`, "reserved pg_local_cache trigger name")
	smokeSQLWant(t, db, "1|t|t", `SELECT concat_ws('|', (SELECT count(*) FROM local_cache.mapping WHERE relation = t.tgrelid),
			t.oid = $1::oid, t.tgfoid = 'local_cache._statement_guard()'::regprocedure)
		FROM pg_catalog.pg_trigger AS t WHERE tgrelid = $2::regclass AND tgname = $3`, unmarked, foreign, guard)
	smokeEqual(t, QueryInt64(t, db, dependencyCount, foreign), int64(2))
	smokeSQLWant(t, db, "true", detach, foreign)
	smokeSQLWant(t, db, "0|1|f", `SELECT concat_ws('|', (SELECT count(*) FROM local_cache.mapping WHERE relation = $1::regclass),
		(SELECT count(*) FROM pg_catalog.pg_trigger WHERE tgrelid = $1::regclass AND tgname IN `+smokeTriggerNames+`),
		has_table_privilege($2, $1::regclass, 'SELECT'))`, foreign, s.TestRole)
	smokeEqual(t, QueryInt64(t, db, triggerOID, foreign, guard), unmarked)

	ExecMultiSQL(t, db, "DROP TRIGGER pg_local_cache_row_invalidate ON "+managed+"; REVOKE ALL ON "+managed+" FROM "+QuoteIdent(s.TestRole))
	smokeSQLWant(t, db, "2|f", `SELECT concat_ws('|', count(*), has_table_privilege($1, $2::regclass, 'SELECT'))
		FROM pg_catalog.pg_trigger WHERE tgrelid = $2::regclass AND tgname IN `+smokeTriggerNames, s.TestRole, managed)
	smokeSQLWant(t, db, "managed-trigger-smoke", repair, managed)
	smokeSQLWant(t, db, "3|t", `SELECT concat_ws('|', count(*), has_table_privilege($1, $2::regclass, 'SELECT'))
		FROM pg_catalog.pg_trigger WHERE tgrelid = $2::regclass AND tgname IN `+smokeTriggerNames, s.TestRole, managed)
	smokeEqual(t, QueryInt64(t, db, dependencyCount, managed), int64(3))
	before = QueryString(t, db, triggerOIDs, managed)
	for range 2 {
		smokeSQLWant(t, db, "1|1", `SELECT concat_ws('|', local_cache.reconcile_all(), (SELECT count(*) FROM local_cache.mapping))`)
	}
	smokeSQLWant(t, db, before, triggerOIDs, managed)

	const rowTrigger = "pg_local_cache_row_invalidate"
	rowOID := QueryInt64(t, db, triggerOID, managed, rowTrigger)
	ExecSQL(t, db, "ALTER TRIGGER "+rowTrigger+" ON "+managed+" RENAME TO pglc_renamed_owned_row_invalidate")
	smokeSQLWant(t, db, "managed-trigger-smoke", repair, managed)
	smokeSQLWant(t, db, "3|3|0|t|1", `SELECT concat_ws('|', count(*), count(*) FILTER (WHERE t.tgname IN `+smokeTriggerNames+`),
		(SELECT count(*) FROM pg_catalog.pg_trigger WHERE tgrelid = $1::regclass AND tgname = 'pglc_renamed_owned_row_invalidate'),
		bool_and(t.tgenabled = 'A'), count(*) FILTER (WHERE t.tgname = $2 AND t.tgtype = 29
			AND t.tgfoid = 'local_cache._row_invalidate()'::regprocedure AND t.oid <> $3::oid))
		FROM pg_catalog.pg_trigger AS t`+dependencyJoin+`WHERE t.tgrelid = $1::regclass`, managed, rowTrigger, rowOID)
	ExecSQL(t, db, "ALTER TRIGGER pg_local_cache_truncate_invalidate ON "+managed+" RENAME TO pglc_renamed_owned_truncate_invalidate")
	smokeSQLWant(t, db, "true", detach, managed)
	smokeSQLWant(t, db, "0|0|f", `SELECT concat_ws('|', (SELECT count(*) FROM local_cache.mapping WHERE relation = $1::regclass),
		(SELECT count(*) FROM pg_catalog.pg_trigger WHERE tgrelid = $1::regclass),
		has_table_privilege($2, $1::regclass, 'SELECT'))`, managed, s.TestRole)
	smokeEqual(t, QueryInt64(t, db, dependencyCount, managed), int64(0))
	ExecSQL(t, db, attach, managed, "drop-reuse-smoke")
	ExecMultiSQL(t, db, "BEGIN; DROP TABLE "+managed+"; ROLLBACK")
	smokeSQLWant(t, db, "1|3", `SELECT concat_ws('|',
		(SELECT count(*) FROM local_cache.mapping WHERE relation = $1::regclass AND namespace = 'drop-reuse-smoke'),
		(SELECT count(*) FROM pg_catalog.pg_trigger WHERE tgrelid = $1::regclass AND tgname IN `+smokeTriggerNames+`))`, managed)
	ExecSQL(t, db, "DROP TABLE "+managed)
	smokeEqual(t, QueryInt64(t, db, "SELECT count(*) FROM local_cache.mapping WHERE namespace = 'drop-reuse-smoke'"), int64(0))
	ExecSQL(t, db, "CREATE TABLE "+managed+" (id bigint PRIMARY KEY)")
	smokeSQLWant(t, db, "drop-reuse-smoke", attach+`->>'namespace'`, managed, "drop-reuse-smoke")
	ExecMultiSQL(t, db, "DROP TABLE "+managed+", "+foreign+"; DROP FUNCTION public.pglc_foreign_reserved_trigger()")
}
