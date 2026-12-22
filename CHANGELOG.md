# Changelog

All notable changes to this project are documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

### Release candidate · 22 December 2026

- The release workflow is started by hand and only builds and tests. `tools/draft_release.py` turns its files into a draft and never replaces a file. The PATH helper no longer carries its build time, so every program in the packages is reproducible. Windows CI now passes with the Microsoft compiler and clang-cl.
- Windows scans distinguish access-denied opens from other unreadable entries. CLI reports, paths-file results, live scan jobs, exports and Prometheus expose the count. The browser labels inaccessible folders, translates root failures and reflows keyboard help on narrow screens.
- Scan targets longer than 259 characters now use the extended path form where required. Benchmark stability includes logical bytes. Shadow-copy acceptance reads structured totals and verifies cleanup by snapshot ID.
- NSIS upgrades check the previous installation and retire its old registration. The removal refused every real entry, so an upgrade ended with an error and two entries in Settings > Apps; it now leaves one. `tools/check_setup_upgrade.py` tests this on every release build. Deployment scripts check for a complete payload and use both registration names for inventory.
- Added error, accessibility and byte-drift regression checks. Linux builds exercise filename round trips and use distinct assertion names. The comparison now gives partial credit to metadata queries and duplicate previews.

### Release candidate · 21 December 2026

- Windows scans now fail if the root cannot be read. An inaccessible child still contributes an error to its own folder and the total. Fixed a race in concurrent error recording and preserved the original Windows error code.
- Benchmarks keep the fastest observation intact, record exact counts and coverage for every run and reject invalid repeat counts. The PowerShell comparison omits ratios on unstable or incomplete measurements.
- The standalone shadow-copy test now runs without the build toolchain on PATH. It distinguishes a protected system directory from unexpected failures and tests an unused drive letter dynamically.

- `diff` now includes individual files, deep subfolders, zero-byte additions and removals, and replacements. Folder totals include their descendants.
- The unique-file filter removes aliases whose owner was filtered out and retains links to the remaining files.
- Opening a valid terminal link sets the session cookie and redirects to the clean root address. Treat the printed link as a secret. `serve --no-open` explicitly selects the default console behaviour.
- The browser restores open scans on reload within the session. Columns is beside Export, Help supports keyboard navigation and the map shares its pane with Details on shorter displays.
- The age strip and Ages use the same cut points. The interface translates the size hint, session note, recent-file count and diff labels.
- Browser startup now uses the embedded same-origin script. The page no longer needs inline scripts, style attributes or a script hash exception.
- Missing paths have one persistent message in the selected language. Narrow windows place notifications above the results so the names stay readable.
- The standalone HTML report now uses the Volundex mark, wraps long paths in print and preserves whole UTF-8 characters in chart labels.
- The browser release checks exercise 15 window sizes. The Windows suite runs the duplicate-folder cases once and adds separate regressions for file comparison, aliases, policy files, credentials and metadata.

### Fixed — results that were wrong without saying so (2026-12-21)

