---
layout: doc
sidebar: false
aside: false
prev: false
next: false
lang: es
translation_key: blog-ordered-batch-reads
title: "Conservar el orden y los duplicados en lecturas de filas por lotes"
description: Por qué WHERE id = ANY($1) desordena las posiciones de un lote, cómo WITH ORDINALITY las restaura en SQL y qué garantiza MGET de RESP2.
permalink: /es/blog/ordered-batch-reads/
date: "2026-09-22"
last_modified_at: "2026-12-06"
topic: application
---

# Conservar el orden y los duplicados en lecturas de filas por lotes {#batch-reads-need-a-result-contract}

Sustituir un bucle N+1 de consultas por clave primaria por `WHERE id = ANY($1::bigint[])` reduce los viajes de ida y vuelta, pero rompe en silencio a quien espera un array posicional uno a uno.

## Por qué los conjuntos SQL rompen a los llamadores posicionales {#set-versus-list}

Dada la entrada de IDs `[42, 7, 42, NULL, -1]`, un llamador como el `DataLoader` de GraphQL espera **cinco** respuestas en ese orden exacto. `WHERE id = ANY($1)` devuelve como máximo dos filas (`7` y `42`):
- La clave duplicada `42` se colapsa en una sola fila.
- La clave ausente `-1` y el `NULL` desaparecen en silencio.
- El orden de salida sigue el escaneo de índice o de heap, no el array de entrada (y `ORDER BY id` ordena por valor, no por orden de solicitud).

## Opción 1: mantén la alineación posicional dentro de SQL {#explicit-positions}

Si necesitas filtros SQL, proyecciones de columnas o instantáneas acotadas a la transacción, pasa el array como parámetro y únelo con `WITH ORDINALITY`:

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

Cada posición solicitada se mantiene intacta, los duplicados se repiten y las claves ausentes o `NULL` devuelven `NULL` SQL.

## Opción 2: usa `MGET` de RESP2 para filas completas asociadas {#whole-row-api}

Para búsquedas de filas completas por clave primaria en tablas asociadas a `pg_local_cache`, `MGET` de RESP2 garantiza de forma nativa la paridad posicional:

```bash
export REDISCLI_AUTH=DemoRespToken_0123456789abcdef0123456789
redis-cli -2 -p 56379 MGET \
  'CRUD:pglc_demo.public.items:{"id":42}' \
  'CRUD:pglc_demo.public.items:{"id":7}' \
  'CRUD:pglc_demo.public.items:{"id":42}' \
  'CRUD:pglc_demo.public.items:{"id":-1}'
```

Las posiciones `0` y `2` devuelven ambas la fila `42`, la posición `1` devuelve la fila `7` y la posición `3` devuelve `(nil)`. Ten en cuenta dos límites frente a SQL:
- Cada clave RESP codifica un valor de clave primaria (`CRUD:<db>.<schema>.<table>:<json pk>`), así que filtra en el cliente las claves SQL `NULL` antes de construir el comando y vuelve a insertar `null` en esos índices.
- Cada comando `MGET` admite como máximo **1.024 claves** y **66.560 bytes** de respuesta (`65.536` bytes como máximo por solicitud o fila). Divide los lotes mayores explícitamente, teniendo en cuenta que llamadas `MGET` separadas bajo `READ COMMITTED` pueden observar instantáneas distintas.

Consulta [Clientes RESP2 y búsquedas por lotes](../docs/resp.md) para ver ejemplos en Go, Node.js y Python.
