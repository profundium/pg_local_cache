// Command ci runs the extension regression, integration, and upgrade tests on Debian.
package main

import (
	"bytes"
	"crypto/rand"
	"encoding/hex"
	"errors"
	"flag"
	"fmt"
	"maps"
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"sort"
	"strconv"
	"strings"
	"time"
)

const appPassword = "ci_test_password_123456"

type ciRun struct {
	pgVersion, pgConfig, repo, source, temp, testBin string
	clusterData, configDir, tokenFile, authToken     string
	settings                                         map[string]string
	testEnv                                          []string
}

func main() {
	version := flag.Int("pg-version", 0, "PostgreSQL major version (14–19)")
	testBin := flag.String("test-bin", "", "path to the compiled Go integration test binary")
	repo := flag.String("repo", "", "path to the repository checkout")
	flag.Parse()
	if *version < 14 || *version > 19 || *testBin == "" || *repo == "" || flag.NArg() != 0 {
		flag.Usage()
		os.Exit(2)
	}
	c := ciRun{pgVersion: strconv.Itoa(*version), repo: *repo, testBin: *testBin}
	if err := c.run(); err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
	fmt.Printf("All applicable PostgreSQL %s regression, RESP, and upgrade checks passed\n", c.pgVersion)
}

func (c *ciRun) run() (runErr error) {
	logPath := "/var/log/postgresql/postgresql-" + c.pgVersion + "-ci.log"
	clusterCreated := false
	defer func() {
		if runErr != nil {
			tail := exec.Command("tail", "-n", "100", logPath)
			tail.Stdout, tail.Stderr = os.Stderr, os.Stderr
			_ = tail.Run()
		}
		if clusterCreated {
			runErr = errors.Join(runErr, c.command("", nil, "pg_dropcluster", "--stop", c.pgVersion, "ci"))
		}
		if c.temp != "" {
			runErr = errors.Join(runErr, os.RemoveAll(c.temp))
		}
	}()

	if runtime.GOOS != "linux" || os.Geteuid() != 0 {
		return errors.New("run this command as root on Debian or Ubuntu")
	}
	var err error
	c.repo, err = filepath.Abs(c.repo)
	if err != nil {
		return err
	}
	c.testBin, err = filepath.Abs(c.testBin)
	if err != nil {
		return err
	}
	if _, err := os.Stat(filepath.Join(c.repo, "pg_local_cache.control")); err != nil {
		return fmt.Errorf("check repository: %w", err)
	}
	info, err := os.Stat(c.testBin)
	if err != nil {
		return err
	}
	if !info.Mode().IsRegular() || info.Mode().Perm()&0111 == 0 {
		return fmt.Errorf("test binary %s must be an executable file", c.testBin)
	}
	c.pgConfig = filepath.Join("/usr/lib/postgresql", c.pgVersion, "bin", "pg_config")
	c.clusterData = filepath.Join("/var/lib/postgresql", c.pgVersion, "ci")
	c.configDir = filepath.Join("/etc/postgresql", c.pgVersion, "ci")
	c.tokenFile = filepath.Join(c.clusterData, "pglc.token")

	c.temp, err = os.MkdirTemp("", "pglc-ci-")
	if err != nil {
		return err
	}
	if err := os.Chmod(c.temp, 0755); err != nil {
		return err
	}
	if err := c.prepareTools(); err != nil {
		return err
	}
	c.source = filepath.Join(c.temp, "current")
	if err := c.copyCheckout(); err != nil {
		return err
	}
	if err := c.command(c.source, nil, "make", "PG_CONFIG="+c.pgConfig, "COPT=-Werror", "PGLC_TEST_HOOKS=1"); err != nil {
		return err
	}
	if err := c.install(); err != nil {
		return err
	}
	if _, err := os.Stat(c.configDir); err == nil {
		if err := c.command("", nil, "pg_dropcluster", "--stop", c.pgVersion, "ci"); err != nil {
			return err
		}
	} else if !os.IsNotExist(err) {
		return err
	}
	clusterCreated = true
	if err := c.createCluster(); err != nil {
		return err
	}
	if err := c.regress(); err != nil {
		return err
	}
	if err := c.plaintext(); err != nil {
		return err
	}
	if err := c.tlsPhases(); err != nil {
		return err
	}
	return c.upgrade()
}

