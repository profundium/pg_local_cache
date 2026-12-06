---
layout: doc
sidebar: false
aside: false
prev: false
next: false
lang: es
translation_key: blog-measure-postgresql-row-cache
title: "Medir una caché de filas de PostgreSQL sin engañarse"
description: Haz coincidir primero el contrato de resultados, aísla una dimensión de la carga cada vez y reproduce los benchmarks de pg_local_cache 3.1.0 con bench/ y benchmark_report.py.
permalink: /es/blog/measure-postgresql-row-cache/
date: "2026-09-22"
last_modified_at: "2026-12-06"
topic: performance
---

# Medir una caché de filas de PostgreSQL sin engañarse {#when-a-postgresql-row-cache-helps}

Aunque PostgreSQL sirva cada página desde `shared_buffers`, un `SELECT` preparado por clave primaria sigue fijando páginas del buffer, comprobando la visibilidad MVCC, proyectando columnas y serializando filas. `pg_local_cache` traslada las lecturas elegibles de filas completas a un worker `MGET` de RESP2 autenticado que lee memoria compartida preasignada, y añade canonicalización de claves, sondeos de `LWLock` de partición y verificación CRC32C.

Si ese intercambio sale ganando depende de tu contrato real de solicitud.

## Haz coincidir primero el contrato exacto del resultado {#result-contract}

Antes de comparar números:

1. **Haz coincidir columnas y serialización**: comparar una proyección SQL de 2 columnas con un payload JSON de fila completa serializada mide payloads distintos, no la misma ruta de lectura.
2. **Haz coincidir el orden de los lotes y las claves ausentes**: si quien llama espera un elemento de salida por cada clave de entrada (conservando duplicados y huecos `NULL`/`nil`), incluye `WITH ORDINALITY` o la realineación en el cliente en la línea base SQL. Consulta `examples/node-postgres/queries.mjs` para ver cómo el arnés de Node alinea ambas rutas de forma idéntica.

## Varía una dimensión cada vez {#workload-dimensions}

| Experimento | Qué mantener fijo | Qué aísla |
|---|---|---|
| Aciertos repetidos en caliente | Conjunto de claves, tamaño del payload, número de clientes | Ruta pura de acierto frente a ejecución SQL preparada |
| Claves frías o ausentes | Distribución Zipf/Uniform, tamaño del lote | Ruta de fallo SPI y reutilización de entradas negativas |
| Anchura del lote (`1`, `16`, `64`) | Total de claves solicitadas, bytes del payload | Reducción de viajes de ida y vuelta frente al tope de respuesta de 66.560 B |
| Escritores concurrentes | Concurrencia de lectores, `synchronous_commit` | Coste de triggers, barreras de marcadores y tasa de lecturas obsoletas |
| Filas anchas (`> 16 KiB`) | Distribución de claves, número de conexiones | Umbral de omisión de la arena slab (`PGLC_ARENA_MAX_BLOCK`) |

Inspecciona los deltas de `local_cache.stats()` junto al rendimiento: un `fast_path_fallback_mapping_shape` o un `arena_admission_rejections_total` altos apuntan a desajustes de esquema o de presupuesto, no a cuellos de botella de red.

## Reproduce y reporta las ejecuciones brutas {#shared-runner}

Para comparaciones multinúcleo y con núcleos fijados frente a Valkey y SQL preparado, ejecuta la suite de Python 3.1.0 de `bench/`:

```bash
PGLC_SERVER_CPUS=0-1 REPEATS=5 BATCHES=1 CLIENTS=256 KEY_SPACES=0,100000 \
  python3 bench/run_bench.py pinned.jsonl
```

Para comprobaciones rápidas en una sola máquina con el stack local de Docker Compose, ejecuta el runner de Node y formatea su salida JSON validada por esquema:

```bash
node examples/node-postgres/benchmark.mjs > comparison.json
python3 scripts/benchmark_report.py comparison.json
```

Registra el ID de compilación de la extensión, la versión de PostgreSQL, la fijación de CPU, la latencia de cola `p99` y la CPU del servidor junto al rendimiento, y publica los JSONL o JSON brutos en lugar de una única repetición escogida. Consulta [Benchmarks (3.1.0)](../docs/BENCHMARKS.md) para el informe completo del banco de pruebas.
