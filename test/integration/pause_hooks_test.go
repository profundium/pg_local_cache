package integration

import (
	"bytes"
	"context"
	"errors"
	"fmt"
	"os"
	"slices"
	"strconv"
	"strings"
	"testing"
	"time"

	"github.com/jackc/pgx/v5"
)

type pauseHookFuncs struct {
	setPause, clearPause               string
	collectKey, collectGlobal          string
	partition, hashBucket, bucketCount string
	violations, incarnation, pins      string
	recreate                           string
}

type pauseHooksCase struct {
	pipelineCase
	hooks                  pauseHookFuncs
	barrier, secondBarrier string
}

func installPauseHookFuncs(p pipelineCase) pauseHookFuncs {
	return pauseHookFuncs{
		setPause:      p.hook("set_pause(text,regclass)", "void", "set_pause"),
		clearPause:    p.hook("clear_pause()", "void", "clear_pause"),
		collectKey:    p.hook("collect_key(regclass,text,text)", "void", "collect_key"),
		collectGlobal: p.hook("collect_global()", "void", "collect_global"),
		partition:     p.hook("partition(oid,text,text)", "integer", "partition"),
		hashBucket:    p.hook("hash_bucket(oid,text,text)", "integer", "hash_bucket"),
		bucketCount:   p.hook("cache_bucket_count(oid,text,text)", "integer", "cache_bucket_count"),
		violations:    p.hook("partition_lock_violations()", "bigint", "partition_lock_violations"),
		incarnation:   p.hook("relation_incarnation(regclass,text)", "bigint", "relation_incarnation"),
		pins:          p.hook("relation_identity_pins(regclass,text)", "bigint", "relation_identity_pins"),
		recreate:      p.hook("recreate_relation_state(regclass,text)", "bigint", "recreate_relation_state"),
	}
}

func TestPauseHooks(t *testing.T) {
	cfg := ConfigFromEnv()
	db := ConnectPG(t, cfg)
	ExecSQL(t, db, "CREATE EXTENSION IF NOT EXISTS pg_local_cache")
	RequireTestHooks(t, db, cfg)

	base := pipelineCase{t: t, cfg: cfg, db: db}
	hooks := installPauseHookFuncs(base)
	prefix := fmt.Sprintf("pglc_pause_%d", os.Getpid())
	main := pauseHooksTable(base, prefix+"_main", "initial")
	scope := pauseHooksTable(base, prefix+"_scope", "scope-only")
	incarnation := pauseHooksTable(base, prefix+"_inc", "incarnation-base")
	truncate := pauseHooksTable(base, prefix+"_truncate", "before-truncate")
	main.scopedMapping = scope.mapping

	p := pauseHooksCase{pipelineCase: main, hooks: hooks, barrier: "public." + prefix + "_barrier", secondBarrier: "public." + prefix + "_barrier2"}
	for _, table := range []string{p.barrier, p.secondBarrier} {
		ExecSQL(t, db, "CREATE TABLE "+table+" (id integer PRIMARY KEY)")
		t.Cleanup(func() { ExecSQL(t, db, "DROP TABLE "+table) })
		ExecSQL(t, db, "INSERT INTO "+table+" VALUES (1)")
		for _, role := range []string{cfg.TestRole, cfg.TestWriterRole} {
			if role != "" {
				ExecSQL(t, db, "GRANT UPDATE ON "+table+" TO "+QuoteIdent(role))
			}
		}
	}

	client := p.client(10 * time.Second)
	for _, table := range []struct {
		mapping string
		value   string
	}{
		{main.mapping, "initial"},
		{scope.mapping, "scope-only"},
		{incarnation.mapping, "incarnation-base"},
		{truncate.mapping, "before-truncate"},
	} {
		want := RowBytes(1, table.value)
		if got := WaitForMapping(t, client, CrudKey(table.mapping, 1)); !bytes.Equal(got, want) {
			t.Fatalf("bootstrap %s: got %q, want %q", table.mapping, got, want)
		}
	}
	client.Close()

	for _, test := range []struct {
		name  string
		table pipelineCase
		run   func(pauseHooksCase)
	}{
		{"KeyScannerDifferential", main, func(p pauseHooksCase) { p.keyScanner() }},
		{"FastMgetHitHasNoWorkerPalloc", main, func(p pauseHooksCase) { p.fastMGet() }},
		{"PartitionRoutingAndOppositeOrderWriters", main, pauseHooksCase.partitionRouting},
		{"UnrelatedKeyFillSurvivesKeyedWrite", main, pauseHooksCase.unrelatedKey},
		{"SameKeyRelationAndGlobalFences", main, pauseHooksCase.sameKeyAndFences},
		{"WarmHitSnapshotAndCopyFences", main, pauseHooksCase.warmFences},
		{"RelationGlobalClaimStoreFences", main, pauseHooksCase.claimStoreFences},
		{"MarkerExhaustionFallsBackSafely", main, pauseHooksCase.markerExhaustion},
		{"DirtyKeyDedupAndRelationFallback", main, pauseHooksCase.dirtyKeyDedup},
		{"NamespaceInvalidationPreservesOtherScope", main, pauseHooksCase.namespaceInvalidation},
		{"OverlappingPublishersOnOneKey", main, pauseHooksCase.overlappingPublishers},
		{"AbortAfterDirtyPublication", main, pauseHooksCase.abortAfterPublication},
		{"PartialReservationAbortReleasesIdentity", main, func(p pauseHooksCase) { p.partialAbort() }},
		{"RelationIncarnationForgetRecreate", incarnation, pauseHooksCase.recreateIncarnation},
		{"ReloadClaimKeepsTruncatedPayloadInvalid", truncate, pauseHooksCase.reloadTruncated},
	} {
		t.Run(test.name, func(t *testing.T) {
			current := p
			current.pipelineCase = test.table
			current.t = t
			test.run(current)
		})
	}
}

