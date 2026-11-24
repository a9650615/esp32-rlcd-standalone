# Standby power, round two, 2026-11-24

What `2026-08-25-standby-power.md` left open, what was found when the board was
looked at again, and the architecture it ended in. Read that file first for the
measurements and the estimator; this one does not repeat them.

## 1. Why the board "never slept"

Symptom, read off a board with 7.2 days of uptime and the cable in: every 30 s,
`power: last sleep wakeup cause 0 (0 = never slept)` across the whole log ring,
and no `light sleep held off` line, so net_log was not the holder.

**Not the cable.** The same hardware, cable in, `charging=1`, rebooted into a
profiling build slept at once: `light_sleep_counts` 1,901 at 29 s and 7,978 at
89 s, 76-81% of the time in SLEEP mode, wakeup cause 4.

**Reproduced, on hardware, with a build that has AirPlay on and a throwaway key
(the key AirPlay needs is not in this repository):** the board's own test sender
(`scripts/raop-test-sender.py`) can talk RAOP without the key. Sending an
ordinary session and then a second RTSP `SETUP` before any `TEARDOWN` gave

```
airplay: wifi power save disabled for streaming: ESP_OK     (88483)
airplay: wifi power save disabled for streaming: ESP_OK     (88573)   <- again
raop: SETUP while a session is still active - refusing
raop: RTSP close 46                                         (91521)
...no "wifi power save restored" line, ever...
app_main: power: last sleep wakeup cause 0 (0 = never slept)  (88713 and after)
pmprobe: wifi  APB_FREQ_MAX  Active 1                       (held permanently)
pmprobe: light_sleep_counts:7266  light_sleep_reject_counts:24   (88.8 s)
pmprobe: light_sleep_counts:7266  light_sleep_reject_counts:24   (119.0 s)  frozen
```

That is the live board's signature, line for line. The mechanism is in
`modules/airplay`: `disable_wifi_power_save()` read the current mode into
`g_saved_wifi_ps_mode` and set `WIFI_PS_NONE`; the restore wrote the saved value
back. A second CONNECTED before a DISCONNECTED saved `NONE` over the saved
`MIN_MODEM`, so the eventual restore wrote `NONE`. And a SETUP that fails after
CONNECTED has fired never produces a DISCONNECTED (`raop.c` tears down only a
session that reached an RTP context), so there was no restore at all. With
power save off the Wi-Fi driver holds an APB lock for good, and the CPU cannot
enter light sleep again.

What is **not** established: that this is what happened on the owner's board. Its
boot log was gone (the ring is RAM and 1.6 h long) and nothing in the surviving
ring mentions AirPlay. It is the only mechanism found that produces exactly that
signature, it is reproducible, and it is fixed structurally (below), but the
trigger on the real board was not observed. What would settle it: leave a
profiling build (`CONFIG_PM_PROFILING=y`, see section 6) running through a few
AirPlay sessions on battery; `Active 1` on the `wifi` lock after a session ends
is the answer.

Corrections to two earlier readings, because they were about to be repeated:

- "Wakeup cause 0 means never slept" is not quite what ESP-IDF reports.
  `esp_sleep_get_wakeup_cause()` reads 0 whenever the *most recent* light-sleep
  attempt was not a success (`s_light_sleep_wakeup` is reset at the start of
  every attempt). It is still the right alarm, since a sustained 0 means sleep is
  not succeeding, but a single 0 is not proof.
- The doc's "LVGL wakes 20 times a second because of a 50 ms floor" was not the
  binding cause. LVGL 9.3 pauses its own refresh timer when nothing is
  invalidated; what kept the task awake was `ui_app`'s own 100 ms timer. And the
  largest wakeup source was none of the ones listed: `board_buttons` polled both
  buttons every 10 ms, which is the ~90 light-sleep entries a second in the
  measurement above.

## 2. What changed, in the order it was worth doing

