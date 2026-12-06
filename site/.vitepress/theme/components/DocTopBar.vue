<script setup lang="ts">
import { useData, withBase } from 'vitepress'
import { computed, ref } from 'vue'
import { useLocaleStrings } from '../../locales/useLocaleStrings'

const { page, theme, frontmatter } = useData()
const { ui, localizePath } = useLocaleStrings()
const copied = ref(false)

interface SidebarGroup {
  text?: string
  items?: Array<{ text: string; link: string }>
}

type TopicKey = keyof typeof ui.value.blog.topics

function stripLocalePrefix(path: string): string {
  return path.replace(/^\/(ru|de|es|fr|zh)(?=\/|$)/, '') || '/'
}

const crumbs = computed(() => {
  const rel = `/${page.value.relativePath.replace(/\.md$/, '').replace(/\/index$/, '')}`
  const normalized = stripLocalePrefix(rel)

  if (normalized === '/blog') {
    return {
      rootLabel: 'pg_local_cache',
      rootHref: withBase(localizePath('/')),
      section: null as string | null,
      title: ui.value.docBar.blogRoot,
      showCopy: false,
    }
  }

  if (normalized.startsWith('/blog/')) {
    const topic = frontmatter.value.topic as TopicKey | undefined
    const section = topic && topic in ui.value.blog.topics ? ui.value.blog.topics[topic] : null
    return {
      rootLabel: ui.value.docBar.blogRoot,
      rootHref: withBase(localizePath('/blog/')),
      section,
      title: page.value.title || 'Post',
      showCopy: true,
    }
  }

  const rootLabel = ui.value.docBar.docsRoot
  const rootHref = withBase(localizePath('/docs/QUICKSTART'))
  const groups = (theme.value.sidebar ?? []) as SidebarGroup[]
  for (const group of groups) {
    for (const item of group.items ?? []) {
      if (item.link === rel) {
        const groupText = group.text?.trim()
        return {
          rootLabel,
          rootHref,
          section: groupText && groupText !== rootLabel ? groupText : null,
          title: item.text,
          showCopy: true,
        }
      }
    }
  }

  return {
    rootLabel,
    rootHref,
    section: null as string | null,
    title: page.value.title || 'Overview',
    showCopy: true,
  }
})

async function copyPageContent() {
  const docEl = document.querySelector('.vp-doc')
  const heading = crumbs.value.title
  const url = window.location.href
  const body = docEl ? (docEl as HTMLElement).innerText.trim() : ''
  const payload = `# ${heading}\nSource: ${url}\n\n${body}`

  try {
    await navigator.clipboard.writeText(payload)
    copied.value = true
    window.setTimeout(() => {
      copied.value = false
    }, 1800)
  } catch {
    copied.value = false
  }
}
</script>

<template>
  <div class="pglc-doc-topbar" aria-label="Document context">
    <nav class="pglc-breadcrumbs" aria-label="Breadcrumb">
      <a :href="crumbs.rootHref" class="pglc-crumb-link">{{ crumbs.rootLabel }}</a>
      <template v-if="crumbs.section">
        <span class="pglc-crumb-sep" aria-hidden="true">/</span>
        <span class="pglc-crumb-section">{{ crumbs.section }}</span>
      </template>
      <span class="pglc-crumb-sep" aria-hidden="true">/</span>
      <span class="pglc-crumb-current">{{ crumbs.title }}</span>
    </nav>

    <button
      v-if="crumbs.showCopy"
      type="button"
      class="pglc-copy-page-btn"
      :aria-label="copied ? ui.docBar.copiedPage : ui.docBar.copyPage"
      @click="copyPageContent"
    >
      <svg
        v-if="!copied"
        width="14"
        height="14"
        viewBox="0 0 16 16"
        fill="none"
        aria-hidden="true"
      >
        <rect x="5" y="5" width="8.5" height="9" rx="1.5" stroke="currentColor" stroke-width="1.35" />
        <path
          d="M3.5 11H3a1.5 1.5 0 0 1-1.5-1.5V3A1.5 1.5 0 0 1 3 1.5h6.5A1.5 1.5 0 0 1 11 3v.5"
          stroke="currentColor"
          stroke-width="1.35"
          stroke-linecap="round"
        />
      </svg>
      <svg
        v-else
        width="14"
        height="14"
        viewBox="0 0 16 16"
        fill="none"
        aria-hidden="true"
      >
        <path
          d="M3.2 8.4L6.4 11.5L12.8 4.5"
          stroke="currentColor"
          stroke-width="1.6"
          stroke-linecap="round"
          stroke-linejoin="round"
        />
      </svg>
      <span>{{ copied ? ui.docBar.copiedPage : ui.docBar.copyPage }}</span>
    </button>
  </div>
</template>

<style scoped>
.pglc-doc-topbar {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: 12px;
  margin-bottom: 12px;
  flex-wrap: wrap;
}

.pglc-breadcrumbs {
  display: flex;
  align-items: center;
  gap: 8px;
  font-size: 13px;
  color: var(--vp-c-text-3);
  flex-wrap: wrap;
  flex: 1 1 auto;
  min-width: 0;
}

.pglc-crumb-link {
  color: var(--vp-c-text-2);
  text-decoration: none;
  transition: color 150ms ease;
}

.pglc-crumb-link:hover {
  color: var(--vp-c-brand-1);
}

.pglc-crumb-sep {
  color: var(--vp-c-text-3);
  opacity: 0.7;
}

.pglc-crumb-section {
  color: var(--vp-c-text-2);
}

.pglc-crumb-current {
  color: var(--vp-c-text-1);
  font-weight: 500;
  overflow-wrap: anywhere;
}

.pglc-copy-page-btn {
  display: inline-flex;
  align-items: center;
  gap: 6px;
  padding: 5px 11px;
  border-radius: 999px;
  border: 1px solid var(--vp-c-border);
  background-color: var(--pglc-surface);
  color: var(--vp-c-text-2);
  font-size: 12.5px;
  font-weight: 500;
  cursor: pointer;
  flex-shrink: 0;
  transition: border-color 150ms ease, color 150ms ease;
}

.pglc-copy-page-btn:hover {
  border-color: var(--vp-c-brand-1);
  color: var(--vp-c-text-1);
}
</style>
