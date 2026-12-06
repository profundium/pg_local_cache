<script setup lang="ts">
import { ref } from 'vue'
import benchData from '../../data/benchmarks-3.1.0.json'
import { useLocaleStrings } from '../../locales/useLocaleStrings'

const { ui } = useLocaleStrings()
const tab = ref<'pinned' | 'all' | 'write' | 'safety'>('pinned')

function fmt(n: number | null | undefined): string {
  if (n == null) return '—'
  return n.toLocaleString('en-US')
}

function fmtCell(cell: { reqS: number; p99Ms: number; vcpu: number } | null | undefined): string {
  if (!cell) return '—'
  return `${fmt(cell.reqS)} (${cell.p99Ms} ms, ${cell.vcpu} vCPU)`
}
</script>

<template>
  <div class="pglc-explorer">
    <div class="pglc-explorer-head">
      <span class="pglc-explorer-title">{{ ui.bench.exploreHeading }}</span>
      <div class="pglc-explorer-tabs" role="tablist">
        <button
          type="button"
          role="tab"
          :aria-selected="tab === 'pinned'"
          class="pglc-exp-tab"
          :class="{ 'is-active': tab === 'pinned' }"
          @click="tab = 'pinned'"
        >
          {{ ui.bench.tabPinned }}
        </button>
        <button
          type="button"
          role="tab"
          :aria-selected="tab === 'all'"
          class="pglc-exp-tab"
          :class="{ 'is-active': tab === 'all' }"
          @click="tab = 'all'"
        >
          {{ ui.bench.tabAllCores }}
        </button>
        <button
          type="button"
          role="tab"
          :aria-selected="tab === 'write'"
          class="pglc-exp-tab"
          :class="{ 'is-active': tab === 'write' }"
          @click="tab = 'write'"
        >
          {{ ui.bench.tabWriteOverhead }}
        </button>
        <button
          type="button"
          role="tab"
          :aria-selected="tab === 'safety'"
          class="pglc-exp-tab"
          :class="{ 'is-active': tab === 'safety' }"
          @click="tab = 'safety'"
        >
          {{ ui.bench.tabSafety }}
        </button>
      </div>
    </div>

    <div class="pglc-explorer-body">
      <table v-if="tab === 'pinned'" class="pglc-exp-table">
        <thead>
          <tr>
            <th>{{ ui.bench.colWorkload }}</th>
            <th>{{ ui.bench.colPglc }}</th>
            <th>{{ ui.bench.colValkey1 }}</th>
            <th>{{ ui.bench.colValkey2n }}</th>
            <th>{{ ui.bench.colSql }}</th>
          </tr>
        </thead>
        <tbody>
          <tr v-for="r in benchData.pinnedMatrix" :key="`${r.pairs}-${r.keySet}`">
            <td>
              {{ r.pairs === 1 ? ui.bench.vcpuPair : `${r.pairs} ${ui.bench.vcpuPairs}` }} ·
              {{ r.keySet === 'hot' ? ui.bench.hotKeys : ui.bench.randomKeys }}
            </td>
            <td class="is-strong">{{ fmtCell(r.pglc) }}</td>
            <td>{{ fmtCell(r.valkey1) }}</td>
            <td>{{ fmtCell(r.valkey2n) }}</td>
            <td>{{ fmtCell(r.sql) }}</td>
          </tr>
        </tbody>
      </table>

      <table v-else-if="tab === 'all'" class="pglc-exp-table">
        <thead>
          <tr>
            <th>{{ ui.bench.colWorkload }}</th>
            <th>{{ ui.bench.colPglc }}</th>
            <th>{{ ui.bench.colValkey8 }}</th>
            <th>{{ ui.bench.colValkey1 }}</th>
            <th>{{ ui.bench.colSql }}</th>
          </tr>
        </thead>
        <tbody>
          <tr v-for="r in benchData.allCoreMatrix" :key="`${r.keySet}-${r.batch}-${r.clients}`">
            <td>
              {{ r.keySet === 'hot' ? ui.bench.hotKeys : ui.bench.randomKeys }} ·
              MGET {{ r.batch }} · {{ r.clients }}c
            </td>
            <td class="is-strong">{{ fmtCell(r.pglc) }}</td>
            <td>{{ fmtCell(r.valkey8) }}</td>
            <td>{{ fmtCell(r.valkey1) }}</td>
            <td>{{ fmtCell(r.sql) }}</td>
          </tr>
        </tbody>
      </table>

      <table v-else-if="tab === 'write'" class="pglc-exp-table">
        <thead>
          <tr>
            <th>{{ ui.bench.colOp }}</th>
            <th>{{ ui.bench.colSyncCommit }}</th>
            <th>{{ ui.bench.colClients }}</th>
            <th>{{ ui.bench.colPlain }}</th>
            <th>{{ ui.bench.colPglc }}</th>
            <th>{{ ui.bench.colValkeyDel }}</th>
          </tr>
        </thead>
        <tbody>
          <tr v-for="r in benchData.writeMatrix" :key="`${r.op}-${r.synchronousCommit}-${r.clients}`">
            <td>{{ r.op.toUpperCase() }}</td>
            <td><code>{{ r.synchronousCommit }}</code></td>
            <td>{{ r.clients }}</td>
            <td>{{ fmt(r.plain?.txS) }} tx/s ({{ r.plain?.usPerTx }} µs)</td>
            <td class="is-strong">
              {{ fmt(r.pglc?.txS) }} tx/s ({{ r.pglc?.deltaPct }}%)
            </td>
            <td>
              {{ fmt(r.valkey?.txS) }} tx/s ({{ r.valkey?.deltaPct }}%)
            </td>
          </tr>
        </tbody>
      </table>

      <div v-else class="pglc-safety-notes">
        <p>{{ ui.bench.staleZeroNote }}</p>
        <p>{{ ui.bench.soakNote }}</p>
      </div>
    </div>
  </div>
