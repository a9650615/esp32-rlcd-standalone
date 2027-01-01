#!/usr/bin/env bash
# Offline tests for the CI/release scripts (package, verify-assets,
# verify-formal-config, check-release-tag, and the draft-release
# gates: repository pin, peeled-tag re-check, release-absence proof).
# Everything here runs on synthetic bytes in a mktemp dir against
# local fixture repositories: no network, no device, no firmware
# build. The synthetic app/bootloader are COMPLETE ESP32-S3 images
# (header, one segment, checksum, appended SHA-256 - the layout
# ESP-IDF's esp_image_verify/esptool checks), and the synthetic
# partition table is the canonical gen_esp32part binary for
# partitions.csv, so the verifier's four-part integrity checks
# exercise the real formats rather than a stub that would pass them
# vacuously. When an esptool-capable python3 is on PATH (CI runs this
# via scripts/run-with-idf-env.sh) the fixture images are additionally
# cross-checked with esptool/gen_esp32part themselves.
set -uo pipefail

repo="$(cd "$(dirname "$0")/../.." && pwd)"
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT
failures=0
passes=0

pass() { printf 'ok   %s\n' "$1"; passes=$((passes + 1)); }
bad() { printf 'FAIL %s\n' "$1"; failures=$((failures + 1)); }

expect_pass() { # <name> <command...>
  local name="$1"; shift
  if "$@" >"$tmp/last.log" 2>&1; then pass "$name"; else
    bad "$name"; sed 's/^/     /' "$tmp/last.log"
  fi
}
expect_fail() { # <name> <command...>
  local name="$1"; shift
  if "$@" >"$tmp/last.log" 2>&1; then
    bad "$name (unexpected pass)"; sed 's/^/     /' "$tmp/last.log"
  else pass "$name"; fi
}

# --- synthetic complete-format builders -----------------------------------
# write_esp_image mirrors the fixture-side construction only; the
# verifier under test parses independently, and (when available)
# esptool/gen_esp32part cross-check these bytes too.
write_esp_image() { # <path> <kind: app|bootloader> <descriptor-version>
  python3 - "$1" "$2" "$3" <<'PY'
import hashlib, struct, sys
path, kind, desc_ver = sys.argv[1], sys.argv[2], sys.argv[3]
if kind == "app":
    payload = bytearray(512)
    struct.pack_into("<I", payload, 0, 0xABCD5432)   # descriptor magic (file @32)
    v = desc_ver.encode()
    payload[16:16 + len(v)] = v                       # version (file @48)
    p = b"layout_carousel"
    payload[48:48 + len(p)] = p                       # project (file @80)
    load_addr = 0x3C110020
else:
    payload = bytearray(b"bootloader-segment-data" * 16)
    load_addr = 0x3FCE2820
hdr = bytearray(24)
hdr[0] = 0xE9
hdr[1] = 1                    # one segment
hdr[2] = 0x02
hdr[3] = 0x4F                 # flash class 4 (16 MiB) over DIV_1, as on the real board
struct.pack_into("<I", hdr, 4, 0x40380000)    # entry point
hdr[8] = 0xEE                 # wp_pin, as on the real board
struct.pack_into("<H", hdr, 12, 0x0009)       # ESP32-S3 chip id
struct.pack_into("<H", hdr, 17, 99)           # max_rev_full, as on the real board
hdr[23] = 1                   # append_digest
img = bytearray(hdr)
img += struct.pack("<II", load_addr, len(payload))
img += payload
while len(img) % 16 != 15:
    img += b"\0"
checksum = 0xEF
for byte in payload:
    checksum ^= byte
img += bytes([checksum])
img += hashlib.sha256(bytes(img)).digest()
open(path, "wb").write(bytes(img))
PY
}

make_partition_table() { # <path>
  python3 - "$1" <<'PY'
import hashlib, struct, sys
layout = [
    ("nvs", 1, 2, 0x9000, 0x6000),
    ("phy_init", 1, 1, 0xF000, 0x1000),
    ("otadata", 1, 0, 0x10000, 0x2000),
    ("factory", 0, 0, 0x20000, 0x300000),
    ("ota_0", 0, 16, 0x320000, 0x300000),
    ("ota_1", 0, 17, 0x620000, 0x300000),
    ("storage", 1, 131, 0x920000, 0x100000),
]
out = bytearray()
for name, ptype, subtype, off, size in layout:
    entry = bytearray(32)
    entry[0:2] = b"\xaa\x50"
    entry[2] = ptype
    entry[3] = subtype
    struct.pack_into("<II", entry, 4, off, size)
    n = name.encode()
    entry[12:12 + len(n)] = n
    out += entry
out += b"\xeb\xeb" + b"\xff" * 14 + hashlib.md5(bytes(out)).digest()
out += b"\xff" * 32
out += b"\xff" * (0xC00 - len(out))
open(sys.argv[1], "wb").write(bytes(out))
PY
}

