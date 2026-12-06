---
layout: doc
lang: ru
translation_key: INSTALL_EXISTING
title: "Установка pg_local_cache на PostgreSQL 14–18"
seo_title: "Установка pg_local_cache на PostgreSQL 14–18"
description: "Установите проверенные пакеты Debian или RPM, соберите через PGXN или PGXS, настройте shared_preload_libraries и mTLS и инициализируйте pg_local_cache."
section: "Быстрый старт"
permalink: /ru/docs/INSTALL_EXISTING.html
last_modified_at: "2026-12-06"
---

# Установка на PostgreSQL 14–18 {#install-pg_local_cache-on-an-existing-postgresql-server}

`pg_local_cache` работает в Linux с PostgreSQL 14–18. Установка требует прав суперпользователя базы данных, а загрузка модуля с общей памятью через `shared_preload_libraries` требует одного перезапуска PostgreSQL.

## 1. Установите бинарный файл {#fast-binary-install}

### Debian и Ubuntu (`.deb`) {#controlled-binary-install}

Пакеты `.deb` выпускаются для Debian 12+ (`glibc >= 2.36`). Скачайте `postgresql-<major>-pg-local-cache_<version>-1_<arch>.deb` и `SHA256SUMS` со страницы [GitHub Releases](https://github.com/profundium/pg_local_cache/releases), проверьте контрольные суммы и аттестацию сборки и установите пакет:

```bash
sha256sum -c --ignore-missing SHA256SUMS
gh attestation verify <file>.deb --repo profundium/pg_local_cache
sudo apt install ./<file>.deb
```

### RHEL, Rocky Linux и AlmaLinux 9 (`.rpm`)

Пакеты RPM требуют серверные пакеты PostgreSQL из PGDG (`postgresql<major>-server` из [PGDG Yum](https://www.postgresql.org/download/linux/redhat/)) и устанавливаются в `/usr/pgsql-<major>`. Если на сервере пакеты PostgreSQL от дистрибутива, а не от PGDG, [соберите из исходников](#build-from-source).

```bash
sha256sum -c --ignore-missing SHA256SUMS
gh attestation verify <file>.rpm --repo profundium/pg_local_cache
sudo dnf install ./<file>.rpm
```

### PGXN или исходники (PGXS) {#build-from-source}

Установите заголовочные файлы для разработки сервера PostgreSQL (`postgresql-server-dev-<major>` или `postgresql<major>-devel`), компилятор C и GNU Make, затем укажите `pg_config` целевого кластера:

```bash
# Via PGXN
pgxn install --pg_config /path/to/pg_config --sudo sudo pg_local_cache

# Or build from source (PGXS)
make PG_CONFIG=/path/to/pg_config && \
  sudo make PG_CONFIG=/path/to/pg_config install
```

## 2. Настройте `postgresql.conf` до перезапуска {#configure-before-restart}

Добавьте `pg_local_cache` в `shared_preload_libraries` (уже загруженные расширения сохраните), задайте единственную целевую базу (`pg_local_cache.database`) и настройте отдельную роль воркера и файл токена.

Для трафика вне loopback включите нативный TLS для RESP (нужен PostgreSQL, собранный с OpenSSL). RESP TLS использует настройки `pg_local_cache.tls_*`, а не SQL-настройки PostgreSQL `ssl_*`:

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

Ключевые ограничения, которые проверяются при запуске:
- **Права на приватный ключ и файл токена**: владелец — системный пользователь PostgreSQL, режим `0600` (или `0400` для файлов токена), либо владелец root с режимом `0640` и чтением группой PostgreSQL.
- **Plaintext вне loopback**: отклоняется, если не задано `pg_local_cache.allow_plaintext_network = on` и токен аутентификации не короче 32 байт.
- **TLS только для сервера**: не задавайте `pg_local_cache.tls_ca_file`, если клиентские сертификаты (mTLS) не нужны.

Перед настройкой бюджетов или `max_clients` см. [раскладку памяти и GUC](TECHNICAL.md#shared-memory-and-configuration).

## 3. Перезапустите PostgreSQL

Перезапускайте через менеджер кластера, чтобы postmaster заранее выделил разделяемую память и запустил фоновые воркеры:

```bash
# Debian / Ubuntu
sudo systemctl restart postgresql@<major>-main

# RHEL / Rocky / Alma
sudo systemctl restart postgresql-<major>

# Patroni
patronictl edit-config <cluster>
patronictl restart <cluster>
```

Для Kubernetes добавьте подходящий пакет расширения в образ контейнера PostgreSQL и обновите кластер через оператор.

## 4. Создайте расширение, роль воркера и сопоставления таблиц {#initialize-a-source-installation}

Подключитесь к `pg_local_cache.database` как суперпользователь. Создайте роль воркера без прав суперпользователя с `LOGIN` и минимальными привилегиями:

```sql
CREATE EXTENSION IF NOT EXISTS pg_local_cache;
CREATE ROLE local_cache_worker LOGIN NOINHERIT NOSUPERUSER
    NOCREATEDB NOCREATEROLE NOREPLICATION NOBYPASSRLS;
GRANT CONNECT ON DATABASE app TO local_cache_worker;
GRANT USAGE ON SCHEMA local_cache TO local_cache_worker;
GRANT SELECT ON TABLE local_cache.mapping TO local_cache_worker;
GRANT SELECT ON TABLE public.items TO local_cache_worker;
```

### Подключите таблицу {#attach-a-table}

Подключите подходящие постоянные heap-таблицы (`attach_table` устанавливает триггеры, принадлежащие расширению, и записывает структуру первичного ключа в `local_cache.mapping`):

```sql
SELECT local_cache.attach_table('public.items'::regclass);
```

### Проверьте состояние {#verify-cold-fill-and-warm-hit}

Проверьте запуск воркеров и сходимость сопоставлений:

```sql
SELECT local_cache.health();
```

Если вы меняете столбцы или первичный ключ отображаемой таблицы через DDL, выполните `SELECT local_cache.reconcile_table('public.items'::regclass);` (или `local_cache.reconcile_all()`).

## 5. Обновление или удаление {#recover-a-failed-binary-install}

Обновление с 3.0.0 до 3.1.0 требует замены бинарного файла и перезапуска PostgreSQL; см. [руководство по обновлению](UPGRADING.md).

### Полное удаление {#troubleshooting}

Чтобы полностью удалить `pg_local_cache`:

```sql
SELECT local_cache.detach_table('public.items'::regclass);
DROP EXTENSION pg_local_cache;
```

Затем уберите `pg_local_cache` из `shared_preload_libraries`, перезапустите PostgreSQL и удалите пакет ОС:

```bash
sudo apt remove postgresql-<major>-pg-local-cache   # Debian/Ubuntu
sudo dnf remove pg_local_cache_<major>             # RHEL/Rocky/Alma
```
