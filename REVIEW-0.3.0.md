# REVIEW — Steam Library Mover v0.3.0

- Reviewed branch: `release/0.3.0`
- Reviewed commit: `415b54f` ("Prepare v0.3.0 with artwork grid and transfer recovery improvements")
- Baseline: `v0.2.1` (`7fb5aaf`)
- Review branch: `review/0.3.0-findings`
- Date: 2026-12-28
- Scope: `git diff v0.2.1..415b54f` — 39 files, +1155 / -484
- This branch adds review notes only; no application source was changed.

> Baseline note: the repository and GitHub releases contain no `v0.2.4` tag or
> release. The latest release is `v0.2.1`, and the locally installed CLI also
> reports `0.2.1`. If a private `0.2.4` build exists elsewhere, this review needs
> to be re-baselined against it.

## Verification

- `ctest --test-dir build --output-on-failure`: **15/15 pass**.
- ASan build, selected suites (`tst_mover`, `tst_gui`, `tst_fileops`,
  `tst_filetree`): **4/4 pass**.
- TSan was not re-run for this review.
- No move was attempted against a real Steam library; testing used the
  repository's temporary fixtures.
- The fresh-destination reproduction described in H1 used a temporary harness
  built against `libslm_core.a` and `tests/test_helpers.h`; the harness is not
  part of this branch.

## Verdict

This is a strong iteration. The UI redesign is directionally right, the
journal/commit/recovery hardening is materially stronger than 0.2.1, and the
new tests cover meaningful failure modes rather than only happy paths.

Before merging or tagging a beta, I would fix H1 (a real recovery regression),
M1 (theme switch regresses the new sidebar icons), and decide how much of the
list-view interaction model Grid should have (M2). M3 and the low-severity
items are worthwhile polish.

## What is genuinely better

### UI

- List/Grid switch with persisted choice; Grid tiles support click and
  Space/Return toggling, and details follow the current tile.
- Filtered selections survive search and library filters. Hidden checked
  games are counted explicitly, and **Clear** has clear-all semantics.
- The list header can toggle all visible games, `Ctrl+F` focuses search, Esc
  clears search while it has focus, and the filter/sort controls gained
  accessible names.
- The main window is cleaner: full-width transfer bar, destination capacity
  bar, toolbar Steam status, drive icons in the sidebar, distinct labels for
  libraries with identical display names, and a higher-contrast dark-theme
  selection color.
- Duplicate library labels are disambiguated for display without changing the
  on-disk VDF.

### Core and safety

- Commit boundaries now verify journal writes; the executor re-reads both
  manifests and `libraryfolders.vdf` before removing the source manifest, and
  rejects a source manifest that changed after planning.
- Rollback validates component paths against the recorded game/library,
  checks source and destination manifests against backups, checks source
  payload sizes before deleting destination files, and refuses to overwrite
  independent `libraryfolders.vdf` edits. If the VDF matches exactly the
  planned single edit, rollback replays that edit in memory before restoring
  the backup.
- Copying now detects source identity/metadata changes before and after a
  file copy, strips setuid/setgid/sticky bits, rejects filenames and symlink
  targets that cannot round-trip losslessly, and reports `readdir()` failures.
- Recovery only removes `.slm-part-*` / `.slm-link-*` leftovers after
  verification, and preserves source-matching files that happen to use those
  prefixes. Long link names now use short temporary names.
- Metadata reads are bounded, reject non-regular files, and use
  `O_NONBLOCK` + `fstat`, closing the FIFO/device metadata-read hole.
- Running-process checks before each source cleanup component are no longer
  subject to the copy loop's 30-second throttle.
- Quick mode skips payload hashing; ordinary files no longer format inode
  keys; artwork disabling aborts in-flight requests and the read path is
  size-capped.

### Tests and documentation

- New tests cover commit-time manifest changes, Steam starting during
  cleanup, source shrinkage protection, rollback conflicts with independent
  VDF edits, lossy names/symlink targets, permission-bit stripping, long link
  names, and matching `.slm-part-*` game files.
- Changelog, release notes, AUR metadata, README instructions, and version
  references were updated together.

