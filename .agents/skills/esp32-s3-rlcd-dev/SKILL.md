---
name: esp32-s3-rlcd-dev
description: Develop, build, flash, diagnose, and recover projects for the Waveshare ESP32-S3-RLCD-4.2 (ESP32-S3-WROOM-1-N16R8, ST7305 reflective LCD). Use for board bring-up, ESP-IDF or Arduino setup, LVGL/U8g2 display work, onboard peripheral integration, serial/BOOT recovery, factory firmware backup, and safe firmware restore on this exact board.
---

# ESP32-S3 RLCD Development

Develop this board from measured hardware facts and pinned first-party sources. Preserve a verified full-Flash backup before the first write.

## Keep private values out of the repo

This repository is public. Never write real device names, IP addresses, or personal data into files or commit messages; describe them in words, or use an obviously fake name or a documentation address (`192.0.2.0/24`).

## Start safely

1. Confirm the target says `ESP32-S3-RLCD-4.2`; do not reuse this pin map for similarly named Touch-LCD boards.
2. Resolve the port by MAC, never by remembering a port number: `PORT="$(RLCD_BOARD_MAC=<your-board-mac> ./scripts/find-board-port.sh --port /dev/cu.usbmodemNNNN)"`. Port names are assigned in enumeration order, so any other USB serial device can take the one you meant, and a flash aimed at the wrong target is destructive and irreversible. There is no default board in the helper: name your board's MAC and every candidate port you own explicitly, and it reads only those ports (with `read_mac --after hard_reset`, which puts each probed board back into its application). It fails unless exactly one named port reports your MAC. A board's MAC may also be its USB serial number; record yours in private notes, never in tracked files.
3. Run `esptool --port "$PORT" chip-id` and `flash-id`. Expect ESP32-S3, 16 MB Flash, and 8 MB embedded PSRAM.
4. Check for a 16,777,216-byte full dump and its SHA-256 manifest under `firmware/backups/`, then verify it against that manifest (`./scripts/verify-factory-backup.sh <your-backup.bin> --manifest <your-backup.bin>.json`). The verifier names no default backup and no built-in hash; the manifest from when the dump was taken is the source of the expected SHA-256.
5. If no verified backup exists, run the read-only helper before any build is flashed:

```bash
python3 .agents/skills/esp32-s3-rlcd-dev/scripts/backup_factory_flash.py \
  firmware/backups/factory-full-flash-$(date +%F).bin \
  --port "$PORT"
```

The helper detects Flash size, uses the ESP32-S3 ROM loader with 1 MiB chunks, creates a SHA-256 manifest, and independently rereads three samples. It never erases or writes the board. Treat dumps as sensitive because NVS can contain credentials or device data. `--port` is required: pass the `$PORT` resolved by MAC in step 2 (the same-board check above); the helper never scans for or guesses a port, and refuses before touching the device when `--port` is omitted.

## Select the development path

- Default to **ESP-IDF 5.5.x** for a maintained application, audio, power management, testing, and precise hardware control.
- Use **Arduino-ESP32 >= 3.3.0** for quick experiments or when an Arduino library is decisive.
- Use **LVGL 9.3.0** for a new structured GUI; keep **LVGL 8.3.11** only when extending the matching official example.
- Use **U8g2** for a small monochrome text/icon dashboard with minimal dependencies.
- Do not mix LVGL major-version examples, drivers, `lv_conf.h`, or libraries.

Read [references/official-development.md](references/official-development.md) before changing pins, memory configuration, display transport, audio, SD, power, or recovery behavior. It contains the complete first-party pin map, version matrix, official repo snapshot, and source links.

## Preserve the board contract

