---
layout: doc
lang: de
translation_key: UPGRADING
title: pg_local_cache auf 3.1.0 aktualisieren
seo_title: "pg_local_cache auf 3.1.0 aktualisieren"
description: pg_local_cache von 3.0.0 oder 2.x auf 3.1.0 aktualisieren, neue Slab- und Worker-Einstellungen prüfen und die neu gestarteten Worker verifizieren.
section: Einstieg
permalink: /de/docs/UPGRADING.html
last_modified_at: "2026-12-06"
---

# Auf pg_local_cache 3.1.0 aktualisieren {#upgrade-pg_local_cache-from-2x-to-310}

Version 3.1.0 ersetzt Zeilen-Slots fester Breite durch eine 64-KiB-Slab-Arena, partitioniert die Cache-Sperren, ergänzt einen allokationsfreien Schnellpfad für Einzelschlüssel-Treffer und stellt relationsgesperrte Fehltreffer pro Worker zurück.

## Upgrade von 3.0.0 {#upgrade-from-300}

Das SQL-Migrationsskript `3.0.0--3.1.0` ist ein No-op: Katalogtabellen, angebundene Zuordnungen und Trigger ändern sich nicht. Da sich die Shared Library und das Layout des Shared Memory geändert haben, müssen Sie die 3.1.0-Binärdatei installieren und PostgreSQL neu starten.

1. Installieren Sie das 3.1.0-Paket oder bauen Sie es aus dem Quellcode für Ihre PostgreSQL-Hauptversion.
2. Prüfen Sie Ihre `postgresql.conf` gegen die unten aufgeführten 3.1.0-Einstellungen. Wenn Sie `max_clients` oder `max_clients_per_worker` erhöhen, prüfen Sie, dass das `RLIMIT_NOFILE` des PostgreSQL-Prozesses `min(max_clients, max_clients_per_worker) + 33` erfüllt.
3. Starten Sie PostgreSQL neu, damit der Postmaster die neue Shared Library lädt.
4. Verbinden Sie sich in jeder Datenbank, in der die Erweiterung installiert ist, als Superuser und vermerken Sie die Versionsänderung:

   ```sql
   ALTER EXTENSION pg_local_cache UPDATE;
   ```

5. Prüfen Sie, dass die laufende Shared Library und die Worker übereinstimmen:

   ```sql
   SELECT current_setting('pg_local_cache.binary_version');
   SELECT local_cache.health();
   ```

   `binary_version` muss `3.1.0` liefern, und `health()` muss `workers_running = workers_configured` anzeigen.

### Geänderte oder neue Einstellungen in 3.1.0 {#setting-changes}

Keine Einstellung aus 3.0.0 wurde entfernt oder umbenannt. Alle folgenden Einstellungen wirken nach einem Neustart.

| Einstellung | Standard | Verhalten in 3.1.0 |
|---|---|---|
| `pg_local_cache.cache_entries` | `262144` | Deskriptor-Limit (`128`–`16777216`), dimensioniert so, dass mindestens die Hälfte von `memory_budget_mb` für Arena-Seiten bleibt. Die tatsächliche Zeilenanzahl hängt von der Payload-Größe ab. |
| `pg_local_cache.lock_partitions` | `64` | Zweierpotenz (`16`–`256`). Kleine Caches verkleinern die Partitionen Richtung 32 Deskriptoren pro Partition, mit einer Untergrenze von 16 Partitionen. |
| `pg_local_cache.dirty_marker_entries` | `-1` (automatisch) | Automatische Formel: `min(16384, max(1024, floor(cache_entries / 4)))`; explizit `128`–`1048576`. |
| `pg_local_cache.dirty_marker_memory_mb` | `-1` (automatisch) | Automatische Formel: `min(16, max(1, floor(memory_budget_mb / 25)))` MiB; explizit `1`–`1024` MiB. |
| `pg_local_cache.max_clients_per_worker` | `64` | Bereich auf `1`–`4096` erweitert; `max_clients` darf `workers × max_clients_per_worker` nicht überschreiten. |
| `pg_local_cache.max_deferred_misses` | `8` | Neu. Begrenzte Warteschlange pro Worker (`1`–`64`, Puffergrenze 512 KiB) für Fehltreffer, die auf `AccessShareLock` warten. |

Neue Telemetriezähler in `local_cache.stats()`, `local_cache.metrics()` und RESP-`STAT` sind unter [Metriken und Health](TECHNICAL.md#health-and-monitoring) dokumentiert.

## Upgrade von 2.x {#upgrade-from-2x}

Version 3.0.0 hat `local_cache.mget(regclass, anyarray)` entfernt und die Rückgabespalten von `local_cache.metrics()` geändert. Bevor Sie einen 2.x-Cluster aktualisieren:

1. Stellen Sie Leseaufrufe der Anwendung von SQL `local_cache.mget(...)` auf authentifiziertes [RESP2-`MGET`](resp.md) mit einer Worker-Rolle ohne Superuser-Rechte um.
2. Konfigurieren Sie für Listener außerhalb von Loopback `pg_local_cache.tls = on` mit Zertifikaten (oder setzen Sie `pg_local_cache.allow_plaintext_network = on` ausdrücklich in einem vertrauenswürdigen privaten Netz). Ohne diese Einstellung binden Worker kein unverschlüsseltes Nicht-Loopback.
3. Entfernen oder aktualisieren Sie eigene Views und Funktionen, die direkt von `local_cache.metrics()` abhängen (die Migration `2.x--3.0.0` verzichtet bewusst auf `CASCADE`).
4. Installieren Sie 3.1.0, starten Sie PostgreSQL neu und führen Sie `ALTER EXTENSION pg_local_cache UPDATE;` aus. PostgreSQL verkettet `2.0.x -> 3.0.0 -> 3.1.0` automatisch.

## Rollback auf 2.0.4 {#rollback-to-204}

Es gibt kein Downgrade-SQL-Skript. Um auf 2.0.4 zurückzukehren, sichern Sie die Tabellenliste aus `local_cache.mapping` und Ihre Grants, installieren Sie die 2.0.4-Binärdatei, starten Sie PostgreSQL neu, heben Sie die Anbindung jeder Tabelle auf und legen Sie die Erweiterung neu an:

```sql
SELECT local_cache.detach_table('public.items'::regclass);
DROP EXTENSION pg_local_cache;
CREATE EXTENSION pg_local_cache VERSION '2.0.4';
SELECT local_cache.attach_table('public.items'::regclass);
```

## Auflösung der Bibliothek {#library-lookup-path}

`pg_local_cache.control` legt `module_pathname = 'pg_local_cache'` ohne Pfad fest; aufgelöst wird über `dynamic_library_path` (Standard `$libdir`). Überschreibt Ihr Server `dynamic_library_path`, stellen Sie sicher, dass es das Verzeichnis mit `pg_local_cache.so` enthält.

Archivierte 2.x-Dokumentation: [v2.0.4/docs](https://github.com/profundium/pg_local_cache/tree/v2.0.4/docs).
