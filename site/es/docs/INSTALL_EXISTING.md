---
layout: doc
lang: es
translation_key: INSTALL_EXISTING
title: Instala pg_local_cache en PostgreSQL 14–19
seo_title: Instala pg_local_cache en PostgreSQL 14–19
description: Instala paquetes Debian o RPM verificados, compila con PGXN o PGXS, configura shared_preload_libraries y mTLS, e inicializa pg_local_cache.
section: Primeros pasos
permalink: /es/docs/INSTALL_EXISTING.html
last_modified_at: "2026-12-06"
---

# Instala en PostgreSQL 14–19 {#install-pg_local_cache-on-an-existing-postgresql-server}

`pg_local_cache` se ejecuta en Linux con PostgreSQL 14–19. La instalación requiere privilegios de superusuario de la base de datos, y cargar el módulo de memoria compartida mediante `shared_preload_libraries` requiere un reinicio de PostgreSQL.

## 1. Instala el binario {#fast-binary-install}

### Debian y Ubuntu (`.deb`) {#controlled-binary-install}

Los paquetes `.deb` de cada versión están pensados para Debian 12+ (`glibc >= 2.36`). Descarga `postgresql-<major>-pg-local-cache_<version>-1_<arch>.deb` y `SHA256SUMS` desde [GitHub Releases](https://github.com/profundium/pg_local_cache/releases), verifica las sumas de comprobación y la atestación de compilación, e instala:

```bash
sha256sum -c --ignore-missing SHA256SUMS
gh attestation verify <file>.deb --repo profundium/pg_local_cache
sudo apt install ./<file>.deb
```

### RHEL, Rocky Linux y AlmaLinux 9 (`.rpm`)

Los paquetes RPM requieren los paquetes de servidor PostgreSQL de PGDG (`postgresql<major>-server` desde [PGDG Yum](https://www.postgresql.org/download/linux/redhat/)) e instalan en `/usr/pgsql-<major>`. Si tu servidor usa paquetes PostgreSQL del proveedor del sistema operativo en lugar de PGDG, [compila desde el código fuente](#build-from-source).

```bash
sha256sum -c --ignore-missing SHA256SUMS
gh attestation verify <file>.rpm --repo profundium/pg_local_cache
sudo dnf install ./<file>.rpm
```

### PGXN o código fuente (PGXS) {#build-from-source}

Instala las cabeceras de desarrollo del servidor PostgreSQL (`postgresql-server-dev-<major>` o `postgresql<major>-devel`), un compilador de C y GNU Make, y apunta `pg_config` al clúster de destino:

```bash
# Via PGXN
pgxn install --pg_config /path/to/pg_config --sudo sudo pg_local_cache

# Or build from source (PGXS)
make PG_CONFIG=/path/to/pg_config && \
  sudo make PG_CONFIG=/path/to/pg_config install
```

## 2. Configura `postgresql.conf` antes del reinicio {#configure-before-restart}

Añade `pg_local_cache` a `shared_preload_libraries` (conservando las extensiones precargadas existentes), define la única base de datos de destino (`pg_local_cache.database`) y configura un rol worker dedicado y un archivo de token.

Para tráfico fuera de loopback, activa TLS nativo de RESP (requiere PostgreSQL compilado con OpenSSL). El TLS de RESP usa los ajustes `pg_local_cache.tls_*` en lugar de los `ssl_*` de SQL de PostgreSQL:

```ini
shared_preload_libraries = 'pg_local_cache'
pg_local_cache.database = 'app'
pg_local_cache.role = 'local_cache_worker'
pg_local_cache.port = 6380
pg_local_cache.bind_address = '10.0.0.10'
pg_local_cache.auth_token_file = '/secure/path/token'
pg_local_cache.cache_entries = 262144
pg_local_cache.memory_budget_mb = 384
pg_local_cache.tls = on
pg_local_cache.tls_cert_file = '/secure/path/resp.crt'
pg_local_cache.tls_key_file = '/secure/path/resp.key'
pg_local_cache.tls_ca_file = '/secure/path/client-ca.crt'
pg_local_cache.tls_min_protocol_version = 'TLSv1.2'
pg_local_cache.allow_plaintext_network = off
```

Restricciones clave que se validan al arrancar:
- **Permisos de la clave privada y del archivo de token**: propiedad del usuario del sistema operativo de PostgreSQL con modo `0600` (o `0400` para archivos de token), o propiedad de root con modo `0640` legible por el grupo de PostgreSQL.
- **Texto claro fuera de loopback**: se rechaza salvo que `pg_local_cache.allow_plaintext_network = on` y el token de autenticación tenga al menos 32 bytes.
- **TLS solo de servidor**: omite `pg_local_cache.tls_ca_file` si no necesitas certificados de cliente (mTLS).

Consulta [Disposición de memoria y GUCs](TECHNICAL.md#shared-memory-and-configuration) antes de ajustar presupuestos o `max_clients`.

## 3. Reinicia PostgreSQL

Reinicia con tu gestor de clústeres para que el postmaster reserve la memoria compartida y lance los background workers:

```bash
# Debian / Ubuntu
sudo systemctl restart postgresql@<major>-main

# RHEL / Rocky / Alma
sudo systemctl restart postgresql-<major>

# Patroni
patronictl edit-config <cluster>
patronictl restart <cluster>
```

En Kubernetes, incluye el paquete de extensión correspondiente en la imagen de tu contenedor PostgreSQL y actualiza el clúster mediante tu operador.

## 4. Crea la extensión, el rol worker y las asignaciones de tablas {#initialize-a-source-installation}

Conéctate a `pg_local_cache.database` como superusuario. Crea un rol worker sin superusuario con `LOGIN` y privilegios mínimos:

```sql
CREATE EXTENSION IF NOT EXISTS pg_local_cache;
CREATE ROLE local_cache_worker LOGIN NOINHERIT NOSUPERUSER
    NOCREATEDB NOCREATEROLE NOREPLICATION NOBYPASSRLS;
GRANT CONNECT ON DATABASE app TO local_cache_worker;
GRANT USAGE ON SCHEMA local_cache TO local_cache_worker;
GRANT SELECT ON TABLE local_cache.mapping TO local_cache_worker;
GRANT SELECT ON TABLE public.items TO local_cache_worker;
```

### Asocia una tabla {#attach-a-table}

Asocia tablas heap permanentes elegibles (`attach_table` instala los triggers propios de la extensión y registra la disposición de la clave primaria en `local_cache.mapping`):

```sql
SELECT local_cache.attach_table('public.items'::regclass);
```

### Verifica el estado {#verify-cold-fill-and-warm-hit}

Verifica el arranque de los workers y la convergencia de las asignaciones:

```sql
SELECT local_cache.health();
```

Si modificas las columnas o la clave primaria de una tabla asociada mediante DDL, ejecuta `SELECT local_cache.reconcile_table('public.items'::regclass);` (o `local_cache.reconcile_all()`).

## 5. Actualiza o desinstala {#recover-a-failed-binary-install}

Para actualizar de 3.0.0 a 3.1.0 hay que sustituir el binario y reiniciar PostgreSQL; consulta la [guía de actualización](UPGRADING.md).

### Desinstala {#troubleshooting}

Para eliminar `pg_local_cache` por completo:

```sql
SELECT local_cache.detach_table('public.items'::regclass);
DROP EXTENSION pg_local_cache;
```

Después, quita `pg_local_cache` de `shared_preload_libraries`, reinicia PostgreSQL y elimina el paquete del sistema operativo:

```bash
sudo apt remove postgresql-<major>-pg-local-cache   # Debian/Ubuntu
sudo dnf remove pg_local_cache_<major>             # RHEL/Rocky/Alma
```
