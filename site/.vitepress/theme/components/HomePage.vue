<script setup lang="ts">
import { withBase } from 'vitepress'
import { useLocaleStrings } from '../../locales/useLocaleStrings'
import BenchmarkStrip from './BenchmarkStrip.vue'
import CodeShowcase from './CodeShowcase.vue'
import ReadWriteTraceDiagram from './ReadWriteTraceDiagram.vue'

const { ui, localizePath } = useLocaleStrings()
</script>

<template>
  <main id="main-content" class="pglc-home">
    <!-- Viewport 1: Ivory & Lacquer / Lacquer & Ivory -->
    <section class="pglc-hero">
      <div class="pglc-hero-dots" aria-hidden="true" />
      <div class="pglc-container pglc-hero-inner">
        <h1 class="pglc-hero-title">
          {{ ui.hero.line1 }}<br />
          <em class="pglc-hero-serif">{{ ui.hero.line2 }}</em>
        </h1>

        <p class="pglc-hero-subtitle">
          {{ ui.hero.subtitle }}
        </p>

        <div class="pglc-hero-actions">
          <a :href="withBase(localizePath('/docs/QUICKSTART'))" class="pglc-btn-primary">
            {{ ui.hero.ctaPrimary }}
          </a>
          <a :href="withBase(localizePath('/docs/BENCHMARKS'))" class="pglc-btn-link">
            {{ ui.hero.ctaSecondary }} <span aria-hidden="true">→</span>
          </a>
        </div>

        <div class="pglc-hero-showcase">
          <CodeShowcase />
        </div>
      </div>
    </section>

    <!-- Section 2: Read / Write Fence Trace -->
    <section class="pglc-band">
      <div class="pglc-container">
        <div class="pglc-band-head">
          <h2>{{ ui.trace.heading }}</h2>
          <p>{{ ui.trace.lead }}</p>
        </div>
        <ReadWriteTraceDiagram />
        <p class="pglc-band-link-row">
          <a :href="withBase(localizePath('/docs/cache-invalidation'))" class="pglc-text-link">
            {{ ui.trace.learnMore }} →
          </a>
        </p>
      </div>
    </section>

    <!-- Section 3: Measured 3.1.0 Benchmarks -->
    <section class="pglc-band">
      <div class="pglc-container">
        <div class="pglc-band-head">
          <h2>{{ ui.bench.heading }}</h2>
          <p>{{ ui.bench.lead }}</p>
        </div>
        <BenchmarkStrip />
      </div>
    </section>

    <!-- Section 4: Architectural Mechanisms (Hairline Columns, No Card Clutter) -->
    <section class="pglc-band">
      <div class="pglc-container">
        <div class="pglc-band-head">
          <h2>{{ ui.mechanisms.heading }}</h2>
          <p>{{ ui.mechanisms.lead }}</p>
        </div>

        <div class="pglc-columns-3">
          <article v-for="item in ui.mechanisms.items" :key="item.title" class="pglc-mech-col">
            <h3>{{ item.title }}</h3>
            <p>{{ item.body }}</p>
            <a :href="withBase(item.href)" class="pglc-text-link">{{ item.linkText }} →</a>
          </article>
        </div>
      </div>
    </section>

    <!-- Section 5: Workload Fit -->
    <section class="pglc-band">
      <div class="pglc-container">
        <div class="pglc-band-head">
          <h2>{{ ui.fit.heading }}</h2>
          <p>
            {{ ui.fit.lead }}
            <a :href="withBase(localizePath('/docs/postgresql-caching'))" class="pglc-text-link">
              {{ ui.fit.compareLink }} →
            </a>
          </p>
        </div>

        <div class="pglc-fit-grid">
          <div class="pglc-fit-col">
            <h3 class="is-good">{{ ui.fit.goodTitle }}</h3>
            <ul>
              <li v-for="line in ui.fit.goodItems" :key="line">{{ line }}</li>
            </ul>
          </div>
          <div class="pglc-fit-col">
            <h3 class="is-skip">{{ ui.fit.skipTitle }}</h3>
            <ul>
              <li v-for="line in ui.fit.skipItems" :key="line">{{ line }}</li>
            </ul>
          </div>
        </div>
      </div>
    </section>

    <!-- Section 6: Engineering Notes -->
    <section class="pglc-band">
      <div class="pglc-container">
        <div class="pglc-band-head pglc-band-head-row">
          <div>
            <h2>{{ ui.blog.heading }}</h2>
            <p>{{ ui.blog.lead }}</p>
          </div>
          <div class="pglc-notes-links">
            <a :href="withBase(localizePath('/blog/'))" class="pglc-text-link">
              {{ ui.blog.allLink }} →
            </a>
          </div>
        </div>

        <div class="pglc-columns-3">
          <article v-for="post in ui.blog.posts.slice(0, 3)" :key="post.slug" class="pglc-mech-col">
            <span class="pglc-note-topic">{{ ui.blog.topics[post.topic] }} · {{ post.date }}</span>
            <h3>
              <a :href="withBase(localizePath(`/blog/${post.slug}`))" class="pglc-note-title-link">
                {{ post.title }}
              </a>
            </h3>
            <p>{{ post.description }}</p>
          </article>
        </div>
      </div>
    </section>

    <footer class="pglc-footer">
      <div class="pglc-container pglc-footer-inner">
        <span>{{ ui.footer.summary }}</span>
        <div class="pglc-footer-links">
          <a :href="withBase(localizePath('/docs/QUICKSTART'))">{{ ui.hero.ctaPrimary }}</a>
          <a :href="withBase(localizePath('/docs/TECHNICAL'))">Reference</a>
          <a :href="withBase(localizePath('/feed.xml'))">{{ ui.blog.feedLink }}</a>
          <a href="https://github.com/profundium/pg_local_cache/releases/latest">{{ ui.footer.releases }}</a>
        </div>
      </div>
    </footer>
  </main>
