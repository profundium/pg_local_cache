package main

import (
	"bytes"
	"context"
	"errors"
	"fmt"
	"math"
	"net/netip"
	"os/exec"
	"regexp"
	"slices"
	"strconv"
	"strings"
	"time"
)

type remoteHosts struct {
	sshBin, db, load, address, tokenFile, netIF, cpuSpec string
	cpus                                                 []int
}

func loadHosts() remoteHosts {
	return remoteHosts{
		sshBin:    env("PGLC_SSH", "ssh"),
		db:        env("PGLC_DB_HOST", "pglc-db"),
		load:      env("PGLC_LOAD_HOST", "pglc-load"),
		address:   env("PGLC_DB_ADDR", "192.168.0.4"),
		tokenFile: env("PGLC_TOKEN_FILE", "/root/pglc.token"),
		netIF:     env("PGLC_NET_IF", ""),
		cpuSpec:   strings.TrimSpace(env("PGLC_SERVER_CPUS", "")),
	}
}

func shellQuote(text string) string {
	return "'" + strings.ReplaceAll(text, "'", "'\"'\"'") + "'"
}

func (h remoteHosts) ssh(ctx context.Context, host, command string, input []byte, timeout time.Duration) (string, error) {
	ctx, cancel := context.WithTimeout(ctx, timeout)
	defer cancel()
	cmd := exec.CommandContext(ctx, h.sshBin, host, command)
	cmd.Stdin = bytes.NewReader(input)
	output, err := cmd.Output()
	if ctx.Err() != nil {
		return "", fmt.Errorf("SSH on %s: %w", host, ctx.Err())
	}
	if err != nil {
		var exit *exec.ExitError
		if errors.As(err, &exit) {
			return "", fmt.Errorf("SSH on %s: %w: %s", host, err, strings.TrimSpace(string(exit.Stderr)))
		}
		return "", fmt.Errorf("SSH on %s: %w", host, err)
	}
	return string(output), nil
}

func (h remoteHosts) dbCommand(ctx context.Context, command string) (string, error) {
	return h.ssh(ctx, h.db, command, nil, 5*time.Minute)
}

func (h remoteHosts) token(ctx context.Context) (string, error) {
	out, err := h.ssh(ctx, h.load, "cat "+shellQuote(h.tokenFile), nil, 10*time.Minute)
	return strings.TrimSpace(out), err
}

func (h remoteHosts) hostCPUCount(ctx context.Context, host string) (int, error) {
	out, err := h.ssh(ctx, host, "nproc --all", nil, 10*time.Minute)
	if err != nil {
		return 0, err
	}
	return parseInt("nproc on "+host, out)
}

func (h remoteHosts) networkInterface(ctx context.Context) (string, error) {
	if h.netIF != "" {
		return h.netIF, nil
	}
	wanted, err := netip.ParseAddr(h.address)
	if err != nil {
		return "", fmt.Errorf("parse PGLC_DB_ADDR: %w", err)
	}
	out, err := h.dbCommand(ctx, "ip -o -4 addr")
	if err != nil {
		return "", err
	}
	for line := range strings.SplitSeq(out, "\n") {
		fields := strings.Fields(line)
		if len(fields) < 4 || fields[2] != "inet" {
			continue
		}
		address, err := netip.ParsePrefix(fields[3])
		if err == nil && address.Addr() == wanted {
			name, _, _ := strings.Cut(fields[1], "@")
			return name, nil
		}
	}
	return "", fmt.Errorf("no DB interface owns PGLC_DB_ADDR=%s", h.address)
}

var cpuSpecPattern = regexp.MustCompile(`^[0-9]+(-[0-9]+)?(,[0-9]+(-[0-9]+)?)*$`)

func (h *remoteHosts) parseCPUs() error {
	if h.cpuSpec == "" {
		return nil
	}
	if !cpuSpecPattern.MatchString(h.cpuSpec) {
		return fmt.Errorf("invalid PGLC_SERVER_CPUS: %q", h.cpuSpec)
	}
	seen := make(map[int]bool)
	for part := range strings.SplitSeq(h.cpuSpec, ",") {
		first, last, ranged := strings.Cut(part, "-")
		if !ranged {
			last = first
		}
		start, startErr := strconv.Atoi(first)
		end, endErr := strconv.Atoi(last)
		if startErr != nil || endErr != nil || end < start {
			return fmt.Errorf("invalid CPU range: %q", part)
		}
		for cpu := start; ; cpu++ {
			if seen[cpu] {
				return fmt.Errorf("duplicate CPU in PGLC_SERVER_CPUS: %q", h.cpuSpec)
			}
			seen[cpu] = true
			h.cpus = append(h.cpus, cpu)
			if cpu == end {
				break
			}
		}
	}
	slices.Sort(h.cpus)
	return nil
}

const setCPUProperty = "systemctl set-property --runtime "
const postgresCPUProperty = setCPUProperty + "postgresql@16-main.service AllowedCPUs="
const valkeyCPUProperty = setCPUProperty + "valkey-server.service AllowedCPUs="

func (h remoteHosts) setAllowedCPUs(ctx context.Context) error {
	if len(h.cpus) == 0 {
		return nil
	}
	cpus := shellQuote(h.cpuSpec)
	_, err := h.dbCommand(ctx, postgresCPUProperty+cpus+" && "+valkeyCPUProperty+cpus)
	return err
}

func (h remoteHosts) resetAllowedCPUs() error {
	if len(h.cpus) == 0 {
		return nil
	}
	_, err := h.dbCommand(context.Background(), postgresCPUProperty+"; pg_status=$?; "+valkeyCPUProperty+" && exit \"$pg_status\"")
	return err
}

