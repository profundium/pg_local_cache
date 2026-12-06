---
layout: doc
lang: ru
translation_key: BENCHMARKS
title: "Бенчмарки (3.1.0)"
seo_title: "Бенчмарки pg_local_cache 3.1.0 против Valkey и подготовленного SQL"
description: "Измерения на двух ВМ с 10 GbE для pg_local_cache 3.1.0 (c431bcc) против Valkey и подготовленного SQL: закреплённые ядра, насыщение 16 vCPU, накладные расходы записи и часовой soak-тест."
section: "Протокол и производительность"
permalink: /ru/docs/BENCHMARKS.html
redirect_from:
  - /docs/benchmarks-go.html
  - /docs/benchmarks-node.html
  - /docs/benchmarks-go/
  - /docs/benchmarks-node/
last_modified_at: "2026-12-06"
---

# Бенчмарки: 3.1.0 (`c431bcc`) {#pg_local_cache-benchmarks-310}

Измерения на двух машинах с 10 GbE сравнивают RESP2 `MGET` из `pg_local_cache`, Valkey 8.1.1 и подготовленный SQL PostgreSQL (`WHERE id = ANY($1)`). Эти цифры отражают измеренный стенд из двух ВМ. Это не универсальные гарантии для production.

<BenchmarkExplorer />

## Ключевые выводы по сборке `c431bcc` {#what-the-final-build-runs-show}

- **Чтение на закреплённом одном ядре (256 клиентов Go/pgx, `MGET` по одному ключу)**: на паре vCPU (2 vCPU) `pg_local_cache` выдал **209,696 req/s** (`1.99` vCPU сервера). Самая сильная настройка Valkey на одном ядре (`io-threads=1`) выдала **180,141 req/s** (`0.85` vCPU сервера), а подготовленный SQL — **23,200 req/s** (`2.00` vCPU). При 4 парах vCPU и `pg_local_cache` (**360,968 req/s**, `5.24` vCPU), и Valkey `io-threads=8` (**357,161 req/s**, `7.95` vCPU) упираются в потолок клиента и сети.
- **Без закрепления, широкий `MGET` на 16 vCPU (16 и 64 ключа)**: медианная пропускная способность `pg_local_cache` и Valkey `io-threads=8` отличалась в пределах от `-2.15%` до `+1.26%`. Диапазоны всех четырёх сравнений на 64 ключах не пересекались, но это не статистическая эквивалентность: запуски упирались в клиента или сеть. При `MGET 16` со случайными ключами на 256 клиентах против Valkey `io-threads=1` `pg_local_cache` вышел вперёд: **116,130 против 97,489 req/s** (`+19.1%`). При `MGET 64` со случайными ключами на 256 клиентах у `pg_local_cache` выше хвостовая задержка (p99 `43.52` против `40.37 ms`).
- **Накладные расходы записи**: записи с отслеживанием триггерами добавили **3.6%–8.2%** (`UPDATE`) и **3.7%–5.5%** (`INSERT`) к обычным таблицам. Обычные SQL-записи в паре с `Valkey DEL` снизили пропускную способность на **28.9%–63.7%**.
- **Согласованность при параллельных записях**: в 30-секундных смешанных нагрузках и 120-секундных пробах устаревания Uniform (`82,565` чтений/с и `108,580` записей/с) `pg_local_cache` зафиксировал **0 устаревших записей**. Кэш Valkey по схеме cache-aside завершил пробы Uniform и Zipf по 120 секунд с **2** и **1** устаревшими записями. *(Оговорка: в 120-секундной пробе Zipf читатель `pg_local_cache` прервался из-за несовпадения проверки эквивалентности при запуске тестового харнесса, поэтому было записано `0` чтений. Итоговое сканирование устаревания всё равно выполнилось и нашло `0` устаревших записей.)*
- **Часовая смешанная нагрузка**: **251,987,814** чтений `MGET` (`69,997/s`, p99 `3.57 ms`) шли одновременно с **71,999,993** транзакциями `UPDATE` (`20,000/s`, p99 `1.13 ms`, `0` ошибок). Максимальный рост `RssAnon` на воркер по 60 замерам составил **44 kB**.

## Топология стенда и методика {#stand-and-method}

