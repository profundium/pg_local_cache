declare global {
  interface Window {
    gtag?: (...args: unknown[]) => void
  }
}

export type CodeKind = 'install' | 'sql' | 'resp' | 'other'
export type CopyResult = 'copied' | 'selected'
export type DownloadDestination = 'github_release' | 'pgxn' | 'pigsty' | 'other'

let initialized = false

function trackEvent(name: string, parameters: Record<string, string>) {
  try {
    if (typeof window !== 'undefined' && typeof window.gtag === 'function') {
      window.gtag('event', name, parameters)
    }
  } catch {
    // Analytics failures must not affect site behavior.
  }
}

export function classifyCodeKind(text: string): CodeKind {
  try {
    const source = String(text)
    const installCommands = [
      /(?:^|[\n;&|])[ \t]*(?:\$[ \t]*)?(?:(?:sudo|doas)[ \t]+)*(?:apt-get|apt|dnf|yum)\b[^\n;&|]*\binstall\b/im,
      /(?:^|[\n;&|])[ \t]*(?:\$[ \t]*)?(?:(?:sudo|doas)[ \t]+)*pgxn\b[^\n;&|]*\binstall\b/im,
      /(?:^|[\n;&|])[ \t]*(?:\$[ \t]*)?(?:(?:sudo|doas)[ \t]+)*(?:g?make)[ \t]+install\b/im,
      /(?:^|[\n;&|])[ \t]*(?:\$[ \t]*)?(?:(?:sudo|doas)[ \t]+)*nix(?:-env)?\b/im,
      /(?:^|[\n;&|])[ \t]*(?:\$[ \t]*)?(?:(?:sudo|doas)[ \t]+)*pig\b[^\n;&|]*\binstall\b/im,
      /(?:^|[\n;&|])[ \t]*(?:\$[ \t]*)?(?:(?:sudo|doas)[ \t]+)*(?:rpm|dpkg)[ \t]+-i\b/im,
    ]
    if (installCommands.some((pattern) => pattern.test(source))) return 'install'
    if (/\b(?:CREATE\s+EXTENSION|SELECT\b|ALTER\s+SYSTEM|attach_table\b)/i.test(source)) return 'sql'
    if (
      /\bredis-cli\b|\bMGET\b|\bRESP2?\b|\b(?:redis|valkey)\.NewClient\b|\bMGet\s*\(|\b(?:client|conn|connection)\.(?:Do|Send|Receive|SendCommand)\s*\(/i.test(
        source,
      )
    ) {
      return 'resp'
    }
  } catch {
    return 'other'
  }
  return 'other'
}

export function trackCopyCode(text: string, copyResult: CopyResult) {
  trackEvent('copy_code', {
    code_kind: classifyCodeKind(text),
    copy_result: copyResult,
  })
}

function handleExternalLinkClick(anchor: HTMLAnchorElement) {
  const href = anchor.getAttribute('href')
  if (!href) return
  const url = new URL(href, window.location.href)
  if (url.origin === window.location.origin) return

  const hostname = url.hostname.toLowerCase()
  const pathname = url.pathname
  const linkUrl = `${url.origin}${pathname}`
  const isProjectRepository =
    hostname === 'github.com' && /^\/profundium\/pg_local_cache(?:\/|$)/i.test(pathname)
  const isProjectRelease =
    isProjectRepository && /^\/profundium\/pg_local_cache\/releases(?:\/|$)/i.test(pathname)
  const isPackageRepositoryHost = /^(?:repo|packages?|apt|yum|dnf|rpm|deb)\./i.test(hostname)
  const isPackageRepositoryPath =
    /(?:^|\/)(?:packages?|repos?|repositories?|apt|yum|dnf|rpm|deb)(?:\/|$)/i.test(pathname)
  const isProjectPackagePath = /(?:^|\/)(?:pg_local_cache|pglc)(?:[-/.]|$)/i.test(pathname)
  const isPackageArtifact = /\.(?:deb|rpm|pkg|tar\.gz)$/i.test(pathname)
  const isPigstyRepository =
    /^repo\.pigsty\.(?:io|cc)$/i.test(hostname) &&
    (/^\/(?:apt|yum)(?:\/|$)/i.test(pathname) || isProjectPackagePath || isPackageArtifact)
  const isPigstyProjectPage =
    hostname === 'ext.pigsty.io' && /^\/e\/pg_local_cache(?:\/|$)/i.test(pathname)

  if (isProjectRelease) {
    trackEvent('download_click', {
      link_url: linkUrl,
      destination: 'github_release',
      transport_type: 'beacon',
    })
    return
  }

  if (isProjectRepository) {
    trackEvent('repo_click', {
      link_url: linkUrl,
      transport_type: 'beacon',
    })
    return
  }

  let destination: DownloadDestination | null = null
  if (hostname === 'pgxn.org' && /^\/dist\/pg_local_cache(?:\/|$)/i.test(pathname)) {
    destination = 'pgxn'
  } else if (isPigstyRepository || isPigstyProjectPage) {
    destination = 'pigsty'
  } else if (
    (isPackageRepositoryHost && (isPackageRepositoryPath || isProjectPackagePath || isPackageArtifact)) ||
    (isProjectPackagePath && (isPackageRepositoryPath || isPackageArtifact))
  ) {
    destination = 'other'
  }

  if (destination) {
    trackEvent('download_click', {
      link_url: linkUrl,
      destination,
      transport_type: 'beacon',
    })
  }
}

export function setupSiteAnalytics() {
  if (typeof window === 'undefined' || initialized) return
  initialized = true

  document.addEventListener('click', (event) => {
    try {
      const target = event.target
      if (!(target instanceof Element)) return

      const copyButton = target.closest('button.copy')
      if (copyButton) {
        const block = copyButton.closest('div[class*="language-"]')
        const codeText = block?.querySelector('pre code')?.textContent?.trim() ?? ''
        if (codeText) trackCopyCode(codeText, 'copied')
        return
      }

      const anchor = target.closest('a[href]')
      if (anchor instanceof HTMLAnchorElement) {
        handleExternalLinkClick(anchor)
      }
    } catch {
      // Malformed links or analytics errors must not interrupt navigation.
    }
  })
}
