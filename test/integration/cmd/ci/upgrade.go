package main

import (
	"bytes"
	"errors"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"strconv"
	"strings"
	"time"

	integration "github.com/profundium/pg_local_cache/test/integration"
)

var (
	upgradeVersionLine       = regexp.MustCompile(`(?m)^default_version = '([^']+)'$`)
	upgradeMetricsDependency = regexp.MustCompile(`cannot drop function (local_cache\.)?_metrics_2_0_4\(\) because other objects depend on it`)
)

type upgradeBaseline struct {
	tag   string
	major int
	index int
}

func (c *ciRun) upgrade() error {
	control, err := os.ReadFile(filepath.Join(c.source, "pg_local_cache.control"))
	if err != nil {
		return err
	}
	match := upgradeVersionLine.FindStringSubmatch(string(control))
	if match == nil {
		return errors.New("missing default_version in pg_local_cache.control")
	}
	current := match[1]
	currentMajor, err := strconv.Atoi(strings.SplitN(current, ".", 2)[0])
	if err != nil {
		return fmt.Errorf("read extension major version from %q: %w", current, err)
	}
	tags, err := c.output(c.repo, nil, "git", "-c", "safe.directory=*", "tag", "--list", "v*")
	if err != nil {
		return err
	}
	versions := []string{current}
	for _, tag := range strings.Fields(tags) {
		versions = append(versions, strings.TrimPrefix(tag, "v"))
	}
	sorted, err := sortUpgradeVersions(versions...)
	if err != nil {
		return err
	}
	var nearest, previousMajor string
	for _, version := range sorted {
		if version == current {
			break
		}
		nearest = version
		major, err := strconv.Atoi(strings.SplitN(version, ".", 2)[0])
		if err == nil && major < currentMajor {
			previousMajor = version
		}
	}
	if nearest == "" {
		return fmt.Errorf("no v* tag sorts below default_version %s for upgrade test", current)
	}
	baselines := []string{nearest}
	if previousMajor != "" && previousMajor != nearest {
		baselines = append(baselines, previousMajor)
	}

	pgMajor, err := strconv.Atoi(c.pgVersion)
	if err != nil {
		return fmt.Errorf("read PostgreSQL major version: %w", err)
	}
	for i, baseline := range baselines {
		tag := "v" + baseline
		// PostgreSQL 19 changed the shared-memory hash API used through v3.1.0.
		if pgMajor >= 19 {
			compatibility, err := sortUpgradeVersions(baseline, "3.1.0")
			if err != nil {
				return err
			}
			if compatibility[0] == baseline {
				fmt.Printf("SKIP upgrade from %s: no support for PostgreSQL %s in this baseline\n", tag, c.pgVersion)
				continue
			}
		}
		baselineMajor, err := strconv.Atoi(strings.SplitN(baseline, ".", 2)[0])
		if err != nil {
			return fmt.Errorf("read extension major version from %q: %w", tag, err)
		}
		fmt.Printf("==> upgrade from %s to %s\n", tag, current)
		spec := upgradeBaseline{tag: tag, major: baselineMajor, index: i + 1}
		if err := c.upgradeFrom(spec, current); err != nil {
			return fmt.Errorf("upgrade from %s to %s: %w", tag, current, err)
		}
	}
	return nil
}

func sortUpgradeVersions(versions ...string) ([]string, error) {
	cmd := exec.Command("sort", "-V")
	cmd.Stdin = strings.NewReader(strings.Join(versions, "\n") + "\n")
	out, err := cmd.CombinedOutput()
	if err != nil {
		return nil, fmt.Errorf("sort upgrade versions: %w\n%s", err, out)
	}
	return strings.Fields(string(out)), nil
}

const upgradeGrants = `
GRANT USAGE ON SCHEMA local_cache TO local_cache_worker;
GRANT SELECT ON local_cache.mapping TO local_cache_worker;
GRANT EXECUTE ON FUNCTION local_cache.invalidate(text) TO local_cache_test_app;
GRANT EXECUTE ON FUNCTION local_cache.metrics() TO local_cache_test_monitor;
`

