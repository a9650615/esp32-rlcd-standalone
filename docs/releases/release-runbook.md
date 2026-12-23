# Release runbook (maintainers)

How a version gets from a merged commit to a published GitHub release.
The short version: **CI proves the build, a maintainer-run workflow
creates a draft, a human publishes it after hardware acceptance.**
Nothing in automation publishes, and nothing overwrites.

## Assets a release carries

Exactly four files, all from one clean ESP-IDF 5.5.2 `MinSizeRel` build
of one commit (see `scripts/package-release-assets.sh`). "Clean" and
"`MinSizeRel`" are gated, not asserted: no pre-existing `sdkconfig`
(the tracked `sdkconfig.defaults` is the only input), the formal
config gate proves the generated config (including
`CONFIG_OTA_RELEASE_REPO` naming this formal repository) and the
effective compiler argv of the key firmware TUs (last `-O`-family
flag `-Os`, `NDEBUG` still defined at the end of the argv - the
cached build type alone once let ESP-IDF's default `-Og` win, and
a trailing bare `-O` or `-U` would undo either), and the asset
verifier proves each of the four zip parts' own format integrity
(complete ESP images, canonical partition table for
`partitions.csv`, blank-or-valid otadata) in addition to every
manifest offset/size/SHA-256 binding:

| Asset | What it is |
| --- | --- |
| `layout_carousel-<version>.bin` | The single OTA app asset. The only loose `.bin` on the release; the board's GitHub-release path selects exactly this name and refuses everything else. |
| `layout_carousel-<version>.bin.sha256` | Its SHA-256. (GitHub also publishes each asset's size and `digest`; the board checks both.) |
| `firstflash-<version>.zip` | USB first-flash bundle: `bootloader.bin` @`0x0`, `partition-table.bin` @`0x8000`, `ota_data_initial.bin` @`0x10000`, `layout_carousel.bin` @`0x20000`, plus `firstflash-manifest.tsv` and `sha256sums.txt`. Never an NVS image, a flash dump, or a key file. |
| `firstflash-<version>.zip.sha256` | The zip's SHA-256. |

## Cutting a release

1. **Land the version on the default branch.** `version.txt` holds one
   strict `X.Y.Z` line; that value becomes the app descriptor version
   at configure time. Merge the bump through a normal PR so CI proves
   it on the default branch first.
2. **Create the tag yourself, beforehand.** The workflows never create
   or move tags. From a checkout of the default branch:
   `git tag vX.Y.Z <commit>` (the commit whose `version.txt` already
   says `X.Y.Z`), then push the tag through your usual reviewed
   channel. A lightweight or annotated tag both work; it must point
   at a commit in the default branch's history.
3. **Dispatch "Release (draft only)"** (Actions → Release (draft only)
   → Run workflow) **from the default branch of the formal repository
   `a9650615/esp32-rlcd-standalone`**, with the tag name
   (e.g. `v0.1.57`). The `verify-tag` and `release` jobs first prove that exact slug, that the
   repository is not a fork, and that the dispatch ref is the complete
   `refs/heads/<default-branch>` (`scripts/verify-release-repository.sh`);
   any other repository's copy of this workflow refuses outright. The run:
   - `verify-tag` (read-only): resolves the tag **on the remote** to
     its peeled commit (`git ls-remote`, never a possibly stale local
     tag ref), proves the tag is strict `vX.Y.Z`, exists remotely, is
     in the default branch's history, and `version.txt` at that
     commit equals the tag; records the exact peeled commit SHA.
   - `build` (read-only): re-proves the tag still peels to that SHA,
     checks out exactly that commit, runs host/OTA-engine tests, a
     clean `MinSizeRel` build from tracked defaults, the
     formal-config gate (including the generated
     `CONFIG_OTA_RELEASE_REPO` being exactly this formal repository
     and the effective argv of the key firmware TUs: last `-O`-family
     flag `-Os` — a bare `-O` would override it — and `NDEBUG` still
     defined at the end of the argv — a later `-U` would cancel it),
     packaging + asset
     verification (descriptor equals tag — the same equality the
     device enforces before erasing — plus the four-part integrity
     above), an ESP-IDF-tools cross-check (`esptool image_info`,
     `gen_esp32part`) of the real artifacts, and a second peeled-SHA
     re-proof after the build before uploading anything.
   - `release` (`contents: write`, this job only): re-verifies the
     artifacts downloaded from this run with the trusted
     default-branch scripts, then — immediately before creating
     anything — re-proves the peeled tag against the pinned SHA and
     proves no release exists for the tag yet. Absence is proven only
     by one complete, successful REST releases listing fetched as
     `gh api --paginate --slurp repos/<repo>/releases` — gh follows
     the server's pagination itself and returns every page in a
     single pages array, which is then validated whole (each page
     an array of objects with a string `tag_name`). The workflow
     never terminates pagination on page size: a short page is not
     the end of a listing (the server may return a short page with
     a next page following), and hand-rolled page walking is
     exactly the bug this replaced. This job's push token can see
     drafts through the listing, and the comparison is against the
     exact `tag_name`. Any query
     failure (auth, network, repository inaccessible — including a
     bare HTTP 404, which proves nothing about releases), malformed
     page, or incomplete pagination refuses and the draft step is
     never entered.
     It then creates a **draft** release with the four assets above
     and re-proves the peeled tag once more after creation.
4. **Hardware acceptance gate (blocking, nothing waivable).** Flash
   the draft's USB bundle (`firstflash-<version>.zip`) on the real
   Waveshare ESP32-S3-RLCD-4.2 and run the acceptance checklist for
   the candidate (e.g. `docs/releases/0.1.56-hardware-acceptance.md`)
   in full: bundle hashes, cold boot, panel photograph, Wi-Fi
   provisioning, the real-device GitHub OTA check/install path
   (checklist section 2, including its refusal cases), the panel
   BOOT-confirmation path (section 3), and rollback (section 4:
   a broken image must roll back to the previous firmware, which
   must then be reachable again). Setting up the spare OTA slot and
   the isolated higher test version that section 2 needs is part of
   this gate's work, not a precondition that makes it optional:
   until every item has passed on the physical board the draft
   stays unpublished — an item that has not been run is an open
   gate, never a skipped one. CI, host tests, and local builds do
   not substitute for any of this; record evidence per the
   checklist, never board MACs, backup hashes, or credentials.
5. **Publish manually.** In the GitHub UI, review the draft (notes,
   the four assets, hashes against your flashed build), complete the
   remaining checklist items, then un-draft/publish yourself.
   Publishing makes the release the board's update source
   (`releases/latest`): stable, non-prerelease, with the exact OTA
   asset name, size, and digest present — re-check those three before
   clicking publish, because a miss makes the release unverifiable
   on-device (reported, never installed). Re-check the tag at this
   moment too: resolve the tag on the remote and confirm it still
   peels to the commit recorded in the draft's notes (the commit the
   hardware evidence was gathered on). If it has moved since the
   draft was created, **do not publish that draft** — the assets may
   no longer be the tag's build and the evidence may not cover them.

