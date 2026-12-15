package integration

import (
	"bytes"
	"fmt"
	"os"
	"strings"
	"testing"
	"time"

	"github.com/jackc/pgx/v5"
)

func TestCapacity(t *testing.T) {
	const (
		rows          = 200_000
		faultRows     = 257
		warmRows      = 1_024
		stormRows     = 2_048
		pressureRows  = 70_000
		entryStart    = rows + 1
		markerStart   = entryStart + faultRows
		stormStart    = markerStart + faultRows
		pressureStart = stormStart + stormRows
	)
	cfg := ConfigFromEnv()
	db := ConnectPG(t, cfg)
	ExecSQL(t, db, "CREATE EXTENSION IF NOT EXISTS pg_local_cache")
	if entries := GUCInt(t, db, "pg_local_cache.cache_entries"); entries < rows {
		t.Fatalf("capacity test requires %d cache entries, got %d", rows, entries)
	}
	budget := GUCInt(t, db, "pg_local_cache.memory_budget_mb")
	if budget > 512 {
		t.Fatalf("expected memory budget <= 512 MiB, got %d MiB", budget)
	}
	defaults := QueryInt64(t, db, `SELECT count(*) FROM pg_catalog.pg_settings
 WHERE name IN ('pg_local_cache.cache_entries', 'pg_local_cache.dirty_marker_entries',
 'pg_local_cache.dirty_marker_memory_mb', 'pg_local_cache.lock_partitions',
 'pg_local_cache.memory_budget_mb') AND source = 'default'`)
	if defaults == 5 && ReadCacheStats(t, db)["cache_memory_capacity_bytes"] < budget*(1<<20)/2 {
		t.Fatal("default value arena uses less than half the memory budget")
	}
	table := createKVTable(t, db, cfg, "capacity")
	value := strings.Repeat("v", 120)
	insertKVRange(t, db, table, 1, rows, value)
	attachKVTable(t, db, table)
	mapping := cfg.PGDatabase + "." + table
	client := OpenRESP(t, cfg)
	if got := WaitForMapping(t, client, CrudKey(mapping, 1)); !bytes.Equal(got, RowBytes(1, value)) {
		t.Fatalf("initial capacity row = %s", got)
	}
	readCapacityRows(t, client, mapping, 1, rows, value)
	assertCapacityHits(t, db, client, mapping, rows, value)
	if stats := ReadCacheStats(t, db); stats["entries"] < rows {
		t.Fatalf("cache did not retain %d entries: %v", rows, stats)
	}

	t.Run("occupied entry free head", func(t *testing.T) {
		RequireTestHooks(t, db, cfg)
		insertKVRange(t, db, table, entryStart, faultRows, value)
		enableCapacityFault(t, db, "pg_local_cache.test_occupied_entry_free_head")
		before := ReadCacheStats(t, db)["cache_admission_rejections"]
		readCapacityRows(t, client, mapping, entryStart, faultRows, value)
		if after := ReadCacheStats(t, db)["cache_admission_rejections"]; after <= before {
			t.Fatalf("entry free-head injection did not reject admission: %d → %d", before, after)
		}
	})
	t.Run("occupied marker free head", func(t *testing.T) {
		RequireTestHooks(t, db, cfg)
		stats := ReadCacheStats(t, db)
		if stats["dirty_marker_capacity"] < 2*stats["lock_partitions"] {
			t.Fatalf("marker fault injection requires two slots per partition: %v", stats)
		}
		enableCapacityFault(t, db, "pg_local_cache.test_occupied_marker_free_head")
		before := ReadCacheStats(t, db)["dirty_marker_fallbacks_total"]
		insertKVRange(t, db, table, markerStart, faultRows, value)
		if after := ReadCacheStats(t, db)["dirty_marker_fallbacks_total"]; after <= before {
			t.Fatalf("marker free-head injection did not trigger a fallback: %d → %d", before, after)
		}
		readCapacityRows(t, client, mapping, markerStart, 2, value)
	})
	t.Run("insert storm preserves warm rows", func(t *testing.T) {
		readCapacityRows(t, client, mapping, 1, warmRows, value)
		assertCapacityHits(t, db, client, mapping, warmRows, value)
		before := ReadCacheStats(t, db)["entries"]
		insertKVRange(t, db, table, stormStart, stormRows, strings.Repeat("w", 120))
		assertCapacityHits(t, db, client, mapping, warmRows, value)
		if after := ReadCacheStats(t, db)["entries"]; after != before {
			t.Fatalf("marker-only inserts changed cache occupancy: %d → %d", before, after)
		}
	})
	t.Run("admission pressure preserves source reads", func(t *testing.T) {
		pressureValue := strings.Repeat("p", 120)
		insertKVRange(t, db, table, pressureStart, pressureRows, pressureValue)
		before := ReadCacheStats(t, db)["database_reads"]
		readCapacityRows(t, client, mapping, pressureStart, pressureRows, pressureValue)
		after := ReadCacheStats(t, db)
		if after["database_reads"] <= before || after["entries"] > after["cache_capacity"] {
			t.Fatalf("expected source reads under bounded capacity, database reads before=%d, stats=%v", before, after)
		}
	})
}

