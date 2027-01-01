# OTA round-2 design: write permit, single-sequence offer, exact compatibility

Status: DESIGN ONLY. No source changes accompany this document. Base is
`ad26e65` (branch `a9650615/ota-verified-hardening`, itself derived from
candidate `4d60f49`). Input is Codex's second formal review (dispatch
`ctx_2f78bd7732be`, inbox `msg_a6fc6efc1529`): redirect/HTTPS, SHA-256
cleanup, length and version checks now pass static review; three
high-severity items still block release — cross-task mutex ownership,
display/consume offer generation mismatch, and exact board/partition
compatibility — all in code already patched twice. Per instruction this
round consolidates instead of adding another local patch.

Constraints held throughout: existing two OTA slots only (no partition
table change, no new staging slot), first-flash (USB) flow unchanged,
no security threshold loosened, manual/browser rescue paths keep their
current gates, version numbers untouched.

## Preliminary evidence (read-only, this tree + installed ESP-IDF 5.5.2)

| # | Claim | Evidence |
| --- | --- | --- |
| A1 | Cross-task mutex give is a hard defect | `ota_pull.cpp` `start_pull()` claims via LVGL/HTTP task, `pull_task` gives after failure (`ota_session.cpp:40-62` mutex; `ota_pull.cpp:467-492,508-527`). IDF `FreeRTOS-Kernel/tasks.c:5156` asserts the giver is the holder (`configASSERT(pxTCB == pxCurrentTCBs[...])`): with asserts on it aborts, with asserts off it corrupts holder accounting. |
| A2 | Browser route releases before Session destruction | `portal.cpp` handler calls `session.abort()` then `release_write_lock()` while the `Session` object (and its destructor-side `release_link()`) is still alive; the next operation's link hold can be sequenced against the dying holder's. |
| A3 | Pull request leaks on task exit | `pull_task`'s `unique_ptr<PullRequest>` is never destroyed: `vTaskDelete(nullptr)` does not run C++ destructors. One small heap leak per pull. |
| A4 | Restart timer failure restarts immediately | `portal.cpp:145-155`: `esp_timer_create` failure logs and calls `esp_restart()` inline (response dropped — the exact failure `schedule_restart` exists to avoid); `esp_timer_start_once` return is cast away and is called even when create failed (`timer == nullptr`). |
| A5 | `esp_ota_begin` can allocate a handle then fail erase | IDF `app_update/esp_ota_ops.c:175-199`: handle assigned (`*out_handle`) before `esp_partition_erase_range`; erase error returns without freeing the entry. Current `Session::open_slot` (`ota_session.cpp:130-135`) neither bounds-checks total vs slot before begin nor aborts a handle `begin` may have allocated. |
| B1 | Panel displays a bool, consume takes any generation | `ui_app.cpp:873` pending state is `(status, bool)`; drained at `ui_app.cpp:327` into `set_update_offered(bool)`; install press (`ui_app.cpp:741`) clears the bool and calls the handler; `run_update_action` then `consume_offer(0)` = *whatever is current* (`app_main.cpp:483`). A portal check publishing between panel check and press silently swaps what the press installs. |
| B2 | Generation allocated too late, publish not atomic with check | `next_check_generation()` runs at `update_check_task` start (`app_main.cpp:387`), not at the press; between check and publish another press/portal query can supersede, and the currency re-check + `publish_offer` + panel publish are three steps other work interleaves with. |
| B3 | Exits/failures do not cancel exactly their own offer | Only a fresh non-offer settings answer calls `invalidate_offer()` (`app_main.cpp:438`). Leaving the settings menu, a failed portal query (`portal.cpp:858-878` renders the failure without touching the store), and menu re-entry leave the previous offer live until expiry. Conversely `consume_offer(wrong_gen)` currently *clears* the current offer (`ota_offer.cpp:59-76`) — a stale page can kill a fresh offer. |
| C1 | No literal board-model readout exists | Board reference (`.agents/skills/esp32-s3-rlcd-dev/references/official-development.md`) lists onboard resources: ESP32-S3-WROOM-1-N16R8 module, 16 MB QIO flash, 8 MB octal PSRAM, ST7305 panel, shared I2C with known peripherals — no EEPROM, ID resistor, or model strapping. "Waveshare ESP32-S3-RLCD-4.2" is not readable from the device; pretending chip-id + project name *is* that identity is what the review rejects. |
| C2 | Real readouts do exist | Device can read at runtime: actual flash size (`esp_flash_get_size`), its own partition table (names/offsets/sizes via `esp_partition_find_*`, running/next slots via `esp_ota_*`), PSRAM size. The image prefix already judged carries the 24-byte `esp_image_header_t` (incl. flash-size class nibble at byte 4) plus app descriptor (chip id at 12, project, version — `ota_image.hpp:40-42`). |
| X1 | Release URL bound by prefix only | `ota_release.cpp:252-256` + `ota_release_trust.cpp:143-164`: any URL under `/releases/download/` passes; the exact `…/download/<tag>/<asset>` path is never compared, at query time or at pull start. |
| X2 | Redirect hops reuse one client | `ota_pull.cpp:104-127` closes and reopens on the same client; an unread redirect body can remain on a keep-alive connection and contaminate the next response (IDF `esp_http_client.c` close/reuse paths). |
| X3 | Declared zero length slips through | `ota_pull.cpp:243`: `content_length > 0` mismatch check means a declared `Content-Length: 0` is treated as "unknown" instead of refused. |
| X4 | Form-field refusal tests values, not presence | `portal.cpp:717-721`: empty `sha256=`/`size=` fields pass the manual route; presence of the field name is the stale-page signal. |
| X5 | CI builds but ships no checkable artifacts | `.github/workflows/ci.yml:22-27` builds only. No versioned app asset, no USB bundle, no manifest. `README.md:248-258` still describes developer-desk defaults and a per-unit battery trim that `f4e4313` already removed — stale text. |

