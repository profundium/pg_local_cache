# Technical reference

Internal limits, shared-memory sizing, SQL functions, RESP2 commands, and configuration GUCs for `pg_local_cache` 3.1.0. Setup steps live in [Install on PostgreSQL 14–19](INSTALL_EXISTING.md).

## Supported tables and keys

`local_cache.attach_table(regclass, p_writable boolean DEFAULT false, p_namespace text DEFAULT NULL)` accepts **permanent ordinary heap tables** (`relkind = 'r'`, `relpersistence = 'p'`) with a valid `NOT NULL` primary key (up to `128` mapped tables per database).

- **Unsupported table classes**: partitioned tables, inherited tables, tables with Row-Level Security (`relrowsecurity`), temporary, unlogged, foreign, and extension-owned tables.
- **Naming constraint**: database, schema, and table names cannot contain `.` or `:`.
- **Primary-key types**: `smallint` (`int2`), `integer` (`int4`), `bigint` (`int8`), `text`, `varchar`, `char` (`bpchar`) with deterministic collations, and `uuid` — single or composite up to **16 columns** using default btree operator classes.

After altering mapped columns or primary keys via DDL, run `SELECT local_cache.reconcile_table('public.items'::regclass);` or `local_cache.reconcile_all()`.

## Read path and deferred locked misses

<!-- vp-replace:ReadWriteTraceDiagram -->
<picture>
  <source media="(prefers-color-scheme: dark)" srcset="diagrams/read-path-dark.svg">
  <source media="(prefers-color-scheme: light)" srcset="diagrams/read-path.svg">
  <img src="diagrams/read-path.svg" alt="pg_local_cache RESP2 MGET read path: fast-path hits, single-flight SPI misses, deferred lock queue, and enabled=off bypass" width="100%">
</picture>
<!-- /vp-replace -->

1. **Key canonicalization**: Each RESP `MGET` key (`CRUD:<db>.<schema>.<table>:<json pk>`) is validated and canonicalized before lookup.
2. **Allocation-free single-key fast path**: Single-key `MGET` lookups on a 1-column `int2`, `int4`, `int8`, `text`, or unbounded `varchar` primary key scan JSON and serialize RESP replies directly from shared memory without per-request heap allocation (`text` requires a `UTF8` database). Multi-key requests, composite/UUID/bounded-varchar keys, and non-fast cache states use the general path.
3. **Single-flight SPI misses**: Cache misses take a bounded per-key load lease (`singleflight_wait_ms`, default `25 ms`), query PostgreSQL via SPI in a short independent transaction under `pg_local_cache.role`, and publish to shared memory only if the read fence generation still matches.

### Deferred misses when `AccessShareLock` is busy

Before entering SPI on a miss, the worker requests `AccessShareLock` on the source table with `dontWait`. If another backend holds a conflicting lock (e.g. `ALTER TABLE` or `LOCK TABLE`), the worker releases its load claim, aborts its short transaction, and moves the request into a per-worker deferred-miss queue instead of stalling other clients on the same event loop:

- Capacity: up to `pg_local_cache.max_deferred_misses` requests per worker (default `8`, range `1`–`64`), capped at **512 KiB** of retained input bytes per worker, at most one deferred request per client. Overflow returns `-ERR busy: relation locked, retry`.
- Deadlines: Queue time counts against the request's `statement_timeout_ms` deadline; expiration returns `-ERR GET deadline exceeded` or `-ERR MGET deadline exceeded`.
- Scope: Only the initial relation `AccessShareLock` is deferred. Downstream catalog locks or conflicting concurrent writes during SPI remain bounded by `lock_timeout_ms` and `statement_timeout_ms`.

## Transaction consistency

See [Commit-fenced cache invalidation](cache-invalidation.md) for the full write/rollback trace. Mapped tables receive three `ALWAYS` triggers (`_statement_guard`, `_row_invalidate`, `_truncate_invalidate`) and two database event triggers (`_ddl_invalidate`, `_sql_drop_invalidate`). Pre-commit dirty markers block concurrent fills from publishing stale snapshots; `ROLLBACK` before pre-commit discards transaction-local dirty keys without touching warm cache entries.

## Shared memory layout and GUCs

<!-- vp-replace:SlabArenaDiagram -->
<picture>
  <source media="(prefers-color-scheme: dark)" srcset="diagrams/slab-arena-dark.svg">
  <source media="(prefers-color-scheme: light)" srcset="diagrams/slab-arena.svg">
  <img src="diagrams/slab-arena.svg" alt="pg_local_cache partitioned shared-memory architecture: descriptors, 64 KiB slab pages (256 B to 16 KiB), and CRC32C payload frames" width="100%">
