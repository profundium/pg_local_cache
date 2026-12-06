#!/usr/bin/env node
import fs from 'node:fs'
import path from 'node:path'
import { fileURLToPath } from 'node:url'

const __dirname = path.dirname(fileURLToPath(import.meta.url))
const SITE_DIR = path.resolve(__dirname, '..')
const REPO_ROOT = path.resolve(SITE_DIR, '..')
const BASE_URL = 'https://profundium.github.io/pg_local_cache'
const LOCALES = ['en', 'ru', 'es', 'de', 'fr', 'zh']

const DOCS_META = {
  'QUICKSTART.md': {
    translation_key: 'QUICKSTART',
    title: 'Try pg_local_cache locally',
    seo_title: 'Try pg_local_cache locally | PostgreSQL row cache',
    description:
      'Boot a disposable PostgreSQL 16 container with pg_local_cache 3.1.0, query rows over authenticated RESP2 MGET, inspect hit counters, and verify commit vs rollback behavior.',
    section: 'Get started',
    last_modified_at: '2026-12-06',
  },
  'INSTALL_EXISTING.md': {
    translation_key: 'INSTALL_EXISTING',
    title: 'Install pg_local_cache on PostgreSQL 14–18',
    seo_title: 'Install pg_local_cache on PostgreSQL 14–18',
    description:
      'Install verified Debian or RPM packages, build via PGXN or PGXS, configure shared_preload_libraries and mTLS, and initialize pg_local_cache.',
    section: 'Get started',
    last_modified_at: '2026-12-06',
  },
  'UPGRADING.md': {
    translation_key: 'UPGRADING',
    title: 'Upgrade pg_local_cache to 3.1.0',
    seo_title: 'Upgrade pg_local_cache to 3.1.0',
    description:
      'Upgrade from 3.0.0 or 2.x to pg_local_cache 3.1.0, review new slab and worker settings, and verify restarted workers.',
    section: 'Get started',
    last_modified_at: '2026-12-06',
  },
  'TECHNICAL.md': {
    translation_key: 'TECHNICAL',
    title: 'Technical reference',
    seo_title: 'pg_local_cache technical reference — architecture, GUCs, SQL & RESP API',
    description:
      'Internal architecture, supported primary-key types, partitioned 64 KiB slab arena, pre-commit fences, deferred locked misses, all 30 GUCs, and SQL metrics.',
    section: 'Architecture & consistency',
    last_modified_at: '2026-12-06',
  },
  'cache-invalidation.md': {
    translation_key: 'cache-invalidation',
    title: 'Commit-fenced cache invalidation',
    seo_title: 'PostgreSQL Cache Invalidation: Commit and Rollback | pg_local_cache',
    description:
      'How attached-table triggers, transaction-local dirty keys, and RegisterXactCallback prevent stale RESP fills across commits and rollbacks.',
    section: 'Architecture & consistency',
    last_modified_at: '2026-12-06',
  },
  'postgresql-caching.md': {
    translation_key: 'postgresql-caching',
    title: 'PostgreSQL caching paths compared',
    seo_title: 'PostgreSQL Caching: shared_buffers, Redis, and pg_local_cache',
    description:
      'Trace one primary-key lookup and one concurrent update across shared_buffers, Redis cache-aside, materialized views, and pg_local_cache to see where each wins or loses.',
    section: 'Architecture & consistency',
    last_modified_at: '2026-12-06',
  },
  'resp.md': {
    translation_key: 'resp',
    title: 'RESP2 clients and batch lookups',
    seo_title: 'RESP2 Clients & Batch MGET | pg_local_cache',
    description:
      'Connect redis-cli, Go, Node.js, and Python clients using RESP2 MGET, token auth, mTLS, and ordered batching without N+1 queries.',
    section: 'Protocol & performance',
    last_modified_at: '2026-12-06',
  },
  'BENCHMARKS.md': {
    translation_key: 'BENCHMARKS',
    title: 'Benchmarks (3.1.0)',
    seo_title: 'pg_local_cache 3.1.0 Benchmarks vs Valkey and Prepared SQL',
    description:
      'Two-VM 10 GbE benchmark measurements for pg_local_cache 3.1.0 (c431bcc) against Valkey and prepared SQL across pinned cores, 16-vCPU saturation, write overhead, and 1-hour soak.',
    section: 'Protocol & performance',
    last_modified_at: '2026-12-06',
  },
}

