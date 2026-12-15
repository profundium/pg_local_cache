package main

import (
	"bufio"
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"os/exec"
	"strings"
	"time"
)

type resultRow map[string]any

func (r resultRow) number(key string) float64 {
	number, _ := r[key].(json.Number)
	value, _ := number.Float64()
	return value
}

func (r resultRow) latency(key string) any {
	latency, _ := r["latency"].(map[string]any)
	return latency[key]
}

func (r resultRow) merge(fields resultRow) {
	for key, value := range fields {
		r[key] = value
	}
}

type clientConfig struct {
	Clients     int    `json:"clients"`
	Batch       int    `json:"batch"`
	Seconds     int    `json:"seconds"`
	Mode        string `json:"mode"`
	AnySQL      string `json:"any_sql"`
	Port        int    `json:"port"`
	RespPort    int    `json:"resp_port"`
	Token       string `json:"resp_token"`
	KeySpace    int    `json:"key_space"`
	KeyDist     string `json:"key_dist,omitempty"`
	CheckIDs    []int  `json:"check_ids,omitempty"`
	Op          string `json:"op,omitempty"`
	Table       string `json:"table,omitempty"`
	Rate        *int   `json:"rate,omitempty"`
	SyncCommit  string `json:"synchronous_commit,omitempty"`
	InsertStart int    `json:"insert_start,omitempty"`
	ValkeyDel   *bool  `json:"valkey_del,omitempty"`
	Target      string `json:"target,omitempty"`
}

const anySQL = "SELECT id::text AS key, row_to_json(i)::text AS row FROM public.%s AS i WHERE id = ANY($1::bigint[])"

func newClientConfig(token, table string, seconds, keySpace int) clientConfig {
	return clientConfig{
		Clients: 64, Batch: 1, Seconds: seconds, AnySQL: fmt.Sprintf(anySQL, table),
		Port: 5432, RespPort: 6380, Token: token, KeySpace: keySpace, KeyDist: "uniform",
		CheckIDs: []int{900000001, 900000002, 900000003, 900000004, 900000005, 900000006, 900000007, 900000008},
	}
}

func (h remoteHosts) clientCommand() string {
	return "PGLC_BENCH_HOST=" + shellQuote(h.address) + " /root/bench-client"
}

type clientMessage struct {
	Ready  bool      `json:"ready"`
	Result resultRow `json:"result"`
}

func decodeClientMessage(line []byte) (clientMessage, error) {
	var message clientMessage
	decoder := json.NewDecoder(bytes.NewReader(line))
	decoder.UseNumber()
	err := decoder.Decode(&message)
	return message, err
}

func parseClientResult(output string) (resultRow, error) {
	var result resultRow
	for line := range strings.SplitSeq(output, "\n") {
		if message, err := decodeClientMessage([]byte(line)); err == nil && message.Result != nil {
			result = message.Result
		}
	}
	if result == nil {
		return nil, errors.New("bench client returned no result JSON")
	}
	return result, nil
}

type benchClient struct {
	stdin  io.WriteCloser
	cancel context.CancelFunc
	done   chan struct{}
	result resultRow
	err    error
}

func (h remoteHosts) startClient(ctx context.Context, config clientConfig) (*benchClient, error) {
	ctx, cancel := context.WithCancel(ctx)
	cmd := exec.CommandContext(ctx, h.sshBin, h.load, h.clientCommand())
	stdin, err := cmd.StdinPipe()
	if err != nil {
		cancel()
		return nil, fmt.Errorf("open bench client stdin: %w", err)
	}

	output, stdout := io.Pipe()
	var stderr bytes.Buffer
	cmd.Stdout, cmd.Stderr = stdout, &stderr
	cmd.WaitDelay = 5 * time.Second
	if err := cmd.Start(); err != nil {
		cancel()
		stdin.Close()
		return nil, fmt.Errorf("start bench client: %w", err)
	}

	client := &benchClient{stdin: stdin, cancel: cancel, done: make(chan struct{})}
	ready := make(chan error, 1)
	exited := make(chan error, 1)
	go func() {
		exited <- cmd.Wait()
		stdout.Close()
	}()
	go client.readOutput(output, ready, exited, &stderr, config.Token)

	if err := json.NewEncoder(stdin).Encode(config); err != nil {
		client.stop()
		return nil, fmt.Errorf("send bench client configuration: %w", err)
	}
	timer := time.NewTimer(45 * time.Second)
	defer timer.Stop()
	select {
	case err = <-ready:
	case <-client.done:
		err = client.err
		if err == nil {
			err = errors.New("bench client exited before becoming ready")
		}
	case <-timer.C:
		err = errors.New("bench client ready timeout")
	case <-ctx.Done():
		err = ctx.Err()
	}
	if err != nil {
		client.stop()
		return nil, err
	}
	return client, nil
}

