package main

import (
	"encoding/json"
	"os"
	"os/exec"
	"slices"
	"strings"
	"testing"
)

func TestReportMarkdown(t *testing.T) {
	const input = `{
	  "schema": 1, "measured_at": "2026-01-01", "extension_ref": null, "harness_ref": "abc123",
	  "environment": {"postgres_version": "16.2", "extension_version": "3.1.0"},
	  "results": [{
	    "repeat": 1, "driver": "go-pgx", "clients": 4, "mode": "resp-mget", "batch": 16,
	    "requests_s": 1234.5, "latency": {"samples": 90, "p50_ms": 0.102, "p95_ms": 0.203, "p99_ms": 0.304},
	    "server": {"cpu_cores": 1.25, "cpu_percent_capacity": 12.5, "memory_peak_bytes": 2097152,
	               "io_read_bytes": 1024, "io_write_bytes": 2048}
	  }]
	}`
	const want = `# pg_local_cache benchmark

Measured: 2026-01-01
PostgreSQL: 16.2; extension: 3.1.0
Extension ref: ` + "`unrecorded`" + `; harness ref: ` + "`abc123`" + `

Closed-loop client timings over loopback TCP. See the JSON for configuration and cache counters.

| Repeat | Workload | Path | Batch | Requests/s | Requested read keys/s |
|---:|---|---|---:|---:|---:|
| 1 | go-pgx (4 connections) | resp-mget | 16 | 1,234.500 | 19,752.000 |

## Latency (milliseconds)

| Repeat | Workload | Path | Batch | Operation | Samples | p50 | p95 | p99 |
|---:|---|---|---:|---|---:|---:|---:|---:|
| 1 | go-pgx (4 connections) | resp-mget | 16 | read | 90 | 0.102 | 0.203 | 0.304 |

Repetitions are separate samples. Small cold-fill samples do not give stable tail estimates.

## PostgreSQL container resources

CPU includes the sampler and background server work. Memory is sampled cgroup usage, not process RSS.

| Repeat | Workload | Path | Batch | CPU cores | CPU capacity % | Sampled peak MiB | Read / write KiB |
|---:|---|---|---:|---:|---:|---:|---:|
| 1 | go-pgx (4 connections) | resp-mget | 16 | 1.250 | 12.500 | 2.000 | 1.000 / 2.000 |
`

	got, err := renderReport([]byte(input))

	if err != nil || got != want {
		t.Fatalf("renderReport: %v\nwant:\n%s\ngot:\n%s", err, want, got)
	}
}

func TestReportRejectsIncompleteBenchmark(t *testing.T) {
	_, err := renderReport([]byte(`{"schema":1,"error":"connection closed","results":[]}`))

	if err == nil || !strings.Contains(err.Error(), "benchmark did not complete: connection closed") {
		t.Fatalf("expected benchmark error, got %v", err)
	}
}

func TestValidateStaleProbeArgs(t *testing.T) {
	tests := []struct {
		name      string
		args      []string
		wantError string
	}{
		{"missing duration fails", []string{"pglc", "zipf"}, "usage:"},
		{"unknown stack fails", []string{"sql", "zipf", "2"}, "stack must"},
		{"unknown distribution fails", []string{"pglc", "random", "2"}, "key_dist must"},
		{"noninteger duration fails", []string{"pglc", "uniform", "1.5"}, "must be an integer"},
		{"zero duration fails", []string{"pglc", "uniform", "0"}, "between 1 and 120"},
		{"duration above 120 seconds fails", []string{"valkey", "zipf", "121"}, "between 1 and 120"},
	}
	for _, test := range tests {
		t.Run(test.name, func(t *testing.T) {
			_, err := ValidateStaleProbeArgs(test.args)

			if err == nil || !strings.Contains(err.Error(), test.wantError) {
				t.Fatalf("expected error containing %q, got %v", test.wantError, err)
			}
		})
	}
}

func TestStaleProbeAcceptsMaximumDuration(t *testing.T) {
	got, err := ValidateStaleProbeArgs([]string{"valkey", "zipf", "120"})

	if want := (staleProbeOptions{"valkey", "zipf", 120}); err != nil || got != want {
		t.Fatalf("got %+v, %v; want %+v", got, err, want)
	}
}

