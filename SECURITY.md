# Security Policy

## Supported versions

Security fixes target the active **`3.1.x`** release series.

## Reporting a vulnerability

Report issues privately via [GitHub Security Advisories](https://github.com/profundium/pg_local_cache/security/advisories/new) or email **maxbronnikov10 <bronnikovmr@gmail.com>** with the extension version, PostgreSQL version, impact, and a minimal reproducer. Do not include production secrets or customer data.

## Scope

Reports are in scope when they cause data exposure or corruption, bypass RESP authentication or TLS/mTLS validation, escape role boundaries, or trigger crashes or resource exhaustion in the RESP2 listener, SQL functions, shared memory, or packaging scripts.

## Response and disclosure

We aim to acknowledge reports within 3 business days, provide initial triage within 10 business days, and coordinate public disclosure within 90 days of confirmation.