func (c *benchClient) readOutput(output *io.PipeReader, ready chan<- error, exited <-chan error, stderr *bytes.Buffer, token string) {
	defer close(c.done)
	scanner := bufio.NewScanner(output)
	scanner.Buffer(make([]byte, 4096), 1024*1024)
	first := true
	for scanner.Scan() {
		message, err := decodeClientMessage(scanner.Bytes())
		if err != nil {
			continue
		}
		if first {
			first = false
			if message.Ready {
				ready <- nil
			} else {
				ready <- errors.New("bench client did not report ready")
			}
		}
		if message.Result != nil {
			c.result = message.Result
		}
	}
	output.Close()
	if err := <-exited; err != nil {
		detail := strings.TrimSpace(stderr.String())
		if token != "" {
			detail = strings.ReplaceAll(detail, token, "[redacted]")
		}
		c.err = fmt.Errorf("bench client: %w: %s", err, detail)
	} else if err := scanner.Err(); err != nil {
		c.err = fmt.Errorf("read bench client output: %w", err)
	} else if c.result == nil {
		c.err = errors.New("bench client returned no result JSON")
	} else if message, ok := c.result["error"].(string); ok && message != "" {
		c.err = fmt.Errorf("bench client failed: %s", message)
	}
}

func (c *benchClient) release() error {
	_, err := io.WriteString(c.stdin, "go\n\n")
	if err := errors.Join(err, c.stdin.Close()); err != nil {
		return fmt.Errorf("release bench client: %w", err)
	}
	return nil
}

func (c *benchClient) finish(ctx context.Context, seconds int) (resultRow, error) {
	timer := time.NewTimer(time.Duration(seconds) * time.Second)
	defer timer.Stop()
	select {
	case <-c.done:
		return c.result, c.err
	case <-timer.C:
		c.stop()
		return nil, errors.New("bench client timed out")
	case <-ctx.Done():
		c.stop()
		return nil, ctx.Err()
	}
}

func (c *benchClient) stop() {
	c.cancel()
	<-c.done
}

func (h remoteHosts) runClient(ctx context.Context, config clientConfig, timeout int) (resultRow, error) {
	client, err := h.startClient(ctx, config)
	if err != nil {
		return nil, err
	}
	defer client.stop()
	if err := client.release(); err != nil {
		return nil, err
	}
	return client.finish(ctx, timeout)
}

func (h remoteHosts) ensureCheckRows(ctx context.Context) error {
	const sql = "INSERT INTO public.%s(id, value, revision) SELECT id, repeat(chr(120), 8), 0 " +
		"FROM generate_series(900000001, 900000008) AS ids(id) ON CONFLICT (id) DO NOTHING"
	return h.runSQL(ctx, fmt.Sprintf(sql, "items"), fmt.Sprintf(sql, "direct_items"))
}

func (h remoteHosts) runSQL(ctx context.Context, statements ...string) error {
	command := "psql -qX -v ON_ERROR_STOP=1 -d pglc_demo"
	for _, statement := range statements {
		command += " -c " + shellQuote(statement)
	}
	_, err := h.dbCommand(ctx, "su postgres -c "+shellQuote(command))
	return err
}

func (h remoteHosts) flushValkey(ctx context.Context, token string) error {
	_, err := h.dbCommand(ctx, "valkey-cli -a "+shellQuote(token)+" --no-auth-warning -n 0 FLUSHDB")
	if err != nil {
		return fmt.Errorf("flush Valkey on %s failed", h.db)
	}
	return nil
}

func (r resultRow) latencyNumber(key string) float64 {
	number, _ := r.latency(key).(json.Number)
	value, _ := number.Float64()
	return value
}
