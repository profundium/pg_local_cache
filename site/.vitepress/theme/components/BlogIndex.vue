<script setup lang="ts">
import { withBase } from 'vitepress'
import { useLocaleStrings } from '../../locales/useLocaleStrings'

const { ui, localizePath } = useLocaleStrings()
</script>

<template>
  <div class="pglc-blog-list">
    <article v-for="post in ui.blog.posts" :key="post.slug" class="pglc-blog-item">
      <div class="pglc-blog-meta">
        <span class="pglc-blog-topic">{{ ui.blog.topics[post.topic] }}</span>
        <time :datetime="post.date">{{ post.date }}</time>
      </div>
      <h2>
        <a :href="withBase(localizePath(`/blog/${post.slug}`))">{{ post.title }}</a>
      </h2>
      <p>{{ post.description }}</p>
      <a :href="withBase(localizePath(`/blog/${post.slug}`))" class="pglc-blog-read">
        {{ ui.blog.readLink }} →
      </a>
    </article>

    <div class="pglc-blog-feed">
      <a :href="withBase(localizePath('/feed.xml'))">{{ ui.blog.feedLink }}</a>
    </div>
  </div>
</template>

<style scoped>
.pglc-blog-list {
  display: grid;
  gap: 24px;
  margin-top: 28px;
}

.pglc-blog-item {
  border: 1px solid var(--vp-c-border);
  border-radius: 14px;
  background-color: var(--pglc-surface);
  padding: 22px 24px;
  box-shadow: var(--pglc-shadow-soft);
}

.pglc-blog-meta {
  display: flex;
  align-items: center;
  gap: 12px;
  font-size: 12.5px;
  color: var(--vp-c-text-3);
  font-family: var(--vp-font-family-mono);
}

.pglc-blog-topic {
  color: var(--vp-c-brand-1);
  font-weight: 500;
}

.pglc-blog-item h2 {
  margin: 10px 0 8px !important;
  padding: 0 !important;
  border: 0 !important;
  font-size: 1.25rem !important;
}

.pglc-blog-item h2 a {
  color: var(--vp-c-text-1);
  text-decoration: none;
}

.pglc-blog-item h2 a:hover {
  color: var(--vp-c-brand-1);
}

.pglc-blog-item p {
  margin: 0 0 12px;
  color: var(--vp-c-text-2);
  font-size: 15px;
}

.pglc-blog-read {
  font-size: 13.5px;
  font-weight: 500;
  color: var(--vp-c-brand-1);
  text-decoration: none;
}

.pglc-blog-read:hover {
  text-decoration: underline;
}

.pglc-blog-feed {
  padding-top: 6px;
  font-size: 13.5px;
}
</style>
