package integration

import (
	"bufio"
	"bytes"
	"context"
	"crypto/tls"
	"crypto/x509"
	"encoding/binary"
	"errors"
	"fmt"
	"io"
	"net"
	"os"
	"strconv"
	"strings"
	"syscall"
	"testing"
	"time"

	"github.com/jackc/pgx/v5"
)

const tlsReceiveBuffer = 4096

func TestTLSHandshakeTimeout(t *testing.T) {
	cfg := ConfigFromEnv()
	if cfg.AuthToken == "" {
		t.Fatal("PG_LOCAL_CACHE_AUTH_TOKEN is required to exercise the authentication timeout")
	}
	db := ConnectPG(t, cfg)
	clientConfig := tlsServerConfig(t, cfg)
	hello := tlsClientHello(t, clientConfig)

	t.Run("stalled ClientHello", func(t *testing.T) {
		before := tlsMetric(t, db, "tls_handshake_failures_total")
		raw := openTLSTCP(t, cfg, 0)
		started := time.Now()
		if _, err := raw.Write(hello[:len(hello)/2]); err != nil {
			t.Fatalf("send partial ClientHello: %v", err)
		}
		requireTLSPeerClosed(t, raw)
		if elapsed := time.Since(started); elapsed < 500*time.Millisecond {
			t.Fatalf("partial ClientHello closed after only %v", elapsed)
		}
		waitForTLSMetric(t, db, "tls_handshake_failures_total", before, 5*time.Second)
	})

	t.Run("trickling ClientHello", func(t *testing.T) {
		before := tlsMetric(t, db, "tls_handshake_failures_total")
		raw := openTLSTCP(t, cfg, 0)
		trickleUntilTLSDisconnect(t, raw, hello, 5*time.Second)
		waitForTLSMetric(t, db, "tls_handshake_failures_total", before, 5*time.Second)
	})

	t.Run("unauthenticated RESP trickle", func(t *testing.T) {
		raw := openTLSTCP(t, cfg, 0)
		conn := tls.Client(raw, clientConfig)
		if err := conn.Handshake(); err != nil {
			t.Fatalf("handshake before unauthenticated RESP trickle: %v", err)
		}
		trickleUntilTLSDisconnect(t, conn, encodeCommand("PING"), 4*time.Second)
	})
}

func TestTLSProtocolFloor(t *testing.T) {
	cfg := ConfigFromEnv()
	db := ConnectPG(t, cfg)
	clientConfig := tlsServerConfig(t, cfg)
	t.Run("TLS 1.2 rejected", func(t *testing.T) {
		legacy := clientConfig.Clone()
		legacy.MaxVersion = tls.VersionTLS12
		before := tlsMetric(t, db, "tls_handshake_failures_total")
		requireTLSRejection(t, cfg, legacy)
		waitForTLSMetric(t, db, "tls_handshake_failures_total", before, 8*time.Second)
	})
	t.Run("TLS 1.3 accepted", func(t *testing.T) {
		modern := clientConfig.Clone()
		modern.MinVersion = tls.VersionTLS13
		client := openTLSRESP(t, cfg, modern, 0)
		if got := client.conn.(*tls.Conn).ConnectionState().Version; got != tls.VersionTLS13 {
			t.Fatalf("negotiated TLS version %#x, want TLS 1.3", got)
		}
		if cfg.AuthToken != "" {
			authTLSRESP(t, cfg, client)
		}
		requireTLSPong(t, client)
	})
}

func TestTLSBindHealth(t *testing.T) {
	db := ConnectPG(t, ConfigFromEnv())
	if address := GUCStr(t, db, "pg_local_cache.bind_address"); address != "0.0.0.0" {
		t.Fatalf("TLS bind address %q, want 0.0.0.0", address)
	}
	health := ReadHealth(t, db)
	running, ok := health["workers_running"].(float64)
	if health["tls_enabled"] != true || !ok || running <= 0 || running != health["workers_configured"] {
		t.Fatalf("expected TLS enabled and all configured workers running: %v", health)
	}
}

func TestTLSFull(t *testing.T) {
	runTLSFull(t, ConfigFromEnv())
}