</template>

<style scoped>
.pglc-home {
  color: var(--vp-c-text-1);
}

.pglc-container {
  max-width: 1000px;
  margin: 0 auto;
  padding: 0 24px;
}

/* Viewport 1 Hero — faithful to Comp 09 */
.pglc-hero {
  position: relative;
  overflow: hidden;
  padding: clamp(60px, 8.5vh, 108px) 0 clamp(56px, 7vh, 88px);
}

.pglc-hero-dots {
  position: absolute;
  inset: 0;
  pointer-events: none;
  background-image: radial-gradient(var(--pglc-dot-color) 1.2px, transparent 1.2px);
  background-size: 20px 20px;
  mask-image: radial-gradient(ellipse 76% 68% at 50% 42%, transparent 28%, black 88%);
  -webkit-mask-image: radial-gradient(ellipse 76% 68% at 50% 42%, transparent 28%, black 88%);
}

.pglc-hero-inner {
  position: relative;
  text-align: center;
}

.pglc-hero-title {
  margin: 0 auto;
  max-width: 18ch;
  font-size: clamp(2.35rem, 5.1vw, 3.85rem);
  font-weight: 600;
  line-height: 1.07;
  letter-spacing: -0.032em;
  color: var(--vp-c-text-1);
}

.pglc-hero-serif {
  font-family: var(--pglc-font-serif);
  font-style: italic;
  font-weight: 500;
  letter-spacing: -0.02em;
}

.pglc-hero-subtitle {
  margin: 22px auto 0;
  max-width: 56ch;
  font-size: clamp(1rem, 1.35vw, 1.125rem);
  line-height: 1.62;
  color: var(--vp-c-text-2);
}

.pglc-hero-actions {
  margin-top: 30px;
  display: flex;
  align-items: center;
  justify-content: center;
  gap: 24px;
  flex-wrap: wrap;
}

.pglc-btn-primary {
  display: inline-flex;
  align-items: center;
  justify-content: center;
  height: 44px;
  padding: 0 24px;
  border-radius: 999px;
  background-color: var(--vp-c-brand-1);
  color: #ffffff;
  font-size: 14.5px;
  font-weight: 500;
  text-decoration: none;
  transition: background-color 150ms ease, transform 150ms ease;
}

.pglc-btn-primary:hover {
  background-color: var(--vp-c-brand-2);
  transform: translateY(-1px);
}

