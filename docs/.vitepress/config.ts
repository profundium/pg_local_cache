import { defineConfig } from 'vitepress'

const REPO_URL = 'https://github.com/profundium/pg_local_cache'

function normalizeBase(raw?: string): string {
  if (!raw || raw === '/') return '/'
  const withLeading = raw.startsWith('/') ? raw : `/${raw}`
  return withLeading.endsWith('/') ? withLeading : `${withLeading}/`
}

export default defineConfig({
  base: normalizeBase(process.env.DOCS_BASE ?? '/pg_local_cache/'),
  lang: 'en-US',
  title: 'pg_local_cache',
  description:
    'Transaction-aware shared-memory row cache inside PostgreSQL 14-19 with authenticated RESP2 GET and MGET.',
  srcExclude: ['benchmarks/**'],
  lastUpdated: true,
  head: [
    ['link', { rel: 'icon', type: 'image/svg+xml', href: '/favicon.svg' }],
    ['script', { async: '', src: 'https://www.googletagmanager.com/gtag/js?id=G-MHQBYKWZ7W' }],
    [
      'script',
      {},
      `window.dataLayer=window.dataLayer||[];function gtag(){dataLayer.push(arguments);}gtag('js',new Date());gtag('config','G-MHQBYKWZ7W');`,
    ],
  ],
  themeConfig: {
    logo: { light: '/logo.svg', dark: '/logo-dark.svg' },
    nav: [
      { text: 'Quickstart', link: '/QUICKSTART' },
      { text: 'Architecture', link: '/TECHNICAL' },
      { text: 'RESP2', link: '/resp' },
      { text: 'Benchmarks', link: '/BENCHMARKS' },
      { text: 'GitHub', link: REPO_URL },
    ],
    sidebar: [
      {
        text: 'Getting Started',
        items: [
          { text: 'Quickstart', link: '/QUICKSTART' },
          { text: 'Install on Existing PG', link: '/INSTALL_EXISTING' },
          { text: 'Upgrading', link: '/UPGRADING' },
        ],
      },
      {
        text: 'Architecture',
        items: [
          { text: 'Cache Invalidation', link: '/cache-invalidation' },
          { text: 'Technical Reference', link: '/TECHNICAL' },
        ],
      },
      {
        text: 'Protocol & Benchmarks',
        items: [
          { text: 'RESP2 Reference', link: '/resp' },
          { text: 'Benchmarks (3.1.0)', link: '/BENCHMARKS' },
        ],
      },
    ],
    search: { provider: 'local' },
    editLink: {
      pattern: `${REPO_URL}/edit/master/docs/:path`,
      text: 'Edit this page on GitHub',
    },
    socialLinks: [{ icon: 'github', link: REPO_URL }],
  },
})
