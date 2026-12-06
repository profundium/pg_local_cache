export type LocaleCode = 'en' | 'ru' | 'de' | 'es' | 'fr' | 'zh'

export interface LocaleStrings {
  lang: LocaleCode
  label: string
  prefix: string
  ogLocale: string
  hero: {
    line1: string
    line2: string
    subtitle: string
    ctaPrimary: string
    ctaSecondary: string
  }
  showcase: {
    ariaLabel: string
    copy: string
    copied: string
    footerNote: string
  }
  trace: {
    heading: string
    lead: string
    tabRead: string
    tabWrite: string
    readTitle: string
    readDesc: string
    writeTitle: string
    writeDesc: string
    clientLabel: string
    indexLabel: string
    hitTitle: string
    hitSub: string
    missTitle: string
    missSub: string
    writerLabel: string
    fenceLabel: string
    commitOutcome: string
    rollbackOutcome: string
    readCaption: string
    writeCaption: string
    learnMore: string
  }
  bench: {
    heading: string
    lead: string
    pinnedLabel: string
    unitReqS: string
    pglcLabel: string
    valkey1Label: string
    valkey2nLabel: string
    sqlLabel: string
    footnote: string
    exploreLink: string
    exploreHeading: string
    tabPinned: string
    tabAllCores: string
    tabWriteOverhead: string
    tabSafety: string
    colWorkload: string
    colPglc: string
    colValkey1: string
    colValkey2n: string
    colValkey8: string
    colSql: string
    colOp: string
    colClients: string
    colSyncCommit: string
    colPlain: string
    colValkeyDel: string
    hotKeys: string
    randomKeys: string
    vcpuPair: string
    vcpuPairs: string
    batchKeys: string
    staleZeroNote: string
    soakNote: string
  }
  mechanisms: {
    heading: string
    lead: string
    items: Array<{
      title: string
      body: string
      linkText: string
      href: string
    }>
  }
  fit: {
    heading: string
    lead: string
    compareLink: string
    goodTitle: string
    goodItems: string[]
    skipTitle: string
    skipItems: string[]
  }
  blog: {
    heading: string
    lead: string
    allLink: string
    readLink: string
    feedLink: string
    topics: {
      correctness: string
      performance: string
      application: string
    }
    posts: Array<{
      slug: string
      title: string
      description: string
      topic: 'correctness' | 'performance' | 'application'
      date: string
    }>
  }
  docBar: {
    docsRoot: string
    copyPage: string
    copiedPage: string
  }
  footer: {
    summary: string
    releases: string
    license: string
  }
}

