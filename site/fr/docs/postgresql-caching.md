---
layout: doc
lang: fr
translation_key: postgresql-caching
title: Comparaison des chemins de cache PostgreSQL
seo_title: "Cache PostgreSQL : shared_buffers, Redis et pg_local_cache"
description: "Suivez une recherche par clé primaire et une mise à jour concurrente à travers shared_buffers, le cache-aside Redis, les vues matérialisées et pg_local_cache pour voir où chacun gagne ou perd."
section: Guides
permalink: /fr/docs/postgresql-caching.html
last_modified_at: "2026-12-06"
---

# Comparaison des chemins de cache PostgreSQL {#postgresql-caching-decision-guide}

Chaque option de cache de la pile PostgreSQL évite un travail différent, et introduit un mode de défaillance différent. Plutôt que de comparer des noms de produits, suivez **une recherche répétée par clé primaire** (`id = 42`) et **une `UPDATE` concurrente** à travers chaque couche.

## Où se situe réellement le travail {#start-with-the-work-you-repeat}

| Couche | Travail évité sur hit | Travail restant sur hit | Responsable de l'invalidation |
|---|---|---|---|
| `shared_buffers` + cache de pages du système d'exploitation | E/S disque ou NVMe | Exécution SQL, contrôles de visibilité MVCC, projection de tuples, sérialisation JSON | Gestionnaire de tampons de PostgreSQL (toujours à jour) |
| `SELECT ... WHERE id = ANY($1)` préparé | Analyse SQL et planification de requête | Nœud d'exécution, contrôles d'instantané MVCC, sérialisation sur le fil | PostgreSQL (toujours à jour) |
| Vue matérialisée | Jointures et agrégations coûteuses | Parcours d'index/heap de la table matérialisée | `REFRESH MATERIALIZED VIEW` manuel |
| Redis / Valkey externe en cache-aside | Tout le coût CPU de lecture de PostgreSQL | Désérialisation gérée par l'application, saut réseau, `DEL` à l'écriture | Code applicatif (plus un repli par TTL) |
| `pg_local_cache` (`RESP2 MGET`) | Analyseur/planificateur SQL, contrôles MVCC, sérialisation `row_to_json` | Recherche de verrou `LWLock` de partition, contrôle CRC32C, encadrement RESP sur loopback/TLS | Triggers de l'extension + barrières pré-commit `RegisterXactCallback` |

## Suivre une recherche dans `shared_buffers` {#row-cache-vs-shared-buffers}

PostgreSQL ne met pas en cache les résultats de `SELECT`. Même lorsque chaque page de heap et d'index de `public.items` est chaude dans `shared_buffers`, une requête SQL préparée (`SELECT row_to_json(i) FROM items i WHERE id = $1`) acquiert encore des pins de pages, contrôle la visibilité MVCC (`xmax`, `xmin`, statut de validation de la transaction), extrait les colonnes et sérialise le JSON à chaque requête.

Sur un cœur physique serveur épinglé (2 vCPU, 256 clients Go, clé chaude), ces étapes SQL par requête plafonnaient le SQL préparé à **23 200 req/s**, alors qu'un hit `pg_local_cache` par `MGET` mono-clé sans allocation atteignait **209 696 req/s** depuis le même hôte PostgreSQL ([benchmarks 3.1.0](BENCHMARKS.md)).

Le compromis porte sur la portée :
- `shared_buffers` sert **chaque** requête SQL, jointure, projection et instantané `REPEATABLE READ`.
- `pg_local_cache` ne met en cache **que des lignes entières par clé primaire** via RESP2 `MGET`. Les instructions `SELECT` ordinaires ne le consultent jamais.

## Suivre une mise à jour concurrente face au cache-aside Redis {#redis-cache-aside}

Supposons que `items.id = 42` vaille `revision = 0`. Un lecteur rate Redis, interroge Postgres (`revision = 0`) et se met en pause avant d'appeler `SET`. Pendant ce temps, un écrivain met à jour Postgres à `revision = 1`, valide, et exécute `DEL items:42` dans Redis. Lorsque le lecteur mis en pause reprend et exécute `SET`, Redis stocke la révision obsolète `revision = 0` jusqu'à l'expiration du TTL — et, sous des mises à jour concurrentes intenses (débit `unlimited` sur 60 000 clés Uniform), `1` à `2` entrées sentinelles obsolètes sont apparues de façon constante dans nos sondages Valkey de 120 secondes.

Par ailleurs, ajouter `DEL` dans ou après chaque transaction d'écriture coûte un aller-retour réseau supplémentaire à l'écrivain : `UPDATE + Valkey DEL` a fait chuter le débit d'écriture de **28,9 % à 63,7 %** par rapport aux écritures PostgreSQL simples, alors que le suivi par triggers de `pg_local_cache` l'a réduit de **3,6 % à 8,2 %**.

Consultez [Invalidation du cache avec barrière de commit](cache-invalidation.md) pour savoir comment `pg_local_cache` bloque les remplissages obsolètes grâce aux marqueurs de clés modifiées posés au pré-commit.

## Choisir la couche la plus simple qui convient {#decision-criteria}

- **Gardez PostgreSQL ordinaire + `shared_buffers`** lorsque la latence SQL respecte déjà votre budget, ou lorsque les requêtes reposent sur des jointures, des filtres `WHERE`, des agrégats, des projections de colonnes, RLS, des tables partitionnées ou `SELECT ... FOR UPDATE`.
- **Utilisez Redis ou Valkey** lorsque vous avez besoin de clés éphémères à expiration TTL, d'ensembles triés, de compteurs ou de flux, de pub/sub, de mise en cache inter-bases, ou de lectures devant évoluer indépendamment sur des nœuds de cache séparés.
- **Utilisez `pg_local_cache`** lorsque PostgreSQL reste l'unique système de référence, que la charge sollicite des lignes complètes par clé primaire, et que les remplissages cache-aside obsolètes lors d'écritures concurrentes sont inacceptables.
