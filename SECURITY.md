# Security Policy

## Supported versions

Security fixes target the active **`3.1.x`** release series. Upgrade to the latest `3.1.x` patch release before reporting an issue as unresolved.

## Reporting a vulnerability

Use [GitHub private vulnerability reporting](https://github.com/profundium/pg_local_cache/security/advisories/new) or email **maxbronnikov10 <bronnikovmr@gmail.com>**. Include the extension version, PostgreSQL major version, impact summary, and a minimal reproducer when possible. Do not send production secrets or customer data.

## Scope and response

Reports are in scope when they expose or corrupt data, bypass authentication or role boundaries, cause server crashes or resource exhaustion, or allow unintended execution through the RESP2 listener, SQL functions, shared-memory arena, or packaging scripts.

RESP TLS and mTLS issues (certificate validation bypasses, unintended non-loopback plaintext access, or permissive private-key file permission checks) are also in scope. RESP TLS uses `pg_local_cache.tls_*` settings, separate from PostgreSQL's `ssl_*` configuration.

The RESP parser runs continuously under ClusterFuzzLite with AddressSanitizer and UndefinedBehaviorSanitizer on pull requests, alongside PostgreSQL integration stress tests covering concurrent committed/rolled-back writes, kill-switch toggles, malformed RESP frames, and TLS/mTLS listeners.

We aim to acknowledge reports within 3 business days and provide an initial triage within 10 business days. Confirmed active exploitation is prioritized.

## Disclosure

We coordinate disclosure with reporters and target a 90-day disclosure window from confirmation, publishing fixes and advisories together when practical.
