package main

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"strings"
	"time"
)

type writeBenchConfig struct {
	repeats, writeSeconds, mixedSeconds, keySpace, insertStart int
	overhead                                                   []overheadCase
	mixed                                                      []mixedCase
}

type overheadCase struct {
	op, sync, stack string
	clients         int
}

type mixedCase struct {
	stack, distribution, op string
	rate                    *int
}

func loadWriteConfig() (writeBenchConfig, error) {
	var config writeBenchConfig
	for _, setting := range []struct {
		name, fallback string
		target         *int
	}{
		{"REPEATS", "3", &config.repeats},
		{"WRITE_SECONDS", env("SECONDS_PER_RUN", "20"), &config.writeSeconds},
		{"MIXED_SECONDS", "30", &config.mixedSeconds},
		{"KEY_SPACE", "60000", &config.keySpace},
		{"INSERT_START", "100001", &config.insertStart},
	} {
		value, err := envInt(setting.name, setting.fallback)
		if err != nil {
			return config, err
		}
		*setting.target = value
	}
	var err error
	if env("RUN_WRITE_OVERHEAD", "1") != "0" {
		config.overhead, err = overheadCases()
		if err != nil {
			return config, err
		}
	}
	if env("RUN_MIXED", "1") != "0" {
		config.mixed, err = mixedCases()
	}
	return config, err
}

func overheadCases() ([]overheadCase, error) {
	ops := list(env("WRITE_OPS", "update,insert"))
	clients, err := intList("WRITE_CLIENTS", list(env("WRITE_CLIENTS", "8,32,64")))
	if err != nil {
		return nil, err
	}
	syncs := list(env("SYNC_COMMITS", "on,off"))
	stacks := list(env("WRITE_STACKS", "plain,pglc,plain+valkey-del"))
	var cases []overheadCase
	for _, op := range ops {
		for _, count := range clients {
			for _, sync := range syncs {
				for _, stack := range stacks {
					cases = append(cases, overheadCase{op, sync, stack, count})
				}
			}
		}
	}
	if len(cases) == 0 {
		return nil, errors.New("write overhead matrix must contain at least one case")
	}
	return cases, nil
}

func mixedCases() ([]mixedCase, error) {
	stacks := list(env("MIXED_STACKS", "pglc,valkey,sql"))
	distributions := list(env("MIXED_KEY_DISTS", "uniform,zipf"))
	var rates []*int
	for _, value := range list(env("MIXED_RATES", "none,1000,10000,30000,unlimited")) {
		switch strings.ToLower(value) {
		case "none", "0":
			rates = append(rates, nil)
		case "unlimited":
			rates = append(rates, new(int))
		default:
			rate, err := parseInt("MIXED_RATES", value)
			if err != nil {
				return nil, err
			}
			rates = append(rates, &rate)
		}
	}
	var cases []mixedCase
	for _, stack := range stacks {
		for _, distribution := range distributions {
			for _, rate := range rates {
				cases = append(cases, mixedCase{stack, distribution, "update", rate})
			}
		}
	}
	for _, stack := range stacks {
		cases = append(cases, mixedCase{stack, "uniform", "insert", new(int)})
	}
	return cases, nil
}

type writeRunner struct {
	hosts  remoteHosts
	token  string
	dbCPUs int
	config writeBenchConfig
	output *json.Encoder
}

