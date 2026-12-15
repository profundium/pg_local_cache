package integration

import (
	"bytes"
	"context"
	"crypto/tls"
	"crypto/x509"
	"encoding/json"
	"errors"
	"fmt"
	"net"
	"os"
	"strconv"
	"strings"
	"testing"
	"time"

	"github.com/jackc/pgx/v5"
)

type Config struct {
	PGHost, PGDatabase, PGUser, PGPassword             string
	PGPort                                             int
	RESPHost                                           string
	RESPPort                                           int
	AuthToken                                          string
	TLSCA, TLSCert, TLSKey                             string
	TLSWrongCert, TLSWrongKey                          string
	TLSServerCert, TLSServerKey                        string
	TestRole                                           string
	TestAppRole, TestAppPassword, TestAppHost          string
	TestWriterRole, TestWriterPassword, TestWriterHost string
	TestHooksRequired                                  bool
}

func ConfigFromEnv() Config {
	return Config{
		PGHost:             envOr("PGHOST", "127.0.0.1"),
		PGPort:             envPort("PGPORT", "5432"),
		PGDatabase:         envOr("PGDATABASE", "postgres"),
		PGUser:             os.Getenv("PGUSER"),
		PGPassword:         os.Getenv("PGPASSWORD"),
		RESPHost:           envOr("PG_LOCAL_CACHE_RESP_HOST", "127.0.0.1"),
		RESPPort:           envPort("PG_LOCAL_CACHE_RESP_PORT", "6380"),
		AuthToken:          os.Getenv("PG_LOCAL_CACHE_AUTH_TOKEN"),
		TLSCA:              os.Getenv("PG_LOCAL_CACHE_TLS_CA"),
		TLSCert:            os.Getenv("PG_LOCAL_CACHE_TLS_CERT"),
		TLSKey:             os.Getenv("PG_LOCAL_CACHE_TLS_KEY"),
		TLSWrongCert:       os.Getenv("PG_LOCAL_CACHE_TLS_WRONG_CERT"),
		TLSWrongKey:        os.Getenv("PG_LOCAL_CACHE_TLS_WRONG_KEY"),
		TLSServerCert:      os.Getenv("PG_LOCAL_CACHE_TLS_SERVER_CERT"),
		TLSServerKey:       os.Getenv("PG_LOCAL_CACHE_TLS_SERVER_KEY"),
		TestRole:           os.Getenv("PG_LOCAL_CACHE_TEST_ROLE"),
		TestAppRole:        os.Getenv("PG_LOCAL_CACHE_TEST_APP_ROLE"),
		TestAppPassword:    os.Getenv("PG_LOCAL_CACHE_TEST_APP_PASSWORD"),
		TestAppHost:        envOr("PG_LOCAL_CACHE_TEST_APP_HOST", "127.0.0.1"),
		TestWriterRole:     os.Getenv("PG_LOCAL_CACHE_TEST_WRITER_ROLE"),
		TestWriterPassword: os.Getenv("PG_LOCAL_CACHE_TEST_WRITER_PASSWORD"),
		TestWriterHost:     envOr("PG_LOCAL_CACHE_TEST_WRITER_HOST", "127.0.0.1"),
		TestHooksRequired:  os.Getenv("PGLC_TEST_HOOKS_REQUIRED") == "1",
	}
}

func envOr(name, fallback string) string {
	if value := os.Getenv(name); value != "" {
		return value
	}
	return fallback
}

func envPort(name, fallback string) int {
	value := envOr(name, fallback)
	port, err := strconv.ParseUint(value, 10, 16)
	if err != nil || port == 0 {
		panic(fmt.Sprintf("%s must be a port number, got %q", name, value))
	}
	return int(port)
}

func ConnectPG(t testing.TB, config Config) *pgx.Conn {
	t.Helper()
	params := []string{
		"host=" + pgConnValue(config.PGHost),
		"port=" + strconv.Itoa(config.PGPort),
		"dbname=" + pgConnValue(config.PGDatabase),
	}
	if config.PGUser != "" {
		params = append(params, "user="+pgConnValue(config.PGUser))
	}
	if config.PGPassword != "" {
		params = append(params, "password="+pgConnValue(config.PGPassword))
	}
	cfg, err := pgx.ParseConfig(strings.Join(params, " "))
	if err != nil {
		t.Fatalf("parse PostgreSQL configuration: %v", errors.Unwrap(err))
	}
	cfg.DefaultQueryExecMode = pgx.QueryExecModeSimpleProtocol
	ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
	defer cancel()
	conn, err := pgx.ConnectConfig(ctx, cfg)
	if err != nil {
		t.Fatalf("connect to PostgreSQL: %v", err)
	}
	t.Cleanup(func() {
		ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
		defer cancel()
		if err := conn.Close(ctx); err != nil {
			t.Errorf("close PostgreSQL connection: %v", err)
		}
	})
	return conn
}

