package integration

import (
	"bufio"
	"bytes"
	"crypto/tls"
	"fmt"
	"io"
	"net"
	"strconv"
	"syscall"
	"time"
)

const respIOTimeout = 5 * time.Second

type RespValue struct {
	Kind   byte
	IsNull bool
	Str    string
	Bytes  []byte
	Int    int64
	Array  []RespValue
}

type RespError struct {
	Msg string
}

func (e *RespError) Error() string { return e.Msg }

// RespConn is intended for use by one goroutine at a time.
type RespConn struct {
	conn             net.Conn
	raw              *net.TCPConn
	reader           *bufio.Reader
	explicitDeadline bool
}

func DialRESP(address string) (*RespConn, error) {
	return dialRESPWithReadBuffer(address, nil, 0)
}

func DialRESPWithReadBuffer(address string, readBufferBytes int) (*RespConn, error) {
	return dialRESPWithReadBuffer(address, nil, readBufferBytes)
}

func DialTLS(address string, config *tls.Config) (*RespConn, error) {
	return DialTLSWithReadBuffer(address, config, 0)
}

func DialTLSWithReadBuffer(address string, config *tls.Config, readBufferBytes int) (*RespConn, error) {
	config = config.Clone()
	if config.ServerName == "" {
		host, _, err := net.SplitHostPort(address)
		if err != nil {
			return nil, err
		}
		config.ServerName = host
	}
	return dialRESPWithReadBuffer(address, config, readBufferBytes)
}

func dialRESPWithReadBuffer(address string, config *tls.Config, readBufferBytes int) (*RespConn, error) {
	dialer := net.Dialer{Timeout: respIOTimeout}
	if readBufferBytes > 0 {
		dialer.Control = func(_, _ string, rawConn syscall.RawConn) error {
			var sockErr error
			if err := rawConn.Control(func(fd uintptr) {
				sockErr = syscall.SetsockoptInt(int(fd), syscall.SOL_SOCKET, syscall.SO_RCVBUF, readBufferBytes)
			}); err != nil {
				return err
			}
			return sockErr
		}
	}
	conn, err := dialer.Dial("tcp", address)
	if err != nil {
		return nil, err
	}
	raw := conn.(*net.TCPConn)
	if config != nil {
		tlsConn := tls.Client(raw, config)
		if err := raw.SetDeadline(time.Now().Add(respIOTimeout)); err != nil {
			raw.Close()
			return nil, err
		}
		if err := tlsConn.Handshake(); err != nil {
			raw.Close()
			return nil, err
		}
		if err := raw.SetDeadline(time.Time{}); err != nil {
			raw.Close()
			return nil, err
		}
		conn = tlsConn
	}
	return &RespConn{conn: conn, raw: raw, reader: bufio.NewReaderSize(conn, 64<<10)}, nil
}

func (c *RespConn) Auth(token string) error {
	reply, err := c.Do("AUTH", token)
	if err != nil {
		return err
	}
	if reply.Kind != '+' || reply.Str != "OK" {
		return fmt.Errorf("unexpected AUTH reply")
	}
	return nil
}

func (c *RespConn) Do(args ...string) (RespValue, error) {
	if err := c.SendRaw(encodeCommand(args...)); err != nil {
		return RespValue{}, err
	}
	return c.ReadValue()
}

// Pipeline keeps command errors in the replies so a failed command does not
// hide later responses. The returned error reports a framing or I/O failure.
func (c *RespConn) Pipeline(cmds ...[]string) ([]RespValue, error) {
	var request bytes.Buffer
	for _, cmd := range cmds {
		appendCommand(&request, cmd)
	}
	if err := c.SendRaw(request.Bytes()); err != nil {
		return nil, err
	}
	replies := make([]RespValue, 0, len(cmds))
	for range cmds {
		reply, err := c.readReply()
		if err != nil {
			return replies, err
		}
		replies = append(replies, reply)
	}
	return replies, nil
}

func (c *RespConn) Get(key string) (RespValue, error) {
	return c.Do("GET", key)
}

func (c *RespConn) MGet(keys ...string) (RespValue, error) {
	return c.Do(append([]string{"MGET"}, keys...)...)
}

func (c *RespConn) Set(key, value string) (RespValue, error) {
	return c.Do("SET", key, value)
}

func (c *RespConn) Del(keys ...string) (RespValue, error) {
	return c.Do(append([]string{"DEL"}, keys...)...)
}

func (c *RespConn) Invalidate(scope ...string) (RespValue, error) {
	return c.Do(append([]string{"INVALIDATE"}, scope...)...)
}

func (c *RespConn) Ping() (RespValue, error) {
	return c.Do("PING")
}

func (c *RespConn) Echo(value string) (RespValue, error) {
	return c.Do("ECHO", value)
}

