# Benchmarks: 3.1.0 (`c431bcc`)

Two-machine 10 GbE measurements comparing `pg_local_cache` RESP2 `MGET`, Valkey 8.1.1, and prepared PostgreSQL SQL (`WHERE id = ANY($1)`). These numbers reflect the measured two-VM test stand, not universal production guarantees.

### Pinned-core reads (256 Go/pgx clients, 1-key `MGET`, median of repeats)

| Server CPUs | Key set | `pg_local_cache` req/s (p99 · vCPU) | Valkey `io-threads=1` | Valkey `io-threads=2N` | Prepared SQL |
|---|---|---:|---:|---:|---:|
| `0-1` (1 core pair) | Hot key | **209,696** (`2.46 ms` · `1.99`) | 180,141 (`2.59 ms` · `0.85`) | 91,478 (`3.24 ms` · `2.00`) | 23,200 (`24.90 ms` · `2.00`) |
| `0-1` (1 core pair) | Random 100k | **195,950** (`2.65 ms` · `2.00`) | 175,853 (`2.65 ms` · `0.92`) | 88,672 (`3.38 ms` · `2.00`) | 22,433 (`25.95 ms` · `2.00`) |
| `0-3` (2 core pairs) | Hot key | **336,691** (`2.02 ms` · `3.78`) | 162,230 (`2.85 ms` · `0.66`) | 266,340 (`1.69 ms` · `4.00`) | 46,386 (`16.38 ms` · `4.00`) |
| `0-3` (2 core pairs) | Random 100k | **326,125** (`1.98 ms` · `3.83`) | 160,220 (`2.92 ms` · `0.69`) | 267,826 (`1.72 ms` · `4.00`) | 45,211 (`17.56 ms` · `4.00`) |
| `0-7` (4 core pairs) | Hot key | **360,968** (`2.33 ms` · `5.24`) | 160,633 (`2.85 ms` · `0.66`) | 357,161 (`2.20 ms` · `7.95`) | 88,604 (`6.75 ms` · `8.00`) |
| `0-7` (4 core pairs) | Random 100k | **353,941** (`2.33 ms` · `5.27`) | 159,414 (`2.92 ms` · `0.68`) | 351,344 (`2.20 ms` · `7.95`) | 86,790 (`6.88 ms` · `8.00`) |

### Unpinned 16-vCPU wide `MGET` (256 clients, median req/s)

| Key set | Keys / `MGET` | `pg_local_cache` req/s (p99 · vCPU) | Valkey `io-threads=8` | Valkey `io-threads=1` | Prepared SQL |
|---|---:|---:|---:|---:|---:|
| Hot key | 1 | **372,683** (`2.39 ms` · `4.21`) | 365,947 (`2.33 ms` · `7.92`) | 161,455 (`2.92 ms` · `0.68`) | 173,571 (`4.26 ms` · `13.14`) |
| Hot key | 16 | 122,496 (`9.83 ms` · `4.07`) | **122,817** (`9.83 ms` · `7.42`) | 111,790 (`8.06 ms` · `0.83`) | 100,966 (`6.36 ms` · `11.49`) |
| Hot key | 64 | 39,531 (`43.52 ms` · `4.26`) | **39,995** (`47.71 ms` · `5.66`) | — | 34,519 (`30.67 ms` · `12.23`) |
| Random 100k | 1 | **366,860** (`2.39 ms` · `4.31`) | 360,894 (`2.33 ms` · `7.92`) | 158,444 (`2.98 ms` · `0.68`) | 169,884 (`4.26 ms` · `13.19`) |
| Random 100k | 16 | **116,130** (`10.35 ms` · `4.42`) | 114,683 (`9.83 ms` · `7.53`) | 97,489 (`7.67 ms` · `0.95`) | 91,572 (`7.01 ms` · `11.96`) |
| Random 100k | 64 | 37,356 (`43.52 ms` · `4.93`) | **38,175** (`40.37 ms` · `7.58`) | — | 32,756 (`31.20 ms` · `13.03`) |

### Write overhead vs plain PostgreSQL tables (median tx/s)

| Operation | `synchronous_commit` | Clients | Plain tx/s | `pg_local_cache` tx/s (delta) | Plain + `Valkey DEL` tx/s (delta) |
|---|---|---:|---:|---:|---:|
| `UPDATE` | `on` | 32 | 46,747 | 45,065 (**-3.6%**) | 33,234 (-28.9%) |
| `UPDATE` | `on` | 64 | 63,479 | 61,027 (**-3.9%**) | 37,659 (-40.7%) |
| `UPDATE` | `off` | 32 | 119,156 | 110,987 (**-6.9%**) | 53,374 (-55.2%) |
| `UPDATE` | `off` | 64 | 148,358 | 136,194 (**-8.2%**) | 53,853 (-63.7%) |
| `INSERT` | `on` | 32 | 48,831 | 47,020 (**-3.7%**) | 34,863 (-28.6%) |
| `INSERT` | `on` | 64 | 65,688 | 63,011 (**-4.1%**) | 39,642 (-39.7%) |
| `INSERT` | `off` | 32 | 123,679 | 117,868 (**-4.7%**) | 58,168 (-53.0%) |
| `INSERT` | `off` | 64 | 138,454 | 130,805 (**-5.5%**) | 58,361 (-57.8%) |

## Key takeaways from build `c431bcc`

