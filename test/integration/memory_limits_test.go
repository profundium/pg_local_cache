package integration

import (
	"context"
	"encoding/json"
	"fmt"
	"math/rand/v2"
	"os"
	"runtime"
	"slices"
	"strconv"
	"strings"
	"sync"
	"testing"
	"time"

	"github.com/jackc/pgx/v5"
)

const respWorkerFilter = "backend_type = 'pg_local_cache RESP worker'"

func TestMemoryLeak(t *testing.T) {
	const (
		clientCount = 8
		minMisses   = 100_000
		minDuration = 20 * time.Second
		maxDuration = 60 * time.Second
	)
	cfg := ConfigFromEnv()
	db := ConnectPG(t, cfg)
	ExecSQL(t, db, "CREATE EXTENSION IF NOT EXISTS pg_local_cache")
	rowCount := 4 * GUCInt(t, db, "pg_local_cache.cache_entries")
	workerCount := GUCInt(t, db, "pg_local_cache.workers")
	table := createKVTable(t, db, cfg, "memory")
	insertKVRange(t, db, table, 1, rowCount, strings.Repeat("x", 1024))
	attachKVTable(t, db, table)

	mapping := cfg.PGDatabase + "." + table
	monitor := OpenRESP(t, cfg)
	WaitForMapping(t, monitor, CrudKey(mapping, 1))
	var pids []int
	waitUntil(t, "RESP workers to start", 10*time.Second, func() bool {
		pids = memoryWorkerPIDs(t, db)
		return int64(len(pids)) == workerCount
	})
	time.Sleep(3 * time.Second)
	if current := memoryWorkerPIDs(t, db); !slices.Equal(pids, current) {
		t.Fatalf("RESP worker PIDs changed during warmup: %v → %v", pids, current)
	}

	clients := make([]*RespConn, clientCount)
	for i := range clients {
		clients[i] = OpenRESP(t, cfg)
		WaitForMapping(t, clients[i], CrudKey(mapping, 1))
	}
	var beforeRSS map[int]int64
	if runtime.GOOS == "linux" {
		beforeRSS = workerRssAnon(t, pids)
	}
	beforeMisses := readRESPStats(t, monitor)["cache_misses"]

	ctx, cancel := context.WithCancel(context.Background())
	failures := make(chan error, clientCount)
	var workers sync.WaitGroup
	defer func() {
		cancel()
		workers.Wait()
	}()
	start := time.Now()
	for _, client := range clients {
		workers.Go(func() {
			if err := randomMemoryMGet(ctx, client, mapping, rowCount); err != nil {
				failures <- err
			}
		})
	}

	for {
		select {
		case err := <-failures:
			t.Fatal(err)
		case <-time.After(500 * time.Millisecond):
		}
		elapsed := time.Since(start)
		misses := readRESPStats(t, monitor)["cache_misses"] - beforeMisses
		if elapsed >= minDuration && misses >= minMisses {
			break
		}
		if elapsed >= maxDuration {
			t.Fatalf("only %d cache misses after %s, need %d", misses, elapsed, minMisses)
		}
	}
	cancel()
	workers.Wait()
	select {
	case err := <-failures:
		t.Fatal(err)
	default:
	}

	if current := memoryWorkerPIDs(t, db); !slices.Equal(pids, current) {
		t.Fatalf("RESP worker PIDs changed under load: %v → %v", pids, current)
	}
	t.Run("worker RssAnon growth under 32 MiB", func(t *testing.T) {
		if runtime.GOOS != "linux" {
			t.Skip("worker RssAnon is available in Linux /proc")
		}
		for pid, after := range workerRssAnon(t, pids) {
			if growth := after - beforeRSS[pid]; growth >= 32<<20 {
				t.Errorf("worker %d RssAnon grew by %d bytes, want less than 32 MiB", pid, growth)
			}
		}
	})
}

func randomMemoryMGet(ctx context.Context, client *RespConn, mapping string, rowCount int64) error {
	keys := make([]string, 16)
	for ctx.Err() == nil {
		for i := range keys {
			keys[i] = CrudKey(mapping, rand.Int64N(rowCount)+1)
		}
		reply, err := client.MGet(keys...)
		if err != nil {
			return fmt.Errorf("memory load MGET: %w", err)
		}
		if reply.Kind != '*' || len(reply.Array) != len(keys) {
			return fmt.Errorf("memory load MGET returned kind %q and %d values, want %d", reply.Kind, len(reply.Array), len(keys))
		}
	}
	return nil
}

func memoryWorkerPIDs(t *testing.T, db *pgx.Conn) []int {
	t.Helper()
	var pids []int
	payload := QueryString(t, db, "SELECT coalesce(json_agg(pid ORDER BY pid), '[]'::json)::text FROM pg_catalog.pg_stat_activity WHERE "+respWorkerFilter)
	if err := json.Unmarshal([]byte(payload), &pids); err != nil {
		t.Fatalf("decode RESP worker PIDs: %v", err)
	}
	return pids
}

func workerRssAnon(t *testing.T, pids []int) map[int]int64 {
	t.Helper()
	values := make(map[int]int64, len(pids))
	for _, pid := range pids {
		values[pid] = readRssAnon(t, pid)
	}
	return values
}

