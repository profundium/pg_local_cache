---
layout: doc
lang: es
translation_key: postgresql-caching
title: Rutas de caché de PostgreSQL comparadas
seo_title: "Caché de PostgreSQL: shared_buffers, Redis y pg_local_cache"
description: Sigue una búsqueda por clave primaria y una actualización concurrente a través de shared_buffers, cache-aside con Redis, vistas materializadas y pg_local_cache para ver dónde gana y dónde pierde cada opción.
section: Arquitectura y consistencia
permalink: /es/docs/postgresql-caching.html
last_modified_at: "2026-12-06"
---

# Rutas de caché de PostgreSQL comparadas {#postgresql-caching-decision-guide}

Cada opción de caché en la pila de PostgreSQL evita un trabajo distinto e introduce un modo de fallo distinto. En lugar de comparar nombres de producto, sigue **una búsqueda repetida por clave primaria** (`id = 42`) y **una `UPDATE` concurrente** a través de cada capa.

## Dónde está realmente el trabajo {#start-with-the-work-you-repeat}

| Capa | Trabajo evitado en un acierto | Trabajo que queda en un acierto | Quién gestiona la invalidación |
|---|---|---|---|
| `shared_buffers` + caché de página del SO | E/S de disco o NVMe | Ejecución SQL, comprobaciones de visibilidad MVCC, proyección de tuplas, serialización JSON | Gestor de buffers de PostgreSQL (siempre actualizado) |
| `SELECT ... WHERE id = ANY($1)` preparado | Parseo SQL y planificación de la consulta | Nodo del ejecutor, comprobaciones de snapshot MVCC, serialización en el protocolo | PostgreSQL (siempre actualizado) |
| Vista materializada | Joins y agregaciones costosos | Escaneo de índice o heap de la tabla materializada | `REFRESH MATERIALIZED VIEW` manual |
| Redis / Valkey externo cache-aside | Toda la CPU de lectura de PostgreSQL | Deserialización gestionada por la aplicación, salto de red, `DEL` en la escritura | Código de la aplicación (más un fallback por TTL) |
| `pg_local_cache` (`RESP2 MGET`) | Parser y planificador SQL, comprobaciones MVCC, serialización `row_to_json` | Búsqueda con `LWLock` de partición, comprobación CRC32C, framing RESP sobre loopback o TLS | Triggers de la extensión y barreras pre-commit con `RegisterXactCallback` |

## Sigue una búsqueda contra `shared_buffers` {#row-cache-vs-shared-buffers}

PostgreSQL no cachea resultados de `SELECT`. Aunque cada página de heap e índice de `public.items` esté caliente en `shared_buffers`, una consulta SQL preparada (`SELECT row_to_json(i) FROM items i WHERE id = $1`) sigue fijando páginas del buffer, comprobando la visibilidad MVCC (`xmax`, `xmin`, estado de confirmación de la transacción), extrayendo columnas y serializando JSON en cada solicitud.

En un único núcleo físico fijado del servidor (2 vCPU, 256 clientes, clave caliente), esos pasos SQL por solicitud limitaron el SQL preparado a **23.200 req/s**, mientras que un acierto `MGET` de una sola clave en `pg_local_cache`, sin asignaciones, alcanzó **209.696 req/s** desde el mismo host PostgreSQL ([benchmarks 3.1.0](BENCHMARKS.md)).

El compromiso está en el alcance:
- `shared_buffers` sirve **cada** consulta SQL, join, proyección y snapshot `REPEATABLE READ`.
- `pg_local_cache` cachea **solo filas completas por clave primaria** mediante RESP2 `MGET`. Las sentencias `SELECT` normales nunca la consultan.

## Sigue una actualización concurrente frente a Redis cache-aside {#redis-cache-aside}

Supón que `items.id = 42` tiene `revision = 0`. Un lector falla en Redis, consulta Postgres (`revision = 0`) y se pausa antes de llamar a `SET`. Mientras tanto, un escritor actualiza Postgres a `revision = 1`, confirma y ejecuta `DEL items:42` en Redis. Cuando el lector pausado continúa y ejecuta `SET`, Redis almacena `revision = 0` obsoleta hasta que expira el TTL. Con actualizaciones concurrentes intensas (tasa `unlimited` sobre 60k claves Uniform), aparecieron de forma consistente **1–2** entradas centinela obsoletas en nuestras sondas de 120 segundos con Valkey.

Además, añadir `DEL` dentro o después de cada transacción de escritura supone un viaje de red extra para el escritor: `UPDATE + Valkey DEL` redujo el rendimiento de escritura un **28,9 %–63,7 %** frente a escrituras PostgreSQL normales, mientras que el seguimiento con triggers de `pg_local_cache` lo redujo un **3,6 %–8,2 %**.

Consulta [Invalidación de caché con barreras de commit](cache-invalidation.md) para ver cómo `pg_local_cache` bloquea los llenados obsoletos mediante marcadores de claves modificadas previos al commit.

## Elige la capa más simple que encaje {#decision-criteria}

- **Mantén PostgreSQL normal con `shared_buffers`** cuando la latencia SQL ya cumpla tu presupuesto, o cuando las consultas dependan de joins, filtros `WHERE`, agregados, proyecciones de columnas, RLS, tablas particionadas o `SELECT ... FOR UPDATE`.
- **Usa Redis o Valkey** cuando necesites claves efímeras con expiración por TTL, sorted sets, contadores, streams, pub/sub, caché entre bases de datos, o lecturas que deban escalar de forma independiente en nodos de caché separados.
- **Usa `pg_local_cache`** cuando PostgreSQL siga siendo la única base de datos de referencia, las cargas lean filas completas por clave primaria de forma intensiva y los llenados obsoletos de cache-aside con escrituras concurrentes sean inaceptables.
