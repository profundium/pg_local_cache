---
layout: doc
sidebar: false
aside: false
prev: false
next: false
lang: de
translation_key: blog-cache-aside-late-fill
title: "Das Late-Fill-Rennen bei PostgreSQL-Cache-aside"
description: Warum das Löschen eines Cache-Schlüssels nach einem UPDATE noch Raum für veraltete Werte lässt und wie Pre-Commit-Veröffentlichungs-Fences dieses Zeitfenster in pg_local_cache 3.1.0 schließen.
date: "2026-09-22"
last_modified_at: "2026-12-06"
topic: correctness
---

# Das Late-Fill-Rennen bei PostgreSQL-Cache-aside {#cache-invalidation-and-the-late-fill-race}

„Den Cache-Schlüssel nach dem Commit des Datenbank-Updates löschen“ scheitert bei Nebenläufigkeit aus einem einfachen Grund: `DEL` entfernt Schlüssel, die bereits im Cache liegen, nicht laufende Datenbanklesevorgänge, die noch nicht in den Cache geschrieben haben.

## Das Rennen Schritt für Schritt verfolgen {#two-requests}

Angenommen, `items.id = 42` steht auf `revision = 0`, und Leser A verfehlt den externen Cache:

| Schritt | Leser A | Schreiber B |
|---|---|---|
| 1 | Verfehlt den Cache und liest `revision = 0` aus PostgreSQL | — |
| 2 | Pausiert vor dem Schreiben in den Cache | Aktualisiert Zeile `42` auf `revision = 1` |
| 3 | — | Committet die Transaktion und führt `DEL` aus |
| 4 | Wacht auf und schreibt die veraltete `revision = 0` in den Cache | — |
| 5 | Jeder spätere Leser sieht die veraltete `revision = 0` | — |

Eine TTL begrenzt, wie lange Schritt 5 dauert. Schritt 4 verhindert sie nicht. Verschieben Sie `DEL` vor `COMMIT`, verschiebt sich nur das Zeitfenster: Ein gleichzeitiger Leser lädt `revision = 0` dann aus dem noch nicht committeten Snapshot neu.

## Warum die Veröffentlichung eine Fence prüfen muss {#publication}

In `pg_local_cache` 3.1.0 tragen angebundene Tabellen erweiterungseigene Trigger. Sie sammeln geänderte Primärschlüssel innerhalb der Schreibtransaktion und registrieren über `RegisterXactCallback` Pre-Commit-Fences:

1. Tritt Schreiber B in den Pre-Commit ein, werden gecachte Einträge für Dirty Keys als ungültig markiert. Schlüssel ohne Eintrag erhalten einen **Dirty-Key-Marker** im Speicher der Partition.
2. Beendet Leser A seine SPI-Abfrage und will `revision = 0` veröffentlichen, vergleicht der Worker die erfasste Lesegeneration mit der aktuellen Fence-Generation der Partition und prüft auf einen aktiven Dirty-Key-Marker.
3. Da Schreiber B seine Fence zuerst veröffentlicht hat, verwirft Leser A seinen Cache-Schreibvorgang. Er gibt den gelesenen Snapshot trotzdem zurück, verunreinigt aber den Shared Memory nicht.

Siehe [Commit-gesicherte Cache-Invalidierung](../docs/cache-invalidation.md), wie ein Marker-Überlauf sauber auf Fences auf Relationsebene und global ausweicht.

## COMMIT und ROLLBACK beide prüfen {#test-transactions}

Sie können beide Fälle in zwei Terminals gegen den [lokalen Schnellstart](../docs/QUICKSTART.md) nachstellen:

1. Wärmen Sie Schlüssel `42` über `MGET` auf und starten Sie dann in `psql` `BEGIN; UPDATE public.items SET revision = revision + 1 WHERE id = 42;`.
2. Solange der Schreibvorgang nicht committet ist, sehen RESP-Leser weiterhin die vorherige committete Revision (`READ COMMITTED`). Die eigene SQL-Session des Schreibers sieht die nicht committete Änderung.
3. Führen Sie `ROLLBACK;` aus: Der Pre-Commit-Callback verwirft die lokalen Dirty Keys, sodass der warme Eintrag gültig bleibt. Führen Sie stattdessen `COMMIT;` aus: Die Pre-Commit-Fence invalidiert Schlüssel `42`, und das nächste `MGET` lädt die neue Revision.

## Die nächsthöhere Cache-Schicht im Blick behalten {#application-cache}

Die datenbankseitige Invalidierung kann einen anfragelokalen `DataLoader` oder eine In-Process-`Map` in Ihrem Node.js- oder Go-Service nicht leeren. Beschränken Sie die Memoisierung pro Anfrage strikt auf eine einzelne Anfrage, oder leeren Sie betroffene Loader-Schlüssel nach jeder Mutation explizit.
