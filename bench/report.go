package main

import (
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"math"
	"os"
	"strconv"
	"strings"
)

type reportData struct {
	Error        json.RawMessage `json:"error"`
	Schema       int             `json:"schema"`
	MeasuredAt   string          `json:"measured_at"`
	ExtensionRef string          `json:"extension_ref"`
	HarnessRef   string          `json:"harness_ref"`
	Environment  struct {
		PostgresVersion  string `json:"postgres_version"`
		ExtensionVersion string `json:"extension_version"`
	} `json:"environment"`
	Results []reportRow `json:"results"`
}

type reportRow struct {
	Repeat       *int           `json:"repeat"`
	Workload     string         `json:"workload"`
	Mode         string         `json:"mode"`
	Driver       *string        `json:"driver"`
	Clients      *int           `json:"clients"`
	Batch        *int           `json:"batch"`
	Requests     *float64       `json:"requests_s"`
	ReadKeys     *float64       `json:"requested_read_keys_s"`
	Latency      *reportLatency `json:"latency"`
	ReadLatency  *reportLatency `json:"read_latency"`
	WriteLatency *reportLatency `json:"write_latency"`
	Server       *reportServer  `json:"server"`
}

type reportLatency struct {
	Samples *int     `json:"samples"`
	P50     *float64 `json:"p50_ms"`
	P95     *float64 `json:"p95_ms"`
	P99     *float64 `json:"p99_ms"`
}

type reportServer struct {
	CPUCores    *float64 `json:"cpu_cores"`
	CPUCapacity *float64 `json:"cpu_percent_capacity"`
	Memory      *float64 `json:"memory_peak_bytes"`
	Read        *float64 `json:"io_read_bytes"`
	Write       *float64 `json:"io_write_bytes"`
}

func report(args []string, out io.Writer) error {
	if len(args) != 1 {
		return errors.New("usage: report RESULT.json")
	}
	data, err := os.ReadFile(args[0])
	if err != nil {
		return fmt.Errorf("read benchmark result: %w", err)
	}
	markdown, err := renderReport(data)
	if err != nil {
		return fmt.Errorf("cannot render benchmark: %w", err)
	}
	if _, err := io.WriteString(out, markdown); err != nil {
		return fmt.Errorf("write benchmark report: %w", err)
	}
	return nil
}

func renderReport(raw []byte) (string, error) {
	var data reportData
	if err := json.Unmarshal(raw, &data); err != nil {
		return "", fmt.Errorf("decode JSON: %w", err)
	}
	if data.Error != nil {
		var message string
		if err := json.Unmarshal(data.Error, &message); err != nil {
			message = string(data.Error)
		}
		return "", fmt.Errorf("benchmark did not complete: %s", message)
	}
	if data.Schema != 1 || len(data.Results) == 0 {
		return "", errors.New("expected schema 1 and at least one recorded sample")
	}
	if data.MeasuredAt == "" || data.HarnessRef == "" ||
		data.Environment.PostgresVersion == "" || data.Environment.ExtensionVersion == "" {
		return "", errors.New("missing benchmark metadata or environment fields")
	}
	for index := range data.Results {
		row := &data.Results[index]
		if row.Repeat == nil || row.Mode == "" || row.Batch == nil || *row.Batch <= 0 {
			return "", fmt.Errorf("result %d is missing repeat, mode, or valid batch", index+1)
		}
		if row.Driver != nil {
			if row.Clients == nil || *row.Clients <= 0 || row.Requests == nil {
				return "", fmt.Errorf("result %d is missing clients or requests_s", index+1)
			}
			row.Workload = fmt.Sprintf("%s (%d connections)", *row.Driver, *row.Clients)
			keys := *row.Requests * float64(*row.Batch)
			row.ReadKeys, row.ReadLatency, row.WriteLatency = &keys, row.Latency, nil
		} else if row.Workload == "" {
			return "", fmt.Errorf("result %d is missing workload", index+1)
		}
	}

	var markdown strings.Builder
	ref := data.ExtensionRef
	if ref == "" {
		ref = "unrecorded"
	}
	fmt.Fprintln(&markdown, "# pg_local_cache benchmark")
	fmt.Fprintf(&markdown, "\nMeasured: %s\nPostgreSQL: %s; extension: %s\n",
		data.MeasuredAt, data.Environment.PostgresVersion, data.Environment.ExtensionVersion)
	fmt.Fprintf(&markdown, "Extension ref: `%s`; harness ref: `%s`\n\n", ref, data.HarnessRef)
	fmt.Fprintln(&markdown, "Closed-loop client timings over loopback TCP. See the JSON for configuration and cache counters.")
	fmt.Fprintln(&markdown, "\n| Repeat | Workload | Path | Batch | Requests/s | Requested read keys/s |")
	fmt.Fprintln(&markdown, "|---:|---|---|---:|---:|---:|")
	for index, row := range data.Results {
		values, err := formatMeasurements(row.Requests, row.ReadKeys)
		if err != nil {
			return "", fmt.Errorf("result %d throughput: %w", index+1, err)
		}
		fmt.Fprintf(&markdown, "%s%s |\n", row.prefix(), values)
	}

	fmt.Fprintln(&markdown, "\n## Latency (milliseconds)")
	fmt.Fprintln(&markdown, "\n| Repeat | Workload | Path | Batch | Operation | Samples | p50 | p95 | p99 |")
	fmt.Fprintln(&markdown, "|---:|---|---|---:|---|---:|---:|---:|---:|")
	for index, row := range data.Results {
		for _, operation := range []struct {
			name    string
			latency *reportLatency
		}{{"read", row.ReadLatency}, {"write", row.WriteLatency}} {
			latency := operation.latency
			if latency == nil {
				continue
			}
			if latency.Samples == nil {
				return "", fmt.Errorf("result %d %s latency: missing samples", index+1, operation.name)
			}
			values, err := formatMeasurements(latency.P50, latency.P95, latency.P99)
			if err != nil {
				return "", fmt.Errorf("result %d %s latency: %w", index+1, operation.name, err)
			}
			fmt.Fprintf(&markdown, "%s%s | %d | %s |\n", row.prefix(), operation.name, *latency.Samples, values)
		}
	}
	fmt.Fprintln(&markdown, "\nRepetitions are separate samples. Small cold-fill samples do not give stable tail estimates.")
	if err := renderServerResources(&markdown, data.Results); err != nil {
		return "", err
	}
	return markdown.String(), nil
}