func readRssAnon(t *testing.T, pid int) int64 {
	t.Helper()
	path := fmt.Sprintf("/proc/%d/status", pid)
	content, err := os.ReadFile(path)
	if err != nil {
		t.Fatalf("read RESP worker status: %v", err)
	}
	for line := range strings.SplitSeq(string(content), "\n") {
		value, found := strings.CutPrefix(line, "RssAnon:")
		if !found {
			continue
		}
		fields := strings.Fields(value)
		if len(fields) != 2 || fields[1] != "kB" {
			t.Fatalf("unexpected RssAnon units in %s: %q", path, line)
		}
		kib, err := strconv.ParseInt(fields[0], 10, 64)
		if err != nil || kib < 0 {
			t.Fatalf("invalid RssAnon in %s: %q", path, line)
		}
		return kib * 1024
	}
	t.Fatalf("RssAnon missing from %s", path)
	return 0
}

func TestGlobalClientLimit(t *testing.T) {
	runGlobalClientLimitTests(t, ConfigFromEnv())
}

func runGlobalClientLimitTests(t *testing.T, cfg Config) {
	db := ConnectPG(t, cfg)
	metrics := func() map[string]int64 {
		return decodeCounters(t, QueryString(t, db, "SELECT row_to_json(m)::text FROM local_cache.metrics() AS m"))
	}
	ready := func() bool { return ReadHealth(t, db)["ready"] == true }
	waitUntil(t, "cache readiness and idle client reservations", 15*time.Second, func() bool {
		return ready() && metrics()["active_clients"] == 0
	})
	stats := QueryString(t, db, "SELECT local_cache.stats()::text")
	if cfg.AuthToken != "" && strings.Contains(stats, cfg.AuthToken) {
		t.Fatal("stats() exposes the RESP auth token")
	}
	maximum := metrics()["max_clients"]
	if maximum < 1 || maximum > 64 {
		t.Fatalf("global limit test requires max_clients in 1..64, got %d", maximum)
	}

	clients := make([]*RespConn, 0, maximum)
	t.Cleanup(func() {
		for _, client := range clients {
			client.Close()
		}
	})
	fill := func() {
		t.Helper()
		var lastErr error
		deadline := time.Now().Add(15 * time.Second)
		for int64(len(clients)) < maximum && time.Now().Before(deadline) {
			client, err := probeRESP(cfg)
			if err != nil {
				lastErr = err
				time.Sleep(20 * time.Millisecond)
				continue
			}
			clients = append(clients, client)
		}
		if int64(len(clients)) != maximum {
			t.Fatalf("reserved %d of %d clients: %v", len(clients), maximum, lastErr)
		}
	}
	waitActive := func(count int64) {
		t.Helper()
		waitUntil(t, fmt.Sprintf("%d active client reservations", count), 15*time.Second, func() bool {
			return metrics()["active_clients"] == count
		})
	}

	fill()
	waitActive(maximum)
	rejects := metrics()["client_limit_rejections_total"]
	for i := range 8 {
		client, err := probeRESP(cfg)
		if err == nil {
			client.Close()
			t.Fatalf("connection %d exceeded the global limit of %d", i+1, maximum)
		}
	}
	waitUntil(t, "eight client-limit rejections", 15*time.Second, func() bool {
		return metrics()["client_limit_rejections_total"] >= rejects+8
	})
	if peak := metrics()["peak_active_clients"]; peak > maximum || !ready() {
		t.Fatalf("saturated cache should remain ready within its client limit, peak=%d limit=%d", peak, maximum)
	}

	release := int(min(2, maximum))
	for _, client := range clients[len(clients)-release:] {
		client.Close()
	}
	clients = clients[:len(clients)-release]
	waitActive(maximum - int64(release))
	fill()
	waitActive(maximum)

	before := metrics()
	configured := before["workers_configured"]
	if configured < 1 || before["workers_running"] != configured {
		t.Fatalf("expected all configured workers to be running before termination: %v", before)
	}
	terminated := QueryInt64(t, db, "SELECT count(*) FROM (SELECT pg_terminate_backend(pid) AS terminated FROM pg_catalog.pg_stat_activity WHERE "+respWorkerFilter+") AS workers WHERE terminated")
	if terminated != configured {
		t.Fatalf("terminated %d RESP workers, want %d", terminated, configured)
	}
	waitActive(0)
	waitUntil(t, "RESP workers to restart", 30*time.Second, func() bool {
		after := metrics()
		return after["workers_running"] == configured &&
			after["worker_starts_total"] >= before["worker_starts_total"]+configured && ready()
	})
	for _, client := range clients {
		client.Close()
	}
	clients = clients[:0]
	probe, err := probeRESP(cfg)
	if err != nil {
		t.Fatalf("RESP did not recover after worker restart: %v", err)
	}
	probe.Close()
	waitActive(0)
}

func probeRESP(cfg Config) (*RespConn, error) {
	client, err := dialRESPConfig(cfg)
	if err != nil {
		return nil, err
	}
	if cfg.AuthToken != "" {
		if err := client.Auth(cfg.AuthToken); err != nil {
			client.Close()
			return nil, err
		}
	}
	pong, err := client.Ping()
	if err != nil {
		client.Close()
		return nil, err
	}
	if pong.Kind != '+' || pong.Str != "PONG" {
		client.Close()
		return nil, fmt.Errorf("expected PONG, got RESP kind %q", pong.Kind)
	}
	return client, nil
}
