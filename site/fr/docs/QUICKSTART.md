---
layout: doc
lang: fr
translation_key: QUICKSTART
title: Essayer pg_local_cache localement
seo_title: "Essayer pg_local_cache localement | Cache de lignes PostgreSQL"
description: "Lancez pg_local_cache 3.1.0 dans un conteneur PostgreSQL 16 jetable, interrogez des lignes via RESP2 MGET authentifié, observez les compteurs de hits et vérifiez le comportement commit et rollback."
section: Démarrage rapide
permalink: /fr/docs/QUICKSTART.html
last_modified_at: "2026-12-06"
---

# Essayer pg_local_cache localement {#try-pg_local_cache-locally}

Exécutez `pg_local_cache` 3.1.0 dans un conteneur Docker PostgreSQL 16 isolé, sans toucher à aucune base de données existante sur l'hôte. Nécessite Git et Docker Compose avec `up --wait`.

## Démarrer le conteneur jetable {#start-the-database}

```bash
git clone https://github.com/profundium/pg_local_cache.git
cd pg_local_cache
docker compose -f examples/compose.yaml -f examples/compose.resp.yaml up --build --wait
```

Compose compile l'extension depuis les sources et lie PostgreSQL sur `127.0.0.1:55432` et RESP2 sur `127.0.0.1:56379`, en utilisant un `tmpfs` propre au conteneur. La surcouche de démonstration active un accès en clair sur loopback avec un jeton de développement fixe (`DemoRespToken_0123456789abcdef0123456789`) : remplacez les deux en production.

Si le port `55432` est déjà utilisé sur votre machine, exportez `PGLC_DEMO_PORT` avant de lancer Compose et conservez-le pour la vérification Node.js :

```bash
export PGLC_DEMO_PORT=55433
```

## Lire via RESP {#read-as-an-application-role}

L'initialisation du conteneur insère 4 096 lignes dans `public.items` et n'attache que cette table à `pg_local_cache`.

```bash
export REDISCLI_AUTH=DemoRespToken_0123456789abcdef0123456789
redis-cli -2 -p 56379 MGET \
  'CRUD:pglc_demo.public.items:{"id":42}' \
  'CRUD:pglc_demo.public.items:{"id":7}' \
  'CRUD:pglc_demo.public.items:{"id":42}' \
  'CRUD:pglc_demo.public.items:{"id":999999}'
```

`MGET` conserve les positions d'entrée et les clés dupliquées : les index `0` et `2` renvoient tous deux la ligne `42` sous forme de chaînes JSON, tandis que la clé absente `999999` renvoie `(nil)`.

Vérifiez l'état des workers et les compteurs de hits du cache depuis `psql` :

```bash
docker compose -f examples/compose.yaml exec -T postgres \
  psql -X -v ON_ERROR_STOP=1 -U postgres -d pglc_demo \
  -c 'SELECT local_cache.health();' \
  -c 'SELECT local_cache.stats();'
```

`local_cache.health()` renvoie `ready: true`. Exécuter deux fois la commande `MGET` incrémente `cache_hits` dans `local_cache.stats()`.

## Vérifier commit et rollback {#check-commit-and-rollback}

Avec Node.js 20 ou une version ultérieure installé localement, lancez le script de vérification concurrente des écritures et des rollbacks :

```bash
npm --prefix examples/node-postgres ci --ignore-scripts
npm --prefix examples/node-postgres run demo
```

Le script lit via RESP2 et écrit via SQL avec `pg`. Il vérifie les hits à chaud, la conservation de l'ordre des clés, l'invalidation après `COMMIT` et la préservation du cache après `ROLLBACK`. Comme les workers RESP interrogent PostgreSQL dans de courtes transactions indépendantes sous `pg_local_cache.role`, ils ne voient pas les écritures non validées d'une autre session.

## Arrêter la démo {#remove-the-demo}

```bash
docker compose -f examples/compose.yaml -f examples/compose.resp.yaml down
```

L'arrêt de Compose supprime la base de données en `tmpfs` et laisse l'hôte intact.

## Étapes suivantes {#connect-your-application}

- Connecter des clients RESP2 [Go, Node.js ou Python](resp.md)
- Suivre [l'invalidation avant commit des écritures](cache-invalidation.md)
- [Installer sur un serveur PostgreSQL 14–19 existant](INSTALL_EXISTING.md)
- Reproduire [les comparaisons de benchmarks 3.1.0](BENCHMARKS.md#reproduce-with-bench)
