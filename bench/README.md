# Two-node benchmark

This Go 1.25+ module orchestrates benchmarks over SSH between a PostgreSQL and Valkey DB host and a `/root/bench-client` load generator. It uses only the Go standard library.

## Prerequisites

- SSH aliases for the DB host (`PGLC_DB_HOST`, default `pglc-db`) and load host (`PGLC_LOAD_HOST`, default `pglc-load`).
- DB host running PostgreSQL (`pg_local_cache` RESP on `6380`, Valkey on `6379`) with `nproc`, `mpstat`, `sar`, `ip`, and `systemctl`.
- Load host with `/root/bench-client`, token file (`PGLC_TOKEN_FILE=/root/pglc.token`), and `nproc`.

## Running benchmarks

Run these commands from the repository root. Go runs inside the standalone `bench` module, so prefix file arguments with `../` to resolve them from the repository root or use absolute paths.

```bash
# Read matrix (defaults: modes postgres-any,pg_local_cache,valkey; batches 1,16,64; clients 16,64,256)
MODES=postgres-any,valkey go -C bench run . run ../read.jsonl

# Write overhead and mixed read/write matrix
go -C bench run . write ../writes.jsonl

# Short smoke check
REPEATS=1 WRITE_SECONDS=2 MIXED_SECONDS=3 WRITE_OPS=update WRITE_CLIENTS=8 \
  WRITE_STACKS=pglc MIXED_STACKS=pglc MIXED_RATES=none,unlimited \
  MIXED_KEY_DISTS=uniform go -C bench run . write ../smoke.jsonl

# Check cache freshness after concurrent reads and writes
go -C bench run . stale-probe pglc uniform 120

# Preload Valkey from the load host (optional positional args: address and token file)
go -C bench run . fill-valkey
```

## Single-machine demo and report

The demo uses Docker Compose, Node.js, and npm. It builds a disposable PostgreSQL container and writes benchmark JSON to stdout.

```bash
CONNECTIONS=4 BATCHES=1,16,64 REPEATS=1 DURATION_SECONDS=1 \
  go -C bench run . demo all > benchmark.json
go -C bench run . report ../benchmark.json > benchmark.md
```

Use `demo node` or `demo go` to run a single comparison client, or `demo node-workload` for the Node.js workload suite.

## Configuration

- **Targets**: `PGLC_SSH` (defaults to `ssh`), `PGLC_DB_HOST`, `PGLC_LOAD_HOST`, `PGLC_DB_ADDR` (`192.168.0.4`), `PGLC_TOKEN_FILE` (`/root/pglc.token`), `PGLC_NET_IF` (auto-detected from `PGLC_DB_ADDR`).
- **CPU pinning**: Optional `PGLC_SERVER_CPUS` (e.g. `0-3` or `0,8`) sets runtime `AllowedCPUs` on PostgreSQL and Valkey and resets both on exit.
- **Matrix sizing**: `MODES`, `REPEATS`, `SECONDS_PER_RUN`, `BATCHES`, `CLIENTS`, `KEY_SPACES`, `WRITE_SECONDS`, `MIXED_SECONDS`, `WRITE_CLIENTS`, `WRITE_STACKS`, `MIXED_STACKS`, `MIXED_RATES`, `MIXED_KEY_DISTS`. The Valkey fill defaults to `KEY_SPACE=100000`. Set `RUN_WRITE_OVERHEAD=0` or `RUN_MIXED=0` to skip a phase.

## Output

Each runner appends one JSON object per case (`db_nproc`, `server_cpus`, throughput, latency, CPU, and network RX/TX for reads; transaction rate, CPU, errors, hit ratio, and stale checks for writes/mixed). `INSERT` runs use IDs `>= 100001` and clean them up afterward.