func pauseHooksTable(p pipelineCase, name, value string) pipelineCase {
	p.table = "public." + name
	p.mapping = p.db.Config().Database + "." + p.table
	p.namespace = name
	ExecSQL(p.t, p.db, "CREATE TABLE "+p.table+" (id bigint PRIMARY KEY, value text NOT NULL)")
	p.t.Cleanup(func() { ExecSQL(p.t, p.db, "DROP TABLE "+p.table) })
	ExecSQL(p.t, p.db, "INSERT INTO "+p.table+" VALUES (1, $1)", value)
	for _, role := range []string{p.cfg.TestRole, p.cfg.TestWriterRole} {
		if role != "" {
			quoted := QuoteIdent(role)
			ExecSQL(p.t, p.db, "GRANT USAGE ON SCHEMA public TO "+quoted)
			ExecSQL(p.t, p.db, "GRANT SELECT, INSERT, UPDATE, DELETE ON "+p.table+" TO "+quoted)
		}
	}
	ExecSQL(p.t, p.db, "SELECT local_cache.attach_table($1::regclass, true, $2)", p.table, p.namespace)
	p.t.Cleanup(func() { ExecSQL(p.t, p.db, "SELECT local_cache.detach_table($1::regclass)", p.table) })
	return p
}

type pauseControl struct {
	pauseHooksCase
	set, clear string
}

func (p pauseHooksCase) pauseControl() pauseControl {
	return pauseControl{
		pauseHooksCase: p,
		set:            p.hooks.setPause,
		clear:          p.hooks.clearPause,
	}
}

func (p pauseControl) arm(point, barrier string) {
	p.t.Helper()
	p.t.Cleanup(p.disarm)
	ExecSQL(p.t, p.db, "SELECT "+p.set+"($1,$2::regclass)", point, barrier)
}

func (p pauseControl) disarm() {
	p.t.Helper()
	ExecSQL(p.t, p.db, "SELECT "+p.clear+"()")
}

func (p pauseHooksCase) lockBarrier(table string) *pgx.Conn {
	p.t.Helper()
	conn := p.writer()
	ExecSQL(p.t, conn, "BEGIN")
	ExecSQL(p.t, conn, "LOCK TABLE "+table+" IN ACCESS EXCLUSIVE MODE")
	return conn
}

func (p pauseHooksCase) blockedPID(barrier string, backendPID int64) int64 {
	p.t.Helper()
	var pid int64
	waitUntil(p.t, fmt.Sprintf("AccessShareLock waiter on %s (backend PID %d, zero means RESP worker)", barrier, backendPID), 10*time.Second, func() bool {
		pid = QueryInt64(p.t, p.db, `
			SELECT coalesce(min(l.pid), 0)
			FROM pg_catalog.pg_locks AS l
			JOIN pg_catalog.pg_stat_activity AS a USING (pid)
			WHERE l.relation = $1::regclass AND l.locktype = 'relation'
			  AND l.mode = 'AccessShareLock' AND NOT l.granted
			  AND (($2::bigint = 0 AND a.backend_type = 'pg_local_cache RESP worker') OR l.pid = $2)`,
			barrier, backendPID)
		return pid != 0
	})
	return pid
}

func (p pauseHooksCase) read(client *RespConn, key string, want []byte) {
	p.t.Helper()
	reply, err := client.MGet(key)
	if err != nil {
		p.t.Fatalf("MGET %q: %v", key, err)
	}
	p.rows(reply, want)
}

type pauseReadResult struct {
	reply RespValue
	err   error
}

func (p pauseHooksCase) startRead(client *RespConn, key string) <-chan pauseReadResult {
	done := make(chan pauseReadResult, 1)
	p.t.Cleanup(func() {
		select {
		case <-done:
			return
		default:
			client.CloseRaw()
			<-done
		}
	})
	go func() {
		defer close(done)
		reply, err := client.MGet(key)
		done <- pauseReadResult{reply: reply, err: err}
	}()
	return done
}