func (h remoteHosts) serverCores(dbCPUCount int) int {
	if len(h.cpus) > 0 {
		return len(h.cpus)
	}
	return dbCPUCount
}

func (h remoteHosts) serverCPUField() any {
	if len(h.cpus) == 0 {
		return nil
	}
	return h.cpuSpec
}

func (h remoteHosts) requestsPerCore(requests float64) any {
	if len(h.cpus) == 0 {
		return nil
	}
	return round(requests/float64(len(h.cpus)), 2)
}

const (
	readCPULog  = "/tmp/mp.log"
	writeCPULog = "/tmp/pglc-write-mp.log"
	netLog      = "/tmp/sar.log"
	sarDivider  = "---PGLC-SAR---"
	stopMPStat  = "pkill -x mpstat >/dev/null 2>&1 || true; "
	stopSAR     = "pkill -x sar >/dev/null 2>&1 || true; "
)

func (h remoteHosts) startSampling(ctx context.Context, cpuLog string) error {
	mpstat := "LC_ALL=C mpstat"
	if len(h.cpus) > 0 {
		var ids []string
		for _, cpu := range h.cpus {
			ids = append(ids, strconv.Itoa(cpu))
		}
		mpstat += " -P " + strings.Join(ids, ",")
	}
	command := stopMPStat + "rm -f " + cpuLog + "; (" + mpstat + " 1 > " + cpuLog + " 2>&1 &)"
	if cpuLog == readCPULog {
		command = stopSAR + command + "; rm -f " + netLog + "; (LC_ALL=C sar -n DEV 1 > " + netLog + " 2>&1 &)"
	}
	_, err := h.dbCommand(ctx, command)
	return err
}

type networkSample struct{ rx, tx float64 }

func (h remoteHosts) stopSampling(cpuLog string) ([]float64, []networkSample, error) {
	command := stopMPStat + "sleep 0.2; cat " + cpuLog
	if cpuLog == readCPULog {
		command = stopSAR + command + "; echo " + sarDivider + "; cat " + netLog
	}
	out, err := h.dbCommand(context.Background(), command)
	if err != nil {
		return nil, nil, err
	}
	cpu, network, found := strings.Cut(out, sarDivider)
	if cpuLog == readCPULog && !found {
		return nil, nil, fmt.Errorf("missing sar log separator")
	}
	return parseMPStat(cpu, h.cpus), parseSAR(network, h.netIF), nil
}

func parseMPStat(log string, cpus []int) []float64 {
	cpuColumn, idleColumn := -1, -1
	groups := make(map[string][]float64)
	var timestamps []string
	for line := range strings.SplitSeq(log, "\n") {
		fields := strings.Fields(line)
		cpu, idle := slices.Index(fields, "CPU"), slices.Index(fields, "%idle")
		if cpu >= 0 && idle >= 0 {
			cpuColumn, idleColumn = cpu, idle
			continue
		}
		if cpuColumn < 0 || len(fields) <= max(cpuColumn, idleColumn) || fields[0] == "Average:" {
			continue
		}
		processor := fields[cpuColumn]
		if len(cpus) == 0 && processor != "all" {
			continue
		}
		if len(cpus) > 0 {
			id, err := strconv.Atoi(processor)
			if err != nil || !slices.Contains(cpus, id) {
				continue
			}
		}
		idlePct, err := strconv.ParseFloat(fields[idleColumn], 64)
		if err != nil {
			continue
		}
		timestamp := strings.Join(fields[:cpuColumn], " ")
		if _, exists := groups[timestamp]; !exists {
			timestamps = append(timestamps, timestamp)
		}
		groups[timestamp] = append(groups[timestamp], 100-idlePct)
	}

	var busy []float64
	for _, timestamp := range timestamps {
		samples := groups[timestamp]
		if len(cpus) == 0 {
			busy = append(busy, samples[0])
		} else if len(samples) == len(cpus) {
			var sum float64
			for _, sample := range samples {
				sum += sample
			}
			busy = append(busy, sum/float64(len(samples)))
		}
	}
	return busy
}

func parseSAR(log, iface string) []networkSample {
	var samples []networkSample
	var rxOffset, txOffset int
	header := false
	for line := range strings.SplitSeq(log, "\n") {
		fields := strings.Fields(line)
		column, rx, tx := slices.Index(fields, "IFACE"), slices.Index(fields, "rxkB/s"), slices.Index(fields, "txkB/s")
		if column >= 0 && rx >= 0 && tx >= 0 {
			header = true
			rxOffset, txOffset = rx-column, tx-column
			continue
		}
		index := slices.Index(fields, iface)
		rx, tx = index+rxOffset, index+txOffset
		if !header || index < 0 || fields[0] == "Average:" || min(rx, tx) < 0 || max(rx, tx) >= len(fields) {
			continue
		}
		rxValue, rxErr := strconv.ParseFloat(fields[rx], 64)
		txValue, txErr := strconv.ParseFloat(fields[tx], 64)
		if rxErr == nil && txErr == nil {
			samples = append(samples, networkSample{rxValue, txValue})
		}
	}
	return samples
}

func steadyWindow[T any](samples []T, seconds int) []T {
	// Drop connection setup and teardown from the load interval.
	if len(samples)-1 > seconds && seconds >= 0 {
		samples = samples[len(samples)-seconds-1 : len(samples)-1]
	}
	if len(samples) > 4 {
		return samples[2:]
	}
	return samples
}

func median(values []float64) float64 {
	sorted := slices.Clone(values)
	slices.Sort(sorted)
	middle := len(sorted) / 2
	if len(sorted)%2 != 0 {
		return sorted[middle]
	}
	return (sorted[middle-1] + sorted[middle]) / 2
}

func round(value float64, digits int) float64 {
	scale := math.Pow10(digits)
	return math.RoundToEven(value*scale) / scale
}
