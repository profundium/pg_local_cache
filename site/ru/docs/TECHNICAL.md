---
layout: doc
lang: ru
translation_key: TECHNICAL
title: "Техническая справка"
seo_title: "Техническая справка pg_local_cache — архитектура, GUC, API SQL и RESP"
description: "Внутренняя архитектура, поддерживаемые типы первичных ключей, секционированная slab-арена 64 КиБ, барьеры до коммита, отложенные промахи по заблокированным отношениям, все 30 GUC и метрики SQL."
section: "Архитектура и согласованность"
permalink: /ru/docs/TECHNICAL.html
last_modified_at: "2026-12-06"
---

# Техническая справка {#pg_local_cache-technical-reference}

Внутренние ограничения, размер разделяемой памяти, функции SQL, команды RESP2 и настройки GUC для `pg_local_cache` 3.1.0. Шаги установки описаны в [установке на PostgreSQL 14–18](INSTALL_EXISTING.md).

## Поддерживаемые таблицы и ключи {#supported-tables-and-keys}

`local_cache.attach_table(regclass, p_writable boolean DEFAULT false, p_namespace text DEFAULT NULL)` принимает **постоянные обычные heap-таблицы** (`relkind = 'r'`, `relpersistence = 'p'`) с допустимым первичным ключом `NOT NULL` (до `128` подключённых таблиц на базу).

- **Неподдерживаемые классы таблиц**: секционированные, наследуемые, с Row-Level Security (`relrowsecurity`), временные, нежурналируемые, внешние (foreign) и принадлежащие расширениям таблицы.
- **Ограничение имён**: имена базы, схемы и таблицы не могут содержать `.` или `:`.
- **Типы первичного ключа**: `smallint` (`int2`), `integer` (`int4`), `bigint` (`int8`), `text`, `varchar`, `char` (`bpchar`) с детерминированными collation и `uuid`. Ключ может быть одиночным или составным, до **16 столбцов**, с btree-классами операторов по умолчанию.

После изменения отображаемых столбцов или первичных ключей через DDL выполните `SELECT local_cache.reconcile_table('public.items'::regclass);` или `local_cache.reconcile_all()`.

## Путь чтения и отложенные промахи {#read-path-and-safe-fallback}

<ReadWriteTraceDiagram />

1. **Канонизация ключа**: каждый ключ `MGET` RESP (`CRUD:<db>.<schema>.<table>:<json pk>`) проверяется и приводится к каноническому виду до поиска.
2. **Путь одного ключа без аллокаций**: `MGET` с одним ключом по первичному ключу из одного столбца типа `int2`, `int4`, `int8`, `text` или `varchar` без ограничения длины сканирует JSON напрямую (`pglc_key_scan_json_single`) и сериализует ответы RESP без выделения памяти на запрос (для `text` нужна база в кодировке `UTF8`). Запросы с несколькими ключами, составные, UUID и `varchar` с ограничением длины, а также нестандартные состояния кэша идут по общему пути.
3. **SPI-промахи с одним загрузчиком на ключ**: промах берёт ограниченный lease загрузки на ключ (`singleflight_wait_ms`, по умолчанию `25 ms`), читает PostgreSQL через SPI в короткой независимой транзакции под ролью `pg_local_cache.role` и публикует результат в разделяемую память, только если поколение барьера чтения ещё совпадает.

### Отложенные промахи при занятом `AccessShareLock` {#deferred-misses-and-lock-deadlines}

Повторный перехват освобождает lease загрузки, откатывает короткую транзакцию и переносит запрос в очередь отложенных промахов воркера. Так он не задерживает других клиентов в своём цикле событий:

- Ёмкость: до `pg_local_cache.max_deferred_misses` запросов на воркер (по умолчанию `8`, диапазон `1`–`64`), не более **512 КиБ** удерживаемых входных байт на воркер и не более одного отложенного запроса на клиента. При переполнении возвращается `-ERR busy: relation locked, retry`.
- Дедлайны: время в очереди входит в дедлайн `statement_timeout_ms` запроса; при истечении возвращается `-ERR MGET deadline exceeded`.
- Область действия: откладывается только первоначальная блокировка `AccessShareLock` на отношение. Блокировки каталога и конфликтующие параллельные записи во время SPI по-прежнему ограничены `lock_timeout_ms` и `statement_timeout_ms`.

## Согласованность транзакций {#transaction-consistency}

Полный путь записи и отката см. в [инвалидации кэша с барьером коммита](cache-invalidation.md). Подключённые таблицы получают три триггера `ALWAYS` (`_statement_guard`, `_row_invalidate`, `_truncate_invalidate`) и два событийных триггера базы (`_ddl_invalidate`, `_sql_drop_invalidate`). Маркеры грязных ключей до pre-commit не дают параллельным заполнениям публиковать устаревшие снимки. `ROLLBACK` до pre-commit отбрасывает локальные грязные ключи транзакции и не трогает прогретые записи кэша.

## Раскладка разделяемой памяти и GUC {#shared-memory-and-configuration}