- **Wide `MGET` (16 and 64 keys)**: Against Valkey `io-threads=8`, median throughput stayed within `-2.15%` to `+1.26%` across client/network-bound 16-vCPU runs (`64`-key ranges did not overlap statistically). Against single-threaded Valkey (`io-threads=1`), `pg_local_cache` led 16-key random lookups **116,130 vs 97,489 req/s** (`+19.1%`), with higher p99 tail at 64 keys (`43.52` vs `40.37 ms`).
- **Stale probes (120s, unlimited writers)**: Under concurrent `82,565` reads/s + `108,580` writes/s, `pg_local_cache` ended every run with **0 stale entries**, whereas Valkey cache-aside retained **2** stale rows (Uniform) and **1** (Zipf). *(In the 120s Zipf probe, the `pg_local_cache` reader aborted on a harness startup-equivalence check and recorded `0` reads; its end-of-run scan still verified `0` stale rows.)*
- **1-hour mixed soak**: **251,987,814** `MGET` reads (`69,997/s`, p99 `3.57 ms`) alongside **71,999,993** `UPDATE` transactions (`20,000/s`, p99 `1.13 ms`, `0` errors), with `<= 44 kB` per-worker `RssAnon` growth across 60 samples.

## Stand topology and methodology

- **Hardware & OS**: Two private-network VMs, 16 vCPU each (2 sockets × 4 cores × 2 threads, Xeon Gold 6354), 62 GiB RAM, Debian 13 (`6.12.111+deb13-amd64`), `iperf3` `10.4 Gbit/s`, `0.143 ms` average ping RTT.
- **Database & cache config**: PostgreSQL 16.15 (`max_connections = 1000`, `shared_buffers = 1048576`), `pg_local_cache` `3.1.0` (`c431bcc`, `memory_budget_mb = 1024`, `workers = 8`), `100,000` JSON rows averaging `166 bytes`. Valkey `8.1.1` ran `io-threads=1` or `2N`/`8` as labeled.
- **Repetitions**: Pinned runs used 5 repeats (2 repeats for 1-core Valkey `io-threads=1`, 20s each); all-core reads used 3 repeats (20s each); write overhead used 3 repeats (15s each); mixed (30s), stale probes (120s), and soak (3,600s) are single runs.

Raw artifacts:
[env.txt](https://github.com/profundium/pg_local_cache/blob/master/docs/benchmarks/3.1.0/env.txt) ·
[stand.txt](https://github.com/profundium/pg_local_cache/blob/master/docs/benchmarks/3.1.0/stand.txt) ·
[read-per-core.jsonl](https://github.com/profundium/pg_local_cache/blob/master/docs/benchmarks/3.1.0/read-per-core.jsonl) ·
[read-per-core-valkey-io-threads-1.jsonl](https://github.com/profundium/pg_local_cache/blob/master/docs/benchmarks/3.1.0/read-per-core-valkey-io-threads-1.jsonl) ·
[read-8-cores.jsonl](https://github.com/profundium/pg_local_cache/blob/master/docs/benchmarks/3.1.0/read-8-cores.jsonl) ·
[read-8-cores-valkey-io-threads-1.jsonl](https://github.com/profundium/pg_local_cache/blob/master/docs/benchmarks/3.1.0/read-8-cores-valkey-io-threads-1.jsonl) ·
[write-overhead.jsonl](https://github.com/profundium/pg_local_cache/blob/master/docs/benchmarks/3.1.0/write-overhead.jsonl) ·
[mixed.jsonl](https://github.com/profundium/pg_local_cache/blob/master/docs/benchmarks/3.1.0/mixed.jsonl) ·
[stale-probes-120s.jsonl](https://github.com/profundium/pg_local_cache/blob/master/docs/benchmarks/3.1.0/stale-probes-120s.jsonl) ·
[soak-1h.jsonl](https://github.com/profundium/pg_local_cache/blob/master/docs/benchmarks/3.1.0/soak-1h.jsonl)

## Reproduce with `bench/`

The two-VM Go module is documented in [bench/README.md](https://github.com/profundium/pg_local_cache/blob/master/bench/README.md) and drives the [Go/pgx client](https://github.com/profundium/pg_local_cache/tree/master/examples/go-pgx).

```bash
# Pinned 1-vCPU-pair comparison (256 clients, 1-key MGET, 5 repeats)
PGLC_SERVER_CPUS=0-1 REPEATS=5 BATCHES=1 CLIENTS=256 KEY_SPACES=0,100000 \
  go -C bench run . run ../pinned.jsonl

# Full 16-vCPU read matrix (1/16/64 keys, 16/64/256 clients, 3 repeats)
go -C bench run . run ../reads.jsonl

# Write overhead and 30s mixed read/write runs
REPEATS=3 WRITE_SECONDS=15 WRITE_CLIENTS=32,64 go -C bench run . write ../writes.jsonl
REPEATS=1 MIXED_SECONDS=30 MIXED_RATES=none,10000,30000,unlimited MIXED_KEY_DISTS=uniform,zipf \
  go -C bench run . write ../mixed.jsonl
```

For a single-machine Docker Compose smoke benchmark, run these commands from the repository root.

```bash
CONNECTIONS=4 BATCHES=1,16,64 REPEATS=1 DURATION_SECONDS=1 \
  go -C bench run . demo all > benchmark.json
go -C bench run . report ../benchmark.json > benchmark.md
```