make_build() { # <dir> <descriptor-version>
  local dir="$1"
  mkdir -p "$dir/bootloader" "$dir/partition_table"
  write_esp_image "$dir/layout_carousel.bin" app "$2"
  write_esp_image "$dir/bootloader/bootloader.bin" bootloader ""
  make_partition_table "$dir/partition_table/partition-table.bin"
  python3 -c 'import sys; open(sys.argv[1], "wb").write(b"\xff" * 0x2000)' \
    "$dir/ota_data_initial.bin"
}

# mutate_dist <mode> <dist-dir>: break exactly one rule, then rebuild
# the zip manifest/sums and every sidecar so only that rule can fail.
mutate_dist() {
  python3 - "$1" "$2" <<'PY'
import hashlib, struct, sys, zipfile
from pathlib import Path
mode, dist = sys.argv[1], Path(sys.argv[2])
zpath = dist / "firstflash-9.9.9.zip"
with zipfile.ZipFile(zpath) as zf:
    entries = [(n, zf.read(n)) for n in zf.namelist()]
payload = {n: b for n, b in entries if n in
           ("bootloader.bin", "partition-table.bin", "ota_data_initial.bin", "layout_carousel.bin")}
extra = [(n, b) for n, b in entries if n not in payload
         and n not in ("firstflash-manifest.tsv", "sha256sums.txt")]
loose = dist / "layout_carousel-9.9.9.bin"
if mode == "nvs":
    extra.append(("nvs.bin", b"credentials"))
elif mode == "duplicate-entry":
    extra.append(("layout_carousel.bin", payload["layout_carousel.bin"]))
elif mode == "empty-bootloader":
    payload["bootloader.bin"] = b""
elif mode == "descriptor-only-app":
    buf = bytearray(4096)
    buf[0] = 0xE9; buf[3] = 0x4F
    struct.pack_into("<H", buf, 12, 0x0009)
    struct.pack_into("<I", buf, 32, 0xABCD5432)
    buf[48:48 + len(b"9.9.9")] = b"9.9.9"
    buf[80:80 + len(b"layout_carousel")] = b"layout_carousel"
    payload["layout_carousel.bin"] = bytes(buf)
    loose.write_bytes(bytes(buf))
elif mode == "corrupt-digest-app":
    bad = bytearray(payload["layout_carousel.bin"])
    bad[-1] ^= 0xFF
    payload["layout_carousel.bin"] = bytes(bad)
    loose.write_bytes(bytes(bad))
elif mode == "empty-otadata":
    payload["ota_data_initial.bin"] = b""
elif mode == "stub-partition-table":
    payload["partition-table.bin"] = b"partition-table-bytes"
OFFSETS = {"bootloader.bin": "0x00000", "partition-table.bin": "0x08000",
           "ota_data_initial.bin": "0x10000", "layout_carousel.bin": "0x20000"}
if mode == "manifest-duplicate-row":
    rows = ["name\toffset\tsize\tsha256"]
    for n in ("bootloader.bin", "partition-table.bin", "ota_data_initial.bin", "bootloader.bin"):
        rows.append(f"{n}\t{OFFSETS[n]}\t{len(payload[n])}\t{hashlib.sha256(payload[n]).hexdigest()}")
    manifest = "\n".join(rows) + "\n"
elif mode == "manifest-missing-row":
    rows = ["name\toffset\tsize\tsha256"]
    for n in ("bootloader.bin", "partition-table.bin", "ota_data_initial.bin"):
        rows.append(f"{n}\t{OFFSETS[n]}\t{len(payload[n])}\t{hashlib.sha256(payload[n]).hexdigest()}")
    manifest = "\n".join(rows) + "\n"
else:
    rows = ["name\toffset\tsize\tsha256"]
    for n in ("bootloader.bin", "partition-table.bin", "ota_data_initial.bin", "layout_carousel.bin"):
        rows.append(f"{n}\t{OFFSETS[n]}\t{len(payload[n])}\t{hashlib.sha256(payload[n]).hexdigest()}")
    manifest = "\n".join(rows) + "\n"
sums = "".join(f"{hashlib.sha256(payload[n]).hexdigest()}  {n}\n"
               for n in ("bootloader.bin", "partition-table.bin", "ota_data_initial.bin", "layout_carousel.bin"))
all_entries = list(payload.items()) + extra + \
    [("firstflash-manifest.tsv", manifest.encode()), ("sha256sums.txt", sums.encode())]
with zipfile.ZipFile(zpath, "w", compression=zipfile.ZIP_DEFLATED) as zf:
    for name, body in all_entries:
        zf.writestr(name, body)
for p in (loose, zpath):
    side = Path(str(p) + ".sha256")
    side.write_text(f"{hashlib.sha256(p.read_bytes()).hexdigest()}  {p.name}\n")
PY
}

