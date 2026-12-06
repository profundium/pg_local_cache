---
layout: doc
sidebar: false
aside: false
prev: false
next: false
lang: fr
translation_key: blog-cache-aside-late-fill
title: "La course de remplissage tardif dans le cache-aside PostgreSQL"
description: "Pourquoi supprimer une clé de cache après un UPDATE laisse encore place à des valeurs obsolètes, et comment les barrières de publication pré-commit ferment la fenêtre dans pg_local_cache 3.1.0."
date: "2026-09-22"
last_modified_at: "2026-12-06"
topic: correctness
permalink: /fr/blog/cache-aside-late-fill/
---

# La course de remplissage tardif dans le cache-aside PostgreSQL {#cache-invalidation-and-the-late-fill-race}

« Supprimer la clé de cache après avoir validé la mise à jour de la base » échoue sous concurrence pour une raison simple : `DEL` supprime les clés déjà présentes dans le cache, et non les lectures de base de données en cours qui n'ont pas encore écrit dans le cache.

## Suivre la course pas à pas {#two-requests}

Supposons que `items.id = 42` soit à `revision = 0`, et que le lecteur A rate le cache externe :

| Étape | Lecteur A | Écrivain B |
|---|---|---|
| 1 | Rate le cache, lit `revision = 0` depuis PostgreSQL | — |
| 2 | Se met en pause avant d'écrire dans le cache | Met à jour la ligne `42` à `revision = 1` |
| 3 | — | Valide la transaction et exécute `DEL` |
| 4 | Se réveille et écrit la révision obsolète `revision = 0` dans le cache | — |
| 5 | Chaque lecteur suivant voit la révision obsolète `revision = 0` | — |

Un TTL limite la durée de l'étape 5 ; il n'empêche pas l'étape 4. Déplacer `DEL` avant `COMMIT` ne fait que déplacer la fenêtre : un lecteur concurrent recharge alors `revision = 0` depuis l'instantané encore non validé.

## Pourquoi la publication doit vérifier une barrière {#publication}

Dans `pg_local_cache` 3.1.0, les tables attachées portent des triggers détenus par l'extension qui collectent les clés primaires modifiées à l'intérieur de la transaction d'écriture, et enregistrent des barrières de pré-commit via `RegisterXactCallback` :

1. Lorsque l'écrivain B entre en pré-commit, les entrées en cache des clés modifiées sont marquées invalides, et les clés sans entrée reçoivent un **marqueur de clé modifiée** dans la mémoire de la partition.
2. Lorsque le lecteur A termine sa requête SPI et tente de publier `revision = 0`, le worker compare la génération de lecture capturée à la génération de barrière courante de la partition, et vérifie la présence d'un marqueur de modification actif.
3. Comme l'écrivain B a publié sa barrière en premier, le lecteur A abandonne son écriture dans le cache (tout en renvoyant la ligne d'instantané qu'il a lue) plutôt que d'empoisonner la mémoire partagée.

Consultez [Invalidation du cache avec barrière de commit](../docs/cache-invalidation.md) pour savoir comment le dépassement des marqueurs s'élargit proprement à des barrières au niveau de la relation et globales.

## Tester `COMMIT` et `ROLLBACK` {#test-transactions}

Vous pouvez reproduire les deux cas dans deux terminaux avec le [démarrage rapide local](../docs/QUICKSTART.md) :

1. Réchauffez la clé `42` via `MGET`, puis lancez `BEGIN; UPDATE public.items SET revision = revision + 1 WHERE id = 42;` dans `psql`.
2. Tant que l'écriture reste non validée, les lecteurs RESP continuent de voir la révision validée précédente (`READ COMMITTED`), tandis que la session SQL de l'écrivain voit sa modification non validée.
3. Exécutez `ROLLBACK;` : le callback de pré-commit supprime les clés modifiées locales, de sorte que l'entrée chaude reste valide. Exécutez `COMMIT;` à la place : la barrière de pré-commit invalide la clé `42`, et le `MGET` suivant recharge la nouvelle révision.

## Surveiller le cache situé au-dessus {#application-cache}

L'invalidation côté base de données ne peut pas vider un `DataLoader` de requête ni une `Map` en processus dans votre service Node.js ou Go. Gardez la mémorisation de requête strictement limitée à une seule requête, ou videz explicitement les clés concernées du loader après toute mutation.