- **Железо и ОС**: две ВМ в приватной сети, по 16 vCPU (2 сокета × 4 ядра × 2 потока, Xeon Gold 6354), 62 GiB RAM, Debian 13 (`6.12.111+deb13-amd64`), `iperf3` `10.4 Gbit/s`, средний ping RTT `0.143 ms`.
- **Конфигурация базы и кэша**: PostgreSQL 16.15 (`max_connections = 1000`, `shared_buffers = 1048576`), `pg_local_cache` `3.1.0` (`c431bcc`, `memory_budget_mb = 1024`, `workers = 8`), `100,000` строк JSON по `166 bytes` в среднем. Valkey `8.1.1` работал с `io-threads=1` или `2N`/`8`, как указано в метках.
- **Повторы**: закреплённые запуски сделаны в 5 повторах (для Valkey на одном ядре `io-threads=1` — в 2 повторах, по 20 с каждый). Чтения на всех ядрах — в 3 повторах по 20 с. Накладные расходы записи — в 3 повторах по 15 с. Смешанная нагрузка (30 с), пробы устаревания (120 с) и soak (3,600 с) — одиночные запуски.

Сырые артефакты:
[env.txt](benchmarks/3.1.0/env.txt) ·
[stand.txt](benchmarks/3.1.0/stand.txt) ·
[read-per-core.jsonl](benchmarks/3.1.0/read-per-core.jsonl) ·
[read-per-core-valkey-io-threads-1.jsonl](benchmarks/3.1.0/read-per-core-valkey-io-threads-1.jsonl) ·
[read-8-cores.jsonl](benchmarks/3.1.0/read-8-cores.jsonl) ·
[read-8-cores-valkey-io-threads-1.jsonl](benchmarks/3.1.0/read-8-cores-valkey-io-threads-1.jsonl) ·
[write-overhead.jsonl](benchmarks/3.1.0/write-overhead.jsonl) ·
[mixed.jsonl](benchmarks/3.1.0/mixed.jsonl) ·
[stale-probes-120s.jsonl](benchmarks/3.1.0/stale-probes-120s.jsonl) ·
[soak-1h.jsonl](benchmarks/3.1.0/soak-1h.jsonl)

## Повторный запуск через `bench/` {#reproduce-with-bench}

Скрипты для двух ВМ лежат в [bench/README.md](https://github.com/profundium/pg_local_cache/blob/c431bcc4f69d4ecd28f1695548e121e55dfdd2fa/bench/README.md) и используют [клиент Go/pgx](https://github.com/profundium/pg_local_cache/tree/c431bcc4f69d4ecd28f1695548e121e55dfdd2fa/examples/go-pgx/).

```bash
# Pinned 1-vCPU-pair comparison (256 clients, 1-key MGET, 5 repeats)
PGLC_SERVER_CPUS=0-1 REPEATS=5 BATCHES=1 CLIENTS=256 KEY_SPACES=0,100000 \
  python3 bench/run_bench.py pinned.jsonl

# Full 16-vCPU read matrix (1/16/64 keys, 16/64/256 clients, 3 repeats)
python3 bench/run_bench.py reads.jsonl

# Write overhead and 30s mixed read/write runs
REPEATS=3 WRITE_SECONDS=15 WRITE_CLIENTS=32,64 python3 bench/write_bench.py writes.jsonl
REPEATS=1 MIXED_SECONDS=30 MIXED_RATES=none,10000,30000,unlimited MIXED_KEY_DISTS=uniform,zipf \
  python3 bench/write_bench.py mixed.jsonl
```

Для одномашинных smoke-бенчмарков на Docker Compose запустите `node examples/node-postgres/benchmark.mjs` и отформатируйте вывод через `python3 scripts/benchmark_report.py`.

## Исторические измерения 2.x на ноутбуке {#historical-2x}

Ранние измерения на Apple M3 Max использовали устаревший SQL-API `mget` 2.x (удалён в 3.0.0) на локальной установке через loopback:
- [2026-09-14 Go](benchmarks/2026-09-14-m3-max.json) · [2026-09-14 client](benchmarks/2026-09-14-m3-max-clients.json) · [2026-09-15 Go/RESP](benchmarks/2026-09-15-m3-max-resp.json)