func writeBench(ctx context.Context, args []string) (err error) {
	if len(args) != 1 {
		return errors.New("usage: write OUTPUT.jsonl")
	}
	config, err := loadWriteConfig()
	if err != nil {
		return err
	}
	hosts := loadHosts()
	if err := hosts.parseCPUs(); err != nil {
		return err
	}
	if err := hosts.ensureCheckRows(ctx); err != nil {
		return err
	}
	dbCPUs, err := hosts.hostCPUCount(ctx, hosts.db)
	if err != nil {
		return err
	}
	token, err := hosts.token(ctx)
	if err != nil {
		return err
	}
	defer func() { err = errors.Join(err, hosts.resetAllowedCPUs()) }()
	if err := hosts.setAllowedCPUs(ctx); err != nil {
		return err
	}
	sink, err := openJSONL(args[0])
	if err != nil {
		return err
	}
	defer func() { err = errors.Join(err, sink.Close()) }()

	runner := writeRunner{hosts, token, dbCPUs, config, json.NewEncoder(sink)}
	for repeat := range config.repeats {
		count := len(config.overhead)
		for index := range count {
			offset := repeat * max(1, count/config.repeats)
			if err := runner.runOverhead(ctx, config.overhead[(offset+index)%count], repeat); err != nil {
				return err
			}
		}
	}
	for repeat := range config.repeats {
		for _, candidate := range config.mixed {
			if err := runner.runMixed(ctx, candidate, repeat); err != nil {
				return err
			}
		}
	}
	return nil
}

func (cfg clientConfig) forWrite(op, table, sync string, rate, insertStart int, deleteValkey bool) clientConfig {
	cfg.Mode, cfg.RespPort = "write", 6379
	cfg.Op, cfg.Table, cfg.SyncCommit = op, table, sync
	cfg.Rate, cfg.InsertStart, cfg.ValkeyDel = &rate, insertStart, &deleteValkey
	return cfg
}

func cacheReadConfig(token, stack, distribution string, seconds, keySpace int) (clientConfig, string) {
	table, mode, port := "direct_items", "postgres-any", 6380
	switch stack {
	case "pglc":
		table, mode = "items", "resp-mget"
	case "valkey":
		mode, port = "valkey-aside", 6379
	}
	config := newClientConfig(token, table, seconds, keySpace)
	config.Mode, config.RespPort, config.KeyDist = mode, port, distribution
	return config, table
}

func (h remoteHosts) staleCheck(ctx context.Context, config clientConfig, stack string) (resultRow, error) {
	config.Mode, config.Target, config.Seconds = "stale-check", stack, 1
	return h.runClient(ctx, config, 120)
}

func (w writeRunner) sampleCPU() (resultRow, error) {
	busy, _, err := w.hosts.stopSampling(writeCPULog)
	if err != nil {
		return nil, err
	}
	if len(busy) > 4 {
		busy = busy[2 : len(busy)-1]
	}
	result := resultRow{
		"db_nproc": w.dbCPUs, "server_cpus": w.hosts.serverCPUField(),
		"db_cpu_busy_pct": nil, "db_cpu_cores": nil,
	}
	if len(busy) > 0 {
		pct := median(busy)
		result["db_cpu_busy_pct"] = round(pct, 2)
		result["db_cpu_cores"] = round(pct*float64(w.hosts.serverCores(w.dbCPUs))/100, 3)
	}
	return result, nil
}

func (h remoteHosts) cleanupInsert(table string) error {
	return h.runSQL(context.Background(),
		"DELETE FROM public."+table+" WHERE id > 100000 AND id < 900000000",
		"VACUUM public."+table)
}

func (w writeRunner) runOverhead(ctx context.Context, c overheadCase, repeat int) (err error) {
	table := "items"
	if c.stack == "plain" || c.stack == "plain+valkey-del" {
		table = "direct_items"
	}
	seconds := w.config.writeSeconds
	config := newClientConfig(w.token, table, seconds, 100000)
	config = config.forWrite(c.op, table, c.sync, 0, w.config.insertStart, c.stack == "plain+valkey-del")
	config.Clients = c.clients

	started := unixSeconds()
	client, err := w.hosts.startClient(ctx, config)
	if err != nil {
		return err
	}
	defer client.stop()
	if err := w.hosts.startSampling(ctx, writeCPULog); err != nil {
		return err
	}
	if c.op == "insert" {
		defer func() { err = errors.Join(err, w.hosts.cleanupInsert(table)) }()
	}
	releaseErr := client.release()
	var result resultRow
	if releaseErr == nil {
		result, releaseErr = client.finish(ctx, seconds+120)
	}
	client.stop()
	cpu, sampleErr := w.sampleCPU()
	if err := errors.Join(releaseErr, sampleErr); err != nil {
		return err
	}

	tps := result.number("tx_s")
	row := resultRow{
		"phase": "write-overhead", "repeat": repeat, "op": c.op, "stack": c.stack,
		"table": table, "clients": c.clients, "synchronous_commit": c.sync,
		"seconds": seconds, "started": started,
	}
	row.merge(result)
	row.merge(cpu)
	row["requests_per_server_core"], row["db_cpu_us_per_tx"] = nil, nil
	if result["requests_s"] != nil {
		row["requests_per_server_core"] = w.hosts.requestsPerCore(result.number("requests_s"))
	}
	if cores, ok := cpu["db_cpu_cores"].(float64); ok && tps != 0 {
		row["db_cpu_us_per_tx"] = round(cores*1e6/tps, 2)
	}
	if err := w.output.Encode(row); err != nil {
		return fmt.Errorf("append write overhead result: %w", err)
	}
	fmt.Printf("write %-6s %-15s c=%-2d sync=%-3s %9.0f tx/s p99=%.3fms DB=%v cores us/tx=%v\n",
		c.op, c.stack, c.clients, c.sync, tps, result.latencyNumber("p99_ms"), row["db_cpu_cores"], row["db_cpu_us_per_tx"])
	return nil
}

