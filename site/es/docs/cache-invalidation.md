---
layout: doc
lang: es
translation_key: cache-invalidation
title: Invalidación de caché con barreras de commit
seo_title: "Invalidación de caché en PostgreSQL: commit y rollback | pg_local_cache"
description: Cómo los triggers de las tablas asociadas, las claves modificadas locales de la transacción y RegisterXactCallback evitan llenados RESP obsoletos tras commits y rollbacks.
section: Arquitectura y consistencia
permalink: /es/docs/cache-invalidation.html
last_modified_at: "2026-12-06"
---

# Invalidación de caché con barreras de commit {#transaction-aware-cache-invalidation-in-postgresql}

Los sistemas cache-aside externos sufren una carrera conocida: el lector A falla en la caché y carga la revisión `0` desde Postgres, luego se pausa; el escritor B confirma la revisión `1` y borra la clave de caché; cuando el lector A despierta, escribe la revisión `0` en el hueco vacío.

`pg_local_cache` evita esa carrera dentro de PostgreSQL mediante triggers propios de la extensión y un callback de transacción previo al commit (`RegisterXactCallback`).

<ReadWriteTraceDiagram />

## Cómo funciona la barrera en commit y rollback {#how-the-fence-works}

Al asociar una tabla con `local_cache.attach_table()`, `pg_local_cache` instala tres triggers `ALWAYS` (`_statement_guard`, `_row_invalidate`, `_truncate_invalidate`) y dos triggers de eventos DDL (`_ddl_invalidate`, `_sql_drop_invalidate`).

1. **Durante una transacción de escritura**: los triggers de fila y de sentencia registran claves modificadas, sin duplicados, en memoria local de la transacción (hasta `pg_local_cache.max_dirty_keys`, por defecto `4096`). Mientras la transacción siga abierta, las demás sesiones que leen por RESP siguen viendo la última versión confirmada; la caché no se toca, así que un rollback no tiene coste.
2. **En `ROLLBACK` antes del pre-commit**: la transacción descarta su lista local de claves modificadas. Las entradas válidas existentes siguen calientes.
3. **En pre-commit**: `RegisterXactCallback` publica una barrera por clave para cada clave modificada:
   - Las entradas en caché de esas claves se marcan inmediatamente como no válidas.
   - Las claves sin entrada en caché reciben un **marcador de clave modificada** que impide que una carga SPI concurrente en curso publique una instantánea anterior en la memoria compartida.
   - Cualquier carga SPI concurrente iniciada antes de la generación actual no supera la comprobación de la barrera de publicación y descarta la escritura en caché (aunque sigue devolviendo la fila que leyó).
4. **Si se desborda la capacidad**: si se agotan las claves modificadas locales de la transacción o las posiciones de marcador de la partición, la invalidación se amplía automáticamente a una barrera de relación, y si se agotan las ranuras de relación, a una barrera global de caché. Ninguna de estas rutas de respaldo asigna memoria sin límite ni adquiere un único bloqueo global de caché.

::: warning Aborto después de publicar el pre-commit
Si una transacción aborta *después* de publicar las barreras de pre-commit (por ejemplo, por una violación de restricción diferida o un error de disco lleno durante el commit), las invalidaciones publicadas permanecen. La siguiente lectura RESP recurre a PostgreSQL y vuelve a llenar la caché correctamente.
:::

## Verifica commit y rollback con dos sesiones {#test-with-two-sessions}

Inicia la [demo local](QUICKSTART.md) y lee la fila `42`:

```bash
export REDISCLI_AUTH=DemoRespToken_0123456789abcdef0123456789
redis-cli -2 -p 56379 MGET 'CRUD:pglc_demo.public.items:{"id":42}'
```

En `psql`, inicia una actualización sin confirmarla todavía:

```sql
BEGIN;
UPDATE public.items SET revision = revision + 1 WHERE id = 42;
```

Mientras la transacción esté abierta, repetir `MGET` devuelve la fila confirmada anterior (`READ COMMITTED`). Si ejecutas `ROLLBACK;`, la entrada caliente sigue válida. Si ejecutas `COMMIT;`, la barrera de pre-commit invalida la clave `42` y el siguiente `MGET` vuelve a cargar la fila confirmada desde PostgreSQL.

## Casos que omiten la caché deliberadamente {#cases-that-deliberately-bypass-the-cache}

- **Interruptor de emergencia (`pg_local_cache.enabled = off`)**: se recarga con `SIGHUP`. Los workers omiten la caché compartida y leen directamente de PostgreSQL hasta que se vuelve a activar, lo que incrementa la época global.
- **Barrera dirty activa**: mientras una barrera por clave, de relación o global bloquee la admisión, las lecturas consultan PostgreSQL directamente.
- **Filas sobredimensionadas**: los payloads entre `16 KiB` (`PGLC_ARENA_MAX_BLOCK`) y `65.536` bytes (`PGLC_RESPONSE_VALUE_MAX`) no pueden entrar en la arena slab; aun así se devuelven por RESP2 desde PostgreSQL, sin almacenarse en caché.
- **Aislamiento de sesión**: los workers RESP ejecutan transacciones cortas e independientes bajo `pg_local_cache.role`. Nunca heredan escrituras no confirmadas de una sesión de aplicación, su snapshot `REPEATABLE READ` ni los bloqueos de `SELECT ... FOR UPDATE`; mantén esos casos en SQL normal.

Revisa `local_cache.stats()` (`dirty_marker_fallbacks_total`, `dirty_key_limit_fallbacks`, `invalidations_total`) y `local_cache.health()` para inspeccionar la actividad de las barreras; consulta [Métricas y estado](TECHNICAL.md#health-and-monitoring).
