---
layout: doc
lang: zh
translation_key: resp
title: "RESP2 客户端与批量查询"
seo_title: "RESP2 客户端与批量 MGET | pg_local_cache"
description: "使用 RESP2 MGET、令牌认证、mTLS 和保序批处理连接 redis-cli、Go、Node.js 与 Python 客户端，避免 N+1 查询。"
section: "协议与性能"
permalink: /zh/docs/resp.html
last_modified_at: "2026-12-06"
---
# RESP2 客户端与批量查询 {#resp2-clients-and-batch-lookups}

任何标准 RESP2 客户端（`redis-cli`、`go-redis`、`node-redis`、`redis-py`）都可以通过主键读取完整的 PostgreSQL 行。

## 键与批量响应约定 {#key-and-batch-response-contract}

键以 JSON 对象的形式标识已附加的表及其主键列：

```text
CRUD:<db>.<schema>.<table>:<json pk>
CRUD:app.public.items:{"id":42}
CRUD:app.public.orders:{"tenant_id":7,"id":42}
```

### 保序批处理（`MGET`），且无 N+1 查询 {#ordered-batching-without-n1-queries}

`MGET key [key ...]` 返回一个 RESP2 数组，每个输入键占一个槽位，并且**严格按照请求顺序**排列：
- 重复的输入键在应答数组中保留各自的位置。
- 缺失的行返回 RESP nil（`nil` / `null` / `None`），且不会导致后续下标错位。
- 与 `SELECT ... WHERE id = ANY($1)` 不同（后者会去重并重排结果，除非与 `WITH ORDINALITY` 连接），`MGET` 开箱即满足 GraphQL DataLoader 和批量水合的约定。

| 限制项 | 上限 | 超出时的行为 |
|---|---|---|
| 每次 `MGET` 的键数 | `1,024` | `1,025` 个键返回 `ERR MGET accepts at most 1024 keys`；`1,026+` 个键返回 `ERR invalid argument count`。 |
| 编码后的请求 | `65,536` 字节 | 如果请求超过输入缓冲区，服务器会关闭连接。 |
| 单个 JSON 行 | `65,536` 字节 | 更大的行无法通过 RESP 提供；`16 KiB`–`65,536 B` 的行会绕过 slab 缓存，直接从 PostgreSQL 流式返回。 |
| 聚合 `MGET` 应答 | `66,560` 字节 | 返回 `ERR response exceeds limit`，而不是部分数组。对于大行批次，请将键数拆分到 1,024 以下。 |

## 认证与 TLS {#authentication-and-tls}

在执行任何数据命令前，发送 `AUTH <token>`（或与 `pg_local_cache.role` 匹配的 `AUTH <role> <token>`）；连续五次失败会关闭连接。

- 将生产令牌存放在 `pg_local_cache.auth_token_file` 中（权限为 `0400` 或 `0600`）。
- 非回环监听器需要原生 RESP TLS（`pg_local_cache.tls = on`），或者显式设置 `allow_plaintext_network = on`，且令牌至少为 32 字节。设置 `pg_local_cache.tls_ca_file` 可要求客户端证书（mTLS）。

## 客户端示例 {#client-examples}

### `redis-cli` {#redis-cli}

```sh
export REDISCLI_AUTH="$PGLC_RESP_TOKEN"
redis-cli -2 -h 127.0.0.1 -p 56379 MGET 'CRUD:pglc_demo.public.items:{"id":42}'
redis-cli -2 --tls --cacert ./ca.crt --cert ./client.crt --key ./client.key \
  -h cache.example -p 6380 MGET 'CRUD:app.public.items:{"id":42}'
```

### Go {#go}

使用 `github.com/redis/go-redis/v9`，必须显式设置 `Protocol: 2`（省略 `Protocol` 时，`go-redis/v9` 默认使用 RESP3）：

