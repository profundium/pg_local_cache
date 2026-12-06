# Contributing

`pg_local_cache` targets `3.1.0` on **PostgreSQL 14–19** (`RESP2 MGET` + trigger-fenced invalidation).

## Tests and checks

- **Extension & C unit tests**:
  ```bash
  make verify-static source-test source-sanitize
  make -C tests/unit check sanitize
  pg_buildext -o shared_preload_libraries=pg_local_cache \
    -o pg_local_cache.port=0 \
    -o pg_local_cache.database=contrib_regression \
    -o pg_local_cache.role=regress_pglc_worker installcheck
  docker run --rm -v "$PWD:/repo" -w /repo ubuntu:24.04 test/ci.sh 16
  ```
- **RESP parser fuzzer & stress test**:
  ```bash
  clang -DPGLC_RESP_STANDALONE -Isrc -g -O1 -fsanitize=fuzzer,address,undefined \
    fuzz/resp_parse_fuzzer.c src/resp.c -o /tmp/resp_parse_fuzzer && \
    /tmp/resp_parse_fuzzer -max_total_time=60 fuzz/corpus/resp_parse
  python3 tests/stress_integration.py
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

English guides live in `docs/`, English blog notes in `site/blog/`, and translated copies under `site/{ru,de,es,fr,zh}/`. Build the VitePress site locally with:

```bash
pnpm --dir site install
DOCS_BASE=/pg_local_cache/ pnpm --dir site build
```

## Releasing

Run `scripts/bump-version.sh X.Y.Z`, review `CHANGELOG.md`, commit, and push tag `vX.Y.Z`.
