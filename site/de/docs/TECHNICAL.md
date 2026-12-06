---
layout: doc
lang: de
translation_key: TECHNICAL
title: Technische Referenz
seo_title: pg_local_cache technische Referenz – Architektur, GUCs, SQL- und RESP-API
description: Interne Architektur, unterstützte Primärschlüsseltypen, partitionierte 64-KiB-Slab-Arena, Pre-Commit-Fences, zurückgestellte Fehltreffer mit Sperren, alle 30 GUCs und SQL-Metriken.
section: Architektur & Konsistenz
permalink: /de/docs/TECHNICAL.html
last_modified_at: "2026-12-06"
---

# Technische Referenz {#pg_local_cache-technical-reference}

Interne Grenzwerte, Dimensionierung des Shared Memory, SQL-Funktionen, RESP2-Befehle und Konfigurationseinstellungen (GUCs) für `pg_local_cache` 3.1.0. Die Einrichtungsschritte stehen unter [Installation auf PostgreSQL 14–18](INSTALL_EXISTING.md).

## Unterstützte Tabellen und Schlüssel {#supported-tables-and-keys}

`local_cache.attach_table(regclass, p_writable boolean DEFAULT false, p_namespace text DEFAULT NULL)` akzeptiert **permanente gewöhnliche Heap-Tabellen** (`relkind = 'r'`, `relpersistence = 'p'`) mit einem gültigen `NOT NULL`-Primärschlüssel (bis zu `128` angebundene Tabellen pro Datenbank).

- **Nicht unterstützte Tabellenklassen**: partitionierte Tabellen, vererbte Tabellen, Tabellen mit Row-Level Security (`relrowsecurity`), temporäre, ungeloggte, Foreign- und erweiterungseigene Tabellen.
- **Namensbeschränkung**: Datenbank-, Schema- und Tabellennamen dürfen kein `.` und kein `:` enthalten.
- **Primärschlüsseltypen**: `smallint` (`int2`), `integer` (`int4`), `bigint` (`int8`), `text`, `varchar`, `char` (`bpchar`) mit deterministischen Collations sowie `uuid`, einzeln oder zusammengesetzt bis zu **16 Spalten** mit den Standard-Operatorklassen für B-Tree.

Nach einer DDL-Änderung an zugeordneten Spalten oder Primärschlüsseln führen Sie `SELECT local_cache.reconcile_table('public.items'::regclass);` oder `local_cache.reconcile_all()` aus.

## Lesepfad und zurückgestellte Fehltreffer {#read-path-and-safe-fallback}

<ReadWriteTraceDiagram />

1. **Schlüssel-Kanonisierung**: Jeder RESP-`MGET`-Schlüssel (`CRUD:<db>.<schema>.<table>:<json pk>`) wird vor dem Lookup validiert und kanonisiert.
2. **Allokationsfreier Schnellpfad für Einzelschlüssel**: Einzelschlüssel-`MGET`-Lookups auf einen einspaltigen Primärschlüssel vom Typ `int2`, `int4`, `int8`, `text` oder unbegrenztes `varchar` lesen JSON direkt (`pglc_key_scan_json_single`) und serialisieren RESP-Antworten ohne Heap-Allokation pro Anfrage (`text` erfordert eine `UTF8`-Datenbank). Mehrschlüssel-Anfragen, zusammengesetzte, UUID- und begrenzte varchar-Schlüssel sowie Cache-Zustände außerhalb des Schnellpfads nutzen den allgemeinen Pfad.
3. **Single-Flight-SPI-Fehltreffer**: Fehltreffer erwerben eine begrenzte Ladesperre pro Schlüssel (`singleflight_wait_ms`, Standard `25 ms`), fragen PostgreSQL per SPI in einer kurzen, unabhängigen Transaktion unter `pg_local_cache.role` ab und veröffentlichen das Ergebnis nur dann im Shared Memory, wenn die Generation der Lese-Fence noch übereinstimmt.

### Zurückgestellte Fehltreffer bei belegtem `AccessShareLock` {#deferred-misses-and-lock-deadlines}

