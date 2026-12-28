# Independent review — `release/0.3.0` vs. the current release (`v0.2.1`)

**Reviewed:** branch [`release/0.3.0`](https://github.com/NasirA1991/steam-library-mover/tree/release/0.3.0), commit `415b54f` ("Prepare v0.3.0 with artwork grid and transfer recovery improvements", 2026‑12‑28 13:41 CET)
**Baseline:** `main` @ `7fb5aaf` = tag `v0.2.1` (2026‑12‑26)
**Diff under review:** 39 files, +1,155 / −484 lines, a single commit
**Review date:** 2026‑12‑28

> **A note on "0.2.4":** the request framed the comparison as "0.3.0 on our existing 0.2.4". There is **no v0.2.2–v0.2.4 anywhere in the repository** — tags stop at `v0.2.1`, `main` sits on `v0.2.1`, and the changelog jumps directly from 0.2.1 to 0.3.0. The existing released version *is* 0.2.1, and `release/0.3.0` is exactly one commit on top of it. This review therefore compares `release/0.3.0` against `v0.2.1`, which is the complete and only meaningful delta.

**Method.** This is not a read‑the‑diff‑only review. I built both versions from source (Qt 6.12.1 / GCC 16.2.1 / CMake 4.5.2), ran both full test suites, read the entire diff hunk‑by‑hunk with the surrounding code, traced the journal/recovery state machine end‑to‑end, and re‑executed the changelog's claims against the code. Where I suspected a regression I built a controlled reproduction and ran the *same scenario on both versions* (details in §4.1 and the appendix). Nothing in `main` or `release/0.3.0` was modified; this report lives on its own branch.

---

## 1. Executive summary

**Verdict: this is a genuinely good release — a clear net improvement over 0.2.1 — with one confirmed, narrow recovery regression that should be fixed before or shortly after shipping 0.3.0.**

The release does two large things at once:

1. **A deep hardening pass over the copy → verify → commit → cleanup transaction and its recovery paths.** This is the bulk of the diff (`executor.cpp` +277, `copyengine.cpp` ~149, plus `fileops/filetree/journal/library/scancache/appmanifest`) and it is the strongest part of the release. Every changelog claim in the 0.3.0 entry maps 1:1 to verifiable code; I could not find a single overstated claim. Several of the fixes close holes that were real (FIFO/special‑file hangs and unbounded reads on metadata paths, silently truncated directory scans, symlink temporaries that could linger forever, rollback clobbering unrelated Steam database edits, throttled process checks missing games started seconds before destructive cleanup).
2. **A UI overhaul: artwork grid view, filter‑proof selection semantics, capacity preview, general visual modernization.** The grid is well built (shared model with the list, persisted choice, keyboard support, behavioral tests), and the selection rework fixes an actual 0.2.1 bug where checked games hidden by a filter were **silently dropped from the transfer**.

The one confirmed regression is in the new resume/rollback journal validation: a Proton‑prefix move to a destination library that does not yet have a `steamapps/compatdata` directory can, if interrupted before the prefix is copied, be **neither resumed nor rolled back** — both refuse with a misleading error. I reproduced it on 0.3.0 and verified the identical scenario succeeds on 0.2.1. It is narrow (requires a crash in a specific window + a Proton game + a fresh destination library) but it is a recovery dead‑end in a tool whose entire value proposition is recoverability, so it matters. The fix is small (§4.1).

Secondary concerns are smaller: a hard new refusal on non‑UTF‑8 filenames (a defensible trade‑off, but a trade‑off), stricter rollback preconditions that convert some recoveries into "preserve both copies and fix it by hand", some error messages that don't name the real cause, and release hygiene (one 1,155‑line squashed commit).

**Recommendation:** merge 0.3.0 to `main` and tag it, with the prefix‑validation fix either included or as an immediate 0.3.1. The regression is unlikely to bite most users, but it *will* eventually bite someone moving a Proton game to a brand‑new library, and the failure mode is confusing.

---

## 2. What is genuinely better

### 2.1 Metadata reads are now bomb‑proof (`fileops.cpp`, and everything that reads Steam metadata)

The single most systemic change is the rewrite of `fsutil::readFile()` (`src/core/fileops.cpp:349`), which every metadata consumer now goes through — journal reads (`journal.cpp`), `libraryfolders.vdf` (`library.cpp`, both `loadLibraries` and `LibraryFoldersFile::load`), app manifests (`appmanifest.cpp`), the scan cache (`scancache.cpp`), and the planner's revalidation (`planner.cpp`).

Old behavior: `QFile::open` + `readAll` with only a `file.size() > maxSize` guard. That meant:
- **A journal path pointing at a FIFO hung the app forever** (`QFile::open` on a FIFO blocks until a writer appears; the 0.2.1 "4 MiB journal cap" checked `file.size()`, which is 0 for a FIFO, so the cap never fired).
- Special files (`/dev/zero`‑style, procfs entries reporting size 0 with content) slipped through in confusing ways.
- A file that changed size mid‑read produced silently truncated data.

New behavior: `open(O_RDONLY|O_NONBLOCK|O_CLOEXEC)` → `fstat` the *descriptor* → require `S_ISREG` and `size ≤ maxSize` → read exactly `st.st_size` → verify the read was complete and nothing more was appended (`data.size() != st.st_size || !file.read(1).isEmpty()`). This is textbook correct. The changelog sentence "An interrupted move may leave metadata paths pointing at special files" undersells it: this also defends against a *maliciously crafted* journal (the recovery flow parses user‑state files from disk). It is directly tested (`boundedMetadataReads`, including an actual `mkfifo`).

Related: `loadAppManifest` previously used `readAll()` with **no size cap at all**; it now inherits the manifest size limit. Small, real hardening.

### 2.2 Copy‑integrity checks that actually catch a moving source (`copyengine.cpp`)

`copyRegularFile` now:

- opens with `O_NONBLOCK` (a source file replaced by a FIFO between scan and copy can no longer hang the open — 0.2.1 would block forever),
- **pre‑copy identity check**: `fstat` must match the planned `FileEntry` on `st_dev`, `st_ino`, `st_size`, and `mtime` (nsec) — "Source changed before copying" (`copyengine.cpp:~260–276`). This catches a file swapped under the same name, not just resized.
- **post‑copy change check**: re‑`fstat` and require unchanged size and **ctime** (`copyengine.cpp:~420`). ctime cannot be forged from userspace, so an in‑place rewrite during the copy window is detected even when size is preserved. This closes a hole the 0.2.1 "bytes actually copied" check could not see (same byte count, different content).

Both matter because the executor *deletes the source* at the end: copying the wrong bytes and then deleting the original is the catastrophic failure mode of this class of tool, and 0.3.0 now checks identity at both ends of the copy.

Also in this area, all correct:

- `chmod` masked to `entry.mode & 0777` (`copyengine.cpp:123`) — setuid/setgid/sticky bits are dropped on copy. For a game mover this is the right call (Steam content should never carry privilege bits across machines), and it's tested (`06755` → `0755`).
- Temp‑file naming reworked: copy/hardlink temporaries are now `/.slm-link-<8‑char‑uuid>` **in the parent directory**, instead of `destPath + ".slm-link-<pid>-<msecs>"` appended to the *final filename*. This fixes a real bug: a 250‑character game filename made the temp name exceed `NAME_MAX` and the copy failed; the changelog's "Long link names now work" is exactly this. `fsutil::uniqueSuffix()` (8 chars) keeps temp names short and collision‑safe.
- Lazy buffer allocation (the 4 MiB copy buffer is only materialized when actually needed; per‑worker buffers likewise) and `jobHashes` allocated only when the caller wants hashes. Modest memory savings on clone‑heavy trees.

### 2.3 Scans fail honestly instead of succeeding partially (`filetree.cpp`)

Three changes, all in the safe direction:

1. `readdir` loop now sets `errno = 0` and checks it on `NULL` (`filetree.cpp:86–97`). In 0.2.1, an enumeration error mid‑scan was indistinguishable from end‑of‑directory: **the tree came back silently truncated**, "ok", with a wrong byte total — which then either failed verification confusingly or, worse, fed wrong planned sizes into the executor. Now the scan fails with the errno. This was a real latent bug; rare, but the failure mode was nasty.
2. Filename round‑trip check: `QFile::encodeName(QFile::decodeName(raw)) != raw` → "Unrepresentable filename", including the raw bytes in hex (`filetree.cpp:104–110`), and the same for symlink targets. In 0.2.1, a file with invalid‑UTF‑8 bytes got copied under a *different* (replacement‑character) name — silent data corruption that verification then flagged as a mysterious mismatch. Now the scan refuses, up front, with the offending bytes. This is a genuine trade‑off (see §4.3) but it is the *correct* default for a tool that later deletes the source.
3. Hardlink accounting: inode keys are only formatted for files with `linkCount > 1` now (the changelog's "Scans avoid formatting inode keys for ordinary files"), and the logic is slightly cleaner. Behavior identical; performance better on the common path.

### 2.4 Stray‑temporary handling: from "ignore forever" to "collect and delete" (`copyengine.cpp`, `executor.cpp`)

In 0.2.1, verification *always* ignored `.slm-part-*`/`.slm-link-*` leftovers, and the post‑verify cleanup (`removeStrayTempFiles`) only removed entries of type `File`. Consequence: a `.slm-link-*` **symlink** temporary from an interrupted copy was never cleaned by anyone and never failed verification — permanent invisible garbage in the destination, one per interrupted attempt. Two flaws compounding.

In 0.3.0, `verifyTree` grew a `strayTemps` out‑parameter (`copyengine.cpp:1138–1160`): when the executor resumes against an existing destination, destination‑only temps of type File *or* Symlink are collected and unlinked, with hard failure if an unlink fails (`executor.cpp:~525–540`). When `strayTemps` is *not* passed (fresh copy verification), temps are "unexpected extra files" and fail verification — meaning a fresh move can no longer quietly succeed on top of a dirty destination. The semantics are exactly right and are pinned by `copyProtectsPayloadNamesAndModes`, which cleverly includes a *real user file* named `.slm-part-user-data` present in both trees (must be preserved) plus a genuine stray (must be collected) plus a 250‑char symlink whose *target* looks like a temp name.

### 2.5 The commit sequence now distrusts the disk (`executor.cpp`)

This is the heart of the release. The `WritingManifest → UpdatingVdf → RemovingSourceManifest` sequence — the window where the mover rewrites Steam's registration — now re‑reads what it wrote and what Steam owns, at each boundary:

- `setPhase` return values are checked at the commit boundaries (`executor.cpp:662, 671, 702`): a failed journal write aborts the move instead of continuing with a stale recovery state. (0.2.1 ignored `writeJournal()` results here.)
- Before writing the destination manifest: the source manifest is re‑read and its SHA‑256 compared to the planning snapshot — "Source manifest changed before commit".
- After `libraryFile.save()` fails: the live `libraryfolders.vdf` is re‑read; the destination manifest is only removed if the live VDF hash still equals the *pre‑move* snapshot (i.e., the atomic rename provably did not land). This is subtle and correct — a directory‑sync failure *after* a successful rename must not lead to deleting the only new manifest.
- Immediately before removing the source manifest: **all three Steam metadata files are read back** (source manifest, destination manifest, VDF) and compared against expected content — "Steam metadata changed during commit. Both payloads were kept for recovery." (`executor.cpp:~704`). This closes the race where Steam (or the user) touched metadata while the move ran, which in 0.2.1 could end with the source manifest deleted while the VDF no longer points at the destination.
- If removing the source manifest fails, the VDF restore is verified: a failed restore is now a loud failure ("Both copies were kept for recovery") instead of 0.2.1's silently‑ignored `writeFileAtomic` result.
- **Destructive cleanup is guarded per component**: `checkProcesses(true)` (forced, not 30 s‑throttled) before *each* component's source removal (`executor.cpp:728–734`). In 0.2.1 the throttle meant a game that started 10 seconds before cleanup was missed — and cleanup deletes the source. The forced scan costs a few process inspections per move (≤ 6 components); trivially cheap for the safety gained. Tested by `steamStartingAtCleanupPreservesSource`.
- **`sourceSizeIntact`** (`executor.cpp:119`): before *discarding* any destination (failed verification → recopy, or resume‑verify fail → wipe), the source is re‑scanned and its unique‑byte total compared to the plan. If the source changed since planning, the destination is *not* deleted — "Destination preserved for recovery". This is the single most important data‑preservation rule in the diff: never destroy the possibly‑only‑good copy when the world has shifted under the plan.

### 2.6 Journal validation: from "paths look sane" to "paths are *this game's*" (`executor.cpp:806–906`)

`planFromJournal` — the parser for on‑disk state that drives both **resume** and **rollback** — previously validated shapes (absolute paths, kinds in range, a manifest exists). 0.3.0 binds the journal to the game and the libraries:

- `appId` must be a valid uint32; `installDir` must pass `isSafeInstallDirName`; the journal's manifest must literally be `appmanifest_<appid>.acf`; the VDF must literally be `libraryfolders.vdf`; no NUL bytes in any path.
- **The source manifest is loaded and must match the journal's appid and installdir** — a journal for game X can no longer be pointed at game Y's manifest.
- Every component kind must resolve to the *exact expected path inside the recorded library*: `common/<installDir>`, the manifest backup name, `compatdata/<id>` (via resolved compatdata), `shadercache/<id>`, `workshop/content/<id>`, `workshop/appworkshop_<id>.acf` (`expectedPath`, `executor.cpp:826–846`). Duplicate kinds, `skip` on non‑prefix kinds, and negative byte counts are refused; Game and Manifest components are mandatory; `source == destination` is refused.
- Components' parents are canonicalized and compared against the expected canonical parent — a symlinked‑in parent (redirected path) is rejected even when the leaf matches.

This is a serious security boundary upgrade: the recovery flow reads state from disk that an attacker (or a truncated/corrupted write) can influence, and 0.2.1 still allowed a crafted journal to direct `removeTree` at *any* path inside the destination library — including, say, `destLibrary/steamapps` itself. `cancelAndRollback` now explicitly tests that journal and asserts both refusal and survival of the directory.

### 2.7 Rollback: surgical instead of shotgun (`executor.cpp:1184–1240`)

The 0.2.1 rollback restored the *whole* `libraryfolders.vdf` backup over the live file and removed whatever paths the journal listed. Two failure modes: (a) any unrelated Steam change between backup and rollback — another game installed, a Steam rewrite of the VDF — was silently reverted; (b) journal paths were trusted beyond "inside the destination library".

0.3.0 rollback:

- Reuses the full `planFromJournal` validation (§2.6), so it only ever deletes *validated, this‑game* paths. The backup directory must be *exactly* `JournalStore::backupDir(opId)`, not merely somewhere under the operations root.
- Requires the live source manifest to be byte‑identical to the backup (and the destination manifest, if present, to match too) — refuses otherwise.
- Requires `sourceSizeIntact` for every component with an existing destination — refuses to delete a destination copy when the source changed since planning (mirror of §2.5's rule).
- **Replays the single planned edit in memory** and compares to the live VDF: rollback proceeds only if `current == backup` (nothing external changed) or `current == moveApp(backup)` (the only delta is exactly this move's edit). Anything else → "Refusing rollback because libraryfolders.vdf changed independently". This is the changelog's "Rollback leaves unrelated Steam database edits intact" and it is precisely implemented.

I specifically audited the replay for false refusals: the executor's actual VDF update writes `gameComponent->bytes` (falling back to the manifest's `SizeOnDisk`), and `planFromJournal` derives `sizeOnDisk` from the live manifest, overridden by the Game component's journal bytes when > 0. Since rollback also requires live manifest == backup manifest, the two values coincide in every reachable state — the replay check is consistent and won't reject legitimate rollbacks. This was the one place in the diff where a subtle false‑refusal bug seemed plausible; it's clean.

Trade‑off acknowledged: rollback is now refused in more situations (see §4.4). But every refusal leaves both copies and the journal on disk — the destructive operation simply refuses to run. That's the right polarity for this tool.

### 2.8 The UI: a real feature release, and a real bug fix

**Grid view** (`gamegrid.cpp`, new). `QListView` in `IconMode` with a custom `TileDelegate`: rounded card, artwork, painted checkbox, name/size/status lines, focus/mouse/checked states from the palette. Sensible settings (`Static` movement, `Adjust` resize, `uniformItemSizes`), a11y name and description set, click or Space/Return toggles, and — importantly — it shares the *same model and check state* as the table. The view choice persists (`window/grid`) and survives restarts (tested). The details panel follows grid navigation via `currentChanged` → table index sync.

**Checked games survive filters — this fixes a real 0.2.1 data bug.** In 0.2.1, `GameTableModel::checkedAppIds()` iterated only `m_visible`: check a game, type something in the search box that hides it, start the transfer → **the game is silently not in the move**. 0.3.0 returns visible‑in‑order plus hidden games in scan order, exposes `hiddenCheckedCount()`, the header/count label reports "N hidden by filters", and the review dialog sees the full set. The `tst_gui` test covers the whole story end‑to‑end (hide → count shows → header toggle → "2 games selected").

**Selection semantics.** The `selectionChanged` handler now only *adds* newly selected rows to the checked set, with a comment explaining why: re‑reading a stale selection on every filter change would re‑check games the user just unchecked in the grid. The tri‑state header (☐ / ⊑ / ☑) toggles *visible* games only, preserving hidden checks; `Clear` clears everything including hidden. `selectGamesByIds` and `Clear` now clear the table selection before clearing checks, avoiding the stale‑selection re‑merge.

**Capacity preview.** The transfer bar gains a slim `QProgressBar` showing projected destination usage *after* the move — `(total − (free − payload)) / total`, clamped, hidden when no destination/total is known. Paired with "~X free after move" in the projection label, the user now sees the post‑move state before committing. Small, but exactly the kind of preflight feedback a mover should have.

**Ambiguity fix:** `distinguishLibraries()` (`mainwindow.cpp:129`) suffixes libraries that share a display name (" label · folder") and collision‑proofs against existing names; since `driveDisplayName` prefers `library.label`, both the library list and the destination combo become unambiguous. Anyone with two libraries on differently‑named mounts that Steam labels identically has hit this.

**Honest Steam status:** with Steam closed, the big banner disappears and a quiet "✓ Steam is closed" sits in the toolbar; "Quit Steam" hides when Steam isn't running; the single‑root case now hides the whole root selector *including its label* (0.2.1 hid the combo but left an orphaned "Steam installation:" label). Library Health and NTFS Doctor moved from toolbar to the Tools menu — decluttering at a small discoverability cost (§4.5).

**A11y and keyboard:** accessible names on the search box, status/runtime filters, sort combo, destination combo, capacity bar, and the grid; `Ctrl+F` focuses+selects the search, `Esc` clears it (widget‑scoped shortcut, so it doesn't swallow Esc elsewhere); the search placeholder advertises the shortcut. Both shortcuts are covered by tests. The dark palette's highlight was muted (`#3b82f6` → `#35546e`), which measurably improves white‑on‑highlight contrast; the library list rows now show an icon + "free · fstype · N games" instead of a color‑coded type string; game names are demibold and tools italic in the list — hierarchy that was previously only implicit.

**Artwork provider hardening** (`artworkprovider.cpp`): disabling artwork now aborts in‑flight downloads (with the disconnect‑before‑abort order handled correctly against synchronous `finished` emissions — the comment shows this was thought through); the `m_active` counter is replaced by `m_replies.size()` (one less piece of state to desync); and download size is capped three ways (read‑buffer cap, `readyRead` abort, `downloadProgress` abort, plus a bounded `read`). For a component that talks to the network with cached state, this is solid.

### 2.9 Tests, docs, and packaging are honest

- New/extended tests encode the new semantics rather than just bumping coverage: `changedManifestDuringCommitPreservesBothCopies` (mid‑commit external manifest edit → fail, both copies alive), `steamStartingAtCleanupPreservesSource` (game starts at cleanup → source preserved, move reports warnings), `copyProtectsPayloadNamesAndModes` (setuid drop, `.slm-part-*`‑named real files, 250‑char symlinks, stray‑temp collection), the hardened `cancelAndRollback` (journal pointing the destination at the library root → resume *and* rollback refused, directory survives), the rewritten `rollbackAfterVdfCommitWhileSourceManifestExists` (realistic fixture), `boundedMetadataReads` (FIFO, directory, too‑large, mid‑read change), `rejectsLossyPaths` (raw `0xFF` bytes in names and targets), and the substantial `gridAndFilteredSelection` + `searchShortcut` GUI tests (offscreen, deterministic, including the restart‑persistence case).
- Docs were updated *with the code*, not after it: `SAFETY.md` now describes the read‑backs, the size‑intact rule, the replay‑based rollback, and its refusal semantics; `README` documents the grid, shortcuts, and the filter‑keeps‑checks behavior; the metainfo, AUR `PKGBUILD`/`.SRCINFO`, and the CI's installer‑matrix version strings are all coherently bumped. Screenshots (light, dark, new grid) were regenerated.
- I cross‑checked every sentence of the 0.3.0 changelog entry against the code. **All eight bullets are accurate.** That is rarer than it should be.

---

## 3. What is unchanged (verified non‑regressions)

Things I specifically checked because the diff touches them, and found *not* regressed:

- The resume flow's stray‑temp tolerance: a fresh move onto a destination with old leftovers still lands in the `pathExistsNoFollow(destination)` branch, which passes `strayTemps` — so the stricter "temps fail verification" only bites where cleanup is impossible anyway, and the recopy‑once path wipes them.
- `destinationMatches` dropping the `mtimeNsec == 0` tolerance does not create false mismatches in practice: `utimensat` sets the destination's nsec from the entry, so a correctly copied file round‑trips exactly; mismatch means someone else touched it.
- Quick‑mode (metadata‑only) verification skipping copy‑time hashes (`plan.options.fullVerify ? &copyHashes : nullptr`) is sound: those hashes were only ever consumed by full verification.
- The `optional<QByteArray> != QByteArray` comparisons in the pre‑removal read‑back use C++'s optional‑vs‑value semantics correctly (a failed read compares unequal → refusal), which is the intended direction.
- `selectedAppIds()` is now purely the checked set (no stale selection merge), so the header toggle and selection handler can't resurrect unchecked rows.

---

## 4. What is potentially worse

### 4.1 CONFIRMED REGRESSION — Proton‑prefix resume/rollback refused when the destination has no `compatdata` yet

**Severity: medium‑high (recovery dead‑end; narrow trigger). This should be fixed before 0.3.0 ships.**

The new `expectedPath()` validation in `planFromJournal` resolves a Prefix component's expected path through `resolvedCompatDataTarget(library)` (`executor.cpp:834`), which returns an **empty string when `<library>/steamapps/compatdata` does not exist** (it `lstat`s it, `executor.cpp:106–112`). An empty expected path fails `matches()` for any non‑skipped Prefix component, so the whole journal is refused — **both `recover --resume` and `recover --rollback`**, since rollback calls `planFromJournal` too.

But the *planner* never required the destination compatdata to exist: `resolvePrefixPath` (`library.cpp:210`) builds `<dest>/steamapps/compatdata/<id>` from the scanned compatdata state (`CompatDataState::Missing` → the plain path), and the "compatdata‑needed" blocker applies **only to Windows‑compatible (NTFS/exFAT/FAT32) destinations**. So a completely ordinary plan — *Proton game → fresh ext4 library that has never hosted Proton content* — records a Prefix component whose destination lives under a directory that doesn't exist yet. The move itself would create it. The validation, however, treats its absence as evidence the journal doesn't belong to this game.

**Trigger:** any interrupted Proton‑game move where the crash happens before the prefix component finishes copying — and since the game payload is the largest component and is copied first, that is most of the crash window. After such a crash: resume refused, rollback refused, with the message "Journal component paths do not match this game's libraries", which suggests tampering rather than a missing directory.

**Reproduction (both directions, controlled):** fixture = Steam root + `libraryA` (game 12345 with `steamapps/compatdata/12345/pfx`) + `libraryB` (`steamapps/` only, **no compatdata**) + a journal in phase "Copying game" with Game/Prefix/Manifest components and valid backups:

```
# 0.3.0 binary, destination compatdata absent:
$ steam-library-mover-cli --steam-root ... recover --resume 20261228T140000Z-deadbeef
Journal component paths do not match this game's libraries     exit=1

# 0.2.1 binary, identical fixture and journal:
$ steam-library-mover-cli --steam-root ... recover --resume 20261228T140000Z-deadbeef
Resumed and completed 20261228T140000Z-deadbeef               exit=0
# libraryB/steamapps/compatdata/12345/pfx now exists — 0.2.1 created it

# 0.3.0 binary again, after `mkdir libraryB/steamapps/compatdata` (the only change):
Resumed and completed 20261228T140000Z-deadbeef               exit=0
```

The single empty directory is the *only* variable. 0.3.0 is refused without it, succeeds with it; 0.2.1 succeeds without it.

**Suggested fix (small):** in `expectedPath`'s `ComponentKind::Prefix` case, fall back to the plain path when the resolved target is absent, mirroring what the planner recorded:

```cpp
case ComponentKind::Prefix: {
    QString root = resolvedCompatDataTarget(library);
    if (root.isEmpty())
        root = joinPath(library, QStringLiteral("steamapps/compatdata"));
    return joinPath(root, QString::number(id));
}
```

…and make the `matches` lambda's `base` use the same fallback, so the redirected‑parent check still works for the plain‑path case. (Alternatively, have the executor pre‑create the destination compatdata before resume validation — but the fallback is the more honest fix, because the *journal* is not wrong.) A test mirroring `resumePrefix...` with an absent destination compatdata should pin it. Note the existing test fixture never catches this because `makeFixtureSteam` *always* creates the destination compatdata as a shared symlink.

### 4.2 Refusal messages don't name the actual cause

Several of the new refusals are accurate but opaque:

- "Journal component paths do not match this game's libraries" — doesn't say *which component* or *what was expected instead* (in §4.1 it's actively misleading).
- "Refusing rollback because a game manifest changed" — fires also when the source manifest is *missing* (e.g. removed by the operation itself), which is a different situation the user could act on.
- "Source changed since planning. Destination preserved for recovery: %1" — good (names the destination), but doesn't say *by how much* or which component.

These messages are the user's only lead during an already‑stressful recovery. Including the component kind, the expected path, and the actual observation costs a few lines and would save real debugging time. Suggest a small `fail()` helper that prefixes the component kind.

### 4.3 Non‑UTF‑8 filenames now make a library *unmovable* (deliberate trade‑off, worth documenting loudly)

The new round‑trip checks (§2.3) mean: if any file or symlink target in the tree has bytes that don't survive `QFile::decodeName` → `encodeName`, the scan fails and the move is refused outright. Old Windows‑game ports, some mod files, and libraries that transited NTFS can contain such names. 0.2.1 would copy them under mangled replacement‑character names — which is exactly the "silent corruption" the check exists to prevent, so refusing is *correct*. But the user experience goes from "it moved, mostly fine" to "it will not move at all", and the error text ("Unrepresentable filename in %1 (bytes: …)") is developer‑facing, not user‑facing. Two suggestions: (a) a "details" path from the blocker to the hex bytes is already there — surface a suggested fix (`convmv`/`detox` one‑liner) in the message or docs; (b) mention this in the release notes as a behavior change with a workaround, not just a changelog line.

### 4.4 Recovery is more often a dead end — by design, but the UX should admit it

The new preconditions are individually right (§2.5–2.7), but their composition raises the probability that an interrupted operation can be *neither resumed nor rolled back*:

- Source modified after the crash (user launched the game; the prefix gained save files) → resume refuses to recopy (source size changed), rollback refuses (source not intact).
- Steam rewrote `libraryfolders.vdf` meanwhile → rollback refuses (independent change).
- Crash after source‑manifest removal → resume fails at the manifest read (as in 0.2.1), rollback refuses on the manifest check. Notably 0.3.0's refusal is *better* than 0.2.1's action here: 0.2.1's rollback would restore the old VDF and delete the destination manifest **while the source manifest was already gone**, leaving the game unregistered. 0.3.0 leaves the consistent "game lives at the destination" state and just never marks the operation finished.

Every one of these preserves both copies and the journal — the data‑safe polarity. But the Recovery dialog should say what the *remaining* manual path is when both buttons are refused (today the user gets two error strings and no guidance). SAFETY.md documents the semantics for a careful reader; the dialog should link or paraphrase them.

### 4.5 UI trade‑offs (minor, listed for completeness)

- **Discoverability:** Library Health and NTFS Doctor left the toolbar for the Tools menu. Power users will find them; casual users who used the toolbar buttons may not.
- **Saved header state overrides the new column order:** `moveSection(SizeColumn, …)` runs before `restoreState(headerState)` (`mainwindow.cpp:~465–495`), so upgraders with a persisted 0.2.1 header layout keep the old order — only fresh profiles see the new one. Probably intended (respect the user's layout), but worth knowing: the changelog's visual change won't appear for existing users.
- **Grid double‑click** toggles a tile twice (net no‑op) because `doubleClicked` isn't connected — in the list, double‑click opens the review dialog. Either connect grid `doubleClicked → reviewMove` for parity, or suppress the second toggle.
- **Whole‑tile toggle** in the grid makes accidental checks easy (any click anywhere on a tile checks the game). With the checked‑row tint in the list and the painted checkbox in the grid it's recoverable, but a "click toggles only on the checkbox / artwork, not the text" refinement (or an undo affordance) would reduce fat‑finger transfers.
- **Grid a11y gap:** the check state is painted by the delegate; the item's accessible interface doesn't announce "checked" to screen readers (the list's checkbox column does, via the model roles). An accessible‑text suffix or a custom accessible interface for the grid would close it.
- **Toolbar density on narrow windows:** heading + search (max 320 px) + sort combo + two view buttons + status label can crowd a small window; the heading absorbs it (`Ignored` policy), so it degrades acceptably.

### 4.6 Release hygiene

One squashed commit carrying 39 files (+1,155/−484) spanning the executor transaction, the scan engine, a new GUI component, CSS, docs, packaging, and CI. The *content* is cohesive, but bisecting a future regression across this commit is all‑or‑nothing. The changelog and docs are exemplary, but `RELEASE_NOTES.md` went from 0.2.1's detailed per‑change narrative to a much terser page; for a tool that deletes game data, the release notes are the trust surface — I'd keep them detailed.

---

## 5. Suggested improvements (prioritized)

**P0 — before shipping 0.3.0**
1. Fix the Prefix `expectedPath` fallback for absent destination `compatdata` (§4.1) and add the missing‑compatdata resume test.
2. Improve the refusal messages to name component kind, expected vs. found path (§4.2).

**P1 — shortly after**
3. Recovery dialog: when both resume and rollback are refused, show the preserved state and the manual path forward (link to `SAFETY.md#backups-and-journal`), instead of two bare errors.
4. Surface the non‑UTF‑8 filename blocker with a user‑level workaround (`convmv`/`detox`), and call the behavior change out in the release notes (§4.3).
5. Grid: connect `doubleClicked` to the review dialog; expose checked state to assistive tech.
6. Add a regression test that runs `planFromJournal` against a journal whose dest compatdata is *absent*, *a symlink*, and *a plain dir* — the three states the planner can legitimately record.

**P2 — nice to have**
7. Consider pre‑creating `steamapps/compatdata` at plan/preflight time for Proton moves to fresh libraries, so the move (and its recovery) never depends on creating it mid‑flight.
8. Keep `RELEASE_NOTES.md` at 0.2.1's level of detail.
9. Split future releases into reviewable commits (scan hardening / executor transaction / grid UI / docs could have been four PRs here).
10. `selectedAppIds()` is now just `checkedAppIds()` — rename it, or the next reader will assume selection semantics that no longer exist.

---

## 6. Scorecard

| Area | 0.2.1 → 0.3.0 | Notes |
|---|---|---|
| Copy data integrity | ▲▲▲ | pre/post identity checks, setuid drop, lossless names, temp naming |
| Metadata parsing robustness | ▲▲▲ | hardened `readFile` everywhere; FIFO/dir/truncation safe |
| Commit/transaction safety | ▲▲▲ | read‑backs at every boundary; journal‑write checks |
| Resume validation | ▲▲ / ▼ | path binding is a big win, but §4.1 refusal is a real regression |
| Rollback safety | ▲▲▲ | replay check, size‑intact, validated paths — no more shotgun VDF restore |
| Recovery UX (messages) | ▼ | more refusals, same or less explanation |
| Selection/filter semantics | ▲▲▲ | fixes a silent‑drop bug; hidden counts; tri‑state header |
| Grid view | ▲▲ | solid first version; parity nits in §4.5 |
| Visual design | ▲▲ | flat, consistent, better contrast; screenshots updated |
| Performance | ▲ | hash skipping, scan memoization, lazy buffers |
| Tests | ▲▲▲ | the new tests encode the invariants, not just the code paths |
| Docs/packaging honesty | ▲▲▲ | every changelog claim verified true |
| Release hygiene | ▼ | one 1,155‑line commit |

**Overall: strong release; merge after (or with) the P0 fix.**

---

## Appendix — verification log

Environment: Qt 6.12.1, GCC 16.2.1, CMake 4.5.2, Linux x86_64; tests run with `QT_QPA_PLATFORM=offscreen`.

```
# 0.3.0 (415b54f)
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON   # clean configure
cmake --build build -j$(nproc)                                       # 0 errors, 0 warnings
ctest --output-on-failure -j$(nproc)                                 # 15/15 PASSED (1.79s)

# 0.2.1 baseline (7fb5aaf, separate worktree)
ctest -j$(nproc)                                                     # 15/15 PASSED

# §4.1 A/B reproduction (crafted journal, phase "Copying game",
# Game+Prefix+Manifest components, valid backups; libraryB has no compatdata)
0.3.0  recover --resume <op>   → exit 1, "Journal component paths do not match this game's libraries"
0.2.1  recover --resume <op>   → exit 0, "Resumed and completed", compatdata/12345 created at dest
0.3.0  after `mkdir libraryB/steamapps/compatdata` → exit 0, "Resumed and completed"
```

*Review performed independently on 2026‑12‑28; no files on `main` or `release/0.3.0` were modified. This document lives on the `review/0.3.0-vs-0.2.1` branch.*
