---
layout: doc
lang: zh
translation_key: UPGRADING
title: "将 pg_local_cache 升级到 3.1.0"
seo_title: "将 pg_local_cache 升级到 3.1.0"
description: "从 3.0.0 或 2.x 升级到 pg_local_cache 3.1.0，检查新的 slab 与 worker 设置，并验证重启后的 worker。"
section: "快速开始"
permalink: /zh/docs/UPGRADING.html
last_modified_at: "2026-12-06"
---
# 升级到 pg_local_cache 3.1.0 {#upgrade-to-pg-local-cache-3-1-0}

3.1.0 用 64 KiB slab arena 替换了固定宽度的行槽位，对缓存锁进行分区，新增了无分配的单键命中快速路径，并按 worker 延后处理因关系锁而未命中的请求。

## 从 3.0.0 升级 {#upgrade-from-3-0-0}

`3.0.0--3.1.0` SQL 迁移脚本是空操作：目录表、已附加的映射和触发器都不会改变。由于共享库和共享内存布局已经变化，你必须安装 3.1.0 二进制文件并重启 PostgreSQL。

1. 为你的 PostgreSQL 主版本安装 3.1.0 软件包，或从源码构建。
2. 对照下方更新后的 3.1.0 设置检查 `postgresql.conf`。如果你提高了 `max_clients` 或 `max_clients_per_worker`，请确认 PostgreSQL 进程的 `RLIMIT_NOFILE` 满足 `min(max_clients, max_clients_per_worker) + 33`。
3. 重启 PostgreSQL，使 postmaster 加载新的共享库。
4. 以超级用户身份连接到安装了该扩展的每个数据库，并记录版本升级：

   ```sql
   ALTER EXTENSION pg_local_cache UPDATE;
   ```

5. 确认正在运行的共享库与 worker 一致：

   ```sql
   SELECT current_setting('pg_local_cache.binary_version');
   SELECT local_cache.health();
   ```

   `binary_version` 必须返回 `3.1.0`，且 `health()` 必须显示 `workers_running = workers_configured`。

### 3.1.0 中更改或新增的设置 {#settings-changed-or-added-in-3-1-0}

3.0.0 的任何设置都没有被删除或重命名；以下所有设置都在重启后生效。

| 设置 | 默认值 | 3.1.0 行为 |
|---|---|---|
| `pg_local_cache.cache_entries` | `262144` | 描述符上限（`128`–`16777216`），其大小需保证 `memory_budget_mb` 的至少一半用于 arena 页面。实际行数取决于负载大小。 |
| `pg_local_cache.lock_partitions` | `64` | 2 的幂（`16`–`256`）。小缓存会将分区缩减，直至每个分区 32 个描述符，且分区数下限为 16。 |
| `pg_local_cache.dirty_marker_entries` | `-1`（自动） | 自动公式：`min(16384, max(1024, floor(cache_entries / 4)))`；显式设置范围为 `128`–`1048576`。 |
| `pg_local_cache.dirty_marker_memory_mb` | `-1`（自动） | 自动公式：`min(16, max(1, floor(memory_budget_mb / 25)))` MiB；显式设置范围为 `1`–`1024` MiB。 |
| `pg_local_cache.max_clients_per_worker` | `64` | 范围扩大为 `1`–`4096`；`max_clients` 不得超过 `workers × max_clients_per_worker`。 |
| `pg_local_cache.max_deferred_misses` | `8` | 新增。每个 worker 的有界队列（`1`–`64`，缓冲区上限 512 KiB），用于存放因 `AccessShareLock` 而受阻的未命中请求。 |

`local_cache.stats()`、`local_cache.metrics()` 和 RESP `STAT` 中新增的遥测计数器记录在[指标与健康状态](/zh/docs/TECHNICAL#sql-api-metrics-and-health)中。

## 从 2.x 升级 {#upgrade-from-2-x}

3.0.0 移除了 `local_cache.mget(regclass, anyarray)`，并更改了 `local_cache.metrics()` 的返回列。升级 2.x 集群之前：

1. 将应用程序的读取从 SQL `local_cache.mget(...)` 迁移到使用非超级用户 worker 角色并经过认证的 [RESP2 `MGET`](/zh/docs/resp)。
2. 对于非回环监听地址，请使用证书配置 `pg_local_cache.tls = on`（或在可信私有网络上显式设置 `pg_local_cache.allow_plaintext_network = on`）。否则 worker 会拒绝绑定非回环明文地址。
3. 删除或更新直接依赖 `local_cache.metrics()` 的用户视图或函数（`2.x--3.0.0` 迁移不使用 `CASCADE`）。
4. 安装 3.1.0，重启 PostgreSQL，然后执行 `ALTER EXTENSION pg_local_cache UPDATE;`。PostgreSQL 会自动链式执行 `2.0.x -> 3.0.0 -> 3.1.0`。

## 回滚到 2.0.4 {#roll-back-to-2-0-4}

没有降级 SQL 脚本。要回退到 2.0.4，请保存 `local_cache.mapping` 的表列表和授权，重新安装 2.0.4 二进制文件，重启 PostgreSQL，解除所有表的附加，然后重新创建扩展：

```sql
SELECT local_cache.detach_table('public.items'::regclass);
DROP EXTENSION pg_local_cache;
CREATE EXTENSION pg_local_cache VERSION '2.0.4';
SELECT local_cache.attach_table('public.items'::regclass);
```

## 库文件解析 {#library-resolution}

`pg_local_cache.control` 指定了裸的 `module_pathname = 'pg_local_cache'`，通过 `dynamic_library_path`（默认为 `$libdir`）解析。如果你的服务器覆盖了 `dynamic_library_path`，请确保其中包含 `pg_local_cache.so` 所在的目录。

已归档的 2.x 文档：[v2.0.4/docs](https://github.com/profundium/pg_local_cache/tree/v2.0.4/docs)。
