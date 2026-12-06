<script setup lang="ts">
import { ref } from 'vue'
import { useLocaleStrings } from '../../locales/useLocaleStrings'

const { ui } = useLocaleStrings()
const mode = ref<'read' | 'write'>('read')
</script>

<template>
  <figure class="pglc-diagram-card">
    <div class="pglc-diagram-head">
      <span class="pglc-diagram-title">
        {{ mode === 'read' ? ui.trace.readTitle : ui.trace.writeTitle }}
      </span>
      <div class="pglc-diagram-tabs" role="tablist" :aria-label="ui.trace.heading">
        <button
          type="button"
          role="tab"
          :aria-selected="mode === 'read'"
          class="pglc-diagram-tab"
          :class="{ 'is-active': mode === 'read' }"
          @click="mode = 'read'"
        >
          {{ ui.trace.tabRead }}
        </button>
        <button
          type="button"
          role="tab"
          :aria-selected="mode === 'write'"
          class="pglc-diagram-tab"
          :class="{ 'is-active': mode === 'write' }"
          @click="mode = 'write'"
        >
          {{ ui.trace.tabWrite }}
        </button>
      </div>
    </div>

    <div class="pglc-diagram-stage">
      <svg
        v-if="mode === 'read'"
        viewBox="0 0 820 236"
        role="img"
        aria-labelledby="pglc-read-svg-title pglc-read-svg-desc"
      >
        <title id="pglc-read-svg-title">{{ ui.trace.readTitle }}</title>
        <desc id="pglc-read-svg-desc">{{ ui.trace.readDesc }}</desc>
        <defs>
          <marker id="pglc-arrow-hit" viewBox="0 0 10 10" refX="8.5" refY="5" markerWidth="6" markerHeight="6" orient="auto">
            <path d="M1 1.5L8.5 5L1 8.5" fill="none" stroke="var(--pglc-hit)" stroke-width="1.6" stroke-linecap="round" stroke-linejoin="round" />
          </marker>
          <marker id="pglc-arrow-miss" viewBox="0 0 10 10" refX="8.5" refY="5" markerWidth="6" markerHeight="6" orient="auto">
            <path d="M1 1.5L8.5 5L1 8.5" fill="none" stroke="var(--pglc-fence)" stroke-width="1.6" stroke-linecap="round" stroke-linejoin="round" />
          </marker>
          <marker id="pglc-arrow-neutral" viewBox="0 0 10 10" refX="8.5" refY="5" markerWidth="6" markerHeight="6" orient="auto">
            <path d="M1 1.5L8.5 5L1 8.5" fill="none" stroke="var(--vp-c-text-2)" stroke-width="1.6" stroke-linecap="round" stroke-linejoin="round" />
          </marker>
        </defs>

        <!-- Client -->
        <rect x="18" y="84" width="144" height="68" rx="10" fill="var(--vp-c-bg-alt)" stroke="var(--vp-c-border)" stroke-width="1.5" />
        <text x="90" y="113" text-anchor="middle" fill="var(--vp-c-text-1)" font-size="14" font-weight="600" font-family="var(--vp-font-family-mono)">{{ ui.trace.clientLabel }}</text>
        <text x="90" y="135" text-anchor="middle" fill="var(--vp-c-text-2)" font-size="14">id = 42</text>

        <!-- Arrow Client -> Partition -->
        <line x1="162" y1="118" x2="226" y2="118" stroke="var(--vp-c-text-2)" stroke-width="1.6" marker-end="url(#pglc-arrow-neutral)" />

        <!-- Partition LWLock -->
        <rect x="232" y="76" width="214" height="84" rx="10" fill="var(--pglc-surface)" stroke="var(--vp-c-border)" stroke-width="1.5" />
        <text x="339" y="109" text-anchor="middle" fill="var(--vp-c-text-1)" font-size="14" font-weight="600">{{ ui.trace.indexLabel }}</text>
        <text x="339" y="133" text-anchor="middle" fill="var(--vp-c-text-2)" font-size="14" font-family="var(--vp-font-family-mono)">64 partitions · 64 KiB slab</text>

        <!-- Hit branch (solid emerald) -->
        <path d="M446 102 C486 102, 488 54, 526 54" fill="none" stroke="var(--pglc-hit)" stroke-width="2" marker-end="url(#pglc-arrow-hit)" />
        <rect x="532" y="20" width="270" height="70" rx="10" fill="var(--pglc-hit-soft)" stroke="var(--pglc-hit)" stroke-width="1.5" />
        <text x="667" y="49" text-anchor="middle" fill="var(--pglc-hit)" font-size="14" font-weight="600">{{ ui.trace.hitTitle }}</text>
        <text x="667" y="71" text-anchor="middle" fill="var(--vp-c-text-1)" font-size="14">{{ ui.trace.hitSub }}</text>

        <!-- Miss branch (dashed amber) -->
        <path d="M446 134 C486 134, 488 182, 526 182" fill="none" stroke="var(--pglc-fence)" stroke-width="2" stroke-dasharray="6 4" marker-end="url(#pglc-arrow-miss)" />
        <rect x="532" y="146" width="270" height="70" rx="10" fill="var(--pglc-fence-soft)" stroke="var(--pglc-fence)" stroke-width="1.5" stroke-dasharray="5 3" />
        <text x="667" y="175" text-anchor="middle" fill="var(--pglc-fence)" font-size="14" font-weight="600">{{ ui.trace.missTitle }}</text>
        <text x="667" y="197" text-anchor="middle" fill="var(--vp-c-text-1)" font-size="14">{{ ui.trace.missSub }}</text>
      </svg>

      <svg
        v-else
        viewBox="0 0 820 236"
        role="img"
        aria-labelledby="pglc-write-svg-title pglc-write-svg-desc"
      >
        <title id="pglc-write-svg-title">{{ ui.trace.writeTitle }}</title>
        <desc id="pglc-write-svg-desc">{{ ui.trace.writeDesc }}</desc>
        <defs>
          <marker id="pglc-w-arrow-commit" viewBox="0 0 10 10" refX="8.5" refY="5" markerWidth="6" markerHeight="6" orient="auto">
            <path d="M1 1.5L8.5 5L1 8.5" fill="none" stroke="var(--vp-c-brand-1)" stroke-width="1.6" stroke-linecap="round" stroke-linejoin="round" />
          </marker>
          <marker id="pglc-w-arrow-rollback" viewBox="0 0 10 10" refX="8.5" refY="5" markerWidth="6" markerHeight="6" orient="auto">
            <path d="M1 1.5L8.5 5L1 8.5" fill="none" stroke="var(--pglc-hit)" stroke-width="1.6" stroke-linecap="round" stroke-linejoin="round" />
          </marker>
          <marker id="pglc-w-arrow-neutral" viewBox="0 0 10 10" refX="8.5" refY="5" markerWidth="6" markerHeight="6" orient="auto">
            <path d="M1 1.5L8.5 5L1 8.5" fill="none" stroke="var(--vp-c-text-2)" stroke-width="1.6" stroke-linecap="round" stroke-linejoin="round" />
          </marker>
        </defs>

        <!-- Writer -->
        <rect x="18" y="84" width="188" height="68" rx="10" fill="var(--vp-c-bg-alt)" stroke="var(--vp-c-border)" stroke-width="1.5" />
        <text x="112" y="113" text-anchor="middle" fill="var(--vp-c-text-1)" font-size="14" font-weight="600" font-family="var(--vp-font-family-mono)">{{ ui.trace.writerLabel }}</text>
        <text x="112" y="135" text-anchor="middle" fill="var(--vp-c-text-2)" font-size="14">ALWAYS trigger</text>

        <line x1="206" y1="118" x2="254" y2="118" stroke="var(--vp-c-text-2)" stroke-width="1.6" marker-end="url(#pglc-w-arrow-neutral)" />

        <!-- Pre-commit fence -->
        <rect x="260" y="76" width="214" height="84" rx="10" fill="var(--pglc-surface)" stroke="var(--vp-c-border)" stroke-width="1.5" />
        <text x="367" y="109" text-anchor="middle" fill="var(--vp-c-text-1)" font-size="14" font-weight="600">{{ ui.trace.fenceLabel }}</text>
        <text x="367" y="133" text-anchor="middle" fill="var(--vp-c-text-2)" font-size="14" font-family="var(--vp-font-family-mono)">tx-local dirty keys</text>

        <!-- Commit path -->
        <path d="M474 102 C508 102, 510 54, 540 54" fill="none" stroke="var(--vp-c-brand-1)" stroke-width="2" marker-end="url(#pglc-w-arrow-commit)" />
        <rect x="546" y="20" width="256" height="68" rx="10" fill="var(--vp-c-brand-soft)" stroke="var(--vp-c-brand-1)" stroke-width="1.5" />
        <text x="674" y="59" text-anchor="middle" fill="var(--vp-c-text-1)" font-size="14" font-weight="600">{{ ui.trace.commitOutcome }}</text>

        <!-- Rollback path -->
        <path d="M474 134 C508 134, 510 182, 540 182" fill="none" stroke="var(--pglc-hit)" stroke-width="2" stroke-dasharray="6 4" marker-end="url(#pglc-w-arrow-rollback)" />
        <rect x="546" y="146" width="256" height="68" rx="10" fill="var(--pglc-hit-soft)" stroke="var(--pglc-hit)" stroke-width="1.5" stroke-dasharray="5 3" />
        <text x="674" y="185" text-anchor="middle" fill="var(--vp-c-text-1)" font-size="14" font-weight="600">{{ ui.trace.rollbackOutcome }}</text>
      </svg>
    </div>

    <figcaption class="pglc-diagram-caption">
      {{ mode === 'read' ? ui.trace.readCaption : ui.trace.writeCaption }}
    </figcaption>
  </figure>
</template>