ver() { "$repo/scripts/verify-release-assets.sh" "$1" 9.9.9; }
pkg() { "$repo/scripts/package-release-assets.sh" "$1" 9.9.9 "$2"; }

# --- happy path: package a synthetic build, verify passes --------------
make_build "$tmp/build" 9.9.9
expect_pass "package synthetic build" pkg "$tmp/build" "$tmp/dist"
expect_pass "verify packaged assets" ver "$tmp/dist"
expect_pass "verify with matching tag" \
  "$repo/scripts/verify-release-assets.sh" "$tmp/dist" 9.9.9 v9.9.9

# --- empty / incomplete ---------------------------------------------------
mkdir -p "$tmp/empty"
expect_fail "verify empty dir fails" ver "$tmp/empty"
make_build "$tmp/build-missing" 9.9.9
rm "$tmp/build-missing/ota_data_initial.bin"
expect_fail "package with missing part fails" \
  pkg "$tmp/build-missing" "$tmp/dist-missing"

# --- hash failure ----------------------------------------------------------
cp -R "$tmp/dist" "$tmp/dist-corrupt"
printf 'X' | dd of="$tmp/dist-corrupt/layout_carousel-9.9.9.bin" \
  bs=1 seek=500 conv=notrunc status=none
expect_fail "verify detects corrupted OTA byte (hash)" ver "$tmp/dist-corrupt"

# --- descriptor/version inconsistency (hashes recomputed, still refuses) --
make_build "$tmp/build-wrongver" 9.9.8
expect_pass "package wrong-descriptor build" \
  pkg "$tmp/build-wrongver" "$tmp/dist-wrongver"
expect_fail "verify rejects descriptor != version" ver "$tmp/dist-wrongver"
expect_fail "verify rejects tag != version" \
  "$repo/scripts/verify-release-assets.sh" "$tmp/dist" 9.9.9 v9.9.8

# --- zip content rules (manifest/sums/sidecars rebuilt, only the rule fails) -
for mode in nvs duplicate-entry empty-bootloader descriptor-only-app \
            corrupt-digest-app empty-otadata stub-partition-table \
            manifest-duplicate-row manifest-missing-row; do
  cp -R "$tmp/dist" "$tmp/dist-$mode"
  mutate_dist "$mode" "$tmp/dist-$mode"
  case "$mode" in
    nvs) desc="verify rejects zip with nvs.bin entry" ;;
    duplicate-entry) desc="verify rejects zip with duplicate entry" ;;
    empty-bootloader) desc="verify rejects empty bootloader part" ;;
    descriptor-only-app) desc="verify rejects descriptor-only app (no complete image)" ;;
    corrupt-digest-app) desc="verify rejects app with corrupt validation hash" ;;
    empty-otadata) desc="verify rejects empty otadata part" ;;
    stub-partition-table) desc="verify rejects stub partition table" ;;
    manifest-duplicate-row) desc="verify rejects duplicate manifest row (missing part)" ;;
    manifest-missing-row) desc="verify rejects missing manifest row" ;;
  esac
  expect_fail "$desc" ver "$tmp/dist-$mode"
done

# --- optional cross-check of the synthetic formats with ESP-IDF tools -------
if python3 -c 'import esptool.bin_image' >/dev/null 2>&1; then
  expect_pass "esptool accepts synthetic bootloader image" \
    python3 -m esptool --chip esp32s3 image_info "$tmp/build/bootloader/bootloader.bin"
  expect_pass "esptool accepts synthetic app image" \
    python3 -m esptool --chip esp32s3 image_info "$tmp/build/layout_carousel.bin"
  head -c 200 "$tmp/build/layout_carousel.bin" >"$tmp/truncated-app.bin"
  expect_fail "esptool rejects truncated app image" \
    python3 -m esptool --chip esp32s3 image_info "$tmp/truncated-app.bin"
else
  printf 'note: esptool not importable by python3; skipping fixture cross-check (CI runs via run-with-idf-env.sh)\n'
