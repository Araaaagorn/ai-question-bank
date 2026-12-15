#!/usr/bin/env bash
set -euo pipefail
tmp=$(mktemp -d)
trap 'rm -f "$tmp/audit.db" "$tmp/audit.db-wal" "$tmp/audit.db-shm"; rmdir "$tmp"' EXIT
"$AQB_TEST_BIN_DIR/audit_unit" "$tmp/audit.db"
