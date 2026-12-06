---
layout: doc
sidebar: false
aside: false
prev: false
next: false
lang: de
translation_key: blog-ordered-batch-reads
title: "Reihenfolge und Duplikate bei Batch-Zeilenlesevorgängen bewahren"
description: "Warum SQL WHERE id = ANY($1) Batch-Positionen durcheinanderbringt, wie WITH ORDINALITY sie in SQL wiederherstellt und was RESP2 MGET garantiert."
date: "2026-09-22"
last_modified_at: "2026-12-06"
topic: application
---

# Reihenfolge und Duplikate bei Batch-Zeilenlesevorgängen bewahren {#batch-reads-need-a-result-contract}

Ersetzen Sie eine N+1-Schleife aus Primärschlüsselabfragen durch `WHERE id = ANY($1::bigint[])`, sparen Sie Roundtrips. Damit brechen Sie jedoch unbemerkt Aufrufer, die ein positionsgleiches 1-zu-1-Array erwarten.

## Warum SQL-Mengen positionsbezogene Aufrufer brechen {#set-versus-list}

Bei den Eingabe-IDs `[42, 7, 42, NULL, -1]` erwartet ein Aufrufer wie GraphQL `DataLoader` **fünf** Antworten in genau dieser Reihenfolge. `WHERE id = ANY($1)` liefert höchstens zwei Zeilen (`7` und `42`):
- Der doppelte Schlüssel `42` wird zu einer Zeile zusammengefasst.
- Der nicht vorhandene Schlüssel `-1` und `NULL` verschwinden stillschweigend.
- Die Ausgabereihenfolge folgt dem Index- bzw. Heap-Scan, nicht dem Eingabearray. `ORDER BY id` sortiert nach Wert, nicht nach Anfragereihenfolge.

## Option 1: Positionale Ausrichtung in SQL beibehalten {#explicit-positions}

Wenn Sie SQL-Filter, Spaltenprojektionen oder transaktionsbezogene Snapshots brauchen, übergeben Sie das Array als Parameter und joinen Sie gegen `WITH ORDINALITY`:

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

Jede angeforderte Position bleibt erhalten, Duplikate wiederholen sich, und fehlende oder `NULL`-Schlüssel liefern SQL-`NULL`.

## Option 2: RESP2-`MGET` für angebundene ganze Zeilen {#whole-row-api}

Für Lookups ganzer Zeilen über den Primärschlüssel auf Tabellen, die an `pg_local_cache` angebunden sind, garantiert RESP2-`MGET` die Positionsgleichheit nativ:

```bash
export REDISCLI_AUTH=DemoRespToken_0123456789abcdef0123456789
redis-cli -2 -p 56379 MGET \
  'CRUD:pglc_demo.public.items:{"id":42}' \
  'CRUD:pglc_demo.public.items:{"id":7}' \
  'CRUD:pglc_demo.public.items:{"id":42}' \
  'CRUD:pglc_demo.public.items:{"id":-1}'
```

Die Slots `0` und `2` liefern beide Zeile `42`, Slot `1` liefert Zeile `7`, und Slot `3` liefert `(nil)`. Im Vergleich zu SQL gibt es zwei Grenzen:
- Jeder RESP-Schlüssel kodiert einen Primärschlüsselwert (`CRUD:<db>.<schema>.<table>:<json pk>`). Filtern Sie daher SQL-`NULL`-Schlüssel clientseitig heraus, bevor Sie den Befehl bauen, und setzen Sie `null` an diesen Indizes wieder ein.
- Jeder `MGET`-Befehl akzeptiert höchstens **1.024 Schlüssel** und **66.560 Antwortbytes** (`65.536` Byte maximal pro Anfrage bzw. Zeile). Teilen Sie größere Batches explizit auf. Bedenken Sie dabei, dass getrennte `MGET`-Aufrufe unter `READ COMMITTED` unterschiedliche Snapshots sehen können.

Siehe [RESP2-Clients und Batch-Lookups](../docs/resp.md) für Go-, Node.js- und Python-Beispiele.