func TestMTLS(t *testing.T) {
	cfg := ConfigFromEnv()
	if cfg.TLSCert == "" || cfg.TLSKey == "" {
		t.Fatal("PG_LOCAL_CACHE_TLS_CERT and PG_LOCAL_CACHE_TLS_KEY are required")
	}
	if cfg.TLSWrongCert == "" || cfg.TLSWrongKey == "" {
		t.Fatal("PG_LOCAL_CACHE_TLS_WRONG_CERT and PG_LOCAL_CACHE_TLS_WRONG_KEY are required")
	}
	runTLSFull(t, cfg)
}

func runTLSFull(t *testing.T, cfg Config) {
	t.Helper()
	if cfg.AuthToken == "" {
		t.Fatal("PG_LOCAL_CACHE_AUTH_TOKEN is required to exercise AUTH over TLS")
	}
	db := ConnectPG(t, cfg)
	clientConfig := tlsServerConfig(t, cfg)
	failureBaseline := tlsMetric(t, db, "tls_handshake_failures_total")
	handshakeBaseline := tlsMetric(t, db, "tls_handshakes_total")
	mapping := attachTLSRows(t, db)
	expectedRow := RowBytes(1, strings.Repeat("x", 3900))

	t.Run("mapping ready", func(t *testing.T) {
		client := openTLSRESP(t, cfg, clientConfig, 0)
		authTLSRESP(t, cfg, client)
		if row := WaitForMapping(t, client, CrudKey(mapping, 1)); !bytes.Equal(row, expectedRow) {
			t.Fatalf("mapping returned unexpected first row (%d bytes)", len(row))
		}
	})

	t.Run("plaintext rejected", func(t *testing.T) {
		raw := openTLSTCP(t, cfg, 0)
		if _, err := raw.Write(encodeCommand("PING")); err != nil {
			t.Fatalf("send plaintext PING: %v", err)
		}
		requireTLSPeerClosed(t, raw)
	})

	t.Run("untrusted server certificate rejected", func(t *testing.T) {
		untrusted := clientConfig.Clone()
		untrusted.RootCAs = x509.NewCertPool()
		conn := tls.Client(openTLSTCP(t, cfg, 0), untrusted)
		var unknownAuthority x509.UnknownAuthorityError
		if err := conn.Handshake(); !errors.As(err, &unknownAuthority) {
			t.Fatalf("expected server certificate to fail CA verification, got %v", err)
		}
		waitForTLSMetric(t, db, "tls_handshake_failures_total", failureBaseline, 8*time.Second)
	})

	t.Run("auth ping and MGET", func(t *testing.T) {
		client := openTLSRESP(t, cfg, clientConfig, 0)
		authTLSRESP(t, cfg, client)
		requireTLSPong(t, client)
		reply, err := client.MGet(CrudKey(mapping, 1))
		requireTLSRow(t, reply, err, 1, expectedRow)
	})

	t.Run("buffered pipeline spans TLS records", func(t *testing.T) {
		client := openTLSRESP(t, cfg, clientConfig, 0)
		authTLSRESP(t, cfg, client)
		payload := strings.Repeat("buffered", 1000)
		echo := []string{"PING", payload}
		replies, err := client.Pipeline([]string{"PING"}, echo, echo, echo)
		if err != nil {
			t.Fatalf("read buffered pipeline after %d replies: %v", len(replies), err)
		}
		if replies[0].Kind != '+' || replies[0].Str != "PONG" {
			t.Fatalf("first buffered pipeline reply = %+v, want +PONG", replies[0])
		}
		for index, reply := range replies[1:] {
			requireTLSEcho(t, reply, payload, index+1)
		}
	})

	t.Run("backpressure preserves 800 replies", func(t *testing.T) {
		checkTLSBackpressure(t, cfg, clientConfig, db, mapping)
	})

	t.Run("four pipelines of seven max-sized payloads", func(t *testing.T) {
		checkTLSLargePipelines(t, cfg, clientConfig)
	})

	t.Run("TLS 1.2 session resumes", func(t *testing.T) {
		resuming := clientConfig.Clone()
		resuming.MaxVersion = tls.VersionTLS12
		resuming.ClientSessionCache = tls.NewLRUClientSessionCache(1)

		first := openTLSRESP(t, cfg, resuming, 0)
		authTLSRESP(t, cfg, first)
		requireTLSPong(t, first)
		if err := first.Close(); err != nil {
			t.Fatalf("close first TLS 1.2 connection: %v", err)
		}

		second := openTLSRESP(t, cfg, resuming, 0)
		if state := second.conn.(*tls.Conn).ConnectionState(); state.Version != tls.VersionTLS12 || !state.DidResume {
			t.Fatalf("second connection TLS version %#x, resumed %t, want resumed TLS 1.2", state.Version, state.DidResume)
		}
		authTLSRESP(t, cfg, second)
		requireTLSPong(t, second)
	})

	t.Run("bidirectional close_notify", func(t *testing.T) {
		checkTLSCloseNotify(t, cfg, clientConfig)
	})

	t.Run("raw TCP close disconnects TLS client", func(t *testing.T) {
		client := openTLSRESP(t, cfg, clientConfig, 0)
		authTLSRESP(t, cfg, client)
		requireTLSPong(t, client)
		before := ReadCacheStats(t, db)["client_disconnect"]
		if err := client.CloseRaw(); err != nil {
			t.Fatalf("close TCP without TLS close_notify: %v", err)
		}
		waitUntil(t, fmt.Sprintf("client_disconnect to increase from %d", before), 5*time.Second, func() bool {
			return ReadCacheStats(t, db)["client_disconnect"] > before
		})
	})

	if cfg.TLSWrongCert != "" {
		t.Run("missing and wrong client certificates rejected", func(t *testing.T) {
			checkMTLSRejections(t, cfg, db, clientConfig)
		})
		t.Run("valid client certificate allows PING and MGET", func(t *testing.T) {
			client := openTLSRESP(t, cfg, clientConfig, 0)
			authTLSRESP(t, cfg, client)
			requireTLSPong(t, client)
			reply, err := client.MGet(CrudKey(mapping, 1))
			requireTLSRow(t, reply, err, 1, expectedRow)
		})
	}

	if current := tlsMetric(t, db, "tls_handshakes_total"); current <= handshakeBaseline {
		t.Fatalf("tls_handshakes_total = %d, want greater than %d", current, handshakeBaseline)
	}
}