</picture>
<!-- /vp-replace -->

At postmaster startup, `pg_local_cache` preallocates all descriptors, hash buckets, dirty markers, and worker/client structures inside `pg_local_cache.memory_budget_mb` (default `384` MiB). Admission failures and evictions never allocate beyond that budget; uncached rows fall back to PostgreSQL.

- **Descriptors vs arena bytes**: `cache_entries` (default `262144`) bounds descriptor structs (`<= 128 B` each), reserving at least half of `memory_budget_mb` for 64 KiB slab pages (block classes `256 B` through `16 KiB`). Negative hits store keys only.
- **Payload size split**: Rows whose encoded payload fits within **8 KiB** (`8,156` bytes of serialized JSON plus a 36-byte payload header; entries whose `key + value` exceeds `8 KiB` use the `16 KiB` slab class) live in the slab arena; larger rows up to **65,536 bytes** bypass shared cache and stream directly from PostgreSQL over RESP.
- **Partitioning**: `lock_partitions` (default `64`, power of two `16`–`256`) splits locks, open-addressed indexes (`64` max probes), dirty markers, and arenas. Small budgets scale partitions down toward 32 descriptors/partition with a 16-partition floor.
- **Automatic dirty-marker sizing (`-1`)**: `min(16384, max(1024, floor(cache_entries / 4)))` entries and `min(16, max(1, floor(memory_budget_mb / 25)))` MiB of marker key memory.

### Configuration settings (GUCs)

Every setting except `pg_local_cache.enabled` (`SIGHUP`) is `PGC_POSTMASTER` and requires a PostgreSQL restart.

| Setting | Default | Valid range | Scope |
|---|---|---|---|
| `pg_local_cache.enabled` | `on` | `on` / `off` | `SIGHUP` kill switch |
| `pg_local_cache.port` | `6380` | `0`–`65535` (`0` = diagnostics/tests only) | Restart |
| `pg_local_cache.bind_address` | `127.0.0.1` | IPv4 address | Restart |
| `pg_local_cache.database` | `postgres` | Target database name | Restart |
| `pg_local_cache.role` | `local_cache_worker` | Non-superuser `LOGIN` role | Restart |
| `pg_local_cache.allow_superuser` | `off` | `on` / `off` (dev only) | Restart |
| `pg_local_cache.auth_token_file` | empty | Mode `0400` / `0600` token file | Restart |
| `pg_local_cache.auth_token` | empty | Inline token (dev only) | Restart |
| `pg_local_cache.allow_plaintext_network` | `off` | `on` / `off` (non-loopback requires >= 32 B token) | Restart |
| `pg_local_cache.tls` | `off` | `on` / `off` (requires OpenSSL) | Restart |
| `pg_local_cache.tls_cert_file` | empty | Server PEM certificate | Restart |
| `pg_local_cache.tls_key_file` | empty | Server PEM private key (`0600` / `0640`) | Restart |
| `pg_local_cache.tls_ca_file` | empty | Client CA PEM (enables mTLS) | Restart |
| `pg_local_cache.tls_min_protocol_version` | `TLSv1.2` | `TLSv1.2` / `TLSv1.3` | Restart |
| `pg_local_cache.workers` | `4` | `1`–`32` | Restart |
| `pg_local_cache.max_clients` | `256` | `1`–`4096` (`<= workers * max_clients_per_worker`) | Restart |
| `pg_local_cache.max_clients_per_worker` | `64` | `1`–`4096` | Restart |
| `pg_local_cache.max_pipeline_commands` | `256` | `1`–`4096` | Restart |
| `pg_local_cache.memory_budget_mb` | `384` | `64`–`8192` MiB | Restart |
| `pg_local_cache.cache_entries` | `262144` | `128`–`16777216` descriptors | Restart |
| `pg_local_cache.lock_partitions` | `64` | Power of two, `16`–`256` | Restart |
| `pg_local_cache.relation_states` | `1024` | `128`–`8192` | Restart |
| `pg_local_cache.dirty_marker_entries` | `-1` | `-1` (auto) or `128`–`1048576` | Restart |
| `pg_local_cache.dirty_marker_memory_mb` | `-1` | `-1` (auto) or `1`–`1024` MiB | Restart |
| `pg_local_cache.max_dirty_keys` | `4096` | `128`–`16384` per writer tx | Restart |
| `pg_local_cache.idle_timeout_ms` | `300000` | `1000`–`86400000` ms | Restart |
| `pg_local_cache.statement_timeout_ms` | `2000` | `100`–`60000` ms | Restart |
| `pg_local_cache.lock_timeout_ms` | `250` | `10`–`60000` ms | Restart |
| `pg_local_cache.singleflight_wait_ms` | `25` | `0`–`1000` ms | Restart |
| `pg_local_cache.max_deferred_misses` | `8` | `1`–`64` per worker | Restart |