func (p pauseHooksCase) awaitRead(done <-chan pauseReadResult, timeout time.Duration) pauseReadResult {
	p.t.Helper()
	select {
	case result := <-done:
		return result
	case <-time.After(timeout):
		p.t.Fatalf("paused MGET did not finish in %s", timeout)
		return pauseReadResult{}
	}
}

func (p pauseHooksCase) startSQL(conn *pgx.Conn, statement string) <-chan error {
	done := make(chan error, 1)
	ctx, cancel := context.WithTimeout(context.Background(), 30*time.Second)
	p.t.Cleanup(func() {
		cancel()
		<-done
	})
	go func() {
		defer close(done)
		defer cancel()
		_, err := conn.Exec(ctx, statement)
		done <- err
	}()
	return done
}

func (p pauseHooksCase) awaitSQL(done <-chan error, operation string) {
	p.t.Helper()
	select {
	case err := <-done:
		if err != nil {
			p.t.Fatalf("%s: %v", operation, err)
		}
	case <-time.After(10 * time.Second):
		p.t.Fatalf("timed out waiting for %s", operation)
	}
}

type pauseWriter struct {
	pauseHooksCase
	locker *pgx.Conn
	done   <-chan error
	pid    int64
}

func (p pauseControl) pauseWriter(point, barrier, statement string) pauseWriter {
	p.t.Helper()
	locker := p.lockBarrier(barrier)
	p.arm(point, barrier)
	writer := NewConcurrentPGConn(p.t, p.cfg)
	pid := int64(writer.PgConn().PID())
	done := p.startSQL(writer, statement)
	p.blockedPID(barrier, pid)
	return pauseWriter{pauseHooksCase: p.pauseHooksCase, locker: locker, done: done, pid: pid}
}

func (p pauseWriter) finish() {
	p.t.Helper()
	ExecSQL(p.t, p.locker, "COMMIT")
	p.awaitSQL(p.done, "paused writer commit")
}

func (p pauseHooksCase) stats() map[string]int64 {
	p.t.Helper()
	return ReadCacheStats(p.t, p.db)
}

func (p pauseHooksCase) counter(stats map[string]int64, name string, minimum int64) {
	p.t.Helper()
	if stats[name] < minimum {
		p.t.Fatalf("%s = %d, want at least %d (stats: %v)", name, stats[name], minimum, stats)
	}
}

func (p pauseHooksCase) readDelta(before, after map[string]int64, minimum int64) {
	p.t.Helper()
	p.counter(after, "database_reads", before["database_reads"]+minimum)
}

func (p pauseHooksCase) insert(id int64, value string) {
	p.t.Helper()
	ExecSQL(p.t, p.db, "INSERT INTO "+p.table+" VALUES ($1,$2)", id, value)
}

func (p pauseHooksCase) update(id int64, value string) {
	p.t.Helper()
	ExecSQL(p.t, p.db, "UPDATE "+p.table+" SET value=$2 WHERE id=$1", id, value)
}

func (p pauseHooksCase) collectStatement(hook string, keys ...string) string {
	statements := []string{"BEGIN"}
	for _, key := range keys {
		statements = append(statements, fmt.Sprintf("SELECT %s(%s::regclass,%s,%s)",
			hook, QuoteLiteral(p.table), QuoteLiteral(p.namespace), QuoteLiteral(key)))
	}
	return strings.Join(append(statements, "COMMIT"), "; ")
}

func pauseCanonicalKey(id int64) string {
	value := strconv.FormatInt(id, 10)
	return fmt.Sprintf("%d:%s;", len(value), value)
}

func (p pauseHooksCase) relationCounter(hook string) int64 {
	p.t.Helper()
	return QueryInt64(p.t, p.db, "SELECT "+hook+"($1::regclass,$2)", p.table, p.namespace)
}

func (p pauseHooksCase) withSetting(name string, value int) func() {
	p.t.Helper()
	resetDone := false
	reset := func() {
		if resetDone {
			return
		}
		ExecSQL(p.t, p.db, "ALTER SYSTEM RESET "+name)
		ExecSQL(p.t, p.db, "SELECT pg_reload_conf()")
		waitUntil(p.t, name+" reset", 10*time.Second, func() bool {
			return GUCInt(p.t, p.db, name) == 0
		})
		resetDone = true
	}
	p.t.Cleanup(reset)
	ExecSQL(p.t, p.db, fmt.Sprintf("ALTER SYSTEM SET %s = %d", name, value))
	ExecSQL(p.t, p.db, "SELECT pg_reload_conf()")
	waitUntil(p.t, name+" reload", 10*time.Second, func() bool {
		return GUCInt(p.t, p.db, name) == int64(value)
	})
	return reset
}

