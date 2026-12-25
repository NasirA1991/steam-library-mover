# REVIEW — Steam Library Mover (Phase 1 audit)

- Branch: `review/mistral-vibe`
- Base commit: `d09842f` ("Add a verified one-line installer (#4)"), upstream `main`
- Reviewer: Mistral Vibe (senior C++20/Qt6/Linux review pass)
- Date: 2026-12-25

## Baseline (recorded before any change)

- Build: `cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug` + `cmake --build build --parallel`
  (Ninja 1.12.1 fetched standalone; the sandbox had no ninja/cppcheck/shellcheck and `sudo` needs a
  password, so I used prebuilt ninja 1.12.1, built cppcheck from source, and fetched shellcheck
  0.10.0. Note: the Vibe AppImage's `LD_LIBRARY_PATH` breaks system binaries here; all commands
  were run with `LD_LIBRARY_PATH` cleared.)
- Compiler warnings at baseline: exactly 2, both `-Wdeprecated-declarations` in
  `tests/tst_gui.cpp:237,239` (QDragEnterEvent/QDragMoveEvent `QPoint` ctors).
- Tests: **15/15 pass** (`ctest --test-dir build --output-on-failure --timeout 60`, 1.34 s).
- ASan+UBSan build (`build-asan`): **15/15 pass, no sanitizer reports** (leak detection on).
- TSan build (`build-tsan`, clang): all test *assertions* pass (`tst_mover`: 28 passed, 0 failed).
  28 TSan warnings, all attributable to Qt-internal threads (QtTest watchdog, QDBusConnection
  thread) except two races in `tst_gui` involving `MainWindow::onSelectionChanged`
  (`src/gui/mainwindow.cpp:902-903`) vs a worker thread — attribution is poor without Qt debug
  symbols; flagged below as Low/unverified.
- cppcheck 2.16 (built from source, `--project=build/compile_commands.json`,
  warning/style/performance/portability): no correctness findings in `src/`/`tests/`; only style
  items (shadowing in `instance_lock.cpp:85,100`, `artworkprovider.cpp:117`, `gamemodel.cpp:63`;
  `useStlAlgorithm`; `Logger` lacks copy ctor/assignment, `journal.cpp:172`).
- clang-tidy 23 (`bugprone-*, clang-analyzer-*, performance-*, misc-*, readability-*`): no
  memory/UB findings; style noise (magic numbers, braces, include-cleaner) plus
  `bugprone-throwing-static-initialization` for the global `QTextStream out/err` in
  `src/cli/main.cpp:30-31`.
- shellcheck 0.10.0 on `get.sh install.sh uninstall.sh tests/manual/ntfs-loop.sh
  packaging/appimage/build-appimage.sh`: clean except one benign SC1007 in
  `packaging/appimage/build-appimage.sh:13` (the standard `CDPATH= cd` idiom).

## Method

Read all of `src/` (core, gui, cli), all docs, tests, scripts, workflows and packaging. Ran the
build/tests/sanitizers/static analyzers above. Treated docs as claims to verify; verified the
security-relevant ones against the code. No moves/rollbacks/deletions were ever run against a real
Steam library; the only executed mutations were in `/tmp` fixtures via `SLM_STATE_DIR` (plus a
tiny standalone program that created one log file to check its mode).

Severity scale: **Critical** = plausible data loss/corruption of user game data in realistic use;
**High** = safety guarantee broken or recoverability lost, privacy breach, or crash/race with
real impact; **Medium** = limited-impact bug or doc/code drift on a safety claim; **Low** =
polish/robustness.

---

## Findings

### Critical

None found that cause data loss in normal operation. The transaction order (copy → verify →
syncfs → dest manifest → VDF → remove source manifest → cleanup), the no-follow descriptor-anchored
deletion, the atomic `.slm-part-*` + `rename(2)` copy finalization, and the journal path
validation in `canResume`/`rollbackOperation` all check out against `docs/SAFETY.md`. The closest
to critical is H4 below (crafted/malformed journal can make rollback delete a shared Proton
prefix); it requires write access to the user's own state dir, so I rank it High, not Critical.

### High

