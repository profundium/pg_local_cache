---
layout: doc
lang: es
translation_key: UPGRADING
title: Actualiza pg_local_cache a 3.1.0
seo_title: "Actualiza pg_local_cache a 3.1.0"
description: Actualiza pg_local_cache desde 3.0.0 o 2.x a la versión 3.1.0, revisa los nuevos ajustes de arena slab y workers, y verifica los workers tras reiniciar.
section: Primeros pasos
permalink: /es/docs/UPGRADING.html
last_modified_at: "2026-12-06"
---

# Actualiza a pg_local_cache 3.1.0 {#upgrade-pg_local_cache-from-2x-to-310}

La versión 3.1.0 sustituye las ranuras de ancho fijo por una arena slab de 64 KiB, particiona los bloqueos de caché, añade una ruta rápida de acierto de clave única sin asignaciones y aplaza, por worker, los fallos bloqueados por bloqueos de relación.

## Actualiza desde 3.0.0 {#upgrade-from-300}

La migración SQL `3.0.0--3.1.0` no hace nada: las tablas de catálogo, las asignaciones y los triggers no cambian. Como cambian la biblioteca compartida y la disposición de la memoria compartida, debes instalar el binario 3.1.0 y reiniciar PostgreSQL.

1. Instala el paquete 3.1.0 o compílalo desde el código fuente para tu versión principal de PostgreSQL.
2. Revisa tu `postgresql.conf` frente a los ajustes actualizados de 3.1.0 indicados abajo. Si aumentas `max_clients` o `max_clients_per_worker`, verifica que el `RLIMIT_NOFILE` del proceso PostgreSQL cumpla `min(max_clients, max_clients_per_worker) + 33`.
3. Reinicia PostgreSQL para que el postmaster cargue la nueva biblioteca compartida.
4. Conéctate como superusuario a cada base de datos donde esté instalada la extensión y registra el cambio de versión:

   ```sql
   ALTER EXTENSION pg_local_cache UPDATE;
   ```

5. Confirma que la biblioteca en ejecución y los workers coinciden:

   ```sql
   SELECT current_setting('pg_local_cache.binary_version');
   SELECT local_cache.health();
   ```

   `binary_version` debe devolver `3.1.0`, y `health()` debe mostrar `workers_running = workers_configured`.

### Ajustes cambiados o añadidos en 3.1.0 {#setting-changes}

Ningún ajuste de 3.0.0 se eliminó ni se renombró; todos los ajustes siguientes surten efecto tras reiniciar.

| Ajuste | Valor predeterminado | Comportamiento en 3.1.0 |
|---|---|---|
| `pg_local_cache.cache_entries` | `262144` | Límite de descriptores (`128`–`16777216`), dimensionado para dejar al menos la mitad de `memory_budget_mb` para páginas de arena. El número real de filas depende del tamaño del payload. |
| `pg_local_cache.lock_partitions` | `64` | Potencia de dos (`16`–`256`). Las cachés pequeñas reducen las particiones hacia 32 descriptores por partición, con un mínimo de 16 particiones. |
| `pg_local_cache.dirty_marker_entries` | `-1` (automático) | Fórmula automática: `min(16384, max(1024, floor(cache_entries / 4)))`; explícito `128`–`1048576`. |
| `pg_local_cache.dirty_marker_memory_mb` | `-1` (automático) | Fórmula automática: `min(16, max(1, floor(memory_budget_mb / 25)))` MiB; explícito `1`–`1024` MiB. |
| `pg_local_cache.max_clients_per_worker` | `64` | Rango ampliado a `1`–`4096`; `max_clients` no debe superar `workers × max_clients_per_worker`. |
| `pg_local_cache.max_deferred_misses` | `8` | Nuevo. Cola acotada por worker (`1`–`64`, tope de búfer de 512 KiB) para los fallos bloqueados por `AccessShareLock`. |

Los nuevos contadores de telemetría de `local_cache.stats()`, `local_cache.metrics()` y RESP `STAT` se documentan en [Métricas y estado](TECHNICAL.md#health-and-monitoring).

## Actualiza desde 2.x {#upgrade-from-2x}

La versión 3.0.0 eliminó `local_cache.mget(regclass, anyarray)` y cambió las columnas de retorno de `local_cache.metrics()`. Antes de actualizar un clúster 2.x:

1. Cambia las lecturas de la aplicación de SQL `local_cache.mget(...)` a [`MGET` RESP2 autenticado](resp.md) con un rol worker sin superusuario.
2. Para listeners fuera de loopback, configura `pg_local_cache.tls = on` con certificados (o define `pg_local_cache.allow_plaintext_network = on` explícitamente en una red privada de confianza). Los workers no se enlazan a texto claro fuera de loopback sin ello.
3. Elimina o actualiza las vistas o funciones de usuario que dependan directamente de `local_cache.metrics()` (la migración `2.x--3.0.0` evita `CASCADE`).
4. Instala 3.1.0, reinicia PostgreSQL y ejecuta `ALTER EXTENSION pg_local_cache UPDATE;`: PostgreSQL encadena automáticamente `2.0.x -> 3.0.0 -> 3.1.0`.

## Revierte a 2.0.4 {#rollback-to-204}

No hay script SQL de downgrade. Para volver a 2.0.4: guarda la lista de tablas de `local_cache.mapping` y sus permisos, reinstala el binario 2.0.4, reinicia PostgreSQL, desasocia todas las tablas y vuelve a crear la extensión:

```sql
SELECT local_cache.detach_table('public.items'::regclass);
DROP EXTENSION pg_local_cache;
CREATE EXTENSION pg_local_cache VERSION '2.0.4';
SELECT local_cache.attach_table('public.items'::regclass);
```

## Ruta de búsqueda de la biblioteca {#library-lookup-path}

`pg_local_cache.control` especifica `module_pathname = 'pg_local_cache'` sin ruta, que se resuelve mediante `dynamic_library_path` (por defecto `$libdir`). Si tu servidor sobrescribe `dynamic_library_path`, asegúrate de que incluya el directorio que contiene `pg_local_cache.so`.

Documentación archivada de 2.x: [v2.0.4/docs](https://github.com/profundium/pg_local_cache/tree/v2.0.4/docs).