func (p pauseHooksCase) partitionRouting() {
	route := p.hooks.partition
	hashBucket := p.hooks.hashBucket
	bucketCount := p.hooks.bucketCount
	violations := p.hooks.violations
	collect := p.hooks.collectKey
	partitions := p.stats()["lock_partitions"]
	oid := QueryInt64(p.t, p.db, "SELECT oid::bigint FROM pg_database WHERE datname=current_database()")

	probe := fmt.Sprintf("route-probe-%d", os.Getpid())
	query := "SELECT " + route + "($1::oid,$2,$3)"
	firstRoute := QueryInt64(p.t, p.db, query, oid, p.namespace, probe)
	p.equal(QueryInt64(p.t, p.db, query, oid, p.namespace, probe), firstRoute)
	if firstRoute < 0 || firstRoute >= partitions {
		p.t.Fatalf("route %d is outside %d partitions", firstRoute, partitions)
	}

	routes := QueryString(p.t, p.db, fmt.Sprintf(`
		SELECT string_agg(key || ':' || partition, ',' ORDER BY partition)
		FROM (
			SELECT DISTINCT ON (partition) key, partition
			FROM (
				SELECT 'route-' || candidate AS key,
				       %s($1::oid,$2,'route-' || candidate) AS partition
				FROM generate_series(1,$3::bigint) AS candidates(candidate)
			) AS routes
			ORDER BY partition, key
			LIMIT 16
		) AS selected`, route), oid, p.namespace, partitions*128)
	keys := make([]string, 0, 16)
	seen := make(map[string]bool)
	for _, entry := range strings.Split(routes, ",") {
		key, partition, ok := strings.Cut(entry, ":")
		if !ok || seen[partition] {
			p.t.Fatalf("expected distinct partition routes, got %q", routes)
		}
		seen[partition] = true
		keys = append(keys, key)
	}
	p.equal(int64(len(keys)), min(int64(16), partitions))
	margin := QueryInt64(p.t, p.db, fmt.Sprintf(`
		SELECT min(bucket_diversity - least(24, bucket_count))
		FROM (
			SELECT partition_id, count(DISTINCT bucket_id) AS bucket_diversity,
			       min(bucket_count) AS bucket_count
			FROM (
				SELECT %s($1::oid,$2,'bucket-' || candidate) AS partition_id,
				       %s($1::oid,$2,'bucket-' || candidate) AS bucket_id,
				       %s($1::oid,$2,'bucket-' || candidate) AS bucket_count
				FROM generate_series(1,$3::bigint) AS probes(candidate)
			) AS routed_buckets
			GROUP BY partition_id
		) AS bucket_counts`, route, hashBucket, bucketCount), oid, p.namespace, partitions*512)
	if margin < 0 {
		p.t.Fatalf("partition bucket diversity fell %d below the target", -margin)
	}

	control := p.pauseControl()
	first := control.pauseWriter("before_partition_acquire", p.barrier, p.collectStatement(collect, keys...))
	slices.Reverse(keys)
	second := control.pauseWriter("before_partition_acquire", p.secondBarrier, p.collectStatement(collect, keys...))
	control.disarm()

	unlockFirst := p.startSQL(first.locker, "COMMIT")
	unlockSecond := p.startSQL(second.locker, "COMMIT")
	p.awaitSQL(unlockFirst, "release first partition barrier")
	p.awaitSQL(unlockSecond, "release second partition barrier")
	p.awaitSQL(first.done, "first partition writer")
	p.awaitSQL(second.done, "second partition writer")
	p.equal(QueryInt64(p.t, p.db, "SELECT "+violations+"()"), int64(0))
}

func (p pauseHooksCase) pausedFill(client *RespConn, key, point string, want []byte, duringPause func()) {
	p.t.Helper()
	control := p.pauseControl()
	locker := p.lockBarrier(p.barrier)
	control.arm(point, p.barrier)
	read := p.startRead(client, key)
	p.blockedPID(p.barrier, 0)
	duringPause()
	ExecSQL(p.t, locker, "COMMIT")
	result := p.awaitRead(read, 10*time.Second)
	control.disarm()
	p.checked(result.err)
	p.rows(result.reply, want)
}

func (p pauseHooksCase) unrelatedKey() {
	const id, other = 10, 11
	p.insert(id, "unrelated-fill")
	p.insert(other, "other-key-before")
	client := p.client(45 * time.Second)
	key := p.key(id)
	want := RowBytes(id, "unrelated-fill")

	before := p.stats()
	p.pausedFill(client, key, "before_store", want, func() {
		p.update(other, "other-key-write")
	})
	after := p.stats()
	p.readDelta(before, after, 1)
	p.read(client, key, want)
	hit := p.stats()
	p.counter(hit, "cache_hits", after["cache_hits"]+1)
	p.delta(after, hit, map[string]int64{"database_reads": 0})
}

