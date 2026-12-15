package integration

import (
	"encoding/json"
	"os"
	"path/filepath"
	"regexp"
	"strings"
	"testing"
)

func TestVersionMetadata(t *testing.T) {
	root := findRepoRoot(t)

	control := readRepoFile(t, root, "pg_local_cache.control")
	ver := extractCapture(t, `(?m)^default_version = '(\d+\.\d+\.\d+)'$`, control, "pg_local_cache.control default_version")

	var manifest map[string]string
	if err := json.Unmarshal([]byte(readRepoFile(t, root, ".release-please-manifest.json")), &manifest); err != nil {
		t.Fatalf("parse .release-please-manifest.json: %v", err)
	}
	if manifest["."] != ver {
		t.Fatalf(".release-please-manifest.json version = %q, want %q", manifest["."], ver)
	}

	var meta struct {
		Version  string `json:"version"`
		Provides struct {
			Ext struct {
				File    string `json:"file"`
				Version string `json:"version"`
			} `json:"pg_local_cache"`
		} `json:"provides"`
	}
	if err := json.Unmarshal([]byte(readRepoFile(t, root, "META.json")), &meta); err != nil {
		t.Fatalf("parse META.json: %v", err)
	}
	if meta.Version != ver || meta.Provides.Ext.Version != ver {
		t.Fatalf("META.json versions = (%q, %q), want %q", meta.Version, meta.Provides.Ext.Version, ver)
	}
	wantSQL := "sql/pg_local_cache--" + ver + ".sql"
	if meta.Provides.Ext.File != wantSQL {
		t.Fatalf("META.json provides.pg_local_cache.file = %q, want %q", meta.Provides.Ext.File, wantSQL)
	}
	if _, err := os.Stat(filepath.Join(root, filepath.FromSlash(wantSQL))); err != nil {
		t.Fatalf("missing extension install SQL %s: %v", wantSQL, err)
	}

	header := readRepoFile(t, root, "src/pg_local_cache.h")
	if got := extractCapture(t, `(?m)^#define PGLC_VERSION "([^"]+)"$`, header, "src/pg_local_cache.h PGLC_VERSION"); got != ver {
		t.Fatalf("PGLC_VERSION = %q, want %q", got, ver)
	}

	spec := readRepoFile(t, root, "rpm/pg_local_cache.spec")
	if got := extractCapture(t, `(?m)^Version:\s+(\S+)$`, spec, "rpm/pg_local_cache.spec Version"); got != ver {
		t.Fatalf("rpm spec Version = %q, want %q", got, ver)
	}

	debChangelog := readRepoFile(t, root, "debian/changelog")
	firstLine, _, _ := strings.Cut(debChangelog, "\n")
	if wantPrefix := "pg-local-cache (" + ver + "-1)"; !strings.HasPrefix(firstLine, wantPrefix) {
		t.Fatalf("debian/changelog top line = %q, want prefix %q", firstLine, wantPrefix)
	}

	compose := readRepoFile(t, root, "compose.yaml")
	if got := extractCapture(t, `(?m)^\s*image:\s*pg_local_cache:(\S+)$`, compose, "compose.yaml image"); got != ver {
		t.Fatalf("compose.yaml image tag = %q, want %q", got, ver)
	}
}

func findRepoRoot(t *testing.T) string {
	t.Helper()
	for _, candidate := range []string{".", "..", "../.."} {
		abs, err := filepath.Abs(candidate)
		if err != nil {
			continue
		}
		if _, err := os.Stat(filepath.Join(abs, "pg_local_cache.control")); err == nil {
			return abs
		}
	}
	t.Fatal("could not locate repository root containing pg_local_cache.control")
	return ""
}

func readRepoFile(t *testing.T, root, rel string) string {
	t.Helper()
	data, err := os.ReadFile(filepath.Join(root, filepath.FromSlash(rel)))
	if err != nil {
		t.Fatalf("read %s: %v", rel, err)
	}
	return string(data)
}

func extractCapture(t *testing.T, pattern, text, label string) string {
	t.Helper()
	re := regexp.MustCompile(pattern)
	m := re.FindStringSubmatch(text)
	if len(m) != 2 {
		t.Fatalf("could not extract %s", label)
	}
	return m[1]
}
