# Running the release checklist without a person

The product's own sources, unmodified, built with a few driver calls replaced
at link time (`components/rlcd_test`, `-Wl,--wrap`). Buttons and the access
point are then under software control. `acceptance.py` uses that to walk through
the checklist in `docs/releases/`, on Espressif's ESP32-S3 emulator or on a
board that is only plugged in.

**These builds never ship.** They answer the update prompt without a person,
which is the one thing a release must not do. They live in their own ESP-IDF
project that the release build does not look at, and
`scripts/verify-formal-config.sh` rejects an application image that contains
their marker string.

## In the emulator

QEMU `esp-develop-9.2.2-20261109` or later, from
<https://github.com/espressif/qemu/releases> (check the SHA-256 there). The
20250817 build that ESP-IDF 5.5.2 installs is not good enough: it returns
shifted data in QIO mode and cannot hash from PSRAM.

```sh
mkdir -p tests/device/work
openssl req -x509 -newkey rsa:2048 -nodes -days 36500 -subj "/CN=rlcd test CA" \
  -keyout tests/device/work/ca.key -out tests/device/work/ca.pem
b() { out=$1; shift; ./scripts/run-with-idf-env.sh idf.py -C tests/device \
      -B tests/device/work/$out -DCMAKE_BUILD_TYPE=MinSizeRel "$@" build; }
b a                                            # what the board runs
b b -DPROJECT_VER=0.2.2                        # an update for it
b c -DPROJECT_VER=0.2.2 \
    -DRLCD_EXTRA_DEFAULTS=$PWD/tests/device/sdkconfig.no-network  # a broken one

export QEMU=/path/to/qemu-system-xtensa JOBS=6
./scripts/run-with-idf-env.sh python tests/device/acceptance.py             # all, about 11 min
./scripts/run-with-idf-env.sh python tests/device/acceptance.py early_boot  # one
```

It also needs `curl`, `openssl` and `socat`. Each scenario leaves its serial
log and panel frames in `work/runs/<scenario>/`, and its flash if it failed.
Raise `PROJECT_VER` once `version.txt` reaches 0.2.2.

`reply_recorded` is red in 0.2.1, and is meant to stay so until the product is
fixed: a sender that hangs up the instant it has the 403 makes the second
`setsockopt()` in ESP-IDF's `httpd_resp_send_err()` fail, and the board records
`reply_sent=no` for a reply that arrived.

What the emulator cannot show, because it does not have it: Wi-Fi radio
(Ethernet stands in for it), light sleep and power, the USB console, the panel,
the button contacts, the audio, RTC and sensor chips. A pass here is evidence
about the logic. It does not tick a hardware item.

If a scenario fails on a busy computer, compare `flash.bin` with the images
before blaming the firmware. QEMU reports a flash write finished before it is
(`m25p80.c`), and a late one makes the next boot read old boot state.

## On a board that is plugged in

Nobody has to touch it. First identify it, and keep a verified full backup, as
in the project README.

```sh
export RLCD_BOARD_MAC=... RLCD_BOARD_PORT=... RLCD_IP=...
export RLCD_FACTORY_BACKUP=... RLCD_FACTORY_BACKUP_MANIFEST=...
run() { ./scripts/run-with-idf-env.sh python tests/device/board.py "$@"; }
run plan                       # touches nothing

# The release image, from build-public
run flash release --write      # config check, backup check, write, read back
run release usb_stays timeout_awake timeout_asleep

# The same scenarios as in the emulator, over real Wi-Fi and flash:
# build board-a, board-b and board-c like a, b and c, adding -DRLCD_TARGET=board
run flash test --write
run hooks                      # power_lost_while_unproven is emulator only

run flash release --write      # always finish on the release image
```

- Reset is the USB port's reset line. It is a reset, not a power cycle.
- The saved Wi-Fi settings survive: the NVS partition is never written.
- `timeout_asleep` lets the computer suspend the USB port, so the board should
  sleep with the cable in. This needs write access to the port's `power/` files
  in sysfs. It passes only if the board's own log says it slept. **Not yet tried
  on a board**; if it fails, unplug the cable once and time the push by hand.
- The `github_*` scenarios need TCP port 8443 on this computer reachable from
  the board, and use the throwaway CA above.
- No software here can press BOOT or KEY on the release image. That is the
  point of the prompt.

None of the board commands has been run on hardware yet.
