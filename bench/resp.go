package main

import (
	"bufio"
	"context"
	"fmt"
	"io"
	"net"
	"strconv"
	"strings"
	"time"
)

type respClient struct {
	conn        net.Conn
	input       *bufio.Reader
	output      *bufio.Writer
	cancelClose func() bool
}

func dialRESP(ctx context.Context, address, port string) (*respClient, error) {
	dialer := net.Dialer{Timeout: 15 * time.Second}
	conn, err := dialer.DialContext(ctx, "tcp", net.JoinHostPort(address, port))
	if err != nil {
		return nil, fmt.Errorf("connect to RESP port %s: %w", port, err)
	}
	return &respClient{
		conn: conn, input: bufio.NewReader(conn), output: bufio.NewWriter(conn),
		cancelClose: context.AfterFunc(ctx, func() { conn.Close() }),
	}, nil
}

func (c *respClient) close() {
	c.cancelClose()
	c.conn.Close()
}

func (c *respClient) queue(args ...string) error {
	if _, err := fmt.Fprintf(c.output, "*%d\r\n", len(args)); err != nil {
		return err
	}
	for _, arg := range args {
		if _, err := fmt.Fprintf(c.output, "$%d\r\n%s\r\n", len(arg), arg); err != nil {
			return err
		}
	}
	return nil
}

func (c *respClient) call(args ...string) (any, error) {
	if err := c.queue(args...); err != nil {
		return nil, fmt.Errorf("queue %s: %w", args[0], err)
	}
	if err := c.output.Flush(); err != nil {
		return nil, fmt.Errorf("send %s: %w", args[0], err)
	}
	reply, err := c.readReply(true)
	if err != nil {
		return nil, fmt.Errorf("read %s reply: %w", args[0], err)
	}
	return reply, nil
}

func (c *respClient) read() (any, error) { return c.readReply(false) }

func (c *respClient) readReply(allowArray bool) (any, error) {
	line, err := c.input.ReadString('\n')
	if err != nil {
		return nil, err
	}
	if len(line) < 3 || !strings.HasSuffix(line, "\r\n") {
		return nil, fmt.Errorf("invalid RESP reply header")
	}
	value := line[1 : len(line)-2]
	switch line[0] {
	case '+':
		return value, nil
	case '-':
		return nil, fmt.Errorf("RESP error: %s", value)
	case ':':
		return strconv.ParseInt(value, 10, 64)
	case '$':
		length, err := strconv.Atoi(value)
		if err != nil || length < -1 || length > 512*1024*1024 {
			return nil, fmt.Errorf("invalid RESP bulk string length %q", value)
		}
		if length == -1 {
			return nil, nil
		}
		payload := make([]byte, length+2)
		if _, err := io.ReadFull(c.input, payload); err != nil {
			return nil, err
		}
		if string(payload[length:]) != "\r\n" {
			return nil, fmt.Errorf("invalid RESP bulk string terminator")
		}
		return string(payload[:length]), nil
	case '*':
		if !allowArray {
			return nil, fmt.Errorf("unexpected RESP array")
		}
		length, err := strconv.Atoi(value)
		if err != nil || length < -1 || length > 64 {
			return nil, fmt.Errorf("invalid RESP array length %q", value)
		}
		if length == -1 {
			return nil, nil
		}
		values := make([]any, length)
		for index := range values {
			values[index], err = c.read()
			if err != nil {
				return nil, err
			}
			if values[index] != nil {
				if _, ok := values[index].(string); !ok {
					return nil, fmt.Errorf("expected RESP string at index %d", index)
				}
			}
		}
		return values, nil
	default:
		return nil, fmt.Errorf("invalid RESP reply type %q", line[0])
	}
}