## Race boundary: a movable tag is not atomic

The order above is fixed: **pre-existing tag → verified build →
unpublished draft → hardware acceptance → maintainer publish.**
Tags can be moved by anyone with push access, and the GitHub git
and release APIs offer this workflow no compare-and-swap that would
bind "tag still points at SHA X" and "create the draft" into one
atomic act — so this flow claims none. The peeled-SHA re-proofs
(verify → before build → after build → immediately before create →
after create) narrow the window in which a moved tag could be built
or drafted against, and any catch fails closed; but a move between
the last check and the create call, or between draft creation and
your publish click, is still possible in principle. That residual
window is exactly why step 5's publish-time re-verification (tag
peeled SHA vs the draft's recorded commit, asset hashes vs the
flashed build, hardware evidence on record) is part of the gate,
not a courtesy. If the tag has moved, the draft is unpublished and
harmless: leave it, investigate who moved the tag, delete the draft
by hand in the UI, and cut the release again under a new version —
never publish a draft whose tag no longer matches its evidence, and
never move a tag to make a draft match.

## Re-running a draft, and failures

- **Failed build/verify:** nothing was published or overwritten. Read
  the failing step in the run's job log, fix forward on the default
  branch (new commit — do not move the tag), and dispatch again.
- **Draft exists but is wrong** (bad notes, wrong assets): delete the
  draft in the GitHub UI, then dispatch again. The workflow refuses
  to overwrite any existing release or asset for the tag, draft
  included; there is deliberately no force mode, and the workflow
  never deletes a draft automatically either.
- **Cancelled mid-create:** a draft may exist with partial assets. It
  is unpublished, so boards never see it; delete it and re-dispatch.
- **Tag moved after dispatch:** the workflow fails closed at
  whichever peeled-SHA re-proof catches it. If the move is caught
  only by the after-create re-proof, the job goes red but the
  just-created draft is deliberately left in place, unpublished:
  do not publish it — review it in the GitHub UI against the pinned
  SHA and the hardware evidence, delete it by hand if it does not
  match, and re-dispatch only once the tag's state is understood.
  Investigate who moved it; never re-tag a published version to
  different code.