| Commit | What | Expected effect |
| --- | --- | --- |
| panel LPM, then HPM bursts | ST7305 rests in `0x39` (Low Power Mode, 1 Hz scan) instead of `0x38` (High Power Mode, 25.5 Hz). Datasheet V0.2 8.1.22/8.1.23, 8.2.3 (FRCTRL B2h: LFRA = 2 = 1 Hz). The first version left it there and the owner saw every page change as a slow left-to-right wipe: a frame written in LPM reaches the glass as the 1 Hz scan sweeps across it, which the first commit wrongly called invisible. `Display::refresh()` now switches to HPM for each flush, waits three 25.5 Hz frames, and returns to LPM, with the datasheet's 300 ms / 100 ms settle delays (7.11). | the controller stops redrawing an unchanged picture 25x a second; size of the saving is **unmeasured** (needs a battery run); the burst costs about half a second per flush |
| connectivity + clock | the radio is off unless something is due or held; one owner for the time | off most of the day; see section 3 |
| wakeups | buttons sleep until an edge; the LVGL task sleeps for what LVGL asks and is woken on demand; UI timer 100 -> 500 ms; net_log polls every 30 s with nobody connected | 90/s -> a few/s, measured in section 5 |
| AirPlay switch | settings row, persisted, default off | AirPlay's cost is chosen, not ambient |

Wi-Fi `MAX_MODEM` (the old item 2) was **not** done, on evidence: with the radio
off between windows, the association is up for tens of seconds a few dozen times
a day, and in the profiling run the `wifi` lock was held 8-18% of the *online*
time, which is not where the day's energy goes. It would add downlink latency to
exactly the windows an operator uses. The idle policy is one constant
(`kIdlePowerSave`, `wifi_manager.cpp`) if that changes.

## 3. The architecture it ended in

**One owner of whether the radio is on: `components/connectivity`.**

- A *source* names when its data is next due and does one fetch (`SourceFn`,
  returns seconds until it next matters). Registered in `app_main`: `net_log`,
  `time`, `weather`, `taiwan`, `us`, `airplay`, in that order, which is the order
  they run in a batch.
- A *hold* is somebody using the link now: the log stream, a firmware transfer,
  the rollback guard, an AirPlay session, the AirPlay switch, the settings update
  row's five-minute operator window, and the boot window. Holds are idempotent
  statements of state (`hold`, `hold_for`, `release`), never save/restore pairs.
  A timed hold lapses by itself, so a missed release costs a lapse and not a
  battery.
- **The minimum fetch unit** is `kFetchTickMs` = 10 minutes on the board's
  monotonic clock. A source's due time is rounded *up* to the next tick, so
  everything due between two ticks shares one association. Not rounded: the boot
  batch and a source made due now (`request_run`, used by the AirPlay switch),
  because a person is waiting. A source has one slot, so a repeated request
  replaces rather than queues.
- Failed association backs off 5 min doubling to 1 h, for scheduled batches only;
  a hold is never made to wait.
- The policy is `link_policy.cpp`, pure and host-tested (`test_link_policy.cpp`);
  `connectivity.cpp` is the task and the clock. `wifi_provision` implements the
  radio behind a `LinkDriver` and gained an `Offline` state. An unreachable
  network ends `Offline`; only a refused password still ends in the setup access
  point.
- Two tasks, on purpose: the radio task has an internal-RAM stack, because
  starting the radio can store PHY calibration in NVS and a task whose stack is in
  PSRAM must never touch flash; the sources run on a PSRAM-stack worker created
  per batch. The first image that did a flash write from the PSRAM stack aborted
  at boot and was rolled back by the guard, which is how this was learned.

**Cadences** (`market_schedule`, pure, tested):

- Taiwan: 5 min in the session (09:00-13:30 weekdays), one final look at the
  close + 5 min, then the next trading day's open + 5 min. The TWSE fallback waits
  for 14:30. Never more than 12 h out, so a wrong calendar heals in half a day.
- US: from the exchange's own session start in the response (no timezone table),
  30 min in session, one final look after the close, then the next weekday open as
  Taipei sees it.
- Weather: 30 min, always. It is the one source that does not go quiet overnight,
  because the OLD marker (two missed cycles) is defined against exactly this
  cadence and stays truthful; quiet hours would need that definition changed with
  them. The lever, if wanted, is `weather::kRefreshIntervalSeconds`.
- Time: soon while the clock is untrusted, every 8 h otherwise.

**One owner of the time: `net_time`.** At boot it takes the RTC if it kept time,
else the time the board last wrote to flash (hourly, and after each sync), else
the build stamp; seeds the system clock; and labels which it was (`PCF85063`,
`LAST KNOWN`, `BUILD`; `SNTP` once synced). Only the first and last are trusted
for date-dependent decisions. The UI's own seed-and-advance clock was deleted.
Why time was lost: the RTC read valid across a software restart and invalid after
a power-on reset (observed on this board), and the PCF85063 has no backup cell
fitted by default (the Waveshare FAQ says the holder takes an ML1220, not a
CR1220), so it loses its oscillator with the board's power. Fitting a rechargeable
cell would keep the RTC across power-offs; the last-known time covers the rest.

