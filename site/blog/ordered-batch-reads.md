---
layout: doc
sidebar: false
aside: false
prev: false
next: false
lang: en
translation_key: blog-ordered-batch-reads
title: "Preserving order and duplicates in batch row reads"
description: Why SQL WHERE id = ANY($1) scrambles batch positions, how WITH ORDINALITY restores them in SQL, and what RESP2 MGET guarantees.
date: "2026-09-22"
last_modified_at: "2026-12-06"
topic: application
---

# Preserving order and duplicates in batch row reads {#batch-reads-need-a-result-contract}

Replacing an N+1 loop of primary-key queries with `WHERE id = ANY($1::bigint[])` cuts round-trips—but quietly breaks callers that expect a 1-to-1 positional array.

## Why SQL sets break positional callers {#set-versus-list}

Given input IDs `[42, 7, 42, NULL, -1]`, a caller like GraphQL `DataLoader` expects **five** answers in that exact order. `WHERE id = ANY($1)` returns at most two rows (`7` and `42`):
- Duplicate key `42` collapses to one row.
- Absent key `-1` and `NULL` disappear silently.
- Output order follows the index or heap scan, not the input array (and `ORDER BY id` sorts by value, not request order).

## Option 1: Keep positional alignment inside SQL {#explicit-positions}

If you need SQL filters, column projections, or transaction-scoped snapshots, pass the array as a parameter and join against `WITH ORDINALITY`:

```sql
WITH requested AS (
  SELECT key, position
  FROM unnest(ARRAY[42, 7, 42, NULL, -1]::bigint[])
       WITH ORDINALITY AS input(key, position)
)
SELECT requested.position,
       requested.key,
       CASE WHEN items.id IS NULL THEN NULL
            ELSE row_to_json(items)::text END AS row
FROM requested
LEFT JOIN public.items AS items ON items.id = requested.key
ORDER BY requested.position;
```

Every requested position stays intact, duplicates repeat, and missing or `NULL` keys return SQL `NULL`.

## Option 2: Use RESP2 `MGET` for attached whole rows {#whole-row-api}

For whole-row primary-key lookups on tables attached to `pg_local_cache`, RESP2 `MGET` guarantees positional parity natively:

```bash
export REDISCLI_AUTH=DemoRespToken_0123456789abcdef0123456789
redis-cli -2 -p 56379 MGET \
  'CRUD:pglc_demo.public.items:{"id":42}' \
  'CRUD:pglc_demo.public.items:{"id":7}' \
  'CRUD:pglc_demo.public.items:{"id":42}' \
  'CRUD:pglc_demo.public.items:{"id":-1}'
```

Slots `0` and `2` both return row `42`, slot `1` returns row `7`, and slot `3` returns `(nil)`. Note two boundaries compared to SQL:
- Every RESP key encodes a primary-key value (`CRUD:<db>.<schema>.<table>:<json pk>`), so filter out SQL `NULL` keys client-side before building the command and re-insert `null` at those indices.
- Each `MGET` command accepts at most **1,024 keys** and **66,560 reply bytes** (`65,536` bytes max per request/row). Split larger batches explicitly—remembering that separate `MGET` calls under `READ COMMITTED` can observe different snapshots.

See [RESP2 clients and batch lookups](../docs/resp.md) for Go, Node.js, and Python examples.
