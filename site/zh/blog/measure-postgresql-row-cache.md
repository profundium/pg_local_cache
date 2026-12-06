---
layout: doc
sidebar: false
aside: false
prev: false
next: false
lang: zh
translation_key: blog-measure-postgresql-row-cache
title: "如何不带偏见地测量 PostgreSQL 行缓存"
description: "先对齐结果契约，每次只改变一个维度，并使用 bench/ 与 benchmark_report.py 复现 pg_local_cache 3.1.0 基准测试。"
permalink: /zh/blog/measure-postgresql-row-cache/
date: "2026-09-22"
last_modified_at: "2026-12-06"
topic: performance
---

# 如何不带偏见地测量 PostgreSQL 行缓存 {#when-a-postgresql-row-cache-helps}

即使 PostgreSQL 从 `shared_buffers` 中提供每个页面，预处理的主键 `SELECT` 仍然需要 pin 缓冲页、检查 MVCC 可见性、投影列并序列化行。`pg_local_cache` 将符合条件的整行读取转移到经过认证的 RESP2 `MGET` worker，该 worker 读取预分配的共享内存，同时增加了键规范化、分区 `LWLock` 探测和 CRC32C 校验。

这种权衡是否划算，取决于你实际的请求契约。

## 先匹配精确的结果契约 {#result-contract}

在比较数字之前：

1. **匹配列与序列化方式**：将 2 列的 SQL 投影与完整行 JSON 负载进行比较，衡量的是不同的负载，而非同一条读取路径。
2. **匹配批量顺序与缺失键**：如果调用者期望每个输入键对应一个输出元素（保留重复项以及 `NULL`/`nil` 空缺），请在 SQL 基线中加入 `WITH ORDINALITY`，或在客户端重新对齐。参见 `examples/node-postgres/queries.mjs`，了解 Node 测试工具如何对两条路径进行相同的对齐。

## 每次只改变一个维度 {#workload-dimensions}

| 实验 | 保持固定 | 隔离的内容 |
|---|---|---|
| 预热后的重复命中 | 键集合、负载大小、客户端数 | 纯命中路径与预处理 SQL 执行的对比 |
| 冷键或不存在的键 | Zipf/Uniform 分布、批量大小 | SPI 未命中路径与负缓存条目的复用 |
| 批量宽度（`1`、`16`、`64`） | 请求的总键数、负载字节数 | 往返次数减少与 66,560 B 应答上限的对比 |
| 并发写入者 | 读取并发数、`synchronous_commit` | 触发器开销、标记屏障与过期读取率 |
| 宽行（`> 16 KiB`） | 键分布、连接数 | slab arena 绕过阈值（`PGLC_ARENA_MAX_BLOCK`） |

请将 `local_cache.stats()` 的增量与吞吐量一并检查：`fast_path_fallback_mapping_shape` 或 `arena_admission_rejections_total` 数值偏高，说明问题出在 schema 或预算不匹配，而非网络瓶颈。

## 复现并报告原始运行结果 {#shared-runner}

对于与 Valkey 和预处理 SQL 的多核及固定核心比较，请运行 `bench/` 中的 3.1.0 Python 套件：

```bash
PGLC_SERVER_CPUS=0-1 REPEATS=5 BATCHES=1 CLIENTS=256 KEY_SPACES=0,100000 \
  python3 bench/run_bench.py pinned.jsonl
```

对于本地 Docker Compose 环境的快速单机检查，请运行 Node 测试工具，并格式化其通过 schema 校验的 JSON 输出：

```bash
node examples/node-postgres/benchmark.mjs > comparison.json
python3 scripts/benchmark_report.py comparison.json
```

发布结果时，请同时记录扩展构建 ID、PostgreSQL 版本、CPU 绑定、`p99` 尾延迟和服务端 CPU，并公开原始 JSONL/JSON 运行数据，而不是只发布一次经过挑选的重复运行结果。完整的测试平台报告参见[基准测试（3.1.0）](/zh/docs/BENCHMARKS)。
