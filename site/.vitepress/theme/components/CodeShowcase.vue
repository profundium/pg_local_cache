<script setup lang="ts">
import { computed, ref } from 'vue'
import { useLocaleStrings } from '../../locales/useLocaleStrings'
import { trackCopyCode } from '../analytics'

interface CodeLine {
  tokens: Array<{ text: string; kind?: 'kw' | 'str' | 'num' | 'cmt' | 'cmd' | 'key' }>
}

interface CodeTab {
  id: string
  label: string
  raw: string
  lines: CodeLine[]
}

const { ui } = useLocaleStrings()

const tabs: CodeTab[] = [
  {
    id: 'resp2',
    label: 'RESP2',
    raw: `SELECT local_cache.attach_table('public.items');
-- attached with commit-fenced invalidation
MGET CRUD:app.public.items:{"id":42}
-> {"id":42,"sku":"ivory-01","stock":18}`,
    lines: [
      {
        tokens: [
          { text: 'SELECT', kind: 'kw' },
          { text: ' local_cache.attach_table(' },
          { text: "'public.items'", kind: 'str' },
          { text: ');' },
        ],
      },
      {
        tokens: [{ text: '-- attached with commit-fenced invalidation', kind: 'cmt' }],
      },
      {
        tokens: [
          { text: 'MGET', kind: 'cmd' },
          { text: ' CRUD:app.public.items:{' },
          { text: '"id"', kind: 'key' },
          { text: ':' },
          { text: '42', kind: 'num' },
          { text: '}' },
        ],
      },
      {
        tokens: [
          { text: '-> {', kind: 'cmt' },
          { text: '"id"', kind: 'key' },
          { text: ':' },
          { text: '42', kind: 'num' },
          { text: ',' },
          { text: '"sku"', kind: 'key' },
          { text: ':' },
          { text: '"ivory-01"', kind: 'str' },
          { text: ',' },
          { text: '"stock"', kind: 'key' },
          { text: ':' },
          { text: '18', kind: 'num' },
          { text: '}' },
        ],
      },
    ],
  },
  {
    id: 'sql',
    label: 'SQL',
    raw: `CREATE EXTENSION pg_local_cache;
SELECT local_cache.attach_table('public.items');
SELECT local_cache.health();
SELECT local_cache.stats();`,
    lines: [
      {
        tokens: [
          { text: 'CREATE EXTENSION', kind: 'kw' },
          { text: ' pg_local_cache;' },
        ],
      },
      {
        tokens: [
          { text: 'SELECT', kind: 'kw' },
          { text: ' local_cache.attach_table(' },
          { text: "'public.items'", kind: 'str' },
          { text: ');' },
        ],
      },
      {
        tokens: [
          { text: 'SELECT', kind: 'kw' },
          { text: ' local_cache.health();' },
        ],
      },
      {
        tokens: [
          { text: 'SELECT', kind: 'kw' },
          { text: ' local_cache.stats();' },
        ],
      },
    ],
  },
  {
    id: 'go',
    label: 'Go',
    raw: `vals, err := rdb.MGet(ctx,
  \`CRUD:app.public.items:{"id":42}\`,
  \`CRUD:app.public.items:{"id":7}\`,
).Result()
// Writes use normal pgx SQL and fence keys at commit`,
    lines: [
      {
        tokens: [
          { text: 'vals, err := rdb.' },
          { text: 'MGet', kind: 'cmd' },
          { text: '(ctx,' },
        ],
      },
      {
        tokens: [
          { text: '  ' },
          { text: '`CRUD:app.public.items:{"id":42}`', kind: 'str' },
          { text: ',' },
        ],
      },
      {
        tokens: [
          { text: '  ' },
          { text: '`CRUD:app.public.items:{"id":7}`', kind: 'str' },
          { text: ',' },
        ],
      },
      {
        tokens: [{ text: ').Result()' }],
      },
      {
        tokens: [{ text: '// Writes use normal pgx SQL and fence keys at commit', kind: 'cmt' }],
      },
    ],
  },
  {
    id: 'node',
    label: 'Node',
    raw: `const rows = await resp.mGet([
  'CRUD:app.public.items:{"id":42}',
  'CRUD:app.public.items:{"id":7}',
]);
// Missing keys return null in the exact input order`,
    lines: [
      {
        tokens: [
          { text: 'const', kind: 'kw' },
          { text: ' rows = ' },
          { text: 'await', kind: 'kw' },
          { text: ' resp.' },
          { text: 'mGet', kind: 'cmd' },
          { text: '([' },
        ],
      },
      {
        tokens: [
          { text: '  ' },
          { text: '\'CRUD:app.public.items:{"id":42}\'', kind: 'str' },
          { text: ',' },
        ],
      },
      {
        tokens: [
          { text: '  ' },
          { text: '\'CRUD:app.public.items:{"id":7}\'', kind: 'str' },
          { text: ',' },
        ],
      },
      {
        tokens: [{ text: ']);' }],
      },
      {
        tokens: [{ text: '// Missing keys return null in the exact input order', kind: 'cmt' }],
      },
    ],
  },
]