func (c *ciRun) prepareTools() error {
	// Provisioned CI images can run without fetching packages.
	bin := filepath.Dir(c.pgConfig)
	header, err := c.output("", nil, c.pgConfig, "--includedir-server")
	if err == nil {
		paths := []string{
			filepath.Join(header, "postgres.h"),
			filepath.Join(bin, "postgres"),
			"/usr/include/openssl/ssl.h",
		}
		ready := true
		for _, path := range paths {
			if _, err := os.Stat(path); err != nil {
				ready = false
			}
		}
		for _, name := range []string{"pg_createcluster", "make", "cc", "git"} {
			if _, err := exec.LookPath(name); err != nil {
				ready = false
			}
		}
		if ready {
			return nil
		}
	}
	aptInstall := func(packages ...string) error {
		return retry(func() error {
			if err := c.command("", nil, "apt-get", "update"); err != nil {
				return err
			}
			return c.command("", nil, "apt-get", append([]string{"install", "-y"}, packages...)...)
		})
	}
	if err := aptInstall("postgresql-common"); err != nil {
		return err
	}
	if err := retry(func() error {
		return c.command("", nil, "/usr/share/postgresql-common/pgdg/apt.postgresql.org.sh", "-y")
	}); err != nil {
		return err
	}
	return aptInstall("postgresql-"+c.pgVersion, "postgresql-server-dev-"+c.pgVersion, "build-essential", "git", "libssl-dev")
}

func retry(do func() error) error {
	for attempt := 1; ; attempt++ {
		err := do()
		if err == nil || attempt == 5 {
			return err
		}
		fmt.Fprintf(os.Stderr, "Attempt %d/5: %v\n", attempt, err)
		time.Sleep(time.Duration(attempt*4) * time.Second)
	}
}

func (c *ciRun) copyCheckout() error {
	if err := os.Mkdir(c.source, 0755); err != nil {
		return err
	}
	list := exec.Command("git", "-c", "safe.directory=*", "-C", c.repo,
		"ls-files", "-z", "--cached", "--others", "--exclude-standard")
	list.Stderr = os.Stderr
	files, err := list.Output()
	if err != nil {
		return fmt.Errorf("list checkout files: %w", err)
	}

	var paths bytes.Buffer
	seen := make(map[string]bool)
	for _, path := range bytes.Split(files, []byte{0}) {
		name := string(path)
		if name == "" || seen[name] {
			continue
		}
		if _, err := os.Lstat(filepath.Join(c.repo, name)); os.IsNotExist(err) {
			continue
		} else if err != nil {
			return err
		}
		paths.Write(path)
		paths.WriteByte(0)
		seen[name] = true
	}
	archive := filepath.Join(c.temp, "current.tar")
	pack := exec.Command("tar", "--create", "--file", archive, "--no-recursion", "--null", "--files-from=-")
	pack.Dir, pack.Stdin, pack.Stderr = c.repo, &paths, os.Stderr
	if err := pack.Run(); err != nil {
		return fmt.Errorf("archive checkout: %w", err)
	}
	if err := c.command(c.source, nil, "tar", "--extract", "--file", archive); err != nil {
		return err
	}
	return os.Remove(archive)
}

func (c *ciRun) createCluster() error {
	if err := c.command("", nil, "pg_createcluster", c.pgVersion, "ci", "-p", "5433", "--start-conf=manual"); err != nil {
		return err
	}
	const hba = "local all all trust\nhost all all 127.0.0.1/32 trust\nhost all all ::1/128 trust\n"
	if err := os.WriteFile(filepath.Join(c.configDir, "pg_hba.conf"), []byte(hba), 0640); err != nil {
		return err
	}
	if err := c.cluster("start"); err != nil {
		return err
	}
	const roles = `
CREATE ROLE local_cache_worker LOGIN NOINHERIT NOSUPERUSER
    NOCREATEDB NOCREATEROLE NOREPLICATION NOBYPASSRLS;
CREATE ROLE local_cache_test_app LOGIN PASSWORD '` + appPassword + `'
    NOSUPERUSER NOCREATEDB NOCREATEROLE NOINHERIT NOREPLICATION NOBYPASSRLS;
CREATE ROLE local_cache_test_monitor NOLOGIN;
GRANT CONNECT ON DATABASE postgres TO local_cache_worker, local_cache_test_app;
GRANT USAGE ON SCHEMA public TO local_cache_test_app;`
	if _, err := c.psql("postgres", roles); err != nil {
		return err
	}
	if err := c.cluster("stop"); err != nil {
		return err
	}

	var token [32]byte
	if _, err := rand.Read(token[:]); err != nil {
		return err
	}
	c.authToken = hex.EncodeToString(token[:])
	if err := os.WriteFile(c.tokenFile, []byte(c.authToken+"\n"), 0600); err != nil {
		return err
	}
	if err := c.command("", nil, "chown", "postgres:postgres", c.tokenFile); err != nil {
		return err
	}
	if err := os.Symlink(filepath.Base(c.tokenFile), c.tokenFile+".link"); err != nil {
		return err
	}

	conf := filepath.Join(c.configDir, "postgresql.conf")
	f, err := os.OpenFile(conf, os.O_APPEND|os.O_WRONLY, 0)
	if err != nil {
		return err
	}
	_, err = f.WriteString("\ninclude_if_exists = 'pglc.conf'\n")
	return errors.Join(err, f.Close())
}

