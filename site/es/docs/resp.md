---
layout: doc
lang: es
translation_key: resp
title: Clientes RESP2 y búsquedas por lotes
seo_title: "Clientes RESP2 y MGET por lotes | pg_local_cache"
description: Conecta redis-cli, Go, Node.js y Python mediante RESP2 MGET, autenticación por token, mTLS y lotes ordenados sin consultas N+1.
section: Protocolo y rendimiento
permalink: /es/docs/resp.html
redirect_from:
  - /es/docs/go.html
  - /es/docs/node-postgres.html
  - /es/docs/batch-primary-key-lookups.html
last_modified_at: "2026-12-06"
---

# Clientes RESP2 y búsquedas por lotes {#resp-clients}

Conecta cualquier cliente RESP2 estándar (`redis-cli`, `go-redis`, `node-redis`, `redis-py`) para leer filas completas de PostgreSQL por clave primaria.

## Contrato de claves y de respuestas por lotes {#key-and-response-contract}

Las claves identifican una tabla asociada y sus columnas de clave primaria como objeto JSON:

```text
CRUD:<db>.<schema>.<table>:<json pk>
CRUD:app.public.items:{"id":42}
CRUD:app.public.orders:{"tenant_id":7,"id":42}
```

### Lotes ordenados (`MGET`) sin consultas N+1 {#graphql-dataloader-and-n1-reads}

`MGET key [key ...]` devuelve un array RESP2 con una posición por cada clave de entrada **en el orden exacto de la solicitud**:
- Las claves de entrada duplicadas conservan sus posiciones separadas en el array de respuesta.
- Las filas ausentes devuelven nil de RESP (`nil` / `null` / `None`), sin desplazar los índices posteriores.
- A diferencia de `SELECT ... WHERE id = ANY($1)` (que elimina duplicados y reordena los resultados salvo que se una con `WITH ORDINALITY`), `MGET` cumple sin más los contratos de DataLoader de GraphQL y de hidratación por lotes.

| Límite | Valor | Comportamiento al superarlo |
|---|---|---|
| Claves por `MGET` | `1.024` | `1.025` claves devuelven `ERR MGET accepts at most 1024 keys`; `1.026` o más devuelven `ERR invalid argument count`. |
| Solicitud codificada | `65.536` bytes | El servidor cierra la conexión si la solicitud supera el búfer de entrada. |
| Fila JSON individual | `65.536` bytes | Las filas mayores no se pueden servir por RESP; las filas de `16 KiB`–`65.536 B` omiten la arena slab y se transmiten desde PostgreSQL. |
| Respuesta agregada de `MGET` | `66.560` bytes | Devuelve `ERR response exceeds limit` en lugar de un array parcial. Divide los lotes de filas grandes en grupos de menos de 1.024 claves. |

## Autenticación y TLS {#auth}

Envía `AUTH <token>` (o `AUTH <role> <token>`, con el rol de `pg_local_cache.role`) antes de cualquier comando de datos; cinco fallos consecutivos cierran la conexión.

- Guarda los tokens de producción en `pg_local_cache.auth_token_file` (`0400` o `0600`).
- Los listeners fuera de loopback requieren TLS nativo de RESP (`pg_local_cache.tls = on`) o `allow_plaintext_network = on` explícito con un token de al menos 32 bytes. Define `pg_local_cache.tls_ca_file` para exigir certificados de cliente (mTLS).

## Ejemplos de cliente {#connect-over-resp}

### `redis-cli` {#redis-cli}

```sh
export REDISCLI_AUTH="$PGLC_RESP_TOKEN"
redis-cli -2 -h 127.0.0.1 -p 56379 MGET 'CRUD:pglc_demo.public.items:{"id":42}'
redis-cli -2 --tls --cacert ./ca.crt --cert ./client.crt --key ./client.key \
  -h cache.example -p 6380 MGET 'CRUD:app.public.items:{"id":42}'
```

### Go (`github.com/redis/go-redis/v9`) {#go}

Fija `Protocol: 2` (`go-redis/v9` usa RESP3 por defecto si omites `Protocol`):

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

### Node.js (`redis@^4`) {#nodejs}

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

### Python (`redis`) {#python}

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

## Respuestas de error {#errors}

| Respuesta | Significado y acción |
|---|---|
| `NOAUTH Authentication required` | Envía `AUTH <token>` antes de emitir comandos. |
| `WRONGPASS invalid authentication token` | El token o el nombre de usuario opcional no coincide con la configuración. |
| `ERR MGET accepts at most 1024 keys` | Divide los lotes que superen `1.024` claves. |
| `ERR invalid argument count` | La solicitud alcanzó el límite del parser (`>= 1.026` claves). |
| `ERR response exceeds limit` | La respuesta agregada superó `66.560` bytes; reduce el tamaño del lote. |
| `ERR busy: relation locked, retry` | La cola de fallos aplazados por worker está llena por contención de bloqueos DDL; reintenta con backoff. |
| `ERR MGET deadline exceeded` | El `statement_timeout_ms` agregado venció mientras la solicitud estaba en cola o leyendo. |
| `ERR PostgreSQL: …` | Error de ejecución SPI, de `lock_timeout` o de `statement_timeout`. |
| `ERR KVik key targets a different database` | La `<db>` de la clave es distinta de `pg_local_cache.database`. |
| `ERR unknown KVik table mapping` | La tabla no está asociada mediante `local_cache.attach_table()`. |
| `ERR key must use CRUD:database.schema.table:{primary-key-json}` | Corrige el prefijo de la clave o la sintaxis de los delimitadores. |
| `ERR KVik key must end with a primary-key JSON object` | La clave primaria debe ser un objeto JSON `{"col":val}`. |
| `ERR invalid CRUD cache scope` | El argumento de `INVALIDATE` debe ser `CRUD`, `CRUD:<db>`, `CRUD:<db>.<schema>.<table>` o una sola clave. |

Los workers RESP se ejecutan en transacciones cortas e independientes bajo `pg_local_cache.role`. Mantén las transacciones SQL, `SELECT ... FOR UPDATE` y las lecturas de tus propias escrituras no confirmadas en tu conexión SQL.
