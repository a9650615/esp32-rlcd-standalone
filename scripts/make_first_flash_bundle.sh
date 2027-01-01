#!/bin/sh
# Packages the four-part USB first-flash bundle from a build directory:
# bootloader @0x0, partition table @0x8000, initial otadata @0x10000,
# app @0x20000 - exactly the parts esptool's flash_args writes, nothing
# else (no NVS image, no flash dump, no merged binary). Writes a TSV
# manifest (name, offset, size, sha256) and a sha256sums file, then
# verifies the sums round-trip before succeeding.
#
# Usage: make_first_flash_bundle.sh <build-dir> <version> <out-dir>
set -eu

src=${1:?build dir}
version=${2:?version}
out=${3:?out dir}

mkdir -p "$out"

# name|offset|source-path-in-build-dir - the explicit allowlist. Offsets
# mirror build/flash_args; if the partition layout ever moves, both move.
parts="
bootloader.bin 0x00000 bootloader/bootloader.bin
partition-table.bin 0x08000 partition_table/partition-table.bin
ota_data_initial.bin 0x10000 ota_data_initial.bin
layout_carousel.bin 0x20000 layout_carousel.bin
"

manifest="$out/firstflash-manifest.tsv"
: > "$manifest"
printf 'name\toffset\tsize\tsha256\n' >> "$manifest"

echo "$parts" | while read -r name offset relpath; do
  [ -n "$name" ] || continue
  cp "$src/$relpath" "$out/$name"
  size=$(stat -c %s "$out/$name")
  sum=$(sha256sum "$out/$name" | cut -d' ' -f1)
  printf '%s\t%s\t%s\t%s\n' "$name" "$offset" "$size" "$sum" >> "$manifest"
done

# sha256sums over just the four payload files, verified in place.
(cd "$out" && sha256sum bootloader.bin partition-table.bin \
     ota_data_initial.bin layout_carousel.bin > sha256sums.txt \
  && sha256sum -c sha256sums.txt >/dev/null)

echo "first-flash bundle layout_carousel-${version}:"
cat "$manifest"
ls -l "$out"
