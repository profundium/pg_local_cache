package main

import (
	"context"
	"errors"
	"fmt"
	"io"
	"os"
	"os/exec"
	"path/filepath"
	"slices"
	"strconv"
	"strings"
	"time"
)

type demoOptions struct {
	mode     string
	settings map[string]string
}

func ValidateDemoArgs(args []string) (demoOptions, error) {
	if len(args) != 1 || !slices.Contains([]string{"all", "node", "go", "node-workload"}, args[0]) {
		return demoOptions{}, errors.New("usage: demo all|node|go|node-workload > benchmark.json")
	}
	options := demoOptions{mode: args[0], settings: map[string]string{}}
	if err := options.setInteger("REPEATS", "3", 20); err != nil {
		return options, err
	}
	batches, err := demoIntList("BATCHES", "1,16,64", 64)
	if err != nil {
		return options, err
	}
	for _, batch := range batches {
		if batch != 1 && batch != 16 && batch != 64 {
			return options, errors.New("BATCHES must contain distinct values from 1,16,64")
		}
	}
	options.settings["BATCHES"] = joinedInts(batches)
	if options.mode == "node-workload" {
		if err := options.setInteger("CLIENTS", "64", 64); err != nil {
			return options, err
		}
		return options, options.setInteger("REQUESTS", "50000", 100000)
	}

	connections, err := demoIntList("CONNECTIONS", "4,64,256", 256)
	if err != nil {
		return options, err
	}
	options.settings["CONNECTIONS"] = joinedInts(connections)
	if err := options.setInteger("DURATION_SECONDS", "5", 120); err != nil {
		return options, err
	}
	return options, options.setInteger("GOMAXPROCS", "8", 1<<31-1)
}

func demoEnv(name, fallback string) string {
	if value := os.Getenv(name); value != "" {
		return value
	}
	return fallback
}

func (o demoOptions) setInteger(name, fallback string, upper int) error {
	value, err := parseInt(name, demoEnv(name, fallback))
	if err != nil || value < 1 || value > upper {
		return fmt.Errorf("%s must be an integer between 1 and %d", name, upper)
	}
	o.settings[name] = strconv.Itoa(value)
	return nil
}

func demoIntList(name, fallback string, upper int) ([]int, error) {
	values, err := intList(name, strings.Split(demoEnv(name, fallback), ","))
	if err != nil {
		return nil, err
	}
	seen := make(map[int]bool)
	for _, value := range values {
		if value < 1 || value > upper || seen[value] {
			return nil, fmt.Errorf("%s must contain distinct integers between 1 and %d", name, upper)
		}
		seen[value] = true
	}
	return values, nil
}

func joinedInts(values []int) string {
	parts := make([]string, len(values))
	for i, value := range values {
		parts[i] = strconv.Itoa(value)
	}
	return strings.Join(parts, ",")
}

func demoRoot() (string, error) {
	dir, err := os.Getwd()
	if err != nil {
		return "", fmt.Errorf("find repository directory: %w", err)
	}
	for {
		if _, err := os.Stat(filepath.Join(dir, "examples", "compose.yaml")); err == nil {
			return dir, nil
		}
		parent := filepath.Dir(dir)
		if parent == dir {
			return "", errors.New("run demo from the repository or its bench directory")
		}
		dir = parent
	}
}

type demoRunner struct {
	root        string
	env         map[string]string
	composeArgs []string
}

func (d demoRunner) command(ctx context.Context, name string, args ...string) *exec.Cmd {
	cmd := exec.CommandContext(ctx, name, args...)
	cmd.Dir = d.root
	cmd.Env = os.Environ()
	for key, value := range d.env {
		cmd.Env = append(cmd.Env, key+"="+value)
	}
	cmd.Stderr = os.Stderr
	cmd.WaitDelay = 5 * time.Second
	return cmd
}

func (d demoRunner) run(ctx context.Context, out io.Writer, name string, args ...string) error {
	cmd := d.command(ctx, name, args...)
	cmd.Stdout = out
	if err := cmd.Run(); err != nil {
		return fmt.Errorf("%s %s: %w", name, args[0], err)
	}
	return nil
}

func (d demoRunner) capture(ctx context.Context, name string, args ...string) (string, error) {
	output, err := d.command(ctx, name, args...).Output()
	if err != nil {
		return "", fmt.Errorf("%s %s: %w", name, args[0], err)
	}
	return strings.TrimSpace(string(output)), nil
}

func (d demoRunner) compose(arguments ...string) []string {
	return append(slices.Clone(d.composeArgs), arguments...)
}

func (d demoRunner) extensionRef(ctx context.Context) (string, error) {
	cmd := d.command(ctx, "git", "diff", "--quiet", "HEAD", "--", "src", "sql", "Makefile", "Dockerfile", "pg_local_cache.control")
	if err := cmd.Run(); err != nil {
		return "local", nil
	}
	return d.capture(ctx, "git", "rev-parse", "HEAD")
}

