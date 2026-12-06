---
layout: doc
lang: de
translation_key: INSTALL_EXISTING
title: pg_local_cache auf PostgreSQL 14–18 installieren
seo_title: pg_local_cache auf PostgreSQL 14–18 installieren
description: Installieren Sie verifizierte Debian- oder RPM-Pakete, bauen Sie über PGXN oder PGXS, konfigurieren Sie shared_preload_libraries und mTLS und initialisieren Sie pg_local_cache.
section: Einstieg
permalink: /de/docs/INSTALL_EXISTING.html
last_modified_at: "2026-12-06"
---

# Auf PostgreSQL 14–18 installieren {#install-pg_local_cache-on-an-existing-postgresql-server}

`pg_local_cache` läuft unter Linux mit PostgreSQL 14–18. Die Installation erfordert Datenbank-Superuser-Rechte. Das Laden des Shared-Memory-Moduls über `shared_preload_libraries` erfordert einen Neustart von PostgreSQL.

## 1. Binärdatei installieren {#fast-binary-install}

### Debian und Ubuntu (`.deb`) {#controlled-binary-install}

Release-`.deb`-Pakete zielen auf Debian 12+ (`glibc >= 2.36`). Laden Sie `postgresql-<major>-pg-local-cache_<version>-1_<arch>.deb` und `SHA256SUMS` von [GitHub Releases](https://github.com/profundium/pg_local_cache/releases) herunter, prüfen Sie Prüfsummen und Build-Attestation und installieren Sie das Paket:

```bash
sha256sum -c --ignore-missing SHA256SUMS
gh attestation verify <file>.deb --repo profundium/pg_local_cache
sudo apt install ./<file>.deb
```

### RHEL, Rocky Linux und AlmaLinux 9 (`.rpm`)

RPM-Pakete setzen die PGDG-PostgreSQL-Serverpakete voraus (`postgresql<major>-server` aus dem [PGDG Yum](https://www.postgresql.org/download/linux/redhat/)) und installieren unter `/usr/pgsql-<major>`. Verwendet Ihr Server PostgreSQL-Pakete des Betriebssystem-Herstellers statt PGDG, [bauen Sie aus dem Quellcode](#build-from-source).

```bash
sha256sum -c --ignore-missing SHA256SUMS
gh attestation verify <file>.rpm --repo profundium/pg_local_cache
sudo dnf install ./<file>.rpm
```

### PGXN oder Quellcode (PGXS) {#build-from-source}

Installieren Sie die Header für die PostgreSQL-Serverentwicklung (`postgresql-server-dev-<major>` oder `postgresql<major>-devel`), einen C-Compiler und GNU Make. Verweisen Sie anschließend `pg_config` auf Ihren Ziel-Cluster:

```bash
# Via PGXN
pgxn install --pg_config /path/to/pg_config --sudo sudo pg_local_cache

# Or build from source (PGXS)
make PG_CONFIG=/path/to/pg_config && \
  sudo make PG_CONFIG=/path/to/pg_config install
```

## 2. `postgresql.conf` vor dem Neustart konfigurieren {#configure-before-restart}

Hängen Sie `pg_local_cache` an `shared_preload_libraries` an (bereits geladene Erweiterungen bleiben erhalten), setzen Sie die einzige Zieldatenbank (`pg_local_cache.database`) und konfigurieren Sie eine dedizierte Worker-Rolle sowie eine Token-Datei.

Für Datenverkehr außerhalb von Loopback aktivieren Sie natives RESP-TLS (erfordert PostgreSQL mit OpenSSL). RESP-TLS nutzt die Einstellungen `pg_local_cache.tls_*` und nicht die SQL-Einstellungen `ssl_*` von PostgreSQL:

```ini
shared_preload_libraries = 'pg_local_cache'
pg_local_cache.database = 'app'
pg_local_cache.role = 'local_cache_worker'
pg_local_cache.port = 6380
pg_local_cache.bind_address = '10.0.0.10'
pg_local_cache.auth_token_file = '/secure/path/token'
pg_local_cache.cache_entries = 262144
pg_local_cache.memory_budget_mb = 384
pg_local_cache.tls = on
pg_local_cache.tls_cert_file = '/secure/path/resp.crt'
pg_local_cache.tls_key_file = '/secure/path/resp.key'
pg_local_cache.tls_ca_file = '/secure/path/client-ca.crt'
pg_local_cache.tls_min_protocol_version = 'TLSv1.2'
pg_local_cache.allow_plaintext_network = off
```

Wichtige Einschränkungen, die beim Start erzwungen werden:
- **Berechtigungen für privaten Schlüssel und Token-Datei**: Eigentümer ist der PostgreSQL-Betriebssystembenutzer mit Modus `0600` (für Token-Dateien `0400`), oder Eigentümer ist root mit Modus `0640`, lesbar für die PostgreSQL-Gruppe.
- **Unverschlüsseltes Nicht-Loopback**: wird abgelehnt, außer `pg_local_cache.allow_plaintext_network = on` ist gesetzt und das Auth-Token hat mindestens 32 Byte.
- **Nur Server-TLS**: Lassen Sie `pg_local_cache.tls_ca_file` weg, wenn Sie keine Client-Zertifikate (mTLS) benötigen.

Lesen Sie [Speicherlayout und GUCs](TECHNICAL.md#shared-memory-and-configuration), bevor Sie Budgets oder `max_clients` anpassen.

## 3. PostgreSQL neu starten

Starten Sie PostgreSQL über Ihren Cluster-Manager neu, damit der Postmaster den Shared Memory vorab reserviert und die Background-Worker startet:

```bash
# Debian / Ubuntu
sudo systemctl restart postgresql@<major>-main

# RHEL / Rocky / Alma
sudo systemctl restart postgresql-<major>

# Patroni
patronictl edit-config <cluster>
patronictl restart <cluster>
```

Für Kubernetes integrieren Sie das passende Erweiterungspaket in Ihr PostgreSQL-Container-Image und rollen Sie den Cluster über Ihren Operator aus.

## 4. Erweiterung, Worker-Rolle und Tabellenzuordnungen anlegen {#initialize-a-source-installation}

Verbinden Sie sich als Superuser mit `pg_local_cache.database`. Legen Sie eine Worker-Rolle ohne Superuser-Rechte mit `LOGIN` und minimalen Berechtigungen an:

```sql
CREATE EXTENSION IF NOT EXISTS pg_local_cache;
CREATE ROLE local_cache_worker LOGIN NOINHERIT NOSUPERUSER
    NOCREATEDB NOCREATEROLE NOREPLICATION NOBYPASSRLS;
GRANT CONNECT ON DATABASE app TO local_cache_worker;
GRANT USAGE ON SCHEMA local_cache TO local_cache_worker;
GRANT SELECT ON TABLE local_cache.mapping TO local_cache_worker;
GRANT SELECT ON TABLE public.items TO local_cache_worker;
```

### Tabelle anbinden {#attach-a-table}

Binden Sie geeignete permanente Heap-Tabellen an (`attach_table` installiert die von der Erweiterung verwalteten Trigger und legt das Layout des Primärschlüssels in `local_cache.mapping` ab):

```sql
SELECT local_cache.attach_table('public.items'::regclass);
```

### Zustand prüfen {#verify-cold-fill-and-warm-hit}

Prüfen Sie den Worker-Start und die Konvergenz der Zuordnungen:

```sql
SELECT local_cache.health();
```

Ändern Sie per DDL die Spalten oder den Primärschlüssel einer zugeordneten Tabelle, führen Sie `SELECT local_cache.reconcile_table('public.items'::regclass);` aus (oder `local_cache.reconcile_all()`).

## 5. Aktualisieren oder deinstallieren {#recover-a-failed-binary-install}

Das Upgrade von 3.0.0 auf 3.1.0 erfordert den Austausch der Binärdatei und einen Neustart von PostgreSQL. Siehe dazu den [Upgrade-Leitfaden](UPGRADING.md).

### Deinstallieren {#troubleshooting}

Um `pg_local_cache` vollständig zu entfernen:

```sql
SELECT local_cache.detach_table('public.items'::regclass);
DROP EXTENSION pg_local_cache;
```

Entfernen Sie danach `pg_local_cache` aus `shared_preload_libraries`, starten Sie PostgreSQL neu und entfernen Sie das Betriebssystem-Paket:

```bash
sudo apt remove postgresql-<major>-pg-local-cache   # Debian/Ubuntu
sudo dnf remove pg_local_cache_<major>             # RHEL/Rocky/Alma
```
