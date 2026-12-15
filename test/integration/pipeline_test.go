package integration

import (
	"bytes"
	"context"
	"errors"
	"fmt"
	"io"
	"net"
	"os"
	"sort"
	"strings"
	"sync/atomic"
	"syscall"
	"testing"
	"time"

	"github.com/jackc/pgx/v5"
)

const (
	pipelineValueBytes    = 3900
	pipelineInputLimit    = 65536
	pipelineResponseLimit = 65536 + 1024
)

type pipelineCase struct {
	t                               *testing.T
	cfg                             Config
	db                              *pgx.Conn
	table, mapping, namespace       string
	scopedMapping, compositeMapping string
}

func TestPipeline(t *testing.T) {
	runPipelineTests(t, ConfigFromEnv())
}

func runPipelineTests(t *testing.T, cfg Config) {
	db := ConnectPG(t, cfg)
	ExecSQL(t, db, "CREATE EXTENSION IF NOT EXISTS pg_local_cache")
	suffix := fmt.Sprint(os.Getpid())
	main := "p" + suffix
	scoped := "s" + suffix
	composite := "c" + suffix
	roles := []string{cfg.TestRole, cfg.TestWriterRole}
	for _, spec := range []struct{ table, schema, rows string }{
		{main, "(id bigint PRIMARY KEY, value text NOT NULL)", fmt.Sprintf("(1,'initial'), (2,repeat('x',%d)), (3,'delete-once'), (4,'malformed-tail'), (5,'auth-tail')", pipelineValueBytes)},
		{scoped, "(id bigint PRIMARY KEY, value text NOT NULL)", "(1,'scope-only')"},
		{composite, "(tenant text, id bigint, value text NOT NULL, PRIMARY KEY (tenant,id))", "('tenant-a',1,'composite')"},
	} {
		table := "public." + spec.table
		namespace := "pipeline_" + spec.table
		ExecSQL(t, db, "CREATE TABLE "+table+" "+spec.schema)
		t.Cleanup(func() {
			ExecSQL(t, db, "SELECT local_cache.detach_table($1::regclass)", table)
			ExecSQL(t, db, "DROP TABLE IF EXISTS "+table)
		})
		ExecSQL(t, db, "INSERT INTO "+table+" VALUES "+spec.rows)
		for _, role := range roles {
			if role != "" {
				quoted := QuoteIdent(role)
				ExecSQL(t, db, "GRANT USAGE ON SCHEMA public TO "+quoted)
				ExecSQL(t, db, "GRANT SELECT, INSERT, UPDATE, DELETE ON "+table+" TO "+quoted)
			}
		}
		ExecSQL(t, db, "SELECT local_cache.attach_table($1::regclass, true, $2)", table, namespace)
	}

	p := pipelineCase{t: t, cfg: cfg, db: db, table: "public." + main,
		mapping: cfg.PGDatabase + ".public." + main, namespace: "pipeline_" + main,
		scopedMapping: cfg.PGDatabase + ".public." + scoped, compositeMapping: cfg.PGDatabase + ".public." + composite}
	bootstrap := p.client(10 * time.Second)
	for id, expected := range map[int64][]byte{1: RowBytes(1, "initial"), 2: RowBytes(2, strings.Repeat("x", pipelineValueBytes))} {
		if got := WaitForMapping(t, bootstrap, p.key(id)); !bytes.Equal(got, expected) {
			t.Fatalf("mapping bootstrap row %d = %q, want %q", id, got, expected)
		}
	}
	bootstrap.Close()

	for _, tc := range []struct {
		name string
		run  func(pipelineCase)
	}{
		{"fragmented_suffix_and_order", pipelineCase.fragmented},
		{"command_error_does_not_poison_batch", pipelineCase.commandError},
		{"warm_pipeline_has_no_sql_reads", pipelineCase.warm},
		{"fast_mget_hit_has_no_worker_palloc", pipelineCase.fastMGet},
		{"mget", pipelineCase.mget},
		{"relation_locked_mget_defers", pipelineCase.defers},
		{"deferred_queue_full_returns_busy", pipelineCase.queueFull},
		{"mget_statement_timeout_cleanup", pipelineCase.mgetDeadline},
		{"get_pipeline_and_deadline", pipelineCase.getDeadline},
		{"mget_mapping_reload_cleanup", pipelineCase.reload},
		{"ddl_lock_does_not_stall_other_relations", pipelineCase.ddl},
		{"pipeline_budget_is_a_fairness_yield", pipelineCase.fairness},
		{"interleaved_client_pipelines_preserve_order", pipelineCase.interleaved},
		{"deferred_pipeline_backpressure_and_half_close", pipelineCase.deferredHalfClose},
		{"half_close_drains_final_pipeline", pipelineCase.halfClose},
		{"backpressure_preserves_every_response", pipelineCase.backpressure},
		{"close_after_flush", pipelineCase.closeAfterFlush},
		{"transactional_commit_and_rollback", pipelineCase.transaction},
		{"uncommitted_write_is_not_served_before_commit", pipelineCase.uncommitted},
		{"enabled_kill_switch", pipelineCase.killSwitch},
		{"key_fill_hit_ratio_under_update_load", pipelineCase.updateLoad},
		{"preprepare_still_rejected", pipelineCase.preprepare},
		{"key_scanner_differential", pipelineCase.keyScanner},
		{"partial_reservation_abort_releases_identity", pipelineCase.partialAbort},
	} {
		t.Run(tc.name, func(t *testing.T) {
			current := p
			current.t = t
			tc.run(current)
		})
	}
}

func (p pipelineCase) checked(err error) {
	p.t.Helper()
	if err != nil {
		p.t.Fatal(err)
	}
}

func (p pipelineCase) value(v RespValue, err error) RespValue {
	p.t.Helper()
	p.checked(err)
	return v
}

func (p pipelineCase) client(timeout time.Duration) *RespConn {
	p.t.Helper()
	c := OpenRESP(p.t, p.cfg)
	p.checked(c.SetDeadline(timeout))
	return c
}

func (p pipelineCase) unauthenticated() *RespConn {
	p.t.Helper()
	c, err := dialRESPConfig(p.cfg)
	p.checked(err)
	p.t.Cleanup(func() { c.Close() })
	p.checked(c.SetDeadline(10 * time.Second))
	return c
}