func (c *ciRun) upgradeFrom(baseline upgradeBaseline, current string) (runErr error) {
	oldDB := fmt.Sprintf("upgrade_old_%d", baseline.index)
	newDB := fmt.Sprintf("upgrade_new_%d", baseline.index)
	oldDir := filepath.Join(c.temp, fmt.Sprintf("old_%d", baseline.index))
	if err := os.Mkdir(oldDir, 0755); err != nil {
		return err
	}
	archive := oldDir + ".tar"
	if err := c.command(c.repo, nil, "git", "-c", "safe.directory=*", "archive", "--output="+archive, baseline.tag); err != nil {
		return err
	}
	if err := c.command(oldDir, nil, "tar", "-xf", archive); err != nil {
		return err
	}
	// Published releases require an explicit build ID when built from an archive.
	pgConfig := "PG_CONFIG=" + c.pgConfig
	buildID := "PGLC_BUILD_ID=" + baseline.tag
	if err := c.command(oldDir, nil, "make", pgConfig, buildID, "COPT=-Werror"); err != nil {
		return err
	}
	currentInstalled := false
	defer func() {
		if !currentInstalled {
			runErr = errors.Join(runErr, c.install())
		}
	}()
	if err := c.command(oldDir, nil, "make", pgConfig, buildID, "install"); err != nil {
		return err
	}
	for _, database := range []string{oldDB, newDB} {
		if _, err := c.psql("postgres", "CREATE DATABASE "+database); err != nil {
			return err
		}
	}
	if err := c.restartWith(map[string]string{
		"shared_preload_libraries":              "'pg_local_cache'",
		"pg_local_cache.database":               "'" + oldDB + "'",
		"pg_local_cache.role":                   "'local_cache_worker'",
		"pg_local_cache.port":                   "6390",
		"pg_local_cache.bind_address":           "'127.0.0.1'",
		"pg_local_cache.auth_token_file":        "'" + c.tokenFile + "'",
		"pg_local_cache.workers":                "1",
		"pg_local_cache.cache_entries":          "512",
		"pg_local_cache.max_clients":            "16",
		"pg_local_cache.max_clients_per_worker": "16",
		"pg_local_cache.memory_budget_mb":       "64",
	}); err != nil {
		return err
	}
	if _, err := c.psqlArgs(oldDB,
		"-c", "CREATE EXTENSION pg_local_cache;",
		"-c", "GRANT CONNECT ON DATABASE "+oldDB+" TO local_cache_worker;",
		"-c", upgradeGrants,
		"-c", "CREATE TABLE public.upgrade_attached (id bigint PRIMARY KEY, value text);",
		"-c", "INSERT INTO public.upgrade_attached VALUES (1, 'before-upgrade');",
		"-c", "GRANT SELECT, INSERT, UPDATE, DELETE ON public.upgrade_attached TO local_cache_worker;",
		"-c", "SELECT local_cache.attach_table('public.upgrade_attached'::regclass);",
		"-c", "CREATE VIEW public.upgrade_health_view AS SELECT local_cache.health() AS payload;",
		"-c", "CREATE VIEW public.upgrade_metrics_dependency AS SELECT * FROM local_cache.metrics();",
	); err != nil {
		return err
	}
	// Warm the attached key with each library before migrating the catalog.
	if err := c.warmUpgradeKey(oldDB); err != nil {
		return fmt.Errorf("warm attached key with the old library: %w", err)
	}
	if err := c.install(); err != nil {
		return err
	}
	currentInstalled = true
	if err := c.cluster("restart"); err != nil {
		return err
	}
	if _, err := c.psqlArgs(newDB, "-c", "CREATE EXTENSION pg_local_cache;", "-c", upgradeGrants); err != nil {
		return err
	}
	if err := c.warmUpgradeKey(oldDB); err != nil {
		return fmt.Errorf("warm attached key with the current library: %w", err)
	}

	const alter = "ALTER EXTENSION pg_local_cache UPDATE;"
	if baseline.major < 3 {
		_, err := c.psql(oldDB, alter)
		if err == nil {
			return errors.New("upgrade unexpectedly dropped metrics() despite a dependent user view")
		}
		if !upgradeMetricsDependency.MatchString(err.Error()) {
			return fmt.Errorf("upgrade failed for an unexpected dependency: %w", err)
		}
		if _, err := c.psql(oldDB, "DROP VIEW public.upgrade_metrics_dependency;"); err != nil {
			return err
		}
	}
	if _, err := c.psql(oldDB, alter); err != nil {
		return err
	}
	if err := c.checkUpgrade(oldDB, current); err != nil {
		return err
	}
	return c.compareUpgradeSnapshots(oldDB, newDB)
}

