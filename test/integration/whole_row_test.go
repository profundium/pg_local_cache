package integration

import (
	"bytes"
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"reflect"
	"strings"
	"testing"
	"time"

	"github.com/jackc/pgx/v5"
)

func TestWholeRow(t *testing.T) {
	runWholeRowTests(t, ConfigFromEnv())
}

func runWholeRowTests(t *testing.T, cfg Config) {
	if cfg.TestAppRole == "" || cfg.TestAppPassword == "" || cfg.AuthToken == "" {
		t.Fatal("PG_LOCAL_CACHE_TEST_APP_ROLE, PG_LOCAL_CACHE_TEST_APP_PASSWORD, and PG_LOCAL_CACHE_AUTH_TOKEN are required")
	}
	db := ConnectPG(t, cfg)
	ExecSQL(t, db, "CREATE EXTENSION IF NOT EXISTS pg_local_cache")
	suffix := fmt.Sprint(time.Now().UnixNano())
	table := "pglc_whole_row_" + suffix
	relation := "public." + table
	namespace := "whole" + suffix
	mapping := cfg.PGDatabase + "." + relation
	key := func(tenant, id int64) string {
		return CrudKey(mapping, map[string]any{"id": id, "tenant_id": tenant})
	}
	keyOne := key(7, 1)
	missingID := 9_000_000_000 + int64(os.Getpid())
	missingKey := key(7, missingID)
	movedKey := key(8, 11)
	identityTable := "public.pglc_identity_row_" + suffix
	enumType := "public.pglc_row_state_" + suffix
	enumTable := "public.pglc_enum_row_" + suffix

	t.Cleanup(func() {
		ExecMultiSQL(t, db, fmt.Sprintf("DROP TABLE IF EXISTS %s, %s, %s; DROP TYPE IF EXISTS %s",
			relation, identityTable, enumTable, enumType))
	})

	ExecMultiSQL(t, db, fmt.Sprintf(`
		CREATE TABLE %s (
			tenant_id bigint NOT NULL, id bigint NOT NULL,
			payload text NOT NULL, amount numeric(18,2),
			enabled boolean NOT NULL, metadata jsonb NOT NULL, note text,
			PRIMARY KEY (tenant_id, id)
		);
		INSERT INTO %s VALUES (7, 1, 'row-one', 12.50, true, '{"kind":"alpha","nested":{"ok":true}}', NULL);
		GRANT SELECT, INSERT, UPDATE, DELETE ON %s TO %s`,
		relation, relation, relation, QuoteIdent(cfg.TestAppRole)))
	attached := attachWholeRow(t, db, relation, namespace, true)
	if !attached.WholeRow || !attached.Writable || !reflect.DeepEqual(attached.PrimaryKeyColumns, []string{"tenant_id", "id"}) ||
		!strings.HasPrefix(attached.Templates.Key, "CRUD:"+mapping+":") {
		t.Fatalf("unexpected composite mapping metadata: %+v", attached)
	}

	// Installing the C hook is DDL, so do it before warming the cache.
	if HasTestHooks(t, db) {
		ExecSQL(t, db, `CREATE FUNCTION public.pglc_test_corrupt_value_len(regclass, text, text)
			RETURNS boolean AS '$libdir/pg_local_cache', 'pg_local_cache_test_corrupt_value_len' LANGUAGE C STRICT`)
		t.Cleanup(func() {
			ExecSQL(t, db, "DROP FUNCTION public.pglc_test_corrupt_value_len(regclass, text, text)")
		})
	}

	appCfg := cfg
	appCfg.PGUser = cfg.TestAppRole
	appCfg.PGPassword = cfg.TestAppPassword
	appCfg.PGHost = cfg.TestAppHost
	app := ConnectPG(t, appCfg)
	client := OpenRESP(t, cfg)
	check := wholeRowCheck{t: t, client: client}

	rowOne := map[string]any{
		"tenant_id": float64(7), "id": float64(1), "payload": "row-one",
		"amount": 12.50, "enabled": true, "note": nil,
		"metadata": map[string]any{"kind": "alpha", "nested": map[string]any{"ok": true}},
	}
	assertWholeRow(t, WaitForMapping(t, client, keyOne), rowOne)

	// A second wire member order must resolve to the same cached composite key.
	beforeCanonical := readRESPStats(t, client)
	canonicalOrder := "CRUD:" + mapping + `:{"tenant_id":7,"id":1}`
	assertWholeRow(t, check.mgetRow(canonicalOrder), rowOne)
	check.statDelta(beforeCanonical, "database_reads", 0)

	t.Run("corrupt_value_len_refills_from_postgresql", func(t *testing.T) {
		RequireTestHooks(t, db, cfg)
		check := wholeRowCheck{t: t, client: client}

		if QueryInt64(t, db, `SELECT public.pglc_test_corrupt_value_len($1::text::regclass, $2, '1:7;1:1;')::int`,
			relation, namespace) != 1 {
			t.Fatal("could not corrupt the cached composite row length")
		}
		beforeCorruption := readRESPStats(t, client)
		assertWholeRow(t, check.mgetRow(keyOne), rowOne)
		check.statDelta(beforeCorruption, "database_reads", 1)
		check.statDelta(beforeCorruption, "invalidations", 1)
		assertWholeRow(t, check.mgetRow(keyOne), rowOne)
	})

	beforeMissing := readRESPStats(t, client)
	check.assertAbsent(check.mget(missingKey))
	check.assertAbsent(check.mget(missingKey))
	check.statDelta(beforeMissing, "database_reads", 1)
	check.statIncreased(beforeMissing, "negative_hits")
	ExecSQL(t, app, "INSERT INTO "+relation+` VALUES (7, $1, 'after-negative', 1.00, true, '{"kind":"negative-refresh"}', NULL)`, missingID)
	check.assertPayload(missingKey, "after-negative")
	ExecSQL(t, app, "DELETE FROM "+relation+" WHERE tenant_id = 7 AND id = $1", missingID)

	keyTwo := key(7, 2)
	check.set(keyTwo, `{"payload":"created-with-wire-pk","amount":3.25,"enabled":false,"metadata":{"kind":"created"},"note":null}`)
	assertWholeRow(t, check.mgetRow(keyTwo), map[string]any{
		"tenant_id": float64(7), "id": float64(2), "payload": "created-with-wire-pk",
		"amount": 3.25, "enabled": false, "metadata": map[string]any{"kind": "created"}, "note": nil,
	})
	check.set(keyTwo, `{"tenant_id":7,"id":2,"payload":"matching-pk","amount":3.25,"enabled":false,"metadata":{"kind":"created"},"note":null}`)
	check.assertPayload(keyTwo, "matching-pk")
	check.assertError("does not match the wire key", "SET", keyTwo, `{"tenant_id":7,"id":999,"payload":"matching-pk","enabled":false,"metadata":{}}`)
	check.assertError("unknown column", "SET", keyTwo, `{"tenant_id":7,"id":2,"payload":"matching-pk","enabled":false,"metadata":{},"nonexistent":"x"}`)
	check.assertError("invalid input syntax", "SET", keyTwo, "{")
	check.assertPayload(keyTwo, "matching-pk")
	check.assertInteger(1, "DEL", keyTwo)
	check.assertInteger(0, "DEL", keyTwo)
	check.assertAbsent(check.mget(keyTwo))

	ExecSQL(t, db, "CREATE TABLE "+identityTable+` (
		id bigint GENERATED ALWAYS AS IDENTITY PRIMARY KEY,
		base integer NOT NULL,
		doubled integer GENERATED ALWAYS AS (base * 2) STORED
	)`)
	attachWholeRow(t, db, identityTable, "identity"+suffix, true)
	identityMapping := cfg.PGDatabase + "." + identityTable
	identityKey := CrudKey(identityMapping, int64(42))
	check.waitForAbsentMapping(identityKey)
	check.set(identityKey, `{"base":7}`)
	assertWholeRow(t, check.mgetRow(identityKey), map[string]any{"id": float64(42), "base": float64(7), "doubled": float64(14)})
	check.set(identityKey, `{"id":42,"base":9,"doubled":-1}`)
	identityRow := map[string]any{"id": float64(42), "base": float64(9), "doubled": float64(18)}
	assertWholeRow(t, check.mgetRow(identityKey), identityRow)

	check.invalidate(identityKey)
	coldGet := RequireBulk(t, check.command("GET", identityKey))
	assertWholeRow(t, coldGet, identityRow)
	beforeFastGet := readRESPStats(t, client)
	warmGet := RequireBulk(t, check.command("GET", identityKey))
	if !bytes.Equal(warmGet, coldGet) {
		t.Fatalf("warm GET returned %q, want %q", warmGet, coldGet)
	}
	check.statIncreased(beforeFastGet, "fast_path_hits")
	missingIdentityKey := CrudKey(identityMapping, int64(9_000_000_001))
	check.assertAbsent(check.command("GET", missingIdentityKey))
	beforeNegGet := readRESPStats(t, client)
	check.assertAbsent(check.command("GET", missingIdentityKey))
	check.statIncreased(beforeNegGet, "negative_hits")
	ExecSQL(t, db, "UPDATE "+identityTable+" SET base = 11 WHERE id = 42")
	assertWholeRow(t, RequireBulk(t, check.command("GET", identityKey)),
		map[string]any{"id": float64(42), "base": float64(11), "doubled": float64(22)})
	check.assertInteger(1, "DEL", identityKey)
	check.assertAbsent(check.command("GET", identityKey))
	check.assertError("wrong number of arguments", "GET")
	check.assertError("wrong number of arguments", "GET", identityKey, keyOne)
	check.assertError("unknown table mapping", "GET", CrudKey(cfg.PGDatabase+".public.missing_"+suffix, int64(1)))

	ExecMultiSQL(t, db, fmt.Sprintf(`
		CREATE TYPE %s AS ENUM ('old_label');
		CREATE TABLE %s (id bigint PRIMARY KEY, state %s NOT NULL);
		INSERT INTO %s VALUES (1, 'old_label')`, enumType, enumTable, enumType, enumTable))
	attachWholeRow(t, db, enumTable, "rowenum"+suffix, false)
	enumKey := CrudKey(cfg.PGDatabase+"."+enumTable, int64(1))
	assertWholeRow(t, WaitForMapping(t, client, enumKey), map[string]any{"id": float64(1), "state": "old_label"})
	ExecSQL(t, db, "ALTER TYPE "+enumType+" RENAME VALUE 'old_label' TO 'new_label'")
	assertWholeRow(t, check.mgetRow(enumKey), map[string]any{"id": float64(1), "state": "new_label"})

	for _, scope := range []string{keyOne, "CRUD:" + mapping, "CRUD:" + cfg.PGDatabase, "CRUD"} {
		before := readRESPStats(t, client)
		check.invalidate(scope)
		check.assertPayload(keyOne, "row-one")
		check.statDelta(before, "database_reads", 1)
	}

	ExecMultiSQL(t, app, "BEGIN; UPDATE "+relation+" SET payload = 'committed' WHERE tenant_id = 7 AND id = 1; COMMIT")
	check.assertPayload(keyOne, "committed")
	movePK := "BEGIN; UPDATE " + relation + " SET tenant_id = 8, id = 11 WHERE tenant_id = 7 AND id = 1; "
	ExecMultiSQL(t, app, movePK+"ROLLBACK")
	check.assertPayload(keyOne, "committed")
	check.assertAbsent(check.mget(movedKey))
	ExecMultiSQL(t, app, movePK+"COMMIT")
	check.assertAbsent(check.mget(keyOne))
	rowOne["tenant_id"] = float64(8)
	rowOne["id"] = float64(11)
	rowOne["payload"] = "committed"
	assertWholeRow(t, check.mgetRow(movedKey), rowOne)

	const maxResponseBytes = 65_536 + 1_024
	ExecSQL(t, db, "INSERT INTO "+relation+` VALUES
		(99, 99, repeat('z', 12000), 99.99, false, '{"wide":true}', NULL),
		(98, 98, repeat(chr(92), 4000), 98.00, false, '{"escaped":true}', NULL),
		(100, 100, repeat('q', $1), 100.00, false, '{"too_wide":true}', NULL)`, maxResponseBytes)
	wideKey := key(99, 99)
	beforeWide := readRESPStats(t, client)
	check.assertPayload(wideKey, strings.Repeat("z", 12000))
	check.assertPayload(wideKey, strings.Repeat("z", 12000))
	check.statDelta(beforeWide, "database_reads", 2)

	beforeEscaped := readRESPStats(t, client)
	check.assertPayload(key(98, 98), strings.Repeat("\\", 4000))
	check.statDelta(beforeEscaped, "cache_hits", 0)
	check.statDelta(beforeEscaped, "cache_misses", 1)
	check.statDelta(beforeEscaped, "database_reads", 1)

	check.assertError("row JSON exceeds the RESP limit", "MGET", key(100, 100))
	if reply := check.command("PING"); reply.Kind != '+' || reply.Str != "PONG" {
		t.Fatalf("PING after oversized row: expected PONG, got %+v", reply)
	}

	respStats := RequireBulk(t, check.command("STAT"))
	sqlStats := QueryString(t, db, "SELECT local_cache.stats()::text")
	if bytes.Contains(respStats, []byte(cfg.AuthToken)) || strings.Contains(sqlStats, cfg.AuthToken) {
		t.Fatal("cache statistics exposed the RESP authentication token")
	}
}