func TestSteadyWindow(t *testing.T) {
	tests := []struct {
		name    string
		samples []int
		seconds int
		want    []int
	}{
		{"drops warmup and teardown from a long capture", []int{1, 2, 3, 4, 5, 6, 7, 8, 9}, 6, []int{5, 6, 7, 8}},
		{"keeps setup in a short measurement window", []int{1, 2, 3, 4, 5, 6, 7, 8}, 4, []int{4, 5, 6, 7}},
		{"keeps all samples in a short capture", []int{1, 2, 3, 4}, 8, []int{1, 2, 3, 4}},
		{"drops only warmup when capture fits the window", []int{1, 2, 3, 4, 5, 6}, 5, []int{3, 4, 5, 6}},
		{"accepts an empty capture", nil, 20, nil},
	}
	for _, test := range tests {
		t.Run(test.name, func(t *testing.T) {
			got := steadyWindow(test.samples, test.seconds)

			if !slices.Equal(got, test.want) {
				t.Fatalf("got %v; want %v", got, test.want)
			}
		})
	}
}

func TestDemoRejectsInvalidArguments(t *testing.T) {
	for _, args := range [][]string{nil, {"other"}, {"go", "extra"}} {
		_, err := ValidateDemoArgs(args)

		if err == nil || !strings.Contains(err.Error(), "usage:") {
			t.Errorf("args %v: expected usage error, got %v", args, err)
		}
	}
}

func TestDemoRejectsZeroRepeatsBeforeStartingDocker(t *testing.T) {
	t.Setenv("REPEATS", "0")

	_, err := ValidateDemoArgs([]string{"node"})

	if err == nil || !strings.Contains(err.Error(), "REPEATS must be an integer between 1 and 20") {
		t.Fatalf("expected repeat validation error, got %v", err)
	}
}

func TestReportRejectsMalformedMetadataAndBatch(t *testing.T) {
	_, err := renderReport([]byte(`{
	  "schema": 1, "results": [{"driver": "go-pgx", "requests_s": 100.0}]
	}`))
	if err == nil {
		t.Fatal("expected error for missing metadata, clients, and batch")
	}
}

func TestDemoSmoke(t *testing.T) {
	if os.Getenv("PGLC_BENCH_SMOKE") != "1" {
		t.Skip("set PGLC_BENCH_SMOKE=1 to run Docker demo smoke checks")
	}
	for _, entry := range []struct{ key, value string }{
		{"CONNECTIONS", "4"}, {"CLIENTS", "4"}, {"REQUESTS", "100"},
		{"BATCHES", "1,16,64"}, {"REPEATS", "1"}, {"DURATION_SECONDS", "1"},
	} {
		t.Setenv(entry.key, entry.value)
	}
	listContainers := func() string {
		out, err := exec.Command("docker", "ps", "-a", "--filter", "name=pglc-bench-", "--format", "{{.Names}}").Output()
		if err != nil {
			t.Fatalf("list containers: %v", err)
		}
		return string(out)
	}
	before := listContainers()
	for _, mode := range []string{"all", "node-workload"} {
		out, err := exec.Command("go", "run", ".", "demo", mode).Output()
		if err != nil {
			t.Fatalf("demo %s: %v", mode, err)
		}
		var payload struct {
			Error   any `json:"error"`
			Results []struct {
				Driver, Mode           string
				Batch, Clients, Repeat int
				Requests               float64 `json:"requests_s"`
				Server                 struct {
					CPUCores        float64 `json:"cpu_cores"`
					MemoryPeakBytes float64 `json:"memory_peak_bytes"`
				}
			}
		}
		if err := json.Unmarshal(out, &payload); err != nil {
			t.Fatalf("decode %s JSON: %v", mode, err)
		}
		if payload.Error != nil || len(payload.Results) == 0 {
			t.Fatalf("%s incomplete: error=%v len=%d", mode, payload.Error, len(payload.Results))
		}
		if mode == "all" && len(payload.Results) != 12 {
			t.Fatalf("all mode returned %d results, want 12", len(payload.Results))
		}
		for _, r := range payload.Results {
			if r.Requests <= 0 || r.Server.CPUCores <= 0 || r.Server.MemoryPeakBytes <= 0 {
				t.Fatalf("%s non-positive metrics: %+v", mode, r)
			}
		}
		if after := listContainers(); after != before {
			t.Fatalf("demo %s leaked containers:\nbefore:\n%s\nafter:\n%s", mode, before, after)
		}
	}
	t.Setenv("REPEATS", "0")
	if err := exec.Command("go", "run", ".", "demo", "node").Run(); err == nil {
		t.Fatal("expected demo to fail on REPEATS=0")
	}
	if after := listContainers(); after != before {
		t.Fatalf("failed demo leaked containers:\nbefore:\n%s\nafter:\n%s", before, after)
	}
}
