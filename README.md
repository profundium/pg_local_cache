<div align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="site/public/logo-dark.svg">
    <source media="(prefers-color-scheme: light)" srcset="site/public/logo.svg">
    <img src="site/public/logo.svg" alt="pg_local_cache mark" width="60" height="60">
  </picture>

  <h1>pg_local_cache</h1>

  <p>A C extension for PostgreSQL 14–19 that caches whole rows by primary key in shared memory, serves them over authenticated RESP2 <code>MGET</code>, and invalidates modified rows before commit.</p>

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
    <img src="https://img.shields.io/badge/PostgreSQL-14--19-161514?style=flat-square" alt="PostgreSQL 14-19">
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

- **Bounded shared memory**: Preallocated at postmaster startup into partitioned slab arenas with CRC32C payload verification; oversized or uncached rows fall back to PostgreSQL.
- **Allocation-free single-key hits**: Single-key lookups on supported scalar primary keys serialize directly from shared memory onto the RESP2 socket without per-request heap allocation.
- **Commit-fenced invalidation**: Extension-owned triggers track modified keys inside each transaction, drop them on rollback, and publish invalidation fences before commit so concurrent misses cannot store stale rows.
- **Non-blocking lock deferral**: If a concurrent table lock blocks an initial read miss, only the affected client is queued while other RESP connections continue serving hits.

## Measured performance (`3.1.0`, build `c431bcc`)

Two private-network VMs (16 vCPU Xeon Gold 6354 each, `10.4 Gbit/s`, `0.143 ms` RTT, PostgreSQL 16.15, Go/pgx, `166 B` JSON rows). Full tables, caveats, and reproduction steps live in [docs/BENCHMARKS.md](docs/BENCHMARKS.md).

| Workload | `pg_local_cache` | Baseline / comparison |
|---|---:|---|
| 1 pinned core pair (`2 vCPU`, 256 clients, 1-key `MGET`) | **209,696 req/s** (`1.99` vCPU) | Valkey `io-threads=1`: `180,141` req/s · Prepared SQL: `23,200` |
| 4 pinned core pairs (`8 vCPU`, 256 clients, 1-key `MGET`) | **360,968 req/s** (`5.24` vCPU) | Valkey `io-threads=8`: `357,161` req/s (`7.95` vCPU) — client/network ceiling |
| Write overhead vs plain PostgreSQL tables | **3.6%–8.2%** `UPDATE` · **3.7%–5.5%** `INSERT` | Plain SQL writes + `Valkey DEL`: `28.9%–63.7%` throughput drop |
| 120s concurrent stale probes & 1-hour soak | **0** stale entries · **<= 44 kB** RSS growth | Valkey cache-aside: `2` stale (Uniform) / `1` (Zipf); soak ran `252M` `MGET` + `72M` `UPDATE` |

## Quickstart

```bash
docker compose -f examples/compose.yaml -f examples/compose.resp.yaml up --build --wait
export REDISCLI_AUTH=DemoRespToken_0123456789abcdef0123456789
redis-cli -2 -p 56379 MGET 'CRUD:pglc_demo.public.items:{"id":42}'
```

Tear down with `docker compose -f examples/compose.yaml -f examples/compose.resp.yaml down`.

## Documentation

| Guide | Covers |
|---|---|
| [Quickstart](docs/QUICKSTART.md) | Boot the Docker Compose demo and test hits, commits, and rollbacks |
| [Install on PostgreSQL 14–19](docs/INSTALL_EXISTING.md) | Packages, source build, TLS setup, and attaching tables |
| [RESP2 clients & batching](docs/resp.md) | `redis-cli`, Go, Node.js, and Python clients, TLS, and ordered `MGET` |
| [Commit-fenced invalidation](docs/cache-invalidation.md) | Pre-commit fences, rollback handling, and bypass behavior |
| [Technical reference](docs/TECHNICAL.md) | Slab layout, deferred misses, configuration GUCs, SQL API, and metrics |
| [Upgrading (3.1.0 & 2.x)](docs/UPGRADING.md) | Upgrading from 3.0.0 or 2.x and rolling back to 2.0.4 |
| [Benchmarks (3.1.0)](docs/BENCHMARKS.md) | Complete measurements, methodology, and `bench/` commands |

Using `2.x`? Archived documentation remains at [v2.0.4/docs](https://github.com/profundium/pg_local_cache/tree/v2.0.4/docs).

## License

MIT. See [LICENSE](LICENSE).
