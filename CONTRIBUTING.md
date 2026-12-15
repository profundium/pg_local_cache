# Contributing

`pg_local_cache` targets **PostgreSQL 14–19** (`RESP2 GET/MGET` + trigger-fenced invalidation).

## Tests and checks

- **Extension & C unit tests**:
  ```bash
  make verify-static source-test source-sanitize
  make -C test/unit check sanitize
  pg_buildext -o shared_preload_libraries=pg_local_cache \
    -o pg_local_cache.port=0 \
    -o pg_local_cache.database=contrib_regression \
    -o pg_local_cache.role=regress_pglc_worker installcheck
  make docker-smoke
  ```
- **RESP parser fuzzer & Go integration tests**:
  ```bash
  clang -DPGLC_RESP_STANDALONE -DPGLC_KEY_CODEC_STANDALONE -Isrc -g -O1 \
    -fsanitize=fuzzer,address,undefined \
    test/fuzz/resp_parse_fuzzer.c src/resp.c src/key_codec.c -o /tmp/resp_parse_fuzzer && \
    /tmp/resp_parse_fuzzer -max_total_time=60 test/fuzz/corpus/resp_parse
  cd test/integration && go test -v -run '^TestStress$' .
  ```
- **Node.js example**:
  ```bash
  # Export PGLC_DEMO_PG=14..19 to test another PostgreSQL major version (default: 16).
  docker compose -f examples/compose.yaml -f examples/compose.resp.yaml up --build --wait
  npm --prefix examples/node-postgres ci --ignore-scripts
  npm --prefix examples/node-postgres run demo
  docker compose -f examples/compose.yaml -f examples/compose.resp.yaml down
  ```

## Documentation site

English documentation lives in `docs/`. Build the VitePress site locally with:

```bash
pnpm --dir docs install
DOCS_BASE=/pg_local_cache/ pnpm --dir docs build
```

## Releasing

Merging conventional commits into `master` opens or updates the `release-please` PR, which bumps `.release-please-manifest.json`, `CHANGELOG.md`, `pg_local_cache.control`, `src/pg_local_cache.h`, `META.json`, `rpm/pg_local_cache.spec`, and `compose.yaml`. Because `release-please` force-updates its branch whenever `master` advances, wait until no other PRs are landing and then finalize the release PR for `X.Y.Z`:

1. Add the extension upgrade script `sql/pg_local_cache--<prev>--X.Y.Z.sql` and rename `sql/pg_local_cache--<prev>.sql` to `sql/pg_local_cache--X.Y.Z.sql`.
2. Prepend a matching `pg-local-cache (X.Y.Z-1)` entry to `debian/changelog` (for example with `dch -v X.Y.Z-1 "New upstream release."`).
3. Wait for all CI checks (including `make verify-static`) to pass, then merge the release PR. `.github/workflows/release.yml` tags `vX.Y.Z`, builds source/deb/rpm archives with provenance, pushes multi-arch GHCR images, and publishes to PGXN.
