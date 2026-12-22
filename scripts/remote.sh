#!/usr/bin/env bash
# Everything this board needs from a developer, without a USB cable.
#
#   ./scripts/remote.sh ip                 # resolve the board's address
#   ./scripts/remote.sh logs [seconds]     # stream the log port
#   ./scripts/remote.sh shot [dir]         # PNG of what is on the panel now
#   ./scripts/remote.sh push               # build and offer firmware
#   ./scripts/remote.sh restart            # reboot and wait for it to answer
#
# The board is named explicitly, never guessed. Set RLCD_IP to its current
# address (the explicit entry point), or RLCD_BOARD_MAC to its MAC and the
# address is read from the ARP cache only. There is no default board and
# no subnet sweep; without one of those, every subcommand fails closed.
#
# Why not find-board-port.sh: that reads the MAC over USB, which means entering
# the ROM downloader and stopping the application. Nothing here touches serial.
set -euo pipefail

project_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
log_port="${RLCD_LOG_PORT:-3334}"
# Upload shares the main port again - the separate listener was rolled back
# twice on the board and is out until the cause is known. See portal.cpp.
upload_port="${RLCD_UPLOAD_PORT:-80}"

# Canonicalise a MAC to lowercase colon form; empty output on bad input.
canonical_mac() {
  local raw hex
  raw="$(printf '%s' "$1" | tr -d '[:space:]')"
  hex="$(printf '%s' "$raw" | tr -d ':.-' | tr '[:upper:]' '[:lower:]')"
  [[ "$hex" =~ ^[0-9a-f]{12}$ ]] || return 1
  printf '%s:%s:%s:%s:%s:%s\n' \
    "${hex:0:2}" "${hex:2:2}" "${hex:4:2}" "${hex:6:2}" "${hex:8:2}" "${hex:10:2}"
}