- Module: ESP32-S3-WROOM-1-N16R8; Flash QIO 16 MB; PSRAM Octal/OPI 8 MB at 80 MHz.
- Display: ST7305 monochrome reflective LCD, native 300 x 400, normally presented as 400 x 300 landscape.
- Display SPI: SCK 11, MOSI 12, DC 5, CS 40, RESET 41, TE 6; mode 0; no MISO.
- The board has no backlight and no touch controller. Never add a touch driver unless external touch hardware is explicitly added.
- Shared I2C: SDA 13, SCL 14. KEY is GPIO18 active-low; BOOT is GPIO0 active-low.
- GPIO46 enables the speaker amplifier and is also a strapping pin. Set it high only after application startup; never externally force it high during reset/download.
- microSD uses SDMMC 1-bit on CLK 38, CMD 21, D0 39. Do not silently move it onto the display SPI bus.
- Battery sense is GPIO4 / ADC1 channel 3 behind the board's onboard 3x divider. The divider reads a few percent off nominal per unit — do not trust the raw `adc_mv * 3` value as the cell voltage. Expose a calibration knob (this project's `CONFIG_BATTERY_CALIBRATION_PERMILLE`, default 1000/no-trim) so it is tuned per board with a multimeter (`1000 * multimeter_mV / reported_mV`) instead of a firmware edit. Also treat any reading below roughly 2500 mV as "no battery installed/connected," not as a real low-charge percentage — a Li-ion cell never legitimately reports that low, and showing a computed 0-ish percent for an absent battery is misleading.

## Build from official references

Pin upstream work to a commit or release. The researched snapshot is Waveshare commit `eb1f63427d735a22b9c30e22fa63ebddae1834d3`.

For ESP-IDF, start from the smallest official example that exercises the required peripheral. Use `10_FactoryProgram` as a BSP reference, not as the final application architecture. Separate board support (`display`, `i2c`, `audio`, `sd`, `buttons`, `power`) from UI and domain logic.

```bash
idf.py set-target esp32s3
idf.py build
idf.py -p "$PORT" flash monitor
```

Build/flash gates:

- With ESP-IDF 5.5.x, `CONFIG_ESPTOOLPY_FLASHMODE_QIO=y` may legitimately produce `--flash_mode dio` in generated `flash_args`; judge the post-flash serial handoff, not that argument alone. Require **all** exact QIO/Flash/PSRAM log gates in [references/official-development.md](references/official-development.md), and stop on any missing gate, reset loop, or non-QIO runtime.
- A full backup in a main checkout is not automatically present in a linked worktree. Copy/link the ignored `.bin` into the verifier's expected active-worktree relative path before running that verifier, or use the separate absolute-path size/hash check. A manifest alone is not proof that the binary exists.
- A component directory and successful project build do not prove that its sources compiled or linked. Force a clean component target build, capture object/target evidence, then require dependency, final ELF/map or runtime-call, and hardware evidence; unchanged binary size is a warning, not proof.
- A full 400 x 300 LVGL tree rendered synchronously from `app_main` can overflow ESP-IDF's 3584-byte default main-task stack even when host tests and the firmware build pass. Set `CONFIG_ESP_MAIN_TASK_STACK_SIZE=8192`, log `uxTaskGetStackHighWaterMark(nullptr)` before and after the first render, and require at least 2 KiB of measured headroom plus a clean first carousel cycle. The measured reference for this project is 4108 bytes free after the first render.

For Arduino, configure `ESP32S3 Dev Module`, USB CDC enabled, Hardware CDC/JTAG, QIO 80 MHz, 16 MB Flash, OPI PSRAM, and the official 16 MB partition scheme. Start at 921600 upload baud only if stable; lower it after a reproducible serial error.

## Design for RLCD pixels

Treat the ST7305 output as a 1-bit pixel surface, not a scaled web mockup. Use integer coordinates on the 400 x 300 landscape canvas and keep every object inside the 6 px safe margin.

