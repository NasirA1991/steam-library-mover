# REVIEW — Steam Library Mover `release/0.3.0` vs. the current release line

- Reviewed branch: `origin/release/0.3.0` @ `415b54f` ("Prepare v0.3.0 with artwork grid and
  transfer recovery improvements", 2026-12-28) — a single squashed commit on top of `main`.
- Comparison base: `origin/main` @ `7fb5aaf` = tag **v0.2.1**, the newest published release
  (there is no `v0.2.4` tag or release on the repo — tags run v0.1.0 … v0.2.1 — so I reviewed
  against v0.2.1/`main`; if your "0.2.4" is an internal build, the same analysis applies, since
  `main` is what the branch diffs against).
- Diff scope: 39 files, +1155/−484 lines. CLI (`src/cli`), `get.sh`/`install.sh`/`uninstall.sh`,
  `docs/CLI.md`, `tests/manual` are untouched; everything else is in scope below.
- Reviewer: Mistral Vibe (independent review pass). Date: 2026-12-28.

## Method / verification actually performed

- Read the full 3,081-line diff plus the complete post-change text of every touched core/GUI
  file (`executor.cpp`, `copyengine.cpp`, `fileops.cpp`, `filetree.cpp`, `gamemodel.cpp`,
  `mainwindow.cpp`, `artworkprovider.cpp`, `gamegrid.cpp`, …), the docs deltas, and the
  pre-existing `REVIEW.md` (Phase 1 audit at `d09842f`) for context.
- Built the branch from scratch: `cmake -G Ninja -DCMAKE_BUILD_TYPE=Debug` (Qt 6.12.1, GCC) —
  **clean build, 0 warnings** under `-Wall -Wextra -Wpedantic`.
- `ctest`: **15/15 test binaries pass** (`tst_mover`: 42 passed, `tst_gui`: 9 passed, …).
- ASan+UBSan build (`-fsanitize=address,undefined`, leak detection on): **15/15 pass, no
  sanitizer reports**.
- Test counts grew vs. v0.2.1: `tst_mover` 38 → 41 test functions, `tst_gui` 7 → 8.
- No real Steam library was touched; all execution was against `/tmp` fixtures via the test
  suite (same as the Phase 1 review).

Severity scale (same as `REVIEW.md`): Critical = plausible user-data loss; High = safety
guarantee broken / recoverability lost; Medium = limited-impact bug or doc/code drift on a
safety claim; Low = polish.

---

## Executive summary

`release/0.3.0` is a genuine improvement over v0.2.1 on every axis that matters for this tool:
the move transaction is harder to corrupt, recovery is meaningfully safer (it now refuses to
delete the last good copy and refuses to clobber unrelated Steam database edits), the GUI
gains a real artwork grid with a coherent selection model, and the whole thing builds
warning-free with 15/15 tests and a clean ASan/UBSan run. I found **no Critical or High
findings**. The regressions/risks I did find are all Medium-or-Low and mostly deliberate
trade-offs (stricter refusal of ambiguous recovery states, refusing unrepresentable
filenames, stripping special permission bits) — listed honestly in section 4.

---

## 1. What is genuinely better

### 1.1 Safety & recovery (core) — the strongest part of this release

- **Commit-boundary journal writes are now fatal if they fail.** `setPhase()` returns
  `writeJournal()`'s result and the three commit phases (`WritingManifest`, `UpdatingVdf`,
  `RemovingSourceManifest`) now abort with a clear message instead of proceeding with an
  unjournaled commit (`src/core/executor.cpp:662,671,702`). Previously a failed journal write
  was only logged and the move continued.
- **Steam metadata is read back before the source manifest is removed.** Right before
  `QFile::remove(manifestPath)`, the executor re-reads the source manifest, the destination
  manifest and `libraryfolders.vdf` and compares them byte-for-byte with what it wrote; any
  mismatch fails the move with *both payloads kept* (`executor.cpp:705-709`). Also the
  source manifest hash is checked against the plan snapshot before commit. This closes the
  "something else touched Steam metadata mid-commit" window. Tested by
  `changedManifestDuringCommitPreservesBothCopies`.
- **VDF save failure no longer blindly deletes the destination manifest.** If
  `libraryFile.save()` fails, it re-reads the live VDF and only removes the destination
  manifest if the live file still hashes to the original snapshot (i.e. the source is still
  authoritative); otherwise both copies are kept (`executor.cpp:694-700`).
