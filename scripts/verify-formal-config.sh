#!/usr/bin/env bash
set -euo pipefail

# Verifies that a build really is the shipped configuration: clean
# MinSizeRel from the tracked sdkconfig.defaults, with the development
# switches off. A build can succeed while quietly being something else
# (stale sdkconfig, wrong build type, a defaults edit that re-enables a
# LAN-exposed switch), so CI and the release build fail closed here
# instead of trusting that the invocation looked right.
#
# The generated sdkconfig is the evidence (idf.py writes it at the
# project root on a fresh configure); CMakeCache.txt in the build dir
# proves the build type. The tracked defaults are checked too, so the
# drift is caught at its source even before a build.
#
# Usage: verify-formal-config.sh <build-dir> [sdkconfig]

build_dir="${1:?build dir}"
project_dir="$(cd "$(dirname "$0")/.." && pwd)"
sdkconfig="${2:-$project_dir/sdkconfig}"

fail() { printf 'error: %s\n' "$1" >&2; exit 1; }

# Tracked defaults must not enable the developer switches. Absence is
# the shipped state (their Kconfig defaults are n); an explicit =n is
# fine, =y is a release-blocking change that needs its own justification.
# The optimization choice is checked the same way at the source: the
# tracked defaults must select SIZE, not merely omit it (omitting it
# leaves ESP-IDF's DEBUG/-Og default in charge - see sdkconfig.defaults).
defaults="$project_dir/sdkconfig.defaults"
for off in CONFIG_NET_LOG_ENABLE CONFIG_OTA_ALLOW_UNCONFIRMED_PUSH \
           CONFIG_ESP_TLS_INSECURE CONFIG_AIRPLAY_ENABLE \
           CONFIG_COMPILER_OPTIMIZATION_DEBUG \
           CONFIG_COMPILER_OPTIMIZATION_PERF \
           CONFIG_COMPILER_OPTIMIZATION_NONE; do
  if grep -q "^${off}=y" "$defaults"; then
    fail "$defaults enables $off"
  fi
done
grep -q '^CONFIG_COMPILER_OPTIMIZATION_SIZE=y$' "$defaults" \
  || fail "$defaults does not set CONFIG_COMPILER_OPTIMIZATION_SIZE=y (shipped -Os must be a tracked formal setting)"

# Automatic light sleep powers the USB-Serial-JTAG block down, and it does not
# come back on wake: the port drops off the host and every log line is lost,
# in a build that otherwise looks healthy. Required at the source and, below,
# in the generated config - Kconfig silently drops it if a dependency goes.
grep -q '^CONFIG_USJ_NO_AUTO_LS_ON_CONNECTION=y$' "$defaults" \
  || fail "$defaults does not set CONFIG_USJ_NO_AUTO_LS_ON_CONNECTION=y (USB logs die in light sleep)"

# The OTA release source is a trust anchor (components/ota uses it to
# build the releases/latest URL and to pin download URLs), so the
# tracked defaults must not point it anywhere but the formal repo.
# Absence is fine (the Kconfig default IS the formal repo); the
# generated sdkconfig is then required to carry the formal value.
if grep -q '^CONFIG_OTA_RELEASE_REPO=' "$defaults"; then
  grep -q '^CONFIG_OTA_RELEASE_REPO="a9650615/esp32-rlcd-standalone"$' "$defaults" \
    || fail "$defaults sets CONFIG_OTA_RELEASE_REPO to a non-formal repository"
fi

[[ -f "$sdkconfig" ]] || fail "generated sdkconfig not found at $sdkconfig (fresh-configure build required)"
[[ -f "$build_dir/CMakeCache.txt" ]] || fail "no CMakeCache.txt in $build_dir"

grep -q '^CMAKE_BUILD_TYPE:STRING=MinSizeRel$' "$build_dir/CMakeCache.txt" \
  || fail "$build_dir was not configured MinSizeRel"

# Pairs of "must be exactly this" in the generated config.
require_yes() {
  grep -q "^$1=y$" "$sdkconfig" || fail "$sdkconfig: $1 is not y"
}
require_value() {
  grep -q "^$1=$2$" "$sdkconfig" || fail "$sdkconfig: $1 is not $2"
}
require_not_y() {
  if grep -q "^$1=y$" "$sdkconfig"; then
    fail "$sdkconfig: $1=y (development switch in a shipped build)"
  fi
}

require_value CONFIG_IDF_TARGET '"esp32s3"'
require_yes CONFIG_ESPTOOLPY_FLASHMODE_QIO
require_yes CONFIG_ESPTOOLPY_FLASHSIZE_16MB
require_yes CONFIG_PARTITION_TABLE_CUSTOM
require_value CONFIG_PARTITION_TABLE_CUSTOM_FILENAME '"partitions.csv"'
require_yes CONFIG_SPIRAM
require_yes CONFIG_SPIRAM_MODE_OCT
require_yes CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE
require_yes CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
require_yes CONFIG_COMPILER_OPTIMIZATION_SIZE
require_yes CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
require_yes CONFIG_USJ_NO_AUTO_LS_ON_CONNECTION
require_not_y CONFIG_COMPILER_OPTIMIZATION_DEBUG
require_not_y CONFIG_COMPILER_OPTIMIZATION_PERF
require_not_y CONFIG_COMPILER_OPTIMIZATION_NONE
require_not_y CONFIG_ESP_TLS_INSECURE
require_not_y CONFIG_NET_LOG_ENABLE
require_not_y CONFIG_OTA_ALLOW_UNCONFIRMED_PUSH
require_not_y CONFIG_AIRPLAY_ENABLE
require_value CONFIG_OTA_RELEASE_REPO '"a9650615/esp32-rlcd-standalone"'

