---
layout: home

hero:
  name: pg_local_cache
  text: Commit-fenced row cache inside PostgreSQL
  tagline: Beta pre-production release. Shared-memory whole-row cache for PostgreSQL 14–19 with authenticated RESP2 GET/MGET, negative caching, and trigger-fenced invalidation.
  image:
    light: /logo.svg
    dark: /logo-dark.svg
    alt: pg_local_cache logo
  actions:
    - theme: brand
      text: Quickstart
      link: /QUICKSTART
    - theme: alt
      text: Technical Reference
      link: /TECHNICAL
    - theme: alt
      text: Benchmarks
      link: /BENCHMARKS
    - theme: alt
      text: GitHub
      link: https://github.com/profundium/pg_local_cache

features:
  - title: Transaction-safe invalidation
    details: Extension-owned triggers, RegisterXactCallback, and OAT_DROP hooks publish pre-commit dirty fences so rollbacks keep warm entries and in-flight misses never publish stale rows.
  - title: Bounded shared memory & negative hits
    details: Preallocates descriptors, 64 KiB slab arenas, and CRC32C payload checks inside a postmaster budget, storing missing PKs as zero-payload slab tombstones until a committed INSERT.
  - title: Authenticated RESP2 GET & MGET
    details: Serves single-key and batched primary-key lookups directly from PostgreSQL background workers over TCP or TLS with optional mTLS, plus prebuilt multi-arch GHCR images.
  - title: Explicit scope & SQL bypasses
    details: Targets single-instance PK whole-row reads (not arbitrary SQL queries or per-user RLS over RESP); warm-table misses, 8–64 KiB rows, and SIGHUP bypasses query SQL cleanly while hard limits return explicit RESP errors.
---