- **Several folders in one scan:** hashes, links, owners and permissions came out as `-`, searching file contents found
  nothing, and exported paths began with `(multi)\`. Creation dates, compression and named streams were lost as well.
- **Folder dates:** a folder showed the date of the newest file in it, and an empty folder none. It shows its own date.
- **Snapshots** keep every field of a scan (format 6): creation dates, read errors, named streams, compression, cluster
  waste and hard links. An export from a snapshot is the same as one from the scan. The reader accepts formats 3 through 6 and rejects unchecked formats 1 and 2.
- **Comparing two snapshots** listed a deleted folder as growth from nothing instead of the loss it is.
- **`export SCAN --csv FILE`** ignored the file name and wrote next to the saved scan. It writes to that file now, as
  `scan` does. Commands that read one file name an argument they do not use instead of ignoring it.
- **Dates of large folders** were cut off at the end in narrow windows, because bold text is wider.
- **Removing duplicates from a result** left the list of hard links pointing at other files.
- **A key that is in a policy, settings or profile file twice** is refused; the first one won in silence before.

### Security (2026-12-21)

- The browser is started with a key that works once. The access token is no longer on its command line or in its history.
- Started as administrator, Volundex opens the browser with the ordinary rights of the signed-in user.
- The service trusts its token file only in a folder that administrators made; one that was planted is moved aside.
- `--token` refuses characters that could end a header, and `--bind` can be reached by address and by computer name.
- The release workflow uses the compiler everything is tested with, and checks its SHA-256 before unpacking it.
- `NOTICE` and the parts list (SBOM) name the standard libraries and installer parts inside the shipped files.

### Added — the app, a new look, light and dark (2026-12-20)

- **The product is called Volundex.** It was called Dendro and, for a day, Diravo while it was being built; no version was
  published under those names. Settings, history and policies saved under them are not carried over. Existing snapshot files stay in place. Open a supported file explicitly or copy it with the .volundex extension.
- **Volundex opens without a console window.** `VolundexApp.exe` is what the Start menu, the desktop shortcut,
  "Start Volundex now" and "Analyse with Volundex" run. Double-clicking `volundex.exe` does the same. Volundex ends
  about 5 seconds after its last window is closed. Underneath: `volundex serve --app [--start FOLDER]`.
- **A new brand and house style** with a light and a dark theme ([docs/BRAND.md](docs/BRAND.md)).
- **Ring chart**, now the standard map view, and a strip that shows how old the files are.
- **Start page** with the drives and their free space. The top bar only asks what to scan; preferences moved
  to Settings and filters to one button.
- The HTML report has the same style, in light and dark, and prints in colour.
- **Results while a scan runs.** The folder list, the contents and the ring chart fill in from the first moment.
- **Scans as administrator are about a quarter faster:** the file table is read ahead while it is processed, with at
  most two requests at a time, and records are found through an array instead of a hash map.
- **Scans without administrator rights finish sooner** when a drive has very deep folders: a worker goes on into a
  folder it found instead of leaving it for the end.
- **Right-click menu** in the lists and the chart: open, show in Explorer, copy the path, scan that folder.
- **Group Policy template** with all 12 policy settings: `deployment/policy/Volundex.admx`.
- **A new name in one step:** `tools/rebrand.py` (see `docs/BRAND.md`), and a guide for the three ways of
  signing a release (`docs/SIGNING.md`).
- `VOLUNDEX_TIMING=1` shows how long each step of a scan took.
- **Column `newest`:** the date of the newest file below a folder. The app shows it in the inspector.
- **`--only-created` works in every scan,** not only in one as administrator: creation dates are always recorded.
- **On Ubuntu** the app can scan several folders into one result, and `find` takes several folders.
- **Low windows:** the list and the map get two to three times the height, and "Details" shows the inspector in place of
  the map. Columns that do not fit are named instead of hiding behind a scrollbar.
- **Help in all five languages,** and "1 file" where there is one.
- The footer shows how much space hard links share.
- New API routes: `GET /api/v1/drives`, `POST /api/v1/ui`, `POST /api/v1/window` and `/window/closed`,
  `GET /api/v1/scans/{id}/live` and `POST /api/v1/scans/{id}/reveal`.

### Fixed — 2026-12-20

- **Disk images made by Windows were refused** ("implausible MFT record size"): the size was read from the
  wrong byte of the boot sector, and the test image had the same mistake. Found by the elevated test on
  real VHD and VHDX files.
- **The age groups counted hard links as extra files**, so together they held more files than the scan. The sizes were right.
- The folder tree and the contents table could show a different share for the same folder (35.2% and 35.3%).
- In folders with more than 64 entries the chart left a hole in the rings and drew the blocks too large. The rest now
  shows as "smaller items".
- "Building the view" stayed on screen for 12 seconds when another tab than Extensions was open.
- On low windows, such as a 1366 x 768 laptop, the ring chart was cut off. It now takes the room of the Inspector.
- Two scans of an unchanged folder could differ by a few KB on disk when files had several names (hard links).
- The Inspector kept describing the previous scan while a new one ran.
- Questions such as "Stop this scan?" appeared in a pop-up of the browser; they now look like the rest of the app.
  Stopping a scan no longer ends in a red error.
- The comparison with other products was out of date, about them and about Volundex.
- The app forgot theme, language and layout at every start, because browsers store them per port.
- Two Volundex windows in one browser locked each other out: both used the same cookie name.
- The chosen chart view was stored under an unusable name.
- "Blocks" folded large folders into "smaller items" while there was room for them.
- Folder names never appeared on the treemap of the HTML report.
- The NSIS setup replaces and removes Volundex while it is still open.
- 1428 selftests in total.

### Fixed — Control Flow Guard table (2026-12-20)

- **The linked executable now carries a Control Flow Guard function table (O55-13).** The
  non-MSVC build passes `-mguard=cf -fstack-protector-strong` to compiles (probed with
  `check_cxx_compiler_flag`, guarded by `VOLUNDEX_HAVE_MGUARD_CF` / `VOLUNDEX_HAVE_STACK_PROTECTOR`)
  and adds `$<$<BOOL:${VOLUNDEX_HAVE_MGUARD_CF}>:-mguard=cf>` to the target link options.
  Run 8 passed `-mguard=cf` to compiles only, so the linked exe had `GuardFlags 0x100` and
  `GuardCFFunctionCount 0`. On the build of that day
  `llvm-readobj --coff-load-config` measures `GuardFlags 0x10500` and
  `GuardCFFunctionCount: 1334`, with non-null `GuardCFCheckFunction` and
  `GuardCFDispatchFunctionPointer`; objects carry `.gfids$y` / `.gljmp$y` and
  `__stack_chk_fail` / `__stack_chk_guard`.
- **Two conflicting `Content-Length` fields answer 400 before any body byte is read (O55-17).**
  `Request::bad_framing` in `src/http.h` and `parse()` in `src/http.cpp` reject two
  different values; `HttpServer::serve_one` answers 400. Identical duplicates are still
  accepted (RFC 9112 section 6.3). New selftest `http/conflicting-content-length`.
- **`volundex selftest` sweeps its `%TEMP%\volundex-selftest-*` leftovers after all suites
  (O55-16).** `selftest_remove_tree` / `selftest_sweep_temp` in `src/main.cpp` remove the
  http/api/snapshot/service scratch trees and the audit log. All selftests passed.
- **Stale `--data-dir` comment corrected (O55-20)** in `src/api.cpp`.
- **Release:** `Release.ps1` run 11 (2026-12-19 23:54:13Z–23:55:36Z) reports 14 passed,
  0 failed, with selftest 1313 PASS / 0 FAIL. Elevated acceptance on the run-11 packages
  has not been re-run; the last hash-bound elevated runs (`Elevated-Measure.ps1` 34/0,
  `Installer-Battery3.ps1` 35/0, `Elevated-Checks.ps1` 32/0) were on the run-8 packages.
  See docs/RELEASE-RUN.md §0.

### Fixed — independent review of the MFT and VSS code (2026-12-19)

Two reviewers who had not written the code read it. Their findings were reproduced, fixed and given tests.

Totals and filters:

- **Excluding the first name of a hard-linked file removed its bytes from the totals**, although its other
  names stayed. It affected `--exclude` in the MFT engine, and `--exclude-query` and the `--only-*` filters in
  both engines. The filters could also report 18446744073709551604 files.
- **A file's size no longer includes its alternate streams** in the MFT engine. CompactOS files were counted
  twice. Streams still count as space on disk and in `ads_bytes`.
- `--no-dedupe` counts every name as a file in the MFT engine, like the walker, with the final size on each.

MFT engine and disk images:

- **An `$MFT` that can only be read in part fails the scan** (or falls back to the walker) instead of
  reporting the part as the whole.
- **VHDX files written by Windows can be read.** A checksum that the format does not have was required, so all
  were refused. Crafted files could crash the reader.
- Dynamic VHD: sectors of partly filled blocks were taken from the wrong end of the bitmap.
- Very deep or badly ordered folder chains no longer crash or stall a scan. The depth limit of 4,096 is
  reported, as in the walker.
- One unreadable folder record no longer flattens everything below it.

VSS:

- **`dupes`, `unique`, `find` and detail columns read the snapshot.** It used to be deleted before they ran.
- **Exclusions by full path, policy exclusions and `--compare` work with `--vss-create`**: reports keep the
  normal paths, and JSON names the snapshot in `source`.
- A target that is a junction, mounted folder or `subst` drive is scanned in the snapshot, not live.
- A snapshot that Windows drops during the command is an error, not a smaller result.
- `--vss-keep` always prints the id and the delete command, also with `--quiet`.
- `--follow-reparse`, `--paths-file` and other combinations that would have ignored `--vss-create` are refused.

Other:

- `doctor --json` is valid JSON when a path or message needs escaping.
- A scan whose target is itself a junction shows its contents instead of nothing.
- `VSSAPI.DLL` and other system libraries are only loaded from the Windows folder.
- API: a scan's status no longer reads `done` before its result is there; totals in `/metrics`; content search
  at a drive root.
- The selftest's clean-up only removes its own files. It also deleted those of another selftest that was
  still running.
- 1313 selftests in total. For 23 defects of the MFT part the bug was put back, and a test failed each time.

### Fixed — review O55 follow-up (2026-12-19, run 8)

- **Control Flow Guard and stack protector (O55-13).** The non-MSVC build passes
  `-mguard=cf -fstack-protector-strong` (probed with `check_cxx_compiler_flag`); the PE load
  config carries the GuardCF function table (GuardFlags 0x10500) and a security cookie.
- **Conflicting Content-Length refused (O55-17).** Two `Content-Length` fields with different
  values answer 400 before any body byte is read; new selftest `http/conflicting-content-length`.
- **The selftest no longer leaves `%TEMP%\volundex-selftest-*` behind (O55-16).** A sweep after
  all suites removes the http/api/snapshot/service scratch trees and the audit log.
  1268 selftests in total.
- **Stale `--data-dir` comment corrected (O55-20)** in `src/api.cpp`.
- **README:** the MFT totals paragraph carries the run-6 re-measurement (MFT 1,567,694 files in
  4.18 s against the walker's 1,567,157 in 21.20 s; allocated total 0.37 % below used space).
- **Release:** `Release.ps1` run 8 reports 14 passed, 0 failed; elevated acceptance on the run-8
  hashes: `Elevated-Measure.ps1` 34/0, `Installer-Battery3.ps1` 35/0, `Elevated-Checks.ps1` 32/0.
  See docs/RELEASE-RUN.md §0 and §0b.

### Fixed — what the first elevated measurements found (2026-12-19, run 6)

MFT engine (`src/mft.cpp`):

- **Crash on volumes with more file names than MFT records (O55-23).** A reference into the node array
  was kept while the array grew. The default engine selects MFT for an elevated scan of a volume root,
  so such scans crashed without any option.
- **Hard-link names beyond 32 per file were dropped (O55-27)** and counted as "could not be read". The
  limit is now 1,024, the NTFS maximum.
- **Files that had shrunk were counted at their old size (O55-27).** The size kept with a file's name could
  raise the size of its data. `--no-dedupe` had the same flaw for extra names.
- **Some entries carried their 8.3 alias (`PROGRA~1`) as name**, with the real name as a hard link. It
  happened when the long name sat in a later MFT record.
- **False "could not be read" entries:** NTFS's four reserved records, and the contents of `$Extend`'s
  folders, which also surfaced at the volume root.
- Late hard-link names now carry the file's modification time and attributes, and count towards the "not
  counted twice" total.

VSS (`src/vss.cpp`):

- **`--vss-create` and `--vss-keep` work (O55-24).** They refused while the VSS service was idle, which is its
  normal state; passed a backup type Windows rejects; would have lost the snapshot before the scan; and
  did not recognise the volume Windows reported. Snapshots are now taken without VSS writers and held
  open for the whole scan, and no early exit leaves one behind.
- The command printed for a kept snapshot now works; `vssadmin` cannot delete that type.
- Four VSS error codes were mislabelled, so "not enough space" and others got the wrong explanation.
- `doctor --json`: `vss_available` is now true when the service may start, not only while it runs.

Event Log and settings:

- **Event Viewer shows the text of Volundex's entries (O55-25).** `volundex.exe` now has a message table.
- The notice about an unregistered source no longer points to the installer, which does not register it.
- **`--settings FILE` with `--csv`/`--json FILE` works (O55-26)** when the settings file has no export block.

Verification:

- 19 new selftests (1267 in total). For 14 defects the bug was put back, and a selftest failed each time.
- `deployment\Elevated-Measure.ps1` (new) measures the MFT engine, VSS and Event Log and cleans up after itself.
- **Release:** `deployment\Release.ps1` run 6 (16:36:52Z–16:39:24Z, `RESULT 19 passed, 0 failed`, unsigned). On exactly those
  packages: `Elevated-Measure.ps1` 34/34, `Installer-Battery3.ps1` 35/35, `Elevated-Checks.ps1` 32/32. See
  docs/RELEASE-RUN.md §0 (current) and §7 (history).

### Fixed — Windows service stop and install token (2026-12-19, run 5)

- **Stopping the service no longer reports an error (O55-21).** The control handler used to call
  `ExitProcess` before answering the Service Control Manager, so `sc stop` and `Stop-Service` failed
  although the service did stop. It now reports `STOP_PENDING`, signals the serve loop and returns.
  The server gets up to 3 s to finish requests in flight, then `ServiceMain` reports `STOPPED`.
- **The token from `service install` is the one the service enforces (O55-22).** A missing
  `%ProgramData%\Volundex\service-token.txt` was treated as "cannot be secured", so the first start
  replaced the install token with a fresh one. A valid `Environment` token now always wins, and the
  file is only the fallback the docs describe. If no token can be established and stored, the
  service fails to start instead of running with a token nobody knows.
- **Release:** `deployment\Release.ps1` run 5 (15:19:39Z–15:22:01Z, `RESULT 19 passed, 0 failed`, unsigned).
  On exactly those packages, `Installer-Battery3.ps1` passed 35/35 and `Elevated-Checks.ps1`
  32/32, with new checks for both fixes. See docs/RELEASE-RUN.md §3b and §7b.
- **Docs:** release-status paragraphs across the active docs now point to docs/RELEASE-RUN.md instead
  of restating a run, and stale "battery not re-run" and "service start UNVERIFIED" statements are gone.

### Release — run 4 and elevated acceptance on the fixed build (2026-12-18)

- **`deployment\Release.ps1` run 4** (16:57:07Z–17:00:49Z, operator-present, exit 0,
  `RESULT 19 passed, 0 failed`, unsigned) built the current `dist/` from the fixes below; the
  README-convergence block fired. `build-cli` and `build2` are byte-identical, and the selftest
  reported `pass=1241 fail=0 rc=0`. `Test-Both-Installers.ps1` passed 38/38 afterwards, including
  a byte-identical NSIS recompile. Transcript: `docs/release-run.log` `RUN 4`; record:
  docs/RELEASE-RUN.md §0.
- **Elevated acceptance on exactly those packages** (17:06:15Z–17:06:49Z, logs bound to the
  package SHA-256):
  - `Installer-Battery3.ps1` passed **35/35**.
  - The new `deployment\Elevated-Checks.ps1` passed **26/26**: the MSI/setup mutual exclusion in
    both directions (1638 / 1603), the `service install` location guard, and the service lifecycle
    from Program Files (start, `/healthz`, token required, status, stop, uninstall).
- **Found by the elevated run (fixed in run 5 above):**
  - The service answers an SCM stop request with an error. Its control handler calls
    `ExitProcess` before returning.
  - The token given to `service install` is most likely replaced by a fresh one at first start,
    because `%ProgramData%\Volundex\service-token.txt` does not exist yet.

  `Elevated-Checks.ps1` now checks both (28 checks). See docs/RELEASE-RUN.md §7.
- **Docs:**
  - The README no longer narrates release runs. It points to docs/RELEASE-RUN.md, so the README
    shipped inside the packages cannot go stale (review O55-10).
  - The selftest counts, the `5.4 MiB` size label and the release-status paragraphs across the
    active docs now describe run 4.
  - History passages no longer quote hashes that `pin_release.py` would rewrite.

### Security and release fixes from the independent release review (2026-12-18; built in run 4 above)

The identifiers below refer to the independent review.

- **`volundex schedule` starts `schtasks.exe` by absolute path (O55-06).** The helper runners pass
  `%SystemRoot%\System32\schtasks.exe` as `lpApplicationName`, instead of letting `CreateProcessW`
  search the application and current directories first, where a planted `schtasks.exe` would
  have run with the caller's (possibly elevated) token. A hung `schtasks` is now stopped after 60 s
  instead of its `STILL_ACTIVE` code being read as the result. New `schedule/helper-*` checks.
- **`volundex service install` refuses a location a non-administrator can tamper with (O55-07).**
  Before `CreateService`, the executable's final path (junctions resolved) is checked: the file,
  its folder (DLL planting) and every folder up to the volume root, against the token's
  non-administrator identities plus Users, Authenticated Users, Everyone and INTERACTIVE. A
  LocalSystem service is no longer registered from `Downloads`, `%TEMP%` or a USB stick, and the
  service is registered with the resolved path. New `service/location-*` checks, synthetic and
  live (`%TEMP%` refused, System32 accepted).
- **`SECURITY.md` threat model corrected (O55-08).** It now lists the opt-in privileged commands
  (`service install` as LocalSystem, `schedule`, `--register-source`, `--register-context-menu
  --machine`) instead of claiming none exist. It also records that `serve` generates a token by
  default and that the UI already sends a strict CSP. The reporting route is now an explicit URL.
- **Publisher URL gate (O55-01).** `installer/publisher.json` is the one place the public URL is
  set. Both installers take their Help/About links from it, and build-installers.ps1 asserts the
  MSI's ARP links equal it. `tools/publisher_url.py --check` lists every remaining
  owner-placeholder URL, and `--set URL` replaces them in `README.md`, `CHANGELOG.md`,
  `SECURITY.md` and the setting. `Release.ps1 -Sign` refuses to run while the placeholder remains.
- **Signing done by the pipeline (O55-02).** `build-installers.ps1 -Sign` / `Release.ps1 -Sign`
  sign `volundex-path.exe` and `volundex.exe` before staging, `uninstall.exe` inside makensis
  (`!uninstfinalize`), the setup after makensis and the MSI last, verifying each with `signtool
  verify /pa`. `Release.ps1` then checks the Authenticode status of all four outer files and
  re-runs the selftest on the signed exe. PFX passwords on the command line are refused.
- **MSI and NSIS setup are mutually exclusive (O55-04).** The setup exits 1638 when Windows
  Installer reports any Volundex MSI (`MsiEnumRelatedProductsW` by UpgradeCode). The MSI's launch
  condition refuses to install while the setup's `InstallDir` value exists. Previously, stacking
  them let either uninstaller delete the other's Settings entry and files.
- **NSIS "Delete my saved snapshots" deletes the right folder (O55-09).** The section switched
  back to the current-user shell context. Before, it resolved `$LOCALAPPDATA` in the all-users
  context (ProgramData) and left the user's snapshots in place.
- **Release gates (O55-11).** The selftest gate also requires exit 0 and `ALL TESTS PASSED`. The
  docs truth gate now measures `build2\volundex.exe`, the binary being shipped.
- **Docs (O55-05).** `docs/ENTERPRISE-DEPLOYMENT.md`, `docs/ENTERPRISE-INSTALL.md` and
  `installer/README.md` now say that a rebuilt package of an already-installed version fails with
  1638 (same ProductCode, new PackageCode), and what to do before a re-spun 1.0.0 reaches a ring.

### Changed — `Release.ps1` ran on the earlier 1228-check tree (2026-12-18)

- **`deployment\Release.ps1` ran end-to-end in an operator-present turn.** Command
  `powershell -NoProfile -ExecutionPolicy Bypass -File deployment\Release.ps1`, 11:44:41Z to
  11:49:03Z (12:44–12:49 CET), exit 0, `RESULT 19 passed, 0 failed`: the 14 always-run checks
  plus the 5 conditional README-convergence checks, which fired because `pin_release.py` rewrote
  `README.md` after staging. The run rebuilt `build2` (0 compiler warnings), ran the selftest
  (**1228 PASS / 0 FAIL** at that point), re-staged the payload, rebuilt both installers (before and after the
  re-pin), regenerated and verified both SBOMs, re-pinned 20 files / 86 lines / 148 tokens
  (`tools/pins.json` `updated_utc` 2026-12-18T11:47:24Z) and verified the packaged README/exe
  (`verify_packaged.py` rc 0). Transcript: `docs/release-run.log`. Recording the run in the active
  docs changed `README.md`, so the README-convergence steps (re-stage, `makensis` + `candle`/`light`
  with the `ARPNOMODIFY` strip, both SBOM runs, `pin_release.py`, `check_docs_truth.py --selftest`,
  `verify_packaged.py`, all rc 0) were re-executed in bash in later unattended turns on 2026-12-18 (docs/RELEASE-RUN.md §2); the final 2026-12-18 `Release.ps1` run (14:59:11Z–15:00:34Z = 15:59–16:00 CET, exit 0, **14 passed, 0 failed** — the convergence block skipped because README was stable) produced the shipped MSI, setup and SBOM. Final
  artefacts of that run (bytes written 2026-12-18, superseded by the later rebuild under "Security
  and release fixes" above) had SHA-256 prefixes f54f3c5c (`build2/volundex.exe` = `build-cli/volundex.exe`),
  7943ec9e (MSI), 883aecbe (setup) and 87447831 (both SBOM copies): the `previous` pin set in
  `tools/pins.json` after the rebuild, with sizes in the run-3 transcript in `docs/release-run.log`.
  The exe was then 5,585,408 B (earlier size) and `README.md` then 72,276 B (earlier README),
  README SHA-256 prefix 43ae641b, with the copies inside the MSI and the NSIS setup matching it
  (`verify_packaged.py` rc 0); `tools/pins.json` `updated_utc` 2026-12-18T14:59:56Z;
  `check_docs_truth.py --selftest` rc 0 (measured 1228 at that point). The elevated
  `Installer-Battery3.ps1` was **not** re-run on those packages (35/35 only on the 2026-12-16 packages).

### Changed — UX round 6 independent re-review (2026-12-18)

- **UX round 6 (`docs/UX-REVIEW-ROUND6.md`) scored the round-5 fixed build 8.3/10** (round 5:
  8.2; Visual 8.3, Interaction 8.7, Accessibility 8.0, Responsive & i18n 9.2, Future-proofing
  7.0, Docs truth 8.4) on the earlier `build-cli/volundex.exe` = `build2/volundex.exe` (SHA-256 prefix f54f3c5c;
  earlier size 5,585,408 B; suite 1228 PASS / 0 FAIL at that point; served assets equal the repo). Both round-5 fixes
  re-measured **Fixed**: R5-1 — narrow breakpoint 665 px, 641/650/656/660/661/665 are the narrow
  layout + ⋯ sheet (topbar 128.6 px, 0 spills, Reset view + Help in the dialog, Esc → `#more-btn`)
  and 666 is the two-row full bar (70.6 px); R5-2 — a 3-file `web` scan receives `Scan started`
  and `Scan finished — 3 files, 708 KiB in 0.00 s` once each, and reopening a done scan toasts
  the terminal state exactly once. R5-3 verified in `docs/ACCESSIBILITY.md` §12.2. New findings:
  R6-1 (Low, docs) §12.2/§12.3 said 660 px — fixed in `docs/ACCESSIBILITY.md` (now 665 px with
  the round-6 numbers and a new §12.4 resolution); R6-2 (Info) the Folders-open 764×429 CONTENTS
  header wraps to 79 px, leaving `#ct-scroll` 121 px vs 146 px — open; R6-3 (Info) R5-2 added 33
  lines / 1,601 B to `web/app.js` (9,550 lines / 545,117 B) — open. Regression sweep held; still
  open: AT pass + 7 Partial AA, P2-7, P2-11, R6-2.