func (p pipelineCase) peer(reference *RespConn) *RespConn {
	p.t.Helper()
	worker := p.value(reference.Do("CLIENT", "ID")).Int
	for range 256 {
		c := p.client(15 * time.Second)
		if p.value(c.Do("CLIENT", "ID")).Int == worker {
			return c
		}
		c.Close()
	}
	p.t.Fatalf("could not connect twice to RESP worker %d", worker)
	return nil
}

func (p pipelineCase) key(id any) string { return CrudKey(p.mapping, id) }

func (p pipelineCase) equal(actual, expected any) {
	p.t.Helper()
	if actual != expected {
		p.t.Fatalf("got %v, want %v", actual, expected)
	}
}

func (p pipelineCase) bulk(v RespValue, want []byte) {
	p.t.Helper()
	if want == nil {
		p.equal(v.Kind, byte('$'))
		p.equal(v.IsNull, true)
		return
	}
	if got := RequireBulk(p.t, v); !bytes.Equal(got, want) {
		p.t.Fatalf("bulk value %q, want %q", got, want)
	}
}

func (p pipelineCase) rows(v RespValue, want ...[]byte) {
	p.t.Helper()
	p.equal(v.Kind, byte('*'))
	p.equal(len(v.Array), len(want))
	for i := range want {
		p.bulk(v.Array[i], want[i])
	}
}

func (p pipelineCase) status(v RespValue, want string) {
	p.t.Helper()
	p.equal(v.Kind, byte('+'))
	p.equal(v.Str, want)
}

func (p pipelineCase) integer(v RespValue, want int64) {
	p.t.Helper()
	p.equal(v.Kind, byte(':'))
	p.equal(v.Int, want)
}

func (p pipelineCase) responseError(v RespValue, err error, want string) {
	p.t.Helper()
	var got string
	if err != nil {
		got = err.Error()
	} else if v.Kind == '-' {
		got = v.Str
	}
	if !strings.Contains(got, want) {
		p.t.Fatalf("RESP error %q, want %q", got, want)
	}
}

func (p pipelineCase) commandErrorContains(c *RespConn, want string, args ...string) {
	p.t.Helper()
	v, err := c.Do(args...)
	p.responseError(v, err, want)
}

func (p pipelineCase) readError(c *RespConn, want string) {
	p.t.Helper()
	v, err := c.ReadValue()
	p.responseError(v, err, want)
}

func (p pipelineCase) expectClosed(c *RespConn) {
	p.t.Helper()
	v, err := c.ReadValue()
	if !errors.Is(err, io.EOF) && !errors.Is(err, syscall.ECONNRESET) {
		p.t.Fatalf("expected connection to close after final reply, got %+v and %v", v, err)
	}
}

func (p pipelineCase) delta(before, after map[string]int64, expected map[string]int64) {
	p.t.Helper()
	for counter, want := range expected {
		old, oldOK := before[counter]
		current, currentOK := after[counter]
		if !oldOK || !currentOK || current-old != want {
			p.t.Errorf("STAT %s delta = %d (%d → %d), want %d", counter, current-old, old, current, want)
		}
	}
}

func (p pipelineCase) waitStat(c *RespConn, counter string, target int64, timeout time.Duration) {
	p.t.Helper()
	deadline := time.Now().Add(timeout)
	for {
		stats := readRESPStats(p.t, c)
		if stats[counter] >= target {
			return
		}
		if time.Now().After(deadline) {
			p.t.Fatalf("STAT %s did not reach %d: %v", counter, target, stats)
		}
		time.Sleep(10 * time.Millisecond)
	}
}

func pipelineFrames(commands ...[]string) []byte {
	var batch []byte
	for _, args := range commands {
		batch = append(batch, encodeCommand(args...)...)
	}
	return batch
}

func pipelineRepeat[T any](value T, count int) []T {
	values := make([]T, count)
	for i := range values {
		values[i] = value
	}
	return values
}

func (p pipelineCase) fragmented() {
	c := p.client(10 * time.Second)
	mget := encodeCommand("MGET", p.key(1))
	cut := len(mget) - 3
	p.checked(c.SendRaw(append(encodeCommand("PING"), mget[:cut]...)))
	p.status(p.value(c.ReadValue()), "PONG")
	for _, b := range append(mget[cut:], encodeCommand("ECHO", "after-fragment")...) {
		p.checked(c.SendRaw([]byte{b}))
	}
	p.rows(p.value(c.ReadValue()), RowBytes(1, "initial"))
	p.bulk(p.value(c.ReadValue()), []byte("after-fragment"))
	p.status(p.value(c.Ping()), "PONG")
}

func (p pipelineCase) commandError() {
	c := p.client(10 * time.Second)
	replies, err := c.Pipeline([]string{"PING"}, []string{"MGET", p.key("not-a-bigint")}, []string{"MGET", p.key(1)}, []string{"ECHO", "after-error"})
	p.checked(err)
	p.equal(len(replies), 4)
	p.status(replies[0], "PONG")
	p.responseError(replies[1], nil, "PostgreSQL")
	p.rows(replies[2], RowBytes(1, "initial"))
	p.bulk(replies[3], []byte("after-error"))
	p.status(p.value(c.Ping()), "PONG")
}

func (p pipelineCase) warm() {
	c := p.client(10 * time.Second)
	key, expected := p.key(1), RowBytes(1, "initial")
	p.rows(p.value(c.MGet(key)), expected)
	before := readRESPStats(p.t, c)
	const count = 128
	replies, err := c.Pipeline(pipelineRepeat([]string{"MGET", key}, count)...)
	p.checked(err)
	p.equal(len(replies), count)
	for _, reply := range replies {
		p.rows(reply, expected)
	}
	p.delta(before, readRESPStats(p.t, c), map[string]int64{"cache_hits": count, "cache_misses": 0, "database_reads": 0})
}

