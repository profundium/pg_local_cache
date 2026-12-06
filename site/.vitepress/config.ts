import { defineConfig, type HeadConfig, type TransformContext } from 'vitepress'

const SITE_ORIGIN = 'https://profundium.github.io'
const REPO_URL = 'https://github.com/profundium/pg_local_cache'
const ALL_LOCALES = [
  { code: 'en', key: 'root', prefix: '', ogLocale: 'en_US', label: 'English' },
  { code: 'ru', key: 'ru', prefix: '/ru', ogLocale: 'ru_RU', label: 'Русский' },
  { code: 'de', key: 'de', prefix: '/de', ogLocale: 'de_DE', label: 'Deutsch' },
  { code: 'es', key: 'es', prefix: '/es', ogLocale: 'es_ES', label: 'Español' },
  { code: 'fr', key: 'fr', prefix: '/fr', ogLocale: 'fr_FR', label: 'Français' },
  { code: 'zh', key: 'zh', prefix: '/zh', ogLocale: 'zh_CN', label: '简体中文' },
] as const

function normalizeBase(raw?: string): string {
  if (!raw || raw === '/') return '/'
  const withLeading = raw.startsWith('/') ? raw : `/${raw}`
  return withLeading.endsWith('/') ? withLeading : `${withLeading}/`
}

const base = normalizeBase(process.env.DOCS_BASE ?? '/pg_local_cache/')
const canonicalRoot = `${SITE_ORIGIN}${base === '/' ? '' : base.replace(/\/$/, '')}`

function makeSidebar(prefix: string, labels: {
  start: string
  arch: string
  proto: string
  quickstart: string
  install: string
  upgrading: string
  caching: string
  invalidation: string
  technical: string
  resp: string
  benchmarks: string
}) {
  return [
    {
      text: labels.start,
      collapsed: false,
      items: [
        { text: labels.quickstart, link: `${prefix}/docs/QUICKSTART` },
        { text: labels.install, link: `${prefix}/docs/INSTALL_EXISTING` },
        { text: labels.upgrading, link: `${prefix}/docs/UPGRADING` },
      ],
    },
    {
      text: labels.arch,
      collapsed: false,
      items: [
        { text: labels.caching, link: `${prefix}/docs/postgresql-caching` },
        { text: labels.invalidation, link: `${prefix}/docs/cache-invalidation` },
        { text: labels.technical, link: `${prefix}/docs/TECHNICAL` },
      ],
    },
    {
      text: labels.proto,
      collapsed: false,
      items: [
        { text: labels.resp, link: `${prefix}/docs/resp` },
        { text: labels.benchmarks, link: `${prefix}/docs/BENCHMARKS` },
      ],
    },
  ]
}

function resolvePageLocale(relativePath: string) {
  const first = relativePath.split('/')[0]
  return ALL_LOCALES.find((l) => l.code !== 'en' && l.code === first) ?? ALL_LOCALES[0]
}

function relativePathToCleanSuffix(relativePath: string): string {
  let s = `/${relativePath}`
  for (const loc of ALL_LOCALES) {
    if (loc.prefix && s.startsWith(`${loc.prefix}/`)) {
      s = s.slice(loc.prefix.length)
      break
    }
  }
  s = s.replace(/\/index\.md$/, '/').replace(/\.md$/, '')
  return s === '' ? '/' : s
}

