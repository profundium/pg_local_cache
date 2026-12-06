# Benchmarks: 3.1.0 (`c431bcc`)

Two-machine 10 GbE measurements comparing `pg_local_cache` RESP2 `MGET`, Valkey 8.1.1, and prepared PostgreSQL SQL (`WHERE id = ANY($1)`). These numbers reflect the measured two-VM test stand, not universal production guarantees.

<!-- vp-replace:BenchmarkExplorer -->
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

*(Interactive explorer available on the [published benchmark page](https://profundium.github.io/pg_local_cache/docs/BENCHMARKS).)*
<!-- /vp-replace -->

## Key takeaways from build `c431bcc`

- **Pinned 1-core reads (256 Go/pgx clients, 1-key `MGET`)**: On 1 vCPU pair (2 vCPU), `pg_local_cache` reached **209,696 req/s** (`1.99` server vCPU) vs **180,141 req/s** for the strongest 1-core Valkey setting (`io-threads=1`, `0.85` server vCPU) and **23,200 req/s** for prepared SQL (`2.00` vCPU). At 4 vCPU pairs, both `pg_local_cache` (**360,968 req/s**, `5.24` vCPU) and Valkey `io-threads=8` (**357,161 req/s**, `7.95` vCPU) hit the client/network ceiling.
- **Unpinned 16-vCPU wide `MGET` (16 and 64 keys)**: Median throughput between `pg_local_cache` and Valkey `io-threads=8` stayed within `-2.15%` to `+1.26%`, with non-overlapping ranges across all four 64-key comparisons (not statistically equivalent; runs were client/network-bound). On `MGET 16` random keys at 256 clients vs Valkey `io-threads=1`, `pg_local_cache` led **116,130 vs 97,489 req/s** (`+19.1%`); on `MGET 64` random keys at 256 clients, `pg_local_cache` had higher tail latency (`43.52` vs `40.37 ms` p99).
- **Write overhead**: Trigger-tracked writes added **3.6%–8.2%** (`UPDATE`) and **3.7%–5.5%** (`INSERT`) overhead over plain tables. Plain SQL writes paired with `Valkey DEL` dropped throughput by **28.9%–63.7%** (`UPDATE`) and **28.6%–57.8%** (`INSERT`).
- **Consistency under concurrent writes**: In 30-second mixed workloads and 120-second Uniform stale probes (`82,565` reads/s + `108,580` writes/s), `pg_local_cache` recorded **0 stale entries**, whereas Valkey cache-aside ended the 120s Uniform and Zipf probes with **2** and **1** stale entries. *(Caveat: in the 120s Zipf probe, the `pg_local_cache` reader aborted on a harness startup-equivalence mismatch so `0` reads were recorded; its end-of-run stale scan still ran and found `0` stale entries.)*
- **1-hour mixed soak**: **251,987,814** `MGET` reads (`69,997/s`, p99 `3.57 ms`) alongside **71,999,993** `UPDATE` transactions (`20,000/s`, p99 `1.13 ms`, `0` errors). Maximum per-worker `RssAnon` growth across 60 samples was **44 kB**.

## Stand topology and methodology

- **Hardware & OS**: Two private-network VMs, 16 vCPU each (2 sockets × 4 cores × 2 threads, Xeon Gold 6354), 62 GiB RAM, Debian 13 (`6.12.111+deb13-amd64`), `iperf3` `10.4 Gbit/s`, `0.143 ms` average ping RTT.
- **Database & cache config**: PostgreSQL 16.15 (`max_connections = 1000`, `shared_buffers = 1048576`), `pg_local_cache` `3.1.0` (`c431bcc`, `memory_budget_mb = 1024`, `workers = 8`), `100,000` JSON rows averaging `166 bytes`. Valkey `8.1.1` ran `io-threads=1` or `2N`/`8` as labeled.
- **Repetitions**: Pinned runs used 5 repeats (2 repeats for 1-core Valkey `io-threads=1`, 20s each); all-core reads used 3 repeats (20s each); write overhead used 3 repeats (15s each); mixed (30s), stale probes (120s), and soak (3,600s) are single runs.

Raw artifacts:
[env.txt](benchmarks/3.1.0/env.txt) ·
[stand.txt](benchmarks/3.1.0/stand.txt) ·
[read-per-core.jsonl](benchmarks/3.1.0/read-per-core.jsonl) ·
[read-per-core-valkey-io-threads-1.jsonl](benchmarks/3.1.0/read-per-core-valkey-io-threads-1.jsonl) ·
[read-8-cores.jsonl](benchmarks/3.1.0/read-8-cores.jsonl) ·
[read-8-cores-valkey-io-threads-1.jsonl](benchmarks/3.1.0/read-8-cores-valkey-io-threads-1.jsonl) ·
[write-overhead.jsonl](benchmarks/3.1.0/write-overhead.jsonl) ·
[mixed.jsonl](benchmarks/3.1.0/mixed.jsonl) ·
[stale-probes-120s.jsonl](benchmarks/3.1.0/stale-probes-120s.jsonl) ·
[soak-1h.jsonl](benchmarks/3.1.0/soak-1h.jsonl)

## Reproduce with `bench/`

The two-VM scripts live in [bench/README.md](https://github.com/profundium/pg_local_cache/blob/c431bcc4f69d4ecd28f1695548e121e55dfdd2fa/bench/README.md) and drive the [Go/pgx client](https://github.com/profundium/pg_local_cache/tree/c431bcc4f69d4ecd28f1695548e121e55dfdd2fa/examples/go-pgx/).

```bash
# Pinned 1-vCPU-pair comparison (256 clients, 1-key MGET, 5 repeats)
PGLC_SERVER_CPUS=0-1 REPEATS=5 BATCHES=1 CLIENTS=256 KEY_SPACES=0,100000 \
  python3 bench/run_bench.py pinned.jsonl

# Full 16-vCPU read matrix (1/16/64 keys, 16/64/256 clients, 3 repeats)
python3 bench/run_bench.py reads.jsonl

# Write overhead and 30s mixed read/write runs
REPEATS=3 WRITE_SECONDS=15 WRITE_CLIENTS=32,64 python3 bench/write_bench.py writes.jsonl
REPEATS=1 MIXED_SECONDS=30 MIXED_RATES=none,10000,30000,unlimited MIXED_KEY_DISTS=uniform,zipf \
  python3 bench/write_bench.py mixed.jsonl
```

For single-machine Docker Compose smoke benchmarks, run `node examples/node-postgres/benchmark.mjs` and format the output with `python3 scripts/benchmark_report.py`.

## Historical 2.x laptop measurements

Earlier Apple M3 Max measurements used the deprecated 2.x SQL `mget` API (removed in 3.0.0) on a local loopback setup:
- [2026-09-14 Go](benchmarks/2026-09-14-m3-max.json) · [2026-09-14 client](benchmarks/2026-09-14-m3-max-clients.json) · [2026-09-15 Go/RESP](benchmarks/2026-09-15-m3-max-resp.json)