## Draft-release acceptance preparation

Ordered preparation for the first draft release, recorded while
the pieces were still on separate branches. Work the list in
order; fill the record fields at dispatch time, never from
memory. Nothing here tags, publishes, merges, or changes a
formal release by itself.

- [ ] **CI/CD stack is on the default branch.** PR #1 (`ci/cd-pr-acceptance`)
  carries this runbook and the draft-only workflow; its read-only
  CI is green on squash commit `975d348` (runs 49899041990 and
  49899093535, both SUCCESS). Until that PR merges, this file
  exists only on the PR branch, and the workflow cannot be
  dispatched from the default branch at all.
- [ ] **The release candidate is integrated on the default branch**
  through a normal PR with its own CI green. Current candidate:
  `0.2.0` at commit `74dbe7f` on `fix/ota-confirm-prompt-timeout`
  (`version.txt` already reads `0.2.0`). That line descends from
  merge-base `36f1ee6`, independently of the PR branch; at audit
  time its workflow and release-script files were byte-identical
  to the PR branch's, and only this runbook was missing there.
  Re-diff before integrating — do not assume it stays true. The
  candidate's own `docs/releases/0.2.0-ota-release.md` notes that
  this runbook "does not exist yet" on that line; once both lines
  are on the default branch, this file is the gate description
  the workflow output points at.
- [ ] **`version.txt` and the tag line up.** On the default branch
  `version.txt` reads the target version, and the tag to create
  peels to a default-branch commit carrying that version
  (step 2 above; the workflow enforces it).
- [ ] **Hardware-gate evidence exists for the exact commit to be
  tagged.** For 0.2.0 the gate list is the "Hardware gate -- NOT
  YET PASSED" section of `docs/releases/0.2.0-ota-release.md`
  (on the candidate branch, until it lands on the default branch);
  every box must pass on a real board running that binary before
  un-drafting (step 4 above). This preparation does not replace
  the item-300 pre-board verification track: an item not yet run
  is an open gate, never a skipped one, and prior-version
  evidence does not transfer to a new binary.
- [ ] **Dispatch record (fill in at dispatch):** workflow run URL
  ____; peeled tag SHA ____; draft release URL ____; asset
  SHA-256 values ____ (must equal the flashed build's);
  hardware-evidence location ____; tag re-verified at publish
  time (step 5) ____.

With every box above checked, "Cutting a release" steps 2-5
proceed exactly as written. The absence proof for the tag is
the workflow's own complete listing check at create time
(step 3); any manual pre-check is a courtesy, not the proof.

## Rollback

Published releases and tags are immutable history here — never move a
tag or edit a published release's assets to "fix" a version. Boards
also refuse downgrades (strictly-newer only), so rolling back means
publishing a **newer patch version** (new `version.txt`, new tag,
same flow) whose build restores the good behaviour, and noting the
bad version in its release notes. The manual recovery routes (USB
reflash, browser upload) remain available per README "Firmware
updates" regardless of release state.

## Forks

This flow runs only from the formal repository
(`a9650615/esp32-rlcd-standalone`) dispatched from its complete
`refs/heads/<default-branch>` ref; the slug, fork flag, and full ref
are all proven in the `verify-tag` and `release` jobs, so a fork's
copy of the workflow refuses before it can write anything. A fork
can run CI (read-only) on its own pushes/PRs, and a fork maintainer
who wants releases must consciously change the expected slug in
their fork's own copy (`RELEASE_REPO_SLUG` default in
`scripts/verify-release-repository.sh`) and accept the trust that
implies (their devices would need `CONFIG_OTA_RELEASE_REPO`
pointed at the fork in a local, untracked `sdkconfig`).

## Optional GitHub repository settings (manual, not automated)

None of this is changed by the workflows; a maintainer may enable, in
repository Settings, as a matter of policy:

- **Actions → General → Workflow permissions:** "Read repository
  contents and packages permissions" as the default. The release
  workflow already scopes its one write job explicitly; keeping the
  org default read-only is the second layer.
- **Branches → rulesets/protection** on the default branch: require a
  pull request and passing CI before merge. That is what makes
  "tag commit is in default-branch history" a meaningful trust gate.
- **Immutable releases** (Settings → General), if available: drafts
  first (this flow already does that), attach all assets, then
  publish — assets of a published release can no longer be replaced.
- **Settings → Actions → Artifacts retention:** CI and release-build
  artifacts are uploaded with 30-day retention regardless.
- **Dependabot** version updates for `actions/checkout`,
  `actions/upload-artifact`, and `actions/download-artifact`: bump by
  PR so the SHA pins in these files stay a reviewed change.