<SlabArenaDiagram />

При запуске postmaster `pg_local_cache` заранее выделяет все дескрипторы, бакеты хеша, маркеры грязных ключей и структуры воркеров и клиентов в пределах `pg_local_cache.memory_budget_mb` (по умолчанию `384` МиБ). Отказы допуска и вытеснения никогда не выходят за этот бюджет. Строки, которые не попали в кэш, читаются из PostgreSQL.

- **Дескрипторы и байты арены**: `cache_entries` (по умолчанию `262144`) ограничивает структуры дескрипторов (`<= 128 B` каждая) и оставляет не меньше половины `memory_budget_mb` под страницы slab по 64 КиБ (классы блоков от `256 B` до `16 KiB`). Отрицательные попадания хранят только ключи.
- **Разделение по размеру полезной нагрузки**: строки, чей сериализованный JSON умещается в **16 КиБ** (`PGLC_ARENA_MAX_BLOCK`), могут храниться в slab-арене. Строки размером от `16 КиБ` до **65,536 байт** (`PGLC_RESPONSE_VALUE_MAX`) обходят общий кэш и отдаются по RESP напрямую из PostgreSQL.
- **Разделы**: `lock_partitions` (по умолчанию `64`, степень двойки от `16` до `256`) делит блокировки, индексы с открытой адресацией (`PGLC_INDEX_MAX_PROBES = 64`), маркеры грязных ключей и арены. Малые бюджеты уменьшают разделы примерно до 32 дескрипторов на раздел, с нижней границей 16 разделов.
- **Автоматический размер маркеров грязных ключей (`-1`)**: `min(16384, max(1024, floor(cache_entries / 4)))` записей и `min(16, max(1, floor(memory_budget_mb / 25)))` МиБ памяти под ключи маркеров.

### Настройки (GUC)

Все настройки, кроме `pg_local_cache.enabled` (`SIGHUP`), имеют контекст `PGC_POSTMASTER` и требуют перезапуска PostgreSQL.

| Настройка | По умолчанию | Допустимый диапазон | Область |
|---|---|---|---|
| `pg_local_cache.enabled` | `on` | `on` / `off` | Аварийный выключатель, `SIGHUP` |
| `pg_local_cache.port` | `6380` | `0`–`65535` (`0` = только диагностика и тесты) | Перезапуск |
| `pg_local_cache.bind_address` | `127.0.0.1` | IPv4-адрес | Перезапуск |
| `pg_local_cache.database` | `postgres` | Имя целевой базы | Перезапуск |
| `pg_local_cache.role` | `local_cache_worker` | Роль `LOGIN` без прав суперпользователя | Перезапуск |
| `pg_local_cache.allow_superuser` | `off` | `on` / `off` (только для разработки) | Перезапуск |
| `pg_local_cache.auth_token_file` | пусто | Файл токена с режимом `0400` / `0600` | Перезапуск |
| `pg_local_cache.auth_token` | пусто | Токен в строке (только для разработки) | Перезапуск |
| `pg_local_cache.allow_plaintext_network` | `off` | `on` / `off` (вне loopback нужен токен не короче 32 байт) | Перезапуск |
| `pg_local_cache.tls` | `off` | `on` / `off` (нужен OpenSSL) | Перезапуск |
| `pg_local_cache.tls_cert_file` | пусто | PEM-сертификат сервера | Перезапуск |
| `pg_local_cache.tls_key_file` | пусто | PEM-приватный ключ сервера (`0600` / `0640`) | Перезапуск |
| `pg_local_cache.tls_ca_file` | пусто | PEM CA клиентов (включает mTLS) | Перезапуск |
| `pg_local_cache.tls_min_protocol_version` | `TLSv1.2` | `TLSv1.2` / `TLSv1.3` | Перезапуск |
| `pg_local_cache.workers` | `4` | `1`–`32` | Перезапуск |
| `pg_local_cache.max_clients` | `256` | `1`–`4096` (`<= workers * max_clients_per_worker`) | Перезапуск |
| `pg_local_cache.max_clients_per_worker` | `64` | `1`–`4096` | Перезапуск |
| `pg_local_cache.max_pipeline_commands` | `256` | `1`–`4096` | Перезапуск |
| `pg_local_cache.memory_budget_mb` | `384` | `64`–`8192` МиБ | Перезапуск |
| `pg_local_cache.cache_entries` | `262144` | `128`–`16777216` дескрипторов | Перезапуск |
| `pg_local_cache.lock_partitions` | `64` | Степень двойки, `16`–`256` | Перезапуск |
| `pg_local_cache.relation_states` | `1024` | `128`–`8192` | Перезапуск |
| `pg_local_cache.dirty_marker_entries` | `-1` | `-1` (авто) или `128`–`1048576` | Перезапуск |
| `pg_local_cache.dirty_marker_memory_mb` | `-1` | `-1` (авто) или `1`–`1024` МиБ | Перезапуск |
| `pg_local_cache.max_dirty_keys` | `4096` | `128`–`16384` на транзакцию записи | Перезапуск |
| `pg_local_cache.idle_timeout_ms` | `300000` | `1000`–`86400000` мс | Перезапуск |
| `pg_local_cache.statement_timeout_ms` | `2000` | `100`–`60000` мс | Перезапуск |
| `pg_local_cache.lock_timeout_ms` | `250` | `10`–`60000` мс | Перезапуск |
| `pg_local_cache.singleflight_wait_ms` | `25` | `0`–`1000` мс | Перезапуск |
| `pg_local_cache.max_deferred_misses` | `8` | `1`–`64` на воркер | Перезапуск |

