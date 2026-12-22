# Volundex guide

Everything Volundex can do, in detail: commands, options, the query language, the API and the measurements behind the
claims. New here? Start with the [front page](../README.md).

> Ready-made downloads follow with the first release. Until then, build it from the source as shown below.

## Quickstart

Requirements to build: Windows 10 1809+ or Windows 11 on x64, CMake 3.25+, Ninja, and clang 18+ (llvm-mingw) or MSVC 19.4x with the Windows SDK 10.0.22621+. There is nothing to install to run it: `volundex.exe` is one file and depends only on the UCRT that ships with Windows 10 and 11.

```powershell
git clone https://github.com/ZoeyDevOps/volundex.git
cd volundex
.\scripts\build.ps1

.\build\VolundexApp.exe                              # the app, without a console window
.\build\volundex.exe scan C:\Users --engine auto    # the same scan on the command line
```

`build.ps1` finds CMake, Ninja and clang on `PATH` or in the bundled toolchain, configures `build\` with `-DCMAKE_BUILD_TYPE=Release -G Ninja`, builds, and prints the path and size of the resulting executable. The manual equivalent is:

```powershell
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

`VolundexApp.exe` opens Volundex in its own window (Microsoft Edge, Google Chrome or the default browser) and Volundex ends when you close that window. Double-clicking `volundex.exe` does the same. On a server or in a script, `volundex serve` keeps the console: open the URL it prints. The default port is chosen by the operating system so two users on the same machine (RDS/AVD) can both run it; `--port 8787` pins one if you need a fixed address.


---

## What is new (2026-12-14; updated 2026-12-18)

Capabilities in the current binary; each line is the command or feature that demonstrates it, verified against `build-cli/volundex.exe` (SHA-256 `d07a07d5…`, 6,240,256 bytes, 2026-12-22). The 2026-12-14 table entries are kept and the later closures are listed after it.

| Capability | Demonstrated by |
|---|---|
| Multi-path scans into one combined tree | `volundex scan C:\First C:\Second` |
| Target lists: wildcard, file, all fixed drives | `volundex scan --targets "D:\Projects\*" --targets-file targets.txt` |
| Scan-thread priority | `volundex scan C:\ --engine mft --priority idle` |
| Include-only scan filters | `volundex scan C:\Users --only-ext cpp --only-newer 30d --only-owner "ACME\*"` |
| Query language for `find` | `volundex find C:\ --query 'size:>1G ext~iso,ext~mkv mtime:<30d'` |
| Metadata query properties | `volundex find C:\ --query 'author~anna'` |
| Hardlink-aware duplicate finder with comparison modes | `volundex dupes C:\ --by content --keep newest --json` |
| Export scoping | `volundex export base.volundex --format csv --columns name,size,owner --depth 2 --elements folders --no-headers` |
| Disk health | `volundex drives --health --json` |
| SMB shares, local or remote | `volundex shares --remote \\HOST` |
| Filesystem watch with byte deltas | `volundex watch C:\Data --interval 500 --rescan` |
| USN incremental refresh | `volundex scan C:\ --engine mft --usn --snapshot base.volundex`, then `volundex refresh base.volundex` (elevated; not yet verified end-to-end) |
| ZIP inspection (API) | `GET /api/v1/archive?path=…` after scanning the folder that holds the archive |
| Content search (API) | `GET /api/v1/scans/{id}/grep?q=needle` |
| Explorer context menu, per-user | `volundex --register-context-menu --print-only` |
| Machine policy (registry + `%ProgramFiles%\Volundex\policy.json`) | `volundex settings show --json`; `volundex serve --bind 0.0.0.0 --no-token` exits 2 naming `allow-bind` |
| Leveled stderr diagnostics (`quiet\|error\|warn\|info\|debug`) | `volundex scan C:\ --log-level debug` |
| API audit log (JSON Lines, 8 MiB rotation) + Event Log 1002 mirror | `GET /api/v1/meta` then inspect `%LOCALAPPDATA%\Volundex\audit.log` |
| Snapshot format v6 (every field of the scan, and how it went) | `volundex scan C:\ --snapshot base.volundex`; version byte = 6 |
| Byte-reproducible builds | two clean builds give equal SHA-256 and PE `TimeDateStamp` 0 (`tools/repro_build.py`) |
| WCAG 2.2 AA gap assessment — not yet conformant (AT untested; see docs/ACCESSIBILITY.md) | `docs/ACCESSIBILITY.md` |
| Detail columns (ACL, hardlinks, version/description, item type, path length, created, compression, hashes, link) | `volundex export snap --format csv --columns name,acl,hardlinks,fileversion,filedesc,itemtype,cameramodel,pathlen,created,compr,saved,md5,sha256,link` |
| Compression-ratio summary | `volundex scan DIR` summary prints compressed/sparse files with bytes and percent saved; `compr`/`saved` export columns |
| File-type group filter | `volundex find DIR --query 'group:Video files'` (also Image/Document/Archive/Audio groups and short aliases) |
| Search templates and search-settings files | `volundex find DIR --save-template Videos --query 'group:Video files'`; `--template Videos`; `--list-templates`; `--delete-template`; `--search-settings FILE` |
| Restricted mode for non-admins | `volundex scan DIR --restricted-mode` or `VOLUNDEX_RESTRICTED=1`; refuses schedule/context-menu/settings/exclude/template edits, scans and reports still run |
| Metadata filters | `volundex find DIR --author anna --title report --company ACME --camera X100 --software "Paint"` (also query properties) |
| Content search in OOXML/PDF/ZIP/ODS/gzip | `volundex find DIR --content TEXT --ext docx,xlsx,pptx,pdf,zip,odt,gz [--regex]`; API `/grep` uses the same engine |
| XLSX named sheets and append | `volundex export snap --format xlsx --sheet Summary --out a.xlsx`; `--sheets Summary,Files,Folders`; `--append` splices a new sheet into an existing .xlsx |
| VSS snapshot creation | `volundex scan DIR --vss-create [--vss-keep]` (requires elevation; unelevated refuses exit 2) |
| In-binary Windows service host | `volundex service install [--token FILE] [--port N]` / `uninstall` / `status` / `run` (install/uninstall need elevation) |
| Scheduled export plan and interval | `volundex schedule --path DIR --export csv --out FILE [--every 60] [--run-now]`; `--remove` also removes a dry-run plan when the task was never registered |
| Saved UNC share list | `volundex shares --saved` / `--add \\host\share [--name LABEL]` / `--remove N\|UNC` (stored in `%LOCALAPPDATA%\Volundex\shares.json`) |
| App without a console window | `VolundexApp.exe`, or double-click `volundex.exe`; `volundex serve --app` underneath |
| Ring chart, 3D cushion treemap, multiple scan tabs, UI Automation roles | `web/app.js` Rings/Blocks/Iso/Cushion/Pie modes; `#scan-tabs` `role="tablist"`; UIA story in `docs/ACCESSIBILITY.md` |
| Interface languages | Language selector (`#lang-select`) with en/nl/de/fr/es chrome translations; string table parity enforced by the `web/i18n-table` selftest |

