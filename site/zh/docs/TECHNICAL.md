---
layout: doc
lang: zh
translation_key: TECHNICAL
title: "pg_local_cache 技术参考"
seo_title: "pg_local_cache 技术参考：架构、GUC、SQL 与 RESP API"
description: "内部架构、支持的主键类型、分区的 64 KiB slab arena、提交前屏障、延迟的锁定未命中、全部 30 个 GUC 以及 SQL 指标。"
section: "架构与一致性"
permalink: /zh/docs/TECHNICAL.html
last_modified_at: "2026-12-06"
---
# pg_local_cache 技术参考 {#technical-reference}

本文介绍 `pg_local_cache` 3.1.0 的内部限制、共享内存容量规划、SQL 函数、RESP2 命令以及配置 GUC。配置步骤请参阅[在 PostgreSQL 14–19 上安装](/zh/docs/INSTALL_EXISTING)。

## 支持的表与键 {#supported-tables-and-keys}

`local_cache.attach_table(regclass, p_writable boolean DEFAULT false, p_namespace text DEFAULT NULL)` 接受**永久普通堆表**（`relkind = 'r'`，`relpersistence = 'p'`），且表必须有有效的 `NOT NULL` 主键（每个数据库最多可映射 `128` 张表）。

- **不支持的表类型**：分区表、继承表、启用行级安全（`relrowsecurity`）的表、临时表、非日志表、外部表，以及由扩展所有的表。
- **命名限制**：数据库、模式和表名不能包含 `.` 或 `:`。
- **主键类型**：`smallint`（`int2`）、`integer`（`int4`）、`bigint`（`int8`）、`text`、`varchar`、使用确定性排序规则的 `char`（`bpchar`），以及 `uuid`。主键可以是单列，也可以是最多 **16 列**的复合主键，且使用默认的 btree 操作符类。

通过 DDL 修改已映射的列或主键后，请运行 `SELECT local_cache.reconcile_table('public.items'::regclass);` 或 `local_cache.reconcile_all()`。

## 读取路径与延迟未命中 {#read-path-and-deferred-locked-misses}

<ReadWriteTraceDiagram />

1. **键规范化**：每个 RESP `MGET` 键（`CRUD:<db>.<schema>.<table>:<json pk>`）在查找前都会经过校验和规范化。
2. **无分配的单键快速路径**：对于主键只有 1 列且类型为 `int2`、`int4`、`int8`、`text` 或无长度上限的 `varchar` 的单键 `MGET` 查找，会直接扫描 JSON（`pglc_key_scan_json_single`），并在不为每个请求分配堆内存的情况下序列化 RESP 应答（`text` 要求数据库编码为 `UTF8`）。多键请求、复合/UUID/有长度上限的 `varchar` 键，以及非快速路径的缓存状态都使用通用路径。
3. **单飞 SPI 未命中**：缓存未命中时，会先获取有界的每键加载租约（`singleflight_wait_ms`，默认 `25 ms`），然后在 `pg_local_cache.role` 下通过 SPI 在一个简短的独立事务中查询 PostgreSQL；只有读取屏障的代数仍然匹配时，才会将结果发布到共享内存。

### 当 `AccessShareLock` 被占用时的延迟未命中 {#deferred-misses-and-lock-deadlines}

进入 SPI 处理未命中之前，worker 会以 `dontWait` 方式请求源表的 `AccessShareLock`。如果其他后端持有冲突的锁（例如 `ALTER TABLE` 或 `LOCK TABLE`），worker 会释放加载 claim，回滚其短事务，并将请求放入每个 worker 的延迟未命中队列，而不是阻塞同一事件循环上的其他客户端：

- 容量：每个 worker 最多 `pg_local_cache.max_deferred_misses` 个请求（默认 `8`，范围 `1`–`64`），每个 worker 保留的输入字节上限为 **512 KiB**，每个客户端最多一个延迟请求。超出上限时返回 `-ERR busy: relation locked, retry`。
- 期限：排队时间计入请求的 `statement_timeout_ms` 期限；超时则返回 `-ERR MGET deadline exceeded`。
- 范围：只有最初的关系 `AccessShareLock` 会被延迟。SPI 执行期间的下游目录锁或并发冲突写入，仍受 `lock_timeout_ms` 和 `statement_timeout_ms` 限制。

## 事务一致性 {#transaction-consistency}

完整的写入与回滚流程请参阅[提交屏障式缓存失效](/zh/docs/cache-invalidation)。映射表会接收三个 `ALWAYS` 触发器（`_statement_guard`、`_row_invalidate`、`_truncate_invalidate`）以及两个数据库事件触发器（`_ddl_invalidate`、`_sql_drop_invalidate`）。提交前脏键标记会阻止并发填充发布过期快照；在提交前回滚时，会丢弃事务本地的脏键，而预热的缓存项保持不变。