- For the bundled Montserrat bitmap fonts, give each label 1 px internal padding and a height of at least `font.line_height + 2 px`. A 1 px LVGL text outline may be requested only for the 14 px small-text tier; bitmap glyphs may ignore outline styling, so the real fix for an insufficient stroke is a verified heavier 1-bit font. Do not outline medium, large, or hero numerals.
- Data polylines and mini-history lines are at least 2 px wide. Hairline separators and dotted grids may remain 1 px. Keep data strokes outside every text rectangle.
- Give each right-side tile three non-overlapping rows: title, value, detail. Derive and host-test the rectangles; do not repair overlap by relying on opaque labels or paint order.
- **`font_hero()` is ten digits and a colon.** No letters, no `%`, no space, no decimal point. Only the clock may use it. Everything else renders the missing characters as empty boxes and nothing warns - a missing glyph is neither an overflow nor an out-of-bounds object. This has bitten twice: the sensor page lost its temperature to it, and the OTA page drew `WORKING` as five boxes. Use `font_large()` when a big number needs a unit or a sign.
- Every non-ASCII character must exist in the compiled font, and the build enforces it: `scripts/check-cjk-font.py` runs on every build and fails when a string literal under `components/ui` uses a glyph the generated subset lacks. Add Chinese, run `./scripts/build-fonts.sh`, commit `components/ui/fonts/`. A missing glyph is otherwise invisible - LVGL draws an empty box and says nothing - and this project shipped 32 characters of that before the gate existed.
- Labels are `LV_LABEL_LONG_DOT`, never `LONG_CLIP`. Clipping deletes characters silently, which on a panel that otherwise refuses to show unmeasured numbers is the same class of defect: `Up to date` clipped to `pdate to date` reads as a message rather than as damage. Debug builds log every overflow with its measured and available widths, so a too-narrow box is a line of serial output rather than something to notice by eye.
- A CJK glyph is full-width - exactly 14px at font 14 - against roughly 7px for average Latin. Every box here was sized from Latin metrics, so translated strings meet the edges far sooner. The tight ones are the Setup text column (168px usable) and the market sidebar cell (108px, 66px for a value once the icon gutter is taken).

## Working without a cable

This board is developed remotely: firmware by push OTA, diagnosis by network
log, layout by screenshot endpoint. Nothing below needs USB.

```bash
RLCD_IP=<board-ip> ./scripts/remote.sh ip            # or RLCD_BOARD_MAC=<your-board-mac> to resolve from the ARP cache
RLCD_IP=<board-ip> ./scripts/remote.sh logs 60       # stream the log port for 60 s
RLCD_IP=<board-ip> ./scripts/remote.sh shot out/     # PNG of the panel right now
RLCD_IP=<board-ip> ./scripts/remote.sh push          # build/layout_carousel.bin -> the board
RLCD_IP=<board-ip> ./scripts/remote.sh restart       # reboot, and wait until it answers again
```

`remote.sh` names no default board and never sweeps the subnet: with neither `RLCD_IP` nor `RLCD_BOARD_MAC` set, every subcommand fails closed (a cold ARP cache also fails rather than probing the LAN).

`restart` is what makes startup behaviour testable without a cable - anything
restored from NVS, boot ordering, the first frame rendered. It is POST, not GET,
so a prefetch cannot fire it, and like `/shot` it does not exist in a release
build.

The upload handler blocks - for the confirmation window and then for the
transfer - and esp_http_server runs one task serially, so while it waits the
board answers nothing: no screenshot, no restart, not the root page, and
requests made during it queue invisibly and then appear to hang.

Moving /ota to a second listener on its own port was tried and **rolled back by
the board twice**. Two servers at esp_http_server's default of 7 sockets each
is 14 of CONFIG_LWIP_MAX_SOCKETS before net_log takes 2 and a TLS fetch takes
more; raising the pool to 24 and capping the second server at 4 did not save it
either, so the cause is not established. Do not retry it without first landing
`esp_reset_reason()` logging - the failure is invisible otherwise, because a
panic bypasses the log sink and the reboot takes the ring with it.

What makes the blocking tolerable is `CONFIG_OTA_ALLOW_UNCONFIRMED_PUSH`: with
no confirmation to wait for, the block is one 1.5 MB transfer rather than five
minutes. Turning confirmation back on brings the five-minute blackout back.

Whether a push needs a button press depends on
`CONFIG_OTA_ALLOW_UNCONFIRMED_PUSH`, which this repo's `sdkconfig.defaults`
turns **on**. With it on a push installs immediately; with it off the board
shows `0.1.2 -> 0.1.4` and waits five minutes for BOOT.

The prompt is the only authorisation a push has - the endpoint is not
password-gated and listens whenever the board is online - so understand what
the bypass removes: anyone who can reach port 8032 can replace the firmware
with no interaction. That is fine on a development desk and nowhere else. Two
things stop it escaping, and neither may be removed: the Kconfig default is
`n`, and the code is additionally compiled out under `NDEBUG`, so a release
build has no bypass whatever the config says.

The offered version shown on the prompt is read from the image's own
descriptor, never from what the pusher claims. Keep it that way - that string
appears on the screen whose entire job is authorising the sender, so a
self-declared version is a version an attacker chooses.

