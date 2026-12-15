package integration

import (
	"context"
	cryptorand "crypto/rand"
	"encoding/json"
	"errors"
	"fmt"
	"math"
	"math/rand"
	"os"
	"strconv"
	"strings"
	"sync"
	"testing"
	"time"

	"github.com/jackc/pgx/v5"
)

const (
	stressRollbackMarker = 1_000_000_000
	stressSQLTimeout     = 8 * time.Second
	stressBatch          = 16
	stressTerminalKeys   = 256
)

type stressMetrics struct {
	hits, evictions, starts, capacity int64
}

func stressReadMetrics(ctx context.Context, db *pgx.Conn) (stressMetrics, error) {
	var metrics stressMetrics
	ctx, cancel := context.WithTimeout(ctx, stressSQLTimeout)
	defer cancel()
	err := db.QueryRow(ctx, `SELECT cache_hits_total, evictions_total, worker_starts_total, cache_capacity
		FROM local_cache.metrics()`).Scan(&metrics.hits, &metrics.evictions, &metrics.starts, &metrics.capacity)
	return metrics, err
}

type stressRows struct {
	sync.RWMutex
	table     string
	committed []int64
	keys      []string
	pad       string
}

type stressRead struct {
	ids         []int
	floors      []int64
	previous    []int64
	exactReason string
}

func (rows *stressRows) snapshot(ids []int) []int64 {
	rows.RLock()
	defer rows.RUnlock()
	floors := make([]int64, len(ids))
	for i, id := range ids {
		floors[i] = rows.committed[id]
	}
	return floors
}

func (rows *stressRows) validate(reply RespValue, check stressRead) error {
	if reply.Kind != '*' || reply.IsNull || len(reply.Array) != len(check.ids) {
		return fmt.Errorf("MGET for %v expected %d rows, got %+v", check.ids, len(check.ids), reply)
	}
	for i, id := range check.ids {
		row := reply.Array[i]
		var value struct {
			ID      int    `json:"id"`
			Version *int64 `json:"version"`
			Pad     string `json:"pad"`
		}
		if row.Kind != '$' || row.IsNull || json.Unmarshal(row.Bytes, &value) != nil ||
			value.ID != id || value.Version == nil || value.Pad != rows.pad {
			return fmt.Errorf("key %s returned an invalid row: %+v", rows.keys[id], row)
		}
		version := *value.Version
		var floor int64
		if check.floors != nil {
			floor = check.floors[i]
		}
		switch {
		case version >= stressRollbackMarker:
			return fmt.Errorf("key %s exposed rolled-back version %d", rows.keys[id], version)
		case version < floor:
			return fmt.Errorf("key %s returned stale version %d below committed floor %d", rows.keys[id], version, floor)
		case check.previous != nil && version < check.previous[id]:
			return fmt.Errorf("key %s regressed from version %d to %d", rows.keys[id], check.previous[id], version)
		case check.exactReason != "" && version != floor:
			return fmt.Errorf("key %s: %s: got version %d, want %d", rows.keys[id], check.exactReason, version, floor)
		}
		if check.previous != nil {
			check.previous[id] = version
		}
	}
	return nil
}

func (rows *stressRows) read(client *RespConn, check stressRead) error {
	keys := make([]string, len(check.ids))
	for i, id := range check.ids {
		keys[i] = rows.keys[id]
	}
	reply, err := client.MGet(keys...)
	if err != nil {
		return fmt.Errorf("MGET for %v: %w", check.ids, err)
	}
	return rows.validate(reply, check)
}

func stressRange(first, end int) []int {
	ids := make([]int, end-first)
	for i := range ids {
		ids[i] = first + i
	}
	return ids
}

func stressEnvInt(t *testing.T, name string, fallback string) int {
	t.Helper()
	value, err := strconv.Atoi(envOr(name, fallback))
	if err != nil {
		t.Fatalf("%s: %v", name, err)
	}
	return value
}

func stressCheck(t *testing.T, err error) {
	t.Helper()
	if err != nil {
		t.Fatal(err)
	}
}