Two caveats: `volundex diff --json` does not exist in the binary — `diff` prints a table and takes `--top N`; and the elevated `--usn` → `refresh` round trip has not been exercised end-to-end yet (see [USN incremental refresh](#usn-incremental-refresh)). **Release status lives in [docs/RELEASE-RUN.md](RELEASE-RUN.md):** which `deployment\Release.ps1` run produced the packages in `dist/`, their pins, the elevated installer-battery result and what is still unverified. 

---

## Features

### Scanning

- **Raw NTFS MFT engine.** Reads the Master File Table directly from the volume and reconstructs the directory tree from file record numbers, without opening a single file. On NTFS this is typically an order of magnitude faster than a directory walk. It needs an elevated process and a volume root (`C:\`), which is the only handle through which the table can be read; see [Elevation](#elevation).
- **Unprivileged parallel walker.** Always available, no administrator required. Directories are enumerated with batched `NtQueryDirectoryFile` calls returning `FileIdBothDirectoryInformation`, so a directory costs one call per batch of entries rather than one per entry.
- **Bounded concurrency.** A shared work queue feeds the worker threads (`--threads N`; default and `0` mean all cores). No thread-per-directory explosion, no unbounded queue growth.
- **Scan-thread priority.** `--priority idle|lowest|normal|above|highest` sets the workers' priority via `SetThreadPriority`, so a scheduled full-volume scan can stay a good citizen on a busy endpoint.
- **Hardlink-aware totals.** Both engines count each inode once: an extra name for a file already counted becomes an `NF_HARDLINK` node with zero bytes, so totals are not double-counted. When a filter leaves out the name that carried the bytes, another name of the file takes them over.
- **Sparse and compressed aware.** Logical size (`EndOfFile`) and on-disk allocation are tracked separately, and the `NF_SPARSE` / `NF_COMPRESSED` / `NF_HARDLINK` flags survive into JSON, CSV and snapshots. A file's size is the size of its main stream, as in Explorer; alternate streams add to the space on disk and have their own figure.
- **Reparse-point cycle protection.** Junctions and symlinks are not followed by default; with `--follow-reparse`, visited targets are tracked so a loop terminates instead of walking forever.
- **Multi-path scans.** `scan` accepts several paths in one invocation and builds one combined tree (overlapping paths are rejected; duplicates collapse). Targets can also come from `--targets` (a path, a top-level wildcard such as `D:\Projects\*`, or `all-fixed` for every fixed local drive) or a `--targets-file` (one path per line, `#` comments, UTF-8/UTF-16 BOM tolerated).
- **Include-only filters.** `--only-ext LIST`, `--only-newer AGE` (30d, 6w, 1y), `--only-created AGE`, `--only-owner GLOB` and `--only-archive-bit` keep only matching files at scan time — same filtering a full rescan would do, one traversal instead of two. `--only-created AGE` uses the creation time recorded by both the Windows walker and the MFT reader. A file with an unknown creation date does not match.
- **Exclusions before traversal.** `--exclude PATTERN` prunes a subtree before it is walked, which is cheaper than filtering afterwards.
- **NTFS metafiles optional.** `--include-meta` adds `$MFT`, `$LogFile` and friends; they are hidden by default so totals stay meaningful.
- **VSS snapshot creation.** `volundex scan PATH --vss-create [--vss-keep]` creates a shadow copy through the VSS API, scans it with the walker, and deletes it when the command is done, unless kept. Reports, exclusions and comparisons use the normal paths; everything a report reads from the files (hashes, duplicates, details) comes from the shadow copy. It works with `scan`, `du`, `top`, `find`, `dupes`, `unique` and `snapshot`. If Windows drops the shadow copy before the command is done, the command fails instead of reporting a partial result. It leaves VSS writers out, so the view is crash-consistent: right for measuring sizes, not a backup. Requires an elevated shell (unelevated exit 2).
- **Restricted mode.** `--restricted-mode` (or `VOLUNDEX_RESTRICTED=1`) hides admin features for non-admins: refuses schedule create/remove, context-menu, `--register-source`, settings import/reset/init, exclude edits, template edits and history appends with exit 2, while scans and report output still run.

### Analysis

- **Ring chart and treemap** of the whole volume with click-to-zoom and breadcrumbs: Rings (each ring outwards is one folder level deeper), Blocks, Iso, Cushion (3D dome shading) and Pie. The eight largest folders get a colour of their own, checked for colour blindness in both themes.
- **Results while it scans.** Folders, sizes and the ring chart fill in from the first moment, so you often have your answer before the scan is done. (When Volundex reads the MFT as administrator, folder sizes exist only at the end, a few seconds later.)
- **Right-click menu** on every folder and file, in the lists and in the chart: open, show in Explorer, copy the path, or scan that folder. It also opens with Shift+F10. Nothing in it changes the disk.
- **File age at a glance.** A strip above the results shows how much of the space last changed this month, this year or more than three years ago.
- **Light and dark**, both designed ([docs/BRAND.md](BRAND.md)); the app remembers your theme, language and layout.
- **Multiple scan tabs.** Each open scan gets a `role="tab"` tab with keyboard switching (ArrowLeft/Right/Home/End, Delete/× closes); the web UI keeps up to 16 tabs for the session.
- **Folder tree** with per-directory totals, file counts and modification times.
- **Extensions** ranked by bytes and file count, with a file-type group filter (`group:Video files`, Image/Document/Archive/Audio groups and aliases).
- **File ages** in the summary strip and Ages panel use the same editable boundaries. The browser starts with 30 days, 1 year, 3 years and 5 years. The oldest interval is on the left.
- **Largest files** under any path, with `--min-size`, `--count` and `--limit`.
- **Compression ratio.** `compr` (percent saved) and `saved` (bytes saved) export columns derive from logical vs allocated size; the scan summary prints `N compressed / M sparse file(s): ... saved, P%`.
- **Detail columns.** In addition to the basic columns, exports accept md5, sha256, link, pathlen, created, compr, saved, acl (SDDL permissions), newest (date of the newest file below a folder), hardlinks, fileversion/filedesc, itemtype/cameramodel — 30 selectable columns, computed lazily per export with `-` on failure/over budget.
- **Duplicate detection** by size first, then content hash, so hashing is only paid for plausible candidates. `--by content|name|size|size+name|size+date|name-noext` picks the comparison (content hash, same basename anywhere, identical length, or one of the combined keys), `--folders` compares whole directories, `--keep newest|oldest|none` marks which copy to keep, and `--json` emits the group list with hardlink counts and reclaimable bytes for scripts.

### Search

- **Query language.** `find --query 'size:>1G ext~iso,ext~mkv mtime:<30d'` — `property:operator:value` clauses joined with AND (space) or OR (`,`), with parentheses and backslash escapes. Properties: `name, path, ext, size, alloc, files, dirs, mtime, age, owner, attrs, depth, kind, author, title, company, camera, software`, plus `group:` file-type filters and `content:` text predicates. See [The query language](#the-query-language).
- **Content search** reads bounded slices of candidate files and returns matching paths, never content. CLI: `find DIR --content TEXT [--ext LIST] [--regex]`; API: `/grep` (and `/content`). Formats: plain text/HTML, OOXML docx/xlsx/pptx, PDF streams, ZIP/ODS/EPUB/JAR entries and single-member gzip text; other archive formats are refused by name. No IFilter/COM dependency.
- **Metadata search.** `author`, `title`, `company`, `camera` and `software` are extracted from OOXML docProps, PDF Info and JPEG EXIF and are query properties (`author~anna`) and CLI shortcuts (`--author/--title/--company/--camera/--software`).
- **Search templates and search-settings files.** `find --save-template NAME --query EXPR`, `--template NAME`, `--list-templates`, `--delete-template NAME`, and `--search-settings FILE` (strict JSON: query/glob/search, kind, limit, paths; CLI flags win). Stored in `%LOCALAPPDATA%\Volundex\search-templates.json`.

### Live surfaces

- **`drives`** lists volumes with type, filesystem, label, capacity and free space; `--health` adds a per-disk S.M.A.R.T. failure-prediction verdict and prints `unknown` rather than guessing when the device will not answer.
- **`shares`** enumerates local SMB shares, or another host's with `--remote \\HOST`, using the current logon only — it never prompts and never writes. The saved UNC share list (`--saved/--add/--remove`) is a local JSON file in `%LOCALAPPDATA%\Volundex\shares.json`; adding/removing never touches the network.
- **`service`** is an in-binary Windows service host: `volundex service install [--token FILE] [--port N]` registers `Volundex` in the SCM (running `"<exe>" service run`, loopback HTTP with a token in the service Environment value; requires elevation), plus `uninstall`, `status` and `run`. Unelevated install/uninstall/run refuse with exit 2 and `status` is read-only.
- **`watch`** streams filesystem changes in batches (`--interval MS`); `--rescan` re-measures each batch's folders and prints the byte delta.

### Reporting

- **Ten export formats, all written in-process.** CSV, JSON, HTML, XML, XLSX (a real ZIP/OOXML workbook, no library), XLS, PDF (a real PDF 1.4 with xref, no library), SQLite, text and RTF — plus `.volundex` snapshots — from a live scan, the API or from a snapshot (`volundex export`). `export --format xlsx` supports named sheets (`--sheet NAME`, `--sheets A,B`) and `--append` splices a new sheet into an existing workbook; legacy XLS refuses true append by name.
- **Snapshots** (`.volundex`) — a compact, self-describing, order-independent record of one scan.
- **Older data.** The app uses `%LOCALAPPDATA%\Volundex` by default. It leaves settings, history, policies and snapshots under earlier names in place. The CLI can open a saved scan by path if its internal format is version 3 through 6. Keep the original file when moving a copy to the Volundex snapshots folder. The browser expects the `.volundex` extension.
- **Snapshot diff** — `volundex diff old.volundex new.volundex` reports size changes, additions, removals and replacements for files and folders, so "what changed since last week" is one command instead of a spreadsheet.
- **`du`, `top`, `find`, `dupes`** subcommands for the questions you would otherwise answer with a `for` loop in PowerShell.
- **USN incremental refresh** — `volundex refresh <snapshot>` applies the NTFS change journal to a stored tree instead of rescanning; see [USN incremental refresh](#usn-incremental-refresh).

### Operations

- **Scriptable CLI** with stable exit codes and machine-readable output on every analysis command.
- **HTTP API** — every view in the UI is backed by a documented JSON endpoint (see [HTTP API](#http-api)).
- **Prometheus metrics** at `/metrics`: scans retained, and per scan the files, logical bytes, completion flag, elapsed seconds, unreadable entries and files/s.
- **`--fail-over SIZE`** makes a scan exit `2` when the total exceeds a budget, so a scheduled task or monitoring agent can alert on volume growth without parsing output.
- **Scheduled tasks** via `schtasks` / `Register-ScheduledTask` — see [Scheduling](#scheduling).
- **Machine policy (administrator floor).** `HKLM\SOFTWARE\Policies\Volundex` (REG_SZ/REG_DWORD) and `%ProgramFiles%\Volundex\policy.json` set keys that user settings and `--settings` cannot weaken: engine, threads, priority, exclude, only-* filters, max-depth, eventlog, schedule-minutes and `allow-bind` (default false, so a non-loopback `serve` is refused with exit 2 until policy allows it and a token is present). `volundex settings show --json` reports every effective key and its source; see [docs/POLICY.md](POLICY.md). A Group Policy template with all 12 settings is in [deployment/policy](../deployment/policy).
- **Leveled diagnostics and a local audit trail.** `--log-level quiet|error|warn|info|debug` (default `warn`) controls a timestamped stderr diagnostic stream. `serve` writes one JSON line per mutating API action, auth failure, gate rejection and bind event to `%LOCALAPPDATA%\Volundex\audit.log` (8 MiB rotation, `audit.log.1`, `audit.log.2`, token always redacted); `--eventlog` mirrors events to the Windows Application log as source `Volundex`, Event ID 1002 (failed CLI scans use 1001). The trail is local and best-effort, not tamper-evident; see [docs/SECOPS.md](SECOPS.md).
- **Byte-reproducible builds.** The release exe links with `-Wl,--no-insert-timestamp` (clang) / `/Brepro` (MSVC): two clean builds give identical SHA-256 and PE `TimeDateStamp` 0 (`tools/repro_build.py`, [docs/REPRODUCIBLE-BUILDS.md](REPRODUCIBLE-BUILDS.md)). The installers are not bit-reproducible yet.
- **No redistributables.** `volundex.exe` works on its own; the installers add the small `VolundexApp.exe` that opens it without a console window. No DLLs to ship, no Visual C++ runtime to deploy — and no registry writes when run portably, except the two optional context-menu keys created by the explicit `--register-context-menu` and the optional service registration created by `volundex service install`.
- **Built-in Windows service host (optional).** `volundex service install|uninstall|status|run` registers and runs the service `Volundex` through the Windows SCM; NSSM remains a supported external alternative. Install/uninstall and the SCM start/stop path require an elevated shell.
- **Interface languages.** The web UI has a language selector (`#lang-select`): English plus Dutch, German, French and Spanish chrome translations (string table parity across en/nl/de/fr/es enforced by the `web/i18n-table` selftest; the Help pages are translated too, server-generated strings remain English).
- **Explorer context menu, optional.** `volundex --register-context-menu` adds an "Analyse with Volundex" entry to the right-click menu of every folder. It writes two keys under `HKCU\Software\Classes`, needs no administrator rights, opens the clicked folder in the app (or prints a summary in a console when only `volundex.exe` is there), and no shell-extension DLL is loaded into Explorer (`--machine` writes the HKLM form for all users and needs an elevated shell). `--print-only` prints the keys instead of writing them; `--unregister-context-menu` removes them again.

---

## How it compares

Feature availability reflects each vendor's public documentation at the time of writing and changes between versions; check the vendor's current docs before making a purchasing decision. Pricing is list price, not reseller or volume pricing.

| | **Volundex** | TreeSize Free | TreeSize Professional | WinDirStat | WizTree |
|---|---|---|---|---|---|
| **Open source** | Yes (Apache-2.0) | No | No | Yes (GPL-3.0) | No |
| **Price for a business** | Free | Not allowed | From €41 per user per year | Free | From $100 per year (up to 5 staff) |
| **Raw MFT scan** | Yes | Yes | Yes | Yes | Yes |
| **Chart** | Rings, treemaps, pie | Treemap | Pie, bars, treemap | Treemap | Treemap |
| **Duplicate finder** | By content or name | No | By content or name | By content | By name, size and date |
| **Compare two scans** | Yes | No | Yes | Not mentioned | Not mentioned |
| **Delete or clean up** | No, by design | Not checked | Yes | Yes | Yes |
| **SharePoint, S3, Azure, Google Drive** | No | No | Yes | Not mentioned | Not mentioned |
| **Command line** | Yes | No | Yes | Yes | Export only |
| **HTTP API and Prometheus metrics** | Yes | No | No | Not mentioned | Not mentioned |
| **Group Policy template** | Yes | Not mentioned | Yes | Not mentioned | Not mentioned |
| **Linux** | Yes (Ubuntu, Debian) | No | No | Not mentioned | Yes, a separate app |

"Not mentioned" means the vendor's pages, read on 20 December 2026, say nothing about it.

Middle time of three runs, one computer with a fast NVMe drive, metadata in the cache. As administrator on
21 December 2026, the other two on 20 December:

| | **Volundex** | WizTree 4.35 | WinDirStat 2.9.3 | TreeSize 9.9.1 |
|---|---|---|---|---|
| **All of `C:` as administrator** | **2.8 s** | 4.7 s | 5.8 s | 44.4 s |
| **All of `C:` without administrator rights** | **15.0 s** | 16.3 s | 26.0 s | 41.9 s |
| **`C:\Windows` without administrator rights** | **2.6 s** | 2.9 s | 4.1 s | 10.1 s |

Volundex was the fastest of the four here: as administrator it needed 41% less time than WizTree, without administrator
rights 8 to 11% less. Another computer can give another order; how this was measured is in [docs/COMPARISON.md](COMPARISON.md#speed-measured).

> **Volundex is an independent implementation.** It is not affiliated with, endorsed by, or derived from JAM Software GmbH, the WinDirStat authors, or WizTree. No code, assets, icons or strings from those products are present in this repository or in the binary. See [NOTICE](../NOTICE).

A longer, per-feature discussion — including the things Volundex does **not** do — is in [docs/COMPARISON.md](COMPARISON.md).

---

## Install

### Portable zip

1. Download `volundex-1.0.0-win-x64.zip` from [Releases](https://github.com/ZoeyDevOps/volundex/releases).
2. Extract it anywhere — a USB stick works.
3. Run `volundex.exe --version`.

Nothing is installed and no registry keys are written by a normal run — registry writes are limited to the explicit opt-in commands (`--register-context-menu`, `volundex service install`, `--register-source`). Scans write only the files you ask for with `--json`, `--csv`, `--html`, `--snapshot` or `--out` — **plus local state you did not ask for**: every `scan` (CLI or API) appends a row to `%LOCALAPPDATA%\Volundex\history.tsv` so `volundex history` can show growth over time, and `serve` appends a JSON line per audited API action to `%LOCALAPPDATA%\Volundex\audit.log` (with rotation). `shares --add/--remove` edits `shares.json`, `find --save-template` edits `search-templates.json`, `schedule` writes `tasks\*.json`, and `service install` writes the service key + `Environment` value; delete those files/keys too if you want the machine gone without a trace; `--no-history` skips the history write.

### Manual install (winget-style layout)

There is no published winget manifest yet. `scripts\install.ps1` performs the same steps a winget package would, without administrator rights:

```powershell
.\scripts\install.ps1
```

It copies `build\volundex.exe` to `%LOCALAPPDATA%\Programs\Volundex\`, appends that directory to your **user** `PATH` if it is missing, and registers an entry under `HKCU\Software\Microsoft\Windows\CurrentVersion\Uninstall\Volundex` so the app appears in **Settings → Apps** with a working uninstall command. `.\scripts\install.ps1 -Uninstall` reverses all three.

### PATH

If you prefer to manage `PATH` yourself, add the directory containing `volundex.exe` to the user environment variable and open a new terminal:

```powershell
[Environment]::SetEnvironmentVariable(
  'Path',
  [Environment]::GetEnvironmentVariable('Path', 'User') + ';C:\Tools\Volundex',
  'User')
```

Then `volundex scan C:\` works from any shell. Avoid `setx` for this: it truncates values at 1024 characters.

### Elevation

The MFT engine needs a handle on `\\.\C:` opened for read access, which Windows grants only to an elevated process. Volundex never tries to elevate itself — it *uses* administrator rights if the process already has them and silently falls back to the walker otherwise. To get the fast engine deliberately:

```powershell
.\scripts\run-elevated.ps1 serve --port 8787 --open
```

This is a `Start-Process -Verb RunAs` relaunch, so you get the usual UAC consent prompt. Volundex never elevates itself: that prompt is the only way the UI path obtains elevation; `volundex service install`, `--register-context-menu --machine`, `--register-source` and `--vss-create` require an already-elevated shell and refuse with exit 2 otherwise, and `volundex schedule` registers a per-user task without elevation.

---

## CLI reference

```
volundex scan <path>... [--targets T]... [--targets-file FILE] [--paths-file FILE] [--engine auto|mft|walk]
                   [--threads N] [--priority idle|lowest|normal|above|highest] [--vhd]
                   [--exclude PATTERN]... [--exclude-query EXPR] [--only-ext LIST] [--only-newer AGE]
                   [--only-owner GLOB] [--only-archive-bit] [--only-created AGE]
                   [--vss-create] [--vss-keep]
                   [--follow-reparse] [--include-meta]
                   [--json OUT] [--csv OUT] [--html OUT] [--pdf OUT] [--xlsx OUT] [--xml OUT]
                   [--snapshot OUT] [--usn] [--no-history] [--quiet] [--fail-over SIZE]
                   [--log-level LEVEL] [--eventlog] [--read-only] [--restricted-mode]
                   [--print-only] [--pause]
volundex du <path> [--depth N] [--top N] [--human] [--json [FILE]]
volundex top <path> [--count N] [--min-size SIZE] [--limit N] [--json [FILE]]
volundex find <path>... (--name GLOB | --search TEXT | --query EXPR)
                   [--template NAME | --save-template NAME --query EXPR | --list-templates | --delete-template NAME]
                   [--search-settings FILE]
                   [--author TEXT] [--title TEXT] [--company TEXT] [--camera TEXT] [--software TEXT]
                   [--content TEXT [--ext LIST] [--regex]]
                   [--min-size SIZE] [--older-than DAYS] [--kind files|folders|both] [--limit N] [--json [FILE]]
volundex dupes <path> [--by content|name|size|size+name|size+date|name-noext] [--keep newest|oldest|none]
                    [--min-size SIZE] [--limit N] [--only-ext LIST] [--exclude PATTERN]
                    [--folders] [--no-verify] [--max-dirs N] [--json [FILE]]
volundex unique <path> [--hash-budget-mb N] [--hash-cap N] [--json [FILE]]
volundex snapshot <path> --out FILE.volundex
volundex diff <old.volundex> <new.volundex> [--top N]
volundex compare <a> <b> [--limit N] [--min-delta S] [--json [FILE]]
volundex refresh <snapshot.volundex>
volundex export <snapshot.volundex> --format csv|json|html|pdf|xlsx|xls|xml|sqlite|text|rtf --out FILE
                   [--columns name,size,owner,...] [--depth N] [--min-size SIZE]
                   [--elements all|folders|files] [--no-headers] [--view V] [--compare OLD.volundex]
                   [--sheet NAME] [--sheets A,B] [--append] [--outline]
volundex zip <snap> --out FILE.zip
volundex chart <snap> --out FILE.bmp|FILE.png [--size WxH]
volundex print <snap> [--format F --out FILE] [--columns ...] [--chart] [--landscape] [--header] [--points]
volundex serve [--port 8787] [--bind 127.0.0.1] [--open | --no-open] [--browser] [--token TOKEN] [--no-token]
volundex schedule --path P [--time 02:00] [--weekly --day SUN] [--name "..."]
                [--snapshot f.volundex] [--export FORMAT --out FILE | --export-dir DIR [--keep N] [--date-names]]
                [--every MINUTES] [--run-now] [--list] [--remove] [--enable] [--disable] [--run]
                [--export-task FILE] [--import-task FILE] [--plan FILE] [--apply]
volundex history <path> [--limit N] [--svg FILE] [--html FILE]
volundex drives [--health] [--json [FILE]]
volundex shares [--remote \\HOST] [--saved] [--add \\host\share [--name LABEL]] [--remove N|UNC] [--json [FILE]]
volundex service install [--token FILE] [--port N] | uninstall | status | run
volundex watch <path> [--interval MS] [--rescan] [--count N]
volundex bench <path> [--repeat N]
volundex selftest
volundex doctor
volundex --version | --help
volundex --register-context-menu | --unregister-context-menu [--machine] [--print-only]
```

`<path>` is a directory, a volume root (`C:\`), or several of them at once (multi-path scans build one combined tree). Sizes accept a bare byte count or a binary suffix — `100`, `10K`, `10M`, `10G` — where `1K` is 1024 bytes.

Option values are validated before dispatch: an unparsable size or integer, a missing value (exit `2` `<flag> needs a value`), an integer beyond 32-bit range (exit `2` `<flag> is out of range`), or an out-of-set enum such as `--keep bogus`, exits `2` naming the option (`--min-size`, `--threads`, `--limit`, `--keep`, ...). `top --limit` is an alias for `--count`; `top` and `du` accept `--json [FILE]` (the JSON report, printed to stdout when no file is given) and refuse `--csv`/`--html` with exit `2`. `diff` needs two snapshot operands (exit `2` otherwise), `scan --json` needs an explicit output path (exit `2` otherwise; it never borrows `export.out`), and `-h`/`--help` print help with exit `0`. An unknown command is reported by name before any path check.

### Commands

| Command | What it does |
|---|---|
| `scan` | Scan one or more paths into one combined tree. Optionally write any combination of JSON, CSV, HTML, PDF, XLSX, XML and snapshot in the same pass, so one traversal serves every output. |
| `du` | `du`-style report of the largest subdirectories under a path. |
| `top` | The largest individual files under a path. |
| `find` | Find files by name glob **or** a query expression (`--query 'size:>1G ext~iso,ext~mkv mtime:<30d'`) — see [The query language](#the-query-language). |
| `drives` | List volumes with capacity, free space and filesystem; `--health` adds a S.M.A.R.T. verdict per disk (`unknown` when the device will not answer). `--json` prints the same list as JSON. |
| `shares` | Enumerate local shares, or `--remote \\host` for another machine, using the current credentials only; `--saved/--add/--remove` edit the local saved UNC list in `%LOCALAPPDATA%\Volundex\shares.json` without touching the network. `--json` prints the list as pure JSON on stdout (no banner); `--json FILE` writes it to FILE. |
| `service` | In-binary Windows service host: `install [--token FILE] [--port N]` registers `Volundex` running `<exe> service run` (loopback HTTP with a token; elevation required), `uninstall`, `status`, `run`. `status` is readable by all. |
| `watch` | Watch a folder with `ReadDirectoryChangesW`, printing batched changes; `--rescan` re-measures changed folders and prints the byte delta; `--count N` stops after N batches. |
| `dupes` | Find duplicate files by content hash or another key (`--by content\|name\|size\|size+name\|size+date\|name-noext`); `--keep newest\|oldest\|none` marks which copy to retain; reports wasted bytes per group. |
| `snapshot` | Scan a path and write a `.volundex` snapshot. `--usn` additionally records an NTFS change-journal checkpoint when the process is elevated and the target is a volume root. |
| `diff` | Compare two snapshots and report changes to files and folders at all depths. |
| `refresh` | Apply the NTFS change journal to a volume snapshot that carries a checkpoint, updating it in place instead of rescanning. |
| `profile` | `init` writes a commented scan configuration, `check` validates one without scanning; `scan --profile file` applies it, with explicit flags winning. |
| `serve` | Start the web UI and JSON API. `--open` also opens a window; `--app` opens the window and ends with it (what `VolundexApp.exe` runs), and `--start FOLDER` scans that folder right away. |
| `export` | Re-render a snapshot as CSV, JSON, HTML, PDF, XLSX, XLS, XML, SQLite, text or RTF without rescanning. |
| `bench` | Repeat a scan and print measured files/s — the source of the numbers in [Performance](#performance). |
| `selftest` | Run the built-in test suite — **1428 checks, all passing** (1428 PASS / 0 FAIL, exit 0, run 2026-12-22 on `build-cli/volundex.exe`, `build2/volundex.exe` and the dist payload) — and exit non-zero on failure. |
| `doctor` | Print a security and deployment self-report: build, elevation, shell-integration state, data directory, network surface, integrity commands. |

### `scan` flags

| Flag | Meaning |
|---|---|
| `--engine auto\|mft\|walk` | `auto` (default) uses the MFT when the process is elevated and the target is an NTFS volume root, otherwise the walker. `mft` fails with an error rather than silently degrading, and accepts only a volume root such as `C:\`. `walk` forces the unprivileged path. |
| `--targets T` | Additional scan target: a path, a top-level wildcard such as `D:\Projects\*` (directories only, sorted), or `all-fixed` for every fixed local drive. Repeatable. |
| `--targets-file FILE` | Paths from a text file, one per line. `#`-comment lines and blank lines are ignored; UTF-8 and UTF-16 BOMs are tolerated. |
| `--priority P` | Scan-thread priority: `idle`, `lowest`, `normal`, `above` or `highest`. |
| `--threads N` | Walker threads. `0` and the default mean all cores; the effective worker count is clamped to 64, and the scan/`--paths-file` header reports the effective count. |
| `--json OUT` | Write the tree as JSON. `OUT` is required: a bare `--json` exits `2` (`the json export needs an output path`) and never reuses a settings `export.out` destination. |
| `--csv OUT` | Write a flat CSV, one row per node (folders and files). |
| `--html OUT` | Write a self-contained HTML report: totals, top-level share bars, largest files, extension breakdown. No external assets. |
| `--pdf OUT` / `--xlsx OUT` / `--xml OUT` | Write the report in PDF, XLSX or XML in the same pass. |
| `--snapshot OUT` | Write a `.volundex` snapshot. With `--usn`, an elevated whole-volume scan records an NTFS change-journal checkpoint in the snapshot (since format v4). |
| `--usn` | Ask for the checkpoint described above; unelevated or subtree scans still succeed and simply write no checkpoint. |
| `--exclude PATTERN` | Skip entries matching the pattern; repeatable. The subtree is pruned before it is walked. |
| `--only-ext LIST` | Keep only files with these extensions (e.g. `jpg,png`). |
| `--only-newer AGE` | Keep only files modified within `AGE` (`30d`, `6w`, `1y`). |
| `--only-owner GLOB` | Keep only files whose owner matches the glob (e.g. `DOMAIN\user`). |
| `--only-archive-bit` | Keep only files with the NTFS archive bit set (backup-style sizing). |
| `--follow-reparse` | Descend into junctions and symlinks, with cycle detection. Off by default. |
| `--include-meta` | Include NTFS metafiles (`$MFT`, `$LogFile`, …). Off by default. |
| `--vss-create` / `--vss-keep` | Create a VSS snapshot of the target's volume and scan that; `--vss-keep` keeps it and prints its id and the command that deletes it. Not with `--follow-reparse` or `--paths-file`. Requires elevation (exit 2 unelevated). |
| `--no-history` | Do not append this scan to `%LOCALAPPDATA%\Volundex\history.tsv`. `VOLUNDEX_NO_HISTORY=1` has the same effect and also suppresses the "History first run recorded" line. |
| `--log-level LEVEL` | Stderr diagnostics: `quiet`, `error`, `warn` (default), `info` or `debug`; the settings file `log-level` is the same setting and the flag wins. |
| `--eventlog` | Also write audit/serve/scan failures to the Windows Application log (Event ID 1001 for a failed scan, 1002 for audit/serve events). |
| `--paths-file FILE` | Scan each path in a text file as its own tree (one summary per path; `--json` verdicts; exit 1 if any path is refused). |
| `--vhd` | Scan a VHD/VHDX disk image file directly (no mount, no elevation). A damaged image fails with a reason instead of giving a partial result. |
| `--quiet` | Suppress the progress line; errors still go to stderr. |
| `--fail-over SIZE` | Exit with status `2` if the scanned total exceeds `SIZE`. Intended for scheduled-task and monitoring alerts. |
| `--print-only` | Print the exact command line a scan would run and exit without scanning — no disk is touched. This is what the Explorer menu entry runs. |
| `--pause` | Wait for a key before exiting, when a console is attached (the Explorer menu passes this when `VolundexApp.exe` is not installed, so its window stays readable). |
| `--read-only` | Reporting only: refuse settings/schedule/context-menu/event-log/excludes/template edits and history appends; scans and explicit report outputs still run. |
| `--restricted-mode` | Hide admin features for non-admins (or set `VOLUNDEX_RESTRICTED=1`): refuses schedule create/remove, context-menu, `--register-source`, settings import/reset/init, exclude edits, template edits and history appends with exit 2; scans and reports still run. |

### Other flags

| Command | Flag | Meaning |
|---|---|---|
| `du` | `--depth N` | How deep to descend in the report. |
| `du` | `--top N` | Show only the N largest directories. |
| `du` | `--human` | Human-readable sizes (`1.4 GB`) instead of bytes. |
| `top` | `--count N` | Number of files to list. |
| `top` | `--limit N` | Alias for `--count`. |
| `top` | `--min-size SIZE` | Ignore files smaller than this. |
| `top` / `du` | `--json [FILE]` | Write the report as JSON (`{"product":"Volundex","version":"1.0.0","rows":[…]}`); a bare `--json` prints it on stdout. `--csv`/`--html` are refused with exit 2. |
| `find` | `--name GLOB` | Name pattern, e.g. `*.iso`. `find` requires one of `--name`/`--search`/`--query` (or metadata/`--content` shortcuts). |
| `find` | `--query EXPR` | Query expression — see [The query language](#the-query-language). |
| `find` | `--template NAME` / `--save-template NAME` / `--list-templates` / `--delete-template NAME` | Replay, save (with `--query`), list (`--json [FILE]`) or delete saved search templates in `%LOCALAPPDATA%\Volundex\search-templates.json`; `--read-only`/restricted refuse edits. |
| `find` | `--search-settings FILE` | Load a strict-JSON search-settings file (query/glob/search, kind, limit, paths); CLI flags win. |
| `find` | `--author/--title/--company/--camera/--software TEXT` | Metadata filters, ANDed with the other filters. |
| `find` | `--content TEXT [--ext LIST] [--regex]` | Bounded content search in text/HTML, OOXML, PDF, ZIP/ODS/EPUB/JAR and gzip. |
| `find` | `--min-size SIZE` | Ignore files smaller than this. |
| `find` | `--older-than DAYS` | Only files whose mtime is older than `DAYS`. |
| `find` | `--kind file\|dir` | Restrict the result to files or directories (`--kind files\|folders\|both` also accepted). |
| `find` | `--limit N` | Stop after N matches. |
| `dupes` | `--by content\|name\|size` | Comparison method: content hash (default), same basename anywhere, or identical length only. |
| `dupes` | `--keep newest\|oldest\|none` | Mark which copy each group keeps (`newest` is the default); `none` marks no copy. Any other value exits 2 naming `--keep`. |
| `dupes` | `--min-size SIZE` | Only consider files at least this large (default `1M`). |
| `dupes` | `--only-ext LIST` / `--exclude PATTERN` | Narrow the search to an extension list, or drop subtrees matching the glob. |
| `dupes` | `--limit N` | Cap the number of groups reported. |
| `dupes` | `--json [FILE]` | Group list for scripts: path, size, keep flag, hardlink count, reclaimable bytes. |
| `diff` | `--top N` | Report the N largest changes, up to 200,000 entries. |
| `serve` | `--port 0` | TCP port. `0` (the default) lets the OS pick a free port and prints it, so concurrent per-user instances coexist. |
| `serve` | `--bind 127.0.0.1` | Bind address. Set `--token` before binding anywhere other than loopback. |
| `serve` | `--open` | Open the UI at the bound address — in an app window by default, or the default browser with `--browser`. |
| `serve` | `--token «redacted-secret» | Require `Authorization: Bearer TOKEN` on every request. |
| `serve` | `--no-token` | Disable the auto-generated token: any local process could then call the API. Not recommended. |
| `export` | `--format csv\|json\|html\|pdf\|xlsx\|xls\|xml\|sqlite\|text\|rtf` | Output format. |
| `export` | `--out FILE` | Output file. |
| `export` | `--columns name,size,owner` | Column selection; canonical order is applied. |
| `export` | `--depth N` / `--min-size SIZE` | Limit export depth, or skip elements below a size. `--min-size` is honoured and validated (exit 2 naming the option on a bad size); the historical `--min_size` spelling is still accepted and `--min-size` wins if both appear. |
| `export` | `--elements all\|folders\|files` | Which elements to include. |
| `export` | `--no-headers` | Omit the header row. |
| `drives` / `shares` | `--json [FILE]` | Print the list as pure JSON (no banner), optionally to a file. |
| `drives` | `--health` | Add per-volume disk health: geometry, bus type, S.M.A.R.T. failure prediction; `unknown` when the device will not answer. |
| `shares` | `--remote \\HOST` | Another machine's shares, with the current logon; never prompts, never writes. |
| `shares` | `--saved` / `--add \\host\share [--name LABEL]` / `--remove N\|UNC` | View/add/remove entries in the saved UNC share list (`%LOCALAPPDATA%\Volundex\shares.json`); no network call. |
| `service` | `install [--token FILE] [--port N]` / `uninstall` / `status` / `run` | Register/remove/query the Windows service `Volundex`; `run` is the SCM entry point only. Install/uninstall need elevation. |
| `watch` | `--interval MS` | Batch window (default 500 ms). |
| `watch` | `--rescan` | Re-measure changed folders and print the delta in bytes. |
| `watch` | `--count N` | Stop after N batches (for automation). |
| `bench` | `--repeat N` | Use a positive integer. The fastest run supplies both rates and counts. Each sample records unreadable entries and depth stops. |

### Exit status

`0` on success and non-zero on failure. `--fail-over` returns `2` when the scan itself succeeded but the total exceeded the budget — a distinct outcome from a failed scan, which is what makes the flag usable from Task Scheduler and from monitoring checks. `selftest` exits non-zero if any parser case fails. Usage and validation errors exit `1` or `2` (an unknown command exits `1` naming it; invalid option values, `diff` with fewer than two operands and `scan --json` without a path exit `2`); `-h`/`--help` print help and exit `0`.

Windows scan diagnostics use `totals.denied_opens` in `scan --json FILE`, `denied_opens` on each paths-file result and in API scan progress, and `volundex_scan_denied_opens` in Prometheus. This counts directory opens refused with Windows error 5. It is a subset of read errors. A denied root fails. An unreadable child leaves the rest of the report usable and produces a warning on stderr even with `--quiet`. Saved snapshot formats do not preserve a separate denial count.

### Examples

```powershell
# Where did the space go?
volundex du C:\ --depth 2 --top 15 --human

# What are the ten biggest files on D:?
volundex top D:\ --count 10 --min-size 100M --human

# Find stale installers, then export the whole scan for a colleague
volundex find C:\Users --name *.msi --older-than 365
volundex scan C:\ --html report.html --snapshot baseline.volundex

# Alert if the profile exceeds 200 GB
volundex scan C:\Users --quiet --fail-over 200G
```

---

### The query language

`find --query 'EXPR'` (and `GET /api/v1/scans/{id}/find?q=EXPR`) evaluate a boolean expression against each node. Clauses are `property:operator:value`, joined by AND (a space) or OR (`,`), with parentheses for grouping and `\` for escapes. Everything below was read off the binary's own error messages and the query cases in `volundex selftest` (1428 checks, 2026-12-22).

| Property | Type | Accepted operators and values |
|---|---|---|
| `name`, `path`, `ext`, `owner`, `author`, `title`, `company`, `camera`, `software` | text | `=`, `!=`, `contains`, `starts`, `ends`, `regex`, `~` (alias of `contains`) |
| `size`, `alloc`, `files`, `dirs`, `depth` | number | `=`, `!=`, `<`, `<=`, `>`, `>=`; values take `K/M/G/T` suffixes |
| `mtime` | duration | `<`, `>`; digits followed by `d`, `w`, `m` or `y` (e.g. `30d`) |
| `age` | duration | `<`, `>`; digits followed by `d`, `w`, `m` or `y` |
| `kind` | enum | `=` / `!=` with `file` or `dir` |
| `attrs` | flag set | `=` / `!=` against attribute names |
| `group` | enum | file-type group: `Video files`, `Image files`, `Document files`, `Archive files`, `Audio files` (short aliases and `!=` accepted) |
| `content` | text | `contains`/`~` over the first 64 KiB with per-sweep budgets |

Example: `volundex find D:\ --query '(size:>1G, path:contains:backup) kind:=file' --limit 50`.

---

## HTTP API

`volundex serve` exposes the same data the UI uses. Requests and responses are JSON over HTTP/1.1; the server binds to loopback by default and sends no telemetry.

| Method | Path | Purpose |
|---|---|---|
| `GET` | `/` | The single-page UI. |
| `GET` | `/app.js` | UI script, served from the in-memory asset table. |
| `GET` | `/styles.css` | UI stylesheet, served from the in-memory asset table. |
| `GET` | `/api/v1/meta` | Version, capabilities, active engine, scan count. |
| `GET` | `/api/v1/scans` | List scans (running and finished). |
| `POST` | `/api/v1/scans` | Start a scan; returns its id. Known fields are type-checked: `excludes` and `only_ext` must be JSON arrays of strings, `exclude_query` a string, and `engine` one of `auto\|mft\|walk`; a wrong type or unknown engine is `400` (never a silently dropped filter), and an absent key keeps its default. |
| `GET` | `/api/v1/scans/{id}` | Status and totals for one scan. |
| `DELETE` | `/api/v1/scans/{id}` | Stop a running scan and drop its tree (`200 {"cancelled":true}`). An unknown id is `404 {"error":"no such scan"}`; a running scan is removed from the registry immediately after cancellation is signalled (a following `GET` is `404`) while the worker unwinds, and a finished scan is removed too (`GET` then `404`). |
| `GET` | `/api/v1/scans/{id}/live` | What a running scan has found so far: the 200 largest entries below the root, each with its 12 largest folders. `children` is empty while the MFT is read, with include-only filters, and after the scan. |
| `POST` | `/api/v1/scans/{id}/reveal` | Show one item of a finished scan in Windows Explorer; body `{"path": …}`. Only in the app window (`serve --app`), otherwise `403`; `404` for a path outside the scan, `410` when it no longer exists. |
| `GET` | `/api/v1/scans/{id}/children/{node}` | One page of a node's children, for lazy tree expansion. `{node}` must be a non-negative base-10 integer ≤ 4294967295 (else `400 node id must be a non-negative integer`); an id outside the tree is `404 no such node`. |
| `GET` | `/api/v1/scans/{id}/tree` | The tree, to a requested depth, with the 64 largest children per folder and in `more` the number left out; `?node=` follows the same strict node-id rule as `children/{node}`. |
| `GET` | `/api/v1/scans/{id}/search` | Search names under a scan (`q=` glob). |
| `GET` | `/api/v1/scans/{id}/find` | Query-language search under a scan (`q=` expression, same syntax as `find --query`). |
| `GET` | `/api/v1/scans/{id}/grep` | Bounded content search: `q=` is matched inside candidate files and the response carries matching paths and sizes, never the file content. |
| `GET` | `/api/v1/scans/{id}/top` | Largest files. |
| `GET` | `/api/v1/scans/{id}/extensions` | Bytes and file counts grouped by extension. |
| `GET` | `/api/v1/scans/{id}/ages` | Age buckets. `?bounds=` takes comma-separated day cuts: any empty token (trailing/double comma) falls back to the six default buckets, and more than 50 cuts is `400 bounds accepts at most 50 cuts`. |
| `GET` | `/api/v1/scans/{id}/dupes` | Duplicate groups. |
| `GET` | `/api/v1/scans/{id}/history` | The scan-history series for this scan's root. |
| `GET` | `/api/v1/scans/{id}/export?format=csv\|json\|html` | Download an export. |
| `POST` | `/api/v1/scans/{id}/snapshot` | Write a `.volundex` snapshot of a finished scan. Names are confined to the snapshot directory; a raw name containing control characters, `<`, `>`, `?`, `*`, a double quote or a vertical bar, or over 222 UTF-8 bytes, is `400` (`snapshot name contains a character Windows does not allow` / `snapshot name is too long`). |
| `GET` | `/api/v1/snapshots` | Snapshots found in `%LOCALAPPDATA%\Volundex\snapshots`. |
| `POST` | `/api/v1/diff` | Diff two snapshots. The body is `{"a_path": …, "b_path": …}` and both files must live inside the snapshot directory. |
| `GET` | `/api/v1/history?limit=N` | Read-only scan history from `<data_dir>\history.tsv` (default `%LOCALAPPDATA%\Volundex`), most recent first. Each `entries` item is `{"ts": <unix seconds>, "time": "<ISO-8601 UTC>", "path": "<root>", "bytes": <logical size>, "allocated": <bytes on disk>, "files": <count>, "folders": <count>}`. `limit` defaults to 100 and is clamped to 1..500; a missing or malformed file returns `200 {"entries":[]}` (malformed lines are skipped). |
| `GET` | `/api/v1/schedules` | Read-only list of saved task plans from `<data_dir>\tasks\*.json`, sorted by name. Each `schedules` item is `{"name", "path", "time", "weekly", "day", "every", "every_minutes", "snapshot", "exports", "export_dir", "export_out", "keep", "compare", "title", "separator", "columns", "depth", "min_size", "elements", "nogui", "date_names", "plan_file"}` (`every` and `every_minutes` are the same repeat interval). Malformed plan files are skipped and a missing `tasks` directory returns `200 {"schedules":[]}`; the route never calls `schtasks` or writes anything — edit schedules with `volundex schedule …`. |
| `POST` | `/api/v1/session` | Sign a browser in: send the token in the `Authorization` header and get the `HttpOnly` cookie back (`204`). |
| `GET` | `/api/v1/archive?path=…` | Inspect a ZIP archive under a scanned root: entry tree, counts, compressed/total sizes, ratio. |
| `GET` | `/api/v1/archive/entry?path=…&name=…` | Read one entry out of an inspected archive. |
| `GET` | `/metrics` | Prometheus text exposition format — eight gauge families: `volundex_scans`, `volundex_scan_files`, `volundex_scan_bytes`, `volundex_scan_done`, `volundex_scan_duration_seconds`, `volundex_scan_errors`, `volundex_scan_denied_opens`, `volundex_scan_files_per_second`. |
| `GET` | `/healthz` | Liveness probe; `200` when the process is serving. |

Path-like values containing an embedded NUL byte are refused `400` (`path contains a NUL byte`; a snapshot name returns the plain-file-name rule) for scan `path`/`snapshot`, diff `a_path`/`b_path` and archive `?path=`, so Win32 never truncates and aliases a different file. Numeric query parameters that go through `Request::qi` (e.g. `?limit=`) use the route's default when the value is not a complete base-10 integer, so `?limit=abc` behaves like an omitted limit.

```bash
# GET
curl -s http://127.0.0.1:8787/api/v1/scans

# POST
curl -s -X POST http://127.0.0.1:8787/api/v1/scans \
     -H 'Content-Type: application/json' \
     -d '{"path":"C:\\Users","engine":"auto"}'

# DELETE
curl -s -X DELETE http://127.0.0.1:8787/api/v1/scans/1
```

When a token is configured, send `-H "Authorization: Bearer $TOKEN"` on every request. The app launcher uses a one-time key. The server redirects to `/` after sign-in. The sign-in link that `volundex serve` prints in a terminal works once, for ten minutes. After that, open the address and enter the access token. Neither the link nor the token is printed when the output goes to a file. Use `--token-file FILE` to choose your own token without putting it on the command line. A valid `GET /?token=TOKEN` sets the `HttpOnly`, `SameSite=Strict` cookie `volundex_token_<port>`. API requests accept that exact cookie name or the legacy `volundex_token`. Other ports and lookalike names are ignored. The API has no TLS. Keep the default loopback bind, or tunnel it if you need remote access.

---

## Snapshots

A `.volundex` file is a compact, self-describing record of one scan: a 36-byte header (`DNDRSNAP` magic, format version, flags, node count, name-character count, root label), then a 48-byte record per node — parent index, name offset and length, flags, hard-link count, logical size, allocated size, dates of change and creation — then the UTF-16LE name blob, and the details only some nodes have: read errors, named streams, compression and hard links. Counts, depth and sibling links are not stored; they are rebuilt on load. A snapshot carries no file data at all, so one of a 4 TB volume is tens of megabytes, not terabytes.

The current format is **version 5**. Version 4 added a 20-byte USN refresh checkpoint — journal id, highest USN already reflected, volume serial — to the version-3 payload; version 5 adds a provenance block before the checkpoint (`refused_entries`, a depth-capped flag, and the warning strings) so `export` after a snapshot round trip still reports refusals and warnings. Older files keep working only where they can be verified: **versions 3, 4 and 5 load** (all carry the CRC-32 trailer, and because the CRC covers the header including the version field, a relabelled file fails the checksum rather than parsing with the wrong layout — `snapshot/legacy-v3`, `snapshot/legacy-v3-corrupt`). **Versions 1 and 2 are refused**: they predate the checksum, so a genuine one cannot be told from a v3 file with the version byte flipped down, which would parse with the wrong layout and silently export zeroed aggregates (`snapshot/downgrade-v2-refused`). Readers reject a snapshot whose major format version is newer than they understand, with an explicit error rather than a partial parse. A scan writes a non-zero checkpoint only when `--usn` is given, the process is elevated and the target is a whole volume; otherwise the checkpoint is all zeros and the snapshot loads with "no checkpoint".

### USN incremental refresh

`volundex refresh <snapshot.volundex>` is Volundex's answer to "rescan the whole volume, again". It reads the NTFS change journal (`$UsnJrnl:$J`), applies the records the stored checkpoint has not yet seen — creates, deletes, renames, data changes — to the stored tree in place, and advances the checkpoint, so a refresh reads only the journal tail instead of every directory on the disk. Where a checkpoint applies, a refresh can be faster than any full rescan; where it does not, the command says so and exits with instructions.

The honest state of this feature, stated rather than smoothed over:

- **The elevated path is not yet verified end-to-end.** Every claim here was exercised unelevated: `--usn` on an unelevated whole-volume scan correctly writes a snapshot with no checkpoint and warns that the journal could not be read; `refresh` on a checkpointless snapshot correctly refuses (exit 2) and prints the exact command that would produce one. The full round trip — elevated `scan C:\ --engine mft --usn --snapshot`, then `refresh`, then a diff that reconciles — has not been run on a live volume in this pass.
- **Checkpoint requires elevation plus a volume root.** The journal is per-volume and reports changes anywhere on the disk, so a subtree snapshot would receive records it cannot place; `refresh` refuses snapshots whose root is not a whole volume.
- **Falls back loudly, not silently.** If the checkpoint's journal id or volume serial no longer matches the live journal, or the journal could not be read, `refresh` says what happened instead of quietly returning a stale tree.

The diff matches siblings by name at every depth, preferring exact spellings and then ignoring case on Windows. The largest changes come first. The list includes both files and their containing folders, so adding the rows would count some bytes twice. Use the total above the list for the overall change. A weekly comparison can use the following commands.

```powershell
volundex snapshot C:\ --out monday.volundex
# ... a week later ...
volundex snapshot C:\ --out next-monday.volundex
volundex diff monday.volundex next-monday.volundex --top 20
```

Exports are generated from the snapshot, so an archived `.volundex` stays useful after the volume it describes is gone.

---

## Scan completeness and benchmarks

An unreadable scan root fails with exit code 1. If only a child folder is inaccessible, the walker retains the readable part of the tree and reports the error count. A protected `System Volume Information` folder can cause this on live NTFS volumes and shadow copies. Keep its permissions intact. An empty, readable folder remains a valid result.

For a repeatable comparison, run `scripts\bench-mft.ps1` in an elevated PowerShell on an idle NTFS test volume. Check `comparison.available` before quoting a ratio. The script keeps the individual observations but withholds a comparison when counts or logical bytes change across repeats, either scan is partial, or counts exceed tolerance. A live scan can overlap file creation and deletion.

## Performance

Every number below was produced by `volundex bench` on the machine described under the table. Cells that have not been measured say so rather than carrying an estimate: a disk analyzer that invents throughput figures has no business reporting your disk usage.

Measured on an AMD Ryzen 9 9950X3D, 64 GB DDR5, Samsung 990 Pro NVMe, Windows 11 Pro 25H2, Volundex 1.0.0 Release built with clang 23 (llvm-mingw). "Warm" means the metadata was already in the page cache; "cold" means the first pass before the cache was populated.

> **Historical rows (R5-08):** the two MFT rows below (2.454 s warm / 5.853 s cold) and the 9×–24× head-to-head were measured on the **2026-12-13 pre-fix build**; a later MFT parser fix invalidated that run (see `docs/MFT-BENCH.md` — historical throughput evidence only, not a valid size or count measurement). The engine was re-measured elevated on 19 December 2026, on a 1.57 M-file `C:\`: **4.0 s** (best of 3) against **20.5 s** for the walker, about 5x, with file and folder counts within 0.1%. Those figures come from a build of that day's source; a historical run is in `docs/RELEASE-RUN.md` §7. All four programs were timed again on 20 December 2026 (below). The walker rows and the 75,432-file accuracy figure remain the current measurements.

| Workload | Tree | Metric | Result |
|---|---|---|---|
| Walker, warm cache | 75,432 files / 11.6 GiB | files/s | **930,095** (0.081 s, best of 3) |
| Walker, warm cache | 2,359,979 files / 367.5 GiB | files/s | **729,268** (3.24 s) |
| Walker, cold cache | 2,359,979 files / 367.5 GiB | files/s | **162,317** (14.5 s) |
| Walker, throughput | 2,359,979 files | logical bytes/s | **113 GiB/s** warm |
| MFT (`--engine mft`), elevated, warm best of 3 — **pre-fix 2026-12-13 build, historical** | `C:\` — 1,436,936 files / 1.2 TiB | wall time | **2.454 s** (~585,000 files/s) |
| MFT (`--engine mft`), elevated, single cold run — **pre-fix build, historical** | same volume | wall time | **5.853 s** |
| Walker, single cold run | same volume | wall time | **12.018 s** |
| TreeSize Professional 9.9.1 (trial), MFT, elevated | same volume — 2,871,448 names (hardlinks counted per name) | wall time | **54.470 s** / **60.409 s** (two runs) |
| Duplicate pass (`volundex dupes --min-size 1M`) | 11.6 GiB | wall time | **0.54 s** for 5 groups / 711 MiB reclaimable (only same-size candidates are hashed) |

Accuracy, not speed, is the number that matters most: on the 75,432-file tree above the walker reported **12,435,646,395 bytes**, byte-for-byte identical to `Get-ChildItem -Recurse | Measure-Object`, and the same file count.

> **MFT totals: fixed and re-measured (2026-12-14; totals re-measured 2026-12-19).** The ~33,000 implausible records were caused by a skipped update-sequence fixup on records read raw from `$MFT`. With that fix the elevated MFT run reports **0 implausible records**, **1,656,137 files** (+15.3% versus the broken build) and **1.49 TB allocated** on a volume whose own used space was **1.43 TB** (+3.8%). **Re-measured on the fixed engine (run 6, 2026-12-19, same `C:` volume):** MFT read 1,567,694 files, 554,602 folders and 1,359,770 extra hard-link names in 4.18 s (best of 3), against the walker's 1,567,157 / 554,129 / 1,359,769 in 21.20 s; its logical size is 0.01% from the walker's after leaving out `System Volume Information`, and its allocated total is **0.37% below** what Windows reports as used. The earlier +3.8% was partly the old defects, so sparse and compressed files no longer explain it; the full record is in [docs/RELEASE-RUN.md](RELEASE-RUN.md) §7.

**Against other programs, 21 December 2026.** The table is under [How it compares](#how-it-compares), every single run in [docs/BENCHMARK-TREESIZE.md](BENCHMARK-TREESIZE.md). All four found the same files: as administrator Volundex counted 2,907,756 file names, WizTree 2,907,781 and WinDirStat 2,907,768 on a drive in use. TreeSize, WizTree and WinDirStat add up every hard link, which is 34.9 GiB more here; Volundex counts the file behind it once and reports the difference. An older comparison as administrator used a build with a parser fault and is kept for the record only. How the MFT numbers were produced is in [docs/MFT-BENCH.md](MFT-BENCH.md).

Where the design advantage comes from: the MFT path issues large sequential reads against `$MFT` instead of one metadata round-trip per file — measured at about 5x the walker on a warm cache (19 December 2026, one machine, one volume); the walker amortises one `NtQueryDirectoryFile` call over an entire directory; and `dupes` hashes only files that already share a size, so the hash-bound stage sees a small fraction of the volume. Memory is proportional to node count, not volume size — see [docs/ARCHITECTURE.md](ARCHITECTURE.md#11-memory-model).

---

## Evidence

Every load-bearing claim in this README has a document behind it that shows how the number was produced and what it does not cover. Follow the chain:

| Document | What it establishes | Date |
|---|---|---|
| [docs/WHY-VOLUNDEX.md](WHY-VOLUNDEX.md) | The three-minute one-pager for endpoint management: capabilities, measured speed with caveats, Intune deployment, security posture, explicit "not yet" list | 2026-12-14 |
| [docs/BENCHMARK-TREESIZE.md](BENCHMARK-TREESIZE.md) | Head-to-head vs TreeSize Professional 9.9.1 on one volume — timings, file-count reconciliation (hardlinks), and every caveat attached to the "9×–24×" claim | 2026-12-13 |
| [docs/MFT-BENCH.md](MFT-BENCH.md) | The `scripts/bench-mft.ps1` harness: what an elevated MFT measurement includes, the JSON artifact it writes, expected failure modes, and what remains unproven | 2026-12-13 |
| [docs/COMPLIANCE.md](COMPLIANCE.md) | ISO/IEC 27001 Annex A control mapping, ISO/IEC 25010 quality assessment, CWE mapping, and the open gap list (G-1…G-14) | 2026-12-15 |
| [docs/COMPLIANCE-MATRIX.md](COMPLIANCE-MATRIX.md) | Second-pass control matrix, gap register (G-1…G-18) and UNVERIFIED register | 2026-12-15 |
| [docs/POLICY.md](POLICY.md) | Machine-policy contract: sources, precedence, keys, fail-closed diagnostics | 2026-12-14 |
| [docs/SECOPS.md](SECOPS.md) | SOC runbook: no-egress proof, listener/token model, log-level, API audit log and Event ID 1001/1002, containment | 2026-12-14 |
| [docs/REPRODUCIBLE-BUILDS.md](REPRODUCIBLE-BUILDS.md) | Deterministic-build flags and the two-build SHA-256 comparison | 2026-12-14 |
| [docs/SECURITY-POSTURE.md](SECURITY-POSTURE.md) | Threat model, data classification, footprint, and a seven-step assertion list a reviewer can run on their own device | 2026-12-13 |
| [docs/ENTERPRISE-DEPLOYMENT.md](ENTERPRISE-DEPLOYMENT.md) | Intune packaging, ring rollout, fleet scheduling, troubleshooting tiers and open deployment risks (R-1…R-8) | 2026-12-13 |
| [docs/VSS-SERVICE-SCHEDULE.md](VSS-SERVICE-SCHEDULE.md) | VSS creation, built-in service host, scheduled export and saved UNC share list, with how each elevated path was checked | 2026-12-15 |
| [docs/COMPARISON.md](COMPARISON.md) | The long form of the comparison table above, including what Volundex does not do | 2026-12-13 |
| [docs/ACCESSIBILITY.md](ACCESSIBILITY.md) | WCAG 2.2 AA gap assessment — not yet conformant (AT untested; 5-locale chrome, scan tabs, UIA story) | 2026-12-18 |
| [docs/RELEASE-RUN.md](RELEASE-RUN.md) | Release pipeline record: the `Release.ps1` run behind the current packages and the earlier ones (transcripts in `docs/release-run.log`), current artefact pins, next-transcript expectations and the elevated battery status | 2026-12-18 |
| [docs/PROVENANCE.md](PROVENANCE.md) | SBOM, reproducibility, and what a published SHA-256 does and does not prove | 2026-12-13 |

---

## Security

- **Loopback by default.** `volundex serve` binds `127.0.0.1`. Nothing is reachable from the network unless you pass `--bind`.
- **Token auth for anything off-loopback.** Pass `--token` before you bind beyond `127.0.0.1`. Authenticated API endpoints require the bearer token or a valid cookie. Missing credentials return `401`. The login query works only on the root page.
- **No path traversal surface.** The UI is compiled into the binary and served from a fixed in-memory table keyed by literal request path. No URL is ever turned into a filesystem path.
- **No privilege escalation.** MFT mode consumes administrator rights that the process already has, and `--vss-create`, `volundex service install|uninstall`, `--register-context-menu --machine` and `--register-source` refuse with exit 2 unless the shell is already elevated. Volundex never prompts for elevation or self-elevates; registry writes are limited to the explicit commands below.
- **No telemetry, no automatic egress.** The process makes no automatic outbound connections — no update check, no crash reporting, no analytics. It never resolves a name. The only outbound-capable paths are user-invoked SMB operations: `shares --remote \\HOST` and scanning a UNC target.
- **Registry writes are explicit opt-ins.** `--register-context-menu` writes two values under `HKCU\Software\Classes` (or `HKLM` with `--machine`, from an elevated shell); `--unregister-context-menu` removes them. `volundex service install` writes the `Volundex` service key (including its token in the service `Environment` value); `--register-source` writes the Event Log source key. Nothing else in the binary writes the registry, and `--print-only` shows the keys without writing anything.
- **Snapshots are untrusted input.** A malformed `.volundex` fails to load with an error; it does not corrupt memory.
- **Local audit, no remote logging.** `serve` writes audited actions to `%LOCALAPPDATA%\Volundex\audit.log` (JSON Lines, 8 MiB rotation, token redacted) and, with `--eventlog`, mirrors them to the Windows Application log (source `Volundex`, Event ID 1002); failed scans use Event ID 1001. `--log-level` only affects the local stderr stream. Nothing is shipped off the machine.

The full threat model, supported-version table and disclosure process are in [SECURITY.md](../SECURITY.md).

---

## Scheduling

`--fail-over` plus a scheduled task is the whole monitoring story, and `volundex schedule` can write an export plan as well:

```powershell
# scheduled export plan (dry-run prints the task XML; --apply registers it)
volundex schedule --path C:\ --export csv --out C:\Reports\daily.csv --every 60 --name "Volundex daily export"
volundex schedule --name "Volundex daily export" --run-now   # execute the saved plan immediately
volundex schedule --name "Volundex daily export" --remove    # removes the task, or a dry-run plan only

$exe    = "$env:LOCALAPPDATA\Programs\Volundex\volundex.exe"
$action = New-ScheduledTaskAction -Execute $exe `
          -Argument 'scan C:\ --engine mft --quiet --fail-over 500G'
$trigger = New-ScheduledTaskTrigger -Daily -At 2am
Register-ScheduledTask -TaskName 'Volundex volume budget' `
  -Action $action -Trigger $trigger -RunLevel Highest
```

`-RunLevel Highest` is what makes the MFT engine available; drop it to run unprivileged with the walker. For a weekly growth report, write a dated snapshot each run and diff consecutive files:

```powershell
volundex scan C:\ --engine mft --snapshot C:\Reports\volundex-2026-12-13.volundex --quiet
volundex diff C:\Reports\volundex-2026-12-06.volundex C:\Reports\volundex-2026-12-13.volundex --top 25
```

## Windows service

Volundex can register itself as a Windows service; [NSSM](https://nssm.cc/) remains an alternative wrapper:

```powershell
# built-in host (run from an elevated shell)
volundex service install --port 8787
sc start Volundex
volundex service status
volundex service uninstall

# or NSSM
nssm install Volundex "C:\Program Files\Volundex\volundex.exe" serve --port 8787 --bind 127.0.0.1
nssm set Volundex AppDirectory "C:\Program Files\Volundex"
nssm set Volundex Start SERVICE_AUTO_START
nssm start Volundex
```

`volundex service install` creates the service `Volundex` with binary path `"<exe>" service run` and stores the API token and port in the service's `Environment` registry value (`VOLUNDEX_SERVICE_TOKEN`, `VOLUNDEX_SERVICE_PORT`); `service status` is read-only and `service run` is the SCM entry point (it refuses exit 2 outside the SCM). A service runs as `LocalSystem` by default, which is elevated — which is exactly why **it must not be used with the HTTP API without care**. `LocalSystem` plus a network-reachable API means every request is executed with SYSTEM rights. The built-in service binds `127.0.0.1` only and requires the token; machine policy still applies. Until the API confines where it can write and what it will read back, run `serve` in a session that belongs to the person using it, and point any service at a dedicated low-privilege account that can read the volumes you need and nothing else.

Scheduled scans do not need a service at all: `volundex schedule` registers a per-user Task Scheduler job, which keeps the elevated-path benefit without exposing a listener.

---

## Roadmap

- **Linux and macOS backends** — a POSIX walker first, then native metadata backends.
- **USN refresh hardening** — the elevated checkpoint → refresh → diff round trip needs an end-to-end run on live volumes, and a fallback policy when the journal is wrapped or the volume serial changes.
- **UI languages** — 5 locales cover the web UI including toasts, tooltips, dynamic titles, counts and dock panels (855 keys × 5 locales; parity enforced by the `web/i18n-table` selftest); the Help pages are translated too, server strings remain English.
- **Remote and cloud targets** — SharePoint, S3, Azure blobs, Outlook stores, SSH and MTP are all out of scope for 1.x.

The remaining roadmap items are listed above; everything else in the current binary is implemented and covered by `volundex selftest`.

## Contributing

Build prerequisites, coding style, test instructions and the PR checklist are in [CONTRIBUTING.md](../CONTRIBUTING.md). Commits need a DCO sign-off (`git commit -s`). Security reports go to the address in [SECURITY.md](../SECURITY.md), not to the public issue tracker.

## License

Apache License 2.0 — see [LICENSE](../LICENSE) and [NOTICE](../NOTICE). Volundex is an independent implementation and is not affiliated with any commercial disk-usage vendor.