**Deleted in the same changes:** the weather, Taiwan, US and net_time monitor
tasks; `wait_for_station_ip()` and the staggers; the airplay and net_log startup
tasks; AirPlay's save-and-restore of Wi-Fi power save; the UI's clock; the
LVGL task's 50 ms floor; the buttons' 10 ms poll while idle; the net_log 200 ms
poll while nobody is connected.

## 4. How to reach a board that is offline

Offline is the default, so remote work needs a defined way in. All of them are
holds on the one owner:

1. **After any boot, 5 minutes.** A reboot is what an operator does right before
   pushing firmware or reading a log, and the rollback guard needs the network to
   prove a new image can reach it, so the guard also holds the link while it
   decides.
2. **After every scheduled batch, 30 s** (`kLingerMs`). The board announces itself
   on the 10-minute grid and waits briefly. A script can poll `GET /build` and
   push inside the window; a firmware transfer holds the link for its duration.
3. **Settings menu, update row** (BOOT held for the menu, BOOT on the row): the
   link comes up for the check and stays for 5 minutes (`kOperatorWindowMs`).
   This is the button path; it uses buttons and a row that already exist.
4. **Setup mode** (KEY held) keeps the radio, as it always did, and the portal's
   upload still works there. `link_down()` never ends setup.
5. **AirPlay switch on**: the link stays up from boot, by the owner's explicit
   choice, trading battery for discoverability.
6. **A log client** holds the link while it is connected.

Trade-off, stated plainly: a remote push to a board that is idle and offline now
waits for the next window (at most one 10-minute tick away for a scheduled batch,
a half-hour tick when only weather is due) or a button press. Recoverability is
unchanged: setup mode still takes an upload, and the guard still rolls a bad image
back, now holding the link so that "reachable" means what it says.

## 5. Measurements

All from the board, cable in, PM profiling builds (`CONFIG_PM_PROFILING=y`).
Cable in matters for nothing here except that the battery was not being drained;
every figure below is a count or a share of time, not a current.

| | Before (0.1.51, 89 s after boot, radio on) | After, first 88 s (radio on, boot window) | After, offline steady state (120 s, 11 min to 13 min after the window closed) |
| --- | --- | --- | --- |
| light-sleep entries | 7,978 = **90 /s** | 994 = **11 /s** | 9,298 -> 9,684 = **3.2 /s** |
| time in SLEEP | 81% | 79% | **91%** |
| time at CPU_MAX | 13% | 16% | **8.5%** |
| `wifi` lock held | 8% | 7% | not held, radio off |
| light sleeps rejected | 22 | 2 | 0 in the window |

- Cost of a carousel repaint (LVGL task inside `lv_timer_handler()`, render plus
  the 28 ms conversion and 10.5 ms SPI flush): **208 ms** averaged over 11
  repaints offline (150-270 ms in the first minutes), one per 12-14 s, before the
  HPM burst; 2.3 s of 120 s, about 2% of the time. Compared with the idle floor
  that is the largest single thing the firmware still does on purpose: 8.5% of
  the time at CPU_MAX against 2% attributable to repaints.
- **Not explained: about 6.5% of the time at CPU_MAX is not the carousel**, and
  core 1 leaves idle about 24 times a second at about 3 ms each (`rtos1` lock
  counts). With the radio off, no log client and no button touched, something
  periodic is running. Candidates not yet tested: a lwIP or esp_timer periodic, the
  battery/indoor samplers (small), task watchdog feeding. The next step is
  per-task run-time stats (`CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS`), which this
  work did not have the time to turn on.
- Offline behaviour as designed: after the 5-minute boot window the log shows
  `radio off` and nothing until the next 10-minute tick with something due. The
  first scheduled batch after boot ran at 40 minutes (weather's 30 minutes rounded
  up to the grid); Taiwan next-due came out at 12 h (the cap) and the US 4.7 h to
  the next session. Source durations in a batch: time 2-3 s, weather 4.5-4.8 s,
  Taiwan 1.3-4.2 s, US 2.4 s.
- Weather failed once on its first fetch after a boot (a transient `open-meteo`
  error, logged), retried at the next tick, and the OLD marker was never involved.

