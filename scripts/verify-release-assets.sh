#!/usr/bin/env bash
set -euo pipefail

# Verifies a packaged release-asset directory (see
# package-release-assets.sh) before anything attaches it to a release.
# CI runs this on the artifacts it just built; the release workflow's
# write job re-runs it on the artifacts it downloaded, using the script
# from the trusted default-branch checkout - the write job never
# executes code from the tagged tree. Local runs use it too, so the
# three paths judge the same bytes by the same rules.
#
# Checks, fail-closed:
#   - OTA bin is a judged ESP32-S3 layout_carousel application image
#     (offsets mirror components/ota/ota_image.cpp: magic 0xE9, chip id
#     u16 @12 == ESP32-S3, 16 MiB flash class, descriptor magic/version/
#     project), size within the 0x300000 OTA slot, descriptor version
#     exactly <version> (and equal to the tag's strict version when a
#     tag is given), and a complete ESP image (segment table fits the
#     file, 8-bit checksum valid, appended SHA-256 validation hash
#     valid - the esp_image_verify list in ESP-IDF's esp_image_format.h,
#     ESP32-S3 layout as in esptool's bin_image; a descriptor-only stub
#     with a valid first 112 bytes is not enough);
#   - each of the four zip parts has its own necessary integrity, not
#     just a matching manifest row: bootloader is a complete ESP32-S3
#     image fitting before the partition table at 0x8000, the partition
#     table is the canonical 0xC00 gen_esp32part binary (entry magics,
#     MD5 entry over the preceding entries, terminator, FF padding)
#     whose entries are exactly partitions.csv, and otadata is the
#     blank 0x2000 partition (all 0xFF, as gen_empty_partition.py
#     writes it) or carries a slot with a valid otatool CRC;
#   - its .sha256 sidecar is one line naming the exact file and matches;
#   - the first-flash zip holds exactly the four allowlisted parts plus
#     manifest and sums - no duplicates, no directories, no traversal,
#     nothing forbidden (NVS, dumps, keys, sdkconfig) - with manifest
#     offsets/sizes/hashes and sha256sums all matching the bytes, and
#     the manifest holding exactly the four distinct part names once
#     each (a duplicated row counts as a missing part, not a pass);
#   - the app inside the zip is byte-identical to the loose OTA bin
#     (both shapes came from the same build).
#
# Adaptation note on the task wording: "without NVS/dump/private keys"
# is enforced by allowlist here (an exact expected entry set), not by
# denylist alone; the forbidden-name scan is a second, explicit layer.
#
# Usage: verify-release-assets.sh <dir> <version> [tag]

