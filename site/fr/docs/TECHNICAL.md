---
layout: doc
lang: fr
translation_key: TECHNICAL
title: Référence technique
seo_title: "Référence technique de pg_local_cache : architecture, GUC, API SQL et RESP"
description: "Architecture interne, types de clés primaires pris en charge, arène slab partitionnée de 64 KiB, barrières pré-commit, miss verrouillés différés, les 30 GUC et les métriques SQL."
section: Technique
permalink: /fr/docs/TECHNICAL.html
last_modified_at: "2026-12-06"
---

# Référence technique {#pg_local_cache-technical-reference}

Limites internes, dimensionnement de la mémoire partagée, fonctions SQL, commandes RESP2 et paramètres de configuration (GUC) de `pg_local_cache` 3.1.0. Les étapes d'installation se trouvent dans [Installer sur PostgreSQL 14–19](INSTALL_EXISTING.md).

## Tables et clés prises en charge {#supported-tables-and-keys}

`local_cache.attach_table(regclass, p_writable boolean DEFAULT false, p_namespace text DEFAULT NULL)` accepte les **tables heap ordinaires permanentes** (`relkind = 'r'`, `relpersistence = 'p'`) dotées d'une clé primaire `NOT NULL` valide (jusqu'à `128` tables mappées par base de données).

- **Classes de tables non prises en charge** : tables partitionnées, tables héritées, tables avec sécurité au niveau des lignes (`relrowsecurity`), tables temporaires, non journalisées, étrangères et tables détenues par une extension.
- **Contrainte de nommage** : les noms de base, de schéma et de table ne peuvent pas contenir `.` ni `:`.
- **Types de clés primaires** : `smallint` (`int2`), `integer` (`int4`), `bigint` (`int8`), `text`, `varchar`, `char` (`bpchar`) avec collations déterministes, et `uuid`, en clé simple ou composite, jusqu'à **16 colonnes**, avec les classes d'opérateurs btree par défaut.

Après une modification DDL des colonnes ou de la clé primaire d'une table mappée, exécutez `SELECT local_cache.reconcile_table('public.items'::regclass);` ou `local_cache.reconcile_all()`.

## Chemin de lecture et miss verrouillés différés {#read-path-and-safe-fallback}

<ReadWriteTraceDiagram />

1. **Canonicalisation des clés** : chaque clé RESP `MGET` (`CRUD:<db>.<schema>.<table>:<json pk>`) est validée et canonicalisée avant la recherche.
2. **Chemin rapide sans allocation pour une clé unique** : les recherches `MGET` à clé unique sur une clé primaire d'une colonne `int2`, `int4`, `int8`, `text` ou `varchar` sans borne parcourent directement le JSON (`pglc_key_scan_json_single`) et sérialisent les réponses RESP sans allocation de tas par requête (`text` exige une base `UTF8`). Les requêtes multi-clés, les clés composites, UUID ou `varchar` borné, et les états de cache non éligibles utilisent le chemin général.
3. **Miss SPI en vol unique** : les miss de cache prennent un bail de chargement borné par clé (`singleflight_wait_ms`, par défaut `25 ms`), interrogent PostgreSQL via SPI dans une courte transaction indépendante sous `pg_local_cache.role`, et ne publient dans la mémoire partagée que si la génération de la barrière de lecture correspond toujours.

### Miss différés quand `AccessShareLock` est occupé {#deferred-misses-and-lock-deadlines}

Avant d'entrer dans SPI sur un miss, le worker demande `AccessShareLock` sur la table source avec `dontWait`. Si une autre backend détient un verrou en conflit (par exemple `ALTER TABLE` ou `LOCK TABLE`), le worker libère son bail de chargement, annule sa courte transaction et place la requête dans une file de miss différés propre au worker, au lieu de bloquer les autres clients de la même boucle d'événements :

