package main

import (
	"crypto/rand"
	"crypto/rsa"
	"crypto/x509"
	"crypto/x509/pkix"
	"encoding/pem"
	"fmt"
	"maps"
	"math/big"
	"net"
	"os"
	"path/filepath"
	"time"
)

func (c *ciRun) tlsPhases() error {
	dir := filepath.Join(c.clusterData, "tls")
	if err := makeTLSCertificates(dir); err != nil {
		return err
	}
	if err := c.command("", nil, "chown", "-R", "postgres:postgres", dir); err != nil {
		return err
	}

	settings := maps.Clone(c.settings)
	delete(settings, "pg_local_cache.statement_timeout_ms")
	delete(settings, "pg_local_cache.singleflight_wait_ms")
	delete(settings, "max_prepared_transactions")
	settings["pg_local_cache.port"] = "6391"
	settings["pg_local_cache.idle_timeout_ms"] = "1000"
	settings["pg_local_cache.tls"] = "on"
	settings["pg_local_cache.tls_cert_file"] = "'tls/server.crt'"
	settings["pg_local_cache.tls_key_file"] = "'tls/server.key'"

	env := []string{
		"PG_LOCAL_CACHE_RESP_PORT=6391",
		"PG_LOCAL_CACHE_TLS_CA=" + filepath.Join(dir, "ca.crt"),
		"PG_LOCAL_CACHE_TLS_SERVER_CERT=" + filepath.Join(dir, "server.crt"),
		"PG_LOCAL_CACHE_TLS_SERVER_KEY=" + filepath.Join(dir, "server.key"),
	}
	fmt.Println("==> Phase 6a: TLS handshake timeout")
	if err := c.restartWith(settings); err != nil {
		return err
	}
	if err := c.tests("^TestTLSHandshakeTimeout$", env...); err != nil {
		return err
	}

	fmt.Println("==> Phase 6b: TLS, pipeline, and stress")
	settings["pg_local_cache.idle_timeout_ms"] = "60000"
	if err := c.restartWith(settings); err != nil {
		return err
	}
	if err := c.tests("^TestTLSFull$", env...); err != nil {
		return err
	}
	if err := c.tests("^TestPipeline$", env...); err != nil {
		return err
	}
	if err := c.tests("^TestStress$", append(env, "PGLC_STRESS_SECONDS=10")...); err != nil {
		return err
	}

	fmt.Println("==> Phase 6c: TLS protocol floor")
	settings["pg_local_cache.tls_min_protocol_version"] = "'TLSv1.3'"
	if err := c.restartWith(settings); err != nil {
		return err
	}
	if err := c.tests("^TestTLSProtocolFloor$", env...); err != nil {
		return err
	}

	fmt.Println("==> Phase 6d: TLS on a non-loopback bind address")
	delete(settings, "pg_local_cache.tls_min_protocol_version")
	delete(settings, "pg_local_cache.lock_timeout_ms")
	settings["pg_local_cache.bind_address"] = "'0.0.0.0'"
	if err := c.restartWith(settings); err != nil {
		return err
	}
	if err := c.tests("^TestTLSBindHealth$", env...); err != nil {
		return err
	}

	fmt.Println("==> Phase 6e: mutual TLS")
	settings["pg_local_cache.bind_address"] = "'127.0.0.1'"
	settings["pg_local_cache.tls_ca_file"] = "'tls/ca.crt'"
	if err := c.restartWith(settings); err != nil {
		return err
	}
	env = append(env,
		"PG_LOCAL_CACHE_TLS_CERT="+filepath.Join(dir, "client.crt"),
		"PG_LOCAL_CACHE_TLS_KEY="+filepath.Join(dir, "client.key"),
		"PG_LOCAL_CACHE_TLS_WRONG_CERT="+filepath.Join(dir, "wrong.crt"),
		"PG_LOCAL_CACHE_TLS_WRONG_KEY="+filepath.Join(dir, "wrong.key"),
	)
	return c.tests("^TestMTLS$", env...)
}

func makeTLSCertificates(dir string) error {
	if err := os.Mkdir(dir, 0700); err != nil {
		return err
	}

	now := time.Now()
	certificate := func(serial int64, name string) x509.Certificate {
		return x509.Certificate{
			SerialNumber:          big.NewInt(serial),
			Subject:               pkix.Name{CommonName: name},
			NotBefore:             now.Add(-time.Minute),
			NotAfter:              now.Add(48 * time.Hour),
			BasicConstraintsValid: true,
		}
	}
	ca := certificate(1, "pg_local_cache test CA")
	ca.IsCA = true
	ca.KeyUsage = x509.KeyUsageCertSign | x509.KeyUsageCRLSign
	caKey, err := rsa.GenerateKey(rand.Reader, 2048)
	if err != nil {
		return err
	}
	caDER, err := x509.CreateCertificate(rand.Reader, &ca, &ca, &caKey.PublicKey, caKey)
	if err != nil {
		return err
	}
	if err := writeTLSFile(filepath.Join(dir, "ca.crt"), "CERTIFICATE", caDER, 0644); err != nil {
		return err
	}

	wrongCA := ca
	wrongCA.Subject.CommonName = "pg_local_cache untrusted CA"
	wrongCAKey, err := rsa.GenerateKey(rand.Reader, 2048)
	if err != nil {
		return err
	}

	server := certificate(2, "127.0.0.1")
	server.KeyUsage = x509.KeyUsageDigitalSignature | x509.KeyUsageKeyEncipherment
	server.ExtKeyUsage = []x509.ExtKeyUsage{x509.ExtKeyUsageServerAuth}
	server.IPAddresses = []net.IP{net.ParseIP("127.0.0.1")}
	client := certificate(3, "client")
	client.KeyUsage = x509.KeyUsageDigitalSignature
	client.ExtKeyUsage = []x509.ExtKeyUsage{x509.ExtKeyUsageClientAuth}
	wrong := certificate(4, "wrong")
	wrong.KeyUsage = client.KeyUsage
	wrong.ExtKeyUsage = client.ExtKeyUsage

	for _, leaf := range []struct {
		name         string
		cert, issuer *x509.Certificate
		issuerKey    *rsa.PrivateKey
	}{
		{"server", &server, &ca, caKey},
		{"client", &client, &ca, caKey},
		{"wrong", &wrong, &wrongCA, wrongCAKey},
	} {
		key, err := rsa.GenerateKey(rand.Reader, 2048)
		if err != nil {
			return fmt.Errorf("generate %s key: %w", leaf.name, err)
		}
		der, err := x509.CreateCertificate(rand.Reader, leaf.cert, leaf.issuer, &key.PublicKey, leaf.issuerKey)
		if err != nil {
			return fmt.Errorf("sign %s certificate: %w", leaf.name, err)
		}
		if err := writeTLSFile(filepath.Join(dir, leaf.name+".crt"), "CERTIFICATE", der, 0644); err != nil {
			return err
		}
		keyDER := x509.MarshalPKCS1PrivateKey(key)
		if err := writeTLSFile(filepath.Join(dir, leaf.name+".key"), "RSA PRIVATE KEY", keyDER, 0600); err != nil {
			return err
		}
	}
	return nil
}

func writeTLSFile(path, kind string, der []byte, mode os.FileMode) error {
	return os.WriteFile(path, pem.EncodeToMemory(&pem.Block{Type: kind, Bytes: der}), mode)
}