export const LOCALES: Record<LocaleCode, LocaleStrings> = {
  en: {
    lang: 'en',
    label: 'English',
    prefix: '',
    ogLocale: 'en_US',
    hero: {
      line1: 'A shared-memory row cache',
      line2: 'inside PostgreSQL.',
      subtitle:
        'Authenticated RESP2 MGET lookups at 210k req/s per core. Ordinary Postgres commits fence and invalidate affected rows automatically.',
      ctaPrimary: 'Get started',
      ctaSecondary: 'Benchmarks',
    },
    showcase: {
      ariaLabel: 'pg_local_cache quick usage examples',
      copy: 'Copy',
      copied: 'Copied',
      footerNote: 'Hit: 210k req/s per pinned core · 0 stale reads on commit',
    },
    trace: {
      heading: 'Two paths under one commit fence',
      lead: 'Reads stay off SQL execution on a warm hit. Writes register dirty keys before commit so in-flight misses never publish stale rows.',
      tabRead: 'Read fast path',
      tabWrite: 'Concurrent write & rollback',
      readTitle: 'RESP MGET read and single-flight miss path',
      readDesc:
        'Application sends authenticated RESP2 MGET. Partition LWLock checks open-addressed index; hits serialize directly from 64 KiB slab arena while misses take a single-flight SPI lease guarded by a fence generation.',
      writeTitle: 'Pre-commit trigger fence and rollback preservation',
      writeDesc:
        'Row triggers record dirty keys in transaction-local state. RegisterXactCallback publishes pre-commit dirty markers that block stale fills after commit; rollback discards local dirty state.',
      clientLabel: 'RESP2 MGET',
      indexLabel: 'Partition LWLock',
      hitTitle: 'Slab Hit (0 allocs)',
      hitSub: 'CRC32C + TupleDesc verified',
      missTitle: 'Single-Flight SPI',
      missSub: 'Fence generation checked',
      writerLabel: 'SQL UPDATE / DELETE',
      fenceLabel: 'XactCallback Pre-Commit',
      commitOutcome: 'COMMIT: keyed marker blocks stale fill',
      rollbackOutcome: 'ROLLBACK: local dirty set discarded',
      readCaption:
        'Single-key int/text/uuid hits stream straight from the 64 KiB arena. Rows over 16 KiB bypass the arena and fall back to PostgreSQL.',
      writeCaption:
        'Writers never acquire a global cache lock. If dirty-key slots fill up, fencing widens to the relation, then globally.',
      learnMore: 'How invalidation works',
    },
    bench: {
      heading: 'Measured against Valkey and prepared SQL',
      lead: 'Final 3.1.0 build (c431bcc) on two 16-vCPU Xeon Gold 6354 machines over 10 GbE.',
      pinnedLabel: '1 pinned physical core (2 vCPU) · 256 Go/pgx clients · hot key · 1-key MGET',
      unitReqS: 'req/s',
      pglcLabel: 'pg_local_cache (RESP2 MGET)',
      valkey1Label: 'Valkey (io-threads=1)',
      valkey2nLabel: 'Valkey (io-threads=2)',
      sqlLabel: 'Prepared SQL (ANY)',
      footnote:
        'Medians from docs/benchmarks/3.1.0/read-per-core.jsonl. At 1 core, Valkey io-threads=1 reached 180k req/s and used 0.85 server vCPU vs 1.99 vCPU for pg_local_cache.',
      exploreLink: 'Explore full 3.1.0 benchmarks',
      exploreHeading: 'Interactive 3.1.0 benchmark explorer',
      tabPinned: 'Pinned vCPU pairs',
      tabAllCores: 'All 16 vCPUs',
      tabWriteOverhead: 'Write overhead',
      tabSafety: 'Stale probes & 1h soak',
      colWorkload: 'Workload',
      colPglc: 'pg_local_cache',
      colValkey1: 'Valkey io=1',
      colValkey2n: 'Valkey io=2N',
      colValkey8: 'Valkey io=8',
      colSql: 'Prepared SQL',
      colOp: 'Operation',
      colClients: 'Clients',
      colSyncCommit: 'sync_commit',
      colPlain: 'Plain table',
      colValkeyDel: 'Plain + Valkey DEL',
      hotKeys: 'Hot key',
      randomKeys: '100k random',
      vcpuPair: '1 vCPU pair',
      vcpuPairs: 'vCPU pairs',
      batchKeys: 'keys',
      staleZeroNote:
        '120s Uniform stale probe: 0 stale entries for pg_local_cache (82,565 reads/s + 108,580 writes/s) vs 2 stale entries for Valkey cache-aside. Note: the Zipf reader aborted on a harness startup mismatch (0 reads recorded).',
      soakNote:
        '1-hour mixed soak (252M MGET + 72M UPDATE): worker RssAnon growth stayed within 44 kB.',
    },
    mechanisms: {
      heading: 'Built around PostgreSQL shared memory',
      lead: 'Every data structure is sized at postmaster startup so traffic spikes fall back to SQL instead of OOM-killing Postgres.',
      items: [
        {
          title: '64-partition slab arena',
          body: 'Fixed 64 KiB pages divided into 256 B–16 KiB size classes with independent partition LWLocks and CRC32C payload verification.',
          linkText: 'Memory layout & GUCs',
          href: '/docs/TECHNICAL#shared-memory-layout-and-gucs',
        },
        {
          title: 'Commit-fenced fills',
          body: 'Extension-owned ALWAYS triggers and RegisterXactCallback fence dirty keys pre-commit so concurrent SPI reads never resurrect old rows.',
          linkText: 'Consistency model',
          href: '/docs/cache-invalidation',
        },
        {
          title: 'Deferred locked misses',
          body: 'When AccessShareLock is busy, workers move only the blocked client into a bounded queue so healthy clients on the same event loop keep moving.',
          linkText: 'Read path details',
          href: '/docs/TECHNICAL#deferred-misses-when-accesssharelock-is-busy',
        },
      ],
    },
    fit: {
      heading: 'Know where it wins and where SQL wins',
      lead: 'pg_local_cache caches whole primary-key rows over RESP2. Keep ordinary SQL for everything else.',
      compareLink: 'Compare shared_buffers, Redis, and pg_local_cache',
      goodTitle: 'Strong fit',
      goodItems: [
        'Repeated single-row or ordered batch lookups by primary key',
        'Hot working set that fits inside a fixed shared-memory budget',
        'READ COMMITTED workloads needing automatic invalidation on write',
        'Services able to query RESP2 over loopback or mTLS',
      ],
      skipTitle: 'Keep ordinary SQL or Redis',
      skipItems: [
        'Joins, range scans, aggregates, or column projections',
        'Partitioned, inherited, RLS-protected, or foreign tables',
        'Managed Postgres where native C extensions are blocked',
        'Ephemeral TTL keys, counters, queues, or pub/sub',
      ],
    },
    blog: {
      heading: 'Engineering notes',
      lead: 'How stale fills happen, why batch SQL loses key order, and how to benchmark honestly.',
      allLink: 'All notes',
      readLink: 'Read note',
      feedLink: 'Atom feed',
      topics: {
        correctness: 'Correctness',
        performance: 'Performance',
        application: 'Application design',
      },
      posts: [
        {
          slug: 'row-cache-inside-postgresql',
          title: 'Cache-aside without the race: a row cache inside PostgreSQL, measured',
          description:
            'pg_local_cache 3.1.0 keeps hot rows in PostgreSQL shared memory, serves them over RESP and never caches a row older than the last commit.',
          topic: 'performance',
          date: '2026-10-12',
        },
        {
          slug: 'cache-aside-late-fill',
          title: 'The late-fill race in PostgreSQL cache-aside',
          description:
            'Why deleting a cache key on write still serves stale data, and how publication generation fences stop it.',
          topic: 'correctness',
          date: '2026-10-04',
        },
        {
          slug: 'ordered-batch-reads',
          title: 'Preserving order and duplicates in batch row reads',
          description:
            'Why SQL IN / ANY scrambles batch lookups, how WITH ORDINALITY fixes SQL, and what RESP MGET guarantees.',
          topic: 'application',
          date: '2026-10-04',
        },
        {
          slug: 'measure-postgresql-row-cache',
          title: 'Measuring a PostgreSQL row cache without fooling yourself',
          description:
            'How to match result contracts, isolate one variable at a time, and reproduce 3.1.0 numbers with bench/.',
          topic: 'performance',
          date: '2026-10-07',
        },
      ],
    },
    docBar: {
      docsRoot: 'Docs',
      copyPage: 'Copy page',
      copiedPage: 'Copied',
    },
    footer: {
      summary: 'PostgreSQL 14–18 · C extension (v3.1.0) · MIT License',
      releases: 'Releases',
      license: 'MIT',
    },
  },
  ru: {
    lang: 'ru',
    label: 'Русский',
    prefix: '/ru',
    ogLocale: 'ru_RU',
    hero: {
      line1: 'Кэш строк в общей памяти',
      line2: 'внутри PostgreSQL.',
      subtitle:
        'Аутентифицированный RESP2 MGET до 210 тыс. req/s на ядро. Обычные коммиты Postgres автоматически ставят барьеры и инвалидируют изменённые строки.',
      ctaPrimary: 'Быстрый старт',
      ctaSecondary: 'Бенчмарки',
    },
    showcase: {
      ariaLabel: 'Примеры подключения pg_local_cache',
      copy: 'Копировать',
      copied: 'Скопировано',
      footerNote: 'Hit: 210k req/s на 1 физическом ядре · 0 устаревших чтений после коммита',
    },
    trace: {
      heading: 'Два пути чтения под одним барьером коммита',
      lead: 'Попадания не доходят до планировщика SQL. Записи регистрируют dirty-ключи до коммита, чтобы запоздавший промах не записал в кэш старую версию строки.',
      tabRead: 'Быстрый путь чтения',
      tabWrite: 'Запись и откат',
      readTitle: 'Путь RESP MGET и single-flight загрузка при промахе',
      readDesc:
        'Клиент отправляет аутентифицированный RESP2 MGET. Партиционированный LWLock проверяет индекс; попадание сериализуется прямо из 64 KiB slab-арены, промах идёт в SPI под защитой поколения барьера.',
      writeTitle: 'Pre-commit барьер триггера и сохранение кэша при откате',
      writeDesc:
        'Триггеры собирают изменённые ключи в локальном состоянии транзакции. RegisterXactCallback публикует pre-commit маркеры до фиксации; ROLLBACK отбрасывает локальные изменения.',
      clientLabel: 'RESP2 MGET',
      indexLabel: 'LWLock партиции',
      hitTitle: 'Slab Hit (0 аллокаций)',
      hitSub: 'Проверка CRC32C и TupleDesc',
      missTitle: 'Single-Flight SPI',
      missSub: 'Проверка поколения барьера',
      writerLabel: 'SQL UPDATE / DELETE',
      fenceLabel: 'Pre-commit XactCallback',
      commitOutcome: 'COMMIT: маркер блокирует устаревшую запись в кэш',
      rollbackOutcome: 'ROLLBACK: локальный список ключей сброшен',
      readCaption:
        'Одиночные ключи int/text/uuid отдаются напрямую из 64 KiB арены. Строки крупнее 16 KiB читаются напрямую из PostgreSQL.',
      writeCaption:
        'Глобальной блокировки кэша нет. При исчерпании слотов dirty-маркеров барьер расширяется на таблицу, а затем глобально.',
      learnMore: 'Подробнее об инвалидации',
    },
    bench: {
      heading: 'Сравнение с Valkey и prepared SQL',
      lead: 'Финальная сборка 3.1.0 (c431bcc) на двух 16-vCPU машинах Xeon Gold 6354 по сети 10 GbE.',
      pinnedLabel: '1 выделенное физическое ядро (2 vCPU) · 256 клиентов Go/pgx · горячий ключ · MGET 1',
      unitReqS: 'req/s',
      pglcLabel: 'pg_local_cache (RESP2 MGET)',
      valkey1Label: 'Valkey (io-threads=1)',
      valkey2nLabel: 'Valkey (io-threads=2)',
      sqlLabel: 'Prepared SQL (ANY)',
      footnote:
        'Медианы из docs/benchmarks/3.1.0/read-per-core.jsonl. На 1 ядре Valkey io-threads=1 показал 180k req/s при 0.85 vCPU сервера против 1.99 vCPU у pg_local_cache.',
      exploreLink: 'Все таблицы бенчмарков 3.1.0',
      exploreHeading: 'Интерактивные результаты 3.1.0',
      tabPinned: 'Выделенные ядра',
      tabAllCores: 'Все 16 vCPU',
      tabWriteOverhead: 'Накладные расходы на запись',
      tabSafety: 'Stale-пробы и 1ч прогон',
      colWorkload: 'Нагрузка',
      colPglc: 'pg_local_cache',
      colValkey1: 'Valkey io=1',
      colValkey2n: 'Valkey io=2N',
      colValkey8: 'Valkey io=8',
      colSql: 'Prepared SQL',
      colOp: 'Операция',
      colClients: 'Клиенты',
      colSyncCommit: 'sync_commit',
      colPlain: 'Обычная таблица',
      colValkeyDel: 'Таблица + Valkey DEL',
      hotKeys: 'Горячий ключ',
      randomKeys: '100k случайных',
      vcpuPair: '1 пара vCPU',
      vcpuPairs: 'пар vCPU',
      batchKeys: 'ключей',
      staleZeroNote:
        '120с проба при записи (Uniform): 0 устаревших записей у pg_local_cache (82 565 read/s + 108 580 write/s) против 2 у Valkey cache-aside. В Zipf-пробе клиент прервался на старте из-за несовпадения проверки.',
      soakNote:
        'Часовой смешанный прогон (252M MGET + 72M UPDATE): рост RssAnon воркеров не превысил 44 КБ.',
    },
    mechanisms: {
      heading: 'Устроен под модель памяти PostgreSQL',
      lead: 'Вся память выделяется при старте postmaster. При нехватке места запросы уходят в обычный SQL вместо OOM.',
      items: [
        {
          title: '64-партиционная slab-арена',
          body: 'Страницы по 64 KiB с классами блоков 256 B–16 KiB, независимые LWLock и контроль целостности CRC32C.',
          linkText: 'Память и настройки (GUC)',
          href: '/ru/docs/TECHNICAL#shared-memory-and-configuration',
        },
        {
          title: 'Барьеры до коммита',
          body: 'ALWAYS-триггеры и RegisterXactCallback помечают dirty-ключи до коммита, не давая параллельному чтению вернуть старую строку.',
          linkText: 'Модель консистентности',
          href: '/ru/docs/cache-invalidation',
        },
        {
          title: 'Отложенные блокировки',
          body: 'Если AccessShareLock занят, воркер переносит только этого клиента в ограниченную очередь, не тормозя остальных на том же цикле.',
          linkText: 'Детали пути чтения',
          href: '/ru/docs/TECHNICAL#deferred-misses-and-lock-deadlines',
        },
      ],
    },
    fit: {
      heading: 'Где это даёт выигрыш, а где лучше оставить SQL',
      lead: 'pg_local_cache ускоряет чтение целых строк по первичному ключу через RESP2. Всё остальное остаётся на SQL.',
      compareLink: 'Сравнить shared_buffers, Redis и pg_local_cache',
      goodTitle: 'Подходит хорошо',
      goodItems: [
        'Частые чтения одиночных строк и батчей по первичному ключу',
        'Горячий набор строк, умещающийся в фиксированный бюджет памяти',
        'Нагрузка READ COMMITTED, где важна автоматическая инвалидация при записи',
        'Сервисы, готовые читать по RESP2 через loopback или mTLS',
      ],
      skipTitle: 'Оставьте SQL или Redis',
      skipItems: [
        'JOIN, диапазоны, агрегаты и выборки отдельных колонок',
        'Партиционированные, наследуемые, RLS- или foreign-таблицы',
        'Управляемый Postgres без поддержки сторонних C-расширений',
        'Эфемерные ключи с TTL, счётчики, очереди и pub/sub',
      ],
    },
    blog: {
      heading: 'Инженерные заметки',
      lead: 'Гонки прогрева кэша, сохранение порядка в батчах и честная методика замеров.',
      allLink: 'Все заметки',
      readLink: 'Читать',
      feedLink: 'Atom-лента',
      topics: {
        correctness: 'Корректность',
        performance: 'Производительность',
        application: 'Приложения',
      },
      posts: [
        {
          slug: 'row-cache-inside-postgresql',
          title: 'Cache-aside без гонки: кэш строк внутри PostgreSQL и результаты измерений',
          description:
            'pg_local_cache 3.1.0 хранит горячие строки в общей памяти PostgreSQL и отдаёт их по RESP. Сравнение с Valkey и prepared SQL, без устаревших строк.',
          topic: 'performance',
          date: '2026-10-12',
        },
        {
          slug: 'cache-aside-late-fill',
          title: 'Гонка запоздалого заполнения в PostgreSQL cache-aside',
          description:
            'Почему удаление ключа при записи всё равно оставляет окно для старых данных и как от него защищают барьеры публикации.',
          topic: 'correctness',
          date: '2026-10-04',
        },
        {
          slug: 'ordered-batch-reads',
          title: 'Порядок ключей и дубликаты при пакетном чтении строк',
          description:
            'Почему SQL IN / ANY ломает порядок батча, как это решает WITH ORDINALITY и что гарантирует RESP MGET.',
          topic: 'application',
          date: '2026-10-04',
        },
        {
          slug: 'measure-postgresql-row-cache',
          title: 'Как честно измерить кэш строк PostgreSQL',
          description:
            'Уравниваем контракты выдачи, меняем по одному параметру и воспроизводим замеры 3.1.0 через bench/.',
          topic: 'performance',
          date: '2026-10-07',
        },
      ],
    },
    docBar: {
      docsRoot: 'Документация',
      copyPage: 'Копировать страницу',
      copiedPage: 'Скопировано',
    },
    footer: {
      summary: 'PostgreSQL 14–18 · C-расширение (v3.1.0) · Лицензия MIT',
      releases: 'Релизы',
      license: 'MIT',
    },
  },
  de: {
    lang: 'de',
    label: 'Deutsch',
    prefix: '/de',
    ogLocale: 'de_DE',
    hero: {
      line1: 'Ein Shared-Memory-Zeilencache',
      line2: 'direkt in PostgreSQL.',
      subtitle:
        'Authentifiziertes RESP2 MGET mit bis zu 210k req/s pro Kern. Normale Postgres-Commits setzen automatisch Schreibbarrieren und invalidieren betroffene Zeilen.',
      ctaPrimary: 'Erste Schritte',
      ctaSecondary: 'Benchmarks',
    },
    showcase: {
      ariaLabel: 'Beispiele für pg_local_cache',
      copy: 'Kopieren',
      copied: 'Kopiert',
      footerNote: 'Hit: 210k req/s pro festem Kern · 0 veraltete Treffer nach Commit',
    },
    trace: {
      heading: 'Zwei Lesepfade unter einer Commit-Barriere',
      lead: 'Cache-Treffer umgehen die SQL-Ausführung. Schreibvorgänge registrieren geänderte Schlüssel vor dem Commit, damit späte Misses keine alten Zeilen schreiben.',
      tabRead: 'Schneller Lesepfad',
      tabWrite: 'Schreiben & Rollback',
      readTitle: 'RESP MGET Lesepfad und Single-Flight-Laden',
      readDesc:
        'Der Client sendet authentifiziertes RESP2 MGET. Ein Partitions-LWLock prüft den Index; Treffer kommen direkt aus der 64-KiB-Slab-Arena, Misses laden über SPI mit Fence-Prüfung.',
      writeTitle: 'Pre-Commit-Trigger-Barriere und Rollback',
      writeDesc:
        'Zeilentrigger sammeln geänderte Schlüssel transaktionslokal. RegisterXactCallback setzt Pre-Commit-Marker; ein Rollback verwirft den lokalen Zustand.',
      clientLabel: 'RESP2 MGET',
      indexLabel: 'Partitions-LWLock',
      hitTitle: 'Slab-Treffer (0 Allokationen)',
      hitSub: 'CRC32C + TupleDesc geprüft',
      missTitle: 'Single-Flight SPI',
      missSub: 'Fence-Generation geprüft',
      writerLabel: 'SQL UPDATE / DELETE',
      fenceLabel: 'XactCallback Pre-Commit',
      commitOutcome: 'COMMIT: Key-Marker blockiert veraltetes Füllen',
      rollbackOutcome: 'ROLLBACK: Lokale Dirty-Keys verworfen',
      readCaption:
        'Einzelne int/text/uuid-Schlüssel werden direkt aus der 64-KiB-Arena bedient. Zeilen über 16 KiB gehen direkt über PostgreSQL.',
      writeCaption:
        'Schreiber nehmen keinen globalen Cache-Lock. Bei vollem Marker-Budget weitet sich die Barriere auf die Relation und notfalls global aus.',
      learnMore: 'Wie Invalidierung funktioniert',
    },
    bench: {
      heading: 'Gemessen gegen Valkey und Prepared SQL',
      lead: 'Finaler Build 3.1.0 (c431bcc) auf zwei 16-vCPU Xeon Gold 6354 VMs über 10 GbE.',
      pinnedLabel: '1 fester physischer Kern (2 vCPU) · 256 Go/pgx-Clients · Hot-Key · 1-Key MGET',
      unitReqS: 'req/s',
      pglcLabel: 'pg_local_cache (RESP2 MGET)',
      valkey1Label: 'Valkey (io-threads=1)',
      valkey2nLabel: 'Valkey (io-threads=2)',
      sqlLabel: 'Prepared SQL (ANY)',
      footnote:
        'Mediane aus docs/benchmarks/3.1.0/read-per-core.jsonl. Auf 1 Kern erreichte Valkey io-threads=1 180k req/s bei 0,85 Server-vCPU gegenüber 1,99 vCPU.',
      exploreLink: 'Alle 3.1.0 Benchmarks ansehen',
      exploreHeading: 'Interaktive 3.1.0 Benchmark-Übersicht',
      tabPinned: 'Feste vCPU-Paare',
      tabAllCores: 'Alle 16 vCPUs',
      tabWriteOverhead: 'Schreib-Overhead',
      tabSafety: 'Stale-Proben & 1h-Dauertest',
      colWorkload: 'Workload',
      colPglc: 'pg_local_cache',
      colValkey1: 'Valkey io=1',
      colValkey2n: 'Valkey io=2N',
      colValkey8: 'Valkey io=8',
      colSql: 'Prepared SQL',
      colOp: 'Operation',
      colClients: 'Clients',
      colSyncCommit: 'sync_commit',
      colPlain: 'Normale Tabelle',
      colValkeyDel: 'Tabelle + Valkey DEL',
      hotKeys: 'Hot-Key',
      randomKeys: '100k zufällig',
      vcpuPair: '1 vCPU-Paar',
      vcpuPairs: 'vCPU-Paare',
      batchKeys: 'Keys',
      staleZeroNote:
        '120s Uniform-Probe: 0 veraltete Einträge bei pg_local_cache (82.565 reads/s + 108.580 writes/s) gegenüber 2 bei Valkey Cache-Aside. Der Zipf-Reader brach beim Start wegen Ergebnisabweichung ab.',
      soakNote:
        '1-Stunden-Dauertest (252M MGET + 72M UPDATE): Worker-RssAnon-Wachstum blieb bei maximal 44 kB.',
    },
    mechanisms: {
      heading: 'Gebaut für PostgreSQL Shared Memory',
      lead: 'Feste Speicherallokation beim Postmaster-Start schützt vor OOM-Abbrüchen bei Lastspitzen.',
      items: [
        {
          title: '64-Partitionen-Slab-Arena',
          body: '64-KiB-Seiten mit Größenklassen von 256 B–16 KiB, unabhängigen Partitions-LWLocks und CRC32C-Prüfung.',
          linkText: 'Speicherlayout & GUCs',
          href: '/de/docs/TECHNICAL#shared-memory-and-configuration',
        },
        {
          title: 'Pre-Commit-Fences',
          body: 'Erweiterungseigene ALWAYS-Trigger und RegisterXactCallback schützen geänderte Schlüssel vor veralteten SPI-Fills.',
          linkText: 'Konsistenzmodell',
          href: '/de/docs/cache-invalidation',
        },
        {
          title: 'Verzögerte Lock-Misses',
          body: 'Ist AccessShareLock belegt, wartet nur der betroffene Client in einer begrenzten Queue, während andere Clients weiterlaufen.',
          linkText: 'Details zum Lesepfad',
          href: '/de/docs/TECHNICAL#deferred-misses-and-lock-deadlines',
        },
      ],
    },
    fit: {
      heading: 'Wann es gewinnt — und wann SQL besser bleibt',
      lead: 'pg_local_cache beschleunigt ganze Primärschlüssel-Zeilen über RESP2. Alles andere bleibt reguläres SQL.',
      compareLink: 'shared_buffers, Redis und pg_local_cache vergleichen',
      goodTitle: 'Geeignet für',
      goodItems: [
        'Häufige Einzel- oder Batch-Abfragen per Primärschlüssel',
        'Heiße Arbeitsmengen innerhalb eines festen RAM-Budgets',
        'READ COMMITTED Workloads mit automatischer Schreib-Invalidierung',
        'Dienste mit RESP2-Anbindung über Loopback oder mTLS',
      ],
      skipTitle: 'SQL oder Redis behalten für',
      skipItems: [
        'Joins, Bereichsabfragen, Aggregate oder Teilprojektionen',
        'Partitionierte, vererbte, RLS-geschützte oder Foreign-Tabellen',
        'Managed PostgreSQL ohne eigene C-Extensions',
        'Flüchtige TTL-Daten, Zähler, Queues oder Pub/Sub',
      ],
    },
    blog: {
      heading: 'Technik-Notizen',
      lead: 'Wann veraltete Fills entstehen, warum IN/ANY die Reihenfolge verliert und wie man sauber misst.',
      allLink: 'Alle Artikel',
      readLink: 'Lesen',
      feedLink: 'Atom-Feed',
      topics: {
        correctness: 'Korrektheit',
        performance: 'Performance',
        application: 'Anwendungsdesign',
      },
      posts: [
        {
          slug: 'row-cache-inside-postgresql',
          title: 'Cache-aside ohne Race Condition: Zeilen-Cache in PostgreSQL im Messvergleich',
          description:
            'pg_local_cache 3.1.0 hält heiße Zeilen im PostgreSQL Shared Memory und liefert sie per RESP. Vergleich mit Valkey und Prepared SQL ohne veraltete Zeilen.',
          topic: 'performance',
          date: '2026-10-12',
        },
        {
          slug: 'cache-aside-late-fill',
          title: 'Die Late-Fill-Race-Condition im PostgreSQL Cache-Aside',
          description:
            'Warum das Löschen beim Schreiben dennoch alte Werte liefern kann und wie Fences dies verhindern.',
          topic: 'correctness',
          date: '2026-10-04',
        },
        {
          slug: 'ordered-batch-reads',
          title: 'Reihenfolge und Duplikate bei Batch-Zeilenabfragen',
          description:
            'Warum SQL IN / ANY die Reihenfolge mischt, wie WITH ORDINALITY hilft und was RESP MGET garantiert.',
          topic: 'application',
          date: '2026-10-04',
        },
        {
          slug: 'measure-postgresql-row-cache',
          title: 'Einen PostgreSQL-Zeilencache ohne Selbsttäuschung messen',
          description:
            'Ergebnisverträge angleichen, jeweils eine Dimension variieren und 3.1.0-Werte mit bench/ reproduzieren.',
          topic: 'performance',
          date: '2026-10-07',
        },
      ],
    },
    docBar: {
      docsRoot: 'Dokumentation',
      copyPage: 'Seite kopieren',
      copiedPage: 'Kopiert',
    },
    footer: {
      summary: 'PostgreSQL 14–18 · C-Erweiterung (v3.1.0) · MIT-Lizenz',
      releases: 'Releases',
      license: 'MIT',
    },
  },
  es: {
    lang: 'es',
    label: 'Español',
    prefix: '/es',
    ogLocale: 'es_ES',
    hero: {
      line1: 'Caché de filas en memoria compartida',
      line2: 'dentro de PostgreSQL.',
      subtitle:
        'Consultas RESP2 MGET autenticadas de hasta 210k req/s por núcleo. Los commits de Postgres cercan e invalidan automáticamente las filas modificadas.',
      ctaPrimary: 'Empezar',
      ctaSecondary: 'Benchmarks',
    },
    showcase: {
      ariaLabel: 'Ejemplos de uso de pg_local_cache',
      copy: 'Copiar',
      copied: 'Copiado',
      footerNote: 'Hit: 210k req/s por núcleo fijo · 0 lecturas obsoletas al hacer commit',
    },
    trace: {
      heading: 'Dos rutas de lectura bajo una misma barrera de commit',
      lead: 'Los aciertos evitan el planificador SQL. Las escrituras registran claves sucias antes del commit para impedir rellenos tardíos con datos antiguos.',
      tabRead: 'Ruta rápida de lectura',
      tabWrite: 'Escritura y rollback',
      readTitle: 'Ruta RESP MGET y carga single-flight en fallos',
      readDesc:
        'La aplicación envía RESP2 MGET autenticado. El LWLock de partición consulta el índice; un acierto serializa desde la arena slab de 64 KiB y un fallo lee por SPI validando la generación.',
      writeTitle: 'Barrera pre-commit de triggers y preservación ante rollback',
      writeDesc:
        'Los triggers registran claves sucias en la transacción. RegisterXactCallback publica marcadores pre-commit; ROLLBACK descarta el estado local.',
      clientLabel: 'RESP2 MGET',
      indexLabel: 'LWLock partición',
      hitTitle: 'Acierto Slab (0 allocs)',
      hitSub: 'CRC32C y TupleDesc verificados',
      missTitle: 'SPI Single-Flight',
      missSub: 'Generación de barrera verificada',
      writerLabel: 'SQL UPDATE / DELETE',
      fenceLabel: 'XactCallback Pre-Commit',
      commitOutcome: 'COMMIT: el marcador bloquea rellenos obsoletos',
      rollbackOutcome: 'ROLLBACK: estado sucio local descartado',
      readCaption:
        'Claves simples int/text/uuid salen directo de la arena de 64 KiB. Filas mayores a 16 KiB leen directo de PostgreSQL.',
      writeCaption:
        'Las escrituras no toman un bloqueo global de caché. Si faltan ranuras de marcadores, la barrera se amplía a la relación o globalmente.',
      learnMore: 'Cómo funciona la invalidación',
    },
    bench: {
      heading: 'Medido frente a Valkey y SQL preparado',
      lead: 'Compilación final 3.1.0 (c431bcc) en dos VMs Xeon Gold 6354 de 16 vCPU sobre 10 GbE.',
      pinnedLabel: '1 núcleo físico fijo (2 vCPU) · 256 clientes Go/pgx · clave caliente · MGET de 1 clave',
      unitReqS: 'req/s',
      pglcLabel: 'pg_local_cache (RESP2 MGET)',
      valkey1Label: 'Valkey (io-threads=1)',
      valkey2nLabel: 'Valkey (io-threads=2)',
      sqlLabel: 'SQL preparado (ANY)',
      footnote:
        'Medianas de docs/benchmarks/3.1.0/read-per-core.jsonl. Con 1 núcleo, Valkey io-threads=1 alcanzó 180k req/s usando 0.85 vCPU frente a 1.99 vCPU.',
      exploreLink: 'Explorar resultados completos 3.1.0',
      exploreHeading: 'Explorador de benchmarks 3.1.0',
      tabPinned: 'Pares vCPU fijos',
      tabAllCores: 'Todos los 16 vCPU',
      tabWriteOverhead: 'Sobrecarga de escritura',
      tabSafety: 'Sondas stale y 1h soak',
      colWorkload: 'Carga',
      colPglc: 'pg_local_cache',
      colValkey1: 'Valkey io=1',
      colValkey2n: 'Valkey io=2N',
      colValkey8: 'Valkey io=8',
      colSql: 'SQL preparado',
      colOp: 'Operación',
      colClients: 'Clientes',
      colSyncCommit: 'sync_commit',
      colPlain: 'Tabla simple',
      colValkeyDel: 'Tabla + Valkey DEL',
      hotKeys: 'Clave caliente',
      randomKeys: '100k aleatorias',
      vcpuPair: '1 par vCPU',
      vcpuPairs: 'pares vCPU',
      batchKeys: 'claves',
      staleZeroNote:
        'Sonda Uniform de 120s: 0 entradas obsoletas en pg_local_cache (82,565 lecturas/s + 108,580 escrituras/s) frente a 2 en Valkey cache-aside. El lector Zipf abortó al inicio por discrepancia del arnés.',
      soakNote:
        'Prueba mixta de 1 hora (252M MGET + 72M UPDATE): crecimiento de RssAnon limitado a 44 kB.',
    },
    mechanisms: {
      heading: 'Diseñado sobre la memoria compartida de PostgreSQL',
      lead: 'Toda la memoria se reserva al arrancar el postmaster para evitar errores OOM bajo picos de tráfico.',
      items: [
        {
          title: 'Arena slab en 64 particiones',
          body: 'Páginas de 64 KiB con clases de 256 B–16 KiB, LWLocks independientes y suma de verificación CRC32C.',
          linkText: 'Memoria y ajustes GUC',
          href: '/es/docs/TECHNICAL#shared-memory-and-configuration',
        },
        {
          title: 'Barreras pre-commit',
          body: 'Triggers ALWAYS y RegisterXactCallback marcan claves sucias antes del commit para evitar lecturas obsoletas.',
          linkText: 'Modelo de consistencia',
          href: '/es/docs/cache-invalidation',
        },
        {
          title: 'Fallos diferidos sin bloqueo',
          body: 'Si AccessShareLock está ocupado, solo ese cliente pasa a una cola acotada mientras el resto continúa.',
          linkText: 'Detalles de lectura',
          href: '/es/docs/TECHNICAL#deferred-misses-and-lock-deadlines',
        },
      ],
    },
    fit: {
      heading: 'Cuándo conviene y cuándo mantener SQL',
      lead: 'pg_local_cache acelera filas completas por clave primaria vía RESP2. Todo lo demás sigue en SQL.',
      compareLink: 'Comparar shared_buffers, Redis y pg_local_cache',
      goodTitle: 'Encaja bien',
      goodItems: [
        'Lecturas frecuentes por clave primaria o lotes ordenados',
        'Conjunto caliente que cabe en un presupuesto fijo de memoria',
        'Cargas READ COMMITTED con invalidación automática al escribir',
        'Servicios capaces de usar RESP2 sobre loopback o mTLS',
      ],
      skipTitle: 'Mantén SQL o Redis',
      skipItems: [
        'Joins, rangos, agregaciones o proyecciones parciales',
        'Tablas particionadas, heredadas, con RLS o foráneas',
        'PostgreSQL gestionado sin extensiones nativas en C',
        'Claves efímeras con TTL, contadores, colas o pub/sub',
      ],
    },
    blog: {
      heading: 'Notas de ingeniería',
      lead: 'Carreras de relleno tardío, orden en lotes y cómo medir sin sesgos.',
      allLink: 'Todas las notas',
      readLink: 'Leer nota',
      feedLink: 'Feed Atom',
      topics: {
        correctness: 'Corrección',
        performance: 'Rendimiento',
        application: 'Diseño de aplicaciones',
      },
      posts: [
        {
          slug: 'row-cache-inside-postgresql',
          title: 'Cache-aside sin carreras: caché de filas dentro de PostgreSQL, medido',
          description:
            'pg_local_cache 3.1.0 guarda filas frecuentes en memoria compartida de PostgreSQL y las sirve por RESP. Comparación con Valkey y SQL preparado, sin filas obsoletas.',
          topic: 'performance',
          date: '2026-10-12',
        },
        {
          slug: 'cache-aside-late-fill',
          title: 'La carrera de relleno tardío en PostgreSQL cache-aside',
          description:
            'Por qué borrar una clave al escribir sigue exponiendo datos antiguos y cómo lo evitan las barreras.',
          topic: 'correctness',
          date: '2026-10-04',
        },
        {
          slug: 'ordered-batch-reads',
          title: 'Preservar orden y duplicados en lecturas por lote',
          description:
            'Por qué SQL IN / ANY desordena lotes, cómo lo corrige WITH ORDINALITY y qué garantiza RESP MGET.',
          topic: 'application',
          date: '2026-10-04',
        },
        {
          slug: 'measure-postgresql-row-cache',
          title: 'Medir una caché de filas de PostgreSQL sin engañarse',
          description:
            'Igualar contratos de salida, aislar variables y reproducir las cifras 3.1.0 con bench/.',
          topic: 'performance',
          date: '2026-10-07',
        },
      ],
    },
    docBar: {
      docsRoot: 'Docs',
      copyPage: 'Copiar página',
      copiedPage: 'Copiado',
    },
    footer: {
      summary: 'PostgreSQL 14–18 · Extensión C (v3.1.0) · Licencia MIT',
      releases: 'Versiones',
      license: 'MIT',
    },
  },
  fr: {
    lang: 'fr',
    label: 'Français',
    prefix: '/fr',
    ogLocale: 'fr_FR',
    hero: {
      line1: 'Un cache de lignes en mémoire partagée',
      line2: 'dans PostgreSQL.',
      subtitle:
        'Lectures RESP2 MGET authentifiées jusqu’à 210k req/s par cœur. Les commits Postgres posent automatiquement des barrières et invalident les lignes modifiées.',
      ctaPrimary: 'Démarrer',
      ctaSecondary: 'Benchmarks',
    },
    showcase: {
      ariaLabel: 'Exemples d’utilisation pg_local_cache',
      copy: 'Copier',
      copied: 'Copié',
      footerNote: 'Hit : 210k req/s par cœur dédié · 0 lecture obsolète après commit',
    },
    trace: {
      heading: 'Deux chemins de lecture sous une même barrière de commit',
      lead: 'Les succès contournent l’exécuteur SQL. Les écritures marquent les clés modifiées avant le commit pour empêcher tout remplissage tardif périmé.',
      tabRead: 'Chemin rapide de lecture',
      tabWrite: 'Écriture & rollback',
      readTitle: 'Lecture RESP MGET et chargement single-flight sur miss',
      readDesc:
        'Le client envoie un RESP2 MGET authentifié. Le LWLock de partition interroge l’index ; un hit sérialise depuis l’arène slab de 64 Kio, un miss passe par SPI sous contrôle de génération.',
      writeTitle: 'Barrière pré-commit par trigger et préservation au rollback',
      writeDesc:
        'Les triggers collectent les clés modifiées localement. RegisterXactCallback publie les marqueurs avant commit ; ROLLBACK abandonne l’état local.',
      clientLabel: 'RESP2 MGET',
      indexLabel: 'LWLock partition',
      hitTitle: 'Hit Slab (0 alloc)',
      hitSub: 'CRC32C + TupleDesc vérifiés',
      missTitle: 'SPI Single-Flight',
      missSub: 'Génération de barrière vérifiée',
      writerLabel: 'SQL UPDATE / DELETE',
      fenceLabel: 'XactCallback Pré-Commit',
      commitOutcome: 'COMMIT : le marqueur bloque tout remplissage périmé',
      rollbackOutcome: 'ROLLBACK : état sale local abandonné',
      readCaption:
        'Les clés simples int/text/uuid sont servies directement depuis l’arène 64 Kio. Les lignes > 16 Kio passent par PostgreSQL.',
      writeCaption:
        'Les écritures ne prennent aucun verrou global sur le cache. En cas de saturation des marqueurs, la barrière s’élargit à la relation puis globalement.',
      learnMore: 'Fonctionnement de l’invalidation',
    },
    bench: {
      heading: 'Mesuré face à Valkey et au SQL préparé',
      lead: 'Build final 3.1.0 (c431bcc) sur deux VMs Xeon Gold 6354 16 vCPU via 10 GbE.',
      pinnedLabel: '1 cœur physique dédié (2 vCPU) · 256 clients Go/pgx · clé chaude · MGET 1 clé',
      unitReqS: 'req/s',
      pglcLabel: 'pg_local_cache (RESP2 MGET)',
      valkey1Label: 'Valkey (io-threads=1)',
      valkey2nLabel: 'Valkey (io-threads=2)',
      sqlLabel: 'SQL préparé (ANY)',
      footnote:
        'Médianes issues de docs/benchmarks/3.1.0/read-per-core.jsonl. Sur 1 cœur, Valkey io-threads=1 atteint 180k req/s avec 0,85 vCPU serveur contre 1,99 vCPU.',
      exploreLink: 'Explorer les benchmarks 3.1.0 complets',
      exploreHeading: 'Explorateur de benchmarks 3.1.0',
      tabPinned: 'Paires vCPU dédiées',
      tabAllCores: 'Tous les 16 vCPU',
      tabWriteOverhead: 'Surcoût en écriture',
      tabSafety: 'Sondes stale & soak 1h',
      colWorkload: 'Charge',
      colPglc: 'pg_local_cache',
      colValkey1: 'Valkey io=1',
      colValkey2n: 'Valkey io=2N',
      colValkey8: 'Valkey io=8',
      colSql: 'SQL préparé',
      colOp: 'Opération',
      colClients: 'Clients',
      colSyncCommit: 'sync_commit',
      colPlain: 'Table standard',
      colValkeyDel: 'Table + Valkey DEL',
      hotKeys: 'Clé chaude',
      randomKeys: '100k aléatoires',
      vcpuPair: '1 paire vCPU',
      vcpuPairs: 'paires vCPU',
      batchKeys: 'clés',
      staleZeroNote:
        'Sonde Uniform 120s : 0 entrée obsolète pour pg_local_cache (82 565 lect/s + 108 580 écr/s) contre 2 pour Valkey cache-aside. Le lecteur Zipf a échoué au contrôle initial.',
      soakNote:
        'Test d’endurance mixte 1h (252M MGET + 72M UPDATE) : croissance RssAnon bornée à 44 Kio.',
    },
    mechanisms: {
      heading: 'Conçu pour la mémoire partagée PostgreSQL',
      lead: 'Toute la mémoire est pré-allouée au démarrage du postmaster pour replier proprement vers SQL en cas de pic.',
      items: [
        {
          title: 'Arène slab à 64 partitions',
          body: 'Pages de 64 Kio par classes de 256 o–16 Kio, LWLocks indépendants et vérification CRC32C.',
          linkText: 'Mémoire et paramètres GUC',
          href: '/fr/docs/TECHNICAL#shared-memory-and-configuration',
        },
        {
          title: 'Barrières pré-commit',
          body: 'Triggers ALWAYS et RegisterXactCallback protègent les clés modifiées avant le commit contre les remplissages concurrents.',
          linkText: 'Modèle de cohérence',
          href: '/fr/docs/cache-invalidation',
        },
        {
          title: 'Misses différés sous verrou',
          body: 'Si AccessShareLock est occupé, seul le client bloqué passe en file bornée sans figer les autres connexions.',
          linkText: 'Détails du chemin de lecture',
          href: '/fr/docs/TECHNICAL#deferred-misses-and-lock-deadlines',
        },
      ],
    },
    fit: {
      heading: 'Où il excelle — et où garder SQL',
      lead: 'pg_local_cache sert des lignes entières par clé primaire en RESP2. Tout le reste reste du SQL ordinaire.',
      compareLink: 'Comparer shared_buffers, Redis et pg_local_cache',
      goodTitle: 'Adapté pour',
      goodItems: [
        'Lectures répétées par clé primaire ou par lots ordonnés',
        'Jeu de données chaud tenant dans un budget mémoire fixe',
        'Charges READ COMMITTED exigeant une invalidation à l’écriture',
        'Services pouvant parler RESP2 en loopback ou mTLS',
      ],
      skipTitle: 'Garder SQL ou Redis pour',
      skipItems: [
        'Jointures, plages, agrégats ou projections partielles',
        'Tables partitionnées, héritées, avec RLS ou étrangères',
        'PostgreSQL managé bloquant les extensions C natives',
        'Clés TTL éphémères, compteurs, files ou pub/sub',
      ],
    },
    blog: {
      heading: 'Notes d’ingénierie',
      lead: 'Races de remplissage tardif, ordre des lots et méthode de mesure.',
      allLink: 'Tous les articles',
      readLink: 'Lire',
      feedLink: 'Flux Atom',
      topics: {
        correctness: 'Cohérence',
        performance: 'Performances',
        application: 'Conception',
      },
      posts: [
        {
          slug: 'row-cache-inside-postgresql',
          title: 'Cache-aside sans course : le cache de lignes dans PostgreSQL à l’épreuve des mesures',
          description:
            'pg_local_cache 3.1.0 garde les lignes fréquentes en mémoire partagée PostgreSQL et les sert via RESP. Comparaison avec Valkey et SQL préparé, sans lignes obsolètes.',
          topic: 'performance',
          date: '2026-10-12',
        },
        {
          slug: 'cache-aside-late-fill',
          title: 'La course au remplissage tardif en PostgreSQL cache-aside',
          description:
            'Pourquoi supprimer une clé à l’écriture laisse encore passer des valeurs périmées et comment les barrières bloquent la race.',
          topic: 'correctness',
          date: '2026-10-04',
        },
        {
          slug: 'ordered-batch-reads',
          title: 'Préserver l’ordre et les doublons dans les lectures par lot',
          description:
            'Pourquoi SQL IN / ANY brouille l’ordre, comment WITH ORDINALITY le restaure et ce que garantit RESP MGET.',
          topic: 'application',
          date: '2026-10-04',
        },
        {
          slug: 'measure-postgresql-row-cache',
          title: 'Mesurer un cache de lignes PostgreSQL sans biais',
          description:
            'Aligner les contrats de réponse, isoler chaque variable et reproduire les chiffres 3.1.0 avec bench/.',
          topic: 'performance',
          date: '2026-10-07',
        },
      ],
    },
    docBar: {
      docsRoot: 'Docs',
      copyPage: 'Copier la page',
      copiedPage: 'Copié',
    },
    footer: {
      summary: 'PostgreSQL 14–18 · Extension C (v3.1.0) · Licence MIT',
      releases: 'Versions',
      license: 'MIT',
    },
  },
  zh: {
    lang: 'zh',
    label: '简体中文',
    prefix: '/zh',
    ogLocale: 'zh_CN',
    hero: {
      line1: '共享内存行缓存',
      line2: '内建于 PostgreSQL。',
      subtitle:
        '通过带认证的 RESP2 MGET 实现单核 210k req/s 主键读取。普通 Postgres 事务提交时自动设立屏障并使受影响行失效。',
      ctaPrimary: '快速开始',
      ctaSecondary: '性能基准',
    },
    showcase: {
      ariaLabel: 'pg_local_cache 使用示例',
      copy: '复制',
      copied: '已复制',
      footerNote: '命中：单核 210k req/s · 提交后 0 过期脏读',
    },
    trace: {
      heading: '同一提交屏障下的两条读取路径',
      lead: '缓存命中完全绕过 SQL 执行；写事务在提交前登记脏键，阻止并发未命中将旧行回填进缓存。',
      tabRead: '快速读取路径',
      tabWrite: '并发写入与回滚',
      readTitle: 'RESP MGET 读取与 Single-Flight 未命中路径',
      readDesc:
        '客户端发送带认证的 RESP2 MGET。分区 LWLock 检查开放寻址索引；命中直接从 64 KiB Slab 内存池零拷贝序列化返回，未命中由 SPI 在屏障代数校验下回源。',
      writeTitle: '提交前触发器屏障与回滚保留',
      writeDesc:
        '行触发器在事务本地收集去重后的脏键。RegisterXactCallback 在提交前发布脏标记；ROLLBACK 直接丢弃本地脏键状态。',
      clientLabel: 'RESP2 MGET',
      indexLabel: '分区 LWLock',
      hitTitle: 'Slab 命中 (0 分配)',
      hitSub: 'CRC32C 与 TupleDesc 校验',
      missTitle: 'Single-Flight SPI',
      missSub: '校验读取屏障代数',
      writerLabel: 'SQL UPDATE / DELETE',
      fenceLabel: 'XactCallback 提交前屏障',
      commitOutcome: 'COMMIT：脏标记阻断过期回填',
      rollbackOutcome: 'ROLLBACK：丢弃本地脏键状态',
      readCaption:
        '单列 int/text/uuid 主键命中直接从 64 KiB 内存池返回；超过 16 KiB 的行绕过缓存直接由 PostgreSQL 返回。',
      writeCaption:
        '写事务无需获取全局缓存锁。当脏标记槽位耗尽时，屏障会按表级乃至全局级别自动降级放宽。',
      learnMore: '了解失效机制',
    },
    bench: {
      heading: '与 Valkey 及 Prepared SQL 的实测对比',
      lead: '基于 3.1.0 终版构建 (c431bcc)，在两台 16-vCPU Xeon Gold 6354 10 GbE 虚拟机上实测。',
      pinnedLabel: '绑定 1 个物理核 (2 vCPU) · 256 Go/pgx 客户端 · 热点键 · 单键 MGET',
      unitReqS: 'req/s',
      pglcLabel: 'pg_local_cache (RESP2 MGET)',
      valkey1Label: 'Valkey (io-threads=1)',
      valkey2nLabel: 'Valkey (io-threads=2)',
      sqlLabel: 'Prepared SQL (ANY)',
      footnote:
        '中位数取自 docs/benchmarks/3.1.0/read-per-core.jsonl。单核下 Valkey io-threads=1 达到 180k req/s，服务端仅消耗 0.85 vCPU（pg_local_cache 为 1.99 vCPU）。',
      exploreLink: '查看完整 3.1.0 基准数据',
      exploreHeading: '3.1.0 交互式基准数据面板',
      tabPinned: '绑定核心测试',
      tabAllCores: '全 16 vCPU 测试',
      tabWriteOverhead: '写入开销',
      tabSafety: '脏读探测与 1 小时压测',
      colWorkload: '负载类型',
      colPglc: 'pg_local_cache',
      colValkey1: 'Valkey io=1',
      colValkey2n: 'Valkey io=2N',
      colValkey8: 'Valkey io=8',
      colSql: 'Prepared SQL',
      colOp: '写操作',
      colClients: '并发数',
      colSyncCommit: 'sync_commit',
      colPlain: '普通表',
      colValkeyDel: '普通表 + Valkey DEL',
      hotKeys: '热点键',
      randomKeys: '100k 随机键',
      vcpuPair: '1 对 vCPU',
      vcpuPairs: '对 vCPU',
      batchKeys: '键',
      staleZeroNote:
        '120 秒 Uniform 脏读探测：pg_local_cache 为 0 过期条目（82,565 读/秒 + 108,580 写/秒），Valkey cache-aside 为 2 条。注：Zipf 读端在启动校验时因结果不一致中止（记录 0 次读取）。',
      soakNote:
        '1 小时混合稳定性压测（2.52 亿次 MGET + 7200 万次 UPDATE）：worker 进程 RssAnon 增长不超过 44 kB。',
    },
    mechanisms: {
      heading: '围绕 PostgreSQL 共享内存设计',
      lead: '所有内存结构在 postmaster 启动时定额分配，峰值压力下安全回退 SQL 而不会引发 OOM。',
      items: [
        {
          title: '64 分区 Slab 内存池',
          body: '64 KiB 页按 256 B–16 KiB 分级分配，每个分区拥有独立 LWLock 与 CRC32C 校验。',
          linkText: '内存布局与参数',
          href: '/zh/docs/TECHNICAL#shared-memory-and-configuration',
        },
        {
          title: '提交前写屏障',
          body: '扩展托管的 ALWAYS 触发器与 RegisterXactCallback 在提交前锁定脏键，防止并发 SPI 回填覆盖新行。',
          linkText: '一致性模型',
          href: '/zh/docs/cache-invalidation',
        },
        {
          title: '锁定未命中延后队列',
          body: '表级 AccessShareLock 繁忙时，仅将受阻客户端放入有界队列，同 worker 上其他连接不受阻塞。',
          linkText: '读取路径细节',
          href: '/zh/docs/TECHNICAL#deferred-misses-and-lock-deadlines',
        },
      ],
    },
    fit: {
      heading: '适用边界与选型建议',
      lead: 'pg_local_cache 专注于通过 RESP2 加速整行主键读取；其余场景请继续使用标准 SQL。',
      compareLink: '对比 shared_buffers、Redis 与 pg_local_cache',
      goodTitle: '适合的场景',
      goodItems: [
        '按主键高频读取单行或保序批量查询整行',
        '热点数据集可放入固定的共享内存预算中',
        '需要写入自动失效的 READ COMMITTED 业务',
        '可通过回环地址或 mTLS 使用 RESP2 的应用服务',
      ],
      skipTitle: '继续使用 SQL 或 Redis',
      skipItems: [
        '多表关联、范围扫描、聚合或仅查部分列',
        '分区表、继承表、启用 RLS 或外部表',
        '无法安装原生 C 扩展的托管 PostgreSQL',
        '带 TTL 的临时键、计数器、队列或 Pub/Sub',
      ],
    },
    blog: {
      heading: '工程笔记',
      lead: '延迟回填竞态、批量查询保序以及如何客观开展性能基准测试。',
      allLink: '全部文章',
      readLink: '阅读全文',
      feedLink: 'Atom 订阅',
      topics: {
        correctness: '正确性',
        performance: '性能',
        application: '应用设计',
      },
      posts: [
        {
          slug: 'row-cache-inside-postgresql',
          title: '无竞态的 cache-aside：PostgreSQL 内部行缓存实测',
          description:
            'pg_local_cache 3.1.0 将热点行保存在 PostgreSQL 共享内存中并通过 RESP 提供读取。对比 Valkey 与预编译 SQL，不返回过期行。',
          topic: 'performance',
          date: '2026-10-12',
        },
        {
          slug: 'cache-aside-late-fill',
          title: 'PostgreSQL Cache-Aside 中的延迟回填竞态',
          description:
            '为什么写入时删除缓存键仍可能读到旧值，以及发布代数屏障如何彻底消除该竞态。',
          topic: 'correctness',
          date: '2026-10-04',
        },
        {
          slug: 'ordered-batch-reads',
          title: '批量主键读取中的顺序与重复键保留',
          description:
            '为什么 SQL IN / ANY 会打乱输入顺序，WITH ORDINALITY 如何修复，以及 RESP MGET 的保序契约。',
          topic: 'application',
          date: '2026-10-04',
        },
        {
          slug: 'measure-postgresql-row-cache',
          title: '如何不带偏见地测量 PostgreSQL 行缓存',
          description:
            '对齐返回结果契约、一次仅改变一个变量，并用 bench/ 复现 3.1.0 基准数据。',
          topic: 'performance',
          date: '2026-10-07',
        },
      ],
    },
    docBar: {
      docsRoot: '文档',
      copyPage: '复制本页',
      copiedPage: '已复制',
    },
    footer: {
      summary: 'PostgreSQL 14–18 · C 扩展 (v3.1.0) · MIT 协议',
      releases: '版本发布',
      license: 'MIT',
    },
  },
}