## 共享内存布局与 GUC {#shared-memory-and-configuration}

<SlabArenaDiagram />

在 postmaster 启动时，`pg_local_cache` 会在 `pg_local_cache.memory_budget_mb`（默认 `384` MiB）之内预分配所有描述符、哈希桶、脏键标记以及 worker/客户端结构。准入失败和逐出都不会超出该预算；未缓存的行会回退到 PostgreSQL 读取。

- **描述符与 arena 字节**：`cache_entries`（默认 `262144`）限制描述符结构体的数量（每个 `<= 128 B`），并至少保留 `memory_budget_mb` 的一半用于 64 KiB slab 页面（块类别从 `256 B` 到 `16 KiB`）。负命中仅存储键。
- **负载大小划分**：序列化 JSON 不超过 **16 KiB**（`PGLC_ARENA_MAX_BLOCK`）的行可以存放在 slab arena 中；大小介于 `16 KiB` 与 **65,536 字节**（`PGLC_RESPONSE_VALUE_MAX`）之间的行会绕过共享缓存，通过 RESP 直接从 PostgreSQL 流式返回。
- **分区**：`lock_partitions`（默认 `64`，2 的幂，范围 `16`–`256`）会划分锁、开放寻址索引（`PGLC_INDEX_MAX_PROBES = 64`）、脏键标记和 arena。预算较小时，分区会缩减，直至每个分区约 32 个描述符，且分区数下限为 16。
- **脏键标记自动容量（`-1`）**：`min(16384, max(1024, floor(cache_entries / 4)))` 个条目，以及 `min(16, max(1, floor(memory_budget_mb / 25)))` MiB 的标记键内存。

### 配置项（GUC） {#configuration-settings-gucs}

除 `pg_local_cache.enabled`（`SIGHUP`）外，所有设置都是 `PGC_POSTMASTER`，需要重启 PostgreSQL 才能生效。

| 设置 | 默认值 | 有效范围 | 作用范围 |
|---|---|---|---|
| `pg_local_cache.enabled` | `on` | `on` / `off` | `SIGHUP` 紧急开关 |
| `pg_local_cache.port` | `6380` | `0`–`65535`（`0` 仅用于诊断/测试） | 重启 |
| `pg_local_cache.bind_address` | `127.0.0.1` | IPv4 地址 | 重启 |
| `pg_local_cache.database` | `postgres` | 目标数据库名称 | 重启 |
| `pg_local_cache.role` | `local_cache_worker` | 非超级用户的 `LOGIN` 角色 | 重启 |
| `pg_local_cache.allow_superuser` | `off` | `on` / `off`（仅用于开发） | 重启 |
| `pg_local_cache.auth_token_file` | 空 | 权限为 `0400` / `0600` 的令牌文件 | 重启 |
| `pg_local_cache.auth_token` | 空 | 内联令牌（仅用于开发） | 重启 |
| `pg_local_cache.allow_plaintext_network` | `off` | `on` / `off`（非回环地址要求令牌 >= 32 字节） | 重启 |
| `pg_local_cache.tls` | `off` | `on` / `off`（需要 OpenSSL） | 重启 |
| `pg_local_cache.tls_cert_file` | 空 | 服务端 PEM 证书 | 重启 |
| `pg_local_cache.tls_key_file` | 空 | 服务端 PEM 私钥（`0600` / `0640`） | 重启 |
| `pg_local_cache.tls_ca_file` | 空 | 客户端 CA PEM（启用 mTLS） | 重启 |
| `pg_local_cache.tls_min_protocol_version` | `TLSv1.2` | `TLSv1.2` / `TLSv1.3` | 重启 |
| `pg_local_cache.workers` | `4` | `1`–`32` | 重启 |
| `pg_local_cache.max_clients` | `256` | `1`–`4096`（`<= workers * max_clients_per_worker`） | 重启 |
| `pg_local_cache.max_clients_per_worker` | `64` | `1`–`4096` | 重启 |
| `pg_local_cache.max_pipeline_commands` | `256` | `1`–`4096` | 重启 |
| `pg_local_cache.memory_budget_mb` | `384` | `64`–`8192` MiB | 重启 |
| `pg_local_cache.cache_entries` | `262144` | `128`–`16777216` 个描述符 | 重启 |
| `pg_local_cache.lock_partitions` | `64` | 2 的幂，`16`–`256` | 重启 |
| `pg_local_cache.relation_states` | `1024` | `128`–`8192` | 重启 |
| `pg_local_cache.dirty_marker_entries` | `-1` | `-1`（自动）或 `128`–`1048576` | 重启 |
| `pg_local_cache.dirty_marker_memory_mb` | `-1` | `-1`（自动）或 `1`–`1024` MiB | 重启 |
| `pg_local_cache.max_dirty_keys` | `4096` | 每个写事务 `128`–`16384` | 重启 |
| `pg_local_cache.idle_timeout_ms` | `300000` | `1000`–`86400000` ms | 重启 |
| `pg_local_cache.statement_timeout_ms` | `2000` | `100`–`60000` ms | 重启 |
| `pg_local_cache.lock_timeout_ms` | `250` | `10`–`60000` ms | 重启 |
| `pg_local_cache.singleflight_wait_ms` | `25` | `0`–`1000` ms | 重启 |
| `pg_local_cache.max_deferred_misses` | `8` | 每个 worker `1`–`64` | 重启 |

