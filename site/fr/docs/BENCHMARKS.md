---
layout: doc
lang: fr
translation_key: BENCHMARKS
title: "Benchmarks et performances (3.1.0)"
seo_title: "Benchmarks pg_local_cache 3.1.0 contre Valkey et SQL préparé"
description: "Mesures sur deux VM reliées en 10 GbE pour pg_local_cache 3.1.0 (c431bcc) contre Valkey et SQL préparé : cœurs épinglés, saturation sur 16 vCPU, surcoût d'écriture et soak d'une heure."
section: Benchmarks
permalink: /fr/docs/BENCHMARKS.html
redirect_from:
  - /docs/benchmarks-go.html
  - /docs/benchmarks-node.html
  - /docs/benchmarks-go/
  - /docs/benchmarks-node/
last_modified_at: "2026-12-06"
---

# Benchmarks : 3.1.0 (`c431bcc`) {#pg_local_cache-benchmarks-310}

Mesures sur deux machines reliées en 10 GbE, comparant `MGET` RESP2 de `pg_local_cache`, Valkey 8.1.1 et du SQL PostgreSQL préparé (`WHERE id = ANY($1)`). Ces chiffres reflètent le banc de test à deux VM mesuré, et non des garanties universelles de production.

<BenchmarkExplorer />

## Points clés du build `c431bcc` {#what-the-final-build-runs-show}