func attachTLSRows(t *testing.T, db *pgx.Conn) string {
	t.Helper()
	tableName := "tls_" + strconv.Itoa(os.Getpid())
	table := "public." + QuoteIdent(tableName)
	role := QuoteIdent(QueryString(t, db, "SELECT current_setting('pg_local_cache.role')"))

	ExecSQL(t, db, "CREATE TABLE "+table+" (id bigint PRIMARY KEY, value text NOT NULL)")
	t.Cleanup(func() { ExecSQL(t, db, "DROP TABLE IF EXISTS "+table) })
	ExecSQL(t, db, "INSERT INTO "+table+" VALUES (1, repeat('x', 3900)), (2, repeat('y', 3900)), (3, repeat('z', 3900)), (4, repeat('w', 3900))")
	ExecSQL(t, db, "GRANT USAGE ON SCHEMA public TO "+role)
	ExecSQL(t, db, "GRANT SELECT, INSERT, UPDATE, DELETE ON "+table+" TO "+role)
	ExecSQL(t, db, "SELECT local_cache.attach_table($1::regclass, false, $2)", table, tableName)
	t.Cleanup(func() { ExecSQL(t, db, "SELECT local_cache.detach_table($1::regclass)", table) })
	return db.Config().Database + ".public." + tableName
}

func checkTLSBackpressure(t *testing.T, cfg Config, clientConfig *tls.Config, db *pgx.Conn, mapping string) {
	t.Helper()
	const metric = "output_backpressure_events_total"
	before := tlsMetric(t, db, metric)
	client := openTLSRESP(t, cfg, clientConfig, tlsReceiveBuffer)
	authTLSRESP(t, cfg, client)

	var request bytes.Buffer
	rowValues := []string{"x", "y", "z", "w"}
	expected := make([][]byte, len(rowValues))
	for i, value := range rowValues {
		expected[i] = RowBytes(int64(i+1), strings.Repeat(value, 3900))
	}
	const count = 800
	for index := range count {
		rowID := index%len(rowValues) + 1
		request.Write(encodeCommand("MGET", CrudKey(mapping, rowID)))
	}
	if request.Len() >= 65536 {
		t.Fatalf("backpressure request is %d bytes, want less than 65536", request.Len())
	}

	if err := client.SetDeadline(30 * time.Second); err != nil {
		t.Fatalf("set backpressure write deadline: %v", err)
	}
	if err := client.SendRaw(request.Bytes()); err != nil {
		t.Fatalf("send backpressure pipeline: %v", err)
	}
	// The metric must increase before the client drains any replies.
	waitForTLSMetric(t, db, metric, before, 20*time.Second)
	if err := client.SetDeadline(30 * time.Second); err != nil {
		t.Fatalf("set backpressure drain deadline: %v", err)
	}
	for index := range count {
		rowIndex := index % len(rowValues)
		reply, err := client.ReadValue()
		if err != nil {
			t.Fatalf("read backpressure reply %d of %d: %v", index+1, count, err)
		}
		requireTLSRow(t, reply, nil, rowIndex+1, expected[rowIndex])
	}
}

