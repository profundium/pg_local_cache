---
layout: doc
lang: zh
translation_key: cache-invalidation
title: "提交屏障式缓存失效"
seo_title: "PostgreSQL 缓存失效：提交与回滚 | pg_local_cache"
description: "附加表触发器、事务本地脏键与 RegisterXactCallback 如何防止 RESP 在提交和回滚之间写入过期的缓存填充。"
section: "架构与一致性"
permalink: /zh/docs/cache-invalidation.html
last_modified_at: "2026-12-06"
---
# 提交屏障式缓存失效 {#commit-fenced-cache-invalidation}

外部 cache-aside 系统存在一个众所周知的竞态：读取者 A 未命中缓存并从 Postgres 加载版本 `0`，随后暂停；写入者 B 提交版本 `1` 并删除缓存键；读取者 A 醒来后，把版本 `0` 写入已经为空的槽位。

`pg_local_cache` 利用扩展所有的触发器和提交前事务回调（`RegisterXactCallback`），在 PostgreSQL 内部防止了这一竞态。

<ReadWriteTraceDiagram />

## 屏障如何跨越提交与回滚 {#how-the-fence-works-across-commit-and-rollback}

使用 `local_cache.attach_table()` 附加表时，`pg_local_cache` 会安装三个 `ALWAYS` 触发器（`_statement_guard`、`_row_invalidate`、`_truncate_invalidate`），以及两个 DDL 事件触发器（`_ddl_invalidate`、`_sql_drop_invalidate`）。

1. **写事务期间**：行级和语句级触发器会将去重后的脏键记录在事务本地内存中（上限为 `pg_local_cache.max_dirty_keys`，默认 `4096`）。事务未结束时，通过 RESP 读取的其他会话仍然看到上一个已提交的版本；缓存未被改动，因此回滚没有任何开销。
2. **提交前 `ROLLBACK`**：事务会丢弃其本地脏键列表，已有的有效缓存项保持预热状态。
3. **提交前**：`RegisterXactCallback` 为每个脏键发布键级屏障：
   - 这些键的缓存项会被立即标记为无效。
   - 没有缓存项的键会获得一个**脏键标记**，阻止任何并发、正在进行中的 SPI 未命中把较旧的快照发布到共享内存。
   - 任何在当前代数之前开始的并发 SPI 填充，都会在发布屏障检查中失败，因此它会丢弃写入缓存的操作（不过仍会返回它所读取的行）。
4. **容量溢出时**：如果事务本地脏键或分区标记槽位耗尽，失效会自动扩大为关系级屏障；如果关系槽位也耗尽，则扩大为全局缓存屏障。这些回退路径都不会分配无界内存，也不会获取单一的全局缓存锁。

> **提交前屏障发布之后中止：** 如果事务在提交前屏障发布*之后*中止（例如提交期间出现延迟约束违反或磁盘已满错误），已发布的失效会保持生效。下一次 RESP 读取会回退到 PostgreSQL，并干净地重新填充。

## 在两个会话中验证提交与回滚 {#verify-commit-and-rollback-with-two-sessions}

启动[本地演示](/zh/docs/QUICKSTART)并读取第 `42` 行：

```bash
export REDISCLI_AUTH=DemoRespToken_0123456789abcdef0123456789
redis-cli -2 -p 56379 MGET 'CRUD:pglc_demo.public.items:{"id":42}'
```

在 `psql` 中开始一次尚未提交的更新：

```sql
BEGIN;
UPDATE public.items SET revision = revision + 1 WHERE id = 42;
```

事务未结束时，重复执行 `MGET` 会返回之前已提交的行（`READ COMMITTED`）。如果执行 `ROLLBACK;`，预热的缓存项仍然有效。如果执行 `COMMIT;`，提交前屏障会使键 `42` 失效，下一次 `MGET` 会从 PostgreSQL 重新填充已提交的行。

## 有意的绕过与事务边界 {#deliberate-bypasses-and-transaction-boundaries}

- **紧急开关（`pg_local_cache.enabled = off`）**：通过 `SIGHUP` 重新加载。worker 会绕过共享缓存，直接从 PostgreSQL 读取，直到重新启用（这会递增全局 epoch）。
- **活动脏键屏障**：当键级、关系级或全局屏障阻止准入时，读取会直接查询 PostgreSQL。
- **超大行**：负载大小介于 `16 KiB`（`PGLC_ARENA_MAX_BLOCK`）与 `65,536` 字节（`PGLC_RESPONSE_VALUE_MAX`）之间的行无法进入 slab arena；它们仍会通过 RESP2 从 PostgreSQL 返回，但不会被缓存。
- **会话隔离**：RESP worker 在 `pg_local_cache.role` 下运行独立的短事务。它们从不继承应用会话中未提交的写入、`REPEATABLE READ` 快照或 `SELECT ... FOR UPDATE` 锁，这些都应保留在普通 SQL 中。

检查 `local_cache.stats()`（`dirty_marker_fallbacks_total`、`dirty_key_limit_fallbacks`、`invalidations_total`）和 `local_cache.health()` 可以查看屏障活动；参见[指标与健康状态](/zh/docs/TECHNICAL#sql-api-metrics-and-health)。