**H1. Rollback is refused in the "VDF committed, source manifest still present" crash window —
operation becomes unresumable and un-rollbackable, contradicting SAFETY.md.**
- `src/core/executor.cpp:966-971` refuses rollback when `phase == RemovingSourceManifest`, *before*
  the `QFileInfo::exists(sourceManifest)` check at `:974-978`. But the phase is set
  (`setPhase(Phase::RemovingSourceManifest, …)`, `:605`) **before** `QFile::remove` runs (`:607`).
  A crash/power loss between the VDF commit (`:592-601`) and the manifest removal leaves the
  journal at phase `RemovingSourceManifest` with the source manifest still on disk. Then
  `canResume` refuses (`phaseAllowsResume`, `:64-71`) and `rollbackOperation` refuses (`:966`) —
  the user is stuck with a duplicate registration and no automatic recovery, even though
  SAFETY.md says: "If the process crashes during or after the commit, roll back if the source
  manifest still exists."
- Scenario: move a game, power loss in the ~millisecond window after `libraryfolders.vdf` save and
  before `appmanifest` removal. Result: Steam sees the appid in both libraries; `recover --resume`
  and `recover --rollback` both refuse; only manual surgery helps.
- Evidence: reasoned from code (window is tiny but real; `writeFileAtomic` + `QFile::remove` are
  separate syscalls). The later `exists(sourceManifest)` check shows the author intended
  existence, not phase, to be the guard.
- Fix: in `rollbackOperation`, drop `RemovingSourceManifest` from the phase-based refusal and rely
  on the existing `QFileInfo::exists(sourceManifest)` check (keep the refusal for
  `RemovingSourcePayload`/`Done`). Add a crash-injection test that simulates a kill at that phase
  with the manifest present and asserts rollback succeeds and restores the VDF.

**H2. `SLM_DISABLE_ARTWORK=1` is silently overridden — README privacy claim is false.**
- `src/gui/artworkprovider.cpp:47` initializes `m_enabled(!qEnvironmentVariableIsSet(
  "SLM_DISABLE_ARTWORK"))`, but `src/gui/mainwindow.cpp:1616` calls
  `m_artwork->setEnabled(settings.value("artwork/download", true).toBool())` on every scan, and
  `setEnabled` (`artworkprovider.cpp:53-56`) assigns `m_enabled = enabled` unconditionally. With
  default settings (`true`), the env var stops working at the first scan and the app fetches box
  art from Valve's CDN (sending appid + IP), contradicting README "Privacy": "set
  `SLM_DISABLE_ARTWORK=1` to keep the app fully local".
- Scenario: privacy-conscious user exports `SLM_DISABLE_ARTWORK=1`, opens the app, CDN requests
  happen anyway.
- Evidence: code reading; `setEnabled` has no env-var guard.
- Fix: make the env var authoritative (`if (qEnvironmentVariableIsSet("SLM_DISABLE_ARTWORK"))
  enabled = false;`) in `setEnabled`, and/or don't call `setEnabled` from the default-true path.
  Add a GUI test: set env var, run scan, assert no network request is started.

**H3. Recovery "Resume" runs synchronously on the GUI thread with `processEvents()` — re-entrant
rollback/forget/resume possible mid-move.**
- `src/gui/mainwindow.cpp:2683-2700`: `executor.resumeOperation(...)` is called inline in the dialog
  button handler and the progress callback calls `QCoreApplication::processEvents()` (`:2692`).
  During that nested event pump the Recovery dialog's Resume/Roll back/Forget buttons
  (`:2585-2595`) stay enabled, so a second click re-enters `MoveExecutor::rollbackOperation`
  (`:2720`) or a second `resumeOperation` on the same journal/paths while the first is mid-copy.
  Both executors then write the same `journal.json` and mutate the same destination tree
  concurrently.
- Scenario: user resumes a large interrupted move, clicks "Roll back" mid-copy in the still-enabled
  dialog. Rollback restores the VDF and deletes destination components the resuming executor is
  concurrently copying; journal writes race (last atomic writer wins).
- Evidence: code reading of `mainwindow.cpp:2585-2720`. Source data is never touched by rollback,
  so this is corruption-of-operation, not source data loss.