export default defineConfig({
  base,
  title: 'pg_local_cache',
  description:
    'PostgreSQL shared-memory row cache extension serving authenticated RESP2 MGET lookups with pre-commit write invalidation.',
  appearance: true,
  cleanUrls: true,
  lastUpdated: false,
  ignoreDeadLinks: [/\.jsonl$/],
  vite: {
    assetsInclude: ['**/*.jsonl'],
  },
  sitemap: {
    hostname: `${SITE_ORIGIN}/pg_local_cache/`,
  },

  head: [
    ['link', { rel: 'icon', type: 'image/svg+xml', href: `${base}favicon.svg` }],
    ['link', { rel: 'preconnect', href: 'https://fonts.googleapis.com' }],
    ['link', { rel: 'preconnect', href: 'https://fonts.gstatic.com', crossorigin: '' }],
    [
      'link',
      {
        rel: 'stylesheet',
        href: 'https://fonts.googleapis.com/css2?family=JetBrains+Mono:wght@400;500;600&family=Onest:wght@400;500;600;700&family=Source+Serif+4:ital,opsz,wght@1,8..60,400..600&display=swap',
      },
    ],
    ['script', { async: '', src: 'https://www.googletagmanager.com/gtag/js?id=G-MHQBYKWZ7W' }],
    [
      'script',
      {},
      `window.dataLayer=window.dataLayer||[];function gtag(){dataLayer.push(arguments);}gtag('js',new Date());gtag('config','G-MHQBYKWZ7W');`,
    ],
  ],

  markdown: {
    theme: {
      dark: 'github-dark-default',
      light: 'github-dark-default',
    },
  },

  themeConfig: {
    logo: { light: '/logo.svg', dark: '/logo-dark.svg', alt: 'pg_local_cache' },
    siteTitle: 'pg_local_cache',

    search: {
      provider: 'local',
      options: {
        detailedView: true,
      },
    },

    socialLinks: [{ icon: 'github', link: REPO_URL }],
  },

  locales: {
    root: {
      label: 'English',
      lang: 'en',
      themeConfig: {
        nav: [
          { text: 'Docs', link: '/docs/QUICKSTART', activeMatch: '^/docs/(?!BENCHMARKS)' },
          { text: 'Benchmarks', link: '/docs/BENCHMARKS', activeMatch: '^/docs/BENCHMARKS' },
          { text: 'Blog', link: '/blog/', activeMatch: '^/blog/' },
        ],
        sidebar: makeSidebar('', {
          start: 'Get started',
          arch: 'Architecture & consistency',
          proto: 'Protocol & performance',
          quickstart: 'Quickstart',
          install: 'Install on existing Postgres',
          upgrading: 'Upgrading (3.1.0 & 2.x)',
          caching: 'Caching paths compared',
          invalidation: 'Cache invalidation',
          technical: 'Technical reference',
          resp: 'RESP2 clients & batching',
          benchmarks: 'Benchmarks (3.1.0)',
        }),
        outline: { level: [2, 3], label: 'On this page' },
      },
    },
    ru: {
      label: 'Русский',
      lang: 'ru',
      themeConfig: {
        nav: [
          { text: 'Документация', link: '/ru/docs/QUICKSTART', activeMatch: '^/ru/docs/(?!BENCHMARKS)' },
          { text: 'Бенчмарки', link: '/ru/docs/BENCHMARKS', activeMatch: '^/ru/docs/BENCHMARKS' },
          { text: 'Блог', link: '/ru/blog/', activeMatch: '^/ru/blog/' },
        ],
        sidebar: makeSidebar('/ru', {
          start: 'Начало работы',
          arch: 'Архитектура и консистентность',
          proto: 'Протокол и производительность',
          quickstart: 'Быстрый старт',
          install: 'Установка на существующий Postgres',
          upgrading: 'Обновление (3.1.0 и 2.x)',
          caching: 'Сравнение путей кэширования',
          invalidation: 'Инвалидация кэша',
          technical: 'Технический справочник',
          resp: 'Клиенты RESP2 и батчи',
          benchmarks: 'Бенчмарки (3.1.0)',
        }),
        outline: { level: [2, 3], label: 'На этой странице' },
        docFooter: { prev: 'Назад', next: 'Далее' },
        darkModeSwitchLabel: 'Тема',
        returnToTopLabel: 'Наверх',
      },
    },
    de: {
      label: 'Deutsch',
      lang: 'de',
      themeConfig: {
        nav: [
          { text: 'Dokumentation', link: '/de/docs/QUICKSTART', activeMatch: '^/de/docs/(?!BENCHMARKS)' },
          { text: 'Benchmarks', link: '/de/docs/BENCHMARKS', activeMatch: '^/de/docs/BENCHMARKS' },
          { text: 'Blog', link: '/de/blog/', activeMatch: '^/de/blog/' },
        ],
        sidebar: makeSidebar('/de', {
          start: 'Einstieg',
          arch: 'Architektur & Konsistenz',
          proto: 'Protokoll & Performance',
          quickstart: 'Schnellstart',
          install: 'Bestehender Server',
          upgrading: 'Upgrade (3.1.0 & 2.x)',
          caching: 'Caching-Pfade im Vergleich',
          invalidation: 'Cache-Invalidierung',
          technical: 'Technische Referenz',
          resp: 'RESP2-Clients & Batches',
          benchmarks: 'Benchmarks (3.1.0)',
        }),
        outline: { level: [2, 3], label: 'Auf dieser Seite' },
        docFooter: { prev: 'Zurück', next: 'Weiter' },
      },
    },
    es: {
      label: 'Español',
      lang: 'es',
      themeConfig: {
        nav: [
          { text: 'Documentación', link: '/es/docs/QUICKSTART', activeMatch: '^/es/docs/(?!BENCHMARKS)' },
          { text: 'Benchmarks', link: '/es/docs/BENCHMARKS', activeMatch: '^/es/docs/BENCHMARKS' },
          { text: 'Blog', link: '/es/blog/', activeMatch: '^/es/blog/' },
        ],
        sidebar: makeSidebar('/es', {
          start: 'Primeros pasos',
          arch: 'Arquitectura y consistencia',
          proto: 'Protocolo y rendimiento',
          quickstart: 'Inicio rápido',
          install: 'Servidor existente',
          upgrading: 'Actualización (3.1.0 y 2.x)',
          caching: 'Comparativa de cachés',
          invalidation: 'Invalidación de caché',
          technical: 'Referencia técnica',
          resp: 'Clientes RESP2 y lotes',
          benchmarks: 'Benchmarks (3.1.0)',
        }),
        outline: { level: [2, 3], label: 'En esta página' },
        docFooter: { prev: 'Anterior', next: 'Siguiente' },
      },
    },
    fr: {
      label: 'Français',
      lang: 'fr',
      themeConfig: {
        nav: [
          { text: 'Documentation', link: '/fr/docs/QUICKSTART', activeMatch: '^/fr/docs/(?!BENCHMARKS)' },
          { text: 'Benchmarks', link: '/fr/docs/BENCHMARKS', activeMatch: '^/fr/docs/BENCHMARKS' },
          { text: 'Blog', link: '/fr/blog/', activeMatch: '^/fr/blog/' },
        ],
        sidebar: makeSidebar('/fr', {
          start: 'Démarrer',
          arch: 'Architecture & cohérence',
          proto: 'Protocole & performances',
          quickstart: 'Démarrage rapide',
          install: 'Serveur existant',
          upgrading: 'Mise à niveau (3.1.0 & 2.x)',
          caching: 'Comparaison des caches',
          invalidation: 'Invalidation du cache',
          technical: 'Référence technique',
          resp: 'Clients RESP2 et lots',
          benchmarks: 'Benchmarks (3.1.0)',
        }),
        outline: { level: [2, 3], label: 'Sur cette page' },
        docFooter: { prev: 'Précédent', next: 'Suivant' },
      },
    },
    zh: {
      label: '简体中文',
      lang: 'zh',
      themeConfig: {
        nav: [
          { text: '文档', link: '/zh/docs/QUICKSTART', activeMatch: '^/zh/docs/(?!BENCHMARKS)' },
          { text: '基准测试', link: '/zh/docs/BENCHMARKS', activeMatch: '^/zh/docs/BENCHMARKS' },
          { text: '博客', link: '/zh/blog/', activeMatch: '^/zh/blog/' },
        ],
        sidebar: makeSidebar('/zh', {
          start: '开始使用',
          arch: '架构与一致性',
          proto: '协议与性能',
          quickstart: '本地快速试用',
          install: '现有实例安装',
          upgrading: '版本升级 (3.1.0 & 2.x)',
          caching: '缓存路径对比',
          invalidation: '缓存失效机制',
          technical: '技术参考',
          resp: 'RESP2 客户端与批量读取',
          benchmarks: '基准测试 (3.1.0)',
        }),
        outline: { level: [2, 3], label: '本页内容' },
        docFooter: { prev: '上一页', next: '下一页' },
      },
    },
  },

  transformHead(ctx: TransformContext): HeadConfig[] {
    const loc = resolvePageLocale(ctx.pageData.relativePath)
    const suffix = relativePathToCleanSuffix(ctx.pageData.relativePath)
    const canonicalUrl = `${canonicalRoot}${loc.prefix}${suffix}`
    const socialImage = `${canonicalRoot}/social-card.png`
    const title = String(ctx.pageData.frontmatter.seo_title || ctx.pageData.title || ctx.siteData.title)
    const desc = String(ctx.pageData.description || ctx.pageData.frontmatter.description || ctx.siteData.description)
    const fm = ctx.pageData.frontmatter
    const isHome = suffix === '/'
    const isBlogIndex = suffix === '/blog/'
    const isPost = suffix.startsWith('/blog/') && !isBlogIndex

    const tags: HeadConfig[] = [
      ['link', { rel: 'canonical', href: canonicalUrl }],
      ['link', { rel: 'alternate', type: 'application/atom+xml', title: 'pg_local_cache Blog', href: `${canonicalRoot}${loc.prefix}/feed.xml` }],
      ['meta', { property: 'og:type', content: isHome || isBlogIndex ? 'website' : 'article' }],
      ['meta', { property: 'og:locale', content: loc.ogLocale }],
      ['meta', { property: 'og:site_name', content: 'pg_local_cache' }],
      ['meta', { property: 'og:title', content: title }],
      ['meta', { property: 'og:description', content: desc }],
      ['meta', { property: 'og:url', content: canonicalUrl }],
      ['meta', { property: 'og:image', content: socialImage }],
      ['meta', { property: 'og:image:width', content: '1200' }],
      ['meta', { property: 'og:image:height', content: '630' }],
      ['meta', { name: 'twitter:card', content: 'summary_large_image' }],
      ['meta', { name: 'twitter:title', content: title }],
      ['meta', { name: 'twitter:description', content: desc }],
      ['meta', { name: 'twitter:image', content: socialImage }],
    ]

    for (const alt of ALL_LOCALES) {
      tags.push(['link', { rel: 'alternate', hreflang: alt.code, href: `${canonicalRoot}${alt.prefix}${suffix}` }])
    }
    tags.push(['link', { rel: 'alternate', hreflang: 'x-default', href: `${canonicalRoot}${suffix}` }])

    const ld = isHome
      ? {
          '@context': 'https://schema.org',
          '@type': 'SoftwareSourceCode',
          name: 'pg_local_cache',
          description: desc,
          inLanguage: loc.code,
          url: canonicalUrl,
          image: socialImage,
          codeRepository: REPO_URL,
          programmingLanguage: ['C', 'SQL', 'Python'],
          runtimePlatform: ['PostgreSQL 14', 'PostgreSQL 15', 'PostgreSQL 16', 'PostgreSQL 17', 'PostgreSQL 18'],
          license: 'https://opensource.org/license/mit',
        }
      : {
          '@context': 'https://schema.org',
          '@type': isPost ? 'BlogPosting' : isBlogIndex ? 'CollectionPage' : 'TechArticle',
          headline: ctx.pageData.title || title,
          description: desc,
          url: canonicalUrl,
          mainEntityOfPage: canonicalUrl,
          inLanguage: loc.code,
          image: socialImage,
          ...(fm.date ? { datePublished: String(fm.date) } : {}),
          ...(fm.last_modified_at ? { dateModified: String(fm.last_modified_at) } : {}),
          publisher: { '@type': 'Organization', name: 'pg_local_cache', url: `${canonicalRoot}/` },
          author: { '@type': 'Organization', name: 'pg_local_cache contributors', url: `${REPO_URL}/graphs/contributors` },
        }

    tags.push(['script', { type: 'application/ld+json' }, JSON.stringify(ld)])
    return tags
  },
})
