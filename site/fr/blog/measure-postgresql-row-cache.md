---
layout: doc
sidebar: false
aside: false
prev: false
next: false
lang: fr
translation_key: blog-measure-postgresql-row-cache
title: "Mesurer un cache de lignes PostgreSQL sans se tromper"
description: "Faites d'abord correspondre les contrats de résultat, isolez une dimension de charge à la fois, et reproduisez les benchmarks pg_local_cache 3.1.0 avec bench/ et benchmark_report.py."
date: "2026-09-22"
last_modified_at: "2026-12-06"
topic: performance
permalink: /fr/blog/measure-postgresql-row-cache/
---

# Mesurer un cache de lignes PostgreSQL sans se tromper {#when-a-postgresql-row-cache-helps}

Même lorsque PostgreSQL sert chaque page depuis `shared_buffers`, un `SELECT` préparé par clé primaire fixe encore des pages de tampon, vérifie la visibilité MVCC, projette les colonnes et sérialise les lignes. `pg_local_cache` reporte les lectures éligibles de lignes entières vers un worker `MGET` RESP2 authentifié, qui lit une mémoire partagée préallouée, tout en ajoutant la canonicalisation des clés, des sondes de `LWLock` de partition et une vérification CRC32C.

Savoir si ce compromis est gagnant dépend de votre contrat de requête réel.

## Faire d'abord correspondre le contrat de résultat exact {#result-contract}

Avant de comparer les chiffres :

1. **Faites correspondre les colonnes et la sérialisation** : comparer une projection SQL de 2 colonnes à une charge JSON de ligne entière sérialisée mesure des charges utiles différentes, et non le même chemin de lecture.
2. **Faites correspondre l'ordre des lots et les clés absentes** : si les appelants attendent un élément de sortie par clé d'entrée (en préservant les doublons et les trous `NULL`/`nil`), incluez `WITH ORDINALITY` ou un réalignement côté client dans la référence SQL. Consultez `examples/node-postgres/queries.mjs` pour voir comment le harnais Node aligne les deux chemins de manière identique.

## Faire varier une dimension à la fois {#workload-dimensions}

| Expérience | Paramètre fixe | Ce qu'elle isole |
|---|---|---|
| Hits répétés à chaud | Ensemble de clés, taille des données utiles, nombre de clients | Chemin de hit pur face à l'exécution SQL préparée |
| Clés froides ou absentes | Distribution Zipf/Uniform, taille du lot | Chemin de miss SPI et réutilisation des entrées négatives |
| Largeur du lot (`1`, `16`, `64`) | Nombre total de clés demandées, octets de charge utile | Réduction des allers-retours face au plafond de réponse de 66 560 o |
| Écrivains concurrents | Concurrence des lecteurs, `synchronous_commit` | Surcoût des triggers, barrières de marqueurs et taux de lectures obsolètes |
| Lignes larges (`> 16 KiB`) | Distribution des clés, nombre de connexions | Seuil de contournement de l'arène slab (`PGLC_ARENA_MAX_BLOCK`) |

Examinez les deltas de `local_cache.stats()` en parallèle du débit : un `fast_path_fallback_mapping_shape` ou un `arena_admission_rejections_total` élevé signale un décalage de schéma ou de budget, plutôt qu'un goulot réseau.

## Reproduire et publier les exécutions brutes {#shared-runner}

Pour les comparaisons multi-cœurs et épinglées face à Valkey et au SQL préparé, lancez la suite Python 3.1.0 de `bench/` :

```bash
PGLC_SERVER_CPUS=0-1 REPEATS=5 BATCHES=1 CLIENTS=256 KEY_SPACES=0,100000 \
  python3 bench/run_bench.py pinned.jsonl
```

Pour des vérifications rapides sur une seule machine avec la pile Docker Compose locale, lancez le runner Node et formatez sa sortie JSON validée par schéma :

```bash
node examples/node-postgres/benchmark.mjs > comparison.json
python3 scripts/benchmark_report.py comparison.json
```

Consignez l'identifiant de build de l'extension, la version de PostgreSQL, l'épinglage CPU, la latence de queue `p99` et le CPU serveur en même temps que le débit, et publiez les exécutions brutes JSONL/JSON plutôt qu'une seule répétition choisie. Consultez [Benchmarks (3.1.0)](../docs/BENCHMARKS.md) pour le rapport complet du banc.