- **Source-change detection around every file copy.** `copyRegularFile` now opens the
  source with `O_NONBLOCK` and `fstat`s it *before* copying, rejecting the file if
  dev/ino/size/mtime differ from the scan entry; after copying it re-`fstat`s and rejects on
  size or ctime change, so a digest of a changing file is never cached as final
  (`copyengine.cpp:260-273, 419-427`). The cached source hash fields are now only written
  when the copy fully succeeded.
- **Never discard the destination when the source shrank.** New `sourceSizeIntact()` is
  checked before both repair-recopy and rollback delete a destination tree
  (`executor.cpp:117-137, 549-552, 577-580, 1212-1216`). Tested by
  `resumeRefusesReuseWhenSourceShrankBeforeCrash` (repair *and* rollback both refuse while
  the destination copy survives).
- **Forced process check before every destructive cleanup.** The cleanup loop now calls
  `checkProcesses(true)` (unthrottled) before *each* component removal instead of relying on
  the 30 s-throttled copy-loop check (`executor.cpp:726-733`). Tested by
  `steamStartingAtCleanupPreservesSource`.
- **Rollback is now bound to the actual game and refuses to clobber unrelated Steam edits.**
  `planFromJournal` now validates that appId/installDir match the *parsed source manifest*,
  that every non-skipped component's source/destination exactly equals the expected path under
  the recorded libraries (including resolved `compatdata` for prefixes), rejects symlinked
  leaves, redirected parents, duplicate kinds, negative sizes, and source == destination
  (`executor.cpp:806-900`). `rollbackOperation` additionally verifies the live source
  manifest and destination manifest against the backups, runs `sourceSizeIntact` on every
  component, and if `libraryfolders.vdf` differs from the backup it *replays the single
  planned edit in memory* and only restores the backup if the current file equals that exact
  result — unrelated Steam changes stop rollback instead of being overwritten
  (`executor.cpp:1184-1236`). All covered by rewritten
  `rollbackAfterVdfCommitWhileSourceShrank…`/`cancelAndRollback` tests.
- **`fsutil::readFile` hardened** and used everywhere metadata is read (manifests, VDF,
  journal, scan cache): opens `O_RDONLY|O_NONBLOCK`, requires `S_ISREG` via `fstat` on the
  descriptor (a FIFO/device at a metadata path can no longer hang or be read), enforces the
  size cap, and verifies the read is complete and EOF-terminated (detects change mid-read)
  (`fileops.cpp:349-374`; test `boundedMetadataReads` incl. a `mkfifo` case).
- **Copy refuses lossy names and strips special bits.** The scanner rejects filenames and
  symlink targets that don't round-trip through the text encoding, and `readdir` error
  handling is now correct (`filetree.cpp:86-176`); `chmod`/`fchmod` apply `mode & 0777`,
  dropping setuid/setgid/sticky (`copyengine.cpp:123, 441`). Both documented in
  `docs/SAFETY.md`. Tested by `rejectsLossyPaths` and `copyProtectsPayloadNamesAndModes`
  (06755 → 0755).
- **Long symlink/hardlink names now work.** The `.slm-link-*` temporary is created in the
  parent directory with a short `QUuid`-based suffix instead of appending to the full
  destination path (which could exceed `NAME_MAX`) (`copyengine.cpp:821, 868`).
- **Stray temporaries are collected, not rescanned.** `verifyTree` gained a `strayTemps`
  out-param: `.slm-part-*`/`.slm-link-*` destination-only entries no longer fail verification
  but are reported, and resume removes exactly those after a clean verify — replacing the
  old full-tree `removeStrayTempFiles` rescan that only handled files
  (`copyengine.cpp:1038, 1135-1160`; executor resume path). Now also handles symlink
  strays (test updated to use one).

### 1.2 UI / features (GUI)

- **Artwork grid view** (`src/gui/gamegrid.cpp`, new): icon-mode `QListView` sharing the same
  `GameTableModel`, custom tile delegate (artwork, checkbox, name, size, status), click or
  Space/Return to toggle, persisted via `window/grid`. The List/Grid toggle is a real
  `QButtonGroup` in the top row. Tested end-to-end in `tst_gui::gridAndFilteredSelection`
  (toggle via mouse and keyboard, view persistence across window reopen).
- **Selection is decoupled from filtering.** Checked games survive search/library/status
  filters (`m_checked` is independent of `m_visible`); the count label shows
  "N hidden by filters"; the list header is now a tri-state checkbox (☐/⊟/☑) that toggles
  all *visible* games; **Clear** removes every check including hidden ones
  (`gamemodel.cpp`, `mainwindow.cpp:1137-1160, 1536-1560`). The old footgun — re-reading the
  stale row selection on every filter change and silently re-checking games — is fixed by only
  merging *added* selection ranges (`mainwindow.cpp:518-533`).