func (p pipelineCase) fastMGet() {
	RequireTestHooks(p.t, p.db, p.cfg)
	c := p.client(15 * time.Second)
	for _, key := range []string{p.key(1), CrudKey(p.mapping, map[string]any{"id": 1})} {
		for range 8 {
			p.rows(p.value(c.MGet(key)), RowBytes(1, "initial"))
		}
		measure := func(count int) int64 {
			before := readRESPStats(p.t, c)
			var allocations int64
			for range count {
				p.rows(p.value(c.MGet(key)), RowBytes(1, "initial"))
				v := p.value(c.Do("PGLC_TEST_LAST_REQUEST_PALLOC_COUNT"))
				p.equal(v.Kind, byte(':'))
				allocations += v.Int
			}
			after := readRESPStats(p.t, c)
			var reasons int64
			for _, name := range []string{"key_form", "mapping_shape", "multi_key", "cache_state"} {
				counter := "fast_path_fallback_" + name
				reasons += after[counter] - before[counter]
			}
			p.delta(before, after, map[string]int64{"fast_path_hits": int64(count), "fast_path_fallbacks": reasons})
			return allocations
		}
		short, long := measure(64), measure(256)
		if long > short || max(short, long) > 4 {
			p.t.Fatalf("warm MGET allocation totals for %s: %d in 64 requests, %d in 256", key, short, long)
		}
	}
}

func (p pipelineCase) mget() {
	if p.cfg.AuthToken != "" {
		c := p.unauthenticated()
		p.commandErrorContains(c, "NOAUTH", "MGET", p.key(1))
		c.Close()
	}
	c := p.client(15 * time.Second)
	p.commandErrorContains(c, "wrong number of arguments", "MGET")
	keyOne, keyTwo := p.key(1), p.key(2)
	missing, coldMissing := p.key(10001), p.key(10002)
	composite := CrudKey(p.compositeMapping, map[string]any{"tenant": "tenant-a", "id": "1"})
	scoped := CrudKey(p.scopedMapping, 1)
	large := RowBytes(2, strings.Repeat("x", pipelineValueBytes))
	initial := RowBytes(1, "initial")
	p.rows(p.value(c.MGet(keyOne)), initial)
	p.rows(p.value(c.MGet(scoped)), RowBytes(1, "scope-only"))
	p.commandErrorContains(c, "targets a different database", "MGET", CrudKey(p.cfg.PGDatabase+"_other."+p.table, 1))
	before := readRESPStats(p.t, c)
	p.commandErrorContains(c, "unknown table mapping", "MGET", keyOne, CrudKey(p.cfg.PGDatabase+".public.unknown", 1))
	p.delta(before, readRESPStats(p.t, c), map[string]int64{"client_mget_keys": 0, "cache_hits": 0, "cache_misses": 0, "database_reads": 0})

	before = readRESPStats(p.t, c)
	p.rows(p.value(c.MGet(coldMissing, coldMissing)), nil, nil)
	after := readRESPStats(p.t, c)
	p.delta(before, after, map[string]int64{"cache_misses": 1, "database_reads": 1})
	p.equal(after["loading_entries"], int64(0))
	p.rows(p.value(c.MGet(coldMissing, coldMissing)), nil, nil)
	p.delta(after, readRESPStats(p.t, c), map[string]int64{"negative_hits": 1, "database_reads": 0})

	keys := []string{keyOne, missing, keyOne, composite, keyTwo}
	want := [][]byte{initial, nil, initial, []byte(`{"tenant":"tenant-a","id":1,"value":"composite"}`), large}
	before = readRESPStats(p.t, c)
	p.rows(p.value(c.MGet(keys...)), want...)
	after = readRESPStats(p.t, c)
	p.delta(before, after, map[string]int64{"client_mget_keys": 5, "cache_hits": 2, "cache_misses": 2, "database_reads": 2})
	p.rows(p.value(c.MGet(keys...)), want...)
	p.delta(after, readRESPStats(p.t, c), map[string]int64{"client_mget_keys": 5, "cache_hits": 4, "negative_hits": 1, "database_reads": 0})

	maxKeys := pipelineRepeat(keyOne, 1025)
	p.rows(p.value(c.MGet(maxKeys[:1024]...)), pipelineRepeat(initial, 1024)...)
	p.commandErrorContains(c, "at most 1024 keys", append([]string{"MGET"}, maxKeys...)...)
	p.status(p.value(c.Ping()), "PONG")

	elementSize := len(fmt.Sprintf("$%d\r\n", len(large))) + len(large) + 2
	count := 1
	for len(fmt.Sprintf("*%d\r\n", count+1))+(count+1)*elementSize <= pipelineResponseLimit {
		count++
	}
	oversized := append([]string{"MGET"}, pipelineRepeat(keyTwo, count+1)...)
	p.rows(p.value(c.MGet(oversized[1:count+1]...)), pipelineRepeat(large, count)...)
	p.commandErrorContains(c, "response exceeds limit", oversized...)
	p.status(p.value(c.Ping()), "PONG")

	// An oversized cold response must release its claim without caching the result.
	ExecSQL(p.t, p.db, "UPDATE "+p.table+" SET value = value WHERE id = 2")
	before = readRESPStats(p.t, c)
	p.commandErrorContains(c, "response exceeds limit", oversized...)
	after = readRESPStats(p.t, c)
	p.equal(after["loading_entries"], int64(0))
	p.delta(before, after, map[string]int64{"database_reads": 1, "singleflight_leaders": 1})
	p.rows(p.value(c.MGet(keyTwo)), large)
	refilled := readRESPStats(p.t, c)
	p.equal(refilled["loading_entries"], int64(0))
	p.delta(after, refilled, map[string]int64{"singleflight_leaders": 1})
}

func (p pipelineCase) writer() *pgx.Conn {
	p.t.Helper()
	cfg := p.cfg
	if cfg.TestWriterRole != "" {
		cfg.PGUser, cfg.PGPassword, cfg.PGHost = cfg.TestWriterRole, cfg.TestWriterPassword, cfg.TestWriterHost
	}
	c := NewConcurrentPGConn(p.t, cfg)
	if cfg.TestWriterRole == "" && cfg.TestRole != "" {
		ExecSQL(p.t, c, "SET ROLE "+QuoteIdent(cfg.TestRole))
	}
	return c
}

func (p pipelineCase) lock() *pgx.Conn {
	p.t.Helper()
	locker := p.writer()
	ExecSQL(p.t, locker, "BEGIN")
	ExecSQL(p.t, locker, "LOCK TABLE "+p.table+" IN ACCESS EXCLUSIVE MODE")
	return locker
}

func (p pipelineCase) latencyLimit() time.Duration {
	return min(120*time.Millisecond, time.Duration(GUCInt(p.t, p.db, "pg_local_cache.lock_timeout_ms"))*time.Millisecond/2)
}

