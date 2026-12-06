# Upgrade to pg_local_cache 3.1.0

Version 3.1.0 replaces fixed-width row slots with a 64 KiB slab arena, partitions cache locks, adds an allocation-free single-key hit fast path, and defers relation-locked misses per worker.

## Upgrade from 3.0.0

The `3.0.0--3.1.0` SQL migration script is a no-op: catalog tables, attached mappings, and triggers do not change. Because the shared library and shared-memory layout changed, you must install the 3.1.0 binary and restart PostgreSQL.

1. Install the 3.1.0 package or build from source for your PostgreSQL major version.
2. Check your `postgresql.conf` against the updated 3.1.0 settings below. If you raise `max_clients` or `max_clients_per_worker`, verify the PostgreSQL process `RLIMIT_NOFILE` satisfies `min(max_clients, max_clients_per_worker) + 33`.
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

   `binary_version` must return `3.1.0`, and `health()` must show `workers_running = workers_configured`.

### Settings changed or added in 3.1.0

No 3.0.0 settings were removed or renamed; all of the settings below take effect after restart.

| Setting | Default | 3.1.0 behavior |
|---|---|---|
| `pg_local_cache.cache_entries` | `262144` | Descriptor limit (`128`–`16777216`), sized to leave at least half of `memory_budget_mb` for arena pages. Actual row count depends on payload size. |
| `pg_local_cache.lock_partitions` | `64` | Power of two (`16`–`256`). Small caches shrink partitions toward 32 descriptors/partition with a 16-partition floor. |
| `pg_local_cache.dirty_marker_entries` | `-1` (auto) | Auto formula: `min(16384, max(1024, floor(cache_entries / 4)))`; explicit `128`–`1048576`. |
| `pg_local_cache.dirty_marker_memory_mb` | `-1` (auto) | Auto formula: `min(16, max(1, floor(memory_budget_mb / 25)))` MiB; explicit `1`–`1024` MiB. |
| `pg_local_cache.max_clients_per_worker` | `64` | Range widened to `1`–`4096`; `max_clients` must not exceed `workers × max_clients_per_worker`. |
| `pg_local_cache.max_deferred_misses` | `8` | New. Bounded per-worker queue (`1`–`64`, 512 KiB buffer cap) for misses blocked on `AccessShareLock`. |

New telemetry counters added in `local_cache.stats()`, `local_cache.metrics()`, and RESP `STAT` are documented in [Metrics and health](TECHNICAL.md#sql-api-metrics-and-health).

## Upgrade from 2.x

Version 3.0.0 removed `local_cache.mget(regclass, anyarray)` and changed the return columns of `local_cache.metrics()`. Before upgrading a 2.x cluster:

1. Move application reads from SQL `local_cache.mget(...)` to authenticated [RESP2 `MGET`](resp.md) using a non-superuser worker role.
2. For non-loopback listeners, configure `pg_local_cache.tls = on` with certificates (or set `pg_local_cache.allow_plaintext_network = on` explicitly on a trusted private network). Workers refuse to bind non-loopback plaintext without it.
3. Drop or update any user views/functions that depend directly on `local_cache.metrics()` (the `2.x--3.0.0` migration avoids `CASCADE`).
4. Install 3.1.0, restart PostgreSQL, and run `ALTER EXTENSION pg_local_cache UPDATE;` — PostgreSQL chains `2.0.x -> 3.0.0 -> 3.1.0` automatically.

## Roll back to 2.0.4

There is no downgrade SQL script. To revert to 2.0.4: save your `local_cache.mapping` table list and grants, reinstall the 2.0.4 binary, restart PostgreSQL, detach every table, and recreate the extension:

```sql
SELECT local_cache.detach_table('public.items'::regclass);
DROP EXTENSION pg_local_cache;
CREATE EXTENSION pg_local_cache VERSION '2.0.4';
SELECT local_cache.attach_table('public.items'::regclass);
```

## Library resolution

`pg_local_cache.control` specifies bare `module_pathname = 'pg_local_cache'`, resolved via `dynamic_library_path` (default `$libdir`). If your server overrides `dynamic_library_path`, ensure it includes the directory holding `pg_local_cache.so`.

Archived 2.x docs: [v2.0.4/docs](https://github.com/profundium/pg_local_cache/tree/v2.0.4/docs).