## A. One handover-safe write permit

Replace the mutex with a **binary semaphore token** (no ownership):
created once and seeded with the token under the function-local-static
guard (same race-free creation as today), taken non-blocking at claim,
given at release from *any* task. Ownership becomes an explicit
protocol the code can state and tests can audit, instead of a property
the kernel enforces against us.

Permit lifecycle, identical for every route (pull manual, pull
verified, browser upload):

1. **Claim** at operation start, synchronously in the caller's task:
   `start_pull()` before task creation; `POST /ota` handler at entry.
   Refusal = immediate busy answer, no state touched.
2. **Hold** across the whole operation: download/confirm wait, Session
   lifetime, link holds, request-object lifetime.
3. **Release (failure only)**, in this exact order, each step completed
   before the next begins:
   a. transport stopped (HTTP client cleaned up, or upload recv ended);
   b. `Session` cleaned up — `abort()` *and* native destruction
      (browser handler: Session in an inner scope so its destructor,
      incl. `release_link()`, has run; pull: Session is a
      `pull_from_url` local already destroyed on return);
   c. operation-local heap released (`PullRequest` explicitly reset —
      never rely on `vTaskDelete` running destructors);
   d. operation's own link hold released;
   e. only then is the token given.
4. **Success**: token is never given. Every success path reboots
   (`esp_restart` in `pull_task`; `schedule_restart` in the browser
   handler) and the token dies with the reset. This closes the
   armed-but-not-yet-booted window.

IDF-error responsibilities folded into the same sequence:

- `Session::open_slot`: reject `total_ > slot->size` *before*
  `esp_ota_begin` (no erase spent on an impossible write; manual
  upload with unknown total keeps today's whole-partition behaviour
  bounded by `esp_ota_write` failure — unchanged).
- If `esp_ota_begin` returns error, call `esp_ota_abort(handle_)`
  whenever a handle may have been allocated (IDF assigns it before the
  erase that can fail — `esp_ota_ops.c:175-199`), guarded so a
  null/never-assigned handle is not aborted. The slot may be partially
  erased by the failed begin; that is the already-documented residual
  (running slot untouched), now also covering SDK-level erase failure.
- `schedule_restart`: check `esp_timer_start_once` return; on
  create/start failure fall back to a detached one-shot task
  (`vTaskDelay(1500 ms)` → `esp_restart`) instead of restarting inline
  mid-handler. The permit stays held either way. Timer handle reuse is
  unchanged (single-shot, reboot follows).

No new component, no API change for callers beyond the claim/release
renaming (`claim_write_permit`/`release_write_permit`).

## B. One sequence for read → publish → display → cancel → consume