## Findings

### High

#### H1. A fresh destination library without `steamapps/compatdata` cannot resume or roll back

**Where**

- [`resolvedCompatDataTarget()`](src/core/executor.cpp#L106-L115)
- Prefix path binding in [`planFromJournal()`](src/core/executor.cpp#L824-L886)
- `canResume()` and `rollbackOperation()` both call `planFromJournal()`.

**What happens**

`planFromJournal()` recomputes the expected Prefix path from the *current*
filesystem state. For a Prefix component it does:

```cpp
const QString root = resolvedCompatDataTarget(library);
return root.isEmpty() ? QString() : joinPath(root, QString::number(id));
```

`resolvedCompatDataTarget()` returns empty when
`<library>/steamapps/compatdata` does not exist yet.

That state is normal: moving a Proton game into a newly created ext4 Steam
library that has never run a Proton title produces a planned Prefix component
at `<dest>/steamapps/compatdata/<appid>` even though the destination
`compatdata` directory does not exist at plan time. The planner creates it
while copying the prefix.

If the operation is cancelled or interrupted **before** the prefix component
is copied (most likely while copying/verifying a large game), the destination
still has no `compatdata` directory. Then:

1. `expectedPath(destLibrary, Prefix)` returns an empty string;
2. `matches()` fails;
3. `planFromJournal()` returns
   `"Journal component paths do not match this game's libraries"`;
4. both **Resume** and **Roll back** refuse the operation.

The source is still intact and the journal is valid; recovery is simply
blocked by an overly strict path re-derivation.

**Evidence**

Using a fixture with `libraryB` created by `makeFixtureSteam()` and then
removing `<dest>/steamapps/compatdata`, planning app `12345`, and cancelling
when verification starts:

```text
plan blockers: 0
prefix component: .../libraryB/steamapps/compatdata/12345 (bytes=6)
execute: ok=0 cancelled=1
unfinished ops: 1, compatdata exists at dest: 0
canResume=0 reason=Journal component paths do not match this game's libraries
rollback=0 error=Journal component paths do not match this game's libraries
```

The existing test fixture creates `compatdata` symlinks for both libraries by
default, so this case is not covered.

**Suggested fix**

For Prefix components, accept the planned raw path when `compatdata` is
absent, and also accept the resolved `compatdata` target when the directory
or symlink exists. Do not return an empty expected path merely because the
destination directory has not been created yet.

Add a regression test that:

- starts from a destination with no `steamapps/compatdata`;
- plans a Proton move;
- cancels during game copy/verification before the prefix is copied;
- asserts both `canResume()` and `rollbackOperation()` succeed (or at least
  that the operation is resumable), and that the source remains untouched
  until commit.

**Immediate workaround**

Creating `<dest>/steamapps/compatdata` manually before opening Recovery makes
the current checks pass, but this should not be required of users.

---

### Medium

#### M1. Switching themes reverts the sidebar to the old color-bar style and leaves stale destination icons

**Where**

- [`populateLibraries()`](src/gui/mainwindow.cpp#L860-L900) now sets
  `ui::driveIcon(library)`.
- [`refreshTheme()`](src/gui/mainwindow.cpp#L1734-L1744) still contains the
  0.2.1 branch: it clears the item icon and sets `ui::TypeColorRole`.
- [`populateDestinations()`](src/gui/mainwindow.cpp#L912-L918) bakes the
  current palette into combo icons; theme refresh does not rebuild them.

**Impact**

The initial view uses the new drive icons. After changing the theme from
Settings, library items lose their icon and revert to the old colored strip,
while the "All games" item keeps its icon. A rescan restores the icons, so
the UI flips again. Destination combo icons keep colors from the previous
palette and can become low-contrast in the opposite theme.

**Suggested fix**

Update `refreshTheme()` to set `ui::driveIcon(*library)` (and clear any
`TypeColorRole`) for library items, and rebuild destination item icons. Add a
GUI test that toggles the theme and checks the item decoration/palette state.

---

#### M2. Grid is a second-class view and its selection state diverges from List

**Where**

- [`GameGrid`](src/gui/gamegrid.cpp#L69-L106) only implements click toggling
  and Space/Return toggling.
- List-only connections:
  [`doubleClicked` and context menu](src/gui/mainwindow.cpp#L533-L536).
- Drag support exists only on `GameTableView`
  ([`dragsupport.cpp`](src/gui/dragsupport.cpp#L17-L20)).
- Grid's current index is mirrored into the table with `NoUpdate`
  ([`mainwindow.cpp`](src/gui/mainwindow.cpp#L572-L578)).

**Missing in Grid**

- Context menu: open install folder/prefix/manifest, SteamDB, ProtonDB,
  copy appid, and "Move to" actions.
- Double-click or Return to review a move; double-click currently only
  toggles checks.
- Drag a game onto a sidebar library.
- Select all visible games (the header checkbox exists only on the table).
- A view-aware details hint: the empty-details text still says "drag games
  from the list" even when Grid is active
  ([`mainwindow.cpp`](src/gui/mainwindow.cpp#L1391-L1392)).

**Selection divergence**

Switching to Grid leaves the table's row selection in place while Grid changes
only checks and current index. A concrete sequence:

1. List: select/check game A.
2. Grid: click A to uncheck it. Grid's current index is A, but the table
   selection still contains A.
3. Switch back to List: row A is still highlighted as selected while its
   checkbox is unchecked.

Grid also has no model-column check state for the view's display column
(`GameTableModel::CheckColumn` holds `CheckStateRole`, while Grid's model
column is `NameColumn`), so assistive technology may not expose checked state
as clearly as it does in the table.

**Suggested fix**

Bring Grid to parity or make it explicitly a "tile picker": wire
`activated`/`doubleClicked` to `reviewMove`, add the same context menu, add
drag support, and expose select-all-visible in Grid. Clear or synchronize the
table selection when entering/leaving Grid. Make the details hint
view-aware. Expose check state through an accessible role on the displayed
column or a custom accessible interface.

---

#### M3. The new capacity preview can mislead

**Where**

- [`updateSummary()`](src/gui/mainwindow.cpp#L1574-L1580).
- Payload source is the manifest-reported `game->sizeOnDisk`
  ([`selectedPayloadBytes()`](src/gui/mainwindow.cpp#L1490-L1498)).

**Issues**

- Moving between two libraries on the **same mount** does not change net free
  space after cleanup, but the UI subtracts the payload as if it did.
- Prefix, shadercache, and Workshop bytes are excluded; the release notes say
  "reported game payload", so this is intentional, but the 5 px bar has no
  visible label explaining that it is payload-only.
- When payload exceeds free space, the bar clamps to 100% with no
  over-capacity state or warning color.
- The bar is unlabeled; only the accessible name describes it.

This projection existed in 0.2.1, but the new visual bar makes it more
prominent. Suggested fix: compute per-mount net change where possible, label
the estimate as payload-only (or include extra components from a fresh plan),
and give >80% / >95% / over-capacity states.

---

### Low

#### L1. Smaller UI polish and regressions

- **Steam status accent and tooltip are lost**: when Steam is closed,
  `applySteamStatus(false)` puts its tooltip on the hidden `m_banner` and
  passes the accent color only to the hidden banner's stylesheet; the visible
  `m_closedStatus` is a plain label
  ([`mainwindow.cpp`](src/gui/mainwindow.cpp#L1672-L1686)).
- **Source summary can clip silently**: `m_sourceSummary` uses
  `QSizePolicy::Ignored` without eliding or a tooltip
  ([`mainwindow.cpp`](src/gui/mainwindow.cpp#L619-L626)).
- **Heading subtitle is flush with the pane edge** and duplicates the status
  bar's information; it is added directly to `rightLayout` without the 12 px
  margin used by the heading/filter rows
  ([`mainwindow.cpp`](src/gui/mainwindow.cpp#L375-L383)).
- **Old saved header state overrides the new column order**: `moveSection()`
  runs before `restoreState(headerState)`
  ([`mainwindow.cpp`](src/gui/mainwindow.cpp#L494-L500)); upgrading users keep
  the old Payload-before-Drive order while fresh installs get Payload last.
- **Clear shifts the transfer controls**: it is inserted at index 1 and hidden
  when nothing is checked
  ([`mainwindow.cpp`](src/gui/mainwindow.cpp#L654-L665)).
- **Table icon slot is landscape, preferred artwork is portrait**: the table
  uses 62x44 / 84x64 icon slots
  ([`mainwindow.cpp`](src/gui/mainwindow.cpp#L1126-L1127)), while Steam artwork
  lookup prefers `library_600x900.jpg/png`
  ([`scanner.cpp`](src/core/scanner.cpp#L239-L254)). `QIcon` preserves aspect
  ratio, so portrait capsule art becomes narrower and leaves extra blank
  space in the row. The README screenshots use landscape demo art, which
  masks this; re-check screenshots with real 600x900 artwork.
- **Esc scope**: Esc clears search only while the search box has focus
  (`Qt::WidgetShortcut`), while the release notes/changelog say "Game search
  supports Ctrl+F and Esc"
  ([`mainwindow.cpp`](src/gui/mainwindow.cpp#L370-L372)). The README is more
  precise ("Press Esc in the search box").
- **Grid checkbox contrast and accessibility**: the checkbox is painted
  directly over artwork with no scrim/backing; the list-header checkbox is a
  Unicode glyph rather than a real accessible checkable control.

#### L2. Core residuals

- **Final journal write is ignored**: after source cleanup,
  [`writeJournal()`](src/core/executor.cpp#L752-L756) can fail while the
  result still reports success. Since the source manifest is already removed,
  the on-disk journal may remain `in-progress` and list in Recovery as an
  operation that can neither resume nor roll back. The
  `setPhase(Phase::RemovingSourcePayload, ...)` return is also ignored
  ([`executor.cpp`](src/core/executor.cpp#L722-L724)). Check the return and
  downgrade/report the result if journaling fails.
- **Rollback source scans run on the GUI thread**: the new
  `sourceSizeIntact()` checks scan the whole source tree for each existing
  destination component
  ([`executor.cpp`](src/core/executor.cpp#L1210-L1214)), while the Recovery
  dialog calls `rollbackOperation()` synchronously
  ([`mainwindow.cpp`](src/gui/mainwindow.cpp#L2888-L2896)). A large game can
  freeze the window. Move it to a worker with progress/cancel.
- **Stricter journal validation and older journals**: `planFromJournal()` now
  requires Game + Manifest components, exact component paths, and rejects
  unexpected skip components; this is a security improvement, but add a
  migration test using a journal generated by 0.2.1 to make sure legitimate
  old operations still resume/roll back.
- **Documented residual limit remains**: planned-size validation compares
  total bytes, not per-file content signatures captured at plan time.
  Same-size source content changes can still evade the planned-size check
  (the release notes say this honestly). The copy-time hash cache also
  assumes the source does not change after a file has been copied.

## Suggested priority

1. **P0** — Fix H1 and add the fresh-destination recovery test.
2. **P0** — Fix M1 and add a theme-switch regression test.
3. **P1** — Give Grid context menu, review activation, drag, select-all, and
   selection synchronization; make the details hint view-aware.
4. **P1** — Clarify/fix capacity projections for same-mount moves and extra
   components; add visible warning states.
5. **P2** — Fix the L1 polish items and update screenshots with real
   `library_600x900` artwork.
6. **P2** — Check final journal writes and the cleanup phase write; move
   rollback source scans off the GUI thread.
7. **Release checklist** — Create the `v0.3.0` tag when ready;
   `packaging/aur-bin/PKGBUILD` still says `pkgver=0.2.0` even though the AUR
   publish workflow rewrites it from the release tag. Synchronize the template
   to avoid confusion.

## Notes on test coverage

The new tests are useful, but there is no coverage for:

- fresh destination without `compatdata` (H1);
- theme switching after the sidebar icon redesign (M1);
- Grid context menu / double-click / drag / select-all and List↔Grid selection
  synchronization (M2);
- capacity values for same-mount moves, extras, and over-capacity (M3);
- final journal-write failure after source-manifest removal (L2);
- recovery from a 0.2.1-generated journal.