- **Search UX**: Ctrl+F focuses/selects the search box, Esc clears it, clear button enabled,
  accessible names on search/filters/sort/destination/grid (`mainwindow.cpp:355-380`).
  Search covers name, appid and install dir (unchanged semantics).
- **Destination capacity preview**: the transfer bar (now a full-width bottom strip) has a
  slim `QProgressBar` showing estimated destination usage after the move plus a
  "~X free after move" label (`mainwindow.cpp:1570-1590`).
- **Duplicate library labels disambiguated** in-app (`distinguishLibraries` appends the
  folder name / "(2)" when display names collide) without touching the on-disk VDF.
- **Toolbar shows Steam state** ("✓ Steam is closed" inline when closed; "Quit Steam" action
  only visible while Steam runs), banner hidden in the compact state
  (`mainwindow.cpp:1657-1700`).
- Library sidebar items now show "free · fs type · N games" and drive icons; list restyled
  (no alternating rows, no borders, checked rows get a highlight tint via
  `Qt::BackgroundRole`); dark-theme highlight softened `#3b82f6 → #35546e`; review button
  styled as the primary action.
- **Artwork provider hardening**: disabling artwork now aborts in-flight replies (after
  disconnecting, so a rapid re-enable can't publish stale results), the `m_active` counter
  (which could drift) is replaced by `m_replies.size()`, and downloads are capped at 5 MiB
  via `setReadBufferSize` + `readyRead`/`downloadProgress` aborts; replies must be JPEG/PNG
  magic with status 200 (`artworkprovider.cpp`). `SLM_DISABLE_ARTWORK` stays authoritative.
- Accessibility: accessible names/descriptions on the grid, search, combos, capacity bar;
  header tooltips.

### 1.3 Performance

- **Quick mode no longer hashes payloads it will never use**: `copyTree` now receives
  `fullVerify ? &copyHashes : nullptr`, so quick moves skip SHA-256 entirely during copy
  (v0.2.1 computed and discarded them). Verification semantics unchanged.
- Scanner avoids formatting the `dev:ino` string for ordinary (linkCount ≤ 1) files
  (`filetree.cpp:168-177`).
- Copy buffers are allocated lazily per worker instead of one up-front buffer per tree.

### 1.4 Tests, build, CI, packaging

- 6 new/strengthened tests (see §3); full suite green incl. ASan/UBSan; zero compiler
  warnings (the Phase 1 review had 2 deprecated-declaration warnings).
- CI workflow version strings bumped consistently (v0.3.0); the get.sh CI jobs use a
  local HTTP fixture, so they don't depend on the tag existing — no CI landmine on the branch.
- `CHANGELOG.md` has a proper 0.3.0 section that matches the code; metainfo gained a 0.3.0
  release entry; AUR packaging bumped; screenshots updated + new `game-grid.png`;
  `docs/SAFETY.md` was rewritten to match the new, stricter rollback/resume behavior —
  docs and code agree (I verified each claim against the implementation).

---

## 2. Bug fixes folded in (vs. v0.2.1 behavior)

- Journal write failure at a commit boundary no longer proceeds unjournaled (§1.1).
- Rollback after a crash in the VDF-commit window now also survives an *independently modified*
  `libraryfolders.vdf` (refuses instead of overwriting it) — this was Phase 1 finding H-class
  territory; now closed.
- Crafted/malformed journals are much harder to weaponize: components must exactly match the
  planned app's paths under the recorded libraries, backups must live in the state dir
  (`backup == JournalStore::backupDir(opId)`), duplicates/negative sizes/symlink leaves/
  redirected parents all refuse.
- Source file swapped/changed between scan and copy, or modified mid-copy, now fails the
  move instead of committing a partial game with a "verified" label.
- Symlink/hardlink temporaries can no longer fail with `ENAMETOOLONG` on deep/long names.
- Reading a FIFO/device planted at a metadata path can no longer hang or be parsed as a
  journal/VDF/manifest.
- Artwork: oversized/bogus image responses are aborted/capped; disabling artwork cancels
  pending downloads instead of letting them finish.
- GUI: stale-selection re-check footgun fixed; grid/list share one selection model without
  feedback loops.

---

## 3. Test coverage added (all passing)

| Test | What it proves |
|---|---|
| `tst_mover::changedManifestDuringCommitPreservesBothCopies` | External manifest edit during commit → move fails, both payloads kept |
| `tst_mover::steamStartingAtCleanupPreservesSource` | Steam starting at cleanup → source payload preserved, done-with-warnings |
| `tst_mover::copyProtectsPayloadNamesAndModes` | setuid bits stripped (06755→0755), 251-char symlink name copies, stray temp reported not fatal |
| `tst_mover::cancelAndRollback` (extended) | Tampered journal destination (`…/steamapps`) refused by both `canResume` and rollback |
| `tst_mover::rollbackAfterVdfCommit…` (rewritten) | Independent VDF edit → rollback refuses and preserves everything; clean replay → rollback works, backup restored |
| `tst_mover::resumeRefusesReuseWhenSourceShrankBeforeCrash` (extended) | Source-only loss → resume-repair and rollback both refuse, destination copy kept |
| `tst_mover::resumeReusesVerifiedAndRemovesLinkTempFiles` | Symlink-type `.slm-link-*` stray removed on resume |
| `tst_gui::gridAndFilteredSelection` | Grid toggle by mouse+Space, hidden-checked count, header toggle-all-visible, capacity bar visible, Clear, view persisted across restart |
| `tst_gui::startupAndSelection` (extended) | Ctrl+F focuses search, Esc clears |
| `tst_fileops::boundedMetadataReads` | size cap, directory refused, FIFO refused |
| `tst_filetree::rejectsLossyPaths` | non-UTF-8 symlink target / filename → scan fails with clear error |

---

## 4. Potentially worse / regressions / risks (honest list)

All Medium or Low; none block shipping. Ordered by importance.

1. **Stricter recovery can refuse to act in rare, ambiguous states (Medium, deliberate).**
   `planFromJournal` now parses the source manifest and binds every component path to exact
   expected strings; rollback additionally refuses when the VDF changed independently or a
   manifest doesn't match its backup. Safe direction, but a user with an unfinished 0.2.x
   operation whose library paths were recorded with different normalization (trailing slash,
   `..`, symlinked library root for the *game* component) could see resume/rollback refused
   with "Journal component paths do not match…". The journal format itself is unchanged and
   0.2.x journals written by the planner should match (planner builds paths with the same
   `joinPath`), but this is the one place 0.3.0 can be *less* helpful than 0.2.1, by design.
   Mitigation already present: clear error messages + both copies preserved. Suggestion: in the
   Recovery dialog, show the *reason* next to the button (the CLI already prints it) and offer
   a "show journal" affordance.
2. **Non-UTF-8 filenames now refuse the whole scan/move (Medium, deliberate).** A game
   directory containing a filename that doesn't round-trip through UTF-8 previously copied
   lossily; now `FileTree::scan` fails the whole operation. Correct for a data-mover, but it
   means some real-world libraries (rare on Linux, more common from Windows-formatted
   drives) become unmovable until renamed. Documented in SAFETY.md; error message includes
   the hex bytes. Fine as-is; just be aware support questions may follow.
3. **setuid/setgid/sticky stripped on copy (Low, deliberate).** Documented; irrelevant for
   almost all Steam payloads.
4. **`docs/RELEASE_NOTES.md` lost the bold "alpha release of a tool that moves real game
   files" disclaimer** (Medium-Low, docs). The 0.3.0 notes are shorter and the safety wording
   moved down; the title still says "alpha" and a Safety notes section remains, but the
   strongest warning is no longer bolded at the top. Recommend restoring a one-line bold
   warning at the top of the 0.3.0 notes.
5. **README on the branch says "Development version v0.3.0"** — if this branch merges to
   `main` before the `v0.3.0` tag/release exists, the README points at a release that isn't
   published yet. Cosmetic; fix ordering at merge time.
6. **"~X free after move" counts payload only** (Medium-Low, UX). Prefix/shadercache/workshop
   bytes aren't in the capacity bar or the projection label (they are mentioned in the
   destination-combo tooltip and the details tooltip). For a Proton game with a 20 GB prefix
   the preview can look much rosier than reality. Suggest including moved prefix bytes in the
   estimate, or labeling the bar "payload only".