func (p pipelineCase) defers() {
	c := p.client(15 * time.Second)
	peer := p.peer(c)
	key := p.key(10003)
	scoped := CrudKey(p.scopedMapping, 1)
	ExecSQL(p.t, p.db, "INSERT INTO "+p.table+" VALUES (10003,'deferred-result')")
	p.rows(p.value(peer.MGet(p.key(1))), RowBytes(1, "initial"))
	p.rows(p.value(peer.MGet(scoped)), RowBytes(1, "scope-only"))
	before := readRESPStats(p.t, peer)
	limit := p.latencyLimit()
	locker := p.lock()
	p.checked(c.SendRaw(pipelineFrames([]string{"ECHO", "before"}, []string{"MGET", key}, []string{"ECHO", "after"})))
	p.bulk(p.value(c.ReadValue()), []byte("before"))
	p.waitStat(peer, "deferred_misses_current", before["deferred_misses_current"]+1, 8*time.Second)
	for _, entry := range []struct {
		key      string
		expected []byte
	}{
		{p.key(1), RowBytes(1, "initial")}, {scoped, RowBytes(1, "scope-only")}, {CrudKey(p.scopedMapping, 10004), nil},
	} {
		start := time.Now()
		p.rows(p.value(peer.MGet(entry.key)), entry.expected)
		if elapsed := time.Since(start); elapsed >= limit {
			p.t.Fatalf("same-worker MGET took %s, limit %s", elapsed, limit)
		}
	}

	p.checked(c.SetDeadline(50 * time.Millisecond))
	v, err := c.ReadValue()
	var timeout net.Error
	if !errors.As(err, &timeout) || !timeout.Timeout() {
		p.t.Fatalf("response overtook locked MGET: %+v, %v", v, err)
	}
	p.checked(c.SetDeadline(15 * time.Second))
	ExecSQL(p.t, locker, "COMMIT")
	p.rows(p.value(c.ReadValue()), RowBytes(10003, "deferred-result"))
	p.bulk(p.value(c.ReadValue()), []byte("after"))
	after := readRESPStats(p.t, peer)
	p.delta(before, after, map[string]int64{"deferred_misses_current": 0})
	if after["deferred_misses_total"] <= before["deferred_misses_total"] {
		p.t.Fatal("no deferred miss recorded")
	}
}

func (p pipelineCase) queueFull() {
	clients := []*RespConn{p.client(15 * time.Second)}
	for range 7 {
		clients = append(clients, p.peer(clients[0]))
	}
	peer, overflow := p.peer(clients[0]), p.peer(clients[0])
	before := readRESPStats(p.t, peer)
	locker := p.lock()
	for i, c := range clients {
		p.checked(c.SendRaw(encodeCommand("MGET", p.key(10100+i))))
		p.waitStat(peer, "deferred_misses_current", before["deferred_misses_current"]+int64(i)+1, 8*time.Second)
	}
	for i := range 8 {
		tail := fmt.Sprintf("after-busy-%d", i)
		p.checked(overflow.SendRaw(pipelineFrames([]string{"MGET", p.key(10108 + i)}, []string{"ECHO", tail})))
		p.readError(overflow, "ERR busy: relation locked, retry")
		p.bulk(p.value(overflow.ReadValue()), []byte(tail))
	}
	p.delta(before, readRESPStats(p.t, peer), map[string]int64{"deferred_rejections_total": 8})
	ExecSQL(p.t, locker, "COMMIT")
	for _, c := range clients {
		p.rows(p.value(c.ReadValue()), nil)
	}
}

func (p pipelineCase) deadline(c *RespConn, key, command string) {
	p.t.Helper()
	peer := p.peer(c)
	before := readRESPStats(p.t, peer)
	locker := p.lock()
	p.checked(c.SendRaw(pipelineFrames([]string{"ECHO", "before-deadline"}, []string{command, key}, []string{"ECHO", "after-deadline"})))
	p.waitStat(peer, "deferred_misses_current", before["deferred_misses_current"]+1, 8*time.Second)
	p.bulk(p.value(c.ReadValue()), []byte("before-deadline"))
	p.readError(c, "ERR "+command+" deadline exceeded")
	p.bulk(p.value(c.ReadValue()), []byte("after-deadline"))
	after := readRESPStats(p.t, peer)
	p.delta(before, after, map[string]int64{"deferred_misses_current": 0, "deferred_timeouts_total": 1})
	p.equal(after["loading_entries"], int64(0))
	ExecSQL(p.t, locker, "COMMIT")
}

func (p pipelineCase) mgetDeadline() {
	c := p.client(15 * time.Second)
	key := p.key(10200)
	p.deadline(c, key, "MGET")
	p.rows(p.value(c.MGet(key)), nil)
}

func (p pipelineCase) getDeadline() {
	c := p.client(15 * time.Second)
	warm, locked, missing := p.key(10201), p.key(10202), p.key(10203)
	ExecSQL(p.t, p.db, "INSERT INTO "+p.table+" VALUES (10201,'get-warm')")
	expected := RowBytes(10201, "get-warm")
	p.bulk(p.value(c.Get(warm)), expected)
	replies, err := c.Pipeline([]string{"ECHO", "before-get"}, []string{"GET", warm}, []string{"MGET", warm}, []string{"GET", missing}, []string{"ECHO", "after-get"})
	p.checked(err)
	p.equal(len(replies), 5)
	p.bulk(replies[0], []byte("before-get"))
	p.bulk(replies[1], expected)
	p.rows(replies[2], expected)
	p.bulk(replies[3], nil)
	p.bulk(replies[4], []byte("after-get"))
	p.deadline(c, locked, "GET")
	p.bulk(p.value(c.Get(locked)), nil)
}

func (p pipelineCase) reload() {
	c := p.client(15 * time.Second)
	peer := p.peer(c)
	key := p.key(10204)
	locker := p.lock()
	before := readRESPStats(p.t, peer)
	p.checked(c.SendRaw(encodeCommand("MGET", key)))
	p.waitStat(peer, "deferred_misses_current", before["deferred_misses_current"]+1, 8*time.Second)
	ExecSQL(p.t, p.db, "SELECT local_cache._reload()")
	ExecSQL(p.t, locker, "COMMIT")
	p.rows(p.value(c.ReadValue()), nil)
	p.equal(readRESPStats(p.t, peer)["loading_entries"], int64(0))
	p.rows(p.value(c.MGet(key)), nil)
	p.equal(readRESPStats(p.t, peer)["loading_entries"], int64(0))
}

