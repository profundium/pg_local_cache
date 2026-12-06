---
layout: doc
sidebar: false
aside: false
prev: false
next: false
lang: ru
translation_key: blog-ordered-batch-reads
title: "Сохранение порядка и дубликатов в пакетных чтениях строк"
description: "Почему SQL WHERE id = ANY($1) нарушает позиции пакета, как WITH ORDINALITY восстанавливает их в SQL и что гарантирует RESP2 MGET."
date: "2026-09-22"
last_modified_at: "2026-12-06"
topic: application
---

# Сохранение порядка и дубликатов в пакетных чтениях строк {#batch-reads-need-a-result-contract}

Замена цикла N+1 запросов по первичному ключу на `WHERE id = ANY($1::bigint[])` сокращает число обращений к базе, но тихо ломает вызывающие стороны, которые ожидают позиционный массив 1 к 1.

## Почему наборы SQL ломают позиционных вызывающих {#set-versus-list}

Для входных ID `[42, 7, 42, NULL, -1]` вызывающая сторона вроде GraphQL `DataLoader` ожидает **пять** ответов в этом точном порядке. `WHERE id = ANY($1)` возвращает не больше двух строк (`7` и `42`):
- Дубликат ключа `42` схлопывается в одну строку.
- Отсутствующий ключ `-1` и `NULL` тихо пропадают.
- Порядок вывода следует сканированию индекса или heap, а не входному массиву. `ORDER BY id` сортирует по значению, а не по порядку запроса.

## Вариант 1: сохраните позиционное выравнивание внутри SQL {#explicit-positions}

Если нужны фильтры SQL, проекция столбцов или снимки в рамках транзакции, передайте массив параметром и соедините его с `WITH ORDINALITY`:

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

Каждая запрошенная позиция сохраняется, дубликаты повторяются, а отсутствующие или `NULL` ключи возвращают SQL `NULL`.

## Вариант 2: используйте RESP2 `MGET` для подключённых целых строк {#whole-row-api}

Для поиска целых строк по первичному ключу в таблицах, подключённых к `pg_local_cache`, RESP2 `MGET` сохраняет позиционное соответствие на уровне протокола:

```bash
export REDISCLI_AUTH=DemoRespToken_0123456789abcdef0123456789
redis-cli -2 -p 56379 MGET \
  'CRUD:pglc_demo.public.items:{"id":42}' \
  'CRUD:pglc_demo.public.items:{"id":7}' \
  'CRUD:pglc_demo.public.items:{"id":42}' \
  'CRUD:pglc_demo.public.items:{"id":-1}'
```

Слоты `0` и `2` оба возвращают строку `42`, слот `1` возвращает строку `7`, а слот `3` возвращает `(nil)`. По сравнению с SQL здесь два отличия:
- Каждый ключ RESP кодирует значение первичного ключа (`CRUD:<db>.<schema>.<table>:<json pk>`). Поэтому ключи SQL `NULL` нужно отфильтровать на стороне клиента до сборки команды, а `null` вставить обратно на эти индексы.
- Каждая команда `MGET` принимает не больше **1,024 ключей** и отдаёт не больше **66,560 байт** ответа (`65,536` байт максимум на запрос или строку). Большие пакеты делите явно, помня, что отдельные вызовы `MGET` при `READ COMMITTED` могут видеть разные снимки.

Примеры для Go, Node.js и Python см. в [клиентах RESP2 и пакетных запросах](../docs/resp.md).