.pglc-btn-link {
  display: inline-flex;
  align-items: center;
  gap: 6px;
  font-size: 14.5px;
  font-weight: 500;
  color: var(--vp-c-text-1);
  text-decoration: none;
  padding: 8px 4px;
  transition: color 150ms ease;
}

.pglc-btn-link:hover {
  color: var(--vp-c-brand-1);
}

.pglc-hero-showcase {
  margin-top: 44px;
}

/* Below-the-fold calm editorial bands */
.pglc-band {
  padding: 64px 0;
  border-top: 1px solid var(--vp-c-divider);
}

.pglc-band-head {
  margin-bottom: 24px;
}

.pglc-band-head-row {
  display: flex;
  align-items: flex-end;
  justify-content: space-between;
  gap: 16px;
  flex-wrap: wrap;
}

.pglc-band-head h2 {
  margin: 0 0 8px;
  font-size: clamp(1.45rem, 2.5vw, 1.85rem);
  font-weight: 600;
  letter-spacing: -0.025em;
  line-height: 1.22;
}

.pglc-band-head p {
  margin: 0;
  font-size: 15.5px;
  line-height: 1.6;
  color: var(--vp-c-text-2);
  max-width: 62ch;
}

.pglc-band-link-row {
  margin: 12px 0 0;
}

.pglc-text-link {
  font-size: 14px;
  font-weight: 500;
  color: var(--vp-c-brand-1);
  text-decoration: none;
}

.pglc-text-link:hover {
  text-decoration: underline;
  text-underline-offset: 3px;
}

.pglc-columns-3 {
  display: grid;
  grid-template-columns: repeat(3, minmax(0, 1fr));
  gap: 28px;
}

.pglc-mech-col {
  padding-top: 18px;
  border-top: 1px solid var(--vp-c-border);
}

.pglc-mech-col h3 {
  margin: 0 0 8px;
  font-size: 16px;
  font-weight: 600;
  letter-spacing: -0.015em;
  color: var(--vp-c-text-1);
}

.pglc-mech-col p {
  margin: 0 0 12px;
  font-size: 14.5px;
  line-height: 1.62;
  color: var(--vp-c-text-2);
}

.pglc-note-topic {
  display: block;
  margin-bottom: 8px;
  font-family: var(--vp-font-family-mono);
  font-size: 12px;
  color: var(--vp-c-text-3);
}

.pglc-note-title-link {
  color: var(--vp-c-text-1);
  text-decoration: none;
}

.pglc-note-title-link:hover {
  color: var(--vp-c-brand-1);
}

.pglc-fit-grid {
  display: grid;
  grid-template-columns: repeat(2, minmax(0, 1fr));
  gap: 24px;
}

.pglc-fit-col {
  border: 1px solid var(--vp-c-border);
  border-radius: 14px;
  background-color: var(--pglc-surface);
  padding: 22px 24px;
}

.pglc-fit-col h3 {
  margin: 0 0 14px;
  font-size: 15.5px;
  font-weight: 600;
}

.pglc-fit-col h3.is-good {
  color: var(--pglc-hit);
}

.pglc-fit-col h3.is-skip {
  color: var(--pglc-fence);
}

.pglc-fit-col ul {
  margin: 0;
  padding-left: 18px;
  display: grid;
  gap: 8px;
  font-size: 14.5px;
  line-height: 1.55;
  color: var(--vp-c-text-2);
}

.pglc-footer {
  border-top: 1px solid var(--vp-c-divider);
  padding: 28px 0 40px;
  font-size: 13.5px;
  color: var(--vp-c-text-3);
}

.pglc-footer-inner {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: 16px;
  flex-wrap: wrap;
}

.pglc-footer-links {
  display: flex;
  gap: 18px;
  flex-wrap: wrap;
}

.pglc-footer-links a {
  color: var(--vp-c-text-2);
  text-decoration: none;
}

.pglc-footer-links a:hover {
  color: var(--vp-c-brand-1);
}

@media (max-width: 820px) {
  .pglc-columns-3,
  .pglc-fit-grid {
    grid-template-columns: 1fr;
  }
}

@media (max-width: 640px) {
  .pglc-hero {
    padding: 44px 0 44px;
  }

  .pglc-hero-showcase {
    margin-top: 32px;
  }

  .pglc-band {
    padding: 44px 0;
  }
}
</style>