fi
if [[ -n "${IDF_PATH:-}" && -f "${IDF_PATH}/components/partition_table/gen_esp32part.py" ]]; then
  expect_pass "gen_esp32part accepts synthetic partition table" \
    python3 "$IDF_PATH/components/partition_table/gen_esp32part.py" \
      --flash-size 16MB "$tmp/build/partition_table/partition-table.bin"
fi

# --- formal config ----------------------------------------------------------
mkdir -p "$tmp/cfg"
printf 'CMAKE_BUILD_TYPE:STRING=MinSizeRel\n' >"$tmp/cfg/CMakeCache.txt"
cat >"$tmp/cfg/sdkconfig.good" <<'EOF'
CONFIG_IDF_TARGET="esp32s3"
CONFIG_ESPTOOLPY_FLASHMODE_QIO=y
CONFIG_ESPTOOLPY_FLASHSIZE_16MB=y
CONFIG_PARTITION_TABLE_CUSTOM=y
CONFIG_PARTITION_TABLE_CUSTOM_FILENAME="partitions.csv"
CONFIG_SPIRAM=y
CONFIG_SPIRAM_MODE_OCT=y
CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y
CONFIG_MBEDTLS_CERTIFICATE_BUNDLE=y
CONFIG_COMPILER_OPTIMIZATION_SIZE=y
CONFIG_PM_ENABLE=y
CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG=y
CONFIG_USJ_NO_AUTO_LS_ON_CONNECTION=y
CONFIG_OTA_RELEASE_REPO="a9650615/esp32-rlcd-standalone"
# CONFIG_COMPILER_OPTIMIZATION_DEBUG is not set
# CONFIG_ESP_TLS_INSECURE is not set
# CONFIG_NET_LOG_ENABLE is not set
# CONFIG_OTA_ALLOW_UNCONFIRMED_PUSH is not set
# CONFIG_AIRPLAY_ENABLE is not set
EOF
write_cc() { # <good flags> <bad TU suffix or ""> <bad flags>
  python3 - "$tmp/cfg/compile_commands.json" "$1" "$2" "$3" <<'PY'
import json, sys
path, good, bad_tu, bad = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4]
tus = [
    "main/app_main.cpp",
    "components/wifi_provision/portal.cpp",
    "components/ota/ota_pull.cpp",
    "components/ota/ota_release.cpp",
    "components/ui/ui_app.cpp",
]
entries = []
for tu in tus:
    flags = bad if tu == bad_tu else good
    entries.append({"file": f"/fixture/{tu}", "command": f"g++ {flags} -c {tu}"})
json.dump(entries, open(path, "w"))
PY
}
write_compile_commands() { # <flag string for every key TU>
  write_cc "$1" "" ""
}
write_compile_commands "-Os -DNDEBUG -Os -freorder-blocks"
expect_pass "formal config good fixture" \
  "$repo/scripts/verify-formal-config.sh" "$tmp/cfg" "$tmp/cfg/sdkconfig.good"
write_compile_commands "-Os -DNDEBUG -Og -fno-shrink-wrap"
expect_fail "formal config rejects last -Og (the measured before-state)" \
  "$repo/scripts/verify-formal-config.sh" "$tmp/cfg" "$tmp/cfg/sdkconfig.good"
write_compile_commands "-Os -Os"
expect_fail "formal config rejects argv without -DNDEBUG" \
  "$repo/scripts/verify-formal-config.sh" "$tmp/cfg" "$tmp/cfg/sdkconfig.good"
rm "$tmp/cfg/compile_commands.json"
expect_fail "formal config rejects missing compile_commands.json" \
  "$repo/scripts/verify-formal-config.sh" "$tmp/cfg" "$tmp/cfg/sdkconfig.good"
sed 's/CONFIG_COMPILER_OPTIMIZATION_SIZE=y/CONFIG_COMPILER_OPTIMIZATION_DEBUG=y/' \
  "$tmp/cfg/sdkconfig.good" >"$tmp/cfg/sdkconfig.debug"
write_compile_commands "-Os -DNDEBUG -Og"
expect_fail "formal config rejects DEBUG optimization in sdkconfig" \
  "$repo/scripts/verify-formal-config.sh" "$tmp/cfg" "$tmp/cfg/sdkconfig.debug"
write_cc "-Os -DNDEBUG -Os" "components/wifi_provision/portal.cpp" "-Os -DNDEBUG -O"
expect_fail "formal config rejects bare -O suffix on portal TU" \
  "$repo/scripts/verify-formal-config.sh" "$tmp/cfg" "$tmp/cfg/sdkconfig.good"