### Changed — UX review hardening pass (2026-12-18)

- **Independent UI/UX review fixes.** Accessibility statement rewritten
  as a truthful gap assessment (32 Met-marked / 7 Partial / 9 N/A / 2 UNVERIFIED of 50;
  2.1.4 Met after the `/` off switch; "not conformant", no AT pass) with stale anchors/contradictions removed and README's overstated
  "32 Met / 8 / 11" claim replaced. 764×429 layout rescued: scrollable left-aligned welcome,
  short-height query raised to 520 px, inspector trimmed so the treemap keeps its height,
  toolbar/legend collapsed at that size; 12 px gutter tracks with the hit area clipped to the
  gutter (no more 9 px steal from adjacent panes); `font-size: 10px` literals replaced by
  `--fs-micro: 11px` (`--fs-body` 13 px, `--row-h` 30 px); `.seg-btn:focus-visible` ring;
  `.attrs-none` contrast fixed; dock tab strip scrolls. `COMPLEXITY_KEY` collision fixed
  (the i18n map is now `COMPLEXITY_NOTE_KEY`; the preference persists under
  `volundex.complexity`); `Intl` number/date formatting and comma-tolerant `parseSize`
  ("1,5 G" works); toasts/titles localised across en/nl/de/fr/es (every text exists in all five languages); `aria-invalid` + inline error element (`scan-path-err`) and live `#find-hint`;
  snapshot-load failure shows an error + Retry (never the empty-state copy); confirmations for
  Reset view / Groups reset / tab close and long-scan Stop; token note hidden by default and
  driven by `token_required` in `/api/v1/meta`; dock tabs Home/End; `#size-hint` bilingual
  size hint; `/` help rows. 12 new selftests (`web/ux-*`, `api/meta-token-required`; 1207 checks at that point) lock the hardening in.