</template>

<style scoped>
.pglc-explorer {
  margin: 24px 0;
  border: 1px solid var(--vp-c-border);
  border-radius: 14px;
  background-color: var(--pglc-surface);
  overflow: hidden;
  box-shadow: var(--pglc-shadow-soft);
}

.pglc-explorer-head {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: 12px;
  padding: 12px 18px;
  border-bottom: 1px solid var(--vp-c-divider);
  background-color: var(--vp-c-bg-alt);
  flex-wrap: wrap;
}

.pglc-explorer-title {
  font-size: 13.5px;
  font-weight: 600;
  color: var(--vp-c-text-1);
}

.pglc-explorer-tabs {
  display: flex;
  gap: 4px;
  flex-wrap: wrap;
}

.pglc-exp-tab {
  border: 1px solid var(--vp-c-border);
  background-color: var(--vp-c-bg);
  color: var(--vp-c-text-2);
  font-size: 12.5px;
  font-weight: 500;
  padding: 5px 11px;
  border-radius: 999px;
  cursor: pointer;
  transition: border-color 140ms ease, color 140ms ease, background-color 140ms ease;
}

.pglc-exp-tab.is-active {
  background-color: var(--vp-c-text-1);
  border-color: var(--vp-c-text-1);
  color: var(--vp-c-bg);
}

.pglc-explorer-body {
  padding: 14px 18px;
  overflow-x: auto;
}

.pglc-exp-table {
  width: 100%;
  margin: 0 !important;
  border: 0 !important;
  font-size: 13px !important;
  font-variant-numeric: tabular-nums;
}

.pglc-exp-table .is-strong {
  color: var(--vp-c-text-1);
  font-weight: 600;
}

.pglc-safety-notes {
  display: grid;
  gap: 10px;
  padding: 8px 4px;
  font-size: 14px;
  line-height: 1.65;
  color: var(--vp-c-text-2);
}

.pglc-safety-notes p {
  margin: 0;
}
</style>
