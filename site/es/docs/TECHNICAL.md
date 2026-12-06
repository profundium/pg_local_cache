---
layout: doc
lang: es
translation_key: TECHNICAL
title: Referencia técnica
seo_title: Referencia técnica de pg_local_cache — arquitectura, GUCs, API SQL y RESP
description: Arquitectura interna, tipos de clave primaria admitidos, arena slab particionada de 64 KiB, barreras previas al commit, fallos bloqueados aplazados, los 30 GUCs y métricas SQL.
section: Arquitectura y consistencia
permalink: /es/docs/TECHNICAL.html
last_modified_at: "2026-12-06"
---

# Referencia técnica {#pg_local_cache-technical-reference}

Límites internos, dimensionado de la memoria compartida, funciones SQL, comandos RESP2 y GUCs de configuración de `pg_local_cache` 3.1.0. Los pasos de configuración están en [Instalación en PostgreSQL 14–18](INSTALL_EXISTING.md).

## Tablas y claves admitidas {#supported-tables-and-keys}

`local_cache.attach_table(regclass, p_writable boolean DEFAULT false, p_namespace text DEFAULT NULL)` acepta **tablas heap ordinarias permanentes** (`relkind = 'r'`, `relpersistence = 'p'`) con una clave primaria `NOT NULL` válida (hasta `128` tablas asignadas por base de datos).

- **Clases de tabla no admitidas**: tablas particionadas, tablas heredadas, tablas con seguridad a nivel de fila (`relrowsecurity`), tablas temporales, sin registro (unlogged), foráneas y tablas propiedad de una extensión.
- **Restricción de nombres**: los nombres de base de datos, esquema y tabla no pueden contener `.` ni `:`.
- **Tipos de clave primaria**: `smallint` (`int2`), `integer` (`int4`), `bigint` (`int8`), `text`, `varchar`, `char` (`bpchar`) con collations deterministas, y `uuid`; clave simple o compuesta de hasta **16 columnas** con clases de operadores btree por defecto.

Tras modificar columnas o claves primarias asignadas mediante DDL, ejecuta `SELECT local_cache.reconcile_table('public.items'::regclass);` o `local_cache.reconcile_all()`.

## Ruta de lectura y fallos bloqueados aplazados {#read-path-and-safe-fallback}

<ReadWriteTraceDiagram />

1. **Canonicalización de claves**: cada clave de RESP `MGET` (`CRUD:<db>.<schema>.<table>:<json pk>`) se valida y canonicaliza antes de la búsqueda.
2. **Ruta rápida de clave única sin asignaciones**: las búsquedas `MGET` de una sola clave sobre una clave primaria de 1 columna `int2`, `int4`, `int8`, `text` o `varchar` sin límite recorren el JSON directamente (`pglc_key_scan_json_single`) y serializan las respuestas RESP sin asignación de heap por solicitud (`text` requiere una base de datos `UTF8`). Las solicitudes con varias claves, las claves compuestas, UUID o varchar acotado, y los estados de caché no rápidos usan la ruta general.
3. **Fallos SPI con singleflight**: los fallos de caché toman un arrendamiento de carga acotado por clave (`singleflight_wait_ms`, por defecto `25 ms`), consultan PostgreSQL mediante SPI en una transacción corta e independiente bajo `pg_local_cache.role`, y publican en memoria compartida solo si la generación de la barrera de lectura sigue coincidiendo.

### Fallos aplazados cuando `AccessShareLock` está ocupado {#deferred-misses-and-lock-deadlines}

Antes de entrar en SPI por un fallo, el worker solicita `AccessShareLock` sobre la tabla de origen con `dontWait`. Si otro backend mantiene un bloqueo en conflicto (por ejemplo, `ALTER TABLE` o `LOCK TABLE`), el worker libera su reserva de carga, aborta su transacción corta y mueve la solicitud a una cola de fallos aplazados por worker, en lugar de bloquear a otros clientes del mismo event loop:

- Capacidad: hasta `pg_local_cache.max_deferred_misses` solicitudes por worker (por defecto `8`, rango `1`–`64`), limitadas a **512 KiB** de bytes de entrada retenidos por worker y a una solicitud aplazada por cliente. Si la cola se desborda, responde `-ERR busy: relation locked, retry`.
- Plazos: el tiempo en cola cuenta contra el plazo `statement_timeout_ms` de la solicitud; si expira, responde `-ERR MGET deadline exceeded`.
- Alcance: solo se aplaza el `AccessShareLock` inicial de la relación. Los bloqueos de catálogo posteriores o las escrituras concurrentes en conflicto durante SPI siguen acotados por `lock_timeout_ms` y `statement_timeout_ms`.

## Coherencia transaccional {#transaction-consistency}

Consulta [Invalidación de caché con barreras de commit](cache-invalidation.md) para ver el recorrido completo de escritura y rollback. Las tablas asignadas reciben tres triggers `ALWAYS` (`_statement_guard`, `_row_invalidate`, `_truncate_invalidate`) y dos triggers de eventos de base de datos (`_ddl_invalidate`, `_sql_drop_invalidate`). Los marcadores de claves modificadas previos al commit impiden que los llenados concurrentes publiquen instantáneas obsoletas; un `ROLLBACK` anterior al pre-commit descarta las claves modificadas locales de la transacción sin tocar las entradas calientes de la caché.

