---
layout: doc
lang: de
translation_key: BENCHMARKS
title: Leistungstests & Benchmarks (3.1.0)
seo_title: "pg_local_cache 3.1.0-Benchmarks gegen Valkey und vorbereitetes SQL"
description: "Messungen auf zwei VMs mit 10 GbE für pg_local_cache 3.1.0 (c431bcc) gegen Valkey und vorbereitetes SQL: gepinnte Kerne, Sättigung mit 16 vCPU, Schreib-Overhead und ein einstündiger Dauerlauf."
section: Protokoll & Performance
permalink: /de/docs/BENCHMARKS.html
redirect_from:
  - /de/docs/benchmarks-go.html
  - /de/docs/benchmarks-node.html
  - /de/docs/benchmarks-go/
  - /de/docs/benchmarks-node/
last_modified_at: "2026-12-06"
---

# Benchmarks: 3.1.0 (`c431bcc`) {#pg_local_cache-benchmarks-310}

Messungen auf zwei Maschinen mit 10 GbE, die RESP2-`MGET` von `pg_local_cache`, Valkey 8.1.1 und vorbereitetes PostgreSQL-SQL (`WHERE id = ANY($1)`) vergleichen. Diese Zahlen beschreiben den gemessenen Testaufbau mit zwei VMs. Sie sind keine allgemeingültigen Garantien für den Produktivbetrieb.

<BenchmarkExplorer />

## Wichtigste Erkenntnisse aus Build `c431bcc` {#what-the-final-build-runs-show}

- **Gepinnte Reads auf einem Kern (256 Go/pgx-Clients, 1-Schlüssel-`MGET`)**: Auf einem 1-vCPU-Paar (2 vCPU) erreichte `pg_local_cache` **209.696 req/s** (`1,99` Server-vCPU). Die stärkste Valkey-Einstellung für einen Kern (`io-threads=1`, `0,85` Server-vCPU) kam auf **180.141 req/s**, vorbereitetes SQL (`2,00` vCPU) auf **23.200 req/s**. Bei Paaren mit 4 vCPU erreichten sowohl `pg_local_cache` (**360.968 req/s**, `5,24` vCPU) als auch Valkey `io-threads=8` (**357.161 req/s**, `7,95` vCPU) die Grenze von Client bzw. Netzwerk.
- **Ungepinnte 16-vCPU-Reads mit breiten `MGET` (16 und 64 Schlüssel)**: Der Median-Durchsatz von `pg_local_cache` und Valkey `io-threads=8` lag zwischen `-2,15%` und `+1,26%`. Bei allen vier Vergleichen mit 64 Schlüsseln überlappten sich die Bereiche nicht. Das ist keine statistische Gleichwertigkeit, die Läufe waren client- bzw. netzwerkgebunden. Bei `MGET 16` mit zufälligen Schlüsseln und 256 Clients lag `pg_local_cache` gegenüber Valkey `io-threads=1` mit **116.130 zu 97.489 req/s** vorn (`+19,1%`). Bei `MGET 64` mit zufälligen Schlüsseln und 256 Clients hatte `pg_local_cache` die höhere Tail-Latenz (`43,52` gegenüber `40,37 ms` p99).
- **Schreib-Overhead**: Trigger-verfolgte Schreibvorgänge kosteten **3,6 %–8,2 %** (`UPDATE`) und **3,7 %–5,5 %** (`INSERT`) gegenüber gewöhnlichen Tabellen. Reine SQL-Schreibvorgänge mit `Valkey DEL` senkten den Durchsatz um **28,9 %–63,7 %**.
- **Konsistenz bei gleichzeitigen Schreibvorgängen**: In 30-sekündigen Mischlasten und 120-sekündigen Uniform-Probes für veraltete Daten (`82.565` Lesevorgänge/s + `108.580` Schreibvorgänge/s) verzeichnete `pg_local_cache` **0 veraltete Einträge**. Valkey-Cache-aside beendete die 120-Sekunden-Probes für Uniform und Zipf mit **2** bzw. **1** veralteten Einträgen. *(Einschränkung: Im 120-Sekunden-Zipf-Probe brach der Reader von `pg_local_cache` wegen einer Abweichung bei der Startäquivalenzprüfung des Test-Harness ab, sodass `0` Lesevorgänge erfasst wurden. Der abschließende Scan auf veraltete Einträge lief dennoch und fand `0` veraltete Einträge.)*
- **Einstündige Mischlast (Soak)**: **251.987.814** `MGET`-Lesevorgänge (`69.997/s`, p99 `3,57 ms`) liefen parallel zu **71.999.993** `UPDATE`-Transaktionen (`20.000/s`, p99 `1,13 ms`, `0` Fehler). Das maximale Wachstum von `RssAnon` pro Worker über 60 Messpunkte betrug **44 kB**.

## Testaufbau und Methodik {#stand-and-method}

- **Hardware und OS**: Zwei VMs im privaten Netz mit je 16 vCPU (2 Sockel × 4 Kerne × 2 Threads, Xeon Gold 6354), 62 GiB RAM, Debian 13 (`6.12.111+deb13-amd64`), `iperf3` `10,4 Gbit/s`, mittlere Ping-RTT `0,143 ms`.
- **Datenbank- und Cache-Konfiguration**: PostgreSQL 16.15 (`max_connections = 1000`, `shared_buffers = 1048576`), `pg_local_cache` `3.1.0` (`c431bcc`, `memory_budget_mb = 1024`, `workers = 8`), `100.000` JSON-Zeilen mit durchschnittlich 166 Byte. Valkey `8.1.1` lief mit `io-threads=1` oder `2N`/`8`, wie jeweils angegeben.
- **Wiederholungen**: Gepinnte Läufe nutzten 5 Wiederholungen (2 Wiederholungen für 1-Kern-Valkey `io-threads=1`, je 20 s). Läufe mit allen Kernen nutzten 3 Wiederholungen (je 20 s), der Schreib-Overhead 3 Wiederholungen (je 15 s). Mischlast (30 s), Probes für veraltete Daten (120 s) und Dauerlauf (3.600 s) sind Einzelläufe.

Rohdaten:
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

## Reproduktion mit `bench/` {#reproduce-with-bench}

Die Skripte für den Testaufbau mit zwei VMs liegen in [bench/README.md](https://github.com/profundium/pg_local_cache/blob/c431bcc4f69d4ecd28f1695548e121e55dfdd2fa/bench/README.md). Sie steuern den [Go/pgx-Client](https://github.com/profundium/pg_local_cache/tree/c431bcc4f69d4ecd28f1695548e121e55dfdd2fa/examples/go-pgx/).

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

Für Smoke-Benchmarks auf einer Maschine mit Docker Compose führen Sie `node examples/node-postgres/benchmark.mjs` aus und formatieren die Ausgabe mit `python3 scripts/benchmark_report.py`.

## Historische Messungen auf einem 2.x-Laptop {#historical-2x}

Frühere Messungen auf einem Apple M3 Max nutzten die veraltete SQL-API `mget` aus 2.x (in 3.0.0 entfernt) auf einem lokalen Loopback-Setup:
- [2026-09-14 Go](benchmarks/2026-09-14-m3-max.json) · [2026-09-14 Client](benchmarks/2026-09-14-m3-max-clients.json) · [2026-09-15 Go/RESP](benchmarks/2026-09-15-m3-max-resp.json)
