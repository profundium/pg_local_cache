---
layout: doc
lang: fr
translation_key: cache-invalidation
title: Invalidation du cache avec barrière de commit
seo_title: "Invalidation du cache PostgreSQL : commit et rollback | pg_local_cache"
description: "Comment les triggers des tables attachées, les clés modifiées locales à la transaction et RegisterXactCallback empêchent les remplissages RESP obsolètes lors des commits et des rollbacks."
section: Invalidation du cache
permalink: /fr/docs/cache-invalidation.html
last_modified_at: "2026-12-06"
---

# Invalidation du cache avec barrière de commit {#transaction-aware-cache-invalidation-in-postgresql}

Les systèmes de cache-aside externes souffrent d'une course bien connue : le lecteur A rate le cache et charge la révision `0` depuis Postgres, se met en pause ; l'écrivain B valide la révision `1` et supprime la clé du cache ; puis le lecteur A se réveille et écrit la révision `0` dans l'emplacement vide.

`pg_local_cache` empêche cette course à l'intérieur de PostgreSQL, grâce à des triggers détenus par l'extension et à un callback de transaction pré-commit (`RegisterXactCallback`).

<ReadWriteTraceDiagram />

## Comment la barrière fonctionne lors d'un commit et d'un rollback {#how-the-fence-works}

Lorsqu'une table est attachée avec `local_cache.attach_table()`, `pg_local_cache` installe trois triggers `ALWAYS` (`_statement_guard`, `_row_invalidate`, `_truncate_invalidate`) ainsi que deux triggers d'événements DDL (`_ddl_invalidate`, `_sql_drop_invalidate`).

1. **Pendant une transaction d'écriture** : les triggers de ligne et de instruction enregistrent des clés modifiées dédupliquées dans la mémoire locale à la transaction (jusqu'à `pg_local_cache.max_dirty_keys`, par défaut `4096`). Tant que la transaction reste ouverte, les autres sessions qui lisent via RESP voient toujours la dernière version validée ; le cache n'est pas touché, donc un rollback ne coûte rien.
2. **`ROLLBACK` avant le pré-commit** : la transaction abandonne sa liste locale de clés modifiées. Les entrées de cache valides restent chaudes.
3. **Au pré-commit** : `RegisterXactCallback` publie une barrière par clé pour chaque clé modifiée :
   - Les entrées en cache de ces clés sont immédiatement marquées invalides.
   - Les clés sans entrée en cache reçoivent un **marqueur de clé modifiée** qui bloque tout remplissage SPI concurrent en vol qui voudrait publier un instantané plus ancien dans la mémoire partagée.
   - Tout remplissage SPI concurrent démarré avant la génération courante échoue au contrôle de barrière de publication et n'écrit pas dans le cache (il renvoie tout de même la ligne qu'il a lue).
4. **En cas de dépassement de capacité** : si les clés modifiées locales à la transaction ou les emplacements de marqueurs de partition sont épuisés, l'invalidation s'élargit automatiquement à une barrière au niveau de la relation, et si les emplacements de relation sont épuisés, à une barrière globale du cache. Aucun de ces replis n'alloue de mémoire sans borne ni n'acquiert un verrou global unique sur le cache.

::: warning Annulation après publication pré-commit
Si une transaction est annulée *après* la publication des barrières au pré-commit (par exemple une violation de contrainte différée ou une erreur de disque plein pendant le commit), les invalidations publiées restent en place. La lecture RESP suivante repasse par PostgreSQL et remplit le cache proprement.
:::

## Vérifier commit et rollback avec deux sessions {#test-with-two-sessions}

Lancez la [démo locale](QUICKSTART.md) et lisez la ligne `42` :

```bash
export REDISCLI_AUTH=DemoRespToken_0123456789abcdef0123456789
redis-cli -2 -p 56379 MGET 'CRUD:pglc_demo.public.items:{"id":42}'
```

Dans `psql`, démarrez une mise à jour sans la valider :

```sql
BEGIN;
UPDATE public.items SET revision = revision + 1 WHERE id = 42;
```

Tant que la transaction est ouverte, répéter `MGET` renvoie la ligne validée précédente (`READ COMMITTED`). Si vous exécutez `ROLLBACK;`, l'entrée chaude reste valide. Si vous exécutez `COMMIT;`, la barrière de pré-commit invalide la clé `42`, et le `MGET` suivant recharge la ligne validée depuis PostgreSQL.

## Contournements volontaires et frontières de transaction {#cases-that-deliberately-bypass-the-cache}

- **Interrupteur d'arrêt (`pg_local_cache.enabled = off`)** : rechargé via `SIGHUP`. Les workers contournent le cache partagé et lisent directement PostgreSQL jusqu'à la réactivation (qui incrémente l'époque globale).
- **Barrière de modification active** : tant qu'une barrière par clé, par relation ou globale bloque l'admission, les lectures interrogent PostgreSQL directement.
- **Lignes trop volumineuses** : les données utiles comprises entre `16 KiB` (`PGLC_ARENA_MAX_BLOCK`) et `65 536` octets (`PGLC_RESPONSE_VALUE_MAX`) ne peuvent pas entrer dans l'arène slab ; elles sont tout de même renvoyées via RESP2 depuis PostgreSQL, sans être mises en cache.
- **Isolation des sessions** : les workers RESP exécutent de courtes transactions indépendantes sous `pg_local_cache.role`. Ils n'héritent jamais des écritures non validées d'une session applicative, d'un instantané `REPEATABLE READ` ou des verrous `SELECT ... FOR UPDATE` : conservez-les dans du SQL ordinaire.

Consultez `local_cache.stats()` (`dirty_marker_fallbacks_total`, `dirty_key_limit_fallbacks`, `invalidations_total`) et `local_cache.health()` pour inspecter l'activité des barrières ; voir [Métriques et état de santé](TECHNICAL.md#health-and-monitoring).
