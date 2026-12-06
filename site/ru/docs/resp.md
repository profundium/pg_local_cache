---
layout: doc
lang: ru
translation_key: resp
title: "Клиенты RESP2 и пакетные запросы"
seo_title: "Клиенты RESP2 и пакетный MGET | pg_local_cache"
description: "Подключите redis-cli, клиенты Go, Node.js и Python через RESP2 MGET с аутентификацией токеном, mTLS и упорядоченным пакетированием без запросов N+1."
section: "Протокол и производительность"
permalink: /ru/docs/resp.html
redirect_from:
  - /docs/go.html
  - /docs/node-postgres.html
  - /docs/batch-primary-key-lookups.html
last_modified_at: "2026-12-06"
---

# Клиенты RESP2 и пакетные запросы {#resp-clients}

Подключите любой стандартный клиент RESP2 (`redis-cli`, `go-redis`, `node-redis`, `redis-py`), чтобы читать целые строки PostgreSQL по первичному ключу.

## Контракт ключа и пакетного ответа {#key-and-response-contract}

Ключ задаёт подключённую таблицу и её столбцы первичного ключа в виде JSON-объекта:

```text
CRUD:<db>.<schema>.<table>:<json pk>
CRUD:app.public.items:{"id":42}
CRUD:app.public.orders:{"tenant_id":7,"id":42}
```

### Упорядоченный пакетный запрос (`MGET`) без N+1 {#graphql-dataloader-and-n1-reads}

`MGET key [key ...]` возвращает массив RESP2 с одним слотом на каждый входной ключ **в точном порядке запроса**:
- Дубликаты входных ключей сохраняют свои позиции в массиве ответа.
- Отсутствующие строки возвращают RESP nil (`nil` / `null` / `None`) и никогда не сдвигают индексы последующих элементов.
- В отличие от `SELECT ... WHERE id = ANY($1)`, который убирает дубликаты и переставляет результаты, если не соединить его с `WITH ORDINALITY`, `MGET` сразу выполняет контракты DataLoader в GraphQL и гидратации пакетов.

| Ограничение | Лимит | Поведение при превышении |
|---|---|---|
| Ключей в `MGET` | `1,024` | `1,025` ключей возвращают `ERR MGET accepts at most 1024 keys`; `1,026+` возвращают `ERR invalid argument count`. |
| Закодированный запрос | `65,536` байт | Сервер закрывает соединение, если запрос не помещается во входной буфер. |
| Одна строка JSON | `65,536` байт | Строки большего размера нельзя отдать по RESP. Строки `16 КиБ`–`65,536 Б` обходят slab-кэш и читаются из PostgreSQL. |
| Суммарный ответ `MGET` | `66,560` байт | Возвращает `ERR response exceeds limit` вместо частичного массива. Для пакетов с крупными строками делите запрос так, чтобы в нём было меньше `1,024` ключей. |

## Аутентификация и TLS {#auth}

Отправьте `AUTH <token>` (или `AUTH <role> <token>`, где роль совпадает с `pg_local_cache.role`) до любой команды данных. Пять неудачных попыток подряд закрывают соединение.

- Храните рабочие токены в `pg_local_cache.auth_token_file` (`0400` или `0600`).
- Слушатели вне loopback требуют нативного TLS для RESP (`pg_local_cache.tls = on`) или явного `allow_plaintext_network = on` с токеном не короче 32 байт. Задайте `pg_local_cache.tls_ca_file`, чтобы требовать клиентские сертификаты (mTLS).

## Примеры клиентов {#connect-over-resp}

### `redis-cli` {#redis-cli}

```sh
export REDISCLI_AUTH="$PGLC_RESP_TOKEN"
redis-cli -2 -h 127.0.0.1 -p 56379 MGET 'CRUD:pglc_demo.public.items:{"id":42}'
redis-cli -2 --tls --cacert ./ca.crt --cert ./client.crt --key ./client.key \
  -h cache.example -p 6380 MGET 'CRUD:app.public.items:{"id":42}'
```

### Go (`github.com/redis/go-redis/v9`) {#go}

Явно задайте `Protocol: 2`. Если `Protocol` не указан, `go-redis/v9` использует RESP3:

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

## Ответы с ошибками {#errors}

| Ответ | Значение и действие |
|---|---|
| `NOAUTH Authentication required` | Отправьте `AUTH <token>` до выполнения команд. |
| `WRONGPASS invalid authentication token` | Токен или имя пользователя не совпадают с конфигурацией. |
| `ERR MGET accepts at most 1024 keys` | Разбейте пакеты больше `1,024` ключей. |
| `ERR invalid argument count` | Запрос достиг лимита парсера (`>= 1,026` ключей). |
| `ERR response exceeds limit` | Суммарный ответ превысил `66,560` байт. Уменьшите размер пакета. |
| `ERR busy: relation locked, retry` | Очередь отложенных промахов воркера заполнена из-за блокировки DDL. Повторите запрос с backoff. |
| `ERR MGET deadline exceeded` | Суммарный `statement_timeout_ms` истёк, пока запрос ждал в очереди или читал данные. |
| `ERR PostgreSQL: …` | Ошибка выполнения SPI, таймаута блокировки или таймаута оператора. |
| `ERR KVik key targets a different database` | База `<db>` в ключе отличается от `pg_local_cache.database`. |
| `ERR unknown KVik table mapping` | Таблица не подключена через `local_cache.attach_table()`. |
| `ERR key must use CRUD:database.schema.table:{primary-key-json}` | Исправьте префикс ключа или разделители. |
| `ERR KVik key must end with a primary-key JSON object` | Первичный ключ должен быть JSON-объектом вида `{"col":val}`. |
| `ERR invalid CRUD cache scope` | Аргумент `INVALIDATE` должен быть `CRUD`, `CRUD:<db>`, `CRUD:<db>.<schema>.<table>` или одним ключом. |

Воркеры RESP выполняют команды в независимых коротких транзакциях под ролью `pg_local_cache.role`. SQL-транзакции, `SELECT ... FOR UPDATE` и чтение собственных незафиксированных записей оставляйте в своём SQL-соединении.
