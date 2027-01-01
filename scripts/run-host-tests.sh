#!/usr/bin/env bash
set -euo pipefail

# Builds and runs the host test suites (tests/host: pure-logic host_tests
# plus the ota_engine harness against the fake ESP-IDF layer). This is the
# one invocation CI, the release workflow, and CONTRIBUTING all share, so
# the three cannot drift apart.
#
# Usage: run-host-tests.sh [build-dir]   (default: build-host)

build_dir="${1:-build-host}"

cmake -S tests/host -B "$build_dir"
cmake --build "$build_dir" --parallel
ctest --test-dir "$build_dir" --output-on-failure