const LEGACY_REDIRECTS = [
  ['docs/row-cache-vs-shared-buffers.html', 'docs/postgresql-caching'],
  ['docs/postgresql-redis-cache.html', 'docs/postgresql-caching'],
  ['docs/batch-primary-key-lookups.html', 'docs/resp'],
  ['docs/go.html', 'docs/resp#go'],
  ['docs/node-postgres.html', 'docs/resp#nodejs'],
  ['docs/benchmarks-go.html', 'docs/BENCHMARKS'],
  ['docs/benchmarks-node.html', 'docs/BENCHMARKS'],
]

function ensureDir(dir) {
  fs.mkdirSync(dir, { recursive: true })
}

function cleanDir(dir) {
  fs.rmSync(dir, { recursive: true, force: true })
  fs.mkdirSync(dir, { recursive: true })
}

function copyTree(src, dst, filterFn = () => true) {
  ensureDir(dst)
  for (const entry of fs.readdirSync(src, { withFileTypes: true })) {
    if (!filterFn(entry.name)) continue
    const s = path.join(src, entry.name)
    const d = path.join(dst, entry.name)
    if (entry.isDirectory()) {
      copyTree(s, d, filterFn)
    } else {
      fs.copyFileSync(s, d)
    }
  }
}

function median(values) {
  if (!values.length) return 0
  const sorted = [...values].sort((a, b) => a - b)
  const mid = Math.floor(sorted.length / 2)
  return sorted.length % 2 === 1 ? sorted[mid] : (sorted[mid - 1] + sorted[mid]) / 2
}

function minMax(values) {
  return {
    min: Math.min(...values),
    max: Math.max(...values),
  }
}

function readJsonl(filePath) {
  return fs
    .readFileSync(filePath, 'utf8')
    .split('\n')
    .map((line) => line.trim())
    .filter(Boolean)
    .map((line) => JSON.parse(line))
}

function groupBy(items, keyFn) {
  const map = new Map()
  for (const item of items) {
    const key = keyFn(item)
    const list = map.get(key) ?? []
    list.push(item)
    map.set(key, list)
  }
  return map
}