Vor dem Eintritt in SPI bei einem Fehltreffer fordert der Worker `AccessShareLock` auf der Quelltabelle mit `dontWait` an. Hält eine andere Backend eine kollidierende Sperre (z. B. `ALTER TABLE` oder `LOCK TABLE`), gibt der Worker seine Ladesperre frei, bricht seine kurze Transaktion ab und verschiebt die Anfrage in eine Warteschlange für zurückgestellte Fehltreffer pro Worker. So blockiert er nicht die übrigen Clients auf derselben Event-Loop:

- Kapazität: bis zu `pg_local_cache.max_deferred_misses` Anfragen pro Worker (Standard `8`, Bereich `1`–`64`), begrenzt auf **512 KiB** gespeicherte Eingabebytes pro Worker und höchstens eine zurückgestellte Anfrage pro Client. Überlauf liefert `-ERR busy: relation locked, retry`.
- Fristen: Die Wartezeit in der Warteschlange zählt auf die Frist `statement_timeout_ms` der Anfrage; bei Ablauf wird `-ERR MGET deadline exceeded` geliefert.
- Umfang: Nur die anfängliche `AccessShareLock`-Sperre der Relation wird zurückgestellt. Nachgelagerte Katalogsperren oder konkurrierende Schreibvorgänge während SPI bleiben durch `lock_timeout_ms` und `statement_timeout_ms` begrenzt.

## Transaktionskonsistenz {#transaction-consistency}

Den vollständigen Ablauf von Schreibvorgang und Rollback finden Sie unter [Commit-gesicherte Cache-Invalidierung](cache-invalidation.md). Zugeordnete Tabellen erhalten drei `ALWAYS`-Trigger (`_statement_guard`, `_row_invalidate`, `_truncate_invalidate`) und zwei datenbankweite Event-Trigger (`_ddl_invalidate`, `_sql_drop_invalidate`). Pre-Commit-Dirty-Marker verhindern, dass parallele Befüllungen veraltete Snapshots veröffentlichen. Ein `ROLLBACK` vor dem Pre-Commit verwirft die transaktionslokalen Dirty Keys, ohne warme Cache-Einträge anzutasten.

## Layout des Shared Memory und GUCs {#shared-memory-and-configuration}

<SlabArenaDiagram />

Beim Start des Postmasters reserviert `pg_local_cache` alle Deskriptoren, Hash-Buckets, Dirty Marker sowie Worker- und Client-Strukturen vorab innerhalb von `pg_local_cache.memory_budget_mb` (Standard `384` MiB). Abgelehnte Aufnahmen und Verdrängungen belegen nie mehr als dieses Budget; nicht gecachte Zeilen fallen auf PostgreSQL zurück.

- **Deskriptoren und Arena-Bytes**: `cache_entries` (Standard `262144`) begrenzt die Deskriptorstrukturen (`<= 128 B` je Stück) und reserviert mindestens die Hälfte von `memory_budget_mb` für 64-KiB-Slab-Seiten (Blockklassen `256 B` bis `16 KiB`). Negative Treffer speichern nur Schlüssel.
- **Aufteilung nach Payload-Größe**: Zeilen, deren serialisiertes JSON in **16 KiB** (`PGLC_ARENA_MAX_BLOCK`) passt, können in der Slab-Arena liegen. Zeilen zwischen `16 KiB` und **65.536 Byte** (`PGLC_RESPONSE_VALUE_MAX`) umgehen den gemeinsamen Cache und werden per RESP direkt aus PostgreSQL gestreamt.
- **Partitionierung**: `lock_partitions` (Standard `64`, Zweierpotenz `16`–`256`) teilt Sperren, Open-Addressing-Indizes (`PGLC_INDEX_MAX_PROBES = 64`), Dirty Marker und Arenen auf. Bei kleinen Budgets werden die Partitionen Richtung 32 Deskriptoren pro Partition verkleinert, mit einer Untergrenze von 16 Partitionen.
- **Automatische Dimensionierung der Dirty Marker (`-1`)**: `min(16384, max(1024, floor(cache_entries / 4)))` Einträge und `min(16, max(1, floor(memory_budget_mb / 25)))` MiB Speicher für Markerschlüssel.

### Konfigurationseinstellungen (GUCs)

Jede Einstellung außer `pg_local_cache.enabled` (`SIGHUP`) ist `PGC_POSTMASTER` und erfordert einen Neustart von PostgreSQL.

