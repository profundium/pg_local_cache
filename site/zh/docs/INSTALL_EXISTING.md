---
layout: doc
lang: zh
translation_key: INSTALL_EXISTING
title: "在 PostgreSQL 14–18 上安装 pg_local_cache"
seo_title: "在 PostgreSQL 14–18 上安装 pg_local_cache"
description: "安装经过校验的 Debian 或 RPM 软件包，通过 PGXN 或 PGXS 构建，配置 shared_preload_libraries 与 mTLS，并初始化 pg_local_cache。"
section: "快速开始"
permalink: /zh/docs/INSTALL_EXISTING.html
last_modified_at: "2026-12-06"
---
# 在 PostgreSQL 14–18 上安装 {#install-on-postgresql-14-18}

`pg_local_cache` 可在 Linux 上配合 PostgreSQL 14–18 运行。安装需要数据库超级用户权限；通过 `shared_preload_libraries` 加载共享内存模块需要重启一次 PostgreSQL。

## 1. 安装二进制文件 {#install-the-binary}

### Debian 和 Ubuntu（`.deb`） {#debian-and-ubuntu-deb}

发布的 `.deb` 包面向 Debian 12+（`glibc >= 2.36`）。请从 [GitHub Releases](https://github.com/profundium/pg_local_cache/releases) 下载 `postgresql-<major>-pg-local-cache_<version>-1_<arch>.deb` 和 `SHA256SUMS`，验证校验和与构建证明后安装：

```bash
sha256sum -c --ignore-missing SHA256SUMS
gh attestation verify <file>.deb --repo profundium/pg_local_cache
sudo apt install ./<file>.deb
```

### RHEL、Rocky Linux 和 AlmaLinux 9（`.rpm`） {#rhel-rocky-linux-and-almalinux-9-rpm}

RPM 包需要 PGDG 的 PostgreSQL 服务器包（来自 [PGDG Yum](https://www.postgresql.org/download/linux/redhat/) 的 `postgresql<major>-server`），并安装到 `/usr/pgsql-<major>` 下。如果你的服务器使用操作系统厂商提供的 PostgreSQL 包而非 PGDG 包，请[从源码构建](#pgxn-or-source-pgxs)。

```bash
sha256sum -c --ignore-missing SHA256SUMS
gh attestation verify <file>.rpm --repo profundium/pg_local_cache
sudo dnf install ./<file>.rpm
```

### PGXN 或源码（PGXS） {#pgxn-or-source-pgxs}

安装 PostgreSQL 服务器开发头文件（`postgresql-server-dev-<major>` 或 `postgresql<major>-devel`）、C 编译器和 GNU Make，然后将 `pg_config` 指向目标集群：

```bash
# Via PGXN
pgxn install --pg_config /path/to/pg_config --sudo sudo pg_local_cache

# Or build from source (PGXS)
make PG_CONFIG=/path/to/pg_config && \
  sudo make PG_CONFIG=/path/to/pg_config install
```

## 2. 在重启前配置 `postgresql.conf` {#configure-postgresql-conf}

将 `pg_local_cache` 追加到 `shared_preload_libraries`（保留已预加载的其他扩展），设置唯一的目标数据库（`pg_local_cache.database`），并配置专用的 worker 角色和令牌文件。

对于非回环流量，请启用原生 RESP TLS（需要使用 OpenSSL 构建的 PostgreSQL）。RESP TLS 使用 `pg_local_cache.tls_*` 设置，而不是 PostgreSQL 的 SQL `ssl_*` 设置：

```ini
shared_preload_libraries = 'pg_local_cache'
pg_local_cache.database = 'app'
pg_local_cache.role = 'local_cache_worker'
pg_local_cache.port = 6380
pg_local_cache.bind_address = '10.0.0.10'
pg_local_cache.auth_token_file = '/secure/path/token'
pg_local_cache.cache_entries = 262144
pg_local_cache.memory_budget_mb = 384
pg_local_cache.tls = on
pg_local_cache.tls_cert_file = '/secure/path/resp.crt'
pg_local_cache.tls_key_file = '/secure/path/resp.key'
pg_local_cache.tls_ca_file = '/secure/path/client-ca.crt'
pg_local_cache.tls_min_protocol_version = 'TLSv1.2'
pg_local_cache.allow_plaintext_network = off
```

启动时会强制执行以下约束：
- **私钥和令牌文件权限**：归 PostgreSQL 操作系统用户所有，权限为 `0600`（令牌文件可为 `0400`）；或者归 root 所有，权限为 `0640`，并且可被 PostgreSQL 用户组读取。
- **非回环明文**：除非设置了 `pg_local_cache.allow_plaintext_network = on`，且认证令牌至少为 32 字节，否则拒绝启动。
- **仅服务端 TLS**：如果不需要客户端证书（mTLS），请省略 `pg_local_cache.tls_ca_file`。

在调整预算或 `max_clients` 之前，请参阅[内存布局与 GUC](/zh/docs/TECHNICAL#shared-memory-and-configuration)。

## 3. 重启 PostgreSQL {#restart-postgresql}

使用集群管理工具重启，使 postmaster 预分配共享内存并启动后台 worker：

```bash
# Debian / Ubuntu
sudo systemctl restart postgresql@<major>-main

# RHEL / Rocky / Alma
sudo systemctl restart postgresql-<major>

# Patroni
patronictl edit-config <cluster>
patronictl restart <cluster>
```

在 Kubernetes 中，请将匹配的扩展包打入 PostgreSQL 容器镜像，并通过 operator 滚动更新集群。

## 4. 创建扩展、worker 角色和表映射 {#create-the-extension-worker-role-and-table-mappings}

以超级用户身份连接到 `pg_local_cache.database`。创建一个带 `LOGIN` 且权限最小的非超级用户 worker 角色：

```sql
CREATE EXTENSION IF NOT EXISTS pg_local_cache;
CREATE ROLE local_cache_worker LOGIN NOINHERIT NOSUPERUSER
    NOCREATEDB NOCREATEROLE NOREPLICATION NOBYPASSRLS;
GRANT CONNECT ON DATABASE app TO local_cache_worker;
GRANT USAGE ON SCHEMA local_cache TO local_cache_worker;
GRANT SELECT ON TABLE local_cache.mapping TO local_cache_worker;
GRANT SELECT ON TABLE public.items TO local_cache_worker;
```

### 附加表 {#attach-a-table}

附加符合条件的永久堆表（`attach_table` 会安装扩展所有的触发器，并将主键布局记录到 `local_cache.mapping` 中）：

```sql
SELECT local_cache.attach_table('public.items'::regclass);
```

### 验证健康状态 {#verify-health}

验证 worker 启动情况和映射收敛：

```sql
SELECT local_cache.health();
```

如果你通过 DDL 修改了已映射表的列或主键，请运行 `SELECT local_cache.reconcile_table('public.items'::regclass);`（或 `local_cache.reconcile_all()`）。

## 5. 升级或卸载 {#upgrade-or-uninstall}

从 3.0.0 升级到 3.1.0 需要替换二进制文件并重启 PostgreSQL；请参阅[升级指南](/zh/docs/UPGRADING)。

### 卸载 {#uninstall}

要完全删除 `pg_local_cache`：

```sql
SELECT local_cache.detach_table('public.items'::regclass);
DROP EXTENSION pg_local_cache;
```

然后从 `shared_preload_libraries` 中移除 `pg_local_cache`，重启 PostgreSQL，并删除操作系统软件包：

```bash
sudo apt remove postgresql-<major>-pg-local-cache   # Debian/Ubuntu
sudo dnf remove pg_local_cache_<major>             # RHEL/Rocky/Alma
```
