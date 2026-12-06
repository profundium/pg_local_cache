---
layout: doc
sidebar: false
aside: false
prev: false
next: false
lang: fr
translation_key: blog-ordered-batch-reads
title: "Préserver l'ordre et les doublons dans les lectures de lignes par lots"
description: "Pourquoi WHERE id = ANY($1) brouille les positions d'un lot, comment WITH ORDINALITY les rétablit en SQL, et ce que garantit RESP2 MGET."
date: "2026-09-22"
last_modified_at: "2026-12-06"
topic: application
permalink: /fr/blog/ordered-batch-reads/
---

# Préserver l'ordre et les doublons dans les lectures de lignes par lots {#batch-reads-need-a-result-contract}

Remplacer une boucle N+1 de requêtes par clé primaire par `WHERE id = ANY($1::bigint[])` réduit les allers-retours, mais casse silencieusement les appelants qui attendent un tableau positionnel 1 pour 1.

## Pourquoi les ensembles SQL cassent les appelants positionnels {#set-versus-list}

Avec les identifiants d'entrée `[42, 7, 42, NULL, -1]`, un appelant comme le `DataLoader` de GraphQL attend **cinq** réponses dans cet ordre exact. `WHERE id = ANY($1)` renvoie au plus deux lignes (`7` et `42`) :
- La clé dupliquée `42` se réduit à une seule ligne.
- La clé absente `-1` et la valeur `NULL` disparaissent silencieusement.
- L'ordre de sortie suit le parcours d'index ou de heap, et non le tableau d'entrée (et `ORDER BY id` trie par valeur, pas par ordre de la requête).

## Option 1 : conserver l'alignement positionnel dans SQL {#explicit-positions}

Si vous avez besoin de filtres SQL, de projections de colonnes ou d'instantanés limités à la transaction, passez le tableau en paramètre et joignez-le à `WITH ORDINALITY` :

```sql
WITH requested AS (
  SELECT key, position
  FROM unnest(ARRAY[42, 7, 42, NULL, -1]::bigint[])
       WITH ORDINALITY AS input(key, position)
)
SELECT requested.position,
       requested.key,
       CASE WHEN items.id IS NULL THEN NULL
            ELSE row_to_json(items)::text END AS row
FROM requested
LEFT JOIN public.items AS items ON items.id = requested.key
ORDER BY requested.position;
```

Chaque position demandée reste intacte, les doublons se répètent, et les clés absentes ou `NULL` renvoient `NULL` SQL.

## Option 2 : utiliser RESP2 `MGET` pour les lignes entières attachées {#whole-row-api}

Pour les recherches de lignes entières par clé primaire sur les tables attachées à `pg_local_cache`, RESP2 `MGET` garantit nativement la parité positionnelle :

```bash
export REDISCLI_AUTH=DemoRespToken_0123456789abcdef0123456789
redis-cli -2 -p 56379 MGET \
  'CRUD:pglc_demo.public.items:{"id":42}' \
  'CRUD:pglc_demo.public.items:{"id":7}' \
  'CRUD:pglc_demo.public.items:{"id":42}' \
  'CRUD:pglc_demo.public.items:{"id":-1}'
```

Les emplacements `0` et `2` renvoient tous deux la ligne `42`, l'emplacement `1` renvoie la ligne `7`, et l'emplacement `3` renvoie `(nil)`. Deux limites sont à noter par rapport au SQL :
- Chaque clé RESP encode une valeur de clé primaire (`CRUD:<db>.<schema>.<table>:<json pk>`), donc filtrez côté client les clés SQL `NULL` avant de construire la commande, et réinsérez `null` à ces index.
- Chaque commande `MGET` accepte au plus **1 024 clés** et **66 560 octets de réponse** (`65 536` octets au maximum par requête/ligne). Découpez explicitement les lots plus grands, en gardant à l'esprit que des appels `MGET` séparés sous `READ COMMITTED` peuvent observer des instantanés différents.

Consultez [Clients RESP2 et lectures par lots](../docs/resp.md) pour des exemples Go, Node.js et Python.
