# Try pg_local_cache locally

Run `pg_local_cache` inside an isolated PostgreSQL 16 Docker container without touching any existing host database. Requires Git and Docker Compose with `up --wait`. (Prebuilt multi-arch images are also available on GHCR — see [Install on PostgreSQL 14–19](INSTALL_EXISTING.md#prebuilt-docker-images-ghcr).)

## Start the disposable container

```bash
git clone https://github.com/profundium/pg_local_cache.git
cd pg_local_cache
docker compose -f examples/compose.yaml -f examples/compose.resp.yaml up --build --wait
```

Compose builds the extension from source and binds PostgreSQL on `127.0.0.1:55432` and RESP2 on `127.0.0.1:56379` using container-local `tmpfs`. The demo overlay enables plaintext loopback access with a fixed development token (`DemoRespToken_0123456789abcdef0123456789`) — replace both in production.

If port `55432` is already taken on your machine, export `PGLC_DEMO_PORT` before starting Compose and keep it set for the Node.js check:

```bash
export PGLC_DEMO_PORT=55433
```

## Read over RESP

Container initialization seeds 4,096 rows in `public.items` and attaches only that table to `pg_local_cache`.

```bash
export REDISCLI_AUTH=DemoRespToken_0123456789abcdef0123456789
redis-cli -2 -p 56379 GET 'CRUD:pglc_demo.public.items:{"id":42}'
redis-cli -2 -p 56379 MGET \
  'CRUD:pglc_demo.public.items:{"id":42}' \
  'CRUD:pglc_demo.public.items:{"id":7}' \
  'CRUD:pglc_demo.public.items:{"id":42}' \
  'CRUD:pglc_demo.public.items:{"id":999999}'
```

`GET` returns a single JSON string (or `(nil)`). `MGET` preserves input positions and duplicate keys: index `0` and `2` both return row `42`, while missing key `999999` returns `(nil)`.

Check worker readiness and cache hit counters from `psql`:

```bash
docker compose -f examples/compose.yaml exec -T postgres \
  psql -X -v ON_ERROR_STOP=1 -U postgres -d pglc_demo \
  -c 'SELECT local_cache.health();' \
  -c 'SELECT local_cache.stats();'
```

`local_cache.health()` reports `ready: true`. Running the `MGET` command twice increments `cache_hits` in `local_cache.stats()`.

## Check commit and rollback

With Node.js 20 or later installed locally, run the concurrent write/rollback verification script:

```bash
npm --prefix examples/node-postgres ci --ignore-scripts
npm --prefix examples/node-postgres run demo
```

The script reads over RESP2 and writes over SQL `pg`. It checks warm hits, key order preservation, invalidation after `COMMIT`, and cache preservation after `ROLLBACK`. Because RESP workers query PostgreSQL in short independent transactions under `pg_local_cache.role`, they do not see uncommitted writes from another session.

## Tear down

```bash
docker compose -f examples/compose.yaml -f examples/compose.resp.yaml down
```

Stopping Compose discards the `tmpfs` database and leaves the host untouched.

## Next steps

- Connect [Go, Node.js, or Python RESP2 clients](resp.md)
- Trace [pre-commit write invalidation](cache-invalidation.md)
- [Install on an existing PostgreSQL 14–19 server](INSTALL_EXISTING.md)
- Reproduce [3.1.0 benchmark comparisons](BENCHMARKS.md#reproduce-with-bench)