## Disposición de memoria compartida y GUCs {#shared-memory-and-configuration}

<SlabArenaDiagram />

Al arrancar el postmaster, `pg_local_cache` preasigna todos los descriptores, buckets hash, marcadores de claves modificadas y estructuras de worker y cliente dentro de `pg_local_cache.memory_budget_mb` (por defecto `384` MiB). Los fallos de admisión y las expulsiones nunca asignan memoria más allá de ese presupuesto; las filas sin caché recurren a PostgreSQL.

- **Descriptores frente a bytes de arena**: `cache_entries` (por defecto `262144`) limita las estructuras descriptoras (`<= 128 B` cada una), reservando al menos la mitad de `memory_budget_mb` para páginas slab de 64 KiB (clases de bloque de `256 B` a `16 KiB`). Los aciertos negativos guardan solo claves.
- **División por tamaño de payload**: las filas cuyo JSON serializado cabe en **16 KiB** (`PGLC_ARENA_MAX_BLOCK`) pueden vivir en la arena slab; las filas entre `16 KiB` y **65.536 bytes** (`PGLC_RESPONSE_VALUE_MAX`) omiten la caché compartida y se transmiten directamente desde PostgreSQL por RESP.
- **Particionado**: `lock_partitions` (por defecto `64`, potencia de dos de `16` a `256`) divide los bloqueos, los índices de direccionamiento abierto (`PGLC_INDEX_MAX_PROBES = 64`), los marcadores de claves modificadas y las arenas. Los presupuestos pequeños reducen las particiones hacia 32 descriptores por partición, con un mínimo de 16 particiones.
- **Dimensionado automático de marcadores (`-1`)**: `min(16384, max(1024, floor(cache_entries / 4)))` entradas y `min(16, max(1, floor(memory_budget_mb / 25)))` MiB de memoria de claves de marcadores.

### Ajustes de configuración (GUCs)

Todos los ajustes salvo `pg_local_cache.enabled` (`SIGHUP`) son `PGC_POSTMASTER` y requieren reiniciar PostgreSQL.

| Ajuste | Valor predeterminado | Rango válido | Ámbito |
|---|---|---|---|
| `pg_local_cache.enabled` | `on` | `on` / `off` | Interruptor de emergencia por `SIGHUP` |
| `pg_local_cache.port` | `6380` | `0`–`65535` (`0` = solo diagnósticos y pruebas) | Reinicio |
| `pg_local_cache.bind_address` | `127.0.0.1` | Dirección IPv4 | Reinicio |
| `pg_local_cache.database` | `postgres` | Nombre de la base de datos de destino | Reinicio |
| `pg_local_cache.role` | `local_cache_worker` | Rol `LOGIN` sin superusuario | Reinicio |
| `pg_local_cache.allow_superuser` | `off` | `on` / `off` (solo desarrollo) | Reinicio |
| `pg_local_cache.auth_token_file` | vacío | Archivo de token con modo `0400` / `0600` | Reinicio |
| `pg_local_cache.auth_token` | vacío | Token en línea (solo desarrollo) | Reinicio |
| `pg_local_cache.allow_plaintext_network` | `off` | `on` / `off` (fuera de loopback requiere un token de >= 32 B) | Reinicio |
| `pg_local_cache.tls` | `off` | `on` / `off` (requiere OpenSSL) | Reinicio |
| `pg_local_cache.tls_cert_file` | vacío | Certificado PEM del servidor | Reinicio |
| `pg_local_cache.tls_key_file` | vacío | Clave privada PEM del servidor (`0600` / `0640`) | Reinicio |
| `pg_local_cache.tls_ca_file` | vacío | CA PEM de cliente (activa mTLS) | Reinicio |
| `pg_local_cache.tls_min_protocol_version` | `TLSv1.2` | `TLSv1.2` / `TLSv1.3` | Reinicio |
| `pg_local_cache.workers` | `4` | `1`–`32` | Reinicio |
| `pg_local_cache.max_clients` | `256` | `1`–`4096` (`<= workers * max_clients_per_worker`) | Reinicio |
| `pg_local_cache.max_clients_per_worker` | `64` | `1`–`4096` | Reinicio |
| `pg_local_cache.max_pipeline_commands` | `256` | `1`–`4096` | Reinicio |
| `pg_local_cache.memory_budget_mb` | `384` | `64`–`8192` MiB | Reinicio |
| `pg_local_cache.cache_entries` | `262144` | `128`–`16777216` descriptores | Reinicio |
| `pg_local_cache.lock_partitions` | `64` | Potencia de dos, `16`–`256` | Reinicio |
| `pg_local_cache.relation_states` | `1024` | `128`–`8192` | Reinicio |
| `pg_local_cache.dirty_marker_entries` | `-1` | `-1` (automático) o `128`–`1048576` | Reinicio |
| `pg_local_cache.dirty_marker_memory_mb` | `-1` | `-1` (automático) o `1`–`1024` MiB | Reinicio |
| `pg_local_cache.max_dirty_keys` | `4096` | `128`–`16384` por transacción de escritura | Reinicio |
| `pg_local_cache.idle_timeout_ms` | `300000` | `1000`–`86400000` ms | Reinicio |
| `pg_local_cache.statement_timeout_ms` | `2000` | `100`–`60000` ms | Reinicio |
| `pg_local_cache.lock_timeout_ms` | `250` | `10`–`60000` ms | Reinicio |
| `pg_local_cache.singleflight_wait_ms` | `25` | `0`–`1000` ms | Reinicio |
| `pg_local_cache.max_deferred_misses` | `8` | `1`–`64` por worker | Reinicio |

