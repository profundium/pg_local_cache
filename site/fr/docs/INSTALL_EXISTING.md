---
layout: doc
lang: fr
translation_key: INSTALL_EXISTING
title: Installer pg_local_cache sur PostgreSQL 14–18
seo_title: Installer pg_local_cache sur PostgreSQL 14–18
description: "Installez les paquets Debian ou RPM vérifiés, compilez via PGXN ou PGXS, configurez shared_preload_libraries et mTLS, puis initialisez pg_local_cache."
section: Installation
permalink: /fr/docs/INSTALL_EXISTING.html
last_modified_at: "2026-12-06"
---

# Installer sur PostgreSQL 14–18 {#install-pg_local_cache-on-an-existing-postgresql-server}

`pg_local_cache` fonctionne sous Linux avec PostgreSQL 14–18. L'installation requiert les privilèges de superutilisateur de la base, et le chargement du module de mémoire partagée via `shared_preload_libraries` nécessite un redémarrage de PostgreSQL.

## 1. Installer le binaire {#fast-binary-install}

### Debian et Ubuntu (`.deb`) {#controlled-binary-install}

Les paquets `.deb` publiés ciblent Debian 12+ (`glibc >= 2.36`). Téléchargez `postgresql-<major>-pg-local-cache_<version>-1_<arch>.deb` et `SHA256SUMS` depuis les [GitHub Releases](https://github.com/profundium/pg_local_cache/releases), vérifiez les sommes de contrôle et l'attestation de build, puis installez :

```bash
sha256sum -c --ignore-missing SHA256SUMS
gh attestation verify <file>.deb --repo profundium/pg_local_cache
sudo apt install ./<file>.deb
```

### RHEL, Rocky Linux et AlmaLinux 9 (`.rpm`)

Les paquets RPM nécessitent les paquets serveur PostgreSQL du PGDG (`postgresql<major>-server` depuis le [dépôt Yum PGDG](https://www.postgresql.org/download/linux/redhat/)) et s'installent sous `/usr/pgsql-<major>`. Si votre serveur utilise les paquets PostgreSQL de la distribution au lieu de ceux du PGDG, [compilez depuis les sources](#build-from-source).

```bash
sha256sum -c --ignore-missing SHA256SUMS
gh attestation verify <file>.rpm --repo profundium/pg_local_cache
sudo dnf install ./<file>.rpm
```

### PGXN ou sources (PGXS) {#build-from-source}

Installez les en-têtes de développement du serveur PostgreSQL (`postgresql-server-dev-<major>` ou `postgresql<major>-devel`), un compilateur C et GNU Make, puis pointez `pg_config` vers votre cluster cible :

```bash
# Via PGXN
pgxn install --pg_config /path/to/pg_config --sudo sudo pg_local_cache

# Or build from source (PGXS)
make PG_CONFIG=/path/to/pg_config && \
  sudo make PG_CONFIG=/path/to/pg_config install
```

## 2. Configurer `postgresql.conf` avant le redémarrage {#configure-before-restart}

Ajoutez `pg_local_cache` à `shared_preload_libraries` (en conservant les extensions déjà préchargées), définissez l'unique base cible (`pg_local_cache.database`), et configurez un rôle worker dédié ainsi qu'un fichier de jeton.

Pour le trafic hors loopback, activez le TLS RESP natif (nécessite PostgreSQL compilé avec OpenSSL). Le TLS RESP utilise les paramètres `pg_local_cache.tls_*` et non les paramètres SQL `ssl_*` de PostgreSQL :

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

Contraintes clés appliquées au démarrage :
- **Permissions de la clé privée et du fichier de jeton** : propriété de l'utilisateur système de PostgreSQL avec le mode `0600` (ou `0400` pour les fichiers de jeton), ou propriété de root avec le mode `0640`, lisible par le groupe PostgreSQL.
- **Clair hors loopback** : refusé sauf si `pg_local_cache.allow_plaintext_network = on` et si le jeton d'authentification fait au moins 32 octets.
- **TLS côté serveur uniquement** : omettez `pg_local_cache.tls_ca_file` si vous n'exigez pas de certificats clients (mTLS).

Consultez [Disposition de la mémoire et GUC](TECHNICAL.md#shared-memory-and-configuration) avant d'ajuster les budgets ou `max_clients`.

## 3. Redémarrer PostgreSQL

Redémarrez via votre gestionnaire de cluster afin que le postmaster préalloue la mémoire partagée et lance les workers en arrière-plan :

```bash
# Debian / Ubuntu
sudo systemctl restart postgresql@<major>-main

# RHEL / Rocky / Alma
sudo systemctl restart postgresql-<major>

# Patroni
patronictl edit-config <cluster>
patronictl restart <cluster>
```

Pour Kubernetes, intégrez le paquet d'extension correspondant dans l'image de votre conteneur PostgreSQL, puis déployez le cluster via votre opérateur.

## 4. Créer l'extension, le rôle worker et les correspondances de tables {#initialize-a-source-installation}

Connectez-vous à `pg_local_cache.database` en superutilisateur. Créez un rôle worker sans superutilisateur, avec `LOGIN` et des privilèges minimaux :

```sql
CREATE EXTENSION IF NOT EXISTS pg_local_cache;
CREATE ROLE local_cache_worker LOGIN NOINHERIT NOSUPERUSER
    NOCREATEDB NOCREATEROLE NOREPLICATION NOBYPASSRLS;
GRANT CONNECT ON DATABASE app TO local_cache_worker;
GRANT USAGE ON SCHEMA local_cache TO local_cache_worker;
GRANT SELECT ON TABLE local_cache.mapping TO local_cache_worker;
GRANT SELECT ON TABLE public.items TO local_cache_worker;
```

### Attacher une table {#attach-a-table}

Attachez les tables heap permanentes éligibles (`attach_table` installe les triggers détenus par l'extension et enregistre la disposition de la clé primaire dans `local_cache.mapping`) :

```sql
SELECT local_cache.attach_table('public.items'::regclass);
```

### Vérifier l'état {#verify-cold-fill-and-warm-hit}

Vérifiez le démarrage des workers et la convergence des correspondances :

```sql
SELECT local_cache.health();
```

Si vous modifiez les colonnes ou la clé primaire d'une table mappée via DDL, exécutez `SELECT local_cache.reconcile_table('public.items'::regclass);` (ou `local_cache.reconcile_all()`).

## 5. Mettre à niveau ou désinstaller {#recover-a-failed-binary-install}

La mise à niveau de 3.0.0 vers 3.1.0 nécessite de remplacer le binaire et de redémarrer PostgreSQL ; consultez le [guide de mise à niveau](UPGRADING.md).

### Désinstallation {#troubleshooting}

Pour supprimer complètement `pg_local_cache` :

```sql
SELECT local_cache.detach_table('public.items'::regclass);
DROP EXTENSION pg_local_cache;
```

Retirez ensuite `pg_local_cache` de `shared_preload_libraries`, redémarrez PostgreSQL, puis supprimez le paquet système :

```bash
sudo apt remove postgresql-<major>-pg-local-cache   # Debian/Ubuntu
sudo dnf remove pg_local_cache_<major>             # RHEL/Rocky/Alma
```