A pushed image must both **render** and **be reachable** before the guard marks
it valid, and is rolled back otherwise. Rendering alone was the whole test once
and it misses the failure that ends remote development: an image that draws
perfectly and has broken its own networking accepts itself and can never be
talked to again. Do not relax this back to a liveness-only check - the two
directions are not symmetric. Too strict costs a re-push; too lenient costs a
trip to the board with a cable.

Three traps this arrangement has already hit:

- **`timeout` is GNU coreutils and macOS does not ship it.** `timeout N nc ...`
  fails as "command not found" with the whole line quoted back, which reads like
  a syntax error. `nc -w` is not the fix either - it measures idle time, which
  never elapses against a board that logs every few seconds. Background the
  reader and kill it.
- **net_log takes its ring mutex with a zero-tick try-lock**, so a line that
  arrives while the sender holds it is dropped rather than blocking the caller.
  That is right for logging and wrong for the screenshot dump, which emits 157
  lines back to back - it cost exactly one line of a frame, and the decoder
  correctly refused to make a picture of it. The dump yields between lines now.
- **`find-board-port.sh` is a USB tool and stops the application** (see below).
  Never reach for it to answer "where is the board" - name the board to
  `remote.sh ip` with `RLCD_IP` or `RLCD_BOARD_MAC`; the MAC form reads the
  ARP table only and fails closed on a cold cache.

`CONFIG_NET_LOG_ENABLE=y` lives in `sdkconfig.defaults`, not in the component's
Kconfig default, which stays `n`. It streams every log line unauthenticated to
anyone on the LAN. The rule that keeps that survivable predates it and must
hold: the Wi-Fi password and the setup-page password are never logged.

Changing `sdkconfig.defaults` alone changes nothing - ESP-IDF only reads it when
`sdkconfig` does not exist. Delete `sdkconfig` and rebuild, then confirm the
value actually landed in the generated file before believing the build has it.

## Look at what you changed

Debug builds photograph themselves, and the picture comes back over the network:

```bash
RLCD_IP=<board-ip> ./scripts/remote.sh shot out/     # PNG of what is on the panel right now
```

That is `GET /shot`, answered on demand, and it is the only screenshot path.
`scripts/decode-screenshots.py` turns its `SHOT <base64>` output into a PNG.

It returns **403 while the setup page is showing**, deliberately: that page
prints the portal password, and a screenshot route that answered would hand it
to the whole LAN.

There used to be a second path that dumped every page into the log once per
boot. Do not bring it back. Five frames is ~115 KB of base64 against a 128 KB
retained ring, so the ring held almost nothing but pictures, every reconnect
replayed them before showing anything current, and real diagnostics were
evicted - which presented as events "missing" from captures that had in fact
recorded them.

Use it for anything about arrangement: clipping, overlap, alignment, a value that never arrived, a page still carrying another page's content. Three defects that no geometry check could see were found in the first two captures - a temperature rendered in a digits-only font and coming out as an empty box, a sensor page still drawing a market sidebar, and seven forecast columns all truncated to `Thun...`.

It is not a substitute for looking at the board. The PNG is what was drawn, not what the panel shows: stroke weight, contrast in real light, glyph legibility at distance and ghosting are properties of a reflective display and only a photograph settles them. Screenshots answer "is this laid out correctly", photographs answer "can this be read".

The capture is taken at the LVGL flush and waits for the flush completing the bottom-right corner. A full-screen redraw arrives as several flushes across several handler passes, so reading one tick after the render returns a frame two page transitions stale - which looks like a working tool producing wrong pictures.

So a display change is accepted on both: screenshots for every page, and a photograph of every page checking glyph strokes, contrast, diagonal continuity, stale pixels and a complete carousel wrap.

## Push firmware over the network

The upload endpoint listens whenever the board is online, so nothing has to be
pressed to make a push possible:

```bash
curl -X POST --data-binary @build/layout_carousel.bin http://<board-ip>/ota
```

The board then shows `UPDATE OFFERED`, the pushing machine's address, and
`KEY cancel  accept BOOT`. Press BOOT within five minutes - long enough to
start the push from another room and then walk to the board, which is the
actual situation. Nothing is erased and nothing is written while it waits, so a
rejection or a timeout leaves the running firmware untouched. Verified both
ways: accepted in 12 s, written to `ota_0`, rebooted into it; and left
unanswered, releasing at the timeout with `Not confirmed on the device` and the
running image intact.