type cacheCounts struct {
	Hits   *int64 `json:"cache_hits"`
	Misses *int64 `json:"cache_misses"`
}

func (h remoteHosts) cacheStats(ctx context.Context) (cacheCounts, error) {
	var stats cacheCounts
	out, err := h.dbCommand(ctx, "su postgres -c \"psql -qXAt -d pglc_demo -c 'SELECT local_cache.stats()'\"")
	if err != nil {
		return stats, err
	}
	if err := json.Unmarshal([]byte(out), &stats); err != nil {
		return stats, fmt.Errorf("decode cache stats: %w", err)
	}
	if stats.Hits == nil || stats.Misses == nil {
		return stats, errors.New("local_cache.stats() lacks cache_hits/cache_misses")
	}
	return stats, nil
}

type mixedResult struct {
	reader, writer, cpu resultRow
	hits, misses        any
	hitRatio            any
}

func (w writeRunner) measureMixed(ctx context.Context, c mixedCase, readerConfig clientConfig, table string) (m mixedResult, err error) {
	seconds := readerConfig.Seconds
	var writer *benchClient
	if c.rate != nil {
		config := newClientConfig(w.token, table, seconds+6, w.config.keySpace)
		config = config.forWrite(c.op, table, "off", *c.rate, w.config.insertStart, c.stack == "valkey")
		writer, err = w.hosts.startClient(ctx, config)
		if err != nil {
			return m, err
		}
		defer writer.stop()
	}

	reader, err := w.hosts.startClient(ctx, readerConfig)
	if err != nil {
		return m, err
	}
	defer reader.stop()
	var before cacheCounts
	if c.stack == "pglc" {
		before, err = w.hosts.cacheStats(ctx)
		if err != nil {
			return m, err
		}
	}
	if err := w.hosts.startSampling(ctx, writeCPULog); err != nil {
		return m, err
	}
	if writer != nil && c.op == "insert" {
		defer func() {
			if err != nil {
				err = errors.Join(err, w.hosts.cleanupInsert(table))
			}
		}()
	}
	defer func() {
		reader.stop()
		if writer != nil {
			writer.stop()
		}
		var sampleErr error
		m.cpu, sampleErr = w.sampleCPU()
		err = errors.Join(err, sampleErr)
	}()

	if writer != nil {
		if err := writer.release(); err != nil {
			return m, err
		}
		if err := pause(ctx, 3*time.Second); err != nil {
			return m, err
		}
	}
	if err := reader.release(); err != nil {
		return m, err
	}
	m.reader, err = reader.finish(ctx, seconds+90)
	if err != nil {
		return m, err
	}
	switch c.stack {
	case "pglc":
		after, err := w.hosts.cacheStats(ctx)
		if err != nil {
			return m, err
		}
		hits, misses := *after.Hits-*before.Hits, *after.Misses-*before.Misses
		m.hits, m.misses = hits, misses
		m.hitRatio = float64(hits) / float64(max(hits+misses, 1))
	case "valkey":
		hits, misses := m.reader.number("cache_hits"), m.reader.number("cache_misses")
		m.hits, m.misses = m.reader["cache_hits"], m.reader["cache_misses"]
		m.hitRatio = hits / max(hits+misses, 1)
	}
	if writer != nil {
		m.writer, err = writer.finish(ctx, seconds+6+90)
	}
	return m, err
}