- Fix: disable the dialog's button box (or run resume on a `MoveThread` like normal moves) for the
  duration of the resume; guard in core with a per-opId "in progress" marker in the journal.

**H4. Rollback deletes a shared Proton prefix if a (malformed) journal has a non-skip Prefix
component with `destination == source`.**
- `src/core/executor.cpp:925-950` (`rollbackOperation`): destination paths are validated only
  against "within destination library OR within Steam root" (`:927`); there is **no**
  `canonical(destination) != canonical(source)` check for non-skip components. A Prefix component
  with `destination == source` (the shared-compatdata layout) passes if it is under the Steam
  root, and rollback then calls `fsutil::removeTree(destination)` (`:1000-1010`) — deleting the
  real, shared prefix (which is also the source). `canResume` even whitelists exactly this shape
  (`sharedPrefix`, `:810-813`), so the validator accepts it.
- Scenario: a hand-edited or corrupted `journal.json` (the code explicitly treats journals as
  untrusted — opId/path validation everywhere) contains a non-skip Prefix with
  source==destination; `recover --rollback` deletes the shared `compatdata/<appid>` — real,
  irreplaceable save data. Legitimate planners set `skip=true` for this case
  (`planner.cpp` shared-prefix branch), so only malformed journals trigger it, but the whole point
  of the journal validation is to defend against exactly that.
- Evidence: reasoned from code; the `removeSourcePayload` path *does* have the same-path guard
  (`executor.cpp:131-136`), rollback does not.
- Fix: in `rollbackOperation`, refuse (or skip) any non-skip component whose canonical
  destination equals its canonical source; additionally require non-skip Prefix destinations to be
  within the destination library unless the component is skipped. Add a test with a crafted
  journal asserting refusal and that the prefix still exists.

**H5. Resume is refused for valid planned moves whose Proton prefix lands under the Steam root
outside the destination library.**
- `src/core/executor.cpp:805-815` (`canResume`): a non-skip component destination must be inside
  the destination library, except `sharedPrefix` (destination == source) inside the Steam root.
  But when the destination library's `compatdata` is a symlink to the shared root compatdata and
  the source library has its own real compatdata, the planner legitimately produces a Prefix
  component with `destination = <steamRoot>/steamapps/compatdata/<appid>` — inside the root, ≠
  source, not inside the destination library → resume is refused with "A journal destination
  escapes the destination library". Rollback accepts the same shape (`:927`), so the asymmetry is
  clearly unintended.
- Scenario: move a Proton game from a secondary library (own compatdata) to the main library
  (shared compatdata); crash mid-copy; `recover --resume` refuses even though the plan was valid.
