# Security

## Reporting a vulnerability

Please use GitHub's private vulnerability reporting (the repository's Security tab, "Report a
vulnerability") rather than a public issue.

## What is exposed to untrusted input

- **Exchange websockets.** The recorder parses venue JSON with simdjson. A malformed or
  out-of-order message is rejected or triggers a resync (reconnect plus a fresh snapshot); it is
  never applied to the book. See `docs/feeds.md`.
- **Files.** Segment files (`.seg`, `.seg.zst`) and columnar files (`.tvc`) may come from
  elsewhere. Their readers check lengths, CRC32C checksums and structure, and return errors
  (`std::expected`) instead of throwing. They are fuzzed with libFuzzer under ASan and UBSan
  (`fuzz/`; CI runs every target on each push): the event codec, the segment reader, the
  `.tvc` reader (footer, chunks, snapshot chain, `book_at`) and the int column decoder.
- **The MCP server** (`apps/tv-mcp`) is read-only over a directory of `.tvc` files and speaks
  stdio only. It opens no network port.

## Secrets and infrastructure

- OCI credentials live in `~/.oci/config` on the operator's machine and are never committed.
  Terraform names only the profile (`oci_profile`, default `DEFAULT`) and reads the operator's
  SSH *public* key from `ssh_public_key_path` (`infra/terraform/variables.tf`).
- `infra/terraform/terraform.tfvars`, Terraform state and `infra/vm/monitoring/.env` are
  gitignored. The committed `terraform.tfvars.example` holds placeholders only:
  `ocid1.tenancy.oc1..xxxx` and the documentation address `203.0.113.7/32` (RFC 5737).
- The VM exposes SSH only, from one CIDR. Grafana, Prometheus and the recorder's metrics bind
  to 127.0.0.1 (`docs/decisions.md`, "OCI deployment layout").
- CI scans the full git history with gitleaks on every push (`.gitleaks.toml`). On top of the
  default rules it flags real OCI OCIDs (a 60-character hash) and public IPv4 addresses.
  Loopback, private and documentation ranges are allowed.

## Audit before going public (2026-12-23)

All 72 commits were scanned (`git log -p --all`):

- gitleaks 8.30.1, default rules plus `.gitleaks.toml`: no findings.
- Pattern search for private keys, cloud and GitHub tokens, SSH keys, API-key fingerprints,
  OCIDs and IPv4 addresses. The only OCIDs and IPs found are the placeholders above, private
  VCN ranges (`10.0.0.0/16`, `10.0.0.0/24`), `0.0.0.0/0` in security-list rules, and
  `127.0.0.1`.
- No `terraform.tfvars`, state file, `.env`, key or certificate has ever been committed. The
  committed files contain no absolute home-directory paths.