Cada worker aplica un `RLIMIT_NOFILE` blando `>= min(max_clients, max_clients_per_worker) + 33`; aumenta los límites `LimitNOFILE` o `nofile` del contenedor antes de escalar los slots de cliente.

## Superficie de comandos RESP2 {#optional-resp2-endpoint}

- **Formato de clave**: `CRUD:<db>.<schema>.<table>:<json pk>`
- **Comandos de datos**: `MGET` (1–1.024 claves; 65.536 B de solicitud máxima; 66.560 B de respuesta máxima), `SET` y `DEL` (los comandos de escritura requieren `p_writable => true` en `attach_table` y ejecutan `INSERT`/`DELETE` vía SPI).
- **Control y diagnóstico**: `AUTH [username] <token>` (5 fallos consecutivos cierran la conexión), `INVALIDATE <scope>` (`CRUD`, `CRUD:<db>`, `CRUD:<db>.<schema>.<table>` o una clave única), `STAT` / `STATS`, `PING`, `ECHO`, `HELLO 2`, `INFO`, `QUIT`, `CLIENT SETINFO|SETNAME|GETNAME|ID`, `COMMAND`, `SELECT 0`.

## Modelo de seguridad {#security-model}

- El TLS de RESP se configura únicamente mediante `pg_local_cache.tls_*`, independiente de `ssl_*` de PostgreSQL.
- El texto claro fuera de loopback requiere `allow_plaintext_network = on` explícito y un token de `>= 32` bytes.
- Todos los clientes RESP comparten un único rol de PostgreSQL configurado en `pg_local_cache.role` (`NOSUPERUSER` se aplica salvo que `allow_superuser = on`); el RBAC de PostgreSQL por cliente no se evalúa en las conexiones RESP.

## Interruptor de emergencia de la caché {#cache-kill-switch}

Al definir `pg_local_cache.enabled = off` y recargar con `pg_ctl reload` o `SELECT pg_reload_conf()`, las lecturas de caché compartida se desactivan de forma asíncrona en los límites entre comandos RESP. `MGET` recurre a PostgreSQL; `SET` y `DEL` siguen escribiendo mediante SQL. Al volver a activarlo se incrementa la época global de la caché antes de que los workers vuelvan a servir filas en caché.

## API SQL, métricas y estado {#health-and-monitoring}

Todas las funciones viven en el esquema `local_cache` con `REVOKE ALL ... FROM PUBLIC`:

- `local_cache.attach_table(regclass, p_writable boolean DEFAULT false, p_namespace text DEFAULT NULL) -> jsonb`
- `local_cache.detach_table(regclass) -> boolean`
- `local_cache.reconcile_table(regclass) -> jsonb`, `local_cache.reconcile_all() -> integer`
- `local_cache.invalidate(namespace text) -> bigint`
- `local_cache.health() -> jsonb`: informa de `ready`, `workers_running`, `workers_configured`, `cache_enabled` y la convergencia de las asignaciones.
- `local_cache.stats() -> jsonb` y `local_cache.metrics() -> TABLE (...)` (40 columnas `bigint` tipadas).

Campos clave de telemetría 3.1.0 en `stats()` / `metrics()` / RESP `STAT`:

| Grupo | Campos |
|---|---|
| Ruta rápida y aciertos | `cache_hits`, `cache_misses`, `negative_hits`, `fast_path_hits`, `fast_path_fallbacks`, `fast_path_fallback_key_form`, `fast_path_fallback_mapping_shape`, `fast_path_fallback_multi_key`, `fast_path_fallback_cache_state` |
| Arena slab y presupuesto | `cache_memory_capacity_bytes`, `cache_memory_used_bytes`, `cache_fragmentation_bytes`, `arena_admission_rejections_total` |
| Marcadores dirty y barreras | `dirty_marker_capacity`, `dirty_marker_entries`, `dirty_marker_highwater`, `dirty_marker_fallbacks_total`, `dirty_marker_entries_effective`, `dirty_marker_memory_mb_effective`, `dirty_marker_memory_capacity_bytes`, `dirty_key_limit_fallbacks` |
| Workers y TLS | `lock_partitions`, `max_clients_per_worker`, `client_slots`, `tls_handshakes_total`, `tls_handshake_failures_total` |
| `STAT` RESP local del worker | `deferred_misses_total`, `deferred_misses_current`, `deferred_timeouts_total`, `deferred_rejections_total` |
