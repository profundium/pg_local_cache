---
layout: doc
lang: zh
translation_key: QUICKSTART
title: "在本地试用 pg_local_cache"
seo_title: "在本地试用 pg_local_cache | PostgreSQL 行缓存"
description: "启动一次性 PostgreSQL 16 容器，运行 pg_local_cache 3.1.0，通过已认证的 RESP2 MGET 查询行数据，查看命中计数，并验证提交与回滚行为。"
section: "快速开始"
permalink: /zh/docs/QUICKSTART.html
last_modified_at: "2026-12-06"
---
# 在本地试用 pg_local_cache {#try-pg-local-cache-locally}

在隔离的 PostgreSQL 16 Docker 容器中运行 `pg_local_cache` 3.1.0，不会触及宿主机上的任何现有数据库。需要 Git 以及支持 `up --wait` 的 Docker Compose。

## 启动一次性容器 {#start-the-disposable-container}

```bash
git clone https://github.com/profundium/pg_local_cache.git
cd pg_local_cache
docker compose -f examples/compose.yaml -f examples/compose.resp.yaml up --build --wait
```

Compose 会从源码构建扩展，并使用容器内的 `tmpfs`，将 PostgreSQL 绑定到 `127.0.0.1:55432`，将 RESP2 绑定到 `127.0.0.1:56379`。演示覆盖配置会在回环地址上启用明文访问，并使用固定的开发令牌（`DemoRespToken_0123456789abcdef0123456789`）。在生产环境中，请同时替换这两项。

如果本机的 `55432` 端口已被占用，请在启动 Compose 之前导出 `PGLC_DEMO_PORT`，并在 Node.js 检查期间保持该变量：

```bash
export PGLC_DEMO_PORT=55433
```

## 通过 RESP 读取 {#read-over-resp}

容器初始化时会在 `public.items` 中写入 4,096 行数据，并且只把这张表附加到 `pg_local_cache`。

```bash
export REDISCLI_AUTH=DemoRespToken_0123456789abcdef0123456789
redis-cli -2 -p 56379 MGET \
  'CRUD:pglc_demo.public.items:{"id":42}' \
  'CRUD:pglc_demo.public.items:{"id":7}' \
  'CRUD:pglc_demo.public.items:{"id":42}' \
  'CRUD:pglc_demo.public.items:{"id":999999}'
```

`MGET` 会保留输入位置和重复键：下标 `0` 和 `2` 都以 JSON 字符串形式返回第 `42` 行，而不存在的键 `999999` 返回 `(nil)`。

在 `psql` 中检查 worker 就绪状态和缓存命中计数：

```bash
docker compose -f examples/compose.yaml exec -T postgres \
  psql -X -v ON_ERROR_STOP=1 -U postgres -d pglc_demo \
  -c 'SELECT local_cache.health();' \
  -c 'SELECT local_cache.stats();'
```

`local_cache.health()` 会报告 `ready: true`。连续运行两次 `MGET` 命令后，`local_cache.stats()` 中的 `cache_hits` 会增加。

## 检查提交与回滚 {#check-commit-and-rollback}

如果本机已安装 Node.js 20 或更高版本，请运行并发写入/回滚验证脚本：

```bash
npm --prefix examples/node-postgres ci --ignore-scripts
npm --prefix examples/node-postgres run demo
```

该脚本通过 RESP2 读取，并通过 SQL `pg` 写入。它会检查预热命中、键顺序保持、`COMMIT` 之后的失效，以及 `ROLLBACK` 之后缓存的保留。由于 RESP worker 在 `pg_local_cache.role` 下通过独立的短事务查询 PostgreSQL，它们看不到另一会话中未提交的写入。

## 清理 {#tear-down}

```bash
docker compose -f examples/compose.yaml -f examples/compose.resp.yaml down
```

停止 Compose 会丢弃 `tmpfs` 中的数据库，并且不会影响宿主机。

## 后续步骤 {#next-steps}

- 连接 [Go、Node.js 或 Python 的 RESP2 客户端](/zh/docs/resp)
- 追踪[提交前写入失效](/zh/docs/cache-invalidation)
- [在现有 PostgreSQL 14–19 服务器上安装](/zh/docs/INSTALL_EXISTING)
- 复现 [3.1.0 基准对比](/zh/docs/BENCHMARKS#reproduce-with-bench)
