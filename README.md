# esp32-rlcd-standalone

A 400 × 300 monochrome information display for the Waveshare
ESP32-S3-RLCD-4.2, built to run on its own: no proxy, no cloud service, no
companion app. The board joins your Wi-Fi through its own captive portal and
fetches everything itself.

Actual screens from the existing 0.1.56 firmware, captured from the
verified board's framebuffer (what the firmware drew — not a photograph of
the reflective glass):

![Home page: clock, weather and indoor sensor tiles](docs/assets/home-0.1.56.png)
![Taiwan market page: TAIEX chart and range](docs/assets/tw-market-0.1.56.png)
![US market page: S&P 500 and NASDAQ](docs/assets/us-market-0.1.56.png)

The panel text is shown exactly as shipped: Traditional Chinese labels
(with English index names and values) — it has not been translated for
these docs. Only public market/weather values and onboard sensor readings
are visible; there is no network name, address, account, or location
information in the frames. These captures show the 0.1.56 firmware already
running on the test board during QA; they are not evidence that any newer
update candidate has been flashed or released — see
[Status](#status-what-is-released-what-is-not) for release state.
Reflective-panel contrast and legibility can only be judged on a
photograph of the glass in real light.

Separately, this older drawing is a **simulated layout mockup**, kept for
geometry reference and not a capture of any firmware:

![Home clock and Taiwan market page layouts (simulated mockup)](docs/assets/ui-layout-samples.svg)

### Screens still missing

Weather, Indoor, and the settings/update page still have no published
capture, and no page has a glass photograph yet. Suggested method for
whoever runs it: on the candidate debug build, capture each page with the
firmware's own screenshot route (`scripts/remote.sh shot`, decoded by
`scripts/decode-screenshots.py`) and pair it with a camera photograph of
the glass — the screenshot shows what was drawn, the photograph shows what
can be read. Use sample/demo data where the firmware offers it; never
capture the Setup page (its screenshot route refuses by design, because
the page shows the session password). Strip EXIF/GPS from photographs,
use generic file names, and confirm no SSID, IP address, MAC address,
account, or private feed name is visible before publishing.

## Status: what is released, what is not

- **Public release: `v0.1.2`** (git tag `v0.1.2`). Until the `v0.2.1`
  release is published, this is the version to install if you want the
  published build.
