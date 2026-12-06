---
layout: doc
sidebar: false
aside: false
prev: false
next: false
lang: en
translation_key: blog-measure-postgresql-row-cache
title: "Measuring a PostgreSQL row cache without fooling yourself"
description: Match result contracts first, isolate one workload dimension at a time, and reproduce pg_local_cache 3.1.0 benchmarks with bench/ and benchmark_report.py.
date: "2026-09-22"
last_modified_at: "2026-12-06"
topic: performance
---

# Measuring a PostgreSQL row cache without fooling yourself {#when-a-postgresql-row-cache-helps}

Even when PostgreSQL serves every page out of `shared_buffers`, a prepared primary-key `SELECT` still pins buffer pages, checks MVCC visibility, projects columns, and serializes rows. `pg_local_cache` shifts eligible whole-row reads to an authenticated RESP2 `MGET` worker reading preallocated shared memory—while adding key canonicalization, partition `LWLock` probes, and CRC32C verification.

Whether that trade comes out ahead depends on your actual request contract.

## Match the exact result contract first {#result-contract}

Before comparing numbers:

1. **Match the columns and serialization**: Comparing a 2-column SQL projection against a serialized full-row JSON payload measures different payloads, not the same read path.
2. **Match batch ordering and missing keys**: If callers expect one output element per input key (preserving duplicates and `NULL`/`nil` gaps), include `WITH ORDINALITY` or client-side re-alignment in the SQL baseline. See `examples/node-postgres/queries.mjs` for how the Node harness aligns both paths identically.

## Vary one dimension at a time {#workload-dimensions}

| Experiment | Hold fixed | What it isolates |
|---|---|---|
| Warm repeated hits | Key set, payload size, client count | Pure hit path vs prepared SQL execution |
| Cold or absent keys | Zipf/Uniform distribution, batch size | SPI miss path and negative-entry reuse |
| Batch width (`1`, `16`, `64`) | Total keys requested, payload bytes | Round-trip reduction vs 66,560 B reply cap |
| Concurrent writers | Reader concurrency, `synchronous_commit` | Trigger overhead, marker fences, and stale-read rate |
| Wide rows (`> 16 KiB`) | Key distribution, connection count | Slab-arena bypass threshold (`PGLC_ARENA_MAX_BLOCK`) |

Inspect `local_cache.stats()` deltas alongside throughput: a high `fast_path_fallback_mapping_shape` or `arena_admission_rejections_total` points to schema or budget mismatches rather than network bottlenecks.

## Reproduce and report raw runs {#shared-runner}

For multi-core and pinned-core comparisons against Valkey and prepared SQL, run the 3.1.0 Python suite in `bench/`:

```bash
PGLC_SERVER_CPUS=0-1 REPEATS=5 BATCHES=1 CLIENTS=256 KEY_SPACES=0,100000 \
  python3 bench/run_bench.py pinned.jsonl
```

For quick single-machine checks against the local Docker Compose stack, run the Node runner and format its schema-validated JSON output:

```bash
node examples/node-postgres/benchmark.mjs > comparison.json
python3 scripts/benchmark_report.py comparison.json
```

Record the extension build ID, PostgreSQL version, CPU pinning, `p99` tail latency, and server CPU alongside throughput—and publish the raw JSONL/JSON runs rather than a single cherry-picked repetition. See [Benchmarks (3.1.0)](../docs/BENCHMARKS.md) for the full stand report.