func checkTLSLargePipelines(t *testing.T, cfg Config, clientConfig *tls.Config) {
	t.Helper()
	client := openTLSRESP(t, cfg, clientConfig, tlsReceiveBuffer)
	authTLSRESP(t, cfg, client)
	const commandsPerRound = 7
	for round := range 4 {
		commands := make([][]string, commandsPerRound)
		for index := range commands {
			value := string(byte('A' + round*commandsPerRound + index))
			commands[index] = []string{"PING", strings.Repeat(value, 8192)}
		}
		if err := client.SetDeadline(20 * time.Second); err != nil {
			t.Fatalf("set deadline for large pipeline round %d: %v", round+1, err)
		}
		replies, err := client.Pipeline(commands...)
		if err != nil {
			t.Fatalf("large pipeline round %d after %d replies: %v", round+1, len(replies), err)
		}
		for index, reply := range replies {
			requireTLSEcho(t, reply, commands[index][1], round*commandsPerRound+index+1)
		}
	}
}

// A TCP EOF at a record boundary also looks like io.EOF to crypto/tls.
type tlsCountedReads struct {
	net.Conn
	bytesRead int
}

func (conn *tlsCountedReads) Read(data []byte) (int, error) {
	n, err := conn.Conn.Read(data)
	conn.bytesRead += n
	return n, err
}

func checkTLSCloseNotify(t *testing.T, cfg Config, clientConfig *tls.Config) {
	t.Helper()
	const recordHeaderSize = 5
	raw := &tlsCountedReads{Conn: openTLSTCP(t, cfg, 0)}
	shutdownConfig := clientConfig.Clone()
	// TLS 1.2 avoids post-handshake tickets being counted during shutdown.
	shutdownConfig.MaxVersion = tls.VersionTLS12
	conn := tls.Client(raw, shutdownConfig)
	if err := conn.Handshake(); err != nil {
		t.Fatalf("handshake before close_notify: %v", err)
	}

	before := raw.bytesRead
	if err := conn.CloseWrite(); err != nil {
		t.Fatalf("send client close_notify: %v", err)
	}
	var reply [1]byte
	n, err := conn.Read(reply[:])
	if n != 0 || !errors.Is(err, io.EOF) || raw.bytesRead-before <= recordHeaderSize {
		t.Fatalf("expected server close_notify, got %d plaintext bytes, %d wire bytes, error %v",
			n, raw.bytesRead-before, err)
	}
}

func checkMTLSRejections(t *testing.T, cfg Config, db *pgx.Conn, clientConfig *tls.Config) {
	t.Helper()
	missing := clientConfig.Clone()
	missing.Certificates = nil
	t.Run("missing", func(t *testing.T) {
		before := tlsMetric(t, db, "tls_handshake_failures_total")
		requireTLSRejection(t, cfg, missing)
		waitForTLSMetric(t, db, "tls_handshake_failures_total", before, 8*time.Second)
	})

	wrong := clientConfig.Clone()
	wrong.Certificates = nil
	cert, err := tls.LoadX509KeyPair(cfg.TLSWrongCert, cfg.TLSWrongKey)
	if err != nil {
		t.Fatalf("load wrong TLS client certificate fixture: %v", err)
	}
	// Present the wrong certificate even if the client's certificate selection
	// would skip it based on the server's certificate request.
	wrong.GetClientCertificate = func(*tls.CertificateRequestInfo) (*tls.Certificate, error) {
		return &cert, nil
	}
	t.Run("wrong", func(t *testing.T) {
		before := tlsMetric(t, db, "tls_handshake_failures_total")
		requireTLSRejection(t, cfg, wrong)
		waitForTLSMetric(t, db, "tls_handshake_failures_total", before, 8*time.Second)
	})
}