func TestStress(t *testing.T) {
	cfg := ConfigFromEnv()
	keys := stressEnvInt(t, "PGLC_STRESS_KEYS", "2048")
	writers := stressEnvInt(t, "PGLC_STRESS_WRITERS", "4")
	readers := stressEnvInt(t, "PGLC_STRESS_READERS", "4")
	seconds, err := strconv.ParseFloat(envOr("PGLC_STRESS_SECONDS", "30"), 64)
	duration := time.Duration(seconds * float64(time.Second))
	padBytes := stressEnvInt(t, "PGLC_STRESS_PAD_BYTES", "32")
	if keys < 2 || writers < 1 || readers < 1 {
		t.Fatal("stress needs at least two keys, one writer and one reader")
	}
	if err != nil || math.IsNaN(seconds) || duration <= 0 || padBytes < 1 || padBytes > 1024 {
		t.Fatal("stress duration or pad size is out of range")
	}

	db := ConnectPG(t, cfg)
	ExecSQL(t, db, "CREATE EXTENSION IF NOT EXISTS pg_local_cache")
	table := fmt.Sprintf("public.pglc_stress_%d", os.Getpid())
	role := QuoteIdent(GUCStr(t, db, "pg_local_cache.role"))
	ExecSQL(t, db, "CREATE TABLE "+table+" (id bigint PRIMARY KEY, version bigint NOT NULL, pad text NOT NULL)")
	t.Cleanup(func() { ExecSQL(t, db, "DROP TABLE "+table) })
	ExecSQL(t, db, "GRANT USAGE ON SCHEMA public TO "+role)
	ExecSQL(t, db, "GRANT SELECT ON "+table+" TO "+role)
	rows := &stressRows{table: table, committed: make([]int64, keys+1), keys: make([]string, keys+1), pad: strings.Repeat("x", padBytes)}
	mapping := db.Config().Database + "." + table
	for id := 1; id <= keys; id++ {
		rows.keys[id] = CrudKey(mapping, id)
	}
	ExecSQL(t, db, "INSERT INTO "+table+" SELECT i, 0, $1 FROM generate_series(1, $2::integer) AS i", rows.pad, keys)
	ExecSQL(t, db, "SELECT local_cache.attach_table($1::regclass)", table)
	t.Cleanup(func() { ExecSQL(t, db, "SELECT local_cache.detach_table($1::regclass)", table) })
	namespace := QueryString(t, db, "SELECT namespace FROM local_cache.mapping WHERE relation = $1::regclass", table)
	if namespace == "" {
		t.Fatalf("mapping for %s was not created", table)
	}

	readMetrics := func() stressMetrics {
		t.Helper()
		metrics, err := stressReadMetrics(context.Background(), db)
		stressCheck(t, err)
		return metrics
	}
	capacity := readMetrics().capacity
	if int64(keys) <= capacity || capacity < stressTerminalKeys {
		t.Fatalf("stress requires %d <= cache capacity < %d keys, got capacity %d", stressTerminalKeys, keys, capacity)
	}
	hot := stressRange(1, stressBatch+1)
	client := OpenRESP(t, cfg)
	initial := RespValue{Kind: '*', Array: []RespValue{{Kind: '$', Bytes: WaitForMapping(t, client, rows.keys[1])}}}
	stressCheck(t, rows.validate(initial, stressRead{ids: []int{1}, exactReason: "initial version is incorrect"}))
	waitUntil(t, "local_cache.health() ready", 15*time.Second, func() bool {
		return ReadHealth(t, db)["ready"] == true
	})
	baseline := readMetrics()
	stressCheck(t, rows.read(client, stressRead{ids: hot}))
	hotBefore := readMetrics().hits
	for range 12 {
		stressCheck(t, rows.read(client, stressRead{ids: hot}))
	}
	if readMetrics().hits <= hotBefore {
		t.Fatal("hot-set phase did not increase cache hits")
	}
	evictionBefore := readMetrics().evictions
	for start := 1; start <= keys; start += stressBatch {
		stressCheck(t, rows.read(client, stressRead{ids: stressRange(start, min(start+stressBatch, keys+1))}))
	}
	if readMetrics().evictions <= evictionBefore {
		t.Fatal("full-keyspace phase did not increase evictions")
	}
	client.Close()

	writerDBs := make([]*pgx.Conn, writers)
	for i := range writerDBs {
		writerDBs[i] = NewConcurrentPGConn(t, cfg)
		if QueryInt64(t, writerDBs[i], "SELECT 1") != 1 {
			t.Fatal("writer session did not start cleanly")
		}
	}
	eventDB := NewConcurrentPGConn(t, cfg)
	restore := func() {
		ExecSQL(t, db, "ALTER SYSTEM RESET pg_local_cache.enabled")
		ExecSQL(t, db, "SELECT pg_reload_conf()")
		stressCheck(t, stressWaitEnabled(db, "true", 15*time.Second))
	}

	stopped := make(chan struct{})
	var abort sync.Once
	launch := func(group *stressGroup, name string, work func(<-chan struct{}) error) {
		group.Add(1)
		go func() {
			defer group.Done()
			if err := work(group.stop); err != nil {
				t.Errorf("%s: %v", name, err)
				abort.Do(func() { close(stopped) })
			}
		}()
	}

	writerGroup := stressGroup{stop: make(chan struct{})}
	readerGroup := stressGroup{stop: make(chan struct{})}
	eventGroup := stressGroup{stop: make(chan struct{})}
	garbageGroup := stressGroup{stop: make(chan struct{})}
	writerCounts := make([]stressWriteCount, writers)
	readCounts := make([]int, readers)
	var events stressEventCount
	var garbage int
	started := time.Now()

	for i, writerDB := range writerDBs {
		launch(&writerGroup, fmt.Sprintf("writer-%d", i), func(stop <-chan struct{}) error {
			return rows.write(stressWriter{stop: stop, db: writerDB, index: i, count: &writerCounts[i]})
		})
	}
	for i := range readCounts {
		launch(&readerGroup, fmt.Sprintf("reader-%d", i), func(stop <-chan struct{}) error {
			reader, err := stressDial(cfg)
			if err != nil {
				return err
			}
			defer reader.Close()
			rng := rand.New(rand.NewSource(0xB0B + int64(i)))
			previous := make([]int64, keys+1)
			for !stressStopped(stop) {
				ids := make([]int, 1+rng.Intn(stressBatch))
				for j := range ids {
					ids[j] = 1 + rng.Intn(keys)
				}
				if err := rows.read(reader, stressRead{ids: ids, floors: rows.snapshot(ids), previous: previous}); err != nil {
					return err
				}
				readCounts[i]++
			}
			return nil
		})
	}
	launch(&eventGroup, "event-worker", func(stop <-chan struct{}) error {
		toggleAt := started.Add(max(time.Second, min(3*time.Second, duration/5)))
		return rows.runEvents(stressEvents{stop: stop, db: eventDB, cfg: cfg, namespace: namespace, hot: hot, toggleAt: toggleAt, count: &events})
	})
	fixtures := stressGarbageFixtures(db.Config().Database, table)
	launch(&garbageGroup, "garbage-worker", func(stop <-chan struct{}) error {
		var err error
		garbage, err = stressGarbage(cfg, fixtures, stop)
		return err
	})

	timer := time.NewTimer(duration)
	select {
	case <-timer.C:
	case <-stopped:
		timer.Stop()
	}
	// Drain configuration-changing work while the writer and reader load is active.
	for _, group := range []*stressGroup{&eventGroup, &writerGroup, &readerGroup, &garbageGroup} {
		close(group.stop)
		group.Wait()
	}
	restore()
	if t.Failed() {
		return
	}

	stressTerminal(t, db, rows, cfg)
	final := readMetrics()
	var commits, rollbacks, reads int
	for _, count := range writerCounts {
		commits += count.commits
		rollbacks += count.rollbacks
	}
	for _, count := range readCounts {
		reads += count
		if count < max(5, int(duration/(2*time.Second))) {
			t.Fatalf("readers completed too few MGETs: %v", readCounts)
		}
	}
	if commits == 0 || rollbacks == 0 || events.invalidations == 0 || events.toggles != 1 || garbage < 2*len(fixtures) {
		t.Fatalf("stress phase lacked completed work: commits=%d rollbacks=%d invalidations=%d toggles=%d garbage=%d",
			commits, rollbacks, events.invalidations, events.toggles, garbage)
	}
	if final.hits <= baseline.hits || final.evictions <= baseline.evictions {
		t.Fatalf("cache hits or evictions did not increase: %+v → %+v", baseline, final)
	}
	if final.starts != baseline.starts {
		t.Fatalf("RESP worker restarted: %d → %d", baseline.starts, final.starts)
	}
	if health := ReadHealth(t, db); health["ready"] != true {
		t.Fatalf("health() is not ready: %v", health)
	}
	t.Logf("stress ok: seconds=%g keys=%d writers=%d readers=%d commits=%d rollbacks=%d reads=%d invalidations=%d garbage=%d cache_hits+=%d evictions+=%d",
		seconds, keys, writers, readers, commits, rollbacks, reads, events.invalidations, garbage, final.hits-baseline.hits, final.evictions-baseline.evictions)
}

