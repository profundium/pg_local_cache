---
layout: doc
sidebar: false
aside: false
prev: false
next: false
lang: de
translation_key: blog-measure-postgresql-row-cache
title: "Einen PostgreSQL-Zeilen-Cache messen, ohne sich selbst zu täuschen"
description: Ergebnisverträge zuerst angleichen, jeweils nur eine Workload-Dimension isolieren und die Benchmarks von pg_local_cache 3.1.0 mit bench/ und benchmark_report.py reproduzieren.
date: "2026-09-22"
last_modified_at: "2026-12-06"
topic: performance
---

# Einen PostgreSQL-Zeilen-Cache messen, ohne sich selbst zu täuschen {#when-a-postgresql-row-cache-helps}

Selbst wenn PostgreSQL jede Seite aus `shared_buffers` bedient, pinnt ein vorbereitetes `SELECT` per Primärschlüssel weiterhin Buffer-Seiten, prüft die MVCC-Sichtbarkeit, projiziert Spalten und serialisiert Zeilen. `pg_local_cache` verlagert geeignete Lesevorgänge ganzer Zeilen auf einen authentifizierten RESP2-`MGET`-Worker, der vorab reservierten Shared Memory liest. Dafür kommen Schlüssel-Kanonisierung, Probes auf Partitions-`LWLock`s und CRC32C-Prüfungen hinzu.

Ob sich dieser Tausch lohnt, hängt von Ihrem tatsächlichen Anfragevertrag ab.

## Zuerst den exakten Ergebnisvertrag angleichen {#result-contract}

Bevor Sie Zahlen vergleichen:

1. **Spalten und Serialisierung angleichen**: Wer eine SQL-Projektion mit zwei Spalten gegen eine serialisierte JSON-Nutzlast einer vollständigen Zeile vergleicht, misst unterschiedliche Nutzlasten, nicht denselben Lesepfad.
2. **Batch-Reihenfolge und fehlende Schlüssel angleichen**: Erwarten Aufrufer ein Ausgabeelement pro Eingabeschlüssel (inklusive doppelter Schlüssel und `NULL`-/`nil`-Lücken), nehmen Sie `WITH ORDINALITY` oder eine clientseitige Neuausrichtung in die SQL-Baseline auf. Siehe `examples/node-postgres/queries.mjs`: Dort richtet das Node-Harness beide Pfade identisch aus.

## Jeweils nur eine Dimension variieren {#workload-dimensions}

| Experiment | Konstant halten | Was isoliert wird |
|---|---|---|
| Warme wiederholte Treffer | Schlüsselmenge, Payload-Größe, Client-Anzahl | Reiner Treffer-Pfad gegenüber vorbereiteter SQL-Ausführung |
| Kalte oder fehlende Schlüssel | Zipf- bzw. Uniform-Verteilung, Batch-Größe | SPI-Fehltreffer-Pfad und Wiederverwendung negativer Einträge |
| Batch-Breite (`1`, `16`, `64`) | Gesamtzahl angeforderter Schlüssel, Payload-Bytes | Reduktion der Roundtrips gegenüber der Antwortgrenze von 66.560 B |
| Parallele Schreiber | Lese-Parallelität, `synchronous_commit` | Trigger-Overhead, Marker-Fences und Rate veralteter Lesevorgänge |
| Breite Zeilen (`> 16 KiB`) | Schlüsselverteilung, Verbindungsanzahl | Schwellenwert für das Umgehen der Slab-Arena (`PGLC_ARENA_MAX_BLOCK`) |

Betrachten Sie die Deltas von `local_cache.stats()` zusammen mit dem Durchsatz. Ein hoher Wert bei `fast_path_fallback_mapping_shape` oder `arena_admission_rejections_total` weist auf Schema- oder Budget-Abweichungen hin, nicht auf Netzwerk-Engpässe.

## Rohläufe reproduzieren und melden {#shared-runner}

Für Vergleiche über mehrere Kerne und mit gepinnten Kernen gegen Valkey und vorbereitetes SQL führen Sie die Python-Suite 3.1.0 in `bench/` aus:

```bash
PGLC_SERVER_CPUS=0-1 REPEATS=5 BATCHES=1 CLIENTS=256 KEY_SPACES=0,100000 \
  python3 bench/run_bench.py pinned.jsonl
```

Für schnelle Checks auf einer Maschine gegen den lokalen Docker-Compose-Stack führen Sie den Node-Runner aus und formatieren seine schemavalidierte JSON-Ausgabe:

```bash
node examples/node-postgres/benchmark.mjs > comparison.json
python3 scripts/benchmark_report.py comparison.json
```

Erfassen Sie die Build-ID der Erweiterung, die PostgreSQL-Version, das CPU-Pinning, die `p99`-Tail-Latenz und die Server-CPU neben dem Durchsatz. Veröffentlichen Sie die rohen JSONL- bzw. JSON-Läufe statt einer einzelnen herausgepickten Wiederholung. Den vollständigen Testaufbau finden Sie unter [Benchmarks (3.1.0)](../docs/BENCHMARKS.md).
