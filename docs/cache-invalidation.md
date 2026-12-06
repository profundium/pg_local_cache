# Commit-fenced cache invalidation

External cache-aside systems suffer from a well-known race: Reader A misses the cache and loads revision `0` from Postgres, pauses, Writer B commits revision `1` and deletes the cache key, and then Reader A wakes up and writes revision `0` into the empty slot.

`pg_local_cache` prevents that race inside PostgreSQL using extension-owned triggers and a pre-commit transaction callback (`RegisterXactCallback`).

<!-- vp-replace:ReadWriteTraceDiagram -->
<picture>
  <source media="(prefers-color-scheme: dark)" srcset="diagrams/write-invalidation-dark.svg">
  <source media="(prefers-color-scheme: light)" srcset="diagrams/write-invalidation.svg">
  <img src="diagrams/write-invalidation.svg" alt="Commit-fenced write invalidation sequence showing triggers, RegisterXactCallback pre-commit fences, rollback preservation, and late-fill guard" width="100%">
</picture>
<!-- /vp-replace -->

## How the fence works across commit and rollback

When a table is attached with `local_cache.attach_table()`, `pg_local_cache` installs three `ALWAYS` triggers (`_statement_guard`, `_row_invalidate`, `_truncate_invalidate`) plus two DDL event triggers (`_ddl_invalidate`, `_sql_drop_invalidate`).

1. **During a write transaction**: Row and statement triggers record deduplicated dirty keys in transaction-local memory (up to `pg_local_cache.max_dirty_keys`, default `4096`). While the transaction stays open, other sessions reading via RESP still see the last committed version; the cache is untouched so a rollback costs nothing.
2. **At `ROLLBACK` before pre-commit**: The transaction discards its local dirty-key list. Existing valid cache entries remain warm.
3. **At pre-commit**: `RegisterXactCallback` publishes a keyed fence for every dirty key:
   - Cached entries for those keys are marked invalid immediately.
   - Keys without a cached entry receive a **dirty-key marker** that blocks any concurrent in-flight SPI miss from publishing an older snapshot into shared memory.
   - Any concurrent SPI fill started before the current generation fails its publication fence check and drops the write to cache (though it still returns the row it read).
4. **If capacity overflows**: If transaction-local dirty keys or partition marker slots are exhausted, invalidation widens automatically to a relation-level fence, and if relation slots are exhausted, to a global cache fence. None of these fallback paths allocate unbounded memory or acquire a single global cache lock.

> **Abort after pre-commit publication:** If a transaction aborts *after* pre-commit fence publication (for example, a deferred constraint violation or disk-full error during commit), the published invalidations stay in place. The next RESP read falls back to PostgreSQL and refills cleanly.

## Verify commit and rollback with two sessions

Boot the [local demo](QUICKSTART.md) and read row `42`:

```bash
export REDISCLI_AUTH=DemoRespToken_0123456789abcdef0123456789
redis-cli -2 -p 56379 MGET 'CRUD:pglc_demo.public.items:{"id":42}'
```

In `psql`, start an update without committing yet:

```sql
BEGIN;
UPDATE public.items SET revision = revision + 1 WHERE id = 42;
```

While the transaction is open, repeating `MGET` returns the prior committed row (`READ COMMITTED`). If you run `ROLLBACK;`, the warm entry stays valid. If you run `COMMIT;`, the pre-commit fence invalidates key `42` and the next `MGET` refills the committed row from PostgreSQL.

## Deliberate bypasses and transaction boundaries

- **Kill switch (`pg_local_cache.enabled = off`)**: Reloaded via `SIGHUP`. Workers bypass shared cache and read directly from PostgreSQL until re-enabled (which bumps the global epoch).
- **Active dirty fence**: While a keyed, relation, or global fence blocks admission, reads query PostgreSQL directly.
- **Oversized rows**: Payloads between `16 KiB` (`PGLC_ARENA_MAX_BLOCK`) and `65,536` bytes (`PGLC_RESPONSE_VALUE_MAX`) cannot enter the slab arena; they still return over RESP2 from PostgreSQL without being cached.
- **Session isolation**: RESP workers run short independent transactions under `pg_local_cache.role`. They never inherit an application session's uncommitted writes, `REPEATABLE READ` snapshot, or `SELECT ... FOR UPDATE` locks — keep those inside ordinary SQL.

Check `local_cache.stats()` (`dirty_marker_fallbacks_total`, `dirty_key_limit_fallbacks`, `invalidations_total`) and `local_cache.health()` to inspect fence activity; see [Metrics and health](TECHNICAL.md#sql-api-metrics-and-health).