func (p pauseHooksCase) sameKeyAndFences() {
	global := p.hooks.collectGlobal
	globalSQL := "SELECT " + global + "()"
	for range 3 {
		ExecSQL(p.t, p.db, globalSQL)
	}

	const warmID = 20
	p.insert(warmID, "global-fences-warm")
	client := p.client(45 * time.Second)
	before := p.stats()
	p.read(client, p.key(warmID), RowBytes(warmID, "global-fences-warm"))
	filled := p.stats()
	p.readDelta(before, filled, 1)
	p.read(client, p.key(warmID), RowBytes(warmID, "global-fences-warm"))
	hit := p.stats()
	p.delta(filled, hit, map[string]int64{"database_reads": 0})
	p.counter(hit, "cache_hits", filled["cache_hits"]+1)
	client.Close()

	for index, test := range []struct {
		name, point string
		extraRead   int64
	}{
		{"same-key", "before_store", 1},
		{"relation", "before_store", 1},
		{"global-before-claim", "before_claim_lock", 0},
		{"global-after-claim", "after_claim_unlock", 1},
		{"global-after-store", "after_store_unlock", 1},
	} {
		p.t.Run(test.name, func(t *testing.T) {
			p := p
			p.t = t
			id := int64(21 + index)
			old := test.name + "-old"
			p.insert(id, old)
			key := p.key(id)
			client := p.client(45 * time.Second)
			current := old
			p.pausedFill(client, key, test.point, RowBytes(id, old), func() {
				switch test.name {
				case "same-key":
					current = "same-key-new"
					p.update(id, current)
				case "relation":
					ExecSQL(t, p.db, "SELECT local_cache.invalidate($1)", p.namespace)
				default:
					ExecSQL(t, p.db, globalSQL)
				}
			})
			before := p.stats()
			p.read(client, key, RowBytes(id, current))
			refill := p.stats()
			if test.extraRead == 0 {
				p.delta(before, refill, map[string]int64{"database_reads": 0})
			} else {
				p.readDelta(before, refill, test.extraRead)
			}
			p.read(client, key, RowBytes(id, current))
			hit := p.stats()
			p.delta(refill, hit, map[string]int64{"database_reads": 0})
			p.counter(hit, "cache_hits", refill["cache_hits"]+1)
		})
	}
}

type pauseFenceCase struct {
	kind, state, point string
}

func (p pauseHooksCase) warmFences() {
	const id = 30
	const value = "warm-hit-fence"
	p.insert(id, value)
	for _, test := range []pauseFenceCase{
		{"relation", "completed", "after_lookup_unlock"},
		{"relation", "outstanding", "before_lookup_lock"},
		{"global", "outstanding", "after_lookup_unlock"},
		{"global", "completed", "after_lookup_unlock"},
	} {
		p.t.Run(test.kind+"/"+test.state, func(t *testing.T) {
			p := p
			p.t = t
			client := p.client(45 * time.Second)
			key := p.key(id)
			want := RowBytes(id, value)
			p.read(client, key, want)
			beforeWarm := p.stats()
			p.read(client, key, want)
			p.delta(beforeWarm, p.stats(), map[string]int64{"database_reads": 0, "cache_hits": 1})
			p.checkFenceRace(test, client, key, want)
		})
	}
}

func (p pauseHooksCase) claimStoreFences() {
	for index, test := range []pauseFenceCase{
		{"relation", "outstanding", "after_claim_unlock"},
		{"relation", "completed", "before_store_lock"},
		{"global", "outstanding", "after_store_unlock"},
		{"global", "completed", "before_store_lock"},
	} {
		p.t.Run(test.kind+"/"+test.state, func(t *testing.T) {
			p := p
			p.t = t
			id := int64(40 + index)
			value := "claim-store-" + test.kind + "-" + test.state
			p.insert(id, value)
			client := p.client(45 * time.Second)
			key := p.key(id)
			want := RowBytes(id, value)
			p.checkFenceRace(test, client, key, want)

			before := p.stats()
			p.read(client, key, want)
			refilled := p.stats()
			p.delta(before, refilled, map[string]int64{"database_reads": 1})
			p.read(client, key, want)
			p.delta(refilled, p.stats(), map[string]int64{"cache_hits": 1, "database_reads": 0})
		})
	}
}

