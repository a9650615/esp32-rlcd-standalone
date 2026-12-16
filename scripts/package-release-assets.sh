#!/usr/bin/env bash
set -euo pipefail

# Packages ONE firmware build into the two release shapes, so every path
# that ships bits (CI artifact, release-workflow draft) attaches bytes
# from the same build through the same code:
#
#   layout_carousel-<version>.bin          the OTA app image (the only
#                                          loose .bin a release carries;
#                                          the board's GitHub-release
#                                          path selects exactly this name,
#                                          see ota_release_trust.hpp)
#   layout_carousel-<version>.bin.sha256   its SHA-256
#   firstflash-<version>.zip               USB first-flash bundle: the
#                                          four parts at their documented
#                                          offsets plus firstflash-
#                                          manifest.tsv and sha256sums.txt
#                                          (built by the existing
#                                          make_first_flash_bundle.sh
#                                          allowlist script - never NVS,
#                                          never a flash dump, never a key)
#   firstflash-<version>.zip.sha256        its SHA-256
#
# Usage: package-release-assets.sh [build-dir] [version] [out-dir]
# Defaults: build-public, version from version.txt, dist/

project_dir="$(cd "$(dirname "$0")/.." && pwd)"
build_dir="${1:-build-public}"
out_dir="${3:-dist}"

version="${2:-}"
if [[ -z "$version" ]]; then
  version="$(tr -d '[:space:]' < "$project_dir/version.txt")"
fi
if [[ ! "$version" =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]]; then
  printf 'error: version %q is not strict X.Y.Z\n' "$version" >&2
  exit 1
fi
if [[ "$(tr -d '\r' < "$project_dir/version.txt" | wc -l | tr -d ' ')" != 1 &&
      -n "${2:-}" ]]; then
  printf 'error: explicit version given but %s/version.txt is not one line\n' \
    "$project_dir" >&2
  exit 1
fi

# Fail before packaging anything if the build is incomplete: a missing
# part must be a packaging error here, not a surprise in the zip.
for part in \
  "$build_dir/layout_carousel.bin" \
  "$build_dir/bootloader/bootloader.bin" \
  "$build_dir/partition_table/partition-table.bin" \
  "$build_dir/ota_data_initial.bin"; do
  if [[ ! -s "$part" ]]; then
    printf 'error: missing or empty build output %s\n' "$part" >&2
    exit 1
  fi
done

mkdir -p "$out_dir"
ota_name="layout_carousel-${version}.bin"
cp "$build_dir/layout_carousel.bin" "$out_dir/$ota_name"
(cd "$out_dir" && sha256sum "$ota_name" > "${ota_name}.sha256")

staging="$out_dir/firstflash-${version}"
rm -rf "$staging"
"$project_dir/scripts/make_first_flash_bundle.sh" \
  "$build_dir" "$version" "$staging" >/dev/null

# Deterministic zip (sorted names, fixed timestamps): the same build
# produces the same zip bytes, so a re-run is diffable instead of merely
# plausible. python3 is already a build prerequisite of this repo.
python3 - "$staging" "$out_dir/firstflash-${version}.zip" <<'PY'
import sys, zipfile
from pathlib import Path

src = Path(sys.argv[1])
dst = Path(sys.argv[2])
names = sorted(p.name for p in src.iterdir() if p.is_file())
with zipfile.ZipFile(dst, "w", compression=zipfile.ZIP_DEFLATED,
                     compresslevel=9) as zf:
    for name in names:
        info = zipfile.ZipInfo(name, date_time=(1980, 1, 1, 0, 0, 0))
        info.compress_type = zipfile.ZIP_DEFLATED
        info.external_attr = 0o644 << 16
        zf.writestr(info, (src / name).read_bytes())
PY
rm -rf "$staging"
(cd "$out_dir" && sha256sum "firstflash-${version}.zip" \
  > "firstflash-${version}.zip.sha256")

printf 'packaged from %s (version %s):\n' "$build_dir" "$version"
ls -l "$out_dir/$ota_name" "$out_dir/${ota_name}.sha256" \
  "$out_dir/firstflash-${version}.zip" \
  "$out_dir/firstflash-${version}.zip.sha256"
cat "$out_dir/${ota_name}.sha256"

if [[ -n "${GITHUB_STEP_SUMMARY:-}" ]]; then
  {
    # shellcheck disable=SC2016  # markdown backticks are literal
    printf '## Release assets (version %s)\n\n' "$version"
    printf '| Asset | SHA-256 |\n| --- | --- |\n'
    # shellcheck disable=SC2016 # literal markdown backticks
    printf '| `%s` | `%s` |\n' "$ota_name" \
      "$(cut -d' ' -f1 "$out_dir/${ota_name}.sha256")"
    # shellcheck disable=SC2016 # literal markdown backticks
    printf '| `firstflash-%s.zip` | `%s` |\n' "$version" \
      "$(cut -d' ' -f1 "$out_dir/firstflash-${version}.zip.sha256")"
    # shellcheck disable=SC2016 # literal markdown backticks
    printf '\nBoth from the same build (`%s`).\n' "$build_dir"
  } >> "$GITHUB_STEP_SUMMARY"
fi
