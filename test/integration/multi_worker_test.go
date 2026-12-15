package integration

import (
	"bytes"
	"fmt"
	"testing"
	"time"

	"github.com/jackc/pgx/v5"
)

func TestMultiWorker(t *testing.T) {
	cfg := ConfigFromEnv()
	db := ConnectPG(t, cfg)
	ExecSQL(t, db, "CREATE EXTENSION IF NOT EXISTS pg_local_cache")
	if workers := GUCInt(t, db, "pg_local_cache.workers"); workers < 3 {
		t.Fatalf("multi-worker test requires at least three RESP workers, got %d", workers)
	}
	table := createKVTable(t, db, cfg, "multi_worker")
	scoped := createKVTable(t, db, cfg, "multi_worker_scope")
	insertKVRange(t, db, table, 1, 1, "initial")
	insertKVRange(t, db, scoped, 1, 2, "scope-only")
	attachKVTable(t, db, table)
	attachKVTable(t, db, scoped)
	mapping := cfg.PGDatabase + "." + table
	scopeMapping := cfg.PGDatabase + "." + scoped
	warm := OpenRESP(t, cfg)
	WaitForMapping(t, warm, CrudKey(mapping, 1))
	WaitForMapping(t, warm, CrudKey(scopeMapping, 1))
	warm.Close()

	t.Run("MGET does not hold a claim while waiting on another worker", func(t *testing.T) {
		clients := findDistinctWorkers(t, cfg)
		ownerStats := findWorkerPeer(t, cfg, clients[0])
		deferredStats := findWorkerPeer(t, cfg, clients[1])
		// Warm the mapping on these exact workers before taking the relation lock.
		for _, client := range clients {
			WaitForMapping(t, client, CrudKey(mapping, 1))
			WaitForMapping(t, client, CrudKey(scopeMapping, 1))
		}
		locker := lockWorkerRelation(t, cfg, scoped)
		insertKVRange(t, db, table, 2, 1, "deferred-a")
		keyA := CrudKey(mapping, 2)
		keyB := CrudKey(scopeMapping, 2)
		before := ReadCacheStats(t, db)
		ownerBefore := readRESPStats(t, ownerStats)["deferred_misses_current"]
		deferredBefore := readRESPStats(t, deferredStats)["deferred_misses_current"]

		sendWorkerMGet(t, clients[0], keyB)
		waitWorkerDeferred(t, ownerStats, ownerBefore+1)
		sendWorkerMGet(t, clients[1], keyA, keyB)
		waitWorkerDeferred(t, deferredStats, deferredBefore+1)

		first, err := clients[2].MGet(keyA)
		assertWorkerRows(t, first, err, RowBytes(2, "deferred-a"))
		ExecSQL(t, locker, "COMMIT")

		owner, err := clients[0].ReadValue()
		assertWorkerRows(t, owner, err, RowBytes(2, "scope-only"))
		deferred, err := clients[1].ReadValue()
		assertWorkerRows(t, deferred, err, RowBytes(2, "deferred-a"), RowBytes(2, "scope-only"))
		waitWorkerDeferred(t, ownerStats, ownerBefore)
		waitWorkerDeferred(t, deferredStats, deferredBefore)
		after := ReadCacheStats(t, db)
		if after["loading_entries"] != 0 || after["database_reads"]-before["database_reads"] < 2 {
			t.Fatalf("MGET claims or database reads after release: before=%v, after=%v", before, after)
		}
	})
	t.Run("cancelled MGET owner releases its claim", func(t *testing.T) {
		client := OpenRESP(t, cfg)
		peer := findWorkerPeer(t, cfg, client)
		WaitForMapping(t, peer, CrudKey(mapping, 1))
		before := readRESPStats(t, peer)["deferred_misses_current"]
		locker := lockWorkerRelation(t, cfg, table)
		key := CrudKey(mapping, 3)
		sendWorkerMGet(t, client, key)
		if stats := waitWorkerDeferred(t, peer, before+1); stats["loading_entries"] != 0 {
			t.Fatalf("deferred MGET retained a claim: %v", stats)
		}
		if err := client.SetLinger(0); err != nil {
			t.Fatal(err)
		}
		if err := client.CloseRaw(); err != nil {
			t.Fatal(err)
		}
		if stats := waitWorkerDeferred(t, peer, before); stats["loading_entries"] != 0 {
			t.Fatalf("cancelled MGET retained a claim: %v", stats)
		}
		ExecSQL(t, locker, "COMMIT")
		reply, err := peer.MGet(key)
		assertWorkerRows(t, reply, err, nil)
	})
}

func lockWorkerRelation(t *testing.T, cfg Config, table string) *pgx.Conn {
	t.Helper()
	locker := NewConcurrentPGConn(t, cfg)
	ExecMultiSQL(t, locker, "BEGIN; LOCK TABLE "+table+" IN ACCESS EXCLUSIVE MODE")
	return locker
}

func workerID(t *testing.T, client *RespConn) int64 {
	t.Helper()
	reply, err := client.Do("CLIENT", "ID")
	if err != nil || reply.Kind != ':' {
		t.Fatalf("CLIENT ID returned %+v, error %v", reply, err)
	}
	return reply.Int
}

func findDistinctWorkers(t *testing.T, cfg Config) []*RespConn {
	t.Helper()
	var clients []*RespConn
	seen := make(map[int64]bool)
	for range 64 {
		client := OpenRESP(t, cfg)
		id := workerID(t, client)
		if seen[id] {
			client.Close()
			continue
		}
		seen[id] = true
		clients = append(clients, client)
		if len(clients) == 3 {
			return clients
		}
	}
	t.Fatalf("connected to %d distinct workers, want 3", len(clients))
	return nil
}

func findWorkerPeer(t *testing.T, cfg Config, reference *RespConn) *RespConn {
	t.Helper()
	id := workerID(t, reference)
	for range 256 {
		client := OpenRESP(t, cfg)
		if workerID(t, client) == id {
			return client
		}
		client.Close()
	}
	t.Fatalf("could not connect a second client to worker %d", id)
	return nil
}

func sendWorkerMGet(t *testing.T, client *RespConn, keys ...string) {
	t.Helper()
	if err := client.SendRaw(encodeCommand(append([]string{"MGET"}, keys...)...)); err != nil {
		t.Fatalf("send MGET: %v", err)
	}
}

func waitWorkerDeferred(t *testing.T, client *RespConn, count int64) map[string]int64 {
	t.Helper()
	var stats map[string]int64
	waitUntil(t, fmt.Sprintf("worker deferred queue length %d", count), 10*time.Second, func() bool {
		stats = readRESPStats(t, client)
		return stats["deferred_misses_current"] == count
	})
	return stats
}

func assertWorkerRows(t *testing.T, reply RespValue, err error, want ...[]byte) {
	t.Helper()
	if err != nil || reply.Kind != '*' || len(reply.Array) != len(want) {
		t.Fatalf("expected %d worker MGET replies, got %+v, error %v", len(want), reply, err)
	}
	for i, row := range reply.Array {
		if row.Kind != '$' || row.IsNull != (want[i] == nil) || !bytes.Equal(row.Bytes, want[i]) {
			t.Fatalf("worker MGET row %d = %+v, want %q", i, row, want[i])
		}
	}
}