type stressGroup struct {
	sync.WaitGroup
	stop chan struct{}
}

func stressStopped(stop <-chan struct{}) bool {
	select {
	case <-stop:
		return true
	default:
		return false
	}
}

func stressDial(cfg Config) (*RespConn, error) {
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
	return client, nil
}

type stressWriteCount struct {
	commits, rollbacks int
}

type stressWriter struct {
	stop  <-chan struct{}
	db    *pgx.Conn
	index int
	count *stressWriteCount
}

func (rows *stressRows) write(writer stressWriter) error {
	rng := rand.New(rand.NewSource(0xA11CE + int64(writer.index)))
	for !stressStopped(writer.stop) {
		id := 1 + rng.Intn(len(rows.keys)-1)
		ctx, cancel := context.WithTimeout(context.Background(), stressSQLTimeout)
		if rng.Float64() < 0.8 {
			var version int64
			err := writer.db.QueryRow(ctx, "UPDATE "+rows.table+" SET version = version + 1 WHERE id = $1 RETURNING version", id).Scan(&version)
			cancel()
			if err != nil {
				return err
			}
			if version >= stressRollbackMarker {
				return fmt.Errorf("key %d committed version %d reached rollback marker", id, version)
			}
			// Publish only after the standalone UPDATE is committed. A later
			// commit may have published its version first on another connection.
			rows.Lock()
			rows.committed[id] = max(rows.committed[id], version)
			rows.Unlock()
			writer.count.commits++
			continue
		}
		err := rows.rollback(ctx, writer.db, id)
		cancel()
		if err != nil {
			return err
		}
		writer.count.rollbacks++
	}
	return nil
}

