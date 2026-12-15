package main

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"math"
)

type staleProbeOptions struct {
	stack, distribution string
	seconds             int
}

func ValidateStaleProbeArgs(args []string) (staleProbeOptions, error) {
	if len(args) != 3 {
		return staleProbeOptions{}, errors.New("usage: stale-probe pglc|valkey uniform|zipf SECONDS")
	}
	stack, distribution := args[0], args[1]
	if stack != "pglc" && stack != "valkey" {
		return staleProbeOptions{}, errors.New("stack must be pglc or valkey")
	}
	if distribution != "uniform" && distribution != "zipf" {
		return staleProbeOptions{}, errors.New("key_dist must be uniform or zipf")
	}
	seconds, err := parseInt("SECONDS", args[2])
	if err != nil {
		return staleProbeOptions{}, err
	}
	if seconds < 1 || seconds > 120 {
		return staleProbeOptions{}, errors.New("SECONDS must be between 1 and 120")
	}
	return staleProbeOptions{stack, distribution, seconds}, nil
}

func staleProbe(ctx context.Context, args []string, out io.Writer) error {
	options, err := ValidateStaleProbeArgs(args)
	var row resultRow
	if err == nil {
		row, err = options.run(ctx, loadHosts())
	}
	if row == nil {
		row = resultRow{"error": err.Error()}
	}
	if writeErr := json.NewEncoder(out).Encode(row); writeErr != nil {
		return errors.Join(err, fmt.Errorf("write stale probe result: %w", writeErr))
	}
	return err
}

func (o staleProbeOptions) run(ctx context.Context, hosts remoteHosts) (resultRow, error) {
	if err := hosts.ensureCheckRows(ctx); err != nil {
		return nil, err
	}
	token, err := hosts.token(ctx)
	if err != nil {
		return nil, err
	}
	if o.stack == "valkey" {
		if err := hosts.flushValkey(ctx, token); err != nil {
			return nil, err
		}
	}
	readerConfig, table := cacheReadConfig(token, o.stack, o.distribution, o.seconds, 60000)
	writerConfig := readerConfig.forWrite("update_value", table, "off", 0, 200001, o.stack == "valkey")
	read, write, readErr, writeErr, err := hosts.runProbeClients(ctx, readerConfig, writerConfig)
	if err != nil {
		return nil, err
	}
	stale, staleErr := hosts.staleCheck(ctx, readerConfig, o.stack)
	messages := []string{}
	for _, err := range []error{readErr, writeErr, staleErr} {
		if err != nil {
			messages = append(messages, err.Error())
		}
	}
	return resultRow{
		"stack": o.stack, "dist": o.distribution, "seconds": o.seconds,
		"reads_s": math.RoundToEven(read.number("requests_s")), "read_p99_ms": read.latency("p99_ms"),
		"hits": read["cache_hits"], "misses": read["cache_misses"],
		"writes_s": math.RoundToEven(write.number("tx_s")), "stale": stale["stale"],
		"cached": stale["cached"], "examples": stale["examples"], "errors": messages,
	}, errors.Join(readErr, writeErr, staleErr)
}

func (h remoteHosts) runProbeClients(ctx context.Context, readerConfig, writerConfig clientConfig) (
	read, write resultRow, readErr, writeErr, setupErr error,
) {
	writer, err := h.startClient(ctx, writerConfig)
	if err != nil {
		return nil, nil, nil, nil, err
	}
	defer writer.stop()
	reader, err := h.startClient(ctx, readerConfig)
	if err != nil {
		return nil, nil, nil, nil, err
	}
	defer reader.stop()
	if err := writer.release(); err != nil {
		return nil, nil, nil, nil, err
	}
	if err := reader.release(); err != nil {
		return nil, nil, nil, nil, err
	}
	read, readErr = reader.finish(ctx, readerConfig.Seconds+120)
	write, writeErr = writer.finish(ctx, writerConfig.Seconds+120)
	return read, write, readErr, writeErr, nil
}