func tlsClientHello(t *testing.T, clientConfig *tls.Config) []byte {
	t.Helper()
	client, recorder := net.Pipe()
	defer recorder.Close()
	if err := recorder.SetReadDeadline(time.Now().Add(5 * time.Second)); err != nil {
		client.Close()
		t.Fatalf("set deadline for capturing ClientHello: %v", err)
	}
	done := make(chan struct{})
	go func() {
		defer close(done)
		_ = tls.Client(client, clientConfig).Handshake()
	}()
	defer func() {
		client.Close()
		<-done
	}()

	const headerSize = 5
	var header [headerSize]byte
	if _, err := io.ReadFull(recorder, header[:]); err != nil {
		t.Fatalf("capture ClientHello header: %v", err)
	}
	recordLen := int(binary.BigEndian.Uint16(header[3:]))
	record := make([]byte, headerSize+recordLen)
	copy(record, header[:])
	if _, err := io.ReadFull(recorder, record[headerSize:]); err != nil {
		t.Fatalf("capture ClientHello body: %v", err)
	}
	return record
}

func trickleUntilTLSDisconnect(t *testing.T, conn net.Conn, data []byte, timeout time.Duration) {
	t.Helper()
	deadline := time.Now().Add(timeout)
	if err := conn.SetWriteDeadline(deadline); err != nil {
		t.Fatalf("set trickle write deadline: %v", err)
	}
	for _, value := range data {
		if time.Now().After(deadline) {
			break
		}
		if _, err := conn.Write([]byte{value}); err != nil {
			if tlsPeerClosed(err) {
				return
			}
			t.Fatalf("write trickle byte: %v", err)
		}
		nextRead := time.Now().Add(350 * time.Millisecond)
		if deadline.Before(nextRead) {
			nextRead = deadline
		}
		if err := conn.SetReadDeadline(nextRead); err != nil {
			t.Fatalf("set trickle read deadline: %v", err)
		}
		var reply [1]byte
		n, err := conn.Read(reply[:])
		if n > 0 {
			t.Fatalf("trickling peer returned unexpected data %q", reply[:n])
		}
		if tlsPeerClosed(err) {
			return
		}
		if !errors.Is(err, os.ErrDeadlineExceeded) {
			t.Fatalf("read from trickling peer: %v", err)
		}
	}
	t.Fatalf("trickling peer stayed connected for %v", timeout)
}

func tlsServerConfig(t *testing.T, cfg Config) *tls.Config {
	t.Helper()
	if cfg.TLSCA == "" {
		t.Fatal("PG_LOCAL_CACHE_TLS_CA is required")
	}
	pem, err := os.ReadFile(cfg.TLSCA)
	if err != nil {
		t.Fatalf("read TLS CA fixture: %v", err)
	}
	roots := x509.NewCertPool()
	if !roots.AppendCertsFromPEM(pem) {
		t.Fatalf("no certificates in TLS CA fixture %s", cfg.TLSCA)
	}
	clientConfig := &tls.Config{RootCAs: roots, MinVersion: tls.VersionTLS12, ServerName: "127.0.0.1"}
	if cfg.TLSCert != "" || cfg.TLSKey != "" {
		cert, err := tls.LoadX509KeyPair(cfg.TLSCert, cfg.TLSKey)
		if err != nil {
			t.Fatalf("load TLS client certificate fixture: %v", err)
		}
		clientConfig.Certificates = []tls.Certificate{cert}
	}
	return clientConfig
}

func openTLSTCP(t *testing.T, cfg Config, receiveBuffer int) *net.TCPConn {
	t.Helper()
	address := net.JoinHostPort(cfg.RESPHost, strconv.Itoa(cfg.RESPPort))
	dialer := net.Dialer{Timeout: 5 * time.Second}
	if receiveBuffer != 0 {
		dialer.Control = func(_, _ string, socket syscall.RawConn) error {
			var setErr error
			err := socket.Control(func(fd uintptr) {
				setErr = syscall.SetsockoptInt(int(fd), syscall.SOL_SOCKET, syscall.SO_RCVBUF, receiveBuffer)
			})
			return errors.Join(err, setErr)
		}
	}
	conn, err := dialer.DialContext(context.Background(), "tcp", address)
	if err != nil {
		t.Fatalf("dial RESP TCP at %s: %v", address, err)
	}
	t.Cleanup(func() { conn.Close() })
	if err := conn.SetDeadline(time.Now().Add(5 * time.Second)); err != nil {
		t.Fatalf("set TCP deadline: %v", err)
	}
	return conn.(*net.TCPConn)
}