function buildBenchmarkSummary() {
  const benchDir = path.join(REPO_ROOT, 'docs', 'benchmarks', '3.1.0')
  const readPerCore = readJsonl(path.join(benchDir, 'read-per-core.jsonl'))
  const readPerCoreIo1 = readJsonl(path.join(benchDir, 'read-per-core-valkey-io-threads-1.jsonl'))
  const readAllCores = readJsonl(path.join(benchDir, 'read-8-cores.jsonl'))
  const readAllCoresIo1 = readJsonl(path.join(benchDir, 'read-8-cores-valkey-io-threads-1.jsonl'))
  const writeOverhead = readJsonl(path.join(benchDir, 'write-overhead.jsonl'))
  const mixed = readJsonl(path.join(benchDir, 'mixed.jsonl'))
  const staleProbes = readJsonl(path.join(benchDir, 'stale-probes-120s.jsonl'))
  const soak = readJsonl(path.join(benchDir, 'soak-1h.jsonl'))

  const heroFilter = (mode) =>
    readPerCore
      .filter(
        (r) =>
          r.mode === mode &&
          r.clients === 256 &&
          r.batch === 1 &&
          r.key_space === 0 &&
          r.server_cpus === '0-1',
      )
      .map((r) => r.requests_s)

  const heroIo1 = readPerCoreIo1
    .filter(
      (r) =>
        r.mode === 'valkey' &&
        r.clients === 256 &&
        r.key_space === 0 &&
        r.server_cpus === '0-1',
    )
    .map((r) => r.requests_s)

  const hero = {
    build: 'c431bcc',
    pglcReqS: Math.round(median(heroFilter('pg_local_cache'))),
    valkeyIo1ReqS: Math.round(median(heroIo1)),
    valkeyIo2nReqS: Math.round(median(heroFilter('valkey'))),
    sqlReqS: Math.round(median(heroFilter('postgres-any'))),
  }

  const pinnedGroups = groupBy(
    readPerCore,
    (r) => `${r.server_cpus}|${r.key_space}|${r.mode}`,
  )
  const pinnedIo1Groups = groupBy(
    readPerCoreIo1,
    (r) => `${r.server_cpus}|${r.key_space}|${r.mode}`,
  )

  const pinnedMatrix = []
  for (const [cpus, pairs] of [
    ['0-1', 1],
    ['0-3', 2],
    ['0-7', 4],
  ]) {
    for (const [keySpace, keyLabel] of [
      [0, 'hot'],
      [100000, 'random_100k'],
    ]) {
      const pick = (groups, mode) => {
        const rows = groups.get(`${cpus}|${keySpace}|${mode}`) ?? []
        if (!rows.length) return null
        return {
          reqS: Math.round(median(rows.map((r) => r.requests_s))),
          p99Ms: Number(median(rows.map((r) => r.latency.p99_ms)).toFixed(2)),
          vcpu: Number(median(rows.map((r) => r.server_cpu_cores)).toFixed(2)),
          runs: rows.length,
        }
      }
      pinnedMatrix.push({
        pairs,
        cpus,
        keySet: keyLabel,
        pglc: pick(pinnedGroups, 'pg_local_cache'),
        valkey2n: pick(pinnedGroups, 'valkey'),
        valkey1: pick(pinnedIo1Groups, 'valkey'),
        sql: pick(pinnedGroups, 'postgres-any'),
      })
    }
  }

  const allCoreGroups = groupBy(
    readAllCores,
    (r) => `${r.key_space}|${r.batch}|${r.clients}|${r.mode}`,
  )
  const allCoreIo1Groups = groupBy(
    readAllCoresIo1,
    (r) => `${r.key_space}|${r.batch}|${r.clients}|${r.mode}`,
  )
  const allCoreMatrix = []
  for (const [keySpace, keyLabel] of [
    [0, 'hot'],
    [100000, 'random_100k'],
  ]) {
    for (const batch of [1, 16, 64]) {
      for (const clients of [64, 256]) {
        const pick = (groups, mode) => {
          const rows = groups.get(`${keySpace}|${batch}|${clients}|${mode}`) ?? []
          if (!rows.length) return null
          return {
            reqS: Math.round(median(rows.map((r) => r.requests_s))),
            p99Ms: Number(median(rows.map((r) => r.latency.p99_ms)).toFixed(2)),
            vcpu: Number(median(rows.map((r) => r.server_cpu_cores)).toFixed(2)),
          }
        }
        allCoreMatrix.push({
          keySet: keyLabel,
          batch,
          clients,
          pglc: pick(allCoreGroups, 'pg_local_cache'),
          valkey8: pick(allCoreGroups, 'valkey'),
          valkey1: pick(allCoreIo1Groups, 'valkey'),
          sql: pick(allCoreGroups, 'postgres-any'),
        })
      }
    }
  }

  const writeGroups = groupBy(
    writeOverhead,
    (r) => `${r.op}|${r.synchronous_commit}|${r.clients}|${r.stack}`,
  )
  const writeMatrix = []
  for (const op of ['update', 'insert']) {
    for (const sync of ['on', 'off']) {
      for (const clients of [32, 64]) {
        const pick = (stack) => {
          const rows = writeGroups.get(`${op}|${sync}|${clients}|${stack}`) ?? []
          if (!rows.length) return null
          return {
            txS: Math.round(median(rows.map((r) => r.tx_s))),
            usPerTx: Math.round(median(rows.map((r) => r.db_cpu_us_per_tx))),
          }
        }
        const plain = pick('plain')
        const pglc = pick('pglc')
        const valkey = pick('plain+valkey-del')
        writeMatrix.push({
          op,
          synchronousCommit: sync,
          clients,
          plain,
          pglc: pglc && plain ? { ...pglc, deltaPct: Number((((pglc.txS - plain.txS) / plain.txS) * 100).toFixed(1)) } : pglc,
          valkey: valkey && plain ? { ...valkey, deltaPct: Number((((valkey.txS - plain.txS) / plain.txS) * 100).toFixed(1)) } : valkey,
        })
      }
    }
  }

  const rssSamples = soak.filter((r) => typeof r.t === 'number' && typeof r.worker_rss_anon_kb === 'string')
  const rssFirst = rssSamples[0]?.worker_rss_anon_kb.split(',').map(Number) ?? []
  const rssLast = rssSamples[rssSamples.length - 1]?.worker_rss_anon_kb.split(',').map(Number) ?? []
  const maxGrowthKb = rssFirst.length
    ? Math.max(...rssLast.map((v, idx) => v - (rssFirst[idx] ?? v)))
    : 0

  return {
    hero,
    pinnedMatrix,
    allCoreMatrix,
    writeMatrix,
    mixed: mixed.map((r) => ({
      stack: r.stack,
      keyDist: r.key_dist,
      writerRate: r.writer_rate,
      readReqS: Math.round(r.read_requests_s),
      readP99Ms: Number(r.read_p99_ms.toFixed(2)),
      writerTps: Math.round(r.writer_tps),
      stale: r.stale_check?.stale ?? 0,
    })),
    staleProbes: staleProbes.map((r) => ({
      stack: r.stack,
      dist: r.dist,
      readsS: r.reads_s,
      writesS: r.writes_s,
      stale: r.stale,
      errors: r.errors,
    })),
    soak: {
      samples: rssSamples.length,
      durationSeconds: rssSamples[rssSamples.length - 1]?.t ?? 0,
      maxWorkerRssGrowthKb: maxGrowthKb,
    },
    ranges: {
      pinned1CorePglc: minMax(heroFilter('pg_local_cache')),
    },
  }
}