# The cache and the generated sdkconfig are claims; the compiler argv
# is what actually compiled the firmware. Measured failure this
# guards: MinSizeRel flags '-Os -DNDEBUG' followed by ESP-IDF's
# Kconfig-driven '-Og', so the last -O flag (the one GCC honours)
# was -Og while every cache/config check passed. The argv is
# therefore replayed as GCC sees it, not sampled: the LAST -O-family
# token wins (a bare '-O' counts - it is -O1 and silently overrides
# an earlier -Os), and NDEBUG is tracked through -D/-U order (a
# later -UNDEBUG cancels an earlier -DNDEBUG). This must hold for
# every entry of every key TU: app_main, the portal's NDEBUG-gated
# unconfirmed-push surface, the OTA release-repo trust-anchor users
# (ota_pull/ota_release), and ui_app (the #ifndef NDEBUG debug
# routes). A build without compile_commands.json, or missing any
# key TU in it, cannot prove any of this and fails closed.
python3 - "$build_dir/compile_commands.json" <<'PY'
import json, re, shlex, sys

path = sys.argv[1]
try:
    with open(path) as fh:
        entries = json.load(fh)
except FileNotFoundError:
    print(f"error: {path} not found (cannot prove shipped -Os/-DNDEBUG argv)", file=sys.stderr)
    sys.exit(1)
except Exception as e:
    print(f"error: {path} is not valid compile_commands.json: {e}", file=sys.stderr)
    sys.exit(1)

KEY_TUS = [
    "main/app_main.cpp",
    "components/wifi_provision/portal.cpp",
    "components/ota/ota_pull.cpp",
    "components/ota/ota_release.cpp",
    "components/ui/ui_app.cpp",
]

def tokens(entry):
    if isinstance(entry.get("arguments"), list):
        return [str(a) for a in entry["arguments"]]
    return shlex.split(entry.get("command", ""))

def effective_state(toks):
    # Replay -O / -D / -U in argv order, as GCC does: optimization is
    # last-flag-wins, and a macro defined then undefined is undefined.
    last_opt = None
    ndebug = False
    i = 0
    while i < len(toks):
        t = toks[i]
        if re.fullmatch(r"-O.*", t):
            last_opt = t
        elif re.fullmatch(r"-DNDEBUG(=.*)?", t):
            ndebug = True
        elif t == "-D" and i + 1 < len(toks) and toks[i + 1] == "NDEBUG":
            ndebug = True
            i += 1
        elif t == "-UNDEBUG":
            ndebug = False
        elif t == "-U" and i + 1 < len(toks) and toks[i + 1] == "NDEBUG":
            ndebug = False
            i += 1
        i += 1
    return last_opt, ndebug

by_tu = {tu: [] for tu in KEY_TUS}
for entry in entries:
    f = str(entry.get("file", "")).replace("\\", "/")
    for tu in KEY_TUS:
        if f == tu or f.endswith("/" + tu):
            by_tu[tu].append(entry)
            break

for tu in KEY_TUS:
    matched = by_tu[tu]
    if not matched:
        print(f"error: no compile_commands.json entry for key TU {tu}", file=sys.stderr)
        sys.exit(1)
    for entry in matched:
        last_opt, ndebug = effective_state(tokens(entry))
        if last_opt is None:
            print(f"error: {tu} compile has no -O flag", file=sys.stderr)
            sys.exit(1)
        if last_opt != "-Os":
            print(f"error: {tu} effective (last) optimization flag is {last_opt!r}, want '-Os'", file=sys.stderr)
            sys.exit(1)
        if not ndebug:
            print(f"error: {tu} compile ends with NDEBUG undefined (missing or cancelled by -U); shipped build must compile out debug routes", file=sys.stderr)
            sys.exit(1)
print(f"verified effective argv for {len(KEY_TUS)} key TUs: last -O is -Os, NDEBUG effective at end of argv")
PY

# tests/device builds the product with software-controlled buttons for the
# emulator and the bench. That image must never pass as a release.
app="$build_dir/layout_carousel.bin"
if [[ -f "$app" ]] && grep -qa 'RLCD-TEST-HOOKS-DO-NOT-RELEASE' "$app"; then
  printf 'error: %s contains the test hooks from tests/device\n' "$app" >&2
  exit 1
fi

printf 'formal config verified: MinSizeRel, esp32s3/16MiB QIO, rollback on, dev switches off, shipped -Os/-DNDEBUG argv\n'