- Capacité : jusqu'à `pg_local_cache.max_deferred_misses` requêtes par worker (par défaut `8`, plage `1`–`64`), plafonnées à **512 KiB** d'octets d'entrée retenus par worker, avec au plus une requête différée par client. Un dépassement renvoie `-ERR busy: relation locked, retry`.
- Délais : le temps passé en file compte dans le délai `statement_timeout_ms` de la requête ; l'expiration renvoie `-ERR MGET deadline exceeded`.
- Portée : seul le `AccessShareLock` initial de la relation est différé. Les verrous de catalogue en aval ou les écritures concurrentes en conflit pendant SPI restent bornés par `lock_timeout_ms` et `statement_timeout_ms`.

## Cohérence transactionnelle {#transaction-consistency}

Consultez [Invalidation du cache avec barrière de commit](cache-invalidation.md) pour la trace complète d'une écriture suivie d'un commit ou d'un rollback. Les tables mappées reçoivent trois triggers `ALWAYS` (`_statement_guard`, `_row_invalidate`, `_truncate_invalidate`) et deux triggers d'événements de base (`_ddl_invalidate`, `_sql_drop_invalidate`). Les marqueurs de clé modifiée posés avant le pré-commit bloquent les remplissages concurrents qui publieraient des instantanés obsolètes ; un `ROLLBACK` avant le pré-commit supprime les clés modifiées locales à la transaction sans toucher aux entrées de cache chaudes.

## Disposition de la mémoire partagée et GUC {#shared-memory-and-configuration}

<SlabArenaDiagram />

Au démarrage du postmaster, `pg_local_cache` préalloue tous les descripteurs, buckets de hachage, marqueurs de clés modifiées ainsi que les structures worker et client, à l'intérieur de `pg_local_cache.memory_budget_mb` (par défaut `384` MiB). Les échecs d'admission et les évictions n'allouent jamais au-delà de ce budget ; les lignes non mises en cache repassent par PostgreSQL.

- **Descripteurs et octets de l'arène** : `cache_entries` (par défaut `262144`) borne les structures de descripteurs (`<= 128 B` chacune), en réservant au moins la moitié de `memory_budget_mb` aux pages slab de 64 KiB (classes de blocs de `256 B` à `16 KiB`). Les hits négatifs ne stockent que les clés.
- **Répartition selon la taille des données** : les lignes dont le JSON sérialisé tient dans **16 KiB** (`PGLC_ARENA_MAX_BLOCK`) peuvent résider dans l'arène slab ; les lignes entre `16 KiB` et **65 536 octets** (`PGLC_RESPONSE_VALUE_MAX`) contournent le cache partagé et sont diffusées directement depuis PostgreSQL via RESP.
- **Partitionnement** : `lock_partitions` (par défaut `64`, puissance de deux de `16` à `256`) découpe les verrous, les index à adressage ouvert (`PGLC_INDEX_MAX_PROBES = 64`), les marqueurs de clés modifiées et les arènes. Les petits budgets réduisent les partitions vers 32 descripteurs par partition, avec un plancher de 16 partitions.
- **Dimensionnement automatique des marqueurs (`-1`)** : `min(16384, max(1024, floor(cache_entries / 4)))` entrées et `min(16, max(1, floor(memory_budget_mb / 25)))` MiB de mémoire pour les clés des marqueurs.

### Paramètres de configuration (GUC)

Tous les paramètres, à l'exception de `pg_local_cache.enabled` (`SIGHUP`), sont `PGC_POSTMASTER` et nécessitent un redémarrage de PostgreSQL.