每个 worker 会强制要求软 `RLIMIT_NOFILE >= min(max_clients, max_clients_per_worker) + 33`。在扩展客户端槽位之前，请先提高 `LimitNOFILE` 或容器的 `nofile` 限制。

## RESP2 命令面 {#resp2-command-surface}

- **键格式**：`CRUD:<db>.<schema>.<table>:<json pk>`
- **数据命令**：`MGET`（1–1,024 个键；请求上限 65,536 B；应答上限 66,560 B）、`SET` 和 `DEL`（写命令要求在 `attach_table` 中设置 `p_writable => true`，并执行 SPI 的 `INSERT`/`DELETE`）。
- **控制与诊断**：`AUTH [username] <token>`（连续 5 次失败会关闭连接）、`INVALIDATE <scope>`（`CRUD`、`CRUD:<db>`、`CRUD:<db>.<schema>.<table>` 或单个键）、`STAT` / `STATS`、`PING`、`ECHO`、`HELLO 2`、`INFO`、`QUIT`、`CLIENT SETINFO|SETNAME|GETNAME|ID`、`COMMAND`、`SELECT 0`。

## 安全模型 {#security-model}

- RESP TLS 仅通过 `pg_local_cache.tls_*` 配置，与 PostgreSQL 的 `ssl_*` 设置相互独立。
- 非回环明文连接需要显式设置 `pg_local_cache.allow_plaintext_network = on`，且令牌至少为 `32` 字节。
- 所有 RESP 客户端共享配置的单一 PostgreSQL 角色 `pg_local_cache.role`（除非设置 `allow_superuser = on`，否则强制为 `NOSUPERUSER`）；RESP 连接不会评估每个客户端的 PostgreSQL RBAC。

## 缓存紧急开关 {#cache-kill-switch}

将 `pg_local_cache.enabled = off` 并通过 `pg_ctl reload` 或 `SELECT pg_reload_conf()` 重新加载后，共享内存缓存读取会在 RESP 命令边界异步停用。`MGET` 会回退到 PostgreSQL；`SET` 和 `DEL` 则继续通过 SQL 写入。重新启用时，会先递增全局缓存 epoch，然后 worker 才恢复提供缓存行。

## SQL API、指标与健康状态 {#sql-api-metrics-and-health}

所有函数都位于 `local_cache` 模式下，并执行 `REVOKE ALL ... FROM PUBLIC`：

- `local_cache.attach_table(regclass, p_writable boolean DEFAULT false, p_namespace text DEFAULT NULL) -> jsonb`
- `local_cache.detach_table(regclass) -> boolean`
- `local_cache.reconcile_table(regclass) -> jsonb`，`local_cache.reconcile_all() -> integer`
- `local_cache.invalidate(namespace text) -> bigint`
- `local_cache.health() -> jsonb`：报告 `ready`、`workers_running`、`workers_configured`、`cache_enabled` 以及映射收敛情况。
- `local_cache.stats() -> jsonb` 和 `local_cache.metrics() -> TABLE (...)`（40 个带类型的 `bigint` 列）。

3.1.0 中 `stats()` / `metrics()` / RESP `STAT` 的关键遥测字段：

| 分组 | 字段 |
|---|---|
| 快速路径与命中 | `cache_hits`、`cache_misses`、`negative_hits`、`fast_path_hits`、`fast_path_fallbacks`、`fast_path_fallback_key_form`、`fast_path_fallback_mapping_shape`、`fast_path_fallback_multi_key`、`fast_path_fallback_cache_state` |
| Slab arena 与预算 | `cache_memory_capacity_bytes`、`cache_memory_used_bytes`、`cache_fragmentation_bytes`、`arena_admission_rejections_total` |
| 脏键标记与屏障 | `dirty_marker_capacity`、`dirty_marker_entries`、`dirty_marker_highwater`、`dirty_marker_fallbacks_total`、`dirty_marker_entries_effective`、`dirty_marker_memory_mb_effective`、`dirty_marker_memory_capacity_bytes`、`dirty_key_limit_fallbacks` |
| Worker 与 TLS | `lock_partitions`、`max_clients_per_worker`、`client_slots`、`tls_handshakes_total`、`tls_handshake_failures_total` |
| Worker 本地 RESP `STAT` | `deferred_misses_total`、`deferred_misses_current`、`deferred_timeouts_total`、`deferred_rejections_total` |