func (w writeRunner) runMixed(ctx context.Context, c mixedCase, repeat int) (err error) {
	if c.stack == "valkey" {
		if err := w.hosts.flushValkey(ctx, w.token); err != nil {
			return err
		}
	}
	seconds := w.config.mixedSeconds
	reader, table := cacheReadConfig(w.token, c.stack, c.distribution, seconds, w.config.keySpace)
	warmup := reader
	warmup.Seconds = 10
	if _, err := w.hosts.runClient(ctx, warmup, 120); err != nil {
		return fmt.Errorf("warm up %s: %w", c.stack, err)
	}
	measured, err := w.measureMixed(ctx, c, reader, table)
	if err != nil {
		return err
	}

	if c.op == "insert" {
		defer func() { err = errors.Join(err, w.hosts.cleanupInsert(table)) }()
	}
	var stale resultRow
	if c.stack == "pglc" || c.stack == "valkey" {
		reader.KeyDist = "uniform"
		stale, err = w.hosts.staleCheck(ctx, reader, c.stack)
		if err != nil {
			return err
		}
	}
	read := measured.reader
	row := resultRow{
		"phase": "mixed", "repeat": repeat, "stack": c.stack, "op": c.op,
		"key_dist": c.distribution, "key_space": w.config.keySpace, "read_clients": 64,
		"read_batch": 1, "seconds": seconds, "writer_rate": "none", "writer_clients": 0,
		"synchronous_commit": nil, "read": read, "read_requests_s": read["requests_s"],
		"requests_per_server_core": w.hosts.requestsPerCore(read.number("requests_s")),
		"read_p50_ms":              read.latency("p50_ms"), "read_p99_ms": read.latency("p99_ms"),
		"cache_hits": measured.hits, "cache_misses": measured.misses, "hit_ratio": measured.hitRatio,
		"writer": measured.writer, "writer_tps": float64(0), "writer_p99_ms": nil, "writer_errors": 0,
		"stale_check": stale, "client_cpu_cores": read["client_cpu_cores"],
		"reader_client_cpu_cores": read["client_cpu_cores"], "writer_client_cpu_cores": nil,
	}
	if writer := measured.writer; writer != nil {
		readSeconds, writeSeconds := read.number("seconds"), writer.number("seconds")
		combinedCPU := (read.number("client_cpu_cores")*readSeconds +
			writer.number("client_cpu_cores")*writeSeconds) / max(writeSeconds, readSeconds+3)
		row.merge(resultRow{
			"writer_rate": *c.rate, "writer_clients": 64, "synchronous_commit": "off",
			"writer_tps": writer.number("tx_s"), "writer_p99_ms": writer.latency("p99_ms"),
			"writer_errors": writer["errors"], "client_cpu_cores": combinedCPU,
			"writer_client_cpu_cores": writer["client_cpu_cores"],
		})
		if *c.rate == 0 {
			row["writer_rate"] = "unlimited"
		}
	}
	row.merge(measured.cpu)
	if err := w.output.Encode(row); err != nil {
		return fmt.Errorf("append mixed result: %w", err)
	}
	staleCount := any("n/a")
	if stale != nil {
		staleCount = stale["stale"]
	}
	fmt.Printf("mixed %-6s %-6s %-7s rate=%9v read=%9.0f/s p99=%.3fms hit=%v write=%.0f/s write_p99=%vms DB=%v stale=%v\n",
		c.stack, c.op, c.distribution, row["writer_rate"], read.number("requests_s"),
		read.latencyNumber("p99_ms"), row["hit_ratio"], row["writer_tps"],
		row["writer_p99_ms"], row["db_cpu_cores"], staleCount)
	return nil
}
