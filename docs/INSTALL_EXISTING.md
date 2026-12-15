# Install on PostgreSQL 14–19

`pg_local_cache` runs on Linux with PostgreSQL 14–19 (`amd64` and `arm64`). Installing requires database superuser privileges, and loading the shared-memory module via `shared_preload_libraries` requires one PostgreSQL restart.

## 1. Install the binary

### Prebuilt Docker images (GHCR)

Multi-arch (`linux/amd64`, `linux/arm64`) images are published on release to `ghcr.io/profundium/pg_local_cache` for PostgreSQL `14`–`19` (`bookworm` and `alpine3.23`):

```bash
docker pull ghcr.io/profundium/pg_local_cache:pg16        # latest pg16-bookworm
docker pull ghcr.io/profundium/pg_local_cache:pg19-alpine3.23
```

Tags follow `<version>-pg<major>-<variant>`, `pg<major>-<variant>`, `<version>-pg<major>`, `pg<major>` (`bookworm`), `<version>`, and `latest` (`pg16-bookworm`).

### Debian and Ubuntu (`.deb`)

Release `.deb` packages target Debian 12+ (`glibc >= 2.36`). Download `postgresql-<major>-pg-local-cache_<version>-1_<arch>.deb` and `SHA256SUMS` from [GitHub Releases](https://github.com/profundium/pg_local_cache/releases), verify checksums and build attestation, and install:

```bash
sha256sum -c --ignore-missing SHA256SUMS
gh attestation verify <file>.deb --repo profundium/pg_local_cache
sudo apt install ./<file>.deb
```

### RHEL, Rocky Linux, and AlmaLinux 9 (`.rpm`)

RPM packages require PGDG PostgreSQL server packages (`postgresql<major>-server` from [PGDG Yum](https://www.postgresql.org/download/linux/redhat/)) and install under `/usr/pgsql-<major>`. If your server uses OS-vendor PostgreSQL packages instead of PGDG, [build from source](#pgxn-or-source-pgxs).

```bash
sha256sum -c --ignore-missing SHA256SUMS
gh attestation verify <file>.rpm --repo profundium/pg_local_cache
sudo dnf install ./<file>.rpm
```

### PGXN or source (PGXS)

Install PostgreSQL server development headers (`postgresql-server-dev-<major>` or `postgresql<major>-devel`), a C compiler, and GNU Make, then point `pg_config` to your target cluster:

```bash
# Via PGXN (--testing pulls Beta releases)
pgxn install --testing --pg_config /path/to/pg_config --sudo sudo pg_local_cache

# Or build from source (PGXS)
make PG_CONFIG=/path/to/pg_config && \
  sudo make PG_CONFIG=/path/to/pg_config install
```

## 2. Configure `postgresql.conf` before restart

Append `pg_local_cache` to `shared_preload_libraries` (keeping existing preloaded extensions), set the single target database (`pg_local_cache.database`), and configure a dedicated worker role and token file.

For non-loopback traffic, enable native RESP TLS (requires PostgreSQL built with OpenSSL). RESP TLS uses `pg_local_cache.tls_*` settings rather than PostgreSQL's SQL `ssl_*` settings:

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

Key constraints enforced at startup:
- **Private key & token file permissions**: `auth_token_file` requires an absolute path containing `32`–`256` base64url bytes (`A-Z`, `a-z`, `0-9`, `-`, `_`). Token and TLS key files must be owned by the PostgreSQL OS user with mode `0600` (or `0400` for token files), or root-owned with mode `0440` (or `0640`) readable by the PostgreSQL group.
- **Non-loopback listeners**: Every non-loopback `bind_address` (whether `tls = on` or `tls = off`) requires a configured auth token (`>= 32` bytes), and `tls = off` additionally requires `pg_local_cache.allow_plaintext_network = on`. Loopback (`127.0.0.1`) allows an empty token for local development.
- **Server-only TLS**: omit `pg_local_cache.tls_ca_file` if you do not require client certificates (mTLS).

See [Memory layout and GUCs](TECHNICAL.md#shared-memory-layout-and-gucs) before tuning budgets or `max_clients`.

## 3. Restart PostgreSQL

Restart using your cluster manager so the postmaster preallocates shared memory and launches background workers:

```bash
# Debian / Ubuntu
sudo systemctl restart postgresql@<major>-main

# RHEL / Rocky / Alma
sudo systemctl restart postgresql-<major>

# Patroni
patronictl edit-config <cluster>
patronictl restart <cluster>
```

For Kubernetes, bake the matching extension package into your PostgreSQL container image and roll the cluster through your operator.

## 4. Create the extension, worker role, and table mappings

Connect to `pg_local_cache.database` as a superuser. Create a non-superuser worker role with `LOGIN` and minimal privileges:

```sql
CREATE EXTENSION IF NOT EXISTS pg_local_cache;
CREATE ROLE local_cache_worker LOGIN NOINHERIT NOSUPERUSER
    NOCREATEDB NOCREATEROLE NOREPLICATION NOBYPASSRLS;
GRANT CONNECT ON DATABASE app TO local_cache_worker;
GRANT USAGE ON SCHEMA local_cache TO local_cache_worker;
GRANT SELECT ON TABLE local_cache.mapping TO local_cache_worker;
GRANT SELECT ON TABLE public.items TO local_cache_worker;
```

### Attach a table

Attach eligible permanent heap tables (`attach_table` installs the extension-owned triggers and records the primary-key layout in `local_cache.mapping`):

```sql
SELECT local_cache.attach_table('public.items'::regclass);
```

### Verify health

Verify worker startup and mapping convergence:

```sql
SELECT local_cache.health();
```

If you alter a mapped table's columns or primary key via DDL, run `SELECT local_cache.reconcile_table('public.items'::regclass);` (or `local_cache.reconcile_all()`).

## 5. Upgrade or uninstall

Upgrading across 3.x releases requires replacing the binary, restarting PostgreSQL, and running `ALTER EXTENSION pg_local_cache UPDATE;`; see the [upgrade guide](UPGRADING.md).

### Uninstall

To remove `pg_local_cache` completely:

```sql
SELECT local_cache.detach_table('public.items'::regclass);
DROP EXTENSION pg_local_cache;
```

Then remove `pg_local_cache` from `shared_preload_libraries`, restart PostgreSQL, and remove the OS package:

```bash
sudo apt remove postgresql-<major>-pg-local-cache   # Debian/Ubuntu
sudo dnf remove pg_local_cache_<major>             # RHEL/Rocky/Alma
```