func (c *ciRun) warmUpgradeKey(database string) error {
	client, err := integration.DialRESP("127.0.0.1:6390")
	if err != nil {
		return err
	}
	defer client.Close()
	if err := client.Auth(c.authToken); err != nil {
		return err
	}
	key := integration.CrudKey(database+".public.upgrade_attached", 1)
	want := integration.RowBytes(1, "before-upgrade")
	deadline := time.Now().Add(10 * time.Second)
	for {
		reply, err := client.MGet(key)
		if err == nil {
			if reply.Kind != '*' || len(reply.Array) != 1 {
				return fmt.Errorf("MGET mapping probe returned %+v", reply)
			}
			value := reply.Array[0]
			if value.Kind != '$' || value.IsNull || !bytes.Equal(value.Bytes, want) {
				return fmt.Errorf("MGET attached key returned %q, want %q", value.Bytes, want)
			}
			return nil
		}
		var replyErr *integration.RespError
		if !errors.As(err, &replyErr) || !strings.Contains(replyErr.Msg, "unknown table mapping") || time.Now().After(deadline) {
			return fmt.Errorf("wait for mapping %q: %w", key, err)
		}
		time.Sleep(20 * time.Millisecond)
	}
}

func (c *ciRun) checkUpgrade(database, current string) error {
	if _, err := c.psql(database, `
DO $$ BEGIN
    IF NOT pg_catalog.has_function_privilege(
        'local_cache_test_app', 'local_cache.invalidate(text)', 'EXECUTE') THEN
        RAISE EXCEPTION 'custom extension function grant was lost';
    END IF;
    IF NOT pg_catalog.has_function_privilege(
        'local_cache_test_monitor', 'local_cache.metrics()', 'EXECUTE') THEN
        RAISE EXCEPTION 'custom metrics() grant was lost';
    END IF;
    IF NOT EXISTS (
        SELECT 1 FROM pg_catalog.pg_trigger
         WHERE tgrelid = 'public.upgrade_attached'::regclass
           AND tgname IN ('pg_local_cache_statement_guard',
                          'pg_local_cache_row_invalidate',
                          'pg_local_cache_truncate_invalidate')
         GROUP BY tgrelid HAVING count(*) = 3
    ) THEN
        RAISE EXCEPTION 'attached-table triggers were lost';
    END IF;
    IF NOT EXISTS (SELECT 1 FROM public.upgrade_health_view
                   WHERE payload ? 'ready') THEN
        RAISE EXCEPTION 'dependent health view stopped working';
    END IF;
    IF to_regclass('public.upgrade_metrics_dependency') IS NOT NULL THEN
        PERFORM 1 FROM public.upgrade_metrics_dependency;
    END IF;
END $$;`); err != nil {
		return err
	}
	version, err := c.psql(database, "SELECT current_setting('pg_local_cache.binary_version')")
	if err != nil {
		return err
	}
	if version = strings.TrimSpace(version); version != current {
		return fmt.Errorf("loaded binary version is %q, want %q", version, current)
	}
	const invalidations = "SELECT (local_cache.stats() ->> 'invalidations')::bigint"
	before, err := c.psql(database, invalidations)
	if err != nil {
		return err
	}
	if _, err := c.psql(database, "UPDATE public.upgrade_attached SET value = 'after-upgrade' WHERE id = 1;"); err != nil {
		return err
	}
	after, err := c.psql(database, invalidations)
	if err != nil {
		return err
	}
	beforeCount, err := strconv.ParseInt(strings.TrimSpace(before), 10, 64)
	if err != nil {
		return fmt.Errorf("read invalidations before attached-table UPDATE: %w", err)
	}
	afterCount, err := strconv.ParseInt(strings.TrimSpace(after), 10, 64)
	if err != nil {
		return fmt.Errorf("read invalidations after attached-table UPDATE: %w", err)
	}
	if afterCount <= beforeCount {
		return fmt.Errorf("attached-table UPDATE did not increment invalidations: %d → %d", beforeCount, afterCount)
	}
	return nil
}

func (c *ciRun) compareUpgradeSnapshots(oldDB, newDB string) error {
	snapshotSQL := filepath.Join(c.source, "test", "extension_snapshot.sql")
	for _, database := range []string{oldDB, newDB} {
		snapshot := filepath.Join(c.temp, database+".snapshot")
		if _, err := c.psqlArgs(database, "-o", snapshot, "-f", snapshotSQL); err != nil {
			return err
		}
	}
	return c.command(c.temp, nil, "diff", "-u", oldDB+".snapshot", newDB+".snapshot")
}