write_cc "-Os -DNDEBUG -Os" "components/ui/ui_app.cpp" "-Os -DNDEBUG -UNDEBUG"
expect_fail "formal config rejects -UNDEBUG cancelling NDEBUG on ui TU" \
  "$repo/scripts/verify-formal-config.sh" "$tmp/cfg" "$tmp/cfg/sdkconfig.good"
write_cc "-Os -DNDEBUG -Os" "components/ota/ota_pull.cpp" "-Os -DNDEBUG -U NDEBUG -Os"
expect_fail "formal config rejects -U NDEBUG cancelling on ota_pull TU" \
  "$repo/scripts/verify-formal-config.sh" "$tmp/cfg" "$tmp/cfg/sdkconfig.good"
write_compile_commands "-Os -DNDEBUG -Os"
python3 - "$tmp/cfg/compile_commands.json" <<'PY'
import json, sys
p = sys.argv[1]
data = [e for e in json.load(open(p)) if "portal.cpp" not in e["file"]]
json.dump(data, open(p, "w"))
PY
expect_fail "formal config rejects missing key TU entry" \
  "$repo/scripts/verify-formal-config.sh" "$tmp/cfg" "$tmp/cfg/sdkconfig.good"
sed 's|a9650615/esp32-rlcd-standalone|otherowner/otherrepo|' \
  "$tmp/cfg/sdkconfig.good" >"$tmp/cfg/sdkconfig.badrepo"
write_compile_commands "-Os -DNDEBUG -Os"
expect_fail "formal config rejects non-formal CONFIG_OTA_RELEASE_REPO" \
  "$repo/scripts/verify-formal-config.sh" "$tmp/cfg" "$tmp/cfg/sdkconfig.badrepo"
grep -v '^CONFIG_OTA_RELEASE_REPO=' "$tmp/cfg/sdkconfig.good" >"$tmp/cfg/sdkconfig.norepo"
expect_fail "formal config rejects missing CONFIG_OTA_RELEASE_REPO" \
  "$repo/scripts/verify-formal-config.sh" "$tmp/cfg" "$tmp/cfg/sdkconfig.norepo"
write_compile_commands "-Os -DNDEBUG -Os"
printf 'CMAKE_BUILD_TYPE:STRING=MinSizeRel\n' >"$tmp/cfg/CMakeCache.txt"
sed 's/# CONFIG_NET_LOG_ENABLE is not set/CONFIG_NET_LOG_ENABLE=y/' \
  "$tmp/cfg/sdkconfig.good" >"$tmp/cfg/sdkconfig.dev"
expect_fail "formal config rejects NET_LOG=y" \
  "$repo/scripts/verify-formal-config.sh" "$tmp/cfg" "$tmp/cfg/sdkconfig.dev"
# A build whose USB console dies in light sleep looks healthy and logs nothing.
sed 's/^CONFIG_USJ_NO_AUTO_LS_ON_CONNECTION=y/# CONFIG_USJ_NO_AUTO_LS_ON_CONNECTION is not set/' \
  "$tmp/cfg/sdkconfig.good" >"$tmp/cfg/sdkconfig.usjsleep"
expect_fail "formal config rejects light sleep under a connected USB console" \
  "$repo/scripts/verify-formal-config.sh" "$tmp/cfg" "$tmp/cfg/sdkconfig.usjsleep"
grep -v '^CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG=' "$tmp/cfg/sdkconfig.good" >"$tmp/cfg/sdkconfig.nousb"
expect_fail "formal config rejects a console that is not on USB" \
  "$repo/scripts/verify-formal-config.sh" "$tmp/cfg" "$tmp/cfg/sdkconfig.nousb"
# tests/device builds the same configuration with software-controlled buttons.
printf 'app RLCD-TEST-HOOKS-DO-NOT-RELEASE app' >"$tmp/cfg/layout_carousel.bin"
expect_fail "formal config rejects an image with the test hooks" \
  "$repo/scripts/verify-formal-config.sh" "$tmp/cfg" "$tmp/cfg/sdkconfig.good"
printf 'app without them' >"$tmp/cfg/layout_carousel.bin"
expect_pass "formal config accepts an image without them" \
  "$repo/scripts/verify-formal-config.sh" "$tmp/cfg" "$tmp/cfg/sdkconfig.good"
rm "$tmp/cfg/layout_carousel.bin"
mkdir -p "$tmp/cfgrepo/scripts"
cp "$repo/scripts/verify-formal-config.sh" "$tmp/cfgrepo/scripts/"
grep -v '^CONFIG_USJ_NO_AUTO_LS_ON_CONNECTION=' "$repo/sdkconfig.defaults" >"$tmp/cfgrepo/sdkconfig.defaults"
expect_fail "formal config rejects tracked defaults without the USB sleep guard" \
  "$tmp/cfgrepo/scripts/verify-formal-config.sh" "$tmp/cfg" "$tmp/cfg/sdkconfig.good"
