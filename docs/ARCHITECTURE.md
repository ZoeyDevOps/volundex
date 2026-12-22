# Volundex 1.0.0 — Architecture

**Audience.** ISO/compliance reviewers, sec-ops, endpoint engineering. This is an evidence
document: each mechanism names the file that implements it, and every measured number has the
command that produced it in §14 Evidence. Where a claim could not be verified, it says
**UNVERIFIED**.

**What Volundex is.** A local, read-only Windows disk-space analyzer: one static C++20
executable, no runtime or third-party libraries, one in-memory tree, a CLI, a loopback HTTP
API and an embedded browser UI (web chrome translated into 5 locales, 855 keys). It does not
install a service or driver by itself; an optional built-in host (`volundex service install`)
can register the Windows service `Volundex` on request. It does not auto-update and has no telemetry.

## 0. Verification baseline (read this first)

The working tree and `dist/` are the same build as of the **2026-12-22 release rebuild**
(bytes written 2026-12-22): The `deployment\Release.ps1` run that built the current `dist/`, the status of elevated acceptance for those packages and the remaining open items are recorded in one place: [RELEASE-RUN.md](RELEASE-RUN.md) §0 (current) and §7 (history); transcript release-run.log. Both installers embed
`build2/volundex.exe`, which is
byte-identical to `build-cli/volundex.exe`. The previous 2026-12-15 working-tree build
(`2082c080…`, same 5,057,536-byte size), the earlier 1184-check tree on which
`deployment\Release.ps1` reported 14 passed, 0 failed on 2026-12-17, and the previous 2026-12-14
21:15 packages (the 4,027,904-byte / 845-check exe, `92776cfc…`) are history.

| Item | Value measured | Command |
|---|---|---|
| Release payload (`build2/volundex.exe`, in both packages) | 6,240,256 B (6.0 MiB), SHA-256 `d07a07d5a244a60cdd2d4a6f95198f5558eef22c51090e2a2265639b7d745c5d` | `sha256sum build2/volundex.exe` |
| Release MSI / setup | `dist/volundex-1.0.0.msi` 3,104,768 B; `dist/volundex-setup-1.0.0.exe` 2,237,868 B | `stat -c '%s' dist/*` |
| Release suite | **1428 PASS / 0 FAIL**, exit 0 (2026-12-22) | `./build2/volundex.exe selftest` |
| Release snapshot writer | format **v6** (byte 8 = 6) | `od -An -tu4 -j8 -N4 <file>.volundex` |
| Working-tree binary | **6,240,256 B** (6.0 MiB), SHA-256 `d07a07d5a244a60cdd2d4a6f95198f5558eef22c51090e2a2265639b7d745c5d` | `stat -c %s build-cli/volundex.exe`; `sha256sum build-cli/volundex.exe` |
| Working-tree suite | **1428 PASS / 0 FAIL**, exit 0 (2026-12-22) | `./build-cli/volundex.exe selftest` |
| Working-tree snapshot writer | format **v6** | same `od` command |
| `sizeof(volundex::Node)` | **128** bytes | compile `probe2.cpp` against `src/common.h` (see §14) |
| `tools/sbom.py --verify` | passes for ten files; `dist/` carries only MSI, setup and SBOM | `python3 tools/sbom.py --verify` |

**Consequence:** the 2026-12-22 packages are current; `dist/volundex-1.0.0.sbom.json` verifies,
and the repo `sbom/volundex.cdx.json` was regenerated and verifies. The previous dist payload
(4,027,904 B / 845 checks) no longer ships. The MFT engine, VSS
snapshots and Event Log writes are measured elevated ([RELEASE-RUN.md](RELEASE-RUN.md) §7); the 1.0.1 upgrade path is still
**UNVERIFIED**.

---

## 1. Component map

```
                         +----------------------------------+
   argv ----------------->| main.cpp  (parse, cmd dispatch) |
                         | settings/policy resolved first   |
                         +----+----------------------+------+
                              |                      |
                 scan/du/top/ |                      | serve
                 find/dupes/  |                      |
                 export/diff  |                      |
                              v                      v
                   +--------------------+   +----------------------+
                   | dispatch.cpp       |   | http.cpp             |
                   | scan_dispatch(     |   | accept loop + fixed  |
                   |   ScanOptions&)    |   | worker pool (16,     |
                   +--+------+------+---+   | max 64) + 2 healthz  |
                      |      |      |       | workers; 128 conn    |
              +-------+      |      |       +----------+-----------+
              |              |      |                  |
              v              v      v                  v
        +-----------+  +----------+ +-------+ +---------+ +------------+
        | walk.cpp  |  | mft.cpp  | | zip   | | vhd.cpp | | api.cpp     |
        | NtQueryDir|  | raw $MFT | | (cent.| | VHD/    | | routes,     |
        | File batch|  | runlists | | dir)  | | VHDX    | | gate, jobs  |
        +-----+-----+  +----+-----+ +---+---+ +----+----+ +------+------+
              |             |           |          |             |
              +-------------+-----------+----------+             |
                            v                                  v
                      +-----------------+              +-----------------+
                      | Tree            |<-------------| ScanRegistry    |
                      | vector<Node>    |              | (<=12 scans)    |
                      | wstring names   |              +-----------------+
                      | uint32 root     |
                      +--------+--------+
                               |
        +----------------------+-------------------------------+
        |                      |                               |
        v                      v                               v
  +-----------+        +---------------+              +-------------------+
  | report.*  |        | snapshot.*    |              | tree/query/       |
  | CSV JSON  |        | .volundex v3-v6 |              | dupfolders/       |
  | HTML PDF  |        | snapshot_diff |              | content/metadata  |
  | XLSX XLS  |        +---------------+              +-------------------+
  | XML RTF   |
  | SQLite txt|
  +-----------+

  Side channels (files/registry, not part of the tree):
    %LOCALAPPDATA%\Volundex\settings.json      history.tsv      audit.log      snapshots\*.volundex
    %LOCALAPPDATA%\Volundex\shares.json        search-templates.json      tasks\*.json
    %ProgramFiles%\Volundex\policy.json        HKLM\...\Policies\Volundex   Event Log "Volundex"
    HKLM\SYSTEM\CurrentControlSet\Services\Volundex (optional service + Environment token/port)
    deployment/API: embedded assets (cmake/embed_assets.cmake -> build/gen/assets.cpp)
```

Reading it: the command line program (`main.cpp` and `cli_*.cpp`) resolves machine policy, user settings and CLI flags, then either runs a
one-shot command or `serve`. `scan_dispatch()` is the **single engine seam**: every engine
fills the same `Tree` from the same `ScanOptions`, plus a `ScanResult` carrying warnings and
refusal counts. Everything downstream (analytics, report writers, snapshot codec, API, UI)
consumes a `const Tree&` and cannot tell which engine produced it.

### 1.1 Module responsibilities

