<div align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="site/public/logo-dark.svg">
    <source media="(prefers-color-scheme: light)" srcset="site/public/logo.svg">
    <img src="site/public/logo.svg" alt="pg_local_cache mark" width="60" height="60">
  </picture>

  <h1>pg_local_cache</h1>

  <p>A C extension for PostgreSQL 14–18 that caches serialized whole rows by primary key in preallocated shared memory, serves them over authenticated RESP2 <code>MGET</code>, and invalidates modified rows before commit.</p>

  <p>
    <a href="https://profundium.github.io/pg_local_cache/"><strong>Documentation</strong></a>
    &nbsp;&middot;&nbsp;
    <a href="docs/QUICKSTART.md"><strong>Quickstart</strong></a>
    &nbsp;&middot;&nbsp;
    <a href="docs/BENCHMARKS.md"><strong>Benchmarks (3.1.0)</strong></a>
    &nbsp;&middot;&nbsp;
    <a href="CHANGELOG.md"><strong>Changelog</strong></a>
  </p>

  <p>
    <img src="https://img.shields.io/badge/PostgreSQL-14--18-161514?style=flat-square" alt="PostgreSQL 14-18">
    <img src="https://img.shields.io/badge/release-3.1.0-D94826?style=flat-square" alt="Release 3.1.0">
    <img src="https://img.shields.io/badge/protocol-RESP2%20MGET-157F5C?style=flat-square" alt="RESP2 MGET">
    <img src="https://img.shields.io/badge/license-MIT-645E56?style=flat-square" alt="MIT License">
  </p>
</div>

## How it works

<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/diagrams/architecture-dark.svg">
    <source media="(prefers-color-scheme: light)" srcset="docs/diagrams/architecture.svg">
    <img src="docs/diagrams/architecture.svg" alt="pg_local_cache architecture: RESP2 MGET read path through partitioned shared memory and SQL pre-commit invalidation fences" width="100%">
  </picture>
</p>

- **Bounded shared memory**: Preallocated at postmaster startup (`pg_local_cache.memory_budget_mb`, default `384 MiB`), partitioned across independent `LWLock` shards (`lock_partitions`, default `64`) with `64 KiB` slab pages (`256 B`–`16 KiB` classes) and CRC32C payload verification.
- **Allocation-free single-key fast path**: Single-key `MGET` lookups on 1-column `int2`, `int4`, `int8`, `text`, or unbounded `varchar` primary keys serialize directly from shared memory without per-request heap allocation.
- **Pre-commit write fences**: Extension-owned `ALWAYS` triggers record dirty keys transaction-locally; `RegisterXactCallback` invalidates cached slots and publishes dirty-key markers before commit so concurrent misses never populate stale values. `ROLLBACK` discards local dirty state cleanly.
- **Deferred locked misses**: If `AccessShareLock` is busy during an SPI miss, workers defer only the blocked client into a bounded per-worker queue (`max_deferred_misses`, default `8`) rather than stalling other clients on the same event loop.

## Measured performance (`3.1.0`, build `c431bcc`)

Two private-network VMs (16 vCPU Xeon Gold 6354 each, `10.4 Gbit/s`, `0.143 ms` RTT, PostgreSQL 16.15, Go/pgx, `166 B` JSON rows):

| Workload | `pg_local_cache` | Baseline / comparison |
|---|---:|---|
| 1 pinned core pair (`2 vCPU`, 256 clients, hot key, 1-key `MGET`) | **209,696 req/s** (`1.99` vCPU) | Valkey `io-threads=1`: `180,141` req/s · Valkey `io-threads=2`: `91,478` · Prepared SQL: `23,200` |
| 4 pinned core pairs (`8 vCPU`, 256 clients, hot key, 1-key `MGET`) | **360,968 req/s** (`5.24` vCPU) | Valkey `io-threads=8`: `357,161` req/s (`7.95` vCPU) — client/network ceiling |
| Write overhead vs plain PostgreSQL tables | **3.6%–8.2%** `UPDATE` · **3.7%–5.5%** `INSERT` | Plain SQL writes + `Valkey DEL`: `28.9%–63.7%` throughput drop |
| 120s concurrent stale probes & 1-hour soak | **0** stale entries · **<= 44 kB** RSS growth | Valkey cache-aside: `2` stale (Uniform) / `1` (Zipf); soak ran `252M` `MGET` + `72M` `UPDATE` |

> Note: In the 120s Zipf stale probe, the `pg_local_cache` reader aborted on a harness startup-equivalence check (`0` reads recorded; its end-of-run scan found `0` stale rows). Full 16-vCPU tables, caveats, and reproduction steps: [docs/BENCHMARKS.md](docs/BENCHMARKS.md).

## Try locally

```bash
docker compose -f examples/compose.yaml -f examples/compose.resp.yaml up --build --wait
export REDISCLI_AUTH=DemoRespToken_0123456789abcdef0123456789
redis-cli -2 -p 56379 MGET 'CRUD:pglc_demo.public.items:{"id":42}'
```

Tear down with `docker compose -f examples/compose.yaml -f examples/compose.resp.yaml down`.

## Documentation

| Guide | What it covers |
|---|---|
| [Quickstart (Docker Compose)](docs/QUICKSTART.md) | Boot a disposable Postgres 16 container and verify hits, commit, and rollback |
| [Install on PostgreSQL 14–18](docs/INSTALL_EXISTING.md) | Debian/RPM packages, PGXN/PGXS build, mTLS setup, `attach_table()` |
| [RESP2 clients & batching](docs/resp.md) | `redis-cli`, Go, Node.js, Python examples, TLS/mTLS, and ordered `MGET` |
| [Caching paths compared](docs/postgresql-caching.md) | Trace reads and concurrent writes across `shared_buffers`, Redis, and `pg_local_cache` |
| [Commit-fenced invalidation](docs/cache-invalidation.md) | Trigger lifecycle, pre-commit dirty markers, `ROLLBACK`, and deliberate bypasses |
| [Technical reference](docs/TECHNICAL.md) | Slab arena layout, deferred locked misses, all 30 GUCs, SQL API, and metrics |
| [Upgrading (3.1.0 & 2.x)](docs/UPGRADING.md) | Moving from 3.0.0 or 2.x, new 3.1.0 settings, and 2.0.4 rollback steps |
| [Benchmarks (3.1.0)](docs/BENCHMARKS.md) | Pinned-core, 16-vCPU `MGET`, write overhead, stale probes, and 1-hour soak |

Using `2.x`? Archived documentation remains at [v2.0.4/docs](https://github.com/profundium/pg_local_cache/tree/v2.0.4/docs).

## License

MIT. See [LICENSE](LICENSE).
