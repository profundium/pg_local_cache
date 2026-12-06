<script setup lang="ts">
</script>

<template>
  <figure class="pglc-diagram-card">
    <div class="pglc-diagram-head">
      <span class="pglc-diagram-title">Partitioned shared-memory layout (pg_local_cache 3.1.0)</span>
    </div>
    <div class="pglc-diagram-stage">
      <svg
        viewBox="0 0 820 250"
        role="img"
        aria-labelledby="pglc-slab-title pglc-slab-desc"
      >
        <title id="pglc-slab-title">Partitioned shared-memory slab and descriptor layout</title>
        <desc id="pglc-slab-desc">Preallocated shared memory splits into 64 independent partitions. Each partition owns an LWLock, an open-addressed descriptor index, dirty markers, and a 64 KiB page slab arena with block classes from 256 bytes to 16 KiB.</desc>

        <!-- Outer Shmem Budget -->
        <rect x="14" y="14" width="792" height="222" rx="12" fill="var(--vp-c-bg-alt)" stroke="var(--vp-c-border)" stroke-width="1.5" />
        <text x="32" y="42" fill="var(--vp-c-text-1)" font-size="14" font-weight="600" font-family="var(--vp-font-family-mono)">memory_budget_mb (default 384 MiB · fixed at postmaster startup)</text>

        <!-- Partition block -->
        <rect x="32" y="60" width="238" height="156" rx="10" fill="var(--pglc-surface)" stroke="var(--vp-c-border)" stroke-width="1.5" />
        <text x="50" y="88" fill="var(--vp-c-brand-1)" font-size="14" font-weight="600" font-family="var(--vp-font-family-mono)">Partition 0 .. 63</text>
        <text x="50" y="114" fill="var(--vp-c-text-1)" font-size="14">Independent LWLock</text>
        <text x="50" y="138" fill="var(--vp-c-text-2)" font-size="14">Open-addressed index</text>
        <text x="50" y="162" fill="var(--vp-c-text-2)" font-size="14">Max probes: 64</text>
        <text x="50" y="186" fill="var(--vp-c-text-2)" font-size="14">Dirty-key markers</text>

        <!-- Descriptor + Arena -->
        <rect x="292" y="60" width="244" height="156" rx="10" fill="var(--pglc-surface)" stroke="var(--vp-c-border)" stroke-width="1.5" />
        <text x="310" y="88" fill="var(--pglc-hit)" font-size="14" font-weight="600" font-family="var(--vp-font-family-mono)">64 KiB Slab Pages</text>
        <text x="310" y="114" fill="var(--vp-c-text-1)" font-size="14">Block classes: 256 B – 16 KiB</text>
        <text x="310" y="138" fill="var(--vp-c-text-2)" font-size="14">Positive: Key + Row JSON</text>
        <text x="310" y="162" fill="var(--vp-c-text-2)" font-size="14">Negative: Key-only entry</text>
        <text x="310" y="186" fill="var(--vp-c-text-2)" font-size="14">Sampled eviction per class</text>

        <!-- Payload Frame -->
        <rect x="558" y="60" width="230" height="156" rx="10" fill="var(--pglc-surface)" stroke="var(--vp-c-border)" stroke-width="1.5" />
        <text x="576" y="88" fill="var(--pglc-fence)" font-size="14" font-weight="600" font-family="var(--vp-font-family-mono)">Row Payload Frame</text>
        <text x="576" y="114" fill="var(--vp-c-text-1)" font-size="14">36 B header + CRC32C</text>
        <text x="576" y="138" fill="var(--vp-c-text-2)" font-size="14">TupleDesc fingerprint</text>
        <text x="576" y="162" fill="var(--vp-c-text-2)" font-size="14">Fence generation</text>
        <text x="576" y="186" fill="var(--vp-c-text-2)" font-size="14">Fallback > 16 KiB to PG</text>
      </svg>
    </div>
    <figcaption class="pglc-diagram-caption">
      Descriptors (≤ 128 B each) and slab payloads are separated so millions of small rows pack densely inside one fixed budget without OOM.
    </figcaption>
  </figure>
</template>