func (p pipelineCase) ddl() {
	c := p.client(15 * time.Second)
	peer := p.peer(c)
	warm := CrudKey(p.scopedMapping, 1)
	want := RowBytes(1, "scope-only")
	p.rows(p.value(c.MGet(warm)), want)
	p.rows(p.value(peer.MGet(warm)), want)
	limit := p.latencyLimit()
	locker := NewConcurrentPGConn(p.t, p.cfg)
	ExecSQL(p.t, locker, "BEGIN")
	ExecSQL(p.t, locker, "ALTER TABLE "+p.table+" ADD COLUMN pglc_stall integer")
	readers := []*RespConn{c, peer}
	samples := make([]time.Duration, 100)
	for i := range samples {
		start := time.Now()
		p.rows(p.value(readers[i%2].MGet(CrudKey(p.scopedMapping, 10300+i))), nil)
		samples[i] = time.Since(start)
	}
	sort.Slice(samples, func(i, j int) bool { return samples[i] < samples[j] })
	if samples[98] >= limit {
		p.t.Fatalf("unrelated MGET p99 %s, limit %s", samples[98], limit)
	}
	p.rows(p.value(c.MGet(warm)), want)
	ExecSQL(p.t, locker, "ROLLBACK")
}

func (p pipelineCase) fairness() {
	c := p.client(10 * time.Second)
	count := int(GUCInt(p.t, p.db, "pg_local_cache.max_pipeline_commands")) + 17
	var batch []byte
	for i := range count {
		batch = append(batch, encodeCommand("ECHO", fmt.Sprintf("fairness-%d", i))...)
	}
	// The command budget must resume already-buffered requests without a new read event.
	p.checked(c.SendRaw(batch))
	for i := range count {
		p.bulk(p.value(c.ReadValue()), []byte(fmt.Sprintf("fairness-%d", i)))
	}
	p.bulk(p.value(c.Echo("fairness-after")), []byte("fairness-after"))
}

func (p pipelineCase) interleaved() {
	clients := []*RespConn{p.client(15 * time.Second)}
	for range 7 {
		clients = append(clients, p.peer(clients[0]))
	}
	count := int(GUCInt(p.t, p.db, "pg_local_cache.max_pipeline_commands")) + 17
	for i, c := range clients {
		var batch []byte
		for j := range count {
			batch = append(batch, encodeCommand("ECHO", fmt.Sprintf("client-%d-%d", i, j))...)
		}
		p.checked(c.SendRaw(batch))
	}
	for j := range count {
		for i, c := range clients {
			p.bulk(p.value(c.ReadValue()), []byte(fmt.Sprintf("client-%d-%d", i, j)))
		}
	}
	for i, c := range clients {
		tail := fmt.Sprintf("after-%d", i)
		p.bulk(p.value(c.Echo(tail)), []byte(tail))
	}
}

func (p pipelineCase) halfClose() {
	if p.cfg.TLSCA != "" {
		p.t.Skip("TCP half-close requires plaintext")
	}
	c := p.client(10 * time.Second)
	p.checked(c.SendRaw(pipelineFrames([]string{"ECHO", "before-half-close"}, []string{"MGET", p.key(1)}, []string{"ECHO", "after-half-close"})))
	p.checked(c.CloseWrite())
	p.bulk(p.value(c.ReadValue()), []byte("before-half-close"))
	p.rows(p.value(c.ReadValue()), RowBytes(1, "initial"))
	p.bulk(p.value(c.ReadValue()), []byte("after-half-close"))
	p.expectClosed(c)
}

func (p pipelineCase) deferredHalfClose() {
	if p.cfg.TLSCA != "" {
		p.t.Skip("TCP half-close requires plaintext")
	}
	c := openRESPWithReadBuffer(p.t, p.cfg, 4096)
	p.checked(c.SetDeadline(30 * time.Second))
	peer := p.peer(c)
	key := p.key(10400)
	value := strings.Repeat("x", 2048)
	echo := encodeCommand("ECHO", value)
	count := max(2048, (pipelineInputLimit/len(echo)+1)*128)
	batch := append(encodeCommand("MGET", key), bytes.Repeat(echo, count)...)
	before := readRESPStats(p.t, peer)
	locker := p.lock()
	sent := make(chan error, 1)
	done := make(chan struct{})
	go func() {
		defer close(done)
		if err := c.SendRaw(batch); err != nil {
			sent <- err
			return
		}
		sent <- c.CloseWrite()
	}()
	defer func() { c.Close(); <-done }()
	p.waitStat(peer, "deferred_misses_current", before["deferred_misses_current"]+1, 8*time.Second)
	// Give the server time to fill its request buffer while the first command is deferred.
	time.Sleep(100 * time.Millisecond)
	ExecSQL(p.t, locker, "COMMIT")
	p.rows(p.value(c.ReadValue()), nil)
	expected := []byte(value)
	for range count {
		p.bulk(p.value(c.ReadValue()), expected)
	}
	p.checked(<-sent)
	p.expectClosed(c)
}