func (c *ciRun) regress() error {
	fmt.Println("==> Phase 0: pg_regress")
	if err := c.writeConfig(map[string]string{
		"shared_preload_libraries": "'pg_local_cache'",
		"pg_local_cache.database":  "'contrib_regression'",
		"pg_local_cache.role":      "'regress_pglc_worker'",
		"pg_local_cache.port":      "0",
	}); err != nil {
		return err
	}
	if err := c.cluster("start"); err != nil {
		return err
	}
	if err := c.command("", nil, "chown", "-R", "postgres:postgres", c.source); err != nil {
		return err
	}
	err := c.command(c.temp, nil, "runuser", "-u", "postgres", "--", "env", "PGPORT=5433", "PGHOST=127.0.0.1", "PGUSER=postgres",
		"make", "-C", c.source, "PG_CONFIG="+c.pgConfig, "installcheck")
	if err != nil {
		if diff, readErr := os.ReadFile(filepath.Join(c.source, "regression.diffs")); readErr == nil {
			fmt.Fprint(os.Stderr, string(diff))
		}
	}
	return err
}

func (c *ciRun) plaintext() error {
	fmt.Println("==> Phase 1: plaintext RESP")
	c.settings = map[string]string{
		"shared_preload_libraries":              "'pg_local_cache'",
		"pg_local_cache.database":               "'postgres'",
		"pg_local_cache.role":                   "'local_cache_worker'",
		"pg_local_cache.port":                   "6390",
		"pg_local_cache.bind_address":           "'127.0.0.1'",
		"pg_local_cache.auth_token_file":        "'" + c.tokenFile + ".link'",
		"pg_local_cache.workers":                "1",
		"pg_local_cache.cache_entries":          "512",
		"pg_local_cache.max_clients":            "16",
		"pg_local_cache.max_clients_per_worker": "16",
		"pg_local_cache.memory_budget_mb":       "64",
		"pg_local_cache.lock_timeout_ms":        "3000",
		"pg_local_cache.statement_timeout_ms":   "2000",
		"pg_local_cache.singleflight_wait_ms":   "25",
		"max_prepared_transactions":             "10",
	}
	if err := c.restartWith(c.settings); err != nil {
		return err
	}
	if _, err := c.psql("postgres", `
CREATE EXTENSION IF NOT EXISTS pg_local_cache;
GRANT USAGE ON SCHEMA local_cache TO local_cache_worker;
GRANT SELECT ON local_cache.mapping TO local_cache_worker;`); err != nil {
		return err
	}
	c.testEnv = []string{
		"PGHOST=127.0.0.1", "PGPORT=5433", "PGDATABASE=postgres", "PGUSER=postgres",
		"PG_LOCAL_CACHE_PSQL=" + filepath.Join(filepath.Dir(c.pgConfig), "psql"),
		"PG_LOCAL_CACHE_RESP_HOST=127.0.0.1", "PG_LOCAL_CACHE_RESP_PORT=6390",
		"PG_LOCAL_CACHE_AUTH_TOKEN=" + c.authToken,
		"PG_LOCAL_CACHE_TEST_ROLE=local_cache_worker",
		"PG_LOCAL_CACHE_TEST_APP_ROLE=local_cache_test_app",
		"PG_LOCAL_CACHE_TEST_APP_PASSWORD=" + appPassword,
		"PG_LOCAL_CACHE_TEST_APP_HOST=127.0.0.1",
		"PG_LOCAL_CACHE_TLS_CA=", "PG_LOCAL_CACHE_TLS_CERT=", "PG_LOCAL_CACHE_TLS_KEY=",
		"PGLC_TEST_HOOKS_REQUIRED=1",
	}
	if err := c.tests("^(TestWholeRow|TestPipeline|TestMemoryLeak|TestGlobalClientLimit)$"); err != nil {
		return err
	}

	fmt.Println("==> Phase 2: cache capacity")
	capacity := maps.Clone(c.settings)
	capacity["pg_local_cache.cache_entries"] = "262144"
	capacity["pg_local_cache.memory_budget_mb"] = "256"
	if err := c.restartWith(capacity); err != nil {
		return err
	}
	if err := c.tests("^TestCapacity$"); err != nil {
		return err
	}

	fmt.Println("==> Phase 3: stress with one worker")
	if err := c.restartWith(c.settings); err != nil {
		return err
	}
	if err := c.tests("^TestStress$"); err != nil {
		return err
	}

	fmt.Println("==> Phase 4: pause hooks and multiple workers")
	fourWorkers := maps.Clone(c.settings)
	fourWorkers["pg_local_cache.workers"] = "4"
	fourWorkers["pg_local_cache.memory_budget_mb"] = "128"
	fourWorkers["pg_local_cache.statement_timeout_ms"] = "30000"
	fourWorkers["pg_local_cache.lock_timeout_ms"] = "30000"
	fourWorkers["pg_local_cache.singleflight_wait_ms"] = "1000"
	if err := c.restartWith(fourWorkers); err != nil {
		return err
	}
	if err := c.tests("^TestPauseHooks$"); err != nil {
		return err
	}
	if err := c.tests("^TestMultiWorker$"); err != nil {
		return err
	}

	fmt.Println("==> Phase 5: stress with two workers")
	twoWorkers := maps.Clone(c.settings)
	twoWorkers["pg_local_cache.workers"] = "2"
	if err := c.restartWith(twoWorkers); err != nil {
		return err
	}
	stressErr := c.tests("^TestStress$", "PGLC_STRESS_SECONDS=10")
	return errors.Join(stressErr, c.restartWith(c.settings))
}