| File(s) | Responsibility |
|---|---|
| `src/main.cpp` | Entry point, argument grammar, command dispatch and shared CLI output. |
| `src/cli_*.cpp`, `src/cli.h` | One file per group of commands: `cli_scan` (targets, options, `scan`), `cli_find` (`find`, saved searches, `unique`, `dupes`), `cli_export` (`export`, `diff`, `compare`, `chart`, `print`, `zip`, `refresh`), `cli_serve` (`serve`, `open`, `doctor`, starting the browser), `cli_service` (Windows service), `cli_schedule`, `cli_shares`, `cli_settings`, `cli_shell` (right-click menu), `cli_restrict` (excludes, read-only and restricted mode), `cli_selftest`. `cli.h` declares what they share. |
| `src/multiscan.cpp` | One scan over several folders, joined under a root called `(multi)` that is part of no path, and the search result that names the folders. Used on Windows and Linux. |
| `src/jsonread.h` | The one reader for JSON that people write: profiles, settings, policies, saved searches and shares. Refuses a key that is there twice. |
| `src/common.h` | `Node`, `Tree`, `ScanOptions`, `ScanStats`, `ScanResult`, `IncludeOnly`, shared helpers and limits (`kWalkMaxDepth = 4096`). |
| `src/dispatch.cpp` | Engine selection (zip / vhd / mft / walk), auto fallback, post-scan aggregation and include-only filters. |
| `src/walk.cpp` | Unprivileged directory walker (`NtQueryDirectoryFile`, work queue). |
| `src/mft.cpp`, `src/ntfs.h` | Raw `$MFT` reader: runlist, USA fixup, attribute walk, FRN→node map. |
| `src/zip.cpp`, `src/ziptree.cpp` | Read-only ZIP central-directory inspection and tree construction; bounded deflate reader for queries. |
| `src/vhd.cpp` | Read-only VHD/VHDX byte-range reader consumed through the MFT seam. |
| `src/tree.cpp` | Arena allocation, name interning, `aggregate()`, path reconstruction, tree analytics and filters. |
| `src/snapshot.cpp/.h` | `.volundex` writer/reader (v3-v6), diff, layout guard, CRC-32. |
| `src/report.cpp/.h`, `xls.cpp`, `rtf.cpp`, `sqlite_out.cpp`, `textreport.cpp`, `xmlio.cpp`, `print.cpp`, `zipwrite.cpp` | Report writers: CSV, JSON, HTML, PDF, XLSX (named sheets, append), XLS, XML, RTF, SQLite, fixed-width text; treemap BMP/PNG; zipped report; printing. No third-party code. |
| `src/api.cpp/.h` | Scan registry, all `/api/v1` routes, request gate (Host/Origin/Sec-Fetch/Content-Type/token), snapshot confinement, archive root check, metrics, API selftests. |
| `src/http.cpp/.h` | Blocking AF_INET HTTP/1.1 server: accept loop, fixed worker pool, `/healthz` fast lane, deadlines, header/body caps, CSP, HTTP/1.1 keep-alive, gzip content-coding for the static UI assets. |
| `src/json.cpp`, `src/hash.cpp` | Streaming JSON writer; in-tree SHA-256 (duplicate/content hashing). |
| `src/query.cpp`, `compare.cpp`, `dupfolders.cpp`, `content.cpp`, `metadata.cpp`, `targets.cpp`, `volumes.cpp`, `shares.cpp`, `audit.cpp`, `usn.cpp`, `vss.cpp`, `watch.cpp`, `history.cpp`, `runsettings.cpp`, `profile.cpp`, `eventlog.cpp` | Query language (incl. `group:`/`content:`), snapshot compare, duplicate folders, bounded content search, metadata (OOXML/PDF/EXIF/Property System), target lists, drives, SMB shares + saved share list, API audit log, USN journal refresh, VSS enumerate/create/delete, watch, history, settings/policy, profiles, Event Log. |
| `web/index.html`, `web/app.js`, `web/styles.css` | Single-page UI: ring chart and treemap (incl. 3D cushion mode), age strip, scan tabs, 5-locale string table, UI Automation roles. Embedded at configure time into a generated C++ header; served from an in-memory table. |
| `src/app_main.cpp`, `src/applaunch.h` | `VolundexApp.exe`: starts `volundex.exe serve --app` hidden, hands it two pipe handles and nothing else, waits until it is ready and ends; shows its error text in a dialog when it is not. |
| `src/appsession.h` | When the app ends: windows report open, suspended and closed; the clock stands still while the computer sleeps. |
| `cmake/embed_assets.cmake`, `CMakeLists.txt` | Asset embedding; `-static -static-libgcc -static-libstdc++ -s`; VERSIONINFO resource. |

---

## 2. Data flow

### 2.1 A scan (CLI or API)

1. **Resolve policy and settings** (`runsettings.cpp`): defaults → user settings
   (`%LOCALAPPDATA%\Volundex\settings.json` or `--settings`) → machine policy
   (`HKLM\SOFTWARE\Policies\Volundex` and `%ProgramFiles%\Volundex\policy.json`). Policy is a floor:
   a conflicting `--settings`/CLI key is refused (exit 2), malformed policy is a hard error.
