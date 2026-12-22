# Contributing

Thanks for trying this on your board. This project supports exactly one
board — the Waveshare ESP32-S3-RLCD-4.2 — so hardware claims in a pull
request need to say how they were verified on that board (see the
acceptance checklist in
[`docs/hardware/first-layout-checklist.md`](docs/hardware/first-layout-checklist.md)).

## Build and test

```bash
./scripts/bootstrap-idf.sh          # one-time ESP-IDF install
./scripts/idf.sh build              # firmware (ESP-IDF 5.5.2, LVGL 9.3.0)

./scripts/run-host-tests.sh build-host   # host + OTA-engine tests, no hardware
```

## Continuous integration

Every push and pull request (forks included) runs `.github/workflows/ci.yml`
with a read-only token and no secrets. The same steps CI runs are the
shared scripts, so reproduce failures locally before pushing:

```bash
./scripts/run-host-tests.sh build-host
./scripts/idf.sh -B build-public -DCMAKE_BUILD_TYPE=MinSizeRel build
./scripts/verify-formal-config.sh build-public
./scripts/package-release-assets.sh build-public
./scripts/verify-release-assets.sh dist "$(tr -d '[:space:]' < version.txt)"
./tests/ci/test_release_scripts.sh   # offline tests for those scripts
```

The firmware step must start from a tree with no `sdkconfig` (CI asserts
this): a leftover local `sdkconfig` makes the build quietly different
from the shipped one. The packaged output (`dist/`) is gitignored build
output — never commit it, and never attach a flash dump, NVS image, or
key file to a pull request, issue, or release. Releases are maintainer
drafts built only from an existing strict `vX.Y.Z` tag; see
[`docs/releases/release-runbook.md`](docs/releases/release-runbook.md).

Before your first flash of a board, take a full backup and keep it private
(see "Before you flash anything" in [README.md](README.md)). Never commit
or attach an `sdkconfig`, a flash dump, or any key file — all three can
carry credentials. `firmware/backups/` is gitignored for exactly that
reason.

Two things that bite silently, both detailed under "Traps" in the README:

- `sdkconfig.defaults` only applies when `sdkconfig` is first generated.
  Edit the option in `sdkconfig` directly, rebuild, and diff to confirm —
  and never delete `sdkconfig` to make a change apply; back it up first.
- `version.txt` is read at CMake configure time. Delete `build/` to force
  a reconfigure when you change it, and check the boot log's
  `App version:` line.

## Documentation changes

Docs-only pull requests are welcome. Keep claims tied to the one supported
board, mark anything unverified as unverified, and check that every
relative link resolves. Do not paste real IP/MAC addresses, SSIDs,
passwords, hostnames, or home-directory paths into docs, logs, or commit
messages — use placeholders (`<board-ip>`, `aa:bb:cc:dd:ee:ff`).

## Reporting bugs

Use the bug report template and de-identify log excerpts as it describes;
never attach a full-flash backup.