## 6. Instruments

- `CONFIG_PM_PROFILING=y` (off by default) makes the 30 s power line also print
  every power-management lock with its held count and time, the share of time in
  SLEEP / APB_MIN / APB_MAX / CPU_MAX, and `light_sleep_counts`. That is what found
  the wedge above and what measures the wakeup rate.
- The 30 s power line always carries `lvgl busy N ms over P passes, R repaints`:
  the time the LVGL task has spent inside `lv_timer_handler()` and how many of its
  passes were repaints (>15 ms) rather than polls. Since the HPM burst, a repaint
  includes about half a second of flush delays, so "busy" there is time held, not
  CPU.

## 7. Still unmeasured, and what needs a human

- **Battery-only %/h.** Nothing here has been run for hours on battery; every
  saving above is a wakeup or lock count, not a milliamp. A battery-only run with
  the estimator's `history:` line is the measurement, and the owner has the cable
  in or the board only just came off it.
- **The panel, again.** Idle in LPM at 1 Hz, flushes in HPM. Whether a page
  change is crisp now, and whether the resting picture has any flicker, contrast
  or ghosting cost at 1 Hz, are properties of the glass; the rollback guard cannot
  see them. If the resting picture is not acceptable, raise LFRA in the B2 byte
  (`0x03` = 2 Hz, `0x04` = 4 Hz, `0x05` = 8 Hz, which would also make a sweep
  short enough to drop the HPM burst) or return to HPM at rest.
- **Both buttons.** The buttons are now interrupt-driven with light-sleep GPIO
  wakeup. The debounce and the 2 s long press are the same filter, unchanged and
  host-tested, but nobody has pressed KEY or BOOT on this build. Press each, short
  and long, from a cold idle.
- **AirPlay with the real key.** Built and exercised only with a throwaway key
  and the keyless test sender; the real handshake is untested, and so is the
  receiver surviving the radio going down and coming back. Runtime start (the
  switch turned on after days of uptime) needs the 13.5 KB contiguous block
  `raop_create` takes (`2026-08-26-airplay-and-light-sleep-on-one-board.md`) and
  can fail on a fragmented heap; it logs and the setting stays on, and the next
  boot starts it.

## 8. Not done

- **Caching rendered pages and partial flush.** Asked for after the rest of this
  was written, and not attempted. The measurement that decides it is in section
  5 (cost of a repaint against the idle floor). The design it would need is a
  per-page input version owned by the page registry, the converted 15,000-byte
  panel buffer cached per page and version, and a way for a cache hit to skip the
  render without leaving the LVGL object tree out of step with what is on the
  glass, which is the part with real risk: label-only updates target objects that
  a skipped render would not have built.

## 9. Round three

### 9.1 "Charging" on a board that is on battery

Reported by the owner: on battery for hours, panel shows charging. Captured on the
board: `battery charging=1 (level_high=1 slope=-13.1 mV/h ... falling=0 rising=0)` at
4156 mV, the 120 mV charger offset taken off its percentage (91% shown, ~97% real),
"Charging" on the Runtime row.

Hypothesis confirmed. The rule was `rising || (level_high && !falling)`, with
"falling" meaning a slope under -20 mV/hour, a threshold sized when the board
drained at -40 mV/hour. Standby now drains a few mV/hour, so a full cell at
4.15-4.19 V never fell by 20 and read as charging as long as it stayed above
4.15 V. Section 5 of `2026-08-25-standby-power.md` describes this class; the standby
work then did it again.

There is no hardware signal. Checked against the Waveshare schematic
(`ESP32-S3-RLCD-4.2-schematic.pdf`): the ETA6098 charger's STAT pin drives the CHG
LED through a resistor and nothing else, VBUS is not sensed, and the only analogue
input from the power path is BAT_ADC on GPIO4 (the GPIO list has no charge-detect or
VBUS net). USB-Serial-JTAG can say whether a USB *host* is present, but not a wall
adapter, and it does not survive light sleep, so it is not a signal for this.

So the fix is the rule. `app_core::battery_is_charging()` is the one owner and
says charging only on positive evidence: a fresh cable step (believed in both
directions) or a slope above +60 mV/hour. A high level that has not fallen is not
evidence. Deleted: `voltage_suggests_charging`, `voltage_is_falling`,
`voltage_is_rising`, the 4150 mV and -20 mV/hour constants,
`BatteryData::direction_known`, and the history trend's say in the icon and in the
Runtime row. Stated cost: a charger holding a full cell flat reads "not charging",
which is right (current tapered to nothing, LED off); the one stretch it
under-reports is the CV taper.