Make the offer store the *only* sequence there is: every lifecycle
event is an operation on one mutex-guarded store, and display state is
a snapshot *of a store generation*, never a parallel bool.

- **Immutable snapshot.** `Offer` gains nothing mutable after publish;
  the store holds `{generation, issued_ms, Offer}`. Publishing returns
  the snapshot by value. Panels and pages render from snapshots.
- **Allocate at the trigger, before any work starts.**
  - Settings row press (LVGL thread): allocate `generation` in
    `run_update_action(false)` *before* spawning the check task; the
    task carries it. A second press allocates a newer generation and
    thereby retires the first task's answer at publish time (existing
    currency check, now keyed to trigger order rather than task-start
    order — the window in B2 closes).
  - Portal `/update` POST: allocate in the handler before querying;
    the handler runs synchronously, so allocation-to-publish is already
    atomic w.r.t. itself and only needs the same numbering.
- **Publish = store + display, paired.** Settings path: under the
  existing UI publish mutex (lock order: store mutex is never held
  while taking it — publish to store first, release, then set pending
  display snapshot `{status, generation, offered}` only if that
  generation is still current). Portal path: store publish, then page
  renders from the returned snapshot's generation.
- **Display carries its generation.** UI pending state becomes
  `{status, uint64_t generation /*0 = none*/, }`; settings menu stores
  `offered_generation_` instead of a bool. The install press passes
  *that* generation to consume. There is no consume-any-current path
  anywhere; `consume_offer(0)` semantics are deleted.