func (rows *stressRows) rollback(ctx context.Context, db *pgx.Conn, id int) error {
	tx, err := db.Begin(ctx)
	if err != nil {
		return err
	}
	var version int64
	err = tx.QueryRow(ctx, "UPDATE "+rows.table+" SET version = version + $1 WHERE id = $2 RETURNING version", stressRollbackMarker, id).Scan(&version)
	if err := errors.Join(err, tx.Rollback(ctx)); err != nil {
		return err
	}
	if version < stressRollbackMarker {
		return fmt.Errorf("key %d rollback marker was not applied, got version %d", id, version)
	}
	return nil
}

type stressEventCount struct {
	invalidations, toggles int
}

type stressEvents struct {
	stop      <-chan struct{}
	db        *pgx.Conn
	cfg       Config
	namespace string
	hot       []int
	toggleAt  time.Time
	count     *stressEventCount
}

func (rows *stressRows) runEvents(event stressEvents) error {
	nextInvalidation := time.Now().Add(time.Second)
	ticker := time.NewTicker(100 * time.Millisecond)
	defer ticker.Stop()
	for {
		select {
		case <-event.stop:
			return nil
		case <-ticker.C:
		}
		now := time.Now()
		if !now.Before(nextInvalidation) {
			ctx, cancel := context.WithTimeout(context.Background(), stressSQLTimeout)
			_, err := event.db.Exec(ctx, "SELECT local_cache.invalidate($1)", event.namespace)
			cancel()
			if err != nil {
				return err
			}
			event.count.invalidations++
			nextInvalidation = now.Add(2 * time.Second)
		}
		if event.count.toggles == 0 && !now.Before(event.toggleAt) {
			if err := rows.toggleCache(event); err != nil {
				return err
			}
			event.count.toggles++
		}
	}
}

