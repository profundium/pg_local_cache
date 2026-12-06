# Contributing to pg_local_cache

Extension code, SQL migrations, tests, and documentation target `pg_local_cache` **3.1.0** on **PostgreSQL 14–19** (`RESP2 MGET` + trigger-fenced invalidation).

## Checks before merging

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
- **RESP parser fuzzing (libFuzzer)**:
  ```bash
  clang -DPGLC_RESP_STANDALONE -Isrc -g -O1 -fsanitize=fuzzer,address,undefined \
    fuzz/resp_parse_fuzzer.c src/resp.c -o /tmp/resp_parse_fuzzer && \
    /tmp/resp_parse_fuzzer -max_total_time=60 fuzz/corpus/resp_parse
  ```
- **Concurrency & stale-read stress test**:
  ```bash
  python3 tests/stress_integration.py
  ```
  Tune with `PGLC_STRESS_SECONDS`, `PGLC_STRESS_KEYS`, `PGLC_STRESS_WRITERS`, and `PGLC_STRESS_READERS`.
- **Node.js example smoke**:
  ```bash
  docker compose -f examples/compose.yaml -f examples/compose.resp.yaml up --build --wait
  npm --prefix examples/node-postgres ci --ignore-scripts
  npm --prefix examples/node-postgres run demo
  docker compose -f examples/compose.yaml -f examples/compose.resp.yaml down
  ```
  For PostgreSQL 14, 15, 17, 18, or 19, export `PGLC_DEMO_PG` before starting Compose.

## Building and verifying the documentation site (VitePress)

English source guides live in `docs/`, English blog articles live in `site/blog/`, and translated counterparts live under `site/{ru,de,es,fr,zh}/{docs,blog}/`. Build and validate locally:

```bash
pnpm --dir site install
DOCS_BASE=/pg_local_cache/ pnpm --dir site build
```

During `pnpm --dir site build`, `site/scripts/prepare-content.mjs` copies `docs/*.md` into `site/docs/`, generates `site/.vitepress/data/benchmarks-3.1.0.json` from `docs/benchmarks/3.1.0/*.jsonl`, builds Atom feeds and redirect stubs, and outputs static HTML to `site/.vitepress/dist/`.

## Translation and content rules

- Keep all 6 locales (`en`, `ru`, `de`, `es`, `fr`, `zh`) aligned on filenames, section structure, and fenced code blocks. English `docs/*.md` stay plain GitHub-clean Markdown (no frontmatter, no `{#id}` suffixes, and GitHub-native SVGs/tables inside `<!-- vp-replace:... -->` fences) while `site/scripts/prepare-content.mjs` injects VitePress frontmatter and Vue components into `site/docs/*.md`.
- Never invent performance numbers or drop methodology caveats; all homepage and explorer benchmark numbers come from `docs/benchmarks/3.1.0/*.jsonl`.

## Analytics

The public documentation site uses Google Analytics (`G-MHQBYKWZ7W`). It tracks `copy_code` (`code_kind`, `copy_result`), `repo_click` (`link_url`, `transport_type: beacon`), and `download_click` (`link_url`, `destination`, `transport_type: beacon`), where `code_kind` is `install`, `sql`, `resp`, or `other` and `destination` is `github_release`, `pgxn`, `pigsty`, or `other`. Copied code is never sent, and the extension itself has no telemetry.

## Releasing

Run `scripts/bump-version.sh X.Y.Z`, review `CHANGELOG.md`, commit, and push tag `vX.Y.Z`.
