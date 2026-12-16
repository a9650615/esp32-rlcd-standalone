#!/usr/bin/env bash
# Prints the serial port of the board, identified by MAC rather than by port
# number. Port names like /dev/cu.usbmodemNNNN are assigned in enumeration
# order, so plugging in any other USB serial device can hand that name to
# something else. Flashing is destructive and irreversible on the wrong target.
#
# There is no default board and no port discovery. The caller must name the
# board's MAC and every candidate port explicitly; only those ports are ever
# opened, and the lookup fails closed unless exactly one of them answers
# with that MAC. No other serial device is probed or reset.
#
# Usage:
#   PORT="$(RLCD_BOARD_MAC=aa:bb:cc:dd:ee:ff \
#       ./scripts/find-board-port.sh --port /dev/cu.usbmodemNNNN)" \
#     && ./scripts/idf.sh -p "$PORT" app-flash
#
# Candidates you own may be repeated, or listed space-separated in
# RLCD_BOARD_PORTS. Read your board's MAC once with --port naming the one
# port you believe is yours:
#   esptool --port <port> read_mac
set -euo pipefail

usage() {
  cat >&2 <<'EOF'
usage: RLCD_BOARD_MAC=aa:bb:cc:dd:ee:ff find-board-port.sh --port <port> [--port <port>...]

  RLCD_BOARD_MAC   required; the board's MAC (colon, dash, dot or bare hex)
  --port <port>    required; a serial port you own, repeatable. The same
                   list may be given space-separated in RLCD_BOARD_PORTS.
Only the named ports are read. Fails unless exactly one of them reports
RLCD_BOARD_MAC; an unreadable named port also fails, because the board
could be the one that cannot be read.
EOF
}

# Canonicalise a MAC to lowercase colon form; empty output on bad input.
canonical_mac() {
  local raw hex
  raw="$(printf '%s' "$1" | tr -d '[:space:]')"
  hex="$(printf '%s' "$raw" | tr -d ':.-' | tr '[:upper:]' '[:lower:]')"
  [[ "$hex" =~ ^[0-9a-f]{12}$ ]] || return 1
  printf '%s:%s:%s:%s:%s:%s\n' \
    "${hex:0:2}" "${hex:2:2}" "${hex:4:2}" "${hex:6:2}" "${hex:8:2}" "${hex:10:2}"
}

expected_mac_raw="${RLCD_BOARD_MAC:-}"
if [[ -z "$expected_mac_raw" ]]; then
  printf 'error: RLCD_BOARD_MAC is not set; name your board explicitly\n' >&2
  usage
  exit 1
fi
if ! expected_mac="$(canonical_mac "$expected_mac_raw")"; then
  printf 'error: RLCD_BOARD_MAC %q is not a MAC address\n' "$expected_mac_raw" >&2
  exit 1
fi

candidates=()
if [[ -n "${RLCD_BOARD_PORTS:-}" ]]; then
  # Intentional word splitting: RLCD_BOARD_PORTS is a space-separated list
  # the caller typed themselves.
  # shellcheck disable=SC2206
  candidates=($RLCD_BOARD_PORTS)
fi
while [[ $# -gt 0 ]]; do
  case "$1" in
    --port)
      [[ $# -ge 2 && -n "$2" ]] || { printf 'error: --port needs a value\n' >&2; usage; exit 1; }
      candidates+=("$2")
      shift 2
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    *)
      printf 'error: unknown argument: %s\n' "$1" >&2
      usage
      exit 1
      ;;
  esac
done

if [[ ${#candidates[@]} -eq 0 ]]; then
  printf 'error: no candidate port named; pass --port for each port you own\n' >&2
  usage
  exit 1
fi

# Deduplicate, preserving order, so naming a port twice is not ambiguity.
# (Plain loop, not an associative array: the macOS bash 3.2 this project
# also runs under has none.)
unique_candidates=()
for port in "${candidates[@]}"; do
  dup=0
  if [[ ${#unique_candidates[@]} -gt 0 ]]; then
    for seen_port in "${unique_candidates[@]}"; do
      [[ "$seen_port" == "$port" ]] && dup=1
    done
  fi
  [[ "$dup" -eq 0 ]] && unique_candidates+=("$port")
done
candidates=("${unique_candidates[@]}")

for port in "${candidates[@]}"; do
  [[ "$port" == /* ]] || { printf 'error: port must be an absolute path: %s\n' "$port" >&2; exit 1; }
  [[ -e "$port" ]] || { printf 'error: named port does not exist: %s\n' "$port" >&2; exit 1; }
done

project_dir="$(cd "$(dirname "$0")/.." && pwd)"
idf_dir="$project_dir/.tools/esp-idf"

if [[ ! -f "$idf_dir/export.sh" ]]; then
  printf 'error: ESP-IDF is not bootstrapped; run ./scripts/bootstrap-idf.sh first\n' >&2
  exit 1
fi

# export.sh is chatty and this script's stdout is the port itself, consumed by
# command substitution. Send the setup noise to stderr so it stays visible
# without contaminating the result.
# shellcheck source=/dev/null
source "$idf_dir/export.sh" >&2

match=""
for port in "${candidates[@]}"; do
  # --after hard_reset, not no_reset. Reading the MAC means entering the ROM
  # downloader, and that has already happened by the time --after is consulted:
  # no_reset does not spare the board, it strands it there with the application
  # not running. Every probed port gets put back. Only ports the caller named
  # are probed, so nothing else on the bench is reset.
  # `python -m esptool` rather than the console script: that has been named
  # both esptool.py and esptool across ESP-IDF versions, while the module name
  # has not changed. export.sh has already put the right interpreter on PATH.
  mac_raw="$(python -m esptool --port "$port" --after hard_reset read_mac 2>/dev/null \
        | awk '/^MAC:/ {print $2; exit}')" || true
  mac="$(canonical_mac "${mac_raw:-}")" || mac=""
  if [[ -z "$mac" ]]; then
    printf 'error: cannot read MAC from named port %s; refusing to guess\n' "$port" >&2
    exit 1
  fi
  if [[ "$mac" == "$expected_mac" ]]; then
    if [[ -n "$match" ]]; then
      printf 'error: ambiguous: both %s and %s report MAC %s\n' "$match" "$port" "$expected_mac" >&2
      exit 1
    fi
    match="$port"
  else
    printf 'skipping %s (mac %s)\n' "$port" "$mac" >&2
  fi
done

if [[ -z "$match" ]]; then
  printf 'board %s not found on any named port: %s\n' "$expected_mac" "${candidates[*]}" >&2
  exit 1
fi
printf '%s\n' "$match"
