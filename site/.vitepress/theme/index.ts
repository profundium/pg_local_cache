import type { Theme } from 'vitepress'
import DefaultTheme from 'vitepress/theme'
import { h } from 'vue'
import BenchmarkExplorer from './components/BenchmarkExplorer.vue'
import BenchmarkStrip from './components/BenchmarkStrip.vue'
import BlogIndex from './components/BlogIndex.vue'
import CodeShowcase from './components/CodeShowcase.vue'
import DocTopBar from './components/DocTopBar.vue'
import HomePage from './components/HomePage.vue'
import ReadWriteTraceDiagram from './components/ReadWriteTraceDiagram.vue'
import SlabArenaDiagram from './components/SlabArenaDiagram.vue'
import { setupSiteAnalytics } from './analytics'
import './custom.css'

const theme: Theme = {
  extends: DefaultTheme,
  Layout() {
    return h(DefaultTheme.Layout, null, {
      'doc-before': () => h(DocTopBar),
    })
  },
  enhanceApp({ app }) {
    if (typeof window !== 'undefined') {
      setupSiteAnalytics()
    }
    app.component('HomePage', HomePage)
    app.component('CodeShowcase', CodeShowcase)
    app.component('ReadWriteTraceDiagram', ReadWriteTraceDiagram)
    app.component('SlabArenaDiagram', SlabArenaDiagram)
    app.component('BenchmarkStrip', BenchmarkStrip)
    app.component('BenchmarkExplorer', BenchmarkExplorer)
    app.component('BlogIndex', BlogIndex)
  },
}

export default theme
