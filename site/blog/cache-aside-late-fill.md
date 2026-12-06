---
layout: doc
sidebar: false
aside: false
prev: false
next: false
lang: en
translation_key: blog-cache-aside-late-fill
title: "The late-fill race in PostgreSQL cache-aside"
description: Why deleting a cache key after an UPDATE still leaves room for stale values, and how pre-commit publication fences close the window in pg_local_cache 3.1.0.
date: "2026-09-22"
last_modified_at: "2026-12-06"
topic: correctness
---

# The late-fill race in PostgreSQL cache-aside {#cache-invalidation-and-the-late-fill-race}

"Delete the cache key after committing the database update" fails under concurrency for one simple reason: `DEL` removes keys already in the cache, not in-flight database reads that have not written to the cache yet.

## Trace the race step by step {#two-requests}

Suppose `items.id = 42` sits at `revision = 0`, and Reader A misses the external cache:

| Step | Reader A | Writer B |
|---|---|---|
| 1 | Misses cache, reads `revision = 0` from PostgreSQL | — |
| 2 | Pauses before writing to cache | Updates row `42` to `revision = 1` |
| 3 | — | Commits transaction and runs `DEL` |
| 4 | Wakes up and writes stale `revision = 0` to cache | — |
| 5 | Every later reader sees stale `revision = 0` | — |

Adding a TTL caps how long step 5 lasts; it does not prevent step 4. Moving `DEL` before `COMMIT` merely flips the window so a concurrent reader reloads `revision = 0` from the still-uncommitted snapshot.

## Why publication must check a fence {#publication}

In `pg_local_cache` 3.1.0, attached tables carry extension-owned triggers that collect dirty primary keys inside the writer transaction and register pre-commit fences via `RegisterXactCallback`:

1. When Writer B enters pre-commit, cached entries for dirty keys are marked invalid, and missing-entry keys receive a **dirty-key marker** in partition memory.
2. When Reader A finishes its SPI query and tries to publish `revision = 0`, the worker compares its captured read generation against the partition's current fence generation and checks for an active dirty marker.
3. Because Writer B published its fence first, Reader A drops its cache write (still returning the snapshot row it read) rather than poisoning shared memory.

See [Commit-fenced cache invalidation](../docs/cache-invalidation.md) for how marker overflow widens cleanly to relation-level and global fences.

## Check both `COMMIT` and `ROLLBACK` {#test-transactions}

You can reproduce both cases in two terminals against the [local quickstart](../docs/QUICKSTART.md):

1. Warm key `42` via `MGET`, then start `BEGIN; UPDATE public.items SET revision = revision + 1 WHERE id = 42;` in `psql`.
2. While the write stays uncommitted, RESP readers continue to see the prior committed revision (`READ COMMITTED`), while the writer's own SQL session sees its uncommitted change.
3. Run `ROLLBACK;` — the pre-commit callback discards local dirty keys so the warm entry stays valid. Run `COMMIT;` instead — the pre-commit fence invalidates key `42`, and the next `MGET` refills the new revision.

## Watch the next cache up the stack {#application-cache}

Database-side invalidation cannot clear a request-local `DataLoader` or in-process `Map` inside your Node.js or Go service. Keep request memoization strictly scoped to a single request or clear affected loader keys explicitly after any mutation.