7. **Saved header state overrides the new column order for existing users (Low).**
   `moveSection(SizeColumn, last)` runs before `restoreState(savedHeader)`, so users with a
   saved `window/tableHeader` keep the old order. Harmless; consider versioning the settings
   key (`window/tableHeader2`) to give everyone the new default once.
8. **Compact Steam-status tooltip is set on the hidden banner** (Low). When Steam is
   closed the banner is hidden and the toolbar label shows "✓ Steam is closed", but the
   explanatory tooltip was set on `m_banner` (`mainwindow.cpp:1674-1677`). Move it to
   `m_closedStatus`.
9. **List-row selection still checks but never unchecks (Low, pre-existing semantics).**
   Selecting rows in List adds them to the checked set; only checkbox/header/Clear/grid toggle
   remove. Asymmetric with the grid, where click toggles. Consider making row click toggle, or
   documenting it.
10. **`gamegrid.h` isn't listed in `CMakeLists.txt`'s `slm_gui` sources** (nit; the `.cpp` is,
    headers aren't required, but other headers like `theme.h` are listed). Add it for IDE
    completeness.
11. **`planFromJournal` now parses the source manifest on every resume/rollback** — small
    extra I/O, and a corrupt source manifest makes recovery refuse (fail-safe). Acceptable.

No Critical/High findings. Nothing in this release makes data loss *more* likely than v0.2.1;
the changes consistently fail safe (keep both copies, refuse ambiguous rollback).

---

## 5. Suggested improvements (not blockers)

1. Include Proton prefix / shadercache / workshop bytes in the transfer-bar capacity
   estimate, or at least label the bar "payload only" (§4.6).
2. Recovery dialog: surface the exact refusal reason inline and add "copy journal path /
   open log" buttons — the CLI already prints these; the GUI should too.
3. Consider a one-way "force restore VDF backup" expert action behind a warning for the
   independent-VDF-change case, *or* a diff view of backup vs. current
   `libraryfolders.vdf` so users can decide manually (§4.1). Never auto-overwrite.
4. Version the `window/tableHeader` settings key when changing default column order (§4.7).
5. Move the Steam-closed tooltip onto the toolbar status label (§4.8).
6. More tests worth adding: duplicate-library-label collision (`distinguishLibraries`
   " (2)" suffix path), artwork disable→re-enable race (abort-then-refetch), header
   tri-state toggle with a mixed visible/hidden selection, and a resume of a 0.2.1-written
   journal fixture for format compatibility.
7. Add `src/gui/gamegrid.h` to the CMake source list (§4.10).
8. When a scan refuses an unrepresentable filename, the error could name the game/install
   dir, not just the directory — small UX win for §4.2.

---

## 6. Area-by-area notes

- `src/core/executor.cpp` (+277/−…): see §1.1. The `execute()` transaction is now:
  revalidate → backup → per-component copy/verify (with resume reuse + stray-temp cleanup +
  source-intact guards) → syncfs → commit preflight → manifest hash check → journaled
  manifest write → journaled VDF update (with save-failure handling) → journaled
  source-manifest removal preceded by a 3-way read-back → per-component forced process
  check + cleanup. Every destructive step is journaled or guarded. **Better.**
- `src/core/copyengine.cpp`: pre/post-copy source identity checks, mode masking, short temp
  names in parent dir, lazy buffers, stray-temp reporting, quick-mode hash skip. **Better.**
- `src/core/fileops.cpp`: hardened `readFile` (regular-file only, size cap, complete-read
  check) + `uniqueSuffix()`. **Better.**
- `src/core/filetree.cpp`: readdir errno handling, lossy-name rejection, inode-key micro-opt.
  **Better (with the §4.2 caveat).**
- `src/core/journal.cpp`, `library.cpp`, `scancache.cpp`, `appmanifest.cpp`, `planner.cpp`:
  all metadata reads now go through hardened `fsutil::readFile`; planner revalidate uses it
  too. **Better, uniform.**
- `src/gui/gamegrid.cpp` (new), `gamemodel.cpp`, `mainwindow.cpp`, `librarydelegate.cpp`,
  `theme.cpp`, `artworkprovider.cpp`: see §1.2. **Better overall**; nits in §4.6–4.9.
- `tests/`: +6 tests/strengthened cases, all green incl. ASan/UBSan. **Better.**
- Docs (`CHANGELOG.md`, `docs/RELEASE_NOTES.md`, `docs/SAFETY.md`, `docs/ROADMAP.md`,
  `README.md`), metainfo, AUR packaging, CI version strings: consistent with the code, except
  the §4.4 disclaimer weakening and §4.5 README wording.
- Untouched and still fine: `src/cli`, installer scripts, `docs/CLI.md`, manual tests.

## Bottom line

Ship it. `release/0.3.0` is strictly safer than v0.2.1 in the ways that matter for a tool
that moves real game files, the new grid/selection UX is coherent and tested, and the build
is clean with 15/15 tests + clean sanitizers. The only real follow-ups are the small UX/docs
nits in §4 (capacity estimate scope, release-notes disclaimer, tooltip, header-state key) and
the optional recovery-dialog affordances in §5.