- **Lectures sur 1 cœur épinglé (256 clients Go/pgx, `MGET` à 1 clé)** : sur 1 paire de vCPU (2 vCPU), `pg_local_cache` a atteint **209 696 req/s** (`1,99` vCPU serveur), contre **180 141 req/s** pour le meilleur réglage Valkey sur 1 cœur (`io-threads=1`, `0,85` vCPU serveur) et **23 200 req/s** pour le SQL préparé (`2,00` vCPU). Sur 4 paires de vCPU, `pg_local_cache` (**360 968 req/s**, `5,24` vCPU) et Valkey `io-threads=8` (**357 161 req/s**, `7,95` vCPU) atteignent tous deux le plafond du client et du réseau.
- **`MGET` large sur 16 vCPU sans épinglage (16 et 64 clés)** : la médiane du débit entre `pg_local_cache` et Valkey `io-threads=8` est restée dans l'intervalle `-2,15 %` à `+1,26 %`, avec des plages non chevauchantes sur les quatre comparaisons à 64 clés (ce n'est pas une équivalence statistique ; les exécutions étaient limitées par le client et le réseau). Sur `MGET 16` clés aléatoires avec 256 clients, face à Valkey `io-threads=1`, `pg_local_cache` a mené **116 130 contre 97 489 req/s** (`+19,1 %`) ; sur `MGET 64` clés aléatoires avec 256 clients, `pg_local_cache` a eu une latence de queue plus élevée (p99 de `43,52` contre `40,37 ms`).
- **Surcoût d'écriture** : les écritures suivies par triggers ont ajouté **3,6 % à 8,2 %** (`UPDATE`) et **3,7 % à 5,5 %** (`INSERT`) par rapport aux tables ordinaires. Les écritures SQL simples couplées à `Valkey DEL` ont fait chuter le débit de **28,9 % à 63,7 %**.
- **Cohérence sous écritures concurrentes** : lors de charges mixtes de 30 secondes et de sondes d'obsolescence de 120 secondes en Uniform (`82 565` lectures/s + `108 580` écritures/s), `pg_local_cache` n'a enregistré **aucune entrée obsolète**, alors que le cache-aside Valkey a terminé les sondes Uniform et Zipf de 120 secondes avec **2** et **1** entrées obsolètes. *(Réserve : pendant la sonde Zipf de 120 secondes, le lecteur `pg_local_cache` a été interrompu par une incohérence de vérification d'équivalence au démarrage du banc, de sorte que `0` lecture a été enregistrée ; son analyse finale d'obsolescence a tout de même été exécutée et n'a trouvé `0` entrée obsolète.)*
- **Soak mixte d'une heure** : **251 987 814** lectures `MGET` (`69 997/s`, p99 `3,57 ms`) en parallèle de **71 999 993** transactions `UPDATE` (`20 000/s`, p99 `1,13 ms`, `0` erreur). La croissance maximale de `RssAnon` par worker sur 60 échantillons a été de **44 kB**.

## Topologie du banc et méthodologie {#stand-and-method}

- **Matériel et OS** : deux VM sur réseau privé, 16 vCPU chacune (2 sockets × 4 cœurs × 2 threads, Xeon Gold 6354), 62 GiB de RAM, Debian 13 (`6.12.111+deb13-amd64`), `iperf3` `10,4 Gbit/s`, RTT ping moyen de `0,143 ms`.
- **Configuration base et cache** : PostgreSQL 16.15 (`max_connections = 1000`, `shared_buffers = 1048576`), `pg_local_cache` `3.1.0` (`c431bcc`, `memory_budget_mb = 1024`, `workers = 8`), `100 000` lignes JSON d'une moyenne de `166 octets`. Valkey `8.1.1` a tourné avec `io-threads=1` ou `2N`/`8` selon l'étiquette.
- **Répétitions** : les exécutions épinglées ont utilisé 5 répétitions (2 répétitions pour Valkey sur 1 cœur `io-threads=1`, 20 s chacune) ; les lectures sur tous les cœurs ont utilisé 3 répétitions (20 s chacune) ; le surcoût d'écriture a utilisé 3 répétitions (15 s chacune) ; les charges mixtes (30 s), les sondes d'obsolescence (120 s) et le soak (3 600 s) sont des exécutions uniques.

Artefacts bruts :
[env.txt](benchmarks/3.1.0/env.txt) ·
[stand.txt](benchmarks/3.1.0/stand.txt) ·
[read-per-core.jsonl](benchmarks/3.1.0/read-per-core.jsonl) ·
[read-per-core-valkey-io-threads-1.jsonl](benchmarks/3.1.0/read-per-core-valkey-io-threads-1.jsonl) ·
[read-8-cores.jsonl](benchmarks/3.1.0/read-8-cores.jsonl) ·
[read-8-cores-valkey-io-threads-1.jsonl](benchmarks/3.1.0/read-8-cores-valkey-io-threads-1.jsonl) ·
[write-overhead.jsonl](benchmarks/3.1.0/write-overhead.jsonl) ·
[mixed.jsonl](benchmarks/3.1.0/mixed.jsonl) ·
[stale-probes-120s.jsonl](benchmarks/3.1.0/stale-probes-120s.jsonl) ·
[soak-1h.jsonl](benchmarks/3.1.0/soak-1h.jsonl)

## Reproduire avec `bench/` {#reproduce-with-bench}

Les scripts à deux VM se trouvent dans [bench/README.md](https://github.com/profundium/pg_local_cache/blob/c431bcc4f69d4ecd28f1695548e121e55dfdd2fa/bench/README.md) et pilotent le [client Go/pgx](https://github.com/profundium/pg_local_cache/tree/c431bcc4f69d4ecd28f1695548e121e55dfdd2fa/examples/go-pgx/).

```bash
# Pinned 1-vCPU-pair comparison (256 clients, 1-key MGET, 5 repeats)
PGLC_SERVER_CPUS=0-1 REPEATS=5 BATCHES=1 CLIENTS=256 KEY_SPACES=0,100000 \
  python3 bench/run_bench.py pinned.jsonl

# Full 16-vCPU read matrix (1/16/64 keys, 16/64/256 clients, 3 repeats)
python3 bench/run_bench.py reads.jsonl

# Write overhead and 30s mixed read/write runs
REPEATS=3 WRITE_SECONDS=15 WRITE_CLIENTS=32,64 python3 bench/write_bench.py writes.jsonl
REPEATS=1 MIXED_SECONDS=30 MIXED_RATES=none,10000,30000,unlimited MIXED_KEY_DISTS=uniform,zipf \
  python3 bench/write_bench.py mixed.jsonl
```

Pour les benchmarks de fumée sur une seule machine avec Docker Compose, exécutez `node examples/node-postgres/benchmark.mjs` puis formatez la sortie avec `python3 scripts/benchmark_report.py`.

## Mesures historiques du portable 2.x {#historical-2x}

Les mesures antérieures sur Apple M3 Max utilisaient l'API SQL `mget` 2.x dépréciée (supprimée en 3.0.0), sur une configuration locale en loopback :
- [2026-09-14 Go](benchmarks/2026-09-14-m3-max.json) · [2026-09-14 client](benchmarks/2026-09-14-m3-max-clients.json) · [2026-09-15 Go/RESP](benchmarks/2026-09-15-m3-max-resp.json)
