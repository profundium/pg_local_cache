# Two-node benchmark

Python 3 scripts (`run_bench.py`, `write_bench.py`, `fill_valkey.py`) that orchestrate benchmarks from a workstation over SSH between a PostgreSQL + Valkey DB host and a `/root/bench-client` load generator. Uses the Python standard library only.

## Prerequisites

- SSH aliases for the DB host (`PGLC_DB_HOST`, default `pglc-db`) and load host (`PGLC_LOAD_HOST`, default `pglc-load`).
- DB host running PostgreSQL (`pg_local_cache` RESP on `6380`, Valkey on `6379`) with `nproc`, `mpstat`, `sar`, `ip`, and `systemctl`.
- Load host with `/root/bench-client`, token file (`PGLC_TOKEN_FILE=/root/pglc.token`), and `nproc`.

## Running benchmarks

```bash
# Read matrix (defaults: modes postgres-any,pg_local_cache,valkey; batches 1,16,64; clients 16,64,256)
MODES=postgres-any,valkey python3 bench/run_bench.py read.jsonl

# Write overhead and mixed read/write matrix
python3 bench/write_bench.py writes.jsonl

# Short smoke check
REPEATS=1 WRITE_SECONDS=2 MIXED_SECONDS=3 WRITE_OPS=update WRITE_CLIENTS=8 \
  WRITE_STACKS=pglc MIXED_STACKS=pglc MIXED_RATES=none,unlimited \
  MIXED_KEY_DISTS=uniform python3 bench/write_bench.py smoke.jsonl

# Preload Valkey from the load host (optional positional args: address, token_file, KEY_SPACE=100000)
python3 bench/fill_valkey.py
```

## Configuration

- **Targets**: `PGLC_DB_HOST`, `PGLC_LOAD_HOST`, `PGLC_DB_ADDR` (`192.168.0.4`), `PGLC_TOKEN_FILE` (`/root/pglc.token`), `PGLC_NET_IF` (auto-detected from `PGLC_DB_ADDR`).
- **CPU pinning**: Optional `PGLC_SERVER_CPUS` (e.g. `0-3` or `0,8`) sets runtime `AllowedCPUs` on PostgreSQL and Valkey and resets both on exit.
- **Matrix sizing**: `REPEATS`, `SECONDS_PER_RUN`, `BATCHES`, `CLIENTS`, `KEY_SPACES`, `WRITE_SECONDS`, `MIXED_SECONDS`, `WRITE_CLIENTS`, `WRITE_STACKS`, `MIXED_STACKS`, `MIXED_RATES`, `MIXED_KEY_DISTS`. Set `RUN_WRITE_OVERHEAD=0` or `RUN_MIXED=0` to skip a phase.

## Output

Each runner appends one JSON object per case (`db_nproc`, `server_cpus`, throughput, latency, CPU, and network RX/TX for reads; transaction rate, CPU, errors, hit ratio, and stale checks for writes/mixed). `INSERT` runs use IDs `>= 100001` and clean them up afterward.
