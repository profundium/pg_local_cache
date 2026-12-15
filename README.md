<div align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/public/logo-dark.svg">
    <source media="(prefers-color-scheme: light)" srcset="docs/public/logo.svg">
    <img src="docs/public/logo.svg" alt="pg_local_cache mark" width="60" height="60">
  </picture>

  <h1>pg_local_cache</h1>

  <p>A C extension for PostgreSQL 14–19 that caches whole rows by primary key in shared memory, serves them over authenticated RESP2 <code>GET</code> / <code>MGET</code> (including negative hits), and invalidates modified rows before commit visibility.</p>

  <p>
    <a href="https://profundium.github.io/pg_local_cache/"><strong>Documentation</strong></a>
    &nbsp;&middot;&nbsp;
    <a href="docs/QUICKSTART.md"><strong>Quickstart</strong></a>
    &nbsp;&middot;&nbsp;
    <a href="docs/BENCHMARKS.md"><strong>Benchmarks</strong></a>
    &nbsp;&middot;&nbsp;
    <a href="CHANGELOG.md"><strong>Changelog</strong></a>
  </p>

  <p>
    <img src="https://img.shields.io/github/v/release/profundium/pg_local_cache?style=flat-square&amp;color=D94826" alt="GitHub Release">
    <a href="https://github.com/profundium/pg_local_cache/actions/workflows/ci.yml"><img src="https://img.shields.io/github/actions/workflow/status/profundium/pg_local_cache/ci.yml?branch=master&amp;style=flat-square&amp;label=CI" alt="CI"></a>
    <img src="https://img.shields.io/badge/PostgreSQL-14--19-161514?style=flat-square" alt="PostgreSQL 14-19">
    <img src="https://img.shields.io/badge/status-beta-D97706?style=flat-square" alt="Beta Status">
    <img src="https://img.shields.io/badge/protocol-RESP2%20GET%2FMGET-157F5C?style=flat-square" alt="RESP2 GET/MGET">
    <img src="https://img.shields.io/badge/license-MIT-645E56?style=flat-square" alt="MIT License">
  </p>
</div>

> **Status: Beta (pre-production).** Verified with `pg_regress`, ASan/UBSan C tests, Go integration/TLS/stress suites, ClusterFuzzLite parser fuzzing, and a 1-hour two-VM soak. RESP command details, GUC defaults, and shared-memory layout may still evolve before GA — validate failover, upgrade, and rollback behavior in staging before serving production traffic.

## Why in-process shared memory

External cache-aside daemons (Redis/Valkey) require application code or CDC pipelines to keep keys fresh after PostgreSQL writes, creating stale-read windows on concurrent rollback, miss-vs-commit races, and extra round-trips on writes.

`pg_local_cache` runs inside PostgreSQL using preallocated shared memory and transaction hooks:

<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/diagrams/architecture-dark.svg">
    <source media="(prefers-color-scheme: light)" srcset="docs/diagrams/architecture.svg">
    <img src="docs/diagrams/architecture.svg" alt="pg_local_cache architecture: RESP2 read path through partitioned shared memory and SQL pre-commit invalidation fences" width="100%">
  </picture>
</p>

- **Bounded shared memory**: Preallocated at postmaster startup into partitioned 64 KiB slab arenas with CRC32C payload checks; uncached misses and `8 KiB`–`65,536 B` rows read from PostgreSQL via SPI.
- **Fast-path single-key hits**: Single-key `GET` and 1-key `MGET` lookups with canonical JSON keys on supported 1-column scalar primary keys format replies directly from worker scratch/send buffers without per-request PostgreSQL heap (`palloc`) allocation.
- **Negative caching**: Missing primary keys store key-only tombstones in the slab arena (zero-length payload) so repeated lookups skip SQL queries until a committed `INSERT` clears the tombstone.
- **Commit-fenced invalidation**: Extension-owned `ALWAYS` triggers, DDL event triggers, and an `OAT_DROP` hook (with subtransaction rollback tracking) accumulate dirty keys per transaction, drop them on rollback, and publish invalidation fences before commit visibility.
- **Non-blocking lock deferral**: If a concurrent table lock blocks an initial miss, only that client enters a bounded per-worker queue (`max_deferred_misses`) while other connections keep reading warm hits.

## Comparison: `pg_local_cache` vs Plain SQL vs External Cache-Aside

| Capability | `pg_local_cache` (Beta) | Plain PostgreSQL SQL | External Valkey / Redis cache-aside |
|---|---|---|---|
| **Hot PK read path** | Authenticated RESP2 `GET`/`MGET` from PostgreSQL shared memory | SQL parse/plan/execute (or prepared SQL) per query | Separate network daemon over RESP |
| **Invalidation & rollback safety** | Automatic pre-commit fences inside PostgreSQL; rollbacks preserve warm entries | Authoritative (no cache) | Manual `DEL`/TTL or async CDC; vulnerable to miss-vs-write race |
| **Write path overhead** | `3.6%–8.2%` `UPDATE` / `3.7%–5.5%` `INSERT` overhead (`3.1.0` stand) | Baseline | `28.6%–63.7%` drop when pairing SQL writes with `Valkey DEL` (`3.1.0` stand) |
| **Negative caching** | Built-in slab key tombstones cleared on committed `INSERT` | None | Application-managed |
| **Arbitrary SQL / joins / scans** | Out of scope — keep those queries on standard SQL connections | Full PostgreSQL SQL | Application-managed query keys |
| **Per-user SQL RBAC / RLS** | No per-client SQL RBAC on RESP (uses single `pg_local_cache.role` + optional/required token) | Native SQL roles & RLS | Separate ACLs |

