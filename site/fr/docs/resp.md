---
layout: doc
lang: fr
translation_key: resp
title: Clients RESP2 et lectures par lots
seo_title: "Clients RESP2 et MGET par lots | pg_local_cache"
description: "Connectez redis-cli, les clients Go, Node.js et Python via RESP2 MGET, avec authentification par jeton, mTLS et regroupement ordonné sans requêtes N+1."
section: RESP
permalink: /fr/docs/resp.html
redirect_from:
  - /docs/go.html
  - /docs/node-postgres.html
  - /docs/batch-primary-key-lookups.html
last_modified_at: "2026-12-06"
---

# Clients RESP2 et lectures par lots {#resp-clients}

Connectez n'importe quel client RESP2 standard (`redis-cli`, `go-redis`, `node-redis`, `redis-py`) pour lire des lignes PostgreSQL entières par clé primaire.

## Contrat des clés et des réponses par lots {#key-and-response-contract}

Les clés identifient une table attachée et ses colonnes de clé primaire sous forme d'objet JSON :

```text
CRUD:<db>.<schema>.<table>:<json pk>
CRUD:app.public.items:{"id":42}
CRUD:app.public.orders:{"tenant_id":7,"id":42}
```

### Regroupement ordonné (`MGET`) sans requêtes N+1 {#graphql-dataloader-and-n1-reads}

`MGET key [key ...]` renvoie un tableau RESP2 avec un emplacement par clé d'entrée, **dans l'ordre exact de la requête** :
- Les clés d'entrée dupliquées conservent leurs positions distinctes dans le tableau de réponse.
- Les lignes absentes renvoient le nil RESP (`nil` / `null` / `None`), sans jamais décaler les index suivants.
- Contrairement à `SELECT ... WHERE id = ANY($1)` (qui dédoublonne et réordonne les résultats, sauf jointure avec `WITH ORDINALITY`), `MGET` respecte nativement les contrats de DataLoader GraphQL et d'hydratation par lots.

| Borne | Limite | Comportement en cas de dépassement |
|---|---|---|
| Clés par `MGET` | `1 024` | `1 025` clés renvoient `ERR MGET accepts at most 1024 keys` ; `1 026` clés et plus renvoient `ERR invalid argument count`. |
| Requête encodée | `65 536` octets | Le serveur ferme la connexion si la requête dépasse le tampon d'entrée. |
| Ligne JSON unique | `65 536` octets | Les lignes plus grandes ne peuvent pas être servies via RESP ; les lignes de `16 KiB` à `65 536 o` contournent l'arène slab et sont diffusées depuis PostgreSQL. |
| Réponse `MGET` agrégée | `66 560` octets | Renvoie `ERR response exceeds limit` au lieu d'un tableau partiel. Découpez les lots de grandes lignes en moins de 1 024 clés. |

## Authentification et TLS {#auth}

Envoyez `AUTH <token>` (ou `AUTH <role> <token>` correspondant à `pg_local_cache.role`) avant toute commande de données ; cinq échecs consécutifs ferment la connexion.

- Stockez les jetons de production dans `pg_local_cache.auth_token_file` (`0400` ou `0600`).
- Les écouteurs hors loopback exigent le TLS RESP natif (`pg_local_cache.tls = on`) ou `allow_plaintext_network = on` explicite avec un jeton d'au moins 32 octets. Définissez `pg_local_cache.tls_ca_file` pour exiger des certificats clients (mTLS).

## Exemples de clients {#connect-over-resp}

### `redis-cli` {#redis-cli}

```sh
export REDISCLI_AUTH="$PGLC_RESP_TOKEN"
redis-cli -2 -h 127.0.0.1 -p 56379 MGET 'CRUD:pglc_demo.public.items:{"id":42}'
redis-cli -2 --tls --cacert ./ca.crt --cert ./client.crt --key ./client.key \
  -h cache.example -p 6380 MGET 'CRUD:app.public.items:{"id":42}'
```

### Go (`github.com/redis/go-redis/v9`) {#go}

Forcez `Protocol: 2` (`go-redis/v9` utilise RESP3 par défaut si `Protocol` est omis) :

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

## Réponses d'erreur {#errors}

| Réponse | Signification et action |
|---|---|
| `NOAUTH Authentication required` | Envoyez `AUTH <token>` avant d'émettre des commandes. |
| `WRONGPASS invalid authentication token` | Le jeton ou le nom d'utilisateur optionnel ne correspond pas à la configuration. |
| `ERR MGET accepts at most 1024 keys` | Découpez les lots de plus de `1 024` clés. |
| `ERR invalid argument count` | La requête a atteint la limite de l'analyseur (`>= 1 026` clés). |
| `ERR response exceeds limit` | La réponse agrégée a dépassé `66 560` octets ; réduisez la taille du lot. |
| `ERR busy: relation locked, retry` | La file de miss différés du worker est pleine à cause d'une contention de verrou DDL ; réessayez avec un délai croissant. |
| `ERR MGET deadline exceeded` | Le `statement_timeout_ms` agrégé a expiré pendant l'attente en file ou la lecture. |
| `ERR PostgreSQL: …` | Erreur d'exécution SPI, de délai de verrou ou de délai d'instruction. |
| `ERR KVik key targets a different database` | La base `<db>` de la clé diffère de `pg_local_cache.database`. |
| `ERR unknown KVik table mapping` | La table n'est pas attachée via `local_cache.attach_table()`. |
| `ERR key must use CRUD:database.schema.table:{primary-key-json}` | Corrigez le préfixe ou la syntaxe des délimiteurs de la clé. |
| `ERR KVik key must end with a primary-key JSON object` | La clé primaire doit être un objet JSON `{"col":val}`. |
| `ERR invalid CRUD cache scope` | L'argument de `INVALIDATE` doit être `CRUD`, `CRUD:<db>`, `CRUD:<db>.<schema>.<table>` ou une clé unique. |

Les workers RESP exécutent leurs requêtes dans de courtes transactions indépendantes sous `pg_local_cache.role`. Conservez les transactions SQL, les `SELECT ... FOR UPDATE` et les lectures de vos propres écritures non validées sur votre connexion SQL.