printf 'CMAKE_BUILD_TYPE:STRING=Debug\n' >"$tmp/cfg/CMakeCache.txt"
expect_fail "formal config rejects non-MinSizeRel" \
  "$repo/scripts/verify-formal-config.sh" "$tmp/cfg" "$tmp/cfg/sdkconfig.good"

# --- release tag checks against a fixture repository + bare origin ---------
fixture="$tmp/fixture"
bare="$tmp/fixture-origin.git"
mkdir -p "$fixture"
git init -q --bare -b main "$bare"
(
  cd "$fixture" || exit
  git init -q -b main
  git config user.email test@example.invalid
  git config user.name test
  printf '9.9.9\n' >version.txt
  git add version.txt
  git commit -qm good
  git tag v9.9.9
  git tag v9.9.8
  git tag -a -m annotated v9.10.9
  git checkout -q --orphan side
  git rm -qrf . >/dev/null 2>&1 || true
  printf '9.9.9\n' >version.txt
  git add version.txt
  git commit -qm side
  git tag v8.8.8
  git checkout -q main
  git remote add origin "$bare"
  git push -q origin main
  git push -q origin refs/tags/v9.9.9 refs/tags/v9.9.8 refs/tags/v9.10.9 refs/tags/v8.8.8
)
tag_check() { (cd "$fixture" && "$repo/scripts/check-release-tag.sh" "$1" main); }
expect_pass "tag v9.9.9 (in history, version matches)" tag_check v9.9.9
expect_fail "tag version != version.txt" tag_check v9.9.8
expect_fail "tag not in default history" tag_check v8.8.8
expect_fail "missing tag" tag_check v7.7.7
for illegal in v9.9 9.9.9 v9.9.9-rc1 v9.9.9.1 V9.9.9 v9.9.x "v9.9.9 " ""; do
  expect_fail "illegal tag '$illegal'" tag_check "$illegal"
done
tag_check_out() { (cd "$fixture" && GITHUB_OUTPUT="$tmp/ghoutput" "$repo/scripts/check-release-tag.sh" v9.9.9 main); }
expect_pass "tag check writes outputs" tag_check_out
if grep -q '^version=9\.9\.9$' "$tmp/ghoutput" && grep -qE '^tag_sha=[0-9a-f]{40}$' "$tmp/ghoutput"; then
  pass "outputs carry version and 40-hex sha"
else
  bad "outputs carry version and 40-hex sha"
  sed 's/^/     /' "$tmp/ghoutput" 2>/dev/null || true
fi

# --- peeled tag re-check: unchanged, moved, annotated, missing -------------
pinned_sha="$(cd "$fixture" && git rev-list -n 1 v9.9.9)"
tag_unchanged() { (cd "$fixture" && "$repo/scripts/check-tag-unchanged.sh" "$1" "$2"); }
expect_pass "tag unchanged matches pinned peeled sha" tag_unchanged v9.9.9 "$pinned_sha"
annotated_commit="$(cd "$fixture" && git rev-list -n 1 v9.10.9)"
annotated_object="$(cd "$fixture" && git rev-parse v9.10.9)"
expect_pass "annotated tag resolves to peeled commit" \
  tag_unchanged v9.10.9 "$annotated_commit"
expect_fail "annotated tag object sha is not the peeled commit" \
  tag_unchanged v9.10.9 "$annotated_object"
expect_fail "tag unchanged rejects missing tag" tag_unchanged v7.7.7 "$pinned_sha"
expect_fail "tag unchanged rejects malformed expected sha" tag_unchanged v9.9.9 "deadbeef"
(
  cd "$fixture" || exit
  git commit -q --allow-empty -m moved-target
  git tag -f v9.9.9
  git push -q -f origin refs/tags/v9.9.9
)
expect_fail "tag unchanged rejects moved tag" tag_unchanged v9.9.9 "$pinned_sha"
(
  cd "$fixture" || exit
  git tag -f v9.9.9 "$pinned_sha"
  git push -q -f origin refs/tags/v9.9.9
)
expect_pass "tag unchanged passes again after tag restored" \
  tag_unchanged v9.9.9 "$pinned_sha"

