---
layout: doc
sidebar: false
aside: false
prev: false
next: false
lang: zh
translation_key: blog-ordered-batch-reads
title: "批量主键读取中的顺序与重复键保留"
description: "为什么 SQL WHERE id = ANY($1) 会打乱批量位置，WITH ORDINALITY 如何在 SQL 中恢复位置，以及 RESP2 MGET 提供的保序契约。"
permalink: /zh/blog/ordered-batch-reads/
date: "2026-09-22"
last_modified_at: "2026-12-06"
topic: application
---

# 批量主键读取中的顺序与重复键保留 {#batch-reads-need-a-result-contract}

用 `WHERE id = ANY($1::bigint[])` 替代主键查询的 N+1 循环可以减少往返次数，但会悄悄破坏那些期望一对一位置数组的调用者。

## 为什么 SQL 集合会破坏位置对应 {#set-versus-list}

假设输入 ID 为 `[42, 7, 42, NULL, -1]`，像 GraphQL `DataLoader` 这样的调用者期望按该精确顺序返回**五个**结果。`WHERE id = ANY($1)` 最多只返回两行（`7` 和 `42`）：
- 重复的键 `42` 合并为一行。
- 不存在的键 `-1` 和 `NULL` 会悄无声息地消失。
- 输出顺序取决于索引或堆扫描的顺序，而不是输入数组的顺序（`ORDER BY id` 则按值排序，而非请求顺序）。

## 方案一：在 SQL 内保持位置对齐 {#explicit-positions}

如果你需要 SQL 过滤、列投影或事务级快照，请将数组作为参数传入，并与 `WITH ORDINALITY` 连接：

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

每个请求位置都会保留，重复项会重复出现，缺失或 `NULL` 的键返回 SQL `NULL`。

## 方案二：对已附加的整行使用 RESP2 `MGET` {#whole-row-api}

对于附加到 `pg_local_cache` 的表进行整行主键查询时，RESP2 `MGET` 原生保证位置一致：

```bash
export REDISCLI_AUTH=DemoRespToken_0123456789abcdef0123456789
redis-cli -2 -p 56379 MGET \
  'CRUD:pglc_demo.public.items:{"id":42}' \
  'CRUD:pglc_demo.public.items:{"id":7}' \
  'CRUD:pglc_demo.public.items:{"id":42}' \
  'CRUD:pglc_demo.public.items:{"id":-1}'
```

槽位 `0` 和 `2` 都返回行 `42`，槽位 `1` 返回行 `7`，槽位 `3` 返回 `(nil)`。与 SQL 相比，需要注意两个边界：
- 每个 RESP 键都编码了一个主键值（`CRUD:<db>.<schema>.<table>:<json pk>`），因此在构造命令前需要在客户端过滤掉 SQL `NULL` 键，并在这些下标处重新插入 `null`。
- 每条 `MGET` 命令最多接受 **1,024 个键**和 **66,560 字节**的应答（每个请求/行最多 `65,536` 字节）。请显式拆分更大的批次，同时注意：在 `READ COMMITTED` 下，分开的 `MGET` 调用可能会观察到不同的快照。

有关 Go、Node.js 和 Python 的示例，参见 [RESP2 客户端与批量查询](/zh/docs/resp)。