- **Final standalone release: `0.2.1`** (this tree's `version.txt`).
  Maintainer decision 2027-01-02: `0.2.1` is the last standalone
  release. After it, this line is frozen and receives security fixes
  only; new features move to the EdgeWeave board package for this
  board. See the [0.2.1 release notes](docs/releases/0.2.1-ota-release.md)
  for what changed, what was verified (host tests and the QEMU
  emulator suite), and what was not (the real-board hardware gate has
  not been run on this binary). Do not quote battery-life figures for
  it: none are claimed.

## Supported hardware — and its limits

Support is claimed for exactly one board, because the pin map, display
timing, and power behaviour below were measured on it:

- **Waveshare ESP32-S3-RLCD-4.2** — ESP32-S3-WROOM-1-N16R8, 16 MiB QIO
  flash, 8 MiB octal PSRAM, ST7305 reflective monochrome panel (native
  300 × 400, presented as 400 × 300 landscape). Onboard SHTC3 sensor,
  PCF85063 RTC, microSD, speaker amplifier, and battery sense divider.

Not supported, and not tested:

- Other RLCD or e-paper boards, other ESP32-S3 modules, and other panel
  sizes. The pin map in the board skill must not be reused for similarly
  named Touch-LCD boards.
- Touch input and a backlight. This board has neither; firmware never
  assumes them.
- The optional audio / AirPlay modules under [`modules/`](modules/README.md).
  They are Kconfig-gated, off unless you build them in, and are not part of
  the supported core install. AirPlay additionally needs a key that is not
  in this repository.

Every other feature below (data sources, buttons, OTA routes) is claimed
only as verified on this board; the acceptance checklist in
[`docs/hardware/first-layout-checklist.md`](docs/hardware/first-layout-checklist.md)
records what has and has not been confirmed on physical hardware.

## Which firmware should I install?

There is **no verified prebuilt download for the 0.2.1 candidate yet**.
CI builds every push and pull request and keeps the packaged shapes as
short-lived run artifacts (see [Continuous integration and
releases](#continuous-integration-and-releases)), but attaching them to a
release is a separate, maintainer-run draft step that stays unpublished
until hardware acceptance passes. So:

| You want | Use |
| --- | --- |
| The published release | Tag `v0.1.2` — build from source (below), or use a `v0.1.2` release asset if one is attached to that release on GitHub |
| To test the candidate | This tree (`0.2.1`) — build from source; expect to re-flash as QA proceeds |

Building produces an app-only image, `build/layout_carousel.bin`. That file
alone is the OTA update payload; it is **not** a complete first-flash image.
A first flash also writes the bootloader, partition table, and initial
`otadata` — use the full-flash steps under [First flash](#first-flash), not
`app-flash`.

## What it does

A five-page carousel — a clock-dominant Home, Taiwan and US market pages,
weather, and indoor climate — plus a Setup page and a firmware-update page that
sit outside the rotation and appear only when they have something to say.

| Source | Where the data comes from |
| --- | --- |
| Time | SNTP, falling back to the onboard PCF85063 RTC, then to compile time |
| Indoor | Onboard SHTC3 over I²C |
| Weather | Open-Meteo, located by IP geolocation |
| Taiwan index | TWSE |
| US indices | Yahoo Finance quote endpoint |
| Battery | ADC across the board's sense divider |

Home dwells 30 s, data pages 12 s; KEY and BOOT step backward and forward, and
a manual press pauses auto-rotation for 60 s.

## The rule the UI follows

**Nothing reaches the panel as a number unless it was measured or fetched.**

This is the constraint most of the display code exists to enforce, and it is
easy to undo by accident:

- A provider with no data leaves `valid` false and the page renders `NO DATA`.
- Stale is not absent — a real reading that aged shows its real values with an
  ` OLD` marker instead of being discarded.
- TWSE publishes a daily close only, so the Taiwan chart, grid and axis are
  suppressed rather than drawing a flat line through a repeated value. The
  figures would be real but the shape invented.
- An invalid tile draws no icon. A thermometer glyph asserts a reading exists.
- The clock says which source it is using — `SYNC`, `RTC`, or `FALLBACK` — so a
  compile-time fallback is never mistaken for network time.
- Auto-rotation skips pages with nothing worth dwelling on, but never removes
  them: manual navigation still reaches every page.

## Firmware updates

All routes feed one `ota::Session`, so they share the same image checks and
the same rollback path:

- **Browser upload** — in setup mode (KEY long press, ~2 s), pick a `.bin`
  on the setup page.
- **URL pull** — give the setup page an `https://` address and the board
  downloads the image itself.
- **Settings-menu update row** (candidate) — BOOT long press opens the
  settings menu; the update row checks for, then installs, an image. This
  was started by someone holding the board, so it does not raise the
  confirmation prompt below. For a GitHub release offer (next paragraph)
  the row is pressed twice on purpose: once to check, once to install
  what the check verified.
- **LAN push** — `POST /ota` with the raw app `.bin` while the board is
  online. In a release build the board shows the offered version (read from
  the image itself, never claimed by the sender) and waits up to five
  minutes for a BOOT press; nothing is erased while it waits, and a timeout
  or rejection leaves the running firmware untouched. The development-only
  bypass that skips this prompt (`CONFIG_OTA_ALLOW_UNCONFIRMED_PUSH`) is off
  by Kconfig default and compiled out under `NDEBUG`; never enable it on a
  network you do not control.

**GitHub-release updates (candidate).** The board can check the official
repository (`a9650615/esp32-rlcd-standalone`) for its latest stable
release and install from it — via the settings-menu update row above, or
the setup page's Firmware update page. Nothing happens unattended: no
polling, no stored credentials, and installing always takes a second,
explicit press after the check. A release is only offered when it is
stable (drafts and prereleases never are), it attaches the expected app
asset named `layout_carousel-<version>.bin`, and the size and SHA-256
published in the release metadata are present and fit the update slot;
the download is then held to that published size and checksum and the
slot is armed only on an exact match. The offer itself is held on the
board — bound to that tag, asset, URL, size and digest by the device's
own check, one-time, and expired after ten minutes — and the downloaded
image's descriptor version must equal the offered tag before anything
is erased, so an older build's file re-attached under a newer tag is
refused even with a matching recomputed checksum. This is transport trust, not a
signature scheme: TLS to GitHub plus the published size/checksum bind the
bytes to what the release describes, but anyone who could publish a
release to that repository could publish a matching pair — the image
header checks above and the rollback guard remain the backstops. A
newer-but-unverified offer is reported and refused, never silently
installed. Downgrades are refused too (strictly-newer only), so e.g.
`0.2.1` will not accept the older published `v0.1.2`.

Honest status: this path is implemented and covered by host tests and
by the QEMU emulator suite (fake GitHub, simulated presses): install,
wrong-digest and truncated-download refusals, and rollback of a broken
image all pass there. It has **not** been verified end to end on real
hardware for `0.2.1` — first USB flash, a check against the real
GitHub release, install, and rollback on a physical board are still
open (see the release notes' hardware-gate list). Treat GitHub-release
update as emulator-verified but hardware-unproven, and keep the upload
routes above as your fallback.

Every route refuses a wrong file before erasing anything. The first 112
bytes decide: a JPEG dies on byte one, an image for another chip dies at
the chip id, a bootloader dies at the application descriptor, and another
project's firmware dies on the project name. Erasing a 3 MiB slot to
discover on the last byte that someone picked the wrong file is a bad
trade.

A freshly written image boots unconfirmed. It has ~30 s to prove the render
loop is actually turning and the network is reachable; if it does not, the
board rolls itself back and says `UPDATE ROLLED BACK` on the panel. It
cannot rely on the watchdog to do this — see
[the rollback note](#why-the-rollback-guard-watches-the-render-loop) below.

One limit to know, stated plainly: a failed attempt may already have
erased the *spare* (inactive) slot before the mismatch was caught. The
running firmware is never touched, the boot slot is never switched, and
the next attempt simply re-erases — but until an update succeeds there
is no second spare copy to fall back on. Keeping one would take a
staging slot this partition layout does not have.

### If an update goes wrong

Cheapest first; do not escalate straight to erasing:

1. `otadata` corrupt → the bootloader falls back to `factory` unaided.
2. App broken, USB enumerating → reflash from the host (full flash, below).
3. USB not enumerating → PWR off, then PWR on while holding BOOT for ~1 s
   to enter the ROM downloader (see [ROM download mode](#rom-download-mode)).
4. Everything else → restore your full verified backup from offset `0x0`.

A full restore also restores the NVS contents of that backup, so Wi-Fi
credentials saved after the backup will be lost and must be entered again.
**Never burn eFuses** (see [Before you flash anything](#before-you-flash-anything)):
that is the one step conversion from recoverable to bricked.

## Hardware

ESP32-S3-WROOM-1-N16R8 — 16 MiB QIO flash, 8 MiB octal PSRAM — driving an
ST7305 reflective 400 × 300 monochrome panel. Reflective means no backlight:
contrast comes from ambient light, which is why fonts and strokes are
deliberately heavy and why a full-screen repaint is visible enough to be worth
avoiding.

![Button and USB-C positions, Hardware Overview viewpoint](docs/assets/board-buttons-overview.svg)

Original simplified diagram (**not to scale**) in the viewpoint of
Waveshare's
[Hardware Overview](https://docs.waveshare.com/ESP32-S3-RLCD-4.2#hardware-overview).
Looking at that face, the three buttons sit along the top edge and USB-C is
on the left edge:

| Position (top edge, left → right) | Button | Behaviour |
| --- | --- | --- |
| Leftmost of the three | BOOT (GPIO0) | Firmware: short = next page, long press = settings menu. Hardware: held at power-on = ROM download mode (below) |
| Middle | PWR | Short press powers on, long press powers off |
| Rightmost of the three | KEY (GPIO18) | Short = previous page, long ~2 s = enter/exit setup |

BOOT has two unrelated jobs. The runtime behaviours above are firmware
behaviour once this firmware is running. The power-on job is hardware: the
ROM samples GPIO0 before any firmware starts, so holding BOOT while powering
on enters the ROM download mode instead — the firmware's long-press
settings gesture does not apply there. To identify KEY and BOOT on another
unit, press each while watching serial: they log `ui_app: button event=`.
PWR logs nothing because it is a power-circuit button, not an application
GPIO.

### ROM download mode

Use this when the board does not enumerate over USB — for a first flash or
to recover a board whose firmware will not boot:

1. Long-press PWR to power the board off.
2. Hold BOOT down.
3. Short-press PWR to power on, still holding BOOT.
4. Release BOOT once the board has powered on into download mode.
5. Leave the USB-C data cable connected and flash from the host (see
   [First flash](#first-flash)).

## Building

ESP-IDF 5.5.2 and LVGL 9.3.0, both pinned project-locally.

```bash
./scripts/bootstrap-idf.sh          # one-time, installs into .tools/
./scripts/idf.sh build

cmake -S tests/host -B build-host   # pure logic, no hardware needed
cmake --build build-host --parallel
./build-host/host_tests
```

The tracked `sdkconfig.defaults` ship the safe values: the plaintext LAN
log mirror (`CONFIG_NET_LOG_ENABLE`) and the unconfirmed LAN push bypass
(`CONFIG_OTA_ALLOW_UNCONFIRMED_PUSH`) are both off — each is a
developer-desk convenience to enable in your own generated `sdkconfig`,
never in the tracked defaults (the push bypass is also compiled out
under `NDEBUG`). If you enable either locally, edit the option in the
generated `sdkconfig`, rebuild, and diff to confirm the value landed — see
the `sdkconfig.defaults` trap under [Traps](#traps-this-board-has-already-sprung).
The battery divider trim (`CONFIG_BATTERY_CALIBRATION_PERMILLE`) is
likewise left at its untrimmed default (1000) in the tracked defaults:
calibrate it for your own board with a multimeter and set it in your
local `sdkconfig`.

## Continuous integration and releases

Every push and pull request — including from forks — runs the same
read-only CI workflow (`.github/workflows/ci.yml`, `contents: read`, no
secrets, no `pull_request_target`):

1. Host tests (`scripts/run-host-tests.sh`): the pure-logic suite plus
   the OTA engine harness against a fake ESP-IDF layer.
2. A clean firmware build from the tracked `sdkconfig.defaults` — no
   `sdkconfig` in the tree — with the pinned ESP-IDF from
   `.idf-version` (5.5.2) and `CMAKE_BUILD_TYPE=MinSizeRel`, the shipped
   configuration.
3. A formal-config gate (`scripts/verify-formal-config.sh`): the
   generated config must have the ESP32-S3/16 MiB QIO target, rollback
   on, `CONFIG_OTA_RELEASE_REPO` set to this formal repository, and
   the development switches (LAN log mirror, unconfirmed push,
   insecure TLS, AirPlay) off; the tracked defaults must select the
   size optimization, and the effective compiler argv of the key
   firmware TUs must end in `-Os` with `NDEBUG` still defined (a
   cached `MinSizeRel` alone once let ESP-IDF's default `-Og` be the
   effective flag, and a later bare `-O`/`-U` would undo either).
4. Packaging and verification from that one build
   (`scripts/package-release-assets.sh`,
   `scripts/verify-release-assets.sh`): the device descriptor version
   must equal `version.txt`, the app must fit the OTA slot, both
   shapes must carry matching SHA-256 hashes, and each of the four
   first-flash parts must pass its own format integrity (complete ESP
   images, the canonical partition table, blank-or-valid otadata)
   with the manifest binding offset/size/SHA-256 for exactly those
   four parts. CI also runs the offline release-script tests and
   cross-checks the real artifacts with ESP-IDF's own
   `esptool`/`gen_esp32part`.

CI uploads two run artifacts, retained 30 days: `layout_carousel-app`
(`layout_carousel-<version>.bin` + `.sha256` — the single OTA app asset,
never a bootloader or merged flash image) and
`layout_carousel-firstflash` (`firstflash-<version>.zip` + `.sha256` —
the four USB first-flash parts at `0x0`/`0x8000`/`0x10000`/`0x20000` with
`firstflash-manifest.tsv`; no NVS image, no flash dump, no key file).
When a run fails, the evidence is in that run's job log, at the failing
step; the run summary lists the asset hashes when packaging succeeds.

Publishing is separate and manual. A maintainer dispatches the
`Release (draft only)` workflow (`release.yml`) from the default branch
of this repository (`a9650615/esp32-rlcd-standalone`; the workflow
proves the exact slug and the complete `refs/heads/<default>` ref and
refuses anywhere else) with the name of an existing strict `vX.Y.Z` tag
whose peeled commit is in the default branch's history and whose
`version.txt` matches the tag. A read-only job re-proves that peeled
SHA around its build and tests that exact commit; only a separate
`contents: write` job, fed solely by the verified artifacts from the
same run, re-proves the peeled tag and proves (by a complete
releases listing under its push token, which can see drafts) that
no release for the tag exists, immediately before creating a
**draft** release — it never
publishes, deletes, or overwrites a release, or moves the tag, and if
the tag moved while the draft was created it fails and leaves the
unpublished draft for manual disposition. No check can make a movable
tag atomic with release creation, so the draft stays unpublished until
the hardware acceptance gate in the
[release runbook](docs/releases/release-runbook.md) passes on a real
board and the maintainer re-verifies the tag's SHA and the flashed
build's hashes; publishing is then an explicit act in the GitHub UI.

## First flash

Resolve the port by MAC rather than trusting a port number — names like
`/dev/cu.usbmodem*` are handed out in enumeration order, so another USB
serial device can take the one you meant. There is no default board: name
your board's MAC and each candidate port you own explicitly. Only the
named ports are read (each is put back with a hard reset afterwards, as
reading the MAC enters the ROM downloader), and the lookup fails unless
exactly one of them reports your MAC. Replace the placeholders below with
your own board's MAC (`esptool read_mac` prints it) and its port. If the
board does not enumerate over USB at all, put it into ROM download mode
first — see [ROM download mode](#rom-download-mode):

```bash
RLCD_BOARD_MAC=aa:bb:cc:dd:ee:ff    # yours; read it with esptool read_mac
PORT="$(./scripts/find-board-port.sh --port /dev/cu.usbmodemNNNN)"
```

Migration: earlier revisions defaulted to one development board's MAC and
discovered its port by probing every USB serial device. That default and
that scan are gone — a bare `./scripts/find-board-port.sh` now fails
closed. Pass `--port` for each port you own (repeatable, or a
space-separated `RLCD_BOARD_PORTS` list) as above; a board you cannot
name stays untouched.

The same rule applies over the network: `scripts/remote.sh` names no
default board and never sweeps the subnet. Set `RLCD_IP` to your board's
current address, or `RLCD_BOARD_MAC` to resolve it from the ARP cache —
with neither set, every subcommand refuses. (`RLCD_IP` is also how
`install-raop-key.sh` decides whether a push has a named target.)

Then, in order:

1. **Back up the whole flash first** (see
   [Before you flash anything](#before-you-flash-anything)). Keep the dump
   private: it contains NVS, including your Wi-Fi credentials. Never commit
   it or attach it to an issue. The verifier names no default backup and
   no expected hash — the manifest written beside your dump is the source
   of its SHA-256 and length, and a bare invocation now fails closed.
2. **Full flash.** This partition table (`factory` at `0x20000` plus
   `ota_0`/`ota_1`) is already the layout in `v0.1.2`, so there is no
   migration step from that release; coming from Waveshare's factory image,
   however, the table moves. Write all four ranges with `idf.py flash` —
   **not** `app-flash`, which writes only the app at the current CSV offset
   and, once `otadata` points at an OTA slot, can succeed while the board
   keeps booting the old image:

   ```bash
   ./scripts/idf.sh -p "$PORT" flash
   ```

   Confirm the build log's four ranges before trusting the command:
   bootloader at `0x0`, partition table at `0x8000`, initial `otadata` at
   `0x10000` (blank `otadata` boots `factory`), app at `0x20000`.
3. **Verify the boot you got.** In the serial log require a clean boot with
   no reset loop, QIO flash mode, 16 MiB flash and 8 MiB PSRAM detected,
   and an `App version:` line matching `version.txt`. (`version.txt` is
   read at CMake configure time only — if the version looks stale, remove
   `build/` and rebuild; never delete `sdkconfig` for this. See the traps
   below.)
4. **Provision Wi-Fi.** With no saved credentials the board starts in setup
   mode; a KEY long press (~2 s) also enters/exits it. Join the setup AP,
   scan the on-screen QR or open the portal address it shows, and submit
   your network's SSID/password there. The Setup page is what gates the
   credential form — do not share its session password, and never paste it
   into an issue.

## Before you flash anything

Take a full backup first. `firmware/backups/` is gitignored because a whole-
flash dump contains the NVS partition, and that holds your Wi-Fi credentials —
do not commit one or paste it anywhere.

```bash
BACKUP="firmware/backups/factory-full-flash-$(date +%F).bin"
python3 .agents/skills/esp32-s3-rlcd-dev/scripts/backup_factory_flash.py \
  "$BACKUP" --port "$PORT"
./scripts/verify-factory-backup.sh "$BACKUP" --manifest "$BACKUP.json"
```

`--port` is required — pass the `$PORT` resolved by MAC in
[First flash](#first-flash) (the same-board check); the backup helper never
scans for or guesses a port and refuses before any device I/O when it is
missing.

**Never burn eFuses on this board.** No Secure Boot, no flash encryption, no
`espefuse burn-*`. This is the one line between recoverable and bricked: the
ROM bootloader is in silicon and the board uses native USB Serial/JTAG, so a
corrupt partition table, a half-written app, or entirely blank flash all still
enumerate and still accept esptool. Burning `DIS_DOWNLOAD_MODE` or
`DIS_USB_SERIAL_JTAG` closes that permanently and nothing undoes it.
`espefuse summary` is read-only and safe.

Recovery ladder, cheapest first:

1. `otadata` corrupt → the bootloader falls back to `factory` unaided.
2. App broken, USB enumerating → reflash from the host.
3. USB not enumerating → PWR off, then PWR on while holding BOOT ~1 s
   (see [ROM download mode](#rom-download-mode)).
4. Everything else → restore a full verified backup from `0x0`.

## Layout

```text
components/app_core       pure snapshot, page registry, carousel, battery math
components/board_rlcd     display, LVGL port, buttons, shared I2C, SHTC3, ADC
components/ui             all rendering; knows nothing about networks
components/wifi_config    pure credential/QR/passphrase logic, host-tested
components/wifi_provision esp_wifi, NVS, captive portal; owns the AppSnapshot
components/ota            image validation, update session, rollback guard
components/net_time       the one owner of the time and its source: RTC, last known, SNTP
components/connectivity   the one owner of whether Wi-Fi is on: sources, holds, the fetch tick
components/weather        IP geolocation + Open-Meteo
components/market         TWSE + Yahoo
components/net_log        log streaming over TCP, off by default
```

Optional, Kconfig-gated capabilities that the board runs fine without - audio
today, AirPlay planned - live outside this list, in
[`modules/`](modules/README.md), which compiles out entirely when disabled.

Two rules hold this together, both learned the hard way:

**One publisher.** `wifi_provision` owns the single `AppSnapshot` behind a
mutex and is the only caller of `ui::publish_snapshot()`. Provider tasks call
its setters. A second owner would race it.

**No `lv_*` outside the LVGL thread.** Providers publish; the LVGL task
sleeps until a publish or button event wakes it, and a 1 s UI timer polls
only what cannot announce itself (carousel dwell, tray indicators, clock).
A publish that does not change page identity updates only the labels
whose text actually differs, because `lv_label_set_text` reallocates and
invalidates even for an identical string. With several providers on their own
timers this is load-bearing: an unconditional rebuild on publish cost a
watchdog lockup once.

### Why the rollback guard watches the render loop

`CONFIG_ESP_TASK_WDT_PANIC` is off here, so a hung LVGL task logs every five
seconds forever and never resets — and an image that never resets is never
rolled back by the bootloader either. A bad update would simply own the board.
So the guard takes its own evidence instead: a monotonic count of completed
`lv_timer_handler` passes, sampled across a window. Alive means confirm the
image; no movement means roll back and reboot deliberately.

## Traps this board has already sprung

- `sdkconfig.defaults` applies only when `sdkconfig` is first generated. Adding
  an option to an existing project does nothing and the build still succeeds —
  `CONFIG_LV_USE_QRCODE` was silently off while a QR feature "shipped". Edit the
  option in `sdkconfig` directly, rebuild, and diff to confirm the value landed;
  add it to `sdkconfig.defaults` as well so a fresh checkout gets it.
- **Never delete `sdkconfig` to make the above apply.** It is untracked and
  holds settings that exist nowhere else, so the loss is unrecoverable by git,
  by merging, or by rebuilding — and the build still succeeds afterwards.
  Deleting it once dropped `CONFIG_AIRPLAY_ENABLE=y`, and the only symptom was
  that the board stopped appearing in AirPlay for a day. The same class of loss
  has taken Wi-Fi credentials and endpoint tokens before, restored by hand from
  another worktree. If a regeneration is genuinely unavoidable, `cp sdkconfig
  sdkconfig.bak` first and diff the *whole* file after — checking a list of
  options taken from `sdkconfig.defaults` proves nothing, because every option
  on that list is guaranteed to survive and the ones that can be lost are
  precisely the ones absent from it.
- A worktree does not carry `sdkconfig` or gitignored secrets. A fresh worktree
  therefore builds a *quietly different firmware* than the checkout it came
  from: `CONFIG_AIRPLAY_ENABLE` reverts to `n` and
  `modules/airplay/secrets/raop_private_key.pem` is absent. That gap is
  deliberate — the key must not be committed — so treat supplying both as a
  setup step for any worktree that will flash the board, and compare
  `comm -23` on the two sorted `^CONFIG_` sets before believing a build is
  equivalent.
- `version.txt` is read only at CMake configure time. An existing `build/`
  keeps the old version through a successful build and a verified flash.
- Never build or flash while `partitions.csv` may be mid-edit. `app-flash`
  writes the app at whatever offset the current CSV declares while the device
  keeps the table it was last given.
- `LV_ASSERT_MSG` calls LVGL's assert handler, whose default body is an
  infinite loop. With `LV_USE_LOG` off, one out-of-bounds object hangs the LVGL
  task forever and the only symptom is a watchdog every five seconds. Geometry
  checks here log and continue.
- `esp_wifi_connect()` while still associated returns `ESP_ERR_WIFI_CONN` and
  silently ignores the new config. Disconnect first.
- ESP-IDF puts the query string in `req->uri`, so logging it would leak the
  setup page password.
- Anything that can fail at runtime and fall back silently needs a log line
  saying which branch it took.

More in [`.agents/skills/esp32-s3-rlcd-dev/SKILL.md`](.agents/skills/esp32-s3-rlcd-dev/SKILL.md),
design notes in [`docs/design/`](docs/design), and the physical acceptance
record in [`docs/hardware/first-layout-checklist.md`](docs/hardware/first-layout-checklist.md).

## Known limits

The firmware runs standalone with all four data sources live. What has not
been confirmed on physical hardware is tracked in the acceptance checklist
above and should not be assumed working — notably the ROM-downloader path
after the OTA partition migration and the update flow end to end from a
phone. Battery percentage depends on per-board calibration (see
[Building](#building)); with the default untrimmed value, treat the reading
as approximate.

Also note, by design in the candidate: the radio is off unless a data
source is due or something holds the link. An idle board therefore does not
answer on the network most of the time; it is reachable for five minutes
after boot, for 30 s after each scheduled fetch batch, for five minutes
after the settings-menu update row is used, while a log client is connected
or a transfer is running, and in setup mode. A board that does not answer
is usually just in one of the off windows — check the clock before assuming
it is dead.

## Reporting an issue

Open a GitHub issue using the
[bug report template](.github/ISSUE_TEMPLATE/bug_report.md). Include the
firmware version (the `App version:` boot-log line, or the git
tag/commit you built), the board (ESP32-S3-RLCD-4.2), and what you pressed,
sent, or waited for, with the expected and actual result.

**De-identify before you paste anything.** Remove, at minimum:

- Wi-Fi SSID and password, and the setup-page session password;
- IP addresses, MAC addresses, device hostnames, and your name or home
  directory paths;
- any token, key, or credential that appears in a URL or log line.

Never attach a full-flash backup. It contains the NVS partition — your
Wi-Fi credentials included — and cannot be un-shared once posted. If a log
line seems to need a value you removed, replace it with a placeholder such
as `<board-ip>` or `<ssid>` and say so in the issue.

See [CONTRIBUTING.md](CONTRIBUTING.md) before sending a pull request.

## Licence

GPL-3.0-or-later. See [LICENSE](LICENSE).

`firmware/upstream/` does **not** redistribute Waveshare's factory image:
only its provenance manifest is tracked there (source URL, pinned commit,
size, and SHA-256 in the accompanying `.json`). The image is Waveshare's
work under terms this project has not confirmed a right to redistribute,
so it is fetched from the upstream URL in that manifest — never from this
repository — when a factory restore is needed. This project's own code
and build artifacts are GPL-3.0-or-later (see [LICENSE](LICENSE)); the
optional AirPlay support under `modules/` additionally depends on a
private key that is not in this repository and is not part of the public
build.