func (p pauseHooksCase) checkFenceRace(test pauseFenceCase, client *RespConn, key string, want []byte) {
	p.t.Helper()
	statement := "SELECT local_cache.invalidate(" + QuoteLiteral(p.namespace) + ")"
	counter := "dirty_relations"
	if test.kind == "global" {
		statement = "SELECT " + p.hooks.collectGlobal + "()"
		counter = "global_dirty_writers"
	}

	control := p.pauseControl()
	before := p.stats()
	locker := p.lockBarrier(p.barrier)
	control.arm(test.point, p.barrier)
	read := p.startRead(client, key)
	p.blockedPID(p.barrier, 0)

	outstanding := test.state == "outstanding"
	var fence pauseWriter
	if outstanding {
		fence = control.pauseWriter("after_"+test.kind+"_begin", p.secondBarrier, "BEGIN; "+statement+"; COMMIT")
		control.disarm()
	} else {
		control.disarm()
		ExecSQL(p.t, p.db, statement)
	}

	ExecSQL(p.t, locker, "COMMIT")
	result := p.awaitRead(read, 10*time.Second)
	p.checked(result.err)
	p.rows(result.reply, want)
	after := p.stats()
	p.delta(before, after, map[string]int64{"cache_hits": 0})
	p.readDelta(before, after, 1)
	if outstanding {
		p.counter(after, counter, 1)
		fence.finish()
	}
}

func (p pauseHooksCase) markerExhaustion() {
	const id = 50
	p.insert(id, "marker-exhaustion")
	client := p.client(45 * time.Second)
	key := p.key(id)
	want := RowBytes(id, "marker-exhaustion")
	p.read(client, key, want)
	before := p.stats()
	p.equal(before["dirty_marker_entries"], int64(0))
	reset := p.withSetting("pg_local_cache.test_dirty_marker_limit", 1)

	collect := p.hooks.collectKey
	control := p.pauseControl()
	first := control.pauseWriter("after_publish", p.barrier, p.collectStatement(collect, pauseCanonicalKey(51)))
	second := control.pauseWriter("after_publish", p.secondBarrier, p.collectStatement(collect, pauseCanonicalKey(52)))
	control.disarm()
	active := p.stats()
	p.counter(active, "dirty_marker_entries", before["dirty_marker_entries"]+1)
	p.counter(active, "dirty_marker_fallbacks_total", before["dirty_marker_fallbacks_total"]+1)
	p.counter(active, "dirty_relations", 1)

	p.read(client, key, want)
	p.readDelta(active, p.stats(), 1)
	first.finish()
	second.finish()
	reset()
	finished := p.stats()
	p.equal(finished["dirty_marker_entries"], before["dirty_marker_entries"])
	p.equal(finished["dirty_relations"], int64(0))
	p.equal(finished["global_dirty_writers"], int64(0))
}

func (p pauseHooksCase) dirtyKeyDedup() {
	const id, overflowID = 60, 61
	p.insert(id, "dirty-dedup-0")
	p.insert(overflowID, "overflow-0")
	p.withSetting("pg_local_cache.test_max_dirty_keys", 1)

	before := p.stats()
	updates := []string{"BEGIN"}
	for index := range 20 {
		updates = append(updates, fmt.Sprintf("UPDATE %s SET value='dirty-dedup-%d' WHERE id=%d", p.table, index, id))
	}
	ExecSQL(p.t, p.db, strings.Join(append(updates, "COMMIT"), "; "))
	p.delta(before, p.stats(), map[string]int64{"dirty_key_limit_fallbacks": 0})

	scopedNS := strings.TrimPrefix(p.scopedMapping, p.db.Config().Database+".public.")
	nonKeyMixed := fmt.Sprintf("BEGIN; SELECT local_cache.invalidate(%s); UPDATE %s SET value='dirty-mixed-nonkey' WHERE id=%d; COMMIT",
		QuoteLiteral(scopedNS), p.table, id)
	beforeNonKey := p.stats()
	ExecSQL(p.t, p.db, nonKeyMixed)
	p.delta(beforeNonKey, p.stats(), map[string]int64{"dirty_key_limit_fallbacks": 0})
	ExecSQL(p.t, p.db, "UPDATE "+p.table+" SET value='dirty-dedup-19' WHERE id=$1", id)

	client := p.client(45 * time.Second)
	key := p.key(id)
	want := RowBytes(id, "dirty-dedup-19")
	p.read(client, key, want)
	beforeOverflow := p.stats()
	collect := p.hooks.collectKey
	control := p.pauseControl()
	writer := control.pauseWriter("after_publish", p.barrier, p.collectStatement(collect, key, p.key(overflowID)))
	control.disarm()
	active := p.stats()
	p.counter(active, "dirty_key_limit_fallbacks", beforeOverflow["dirty_key_limit_fallbacks"]+1)
	p.counter(active, "dirty_relations", 1)

	p.read(client, key, want)
	p.readDelta(active, p.stats(), 1)
	writer.finish()
	finished := p.stats()
	p.equal(finished["dirty_relations"], int64(0))
	p.equal(finished["global_dirty_writers"], int64(0))
}