- **Localisation closure, `/` off switch and treemap semantics (UX round 2).** i18n table
  grown to 786 keys × 5 locales (toasts, dynamic titles, counts, dock panels, treemap strings;
  `data-i18n-title` applied by `xlateTitle`); Help corpus and server messages remain English
  (labelled). The `/` search shortcut can be disabled from Help (persisted `volundex.shortcuts`;
  `aria-keyshortcuts` removed when off — WCAG 2.1.4). Treemap focus moved to a `role="group"`
  wrapper (`#tm-wrap`) with keyboard hints and a stable polite text alternative; the canvas is
  a non-focusable `role="img"` surface.
- **Static asset delivery.** `index.html`/`app.js`/`styles.css` are served with
  `Cache-Control: private, max-age=0, must-revalidate`, a strong sha256 `ETag` and `304` on
  `If-None-Match`; `/healthz` and API responses stay `no-store`. Four new selftests
  (`http/static-etag`, `http/static-304`, `http/static-assets`, `http/api-no-store`).
- **UX round 5 (2026-12-18).** Independent re-measurement and rescore of the round-4 fixes (`docs/UX-REVIEW-ROUND5.md`): **8.2/10** (round 4: 7.8; Visual 8.0, Interaction 8.5, Accessibility 8.0, Responsive & i18n 9.0, Future-proofing 7.0, Docs truth 8.5). Every round-4 fix re-measured Fixed on the round-4 fixed build (the previous binary; 561/580/599/640 px band, 24 Tab + 20 Shift+Tab focus trap with 0 body hits, FR→EN banner re-render with 0 FR tokens, bad-path single failure toast, resume after the last tab, gzip 189,679 / identity 543,516 at that point, keep-alive, API `no-store`, browser load 85 ms with 0 console errors) and the regression sweep holds (320 px reflow, dock overlay 175/165.7/68, forced-colors Highlight, prefers-contrast 3 px ring on 30/30 Tab stops, 786 keys x 5 locales, 1280 baseline, `/` toggle). Round-5 fixes verified live on the next rebuild: R5-1 three-row topbar band at 641–656 px — narrow breakpoint raised 640→665 px in CSS and `TOPBAR_NARROW_MQ`; measured at 641/650/656/660/665 px the narrow layout and ⋯ sheet take over (topbar 128.6 px, 0 spills, contents 349 px / treemap 219.3 px at 700 px tall, Reset view + Help inside the dialog, Esc returns focus to `#more-btn`) and the full bar fits two rows from 666 px (70.6 px; contents 76 / treemap 113), with 764×429 and 1280×800 unchanged (topbar 58.6 / 46 px; contents 146 / 244); R5-2 short-scan "Scan finished" toast missed — `notifyScanTerminal()` toasts each scan id+state once per page session from every path that learns a terminal state, measured on a 3-file scan: `Scan started` at 11 ms then `Scan finished — 3 files, 708 KiB in 0.01 s` at 441 ms; R5-3 §12.2's 641 px wording corrected (fits horizontally, wraps 3 rows at 641–656 px, contents 46 px with a scan open) with the round-5 resolution recorded in `docs/ACCESSIBILITY.md` §12.3. P2-10 asset delivery now Fixed (gzip + keep-alive); still open: real AT pass + 7 Partial AA re-score, P2-7 treemap hue, P2-11 `web/app.js` monolith (9,517 lines / 543,516 B). Suite 1228 PASS / 0 FAIL (2 new checks: `web/ux-narrow-breakpoint`, `web/ux-terminal-toast-once`).
- **UX round 4 (2026-12-18).** Findings from `docs/UX-REVIEW-ROUND4.md` fixed and verified live: the 561–599 px topbar clipping band (narrow breakpoint raised 560→640 px in CSS and `TOPBAR_NARROW_MQ`, zero 560/561 leftovers, 580/599 wrap 129 px with the ⋯ menu, 641+ fits the full bar horizontally — breakpoint raised to 665 px in round 5 (see the UX round 5 entry for the 641–656 px 3-row wrap)); `⋯` more-menu focus trap (Tab/Shift+Tab cycle inside the dialog, Esc closes and restores focus); composed error banner re-renders on language switch (`friendlyError` state + `hideBanner`); scan start toast only fires after the POST is accepted (bad path shows only the failure, no success toast); closing the last scan tab re-evaluates the welcome so the resume button appears. Server P2-10: gzip content-coding for `index.html`/`app.js`/`styles.css` via an in-tree RFC 1952 encoder (header `1f 8b 08 00 00 00 00 00 00 ff`, fixed-Huffman LZ77 deflate, CRC-32 + ISIZE; `app.js` 543,516→189,679 B), `Vary: Accept-Encoding`, per-representation strong ETags (`-gz`) with 304, identity bytes unchanged; HTTP/1.1 keep-alive with idle timeout and max requests per connection (client `Connection: close` and HTTP/1.0 still close). Suite 1226 PASS / 0 FAIL at that point (13 new checks: `http/gzip-*`, per-representation 304, keep-alive).
- **UX round 3 (2026-12-18).** Findings from `docs/UX-REVIEW-ROUND3.md` addressed in the
  current pass: 320 px reflow clipping (single-column/topbar overflow or a stated minimum
  width), forced-colors active scan-tab contrast, welcome/resume clipping at 764×429 and
  200 % zoom, DE/FR toolbar and pane-header squeezes, dock-open overlay at short heights,
  prefers-contrast 3 px focus ring, and the scan-tab state i18n tail; `docs/ACCESSIBILITY.md`
  §12 records the measured failures and the unchanged not-conformant verdict (32 Met-marked /
  7 Partial / 9 N/A / 2 UNVERIFIED; 2.1.4 Met).

### Added — History and Schedules read-only surface (2026-12-18)

- **History and Schedules read-only API + UI (UX review P1-6).** `GET /api/v1/history?limit=N`
  reads `<data_dir>\history.tsv` newest first (`entries`: `ts`, `time`, `path`, `bytes`,
  `allocated`, `files`, `folders`; default 100, clamped 1..500; missing or malformed file is
  `200 {"entries":[]}`) and `GET /api/v1/schedules` lists `<data_dir>\tasks\*.json` sorted by
  name (`schedules`: last plan fields plus `every`/`every_minutes` and `plan_file`; missing
  directory is `200 {"schedules":[]}`; no `schtasks` invocation, no writes, no egress). The dock
  has a new **History** tab after Diff (`#tab-history` / `#panel-history`) with a Schedules
  section (name, path, cadence, note that edits stay in `volundex schedule …`) and a History
  table (`#hs-sched-body`, `#hs-hist-body`, Refresh `#hs-refresh`), each with loading, empty
  ("No history yet — run a scan") and a distinct error state with a Retry button; new strings
  are translated in en/nl/de/fr/es, and API selftests cover empty/parse/sort/limit and POST 404.

### Changed — web UI future-proofing (2026-12-17)

- **Web UI accessibility/future-proofing.** `color-scheme: dark`/`light` is declared on `:root`,
  `[data-theme="light"]` and `[data-theme="auto"]` (plus `<meta name="color-scheme">`); a
  `@media (forced-colors: active)` block restates focus rings, buttons, active tabs, selected rows,
  bars and the treemap frame with `Canvas`/`CanvasText`, `ButtonFace`/`ButtonText`,
  `Highlight`/`HighlightText` and `GrayText`; a `@media (prefers-contrast: more)` block strengthens
  secondary text, borders and focus width (the base `--muted`/`--dim` tokens already clear 4.5:1 on
  every surface: dark 9.21/6.88 on `--bg` and 7.94/5.93 on `--panel-3`, light 7.14/5.67 and
  6.88/5.46). Every pressable control now meets the 24 x 24 CSS px WCAG 2.2 AA target floor via
  `--target-min: 24px` (`.ibtn`, `.xbtn`, `.tm-export`, `.seg-btn`, `.hl-chip`, `.chipbtn`, `.fh-pin`,
  `.btn.small`, `.scan-tab`, `.scan-tab-close`, `.lang-select`, resize gutters via invisible hit
  areas, tree twist target); compact density rows move from 20 to 24 px so rows keep the same floor.
  Focus rings are explicit for rows, tree items, tabs, breadcrumb segments, inputs, treemap, dialogs
  and the modal; `/` focuses the search field when not typing (with `aria-keyshortcuts="/"` and a
  help-table i18n entry in en/nl/de/fr/es), and Escape closes the About modal first (topmost layer)
  before popovers, view bars, tooltips and the banner. Mini-table path/extension/age cells gained
  full-value title tooltips. New selftests: `web/color-scheme`, `web/forced-colors`,
  `web/target-size`, `web/focus-shortcuts` (suite 1188 checks at that pass, since superseded;
  current suite 1228).

