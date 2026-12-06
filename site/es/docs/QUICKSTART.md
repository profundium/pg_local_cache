---
layout: doc
lang: es
translation_key: QUICKSTART
title: Prueba pg_local_cache localmente
seo_title: "Prueba pg_local_cache localmente | Caché de filas de PostgreSQL"
description: Arranca un contenedor PostgreSQL 16 desechable con pg_local_cache 3.1.0, consulta filas con RESP2 MGET autenticado, revisa los contadores de aciertos y verifica el comportamiento de commit y rollback.
section: Primeros pasos
permalink: /es/docs/QUICKSTART.html
last_modified_at: "2026-12-06"
---

# Prueba pg_local_cache localmente {#try-pg_local_cache-locally}

Ejecuta `pg_local_cache` 3.1.0 dentro de un contenedor PostgreSQL 16 aislado de Docker, sin tocar ninguna base de datos existente en el host. Requiere Git y Docker Compose con `up --wait`.

## Inicia el contenedor desechable {#start-the-database}

```bash
git clone https://github.com/profundium/pg_local_cache.git
cd pg_local_cache
docker compose -f examples/compose.yaml -f examples/compose.resp.yaml up --build --wait
```

Compose compila la extensión desde el código fuente y enlaza PostgreSQL a `127.0.0.1:55432` y RESP2 a `127.0.0.1:56379`, usando `tmpfs` local del contenedor. El overlay de demo habilita acceso en claro por loopback con un token de desarrollo fijo (`DemoRespToken_0123456789abcdef0123456789`); sustituye ambos en producción.

Si el puerto `55432` ya está ocupado en tu equipo, exporta `PGLC_DEMO_PORT` antes de iniciar Compose y mantenlo definido para la comprobación con Node.js:

```bash
export PGLC_DEMO_PORT=55433
```

## Lee por RESP {#read-as-an-application-role}

La inicialización del contenedor inserta 4.096 filas en `public.items` y asocia solo esa tabla a `pg_local_cache`.

```bash
export REDISCLI_AUTH=DemoRespToken_0123456789abcdef0123456789
redis-cli -2 -p 56379 MGET \
  'CRUD:pglc_demo.public.items:{"id":42}' \
  'CRUD:pglc_demo.public.items:{"id":7}' \
  'CRUD:pglc_demo.public.items:{"id":42}' \
  'CRUD:pglc_demo.public.items:{"id":999999}'
```

`MGET` conserva las posiciones de entrada y las claves duplicadas: los índices `0` y `2` devuelven ambos la fila `42` como cadenas JSON, mientras que la clave ausente `999999` devuelve `(nil)`.

Comprueba la disponibilidad de los workers y los contadores de aciertos desde `psql`:

```bash
docker compose -f examples/compose.yaml exec -T postgres \
  psql -X -v ON_ERROR_STOP=1 -U postgres -d pglc_demo \
  -c 'SELECT local_cache.health();' \
  -c 'SELECT local_cache.stats();'
```

`local_cache.health()` devuelve `ready: true`. Ejecutar dos veces el comando `MGET` incrementa `cache_hits` en `local_cache.stats()`.

## Comprueba commit y rollback {#check-commit-and-rollback}

Con Node.js 20 o posterior instalado localmente, ejecuta el script de verificación concurrente de escrituras y rollbacks:

```bash
npm --prefix examples/node-postgres ci --ignore-scripts
npm --prefix examples/node-postgres run demo
```

El script lee por RESP2 y escribe por SQL con `pg`. Comprueba aciertos en caliente, la conservación del orden de las claves, la invalidación tras `COMMIT` y la conservación de la caché tras `ROLLBACK`. Como los workers RESP consultan PostgreSQL en transacciones cortas e independientes bajo `pg_local_cache.role`, no ven escrituras no confirmadas de otra sesión.

## Elimina la demo {#remove-the-demo}

```bash
docker compose -f examples/compose.yaml -f examples/compose.resp.yaml down
```

Al detener Compose se descarta la base de datos en `tmpfs` y el host queda intacto.

## Siguientes pasos {#connect-your-application}

- Conecta [clientes RESP2 de Go, Node.js o Python](resp.md)
- Sigue la [invalidación de caché con barreras de commit](cache-invalidation.md)
- [Instala en un servidor PostgreSQL 14–19 existente](INSTALL_EXISTING.md)
- Reproduce las [comparativas de la 3.1.0](BENCHMARKS.md#reproduce-with-bench)