Each worker enforces soft `RLIMIT_NOFILE >= min(max_clients, max_clients_per_worker) + 33`; raise `LimitNOFILE` / container `nofile` limits before scaling client slots.

## RESP2 command surface

- **Key format**: `CRUD:<db>.<schema>.<table>:<json pk>`
- **Data commands**: `MGET` (1–1,024 keys; 65,536 B max request; 66,560 B max reply), `SET`, and `DEL` (write commands require `p_writable => true` on `attach_table` and execute SPI `INSERT`/`DELETE`).
- **Control & diagnostics**: `AUTH [username] <token>` (5 consecutive failures close the connection), `INVALIDATE <scope>` (`CRUD`, `CRUD:<db>`, `CRUD:<db>.<schema>.<table>`, or single key), `STAT` / `STATS`, `PING`, `ECHO`, `HELLO 2`, `INFO`, `QUIT`, `CLIENT SETINFO|SETNAME|GETNAME|ID`, `COMMAND`, `SELECT 0`.

## Security model

- RESP TLS is configured solely via `pg_local_cache.tls_*`, independent of PostgreSQL `ssl_*`.
- Non-loopback plaintext requires explicit `pg_local_cache.allow_plaintext_network = on` and a token `>= 32` bytes.
- All RESP clients share the single configured PostgreSQL `pg_local_cache.role` (`NOSUPERUSER` enforced unless `allow_superuser = on`); per-client PostgreSQL RBAC is not evaluated on RESP connections.

## Cache kill switch

Setting `pg_local_cache.enabled = off` and reloading via `pg_ctl reload` / `SELECT pg_reload_conf()` disables shared-memory cache reads asynchronously at RESP command boundaries. `MGET` falls back to PostgreSQL; `SET` and `DEL` continue writing through SQL. Re-enabling increments the global cache epoch before workers resume serving cached rows.

## SQL API, metrics, and health

All functions live in schema `local_cache` with `REVOKE ALL ... FROM PUBLIC`:

- `local_cache.attach_table(regclass, p_writable boolean DEFAULT false, p_namespace text DEFAULT NULL) -> jsonb`
- `local_cache.detach_table(regclass) -> boolean`
- `local_cache.reconcile_table(regclass) -> jsonb`, `local_cache.reconcile_all() -> integer`
- `local_cache.invalidate(namespace text) -> bigint`
- `local_cache.health() -> jsonb` — reports `ready`, `workers_running`, `workers_configured`, `cache_enabled`, and mapping convergence.
- `local_cache.stats() -> jsonb` & `local_cache.metrics() -> TABLE (...)` (40 typed `bigint` columns).

Key 3.1.0 telemetry fields in `stats()` / `metrics()` / RESP `STAT`:

| Group | Fields |
|---|---|
| Fast path & hits | `cache_hits`, `cache_misses`, `negative_hits`, `fast_path_hits`, `fast_path_fallbacks`, `fast_path_fallback_key_form`, `fast_path_fallback_mapping_shape`, `fast_path_fallback_multi_key`, `fast_path_fallback_cache_state` |
| Slab arena & budget | `cache_memory_capacity_bytes`, `cache_memory_used_bytes`, `cache_fragmentation_bytes`, `arena_admission_rejections_total` |
| Dirty markers & fences | `dirty_marker_capacity`, `dirty_marker_entries`, `dirty_marker_highwater`, `dirty_marker_fallbacks_total`, `dirty_marker_entries_effective`, `dirty_marker_memory_mb_effective`, `dirty_marker_memory_capacity_bytes`, `dirty_key_limit_fallbacks` |
| Workers & TLS | `lock_partitions`, `max_clients_per_worker`, `client_slots`, `tls_handshakes_total`, `tls_handshake_failures_total` |
| Worker-local RESP `STAT` | `deferred_misses_total`, `deferred_misses_current`, `deferred_timeouts_total`, `deferred_rejections_total` |
