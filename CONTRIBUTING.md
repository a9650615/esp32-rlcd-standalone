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

cmake -S tests/host -B build-host   # pure-logic host tests, no hardware
cmake --build build-host --parallel
ctest --test-dir build-host --output-on-failure
```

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