valid_ipv4() {
  local IFS=. parts p
  # shellcheck disable=SC2206
  parts=($1)
  [[ ${#parts[@]} -eq 4 ]] || return 1
  for p in "${parts[@]}"; do
    [[ "$p" =~ ^[0-9]+$ ]] || return 1
    ((10#$p <= 255)) || return 1
  done
}

board_ip() {
  # Explicit address first: RLCD_IP is the caller naming this board's
  # current lease. It is trusted because the caller typed it for this run.
  if [[ -n "${RLCD_IP:-}" ]]; then
    valid_ipv4 "$RLCD_IP" || { echo "RLCD_IP is not an IPv4 address: $RLCD_IP" >&2; return 1; }
    printf '%s\n' "$RLCD_IP"
    return 0
  fi
  # Otherwise the board is identified by MAC - never by address, which is a
  # DHCP lease - and resolved from the ARP cache only. The cache may be
  # cold; that fails closed rather than sweeping the subnet to warm it.
  local mac_raw="${RLCD_BOARD_MAC:-}"
  [[ -n "$mac_raw" ]] || {
    echo "no board named; set RLCD_IP or RLCD_BOARD_MAC" >&2
    return 1
  }
  local mac
  mac="$(canonical_mac "$mac_raw")" || {
    echo "RLCD_BOARD_MAC is not a MAC address: $mac_raw" >&2
    return 1
  }
  local ips
  ips="$(arp -an 2>/dev/null | awk -v mac="$mac" 'tolower($4) == mac {gsub(/[()]/, "", $2); print $2}' \
         | sort -u || true)"
  [[ -n "$ips" ]] || {
    echo "board $mac not in the ARP cache; set RLCD_IP explicitly" >&2
    return 1
  }
  if [[ "$(printf '%s\n' "$ips" | wc -l | tr -d '[:space:]')" != 1 ]]; then
    echo "ambiguous: MAC $mac maps to multiple addresses:" >&2
    printf '%s\n' "$ips" >&2
    return 1
  fi
  printf '%s\n' "$ips"
}

# Reads the log stream for a bounded time.
#
# Not `timeout N nc`: timeout is GNU coreutils and macOS does not ship it, so
# that spelling fails on the machine this is written for. Not `nc -w` either -
# that measures idle time, which never elapses against a board logging every
# few seconds. Backgrounding and killing needs nothing that is not already in
# a POSIX shell.
capture_log() {
  local ip="$1" seconds="$2" pid
  nc "$ip" "$log_port" &
  pid=$!
  sleep "$seconds"
  kill "$pid" 2>/dev/null || true
  wait "$pid" 2>/dev/null || true
}

case "${1:-}" in
  ip)
    board_ip
    ;;

  logs)
    ip="$(board_ip)"
    capture_log "$ip" "${2:-60}"
    ;;

  shot)
    out="${2:-$project_dir/screenshots}"
    capture="$(mktemp -t rlcd-shot)"
    # GET /shot, not a log capture: frames in the log are emitted once per page
    # per boot, so reading the panel that way means rebooting the board - and
    # with no cable attached, rebooting means pushing firmware just to see a
    # layout. This returns whatever is on screen right now.
    #
    # 403 is the setup page refusing to be photographed; it prints the portal
    # password, so that refusal is deliberate.
    ip="$(board_ip)"
    if ! curl --fail-with-body -sS -m 30 "http://$ip/shot" > "$capture"; then
      cat "$capture" >&2
      exit 1
    fi
    python3 "$project_dir/scripts/decode-screenshots.py" "$capture" "$out"
    ;;

  restart)
    ip="$(board_ip)"
    curl --fail-with-body -sS -m 10 -X POST "http://$ip/restart" >&2
    # Waiting is the whole point: every caller reboots in order to look at what
    # happens next, and the address answers again before the application does.
    echo "waiting for the board to answer again..." >&2
    for _ in $(seq 1 40); do
      sleep 2
      if curl -s -m 3 -o /dev/null "http://$ip/shot"; then
        echo "board is back" >&2
        exit 0
      fi
    done
    echo "board did not answer within 80 s" >&2
    exit 1
    ;;

  push)
    bin="$project_dir/build/layout_carousel.bin"
    [[ -f "$bin" ]] || { echo "no build at $bin - run idf.py build" >&2; exit 1; }
    ip="$(board_ip)"
    echo "offering $(wc -c < "$bin" | tr -d ' ') bytes to $ip" >&2
    # Hedged, because this side cannot tell which way the board was built:
    # with CONFIG_OTA_ALLOW_UNCONFIRMED_PUSH it installs immediately, without
    # it it waits five minutes for BOOT. Stating one of those as fact leaves
    # somebody either waiting for a prompt that never appears or walking away
    # from one that does.
    echo "if the board asks, BOOT accepts and KEY cancels" >&2
    # --max-time covers the confirmation window plus the transfer. The board
    # holds the request open until someone answers.
    #
    # The exit status is the point. A refused or unanswered push returns 403
    # with a body, and the echo that used to follow it made the script exit 0 -
    # so a push that installed nothing reported success. With no cable and no
    # eyes on the panel, that is indistinguishable from a deployment, and it is
    # how a caller ends up believing firmware is running that never left the
    # machine.
    # Keepalive: if the board's Wi-Fi drops during the wait nothing is ever sent
    # on this connection again; the probes are what find that out.
    if ! curl --fail-with-body -sS --max-time 420 --keepalive-time 15 \
         -X POST --data-binary "@$bin" "http://$ip:$upload_port/ota"; then
      echo >&2
      echo "push did NOT install - the board is still on its previous firmware" >&2
      echo "what the board says about it (GET /ota):" >&2
      curl -sS -m 10 "http://$ip:$upload_port/ota" >&2 || true
      exit 1
    fi
    echo

    # The board accepting the upload is not the same as the board running it -
    # that ambiguity is the whole reason this block exists (three prior pushes
    # each reported this exact success and changed nothing observable). It
    # reboots after accepting, so read back GET /build only once it answers
    # again, and compare against what this side just offered.
    #
    # version at desc+16, sha256 at desc+144: offsets confirmed against
    # esp_app_desc.h in .tools/esp-idf, and desc itself sits at 0x20 in the
    # .bin because esp_image_header_t (24B) + esp_image_segment_header_t (8B)
    # = 0x20 precedes it - also confirmed independently via `esptool.py
    # image_info`, which reports the same version and hash this reads.
    echo "waiting for the board to reboot..." >&2
    board_back=""
    for _ in $(seq 1 40); do
      sleep 2
      if curl -s -m 3 -o /dev/null "http://$ip/shot"; then
        board_back=1
        break
      fi
    done
    if [[ -z "$board_back" ]]; then
      echo "board did not answer within 80 s after the push - cannot verify" >&2
      exit 1
    fi

    status="$(curl -s -o /dev/null -w '%{http_code}' -m 10 "http://$ip/build")"
    if [[ "$status" == "404" ]]; then
      echo "GET /build 404'd - the board answered, but the firmware now" >&2
      echo "running predates this identity route, so the push cannot be" >&2
      echo "verified this way" >&2
      exit 1
    fi
    if [[ "$status" != "200" ]]; then
      echo "GET /build failed (HTTP $status) - cannot verify the push" >&2
      exit 1
    fi
    remote_build="$(curl --fail-with-body -sS -m 10 "http://$ip/build")"
    remote_version="$(printf '%s\n' "$remote_build" | awk -F= '/^version=/{print $2}')"
    remote_sha="$(printf '%s\n' "$remote_build" | awk -F= '/^sha256=/{print $2}')"

    read -r local_version local_sha < <(python3 - "$bin" <<'PYEOF'
import sys
with open(sys.argv[1], "rb") as f:
    data = f.read()
DESC_OFFSET = 0x20  # esp_image_header_t (24B) + esp_image_segment_header_t (8B)
version = data[DESC_OFFSET + 16:DESC_OFFSET + 48].split(b"\x00", 1)[0].decode()
sha256 = data[DESC_OFFSET + 144:DESC_OFFSET + 176].hex()
print(version, sha256)
PYEOF
)

    if [[ "$local_version" != "$remote_version" || "$local_sha" != "$remote_sha" ]]; then
      echo "MISMATCH: offered $local_version/$local_sha, board is running" >&2
      echo "$remote_version/$remote_sha - the push did NOT install; the" >&2
      echo "board is still on its previous firmware" >&2
      exit 1
    fi
    echo "verified: board is now running $remote_version ($remote_sha)" >&2
    ;;

  *)
    sed -n '2,16p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//' >&2
    exit 1
    ;;
esac
