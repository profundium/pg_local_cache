---
layout: doc
lang: fr
translation_key: UPGRADING
title: Mettre à niveau pg_local_cache vers 3.1.0
seo_title: "Mettre à niveau pg_local_cache vers 3.1.0"
description: "Passez de 3.0.0 ou 2.x à pg_local_cache 3.1.0, vérifiez les nouveaux réglages de slab et de workers, puis contrôlez le redémarrage des workers."
section: Installation
permalink: /fr/docs/UPGRADING.html
last_modified_at: "2026-12-06"
---

# Mise à niveau vers pg_local_cache 3.1.0 {#upgrade-pg_local_cache-from-2x-to-310}

La version 3.1.0 remplace les emplacements de lignes à largeur fixe par une arène slab de 64 KiB, partitionne les verrous du cache, ajoute un chemin rapide de hit sur clé unique sans allocation, et diffère par worker les miss bloqués par un verrou de relation.

## Mise à niveau depuis 3.0.0 {#upgrade-from-300}

Le script de migration SQL `3.0.0--3.1.0` ne fait rien : les tables du catalogue, les correspondances attachées et les triggers ne changent pas. Comme la bibliothèque partagée et la disposition de la mémoire partagée ont changé, vous devez installer le binaire 3.1.0 et redémarrer PostgreSQL.

1. Installez le paquet 3.1.0 ou compilez depuis les sources pour votre version majeure de PostgreSQL.
2. Vérifiez votre `postgresql.conf` par rapport aux paramètres 3.1.0 mis à jour ci-dessous. Si vous augmentez `max_clients` ou `max_clients_per_worker`, vérifiez que la limite `RLIMIT_NOFILE` du processus PostgreSQL satisfait `min(max_clients, max_clients_per_worker) + 33`.
3. Redémarrez PostgreSQL pour que le postmaster charge la nouvelle bibliothèque partagée.
4. Connectez-vous en superutilisateur à chaque base où l'extension est installée et enregistrez la montée de version :

   ```sql
   ALTER EXTENSION pg_local_cache UPDATE;
   ```

5. Vérifiez que la bibliothèque partagée en cours et les workers correspondent :

   ```sql
   SELECT current_setting('pg_local_cache.binary_version');
   SELECT local_cache.health();
   ```

   `binary_version` doit renvoyer `3.1.0`, et `health()` doit afficher `workers_running = workers_configured`.

### Paramètres modifiés ou ajoutés en 3.1.0 {#setting-changes}

Aucun paramètre de la version 3.0.0 n'a été supprimé ni renommé ; tous les paramètres ci-dessous prennent effet après le redémarrage.

| Paramètre | Valeur par défaut | Comportement en 3.1.0 |
|---|---|---|
| `pg_local_cache.cache_entries` | `262144` | Limite de descripteurs (`128`–`16777216`), dimensionnée pour laisser au moins la moitié de `memory_budget_mb` aux pages de l'arène. Le nombre réel de lignes dépend de la taille des données utiles. |
| `pg_local_cache.lock_partitions` | `64` | Puissance de deux (`16`–`256`). Les petits caches réduisent les partitions vers 32 descripteurs par partition, avec un plancher de 16 partitions. |
| `pg_local_cache.dirty_marker_entries` | `-1` (auto) | Formule automatique : `min(16384, max(1024, floor(cache_entries / 4)))` ; valeur explicite `128`–`1048576`. |
| `pg_local_cache.dirty_marker_memory_mb` | `-1` (auto) | Formule automatique : `min(16, max(1, floor(memory_budget_mb / 25)))` MiB ; valeur explicite `1`–`1024` MiB. |
| `pg_local_cache.max_clients_per_worker` | `64` | Plage élargie à `1`–`4096` ; `max_clients` ne doit pas dépasser `workers × max_clients_per_worker`. |
| `pg_local_cache.max_deferred_misses` | `8` | Nouveau. File d'attente bornée par worker (`1`–`64`, plafond de tampon de 512 KiB) pour les miss bloqués par `AccessShareLock`. |

Les nouveaux compteurs de télémétrie ajoutés dans `local_cache.stats()`, `local_cache.metrics()` et la commande RESP `STAT` sont documentés dans [Métriques et état de santé](TECHNICAL.md#health-and-monitoring).

## Mise à niveau depuis 2.x {#upgrade-from-2x}

La version 3.0.0 a supprimé `local_cache.mget(regclass, anyarray)` et modifié les colonnes renvoyées par `local_cache.metrics()`. Avant de mettre à niveau un cluster 2.x :

1. Remplacez les lectures applicatives SQL `local_cache.mget(...)` par [`MGET` RESP2](resp.md) authentifié, via un rôle worker sans superutilisateur.
2. Pour les écouteurs hors loopback, configurez `pg_local_cache.tls = on` avec des certificats (ou définissez explicitement `pg_local_cache.allow_plaintext_network = on` sur un réseau privé de confiance). Les workers refusent de se lier à du clair hors loopback sans cela.
3. Supprimez ou mettez à jour les vues et fonctions utilisateur qui dépendent directement de `local_cache.metrics()` (la migration `2.x--3.0.0` évite `CASCADE`).
4. Installez 3.1.0, redémarrez PostgreSQL et exécutez `ALTER EXTENSION pg_local_cache UPDATE;` : PostgreSQL enchaîne automatiquement `2.0.x -> 3.0.0 -> 3.1.0`.

## Revenir à 2.0.4 {#rollback-to-204}

Il n'existe aucun script SQL de retour arrière. Pour revenir à 2.0.4 : sauvegardez la liste des tables de `local_cache.mapping` ainsi que leurs droits, réinstallez le binaire 2.0.4, redémarrez PostgreSQL, détachez chaque table et recréez l'extension :

```sql
SELECT local_cache.detach_table('public.items'::regclass);
DROP EXTENSION pg_local_cache;
CREATE EXTENSION pg_local_cache VERSION '2.0.4';
SELECT local_cache.attach_table('public.items'::regclass);
```

## Résolution de la bibliothèque {#library-lookup-path}

`pg_local_cache.control` indique `module_pathname = 'pg_local_cache'` sans chemin, résolu via `dynamic_library_path` (par défaut `$libdir`). Si votre serveur remplace `dynamic_library_path`, assurez-vous qu'il inclut le répertoire contenant `pg_local_cache.so`.

Documentation 2.x archivée : [v2.0.4/docs](https://github.com/profundium/pg_local_cache/tree/v2.0.4/docs).