| Paramètre | Valeur par défaut | Plage valide | Portée |
|---|---|---|---|
| `pg_local_cache.enabled` | `on` | `on` / `off` | Interrupteur d'arrêt `SIGHUP` |
| `pg_local_cache.port` | `6380` | `0`–`65535` (`0` = diagnostics/tests uniquement) | Redémarrage |
| `pg_local_cache.bind_address` | `127.0.0.1` | Adresse IPv4 | Redémarrage |
| `pg_local_cache.database` | `postgres` | Nom de la base cible | Redémarrage |
| `pg_local_cache.role` | `local_cache_worker` | Rôle `LOGIN` sans superutilisateur | Redémarrage |
| `pg_local_cache.allow_superuser` | `off` | `on` / `off` (développement uniquement) | Redémarrage |
| `pg_local_cache.auth_token_file` | vide | Fichier de jeton en mode `0400` / `0600` | Redémarrage |
| `pg_local_cache.auth_token` | vide | Jeton en ligne (développement uniquement) | Redémarrage |
| `pg_local_cache.allow_plaintext_network` | `off` | `on` / `off` (hors loopback : jeton >= 32 o) | Redémarrage |
| `pg_local_cache.tls` | `off` | `on` / `off` (nécessite OpenSSL) | Redémarrage |
| `pg_local_cache.tls_cert_file` | vide | Certificat serveur PEM | Redémarrage |
| `pg_local_cache.tls_key_file` | vide | Clé privée serveur PEM (`0600` / `0640`) | Redémarrage |
| `pg_local_cache.tls_ca_file` | vide | CA clients PEM (active mTLS) | Redémarrage |
| `pg_local_cache.tls_min_protocol_version` | `TLSv1.2` | `TLSv1.2` / `TLSv1.3` | Redémarrage |
| `pg_local_cache.workers` | `4` | `1`–`32` | Redémarrage |
| `pg_local_cache.max_clients` | `256` | `1`–`4096` (`<= workers * max_clients_per_worker`) | Redémarrage |
| `pg_local_cache.max_clients_per_worker` | `64` | `1`–`4096` | Redémarrage |
| `pg_local_cache.max_pipeline_commands` | `256` | `1`–`4096` | Redémarrage |
| `pg_local_cache.memory_budget_mb` | `384` | `64`–`8192` MiB | Redémarrage |
| `pg_local_cache.cache_entries` | `262144` | `128`–`16777216` descripteurs | Redémarrage |
| `pg_local_cache.lock_partitions` | `64` | Puissance de deux, `16`–`256` | Redémarrage |
| `pg_local_cache.relation_states` | `1024` | `128`–`8192` | Redémarrage |
| `pg_local_cache.dirty_marker_entries` | `-1` | `-1` (auto) ou `128`–`1048576` | Redémarrage |
| `pg_local_cache.dirty_marker_memory_mb` | `-1` | `-1` (auto) ou `1`–`1024` MiB | Redémarrage |
| `pg_local_cache.max_dirty_keys` | `4096` | `128`–`16384` par transaction d'écriture | Redémarrage |
| `pg_local_cache.idle_timeout_ms` | `300000` | `1000`–`86400000` ms | Redémarrage |
| `pg_local_cache.statement_timeout_ms` | `2000` | `100`–`60000` ms | Redémarrage |
| `pg_local_cache.lock_timeout_ms` | `250` | `10`–`60000` ms | Redémarrage |
| `pg_local_cache.singleflight_wait_ms` | `25` | `0`–`1000` ms | Redémarrage |
| `pg_local_cache.max_deferred_misses` | `8` | `1`–`64` par worker | Redémarrage |

Chaque worker applique une limite souple `RLIMIT_NOFILE >= min(max_clients, max_clients_per_worker) + 33` ; augmentez `LimitNOFILE` ou la limite `nofile` du conteneur avant d'accroître le nombre d'emplacements clients.

## Surface de commandes RESP2 {#optional-resp2-endpoint}

