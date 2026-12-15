package main

import (
	"context"
	"fmt"
	"os"
	"os/signal"
	"strconv"
	"strings"
	"syscall"
)

func main() {
	ctx, stop := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	defer stop()
	if err := dispatch(ctx, os.Args[1:]); err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
}

func dispatch(ctx context.Context, args []string) error {
	const usage = "usage: go -C bench run . <run|write|stale-probe|fill-valkey|report|demo> [args]"
	if len(args) == 0 {
		return fmt.Errorf("%s", usage)
	}
	switch args[0] {
	case "run":
		return runBench(ctx, args[1:])
	case "write":
		return writeBench(ctx, args[1:])
	case "stale-probe":
		return staleProbe(ctx, args[1:], os.Stdout)
	case "fill-valkey":
		return fillValkey(ctx, args[1:], os.Stdout)
	case "report":
		return report(args[1:], os.Stdout)
	case "demo":
		return demo(ctx, args[1:])
	default:
		return fmt.Errorf("unknown subcommand %q\n%s", args[0], usage)
	}
}

func env(name, fallback string) string {
	if value, ok := os.LookupEnv(name); ok {
		return value
	}
	return fallback
}

func parseInt(name, value string) (int, error) {
	number, err := strconv.Atoi(strings.TrimSpace(value))
	if err != nil {
		return 0, fmt.Errorf("%s must be an integer: %w", name, err)
	}
	return number, nil
}

func envInt(name, fallback string) (int, error) {
	return parseInt(name, env(name, fallback))
}

func list(value string) []string {
	var values []string
	for item := range strings.SplitSeq(value, ",") {
		if item = strings.TrimSpace(item); item != "" {
			values = append(values, item)
		}
	}
	return values
}

func intList(name string, values []string) ([]int, error) {
	numbers := make([]int, 0, len(values))
	for _, value := range values {
		number, err := parseInt(name, value)
		if err != nil {
			return nil, err
		}
		numbers = append(numbers, number)
	}
	return numbers, nil
}
