package main

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"os/exec"
	"slices"
	"strings"
	"time"
)

type readPath struct {
	mode string
	port int
}

var readPaths = map[string]readPath{
	"postgres-any":   {"postgres-any", 6380},
	"pg_local_cache": {"resp-mget", 6380},
	"valkey":         {"resp-mget", 6379},
}

type readMatrix struct {
	modes                       []string
	batches, clients, keySpaces []int
	seconds, repeats            int
}

func readRunMatrix() (readMatrix, error) {
	m := readMatrix{modes: list(env("MODES", "postgres-any,pg_local_cache,valkey"))}
	if len(m.modes) == 0 {
		return m, errors.New("MODES must contain at least one mode")
	}
	var unknown []string
	for _, mode := range m.modes {
		if _, ok := readPaths[mode]; !ok {
			unknown = append(unknown, mode)
		}
	}
	if len(unknown) > 0 {
		slices.Sort(unknown)
		return m, fmt.Errorf("unknown MODES: %s", strings.Join(slices.Compact(unknown), ", "))
	}
	var err error
	if m.seconds, err = envInt("SECONDS_PER_RUN", "20"); err != nil {
		return m, err
	}
	if m.repeats, err = envInt("REPEATS", "3"); err != nil {
		return m, err
	}
	for _, setting := range []struct {
		name, fallback string
		target         *[]int
	}{
		{"BATCHES", "1,16,64", &m.batches},
		{"CLIENTS", "16,64,256", &m.clients},
		{"KEY_SPACES", "0,100000", &m.keySpaces},
	} {
		*setting.target, err = intList(setting.name, strings.Split(env(setting.name, setting.fallback), ","))
		if err != nil {
			return m, err
		}
	}
	return m, nil
}

type readCase struct {
	mode                              string
	batch, clients, keySpace, seconds int
}

func (m readMatrix) cases() []readCase {
	var cases []readCase
	for _, keySpace := range m.keySpaces {
		for _, batch := range m.batches {
			for _, clients := range m.clients {
				for _, mode := range m.modes {
					cases = append(cases, readCase{mode, batch, clients, keySpace, m.seconds})
				}
			}
		}
	}
	return cases
}

func runBench(ctx context.Context, args []string) (err error) {
	if len(args) != 1 {
		return errors.New("usage: run OUTPUT.jsonl")
	}
	matrix, err := readRunMatrix()
	if err != nil {
		return err
	}
	hosts := loadHosts()
	if err := hosts.parseCPUs(); err != nil {
		return err
	}
	dbCPUs, err := hosts.hostCPUCount(ctx, hosts.db)
	if err != nil {
		return err
	}
	loadCPUs, err := hosts.hostCPUCount(ctx, hosts.load)
	if err != nil {
		return err
	}
	hosts.netIF, err = hosts.networkInterface(ctx)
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

	output := json.NewEncoder(sink)
	cases := matrix.cases()
	for repeat := range matrix.repeats {
		for index, candidate := range cases {
			row, err := candidate.runWithRetries(ctx, hosts, token, dbCPUs)
			if err != nil {
				return err
			}
			row["repeat"], row["client_nproc"] = repeat, loadCPUs
			if err := output.Encode(row); err != nil {
				return fmt.Errorf("append read result: %w", err)
			}
			fmt.Printf("[%d/%d] %-14s ks=%-6d b=%-2d c=%-3d %10.0f req/s p99=%.3fms client=%.2f server=%v tx=%vkB/s\n",
				repeat*len(cases)+index+1, len(cases)*matrix.repeats, candidate.mode,
				candidate.keySpace, candidate.batch, candidate.clients, row.number("requests_s"),
				row.latencyNumber("p99_ms"), row.number("client_cpu_cores"), row["server_cpu_cores"], row["server_tx_kBps"])
		}
	}
	return nil
}

func openJSONL(path string) (*os.File, error) {
	file, err := os.OpenFile(path, os.O_APPEND|os.O_CREATE|os.O_WRONLY, 0666)
	if err != nil {
		return nil, fmt.Errorf("open benchmark output: %w", err)
	}
	return file, nil
}

func (c readCase) runWithRetries(ctx context.Context, hosts remoteHosts, token string, dbCPUs int) (resultRow, error) {
	var lastErr error
	for attempt := range 3 {
		row, err := c.run(ctx, hosts, token, dbCPUs)
		if err == nil {
			return row, nil
		}
		var exit *exec.ExitError
		if !errors.As(err, &exit) || ctx.Err() != nil {
			return nil, err
		}
		lastErr = err
		fmt.Fprintf(os.Stderr, "retry %s b=%d c=%d: %v\n", c.mode, c.batch, c.clients, err)
		if attempt < 2 {
			if err := pause(ctx, 5*time.Second); err != nil {
				return nil, err
			}
		}
	}
	return nil, fmt.Errorf("failed: %s b=%d c=%d ks=%d: %w", c.mode, c.batch, c.clients, c.keySpace, lastErr)
}

func pause(ctx context.Context, duration time.Duration) error {
	timer := time.NewTimer(duration)
	defer timer.Stop()
	select {
	case <-timer.C:
		return nil
	case <-ctx.Done():
		return ctx.Err()
	}
}

func (c readCase) run(ctx context.Context, hosts remoteHosts, token string, dbCPUs int) (resultRow, error) {
	path := readPaths[c.mode]
	config := clientConfig{
		Clients: c.clients, Batch: c.batch, Seconds: c.seconds, Mode: path.mode,
		AnySQL: fmt.Sprintf(anySQL, "items"), Port: 5432, RespPort: path.port,
		Token: token, KeySpace: c.keySpace,
	}
	input, err := json.Marshal(config)
	if err != nil {
		return nil, fmt.Errorf("encode read client configuration: %w", err)
	}
	if err := hosts.startSampling(ctx, readCPULog); err != nil {
		return nil, err
	}
	started := unixSeconds()
	out, clientErr := hosts.ssh(ctx, hosts.load, hosts.clientCommand(),
		append(input, "\ngo\n\n"...), time.Duration(c.seconds*6+120)*time.Second)
	busy, network, sampleErr := hosts.stopSampling(readCPULog)
	if err := errors.Join(clientErr, sampleErr); err != nil {
		return nil, err
	}
	result, err := parseClientResult(out)
	if err != nil {
		return nil, err
	}
	row := resultRow{
		"mode": c.mode, "batch": c.batch, "clients": c.clients, "key_space": c.keySpace,
		"seconds": c.seconds, "started": started,
	}
	row.merge(result)
	row.merge(resultRow{
		"db_nproc": dbCPUs, "server_cpus": hosts.serverCPUField(),
		"requests_per_server_core": hosts.requestsPerCore(result.number("requests_s")),
		"server_cpu_busy_pct":      nil, "server_cpu_cores": nil,
		"server_rx_kBps": nil, "server_tx_kBps": nil,
	})
	if busy := steadyWindow(busy, c.seconds); len(busy) > 0 {
		pct := median(busy)
		row["server_cpu_busy_pct"] = round(pct, 1)
		row["server_cpu_cores"] = round(pct*float64(hosts.serverCores(dbCPUs))/100, 2)
	}
	if network := steadyWindow(network, c.seconds); len(network) > 0 {
		var rx, tx []float64
		for _, sample := range network {
			rx, tx = append(rx, sample.rx), append(tx, sample.tx)
		}
		row["server_rx_kBps"], row["server_tx_kBps"] = round(median(rx), 1), round(median(tx), 1)
	}
	return row, nil
}

func unixSeconds() float64 {
	return float64(time.Now().UnixNano()) / 1e9
}