if [[ $# -lt 2 || $# -gt 3 ]]; then
  printf 'usage: verify-release-assets.sh <dir> <version> [tag]\n' >&2
  exit 1
fi
dir="$1"
version="$2"
tag="${3:-}"

if [[ ! "$version" =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]]; then
  printf 'error: version %q is not strict X.Y.Z\n' "$version" >&2
  exit 1
fi
if [[ -n "$tag" && ! "$tag" =~ ^v[0-9]+\.[0-9]+\.[0-9]+$ ]]; then
  printf 'error: tag %q is not strict vX.Y.Z\n' "$tag" >&2
  exit 1
fi
if [[ -n "$tag" && "${tag#v}" != "$version" ]]; then
  printf 'error: tag %s does not match version %s\n' "$tag" "$version" >&2
  exit 1
fi

python3 - "$dir" "$version" <<'PY'
import binascii, hashlib, re, struct, sys, zipfile
from pathlib import Path

def fail(msg):
    print(f"error: {msg}", file=sys.stderr)
    sys.exit(1)

assets = Path(sys.argv[1])
version = sys.argv[2]
if not assets.is_dir():
    fail(f"{assets} is not a directory")

SLOT = 0x300000  # partitions.csv ota_0/ota_1 size; mirror of ota_release_trust
PREFIX = 112     # ota_image.hpp kImagePrefixBytes

def check_esp_image(name, data):
    # Complete ESP32-S3 v1 image, following ESP-IDF's esp_image_verify
    # check list (esp_image_format.h) in the layout esptool's bin_image
    # parses: 24-byte header (8 common + 16 extended, append_digest at
    # byte 23), segment table of (load_addr, data_len, data), padding
    # to the checksum byte at offset % 16 == 15, then the appended
    # SHA-256 over every byte before it. Deliberately only this known
    # shape - no ELF, no other chips, no generic parser.
    if len(data) < 24:
        fail(f"{name} is {len(data)} bytes, below the 24-byte ESP image header")
    if data[0] != 0xE9:
        fail(f"{name}: first byte is not the ESP image magic 0xE9")
    seg_count = data[1]
    if seg_count < 1 or seg_count > 16:
        fail(f"{name}: segment count {seg_count} is not 1..16 (descriptor-only or corrupt image)")
    if struct.unpack_from("<H", data, 12)[0] != 0x0009:
        fail(f"{name}: chip id is not ESP32-S3 (0x0009)")
    if data[23] != 1:
        fail(f"{name}: append_digest byte {data[23]} != 1 (shipped images carry a validation hash)")
    pos = 24
    checksum = 0xEF  # ESPLoader.ESP_CHECKSUM_MAGIC
    for i in range(seg_count):
        if pos + 8 > len(data):
            fail(f"{name}: truncated segment {i + 1} header at offset {pos}")
        _addr, length = struct.unpack_from("<II", data, pos)
        pos += 8
        if length == 0:
            fail(f"{name}: segment {i + 1} has zero length")
        if pos + length > len(data):
            fail(f"{name}: segment {i + 1} data ({length} bytes at {pos}) runs past end of file")
        for byte in data[pos:pos + length]:
            checksum ^= byte
        pos += length
    while pos % 16 != 15:
        if pos >= len(data):
            fail(f"{name}: truncated before the image checksum byte")
        pos += 1
    if data[pos] != checksum:
        fail(f"{name}: image checksum {data[pos]:#x} != calculated {checksum:#x}")
    pos += 1
    if pos + 32 != len(data):
        fail(f"{name}: validation hash must end the file exactly ({pos}+32 != {len(data)})")
    if hashlib.sha256(data[:pos]).digest() != data[pos:pos + 32]:
        fail(f"{name}: appended SHA-256 validation hash does not match the image bytes")

# partitions.csv as gen_esp32part.py encodes it: (name, type, subtype,
# offset, size). Type app=0/data=1; subtypes per gen_esp32part SUBTYPES
# (data: ota=0, phy=1, nvs=2, littlefs=131; app: factory=0, ota_0=16,
# ota_1=17). If partitions.csv ever moves, this list moves with it.
PARTITION_LAYOUT = [
    ("nvs", 1, 2, 0x9000, 0x6000),
    ("phy_init", 1, 1, 0xF000, 0x1000),
    ("otadata", 1, 0, 0x10000, 0x2000),
    ("factory", 0, 0, 0x20000, 0x300000),
    ("ota_0", 0, 16, 0x320000, 0x300000),
    ("ota_1", 0, 17, 0x620000, 0x300000),
    ("storage", 1, 131, 0x920000, 0x100000),
]

def check_partition_table(data):
    # gen_esp32part.py binary format: 32-byte entries (magic 0xAA50),
    # an MD5 pseudo-entry (0xEBEB + 0xFF*14 + md5 of all preceding
    # entry bytes), an all-0xFF terminator, 0xFF padding to the
    # canonical 0xC00 (MAX_PARTITION_LENGTH) total.
    name = "partition-table.bin"
    if len(data) != 0xC00:
        fail(f"{name} is {len(data)} bytes, want the canonical 0xC00 gen_esp32part size")
    digest = hashlib.md5()
    entries = []
    seen_md5 = False
    terminated = False
    for off in range(0, len(data), 32):
        entry = data[off:off + 32]
        if entry == b"\xff" * 32:
            if any(b != 0xFF for b in data[off:]):
                fail(f"{name}: non-0xFF bytes after the end-of-table marker at {off}")
            terminated = True
            break
        if entry[:2] == b"\xeb\xeb":
            if seen_md5:
                fail(f"{name}: duplicate MD5 entry at {off}")
            if entry[2:16] != b"\xff" * 14:
                fail(f"{name}: malformed MD5 entry header at {off}")
            if entry[16:] != digest.digest():
                fail(f"{name}: MD5 entry does not match the preceding entries")
            seen_md5 = True
            continue
        if entry[:2] != b"\xaa\x50":
            fail(f"{name}: bad entry magic {entry[:2].hex()} at {off}")
        digest.update(entry)
        raw_name = entry[12:28]
        try:
            pname = raw_name.split(b"\0", 1)[0].decode("ascii")
        except UnicodeDecodeError:
            fail(f"{name}: non-ASCII partition name at {off}")
        if raw_name != pname.encode() + b"\0" * (16 - len(pname)):
            fail(f"{name}: partition name at {off} is not NUL-padded canonically")
        p_off, p_size = struct.unpack_from("<II", entry, 4)
        entries.append((pname, entry[2], entry[3], p_off, p_size))
    if not terminated:
        fail(f"{name}: missing end-of-table marker")
    if not seen_md5:
        fail(f"{name}: missing MD5 checksum entry")
    if entries != PARTITION_LAYOUT:
        fail(f"{name}: entries {entries} != partitions.csv layout {PARTITION_LAYOUT}")

def check_otadata(data):
    # The blank first-flash otadata is gen_empty_partition.py output:
    # the whole 0x2000 otadata partition filled with 0xFF. Anything
    # else must carry at least one valid slot by otatool.py's rule
    # (seq != 0xFFFFFFFF and crc == crc32(seq, 0xFFFFFFFF) at +28).
    name = "ota_data_initial.bin"
    if len(data) != 0x2000:
        fail(f"{name} is {len(data)} bytes, want the 0x2000 otadata partition size")
    if set(data) == {0xFF}:
        return
    for slot in (0, 0x1000):
        seq, crc = struct.unpack_from("<I", data, slot)[0], struct.unpack_from("<I", data, slot + 28)[0]
        want = binascii.crc32(struct.pack("<I", seq), 0xFFFFFFFF) & 0xFFFFFFFF
        if seq != 0xFFFFFFFF and crc == want:
            return
    fail(f"{name}: neither blank (all 0xFF) nor carrying a valid otadata slot")
ota_name = f"layout_carousel-{version}.bin"
zip_name = f"firstflash-{version}.zip"
ota = assets / ota_name
bundle = assets / zip_name
for p in (ota, bundle):
    if not p.is_file():
        fail(f"missing {p}")
    if p.stat().st_size == 0:
        fail(f"empty {p}")

# --- OTA app: judged exactly like the device judges its first 112 bytes.
data = ota.read_bytes()
if len(data) < PREFIX:
    fail(f"{ota_name} is {len(data)} bytes, below the judgeable prefix")
if len(data) > SLOT:
    fail(f"{ota_name} is {len(data)} bytes, larger than the 0x{SLOT:x} OTA slot")
if data[0] != 0xE9:
    fail(f"{ota_name}: first byte is not the ESP image magic 0xE9")
chip_id = struct.unpack_from("<H", data, 12)[0]
if chip_id != 0x0009:
    fail(f"{ota_name}: chip id {chip_id:#x} is not ESP32-S3 (0x0009)")
if data[3] >> 4 != 4:
    fail(f"{ota_name}: flash-size class {data[3] >> 4} is not 4 (16 MiB)")
if struct.unpack_from("<I", data, 32)[0] != 0xABCD5432:
    fail(f"{ota_name}: no application descriptor (not an app image)")
def fixed(off, size):
    raw = data[off:off + size]
    return raw.split(b"\0", 1)[0].decode("ascii", "replace")
desc_version = fixed(48, 32)
project = fixed(80, 32)
if project != "layout_carousel":
    fail(f"{ota_name}: descriptor project {project!r} is not layout_carousel")
if desc_version != version:
    fail(f"{ota_name}: descriptor version {desc_version!r} != {version!r}")
# The judged prefix can be forged in a stub; the whole image must also
# be a complete ESP image (segments fit, checksum + validation hash).
check_esp_image(ota_name, data)

ota_sha = hashlib.sha256(data).hexdigest()

# --- Sidecars: one line, exact name, exact digest.
def check_sidecar(path, payload_name, digest):
    if not path.is_file():
        fail(f"missing {path}")
    lines = path.read_text().strip().splitlines()
    if len(lines) != 1:
        fail(f"{path.name}: expected exactly one line")
    m = re.fullmatch(r"([0-9a-f]{64})  ([^\s]+)", lines[0])
    if not m or m.group(2) != payload_name:
        fail(f"{path.name}: malformed sidecar (want '<sha256>  {payload_name}')")
    if m.group(1) != digest:
        fail(f"{path.name}: published hash does not match the file bytes")

check_sidecar(assets / f"{ota_name}.sha256", ota_name, ota_sha)
zip_sha = hashlib.sha256(bundle.read_bytes()).hexdigest()
check_sidecar(assets / f"{zip_name}.sha256", zip_name, zip_sha)

# --- Loose .bin files: exactly one, the OTA app. Bootloader/partition/
# otadata bytes travel only inside the zip.
loose_bins = sorted(p.name for p in assets.iterdir()
                    if p.is_file() and p.name.endswith(".bin"))
if loose_bins != [ota_name]:
    fail(f"loose .bin files {loose_bins} != [{ota_name!r}]")

# --- USB bundle zip: exact allowlist, no duplicates/dirs/traversal.
EXPECTED = {
    "bootloader.bin": "0x00000",
    "partition-table.bin": "0x08000",
    "ota_data_initial.bin": "0x10000",
    "layout_carousel.bin": "0x20000",
}
FORBIDDEN = ("nvs", "dump", "merged", ".pem", ".key", "sdkconfig",
             "backup", "secret", ".bin.json")
try:
    zf = zipfile.ZipFile(bundle)
except zipfile.BadZipFile as e:
    fail(f"{zip_name} is not a zip: {e}")
names = zf.namelist()
if len(names) != len(set(names)):
    fail(f"{zip_name}: duplicate entries {names}")
for n in names:
    if n.endswith("/") or n.startswith("/") or ".." in Path(n).parts:
        fail(f"{zip_name}: unsafe entry {n!r}")
    if any(bad in n.lower() for bad in FORBIDDEN) and n != "layout_carousel.bin":
        fail(f"{zip_name}: forbidden entry {n!r}")
want = sorted([*EXPECTED, "firstflash-manifest.tsv", "sha256sums.txt"])
if sorted(names) != want:
    fail(f"{zip_name}: entries {sorted(names)} != expected {want}")
payload = {n: zf.read(n) for n in EXPECTED}
for part_name, body in payload.items():
    if len(body) == 0:
        fail(f"{zip_name}: part {part_name} is empty")
if hashlib.sha256(payload["layout_carousel.bin"]).hexdigest() != ota_sha:
    fail("zip app is not byte-identical to the loose OTA bin (mixed builds)")
# Per-part necessary integrity. A manifest row whose size/hash merely
# describes the bytes present proves nothing about those bytes, so an
# empty bootloader or a stub partition table must fail here even when
# its manifest row is internally consistent.
check_esp_image("bootloader.bin", payload["bootloader.bin"])
if len(payload["bootloader.bin"]) > 0x8000:
    fail("bootloader.bin does not fit before the partition table at 0x8000")
check_partition_table(payload["partition-table.bin"])
check_otadata(payload["ota_data_initial.bin"])

manifest = zf.read("firstflash-manifest.tsv").decode()
if "\r" in manifest or not manifest.endswith("\n"):
    fail("firstflash-manifest.tsv: want LF lines ending with a newline")
if any(ln == "" for ln in manifest[:-1].splitlines()):
    fail("firstflash-manifest.tsv: blank line inside the manifest")
lines = manifest.strip().splitlines()
if not lines or lines[0] != "name\toffset\tsize\tsha256":
    fail("firstflash-manifest.tsv: bad header")
rows = [ln.split("\t") for ln in lines[1:]]
if len(rows) != 4:
    fail(f"firstflash-manifest.tsv: {len(rows)} rows, want 4")
row_names = [r[0] for r in rows]
if len(set(row_names)) != len(row_names):
    fail(f"firstflash-manifest.tsv: duplicate part rows {row_names} (strictly one row per part)")
if set(row_names) != set(EXPECTED):
    fail(f"firstflash-manifest.tsv: parts {sorted(row_names)} != expected {sorted(EXPECTED)} (missing or extra part)")
for row in rows:
    if len(row) != 4:
        fail(f"firstflash-manifest.tsv: malformed row {row!r}")
    name, offset, size, sha = row
    if name not in EXPECTED:
        fail(f"firstflash-manifest.tsv: unexpected part {name!r}")
    if offset != EXPECTED[name]:
        fail(f"firstflash-manifest.tsv: {name} offset {offset} != {EXPECTED[name]}")
    body = payload[name]
    if int(size) != len(body) or size != str(len(body)):
        fail(f"firstflash-manifest.tsv: {name} size {size} != {len(body)}")
    if sha != hashlib.sha256(body).hexdigest():
        fail(f"firstflash-manifest.tsv: {name} sha256 mismatch")

sums = zf.read("sha256sums.txt").decode().strip().splitlines()
if len(sums) != 4:
    fail(f"sha256sums.txt: {len(sums)} lines, want exactly 4")
sum_names = [ln.split("  ", 1)[-1] for ln in sums]
if len(set(sum_names)) != 4 or set(sum_names) != set(EXPECTED):
    fail(f"sha256sums.txt: parts {sorted(sum_names)} != expected {sorted(EXPECTED)} (duplicate or missing part)")
if sorted(sums) != sorted(
        f"{hashlib.sha256(payload[n]).hexdigest()}  {n}" for n in EXPECTED):
    fail("sha256sums.txt does not match the four payload files")

print(f"verified {ota_name} ({len(data)} bytes, sha256 {ota_sha})")
print(f"verified {zip_name}: 4 parts, manifest and sums match, "
      "app identical to the OTA bin")
PY