type wholeRowMapping struct {
	WholeRow          bool     `json:"whole_row"`
	PrimaryKeyColumns []string `json:"primary_key_columns"`
	Writable          bool     `json:"writable"`
	Templates         struct {
		Key string `json:"key"`
	} `json:"templates"`
}

func attachWholeRow(t *testing.T, db *pgx.Conn, relation, namespace string, writable bool) wholeRowMapping {
	t.Helper()
	data := QueryString(t, db, "SELECT local_cache.attach_table($1::text::regclass, $2, $3)::text",
		relation, writable, namespace)
	var mapping wholeRowMapping
	if err := json.Unmarshal([]byte(data), &mapping); err != nil {
		t.Fatalf("decode mapping for %s: %v", relation, err)
	}
	if !mapping.WholeRow {
		t.Fatalf("expected a whole-row mapping for %s, got %s", relation, data)
	}
	return mapping
}

func assertWholeRow(t *testing.T, data []byte, want map[string]any) {
	t.Helper()
	var got map[string]any
	if err := json.Unmarshal(data, &got); err != nil {
		t.Fatalf("decode row JSON: %v", err)
	}
	if !reflect.DeepEqual(got, want) {
		t.Fatalf("row = %s, want %+v", data, want)
	}
}

type wholeRowCheck struct {
	t      *testing.T
	client *RespConn
}