const activeId = ref(tabs[0]!.id)
const copied = ref(false)
const activeTab = computed(() => tabs.find((t) => t.id === activeId.value) ?? tabs[0]!)

async function copyCode() {
  try {
    await navigator.clipboard.writeText(activeTab.value.raw)
    copied.value = true
    trackCopyCode(activeTab.value.raw, 'copied')
    window.setTimeout(() => {
      copied.value = false
    }, 1600)
  } catch {
    copied.value = false
  }
}
</script>

<template>
  <div class="pglc-showcase">
    <div class="pglc-showcase-bar">
      <div class="pglc-showcase-tabs" role="tablist" :aria-label="ui.showcase.ariaLabel">
        <button
          v-for="tab in tabs"
          :key="tab.id"
          type="button"
          role="tab"
          :aria-selected="activeId === tab.id"
          class="pglc-showcase-tab"
          :class="{ 'is-active': activeId === tab.id }"
          @click="activeId = tab.id"
        >
          {{ tab.label }}
        </button>
      </div>

      <button type="button" class="pglc-showcase-copy" @click="copyCode">
        {{ copied ? ui.showcase.copied : ui.showcase.copy }}
      </button>
    </div>

    <div class="pglc-showcase-body">
      <pre class="pglc-showcase-pre"><code><span v-for="(line, idx) in activeTab.lines" :key="idx" class="pglc-code-line"><span class="pglc-line-num" aria-hidden="true">{{ idx + 1 }}</span><span class="pglc-line-content"><template v-for="(tok, tIdx) in line.tokens" :key="tIdx"><span :class="tok.kind ? `tok-${tok.kind}` : ''">{{ tok.text }}</span></template></span></span></code></pre>
    </div>

    <div class="pglc-showcase-foot">
      <span>{{ ui.showcase.footerNote }}</span>
    </div>
  </div>
</template>

<style scoped>
.pglc-showcase {
  width: 100%;
  max-width: 720px;
  margin: 0 auto;
  border-radius: 14px;
  border: 1px solid var(--pglc-lacquer-border);
  background-color: var(--pglc-lacquer);
  box-shadow: var(--pglc-shadow-card);
  overflow: hidden;
  text-align: left;
}

.pglc-showcase-bar {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: 12px;
  padding: 0 14px 0 6px;
  background-color: var(--pglc-lacquer-bar);
  border-bottom: 1px solid var(--pglc-lacquer-border);
}

.pglc-showcase-tabs {
  display: flex;
  align-items: stretch;
  gap: 2px;
}

.pglc-showcase-tab {
  position: relative;
  border: 0;
  background: transparent;
  color: var(--pglc-lacquer-muted);
  font-family: var(--vp-font-family-base);
  font-size: 13px;
  font-weight: 500;
  padding: 12px 14px;
  cursor: pointer;
  transition: color 140ms ease;
}

.pglc-showcase-tab:hover {
  color: var(--pglc-lacquer-text);
}

.pglc-showcase-tab.is-active {
  color: var(--pglc-lacquer-text);
}

.pglc-showcase-tab.is-active::after {
  content: "";
  position: absolute;
  left: 10px;
  right: 10px;
  bottom: 0;
  height: 2px;
  background-color: var(--vp-c-brand-1);
}

.pglc-showcase-copy {
  border: 1px solid var(--pglc-lacquer-border);
  background: transparent;
  color: var(--pglc-lacquer-muted);
  font-size: 12px;
  font-weight: 500;
  padding: 4px 10px;
  border-radius: 6px;
  cursor: pointer;
  transition: color 140ms ease, border-color 140ms ease;
}

.pglc-showcase-copy:hover {
  color: var(--pglc-lacquer-text);
  border-color: var(--pglc-lacquer-muted);
}

.pglc-showcase-body {
  padding: 18px 20px;
  overflow-x: auto;
}

.pglc-showcase-pre {
  margin: 0;
  padding-right: 16px;
  min-width: max-content;
  font-family: var(--vp-font-family-mono);
  font-size: 13.5px;
  line-height: 1.7;
  color: var(--pglc-lacquer-text);
}

.pglc-code-line {
  display: flex;
  gap: 18px;
  white-space: pre;
}

.pglc-line-num {
  user-select: none;
  color: #5e5952;
  min-width: 14px;
  text-align: right;
  font-variant-numeric: tabular-nums;
}

.tok-kw {
  color: #e4b668;
}

.tok-cmd {
  color: #f06e4d;
  font-weight: 500;
}

.tok-str {
  color: #93c99b;
}

.tok-key {
  color: #e4b668;
}

.tok-num {
  color: #e98a6c;
}

.tok-cmt {
  color: #7d776e;
}

.pglc-showcase-foot {
  padding: 10px 20px;
  border-top: 1px solid var(--pglc-lacquer-border);
  background-color: var(--pglc-lacquer-bar);
  font-size: 12px;
  color: var(--pglc-lacquer-muted);
  font-variant-numeric: tabular-nums;
}

@media (max-width: 640px) {
  .pglc-showcase-body {
    padding: 14px 14px;
  }

  .pglc-showcase-pre {
    font-size: 12.5px;
  }
}
</style>
