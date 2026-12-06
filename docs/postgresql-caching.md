# PostgreSQL caching paths compared

Every caching option in the PostgreSQL stack skips a different piece of work—and introduces a different failure mode. Instead of comparing product labels, trace **one repeated primary-key lookup** (`id = 42`) and **one concurrent `UPDATE`** through each layer.

## Where the work actually sits

| Layer | Work avoided on hit | Work remaining on hit | Who owns invalidation |
|---|---|---|---|
| `shared_buffers` + OS page cache | Disk/NVMe I/O | SQL execution, MVCC visibility checks, tuple projection, JSON serialization | PostgreSQL buffer manager (always current) |
| Prepared `SELECT ... WHERE id = ANY($1)` | SQL parsing and query planning | Executor node, MVCC snapshot checks, wire serialization | PostgreSQL (always current) |
| Materialized view | Expensive joins and aggregations | Index/heap scan of the materialized table | Manual `REFRESH MATERIALIZED VIEW` |
| External Redis / Valkey cache-aside | All PostgreSQL read CPU | Application-managed deserialization, network hop, `DEL` on write | Application code (plus TTL fallback) |
| `pg_local_cache` (`RESP2 MGET`) | SQL parser/planner, MVCC checks, `row_to_json` serialization | Partition `LWLock` lookup, CRC32C check, RESP framing over loopback/TLS | Extension triggers + `RegisterXactCallback` pre-commit fences |

## Trace one lookup against `shared_buffers`

PostgreSQL does not cache `SELECT` results. Even when every heap and index page of `public.items` sits hot in `shared_buffers`, a prepared SQL query (`SELECT row_to_json(i) FROM items i WHERE id = $1`) still acquires page pins, checks MVCC visibility (`xmax`, `xmin`, transaction commit status), extracts columns, and serializes JSON per request.

On a single pinned physical server core (2 vCPU, 256 Go clients, hot key), those per-request SQL steps capped prepared SQL at **23,200 req/s**, whereas an allocation-free `pg_local_cache` single-key `MGET` hit reached **209,696 req/s** from the same PostgreSQL host ([3.1.0 benchmarks](BENCHMARKS.md)).

The trade-off is scope:
- `shared_buffers` serves **every** SQL query, join, projection, and `REPEATABLE READ` snapshot.
- `pg_local_cache` caches **only whole rows by primary key** over RESP2 `MGET`. Ordinary `SELECT` statements never consult it.

## Trace one concurrent update against Redis cache-aside

Suppose `items.id = 42` holds `revision = 0`. A reader misses Redis, queries Postgres (`revision = 0`), and pauses before calling `SET`. Meanwhile, a writer updates Postgres to `revision = 1`, commits, and runs `DEL items:42` in Redis. When the paused reader resumes and executes `SET`, Redis stores stale `revision = 0` until the TTL expires—and under heavy concurrent updates (`unlimited` rate on 60k Uniform/Zipf keys), `1`–`2` stale sentinel entries consistently appeared in our 120-second Valkey probes.

Furthermore, adding `DEL` inside or after every write transaction pays an extra network round-trip on the writer: plain writes paired with `Valkey DEL` dropped write throughput by **28.9%–63.7%** (`UPDATE`) and **28.6%–57.8%** (`INSERT`) compared to plain PostgreSQL writes, whereas `pg_local_cache` trigger tracking lowered write throughput by **3.6%–8.2%** (`UPDATE`) and **3.7%–5.5%** (`INSERT`).

See [Commit-fenced cache invalidation](cache-invalidation.md) for how `pg_local_cache` blocks stale fills using pre-commit dirty markers.

## Choose the simplest layer that fits

- **Keep ordinary PostgreSQL + `shared_buffers`** when SQL latency already meets your budget, or when queries rely on joins, `WHERE` filters, aggregates, column projections, RLS, partitioned tables, or `SELECT ... FOR UPDATE`.
- **Use Redis or Valkey** when you need TTL-expiring ephemeral keys, sorted sets/counters/streams, pub/sub, cross-database caching, or reads that must scale independently across separate cache nodes.
- **Use `pg_local_cache`** when PostgreSQL stays the single database of record, workloads hammer complete rows by primary key, and stale cache-aside fills on concurrent writes are unacceptable.