func pgConnValue(value string) string {
	return "'" + strings.NewReplacer("\\", "\\\\", "'", "\\'").Replace(value) + "'"
}

// NewConcurrentPGConn gives a locker or writer its own connection.
func NewConcurrentPGConn(t testing.TB, cfg Config) *pgx.Conn {
	t.Helper()
	return ConnectPG(t, cfg)
}

func ExecSQL(t testing.TB, conn *pgx.Conn, statement string, args ...any) {
	t.Helper()
	ctx, cancel := context.WithTimeout(context.Background(), 30*time.Second)
	defer cancel()
	if _, err := conn.Exec(ctx, statement, args...); err != nil {
		t.Fatalf("execute SQL: %v\n%s", err, statement)
	}
}

func ExecMultiSQL(t testing.TB, conn *pgx.Conn, script string) {
	t.Helper()
	ExecSQL(t, conn, script)
}

func QueryString(t testing.TB, conn *pgx.Conn, query string, args ...any) string {
	t.Helper()
	ctx, cancel := context.WithTimeout(context.Background(), 30*time.Second)
	defer cancel()
	var value string
	if err := conn.QueryRow(ctx, query, args...).Scan(&value); err != nil {
		t.Fatalf("query string: %v\n%s", err, query)
	}
	return value
}

func QueryInt64(t testing.TB, conn *pgx.Conn, query string, args ...any) int64 {
	t.Helper()
	ctx, cancel := context.WithTimeout(context.Background(), 30*time.Second)
	defer cancel()
	var value int64
	if err := conn.QueryRow(ctx, query, args...).Scan(&value); err != nil {
		t.Fatalf("query integer: %v\n%s", err, query)
	}
	return value
}

func GUCStr(t testing.TB, conn *pgx.Conn, name string) string {
	t.Helper()
	return QueryString(t, conn, "SELECT setting FROM pg_catalog.pg_settings WHERE name = $1", name)
}

func GUCInt(t testing.TB, conn *pgx.Conn, name string) int64 {
	t.Helper()
	setting := GUCStr(t, conn, name)
	value, err := strconv.ParseInt(setting, 10, 64)
	if err != nil {
		t.Fatalf("parse %s = %q as an integer: %v", name, setting, err)
	}
	return value
}

func HasTestHooks(t testing.TB, conn *pgx.Conn) bool {
	t.Helper()
	return QueryInt64(t, conn, "SELECT count(*) FROM pg_catalog.pg_settings WHERE name = 'pg_local_cache.test_dirty_marker_limit'") == 1
}

func RequireTestHooks(t testing.TB, conn *pgx.Conn, cfg Config) {
	t.Helper()
	if HasTestHooks(t, conn) {
		return
	}
	if cfg.TestHooksRequired {
		t.Fatal("extension was built without test hooks")
	}
	t.Skip("extension was built without test hooks")
}

func QuoteIdent(value string) string { return pgx.Identifier{value}.Sanitize() }

func QuoteLiteral(value string) string {
	return "E'" + strings.NewReplacer("\\", "\\\\", "'", "''").Replace(value) + "'"
}

// CrudKey takes a fully qualified mapping and either a single id or the JSON
// fields of a composite key. Single ids use the string form of a bigint.
func CrudKey(mapping string, key any) string {
	fields, ok := key.(map[string]any)
	if !ok {
		fields = map[string]any{"id": fmt.Sprint(key)}
	}
	return "CRUD:" + mapping + ":" + string(marshalJSON(fields))
}

func RowBytes(id int64, value string) []byte {
	row := struct {
		ID    int64  `json:"id"`
		Value string `json:"value"`
	}{id, value}
	return marshalJSON(row)
}

func marshalJSON(value any) []byte {
	var buf bytes.Buffer
	encoder := json.NewEncoder(&buf)
	encoder.SetEscapeHTML(false)
	if err := encoder.Encode(value); err != nil {
		panic(err)
	}
	return bytes.TrimSuffix(buf.Bytes(), []byte("\n"))
}