### Changed — release artefacts rebuilt and docs re-pinned (2026-12-17)

- **Release artefacts rebuilt 2026-12-18 (2026-12-17 release date); live docs re-pinned —
  superseded by the 2026-12-18 `Release.ps1` run above.** At that point the 1226-check
  artefacts had been rebuilt with the same steps as `deployment\Release.ps1` in bash in an
  unattended turn (all rc 0); that earlier 1226-check set is in the `tools/pins.json` history
  (exe prefix ff093b6d, replaced 2026-12-18T11:46:23Z; later re-pin runs had overwritten the
  hashes quoted here); `selftest` **1226 PASS / 0 FAIL** at that point, exit 0.
  `deployment\Release.ps1` itself ran 2026-12-17 in an operator-present turn: **14 passed, 0
  failed** on the earlier 1184-check tree (see [docs/RELEASE-RUN.md](docs/RELEASE-RUN.md)); the
  elevated `Installer-Battery3.ps1` (35/35 on the 2026-12-16 packages) has not been re-run on
  these packages. README, TEST-PLAN and the active docs were re-synced to 1226 checks and
  2026-12-17 at that point; `tools/check_docs_truth.py` rc 0.
- **Round-6 audit follow-ups (12-17).** `Release.ps1` now runs `tools/check_docs_truth.py --selftest`,
  has a post-pin README convergence block (re-stage, rebuild installers, SBOMs, re-pin) and calls
  the new `tools/verify_packaged.py` (hashes README and `volundex.exe` inside the MSI via `dark.exe`
  and the NSIS setup via `7z` against the repo files). NSIS `_ApplyOptions` re-applies section
  flags on every call (the `bFlagApplied` latch is gone). SBOM PATH text says optional / off by
  default (Section `/o`); "5.3 MiB" matches `volundex doctor`; the pre-fix 2026-12-13 MFT timings
  are labelled historical in README, parity row 94 and BENCHMARK-TREESIZE; stale-dist,
  battery-log and "9/9" wording corrected; `check_docs_truth.COUNT_RE` widened for thousands
  separators and "passing checks" with selftest fixtures (rc 0, 91 counts scanned).
- **Round-7 audit follow-ups (12-17).** Selftest temp directories are PID-unique (parallel
  `selftest` runs no longer collide; two at once: 1184/0 each). Remaining pre-fix MFT timings in
  WHY-VOLUNDEX, COMPARISON, COMPLIANCE and ENTERPRISE-DEPLOYMENT are labelled historical; the
  orphan BENCHMARK bullet repaired; remaining bare "9/9" quotes qualified; `COUNT_RE` also
  matches "N selftest checks" and "checks: N"; selftest binary lookup accepts build-cli/build2/build
  (CI); release.yml runs `check_docs_truth.py --selftest` after the suite and `verify_packaged.py`
  after `build-installers.ps1`; `verify_packaged.py` accepts WIX/SEVENZIP dirs and PATH 7z. Artefacts
  were rebuilt for the exe of that time (its pins are in the `tools/pins.json` history);
  `verify_packaged.py` rc 0.

### Fixed — red-team follow-up (2026-12-17)

- **API engine is a closed set.** `POST /api/v1/scans` with an unknown `engine` now
  returns 400 `engine: expected auto, mft or walk (got ...)` instead of coercing the value
  to `auto`; new selftest `api/scan-engine-bogus-400`.
- **`/ages?bounds=` counts zero-byte files.** The custom-bounds branch of
  `GET /api/v1/scans/{id}/ages` no longer skips `size == 0`; a zero-byte file lands in its
  age band (`api/ages-custom-bounds-zero-byte`).
- **Snapshot name components.** Every raw and resolved path component ending in dot/space
  is refused 400 (`sub.\ok3.volundex`), `:` is allowed only as a drive prefix, reserved device
  names are refused on any component, `..` keeps the canonicaliser's message, and a
  drive-prefixed absolute path under the snapshot dir is still accepted; new selftests
  `snapshot/confined-raw-subdir-dot`, `snapshot/confined-subdir-reserved`,
  `snapshot/confined-absolute-drive`.