| Einstellung | Standard | Gültiger Bereich | Wirksam ab |
|---|---|---|---|
| `pg_local_cache.enabled` | `on` | `on` / `off` | `SIGHUP`-Notschalter |
| `pg_local_cache.port` | `6380` | `0`–`65535` (`0` = nur Diagnose/Tests) | Neustart |
| `pg_local_cache.bind_address` | `127.0.0.1` | IPv4-Adresse | Neustart |
| `pg_local_cache.database` | `postgres` | Name der Zieldatenbank | Neustart |
| `pg_local_cache.role` | `local_cache_worker` | Nicht-Superuser-Rolle mit `LOGIN` | Neustart |
| `pg_local_cache.allow_superuser` | `off` | `on` / `off` (nur Entwicklung) | Neustart |
| `pg_local_cache.auth_token_file` | leer | Token-Datei mit Modus `0400` / `0600` | Neustart |
| `pg_local_cache.auth_token` | leer | Inline-Token (nur Entwicklung) | Neustart |
| `pg_local_cache.allow_plaintext_network` | `off` | `on` / `off` (Nicht-Loopback erfordert Token ≥ 32 B) | Neustart |
| `pg_local_cache.tls` | `off` | `on` / `off` (erfordert OpenSSL) | Neustart |
| `pg_local_cache.tls_cert_file` | leer | Server-Zertifikat im PEM-Format | Neustart |
| `pg_local_cache.tls_key_file` | leer | Server-Schlüssel im PEM-Format (`0600` / `0640`) | Neustart |
| `pg_local_cache.tls_ca_file` | leer | Client-CA im PEM-Format (aktiviert mTLS) | Neustart |
| `pg_local_cache.tls_min_protocol_version` | `TLSv1.2` | `TLSv1.2` / `TLSv1.3` | Neustart |
| `pg_local_cache.workers` | `4` | `1`–`32` | Neustart |
| `pg_local_cache.max_clients` | `256` | `1`–`4096` (`<= workers * max_clients_per_worker`) | Neustart |
| `pg_local_cache.max_clients_per_worker` | `64` | `1`–`4096` | Neustart |
| `pg_local_cache.max_pipeline_commands` | `256` | `1`–`4096` | Neustart |
| `pg_local_cache.memory_budget_mb` | `384` | `64`–`8192` MiB | Neustart |
| `pg_local_cache.cache_entries` | `262144` | `128`–`16777216` Deskriptoren | Neustart |
| `pg_local_cache.lock_partitions` | `64` | Zweierpotenz, `16`–`256` | Neustart |
| `pg_local_cache.relation_states` | `1024` | `128`–`8192` | Neustart |
| `pg_local_cache.dirty_marker_entries` | `-1` | `-1` (automatisch) oder `128`–`1048576` | Neustart |
| `pg_local_cache.dirty_marker_memory_mb` | `-1` | `-1` (automatisch) oder `1`–`1024` MiB | Neustart |
| `pg_local_cache.max_dirty_keys` | `4096` | `128`–`16384` pro Schreibtransaktion | Neustart |
| `pg_local_cache.idle_timeout_ms` | `300000` | `1000`–`86400000` ms | Neustart |
| `pg_local_cache.statement_timeout_ms` | `2000` | `100`–`60000` ms | Neustart |
| `pg_local_cache.lock_timeout_ms` | `250` | `10`–`60000` ms | Neustart |
| `pg_local_cache.singleflight_wait_ms` | `25` | `0`–`1000` ms | Neustart |
| `pg_local_cache.max_deferred_misses` | `8` | `1`–`64` pro Worker | Neustart |

Jeder Worker erzwingt ein weiches `RLIMIT_NOFILE >= min(max_clients, max_clients_per_worker) + 33`. Erhöhen Sie die Limits `LimitNOFILE` bzw. `nofile` des Containers, bevor Sie die Client-Slots skalieren.

## RESP2-Befehlsumfang {#optional-resp2-endpoint}