**Pick plain PostgreSQL** for complex queries, `JOIN`s, `FOR UPDATE` / `REPEATABLE READ` isolation, or per-user RLS. **Pick external Valkey/Redis** for shared cross-node caches, TTL-based computed blobs, or rich data structures (sets, sorted sets, streams). **Pick `pg_local_cache`** when you want fast single-node primary-key reads with SQL commit-fenced invalidation and minimal write penalty.

## Quickstart

Boot the local Docker Compose demo (PostgreSQL 16 + RESP2 listener):

```bash
docker compose -f examples/compose.yaml -f examples/compose.resp.yaml up --build --wait
export REDISCLI_AUTH=DemoRespToken_0123456789abcdef0123456789
redis-cli -2 -p 56379 GET 'CRUD:pglc_demo.public.items:{"id":42}'
redis-cli -2 -p 56379 MGET \
  'CRUD:pglc_demo.public.items:{"id":42}' \
  'CRUD:pglc_demo.public.items:{"id":999999}'
```

Tear down with `docker compose -f examples/compose.yaml -f examples/compose.resp.yaml down`.

Prebuilt multi-arch (`linux/amd64`, `linux/arm64`) containers are published to GHCR (`ghcr.io/profundium/pg_local_cache:pg16`, `:latest`, and `14`–`19` `bookworm`/`alpine3.23` variants), alongside `.deb`, EL9 `.rpm`, PGXN (`pgxn install --testing`), and PGXS source builds. See [Install on PostgreSQL 14–19](docs/INSTALL_EXISTING.md).

## Measured performance (`3.1.0` baseline, build `c431bcc`)

Measured on `pg_local_cache` `3.1.0` (`c431bcc`) using `MGET` across two private-network VMs (16 vCPU Xeon Gold 6354 each, `10.4 Gbit/s`, `0.143 ms` RTT, PostgreSQL 16.15, Go/pgx, `166 B` JSON rows); not yet re-run on `3.2.0`. Full tables, methodology, and `bench/` reproduction steps live in [docs/BENCHMARKS.md](docs/BENCHMARKS.md).

| Workload | `pg_local_cache` | Baseline / comparison |
|---|---:|---|
| 1 pinned core pair (`2 vCPU`, 256 clients, 1-key Hot `MGET`) | **209,696 req/s** (`1.99` vCPU) | Valkey `io-threads=1`: `180,141` req/s · Prepared SQL: `23,200` |
| 4 pinned core pairs (`8 vCPU`, 256 clients, 1-key Hot `MGET`) | **360,968 req/s** (`5.24` vCPU) | Valkey `io-threads=8`: `357,161` req/s (`7.95` vCPU) |
| Write overhead vs plain PostgreSQL tables | **3.6%–8.2%** `UPDATE` · **3.7%–5.5%** `INSERT` | Plain SQL writes + `Valkey DEL`: `28.6%–63.7%` throughput drop |
| 120s concurrent stale probes | **0** stale entries (`82,565` reads/s Uniform) | Valkey cache-aside: `2` stale (Uniform) / `1` (Zipf) |
| 1-hour mixed soak (`252M` `MGET` + `72M` `UPDATE`) | **<= 44 kB** per-worker `RssAnon` growth (`0` errors) | Aggregate worker growth: `120 kB` across 60 samples |

*Caveat (`stale-probes-120s.jsonl`):* in the 120s Zipf probe, the `pg_local_cache` reader aborted on a harness startup-equivalence check and recorded `0` reads while writers ran `101,797/s` and the end-of-run scan verified `0` stale rows.

## Scope & non-goals (`v3.2.x` Beta)

- **Included**: PostgreSQL 14–19 (`amd64`/`arm64`), single and composite primary keys (up to 16 columns) on up to 128 permanent heap tables per instance, authenticated RESP2 `GET` and ordered `MGET` (optional auth on loopback, native TLS/mTLS + required `>= 32 B` token off-loopback), negative caching, commit-fenced DML/DDL/`OAT_DROP` invalidation, reloadable `pg_local_cache.enabled` (`SIGHUP`) kill switch, and `.deb`/`.rpm`/PGXN/GHCR packages.
- **Explicit non-goals**: arbitrary SQL query-result caching, per-user SQL RBAC or Row-Level Security over RESP (all RESP connections use `pg_local_cache.role`), caching multiple databases per PostgreSQL instance, partitioned/inherited/unlogged/temporary/foreign/RLS tables, cross-node distributed cache replication, or `REPEATABLE READ`/`FOR UPDATE` snapshot guarantees across RESP requests.

## Documentation & License

| Guide | Covers |
|---|---|
| [Quickstart](docs/QUICKSTART.md) | Boot the Docker Compose demo and verify `GET`/`MGET`, commits, and rollbacks |
| [Install on PostgreSQL 14–19](docs/INSTALL_EXISTING.md) | GHCR containers, `.deb`/`.rpm` packages, PGXN/source builds, TLS, and attaching tables |
| [RESP2 clients & batching](docs/resp.md) | `redis-cli`, Go, Node.js, and Python clients, TLS, and `GET`/`MGET` contracts |
| [Commit-fenced invalidation](docs/cache-invalidation.md) | Pre-commit fences, negative caching, rollbacks, `OAT_DROP`, and bypasses |
| [Technical reference](docs/TECHNICAL.md) | Slab layout, deferred misses, configuration GUCs, SQL API, and telemetry |
| [Upgrading](docs/UPGRADING.md) | Upgrading across 3.x releases and library resolution |
| [Benchmarks (`3.1.0`)](docs/BENCHMARKS.md) | Complete measurements, methodology, caveats, and `bench/` commands |

See [CONTRIBUTING.md](CONTRIBUTING.md) for local tests and releasing and [SECURITY.md](SECURITY.md) for security reporting.

MIT. See [LICENSE](LICENSE).