func openTLSRESP(t *testing.T, cfg Config, clientConfig *tls.Config, receiveBuffer int) *RespConn {
	t.Helper()
	raw := openTLSTCP(t, cfg, receiveBuffer)
	conn := tls.Client(raw, clientConfig)
	if err := conn.Handshake(); err != nil {
		t.Fatalf("handshake with RESP TLS listener: %v", err)
	}
	t.Cleanup(func() { conn.Close() })
	return &RespConn{conn: conn, raw: raw, reader: bufio.NewReaderSize(conn, 64<<10)}
}

func authTLSRESP(t *testing.T, cfg Config, client *RespConn) {
	t.Helper()
	if err := client.Auth(cfg.AuthToken); err != nil {
		t.Fatalf("AUTH over TLS: %v", err)
	}
}

func requireTLSRejection(t *testing.T, cfg Config, clientConfig *tls.Config) {
	t.Helper()
	conn := tls.Client(openTLSTCP(t, cfg, 0), clientConfig)
	err := conn.Handshake()
	if err == nil {
		// In TLS 1.3 the certificate rejection can arrive after Handshake returns.
		_, err = conn.Write(encodeCommand("PING"))
		if err == nil {
			var reply [1]byte
			n, readErr := conn.Read(reply[:])
			if n != 0 {
				t.Fatalf("rejected TLS client received application data %q", reply[:n])
			}
			err = readErr
		}
	}

	var opErr *net.OpError
	if !tlsPeerClosed(err) && !(errors.As(err, &opErr) && opErr.Op == "remote error") {
		t.Fatalf("expected TLS rejection from server, got %v", err)
	}
}

func requireTLSPeerClosed(t *testing.T, conn net.Conn) {
	t.Helper()
	var reply [1]byte
	n, err := conn.Read(reply[:])
	if n != 0 || !tlsPeerClosed(err) {
		t.Fatalf("expected peer to close without sending data, got %q and error %v", reply[:n], err)
	}
}

func tlsPeerClosed(err error) bool {
	return errors.Is(err, io.EOF) || errors.Is(err, syscall.ECONNRESET) || errors.Is(err, syscall.EPIPE)
}

func requireTLSPong(t *testing.T, client *RespConn) {
	t.Helper()
	reply, err := client.Ping()
	if err != nil || reply.Kind != '+' || reply.Str != "PONG" {
		t.Fatalf("TLS PING: reply %+v, error %v, want +PONG", reply, err)
	}
}

func requireTLSEcho(t *testing.T, reply RespValue, payload string, index int) {
	t.Helper()
	if got := RequireBulk(t, reply); string(got) != payload {
		t.Fatalf("TLS echo reply %d differs from its %d-byte payload (received %d bytes)", index, len(payload), len(got))
	}
}

func requireTLSRow(t *testing.T, reply RespValue, err error, rowID int, expected []byte) {
	t.Helper()
	if err != nil || reply.Kind != '*' || reply.IsNull || len(reply.Array) != 1 {
		t.Fatalf("TLS MGET row %d: kind %q, null %t, %d items, error %v", rowID, reply.Kind, reply.IsNull, len(reply.Array), err)
	}
	if got := RequireBulk(t, reply.Array[0]); !bytes.Equal(got, expected) {
		t.Fatalf("TLS MGET row %d differs from its %d-byte expected value (received %d bytes)", rowID, len(expected), len(got))
	}
}

func tlsMetric(t *testing.T, db *pgx.Conn, name string) int64 {
	t.Helper()
	return QueryInt64(t, db, "SELECT "+QuoteIdent(name)+" FROM local_cache.metrics()")
}

func waitForTLSMetric(t *testing.T, db *pgx.Conn, name string, before int64, timeout time.Duration) {
	t.Helper()
	waitUntil(t, fmt.Sprintf("%s to increase from %d", name, before), timeout, func() bool {
		return tlsMetric(t, db, name) > before
	})
}