function parseFrontmatter(text) {
  const m = text.match(/^---\n([\s\S]*?)\n---\n([\s\S]*)$/)
  if (!m) return { data: {}, body: text }
  const data = {}
  for (const line of m[1].split('\n')) {
    const kv = line.match(/^([A-Za-z0-9_]+):\s*(.+)$/)
    if (!kv) continue
    let val = kv[2].trim()
    if ((val.startsWith('"') && val.endsWith('"')) || (val.startsWith("'") && val.endsWith("'"))) {
      val = val.slice(1, -1)
    }
    data[kv[1]] = val
  }
  return { data, body: m[2] }
}

function xmlEscape(s) {
  return String(s)
    .replace(/&/g, '&amp;')
    .replace(/</g, '&lt;')
    .replace(/>/g, '&gt;')
    .replace(/"/g, '&quot;')
    .replace(/'/g, '&apos;')
}

function generateFeeds(publicDir) {
  for (const lang of LOCALES) {
    const prefix = lang === 'en' ? '' : `/${lang}`
    const blogDir = lang === 'en' ? path.join(SITE_DIR, 'blog') : path.join(SITE_DIR, lang, 'blog')
    if (!fs.existsSync(blogDir)) continue
    const posts = []
    for (const name of fs.readdirSync(blogDir)) {
      if (name === 'index.md' || !name.endsWith('.md')) continue
      const slug = name.replace(/\.md$/, '')
      const { data } = parseFrontmatter(fs.readFileSync(path.join(blogDir, name), 'utf8'))
      posts.push({
        slug,
        title: data.title ?? slug,
        description: data.description ?? '',
        date: data.date ?? '2026-10-04',
        updated: data.last_modified_at ?? data.date ?? '2026-10-04',
        url: `${BASE_URL}${prefix}/blog/${slug}`,
      })
    }
    posts.sort((a, b) => b.updated.localeCompare(a.updated))
    const latest = posts[0]?.updated ?? '2026-10-07'
    const feedUrl = `${BASE_URL}${prefix}/feed.xml`
    const blogUrl = `${BASE_URL}${prefix}/blog/`
    const entries = posts
      .map(
        (p) => `  <entry>
    <title>${xmlEscape(p.title)}</title>
    <link href="${xmlEscape(p.url)}" />
    <id>${xmlEscape(p.url)}</id>
    <published>${p.date}T00:00:00Z</published>
    <updated>${p.updated}T00:00:00Z</updated>
    <summary>${xmlEscape(p.description)}</summary>
  </entry>`,
      )
      .join('\n')

    const xml = `<?xml version="1.0" encoding="utf-8"?>
<feed xmlns="http://www.w3.org/2005/Atom" xml:lang="${lang}">
  <title>pg_local_cache — Blog (${lang.toUpperCase()})</title>
  <link href="${xmlEscape(feedUrl)}" rel="self" />
  <link href="${xmlEscape(blogUrl)}" />
  <id>${xmlEscape(blogUrl)}</id>
  <updated>${latest}T00:00:00Z</updated>
  <author><name>pg_local_cache contributors</name></author>
${entries}
</feed>
`
    const outPath = lang === 'en' ? path.join(publicDir, 'feed.xml') : path.join(publicDir, lang, 'feed.xml')
    ensureDir(path.dirname(outPath))
    fs.writeFileSync(outPath, xml, 'utf8')
  }
}

function generateRedirects(publicDir) {
  for (const lang of LOCALES) {
    const prefix = lang === 'en' ? '' : `${lang}/`
    for (const [fromRel, toRel] of LEGACY_REDIRECTS) {
      const targetUrl = `${BASE_URL}/${prefix}${toRel}`
      const outPath = path.join(publicDir, prefix, fromRel)
      ensureDir(path.dirname(outPath))
      const html = `<!doctype html>
<html lang="${lang}">
<head>
  <meta charset="utf-8">
  <title>Redirecting…</title>
  <meta name="robots" content="noindex,follow">
  <link rel="canonical" href="${xmlEscape(targetUrl)}">
  <meta http-equiv="refresh" content="0; url=${xmlEscape(targetUrl)}">
</head>
<body>
  <p>Redirecting to <a href="${xmlEscape(targetUrl)}">${xmlEscape(targetUrl)}</a>.</p>
</body>
</html>
`
      fs.writeFileSync(outPath, html, 'utf8')
    }
  }
}

function yamlQuote(val) {
  return `"${String(val).replace(/\\/g, '\\\\').replace(/"/g, '\\"')}"`
}

function buildEnglishVitePressDoc(fileName, rawContent) {
  const meta = DOCS_META[fileName]
  let body = rawContent.replace(/\r\n/g, '\n')
  if (body.startsWith('---\n')) {
    body = body.replace(/^---\n[\s\S]*?\n---\n+/, '')
  }
  body = body.replace(
    /<!--\s*vp-replace:([A-Za-z0-9_]+)\s*-->[\s\S]*?<!--\s*\/vp-replace\s*-->/g,
    '<$1 />',
  )
  if (fileName === 'resp.md') {
    body = body.replace(/^### Node\.js$/m, '### Node.js {#nodejs}')
  }
  if (!meta) return body
  const fm = [
    '---',
    'layout: doc',
    'lang: en',
    `translation_key: ${meta.translation_key}`,
    `title: ${yamlQuote(meta.title)}`,
    `seo_title: ${yamlQuote(meta.seo_title)}`,
    `description: ${yamlQuote(meta.description)}`,
    `section: ${yamlQuote(meta.section)}`,
    `last_modified_at: ${yamlQuote(meta.last_modified_at)}`,
    '---',
    '',
  ].join('\n')
  return `${fm}${body.trimStart()}`
}

function main() {
  // 1. Copy English docs into site/docs (keeping site/docs gitignored, enriched for VitePress)
  const siteDocsDir = path.join(SITE_DIR, 'docs')
  cleanDir(siteDocsDir)
  for (const entry of fs.readdirSync(path.join(REPO_ROOT, 'docs'), { withFileTypes: true })) {
    if (!entry.isFile() || !entry.name.endsWith('.md')) continue
    const raw = fs.readFileSync(path.join(REPO_ROOT, 'docs', entry.name), 'utf8')
    fs.writeFileSync(path.join(siteDocsDir, entry.name), buildEnglishVitePressDoc(entry.name, raw), 'utf8')
  }

  // 2. Copy diagrams and benchmark data into site/public
  const publicDir = path.join(SITE_DIR, 'public')
  ensureDir(publicDir)
  cleanDir(path.join(publicDir, 'diagrams'))
  copyTree(path.join(REPO_ROOT, 'docs', 'diagrams'), path.join(publicDir, 'diagrams'))
  // Keep /docs/diagrams/ and /<lang>/docs/diagrams/ reachable if referenced via relative markdown paths
  for (const lang of LOCALES) {
    const prefix = lang === 'en' ? '' : lang
    const targetDiag = path.join(publicDir, prefix, 'docs', 'diagrams')
    cleanDir(targetDiag)
    copyTree(path.join(REPO_ROOT, 'docs', 'diagrams'), targetDiag)
  }

  cleanDir(path.join(publicDir, 'assets', 'benchmarks'))
  copyTree(path.join(REPO_ROOT, 'docs', 'benchmarks'), path.join(publicDir, 'assets', 'benchmarks'))

  // Also expose raw 3.1.0 jsonl and historical 2.x json under /docs/benchmarks/ and /<lang>/docs/benchmarks/
  for (const lang of LOCALES) {
    const prefix = lang === 'en' ? '' : lang
    const benchTarget = path.join(publicDir, prefix, 'docs', 'benchmarks')
    cleanDir(benchTarget)
    copyTree(path.join(REPO_ROOT, 'docs', 'benchmarks'), benchTarget)
  }

  // 3. Build benchmark JSON summary for Vue components
  const dataDir = path.join(SITE_DIR, '.vitepress', 'data')
  ensureDir(dataDir)
  const summary = buildBenchmarkSummary()
  fs.writeFileSync(path.join(dataDir, 'benchmarks-3.1.0.json'), `${JSON.stringify(summary, null, 2)}\n`, 'utf8')

  // 4. Generate robots.txt, Atom feeds, and legacy redirect HTML files
  fs.writeFileSync(
    path.join(publicDir, 'robots.txt'),
    `User-agent: *\nAllow: /\n\nSitemap: ${BASE_URL}/sitemap.xml\n`,
    'utf8',
  )
  generateFeeds(publicDir)
  generateRedirects(publicDir)
}

main()