That prompt is the authorisation. Do not add a way to skip it - a device that
reflashes itself because a request arrived is one anyone on the LAN can
reflash. The session password is the alternative and only exists during setup
mode.

Two things this arrangement depends on, both easy to undo by accident:

- `constant_time_equal("", "")` is true, and the session password is cleared
  once connected. Every check must go through `portal_password_ok()`, where an
  unset password authorises nothing. Without that, leaving the portal up past
  setup mode opens the Wi-Fi credential form to the whole network.
- The confirmation is a **binary** semaphore with one pending request at a
  time. A counting one banks an answer that arrived with nothing waiting and
  applies it to the next push.

### One downloader, three routes

A push, `POST /ota-url`, and the settings menu's update row all run
`ota::start_pull` into the same `ota::Session`, so they share one set of header
checks, one progress screen and one rollback path. Add a fourth route by
calling `start_pull`, never by writing another download task - the copies drift
and only one of them gets fixed.

The settings row is one row doing two jobs: it checks until something is found,
then installs what it found. It does **not** raise the confirm prompt, and that
is not an oversight - the prompt exists because a push has no other
authorisation, while this install was started by someone holding the board.
Asking them to confirm the button they just pressed adds a press and no
assurance. The offer is cleared on every entry to the menu, so a URL found days
ago is re-checked rather than installed on trust.

After an OTA the board boots from `ota_0`, and `app-flash` still writes to
`factory` - see the trap under "Verify every hardware change". `idf.py flash`
avoids it without otatool: it writes `ota_data_initial.bin` at 0x10000, which
resets the boot slot to factory.

`find-board-port.sh` reads the MAC, which means entering the ROM downloader. It
hard-resets afterwards; if that ever goes back to `no_reset`, every probed
port is left with its application not running - which presents as a board that
is on USB, flashes fine, and answers neither serial nor network. It only ever
probes ports the caller named with `--port`, so no other device on the bench
is reset by a lookup.

## The radio is off by default

Wi-Fi comes up when a source is due or something holds the link (see
`docs/design/2026-11-24-standby-power-round-two.md`, section 4). For remote work
that means: a board is reachable for 5 minutes after boot, for 30 seconds after
each scheduled batch (poll `GET /build`, then push), for 5 minutes after the
settings update row is used, and for as long as a log client is connected, a
transfer is running, or setup mode is up. A board that does not answer is usually
just offline - check the clock before assuming it is dead.

## Two buttons, three contexts

The buttons change meaning with what is on screen, which is only usable because the screen says what they currently do - the bottom band carries page dots on a carousel page and a button legend on the settings menu. Keep that pairing: a context that reassigns a button without saying so is worse than one that offers less.

| | KEY (GPIO18, middle) | BOOT (GPIO0, right) |
| --- | --- | --- |
| Carousel | short: previous page, long ~2s: Wi-Fi setup | short: next page, long ~2s: settings menu |
| Settings menu | short: next item, long: leave | short: select |
| Writing flash | ignored | ignored |

Both are active-low and emit once after a debounced release; a long press suppresses its own release so one press never means two things. BOOT long presses are safe despite GPIO0 being the download strap - the strap is sampled at reset, not while running - but GPIO0 must still stay input-only with a pull-up, and must never be driven or initialised early in a way that can block ROM download recovery.

The measured layout values, photo-derived failure modes, and acceptance checklist are in [references/official-development.md](references/official-development.md).

## Verify every hardware change

After flashing, capture evidence for:

1. clean serial boot without reset loops or memory errors;
2. detected 16 MB Flash and 8 MB PSRAM;
3. a full display refresh with correct orientation and monochrome mapping;
4. KEY and BOOT application input behavior;
5. I2C discovery/read of the peripherals touched by the change;
6. battery ADC, audio, RTC, or SD smoke tests when those subsystems changed.

Capture serial non-interactively rather than attaching a monitor, so the log is a file you can grep and quote. Two traps about the interpreter, both of which cost a cycle: a system `python3` generally has no `pyserial`, and `python` is not an `idf.py` action, so `./scripts/idf.sh python foo.py` fails with `No rule to make target 'python'`. Source the environment and use the interpreter it puts on PATH, rather than hardcoding a version-specific path under `~/.espressif`:

```bash
source .tools/esp-idf/export.sh >/dev/null
python capture.py "$PORT" 55
```

For the same reason, invoke esptool as `python -m esptool`: the console script has been named both `esptool.py` and `esptool` across ESP-IDF versions, while the module name has not moved. `scripts/find-board-port.sh` does exactly this.

For a carousel UI, observe every registered page once and the wrap back to Home. A successful Home render alone does not exercise the other renderers. Treat any stack-overflow message or software-reset loop as a failed flash even when all QIO/Flash/PSRAM gates passed.

Do not claim completion from a successful compile alone. Preserve the first failing log when diagnosing USB, PSRAM, LVGL, or peripheral issues.

`sdkconfig.defaults` is applied only when `sdkconfig` is first generated. Adding an option to the defaults file does nothing to an existing `sdkconfig`, and the build still succeeds, so a feature guarded by `#if CONFIG_...` is silently compiled out. This bit `CONFIG_LV_USE_QRCODE`: the build passed, the binary flashed, and the QR simply never existed. After adding any `sdkconfig.defaults` entry, grep the generated `sdkconfig` to confirm the value actually landed; `sdkconfig` is gitignored and regenerating it (delete, rebuild) is safe, but diff the regenerated file against the old one to prove the flash/PSRAM/partition/stack settings survived.

`version.txt` is read by CMake at configure time only. Creating or editing it does nothing to an existing `build/` directory: the build succeeds, the flash succeeds, esptool verifies the hash, and the app descriptor still carries the old version. Delete `build/` to force a reconfigure, then confirm the value in the boot log's `App version:` line before believing it. This is the same shape as the `sdkconfig.defaults` trap above.

`app-flash` writes to the `factory` offset, not to the slot the device is currently booting from. After pointing otadata at an OTA slot - during an update, or with `otatool.py switch_ota_partition` - every subsequent `app-flash` lands in a partition the bootloader will not read, and nothing warns: the write succeeds, esptool verifies its hash, the board reboots, and the old image comes back up looking exactly like a successful flash. Several rounds of "flashed and verified" can pass this way while the change under test never runs. Check `boot: Loaded app from partition at offset` in the boot log against where you wrote, or run `otatool.py erase_otadata` to return to `factory` before iterating with `app-flash`.

Once the partition table carries OTA slots, `app-flash` stops being the way to
install a build. It writes the application to `factory`, but the bootloader
boots whichever slot `otadata` selects - so the flash succeeds, esptool
verifies the hash, and the board keeps running the old firmware from `ota_0`.
The symptom is a fix that "does not work" while the boot log quietly reports
the previous version; check `App version:` or `GET /build` against what was
just built before concluding anything about the change itself. Install through
the OTA path instead (this project: `POST /ota` with the raw `.bin`), or clear
`otadata` if a factory boot is genuinely wanted.

Never build or flash while an agent or editor may be mid-edit on `partitions.csv`. `app-flash` writes only the application, at whatever offset the *current* CSV declares, while the device keeps the partition table it was last given. Moving the app from `0x10000` to `0x20000` that way produces `No bootable app partition` and a reset loop within seconds. Recovery is a full `flash` of bootloader, table, otadata and app - not an erase - but the cheaper habit is to run `git status partitions.csv` before any build you intend to flash.

A feature that can fail at runtime and fall back silently needs a log line saying which branch it took. The same session lost a cycle to a QR that was compiled out and to a battery reading that was sampled correctly but never printed, so the documented multimeter calibration procedure had no number to compare against.

## Four ways the log will lie to you

Every one of these produced a confident wrong conclusion in a single session,
and three of them produced numbers that looked like evidence.

**`grep` treats net_log captures as binary.** They contain a byte that makes
BSD grep print nothing at all and exit non-zero, which reads exactly like
"zero occurrences". Three rounds of counts were reported as 0 before this was
noticed. Always `grep -a`, and count with `grep -a ... | wc -l` rather than
`grep -c`, whose non-zero exit on no-match can also abort a command chain in
this shell.