func RequireBulk(t testing.TB, value RespValue) []byte {
	t.Helper()
	if value.Kind != '$' || value.IsNull {
		t.Fatalf("expected a non-null RESP bulk string, got %+v", value)
	}
	return value.Bytes
}

func WaitForMapping(t testing.TB, client *RespConn, key string) []byte {
	t.Helper()
	deadline := time.Now().Add(10 * time.Second)
	for {
		reply, err := client.MGet(key)
		if err == nil {
			if reply.Kind != '*' || len(reply.Array) != 1 {
				t.Fatalf("MGET mapping probe returned %+v", reply)
			}
			return RequireBulk(t, reply.Array[0])
		}
		var replyErr *RespError
		if !errors.As(err, &replyErr) || !strings.Contains(replyErr.Msg, "unknown table mapping") || time.Now().After(deadline) {
			t.Fatalf("wait for mapping %q: %v", key, err)
		}
		time.Sleep(20 * time.Millisecond)
	}
}

func ReadCacheStats(t testing.TB, conn *pgx.Conn) map[string]int64 {
	t.Helper()
	return decodeCounters(t, QueryString(t, conn, "SELECT local_cache.stats()::text"))
}

func ReadHealth(t testing.TB, conn *pgx.Conn) map[string]any {
	t.Helper()
	var health map[string]any
	if err := json.Unmarshal([]byte(QueryString(t, conn, "SELECT local_cache.health()::text")), &health); err != nil {
		t.Fatalf("decode cache health: %v", err)
	}
	return health
}

func decodeCounters(t testing.TB, payload string) map[string]int64 {
	t.Helper()
	var counters map[string]int64
	if err := json.Unmarshal([]byte(payload), &counters); err != nil || counters == nil {
		t.Fatalf("decode cache counters: %v", err)
	}
	return counters
}

func readRESPStats(t testing.TB, client *RespConn) map[string]int64 {
	t.Helper()
	reply, err := client.Do("STAT")
	if err != nil {
		t.Fatalf("RESP STAT: %v", err)
	}
	return decodeCounters(t, string(RequireBulk(t, reply)))
}

func OpenRESP(t testing.TB, cfg Config) *RespConn {
	t.Helper()
	return openRESPWithReadBuffer(t, cfg, 0)
}

func openRESPWithReadBuffer(t testing.TB, cfg Config, readBufferBytes int) *RespConn {
	t.Helper()
	client, err := dialRESPConfigWithReadBuffer(cfg, readBufferBytes)
	if err != nil {
		t.Fatalf("connect to RESP: %v", err)
	}
	t.Cleanup(func() { client.Close() })
	if cfg.AuthToken != "" {
		if err := client.Auth(cfg.AuthToken); err != nil {
			t.Fatalf("authenticate RESP connection: %v", err)
		}
	}
	return client
}

func dialRESPConfig(cfg Config) (*RespConn, error) {
	return dialRESPConfigWithReadBuffer(cfg, 0)
}

func dialRESPConfigWithReadBuffer(cfg Config, readBufferBytes int) (*RespConn, error) {
	address := net.JoinHostPort(cfg.RESPHost, strconv.Itoa(cfg.RESPPort))
	if cfg.TLSCA == "" {
		return DialRESPWithReadBuffer(address, readBufferBytes)
	}
	pem, err := os.ReadFile(cfg.TLSCA)
	if err != nil {
		return nil, err
	}
	roots := x509.NewCertPool()
	if !roots.AppendCertsFromPEM(pem) {
		return nil, fmt.Errorf("no certificates in %s", cfg.TLSCA)
	}
	tlsConfig := &tls.Config{RootCAs: roots, MinVersion: tls.VersionTLS12}
	if cfg.TLSCert != "" || cfg.TLSKey != "" {
		cert, err := tls.LoadX509KeyPair(cfg.TLSCert, cfg.TLSKey)
		if err != nil {
			return nil, err
		}
		tlsConfig.Certificates = []tls.Certificate{cert}
	}
	return DialTLSWithReadBuffer(address, tlsConfig, readBufferBytes)
}

func waitUntil(t testing.TB, description string, timeout time.Duration, condition func() bool) {
	t.Helper()
	deadline := time.Now().Add(timeout)
	for {
		if condition() {
			return
		}
		if time.Now().After(deadline) {
			t.Fatalf("timed out waiting for %s", description)
		}
		time.Sleep(25 * time.Millisecond)
	}
}