func (p pipelineCase) backpressure() {
	c := openRESPWithReadBuffer(p.t, p.cfg, 4096)
	p.checked(c.SetDeadline(25 * time.Second))
	keys := make([]string, 8)
	expected := make([][]byte, len(keys))
	value := strings.Repeat("x", 6000)
	for i := range keys {
		id := int64(10500 + i)
		ExecSQL(p.t, p.db, "INSERT INTO "+p.table+" VALUES ($1,$2)", id, value)
		keys[i] = p.key(id)
		expected[i] = RowBytes(id, value)
	}
	p.rows(p.value(c.MGet(keys...)), expected...)
	peer := p.peer(c)
	before := readRESPStats(p.t, peer)
	mget := encodeCommand(append([]string{"MGET"}, keys...)...)
	tail := pipelineFrames([]string{"DEL", p.key(3)}, []string{"MGET", p.key(3)})
	count := min(1024, (pipelineInputLimit-len(tail)-1)/len(mget))
	replySize := len(fmt.Sprintf("*%d\r\n", len(expected)))
	for _, row := range expected {
		replySize += len(row) + len(fmt.Sprint(len(row))) + 5
	}
	if count*replySize < 4*1024*1024 {
		p.t.Fatalf("batch output %d bytes is too small to exercise backpressure", count*replySize)
	}
	p.checked(c.SendRaw(append(bytes.Repeat(mget, count), tail...)))
	if p.cfg.TLSCA == "" {
		p.checked(c.CloseWrite())
	}
	p.waitStat(peer, "output_backpressure_events", before["output_backpressure_events"]+1, 5*time.Second)
	p.bulk(p.value(peer.Echo("same-worker-live")), []byte("same-worker-live"))
	for i := range count {
		reply, err := c.ReadValue()
		if err != nil {
			p.t.Fatalf("backpressured MGET reply %d of %d: %v", i+1, count, err)
		}
		p.rows(reply, expected...)
	}
	// A replay of DEL after backpressure would return zero instead of one.
	p.integer(p.value(c.ReadValue()), 1)
	p.rows(p.value(c.ReadValue()), nil)
	p.equal(QueryInt64(p.t, p.db, "SELECT count(*) FROM "+p.table+" WHERE id=3"), int64(0))
	p.delta(before, readRESPStats(p.t, peer), map[string]int64{"cache_hits": int64(count * len(keys)), "cache_misses": 1, "database_reads": 1, "database_writes": 1})
	if p.cfg.TLSCA == "" {
		p.expectClosed(c)
	} else {
		p.status(p.value(c.Ping()), "PONG")
	}
}

func (p pipelineCase) closeAfterFlush() {
	c := p.client(15 * time.Second)
	batch := append(encodeCommand("PING"), []byte("*x\r\n")...)
	p.checked(c.SendRaw(append(batch, encodeCommand("DEL", p.key(4))...)))
	p.status(p.value(c.ReadValue()), "PONG")
	p.readError(c, "invalid decimal length")
	p.expectClosed(c)
	p.equal(QueryInt64(p.t, p.db, "SELECT count(*) FROM "+p.table+" WHERE id=4"), int64(1))
	if p.cfg.AuthToken == "" {
		return
	}
	bad := p.unauthenticated()
	batch = bytes.Repeat(encodeCommand("AUTH", p.cfg.AuthToken+"-wrong"), 5)
	p.checked(bad.SendRaw(append(batch, pipelineFrames([]string{"AUTH", p.cfg.AuthToken}, []string{"DEL", p.key(5)})...)))
	for range 5 {
		p.readError(bad, "WRONGPASS")
	}
	p.expectClosed(bad)
	p.equal(QueryInt64(p.t, p.db, "SELECT count(*) FROM "+p.table+" WHERE id=5"), int64(1))
}

func (p pipelineCase) transaction() {
	c := p.client(15 * time.Second)
	const id = 10600
	key := p.key(id)
	ExecSQL(p.t, p.db, "INSERT INTO "+p.table+" VALUES (10600,'transactional-initial')")
	initial, committed := RowBytes(id, "transactional-initial"), RowBytes(id, "committed")
	p.rows(p.value(c.MGet(key)), initial)
	writer := p.writer()
	warm := map[string]int64{"cache_hits": 1, "cache_misses": 0, "database_reads": 0}
	before := readRESPStats(p.t, c)
	ExecSQL(p.t, writer, "BEGIN")
	ExecSQL(p.t, writer, "UPDATE "+p.table+" SET value='committed' WHERE id=10600")
	during := readRESPStats(p.t, c)
	p.delta(before, during, map[string]int64{"invalidations": 0})
	p.rows(p.value(c.MGet(key)), initial)
	p.delta(during, readRESPStats(p.t, c), warm)
	ExecSQL(p.t, writer, "COMMIT")
	afterCommit := readRESPStats(p.t, c)
	p.delta(before, afterCommit, map[string]int64{"invalidations": 1})
	p.rows(p.value(c.MGet(key)), committed)
	refilled := readRESPStats(p.t, c)
	p.delta(afterCommit, refilled, map[string]int64{"cache_hits": 0, "cache_misses": 1, "database_reads": 1})
	p.rows(p.value(c.MGet(key)), committed)
	beforeRollback := readRESPStats(p.t, c)
	p.delta(refilled, beforeRollback, warm)

	ExecSQL(p.t, writer, "BEGIN")
	ExecSQL(p.t, writer, "UPDATE "+p.table+" SET value='rolled-back' WHERE id=10600")
	during = readRESPStats(p.t, c)
	p.delta(beforeRollback, during, map[string]int64{"invalidations": 0})
	p.rows(p.value(c.MGet(key)), committed)
	p.delta(during, readRESPStats(p.t, c), warm)
	ExecSQL(p.t, writer, "ROLLBACK")
	afterRollback := readRESPStats(p.t, c)
	p.delta(beforeRollback, afterRollback, map[string]int64{"invalidations": 0})
	p.rows(p.value(c.MGet(key)), committed)
	p.delta(afterRollback, readRESPStats(p.t, c), warm)
}

func (p pipelineCase) uncommitted() {
	c := p.client(15 * time.Second)
	const id = 10601
	key := p.key(id)
	ExecSQL(p.t, p.db, "INSERT INTO "+p.table+" VALUES (10601,'uncommitted-before')")
	p.equal(p.value(c.Invalidate("CRUD:"+p.mapping)).Kind, byte(':'))
	writer := p.writer()
	ExecSQL(p.t, writer, "BEGIN")
	ExecSQL(p.t, writer, "UPDATE "+p.table+" SET value='committed-after-write' WHERE id=10601")
	p.rows(p.value(c.MGet(key)), RowBytes(id, "uncommitted-before"))
	ExecSQL(p.t, writer, "COMMIT")
	p.rows(p.value(c.MGet(key)), RowBytes(id, "committed-after-write"))
}

func (p pipelineCase) waitCacheEnabled(want bool) {
	p.t.Helper()
	deadline := time.Now().Add(10 * time.Second)
	for {
		health := ReadHealth(p.t, p.db)
		if health["cache_enabled"] == want {
			return
		}
		if time.Now().After(deadline) {
			p.t.Fatalf("health cache_enabled did not become %t: %v", want, health)
		}
		time.Sleep(50 * time.Millisecond)
	}
}