- **Snapshot name rules extended (R4V2 residuals).** Reserved names now also refuse
  `CONIN$`, `CONOUT$` and `CLOCK$`; a raw snapshot name ending in a separator (`trail\`,
  `trail/`) is refused 400 `plain file name` instead of silently writing `trail`; a parent
  subdirectory that does not exist under the snapshot directory is refused 400
  `snapshot parent directory does not exist` (was 500). New selftests
  `snapshot/confined-raw-trailing-separator`, `snapshot/confined-parent-missing`,
  `snapshot/confined-reserved-extended`.
- **Exit codes for engine refusals.** `scan_fail_code()` maps `engine:` and `--engine `
  prefixes to exit 2 (matching `policy ` and `VSS `), so du/scan engine refusals are
  configuration errors; new selftests `exit/scan-fail-engine`, `exit/scan-fail-policy-vss`.
- **Service key DACL ordering.** `volundex service install` creates the `Volundex` key with
  restrictive `SECURITY_ATTRIBUTES` from `kServiceKeySddl` and verifies `RegSetKeySecurity`
  **before** writing the `Environment` token value; failure deletes the service (elevated
  success path still **UNVERIFIED**).
- **Service token-file DACL.** `service_write_token_file()` creates the ProgramData
  fallback through `CreateFileW` with `SECURITY_ATTRIBUTES` SDDL
  `D:P(A;;FA;;;SY)(A;;FA;;;BA)` (named `kServiceTokenFileSddl`), so the bytes never exist
  under the inherited Users-read ACL; `service/key-sddl` now also parses its descriptor and
  new `service/token-file-sddl` / `service/token-file-dacl` checks pin the constant and the
  real file DACL.
- **Service token-file re-secure and uninstall delete (R4V2 residuals).**
  `service_write_token_file()` now calls `SetFileSecurityW` with the protected
  `D:P(A;;FA;;;SY)(A;;FA;;;BA)` DACL before writing token bytes, so a pre-existing permissive
  `service-token.txt` from an older build is re-secured (`CREATE_ALWAYS` keeps an existing
  DACL); `cmd_service_uninstall()` deletes the token file after `DeleteService` succeeds. New
  selftests `service/token-file-dacl-existing`, `service/token-file-acl-order-static`,
  `service/uninstall-token-file-static`.
- **Snapshot reserved-name normalization (R4V3-01).** Before comparing with `kReserved`, the
  stem (uppercased, before the first '.') now folds superscript digits U+00B9/B2/B3 to 1/2/3
  and removes all spaces, so `COM¹.volundex`, `LPT².x`, `COM³` and `NUL .volundex` return 400
  `snapshot name is a reserved Windows device name`; `a..b.volundex` is still accepted. New
  selftests `snapshot/confined-reserved-normalized`, `snapshot/confined-double-dot-accepted`.
- **Token file re-secured on service-start reuse (R4V3-02).** `service_secure_token_file()`
  re-applies the `kServiceTokenFileSddl` (`D:P(A;;FA;;;SY)(A;;FA;;;BA)`) DACL with
  `SetFileSecurityW` to an existing token file right after `service_token_from_file()`
  succeeds; if re-securing fails a fresh token is minted and `service_write_token_file()`
  rewrites the file (enforcing the DACL, or clearing the token and taking the fresh-token
  path). New selftests `service/token-file-dacl-resecured-existing`,
  `service/token-file-resecure-order-static`.
- **Static service selftests skip without source (R4V3-03).**
  `service/token-file-acl-order-static` and `service/uninstall-token-file-static` now report
  `skipped: src/main.cpp not beside the binary` instead of failing when only the executable is
  shipped; a standalone `volundex.exe` runs 1,125 passing checks (0 failures) — intermediate count, superseded by the later rounds above.
- **Provenance wording.** `docs/PROVENANCE.md` line 3 and §9 now agree: the executable is
  bit-reproducible; the installer wrappers are not.
- Working-tree suite after these fixes and tests: 1,125 passing checks (0 failures), exit 0 —
  intermediate count, superseded by the later rounds above (2026-12-17, `build-cli/volundex.exe`).

### Changed — 2026-12-16 release rebuild (superseded)

> Historical entry. Its package identities and test counts described the
> pre-R4 build of that date; the live figures moved on with the 2026-12-17
> rebuild documented above, so no current hashes or counts are repeated here.

- `deployment\Release.ps1` passed 9/9 (earlier 9-check script revision) on that tree; the elevated
  `deployment\Installer-Battery3.ps1` passed 35/35 on the packages produced then.
- The payload was the earlier pre-R4 binary with a 1,087-check suite; both were
  superseded by the 2026-12-17 rebuild (see the top of Unreleased).
- Previous build (2026-12-15): working-tree exe 5,057,536 B, SHA-256 `2082c080…`; the
  previous 2026-12-14 21:15 `dist/` carried the 4,027,904 B / 845-check exe, SHA-256
  `92776cfc…` (MSI 2,027,520 B `a98a15f4…`, setup 1,528,555 B `7cf914d5…`). Superseded.
- Still UNVERIFIED (elevated): MFT re-measure, VSS create success, service start, Event Log
  writes, 1.0.1 upgrade.

### Added

- **Machine policy** (`HKLM\SOFTWARE\Policies\Volundex` + `%ProgramFiles%\Volundex\policy.json`):
  per-key precedence policy > `--settings` > user store > defaults; `--settings` or a
  conflicting flag on a policy-controlled key exits 2 naming the key; a malformed file
  or unknown key fails closed with file + key + byte offset; `allow-bind` is policy-only
  and defaults to deny (a non-loopback `serve` is refused with exit 2). `volundex settings
  show --json` reports the source per key. 15 `policy/*` checks; `docs/POLICY.md`.
- **Byte-reproducible builds**: `-Wl,--no-insert-timestamp` (clang) / `/Brepro` (MSVC);
  two clean builds give identical sha256 and PE `TimeDateStamp 0`. `tools/repro_build.py`,
  `docs/REPRODUCIBLE-BUILDS.md`.
- **Snapshot format v5** carries refused-entry/warning provenance so `export` after a
  snapshot round trip still reports `refused_entries` and warnings; v3/v4 still read.
  New `snapshot/provenance-*` checks.
- **Enterprise evidence pack**: `docs/ARCHITECTURE.md`, `docs/THREAT-MODEL.md`,
  `docs/SECOPS.md`, `docs/ENDPOINT-DEPLOYMENT.md`, `docs/COMPLIANCE-MATRIX.md` — each
  claim carries the command that proves it, and anything not executed is marked UNVERIFIED.
- **Export formats extended to ten.** `volundex export` writes CSV, JSON, HTML, PDF, XLSX, XLS, XML,
  SQLite, text and RTF from a snapshot (all verified in-process with `--format <f> --out <file>`,
  rc 0; `XLS` is BIFF8, `SQLite` carries the SQLite header, `RTF`/`text` are plain reports).
- **API audit log and leveled diagnostics.** `--log-level quiet|error|warn|info|debug` now drives a
  real timestamped stderr stream (default `warn`); `serve` writes JSON Lines to
  `%LOCALAPPDATA%\Volundex\audit.log` for `scan.start`, `snapshot.write`, `scan.delete`, `auth.failure`,
  `request.rejected`, `bind.listen/refused/failed` and CLI `settings.change` (8 MiB rotation, three
  files, token value always redacted); `--eventlog` mirrors audit/serve events to the Windows
  Application log as source `Volundex`, Event ID **1002** (failed CLI scans remain Event ID **1001**).
  API scans now also append `history.tsv` like CLI scans (`serve --no-history` opts out). Verified:
  48 `audit/*` and 21 `loglevel/*` selftests; `--log-level debug` emits `[debug]`/`[info]` lines,
  an invalid level exits 2. Documented in `docs/SECOPS.md` §3.
- **Accessibility pass (web UI).** Skip link, `role=group`/`region` labels, `aria-rowindex`,
  `#scan-status` polite live region, modal `inert` focus containment, treemap label title band and
  first-paint timer fallback, `--ctl-border` contrast tokens. `docs/ACCESSIBILITY.md` recorded
  32 Met / 8 Partial / 11 N/A at that pass (superseded by the 2026-12-17 recount: 31 Met-marked /
  8 Partial / 9 N/A / 2 UNVERIFIED of 50); no screen-reader/forced-colors pass (UNVERIFIED).
- **Parity rows flipped to Implemented**: exclusions applied before traversal, per-folder
  error capture, optical-media size column, directory level + relative level,
  duplicate-group structure in exports, detail columns, compression ratio, saved search
  templates/search-settings, restricted mode, metadata filters, content search in
  OOXML/PDF/ZIP/ODS/gzip, XLSX named sheets + `--append`, VSS snapshot creation,
  Windows service host, scheduled export/interval, saved UNC share list, 3D cushion
  treemap, multiple scan tabs, UI Automation roles. Table now 117 / 1 / 12 of 130
  (90.0% strict, 90.4% weighted with Partial=0.5; `awk` recount 2026-12-15). The one
  Partial row is multi-language UI (5 locales en/nl/de/fr/es, web chrome only, 359 keys at that
  pass; now 786 keys).
- **Detail export columns and compression ratio.** `--columns` now reaches 30 selectable
  columns: `md5`, `sha256`, `link`, `pathlen`, `created`, `compr`, `saved`, `acl`
  (`permissions` alias), `hardlinks`, `fileversion`/`filedesc`, `itemtype`/`cameramodel`;
  all computed lazily per export with `-` on failure/budget, across CSV/text/JSON/XML/
  HTML/XLSX/XLS/SQLite/RTF. The scan summary prints compressed/sparse counts, bytes and
  percent saved (`column/meta-*`, `column/detail-*`, `compression/summary` checks).
- **File-type group filter.** `group:Video files` (and Image/Document/Archive/Audio groups
  and short aliases) works in `find --query` and combines with other predicates.
- **Search templates and search-settings files.** `find --save-template NAME --query EXPR`,
  `--template NAME`, `--list-templates`, `--delete-template NAME`, `--search-settings FILE`
  (strict JSON with byte-offset errors; CLI flags win); stored in
  `%LOCALAPPDATA%\Volundex\search-templates.json` (`find/template-*`, `find/search-settings-*`).
- **Metadata filters and content search.** `find --author/--title/--company/--camera/--software`
  filter on OOXML docProps, PDF Info and JPEG EXIF; `find --content TEXT [--ext LIST] [--regex]`
  searches text/HTML, OOXML docx/xlsx/pptx, PDF streams, ZIP/ODS/EPUB/JAR entries and gzip
  text (other archive formats refused by name; no IFilter/COM).
- **Restricted mode.** `--restricted-mode` or `VOLUNDEX_RESTRICTED=1` refuses schedule
  create/remove, context-menu, `--register-source`, settings import/reset/init, exclude
  edits, template edits and history appends with exit 2; scans and reports still run
  (`restricted/*` checks).
- **XLSX named sheets and append.** `export --format xlsx --sheet NAME` / `--sheets A,B` name sheets;
  `--append` splices a new sheet into an existing `.xlsx` (legacy `.xls` refuses true append).
- **VSS snapshot creation.** `scan PATH --vss-create [--vss-keep]` creates a shadow copy
  via `IVssBackupComponents`, scans the mapped shadow and deletes it unless kept; unelevated
  exit 2. Elevated creation path UNVERIFIED; 48 `vss/*` checks cover refusal/helpers.
- **Windows service host.** `volundex service install|uninstall|status|run` registers the
  service `Volundex` (`"<exe>" service run`, loopback HTTP with token in the service
  `Environment` value); `status` read-only; install/uninstall/run need elevation and the
  elevated success path is UNVERIFIED (`service/*` checks).
- **Scheduled export and interval.** `schedule --export FORMAT --out FILE [--every MINUTES]
  [--run-now]` writes an export plan to `%LOCALAPPDATA%\Volundex\tasks\<slug>.json`; `--out`
  conflicts are refused; `schedule --remove` now also removes a dry-run plan when the task
  was never registered instead of stranding it.
- **Saved UNC share list.** `shares --saved|--list`, `--add \\host\share [--name LABEL]`,
  `--remove N|UNC` persist in `%LOCALAPPDATA%\Volundex\shares.json` (syntax-only validation,
  no network call, `--read-only` refuses edits; 18 `shares/saved-*` checks).
- **Web UI: 3D cushion treemap, scan tabs, i18n, UI Automation.** Blocks/Iso/Cushion/Pie
  treemap modes (Cushion = depth-scaled dome shading); `#scan-tabs` `role="tablist"` with
  keyboard switching and 16-tab session cap; language selector (`#lang-select`) with
  en/nl/de/fr/es chrome translations (earlier 359 keys at that pass; now 786 keys, `data-i18n*` bindings and translated
  aria-labels/titles/placeholders); UIA story via browser accessibility tree
  (`web/cushion-mode`, `web/scan-tabs*`, `web/uia-story`, `web/i18n-*`).
- **`--paths-file`** scans a list of paths as separate trees, one line each
  (blank lines and `#` comments skipped), and refuses per path instead of
  stopping at the first bad one: `--json` reports `paths[]` with `ok`, `files`,
  `size` and `error` per entry, and the exit code is non-zero if any path was
  refused. Verified: a 3-line list with one missing path returned rc 1,
  `ok=2`, and `target does not exist: missing` for the third.
- **`settings export|import|check|reset|init`** with a canonical writer.
  Round-trip proven byte-identical (export -> import --apply -> export --from
  compares equal), and an unknown key is refused with rc 2 naming the key.
- **`--view files|folders|extensions|owners|ages|top|dupes|depth`** on
  `export`, with `--format csv|json|txt|html`, so the lists the UI shows can be
  produced head-lessly. Verified: `extensions` csv header
  `extension,size,files`, `depth` json parses, unknown view refused with rc 2.
- **`chart <snap> --out FILE.bmp|FILE.png --size WxH`** renders the treemap to
  an image without any dependency. Verified independently: the BMP decodes to
  320x240 24bpp with the exact row padding (230,454 B = 54 + 960*240), and the
  PNG's chunk CRCs all validate with the IDAT stream inflating to exactly
  240*(320*3+1) bytes. JPEG and GIF are refused by name rather than faked.

### Security

- **Snapshot path containment (pentest P-01).** `resolve_confined()` compared
  only `plen-1` characters of the snapshot base, dropping the trailing
  separator. A request for `...\Volundex\snapshots-PWNED.volundex` therefore passed
  containment and was written **outside** the snapshot directory, and `/diff`
  would read it back. Now the whole base is compared; the escape returns
  `400 snapshot path must be inside the snapshot directory` and writes nothing,
  while a legitimate path still returns `201`. Reproduced live before and after.
- **Slowloris (P-02).** Eight trickling sockets could stall all eight workers.
  Per-connection read deadlines now bound them: `/healthz` measures 0.6 ms
  baseline and 18 ms with eight tricklers open, and recovers to ~16 ms after
  they close. The 128-connection cap and 503 behaviour are unchanged.
- **Device and UNC spellings (P-03).** `\\?\UNC\host\share`,
  `\\?\C:\`, `\\server\share`, `\\.\PhysicalDrive0`, `\\.\pipe\x` and
  `\\?\GLOBALROOT\…` are all refused with exit 1. `\\.\C:` is deliberately
  resolved as the drive-root spelling, as documented in `src/api.cpp`.
- **Error bodies (P-04).** Rejections now return a bounded, non-absolute
  message (`{"error":"target does not exist: definitely-not-here-xyz"}`, 58 B)
  instead of echoing the resolved path or a 40 KB input.
- **Hostile archive entry names (F-1/F-2).** Entries with control characters or
  `..`/absolute components were previously **dropped silently** - a zip of 17
  entries reported 14 with exit 0. They are now refused *and counted*, with
  display-escaped per-entry warnings (`a%0Ab.txt`, `../esc.txt`), and `--json`
  carries `refused_entries` plus `warnings`. NUL bytes no longer truncate names.
- **HTML report injection.** A zip entry named
  `</script><img src=x onerror=alert(1)>.txt` cannot break the HTML export:
  verified 0 raw `<img` and balanced script tags in the rendered document.

### Fixed

- **Final-review R-01/R-02 (SBOM/README described the old per-user setup).**
  The NSIS package was re-scoped to per-machine (`requireAdministrator`,
  `%ProgramFiles%\Volundex`, HKLM uninstall key under the shared ProductCode) but
  `tools/sbom.py` and `installer/README.md` still said per-user / `asInvoker` /
  HKCU. Both rewritten; the SBOM regenerated and re-verified.
- **Final-review R-04 (negative numeric flags were silently ignored).**
  `--threads=-5`, `--depth=-1`, `--min-size -100` fell through `parse_size`
  into the default and ran as if the flag had not been given, while
  `--threads 4294967296` was refused. All numeric options now refuse a
  negative value with exit 2.
- **Final-review R-03 (`--engine mft` unusable out of the box).** The default
  settings exclude `*\node_modules\*` contains a path separator, and the MFT
  engine refused any such pattern before checking elevation. A single-name
  path pattern is now reduced to the leaf name (`node_modules`); genuinely
  path-anchored patterns still refuse. `volundex scan C:/ --engine mft` now
  reaches the real message (`MFT engine requires administrator privileges`),
  and a refused `--vhd` scan no longer chains into the exclusion error.
- **Final-review R-06/R-09 (CLI message hygiene).** The UNC refusal no longer
  says "over the local API" when typed in a shell and no longer echoes a
  mangled path; `--name` refuses a pattern with a path separator or an
  unclosed `[` class (exit 2) instead of printing "0 match(es)".
- **Final-review R-05 (doc claims the artefacts falsified).** "~1 MB" binary
  corrected to 3,873,280 bytes; the "per-user only, no MSI" install row
  rewritten; the input-pentest doc now notes its `--engine zip` spelling is
  historical.
- **ARP `InstallLocation` was empty.** Measured on the live machine by the
  elevated acceptance battery: every other ARP value was right but
  `InstallLocation` was missing, so an Intune/SCCM detection rule keyed on it
  would report "not installed" on a good endpoint. Windows Installer writes
  that value only when `ARPINSTALLLOCATION` is set during the install, so the
  package now sets it after `CostFinalize`
  (`CustomAction SetARPINSTALLLOCATION -> ARPINSTALLLOCATION=[INSTALLDIR]`,
  confirmed present in the unpacked MSI). Live re-confirmation of this one
  value is still pending: the UAC prompt for the second battery run was
  dismissed.
- **`deployment/Release.ps1`** collapses the release chain into one
  non-elevating command: build `build2` → selftest → stage payload → build both
  installers (which strips `ARPNOMODIFY` and asserts the ARP contract) →
  regenerate and verify the SBOM → inventory the artefacts. First run failed
  twice on its own bugs, both fixed: `$ErrorActionPreference='Stop'` turned the
  suite's *expected* stderr lines into a terminating error, and `$?` after an
  assignment is not a native exit code. Final run: 9/9 (earlier 9-check script revision).
- **Silent depth truncation (F-4).** A chain deeper than 4096 levels was
  under-reported with exit 0 and no warning. It now stops at the documented cap
  and says so: `depth_capped:true` in JSON and
  `warning: depth cap: more than 4096 levels below the root` on stderr.
- **Duplicate-folder and unique-file commands.** `find_duplicate_folders()` and
  `tree_apply_unique_only()` existed as libraries with 13 checks that were never
  registered in the suite. They are now wired as `volundex dupes --folders`
  (`--no-verify`, `--max-dirs`, `--max-hash-mb`, `--limit`, `--json`) and
  `volundex unique` (text/JSON, read-only), and the checks run: the suite grew
  from 730 to 743. An extra `aggregate()` call in `unique` doubled every total
  (1 file / 21 B printed as 2 / 42 B) because aggregate adds to the existing
  rollup; removed.
- **MSI Modify/Repair.** The Change button was missing because WiX's
  `WixUI_InstallDir` authors `ARPNOMODIFY=1`, which Windows turns into
  `NoModify=1` and `ModifyPath=MsiExec /X`. The property cannot be overridden in
  source (duplicate symbol), so `deployment/strip-arnomodify.ps1` removes the row
  from the built package and `installer/build-installers.ps1` now runs it and
  fails if it ever comes back. `WixUI_Advanced` fixes it too but hardcodes the
  32-bit `ProgramFilesFolder`, which put an x64 install in
  `Program Files (x86)` - measured, and rejected.
- **Add/Remove Programs duplicated.** Suppressing the installer's ARP row with
  `ARPSYSTEMCOMPONENT=1` and hand-writing a second one left two entries and a
  hidden `NoModify=1` row behind. Both removed; the native row is the only one.

### Changed

- Suite (previous 2026-12-15 state; superseded by the 2026-12-16 rebuild above): **1087 checks**, 0 failures on that working-tree build (845 on the then 21:15 `dist/` payload; was 730 at the start of this cycle).
- Previous working-tree binary (2026-12-15): 5,057,536 bytes, SHA-256 `2082c0809d6e7bd0e1b382ee5cacab737bbad558d98c5da41f102dacc4197c9f` (was 4,245,504). The then 21:15 `dist/` packages carried the previous 4,027,904-byte / 845-check exe: snapshot v5, machine policy and per-node `errors` are in it, while the audit log, `--log-level` consumer, R-06 UNC message fix, detail columns, templates, restricted mode, metadata, content-search formats, XLSX sheets/append, VSS create, service host, scheduled export, saved shares, 3D treemap, scan tabs, i18n, accessibility web assets and current web assets arrive with the next `deployment\Release.ps1`.
- Documentation truth sweep: README/COMPLIANCE/COMPLIANCE-MATRIX/WHY-VOLUNDEX/SECOPS/THREAT-MODEL/ARCHITECTURE/ENTERPRISE-DEPLOYMENT/ACCESSIBILITY refreshed against the 1087-check binary of that time (test counts, size, SHA-256, 57,883 lines in 76 files, 10 export formats, snapshot v5, 128-byte `Node`, policy 17 checks, audit paths, Event IDs 1001/1002, 117/1/12 parity 90.0%/90.4%); stale claims that could not be re-measured are labelled UNVERIFIED, and `dist/` was recorded as stale at that point (rebuilt 2026-12-16 above).
- `dist/` now contains only the three deliverables; the stale `.wixpdb` build
  debris is gone, and `tools/sbom.py --verify` fails loudly on any hash or size
  mismatch, or on a file in `dist/` that no component describes.

### Fixed — Sweep 5 fixes (2026-12-17)

#### API (`src/api.cpp`)

- **S5-01 · Wrong-typed scan fields are refused.** `POST /api/v1/scans` now returns 400
  for `excludes` that is not a JSON array of strings, `only_ext` that is not an array of
  strings (array elements are applied to the include-only filter), `exclude_query` that is
  not a string and non-string `engine` (numeric `123`); absent keys keep their defaults.
  New selftests `api/scan-excludes-string-400`, `api/scan-excludes-object-400`,
  `api/scan-only-ext-string-400`, `api/scan-exclude-query-number-400`,
  `api/scan-engine-number-400`, `api/scan-typed-fields-accepted`.
- **S5-01 residual · Remaining typed scan fields are refused on a wrong type.** `POST
  /api/v1/scans` now also type-checks `threads` (number; 400 `field 'threads' must be an
  integer`), `follow_reparse`/`include_meta`/`dedupe_hardlinks`/`only_archive_bit`
  (booleans), `only_newer`/`only_owner` (strings) and `snapshot` (string, checked before
  the value is used); absent keys keep their defaults and a request with all fields of the
  documented type still returns 201. New selftests `api/scan-only-owner-number-400`,
  `api/scan-threads-string-400`, `api/scan-only-archive-bit-string-400`,
  `api/scan-snapshot-number-400`, `api/scan-typed-residual-fields-201`.
- **S5-04 · DELETE scan semantics.** `DELETE /api/v1/scans/{id}` answers 404
  `{"error":"no such scan"}` for an unknown id and removes a running job from the registry
  immediately after setting `cancel` (GET is 404), while the worker keeps its shared
  ownership until it returns. New selftests `api/delete-unknown-404`,
  `api/delete-running-drops`, `api/delete-finished-404`.
- **S5-05 · Embedded NUL paths refused.** `canonical_request_path` and `normalise_target`
  reject any NUL with 400 `path contains a NUL byte`; snapshot path/name resolution rejects
  a raw NUL with 400 `plain file name`, covering scan path/snapshot fields, snapshot writes,
  diff `a_path`/`b_path` and archive `?path=`. New selftests `api/scan-path-nul-400`,
  `api/snapshot-nul-400`, `api/scan-snapshot-nul-400`, `api/diff-nul-400`,
  `api/archive-nul-400`.
- **S5-06 · Illegal / overlong snapshot names are 400.** Raw snapshot names containing
  control characters or `< > " | ? *` return 400 `snapshot name contains a character
  Windows does not allow` and raw UTF-8 length over 222 returns 400
  `snapshot name is too long`, with no resolved snapshot directory in the body. New
  selftests `api/snapshot-illegal-char-400`, `api/snapshot-too-long-400`.
- **S5-11 · Strict node ids.** `children/{node}` and `tree?node=` require a non-empty
  base-10 integer in `0..4294967295` else 400 `node id must be a non-negative integer`;
  out-of-range in-tree ids 404 instead of wrapping/rooting. New selftests
  `api/children-hex-node-400`, `api/children-alpha-node-400`,
  `api/tree-node-overflow-400`, `api/children-zero-ok`.
- **S5-12 · Non-numeric query numbers use the default.** `Request::qi` returns its default
  for empty/invalid/trailing-junk/ERANGE values instead of `strtoll`'s 0, so `?limit=abc`
  behaves like an omitted limit (valid negatives unchanged). New selftest
  `api/limit-nonnumeric-default`.
- **S5-13 · `/ages?bounds=` malformed and >50 cuts.** Any empty token (trailing/double
  comma) falls back to the six default buckets; more than 50 comma-separated tokens returns
  400 `bounds accepts at most 50 cuts` instead of silently dropping and echoing them. New
  selftests `api/ages-trailing-comma-default`, `api/ages-too-many-bounds-400`.
- **S5-14 · Cookie name must be exactly `volundex_token`.** The Cookie header is parsed into
  `;`-separated trimmed name=value pairs, so `xvolundex_token=` and
  `other=volundex_token=` no longer authenticate while exact-name cookies with other cookies
  present still do. New selftests `api/cookie-prefix-name-401`,
  `api/cookie-other-name-401`, `api/cookie-exact-name-200`.

#### CLI (`src/main.cpp`)

- **S5-02 · `export --min-size` honoured.** `volundex export` now reads the documented
  `--min-size` as well as the historical `--min_size` (the documented flag wins when both
  are present), applies the filter to the report, and rejects invalid sizes with exit 2
  naming the flag (`--min-size must be a size such as 4096 or 1M (got "abc")`; `min_size`
  keeps its existing message). New selftests `cli/export-min-size-hyphen`,
  `cli/export-min-size-underscore`, `cli/export-min-size-invalid-hyphen`,
  `cli/export-min-size-invalid-underscore`.
- **S5-03 · Numeric and closed-set option values validated before dispatch.** A central
  pass in `main()` rejects unparsable values for every command with exit 2: size flags
  `--min-size`, `--min-delta`, `--fail-over` use the size grammar; `--threads`, `--depth`,
  `--older-than`, `--limit`, `--count`, `--newer-than` and non-chart `--size` must be
  integers (`--only-newer`/`--only-created` keep the documented `30d`/`6w`/`3m`/`1y` age
  grammar); `dupes --keep` is a closed set (`newest`, `oldest`, `none`). Existing negative
  and >4096 refusals still apply. New selftests `cli/find-min-size-abc`,
  `cli/dupes-keep-bogus`, `cli/numeric-invalid-values`.
- **S5-03 residual · Missing values and 32-bit overflow are refused.** A numeric, size or
  age flag with no following value exits 2 `error: --<flag> needs a value` (for `dupes
  --keep`: `error: --keep needs a value (newest, oldest or none)`) instead of being
  treated as absent, and an integer beyond 32-bit range (e.g. `--threads
  99999999999999999999`) exits 2 `error: --<flag> is out of range (got "...")` instead of
  wrapping or falling back to a default. New selftests `cli/top-min-size-missing-value`,
  `cli/find-min-size-missing-value`, `cli/dupes-keep-missing-value`,
  `cli/threads-out-of-range`.
- **S5-07 · `shares --json` emits pure JSON.** The banner is skipped when `--json` is
  present in both the saved-list and live-enumeration paths, so stdout begins with `{`
  and pipes straight into `jq`. New selftests `cli/shares-json-pure`,
  `cli/shares-saved-json-pure`.
- **S5-08 · `top`/`du` report options.** `top` honours `--limit` as an alias for
  `--count`; both commands implement `--json FILE` (document
  `{"product":"Volundex","version":"1.0.0","rows":[{"path":...,"size":N,"allocated":N}]}`;
  bare `--json` prints it on stdout) and refuse `--csv`/`--html` with exit 2
  `error: <cmd> does not support --csv/--html (use volundex scan --csv/--html FILE or
  volundex export)`. New selftests `cli/top-limit-alias`, `cli/top-json-file`,
  `cli/du-json-file`, `cli/top-refuse-csv-html`, `cli/du-refuse-csv-html`.
- **S5-09 · Scan header reports the effective thread count.** The banner and
  `--paths-file` header print the walker's clamped count (1..64) instead of the requested
  value above the cap. New selftest `cli/header-thread-clamp`.
- **S5-10 · Bare `scan --json` requires an output path.** A valueless `--json` no longer
  borrows a settings profile's `export.out` destination, so with or without settings it
  exits 2 `the json export needs an output path` and never overwrites a configured CSV
  with JSON. New selftests `cli/scan-json-no-file-settings`, `cli/scan-json-no-file`.
- **S5-15 · CLI argument diagnostics.** Unknown commands are reported as
  `error: unknown command '<cmd>'. Try \`volundex help\`.` before the path-required check,
  `volundex -h`/`--help` print help with exit 0, and `diff` with fewer than two snapshot
  arguments exits 2 `error: diff needs two snapshot paths`. New selftests
  `cli/unknown-command`, `cli/dash-h-help`, `cli/help-flag`, `cli/diff-noargs`,
  `cli/diff-onearg`.
- **S5-16 · `VOLUNDEX_NO_HISTORY` suppresses the history message.** `cmd_scan` consults
  `history_enabled()` before printing `History first run recorded`, matching the writer's
  environment switch. New selftest `cli/no-history-env-suppresses-message`.
- **CLI selftest suite.** Added the `cli` selftest group (spawns the real executable for
  each case); working-tree suite **1226 PASS / 0 FAIL** at that point (`build-cli/volundex.exe selftest`).
- **Documentation synced.** `README.md`, `docs/ARCHITECTURE.md`, `docs/THREAT-MODEL.md`,
  `docs/SECOPS.md`, `docs/COMPLIANCE-MATRIX.md` and `docs/POLICY.md` now describe the strict
  API field types, `DELETE` 404/drop semantics, NUL and snapshot-name refusals, strict node
  ids, query-number defaults, exact `volundex_token` cookie name, and the CLI option
  validation/`--json`/diagnostics changes (no source change in this sync; selftests were not
  re-run for it).

## [1.0.0] - 2026-12-13

First public release.

### Added

- **NTFS MFT engine.** Reads the Master File Table directly from an elevated volume handle: `FSCTL_GET_NTFS_VOLUME_DATA`, `$MFT` record 0, runlist-driven sequential extent reads, update-sequence-array fixups, attribute walking, and a file-reference-number map to rebuild the directory tree without opening a single file.
- **Parallel directory walker.** Unprivileged fallback using one batched `NtQueryDirectoryFile` call per directory (`FileIdBothDirectoryInformation`), a shared work queue with a pending counter, and up to 32 worker threads.
- **Flat tree arena.** Index-addressed nodes with intrusive sibling lists, interned UTF-16 names, and reverse-order post-order aggregation that needs no recursion.
- **Treemap UI.** Embedded single-page web UI served by the built-in HTTP server: treemap, folder tree, extension breakdown, file ages, largest files and duplicate groups.
- **Snapshots and diff.** Order-independent `.volundex` snapshot format with a versioned header (`DNDRSNAP` magic plus version guard, so a newer file is refused rather than misread - there is deliberately no payload checksum), plus `volundex diff` for per-directory growth and shrinkage between two snapshots.
- **Duplicate finder.** Size-first, then content-hash, with wasted-bytes reporting per group and `--min-size` / `--limit` controls.
- **Full CLI.** `scan`, `du`, `top`, `find`, `dupes`, `snapshot`, `diff`, `serve`, `export`, `bench` and `selftest`, with binary size suffixes (`10K`, `10M`, `10G`) and `--fail-over` for monitoring alerts (exit status `2`, distinct from a failed scan).
- **HTTP API.** JSON endpoints for scan lifecycle, tree paging, search, top files, extensions, ages, duplicates, exports, snapshots and diffs, plus `/healthz`.
- **Prometheus metrics.** `/metrics` in text exposition format: scan duration, throughput, node count and error counters.
- **Exports.** CSV, JSON and HTML from a live scan or from an archived snapshot.
- **Packaging and tooling.** `scripts\build.ps1`, `run.ps1`, `run-elevated.ps1` and `install.ps1`, an uninstall entry under `HKCU`, GitHub Actions CI on MSVC and clang-cl, and documentation for architecture, comparison, security and contribution.

### Security

- Server binds `127.0.0.1` by default; non-loopback binds require `--token`.
- UI assets are compiled into the binary and served from a fixed in-memory table, so no request path reaches the filesystem.
- No telemetry, no outbound connections, no privilege escalation.

[Unreleased]: https://github.com/ZoeyDevOps/volundex/compare/v1.0.0...HEAD
[1.0.0]: https://github.com/ZoeyDevOps/volundex/releases/tag/v1.0.0
