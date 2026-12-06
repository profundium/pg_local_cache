import { useData } from 'vitepress'
import { computed } from 'vue'
import { LOCALES, type LocaleCode } from './ui'

export function useLocaleStrings() {
  const { lang, page } = useData()

  const localeCode = computed<LocaleCode>(() => {
    const raw = (lang.value || 'en').slice(0, 2).toLowerCase()
    if (raw in LOCALES) return raw as LocaleCode
    const rel = page.value.relativePath || ''
    const first = rel.split('/')[0]
    if (first && first in LOCALES) return first as LocaleCode
    return 'en'
  })

  const ui = computed(() => LOCALES[localeCode.value])

  function localizePath(path: string): string {
    const clean = path.startsWith('/') ? path : `/${path}`
    const prefix = ui.value.prefix
    if (!prefix) return clean
    if (clean === prefix || clean.startsWith(`${prefix}/`)) return clean
    return `${prefix}${clean}`
  }

  return { localeCode, ui, localizePath }
}
