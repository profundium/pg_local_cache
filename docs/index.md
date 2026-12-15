---
layout: home

hero:
  name: pg_local_cache
  text: Commit-fenced row cache inside PostgreSQL
  tagline: Shared-memory whole-row cache for PostgreSQL 14–19 with authenticated RESP2 GET/MGET and trigger-fenced invalidation. Beta status.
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
      text: GitHub
      link: https://github.com/profundium/pg_local_cache

features:
  - title: Transaction-safe invalidation
    details: Extension-owned triggers and RegisterXactCallback publish pre-commit dirty fences so rollbacks leave warm entries intact and in-flight misses never publish stale rows.
  - title: Bounded shared memory
    details: Preallocates descriptors, partitioned slab arenas, and open-addressed hash buckets inside a fixed postmaster memory budget with CRC32C payload verification.
  - title: Authenticated RESP2 GET & MGET
    details: Serves single-key and batched primary-key lookups directly from PostgreSQL background workers over TCP or TLS with optional mTLS.
  - title: Explicit PostgreSQL fallbacks
    details: Uncached rows, large payloads, blocked locks, and SIGHUP cache bypasses fall back to PostgreSQL cleanly without unbounded queues or external cache-aside daemons.
---
