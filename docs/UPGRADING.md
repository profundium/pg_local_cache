# Upgrade to pg_local_cache 3.2.0

The `3.1.0 -> 3.1.1 -> 3.2.0` SQL migrations are no-ops on catalog objects; `3.2.0` adds RESP2 `GET <key>`, `OAT_DROP` extension/mapping drop invalidation with subtransaction rollback tracking, stricter auth token file checks, and worker IO/AUTH deadline hardening. Version `3.1.0` introduced the 64 KiB slab arena, partitioned locks, single-key fast path, and per-worker deferred locked misses.

## Upgrade from 3.x

Because the shared library and RESP worker internals changed across 3.x releases, install the `3.2.0` binary and restart PostgreSQL.

1. Install the `3.2.0` package or build from source for your PostgreSQL major version.
2. Check your `postgresql.conf` against the 3.1.0+ settings below. If you raise `max_clients` or `max_clients_per_worker`, verify the PostgreSQL process `RLIMIT_NOFILE` satisfies `min(max_clients, max_clients_per_worker) + 33`.
3. Restart PostgreSQL so the postmaster loads the new shared library.
4. Connect to each database where the extension is installed as a superuser and record the version bump:

   ```sql
   ALTER EXTENSION pg_local_cache UPDATE;
   ```

5. Confirm the running shared library and workers match:

   ```sql
   SELECT current_setting('pg_local_cache.binary_version');
   SELECT local_cache.health();
   ```

   `binary_version` must match `3.2.0` (the target `pg_local_cache` release), and `health()` must show `workers_running = workers_configured`.

### Settings introduced in 3.1.0 (unchanged in 3.2.0)

No 3.0.0 settings were removed or renamed; all of the settings below take effect after restart.

| Setting | Default | 3.1.0 behavior |
|---|---|---|
| `pg_local_cache.cache_entries` | `262144` | Descriptor limit (`128`–`16777216`). Default sizing targets at least half of `memory_budget_mb` for arena pages; custom values are bounded by fitting inside the budget. |
| `pg_local_cache.lock_partitions` | `64` | Power of two (`16`–`256`). Small caches shrink partitions toward 32 descriptors/partition with a 16-partition floor. |
| `pg_local_cache.dirty_marker_entries` | `-1` (auto) | Auto formula: `min(16384, max(1024, floor(cache_entries / 4)))`; explicit `128`–`1048576`. |
| `pg_local_cache.dirty_marker_memory_mb` | `-1` (auto) | Auto formula: `min(16, max(1, floor(memory_budget_mb / 25)))` MiB; explicit `1`–`1024` MiB. |
| `pg_local_cache.max_clients_per_worker` | `64` | Range widened to `1`–`4096`; `max_clients` must not exceed `workers × max_clients_per_worker`. |
| `pg_local_cache.max_deferred_misses` | `8` | New. Bounded per-worker queue (`1`–`64`, 512 KiB buffer cap) for misses blocked on `AccessShareLock`. |

New telemetry counters added in `local_cache.stats()` and RESP `STAT` are documented in [Metrics and health](TECHNICAL.md#sql-api-metrics-and-health).

## Library resolution

`pg_local_cache.control` specifies bare `module_pathname = 'pg_local_cache'`, resolved via `dynamic_library_path` (default `$libdir`). If your server overrides `dynamic_library_path`, ensure it includes the directory holding `pg_local_cache.so`.