- **Schlüsselformat**: `CRUD:<db>.<schema>.<table>:<json pk>`
- **Datenbefehle**: `MGET` (1–1.024 Schlüssel; maximal 65.536 B Anfrage; maximal 66.560 B Antwort), `SET` und `DEL` (Schreibbefehle erfordern `p_writable => true` bei `attach_table` und führen SPI-`INSERT`/`DELETE` aus).
- **Steuerung und Diagnose**: `AUTH [username] <token>` (fünf aufeinanderfolgende Fehlschläge schließen die Verbindung), `INVALIDATE <scope>` (`CRUD`, `CRUD:<db>`, `CRUD:<db>.<schema>.<table>` oder ein einzelner Schlüssel), `STAT` / `STATS`, `PING`, `ECHO`, `HELLO 2`, `INFO`, `QUIT`, `CLIENT SETINFO|SETNAME|GETNAME|ID`, `COMMAND`, `SELECT 0`.

## Sicherheitsmodell {#security-model}

- RESP-TLS wird ausschließlich über `pg_local_cache.tls_*` konfiguriert, unabhängig von PostgreSQL `ssl_*`.
- Unverschlüsseltes Nicht-Loopback erfordert ausdrücklich `pg_local_cache.allow_plaintext_network = on` und ein Token mit `>= 32` Byte.
- Alle RESP-Clients teilen sich die eine konfigurierte PostgreSQL-Rolle `pg_local_cache.role` (`NOSUPERUSER` wird erzwungen, sofern nicht `allow_superuser = on`). Die PostgreSQL-RBAC pro Client wird bei RESP-Verbindungen nicht ausgewertet.

## Notschalter für den Cache {#cache-kill-switch}

Wenn Sie `pg_local_cache.enabled = off` setzen und per `pg_ctl reload` bzw. `SELECT pg_reload_conf()` neu laden, werden Cache-Lesevorgänge im Shared Memory asynchron an den RESP-Befehlsgrenzen deaktiviert. `MGET` fällt auf PostgreSQL zurück; `SET` und `DEL` schreiben weiterhin über SQL. Beim Wiedereinschalten erhöht sich die globale Cache-Epoche, bevor die Worker gecachte Zeilen wieder ausliefern.

## SQL-API, Metriken und Health {#health-and-monitoring}

Alle Funktionen liegen im Schema `local_cache` mit `REVOKE ALL ... FROM PUBLIC`:

- `local_cache.attach_table(regclass, p_writable boolean DEFAULT false, p_namespace text DEFAULT NULL) -> jsonb`
- `local_cache.detach_table(regclass) -> boolean`
- `local_cache.reconcile_table(regclass) -> jsonb`, `local_cache.reconcile_all() -> integer`
- `local_cache.invalidate(namespace text) -> bigint`
- `local_cache.health() -> jsonb` meldet `ready`, `workers_running`, `workers_configured`, `cache_enabled` und die Konvergenz der Zuordnungen.
- `local_cache.stats() -> jsonb` & `local_cache.metrics() -> TABLE (...)` (40 typisierte `bigint`-Spalten)

Zentrale Telemetriefelder von 3.1.0 in `stats()` / `metrics()` / RESP-`STAT`:

| Gruppe | Felder |
|---|---|
| Schnellpfad & Treffer | `cache_hits`, `cache_misses`, `negative_hits`, `fast_path_hits`, `fast_path_fallbacks`, `fast_path_fallback_key_form`, `fast_path_fallback_mapping_shape`, `fast_path_fallback_multi_key`, `fast_path_fallback_cache_state` |
| Slab-Arena & Budget | `cache_memory_capacity_bytes`, `cache_memory_used_bytes`, `cache_fragmentation_bytes`, `arena_admission_rejections_total` |
| Dirty Marker & Fences | `dirty_marker_capacity`, `dirty_marker_entries`, `dirty_marker_highwater`, `dirty_marker_fallbacks_total`, `dirty_marker_entries_effective`, `dirty_marker_memory_mb_effective`, `dirty_marker_memory_capacity_bytes`, `dirty_key_limit_fallbacks` |
| Worker & TLS | `lock_partitions`, `max_clients_per_worker`, `client_slots`, `tls_handshakes_total`, `tls_handshake_failures_total` |
| Worker-lokales RESP-`STAT` | `deferred_misses_total`, `deferred_misses_current`, `deferred_timeouts_total`, `deferred_rejections_total` |