func (c *ciRun) install() error {
	return c.command(c.source, nil, "make", "PG_CONFIG="+c.pgConfig, "COPT=-Werror", "PGLC_TEST_HOOKS=1", "install")
}

func (c *ciRun) cluster(action string) error {
	return c.command("", nil, "pg_ctlcluster", c.pgVersion, "ci", action)
}

func (c *ciRun) writeConfig(settings map[string]string) error {
	keys := make([]string, 0, len(settings))
	for key := range settings {
		keys = append(keys, key)
	}
	sort.Strings(keys)
	var config strings.Builder
	for _, key := range keys {
		fmt.Fprintf(&config, "%s = %s\n", key, settings[key])
	}
	return os.WriteFile(filepath.Join(c.configDir, "pglc.conf"), []byte(config.String()), 0644)
}

func (c *ciRun) restartWith(settings map[string]string) error {
	if err := c.writeConfig(settings); err != nil {
		return err
	}
	return c.cluster("restart")
}

func (c *ciRun) tests(pattern string, extraEnv ...string) error {
	env := append(append([]string{}, c.testEnv...), extraEnv...)
	return c.command("", env, c.testBin, "-test.v", "-test.timeout=20m", "-test.run", pattern)
}

func (c *ciRun) psql(database, sql string) (string, error) {
	return c.psqlArgs(database, "-c", sql)
}

func (c *ciRun) psqlArgs(database string, args ...string) (string, error) {
	psql := filepath.Join(filepath.Dir(c.pgConfig), "psql")
	return c.output("", nil, psql, append([]string{"-XqAt", "-v", "ON_ERROR_STOP=1",
		"-h", "127.0.0.1", "-p", "5433", "-U", "postgres", "-d", database}, args...)...)
}

func (c *ciRun) command(dir string, env []string, name string, args ...string) error {
	cmd := exec.Command(name, args...)
	cmd.Dir, cmd.Env = dir, append(os.Environ(), env...)
	cmd.Stdout, cmd.Stderr = os.Stdout, os.Stderr
	if err := cmd.Run(); err != nil {
		return fmt.Errorf("%s %s: %w", name, strings.Join(args, " "), err)
	}
	return nil
}

func (c *ciRun) output(dir string, env []string, name string, args ...string) (string, error) {
	cmd := exec.Command(name, args...)
	cmd.Dir, cmd.Env = dir, append(os.Environ(), env...)
	var stderr bytes.Buffer
	cmd.Stderr = &stderr
	out, err := cmd.Output()
	if err != nil {
		return "", fmt.Errorf("%s %s: %w\n%s", name, strings.Join(args, " "), err, stderr.String())
	}
	return strings.TrimSpace(string(out)), nil
}
