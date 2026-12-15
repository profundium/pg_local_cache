package main

import (
	"context"
	"errors"
	"fmt"
	"io"
	"os"
	"strings"
)

func fillValkey(ctx context.Context, args []string, out io.Writer) error {
	if len(args) > 2 {
		return errors.New("usage: fill-valkey [address] [token_file]")
	}
	hosts := loadHosts()
	address, tokenFile := hosts.address, hosts.tokenFile
	if len(args) > 0 {
		address = args[0]
	}
	if len(args) > 1 {
		tokenFile = args[1]
	}
	keySpace, err := envInt("KEY_SPACE", "100000")
	if err != nil {
		return err
	}
	if keySpace < 0 {
		return errors.New("KEY_SPACE must be nonnegative")
	}
	tokenFileData, err := os.ReadFile(tokenFile)
	if err != nil {
		return fmt.Errorf("read RESP token file: %w", err)
	}
	token := strings.TrimSpace(string(tokenFileData))
	pg, err := dialRESP(ctx, address, "6380")
	if err != nil {
		return err
	}
	defer pg.close()
	valkey, err := dialRESP(ctx, address, "6379")
	if err != nil {
		return err
	}
	defer valkey.close()
	if _, err := pg.call("AUTH", token); err != nil {
		return fmt.Errorf("authenticate PostgreSQL RESP: %w", err)
	}
	if _, err := valkey.call("AUTH", token); err != nil {
		return fmt.Errorf("authenticate Valkey: %w", err)
	}

	copied := 0
	for offset := 0; offset < keySpace; {
		count := min(64, keySpace-offset)
		n, err := copyValkeyBatch(pg, valkey, offset, count)
		if err != nil {
			return err
		}
		copied += n
		offset += count
	}
	size, err := valkey.call("DBSIZE")
	if err != nil {
		return err
	}
	if _, err := fmt.Fprintln(out, "valkey keys:", size, "copied:", copied); err != nil {
		return err
	}
	sample, err := valkey.call("GET", cacheKey(min(42, keySpace)))
	if err != nil {
		return err
	}
	display := "None"
	if value, ok := sample.(string); ok && value != "" {
		display = formatSample(value[:min(80, len(value))])
	}
	_, err = fmt.Fprintln(out, "sample:", display)
	return err
}

func cacheKey(id int) string {
	return fmt.Sprintf(`CRUD:pglc_demo.public.items:{"id":%d}`, id)
}

func copyValkeyBatch(pg, valkey *respClient, offset, count int) (int, error) {
	args := []string{"MGET"}
	for index := range count {
		args = append(args, cacheKey(offset+index+1))
	}
	reply, err := pg.call(args...)
	if err != nil {
		return 0, err
	}
	values, ok := reply.([]any)
	if !ok || len(values) != count {
		return 0, fmt.Errorf("MGET did not return %d values", count)
	}
	pending := 0
	for index, value := range values {
		if data, ok := value.(string); ok {
			if err := valkey.queue("SET", args[index+1], data); err != nil {
				return 0, fmt.Errorf("queue Valkey SET: %w", err)
			}
			pending++
		}
	}
	if err := valkey.output.Flush(); err != nil {
		return 0, fmt.Errorf("send Valkey SET pipeline: %w", err)
	}
	for range pending {
		if _, err := valkey.read(); err != nil {
			return 0, fmt.Errorf("read Valkey SET reply: %w", err)
		}
	}
	return pending, nil
}

func formatSample(value string) string {
	quote := byte('\'')
	if strings.Contains(value, "'") && !strings.Contains(value, "\"") {
		quote = '"'
	}
	var sample strings.Builder
	sample.WriteByte('b')
	sample.WriteByte(quote)
	for i := 0; i < len(value); i++ {
		b := value[i]
		switch {
		case b == '\t':
			sample.WriteString(`\t`)
		case b == '\r':
			sample.WriteString(`\r`)
		case b == '\n':
			sample.WriteString(`\n`)
		case b == quote || b == '\\':
			sample.WriteByte('\\')
			sample.WriteByte(b)
		case b < 32 || b >= 127:
			fmt.Fprintf(&sample, `\x%02x`, b)
		default:
			sample.WriteByte(b)
		}
	}
	sample.WriteByte(quote)
	return sample.String()
}
