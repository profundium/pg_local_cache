# RESP2 clients and batch lookups

Connect any standard RESP2 client (`redis-cli`, `go-redis`, `node-redis`, `redis-py`) to read whole PostgreSQL rows by primary key.

## Key and batch response contract

Keys identify an attached table and its primary-key columns as a JSON object:

```text
CRUD:<db>.<schema>.<table>:<json pk>
CRUD:app.public.items:{"id":42}
CRUD:app.public.orders:{"tenant_id":7,"id":42}
```

### Single-key (`GET`) and ordered batch (`MGET`) lookups

- `GET key` returns a single RESP2 bulk string (`$<len>\r\n...`) or RESP nil (`$-1\r\n`, including cached negative hits), or `-ERR wrong number of arguments` if arity differs from 1 key.
- `MGET key [key ...]` returns a RESP2 array with one slot per input key **in exact request order**:
  - Duplicate input keys retain their separate positions in the reply array.
  - Missing rows return RESP nil (`nil` / `null` / `None`), never shifting later indices.
  - Unlike `SELECT ... WHERE id = ANY($1)` (which deduplicates and reorders results unless joined against `WITH ORDINALITY`), `MGET` satisfies GraphQL DataLoader and batch hydration contracts out of the box.

| Bound | Limit | Behavior when exceeded |
|---|---|---|
| Keys per `MGET` | `1,024` | `1,025` keys return `ERR MGET accepts at most 1024 keys`; `1,026+` return `ERR invalid argument count`. |
| Encoded request | `65,536` bytes | Server closes the connection if the request exceeds the input buffer. |
| Single JSON row | `65,536` bytes | Larger rows cannot be served over RESP; rows `8 KiB`–`65,536 B` bypass the slab cache and stream from PostgreSQL. |
| Aggregate `MGET` reply | `66,560` bytes | Returns `ERR response exceeds limit` instead of a partial array. Split large-row batches smaller than 1,024 keys. |

## Authentication and TLS

Send `AUTH <token>` (or `AUTH <role> <token>` matching `pg_local_cache.role`) before any data command; five consecutive failures close the connection.

- Store production tokens in `pg_local_cache.auth_token_file` (`0400` or `0600`).
- Non-loopback listeners require native RESP TLS (`pg_local_cache.tls = on`) or explicit `allow_plaintext_network = on` with a token of at least 32 bytes. Set `pg_local_cache.tls_ca_file` to require client certificates (mTLS).

## Client examples

### `redis-cli`

```sh
export REDISCLI_AUTH="$PGLC_RESP_TOKEN"
redis-cli -2 -h 127.0.0.1 -p 56379 MGET 'CRUD:pglc_demo.public.items:{"id":42}'
redis-cli -2 --tls --cacert ./ca.crt --cert ./client.crt --key ./client.key \
  -h cache.example -p 6380 MGET 'CRUD:app.public.items:{"id":42}'
```

### Go

Using `github.com/redis/go-redis/v9` — force `Protocol: 2` (`go-redis/v9` defaults to RESP3 when `Protocol` is omitted):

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

### Node.js

Using `redis@^4`:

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

### Python

Using `redis`:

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

## Error replies

| Reply | Meaning and action |
|---|---|
| `NOAUTH Authentication required` | Send `AUTH <token>` before issuing commands. |
| `WRONGPASS invalid authentication token` | Token or optional username does not match config. |
| `ERR MGET accepts at most 1024 keys` | Split batches above `1,024` keys. |
| `ERR invalid argument count` | Request reached parser limit (`>= 1,026` keys). |
| `ERR response exceeds limit` | Aggregate reply exceeded `66,560` bytes; shrink batch size. |
| `ERR busy: relation locked, retry` | Per-worker deferred-miss queue is full under DDL lock contention; retry with backoff. |
| `ERR GET deadline exceeded` / `ERR MGET deadline exceeded` | Aggregate `statement_timeout_ms` expired while queued or reading. |
| `ERR PostgreSQL: …` | SPI execution, lock timeout, or statement timeout error. |
| `ERR key targets a different database` | Key `<db>` differs from `pg_local_cache.database`. |
| `ERR unknown table mapping` | Table is not attached via `local_cache.attach_table()`. |
| `ERR key must use CRUD:database.schema.table:{primary-key-json}` | Fix key prefix or delimiter syntax. |
| `ERR key must end with a primary-key JSON object` | Primary key must be a JSON object `{"col":val}`. |
| `ERR invalid CRUD cache scope` | `INVALIDATE` argument must be `CRUD`, `CRUD:<db>`, `CRUD:<db>.<schema>.<table>`, or a single key. |

RESP workers execute in independent short transactions under `pg_local_cache.role`. Keep SQL transactions, `SELECT ... FOR UPDATE`, and uncommitted read-your-writes on your SQL connection.