2. **Normalise the target** (`api.cpp` for HTTP, `main.cpp` for CLI): device/UNC/drive-relative
   forms are refused; the target must be an existing directory. A `.zip` file is a target in
   its own right; `--vhd` routes to the VHD reader; a volume root (`C:\`) can use MFT.
   `--engine` is a closed set (`auto|mft|walk|vhd`; `vhd` is set by `--vhd`): an unknown value
   is refused with exit 2 instead of falling through to the walker, and `--engine mft` or
   `--engine vhd` on a `.zip` target is refused (`--engine mft cannot scan an archive`)
   instead of quietly building a zip tree. The HTTP API uses the same closed set for its
   `engine` field and returns 400 (see §2.2). Exit-code classes are uniform across commands:
   `scan_fail_code()` maps `policy `, `VSS `, `engine:` and `--engine ` refusal messages to
   exit 2 (configuration/usage refusal) and other scan failures to 1 (`exit/scan-fail-engine`,
   `exit/scan-fail-policy-vss` selftests).

   **CLI argument validation and diagnostics** (`main.cpp`): before dispatch a central pass
   rejects unparsable size/integer option values and out-of-set enums with exit 2 naming the
   option (`--min-size`, `--min-delta`, `--fail-over` use the size grammar; `--threads`,
   `--depth`, `--older-than`, `--limit`, `--count`, `--newer-than`, non-chart `--size` must be
   integers; `--only-newer`/`--only-created` keep the age grammar; `dupes --keep` is
   `newest|oldest|none`); a size/integer/age flag with no value exits 2
   (`error: --<flag> needs a value`; `dupes --keep` prints
   `error: --keep needs a value (newest, oldest or none)`) and an integer beyond 32-bit
   range exits 2 (`error: --<flag> is out of range (got "...")`). `-h`/`--help` print help with exit 0; an unknown command is reported
   by name before the path-required check; `diff` with fewer than two operands exits 2
   (`diff needs two snapshot paths`). `export` accepts the documented `--min-size` and the
   historical `--min_size` (documented flag wins) and validates either; `scan --json` without
   a path exits 2 (`the json export needs an output path`) and never borrows a settings
   `export.out`; `top --limit` aliases `--count`; `top`/`du` implement `--json [FILE]` and
   refuse `--csv`/`--html` with exit 2; `shares --json` suppresses the banner so stdout is pure
   JSON; the scan/`--paths-file` header prints the walker's effective thread count (≤64); and
   `VOLUNDEX_NO_HISTORY` suppresses the "History first run recorded" line. See `CHANGELOG.md`
   "Sweep 5 fixes" and the `cli/*` selftests.
3. **`scan_dispatch(opt, tree, stats, result, cancel)`** (`dispatch.cpp`) picks one engine,
   clears the tree, creates the root, and fills the arena. `engine auto` uses MFT when the
   volume handle opens (elevated), falls back to the walker otherwise, and detects a `.zip`
   target; `engine mft` fails with `MFT engine requires administrator privileges (open the
   volume handle)` unelevated.
4. **`tree.aggregate()`** rolls sizes/counts/timestamps up in one reverse sweep; then
   `tree_apply_include_only()` applies `--only-ext/--only-newer/--only-created/--only-owner/--only-archive-bit`.
5. **Consumers** read the immutable tree: CLI printers, report writers, snapshot writer, or the
   API scan registry. Warnings (`ScanResult::warnings`), `refused` and `depth_capped` are
   carried alongside the tree so a caller cannot silently lose them.

### 2.2 The HTTP path

`http.cpp` accepts a connection, classifies `GET /healthz` by `MSG_PEEK`, queues it to the
2-thread fast lane (or the 16-worker main pool), enforces a 5 s header deadline and a 30 s
body deadline with `select()`, parses exactly `Content-Length` requests (no chunked; two
`Content-Length` fields with different values answer 400 before the body is read, while
identical duplicates are accepted per RFC 9112 section 6.3), and calls the single gate
**before reading the body**. The gate checks `Host` → `Origin` →
`Sec-Fetch-Site` → POST `Content-Type: application/json` → token, then the route handler runs
on the same worker. A scan POST creates a `ScanJob` and starts a detached thread that runs
`scan_dispatch`; the handler returns `{id}` immediately. While the walker runs, every batch is
also added to `LiveTotals` (`src/common.h`): atomic totals for the folders one and two levels
below the root, at most 4,096 per level. `GET /scans/{id}/live` reads those, because the tree
itself moves in memory while it grows. `POST /api/v1/scans` validates
`engine` against the closed set `auto|mft|walk` and returns 400
`engine: expected auto, mft or walk (got ...)` for anything else instead of coercing it to
`auto` (selftest `api/scan-engine-bogus-400`). Request fields are type-checked when present:
`excludes`/`only_ext` must be JSON arrays of strings, `exclude_query`, `engine`,
`only_newer`, `only_owner` and `snapshot` strings, `threads` a number, and
`follow_reparse`, `include_meta`, `dedupe_hardlinks`, `only_archive_bit` booleans; a wrong
type is 400 (`field '...' must be ...`) rather than a silently dropped filter (S5-01; the
`snapshot` check runs before the value is used). Path-like values with an embedded NUL are refused 400 in `canonical_request_path()`,
`normalise_target()` and `resolve_confined()` — scan `path`, scan `snapshot`/snapshot writes,
diff `a_path`/`b_path`, archive `?path=` — so Win32 never truncates and aliases a different
file (S5-05). `DELETE /api/v1/scans/{id}`
answers 404 `no such scan` for an unknown id and removes the job from the registry immediately
after setting `cancel`; a following `GET` is 404, while the detached worker keeps its own
`shared_ptr` until `run_job` returns (S5-04). Node ids in `children/{node}` and `tree?node=`
must be non-empty base-10 integers in `0..4294967295` else 400 `node id must be a
non-negative integer`; a valid in-range id outside the tree is 404 (S5-11). `Request::qi`
returns the route default for empty, non-integer, trailing-junk or out-of-range query numbers,
so `?limit=abc` behaves like an omitted limit (S5-12). `/ages?bounds=` treats any empty token
(trailing/double comma) as malformed and falls back to the six default buckets, and refuses
more than 50 cuts with 400 `bounds accepts at most 50 cuts` (S5-13). Cookie auth parses
`;`-separated trimmed `name=value` pairs and matches the exact cookie name `volundex_token_<port>` or `volundex_token`
(S5-14). The registry keeps at most 12 jobs (drops finished ones down to ~8).
`GET /api/v1/scans/{id}/...` reads the immutable tree.
`GET /api/v1/history?limit=N` is read-only, parses `<data_dir>\history.tsv` newest first as `{entries:[{ts,time,path,bytes,allocated,files,folders}]}` with `limit` default 100 clamped 1..500, and returns `200 {"entries":[]}` for a missing or malformed file (UX review P1-6; selftests `api/history-*`).
`GET /api/v1/schedules` is read-only, lists `<data_dir>\tasks\*.json` through `schedule_plan_parse` sorted by name as `{schedules:[{..., every, every_minutes, plan_file}]}` skipping malformed plans, and returns `200 {"schedules":[]}` for a missing directory without invoking `schtasks` or writing anything (UX review P1-6; selftests `api/schedules-*`).

### 2.3 Snapshot path

`scan --out FILE.volundex` / `POST /api/v1/scans/{id}/snapshot` writes through `snapshot_save`.
The API resolves the requested path through `resolve_confined()` against
`<data_dir>\snapshots` and refuses anything outside it. Every path component (raw and
resolved) ending in dot/space is refused 400 (`sub.\ok3.volundex`, `trail.volundex.`); a raw name
ending in a separator (`trail\`, `trail/`) is refused 400 instead of losing the separator; `:` is
allowed only as a drive prefix; reserved device names (`CON`, `PRN`, `AUX`, `NUL`,
`COM1-9`, `LPT1-9`, `CONIN$`, `CONOUT$`, `CLOCK$`) are refused on any component after stem
normalisation (uppercased, before the first dot, superscript digits ¹²³ folded to 1/2/3 and
all spaces removed: `COM¹.volundex`, `LPT².x`, `COM³`, `NUL .volundex` → 400; `a..b.volundex` is
still accepted); a subdirectory
name must already exist under the snapshot dir, otherwise 400 `snapshot parent directory does not
exist`; `..` is left to the canonicaliser for its own `".."` message; a drive-prefixed absolute
path that stays under the snapshot dir is still accepted (`snapshot/confined-*` selftests, 14
checks). The raw name is also capped and character-checked before the filesystem is touched
(S5-05/S5-06): an embedded NUL is refused 400 with the plain-file-name message; control
characters and `< > " | ? *` return 400 `snapshot name contains a character Windows does not
allow`; a raw UTF-8 name over 222 bytes returns 400 `snapshot name is too long`, with no
resolved snapshot directory in the body (`api/snapshot-illegal-char-400`,
`api/snapshot-too-long-400`). CLI
writes to the path the user names
(no confinement: the local user is the trust root for their own files). Loading runs the layout
guard before allocating, verifies the CRC-32 trailer, rebuilds the tree and re-runs
`aggregate()`. Diffs walk both trees in lockstep by lowercased name; they do not depend on arena
indices, engine or traversal order.

---

## 3. Tree arena

`Tree` is three fields (`src/common.h`): `std::vector<Node> nodes`, `std::wstring names`,
`uint32_t root = 0`. Nodes are addressed by `uint32_t` index, never pointers. Children are an
intrusive doubly linked list (`first_child`, `next_sib`, `prev_sib`); names are interned in one
UTF-16 blob (`name_off`, `name_len`), so there is one allocation for the node array and one for
all names, not one per file or directory.

**Measured size.** The working tree and the 2026-12-22 `dist/` payload both compile to **128 bytes** (`probe2.exe`, §14). The earlier 17:53 payload was **120 bytes** (before the per-node `errors` field); the 120-byte figures in older revisions of `docs/ENTERPRISE-DEPLOYMENT.md` describe that build. There are no padding holes beyond the last field.

| Offset (128-byte working tree) | Field | Type | Purpose |
|---:|---|---|---|
| 0 | `parent` | u32 | Parent index. |
| 4 | `first_child` | u32 | Head of child list / `kNoNode`. |
| 8 | `next_sib` | u32 | Next sibling. |
| 12 | `prev_sib` | u32 | Previous sibling (O(1) unlink). |
| 16 | `size` | u64 | Logical bytes of subtree. |
| 24 | `alloc` | u64 | Allocated bytes of subtree. |
| 32 | `files` | u64 | Files in subtree. |
| 40 | `dirs` | u64 | Directories in subtree (excluding self). |
| 48 | `mtime` | i64 | Last write time, Unix seconds; of a folder its own, not that of what is in it. |
| 56 | `ctime` | i64 | Creation time, Unix seconds; 0 = unknown. |
| 64 | `name_off` | u32 | Offset into `names` in UTF-16 code units. |
| 68 | `name_len` | u32 | Length in code units. |
| 72 | `flags` | u16 | `NF_*` bits (dir, reparse, hidden, system, compressed, sparse, hardlink, meta, readonly, archive, encrypted, cloud). |
| 74 | `depth` | u16 | Depth from root. |
| 76 | `errors` | u32 | Read failures while enumerating this directory (working tree only; absent in release payload). |
| 80 | `ads_streams` | u16 | Named `$DATA` streams. |
| 82 | `link_count` | u16 | `FILE_NAME` attributes resolving to this record. |
| 84 | `newest` | u32 | Date of the newest file below a folder, set by `aggregate()`; 0 when there is none. |
| 88 | `ads_bytes` | u64 | Logical bytes of named streams (not folded into `size`). |
| 96 | `comp_logical` | u64 | Logical bytes of compressed/sparse streams. |
| 104 | `comp_alloc` | u64 | Would-be allocation. |
| 112 | `comp_stored` | u64 | Actual compressed footprint. |
| 120 | `slack` | u64 | `alloc - size` when positive. |
| 128 | | | end (`sizeof(Node)`); release payload ends at 120. |

**Aggregation** is iterative post-order: because a parent is always appended before its
children, `parent < child` for every node, so one backward pass from the last node to the root
adds each node's totals into its parent. No recursion, no stack proportional to depth, works at
the 4096-level walk cap. `path_of()` walks parent links into a buffer and reverses; it is used
by exporters/finders, never inside the scan loop.

**Name blob.** UTF-16, 2 bytes/unit, addressed by 32-bit `name_off`/`name_len`; the loader caps
`name_chars` at 4,000,000,000 (`snapshot.cpp::snapshot_layout_problem`). The blob never shrinks
per node; it dies with the tree.

**Invariants.** (1) `parent < child` except root; (2) after a scan finishes the tree is not
structurally mutated; (3) every consumer receives `const Tree&`; (4) a snapshot stores only
what a scan fills in (48 bytes/node, plus 56 for the few with read errors, named streams or
compression, and 8 per extra hard-link name), and reload rebuilds sibling links,
depth, files/dirs and aggregates; (5) a parent index that is self/forward is clamped to the
root on load, so a corrupted snapshot cannot create a cycle in the rollup.

---

## 4. Engines behind `ScanOptions`

`ScanOptions` (`common.h`) is the one input seam: `path`, `engine` (`auto|mft|walk`; dispatch
accepts the closed set `auto|mft|walk|vhd`, using `vhd` when `--vhd` was given; any other
value is refused), `threads`, `follow_reparse`, `include_meta`,
`dedupe_hardlinks`, `max_depth`, `excludes`, `include_only`. Every engine returns the same
`Tree` + `ScanStats` + `ScanResult` (engine name, error, warnings, refused count,
`depth_capped`).

### 4.1 Walker (`walk.cpp`) — always available, no privileges

- Shared `deque<uint32_t>` of directory node ids + `pending` counter; workers wait on a
  condition variable while `pending > 0` and the queue is empty.
- Each worker owns a 1 MiB buffer and calls `NtQueryDirectoryFile` with
  `FileIdBothDirectoryInformation` (one syscall batch per directory) on a handle opened
  `FILE_LIST_DIRECTORY | SYNCHRONIZE`, `FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT`,
  with a `\\?\` prefix. Directories are opened read-only; no file content is read.
- Threads: `threads = opt.threads > 0 ? opt.threads : hardware_concurrency()`, clamped to
  **1..64** in `walk.cpp`. The option validator accepts 0..4096 (`profile.cpp` message), so a
  value above 64 is accepted but runs at 64; the CLI scan and `--paths-file` headers report the
  effective clamped count (`effective_scan_threads`), not the requested value (S5-09).
- Reparse points: recorded; not descended unless `--follow-reparse`; a visited
  `(volume serial, FRN)` set breaks junction cycles (verified in the input pentest).
- Depth cap: `kWalkMaxDepth = 4096`; hitting it sets `depth_stops`, `depth_capped`, and emits
  `warning: depth cap: more than 4096 levels below the root` (F-4 fix). It is not counted as a
  read error.
- Read failures increment `ScanStats::errors`, record the first message in `last_error`, and
  do not abort. Partial trees are returned with the error count.

### 4.2 MFT reader (`mft.cpp`) — elevated NTFS volume root

1. `CreateFileW(\\.\C:, GENERIC_READ, FILE_SHARE_READ|WRITE|DELETE, …)`; failure is
   `ERROR_ACCESS_DENIED` and `auto` falls back to the walker.
2. `FSCTL_GET_NTFS_VOLUME_DATA` for cluster/record sizes and MFT extents;
   `FSCTL_GET_NTFS_FILE_RECORD` for record 0; parse the unnamed `$DATA` runlist.
3. Read extents sequentially into a reusable buffer; apply the update-sequence-array (USA)
   fixup (skip/count a record that fails); walk attributes (`STANDARD_INFORMATION` timestamps
   and flags, `FILE_NAME` name/parent FRN, unnamed `DATA` sizes, named `$DATA` for ADS). The size
   of a file is its unnamed stream; named streams add to `alloc` and `ads_bytes` only.
4. A record whose parent is known is placed at once; the rest wait and are placed when their parent
   is (`resolve_pending`, one look per entry). A branch without a parent goes to the root as a whole and
   increments `errors`, so the tree stays connected and loss is visible. Depth stops at
   `kWalkMaxDepth`, like the walker.
5. `settle_links` runs last: it records which node carries the bytes of each extra hard-link name
   (`Tree::links`) and moves them when the first name was excluded. Filters that run on the finished
   tree do the same (`prune_nodes` in `tree.cpp`).
6. Directories get sizes by aggregation, not `$INDEX_ALLOCATION`.

An incomplete `$MFT` is an error, not a smaller result: a failed read, a hole in its runlist, a run
outside the volume, or an image whose records mostly carry another record's number end the scan, and
`auto` uses the walker instead. Sequence numbers are not compared: an extension record or parent
reference left over from a deleted file is taken at face value.

`engine mft` refuses a non-volume-root path (`the MFT engine only accepts a volume root such as
C:\`); `auto` needs `can_open_volume()` to succeed; if MFT yields an empty tree, `auto` retries
with the walker. Measured elevated per package set: [RELEASE-RUN.md](RELEASE-RUN.md) §0b and §7.

### 4.3 ZIP (`zip.cpp`, `ziptree.cpp`)

A `.zip` file target is detected by extension + file attributes **before** volume/MFT logic, so
`--engine zip` is not a value (the input-pentest commands quoting it are historical; R-05).
An explicit disk engine on an archive is refused by name (`--engine mft cannot scan an
archive`, same for `vhd`); `auto` detects the zip and builds the archive tree
(`dispatch/engine-zip-*` selftests).
Only the central directory is read for the tree; entry data is never inflated for a scan.
Limits enforced by `ZipLimits` (`zip.h`) and the tree build: entry-name normalisation refuses
control characters, NUL, `..` components, absolute/drive-letter names and duplicates, counts
them, and emits per-entry warnings (F-1/F-2/F-3 fixes); entry cap passed by dispatch is
**1,000,000** (`build_tree_from_zip(..., 1000000, ...)`), per-entry 1 GiB, total declared
expansion 256 GiB, compression ratio 1100 above 4 MiB, central directory 64 MiB. Refusals are
surfaced as `ScanResult::refused` + `warnings`, and in `--json` as `refused_entries` /
`warnings`. A ZIP that claims 4 GB with a 1 KB payload is refused as a truncated central
directory (F-5 held). **Nothing is extracted to disk** (zip-slip has no write path; verified in
the input pentest).

### 4.4 VHD/VHDX (`vhd.cpp`)

`--vhd` scans a disk image without mounting it and without elevation: a read-only byte-range
reader maps guest-disk offsets through the VHD footer/block allocation table or VHDX
headers/region table/BAT/metadata. Differencing disks and VHDX images with a non-empty log are
refused by name (no parent merge, no log replay). It is consumed by `scan_mft()` through the
same seam and reports `engine_used = "vhd"`. 20 `vhd`/`vhdx` selftest checks, and images written by
Windows are read in `deployment\Elevated-Measure.ps1`.

### 4.5 Dispatch details

`zip` root name is the archive file name; `mft`/`walk` root is the normalised target. After
any engine succeeds, `out.bytes`/`alloc` come from the root's aggregates. `ScanResult::warnings`
and `depth_capped` are produced here (zip) or by the caller from stats (walk depth cap); the
`--json` writer adds `refused_entries`, `warnings`, `depth_capped`.

---

## 5. Snapshot format (`.volundex`)

All integers little-endian. The file header is **36 bytes**; `DiskNode` is **48 bytes** (40 before version 6)
(`static_assert` in `snapshot.cpp`).

```
offset 0   char[8]  "DNDRSNAP"
offset 8   u32      version
offset 12  u32      flags (bit 0: cluster waste is allocated minus logical size)
offset 16  u64      node_count
offset 24  u64      name_chars
offset 32  u32      root_len
offset 36  char[root_len]   UTF-8 root label
then       DiskNode[node_count]  48 B each:
             u32 parent, u32 name_off, u32 name_len, u16 flags, u16 link_count,
             u64 size, u64 alloc, i64 mtime, i64 ctime
             (before version 6: no ctime, and 0 for link_count)
then       u16[name_chars]  UTF-16LE name blob
[version 6] details:
             u64 count, count x 56 B (u32 node, u32 errors, u32 streams, u32 0,
             u64 stream bytes, u64 x 3 compression, u64 waste)
             u64 count, count x (u32 extra name, u32 node with the bytes)
[version 5+] provenance block:
             u64 refused_entries, u32 flags (bit0 depth_capped),
             u32 warning_count, warning_count x (u32 len + UTF-8 bytes)
[version 4+] checkpoint block, 20 B:
             u64 usn journal id, u64 highest USN, u32 volume serial
[version 3+] trailer, 4 B:
             u32 payload CRC-32 (IEEE 802.3; covers every byte before it)
```

**Format versions (read range 3..6, `kMinSnapshotVersion=3`, `kSnapshotVersion=6`):**

| Version | Layout | Status |
|---|---|---|
| 6 | header + 48-byte nodes + names + details + provenance + checkpoint + CRC-32 | current; an export from a snapshot equals one from the scan (`snapshot/every-field`) |
| 5 | header + nodes + names + provenance + checkpoint + CRC-32 | readable; a folder's stored date was that of the newest file in it, so it is not used |
| 4 | header + nodes + names + checkpoint + CRC-32 | older 17:53 payload; still readable |
| 3 | header + nodes + names + CRC-32 | readable; no checkpoint, no provenance |
| 1-2 | pre-CRC layout | **refused** (`predates the checksum trailer …`) |

**Correction to the brief.** The task brief said "no payload CRC". That was true of the
original v1 layout and is still repeated in one sentence of `CHANGELOG.md`'s 1.0.0 entry, but it
is **not** true of the code: v3+ carry a CRC-32 trailer (and the input pentest records 337
mutations with "every mid-payload flip caught"). This document records the code. The CRC is an
**integrity check, not a MAC and not a signature**: an attacker who can rewrite the entire file
can recompute it. Snapshots remain plaintext by design; there is no encryption at rest.

**Load-time guards** (`snapshot_layout_problem`, before any allocation): `node_count` 1..200 M;
`name_chars` ≤ 4,000,000,000; `root_len` ≤ 32,768; file size must be large enough for the
declared structure plus the trailer/checkpoint/provenance fixed prefix. Truncation, a version
byte flipped to 1/2, a declared-count lie and a mid-payload flip all exit non-zero with a named
message (final review; selftests `snapshot/downgrade-v*`, `snapshot/truncated`,
`snapshot/provenance-v5` etc.).

**Save semantics.** Directories store own size/alloc as 0 ("own size only"); load rebuilds
aggregates. `--usn`/`refresh` can store a journal checkpoint; a zero checkpoint means "none".
The writer streams nodes through a 65,536-record batch, so it never materialises a second full
copy of the tree.

---

## 6. HTTP server and embedded UI

### 6.1 Binding and privilege

- Default: `serve` binds **`127.0.0.1`**, port **0** (OS-chosen, printed; `--port N` pins it,
  `--port` range 1-65535 or 0). No fixed default port; multiple RDS/AVD sessions do not
  collide.
- Current working tree: a non-loopback `--bind` is refused unless machine policy sets
  `allow-bind=true` (`policy key 'allow-bind' denies binding to …`, exit 2) **and** a token is
  present; `--no-token` on loopback is allowed with a warning. The release payload lacks the
  policy check but enforces the token rule: `serve --bind 0.0.0.0 --no-token` → exit 2
  `refusing to listen on 0.0.0.0 without --token.`
- Listener is `AF_INET`; `SO_EXCLUSIVEADDRUSE`; `listen(128)`. No TLS, no HTTP/2, no chunked
  bodies; HTTP/1.1 keep-alive honours `Connection: close` with an idle timeout, and the three static UI assets are served gzip-coded when `Accept-Encoding: gzip` (identity otherwise, per-representation ETags).
- `--open`/`--browser` launches Edge/Chrome with the loopback URL; that is a browser process,
  not a network client in Volundex.

### 6.2 Token model

- If no `--token` and not `--no-token`: generate a 32-hex-character token from
  `std::random_device` (`src/main.cpp`), per process. Never written to disk; kept in process
  memory. Printed in the banner: `http://127.0.0.1:<port>/?token=...`. The browser that Volundex
  starts itself gets `/?key=...` instead: a key that works once, within two minutes, and is
  answered with the cookie and a redirect to `/`.
- Accepted on API routes as `Authorization: Bearer <token>` (scheme case-insensitive) or a
  cookie named `volundex_token_<port>` or `volundex_token`. The Cookie header is parsed into `;`-separated, trimmed `name=value`
  pairs and only those exact names count (`xvolundex_token=` and
  `other=volundex_token=` do not authenticate; S5-14). `GET /?token=` sets
  `Set-Cookie: volundex_token_<port>=…; Path=/; HttpOnly; SameSite=Strict`; `?token=` is **not**
  consulted on other routes, so deep links do not leak it into history.
- Constant-time comparison (`token_equal`).
- **Unauthenticated entry points** (`unauthenticated_entry`): `/`, `/app.js`, `/styles.css`,
  `/favicon.ico`, `/icon.svg`, `/healthz`. They return UI shell/static assets/liveness only; every
  `/api/v1/...` and `/metrics` route requires the token. `/healthz` returns `{"ok":true}`.
- No user accounts, no roles, no persistent credentials.

### 6.3 Browser gates (checked before the body is read)

| Check | Result on failure |
|---|---|
| `Host` must be `127.0.0.1`, `localhost` or `[::1]` with the bound port (port optional for Host) | 421 `unexpected Host header` |
| `Origin` (if present) must parse to a loopback authority with the exact bound port | 403 `cross-origin request rejected` |
| `Sec-Fetch-Site: cross-site` | 403 `cross-site request rejected` |
| POST `Content-Type` MIME essence must be exactly `application/json` | 415 |
| Token (unless entry point above) | 401 `unauthorized` |

Responses carry `Content-Security-Policy: default-src 'none'; script-src 'self';
style-src 'self'; img-src 'self' data:; font-src 'none'; connect-src 'self';
base-uri 'none'; form-action 'none'; frame-ancestors 'none'; object-src 'none'` on all routes. Static assets use private revalidation. API responses use no-store. P-06 (`Host: [::1]:port` 421) remains open Info; see THREAT-MODEL.

### 6.4 Concurrency and resource bounds (`http.cpp`)

| Bound | Value | Effect |
|---|---|---|
| Main worker pool | default 16, clamp 1..64 | Fixed threads; idle sockets cannot grow memory per connection. |
| `/healthz` fast lane | 2 dedicated workers, own queue | Health stays answerable when the main pool is parked. |
| Connection cap | 128 across both lanes | Overflow is closed with `503 {"error":"server busy"}`. |
| Header deadline | 5,000 ms wall clock via `select()` | Slowloris header trickle is bounded (P-02 fix). |
| Body deadline | 30,000 ms via `select()` | Large legitimate bodies allowed. |
| Max header | 64 KiB (+ at most one 16 KiB read tolerance) | Excess is refused without parsing. |
| Max body | 64 MiB | `Content-Length` above this is refused. |
| Socket timeouts | `SO_RCVTIMEO`/`SO_SNDTIMEO` 30 s | Bounds stuck accept/read/write. |

Each request is served by one pool worker; each API scan runs on its own detached thread
(`std::thread([job]{ run_job(job); }).detach()`), not on the worker. A scan's tree is held in
the `ScanRegistry` (≤12 entries). API handlers are wrapped so a parser exception returns 500
rather than terminating.

### 6.5 Embedded UI

`cmake/embed_assets.cmake` reads `web/index.html`, `web/app.js`, `web/styles.css` at configure
time and emits `build/gen/assets.cpp` + `assets.h` (byte arrays + MIME + exact-path table).
`http.cpp` routes exact literal paths to that table; a request for `/../../etc/passwd` matches
nothing and returns 404 — there is no path concatenation or filesystem lookup to escape. The
SBOM lists `web/*` as the `volundex-ui-assets` component and verifies their hashes.

---

## 7. Report writers and consumers

All writers take a `const Tree&` and stream the result; none mutates the tree or spawns a
process. Formats (current CLI help and `report.h`): **CSV, JSON, HTML, PDF, XLSX, XLS (BIFF),
XML, RTF, SQLite, fixed-width text**; `export --view` produces standalone view lists in
CSV/JSON/TXT/HTML; `chart` writes BMP or PNG (JPEG/GIF refused by name); `zip` packs
CSV/JSON/TXT/HTML into one `.zip`; `print` sends text or a PDF to a printer/PDF queue; and
`export` supports `--format xlsx --sheet NAME`/`--sheets A,B` for XLSX named sheets plus
`--append` to splice a new sheet into an existing `.xlsx` (legacy `.xls` refuses true append
by name). Detail columns
(`md5`, `sha256`, `link`, `pathlen`, `created`, `compr`, `saved`, `acl`, `hardlinks`,
`fileversion`/`filedesc`, `itemtype`/`cameramodel`) are resolved lazily per export. The
extension and age views (`by_extension`/`by_age` in `tree.cpp`) count zero-byte files: they
contribute 0 bytes and 1 file to their extension group and age bucket (mtime ≤ 0 lands in
`older`); they are not skipped (`view/zero-extensions`, `view/zero-age` selftests). The API
`/api/v1/scans/{id}/ages?bounds=...` custom-bounds path applies the same rule and counts
zero-byte files in a band (`api/ages-custom-bounds-zero-byte` selftest).
HTML/XML/RTF/CSV/XLSX/XLS escaping is covered by the input pentest (formula-injection
defence: cells starting with `=` are prefixed with `'`; XLSX uses inline text, never formulas;
HTML escapes `& < '`; RTF escapes braces/backslashes). No report writer executes or interprets
a scanned name; the only parser of scanned bytes is the ZIP reader (bounded deflate) used by
content search and the snapshot loader.

---

## 8. Settings and machine policy

- **User settings** (`runsettings.cpp`): `%LOCALAPPDATA%\Volundex\settings.json`; written only
  by `volundex settings import --apply` (or `settings export --out`). `settings init/check/
  export/import/reset`; `--settings FILE` per run; strict JSON with `//` comments, unknown
  keys/wrong types refused with key + byte offset; the file is data, nothing is executed.
  Fields: targets, engine, threads, priority, exclude, only-*, include-meta, follow-reparse,
  no-dedupe, export block, schedule-minutes, log-level, eventlog.
- **Policy** (current working tree; `runsettings.cpp::policy_load` / `policy_resolve`):
  machine floor from `HKLM\SOFTWARE\Policies\Volundex` registry values (REG_SZ/REG_DWORD) and
  `%ProgramFiles%\Volundex\policy.json`; registry wins over the file on the same key. Keys:
  engine, threads, priority, exclude, only-ext, only-newer, only-owner, only-archive-bit,
  max-depth, eventlog, schedule-minutes, allow-bind. Unknown keys/wrong types/malformed JSON
  are a hard error (fail closed, exit 2). Precedence: policy > CLI/user settings > defaults; a
  conflicting CLI/`--settings` value is refused, not silently ignored. `allow-bind` defaults to
  false (loopback only).
  **State:** the engine is in the working tree and the 2026-12-22 `dist/` payload (22 `policy/*` checks on both `build-cli/volundex.exe` and `build2/volundex.exe`; the previous 2026-12-14 21:15 payload had 15). `docs\POLICY.md` is the
  contract; `docs\ENTERPRISE-DEPLOYMENT.md` §4 and `deployment/intune/policy.example.json` were updated
  to match it (they previously described a never-implemented `ProgramData` design). Verify with
  `volundex settings show --json` on the rebuilt binary and `volundex serve --bind 0.0.0.0` refusing with exit 2.
- **Restricted mode** (`main.cpp`): `--restricted-mode` or `VOLUNDEX_RESTRICTED=1` (CLI/env only, no policy key) refuses schedule create/remove, context-menu, `--register-source`, settings import/reset/init, exclude edits, search-template edits and history appends with exit 2; scans and report output still run (8 `restricted/*` checks).
- **log-level** (`audit.cpp`, `main.cpp`): validated/stored and **has a real consumer** — `log_set_level` drives a timestamped stderr stream (`YYYY-MM-DDTHH:MM:SSZ [level] message`), default `warn`, `--log-level` wins over the settings key; 21 `loglevel/*` checks. `audit.cpp` also writes the API audit log (JSON Lines to `%LOCALAPPDATA%\Volundex\audit.log`, 8 MiB × 3 rotation, token redacted); `serve` audits `scan.start`, `snapshot.write`, `scan.delete`, `auth.failure`, `request.rejected`, `bind.listen/refused/failed`, and CLI `settings.change`. With `eventlog: true` each audit/serve event also writes Application log source `Volundex`, **Event ID 1002** (48 `audit/*` checks).
- **Profiles** (`profile.cpp`): `--profile FILE`, same field schema; `profile init/check`.

## 9. History, events and scheduler

- **History** (`history.cpp`): one TSV line per completed **CLI or API** scan at
  `%LOCALAPPDATA%\Volundex\history.tsv`; columns `root, unix_time, size, allocated, files,
  folders`; backslash/tab/newline escaped; capped at 5,000 lines (oldest quarter dropped on
  rewrite). Disable with `--no-history` or `VOLUNDEX_NO_HISTORY=1/true/yes/on` (`serve --no-history` covers API scans). Reads (`volundex history`, `/api/v1/scans/{id}/history`) are unaffected when
  writes are disabled. No history file is created by a read or a disabled scan.
- **Event Log** (`eventlog.cpp`): `volundex --register-source` (elevated) creates
  `HKLM\SYSTEM\CurrentControlSet\Services\EventLog\Application\Volundex` with
  `EventMessageFile=<full exe path>` and `TypesSupported=7`; unelevated refusal is verified
  (Win32 5). When settings/policy set `eventlog: true`, a failed scan writes **Event ID 1001,
  type Error, source `Volundex`** to the Application log, and audit/serve events (mutating API
  actions, 401/403/415/421, bind listen/refused/failed, failed serve requests) write **Event ID
  1002** (Warning for rejections, Error for bind failures, Information otherwise). If the source
  is not registered, the message text gets a suffix saying so. The installers do not register
  the source and do not remove it. Both 1001 and 1002 live entries are UNVERIFIED without elevation.
- **Scheduler** (`main.cpp`): `volundex schedule` writes a JSON plan to
  `%LOCALAPPDATA%\Volundex\tasks\<slug>.json` and calls `schtasks /create` with a generated XML
  (`scheduled-task.xml` in the data directory); `LogonType InteractiveToken`,
  `RunLevel LeastPrivilege`, per-user, only while that user is signed in. Plans can carry
  `--export FORMAT --out FILE` or `--export-dir DIR [--keep N] [--date-names]`, `--every
  MINUTES` (TimeTrigger repetition 1–10080), and `--run-now` executes a saved plan in
  process. `--remove` deletes the task and its plan, including a dry-run plan that was never
  registered. It is not a fleet mechanism; Intune proactive remediations are the fleet route.
- **Service host** (`main.cpp`): `volundex service install [--token FILE] [--port N]`
  registers the service `Volundex` (`"<exe>" service run`) via `CreateServiceW`, creates the
  service key with restrictive `SECURITY_ATTRIBUTES` from `kServiceKeySddl`
  (`D:P(A;;GA;;;SY)(A;;GA;;;BA)`), verifies `RegSetKeySecurity` **before** storing the
  token/port in `HKLM\SYSTEM\CurrentControlSet\Services\Volundex\Environment` (failure deletes
  the service), and creates the `%ProgramData%\Volundex\service-token.txt` fallback via
  `CreateFileW` with the protected `D:P(A;;FA;;;SY)(A;;FA;;;BA)` DACL; an existing token file
  gets the same DACL enforced with `SetFileSecurityW` before any token byte is rewritten; on
  startup the service re-applies that DACL with `service_secure_token_file()` right after
  `service_token_from_file()` reads a valid existing token, and if re-securing fails it mints a
  fresh token and rewrites the file (enforcing the DACL, or clearing the token and taking the
  fresh-token path);
  `service run` calls
  `StartServiceCtrlDispatcherW`, reports `SERVICE_RUNNING` and serves loopback HTTP with the
  token; `uninstall` stops/deletes the service and deletes the token file after `DeleteService`
  succeeds; `status` is read-only. Install, uninstall,
  the elevated key-ACL path and the SCM run path require elevation and are UNVERIFIED. The
  installers do not create a service. The source-reading static service selftests skip
  (`skipped: src/main.cpp not beside the binary`) when only the binary is shipped.

---

## 10. Threading model

| Thread(s) | Count | Work |
|---|---|---|
| Main | 1 | Parse, policy/settings, run one-shot command, own the `Tree`. |
| Walker workers | `threads` (default hardware, clamp 1..64) | Pop directories, `NtQueryDirectoryFile`, append nodes under the arena mutex. |
| MFT reader | 1 | Sequential extent reads and parsing inline. |
| HTTP accept | 1 | `accept()`, classify `/healthz`, enqueue or 503. |
| HTTP main workers | 16 (clamp 1..64) | Parse, gate, route, serialise; one request per connection. |
| HTTP healthz workers | 2 | Only `GET /healthz` connections. |
| API scan jobs | 1 detached thread per running scan | `scan_dispatch`; registry keeps ≤12 jobs. |

Shared state: `ScanStats` counters are relaxed atomics; `Tree` appends are mutex-guarded during
a scan; finished trees are immutable and only read; cancellation is a single atomic checked
between directories; the `ScanRegistry` map is mutex-guarded and returns `shared_ptr<ScanJob>`.
The HTTP server's `running_`/`port_`/`listen_` are atomics. No global mutable state carries a
tree between runs.

## 11. Memory model

Per-node in memory: **128 B** (working tree and 2026-12-22 dist payload; older 17:53 payload 120 B); names are 2 B per UTF-16 code unit in a separate blob; a snapshot is 48 B/node plus
names, 16 B details (v6), 16 B provenance (v5+), 20 B checkpoint (v4+), 4 B CRC. `std::vector` growth doubles, so a
resize momentarily holds the old and new arena (~1.5× peak at the new size). The CLI holds one
tree; `serve` retains up to 12 `ScanJob`s, so its memory can be up to ~12 large trees plus
queries.

Table from `docs/ENTERPRISE-DEPLOYMENT.md` §6 (the 131.8 B/entry budget was measured on the
120-byte build; the 128-byte column is the arithmetic consequence, not a re-measurement):

| Entries | Node array × 128 B | Resident budget at measured 131.8 B/entry (120-byte build) |
|---|---:|---:|
| 500 k | 64,000,000 B (61.0 MiB) | ~66 MB |
| 2 M | 256,000,000 B (244.1 MiB) | ~264 MB |
| 2.36 M | 302 MB | ~311 MB |
| 3.38 M (measured) | 433 MB | **425 MiB measured** (131.8 B/node) |

The 131.8 B/entry figure is from `docs/UI-PERF.md` (measured on a 3.38 M-node scan, 425 MiB);
the 120 B and 128 B node sizes are measured by the probe. Resident at 128 B/entry has **not**
been re-measured; expect roughly +8 MB per 1 M nodes over the table and measure before quoting
a new budget. A transient `/top` query added ~200 MB at peak in the measured run. Exports and
snapshots stream; they do not hold a second tree.

## 12. Invariants and extension points

**Invariants (enforced in code; see Evidence):**

1. **Read-only by construction.** Walk opens directories read-only and never file content;
   MFT opens the volume `GENERIC_READ`; ZIP/VHD readers open read-only; content/metadata search
   opens files `GENERIC_READ` and only returns paths/metadata. Writes exist only to: the data
   directory (settings, history, snapshots, shares.json, search-templates.json, tasks/*.json,
   scheduled-task.xml, audit.log), a user-named export/snapshot path, and selftest temporary
   fixtures. Optional VSS creation/deletion and service registration are explicit elevated
   commands (`--vss-create`, `service install|uninstall`), not scan-path writes. No
   delete/move/rename of a scanned file exists outside selftests; product deletions are
   limited to its own data files (audit rotation, schedule plan removal, stored template
   removal) and explicit elevated service/VSS objects. The `doctor` write probe is a
   create/delete in the data directory.
2. **No automatic network egress.** Imports: `WS2_32`, `NETAPI32`, `ADVAPI32`, `SHELL32`,
   `GDI32`, `KERNEL32`, `USER32`, `ole32`, `VSSAPI`, `WINSPOOL`, and 13 UCRT `api-ms-*` sets;
   **no** `wininet`, `winhttp`, `urlmon`, `dnsapi`, `bcrypt`. `WS2_32` is the listener plus the
   selftest loopback client; `NETAPI32` is `NetShareEnum` for `volundex shares [--remote HOST]`
   and CLI UNC-target scans are the outbound-capable SMB paths (both user-invoked with the
   current logon; the HTTP API refuses UNC); `VSSAPI` enumerates and, only with `--vss-create`,
   creates/deletes a local shadow copy. `serve` never connects out.
3. **Single static binary.** `-static -static-libgcc -static-libstdc++ -s`; no VC++ runtime, no
   third-party libraries, no web directory at runtime. The non-MSVC build also passes
   `-mguard=cf -fstack-protector-strong` to compiles and `-mguard=cf` to the link line (both
   probed with `check_cxx_compiler_flag`); the PE load config carries the GuardCF function
   table (`GuardFlags 0x10500`, 1,334 entries) and a stack cookie.
4. **No service, driver, shell extension or auto-start from the installers.** Installers
   register files, ARP, shortcuts and optional PATH only. `volundex service install` registers
   the Windows service `Volundex` only when an administrator runs it explicitly.
5. **Fail closed.** Routable bind without policy+token → exit 2; UNC in the API, device/drive-relative
   targets → refused (CLI accepts plain UNC by design); snapshot outside the snapshot directory → 400; unsupported snapshot
   version → error; MFT without elevation → error; VSS create and service install/run without elevation → exit 2;
   malformed policy/settings → exit 2; `--restricted-mode`/`VOLUNDEX_RESTRICTED=1` refuses admin edits → exit 2.
6. **Path writes from the API are confined** to `<data_dir>\snapshots` (lexical containment,
   whole base including trailing separator; `..`, UNC, device and drive-relative forms refused;
   raw names ending in a separator refused; reserved names incl. `CONIN$`/`CONOUT$`/`CLOCK$`
   and superscript/space forms such as `COM¹.volundex`/`NUL .volundex` after stem normalisation
   refused; a subdirectory must already exist).
   Note: `GetFullPathNameW` does not resolve reparse points; a junction created inside the
   snapshot directory by a principal with write access there would redirect a write. The
   directory lives in the user's profile, so this is same-user unless the data directory is
   relocated to a shared writable location.
7. **Every limit is named and tested.** Header/body/conn/worker/deadline, zip limits, depth cap
   4096, snapshot node/name/root caps, worker clamps, 64 KiB error cap. `volundex selftest`
   compiles into the product and covers core, snapshot, query, zip, MFT, API, settings/policy,
   eventlog and more.

**Extension points (and the cost of each):**

| Add… | Where | What must be updated |
|---|---|---|
| An engine | A branch in `scan_dispatch` implementing `ScanOptions`/`Tree`/`ScanStats`/`ScanResult` | `engine` validation in `profile.cpp`/`main.cpp`, `ScanResult::engine_used`, selftests, docs, and (if it opens new OS handles) the import/egress statement. |
| A report format | `report.cpp` + dispatch in `main.cpp` | `report.h` declaration, format validation, HTML/CSV escaping tests, SBOM unchanged (no new lib). |
| An API route | `register_api` in `api.cpp` | `auth(...)` wrapper, `api_preflight` gate, error-cap tests, doc update, threat-model review. |
| A settings/policy key | `runsettings.cpp` schema + check + apply + policy lists | Settings and policy parsers, `--settings` conflict logic, doctor `settings show`, selftests; unknown-key refusal is strict. |
| A new import/DLL | `CMakeLists.txt` link line | Re-run `llvm-objdump -p`; if it can reach the network, the no-egress invariant is broken and the doc/SOC runbook must change. |

---

## 13. Known architectural limits (not defects)

- Windows x64 only; ARM64 not supported in 1.x. 32-bit Windows is refused by both installers.
- No encryption at rest or in transit; no TLS by design (loopback default). Snapshots/exports
  are plaintext; confidentiality is delegated to ACLs/BitLocker and to not binding routably.
- No user accounts/roles; the token is one shared per-process secret. Any local process that
  can read the same user's memory/environment can use it; loopback is not per-user isolation.
- Local audit log only (`%LOCALAPPDATA%\Volundex\audit.log`, JSON Lines, 8 MiB × 3 rotation, token redacted); it is plaintext, not tamper-evident and not shipped off-host. `--log-level` drives a real stderr diagnostic stream (default `warn`); Event Log 1001 (failed CLI scan) and 1002 (audit/serve events) require `eventlog: true` and a registered source (`volundex --register-source`, elevated).
- No auto-update; no telemetry; no central policy push (policy file/registry is read locally).
- The MFT engine, VSS snapshots, the service host and the installers can only be tested elevated.
  CI cannot do that; three scripts in `deployment/` do, per package set ([RELEASE-RUN.md](RELEASE-RUN.md) §7).
- Multi-language UI is partial: 5 locales (en/nl/de/fr/es) cover web chrome only (855 keys).
- ZIP/VHD/snapshot/content parsers are hand-written and covered by synthetic tests, not by a fuzzing
  harness or an external pen test (see THREAT-MODEL residual risks).

---

## 14. Evidence

Run from the repository root in Git Bash; the MSYS
shell is not the toolchain PATH, so the absolute tool paths below were used. Date: 2026-12-14, ~18:14 CET;
release evidence re-measured 2026-12-18. Toolchain: `C:/work/tools/re/toolchain/llvm-mingw-20261104-ucrt-x86_64/bin/`
and `C:/work/tools/wix314/dark.exe`.

| Claim | Command | Observed |
|---|---|---|
| Selftest (dist payload) | `./build2/volundex.exe selftest \| tail -1; echo $?` | `ALL TESTS PASSED`, exit 0; `grep -c '^PASS'` = 1428, `^FAIL` = 0 (2026-12-22 payload; same as build-cli) |
| Selftest (working tree) | `./build-cli/volundex.exe selftest ...` | `ALL TESTS PASSED`, exit 0; 1428 PASS / 0 FAIL (2026-12-22) |
| Version | `./build-cli/volundex.exe --version` | `Volundex 1.0.0` |
| Static, no runtime | `./build-cli/volundex.exe doctor` | `product Volundex 1.0.0 (x64, static, no runtime dependencies)`; `size 5.4 MiB (6240256 bytes)` |
| Binary size / hash | `stat -c %s build-cli/volundex.exe`; `sha256sum build-cli/volundex.exe` | 6,240,256 B; `d07a07d5a244a60cdd2d4a6f95198f5558eef22c51090e2a2265639b7d745c5d` |
| PE load config | `llvm-readobj --coff-load-config build-cli/volundex.exe` | `GuardFlags 0x10500`; `GuardCFFunctionCount: 1334`; non-null `GuardCFCheckFunction` and `GuardCFDispatchFunctionPointer` |
| Source lines | `wc -l src/*.cpp src/*.h` | 61,723 total (42 .cpp + 34 .h = 76 files; 56,945 .cpp + 4,778 .h) |
| Imports (no egress) | `llvm-objdump -p build-cli/volundex.exe \| grep 'DLL Name'` | 10 system DLLs + 13 UCRT api-ms sets; no wininet/winhttp/urlmon/dnsapi/bcrypt (`grep -iE` → none) |
| Import list (exact) | same | `ADVAPI32 api-ms-win-crt-* (13) GDI32 KERNEL32 NETAPI32 ole32 SHELL32 USER32 VSSAPI WINSPOOL WS2_32` |
| sizeof(Node) working tree | compile `probe2.cpp` with `clang++ -std=c++20 -I src` and run | `sizeof=128`; offsets `parent=0 … slack=120` |
| sizeof(Node) dist payload | same probe against `src/common.h` (dist built from same header) | 128 (the 120-byte node predates per-node `errors`) |
| Snapshot version per binary | `./build2/volundex.exe snapshot <dir> --out b2.volundex --no-history` then `od -An -tu4 -j8 -N4 b2.volundex`; same with `build-cli` | build2 = 5, build-cli = 5 |
| Snapshot header/layout | `sed -n '1,60p' src/snapshot.cpp`; `grep -n 'kSnapshotVersion\|kMinSnapshotVersion' src/snapshot.cpp` | header comments; `kMinSnapshotVersion = 3`, `kSnapshotVersion = 6`; CRC-32 trailer v3+ |
| CRC tamper evidence | `docs/SECURITY-PENTEST-INPUT.md` §What held | 337 mutated copies, mid-payload flips `snapshot checksum mismatch` |
| Auth gates | start `./build-cli/volundex.exe serve --port 8931 --token testtoken123`, then `curl -s -o /dev/null -w '%{http_code}'` on `/healthz`, `/api/v1/meta` (no auth, Bearer, `?token=`, bad Origin, bad Host, cross-site, POST without JSON) | `200, 401, 200, 401, 403, 421, 403, 415` |
| Routable bind refusal | `./build-cli/volundex.exe serve --bind 0.0.0.0 --no-token --port 8999` | exit 2, `error: policy key 'allow-bind' denies binding to 0.0.0.0.` |
| Event source refusal | `./build-cli/volundex.exe --register-source` | exit 1, `cannot create HKLM\SYSTEM\CurrentControlSet\Services\EventLog\Application\Volundex (Win32 5); an elevated shell is required` |
| History path/columns/cap | `sed -n '1,30p' src/history.cpp`; `grep -n 'kMaxLines' src/history.cpp` | path, columns, `kMaxLines = 5000` |
| History CLI + API | `grep -rn 'history_append' src/*.cpp`; `volundex selftest` → `audit/api-history-row` | `src/main.cpp` CLI, `src/api.cpp` `run_job()` API scans |
| Audit log | `grep -rn 'audit_emit' src/main.cpp src/api.cpp`; `volundex selftest` → `audit/*` (48 checks) | JSON Lines `%LOCALAPPDATA%\Volundex\audit.log`, 8 MiB max, 3 files, token redacted, Event ID 1002 mirror |
| `log-level` consumer | `grep -rn 'log_set_level' src/*.cpp`; `./build-cli/volundex.exe scan src --log-level debug` | stderr `2026-12-14T… [debug] scan: log-level=debug`, `[info] scan: starting/done`; invalid value exits 2 |
| Policy sources/keys | `sed -n '125,200p' src/runsettings.h`; `sed -n '1008,1040p' src/runsettings.cpp` | HKLM\SOFTWARE\Policies\Volundex + `%ProgramFiles%\Volundex\policy.json`; key list |
| New feature selftests | `./build-cli/volundex.exe selftest \| grep -c ...` | `column/` 17, `compression/` 1, `content/` 50, `vss/` 71, `source/` 7, `service/` 28, `shares/saved-*` 18, `find/template*` 7, `restricted/` 8, `schedule/` 23, `web/` 8, `policy/` 22 |
| Historical follow-up selftests | `./build-cli/volundex.exe selftest \| grep -E 'api/scan-engine-bogus-400\|api/ages-custom-bounds-zero-byte\|snapshot/confined-\|exit/scan-fail\|service/(token-file-\|uninstall-token-file-static)'` | 25 checks PASS: API engine 400, ages bounds zero-byte, 14 snapshot component/name rules (incl. superscript/space reserved-name normalisation), exit-code classes, token-file SDDL/DACL/reuse re-secure/order and uninstall delete |
| Sweep 5 API/CLI checks (source) | `grep -n 'must be an array of strings\|node id must be\|bounds accepts at most\|no such scan' src/api.cpp`; `grep -n 'must be an integer\|--keep must be one of\|unknown command\|the json export needs an output path' src/main.cpp` | error paths and selftest cases for S5-01..S5-16 present in source (`api/*`, `cli/*`); not re-run for this doc edit — see `docs/SWEEP5-FINDINGS.md` and `CHANGELOG.md` |
| VSS/service unelevated refusals | `./build-cli/volundex.exe scan src --vss-create`; `service install`; `service run`; `service status` | exit 2 for create/install/run; `service Volundex: not installed` |
| Snapshot v6 writer | `./build-cli/volundex.exe snapshot src --out s.volundex --no-history --quiet`; `od -An -tu4 -j8 -N4 s.volundex` | `6` |
| Restricted mode | `./build-cli/volundex.exe schedule --path src --restricted-mode` | exit 2, `restricted mode: modifying scheduled tasks is disabled` |
| Read-only opens | `grep -rn 'GENERIC_WRITE\|CreateFileW' src/walk.cpp src/mft.cpp src/vhd.cpp` | walker `FILE_LIST_DIRECTORY`; volume/image `GENERIC_READ`; writes only in selftests/data paths |
| HTTP bounds | `grep -n 'kMaxHeader\|kMaxBody\|kMaxWorkers\|kMaxConns\|kRequestDeadlineMs\|kHeaderDeadlineMs\|kHealthzWorkers' src/http.cpp` | 64 KiB, 64 MiB, 64, 128, 30000 ms, 5000 ms, 2 |
| Snapshot caps | `grep -n 'kMaxNodes\|kMaxNameChars\|kMaxRoot' src/snapshot.cpp` | 200,000,000; 4,000,000,000; 32,768 |
| SBOM | `python3 tools/sbom.py --verify` | passes for ten files, sizes and SHA-256 match; exit 0 (2026-12-22) |

The `deployment\Release.ps1` run that built the current `dist/`, the status of elevated acceptance for those packages and the remaining open items are recorded in one place: [RELEASE-RUN.md](RELEASE-RUN.md) §0 (current) and §7 (history); transcript release-run.log.

The MFT engine, VSS snapshots and Event Log writes are measured elevated per package set
([RELEASE-RUN.md](RELEASE-RUN.md) §7). **UNVERIFIED:** 1.0.1 upgrade; Intune tenant deployment; resident memory at the 128-byte node
size; performance figures quoted from `README.md`/`BENCHMARK-TREESIZE.md`/`UI-PERF.md` (not
re-run here).