Каждый воркер требует мягкого лимита `RLIMIT_NOFILE >= min(max_clients, max_clients_per_worker) + 33`. Поднимите `LimitNOFILE` или лимит `nofile` контейнера до масштабирования слотов клиентов.

## Команды RESP2 {#optional-resp2-endpoint}

- **Формат ключа**: `CRUD:<db>.<schema>.<table>:<json pk>`
- **Команды данных**: `MGET` (от 1 до 1,024 ключей; до 65,536 байт запроса и 66,560 байт ответа), `SET` и `DEL`. Команды записи требуют `p_writable => true` в `attach_table` и выполняют SPI-`INSERT` и `DELETE`.
- **Управление и диагностика**: `AUTH [username] <token>` (пять неудачных попыток подряд закрывают соединение), `INVALIDATE <scope>` (`CRUD`, `CRUD:<db>`, `CRUD:<db>.<schema>.<table>` или один ключ), `STAT` / `STATS`, `PING`, `ECHO`, `HELLO 2`, `INFO`, `QUIT`, `CLIENT SETINFO|SETNAME|GETNAME|ID`, `COMMAND`, `SELECT 0`.

## Модель безопасности {#security-model}

- TLS для RESP настраивается только через `pg_local_cache.tls_*` и не зависит от `ssl_*` PostgreSQL.
- Plaintext вне loopback требует явного `pg_local_cache.allow_plaintext_network = on` и токена не короче 32 байт.
- Все клиенты RESP работают под одной настроенной ролью `pg_local_cache.role` (`NOSUPERUSER`, если не задано `allow_superuser = on`). Пообъектный RBAC PostgreSQL для отдельного клиента на соединениях RESP не проверяется.

## Аварийный выключатель кэша {#cache-kill-switch}

Установка `pg_local_cache.enabled = off` и перезагрузка через `pg_ctl reload` или `SELECT pg_reload_conf()` асинхронно отключают чтение разделяемого кэша на границах команд RESP. `MGET` переходит на PostgreSQL, а `SET` и `DEL` продолжают писать через SQL. При повторном включении глобальная эпоха кэша увеличивается до того, как воркеры снова начнут отдавать строки из кэша.

## API SQL, метрики и состояние {#health-and-monitoring}

Все функции находятся в схеме `local_cache` с `REVOKE ALL ... FROM PUBLIC`:

- `local_cache.attach_table(regclass, p_writable boolean DEFAULT false, p_namespace text DEFAULT NULL) -> jsonb`
- `local_cache.detach_table(regclass) -> boolean`
- `local_cache.reconcile_table(regclass) -> jsonb`, `local_cache.reconcile_all() -> integer`
- `local_cache.invalidate(namespace text) -> bigint`
- `local_cache.health() -> jsonb` — сообщает `ready`, `workers_running`, `workers_configured`, `cache_enabled` и сходимость сопоставлений.
- `local_cache.stats() -> jsonb` и `local_cache.metrics() -> TABLE (...)` (40 типизированных столбцов `bigint`).

Ключевые поля телеметрии 3.1.0 в `stats()`, `metrics()` и RESP `STAT`:

| Группа | Поля |
|---|---|
| Путь одного ключа и попадания | `cache_hits`, `cache_misses`, `negative_hits`, `fast_path_hits`, `fast_path_fallbacks`, `fast_path_fallback_key_form`, `fast_path_fallback_mapping_shape`, `fast_path_fallback_multi_key`, `fast_path_fallback_cache_state` |
| Slab-арена и бюджет | `cache_memory_capacity_bytes`, `cache_memory_used_bytes`, `cache_fragmentation_bytes`, `arena_admission_rejections_total` |
| Маркеры грязных ключей и ограждения | `dirty_marker_capacity`, `dirty_marker_entries`, `dirty_marker_highwater`, `dirty_marker_fallbacks_total`, `dirty_marker_entries_effective`, `dirty_marker_memory_mb_effective`, `dirty_marker_memory_capacity_bytes`, `dirty_key_limit_fallbacks` |
| Воркеры и TLS | `lock_partitions`, `max_clients_per_worker`, `client_slots`, `tls_handshakes_total`, `tls_handshake_failures_total` |
| Локальный для воркера `STAT` RESP | `deferred_misses_total`, `deferred_misses_current`, `deferred_timeouts_total`, `deferred_rejections_total` |