func (c wholeRowCheck) command(args ...string) RespValue {
	c.t.Helper()
	value, err := c.client.Do(args...)
	if err != nil {
		c.t.Fatalf("%s: %v", args[0], err)
	}
	return value
}

func (c wholeRowCheck) mget(key string) RespValue {
	c.t.Helper()
	value := c.command("MGET", key)
	if value.Kind != '*' || len(value.Array) != 1 {
		c.t.Fatalf("MGET %q: expected array with one element, got %+v", key, value)
	}
	return value.Array[0]
}

func (c wholeRowCheck) mgetRow(key string) []byte {
	c.t.Helper()
	return RequireBulk(c.t, c.mget(key))
}

func (c wholeRowCheck) waitForAbsentMapping(key string) {
	c.t.Helper()
	deadline := time.Now().Add(10 * time.Second)
	for {
		value, err := c.client.MGet(key)
		if err == nil {
			if value.Kind != '*' || len(value.Array) != 1 {
				c.t.Fatalf("MGET %q: expected array with one element, got %+v", key, value)
			}
			c.assertAbsent(value.Array[0])
			return
		}
		var replyError *RespError
		if !errors.As(err, &replyError) || !strings.Contains(replyError.Msg, "unknown table mapping") || time.Now().After(deadline) {
			c.t.Fatalf("MGET %q: %v", key, err)
		}
		time.Sleep(20 * time.Millisecond)
	}
}