# --- formal repository / dispatch-ref gate -----------------------------------
repo_gate() { # <slug> <full-ref> <is-fork>
  (cd "$fixture" \
    && RELEASE_REPO_SLUG=testowner/testrepo \
       GITHUB_REPOSITORY="$1" GITHUB_REF="$2" IS_FORK="$3" \
       "$repo/scripts/verify-release-repository.sh")
}
expect_pass "repo gate accepts formal slug on refs/heads/main" \
  repo_gate testowner/testrepo refs/heads/main false
expect_fail "repo gate rejects other repository slug" \
  repo_gate otherowner/otherrepo refs/heads/main false
expect_fail "repo gate rejects fork" \
  repo_gate testowner/testrepo refs/heads/main true
expect_fail "repo gate rejects bare ref name (not refs/heads/<default>)" \
  repo_gate testowner/testrepo main false
expect_fail "repo gate rejects non-default branch ref" \
  repo_gate testowner/testrepo refs/heads/side false
expect_fail "repo gate rejects tag ref" \
  repo_gate testowner/testrepo refs/tags/v9.9.9 false
expect_fail "repo gate rejects unset repository" \
  repo_gate "" refs/heads/main false
repo_gate_out() {
  (cd "$fixture" && RELEASE_REPO_SLUG=testowner/testrepo \
     GITHUB_REPOSITORY=testowner/testrepo GITHUB_REF=refs/heads/main IS_FORK=false \
     GITHUB_OUTPUT="$tmp/repooutput" "$repo/scripts/verify-release-repository.sh")
}
expect_pass "repo gate writes default_branch output" repo_gate_out
if grep -q '^default_branch=main$' "$tmp/repooutput"; then
  pass "repo gate output carries default_branch=main"
else
  bad "repo gate output carries default_branch=main"
  sed 's/^/     /' "$tmp/repooutput" 2>/dev/null || true
fi

# --- release-absence proof: gh --paginate --slurp listing via a stub gh -----
mkdir -p "$tmp/fakebin"
cat >"$tmp/fakebin/gh" <<'EOF'
#!/usr/bin/env python3
import json, os, sys
mode = os.environ.get("FAKE_GH_MODE", "")
args = sys.argv[1:]
log = os.environ.get("FAKE_GH_ARGV_LOG", "")
if log:
    with open(log, "a") as fh:
        fh.write(" ".join(args) + "\n")
if not args or args[0] != "api":
    print("stub gh: only 'gh api ...' is implemented", file=sys.stderr)
    sys.exit(99)
endpoint = args[-1]
if "/releases?" not in endpoint:
    print(f"stub gh: unexpected endpoint {endpoint}", file=sys.stderr)
    sys.exit(99)
def fillers(n):
    return [{"tag_name": f"v1.0.{i}", "draft": False} for i in range(n)]
# Page-mode fixtures: the pages as the server would paginate them.
# With --paginate --slurp the stub returns all pages wrapped in one
# outer array (real gh semantics); without those flags it returns
# only the first page, bare - which is exactly how a same-tag
# release on a later page becomes invisible to the caller.
PAGES = {
    "empty-list": [[]],
    "short-page-cross-draft": [[{"tag_name": "v1.0.0"}], [{"tag_name": "v9.9.9", "draft": True}]],
    "cross-page-draft": [fillers(100), [{"tag_name": "v9.9.9", "draft": True}]],
    "cross-page-public": [fillers(100), [{"tag_name": "v9.9.9", "draft": False}]],
    "partial-name": [[{"tag_name": "v9.9.99"}, {"tag_name": "9.9.9"}, {"tag_name": "v9.9.9-rc1"}]],
    "bad-structure-item": [[{"name": "no tag_name here"}]],
}
if mode in PAGES:
    if "--paginate" in args and "--slurp" in args:
        print(json.dumps(PAGES[mode]))
    else:
        print(json.dumps(PAGES[mode][0]))
    sys.exit(0)
if mode == "pagination-fail":
    sys.stdout.write('[[{"tag_name": "v1.0.0"}')
    print("dial tcp: connect: connection refused", file=sys.stderr)
    sys.exit(1)
if mode == "broken-output":
    print("not json{")
    sys.exit(0)
if mode == "no-output":
    sys.exit(0)
if mode == "empty-pages-array":
    print("[]")
    sys.exit(0)
if mode == "bad-structure-object":
    print('{"message": "Not Found"}')
    sys.exit(0)
if mode == "bad-page-type":
    print(json.dumps([{"tag_name": "v1.0.0"}]))
    sys.exit(0)
if mode == "auth-fail":
    print("gh: Bad credentials (HTTP 401)", file=sys.stderr)
    sys.exit(1)
