---
layout: doc
lang: ru
translation_key: QUICKSTART
title: "Попробуйте pg_local_cache локально"
seo_title: "Локальный запуск pg_local_cache | кэш строк PostgreSQL"
description: "Запустите одноразовый контейнер PostgreSQL 16 с pg_local_cache 3.1.0, читайте строки через аутентифицированный RESP2 MGET, смотрите счётчики попаданий и проверьте поведение при COMMIT и ROLLBACK."
section: "Быстрый старт"
permalink: /ru/docs/QUICKSTART.html
last_modified_at: "2026-12-06"
---

# Попробуйте pg_local_cache локально {#try-pg_local_cache-locally}

Запустите `pg_local_cache` 3.1.0 в изолированном контейнере Docker с PostgreSQL 16, не трогая существующие базы на хосте. Нужны Git и Docker Compose с поддержкой `up --wait`.

## Запустите одноразовый контейнер {#start-the-database}

```bash
git clone https://github.com/profundium/pg_local_cache.git
cd pg_local_cache
docker compose -f examples/compose.yaml -f examples/compose.resp.yaml up --build --wait
```

Compose собирает расширение из исходников и привязывает PostgreSQL к `127.0.0.1:55432`, а RESP2 — к `127.0.0.1:56379`. Оба сервиса работают на временной `tmpfs` внутри контейнера. Демонстрационный оверлей включает plaintext-доступ с loopback и фиксированный токен для разработки (`DemoRespToken_0123456789abcdef0123456789`). В production замените и то и другое.

Если порт `55432` уже занят, экспортируйте `PGLC_DEMO_PORT` до запуска Compose и не сбрасывайте его до проверки Node.js:

```bash
export PGLC_DEMO_PORT=55433
```

## Чтение через RESP {#read-as-an-application-role}

При инициализации контейнера в `public.items` создаются 4,096 строк, и к `pg_local_cache` подключается только эта таблица.

```bash
export REDISCLI_AUTH=DemoRespToken_0123456789abcdef0123456789
redis-cli -2 -p 56379 MGET \
  'CRUD:pglc_demo.public.items:{"id":42}' \
  'CRUD:pglc_demo.public.items:{"id":7}' \
  'CRUD:pglc_demo.public.items:{"id":42}' \
  'CRUD:pglc_demo.public.items:{"id":999999}'
```

`MGET` сохраняет позиции входных ключей и дубликаты: позиции `0` и `2` обе возвращают строку `42` как JSON-строку, а отсутствующий ключ `999999` возвращает `(nil)`.

Проверьте готовность воркеров и счётчики попаданий из `psql`:

```bash
docker compose -f examples/compose.yaml exec -T postgres \
  psql -X -v ON_ERROR_STOP=1 -U postgres -d pglc_demo \
  -c 'SELECT local_cache.health();' \
  -c 'SELECT local_cache.stats();'
```

`local_cache.health()` возвращает `ready: true`. Два выполнения команды `MGET` увеличивают `cache_hits` в `local_cache.stats()`.

## Проверка COMMIT и ROLLBACK {#check-commit-and-rollback}

Если на локальной машине установлен Node.js 20 или новее, запустите скрипт проверки параллельной записи и отката:

```bash
npm --prefix examples/node-postgres ci --ignore-scripts
npm --prefix examples/node-postgres run demo
```

Скрипт читает по RESP2 и пишет через SQL-клиент `pg`. Он проверяет прогретые попадания, сохранение порядка ключей, инвалидацию после `COMMIT` и сохранение кэша после `ROLLBACK`. RESP-воркеры выполняют короткие независимые транзакции под ролью `pg_local_cache.role`, поэтому не видят незафиксированных записей другой сессии.

## Удалите демонстрацию {#remove-the-demo}

```bash
docker compose -f examples/compose.yaml -f examples/compose.resp.yaml down
```

Остановка Compose удаляет базу на `tmpfs` и не меняет хост.

## Дальше {#connect-your-application}

- Подключите [клиенты RESP2 для Go, Node.js или Python](resp.md).
- Проследите [инвалидацию записи до коммита](cache-invalidation.md).
- [Установите на существующий сервер PostgreSQL 14–18](INSTALL_EXISTING.md).
- Повторите [сравнение бенчмарков 3.1.0](BENCHMARKS.md#reproduce-with-bench).
