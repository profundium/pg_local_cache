<script setup lang="ts">
import { withBase } from 'vitepress'
import { computed } from 'vue'
import benchData from '../../data/benchmarks-3.1.0.json'
import { useLocaleStrings } from '../../locales/useLocaleStrings'

const { ui, localizePath } = useLocaleStrings()

const maxVal = computed(() => Math.max(benchData.hero.pglcReqS, benchData.hero.valkeyIo1ReqS, 1))

const rows = computed(() => [
  {
    id: 'pglc',
    label: ui.value.bench.pglcLabel,
    value: benchData.hero.pglcReqS,
    vcpu: '1.99 vCPU',
    accent: true,
  },
  {
    id: 'valkey1',
    label: ui.value.bench.valkey1Label,
    value: benchData.hero.valkeyIo1ReqS,
    vcpu: '0.85 vCPU',
    accent: false,
  },
  {
    id: 'valkey2n',
    label: ui.value.bench.valkey2nLabel,
    value: benchData.hero.valkeyIo2nReqS,
    vcpu: '2.00 vCPU',
    accent: false,
  },
  {
    id: 'sql',
    label: ui.value.bench.sqlLabel,
    value: benchData.hero.sqlReqS,
    vcpu: '2.00 vCPU',
    accent: false,
  },
])

function formatNum(n: number): string {
  return n.toLocaleString('en-US')
}
</script>

<template>
  <div class="pglc-bench-card">
    <div class="pglc-bench-meta">
      <span>{{ ui.bench.pinnedLabel }}</span>
      <span class="pglc-bench-build">build {{ benchData.hero.build }}</span>
    </div>

    <div class="pglc-bench-bars">
      <div v-for="row in rows" :key="row.id" class="pglc-bench-row">
        <div class="pglc-bench-label">
          <span>{{ row.label }}</span>
          <span class="pglc-bench-num">
            <strong>{{ formatNum(row.value) }}</strong> {{ ui.bench.unitReqS }}
            <span class="pglc-bench-vcpu">· {{ row.vcpu }}</span>
          </span>
        </div>
        <div class="pglc-bench-track" aria-hidden="true">
          <div
            class="pglc-bench-fill"
            :class="{ 'is-accent': row.accent }"
            :style="{ width: `${Math.max(4, Math.round((row.value / maxVal) * 100))}%` }"
          />
        </div>
      </div>
    </div>

    <div class="pglc-bench-foot">
      <p>{{ ui.bench.footnote }}</p>
      <a :href="withBase(localizePath('/docs/BENCHMARKS'))" class="pglc-inline-link">
        {{ ui.bench.exploreLink }} →
      </a>
    </div>
  </div>
</template>

<style scoped>
.pglc-bench-card {
  border: 1px solid var(--vp-c-border);
  border-radius: 14px;
  background-color: var(--pglc-surface);
  padding: 22px 24px;
  box-shadow: var(--pglc-shadow-soft);
}

.pglc-bench-meta {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: 12px;
  flex-wrap: wrap;
  font-size: 13px;
  color: var(--vp-c-text-2);
  padding-bottom: 16px;
  border-bottom: 1px solid var(--vp-c-divider);
}

.pglc-bench-build {
  font-family: var(--vp-font-family-mono);
  font-size: 12px;
  color: var(--vp-c-text-3);
}

.pglc-bench-bars {
  display: grid;
  gap: 16px;
  padding: 20px 0;
}

.pglc-bench-label {
  display: flex;
  justify-content: space-between;
  align-items: baseline;
  gap: 12px;
  flex-wrap: wrap;
  margin-bottom: 6px;
  font-size: 14px;
  color: var(--vp-c-text-1);
}

.pglc-bench-num {
  font-family: var(--vp-font-family-mono);
  font-size: 13.5px;
  font-variant-numeric: tabular-nums;
}

.pglc-bench-vcpu {
  color: var(--vp-c-text-3);
  font-size: 12.5px;
}

.pglc-bench-track {
  height: 8px;
  border-radius: 999px;
  background-color: var(--vp-c-bg-alt);
  overflow: hidden;
}

.pglc-bench-fill {
  height: 100%;
  border-radius: 999px;
  background-color: var(--vp-c-text-3);
}

.pglc-bench-fill.is-accent {
  background-color: var(--vp-c-brand-1);
}

.pglc-bench-foot {
  display: flex;
  align-items: flex-end;
  justify-content: space-between;
  gap: 16px;
  flex-wrap: wrap;
  padding-top: 16px;
  border-top: 1px solid var(--vp-c-divider);
}

.pglc-bench-foot p {
  margin: 0;
  font-size: 13px;
  line-height: 1.55;
  color: var(--vp-c-text-2);
  max-width: 60ch;
}

.pglc-inline-link {
  font-size: 13.5px;
  font-weight: 500;
  color: var(--vp-c-brand-1);
  text-decoration: none;
  white-space: nowrap;
}

.pglc-inline-link:hover {
  text-decoration: underline;
  text-underline-offset: 3px;
}
</style>