func (p pauseHooksCase) namespaceInvalidation() {
	scope := p
	scope.mapping = p.scopedMapping
	scope.table = strings.TrimPrefix(scope.mapping, p.db.Config().Database+".")
	const id = 70
	scope.insert(id, "namespace-fill")
	client := p.client(45 * time.Second)
	cachedKey := scope.key(1)
	p.read(client, cachedKey, RowBytes(1, "scope-only"))
	p.read(client, p.key(1), RowBytes(1, "initial"))
	invalidated := p.value(client.Invalidate("CRUD:" + p.mapping))
	if invalidated.Kind != ':' || invalidated.Int < 1 {
		p.t.Fatalf("invalidate %s returned %+v, want at least one invalidation", p.mapping, invalidated)
	}

	fillClient := p.client(45 * time.Second)
	fillKey := scope.key(id)
	want := RowBytes(id, "namespace-fill")
	scope.pausedFill(fillClient, fillKey, "before_store", want, func() {
		ExecSQL(p.t, p.db, "SELECT local_cache.invalidate($1)", p.namespace)
	})
	afterFill := p.stats()
	fillClient.Close()
	beforeRead := p.stats()
	p.delta(afterFill, beforeRead, map[string]int64{"database_reads": 0})
	p.read(client, fillKey, want)
	afterRead := p.stats()
	p.delta(beforeRead, afterRead, map[string]int64{"database_reads": 0})
	p.read(client, cachedKey, RowBytes(1, "scope-only"))
	hit := p.stats()
	p.delta(afterRead, hit, map[string]int64{"database_reads": 0})
	p.counter(hit, "cache_hits", afterRead["cache_hits"]+1)
}

func (p pauseHooksCase) overlappingPublishers() {
	const id = 80
	const value = "overlapping-publishers"
	p.insert(id, value)
	client := p.client(45 * time.Second)
	key := p.key(id)
	want := RowBytes(id, value)
	p.read(client, key, want)

	incarnation := p.hooks.incarnation
	pins := p.hooks.pins
	collect := p.hooks.collectKey
	global := p.hooks.collectGlobal
	original := p.relationCounter(incarnation)

	control := p.pauseControl()
	update := fmt.Sprintf("BEGIN; UPDATE %s SET value=value WHERE id=%d; COMMIT", p.table, id)
	first := control.pauseWriter("after_publish", p.barrier, update)
	// A second UPDATE would wait for the first writer's row lock.
	second := control.pauseWriter("after_publish", p.secondBarrier, p.collectStatement(collect, pauseCanonicalKey(id)))
	control.disarm()
	p.equal(p.relationCounter(pins), int64(2))

	first.finish()
	p.blockedPID(p.secondBarrier, second.pid)
	p.equal(p.relationCounter(pins), int64(1))
	before := p.stats()
	p.read(client, key, want)
	afterFirst := p.stats()
	p.readDelta(before, afterFirst, 1)
	p.read(client, key, want)
	p.readDelta(afterFirst, p.stats(), 1)

	ExecSQL(p.t, p.db, "BEGIN; SELECT "+global+"(); SELECT local_cache._forget($1,$2::regclass::oid); COMMIT", p.namespace, p.table)
	p.equal(p.relationCounter(pins), int64(1))
	p.counter(p.stats(), "pending_forget", 1)
	second.finish()
	p.equal(p.relationCounter(pins), int64(0))
	p.equal(p.stats()["pending_forget"], int64(0))

	ExecSQL(p.t, p.db, "SELECT local_cache.detach_table($1::regclass)", p.table)
	ExecSQL(p.t, p.db, "SELECT local_cache.attach_table($1::regclass,true,$2)", p.table, p.namespace)
	if p.relationCounter(incarnation) == original {
		p.t.Fatal("reattached relation retained its old incarnation")
	}
	before = p.stats()
	if got := WaitForMapping(p.t, client, key); !bytes.Equal(got, want) {
		p.t.Fatalf("reattached relation returned %q, want %q", got, want)
	}
	refilled := p.stats()
	p.readDelta(before, refilled, 1)
	p.read(client, key, want)
	p.delta(refilled, p.stats(), map[string]int64{"database_reads": 0})
}

func (p pauseHooksCase) abortAfterPublication() {
	const id = 90
	const value = "abort-after-publication"
	p.insert(id, value)
	client := p.client(45 * time.Second)
	key := p.key(id)
	want := RowBytes(id, value)
	p.read(client, key, want)
	before := p.stats()

	control := p.pauseControl()
	control.arm("after_publish_abort", p.barrier)
	writer := NewConcurrentPGConn(p.t, p.cfg)
	ctx, cancel := context.WithTimeout(context.Background(), 20*time.Second)
	defer cancel()
	statement := fmt.Sprintf("BEGIN; UPDATE %s SET value=value WHERE id=%d; COMMIT", p.table, id)
	_, err := writer.Exec(ctx, statement)
	if err == nil || !strings.Contains(err.Error(), "test abort after dirty publication") {
		p.t.Fatalf("commit should abort after dirty publication, got %v", err)
	}
	control.disarm()
	after := p.stats()
	p.counter(after, "invalidations", before["invalidations"]+1)
	p.equal(after["dirty_entries"], int64(0))
	p.equal(after["global_dirty_writers"], int64(0))

	p.read(client, key, want)
	refilled := p.stats()
	p.readDelta(after, refilled, 1)
	p.read(client, key, want)
	p.delta(refilled, p.stats(), map[string]int64{"database_reads": 0})
}

