---
layout: doc
lang: es
translation_key: BENCHMARKS
title: Benchmarks de pg_local_cache 3.1.0
seo_title: "Benchmarks de pg_local_cache 3.1.0 frente a Valkey y SQL preparado"
description: Mediciones en dos VM con 10 GbE de pg_local_cache 3.1.0 (c431bcc) frente a Valkey y SQL preparado, con núcleos fijados, saturación de 16 vCPU, coste de escritura y soak de 1 hora.
section: Protocolo y rendimiento
permalink: /es/docs/BENCHMARKS.html
redirect_from:
  - /es/docs/benchmarks-go.html
  - /es/docs/benchmarks-node.html
  - /es/docs/benchmarks-go/
  - /es/docs/benchmarks-node/
last_modified_at: "2026-12-06"
---

# Benchmarks: 3.1.0 (`c431bcc`) {#pg_local_cache-benchmarks-310}

Mediciones en dos máquinas con 10 GbE que comparan `MGET` RESP2 de `pg_local_cache`, Valkey 8.1.1 y SQL de PostgreSQL preparado (`WHERE id = ANY($1)`). Estos números reflejan el banco de pruebas de dos VM, no garantías universales de producción.

<BenchmarkExplorer />

## Conclusiones clave de la compilación `c431bcc` {#what-the-final-build-runs-show}

- **Lecturas con núcleos fijados (256 clientes Go/pgx, `MGET` de 1 clave)**: Con 1 par de vCPU (2 vCPU), `pg_local_cache` alcanzó **209.696 req/s** (`1,99` vCPU del servidor), frente a **180.141 req/s** de la mejor configuración de Valkey con un núcleo (`io-threads=1`, `0,85` vCPU del servidor) y **23.200 req/s** de SQL preparado (`2,00` vCPU). Con 4 pares de vCPU, tanto `pg_local_cache` (**360.968 req/s**, `5,24` vCPU) como Valkey `io-threads=8` (**357.161 req/s**, `7,95` vCPU) alcanzaron el límite de cliente o red.
- **Lecturas `MGET` anchas sin fijar en 16 vCPU (16 y 64 claves)**: La diferencia de la mediana de rendimiento entre `pg_local_cache` y Valkey `io-threads=8` se mantuvo entre `-2,15 %` y `+1,26 %`, con rangos no solapados en las cuatro comparaciones de 64 claves (no son estadísticamente equivalentes; las ejecuciones estaban limitadas por cliente o red). Con `MGET 16` de claves aleatorias a 256 clientes frente a Valkey `io-threads=1`, `pg_local_cache` lideró con **116.130 frente a 97.489 req/s** (`+19,1 %`); con `MGET 64` de claves aleatorias a 256 clientes, `pg_local_cache` tuvo mayor latencia de cola (p99 de `43,52` frente a `40,37 ms`).
- **Coste de escritura**: las escrituras con seguimiento por triggers añadieron **3,6 %–8,2 %** (`UPDATE`) y **3,7 %–5,5 %** (`INSERT`) frente a tablas normales. Las escrituras SQL normales combinadas con `Valkey DEL` redujeron el rendimiento un **28,9 %–63,7 %**.
- **Consistencia con escrituras concurrentes**: En cargas mixtas de 30 segundos y en sondas de 120 segundos con claves `Uniform` (`82.565` lecturas/s + `108.580` escrituras/s), `pg_local_cache` registró **0 entradas obsoletas**, mientras que el cache-aside de Valkey terminó las sondas Uniform y Zipf de 120 s con **2** y **1** entradas obsoletas respectivamente. *(Advertencia: en la sonda Zipf de 120 s, el lector de `pg_local_cache` abortó por una discrepancia de equivalencia de arranque del harness, así que se registraron `0` lecturas; su análisis final de entradas obsoletas sí se ejecutó y encontró `0`.)*
- **Soak mixto de 1 hora**: **251.987.814** lecturas `MGET` (`69.997/s`, p99 `3,57 ms`) junto con **71.999.993** transacciones `UPDATE` (`20.000/s`, p99 `1,13 ms`, `0` errores). El crecimiento máximo de `RssAnon` por worker en 60 muestras fue de **44 kB**.

## Topología del banco de pruebas y metodología {#stand-and-method}

- **Hardware y SO**: dos VM en red privada, 16 vCPU cada una (2 sockets × 4 núcleos × 2 hilos, Xeon Gold 6354), 62 GiB de RAM, Debian 13 (`6.12.111+deb13-amd64`), `iperf3` a `10,4 Gbit/s`, RTT medio de ping de `0,143 ms`.
- **Configuración de base de datos y caché**: PostgreSQL 16.15 (`max_connections = 1000`, `shared_buffers = 1048576`), `pg_local_cache` `3.1.0` (`c431bcc`, `memory_budget_mb = 1024`, `workers = 8`), `100.000` filas JSON con una media de `166 bytes`. Valkey `8.1.1` ejecutó `io-threads=1` o `2N`/`8`, según se indica en cada caso.
- **Repeticiones**: las ejecuciones fijadas usaron 5 repeticiones (2 para Valkey con un hilo de I/O y un núcleo, de 20 s cada una); las lecturas con todos los núcleos usaron 3 repeticiones (20 s cada una); el coste de escritura usó 3 repeticiones (15 s cada una); las pruebas mixtas (30 s), las sondas de datos obsoletos (120 s) y el soak (3.600 s) son ejecuciones únicas.

Artefactos brutos:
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

## Reproducir con `bench/` {#reproduce-with-bench}

Los scripts de las dos VM están en [bench/README.md](https://github.com/profundium/pg_local_cache/blob/c431bcc4f69d4ecd28f1695548e121e55dfdd2fa/bench/README.md) y usan el [cliente Go/pgx](https://github.com/profundium/pg_local_cache/tree/c431bcc4f69d4ecd28f1695548e121e55dfdd2fa/examples/go-pgx/).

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

Para comprobaciones rápidas en una sola máquina con el stack de Docker Compose, ejecuta `node examples/node-postgres/benchmark.mjs` y formatea la salida con `python3 scripts/benchmark_report.py`.

## Mediciones históricas de 2.x en portátil {#historical-2x}

Las mediciones anteriores en Apple M3 Max usaron la API SQL `mget` de 2.x (eliminada en 3.0.0) en una configuración de loopback local:
- [2026-09-14 Go](benchmarks/2026-09-14-m3-max.json) · [2026-09-14 cliente](benchmarks/2026-09-14-m3-max-clients.json) · [2026-09-15 Go/RESP](benchmarks/2026-09-15-m3-max-resp.json)
