# GitHub OTA: verified release pull

How a board gets from its first USB flash to every later update over
GitHub, and what must hold before a downloaded image may be armed.
Implemented on branch `a9650615/github-ota-verified-pull` from main
`36d05f62cee3efdb3290f74439fa25cedd0132ea` (version 0.1.56). No signature
system, no partition change, no new authority: this hardens the release
path that already existed, and leaves the manual paths as they were.

## The three routes, one write path

All firmware writes still go through `ota::Session`
(`components/ota/ota_session.{hpp,cpp}`), which opens the inactive app
slot (`esp_ota_get_next_update_partition`), runs the quiesce hooks, writes
via `esp_ota_write`, and arms via `esp_ota_end` + `esp_ota_set_boot_partition`.
The slot is erased only after the first 112 bytes pass
`inspect_image_prefix` (ESP magic, ESP32-S3 chip id, app descriptor,
project name `layout_carousel`) — a bootloader, partition table, merged
flash image, or another project's build is rejected before anything is
erased. After an armed boot, `ota_guard_task` in `main/app_main.cpp`
marks the image valid only after it both renders and is reachable, and
rolls back otherwise.

| Route | Entry | Authorisation | Checksum gate |
| --- | --- | --- | --- |
| Browser upload | `POST /ota` (portal) | On-screen BOOT confirm prompt (5 min); the unconfirmed-push bypass is development-only, defaults off in Kconfig, compiled out under `NDEBUG` | Image's own hash via `esp_ota_end` |
| Manual URL | `POST /ota-url` without `sha256`/`size` fields | Portal session password (`portal_password_ok`, unset password authorises nothing) | Image's own hash via `esp_ota_end` |
| Release install | Settings row / portal `/update` "Install this release" | Physical button (settings row) or portal password (`/update`) + explicit second press | **Published size + SHA-256, verified before arming** |

Nothing polls. No API key, token, or long-lived subscription exists in
this design: `check_latest_release()` runs only when a person presses the
settings update row or the portal's "Check now" button, and installing
always takes a second, separate press of the same row / button.

## The verified release path

1. **Check** (`ota::check_latest_release`, `components/ota/ota_release.cpp`):
   one unauthenticated HTTPS GET (certificate bundle, no stored credentials)
   to `https://api.github.com/repos/<CONFIG_OTA_RELEASE_REPO>/releases/latest`.
   The default repository is the official
   `a9650615/esp32-rlcd-standalone`.
2. **Trust gates** (`components/ota/ota_release_trust.{hpp,cpp}`, pure and
   host-tested). All must pass or the release is reported but never offered:
   - not draft, not prerelease (the `/latest` endpoint already excludes
     both; the check is repeated in code so that never becomes load-bearing);
   - an asset named exactly `layout_carousel-<tag-without-v>.bin` — not the
     first `*.bin` in JSON order, so `bootloader.bin` or a merged flash
     image attached to the same release cannot be selected;
   - the asset's `browser_download_url` under
     `https://github.com/<repo>/releases/download/`;
   - the asset's published `size` present, non-zero, and no larger than
     the next update slot (`esp_ota_get_next_update_partition`, 0x300000
     in `partitions.csv`);
   - the asset's published `digest` parses as `sha256:<64 hex>`.
   Only then is `ReleaseInfo.verified` set, and
   `update_available = verified && is_newer(tag, running)` — strictly
   newer, so a downgrade or same-version offer is refused.
3. **Offer**: the settings row or `/update` page shows the version and
   (settings row) the sanitised release notes. The offer is cleared on
   every entry to the settings menu; a stale offer must be re-checked.
