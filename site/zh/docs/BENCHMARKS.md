---
layout: doc
lang: zh
translation_key: BENCHMARKS
title: "基准测试（3.1.0）"
seo_title: "pg_local_cache 3.1.0 基准测试：对比 Valkey 与预处理 SQL"
description: "针对 pg_local_cache 3.1.0（c431bcc）与 Valkey 及预处理 SQL 的双虚拟机 10 GbE 基准测量，涵盖固定核心、16 vCPU 饱和、写入开销和 1 小时 soak。"
section: "协议与性能"
permalink: /zh/docs/BENCHMARKS.html
last_modified_at: "2026-12-06"
---
# 基准测试：3.1.0（`c431bcc`） {#benchmarks-3-1-0}

双机 10 GbE 测量，比较 `pg_local_cache` RESP2 `MGET`、Valkey 8.1.1 以及预处理的 PostgreSQL SQL（`WHERE id = ANY($1)`）。这些数字反映的是本次双虚拟机测试平台上的实测结果，并不代表普遍适用的生产环境保证。

<BenchmarkExplorer />

## 构建 `c431bcc` 的主要结论 {#key-takeaways-from-build-c431bcc}

- **固定单核读取（256 个 Go/pgx 客户端，单键 `MGET`）**：在 1 对 vCPU（2 vCPU）上，`pg_local_cache` 达到 **209,696 req/s**（服务端 `1.99` vCPU），而 Valkey 最强的单核配置（`io-threads=1`，服务端 `0.85` vCPU）为 **180,141 req/s**，预处理 SQL（`2.00` vCPU）为 **23,200 req/s**。在 4 对 vCPU 时，`pg_local_cache`（**360,968 req/s**，`5.24` vCPU）和 Valkey `io-threads=8`（**357,161 req/s**，`7.95` vCPU）都达到了客户端/网络的上限。
- **非固定 16 vCPU 宽 `MGET`（16 与 64 个键）**：`pg_local_cache` 与 Valkey `io-threads=8` 的中位吞吐量差异保持在 `-2.15%` 至 `+1.26%` 之间，四组 64 键对比的区间均不重叠（这在统计上并不等价；测试受客户端和网络限制）。在 256 个客户端、`MGET 16` 随机键的测试中，`pg_local_cache` 以 **116,130 对 97,489 req/s**（`+19.1%`）领先 Valkey `io-threads=1`；在 256 个客户端、`MGET 64` 随机键的测试中，`pg_local_cache` 的 p99 尾延迟更高（`43.52` 对 `40.37 ms`）。
- **写入开销**：启用触发器跟踪的写入，相比普通表增加了 **3.6%–8.2%**（`UPDATE`）和 **3.7%–5.5%**（`INSERT`）的开销。普通 SQL 写入加上 `Valkey DEL` 则使吞吐量下降 **28.9%–63.7%**（`UPDATE`）和 **28.6%–57.8%**（`INSERT`）。
- **并发写入下的一致性**：在 30 秒混合负载和 120 秒 Uniform 过期探测（`82,565` 读/秒 + `108,580` 写/秒）中，`pg_local_cache` 记录到 **0 条过期条目**；而 Valkey cache-aside 在 120 秒的 Uniform 与 Zipf 探测结束时分别留下 **2** 条和 **1** 条过期条目。*（注意：在 120 秒的 Zipf 探测中，`pg_local_cache` 读取端因测试工具的启动等效性校验不一致而中止，因此记录的读取次数为 `0`；其结束时的过期扫描仍然运行，并发现 `0` 条过期条目。）*
- **1 小时混合 soak**：完成 **251,987,814** 次 `MGET` 读取（`69,997/s`，p99 `3.57 ms`），同时完成 **71,999,993** 次 `UPDATE` 事务（`20,000/s`，p99 `1.13 ms`，`0` 个错误）。在 60 个采样点中，每个 worker 的 `RssAnon` 最大增长为 **44 kB**。

## 测试平台拓扑与方法 {#stand-topology-and-methodology}