func (c wholeRowCheck) assertPayload(key, want string) {
	c.t.Helper()
	var row struct {
		Payload string `json:"payload"`
	}
	if err := json.Unmarshal(c.mgetRow(key), &row); err != nil {
		c.t.Fatalf("decode payload for %q: %v", key, err)
	}
	if row.Payload != want {
		c.t.Fatalf("payload for %q has length %d and differs from the expected payload of length %d", key, len(row.Payload), len(want))
	}
}

func (c wholeRowCheck) assertAbsent(value RespValue) {
	c.t.Helper()
	if value.Kind != '$' || !value.IsNull {
		c.t.Fatalf("expected a null bulk string, got %+v", value)
	}
}

func (c wholeRowCheck) set(key, row string) {
	c.t.Helper()
	if value := c.command("SET", key, row); value.Kind != '+' || value.Str != "OK" {
		c.t.Fatalf("SET %q: expected OK, got %+v", key, value)
	}
}

func (c wholeRowCheck) assertError(want string, args ...string) {
	c.t.Helper()
	_, err := c.client.Do(args...)
	var replyError *RespError
	if !errors.As(err, &replyError) || !strings.Contains(strings.ToLower(replyError.Msg), strings.ToLower(want)) {
		c.t.Fatalf("%s: expected RESP error containing %q, got %v", args[0], want, err)
	}
}

func (c wholeRowCheck) assertInteger(want int64, args ...string) {
	c.t.Helper()
	if value := c.command(args...); value.Kind != ':' || value.Int != want {
		c.t.Fatalf("%s: expected integer %d, got %+v", args[0], want, value)
	}
}

func (c wholeRowCheck) invalidate(scope string) {
	c.t.Helper()
	if value := c.command("INVALIDATE", scope); value.Kind != ':' || value.Int < 0 {
		c.t.Fatalf("INVALIDATE %q: expected nonnegative integer, got %+v", scope, value)
	}
}

func (c wholeRowCheck) statDelta(before map[string]int64, name string, want int64) {
	c.t.Helper()
	after := readRESPStats(c.t, c.client)
	start, presentBefore := before[name]
	end, presentAfter := after[name]
	if !presentBefore || !presentAfter || end-start != want {
		c.t.Fatalf("STAT %s: before %d, after %d, want delta %d", name, start, end, want)
	}
}

func (c wholeRowCheck) statIncreased(before map[string]int64, name string) {
	c.t.Helper()
	if after := readRESPStats(c.t, c.client); after[name] <= before[name] {
		c.t.Fatalf("STAT %s: before %d, after %d, want an increase", name, before[name], after[name])
	}
}