func (p pipelineCase) killSwitch() {
	c := p.client(25 * time.Second)
	key, surviving, inserted, missing := p.key(1), p.key(2), p.key(6), p.key(99999999)
	health := ReadHealth(p.t, p.db)
	p.equal(health["cache_enabled"], true)
	current := QueryString(p.t, p.db, "SELECT value FROM "+p.table+" WHERE id=1")
	expected := RowBytes(1, current)
	survivingExpected := RowBytes(2, strings.Repeat("x", pipelineValueBytes))
	p.rows(p.value(c.MGet(key)), expected)
	p.rows(p.value(c.MGet(surviving)), survivingExpected)

	ExecSQL(p.t, p.db, "ALTER SYSTEM SET pg_local_cache.enabled = off")
	p.t.Cleanup(func() {
		ExecSQL(p.t, p.db, "ALTER SYSTEM RESET pg_local_cache.enabled")
		ExecSQL(p.t, p.db, "SELECT pg_reload_conf()")
		p.waitCacheEnabled(true)
	})
	ExecSQL(p.t, p.db, "SELECT pg_reload_conf()")
	p.waitCacheEnabled(false)
	p.equal(ReadHealth(p.t, p.db)["ready"], health["ready"])
	before := readRESPStats(p.t, c)
	for range 8 {
		p.rows(p.value(c.MGet(key)), expected)
	}
	for range 3 {
		p.rows(p.value(c.MGet(missing)), nil)
	}
	p.rows(p.value(c.MGet(missing, missing)), nil, nil)
	p.delta(before, readRESPStats(p.t, c), map[string]int64{
		"cache_hits": 0, "cache_misses": 0, "negative_hits": 0,
		"singleflight_leaders": 0, "singleflight_waiters": 0, "database_reads": 12,
	})
	rewrittenValue := RowBytes(1, "updated-while-cache-disabled")
	insertedValue := RowBytes(6, "written-while-cache-disabled")
	p.status(p.value(c.Set(key, string(rewrittenValue))), "OK")
	p.rows(p.value(c.MGet(key)), rewrittenValue)
	p.status(p.value(c.Set(inserted, string(insertedValue))), "OK")
	p.rows(p.value(c.MGet(inserted)), insertedValue)
	before = readRESPStats(p.t, c)
	ExecSQL(p.t, p.db, "ALTER SYSTEM SET pg_local_cache.enabled = on")
	ExecSQL(p.t, p.db, "SELECT pg_reload_conf()")
	p.waitCacheEnabled(true)
	enabled := readRESPStats(p.t, c)
	p.delta(before, enabled, map[string]int64{"cache_hits": 0})
	if enabled["invalidations"] <= before["invalidations"] {
		p.t.Fatal("reenabling cache did not invalidate old entries")
	}
	p.rows(p.value(c.MGet(missing, missing)), nil, nil)
	p.delta(enabled, readRESPStats(p.t, c), map[string]int64{"singleflight_leaders": 1, "database_reads": 1})
	p.rows(p.value(c.MGet(key)), rewrittenValue)
	p.rows(p.value(c.MGet(inserted)), insertedValue)
	p.rows(p.value(c.MGet(surviving)), survivingExpected)
	firstReads := readRESPStats(p.t, c)
	p.delta(enabled, firstReads, map[string]int64{"cache_hits": 0})
	p.rows(p.value(c.MGet(surviving)), survivingExpected)
	p.delta(firstReads, readRESPStats(p.t, c), map[string]int64{"cache_hits": 1})
}

func (p pipelineCase) updateLoad() {
	c := p.client(30 * time.Second)
	keys := make([]string, 8)
	expected := make([][]byte, len(keys))
	for i := range keys {
		id := int64(10700 + i)
		value := fmt.Sprintf("fixed-%d", id)
		ExecSQL(p.t, p.db, "INSERT INTO "+p.table+" VALUES ($1,$2), ($3,'writer')", id, value, id+int64(len(keys)))
		keys[i] = p.key(id)
		expected[i] = RowBytes(id, value)
	}
	before := ReadCacheStats(p.t, p.db)
	writer := p.writer()
	type result struct {
		updates int
		err     error
	}
	finished := make(chan result, 1)
	done := make(chan struct{})
	stop, stopWriter := context.WithCancel(context.Background())
	go func() {
		defer close(done)
		var count int
		for {
			select {
			case <-stop.Done():
				finished <- result{updates: count}
				return
			default:
			}
			ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
			_, err := writer.Exec(ctx, "UPDATE "+p.table+" SET value=$1 WHERE id=$2", fmt.Sprintf("write-%d", count), 10708+count%8)
			cancel()
			if err != nil {
				finished <- result{updates: count, err: err}
				return
			}
			count++
		}
	}()
	defer func() {
		stopWriter()
		<-done
	}()
	deadline := time.Now().Add(3 * time.Second)
	for time.Now().Before(deadline) {
		p.rows(p.value(c.MGet(keys...)), expected...)
	}
	stopWriter()
	writerResult := <-finished
	p.checked(writerResult.err)
	if writerResult.updates == 0 {
		p.t.Fatal("writer made no updates")
	}
	after := ReadCacheStats(p.t, p.db)
	hits := after["cache_hits"] - before["cache_hits"]
	misses := after["cache_misses"] - before["cache_misses"]
	if hits+misses == 0 || float64(hits)/float64(hits+misses) <= 0.9 {
		p.t.Fatalf("cache hit ratio under UPDATE load did not exceed 90%% (%d hits, %d misses)", hits, misses)
	}
	p.rows(p.value(c.MGet(keys...)), expected...)
	p.delta(after, ReadCacheStats(p.t, p.db), map[string]int64{"cache_hits": int64(len(keys)), "database_reads": 0})
}

func (p pipelineCase) preprepare() {
	c := ConnectPG(p.t, p.cfg)
	ExecSQL(p.t, c, "BEGIN")
	ExecSQL(p.t, c, "UPDATE "+p.table+" SET value = value WHERE id=1")
	gid := fmt.Sprintf("pglc_test_%d", os.Getpid())
	ctx, cancel := context.WithTimeout(context.Background(), 20*time.Second)
	defer cancel()
	_, err := c.Exec(ctx, "PREPARE TRANSACTION '"+gid+"'")
	if err == nil {
		ExecSQL(p.t, c, "ROLLBACK PREPARED '"+gid+"'")
		p.t.Fatal("PREPARE TRANSACTION succeeded after writing a mapped table")
	}
	if !strings.Contains(err.Error(), "PREPARE TRANSACTION is not supported") {
		p.t.Fatalf("unexpected PREPARE TRANSACTION error: %v", err)
	}
}