**Port 3334 replays its whole ring buffer on connect.** A fresh capture is
full of old lines from earlier boots and earlier sessions. Five test-sender
sessions were once read back out of the ring and reported as a successful
phone test; the giveaway was that all five amplifier-on times were exactly
the tool's `--duration`. Record a marker before doing anything:

    nc <ip> 3334 > mark.log & sleep 6; kill %1
    MARK=$(grep -a -oE '^[A-Z] \([0-9]+\)' mark.log | tail -1 | tr -dc '0-9')

then read only lines whose `I (nnnnn)` timestamp exceeds `$MARK`. Run the
thing under test first and pull the ring afterwards - a live capture opened
before a session sometimes stops delivering partway through.

**Some log lines are `static`-gated and print once per boot, not once per
session.** `playback gate: first frame released` is one. Their absence in the
second session of a boot is not evidence of anything. Prefer markers that
re-arm every session, like the GPIO46 amplifier lines.

**A measurement placed before the stage that breaks things measures nothing.**
An instrument in `audio_buffer.c` reported `rms=11000` for a stream nobody
could hear, because it sat before the software volume that was scaling the
audio down. It was a true statement about the decoder and a useless one about
the speaker. Put the probe at the last point before the data leaves, and log
the parameters the stage applied, not just the samples.

## Never burn eFuses

**Do not run `espefuse` in write mode, and do not enable Secure Boot or Flash
Encryption on this board.** eFuses are one-time-programmable: nothing in
software, and no amount of reflashing, can undo a burned bit.

This matters because it is the only line between "recoverable" and "bricked."
The ESP32-S3 ROM bootloader lives in silicon, not in Flash, and this board uses
the chip's native USB Serial/JTAG rather than an external USB-serial bridge. So
a corrupt partition table, a half-written application, or an entirely blank
Flash still enumerates over USB and still accepts esptool — recovery is always
a `write-flash` away. Burning `DIS_DOWNLOAD_MODE`, `DIS_USB_SERIAL_JTAG`,
`DIS_USB_SERIAL_JTAG_DOWNLOAD_MODE`, or `DIS_PAD_JTAG` closes that door
permanently, and Secure Boot or Flash Encryption locks the device to keys that
must then never be lost.

Measured on this unit on 2026-08-16, all unburned and all still writable, which
is the state to preserve:

```text
DIS_DOWNLOAD_MODE                  False (0b0)
DIS_USB_SERIAL_JTAG                False (0b0)
DIS_USB_SERIAL_JTAG_DOWNLOAD_MODE  False (0b0)
DIS_PAD_JTAG                       False (0b0)
SECURE_BOOT_EN                     False (0b0)
SPI_BOOT_CRYPT_CNT                 0b000 (disabled)
```

`espefuse summary` is read-only and safe; use it to confirm the above before
and after any risky work. Any `espefuse burn-*` subcommand is off limits unless
the user asks for it in those words, understands it cannot be reversed, and has
a reason that outweighs losing recovery on a development board. Production
security hardening is not that reason on a board still under development.

Because of this, treat "bricked" claims sceptically and work the recovery
ladder in order rather than escalating straight to an erase:

1. `otadata` corrupt: the ROM bootloader falls back to the `factory` partition
   on its own, with no host involvement.
2. Application broken but USB enumerating: reflash from the host. A reset loop
   caused by a partition-table mismatch was recovered this way, with no button
   pressed.
3. USB not enumerating: long-press PWR off, then press PWR on while holding
   BOOT for about a second to reach the ROM downloader.
4. Everything else: restore the full verified backup from offset `0x0`.

## Recover without making damage worse

If the serial port disappears, do not erase Flash. Long-press PWR to turn off, hold BOOT, press PWR to turn on, keep BOOT held for about one second, then enumerate ports again.

Restoring or erasing is destructive. Perform it only when the user explicitly asks, after checking the selected image size and SHA-256 against its manifest.

- Restore this device's complete dump from offset `0x0` with `write-flash`, then use `verify-flash`.
- Restore the pinned Waveshare merged Factory image from offset `0x0`.
- Do not use `erase-flash` merely to fix connection trouble.
- Never use esptool `--force` against unknown Secure Boot or Flash Encryption state.

Use the exact recovery commands and pinned official Factory image hash in [references/official-development.md](references/official-development.md).
