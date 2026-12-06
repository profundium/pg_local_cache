---
layout: doc
lang: de
translation_key: cache-invalidation
title: Commit-gesicherte Cache-Invalidierung
seo_title: "PostgreSQL-Cache-Invalidierung: Commit und Rollback | pg_local_cache"
description: Wie angebundene Trigger, transaktionslokale Dirty Keys und RegisterXactCallback veraltete RESP-Befüllungen über Commits und Rollbacks hinweg verhindern.
section: Architektur & Konsistenz
permalink: /de/docs/cache-invalidation.html
last_modified_at: "2026-12-06"
---

# Commit-gesicherte Cache-Invalidierung {#transaction-aware-cache-invalidation-in-postgresql}

Externe Cache-aside-Systeme leiden unter einer bekannten Race Condition: Leser A verfehlt den Cache und lädt Revision `0` aus Postgres, dann pausiert er. Schreiber B committet Revision `1` und löscht den Cache-Schlüssel. Danach wacht Leser A auf und schreibt Revision `0` in den leeren Platz.

`pg_local_cache` verhindert dieses Rennen innerhalb von PostgreSQL mit erweiterungseigenen Triggern und einem Pre-Commit-Transaktions-Callback (`RegisterXactCallback`).

<ReadWriteTraceDiagram />

## Wie die Fence über Commit und Rollback wirkt {#how-the-fence-works}

Wenn eine Tabelle mit `local_cache.attach_table()` angebunden wird, installiert `pg_local_cache` drei `ALWAYS`-Trigger (`_statement_guard`, `_row_invalidate`, `_truncate_invalidate`) sowie zwei DDL-Event-Trigger (`_ddl_invalidate`, `_sql_drop_invalidate`).

1. **Während einer Schreibtransaktion**: Zeilen- und Statement-Trigger erfassen deduplizierte Dirty Keys im transaktionslokalen Speicher (bis zu `pg_local_cache.max_dirty_keys`, Standard `4096`). Solange die Transaktion offen ist, sehen per RESP lesende Sessions weiterhin die zuletzt committete Version. Der Cache bleibt unberührt, daher kostet ein Rollback nichts.
2. **Bei `ROLLBACK` vor dem Pre-Commit**: Die Transaktion verwirft ihre lokale Liste der Dirty Keys. Gültige Cache-Einträge bleiben warm.
3. **Beim Pre-Commit**: `RegisterXactCallback` veröffentlicht für jeden Dirty Key eine schlüsselbezogene Fence:
   - Gecachte Einträge für diese Schlüssel werden sofort als ungültig markiert.
   - Schlüssel ohne gecachten Eintrag erhalten einen **Dirty-Key-Marker**. Er verhindert, dass ein gleichzeitiger, noch laufender SPI-Fehltreffer einen älteren Snapshot in den Shared Memory schreibt.
   - Jede parallele SPI-Befüllung, die vor der aktuellen Generation gestartet wurde, scheitert an der Veröffentlichungsprüfung der Fence und verwirft den Schreibvorgang in den Cache. Die gelesene Zeile gibt sie trotzdem zurück.
4. **Bei Kapazitätsüberlauf**: Sind die transaktionslokalen Dirty Keys oder die Markerplätze einer Partition erschöpft, weitet sich die Invalidierung automatisch auf eine Fence auf Relationsebene aus. Sind auch die Relationsplätze erschöpft, wird eine globale Cache-Fence gesetzt. Keiner dieser Ausweichpfade belegt unbegrenzten Speicher oder nimmt eine einzige globale Cache-Sperre.

::: warning Abbruch nach der Pre-Commit-Veröffentlichung
Bricht eine Transaktion *nach* der Veröffentlichung der Pre-Commit-Fence ab (zum Beispiel durch eine verzögert geprüfte Constraint-Verletzung oder einen vollen Datenträger beim Commit), bleiben die veröffentlichten Invalidierungen bestehen. Der nächste RESP-Lesevorgang fällt auf PostgreSQL zurück und befüllt den Cache sauber neu.
:::

## Commit und Rollback mit zwei Sessions prüfen {#test-with-two-sessions}

Starten Sie die [lokale Demo](QUICKSTART.md) und lesen Sie Zeile `42`:

```bash
export REDISCLI_AUTH=DemoRespToken_0123456789abcdef0123456789
redis-cli -2 -p 56379 MGET 'CRUD:pglc_demo.public.items:{"id":42}'
```

Starten Sie in `psql` ein Update, ohne es zu committen:

```sql
BEGIN;
UPDATE public.items SET revision = revision + 1 WHERE id = 42;
```

Solange die Transaktion offen ist, liefert ein erneutes `MGET` die vorherige committete Zeile (`READ COMMITTED`). Führen Sie `ROLLBACK;` aus, bleibt der warme Eintrag gültig. Führen Sie `COMMIT;` aus, invalidiert die Pre-Commit-Fence den Schlüssel `42`, und das nächste `MGET` lädt die committete Zeile aus PostgreSQL neu.

## Bewusste Umgehungen und Transaktionsgrenzen {#cases-that-deliberately-bypass-the-cache}

- **Notschalter (`pg_local_cache.enabled = off`)**: Wird per `SIGHUP` neu geladen. Worker umgehen den gemeinsamen Cache und lesen direkt aus PostgreSQL, bis er wieder aktiviert wird (was die globale Epoche erhöht).
- **Aktive Dirty-Fence**: Solange eine schlüssel-, relations- oder globale Fence die Aufnahme blockiert, fragen Lesevorgänge PostgreSQL direkt ab.
- **Übergroße Zeilen**: Payloads zwischen `16 KiB` (`PGLC_ARENA_MAX_BLOCK`) und `65,536` Byte (`PGLC_RESPONSE_VALUE_MAX`) können nicht in die Slab-Arena aufgenommen werden. Sie werden weiterhin per RESP2 aus PostgreSQL ausgeliefert, aber nicht gecacht.
- **Session-Isolation**: RESP-Worker führen kurze, unabhängige Transaktionen unter `pg_local_cache.role` aus. Sie übernehmen nie nicht committete Schreibvorgänge, `REPEATABLE READ`-Snapshots oder `SELECT ... FOR UPDATE`-Sperren einer Anwendungssession. Halten Sie diese in regulärem SQL.

Prüfen Sie `local_cache.stats()` (`dirty_marker_fallbacks_total`, `dirty_key_limit_fallbacks`, `invalidations_total`) und `local_cache.health()`, um die Fence-Aktivität zu kontrollieren. Siehe [Metriken und Health](TECHNICAL.md#health-and-monitoring).
