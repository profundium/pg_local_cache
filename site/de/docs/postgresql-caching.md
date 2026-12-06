---
layout: doc
lang: de
translation_key: postgresql-caching
title: PostgreSQL-Caching-Pfade im Vergleich
seo_title: "PostgreSQL-Caching: shared_buffers, Redis und pg_local_cache"
description: "Einen Primärschlüssel-Lookup und ein gleichzeitiges UPDATE durch shared_buffers, Redis-Cache-aside, materialisierte Sichten und pg_local_cache verfolgen, um zu sehen, wo jeder Ansatz gewinnt oder verliert."
section: Architektur & Konsistenz
permalink: /de/docs/postgresql-caching.html
last_modified_at: "2026-12-06"
---

# PostgreSQL-Caching-Pfade im Vergleich {#postgresql-caching-decision-guide}

Jede Caching-Option im PostgreSQL-Stack spart eine andere Arbeit und bringt einen anderen Fehlermodus mit sich. Statt Produktbezeichnungen zu vergleichen, verfolgen wir **einen wiederholten Primärschlüssel-Lookup** (`id = 42`) und **ein gleichzeitiges `UPDATE`** durch jede Schicht.

## Wo die Arbeit tatsächlich anfällt {#start-with-the-work-you-repeat}

| Schicht | Bei Treffer vermiedene Arbeit | Bei Treffer verbleibende Arbeit | Verantwortlich für die Invalidierung |
|---|---|---|---|
| `shared_buffers` + OS-Page-Cache | Festplatten- bzw. NVMe-I/O | SQL-Ausführung, MVCC-Sichtbarkeitsprüfungen, Tupel-Projektion, JSON-Serialisierung | PostgreSQL-Buffer-Manager (immer aktuell) |
| Vorbereitetes `SELECT ... WHERE id = ANY($1)` | SQL-Parsing und Abfrageplanung | Executor-Knoten, MVCC-Snapshot-Prüfungen, Wire-Serialisierung | PostgreSQL (immer aktuell) |
| Materialisierte Sicht | Teure Joins und Aggregationen | Index- bzw. Heap-Scan der materialisierten Tabelle | Manuelles `REFRESH MATERIALIZED VIEW` |
| Externer Redis-/Valkey-Cache-aside | Gesamte PostgreSQL-Lese-CPU | Anwendungsseitige Deserialisierung, Netzwerk-Hop, `DEL` beim Schreiben | Anwendungscode (plus TTL als Fallback) |
| `pg_local_cache` (`RESP2 MGET`) | SQL-Parser und Planer, MVCC-Prüfungen, `row_to_json`-Serialisierung | Partitions-`LWLock`-Lookup, CRC32C-Prüfung, RESP-Framing über Loopback bzw. TLS | Erweiterungs-Trigger und `RegisterXactCallback`-Pre-Commit-Fences |

## Einen Lookup gegen `shared_buffers` verfolgen {#row-cache-vs-shared-buffers}

PostgreSQL cached keine `SELECT`-Ergebnisse. Selbst wenn jede Heap- und Indexseite von `public.items` in `shared_buffers` im Cache liegt, erwirbt eine vorbereitete SQL-Abfrage (`SELECT row_to_json(i) FROM items i WHERE id = $1`) bei jeder Anfrage weiterhin Seiten-Pins, prüft die MVCC-Sichtbarkeit (`xmax`, `xmin`, Commit-Status der Transaktion), extrahiert Spalten und serialisiert JSON.

Auf einem einzelnen gepinnten physischen Serverkern (2 vCPU, 256 Go-Clients, heißer Schlüssel) begrenzten diese SQL-Schritte vorbereitetes SQL auf **23.200 req/s**. Ein allokationsfreier Einzelschlüssel-`MGET`-Treffer von `pg_local_cache` erreichte auf demselben PostgreSQL-Host **209.696 req/s** ([3.1.0-Benchmarks](BENCHMARKS.md)).

Der Kompromiss liegt im Umfang:
- `shared_buffers` bedient **jede** SQL-Abfrage, jeden Join, jede Projektion und jeden `REPEATABLE READ`-Snapshot.
- `pg_local_cache` cached **nur ganze Zeilen über den Primärschlüssel** per RESP2 `MGET`. Gewöhnliche `SELECT`-Anweisungen greifen nie darauf zu.

## Ein gleichzeitiges Update gegen Redis-Cache-aside verfolgen {#redis-cache-aside}

Angenommen, `items.id = 42` hat `revision = 0`. Ein Leser verfehlt Redis, fragt Postgres ab (`revision = 0`) und pausiert vor dem `SET`. Inzwischen aktualisiert ein Schreiber Postgres auf `revision = 1`, committet und führt `DEL items:42` in Redis aus. Wenn der pausierte Leser fortfährt und `SET` ausführt, speichert Redis die veraltete `revision = 0`, bis die TTL abläuft. Bei starker gleichzeitiger Aktualisierung (`unlimited`-Rate auf 60.000 Uniform-Schlüsseln) tauchten in unseren 120-Sekunden-Valkey-Probes konsistent `1`–`2` veraltete Sentinel-Einträge auf.

Hinzu kommt: Ein `DEL` innerhalb oder nach jeder Schreibtransaktion kostet den Schreiber einen zusätzlichen Netzwerk-Roundtrip. `UPDATE + Valkey DEL` senkte den Schreibdurchsatz um **28,9 %–63,7 %** gegenüber reinen PostgreSQL-Schreibvorgängen. Das Trigger-Tracking von `pg_local_cache` senkte den Schreibdurchsatz dagegen nur um **3,6 %–8,2 %**.

Wie `pg_local_cache` veraltete Befüllungen über Pre-Commit-Dirty-Marker blockiert, steht unter [Commit-gesicherte Cache-Invalidierung](cache-invalidation.md).

## Die einfachste passende Schicht wählen {#decision-criteria}

- **Behalten Sie gewöhnliches PostgreSQL mit `shared_buffers`**, wenn die SQL-Latenz Ihr Budget bereits erfüllt oder wenn Abfragen auf Joins, `WHERE`-Filtern, Aggregaten, Spaltenprojektionen, RLS, partitionierten Tabellen oder `SELECT ... FOR UPDATE` beruhen.
- **Verwenden Sie Redis oder Valkey**, wenn Sie TTL-ablaufende flüchtige Schlüssel, Sorted Sets, Zähler, Streams, Pub/Sub, datenbankübergreifendes Caching oder Lesevorgänge brauchen, die unabhängig über getrennte Cache-Knoten skalieren müssen.
- **Verwenden Sie `pg_local_cache`**, wenn PostgreSQL die einzige maßgebliche Datenbank bleibt, Workloads vor allem ganze Zeilen über den Primärschlüssel abrufen und veraltete Cache-aside-Befüllungen bei gleichzeitigen Schreibvorgängen nicht akzeptabel sind.