func createKVTable(t testing.TB, db *pgx.Conn, cfg Config, prefix string) string {
	t.Helper()
	table := fmt.Sprintf("public.%s_%d", prefix, os.Getpid())
	ExecSQL(t, db, "CREATE TABLE "+table+" (id bigint PRIMARY KEY, value text NOT NULL)")
	t.Cleanup(func() { ExecSQL(t, db, "DROP TABLE "+table) })
	if cfg.TestRole != "" {
		role := QuoteIdent(cfg.TestRole)
		ExecMultiSQL(t, db, "GRANT USAGE ON SCHEMA public TO "+role+"; GRANT SELECT, INSERT ON "+table+" TO "+role)
	}
	return table
}

func attachKVTable(t testing.TB, db *pgx.Conn, table string) {
	t.Helper()
	ExecSQL(t, db, "SELECT local_cache.attach_table($1::regclass)", table)
	t.Cleanup(func() { ExecSQL(t, db, "SELECT local_cache.detach_table($1::regclass)", table) })
}

func insertKVRange(t testing.TB, db *pgx.Conn, table string, first, count int64, value string) {
	t.Helper()
	ExecSQL(t, db, "INSERT INTO "+table+" SELECT id, $3 FROM generate_series($1::bigint, $2::bigint) AS rows(id)",
		first, first+count-1, value)
}

func readCapacityRows(t testing.TB, client *RespConn, mapping string, first, count int64, value string) {
	t.Helper()
	const batchSize = 256
	for start := first; start < first+count; start += batchSize {
		keys := make([]string, min(batchSize, first+count-start))
		for i := range keys {
			keys[i] = CrudKey(mapping, start+int64(i))
		}
		reply, err := client.MGet(keys...)
		if err != nil {
			t.Fatalf("MGET at row %d: %v", start, err)
		}
		if reply.Kind != '*' || len(reply.Array) != len(keys) {
			t.Fatalf("expected %d rows starting at %d, got %d (kind %q)", len(keys), start, len(reply.Array), reply.Kind)
		}
		for i, row := range reply.Array {
			id := start + int64(i)
			if got, want := RequireBulk(t, row), RowBytes(id, value); !bytes.Equal(got, want) {
				t.Fatalf("row %d: got %s, want %s", id, got, want)
			}
		}
	}
}

func assertCapacityHits(t testing.TB, db *pgx.Conn, client *RespConn, mapping string, count int64, value string) {
	t.Helper()
	before := ReadCacheStats(t, db)
	readCapacityRows(t, client, mapping, 1, count, value)
	after := ReadCacheStats(t, db)
	if hits, reads := after["cache_hits"]-before["cache_hits"], after["database_reads"]-before["database_reads"]; hits != count || reads != 0 {
		t.Fatalf("warm pass got %d hits and %d database reads, want %d hits and zero reads", hits, reads, count)
	}
}

func enableCapacityFault(t testing.TB, db *pgx.Conn, name string) {
	t.Helper()
	ExecSQL(t, db, "ALTER SYSTEM SET "+name+" = 1")
	t.Cleanup(func() {
		ExecSQL(t, db, "ALTER SYSTEM RESET "+name)
		reloadCapacityFault(t, db, name, 0)
	})
	reloadCapacityFault(t, db, name, 1)
}

func reloadCapacityFault(t testing.TB, db *pgx.Conn, name string, value int64) {
	t.Helper()
	ExecSQL(t, db, "SELECT pg_reload_conf()")
	waitUntil(t, name+" reloaded", 5*time.Second, func() bool { return GUCInt(t, db, name) == value })
	// RESP workers receive SIGHUP independently of this SQL connection.
	time.Sleep(100 * time.Millisecond)
}
