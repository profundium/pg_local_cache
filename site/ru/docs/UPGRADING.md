---
layout: doc
lang: ru
translation_key: UPGRADING
title: "Обновление pg_local_cache до 3.1.0"
seo_title: "Обновление pg_local_cache до 3.1.0"
description: "Обновите pg_local_cache с 3.0.0 или 2.x до 3.1.0, проверьте новые настройки slab-арены и воркеров и убедитесь, что воркеры перезапустились."
section: "Быстрый старт"
permalink: /ru/docs/UPGRADING.html
last_modified_at: "2026-12-06"
---

# Обновление до pg_local_cache 3.1.0 {#upgrade-pg_local_cache-from-2x-to-310}

Версия 3.1.0 заменяет слоты строк фиксированной ширины slab-ареной 64 КиБ, разбивает блокировки кэша на разделы, добавляет путь попадания по одному ключу без аллокаций и откладывает промахи, заблокированные на уровне отношения, отдельно для каждого воркера.

## Обновление с 3.0.0 {#upgrade-from-300}

SQL-скрипт миграции `3.0.0--3.1.0` ничего не делает: каталожные таблицы, подключённые сопоставления и триггеры не меняются. Поскольку изменились разделяемая библиотека и раскладка разделяемой памяти, установите бинарный файл 3.1.0 и перезапустите PostgreSQL.

1. Установите пакет 3.1.0 для своей основной версии PostgreSQL или соберите его из исходников.
2. Сверьте `postgresql.conf` с обновлёнными настройками 3.1.0 ниже. Если вы повышаете `max_clients` или `max_clients_per_worker`, проверьте, что `RLIMIT_NOFILE` процесса PostgreSQL не меньше `min(max_clients, max_clients_per_worker) + 33`.
3. Перезапустите PostgreSQL, чтобы postmaster загрузил новую разделяемую библиотеку.
4. Подключитесь как суперпользователь к каждой базе, где установлено расширение, и зафиксируйте обновление версии:

   ```sql
   ALTER EXTENSION pg_local_cache UPDATE;
   ```

5. Проверьте, что запущенная библиотека и воркеры совпадают:

   ```sql
   SELECT current_setting('pg_local_cache.binary_version');
   SELECT local_cache.health();
   ```

   `binary_version` должен вернуть `3.1.0`, а `health()` должен показывать `workers_running = workers_configured`.

### Настройки, изменённые или добавленные в 3.1.0 {#setting-changes}

Ни одна настройка 3.0.0 не удалена и не переименована. Все перечисленные ниже настройки вступают в силу после перезапуска.

| Настройка | По умолчанию | Поведение в 3.1.0 |
|---|---|---|
| `pg_local_cache.cache_entries` | `262144` | Лимит дескрипторов (`128`–`16777216`), выбран так, чтобы под страницы арены оставалось не меньше половины `memory_budget_mb`. Фактическое число строк зависит от размера полезной нагрузки. |
| `pg_local_cache.lock_partitions` | `64` | Степень двойки (`16`–`256`). Маленькие кэши уменьшают разделы примерно до 32 дескрипторов на раздел, с нижней границей 16 разделов. |
| `pg_local_cache.dirty_marker_entries` | `-1` (авто) | Автоформула: `min(16384, max(1024, floor(cache_entries / 4)))`; явное значение `128`–`1048576`. |
| `pg_local_cache.dirty_marker_memory_mb` | `-1` (авто) | Автоформула: `min(16, max(1, floor(memory_budget_mb / 25)))` МиБ; явное значение `1`–`1024` МиБ. |
| `pg_local_cache.max_clients_per_worker` | `64` | Диапазон расширен до `1`–`4096`; `max_clients` не может превышать `workers × max_clients_per_worker`. |
| `pg_local_cache.max_deferred_misses` | `8` | Новая настройка. Ограниченная очередь на воркер (`1`–`64`, буфер не более 512 КиБ) для промахов, которые ждут `AccessShareLock`. |

Новые счётчики телеметрии в `local_cache.stats()`, `local_cache.metrics()` и RESP `STAT` описаны в [метриках и состоянии](TECHNICAL.md#health-and-monitoring).

## Обновление с 2.x {#upgrade-from-2x}

Версия 3.0.0 удалила `local_cache.mget(regclass, anyarray)` и изменила столбцы результата `local_cache.metrics()`. Перед обновлением кластера 2.x:

1. Перенесите чтения приложения с SQL `local_cache.mget(...)` на аутентифицированный [RESP2 `MGET`](resp.md) с ролью воркера без прав суперпользователя.
2. Для слушателей вне loopback задайте `pg_local_cache.tls = on` с сертификатами или явно включите `pg_local_cache.allow_plaintext_network = on` в доверенной приватной сети. Без этого воркеры не привязываются к plaintext вне loopback.
3. Удалите или обновите пользовательские представления и функции, которые напрямую зависят от `local_cache.metrics()` (миграция `2.x--3.0.0` не использует `CASCADE`).
4. Установите 3.1.0, перезапустите PostgreSQL и выполните `ALTER EXTENSION pg_local_cache UPDATE;`. PostgreSQL сам пройдёт цепочку `2.0.x -> 3.0.0 -> 3.1.0`.

## Откат на 2.0.4 {#rollback-to-204}

Скрипта понижения версии нет. Чтобы вернуться на 2.0.4, сохраните список таблиц из `local_cache.mapping` и выданные гранты, переустановите бинарный файл 2.0.4, перезапустите PostgreSQL, отключите каждую таблицу и пересоздайте расширение:

```sql
SELECT local_cache.detach_table('public.items'::regclass);
DROP EXTENSION pg_local_cache;
CREATE EXTENSION pg_local_cache VERSION '2.0.4';
SELECT local_cache.attach_table('public.items'::regclass);
```

## Поиск библиотеки {#library-lookup-path}

`pg_local_cache.control` указывает короткое значение `module_pathname = 'pg_local_cache'`, которое разрешается через `dynamic_library_path` (по умолчанию `$libdir`). Если сервер переопределяет `dynamic_library_path`, убедитесь, что в него входит каталог с `pg_local_cache.so`.

Архивная документация 2.x: [v2.0.4/docs](https://github.com/profundium/pg_local_cache/tree/v2.0.4/docs).
