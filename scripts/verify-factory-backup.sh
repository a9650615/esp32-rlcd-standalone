#!/usr/bin/env bash
# Verify a private full-flash backup before it is relied on for a restore.
#
# There is no default backup and no built-in expected hash: a backup's
# SHA-256 is a property of one board's dump (it contains NVS), so the
# expected value must come from its source - the manifest written when
# the dump was taken, or a hash the caller supplies explicitly. Computing
# the file's current hash and merely printing it is not verification.
#
# Usage:
#   ./scripts/verify-factory-backup.sh <backup.bin> --manifest <dump.bin.json>
#   ./scripts/verify-factory-backup.sh <backup.bin> --sha256 <64-hex>
#   RLCD_FACTORY_BACKUP_SHA256=<64-hex> ./scripts/verify-factory-backup.sh <backup.bin>
#   RLCD_FACTORY_BACKUP=<backup.bin> RLCD_FACTORY_BACKUP_MANIFEST=<dump.bin.json> \
#     ./scripts/verify-factory-backup.sh
#
# The manifest is the JSON written by backup_factory_flash.py: it supplies
# "sha256" and, when present, "flash_size" (or "size"). Without a manifest
# the expected length is this board's 16 MiB flash (16777216 bytes), the
# supported hardware's full-flash size. Any disagreement between sources
# fails closed.
set -euo pipefail

usage() {
  cat >&2 <<'EOF'
usage: verify-factory-backup.sh <backup.bin> (--manifest <file.json> | --sha256 <hex>)
       RLCD_FACTORY_BACKUP=<backup.bin> RLCD_FACTORY_BACKUP_SHA256=<hex> verify-factory-backup.sh
EOF
}

fail() {
  printf 'error: %s\n' "$*" >&2
  exit 1
}

backup="${RLCD_FACTORY_BACKUP:-}"
manifest="${RLCD_FACTORY_BACKUP_MANIFEST:-}"
expected_sha256="${RLCD_FACTORY_BACKUP_SHA256:-}"
expected_bytes=""

while [[ $# -gt 0 ]]; do
  case "$1" in
    --manifest)
      [[ $# -ge 2 && -n "$2" ]] || { fail "--manifest needs a value"; }
      manifest="$2"
      shift 2
      ;;
    --sha256)
      [[ $# -ge 2 && -n "$2" ]] || { fail "--sha256 needs a value"; }
      expected_sha256="$2"
      shift 2
      ;;
    --expected-bytes)
      [[ $# -ge 2 && -n "$2" ]] || { fail "--expected-bytes needs a value"; }
      expected_bytes="$2"
      shift 2
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    -*)
      printf 'error: unknown argument: %s\n' "$1" >&2
      usage
      exit 1
      ;;
    *)
      [[ -z "$backup" ]] || { printf 'error: backup given twice: %s and %s\n' "$backup" "$1" >&2; exit 1; }
      backup="$1"
      shift
      ;;
  esac
done

[[ -n "$backup" ]] || { usage; fail "no backup file named; pass its path or set RLCD_FACTORY_BACKUP"; }
[[ -f "$backup" ]] || fail "factory backup missing: $backup"

manifest_sha256=""
manifest_bytes=""
if [[ -n "$manifest" ]]; then
  [[ -f "$manifest" ]] || fail "manifest missing: $manifest"
  command -v python3 >/dev/null 2>&1 || fail "python3 is required to read the manifest: $manifest"
  # One JSON load; prints "<sha256> <bytes>" with "-" for absent fields.
  # A manifest that does not parse, or parses to the wrong shape, fails.
  manifest_output="$(python3 - "$manifest" <<'PYEOF'
import json
import sys

try:
    with open(sys.argv[1], encoding="utf-8") as fh:
        data = json.load(fh)
except Exception:
    sys.exit(1)
if not isinstance(data, dict):
    sys.exit(1)
sha = data.get("sha256")
size = data.get("flash_size", data.get("size"))
print(sha if isinstance(sha, str) else "-", size if isinstance(size, int) else "-")
PYEOF
)" || fail "cannot parse manifest (need JSON with sha256): $manifest"
  read -r manifest_sha256 manifest_bytes <<< "$manifest_output"
  manifest_sha256="$(printf '%s' "$manifest_sha256" | tr '[:upper:]' '[:lower:]')"
  expected_sha256="$(printf '%s' "$expected_sha256" | tr '[:upper:]' '[:lower:]')"
  [[ "$manifest_sha256" != "-" ]] || fail "manifest carries no sha256: $manifest"
  if [[ -n "$expected_sha256" && "$expected_sha256" != "$manifest_sha256" ]]; then
    fail "sha256 sources disagree: manifest says $manifest_sha256, caller supplied $expected_sha256"
  fi
  expected_sha256="$manifest_sha256"
  if [[ "$manifest_bytes" != "-" ]]; then
    if [[ -n "$expected_bytes" && "$expected_bytes" != "$manifest_bytes" ]]; then
      fail "length sources disagree: manifest says $manifest_bytes, caller supplied $expected_bytes"
    fi
    expected_bytes="$manifest_bytes"
  fi
fi

[[ -n "$expected_sha256" ]] || {
  usage
  fail "no sourced expected sha256; pass --manifest, --sha256, or set RLCD_FACTORY_BACKUP_SHA256"
}
expected_sha256="$(printf '%s' "$expected_sha256" | tr '[:upper:]' '[:lower:]')"
[[ "$expected_sha256" =~ ^[0-9a-f]{64}$ ]] || fail "expected sha256 is not 64 hex digits"

# Default to the supported board's full-flash length; a manifest (or an
# explicit --expected-bytes) overrides it, as the disagreement checks above
# have already settled which source wins.
[[ -n "$expected_bytes" ]] || expected_bytes=16777216
[[ "$expected_bytes" =~ ^[0-9]+$ ]] || fail "expected byte count is not a number: $expected_bytes"

actual_bytes="$(wc -c < "$backup" | tr -d '[:space:]')"
if [[ "$actual_bytes" != "$expected_bytes" ]]; then
  fail "factory backup size mismatch: expected $expected_bytes bytes, got $actual_bytes"
fi

if command -v shasum >/dev/null 2>&1; then
  actual_sha256="$(shasum -a 256 "$backup" | awk '{print $1}')"
else
  actual_sha256="$(sha256sum "$backup" | awk '{print $1}')"
fi
if [[ "$actual_sha256" != "$expected_sha256" ]]; then
  fail "factory backup sha256 mismatch: expected $expected_sha256, got $actual_sha256"
fi

printf 'factory backup verified: %s bytes, sha256 %s\n' "$actual_bytes" "$actual_sha256"