4. **Install** (`ota::start_pull(url, sha256_hex, size)` →
   `pull_from_url` verified form, `components/ota/ota_pull.cpp`):
   - refused before any network traffic unless the checksum is valid hex
     and size non-zero, and the URL is on `github.com`;
   - HTTPS only, certificate bundle; each redirect's `Location` must stay
     on `github.com` or `*.githubusercontent.com` (GitHub's asset CDN),
     userinfo tricks rejected;
   - `Content-Length`, when present, must equal the published size —
     checked before the slot is erased;
   - bytes stream through the same `ota::Session` as every other route,
     with SHA-256 computed over exactly the arriving bytes, and a hard
     stop if more bytes arrive than the published size;
   - **size and SHA-256 are compared before `Session::finish()`**: only a
     byte-exact match arms the slot (`esp_ota_set_boot_partition`).
     A mismatch, a truncated download, or a mid-transfer break abandons
     the Session; the running slot is untouched and no reboot happens.
     A matching pull restarts into the new image as `PENDING_VERIFY`,
     and the existing guard/rollback decides whether it stays.

## Preserved boundaries

- **KEY into Setup unchanged.** Long-pressing KEY still opens Wi-Fi
  setup; the settings menu is still BOOT long-press. No button was
  reassigned, and nothing in this change installs without a person
  pressing something: the settings row needs two presses (check, then
  install), the portal install button sits behind the session password
  and a second press, and a browser push still needs the on-screen
  confirm unless the development bypass is compiled in.
- **Manual fallback unchanged in behaviour.** `POST /ota-url` with no
  `sha256`/`size` fields and the raw `POST /ota` upload behave exactly
  as before (HTTPS-only for URL pulls; header checks + `esp_ota_end`
  verify for all). If either verified field is present but malformed,
  the request is refused rather than silently demoted to a manual pull.
- **Rollback unchanged.** `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE`,
  `ota_guard_task`, and the render+reachability acceptance test are
  untouched. A verified-but-broken image rolls back the same way a
  pushed one does.

## What a release must look like

To be installable by this path, a stable (non-draft, non-prerelease)
GitHub release of the configured repository must attach exactly one app
artifact named `layout_carousel-<version>.bin` (version = tag without
`v`), whose GitHub-published `size` and `digest` describe the file — for
`v0.1.2` that asset is `layout_carousel-0.1.2.bin`, 1,568,368 bytes,
SHA-256 `f42084a5917e9d82c75406a3677196ec7ad6776db881b2bcad5a0e55bda5ad2c`.
Bootloader, partition-table, and merged-flash artifacts may be attached
to the same release; they are simply never selected. A release missing
the name, size, or digest is reported on the panel as not verified —
publishing those fields is the fix, not a device setting.
`CONFIG_OTA_RELEASE_ASSET_SUFFIX` is retired for this reason.

## Interaction with the public-build fix

QA's `f4e4313` (starfish worktree) gates the `!NDEBUG`-only screenshot
provider call in `main/app_main.cpp:1468` and removes the development
switches from tracked `sdkconfig.defaults`. This change touches
`app_main.cpp` only in the update-check region (lines ~340–465) and does
not touch `sdkconfig.defaults`, the confirm prompt, net_log, or any
debug route; the two patches apply cleanly together (checked with
`git merge-tree` and a cherry-pick + host-test run — see commit message).

## Verification performed

- Host tests: `cmake -S tests/host -B build-host && cmake --build
  build-host && ctest --test-dir build-host` — **391 cases, 0 failures**
  (383 before, +8 `ota_trust_*` cases covering digest parsing/eq,
  size-vs-slot, exact asset name, release-URL and redirect-host trust,
  and the real v0.1.2-vs-0.1.56 downgrade refusal).
- Firmware: `./scripts/idf.sh build` — clean; `layout_carousel.bin`
  1,648,800 bytes (< 0x300000 slot).
- Synthetic metadata replay (`/tmp/ota_gate_check.py`, mirrors the C++
  gates): real `releases/latest` payload for v0.1.2 → verified but not
  newer (no downgrade offer); prerelease/draft flag, missing/truncated
  digest, zero/oversize size, flash-image-only assets, and lookalike-repo
  URLs each refuse at the expected gate; a bootloader listed first does
  not shadow the app asset; a hypothetical v0.1.57 verifies as installable.
- Not done, by design: no device was flashed, no tag/release published,
  no online service installed, no real secret used.

## Isolated-backend hardware test plan

To exercise the release path on a real board **without** publishing a
test version to the current public release:

1. Create a throwaway private GitHub repository (the isolated backend).
   The workflow is identical to a real release: tag a *higher* test
   version than the board runs (e.g. board on 0.1.56 → test tag
   `v0.1.57`), attach `layout_carousel-0.1.57.bin` built from a tree
   whose `version.txt` says 0.1.57, and let GitHub publish its size and
   `digest` for the asset. No test artifact ever touches
   `a9650615/esp32-rlcd-standalone` releases.
2. Build the board image from the candidate tree with the repository
   re-pointed in a **local, untracked** `sdkconfig` only:
   `CONFIG_OTA_RELEASE_REPO="<owner>/<isolated-repo>"`. Tracked defaults
   keep pointing at the official repository.
3. USB-flash that image (first-flash combo), boot, join Wi-Fi.
4. Settings update row → check: expect the v0.1.57 offer (verified).
   Press again to install: expect the SHA-256-verified log line, a
   restart into `PENDING_VERIFY`, then valid at 0.1.57.
5. Failure injections, each by publishing a variant asset to the
   isolated repo and re-checking: wrong digest (expect refusal before
   arming, board still on the running version), asset truncated
   mid-download (host stops the transfer; expect refusal, running
   version unchanged), and an image that boots but does not render or
   reach the network (expect guard rollback to the previous slot).
6. Delete the isolated repository when done. Nothing about the test —
   its version, digest, or existence — is recorded in the official
   repository, and the official repository setting is never changed in
   tracked files.

## Still to verify on hardware

The first-USB-to-OTA path has **not** been exercised end to end. Pending,
in order:

1. USB-flash this build (factory slot), boot, join Wi-Fi.
2. Settings row → check: expect "Up to date (latest is v0.1.2)" — proves
   the downgrade refusal and the exact-name/digest parsing against the
   live official release.
3. Publish a test stable release (or re-point a test build's
   `CONFIG_OTA_RELEASE_REPO`) with a newer `layout_carousel-<ver>.bin`;
   settings row → check → install; expect SHA-256 verified log line,
   restart, `PENDING_VERIFY` → valid, running the new version.
4. Failure injections on that test release: wrong digest, truncated
   asset (host stops mid-download), oversize asset — expect refusal
   before arming, panel failure text, running version unchanged.
5. Arms-then-broken-image rollback: an image that boots but does not
   render/reach — expect guard rollback to the previous slot.
6. Manual fallbacks: `/ota` upload and manual `/ota-url` still install
   a known-good image; malformed `sha256` field on `/ota-url` refuses.

Until 2–3 pass on a real board, "first USB flash, then GitHub OTA" is
code-verified and synthetic-verified, not hardware-verified.