```go
package main

import (
	"context"
	"crypto/tls"
	"crypto/x509"
	"fmt"
	"os"

	"github.com/redis/go-redis/v9"
)

func main() {
	// Loopback plaintext: omit TLSConfig. Production mTLS shown below:
	ca, err := os.ReadFile("./ca.crt")
	if err != nil { panic(err) }
	roots := x509.NewCertPool()
	if !roots.AppendCertsFromPEM(ca) { panic("invalid CA") }
	cert, err := tls.LoadX509KeyPair("./client.crt", "./client.key")
	if err != nil { panic(err) }

	client := redis.NewClient(&redis.Options{
		Addr:     "cache.example:6380",
		Password: os.Getenv("PGLC_RESP_TOKEN"),
		Protocol: 2,
		TLSConfig: &tls.Config{
			MinVersion:   tls.VersionTLS12,
			ServerName:   "cache.example",
			RootCAs:      roots,
			Certificates: []tls.Certificate{cert},
		},
	})
	defer client.Close()

	rows, err := client.MGet(context.Background(), `CRUD:app.public.items:{"id":42}`).Result()
	if err != nil { panic(err) }
	fmt.Printf("%v\n", rows)
}
```

### Node.js {#nodejs}

使用 `redis@^4`：

```js
import { readFileSync } from 'node:fs';
import { createClient } from 'redis';

// For loopback demo, omit `tls`, `servername`, `ca`, `cert`, `key` and set port: 56379.
const client = createClient({
  socket: {
    host: 'cache.example',
    port: 6380,
    tls: true,
    servername: 'cache.example',
    ca: [readFileSync('./ca.crt')],
    cert: readFileSync('./client.crt'),
    key: readFileSync('./client.key'),
  },
  password: process.env.PGLC_RESP_TOKEN,
});

client.on('error', console.error);
await client.connect();
try {
  console.log(await client.mGet(['CRUD:app.public.items:{"id":42}']));
} finally {
  await client.quit();
}
```

### Python {#python}

使用 `redis`：

```python
import os
import redis

client = redis.Redis(
    host="cache.example",
    port=6380,
    password=os.environ["PGLC_RESP_TOKEN"],
    decode_responses=True,
    protocol=2,
    ssl=True,
    ssl_ca_certs="./ca.crt",
    ssl_certfile="./client.crt",
    ssl_keyfile="./client.key",
    ssl_cert_reqs="required",
    ssl_check_hostname=True,
)
print(client.execute_command("MGET", 'CRUD:app.public.items:{"id":42}'))
client.close()
```

## 错误应答 {#error-replies}

| 应答 | 含义与处理方式 |
|---|---|
| `NOAUTH Authentication required` | 在发出命令前发送 `AUTH <token>`。 |
| `WRONGPASS invalid authentication token` | 令牌或可选用户名与配置不匹配。 |
| `ERR MGET accepts at most 1024 keys` | 将超过 `1,024` 个键的批次拆分。 |
| `ERR invalid argument count` | 请求达到解析器上限（`>= 1,026` 个键）。 |
| `ERR response exceeds limit` | 聚合应答超过 `66,560` 字节；请缩小批次大小。 |
| `ERR busy: relation locked, retry` | DDL 锁争用下，每个 worker 的延迟未命中队列已满；请退避后重试。 |
| `ERR MGET deadline exceeded` | 排队或读取期间，聚合的 `statement_timeout_ms` 已过期。 |
| `ERR PostgreSQL: …` | SPI 执行、锁超时或语句超时错误。 |
| `ERR KVik key targets a different database` | 键中的 `<db>` 与 `pg_local_cache.database` 不同。 |
| `ERR unknown KVik table mapping` | 表未通过 `local_cache.attach_table()` 附加。 |
| `ERR key must use CRUD:database.schema.table:{primary-key-json}` | 修正键的前缀或分隔符语法。 |
| `ERR KVik key must end with a primary-key JSON object` | 主键必须是 JSON 对象 `{"col":val}`。 |
| `ERR invalid CRUD cache scope` | `INVALIDATE` 的参数必须是 `CRUD`、`CRUD:<db>`、`CRUD:<db>.<schema>.<table>` 或单个键。 |

RESP worker 在 `pg_local_cache.role` 下以独立的短事务执行。请将 SQL 事务、`SELECT ... FOR UPDATE` 以及未提交的读己之写保留在你的 SQL 连接上。