func stressWaitEnabled(db *pgx.Conn, want string, timeout time.Duration) error {
	ctx, cancel := context.WithTimeout(context.Background(), timeout)
	defer cancel()
	ticker := time.NewTicker(100 * time.Millisecond)
	defer ticker.Stop()
	for {
		var enabled *string
		if err := db.QueryRow(ctx, "SELECT local_cache.health()->>'cache_enabled'").Scan(&enabled); err != nil {
			return err
		}
		if enabled != nil && *enabled == want {
			return nil
		}
		select {
		case <-ctx.Done():
			return fmt.Errorf("pg_local_cache.enabled=%s did not become visible: %w", want, ctx.Err())
		case <-ticker.C:
		}
	}
}

func stressSetEnabled(db *pgx.Conn, value string) error {
	ctx, cancel := context.WithTimeout(context.Background(), stressSQLTimeout)
	defer cancel()
	if _, err := db.Exec(ctx, "ALTER SYSTEM SET pg_local_cache.enabled = "+QuoteLiteral(value)); err != nil {
		return err
	}
	if _, err := db.Exec(ctx, "SELECT pg_reload_conf()"); err != nil {
		return err
	}
	return stressWaitEnabled(db, value, 6*time.Second)
}

func (rows *stressRows) toggleCache(event stressEvents) error {
	client, err := stressDial(event.cfg)
	if err != nil {
		return err
	}
	defer client.Close()
	readHot := func() error {
		return rows.read(client, stressRead{ids: event.hot, floors: rows.snapshot(event.hot)})
	}
	// Use the same RESP worker for the entire off/on proof.
	for range 2 {
		if err := readHot(); err != nil {
			return err
		}
	}
	if err := stressSetEnabled(event.db, "false"); err != nil {
		return err
	}
	quietSince := time.Now()
	quietHits, err := stressReadMetrics(context.Background(), event.db)
	if err != nil {
		return err
	}
	completedReads := 0
	quiet := false
	for deadline := quietSince.Add(15 * time.Second); time.Now().Before(deadline); {
		if err := readHot(); err != nil {
			return err
		}
		completedReads++
		current, err := stressReadMetrics(context.Background(), event.db)
		if err != nil {
			return err
		}
		now := time.Now()
		if current.hits != quietHits.hits {
			quietHits, quietSince, completedReads = current, now, 0
			continue
		}
		if completedReads >= 200 && now.Sub(quietSince) >= time.Second {
			quiet = true
			break
		}
	}
	if !quiet {
		return fmt.Errorf("cache hits did not stay flat for 1s and 200 RESP reads while disabled")
	}
	if err := stressSetEnabled(event.db, "true"); err != nil {
		return err
	}
	deadline := time.Now().Add(15 * time.Second)
	before, err := stressReadMetrics(context.Background(), event.db)
	if err != nil {
		return err
	}
	for time.Now().Before(deadline) {
		if err := readHot(); err != nil {
			return err
		}
		current, err := stressReadMetrics(context.Background(), event.db)
		if err != nil {
			return err
		}
		if current.hits > before.hits {
			return nil
		}
		before = current
	}
	return fmt.Errorf("cache hits did not resume after enabling the cache")
}

func stressGarbageFixtures(database, table string) [][]byte {
	prefix := "CRUD:" + database + "." + table + ":"
	return [][]byte{
		[]byte("\x00\x9f\x05\x11\xfe\r\n"),
		[]byte("*999999999\r\n"),
		[]byte("*-2\r\n"),
		[]byte("*x\r\n"),
		[]byte("*1\r\n$1048577\r\n"),
		encodeCommand("MGET", prefix+"{broken"),
		encodeCommand("MGET", "CRUD:"+database+`.public.no_such_table:{"id":"1"}`),
		encodeCommand("MGET", CrudKey("other_database."+table, 1)),
		encodeCommand("MGET", prefix+`{"id":`+strings.Repeat("[", 100)+"0"+strings.Repeat("]", 100)+"}"),
		encodeCommand("MGET", prefix+`{"id":null}`),
		encodeCommand("MGET", prefix+"{\xff}"),
	}
}

