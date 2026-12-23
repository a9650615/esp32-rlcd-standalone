#!/usr/bin/env bash
set -euo pipefail

# Runs a command with the pinned ESP-IDF environment sourced (IDF_PATH
# set, the IDF python - the one carrying esptool - first on PATH).
# CI steps are separate shells, so a plain `python3` in a later step
# is the runner's system python without esptool; steps that need the
# real ESP-IDF tools (esptool image_info cross-checks, gen_esp32part,
# the offline release-script tests' optional cross-check) go through
# this wrapper instead. Toolchain location mirrors scripts/idf.sh.
#
# Usage: run-with-idf-env.sh <command> [args...]

if [[ $# -lt 1 ]]; then
  printf 'usage: run-with-idf-env.sh <command> [args...]\n' >&2
  exit 1
fi

project_dir="$(cd "$(dirname "$0")/.." && pwd)"
version_file="$project_dir/.idf-version"
[[ -f "$version_file" ]] || { printf 'error: missing %s\n' "$version_file" >&2; exit 1; }
idf_version="$(cat "$version_file")"

common_dir="$(git -C "$project_dir" rev-parse --git-common-dir)"
if [[ "$common_dir" != /* ]]; then
  common_dir="$project_dir/$common_dir"
fi
main_checkout_dir="$(cd "$common_dir/.." && pwd)"
workspace_dir="$(cd "$main_checkout_dir/.." && pwd)"
idf_dir="$workspace_dir/.tools/esp-idf-$idf_version"

if [[ ! -f "$idf_dir/export.sh" ]]; then
  printf 'error: ESP-IDF is not bootstrapped; run ./scripts/bootstrap-idf.sh first\n' >&2
  exit 1
fi

# shellcheck source=/dev/null
source "$idf_dir/export.sh" >/dev/null
exec "$@"