- **硬件与操作系统**：两台私有网络虚拟机，每台 16 vCPU（2 个插槽 × 4 核心 × 2 线程，Xeon Gold 6354），62 GiB 内存，Debian 13（`6.12.111+deb13-amd64`），`iperf3` `10.4 Gbit/s`，平均 ping RTT `0.143 ms`。
- **数据库与缓存配置**：PostgreSQL 16.15（`max_connections = 1000`，`shared_buffers = 1048576`），`pg_local_cache` `3.1.0`（`c431bcc`，`memory_budget_mb = 1024`，`workers = 8`），`100,000` 行 JSON，平均每行 `166 bytes`。Valkey `8.1.1` 按标注分别使用 `io-threads=1` 或 `2N`/`8` 运行。
- **重复次数**：固定核心测试使用 5 次重复（单核 Valkey `io-threads=1` 为 2 次，每次 20 秒）；全核心读取使用 3 次重复（每次 20 秒）；写入开销使用 3 次重复（每次 15 秒）；混合（30 秒）、过期探测（120 秒）和 soak（3,600 秒）为单次运行。

原始数据文件：
[env.txt](benchmarks/3.1.0/env.txt) ·
[stand.txt](benchmarks/3.1.0/stand.txt) ·
[read-per-core.jsonl](benchmarks/3.1.0/read-per-core.jsonl) ·
[read-per-core-valkey-io-threads-1.jsonl](benchmarks/3.1.0/read-per-core-valkey-io-threads-1.jsonl) ·
[read-8-cores.jsonl](benchmarks/3.1.0/read-8-cores.jsonl) ·
[read-8-cores-valkey-io-threads-1.jsonl](benchmarks/3.1.0/read-8-cores-valkey-io-threads-1.jsonl) ·
[write-overhead.jsonl](benchmarks/3.1.0/write-overhead.jsonl) ·
[mixed.jsonl](benchmarks/3.1.0/mixed.jsonl) ·
[stale-probes-120s.jsonl](benchmarks/3.1.0/stale-probes-120s.jsonl) ·
[soak-1h.jsonl](benchmarks/3.1.0/soak-1h.jsonl)

## 使用 `bench/` 复现 {#reproduce-with-bench}

双虚拟机测试脚本位于 [bench/README.md](https://github.com/profundium/pg_local_cache/blob/c431bcc4f69d4ecd28f1695548e121e55dfdd2fa/bench/README.md)，驱动的是 [Go/pgx 客户端](https://github.com/profundium/pg_local_cache/tree/c431bcc4f69d4ecd28f1695548e121e55dfdd2fa/examples/go-pgx/)。

```bash
# Pinned 1-vCPU-pair comparison (256 clients, 1-key MGET, 5 repeats)
PGLC_SERVER_CPUS=0-1 REPEATS=5 BATCHES=1 CLIENTS=256 KEY_SPACES=0,100000 \
  python3 bench/run_bench.py pinned.jsonl

# Full 16-vCPU read matrix (1/16/64 keys, 16/64/256 clients, 3 repeats)
python3 bench/run_bench.py reads.jsonl

# Write overhead and 30s mixed read/write runs
REPEATS=3 WRITE_SECONDS=15 WRITE_CLIENTS=32,64 python3 bench/write_bench.py writes.jsonl
REPEATS=1 MIXED_SECONDS=30 MIXED_RATES=none,10000,30000,unlimited MIXED_KEY_DISTS=uniform,zipf \
  python3 bench/write_bench.py mixed.jsonl
```

对于单机 Docker Compose 冒烟基准测试，运行 `node examples/node-postgres/benchmark.mjs`，并用 `python3 scripts/benchmark_report.py` 格式化输出。

## 历史 2.x 笔记本测量 {#historical-2-x-laptop-measurements}

早期的 Apple M3 Max 测量使用了已弃用的 2.x SQL `mget` API（3.0.0 中已移除），运行在本地回环环境中：
- [2026-09-14 Go](benchmarks/2026-09-14-m3-max.json) · [2026-09-14 客户端](benchmarks/2026-09-14-m3-max-clients.json) · [2026-09-15 Go/RESP](benchmarks/2026-09-15-m3-max-resp.json)