- Evidence: reasoned from planner (`planner.cpp` prefix branch) + `canResume` code.
- Fix: allow non-skip Prefix destinations within the Steam root (the prefix target is derived
  from the destination library's compatdata resolution, which the planner validated), i.e. extend
  the `sharedPrefix` exception to `kind == Prefix && pathIsWithin(destination, allowedRoot)`.
  Add a resume test for this layout.

### Medium

**M1. `log.txt` is created mode 0644, not 0600 as SAFETY.md/CLI.md claim.**
- `src/core/journal.cpp:182` opens the log with plain `QFile::open(WriteOnly|Append)` and never
  chmods; `journal.json` gets 0600 via `writeFileAtomic` (`:84`), the log does not.
- Evidence: **reproduced** — a standalone program using `slm::Logger` produced
  `log.txt mode: 644` (dir 0700) under the default umask. Logs contain full local paths.
- Fix: `::fchmod`/`chmod` the log to 0600 right after open (and on an existing file). Add a test
  asserting the mode.

**M2. tmpfs/ramfs/overlay destinations are only warned, not refused, contradicting SAFETY.md.**
- SAFETY.md: "A network filesystem destination is refused; local block-backed filesystems only."
  `src/core/planner.cpp:334-341` classifies tmpfs/ramfs/overlay as Posix and only adds a
  `volatile-filesystem` *warning*; the move proceeds and source data is deleted after the game
  lands on a filesystem that vanishes on reboot.
- Evidence: code vs doc drift. (`mountinfo.cpp:33-36` classifies them Posix.)
- Fix: either refuse non-block-backed destinations (check `st_dev` against `/proc/self/mountinfo`
  source being a block device, or refuse tmpfs/ramfs/overlay explicitly as blockers) or amend
  SAFETY.md. Given data-safety priority, I recommend making it a blocker.

**M3. Sparse-copy fallback can produce a wrong cached source hash → spurious verification
failure of a correct copy.**
- `src/core/copyengine.cpp:326-349`: if `copySparseExtents` returns `copied=false` with
  `supported=true` (possible: `SEEK_HOLE` returning EINVAL *after* earlier extents succeeded sets
  `*supported=true` per extent at `:225` and then returns false at `:166-168`), the
  `else if (!supported && ok)` reset branch at `:342` is skipped: no `ftruncate(0)` and no
  `sourceHash.reset()`. The normal read/write loop then rewrites the file from offset 0 (correct
  data) but appends to the half-filled hash, so `hashOut` (used as the trusted copy-time source
  hash, `:393-403`) is wrong. Full verification then reports a checksum mismatch on a correct
  destination, triggers the one-shot repair recopy, and can fail the whole move.
- Evidence: reasoned from code paths (`:155-168`, `:225`, `:332-347`).
- Fix: change the fallback condition to `if (!copied && ok)` — always reset the temp file and the
  hash when the sparse path did not complete. Add a fault-injection test (mock/ld-preload lseek
  failure mid-extent) asserting verification still passes.

**M4. Instance lock is not machine-wide when `/run/lock` is not writable by the second user.**
- `src/core/instance_lock.cpp:108-126`: if opening `/run/lock/steam-library-mover.lock` fails with
  EACCES/EPERM/EROFS/ENOENT, it silently falls back to `/tmp/steam-library-mover.lock`. User A
  (can write `/run/lock`, e.g. systemd 1777) holds the `/run/lock` lock; user B (restrictive
  `/run/lock`, e.g. 0755 root) gets EACCES, falls back to `/tmp`, acquires it, and both run moves
  concurrently — breaking the documented guarantee ("machine-wide … including instances under
  different users", SAFETY.md / CHANGELOG 0.1.9).
- Evidence: reasoned from code. On typical desktops `/run/lock` is 1777 so both users share the
  `/run/lock` file; the gap needs a multi-user host with restrictive `/run/lock`.
- Fix: on EACCES for the `/run/lock` path, retry with `O_RDONLY` + `flock(LOCK_EX|LOCK_NB)`
  (flock works on read-only fds): EWOULDBLOCK → "already running" (correct cross-user detection),
  success → hold it. Only fall back to `/tmp` when the `/run/lock` file does not exist at all.

**M5. GUI: cancel during the commit phase is silently ignored; window close blocks the GUI thread
for the rest of a large move.**
- `src/core/executor.cpp` stops consulting the cancel callback before `WritingManifest` (`:517-571`)
  — documented and intentional (SAFETY.md) — but the GUI keeps the Cancel button enabled
  (`src/gui/mainwindow.cpp:1981-1993`, message "Cancelling safely…") and later reports "Queue
  cancelled" (`:1942`) even though the current game completed fully, and `closeEvent`/dtor
  (`:2860-2861`, `:170-171`) block in `m_moveThread->wait()` for the entire remaining move.
- Evidence: code reading (GUI audit). Behavior matches SAFETY.md for the engine; the gap is UX
  honesty + shutdown latency.
- Fix: disable Cancel once phase ≥ WritingManifest and say so ("the commit has started; the move
  will finish"); on close, warn that quitting waits for the commit to finish.

**M6. Sleep-inhibitor failure is ignored and its D-Bus calls block the GUI thread.**
- `src/gui/mainwindow.cpp:1833-1834` discards `m_sleepInhibitor->inhibit(...)`'s return value;
  `SleepInhibitor::error()` is never read. `src/gui/sleepinhibitor.cpp:25,69` use blocking
  `QDBusConnection::call` on the GUI thread (ctor/dtor at `mainwindow.cpp:1833`, `:2007`) — a hung
  system bus freezes the window, and a mid-move suspend is not prevented nor reported.
- Evidence: code reading.
- Fix: check the return, surface a warning in the move dialog; use `QDBus::AsyncCall` or move the
  calls off the GUI thread.

**M7. GUI runs health scan, quarantine and NTFS Doctor synchronously on the GUI thread.**
- `src/gui/mainwindow.cpp:2164, 2325-2342, 2527` and `src/gui/reviewdialog.cpp:588-592` run
  `LibraryHealth::scan/quarantine`, `NtfsDoctor::fixCompatData` and per-plan preflight inline with
  `setOverrideCursor` — the event loop freezes for the duration (file renames on real libraries).
  ARCHITECTURE.md's "does not block the GUI event loop" only holds for scan/plan/move.
- Evidence: code reading.
- Fix: move these onto the existing worker-thread pattern (or accept and fix the doc).

### Low

**L1. Leftover `.slm-part-*` temp files are never cleaned on resume.**
`src/core/copyengine.cpp:1086` makes verification *ignore* destination files named `.slm-part-*`,
so a crash mid-file leaves the temp in the destination tree; a later resume that verifies the
component as "reused" leaves the orphan forever (disk leak, and Steam sees the stray file).
Fix: on resume-reuse (and after successful copy), unlink `.slm-part-*` entries in the destination
tree. (`copyTree` itself is fine — it renames its own temp on success.)

**L2. VDF `\x` escape parsing accepts signs/whitespace.** `src/core/vdf.cpp:113-124` uses
`QByteArray::toInt(&ok, 16)`, which accepts leading `+`/`-`/whitespace; `"\x-1"` becomes byte 0xFF.
Harmless for Steam's real files; noted for parser correctness. Fix: validate both chars are hex
digits manually.

**L3. `JournalStore::readObject` has no size cap** (`src/core/journal.cpp:96-109`) — a huge
`journal.json` is read fully into memory. The state dir is 0700 user-owned, so this is defense in
depth. Fix: cap at e.g. 4 MiB like the VDF loaders.

**L4. CLI/doc drift: `recover --resume` failure exits 1, not 3** (`src/cli/main.cpp:520-527`), while
CLI.md says exit 3 = "move started but failed during execution". Also `recover` never prints the
journal path on failure. Low doc/code consistency fix.

**L5. GUI accessibility:** review table has `NoSelection` + `Qt::NoFocus` with checkbox cell widgets
and an unnamed check column (`src/gui/reviewdialog.cpp:383-384`, `gamemodel.cpp` `headerData` returns
empty for CheckColumn) — keyboard/screen-reader reachability of per-game checkboxes is doubtful.
Window geometry is saved only in `closeEvent` (`mainwindow.cpp:2872-2877`), so logout/kill loses it.

**L6. Artwork cache grows unboundedly** (`src/gui/artworkprovider.cpp:78-80,157`): one file per
appid, no eviction/size cap. Cosmetic: the `header.jpg` fallback is stored under the
`library_600x900` filename. Low.

**L7. Dead code / tidy-ups:** `beginPlanning` declared but never defined/called
(`src/gui/mainwindow.h:94`); `LibraryFoldersFile::reload` unused (`src/core/library.cpp:262`);
global `QTextStream out/err` in `src/cli/main.cpp:30-31` (clang-tidy
`bugprone-throwing-static-initialization`); deprecation warnings in `tests/tst_gui.cpp:237,239`;
cppcheck shadowing/style items listed in Baseline. Low.

**L8. `get.sh` verifies downloads against `SHA256SUMS` from the same origin** (same release, TLS
to github.com) — fine against corruption, not against a compromised repo/CI; provenance
attestations exist for release artifacts (release.yml), but `get.sh` does not verify them. Note
only; the threat model is "latest from the repo". Low.

**L9. TSan (tst_gui):** two data-race warnings touching `MainWindow::onSelectionChanged`
(`mainwindow.cpp:902-903`) against a worker thread, attribution unclear without Qt debug symbols;
rest of the suite's TSan output is Qt-internal noise. Unverified — recommend a rerun with
`QT_...`/debug Qt before acting. Low/unverified.

**L10. Doc drift, minor:** README says "No Flatpak" while `packaging/flatpak/` + `flatpak.yml`
exist (INSTALL.md/PACKAGING.md correctly call it an experimental CI artifact that is *not*
published as a release asset — release.yml indeed excludes it). ARCHITECTURE.md says batch planning
"reuses a planner thread per game" — a new `PlanThread` is created per game (`mainwindow.cpp:1743`).
CLI.md exit-code table vs `recover` (L4). Low.

### Positive observations (verified, no action needed)

- Transaction order, atomic file finalization (`.slm-part-*` + `rename(2)`,
  `copyengine.cpp:269,406-420`), `syncfs` before commit (`executor.cpp:529-547`), VDF hash
  re-check before commit (`:580-584`), VDF-restore on source-manifest-removal failure
  (`:607-614`), descriptor-anchored no-follow `removeTree` with mount-boundary refusal
  (`fileops.cpp:135-260`), rollback path validation and VDF-first ordering (`executor.cpp:880-1030`),
  root refusal, 30 s process polling, prefix same-path skip, journal opId/path validation —
  all match SAFETY.md.
- `tst_mover` (28 tests) covers shared prefix, relative symlinks, same-size corruption rejection,
  parallel copy/verify, hardlinks, sparse holes, cancel/pause, resume-repair, rollback unsafe-journal
  rejection, keep-source, batch VDF refresh, NTFS blockers, prune retention. `tst_fileops` covers
  symlink-swap resistance. ASan/UBSan clean; TSan clean for the copy/verify engine.
- Shell scripts are shellcheck-clean and fail-closed (checksum before execute, path validation in
  uninstall, EUID checks). CI/release pin actions by SHA, pin packaging tools by sha256, and add
  build-provenance attestations.

---

## Proposed features (separate from bug fixes)

| # | Feature | Benefit | Effort | Risk |
| --- | --- | --- | --- | --- |
| F1 | Crash/power-loss injection harness for every executor phase (kill at each `setPhase`, assert resume/rollback outcome) | Directly closes the H1 class of gaps; TESTING.md lists it as missing coverage | Medium | Low (test-only) |
| F2 | Per-file hashes persisted in the journal | Faster resume/verification of huge games; reliable reuse | Medium | Medium (journal format change; must stay backward compatible) |
| F3 | `copy_file_range` fallback + per-fs reflink capability cache | Faster copies on more fs pairs; avoids retrying unsupported FICLONE | Low-Medium | Low |
| F4 | Split `mainwindow.cpp` (2879 lines) into a transfer-queue controller + focused dialogs | Maintainability; ROADMAP already lists this | High | Low (refactor only, no behavior change) |
| F5 | Eviction/size cap for the artwork cache; fix `header.jpg` stored under `_600x900` name | Bounded disk use; correct filenames | Low | Low |
| F6 | Keyboard/accessibility pass on review table (focusable checkboxes, named check column, shortcuts) | Usability/a11y; TESTING.md lists as missing | Low-Medium | Low |
| F7 | Make `SLM_DISABLE_ARTWORK` authoritative in settings UI (grey out the checkbox when set) | Restores the privacy guarantee visibly | Low | Low |
| F8 | D-Bus sleep-inhibition via async calls + failure surfaced in UI | No GUI freeze; user knows if inhibition failed | Low | Low |
| F9 | Verify build-provenance attestations in `get.sh` (in addition to SHA256SUMS) | Supply-chain hardening | Medium | Low |
| F10 | Refuse tmpfs/ramfs/overlay destinations as blockers (or doc change) | Matches "block-backed only" claim in SAFETY.md | Low | Low |

Recommended order if approved: H1, H4, H2, H3, H5 (safety/recovery), then M1-M3, then the rest
by severity.

## What I could not verify here

- Real NTFS behavior (no root, no loop devices): `tests/manual/ntfs-loop.sh` not run.
- Real Steam client interaction and real-machine acceptance (docs/TESTING.md) — no Steam install in
  this sandbox; process detection was exercised only via the injected test inspector.
- GUI behavior under a real display (tests use `QT_QPA_PLATFORM=offscreen`); TSan GUI warnings (L9)
  lack symbol attribution.
- `desktop-file-validate` / `appstreamcli` not installed locally (CI runs them).
- Power-loss semantics on real hardware (ext4/btrfs/NTFS journal behavior) — reasoned only.