Verified on the board (0.1.54, cable out, 4149-4156 mV): `charging=0`, percent
96-97% instead of 91%, and 19 minutes later with the slope fitted at -10 mV/hour:
still `charging=0`.

One loose end: the runtime estimator's `history:` line still reads `trend=1`
(Charging, +2.4 %/h) on this board. Its fit walks back from the newest slot to the
last charge, and the stored history contains the false-charging era, including the
one-off 91% to 97% step this fix produced when the offset stopped being subtracted.
It is decaying (3.43 to 2.39 to 2.37 %/h) as discharge slots accumulate, and the
Runtime row shows "--" meanwhile rather than a stale "Charging". It should be
checked again after a few hours; if it does not clear, the stored history from
before this fix should be discarded.

### 9.2 What is actually running when the board is "idle" (per-task stats)

`CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS=y` (with trace facility and the stats
formatting functions) is now a measuring option next to `CONFIG_PM_PROFILING`; the
power line prints one line per task. Offline, 19 minutes:

| | share of wall time |
| --- | --- |
| IDLE1 | 99.98% (core 1 ran nothing) |
| IDLE0 | 97.4% |
| LVGL | 1.71% (30 repaints in 363 s at about 240 ms of CPU each) |
| battery_monitor | 0.87%, which is the profiling dump's own log lines in that task |
| everything else | under 0.03% each |

Tasks account for about 1.3% of two cores. The power-management table says 9.4% at
CPU_MAX. The difference is wakeups, not work: 3.3 light-sleep exits a second, of
which the LVGL task's 500 ms UI timer made 2.0 (62%), and each exit holds the CPU at
full speed for about 22 ms. The earlier "24 core-1 wakeups a second" was the idle
task leaving and entering sleep around those exits, not a core-1 task. Fixed
as far as is safe without new hooks: the UI timer is now 1 s (halving the UI's
share). The deadline-driven version, which would remove the rest, needs the tray and
media registries to announce their own changes; it is the next step.

### 9.3 Rendered-page cache and partial flush: not done

Approved this round and deliberately not built. What stopped it is not effort but
correctness, in a place this repository has been bitten before (a screen that is
silently stale is the "family of silent staleness" in the standby doc):

- A cache hit that skips the LVGL render leaves LVGL's object tree describing a
  different page from what is on the glass. Any later invalidation (a tray blip,
  a label update) would flush the stale tree over the cached frame. Making that
  safe needs a "tree is stale" state that every `lv_*`-touching path checks and that
  forces a full render, which is a change to most of `ui_app.cpp`'s timer callback.
- "The page declares its inputs" is the right owner, but a hand-written inputs hash
  per page mirrors what the renderer reads, and the first renderer change that
  forgets to update its hash produces a stale panel with no error. A generic
  alternative (hash what the renderer actually read) means rendering first, which
  defeats the point. The inputs also include everything the tray draws, and battery
  millivolts change every 30 s, so a coarse hash never hits.
- Partial flush needs LVGL in direct or partial render mode and a flush that
  respects the ST7305's 2x4-pixel block layout and its column windows; the current
  port is full-frame by construction.

What it would buy, measured: a repaint is about 240 ms of CPU (LVGL render and
the 28 ms conversion), once per 12-14 s, which is the LVGL task's 1.7% of wall
time above, and about 30% of the time the board is not asleep. That is worth doing
carefully, with a physical check of the glass for every transition, and not blind.

## 10. Building with AirPlay

The shipped build includes AirPlay (a runtime switch in the settings menu, off by
default), but `sdkconfig.defaults` does **not** turn it on: CI builds the firmware
without Apple's AirPort Express key, and `modules/airplay/CMakeLists.txt` fails
the configure step with a message naming the missing file when
`CONFIG_AIRPLAY_ENABLE=y` and the key is absent. So AirPlay is a local choice, the
same as before: put the PEM at `modules/airplay/secrets/raop_private_key.pem`
(git-ignored, mode 0600, embedded at configure time), set
`CONFIG_AIRPLAY_ENABLE=y` in the untracked `sdkconfig`, delete `build/` and build.
`git ls-files modules/airplay/secrets` must print nothing.