func (r reportRow) prefix() string {
	return fmt.Sprintf("| %d | %s | %s | %d | ", *r.Repeat, r.Workload, r.Mode, *r.Batch)
}

func renderServerResources(markdown *strings.Builder, rows []reportRow) error {
	header := false
	for index, row := range rows {
		server := row.Server
		if server == nil {
			continue
		}
		if !header {
			header = true
			fmt.Fprintln(markdown, "\n## PostgreSQL container resources")
			fmt.Fprintln(markdown, "\nCPU includes the sampler and background server work. Memory is sampled cgroup usage, not process RSS.")
			fmt.Fprintln(markdown, "\n| Repeat | Workload | Path | Batch | CPU cores | CPU capacity % | Sampled peak MiB | Read / write KiB |")
			fmt.Fprintln(markdown, "|---:|---|---|---:|---:|---:|---:|---:|")
		}
		values, err := formatMeasurements(server.CPUCores, server.CPUCapacity, scaled(server.Memory, 1<<20))
		if err != nil {
			return fmt.Errorf("result %d server resources: %w", index+1, err)
		}
		read, readErr := formatMeasurements(scaled(server.Read, 1024))
		write, writeErr := formatMeasurements(scaled(server.Write, 1024))
		if err := errors.Join(readErr, writeErr); err != nil {
			return fmt.Errorf("result %d server I/O: %w", index+1, err)
		}
		fmt.Fprintf(markdown, "%s%s | %s / %s |\n", row.prefix(), values, read, write)
	}
	return nil
}

func scaled(value *float64, divisor float64) *float64 {
	if value == nil {
		return nil
	}
	result := *value / divisor
	return &result
}

func formatMeasurements(values ...*float64) (string, error) {
	columns := make([]string, 0, len(values))
	for _, value := range values {
		if value == nil {
			return "", errors.New("missing measurement")
		}
		if *value < 0 || math.IsNaN(*value) || math.IsInf(*value, 0) {
			return "", fmt.Errorf("invalid measurement: %v", *value)
		}
		text := strconv.FormatFloat(*value, 'f', 3, 64)
		whole, decimal, _ := strings.Cut(text, ".")
		sign, digits := "", whole
		if strings.HasPrefix(whole, "-") {
			sign, digits = "-", whole[1:]
		}
		var number strings.Builder
		number.WriteString(sign)
		for index := range len(digits) {
			if index > 0 && (len(digits)-index)%3 == 0 {
				number.WriteByte(',')
			}
			number.WriteByte(digits[index])
		}
		number.WriteString("." + decimal)
		columns = append(columns, number.String())
	}
	return strings.Join(columns, " | "), nil
}