if mode == "repo-not-accessible":
    print("gh: Repository not accessible. (HTTP 404)", file=sys.stderr)
    sys.exit(1)
print(f"stub gh: unknown FAKE_GH_MODE {mode!r}", file=sys.stderr)
sys.exit(99)
EOF
chmod +x "$tmp/fakebin/gh"
absent_check() { # <mode>
  (GITHUB_REPOSITORY=testowner/testrepo FAKE_GH_MODE="$1" \
    FAKE_GH_ARGV_LOG="$tmp/gh-argv.log" GH_BIN="$tmp/fakebin/gh" \
    "$repo/scripts/check-release-absent.sh" v9.9.9)
}
expect_pass "release absent accepts empty legitimate listing" absent_check empty-list
expect_pass "release absent accepts partial-name-only listing (exact match)" absent_check partial-name
expect_fail "release absent rejects short-page cross-page draft" absent_check short-page-cross-draft
expect_fail "release absent rejects cross-page draft" absent_check cross-page-draft
expect_fail "release absent rejects cross-page public release" absent_check cross-page-public
expect_fail "release absent rejects incomplete pagination (mid-list failure)" absent_check pagination-fail
expect_fail "release absent rejects broken output" absent_check broken-output
expect_fail "release absent rejects no output" absent_check no-output
expect_fail "release absent rejects empty pages array" absent_check empty-pages-array
expect_fail "release absent rejects non-array slurp output" absent_check bad-structure-object
expect_fail "release absent rejects non-array page" absent_check bad-page-type
expect_fail "release absent rejects item without tag_name" absent_check bad-structure-item
expect_fail "release absent rejects auth failure" absent_check auth-fail
expect_fail "release absent rejects bare-404 repository-not-accessible" absent_check repo-not-accessible

# The stub itself proves the old bug shape and the flag fix: without
# --paginate/--slurp it returns only the first (short) page, so the
# cross-page draft is invisible; the real script must -- and does --
# call gh with both flags (argv logged by the stub) and reject.
if env FAKE_GH_MODE=short-page-cross-draft "$tmp/fakebin/gh" api \
      "repos/testowner/testrepo/releases?per_page=100" >"$tmp/nopaginate.out" 2>/dev/null \
   && grep -q '"v1.0.0"' "$tmp/nopaginate.out" \
   && ! grep -q 'v9.9.9' "$tmp/nopaginate.out"; then
  pass "unpaginated stub call misses the cross-page draft (old bug shape)"
else
  bad "unpaginated stub call misses the cross-page draft (old bug shape)"
  sed 's/^/     /' "$tmp/nopaginate.out" 2>/dev/null || true
fi
rm -f "$tmp/gh-argv.log"
expect_pass "release absent check runs for argv-log proof" absent_check empty-list
if grep -q -- 'api --paginate --slurp ' "$tmp/gh-argv.log"; then
  pass "release absent check calls gh api with --paginate --slurp"
else
  bad "release absent check calls gh api with --paginate --slurp"
  sed 's/^/     /' "$tmp/gh-argv.log" 2>/dev/null || true
fi

# --- release docs follow version.txt ----------------------------------------
# The runbook once told maintainers to gate a tag on another version's
# checklist, because the version was typed into it by hand.
version="$(tr -d '[:space:]' < "$repo/version.txt")"
runbook="$repo/docs/releases/release-runbook.md"
candidate_has_gate() {
  grep -q '^## Hardware gate' "$repo/docs/releases/$version-ota-release.md"
}
runbook_names_no_version() {
  [[ -f "$runbook" ]] || return 1
  ! grep -nE 'releases/[0-9]+\.[0-9]+\.[0-9]+-ota-release\.md|[Cc]andidate:? *`?[0-9]+\.[0-9]+\.[0-9]+|commit `[0-9a-f]{7,}`' \
    <(tr '\n' ' ' < "$runbook")
}
readme_candidate_is_version() {
  local named
  named="$(sed -n 's/.*Candidate, not released: `\([0-9.]*\)`.*/\1/p' "$repo/README.md")"
  [[ -z "$named" || "$named" == "$version" ]] || { echo "README: $named, version.txt: $version"; return 1; }
}
expect_pass "version.txt has a release document with a hardware gate" candidate_has_gate
expect_pass "release runbook hard-codes no candidate" runbook_names_no_version
expect_pass "README names version.txt as the candidate" readme_candidate_is_version

if [[ "$failures" -ne 0 ]]; then
  printf '%d failure(s), %d passed\n' "$failures" "$passes" >&2
  exit 1
fi
printf 'all release-script cases passed (%d/%d)\n' "$passes" "$((passes + failures))"