var hookSeq atomic.Int64

func (p pipelineCase) hook(signature, returns, symbol string) string {
	p.t.Helper()
	fn := fmt.Sprintf("public.pglc_it_%d_%d_%s", os.Getpid(), hookSeq.Add(1), signature)
	ctx, cancel := context.WithTimeout(context.Background(), 15*time.Second)
	defer cancel()
	_, err := p.db.Exec(ctx, "CREATE FUNCTION "+fn+" RETURNS "+returns+
		" AS '$libdir/pg_local_cache', 'pg_local_cache_test_"+symbol+"' LANGUAGE C STRICT")
	p.checked(err)
	p.t.Cleanup(func() { ExecSQL(p.t, p.db, "DROP FUNCTION "+fn) })
	return strings.SplitN(fn, "(", 2)[0]
}

func (p pipelineCase) keyScanner() {
	RequireTestHooks(p.t, p.db, p.cfg)
	fn := p.hook("key_scan_matches(bytea,text,regtype,integer)", "boolean", "key_scan_matches")
	domain := fmt.Sprintf("public.pglc_scan_domain_%d", os.Getpid())
	ExecSQL(p.t, p.db, "CREATE DOMAIN "+domain+" AS integer")
	p.t.Cleanup(func() { ExecSQL(p.t, p.db, "DROP DOMAIN "+domain) })
	var raw, types []string
	var typmods []int32
	add := func(input, typeName string, typmod int32) {
		raw = append(raw, fmt.Sprintf("%x", []byte(input)))
		types = append(types, typeName)
		typmods = append(typmods, typmod)
	}
	for _, kind := range []struct{ name, min, max, overflow string }{
		{"pg_catalog.int2", "-32768", "32767", "32768"},
		{"pg_catalog.int4", "-2147483648", "2147483647", "2147483648"},
		{"pg_catalog.int8", "-9223372036854775808", "9223372036854775807", "9223372036854775808"},
	} {
		for i := -128; i <= 128; i++ {
			add(fmt.Sprintf(`{ "id" : %d }`, i), kind.name, -1)
		}
		for _, spelling := range []string{kind.min, kind.max, kind.overflow, "1e2", "1.0", "-0", "01", "999999999999999999999999999999999999", "null", "true", "[]"} {
			add(`{"id":`+spelling+`}`, kind.name, -1)
		}
	}
	add(`{"id":-32769}`, "pg_catalog.int2", -1)
	add(`{"id":-2147483649}`, "pg_catalog.int4", -1)
	add(`{"id":-9223372036854775809}`, "pg_catalog.int8", -1)
	for _, s := range []string{
		`{"id":"plain"}`, `{ "id" : "a:b;c" }`, `{"id":""}`, `{"id":"é"}`,
		`{"id":"quote \" mark"}`, `{"id":"escaped \\ slash"}`, `{"id":"\u0061"}`,
		`{"i\u0064":"x"}`, `{"id":"\u0000"}`, `{"id":"\ud83d\ude00"}`,
		`{"id":"x","id":"y"}`, `{"id":"x","extra":1}`, `{"other":"x"}`, `{"id":}`, `{"id":"x"} trailing`,
		"{\"id\":\"\xc0\xaf\"}", "{\"id\":\"\xed\xa0\x80\"}", "{\"id\":\"x\x00y\"}",
	} {
		add(s, "pg_catalog.text", -1)
	}
	add(`{"id":"bounded"}`, "pg_catalog.varchar", 12)
	add(`{"id":"trim  "}`, "pg_catalog.bpchar", 8)
	add(`{"id":7}`, domain, -1)
	add(`{"id":1}`, "pg_catalog.int4", 4)
	p.equal(QueryInt64(p.t, p.db, "SELECT count(*) FROM unnest($1::text[], $2::text[], $3::integer[]) "+
		"AS cases(raw, key_type, typmod) WHERE "+fn+"(decode(raw,'hex'),'id',key_type::regtype,typmod) IS DISTINCT FROM true",
		raw, types, typmods), int64(0))
}

func (p pipelineCase) partialAbort() {
	RequireTestHooks(p.t, p.db, p.cfg)
	incarnation := p.hook("relation_incarnation(regclass,text)", "bigint", "relation_incarnation")
	pins := p.hook("relation_identity_pins(regclass,text)", "bigint", "relation_identity_pins")
	abort := p.hook("abort_after_reservation()", "void", "abort_after_reservation")
	collect := p.hook("collect_key(regclass,text,text)", "void", "collect_key")
	query := func(fn string) int64 {
		return QueryInt64(p.t, p.db, "SELECT "+fn+"($1::regclass,$2)", p.table, p.namespace)
	}
	old := query(incarnation)
	c := ConnectPG(p.t, p.cfg)
	ExecSQL(p.t, c, "BEGIN")
	ExecSQL(p.t, c, "SELECT "+abort+"()")
	ExecSQL(p.t, c, "SELECT "+collect+"($1::regclass,$2,$3)", p.table, p.namespace, "1:1;")
	ExecSQL(p.t, c, "SELECT "+collect+"($1::regclass,$2,$3)", p.table, p.namespace, "1:2;")
	ctx, cancel := context.WithTimeout(context.Background(), 20*time.Second)
	defer cancel()
	_, err := c.Exec(ctx, "COMMIT")
	if err == nil || !strings.Contains(err.Error(), "test abort after dirty reservation") {
		p.t.Fatalf("expected abort after dirty reservation: %v", err)
	}
	p.equal(query(pins), int64(0))
	p.equal(ReadCacheStats(p.t, p.db)["dirty_entries"], int64(0))
	ExecSQL(p.t, p.db, "SELECT local_cache.detach_table($1::regclass)", p.table)
	ExecSQL(p.t, p.db, "SELECT local_cache.attach_table($1::regclass,true,$2)", p.table, p.namespace)
	if query(incarnation) == old {
		p.t.Fatal("reattached relation retained its old incarnation")
	}
}