func stressGarbage(cfg Config, fixtures [][]byte, stop <-chan struct{}) (int, error) {
	for i := 0; ; i++ {
		if i >= 2*len(fixtures) && stressStopped(stop) {
			return i, nil
		}
		// The odd fixture count and alternating connections give every payload
		// one authenticated and one unauthenticated attempt in two passes.
		connection := cfg
		if i%2 != 0 {
			connection.AuthToken = ""
		}
		client, err := stressDial(connection)
		if err != nil {
			return i, err
		}
		payload := fixtures[i%len(fixtures)]
		if i%len(fixtures) == 0 {
			payload = stressRandomNoise()
		}
		if err := client.SendRaw(payload); err == nil {
			if err := client.SetDeadline(100 * time.Millisecond); err != nil {
				client.Close()
				return i, err
			}
			// Rejection may arrive as a reply or by closing the socket.
			var discard [1024]byte
			_, _ = client.conn.Read(discard[:])
		}
		client.Close()
		select {
		case <-stop:
		case <-time.After(50 * time.Millisecond):
		}
	}
}

func stressRandomNoise() []byte {
	var lenBuf [1]byte
	_, _ = cryptorand.Read(lenBuf[:])
	payload := make([]byte, 1+int(lenBuf[0])%64)
	_, _ = cryptorand.Read(payload)
	return payload
}

func stressTerminal(t *testing.T, db *pgx.Conn, rows *stressRows, cfg Config) {
	t.Helper()
	updated := stressSQLRows(t, db, "UPDATE "+rows.table+" SET version = version + 1 WHERE id <= 256 RETURNING id, version")
	if len(updated) != stressTerminalKeys {
		t.Fatalf("terminal update returned %d rows, want %d", len(updated), stressTerminalKeys)
	}
	for id := 1; id <= stressTerminalKeys; id++ {
		if _, ok := updated[id]; !ok {
			t.Fatalf("terminal update missed row %d", id)
		}
	}

	hotSQL := stressSQLRows(t, db, "SELECT id, version FROM "+rows.table+" WHERE id <= 256")
	client := OpenRESP(t, cfg)
	hot := stressScanCheck{versions: hotSQL, n: stressTerminalKeys, reason: "terminal hot read differs from stopped-writer SQL state"}
	for range 2 {
		rows.scan(t, client, hot)
	}
	client.Close()

	latest := stressSQLRows(t, db, "SELECT id, version FROM "+rows.table)
	final := OpenRESP(t, cfg)
	rows.scan(t, final, stressScanCheck{versions: latest, n: len(rows.keys) - 1, reason: "final RESP scan differs from stopped-writer SQL state"})
	final.Close()
}

func stressSQLRows(t *testing.T, db *pgx.Conn, sql string) map[int]int64 {
	t.Helper()
	ctx, cancel := context.WithTimeout(context.Background(), 15*time.Second)
	defer cancel()
	result, err := db.Query(ctx, sql)
	stressCheck(t, err)
	defer result.Close()
	versions := make(map[int]int64)
	for result.Next() {
		var id int
		var version int64
		stressCheck(t, result.Scan(&id, &version))
		versions[id] = version
	}
	stressCheck(t, result.Err())
	return versions
}

type stressScanCheck struct {
	versions map[int]int64
	n        int
	reason   string
}

func (rows *stressRows) scan(t *testing.T, client *RespConn, check stressScanCheck) {
	t.Helper()
	if len(check.versions) != check.n {
		t.Fatalf("SQL scan returned %d rows, want %d", len(check.versions), check.n)
	}
	for start := 1; start <= check.n; start += stressBatch {
		ids := stressRange(start, min(start+stressBatch, check.n+1))
		versions := make([]int64, len(ids))
		for i, id := range ids {
			version, ok := check.versions[id]
			if !ok {
				t.Fatalf("SQL scan missed row %d", id)
			}
			versions[i] = version
		}
		stressCheck(t, rows.read(client, stressRead{ids: ids, floors: versions, exactReason: check.reason}))
	}
}
