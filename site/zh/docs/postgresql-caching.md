---
layout: doc
lang: zh
translation_key: postgresql-caching
title: "PostgreSQL 缓存路径对比"
seo_title: "PostgreSQL 缓存：shared_buffers、Redis 与 pg_local_cache"
description: "追踪一次主键查询和一次并发更新在 shared_buffers、Redis cache-aside、物化视图和 pg_local_cache 中的路径，看清各方案的优劣。"
section: "架构与一致性"
permalink: /zh/docs/postgresql-caching.html
last_modified_at: "2026-12-06"
---
# PostgreSQL 缓存路径对比 {#postgresql-caching-paths-compared}

PostgreSQL 技术栈中的每种缓存方案都会跳过不同的工作，同时也会引入不同的故障模式。我们不比较产品名称，而是追踪**一次重复的主键查询**（`id = 42`）和**一次并发 `UPDATE`** 穿过每一层的路径。

## 工作究竟在哪里 {#where-the-work-actually-sits}

| 层 | 命中时避免的工作 | 命中时仍需的工作 | 失效由谁负责 |
|---|---|---|---|
| `shared_buffers` + 操作系统页缓存 | 磁盘/NVMe I/O | SQL 执行、MVCC 可见性检查、元组投影、JSON 序列化 | PostgreSQL 缓冲区管理器（始终最新） |
| 预处理的 `SELECT ... WHERE id = ANY($1)` | SQL 解析与查询计划 | 执行器节点、MVCC 快照检查、线协议序列化 | PostgreSQL（始终最新） |
| 物化视图 | 昂贵的连接与聚合 | 物化表的索引/堆扫描 | 手动 `REFRESH MATERIALIZED VIEW` |
| 外部 Redis / Valkey cache-aside | 所有 PostgreSQL 读取 CPU | 应用管理的反序列化、网络跳转、写入时的 `DEL` | 应用代码（外加 TTL 兜底） |
| `pg_local_cache`（`RESP2 MGET`） | SQL 解析器/计划器、MVCC 检查、`row_to_json` 序列化 | 分区 `LWLock` 查找、CRC32C 校验、回环/TLS 上的 RESP 封帧 | 扩展触发器 + `RegisterXactCallback` 提交前屏障 |

## 追踪 `shared_buffers` 中的一次查询 {#trace-one-lookup-against-shared-buffers}

PostgreSQL 不缓存 `SELECT` 的结果。即使 `public.items` 的每个堆页和索引页都已在 `shared_buffers` 中，预处理的 SQL 查询（`SELECT row_to_json(i) FROM items i WHERE id = $1`）仍然需要获取页面 pin、检查 MVCC 可见性（`xmax`、`xmin`、事务提交状态）、提取列，并为每个请求序列化 JSON。

在一个固定到单个物理服务器核心（2 vCPU、256 个 Go 客户端、热点键）的测试中，这些逐请求的 SQL 步骤将预处理 SQL 限制在 **23,200 req/s**；而在同一台 PostgreSQL 主机上，无分配的 `pg_local_cache` 单键 `MGET` 命中达到了 **209,696 req/s**（[3.1.0 基准测试](/zh/docs/BENCHMARKS)）。

两者的权衡在于适用范围：
- `shared_buffers` 服务**所有** SQL 查询、连接、投影和 `REPEATABLE READ` 快照。
- `pg_local_cache` 仅通过 RESP2 `MGET` 按主键缓存**整行**。普通 `SELECT` 语句从不访问它。

## 追踪 Redis cache-aside 中的一次并发更新 {#trace-one-concurrent-update-against-redis-cache-aside}

假设 `items.id = 42` 的 `revision = 0`。读取者未命中 Redis，查询 Postgres（得到 `revision = 0`），然后在调用 `SET` 前暂停。与此同时，写入者把 Postgres 更新为 `revision = 1`，提交，并在 Redis 中执行 `DEL items:42`。当暂停的读取者恢复并执行 `SET` 时，Redis 会保存过期的 `revision = 0`，直到 TTL 过期。在高并发更新下（60k 个 Uniform/Zipf 键，`unlimited` 速率），我们的 120 秒 Valkey 探测中始终出现 `1`–`2` 条过期的哨兵条目。

此外，在每个写事务内部或之后添加 `DEL`，会给写入者增加一次额外的网络往返：普通写入加上 `Valkey DEL` 后，与普通 PostgreSQL 写入相比，`UPDATE` 吞吐量下降 **28.9%–63.7%**，`INSERT` 下降 **28.6%–57.8%**；而 `pg_local_cache` 的触发器跟踪使 `UPDATE` 吞吐量仅下降 **3.6%–8.2%**，`INSERT` 下降 **3.7%–5.5%**。

有关 `pg_local_cache` 如何借助提交前脏键标记阻止过期填充，请参见[提交屏障式缓存失效](/zh/docs/cache-invalidation)。

## 选择最简单且合适的层 {#choose-the-simplest-layer-that-fits}

- **保留普通 PostgreSQL + `shared_buffers`**：当 SQL 延迟已满足预算，或查询依赖连接、`WHERE` 过滤、聚合、列投影、RLS、分区表或 `SELECT ... FOR UPDATE` 时。
- **使用 Redis 或 Valkey**：当你需要带 TTL 过期的临时键、有序集合/计数器/流、发布/订阅、跨数据库缓存，或需要在独立缓存节点之间独立扩展读取时。
- **使用 `pg_local_cache`**：当 PostgreSQL 仍是唯一的权威数据库、工作负载频繁按主键读取完整行，并且无法接受并发写入时出现过期的 cache-aside 填充时。