func (p pauseHooksCase) recreateIncarnation() {
	incarnation := p.hooks.incarnation
	recreate := p.hooks.recreate
	relationOID := func() int64 {
		return QueryInt64(p.t, p.db, "SELECT $1::regclass::oid::bigint", p.table)
	}
	const id = 100
	const value = "old-incarnation-fill"
	p.insert(id, value)
	oid := relationOID()
	old := p.relationCounter(incarnation)

	client := p.client(45 * time.Second)
	key := p.key(id)
	want := RowBytes(id, value)
	p.pausedFill(client, key, "before_store", want, func() {
		if p.relationCounter(recreate) == old {
			p.t.Fatal("recreated relation state retained its old incarnation")
		}
	})
	p.equal(relationOID(), oid)
	before := p.stats()
	p.read(client, key, want)
	refilled := p.stats()
	p.readDelta(before, refilled, 1)
	p.read(client, key, want)
	p.delta(refilled, p.stats(), map[string]int64{"database_reads": 0})
	client.Close()

	const warmID = 101
	const warmValue = "old-warm-entry"
	p.insert(warmID, warmValue)
	key, want = p.key(warmID), RowBytes(warmID, warmValue)
	seed := p.client(45 * time.Second)
	p.read(seed, key, want)
	seed.Close()
	old = p.relationCounter(incarnation)
	if p.relationCounter(recreate) == old {
		p.t.Fatal("recreated warm relation state retained its old incarnation")
	}
	warmClient := p.client(45 * time.Second)
	before = p.stats()
	p.read(warmClient, key, want)
	rejected := p.stats()
	p.readDelta(before, rejected, 1)
	p.delta(before, rejected, map[string]int64{"cache_hits": 0})
	p.read(warmClient, key, want)
	p.delta(rejected, p.stats(), map[string]int64{"database_reads": 0})
}

func (p pauseHooksCase) distinctClients() (*RespConn, *RespConn) {
	p.t.Helper()
	first := p.client(45 * time.Second)
	firstID := p.value(first.Do("CLIENT", "ID"))
	p.equal(firstID.Kind, byte(':'))
	for range 63 {
		candidate := p.client(45 * time.Second)
		id := p.value(candidate.Do("CLIENT", "ID"))
		p.equal(id.Kind, byte(':'))
		if id.Int != firstID.Int {
			return first, candidate
		}
		candidate.Close()
	}
	p.t.Fatalf("could not connect to two distinct RESP workers (only found %d)", firstID.Int)
	return nil, nil
}

func (p pauseHooksCase) reloadTruncated() {
	owner, follower := p.distinctClients()
	key := p.key(1)
	p.read(follower, key, RowBytes(1, "before-truncate"))
	waitMS := GUCInt(p.t, p.db, "pg_local_cache.singleflight_wait_ms")
	followerTimeout := time.Duration(waitMS)*time.Millisecond + 1500*time.Millisecond
	ExecSQL(p.t, p.db, "TRUNCATE TABLE "+p.table)

	control := p.pauseControl()
	locker := p.lockBarrier(p.barrier)
	control.arm("before_store", p.barrier)
	ownerRead := p.startRead(owner, key)
	ownerPID := p.blockedPID(p.barrier, 0)
	before := p.stats()
	started := time.Now()
	followerRead := p.startRead(follower, key)
	result := p.awaitRead(followerRead, followerTimeout)
	if elapsed := time.Since(started); elapsed > followerTimeout {
		p.t.Fatalf("follower took %s, exceeding singleflight wait plus margin (%s)", elapsed, followerTimeout)
	}
	p.checked(result.err)
	p.rows(result.reply, nil)
	after := p.stats()
	p.delta(before, after, map[string]int64{"cache_hits": 0})
	p.counter(after, "singleflight_waiters", before["singleflight_waiters"]+1)
	p.readDelta(before, after, 1)

	if got := QueryString(p.t, p.db, "SELECT pg_cancel_backend($1::integer)::text", ownerPID); got != "true" {
		p.t.Fatalf("pg_cancel_backend(%d) returned %s", ownerPID, got)
	}
	ExecSQL(p.t, locker, "COMMIT")
	result = p.awaitRead(ownerRead, 10*time.Second)
	var respErr *RespError
	if !errors.As(result.err, &respErr) {
		p.t.Fatalf("canceled owner returned %+v, error %v, want a RESP error", result.reply, result.err)
	}
	control.disarm()

	before = p.stats()
	p.read(follower, key, nil)
	after = p.stats()
	p.delta(before, after, map[string]int64{"cache_hits": 0})
	p.readDelta(before, after, 1)
	p.equal(after["loading_entries"], int64(0))
}
