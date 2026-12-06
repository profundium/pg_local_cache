---
layout: doc
sidebar: false
aside: false
prev: false
next: false
lang: zh
translation_key: blog-cache-aside-late-fill
title: "PostgreSQL Cache-Aside 中的延迟回填竞态"
description: "为什么在 UPDATE 之后删除缓存键仍可能留下过期值，以及提交前发布屏障如何关闭 pg_local_cache 3.1.0 中的这一竞态窗口。"
permalink: /zh/blog/cache-aside-late-fill/
date: "2026-09-22"
last_modified_at: "2026-12-06"
topic: correctness
---

# PostgreSQL Cache-Aside 中的延迟回填竞态 {#cache-invalidation-and-the-late-fill-race}

"提交数据库更新之后再删除缓存键"在并发下会失效，原因很简单：`DEL` 只能删除已经在缓存中的键，无法阻止尚未写入缓存的进行中数据库读取。

## 逐步分析竞态 {#two-requests}

假设 `items.id = 42` 的值为 `revision = 0`，读取者 A 未命中外部缓存：

| 步骤 | 读取者 A | 写入者 B |
|---|---|---|
| 1 | 未命中缓存，从 PostgreSQL 读取 `revision = 0` | — |
| 2 | 在写入缓存前暂停 | 将第 `42` 行更新为 `revision = 1` |
| 3 | — | 提交事务并执行 `DEL` |
| 4 | 醒来，并将过期的 `revision = 0` 写入缓存 | — |
| 5 | 之后的每个读取者都会看到过期的 `revision = 0` | — |

添加 TTL 只能限制第 5 步持续的时间，无法阻止第 4 步。把 `DEL` 移到 `COMMIT` 之前只是改变了窗口的位置：并发读取者会从尚未提交的快照中重新加载 `revision = 0`。

## 为什么发布前必须检查屏障 {#publication}

在 `pg_local_cache` 3.1.0 中，附加的表带有扩展所有的触发器，它们会在写事务内收集脏主键，并通过 `RegisterXactCallback` 注册提交前屏障：

1. 当写入者 B 进入提交前阶段时，脏键的缓存项会被标记为无效；没有缓存项的键则在分区内存中获得一个**脏键标记**。
2. 当读取者 A 完成 SPI 查询并尝试发布 `revision = 0` 时，worker 会将其捕获的读取代数与分区当前的屏障代数进行比较，并检查是否存在活动的脏键标记。
3. 由于写入者 B 已先发布屏障，读取者 A 会丢弃其缓存写入（仍返回它读取到的快照行），而不会污染共享内存。

关于标记溢出如何干净地扩大为关系级和全局屏障，请参见[提交屏障式缓存失效](/zh/docs/cache-invalidation)。

## 同时检查 `COMMIT` 与 `ROLLBACK` {#test-transactions}

你可以在两个终端中使用[本地快速开始](/zh/docs/QUICKSTART)复现这两种情况：

1. 通过 `MGET` 预热键 `42`，然后在 `psql` 中执行 `BEGIN; UPDATE public.items SET revision = revision + 1 WHERE id = 42;`。
2. 在写入未提交期间，RESP 读取者仍会看到之前已提交的版本（`READ COMMITTED`），而写入者自己的 SQL 会话则能看到其未提交的更改。
3. 执行 `ROLLBACK;`：提交前回调会丢弃本地脏键，因此预热的缓存项保持有效。若改为执行 `COMMIT;`，提交前屏障会使键 `42` 失效，下一次 `MGET` 会重新填充新版本。

## 关注上层的下一层缓存 {#application-cache}

数据库侧的失效无法清除 Node.js 或 Go 服务内部请求本地的 `DataLoader` 或进程内 `Map`。请将请求级记忆化严格限定在单个请求范围内，或在任何变更后显式清除受影响的 loader 键。
