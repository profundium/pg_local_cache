---
layout: doc
sidebar: false
aside: false
prev: false
next: false
lang: es
translation_key: blog-cache-aside-late-fill
title: "La carrera del llenado tardío en cache-aside de PostgreSQL"
description: Por qué borrar una clave de caché después de un UPDATE todavía deja margen para valores obsoletos, y cómo las barreras de publicación previas al commit cierran esa ventana en pg_local_cache 3.1.0.
permalink: /es/blog/cache-aside-late-fill/
date: "2026-09-22"
last_modified_at: "2026-12-06"
topic: correctness
---

# La carrera del llenado tardío en cache-aside de PostgreSQL {#cache-invalidation-and-the-late-fill-race}

«Borrar la clave de caché después de confirmar la actualización de la base de datos» falla con concurrencia por una razón simple: `DEL` elimina las claves que ya están en la caché, no las lecturas de base de datos en curso que todavía no han escrito en ella.

## Sigue la carrera paso a paso {#two-requests}

Supón que `items.id = 42` está en `revision = 0` y que el Lector A falla en la caché externa:

| Paso | Lector A | Escritor B |
|---|---|---|
| 1 | Falla en la caché y lee `revision = 0` desde PostgreSQL | — |
| 2 | Se pausa antes de escribir en la caché | Actualiza la fila `42` a `revision = 1` |
| 3 | — | Confirma la transacción y ejecuta `DEL` |
| 4 | Se despierta y escribe la `revision = 0` obsoleta en la caché | — |
| 5 | Cada lector posterior ve la `revision = 0` obsoleta | — |

Un TTL limita cuánto dura el paso 5; no evita el paso 4. Mover `DEL` antes de `COMMIT` solo desplaza la ventana: un lector concurrente vuelve a cargar `revision = 0` desde la instantánea aún no confirmada.

## Por qué la publicación debe comprobar una barrera {#publication}

En `pg_local_cache` 3.1.0, las tablas asociadas tienen triggers propios de la extensión que recopilan las claves primarias modificadas dentro de la transacción del escritor y registran barreras previas al commit mediante `RegisterXactCallback`:

1. Cuando el Escritor B entra en pre-commit, las entradas en caché de las claves modificadas se marcan como no válidas, y las claves sin entrada reciben un **marcador de clave modificada** en la memoria de la partición.
2. Cuando el Lector A termina su consulta SPI e intenta publicar `revision = 0`, el worker compara la generación de lectura capturada con la generación de barrera actual de la partición y comprueba si hay un marcador activo.
3. Como el Escritor B publicó antes su barrera, el Lector A descarta su escritura en caché (aunque sigue devolviendo la fila que leyó) en lugar de contaminar la memoria compartida.

Consulta [Invalidación de caché con barreras de commit](../docs/cache-invalidation.md) para ver cómo un desbordamiento de marcadores se amplía a barreras de relación y globales.

## Comprueba COMMIT y ROLLBACK {#test-transactions}

Puedes reproducir ambos casos en dos terminales con el [inicio rápido local](../docs/QUICKSTART.md):

1. Calienta la clave `42` con `MGET` y luego inicia `BEGIN; UPDATE public.items SET revision = revision + 1 WHERE id = 42;` en `psql`.
2. Mientras la escritura siga sin confirmar, los lectores RESP siguen viendo la revisión confirmada anterior (`READ COMMITTED`), mientras que la propia sesión SQL del escritor ve su cambio sin confirmar.
3. Ejecuta `ROLLBACK;`: el callback de pre-commit descarta las claves modificadas locales, así que la entrada caliente sigue válida. Ejecuta `COMMIT;` en su lugar: la barrera de pre-commit invalida la clave `42` y el siguiente `MGET` vuelve a cargar la nueva revisión.

## Vigila la siguiente caché de la pila {#application-cache}

La invalidación en la base de datos no puede limpiar un `DataLoader` local de la solicitud ni un `Map` en proceso dentro de tu servicio Node.js o Go. Mantén la memorización de cada solicitud estrictamente limitada a esa solicitud, o borra explícitamente las claves afectadas del loader después de cualquier mutación.