func (c *RespConn) SendRaw(data []byte) error {
	if !c.explicitDeadline {
		if err := c.conn.SetWriteDeadline(time.Now().Add(respIOTimeout)); err != nil {
			return err
		}
	}
	_, err := c.conn.Write(data)
	return err
}

func (c *RespConn) ReadValue() (RespValue, error) {
	reply, err := c.readReply()
	if err == nil && reply.Kind == '-' {
		err = &RespError{Msg: reply.Str}
	}
	return reply, err
}

func (c *RespConn) readReply() (RespValue, error) {
	if !c.explicitDeadline {
		if err := c.conn.SetReadDeadline(time.Now().Add(respIOTimeout)); err != nil {
			return RespValue{}, err
		}
	}
	return readValue(c.reader, 0)
}

// SetDeadline sets a deadline relative to now. Zero restores per-operation timeouts.
func (c *RespConn) SetDeadline(timeout time.Duration) error {
	var deadline time.Time
	if timeout != 0 {
		deadline = time.Now().Add(timeout)
	}
	if err := c.conn.SetDeadline(deadline); err != nil {
		return err
	}
	c.explicitDeadline = timeout != 0
	return nil
}

func (c *RespConn) SetReadBuffer(size int) error { return c.raw.SetReadBuffer(size) }
func (c *RespConn) SetLinger(seconds int) error  { return c.raw.SetLinger(seconds) }
func (c *RespConn) Close() error                 { return c.conn.Close() }
func (c *RespConn) CloseRaw() error              { return c.raw.Close() }

func (c *RespConn) CloseWrite() error {
	if conn, ok := c.conn.(*tls.Conn); ok {
		return conn.CloseWrite()
	}
	return c.raw.CloseWrite()
}

func encodeCommand(args ...string) []byte {
	var request bytes.Buffer
	appendCommand(&request, args)
	return request.Bytes()
}

func appendCommand(request *bytes.Buffer, args []string) {
	fmt.Fprintf(request, "*%d\r\n", len(args))
	for _, arg := range args {
		fmt.Fprintf(request, "$%d\r\n", len(arg))
		request.WriteString(arg)
		request.WriteString("\r\n")
	}
}

func readLine(reader *bufio.Reader) ([]byte, error) {
	line, err := reader.ReadSlice('\n')
	if err != nil {
		return nil, err
	}
	if len(line) < 2 || line[len(line)-2] != '\r' {
		return nil, fmt.Errorf("RESP line lacks CRLF")
	}
	return line[:len(line)-2], nil
}

func readValue(reader *bufio.Reader, depth int) (RespValue, error) {
	if depth > 64 {
		return RespValue{}, fmt.Errorf("RESP nesting exceeds 64 levels")
	}
	kind, err := reader.ReadByte()
	if err != nil {
		return RespValue{}, err
	}
	line, err := readLine(reader)
	if err != nil {
		return RespValue{}, err
	}
	reply := RespValue{Kind: kind}
	switch kind {
	case '+', '-':
		reply.Str = string(line)
	case ':':
		reply.Int, err = strconv.ParseInt(string(line), 10, 64)
	case '$', '*':
		return readSizedValue(reader, reply, line, depth)
	default:
		err = fmt.Errorf("unsupported RESP prefix %q", kind)
	}
	return reply, err
}

func readSizedValue(reader *bufio.Reader, reply RespValue, line []byte, depth int) (RespValue, error) {
	length, err := strconv.Atoi(string(line))
	if err != nil || length < -1 {
		return RespValue{}, fmt.Errorf("invalid RESP length %q", line)
	}
	if length == -1 {
		reply.IsNull = true
		return reply, nil
	}
	if reply.Kind == '$' {
		const maxBulkBytes = 1 << 20
		if length > maxBulkBytes {
			return RespValue{}, fmt.Errorf("RESP bulk length %d exceeds %d", length, maxBulkBytes)
		}
		payload := make([]byte, length+2)
		if _, err := io.ReadFull(reader, payload); err != nil {
			return RespValue{}, err
		}
		if payload[length] != '\r' || payload[length+1] != '\n' {
			return RespValue{}, fmt.Errorf("RESP bulk lacks CRLF")
		}
		reply.Bytes = payload[:length:length]
		return reply, nil
	}
	const maxArrayItems = 65_536
	if length > maxArrayItems {
		return RespValue{}, fmt.Errorf("RESP array length %d exceeds %d", length, maxArrayItems)
	}
	reply.Array = make([]RespValue, length)
	for i := range reply.Array {
		reply.Array[i], err = readValue(reader, depth+1)
		if err != nil {
			return RespValue{}, err
		}
	}
	return reply, nil
}
