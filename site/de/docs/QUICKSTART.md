---
layout: doc
lang: de
translation_key: QUICKSTART
title: pg_local_cache lokal ausprobieren
seo_title: "pg_local_cache lokal ausprobieren | PostgreSQL-Zeilen-Cache"
description: "pg_local_cache 3.1.0 in einem temporären PostgreSQL-16-Container starten, Zeilen per authentifiziertem RESP2 MGET abfragen, Trefferzähler prüfen und das Commit- und Rollback-Verhalten verifizieren."
section: Einstieg
permalink: /de/docs/QUICKSTART.html
last_modified_at: "2026-12-06"
---

# pg_local_cache lokal ausprobieren {#try-pg_local_cache-locally}

Führen Sie `pg_local_cache` 3.1.0 in einem isolierten PostgreSQL-16-Docker-Container aus, ohne eine vorhandene Datenbank auf dem Host zu verändern. Voraussetzung sind Git sowie Docker Compose mit `up --wait`.

## Temporären Container starten {#start-the-database}

```bash
git clone https://github.com/profundium/pg_local_cache.git
cd pg_local_cache
docker compose -f examples/compose.yaml -f examples/compose.resp.yaml up --build --wait
```

Compose baut die Erweiterung aus dem Quellcode, bindet PostgreSQL an `127.0.0.1:55432` und RESP2 an `127.0.0.1:56379` und verwendet dabei ein containerlokales `tmpfs`. Das Demo-Overlay erlaubt unverschlüsselten Zugriff über Loopback mit einem festen Entwicklungstoken (`DemoRespToken_0123456789abcdef0123456789`). Ersetzen Sie beides im Produktivbetrieb.

Ist Port `55432` auf Ihrem Rechner bereits belegt, exportieren Sie `PGLC_DEMO_PORT` vor dem Start von Compose und behalten Sie die Variable für den Node.js-Check bei:

```bash
export PGLC_DEMO_PORT=55433
```

## Über RESP lesen {#read-as-an-application-role}

Die Container-Initialisierung legt 4.096 Zeilen in `public.items` an und bindet nur diese Tabelle an `pg_local_cache`.

```bash
export REDISCLI_AUTH=DemoRespToken_0123456789abcdef0123456789
redis-cli -2 -p 56379 MGET \
  'CRUD:pglc_demo.public.items:{"id":42}' \
  'CRUD:pglc_demo.public.items:{"id":7}' \
  'CRUD:pglc_demo.public.items:{"id":42}' \
  'CRUD:pglc_demo.public.items:{"id":999999}'
```

`MGET` behält die Eingabepositionen und doppelten Schlüssel bei: Index `0` und `2` liefern beide Zeile `42` als JSON-Strings, während der fehlende Schlüssel `999999` `(nil)` zurückgibt.

Prüfen Sie die Bereitschaft der Worker und die Cache-Trefferzähler mit `psql`:

```bash
docker compose -f examples/compose.yaml exec -T postgres \
  psql -X -v ON_ERROR_STOP=1 -U postgres -d pglc_demo \
  -c 'SELECT local_cache.health();' \
  -c 'SELECT local_cache.stats();'
```

`local_cache.health()` meldet `ready: true`. Wenn Sie `MGET` zweimal ausführen, erhöht sich `cache_hits` in `local_cache.stats()`.

## Commit und Rollback prüfen {#check-commit-and-rollback}

Wenn Node.js 20 oder neuer lokal installiert ist, führen Sie das Skript zur Prüfung paralleler Schreibvorgänge und Rollbacks aus:

```bash
npm --prefix examples/node-postgres ci --ignore-scripts
npm --prefix examples/node-postgres run demo
```

Das Skript liest über RESP2 und schreibt über SQL mit `pg`. Es prüft Treffer im warmen Cache, die Erhaltung der Schlüsselreihenfolge, die Invalidierung nach `COMMIT` und die Erhaltung des Caches nach `ROLLBACK`. Da RESP-Worker PostgreSQL unter `pg_local_cache.role` in kurzen, voneinander unabhängigen Transaktionen abfragen, sehen sie keine noch nicht committeten Schreibvorgänge anderer Sessions.

## Demo entfernen {#remove-the-demo}

```bash
docker compose -f examples/compose.yaml -f examples/compose.resp.yaml down
```

Beim Beenden von Compose wird die `tmpfs`-Datenbank verworfen; der Host bleibt unverändert.

## Nächste Schritte {#connect-your-application}

- Verbinden Sie [Go-, Node.js- oder Python-RESP2-Clients](resp.md)
- Verfolgen Sie die [Invalidierung bei Schreibvorgängen vor dem Commit](cache-invalidation.md)
- [Installation auf einem bestehenden PostgreSQL-14–19-Server](INSTALL_EXISTING.md)
- Reproduzieren Sie die [Benchmark-Vergleiche für 3.1.0](BENCHMARKS.md#reproduce-with-bench)
