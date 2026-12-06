---
layout: doc
lang: de
translation_key: resp
title: RESP2-Clients und Batch-Lookups
seo_title: "RESP2-Clients und Batch-MGET | pg_local_cache"
description: "redis-cli, Go-, Node.js- und Python-Clients per RESP2 MGET verbinden, mit Token-Authentifizierung, mTLS und geordnetem Batching ohne N+1-Abfragen."
section: Protokoll & Performance
permalink: /de/docs/resp.html
redirect_from:
  - /de/docs/go.html
  - /de/docs/node-postgres.html
  - /de/docs/batch-primary-key-lookups.html
last_modified_at: "2026-12-06"
---

# RESP2-Clients und Batch-Lookups {#resp-clients}

Verbinden Sie jeden Standard-RESP2-Client (`redis-cli`, `go-redis`, `node-redis`, `redis-py`), um ganze PostgreSQL-Zeilen über den Primärschlüssel zu lesen.

## Schlüssel- und Antwortvertrag für Batches {#key-and-response-contract}

Schlüssel identifizieren eine angebundene Tabelle und ihre Primärschlüsselspalten als JSON-Objekt:

```text
CRUD:<db>.<schema>.<table>:<json pk>
CRUD:app.public.items:{"id":42}
CRUD:app.public.orders:{"tenant_id":7,"id":42}
```

### Geordnetes Batching (`MGET`) ohne N+1-Abfragen {#graphql-dataloader-and-n1-reads}

`MGET key [key ...]` liefert ein RESP2-Array mit einem Slot pro Eingabeschlüssel, **in exakt der Anfragereihenfolge**:
- Doppelte Eingabeschlüssel behalten ihre getrennten Positionen im Antwort-Array.
- Fehlende Zeilen liefern RESP-nil (`nil` / `null` / `None`) und verschieben nie die späteren Indizes.
- Anders als `SELECT ... WHERE id = ANY($1)`, das Ergebnisse dedupliziert und umordnet, sofern nicht gegen `WITH ORDINALITY` gejoint wird, erfüllt `MGET` die Verträge von GraphQL DataLoader und Batch-Hydrierung ohne Zusatzaufwand.

| Grenze | Limit | Verhalten bei Überschreitung |
|---|---|---|
| Schlüssel pro `MGET` | `1.024` | `1.025` Schlüssel liefern `ERR MGET accepts at most 1024 keys`; ab `1.026` Schlüsseln wird `ERR invalid argument count` geliefert. |
| Kodierte Anfrage | `65.536` Byte | Der Server schließt die Verbindung, wenn die Anfrage den Eingabepuffer überschreitet. |
| Einzelne JSON-Zeile | `65.536` Byte | Größere Zeilen können nicht über RESP geliefert werden. Zeilen von `16 KiB`–`65.536 B` umgehen den Slab-Cache und werden direkt aus PostgreSQL gestreamt. |
| Gesamte `MGET`-Antwort | `66.560` Byte | Liefert `ERR response exceeds limit` statt eines teilweisen Arrays. Teilen Sie Batches mit großen Zeilen so auf, dass sie weniger als 1.024 Schlüssel enthalten. |

## Authentifizierung und TLS {#auth}

Senden Sie `AUTH <token>` (oder `AUTH <role> <token>`, passend zu `pg_local_cache.role`) vor jedem Datenbefehl. Fünf aufeinanderfolgende Fehlschläge schließen die Verbindung.

- Speichern Sie Produktions-Token in `pg_local_cache.auth_token_file` (`0400` oder `0600`).
- Listener außerhalb von Loopback benötigen natives RESP-TLS (`pg_local_cache.tls = on`) oder ausdrücklich `allow_plaintext_network = on` mit einem Token von mindestens 32 Byte. Setzen Sie `pg_local_cache.tls_ca_file`, um Client-Zertifikate zu verlangen (mTLS).

## Client-Beispiele {#connect-over-resp}

### `redis-cli` {#redis-cli}

```sh
export REDISCLI_AUTH="$PGLC_RESP_TOKEN"
redis-cli -2 -h 127.0.0.1 -p 56379 MGET 'CRUD:pglc_demo.public.items:{"id":42}'
redis-cli -2 --tls --cacert ./ca.crt --cert ./client.crt --key ./client.key \
  -h cache.example -p 6380 MGET 'CRUD:app.public.items:{"id":42}'
```

### Go (`github.com/redis/go-redis/v9`) {#go}

Setzen Sie `Protocol: 2` explizit (`go-redis/v9` verwendet RESP3, wenn `Protocol` fehlt):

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

## Fehlerantworten {#errors}

| Antwort | Bedeutung und Maßnahme |
|---|---|
| `NOAUTH Authentication required` | Senden Sie `AUTH <token>`, bevor Sie Befehle ausführen. |
| `WRONGPASS invalid authentication token` | Token oder optionaler Benutzername stimmen nicht mit der Konfiguration überein. |
| `ERR MGET accepts at most 1024 keys` | Teilen Sie Batches mit mehr als `1.024` Schlüsseln auf. |
| `ERR invalid argument count` | Die Anfrage hat das Parser-Limit erreicht (ab `1.026` Schlüsseln). |
| `ERR response exceeds limit` | Die gesamte Antwort überschritt `66.560` Byte. Verkleinern Sie die Batch-Größe. |
| `ERR busy: relation locked, retry` | Die Warteschlange für zurückgestellte Fehltreffer pro Worker ist bei DDL-Sperrkonflikten voll. Wiederholen Sie mit Backoff. |
| `ERR MGET deadline exceeded` | Das `statement_timeout_ms` der Gesamtanfrage ist während des Wartens in der Warteschlange oder beim Lesen abgelaufen. |
| `ERR PostgreSQL: …` | Fehler bei SPI-Ausführung, Lock-Timeout oder Statement-Timeout. |
| `ERR KVik key targets a different database` | Die `<db>`-Angabe des Schlüssels weicht von `pg_local_cache.database` ab. |
| `ERR unknown KVik table mapping` | Die Tabelle ist nicht über `local_cache.attach_table()` angebunden. |
| `ERR key must use CRUD:database.schema.table:{primary-key-json}` | Korrigieren Sie Präfix oder Trennzeichen-Syntax des Schlüssels. |
| `ERR KVik key must end with a primary-key JSON object` | Der Primärschlüssel muss ein JSON-Objekt `{"col":val}` sein. |
| `ERR invalid CRUD cache scope` | Das Argument von `INVALIDATE` muss `CRUD`, `CRUD:<db>`, `CRUD:<db>.<schema>.<table>` oder ein einzelner Schlüssel sein. |

RESP-Worker führen Anfragen in unabhängigen, kurzen Transaktionen unter `pg_local_cache.role` aus. Behalten Sie SQL-Transaktionen, `SELECT ... FOR UPDATE` und Read-your-writes vor dem Commit auf Ihrer SQL-Verbindung.