func demo(ctx context.Context, args []string) (err error) {
	options, err := ValidateDemoArgs(args)
	if err != nil {
		return err
	}
	root, err := demoRoot()
	if err != nil {
		return err
	}
	d := demoRunner{root, options.settings, []string{"compose", "-f", "examples/compose.yaml"}}
	tools := []string{"docker", "node", "npm"}
	buildGo := options.mode == "go" || options.mode == "all"
	if buildGo {
		tools = append(tools, "go")
	}
	for _, tool := range tools {
		if _, err := exec.LookPath(tool); err != nil {
			return fmt.Errorf("demo requires %s: %w", tool, err)
		}
	}
	if err := d.run(ctx, io.Discard, "docker", "info"); err != nil {
		return err
	}
	if err := d.run(ctx, os.Stderr, "npm", "--prefix", "examples/node-postgres", "ci", "--ignore-scripts"); err != nil {
		return err
	}

	temp, err := os.MkdirTemp("", "pglc-bench-")
	if err != nil {
		return fmt.Errorf("create benchmark temp directory: %w", err)
	}
	defer func() { err = errors.Join(err, os.RemoveAll(temp)) }()
	project := filepath.Base(temp)
	d.env["COMPOSE_PROJECT_NAME"] = project
	d.env["PGLC_DEMO_PORT"], d.env["PGLC_DEMO_RESP_PORT"] = "0", "0"
	d.env["PGLC_DEMO_MAX_CONNECTIONS"] = "300"
	d.env["PGLC_EXTENSION_REF"], err = d.extensionRef(ctx)
	if err != nil {
		return err
	}

	client := ""
	if options.mode != "node-workload" {
		d.composeArgs = append(d.composeArgs, "-f", "examples/compose.resp.yaml")
		client = project + "-client"
	}
	defer func() { err = errors.Join(err, d.cleanup(client)) }()
	if err := d.run(ctx, os.Stderr, "docker", d.compose("up", "--build", "--wait")...); err != nil {
		return err
	}
	address, err := d.capture(ctx, "docker", d.compose("port", "postgres", "5432")...)
	if err != nil {
		return err
	}
	separator := strings.LastIndexByte(address, ':')
	if separator < 0 || separator == len(address)-1 {
		return fmt.Errorf("unexpected published PostgreSQL address %q", address)
	}
	d.env["PGLC_DEMO_PORT"] = address[separator+1:]
	d.env["BENCHMARK_CLIENT"], d.env["SERVER_RESOURCES"] = options.mode, "1"
	if options.mode == "node-workload" {
		return d.run(ctx, os.Stdout, "node", "examples/node-postgres/benchmark.mjs")
	}
	if err := d.startSidecar(ctx, client, temp, buildGo); err != nil {
		return err
	}
	d.env["PGLC_CLIENT_CONTAINER"] = client
	return d.run(ctx, os.Stdout, "node", "examples/node-postgres/client-comparison.mjs")
}

func (d demoRunner) startSidecar(ctx context.Context, client, temp string, buildGo bool) error {
	server, err := d.capture(ctx, "docker", d.compose("ps", "-q", "postgres")...)
	if err != nil {
		return err
	}
	if server == "" {
		return errors.New("compose has no running PostgreSQL container")
	}
	if buildGo {
		if err := d.buildClient(ctx, server, temp); err != nil {
			return err
		}
	}
	return d.run(ctx, os.Stderr, "docker", "run", "-d", "--name", client, "--network", "container:"+server,
		"--mount", "type=bind,src="+temp+",dst=/bench-bin,readonly",
		"--mount", "type=bind,src="+filepath.Join(d.root, "examples/node-postgres")+",dst=/bench,readonly",
		"node:24-bookworm-slim", "sleep", "infinity")
}

func (d demoRunner) buildClient(ctx context.Context, server, temp string) error {
	image, err := d.capture(ctx, "docker", "inspect", "--format", "{{.Image}}", server)
	if err != nil {
		return err
	}
	arch, err := d.capture(ctx, "docker", "image", "inspect", "--format", "{{.Architecture}}", image)
	if err != nil {
		return err
	}
	cmd := d.command(ctx, "go", "-C", "examples/go-pgx", "build", "-o", filepath.Join(temp, "pglc-go-pgx"), ".")
	cmd.Env = append(cmd.Env, "GOOS=linux", "GOARCH="+arch, "CGO_ENABLED=0")
	cmd.Stdout = os.Stderr
	if err := cmd.Run(); err != nil {
		return fmt.Errorf("build Linux/%s Go benchmark client: %w", arch, err)
	}
	return nil
}

func (d demoRunner) cleanup(client string) error {
	if client != "" {
		ctx, cancel := context.WithTimeout(context.Background(), 30*time.Second)
		// The sidecar may not exist when setup fails before docker run.
		cmd := d.command(ctx, "docker", "rm", "-f", client)
		cmd.Stderr = io.Discard
		_ = cmd.Run()
		cancel()
	}
	ctx, cancel := context.WithTimeout(context.Background(), 2*time.Minute)
	defer cancel()
	return d.run(ctx, os.Stderr, "docker", d.compose("down", "--volumes", "--remove-orphans")...)
}