- **Consume exact-match only, and stale consume is a no-op.**
  `consume(generation)` succeeds iff generation == current && unexpired;
  success clears the store (one-time). Mismatch/expired returns empty
  and **changes nothing** — an old page or double-press can neither
  install a newer offer nor clear it (fixes B3's second half).
- **Cancel is exact-generation too.** Leaving the settings menu calls
  `cancel(generation_shown)`; a failed check cancels the generation it
  allocated (no-op if already superseded — it must not kill a newer
  offer); a fresh non-offer answer cancels its own generation and the
  display snapshot shows none. Expiry remains the backstop (10 min),
  judged at consume.
- **Portal install** already consumes by generation; unchanged except
  it now inherits the no-clear-on-mismatch property, and its
  "offer expired" page is rendered from a fresh snapshot read, never
  from form values.

Net new surface: one `cancel(generation)` store op, generation in the
UI pending struct, allocation moved to press sites. No new tasks, no
new locks (existing store mutex + UI publish mutex, fixed order:
store released before UI mutex is taken).

## C. Exact compatibility from verifiable readouts

No hardware model readout exists (C1), so "exact board identity" is
redefined honestly as a **compatibility fingerprint** with two halves,
both checked pre-erase, verified route only (manual/browser rescue
paths unchanged — they keep today's header gates and no version rule):

Device half (self-read at install time, in the verified pull before
connecting, and re-read cheaply in `Session::open_slot`):

- flash size (`esp_flash_get_size(esp_flash_default_chip)`) == the
  build's expected 16 MiB class;
- partition fingerprint: running slot and next-update slot
  (name/offset/size) plus otadata presence equal the compiled-in
  expectation generated from `partitions.csv` at build time (a small
  generated header: factory@0x20000/3 MiB, ota_0@0x320000/3 MiB,
  ota_1@0x620000/3 MiB, otadata@0x10000/8 KiB — values verified against
  today's table, no table change);
- PSRAM size == 8 MiB (module identity corroboration, cheap).

Image half (from the judged 112-byte prefix, pure):

- chip id == ESP32-S3 (existing), project == `layout_carousel`
  (existing), descriptor version == strict tag (existing);
- flash-size class nibble in `esp_image_header_t` (byte 4) decodes to
  the same 16 MiB class as the device read. *Preliminary check needed
  at implementation time:* confirm nibble semantics against a built
  image (`build/layout_carousel.bin` byte 4) and IDF's
  `esp_image_header_t` before relying on it; if the nibble does not
  discriminate, drop this item rather than assert it — device-half
  checks plus descriptor already bind board class.

Decision required (compatibility / risk):

| Option | What changes | Old deployed boards | Risk |
| --- | --- | --- | --- |
| **C-1 Fingerprint only (recommended)** | No image format change. Verified route requires device fingerprint match + image descriptor rules. | Boards running pre-hardening firmware keep manual/browser rescue; once on new firmware they self-read fine. Old *release assets* still verify only if tag==descriptor and newer — unchanged semantics. | Fingerprint is class identity, not unit/model proof; a different board with same module/flash/layout/project would pass. Stated honestly in docs. |
| C-2 Embedded board-id metadata | New builds embed a board-id string (e.g. custom section read by the inspector); verified route requires it. | Images built before the marker exists can never take the verified route (manual rescue still works). Devices on old firmware unaffected. | New format to design/parse; marker is self-asserted by the image (same trust as project name) — stronger labelling, not stronger proof. |
| C-3 Keep chip+project only | Nothing. | — | Rejected by review; do not ship as "exact". |

Recommendation: **C-1 now**; revisit C-2 only if a second board
variant with identical module/flash/layout/project ever needs
distinguishing. No decision blocks stages 1–2.

## Reviewer extras folded in (same pass, no scope growth)

- **Exact Release URL** (X1): expected URL computed as
  `https://github.com/<repo>/releases/download/<tag>/<asset>`; required
  equality at query time (asset `browser_download_url`) and at pull
  start (initial URL string equality before connecting).
- **Per-hop isolation** (X2): fresh `esp_http_client` per redirect hop
  (init → open → capture → cleanup → next), eliminating unread-body
  carry-over by construction; hop cap and per-hop validation unchanged.
- **Zero-length refusal** (X3): `Content-Length` present and == 0 is a
  refusal on verified *and* manual pulls (manual: a zero-length
  firmware is never valid; complete chunked with no header still OK).
- **Field-presence refusal** (X4): `/ota-url` refuses when the form
  body contains a `sha256` or `size` *field name* at any value
  (parse names, not values); `/update-install` gen parse likewise
  requires one well-formed field.
- **CI artifacts** (X5): from the same clean MinSizeRel build, CI
  produces (a) versioned app asset `layout_carousel-<version>.bin`
  (the build's app binary, renamed), (b) USB first-flash bundle under
  a distinct name containing bootloader + partition table + initial
  otadata + factory app, (c) a manifest (JSON) with sha256/size per
  file, board class, partition offsets, and build commit; uploads all
  as workflow artifacts. Exclusions: no NVS, no device dumps, no
  upstream factory `.bin`. `README.md:248-258` dev-defaults text
  corrected to the shipped defaults (switches off by default;
  battery trim untouched 1000).
- README spare-slot boundary wording (already added round 1) verified
  against `esp_ota_begin` erase behaviour — accurate; unchanged.

## Acceptance plan — three stages, real code paths, synthetic isolation

New host harness links the **real** `ota_pull.cpp`, `ota_session.cpp`,
`ota_offer.cpp`, `ota_release.cpp` against a stub ESP-IDF layer:
scripted HTTP transport (per-hop headers incl. duplicate/absent
Location, chunked bodies, declared lengths, truncated streams),
recording fake `esp_ota_*` (logs begin/erase/abort/end/set-boot calls
and failure injection points), fake timer/semaphore with owner
tracking (a give-by-non-owner is recorded as a test failure), and the
existing synthetic image-prefix fixtures. Manual-path and
browser-handler logic is exercised through their real functions with
fake `httpd_req` equivalents where feasible; where a handler needs
`httpd_*`, the stub records responses instead of sockets. No network,
no device, no credentials anywhere.

Stage 1 — write permit + Session lifecycle (A).
Red: cross-task give detected by owner-tracking stub; release-before-
Session-destruction ordering violated; `PullRequest` leak (allocation
counter after task exit); timer-fail inline restart; begin-erase-failure
handle leak; oversize reaches `esp_ota_begin`.
Green: token handover passes owner tracking; every failure path shows
cleanup-then-release ordering in the recorded call log; success paths
never give; begin failure aborts the allocated handle; oversize refused
pre-begin. Regression: existing 395 host cases + MinSizeRel build.

Stage 2 — single-sequence offer (B).
Red: portal publish between settings check and press changes what the
press installs; stale-generation consume clears the new offer; leaving
menu leaves offer live; failed portal query leaves prior offer live;
superseded check task publishes panel text.
Green: press installs exactly its displayed generation or refuses;
stale consume is a recorded no-op; cancel-on-leave and
cancel-on-failure proven by subsequent consume returning empty only for
the cancelled generation; expiry (fake clock) refuses after TTL.

Stage 3 — compatibility + URL/hop/field exactness (C + X1–X4) and CI
artifacts (X5).
Red: prefix-only URL accepted at query/pull; reused-client hop residue
bytes appear in next response; `Content-Length: 0` accepted as unknown;
empty `sha256=` field reaches manual pull; wrong flash size / wrong
partition fingerprint / image flash-class mismatch reach erase.
Green: exact-URL equality enforced both places; each hop's body starts
clean in the recording transport; zero-length refused; field presence
refused; fingerprint mismatches refuse pre-begin while manual rescue
with the same image still passes header gates; CI artifact step emits
asset+bundle+manifest and a checker script validates names, sizes,
sha256, and exclusions.

Each stage lands as its own commit on the implementation branch:
red tests first (failing against the stage's base), then the fix.
Hardware verification remains the isolated-backend plan from the OTA
design doc (anonymously readable throwaway repo); nothing in these
stages flashes a device or touches GitHub.

## Open decisions for the coordinator

1. C-1 vs C-2 (section C) — recommendation C-1; C-2 only if a second
   board variant must be distinguishable by image marker.
2. Restart-timer fallback: detached delay task (recommended) vs
   accepting inline restart on timer failure.
3. Host stub harness scope: stub `httpd_*` minimally to drive real
   handlers, or accept handler-level coverage via the pull/session
   functions plus static ordering checks for the two handler release
   points. Recommendation: stub minimally — stages 1–2 ordering claims
   live in the handlers.

## Implementation status (as built, branch `a9650615/ota-round2-impl`)

All three stages landed, each red-first against its base, on top of
`ad26e65`. Evidence is the host engine harness (`tests/host/stub_esp.cpp`
+ `test_ota_engine.cpp`: a fake ESP-IDF layer driving the real
`ota_session` / `ota_pull` / `ota_release` / `ota_offer` code), the
pre-existing `host_tests`, and clean MinSizeRel firmware builds.
Red → green per stage: stage 1, 8 failures / 29 checks → 41 checks, 0
failures; stage 2, 4 / 54 → 60, 0; stage 3, 11 / 84 → 84, 0 (the stage-3
red count includes stage-1/2 checks staying green throughout).

- **Stage 1 (A, permit):** the owner-checked mutex is replaced by a
  binary-semaphore permit (`claim_write_lock`/`release_write_lock`
  names kept): a claim by the handler/LVGL task may be released by the
  pull task after its Session cleanup, and only then; success never
  releases (held to reboot). `Session::open_slot()` refuses a declared
  size larger than the resolved slot before the quiesce/erase, and
  aborts a handle `esp_ota_begin()` assigned before failing.
  `ota::schedule_restart_after_response()` owns restart scheduling:
  one-shot timer, dedicated one-shot task fallback, explicit `false`
  when neither exists — the portal then answers that a manual restart
  is required, with the permit still held so no second write can start.
  No synchronous restart in an HTTP handler remains on the OTA paths.
- **Stage 2 (B, single-sequence offer):** a consume naming a superseded
  generation returns empty **without clearing** the live offer (the old
  code cleared it — any stale page could kill a newer offer). Only an
  expired stored offer is dropped on a failed consume. Cancellation is
  generation-bound: `invalidate_offer(generation)` clears only that
  generation (0 clears nothing), and `current_offer_generation()` lets
  a fresh no-offer answer cancel "the offer as of this check" without
  touching one published after the peek. The panel tracks the
  generation its own check displayed and consumes exactly that (never
  "whatever is current"); a portal check publishing a newer offer
  makes the panel's install press refuse and say to check again.
  Deviations from this document's recommendation 3, stated plainly:
  the portal handlers were **not** compiled into the host harness
  (they sit in an anonymous namespace behind a large `httpd_*` surface;
  driving them would have meant exporting handlers or stubbing the
  whole portal). Coverage is the real offer store plus the real
  `start_pull`/Session path the handlers call, with handler wiring
  verified by the firmware build. A stale form generation provably
  starts no download; the current generation still arms the slot.
- **Stage 3 (C-1 + reviewer leftovers):** exact release URL enforced
  in both `check_latest_release()` and the verified pull
  (`expected_release_download_url`: repo + tag + exact asset name —
  prefix-only URLs no longer verify). Redirects use a fresh HTTP
  client per hop (previous client closed+cleaned before the next is
  created; no `set_url` retargeting). A zero-length verified body is
  refused before a Session exists. Field-presence regressions
  (missing/wrong-typed `digest`/`size`, absent stability booleans) are
  pinned by tests through the real JSON path; they already failed
  closed. C-1 fingerprint: device-measured flash
  (`esp_flash_get_size`) and PSRAM presence gate the verified pull
  before connecting; the image's header flash class (byte 3 high
  nibble, `ImageInfo::flash_size_mib`) is judged in Session against
  the measured device class before any erase — a mismatch reaches
  neither erase nor arm. The class decode was confirmed on the
  production MinSizeRel binary (byte 3 = `0x4F` → 16 MiB class, ESP32-S3
  chip 9). Manual URL and browser-upload routes keep no flash-class or
  exact-URL requirement (operator rescue paths, unchanged). CI gained
  a packaging step emitting the exact app asset name plus its SHA-256
  as a build artifact (validated locally and with a YAML parser);
  against the sketch above it does **not** emit a bundle manifest or a
  checker script — the asset+digest pair is what the release path
  consumes.

Residual limits, unchanged and still true: C-1 is configuration
compatibility, not board identity (this hardware has no model/serial
readout; public support remains the target board only). A failed
verified attempt may still have erased the inactive slot — the
running image and boot selection are untouched, but no spare copy is
kept; preserving one would need a staging partition, out of scope.
Nothing here was flashed, pushed, tagged, or released; hardware
first-flash → OTA → rollback verification remains pending the
isolated-backend plan in the OTA design doc.

## Review round 3 addendum (branch `a9650615/ota-round2-review-fixes`)

The principle from the tasking stands: no new architecture, no
parser-only test padding. Each item below is driven through a
production-called adapter against a thin fake SDK/HTTP/UI boundary,
red first on `5a403fe`, then green: 157 engine checks, 0 failures,
plus the settings-menu host tests and clean firmware builds.

- **A (portal guard).** Browser-upload failure tails now destroy the
  Session (`ota::ScopedSession` in `ota_session.hpp`, the adapter the
  handler actually uses) before releasing the permit - previously the
  permit went back while the Session's destructor (link-hold drop) was
  still pending at return. `pull_task` explicitly resets its
  `PullRequest` before `vTaskDelete`, which never runs destructors;
  the fake now longjmps out of self-deleting tasks so the leak is
  observable (per-pull allocation delta). All seven prior
  failure/success orderings still pass unchanged.
- **B (confirm keys).** The portal's form decisions live in production
  adapters (`ota::form_field_present`, `ota::parse_single_generation_field`
  in `ota_release_trust.hpp`): legacy `sha256`/`size` fields are refused
  by NAME at any value, and the generation must be exactly one complete
  decimal. The settings menu carries the rendered generation (not a
  bool) to the install press; the check epoch is allocated at the
  press; leaving the settings flow cancels only the panel-tracked
  generation (`ota::panel_offer_*` beside the store); failed checks on
  both surfaces revoke nothing. Still not driven: the LVGL render loop
  itself and the httpd glue around the portal handlers - wiring is
  firmware-build-verified, decisions are adapter-tested.
- **C (fingerprint, widened).** Before connecting or erasing, the
  verified route now reads flash capacity (exactly 16 MiB), PSRAM
  total (8 MiB class, 256 KiB reserve slack), and factory / ota_0 /
  ota_1 / otadata field by field against `partitions.csv`
  (`kDevicePartitionExpectations`); any single-field deviation or a
  missing partition refuses with the label logged. Manual rescue
  routes unchanged. Configuration compatibility only - no board
  identity claim.
- **CI/README.** `scripts/make_first_flash_bundle.sh` packages the
  four USB first-flash parts (bootloader 0x0, partition table 0x8000,
  initial otadata 0x10000, app 0x20000) by explicit allowlist with a
  name/offset/size/sha256 manifest - no NVS image, no dump - and CI
  uploads it beside the app asset. The README's stale "candidate tree
  carries developer-desk defaults" paragraph is corrected: tracked
  defaults ship the log mirror and push bypass off and the battery
  trim at its untrimmed default.

Hardware first-flash → OTA → rollback remains unverified; nothing was
flashed, pushed, tagged, or released.