- **Format des clés** : `CRUD:<db>.<schema>.<table>:<json pk>`
- **Commandes de données** : `MGET` (1 à 1 024 clés ; 65 536 o de requête au maximum ; 66 560 o de réponse au maximum), `SET` et `DEL` (les commandes d'écriture exigent `p_writable => true` sur `attach_table` et exécutent des `INSERT`/`DELETE` SPI).
- **Contrôle et diagnostic** : `AUTH [username] <token>` (5 échecs consécutifs ferment la connexion), `INVALIDATE <scope>` (`CRUD`, `CRUD:<db>`, `CRUD:<db>.<schema>.<table>` ou une clé unique), `STAT` / `STATS`, `PING`, `ECHO`, `HELLO 2`, `INFO`, `QUIT`, `CLIENT SETINFO|SETNAME|GETNAME|ID`, `COMMAND`, `SELECT 0`.

## Modèle de sécurité {#security-model}

- Le TLS RESP se configure uniquement via `pg_local_cache.tls_*`, indépendamment des `ssl_*` de PostgreSQL.
- Le clair hors loopback exige `pg_local_cache.allow_plaintext_network = on` explicite et un jeton d'au moins `32` octets.
- Tous les clients RESP partagent l'unique rôle configuré `pg_local_cache.role` (`NOSUPERUSER` imposé sauf si `allow_superuser = on`) ; le RBAC PostgreSQL par client n'est pas évalué sur les connexions RESP.

## Interrupteur d'arrêt du cache {#cache-kill-switch}

Définir `pg_local_cache.enabled = off` puis recharger via `pg_ctl reload` ou `SELECT pg_reload_conf()` désactive les lectures du cache en mémoire partagée de façon asynchrone, aux frontières des commandes RESP. `MGET` repasse par PostgreSQL ; `SET` et `DEL` continuent d'écrire via SQL. Réactiver incrémente l'époque globale du cache avant que les workers ne reprennent le service des lignes mises en cache.

## API SQL, métriques et état de santé {#health-and-monitoring}

Toutes les fonctions se trouvent dans le schéma `local_cache` avec `REVOKE ALL ... FROM PUBLIC` :

- `local_cache.attach_table(regclass, p_writable boolean DEFAULT false, p_namespace text DEFAULT NULL) -> jsonb`
- `local_cache.detach_table(regclass) -> boolean`
- `local_cache.reconcile_table(regclass) -> jsonb`, `local_cache.reconcile_all() -> integer`
- `local_cache.invalidate(namespace text) -> bigint`
- `local_cache.health() -> jsonb` : indique `ready`, `workers_running`, `workers_configured`, `cache_enabled` et la convergence des correspondances.
- `local_cache.stats() -> jsonb` et `local_cache.metrics() -> TABLE (...)` (40 colonnes `bigint` typées).

Champs de télémétrie 3.1.0 clés dans `stats()` / `metrics()` / RESP `STAT` :

| Groupe | Champs |
|---|---|
| Chemin rapide et hits | `cache_hits`, `cache_misses`, `negative_hits`, `fast_path_hits`, `fast_path_fallbacks`, `fast_path_fallback_key_form`, `fast_path_fallback_mapping_shape`, `fast_path_fallback_multi_key`, `fast_path_fallback_cache_state` |
| Arène slab et budget | `cache_memory_capacity_bytes`, `cache_memory_used_bytes`, `cache_fragmentation_bytes`, `arena_admission_rejections_total` |
| Marqueurs de clés modifiées et barrières | `dirty_marker_capacity`, `dirty_marker_entries`, `dirty_marker_highwater`, `dirty_marker_fallbacks_total`, `dirty_marker_entries_effective`, `dirty_marker_memory_mb_effective`, `dirty_marker_memory_capacity_bytes`, `dirty_key_limit_fallbacks` |
| Workers et TLS | `lock_partitions`, `max_clients_per_worker`, `client_slots`, `tls_handshakes_total`, `tls_handshake_failures_total` |
| `STAT` RESP local au worker | `deferred_misses_total`, `deferred_misses_current`, `deferred_timeouts_total`, `deferred_rejections_total` |
