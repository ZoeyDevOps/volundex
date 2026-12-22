# Volundex 1.0.0 — Threat model

**Scope.** Volundex 1.0.0, Windows x64: the single static `volundex.exe`, its CLI, loopback HTTP
API, embedded UI, snapshot/report readers and writers, and the per-machine MSI/NSIS packages.
**Method:** STRIDE over four trust boundaries, tied to the closed findings in
`docs/SECURITY-PENTEST-{API,INPUT,LOCAL}.md` and `docs/FINAL-REVIEW.md`, plus the residual risks
that remain. No certification or external penetration test is claimed.

## 1. Assets, attacker and assumptions

| Asset | Why it matters |
|---|---|
| Scanned metadata (names, paths, sizes, owners, timestamps) | Reveals project, user and software inventory; personal data when paths identify people. |
| Snapshots and exports (`.volundex`, CSV, JSON, HTML, PDF, XLSX, XML, SQLite, RTF, text) | Persist the inventory in plaintext at a user-named or API-chosen path. |
| API session token | Grants read access to every scanned tree and the ability to start scans and write snapshots inside the snapshot directory. |
| Filesystem outside the snapshot directory | Must never be written by the API; the product promises read-only scan behavior. |
| `history.tsv` | Records root path, time and totals of every CLI **and API** scan; survives uninstall. |
| Saved local config | `%LOCALAPPDATA%\Volundex\shares.json` (UNC share list), `search-templates.json` (saved queries), `tasks\*.json` (scheduled scan/export plans), `settings.json`; plaintext, user-owned. |
| Service token/port (optional) | `volundex service install` registers a LocalSystem service and stores the API token and port in `HKLM\SYSTEM\CurrentControlSet\Services\Volundex\Environment` (plaintext). The service key is created with a restrictive `SECURITY_ATTRIBUTES` from `kServiceKeySddl` (`D:P(A;;GA;;;SY)(A;;GA;;;BA)`) and `RegSetKeySecurity` is verified **before** the `Environment` value is written; any failure deletes the service again (exit 2). The `%ProgramData%\Volundex\service-token.txt` fallback is created via `CreateFileW` with `SECURITY_ATTRIBUTES` SDDL `D:P(A;;FA;;;SY)(A;;FA;;;BA)`, so token bytes never exist under the inherited Users-read ACL. An existing fallback file from an older build has the same DACL enforced with `SetFileSecurityW` before any token byte is rewritten (`CREATE_ALWAYS` keeps an existing file's DACL); when `service run` reuses a valid token file, `service_secure_token_file()` re-applies the same DACL right after `service_token_from_file()` succeeds, and if that fails a fresh token is minted and `service_write_token_file()` rewrites the file (enforcing the DACL, or clearing the token and taking the fresh-token path), and `service uninstall` deletes the token file after `DeleteService` succeeds. Install, key ACL and uninstall are verified elevated ([RELEASE-RUN.md](RELEASE-RUN.md) §7); unelevated selftests pin both SDDL constants, the fresh and pre-existing file DACL, the call order, the reuse re-secure and the uninstall delete (`service/key-sddl`, `service/token-file-sddl`, `service/token-file-dacl`, `service/token-file-dacl-existing`, `service/token-file-dacl-resecured-existing`, `service/token-file-acl-order-static`, `service/token-file-resecure-order-static`, `service/uninstall-token-file-static`); the source-reading static checks skip with `skipped: src/main.cpp not beside the binary` when only the binary is shipped. |
| Program files, HKLM ARP entry, PATH, Event Log source key | Installer/system integrity; must not be silently modified by a non-admin user. |
| Availability of the local UI/API | A local user/process can deny it; a disk scan is also I/O load. |

**Assumed attacker (in scope):** a local unprivileged user or process on the same machine; a
web page in the user's browser (CSRF/DNS rebinding); a malicious archive, snapshot, VHD/VHDX
or settings/policy file supplied to Volundex; a local user who can launch the installer or write
their own profile.

**Out of scope (stated):** remote unauthenticated attacker (no routable listener by default),
a local administrator who can already read the disk/registry, kernel-level malware, physical
access, supply-chain compromise of the compiler/toolchain, and side channels (timing of scans).
Loopback is **not** per-user isolation on Windows: a token is required for that reason, but a
same-user process can read the token from the console/URL or process memory.

## 2. Trust boundaries

```
  B1 local user/process/browser  <--loopback HTTP-->  volundex.exe serve (API token)
  B2 hostile file bytes (zip / .volundex / VHD / settings / policy) --> parser
  B3 unprivileged local user <--UAC/elevation--> installer / uninstaller / MFT volume handle
  B4 API/CLI path arguments --> filesystem writes (snapshot dir, export path, log/history)
```

### B1 — Local user → loopback HTTP API

| STRIDE | Threat | Control (evidence) | Residual / status |
|---|---|---|---|
| S | Another local user or a browser page drives the API | Per-process 32-hex token from `std::random_device`; `Bearer` or `HttpOnly; SameSite=Strict` cookie (`volundex_token_<port>`, or `volundex_token` from scripts, matched by exact cookie name from `;`-separated trimmed pairs — `xvolundex_token=`/`other=volundex_token=` do not authenticate, S5-14); constant-time compare; `Host` 421, `Origin` 403, `Sec-Fetch-Site: cross-site` 403, POST `Content-Type` 415; token not accepted as `?token=` on API routes | The browser is started with a one-time key, not the token, so neither its command line nor its history holds a credential; the token is in the console banner (P-07 note); `--no-token` is allowed on loopback with a warning; any same-user process that can read the console/memory has the token. No user accounts. |
| S | Somebody makes `%ProgramData%\Volundex` before the service does and plants a token they know | The token file counts only when SYSTEM, Administrators or TrustedInstaller own both the file and its folder and neither is a link; another folder is moved aside and a protected one is made (`service/planted-*`) | None known |
| E | A browser started from an elevated Volundex has administrator rights | It is started with the ordinary token of the signed-in user's desktop; without a desktop no browser is started | With UAC off there are no lesser rights to use |
| T | API writes a file outside the snapshot dir (P-01) | `resolve_confined()` compares the whole base incl. trailing separator; `..`/UNC/device/drive-relative refused; `/diff` read side confined; P-01/P-01b/P-01c fixed and re-verified live (400 on `snapshots-PWNED`, normal save 201). Every path component (raw and resolved) ending in dot/space is refused 400 (`sub.\ok3.volundex`, `trail.volundex.`, `trail.volundex `); a raw name ending in a separator (`trail\`, `trail/`) is refused 400 instead of silently writing `trail`; `:` is allowed only as a drive prefix; reserved device names (`CON`/`PRN`/`AUX`/`NUL`/`COM1-9`/`LPT1-9`/`CONIN$`/`CONOUT$`/`CLOCK$`) are refused on any component after stem normalisation (uppercased, before the first dot, superscript digits ¹²³ folded to 1/2/3 and all spaces removed: `COM¹.volundex`, `LPT².x`, `COM³`, `NUL .volundex` → 400; `a..b.volundex` accepted); a subdirectory name must already exist under the snapshot dir, otherwise 400 `snapshot parent directory does not exist` (was 500); `..` is left to the canonicaliser for its own message; a drive-prefixed absolute path that stays under the snapshot dir is still accepted; an embedded NUL is refused 400 (no Win32 truncation alias, S5-05); raw names with control characters or any of `<`, `>`, `?`, `*`, a double quote or a vertical bar are 400 `snapshot name contains a character Windows does not allow` and raw UTF-8 over 222 bytes is 400 `snapshot name is too long` with no resolved path in the body (S5-06); 14 `snapshot/confined-*` selftests plus `api/snapshot-nul-400`, `api/snapshot-illegal-char-400`, `api/snapshot-too-long-400` | Containment is lexical (`GetFullPathNameW`); a junction inside the snapshot dir would redirect a write (same-user unless the data dir is relocated). Snapshot overwrite **inside** the dir is intended. |
| T | API silently runs a different engine than requested | `POST /api/v1/scans` validates `engine` against the closed set `auto|mft|walk` and answers 400 `engine: expected auto, mft or walk (got ...)` instead of coercing an unknown value to `auto` (`api/scan-engine-bogus-400`); the CLI `--engine` value is likewise a closed set (exit 2) | Engine choice is not a security boundary; `vhd` is selected by `--vhd`/dispatch, not by the API. |
| E | The API makes Explorer open something harmful or opens windows on somebody else's screen | `POST /scans/{id}/reveal` exists only in the app window (`serve --app`, loopback); a service or plain `serve` answers 403. The path must be a node of a finished scan (404 otherwise), and Explorer only selects the item (`SHOpenFolderAndSelectItems`); it is never opened or started | A token holder in the app session can open Explorer windows, which is what the menu does |
| R | No record of who called the API or which scan started | Local API audit log `%LOCALAPPDATA%\Volundex\audit.log` (JSON Lines: ts/action/method/path/status/remote/bytes/`token:"redacted"`; 48 `audit/*` checks); `history.tsv` records CLI **and API** scans. Optional Event Log mirror, source `Volundex`, Event ID 1002 | **Local, best-effort file**, not append-only or tamper-evident, no remote shipping; peer is `ip:port` only, no user identity; event log needs `eventlog: true` + registered source. Working-tree only until the next rebuild. |
| I | Metadata/error bodies disclose paths/cwd (P-04) | `fail()` caps errors at 240 chars; `error_detail()` echoes at most a 64-char sanitised basename; P-04 fixed and tested (`err/bad-request-no-abs-path`); snapshot name refusals (control characters, Windows-illegal characters, >222 bytes, NUL) are bounded 400s that name the rule, not the resolved directory (S5-06) | `/metrics` exposes path labels to any token holder; `/api/v1/meta` exposes computer name; token holder can read all scanned paths by design. |
| D | Slowloris / connection flood stalls the API (P-02) | 5 s header deadline, 30 s body deadline via `select()`; 16 main workers (max 64); 2 `/healthz` workers; 128 connection cap → 503; 64 MiB body cap; P-02 reproduced fixed (healthz 0.001–0.02 s with 8 tricklers; tricklers killed at 5 s) | A token holder or local process can still start large scans; registry retains ≤12 trees → memory exhaustion; API scan has no per-user quota. |
| E | API used to reach arbitrary paths/devices | `normalise_target()` refuses UNC, `\\?\UNC`, `\\.\` non-drive devices, `\??\`, drive-relative; `\\.\C:` resolves as drive root; P-03 fixed (every spelling tested); archive path must be under a scanned root; embedded NUL in any path-like value (`canonical_request_path`/`normalise_target`/`resolve_confined`) is refused 400 instead of truncating at the NUL and opening a different path (S5-05) | If `serve` runs elevated, a token holder can request an MFT scan (volume metadata). Run `serve` as a standard user unless MFT-through-API is intended. |

**API findings status:** P-01/P-01b/P-01c **fixed** (final review re-verified live);
P-02 **fixed** (deadlines, fast lane, workers); P-03 **fixed**; P-04 **fixed**; P-05 **fixed**
(bearer case-insensitive, HEAD, header-cap tolerance; lenient JSON parser retained by design —
no boundary crossed); P-06 **open, Info** (`Host: [::1]:port` returns 421; latent if
dual-stack is ever added); P-07 **partially fixed** (bearer/HEAD/header cap fixed; `/favicon`
content-type and token-in-banner/cookie-on-`?token=` documented/accepted).

**Sweep 5 hardening (2026-12-17; `docs/SWEEP5-FINDINGS.md`, source + selftests in
`src/api.cpp`).** Parser-strictness and contract fixes, no auth bypass or new boundary:
`POST /api/v1/scans` type-checks known fields when present — `excludes`/`only_ext` must be
JSON arrays of strings; `exclude_query`, `engine`, `only_newer`, `only_owner` and `snapshot`
strings; `threads` a number; `follow_reparse`, `include_meta`, `dedupe_hardlinks` and
`only_archive_bit` booleans (the `snapshot` type is checked before use); and `engine` stays the closed set
`auto|mft|walk` — so a wrong type is 400 instead of a silently dropped filter (S5-01);
`DELETE /api/v1/scans/{id}` answers 404 `no such scan` for an unknown id and removes a running
job from the registry immediately after setting `cancel` (a following GET is 404; the worker
keeps its shared ownership until it returns), S5-04; embedded NUL in path-like values is
refused 400, S5-05; illegal/overlong snapshot names are 400 with no resolved path, S5-06;
`children/{node}` and `tree?node=` require a non-empty base-10 integer in `0..4294967295`
else 400, S5-11; `Request::qi` returns the route default for non-integer/out-of-range query
numbers, S5-12; `/ages?bounds=` treats an empty token as malformed (default buckets) and
refuses >50 cuts with 400, S5-13; cookie auth matches the exact name `volundex_token_<port>` or the legacy `volundex_token`,
S5-14. The CLI likewise refuses a numeric/size/age option with no value and an integer
beyond 32-bit range with exit 2 (`--<flag> needs a value`, `--keep needs a value (newest,
oldest or none)`, `--<flag> is out of range (got "...")`) before any scan starts. The matching `api/*` selftests are listed in `CHANGELOG.md` "Sweep 5 fixes" (not
re-run for this documentation edit).

### B2 — Attacker with a crafted archive, snapshot, VHD/VHDX or settings file

| STRIDE | Threat | Control (evidence) | Residual |
|---|---|---|---|
| S | Hostile names spoof/mislead reports (F-2, F-3) | NUL/control/`..`/absolute names refused and counted (F-1/F-2); `/`→`\` rewrite kept with HTML island re-verified (F-3); per-entry warnings and `refused_entries` | Names are still displayed as data; a user who trusts a name can be misled by bidi/Unicode names (not addressed). |
| T | Tampered/truncated snapshot yields wrong totals | v3+ CRC-32 trailer; v1/v2 refused; layout guard before allocating (200 M nodes / 4e9 chars / 32 KiB root); 337 mutations in the input pentest, every mid-payload flip rejected | CRC-32 is not a MAC: a full-file rewrite can recompute it; no signature/encryption. |
| T | Hostile ZIP/VHD/VHDX/MFT/content records crash or over-allocate | ZIP: 1,000,000-entry cap, 1 GiB/entry, 256 GiB declared total, ratio 1100 above 4 MiB, 64 MiB central dir; control/NUL/`..` names refused; no extraction to disk. VHD: differencing and VHDX-with-log refused; table counts, block sizes and offsets checked before use; 20 `vhd`/`vhdx` selftests. MFT: bounds-checked attribute walk; USA fixup; runlist of `$MFT` checked against the volume; depth cap; a damaged table fails the scan; selftests `runlist/truncated-rejected`, `fixup/corrupted-sectors-rejected`, `attrs/overrun-rejected`. Content/metadata search (`src/content.cpp`, `src/metadata.cpp`): bounded 64 MiB file / 16 MiB read caps, 256-entry archive cap, CRC-32 on zip/gzip members, 50 `content/*` checks. VSS creation and service host refuse unelevated (exit 2). | No fuzzing harness; no external pen test; the VHD/VHDX success path is **UNVERIFIED**. The MFT engine crashed on a large real volume on 2026-12-19 (a stale reference, fixed with a regression test): synthetic tests alone did not find it ([RELEASE-RUN.md](RELEASE-RUN.md) §7). |
| R | Refusal provenance lost in snapshots | v5 and later store `refused_entries`, `depth_capped`, warnings (R-07 fix in the working tree and in the 2026-12-22 `dist/` payload as it was in the previous 21:15 payload — both write format 5) | A v3/v4 snapshot still has no provenance; that is a format property. |
| I | Report/HTML/CSV formula injection from names | HTML escapes `& < '`; JSON island re-verified; XML/RTF escaped; CSV prefixes leading `=` with `'`; XLSX inline text, no formulas; XLS text, no formula records; PDF/JSON/text data only | A user who opens a CSV in an old spreadsheet may still see a formula if the cell does not start with `=` after their tool's normalisation; escaping is tested, not exhaustive. |
| D | Archive/scan bombs | Entry/size/ratio/central-dir caps; ZIP header lie (4 GB / 1 KB) refused; deep chain capped at 4096 with `depth_capped` + warning (F-4); snapshot layout guard; content search reads bounded bytes; 12 retained scans | A 2 M-file scan legitimately costs hundreds of MB and minutes. Large VHD/MFT images can consume I/O; no rate limit. |
| E | Parser/format string bug executes code | No `exec`/shell from parsed content; parsers are hand-written with bounds checks; no JIT; scanned content is never loaded/executed; HTML served with strict CSP | Same caveat: memory-safety bugs in ~44 k lines of C++ are possible; mitigated by static linking/bounds/selftests but not proven by fuzzing. |

**Input findings status:** F-1/F-2/F-3/F-4 **fixed** (refused loudly / counted / escaped;
depth cap warning); F-5 **held** (4 GB header lie refused, no OOM). Deep-chain cap is now 4096
and `depth_capped:true` + warning; `--depth` above the cap is refused (F-4).

### B3 — Malicious local user against install / uninstall / elevation

| STRIDE | Threat | Control (evidence) | Residual |
|---|---|---|---|
| S | Tampered installer passed off as Volundex | Both packages are per-machine, share ProductCode `{7F37B45B-BE11-58D8-BC78-A21C1AE2E6F3}`; payload byte-identical to `build2/volundex.exe` (`d07a07d5…`, 6,240,256 B); SBOM/hashes | **Unsigned** (F-08): no Authenticode/timestamp/SmartScreen reputation; a local user can be tricked into running a repackaged installer. Pin hashes. |
| T | Non-admin modifies Program Files / ARP / PATH | MSI `ALLUSERS=1`, `ProgramFiles64Folder`, `InstallPrivileges="elevated"`; NSIS `RequestExecutionLevel admin` + `requireAdministrator`; Program Files ACLs; PATH opt-in only (`ADDLOCAL=PathFeature`, `/ADD_PATH`), machine scope; uninstall removes it | MSI Start Menu component uses an HKCU keypath (per-user marker in a per-machine package); MSI PATH write downgrades existing `REG_EXPAND_SZ` to `REG_SZ` and does not de-duplicate (F-06, documented). `PathFeature` is off by default. |
| T | Elevated temp/TOCTOU in installer | NSIS extracts `volundex-path.exe` to `$PLUGINSDIR` (random `%TEMP%\nsXXXX.tmp`) and runs it elevated; MSI custom action only sets `ARPINSTALLLOCATION`; predictable temp names exist in selftest/debug code (`volundex-selftest-dup`, `volundex-mft-debug.log`) | F-09 accepted (same-user race, Info); F-07 **open** (source temp names, selftest/debug paths — no normal scan write). |
| R | Installer actions not attributable | `msiexec /l*v` and NSIS `/LOG=` logs; no signing | No central installer audit; elevation is the OS UAC record. |
| I | Installer exposes data | Packages contain only exe/LICENSE/NOTICE/README + helper; no secrets/keys (LOCAL pentest §7) | — |
| D | Uninstall/repair breaks the app or leaves state | MSI `MajorUpgrade` `AllowSameVersionUpgrades="yes"`, `REBOOT=ReallySuppress`, ARP-modifiable (strip wired + build assertion); uninstall removes files/ARP/shortcuts/path entry | Elevated install/repair/uninstall verified live (`Installer-Battery3.ps1`; ARP row checked: `ModifyPath /I`, `InstallLocation` set, repair restores the exact binary; [RELEASE-RUN.md](RELEASE-RUN.md) §7); **1.0.1 upgrade still UNVERIFIED**; `history.tsv` survives every uninstall; snapshots kept by MSI, NSIS opt-in delete; no secure erase. |
| E | Installer grants extra privilege/persistence | No service, driver, scheduled task, shell extension, Run key in either package; shortcuts run `VolundexApp.exe` without arguments, which starts `volundex.exe` from its own folder by full path; optional machine PATH only | Per-user context-menu registration writes two HKCU keys (no admin, no DLL); `--machine` form needs elevation. `volundex schedule` creates a per-user interactive task only when invoked. `volundex service install` (separate elevated command, not the installer) creates a LocalSystem service `Volundex`, creates the service key with a restrictive `SECURITY_ATTRIBUTES` from `kServiceKeySddl` (`D:P(A;;GA;;;SY)(A;;GA;;;BA)`), verifies `RegSetKeySecurity` **before** storing the token in its `Environment` value (failure deletes the service), and the ProgramData fallback token file is created with a protected `D:P(A;;FA;;;SY)(A;;FA;;;BA)` DACL, an existing token file has that DACL enforced with `SetFileSecurityW` before any token byte is rewritten, service startup enforces the `Environment` token whenever it is valid and only re-applies the DACL to a leftover file (deleting it if that fails); without a valid `Environment` token it reuses the file's token after `service_secure_token_file()` succeeds, or mints and stores a fresh one, and `service uninstall` deletes the token file with the service, so Builtin Users can no longer read the token; `deployment/Elevated-Checks.ps1` exercises the elevated path ([RELEASE-RUN.md](RELEASE-RUN.md) §7) (`service/key-sddl`, `service/token-file-sddl`, `service/token-file-dacl`, `service/token-file-dacl-existing`, `service/token-file-dacl-resecured-existing`, `service/token-file-acl-order-static`, `service/token-file-resecure-order-static`, `service/uninstall-token-file-static`). |
| E | Outbound SMB from CLI | CLI accepts plain UNC targets (`scan`/`snapshot`/`find`/`dupes`/`history`/`schedule`/`--paths-file`) by design, using the current logon; the HTTP API still refuses UNC. `shares --remote` enumerates a named host. | A user-typed UNC path is trusted by design; monitor command lines if SMB to arbitrary hosts is not approved. |

**Local findings status:** F-01 fixed (`.wixpdb` gone); F-02 fixed (SBOM rewritten);
F-03 **fixed** (strip step wired into `build-installers.ps1` + forbidden-property assertions);
F-04 fixed (`installer/README.md` per-machine); F-05 **fixed in this truth sweep** — `docs/ENTERPRISE-DEPLOYMENT.md`
now describes the per-machine NSIS setup and current hashes (previously per-user NSIS/old-hash text); use `installer/README.md` and
`docs/ENTERPRISE-INSTALL.md` as the contract; F-06 closed as documented; F-07 open (source); F-08 open
(unsigned); F-09 accepted.

### B4 — Escaped path writes

| STRIDE | Threat | Control (evidence) | Residual |
|---|---|---|---|
| T | Snapshot write escapes `snapshots\` | P-01 fixed: `resolve_confined()` requires the full base (trailing separator), refuses `..`, UNC, `\\?\`, drive-relative; normal save 201; escape 400; `/diff` read path same check; also refuses raw names ending in a separator, reserved names after superscript/space stem normalisation (`COM¹.volundex`, `NUL .volundex`, plus `CONIN$`/`CONOUT$`/`CLOCK$`), a missing parent subdirectory (400), embedded NUL (400), control characters or Windows-illegal characters (400) and raw UTF-8 names over 222 bytes (400 `snapshot name is too long`) (S5-05/S5-06) | Lexical only (reparse points not resolved); same-user unless data dir is shared-writable. |
| T | Archive read reaches outside a scanned root | `resolve_archive_path()` requires `path_under()` a scanned root; error names the condition; pentest P-01c tested | The check is string-based on the scanned root; a junction inside a scanned tree could expose a path outside it to **read** (read-only by design). |
| T | CLI export writes where the user did not ask | CLI writes only the exact `--out`/`--snapshot` path the user typed; no template expansion; no write into a scanned tree | User-typed path is trusted by design. |
| T | `settings.json`/`policy.json` changes write behaviour | Settings are data only; export path and eventlog can be set; policy keys can force engine/threads/excludes/eventlog/max-depth/allow-bind; malformed or conflicting input is refused (exit 2) | A user can point their own export path anywhere they can write; `--log-level` drives stderr diagnostics only, not writes to a file; `--restricted-mode`/`VOLUNDEX_RESTRICTED=1` refuses admin edits but is not a security boundary. `policy.json` is in `%ProgramFiles%\Volundex` (admin-writable). |
| T | Local config/task files redirect behaviour | `shares.json`, `search-templates.json` and `tasks\*.json` are syntax-validated data files; adding shares/templates is refused by `--read-only`/restricted mode; task plans are executed only when a user runs them (`schedule --run-now` / `run --plan`). | A local user can edit their own files; this is same-user authority. `service install` writes a plaintext token to HKLM. |
| I | Snapshots/exports readable by other local users | Files inherit the destination directory's ACL; `%LOCALAPPDATA%` is per-user; no encryption | Snapshots are plaintext; a shared/relocated data dir or an export to a world-readable location exposes the full inventory. Deployer must exclude snapshots from sync and apply ACLs/BitLocker. |
| D | Write amplification / clobber | API snapshot writes confined; CLI can overwrite a destination; snapshot save uses `wb` (truncates) | No atomic-rename on snapshot save (`_wfopen_s(..., L"wb")`); a crash mid-write leaves a truncated file, caught by CRC/layout on load. |

## 3. Final-review findings R-01..R-10 (status after fixes)

| ID | Severity | Finding | Status |
|---|---|---|---|
| R-01 | Medium | SBOM described the old per-user NSIS setup | **Fixed** — SBOM regenerated; setup description says per-machine/requireAdministrator; on 2026-12-18 both SBOM copies verify (also 2026-12-16; the previous 21:15 shared the same wrong description and was superseded) |
| R-02 | Medium | `installer/README.md` contradicted per-machine packages | **Fixed** — rewritten for per-machine MSI + NSIS |
| R-03 | Medium | Default `--engine mft` refused on the default exclude before the elevation message | **Fixed** — single-name exclude reduced to leaf; `scan C:/ --engine mft` now prints the elevation error; VHD no longer chains into it (verified on build-cli/build2) |
| R-04 | Low | Negative numeric flags silently used defaults | **Fixed** — `--threads=-5` → exit 2 `must not be negative`; `--depth=-1`, `--min-size -100` likewise |
| R-05 | Low | Docs claimed `~1 MB` binary / non-existent `--engine zip` / old hashes | **Fixed** in the named docs (README parity row, input-pentest note); the previous 2026-12-14 21:15 `dist/` payload was 4,027,904 B (current 2026-12-22 payload: 6,240,256 B, `d07a07d5…`) |
| R-06 | Low | UNC target messages wrong/mangled | **Fixed in source**: the CLI now attempts a UNC target by design and reports `UNC target is not reachable or does not exist: <target> (Win32 53)` for a bad host (exit 1); the local HTTP API still refuses UNC targets outright. The 2026-12-22 dist payload includes the fix (the previous 21:15 payload predated it) |
| R-07 | Info | Snapshot lost `refused_entries`/warnings | **Fixed in source and in both the previous 21:15 and current 2026-12-22 payloads** (snapshot provenance since format 5; `build-cli` and `build2` write format 6) |
| R-08 | Info | `watch --rescan` called full tree a delta with no baseline | **Fixed in source** (`no baseline, showing full tree` + `watch/rescan-no-baseline` check); the previous 21:15 and current 2026-12-22 payloads contain the same string and check |
| R-09 | Info | Malformed `--name` globs silently matched nothing | **Fixed** — separator/unclosed-class pattern refused exit 2 |
| R-10 | Info (positive) | Payload provenance | **Holds** — MSI `File/VolundexExe` and NSIS `volundex.exe` sha256 == `build2/volundex.exe` (`d07a07d5…`); LICENSE/NOTICE byte-identical; `volundex-path.exe` matches. Packaged README is the release copy; repo .md files were re-pinned in the post-release truth sweep, so rebuild packages if byte-identical packaged docs are required |

## 4. Residual risks (honest list)

1. **Unsigned binaries and installers** (G-1/F-08): no Authenticode, timestamp, SmartScreen
   reputation, WDAC/AppLocker publisher rule; integrity rests on the published SHA-256.
2. **No external penetration test and no fuzzing harness** (G-2): findings are from an
   internal review and the built-in suite; no third party has attacked the parsers.
3. **No independent certification** (ISO 27001, SOC 2, Common Criteria): `docs/COMPLIANCE.md`
   and `COMPLIANCE-MATRIX.md` are mappings, not certificates.
4. **MFT engine and VSS snapshots require elevation**, so CI cannot exercise them. `deployment\Elevated-Measure.ps1` does, per package set ([RELEASE-RUN.md](RELEASE-RUN.md) §7): one machine, NTFS with 4 KB clusters.
5. **Elevated runtime coverage is scripted, not continuous.** `Installer-Battery3.ps1` covers silent MSI/NSIS install, repair (restores exact binary), reinstall, uninstall, PATH invariance and INSTALLDIR override; `Elevated-Checks.ps1` covers the MSI/setup mutual exclusion and the service lifecycle. Both need a UAC-approved run per package set; results are in [RELEASE-RUN.md](RELEASE-RUN.md) §7. **Still UNVERIFIED:** 1.0.1 MajorUpgrade.
6. **No TLS and plaintext snapshots/exports**: a routable bind (policy `allow-bind=true` plus
   token) sends the token in clear; at-rest confidentiality is BitLocker/ACL only.
7. **Local audit only**: `audit.log` is plaintext in the user's profile, not tamper-evident, not shipped off-host; security monitoring also relies on EDR/Intune, Event Log 1001/1002 (optional, `--register-source` required) and `history.tsv` (CLI + API scans). `--log-level` now has a real stderr consumer and `--eventlog` mirrors audit events as Event ID 1002; live entries are measured elevated ([RELEASE-RUN.md](RELEASE-RUN.md) §7).
8. **Snapshots have integrity, not authenticity**: CRC-32 detects corruption, not a rewrite.
9. **Loopback is not per-user isolation**: the API token is the only auth; same-user processes
   can read it from the console/launcher URL; `--no-token` on loopback disables it.
10. **UNC targets are refused by the HTTP API**; `\\?\UNC`, `\\.\` devices and drive-relative paths are refused everywhere, while the CLI accepts a plain `\\host\share[\path]` target by design. `shares --remote \\HOST` performs a user-invoked SMB enumeration and CLI UNC-target scans are the other outbound-capable paths; `volundex schedule` is per-user interactive only.
11. **ZIP/VHD/snapshot parsers are hand-written** and not externally fuzzed; VHD/VHDX and MFT
    are the least externally exercised.
12. **`history.tsv` survives uninstall** (G-7); NSIS has an opt-in snapshot delete; MSI keeps
    snapshots. No secure erase.
13. **Data dir reparse-point gap**: API path containment is lexical; a junction inside the
    snapshot directory redirects writes. Same-user in the default `%LOCALAPPDATA%` layout.
14. **Previous dist payload superseded**: the previous 2026-12-14 21:15 `dist/` payload carried the
    4,027,904-byte / 845-check exe (`92776cfc…`) and predated the audit log, `--log-level`
    consumer, R-06 fix and newer closures. The current packages carry the 6,240,256-byte
        `d07a07d5…` exe with 1428 checks, current web assets and verifying SBOMs
        ([RELEASE-RUN.md](RELEASE-RUN.md) §0 (current) and §7 (history)). Both binaries refuse a non-loopback bind unless policy
    sets `allow-bind=true` and a token is supplied.
15. **ZIP entry cap is 1,000,000** for scans; a very large archive is refused, not truncated.
    The 4096-level walk cap is a truncation, flagged `depth_capped`/warning — a consumer that
    ignores the flag sees an incomplete tree.
16. **No cross-user authentication**: any local user with the token has the same API rights.
17. **Windows service host**: `volundex service install|uninstall|run` is exercised elevated by `deployment/Elevated-Checks.ps1` ([RELEASE-RUN.md](RELEASE-RUN.md) §7), except the fallback-token path; the service runs as LocalSystem by default and stores its API token plaintext in the service `Environment` registry value. `install` creates the key with restrictive `SECURITY_ATTRIBUTES` from `kServiceKeySddl` (`D:P(A;;GA;;;SY)(A;;GA;;;BA)`) and verifies `RegSetKeySecurity` before writing `Environment`, and removes the service (exit 2) if the ACL or value write fails; the ProgramData fallback token file is created with protected `D:P(A;;FA;;;SY)(A;;FA;;;BA)` via `CreateFileW` so it never exists under the inherited Users-read ACL; an existing token file gets that DACL enforced with `SetFileSecurityW` before any token byte is rewritten; service startup enforces the `Environment` token whenever it is valid and only re-applies the DACL to a leftover file (deleting it if that fails); without a valid `Environment` token it reuses the file's token after `service_secure_token_file()` succeeds, or mints and stores a fresh one; and `service uninstall` deletes the token file after `DeleteService` succeeds. The unelevated selftests `service/key-sddl`, `service/token-file-sddl`, `service/token-file-dacl`, `service/token-file-dacl-existing`, `service/token-file-dacl-resecured-existing`, `service/token-file-acl-order-static`, `service/token-file-resecure-order-static` and `service/uninstall-token-file-static` cover the constants, the file DACL and the call order, and `service/token-*`/`service/stop-*` cover token precedence and the stop path; the source-reading static checks skip (reported as `skipped: src/main.cpp not beside the binary`) when the source is not shipped beside the binary.
18. **Content search is a local data oracle**: anyone holding the API token (or able to run the CLI) can test whether text appears inside files under a scanned root; it returns paths, not content, and is bounded. No audit of the search needle itself.

## 5. Evidence

| Claim | Command | Observed |
|---|---|---|
| P-01 fix | `POST /api/v1/scans/s1/snapshot {"path":"…\\Volundex\\snapshots-PWNED.volundex"}` against a test server; `docs/FINAL-REVIEW.md` §Verified-held | 400 `snapshot path must be inside the snapshot directory`; no outside file; normal save 201 |
| P-02 fix | 8 tricklers + `/healthz` probes (`docs/SECURITY-PENTEST-API.md` Fixed; final review re-ran) | healthz 0.001–0.020 s; tricklers killed at 5 s |
| P-03/P-04/P-05 | API selftest + final review probes | UNC/device refused; errors ≤240 chars, 64-char basename; bearer/HEAD/header cap pass |
| Auth gates | `serve --port 8931 --token testtoken123`, curl matrix | `/healthz` 200; `/api/v1/meta` no auth 401, Bearer 200, `?token=` 401; Origin evil 403; Host evil 421; cross-site 403; POST without JSON 415 |
| F-1..F-4 fix | `docs/SECURITY-PENTEST-INPUT.md` §Fixed; `./build-cli/volundex.exe selftest` | refusals counted + warnings; NUL escaped; HTML island pinned; depth cap warning/`depth_capped` |
| Snapshot tamper | `docs/SECURITY-PENTEST-INPUT.md` §What held | 337 mutations, all refused (CRC/layout/version); zero crashes |
| Snapshot v5 provenance | `grep -n 'kSnapshotVersion\|refused_entries' src/snapshot.*`; `build-cli` and `build2` snapshot `od` | v5; provenance block; both binaries = 5 |
| Follow-up 2 selftests | `./build-cli/volundex.exe selftest \| grep -E 'snapshot/confined-(raw-trailing-separator\|parent-missing\|reserved-extended)\|service/(token-file-dacl-existing\|token-file-acl-order-static\|uninstall-token-file-static)'` | 6 checks PASS: trailing separator 400, missing parent dir 400, `CONIN$`/`CONOUT$`/`CLOCK$` reserved; existing token-file DACL re-enforced; `SetFileSecurityW` before `WriteFile`; uninstall deletes the token file |
| Follow-up 3 selftests | `./build-cli/volundex.exe selftest \| grep -E 'snapshot/confined-(reserved-normalized\|double-dot-accepted)\|service/(token-file-dacl-resecured-existing\|token-file-resecure-order-static)'` | 4 checks PASS: `COM¹.volundex`/`LPT².x`/`COM³`/`NUL .volundex` refused 400 after superscript/space stem normalisation, `a..b.volundex` accepted; `service_secure_token_file()` re-applies the protected SYSTEM+Administrators DACL to an existing permissive token file; startup calls it after `service_token_from_file(tfile)`; standalone binary skips the static source checks (`1125 PASS / 0 FAIL` at that point; current suite 1428) |
| Sweep 5 API hardenings | `grep -n 'must be an array of strings\|node id must be\|bounds accepts at most\|no such scan' src/api.cpp`; `docs/SWEEP5-FINDINGS.md` | refusal paths and `api/*` selftest cases present in source (`api/scan-*-400`, `api/delete-*`, `api/snapshot-*-400`, `api/children-*`, `api/tree-node-overflow-400`, `api/limit-nonnumeric-default`, `api/ages-*`, `api/cookie-*`); not re-run for this documentation edit |
| R-03 | `./build-cli/volundex.exe scan C:/ --engine mft` | `error: MFT engine requires administrator privileges…` |
| R-04 | `./build-cli/volundex.exe scan src --threads=-5; echo $?` | `error: --threads must not be negative (got "-5")`, exit 2 |
| R-06 | `./build-cli/volundex.exe scan '\\\\evil-host\share'; echo $?` | `error: UNC target is not reachable or does not exist: \\evil-host\share (Win32 53)`, exit 1 (CLI attempts SMB; the local API refuses UNC) |
| R-09 | `./build-cli/volundex.exe find . --name 'a/*.txt'; echo $?` | `error: --name matches the entry name only; …`, exit 2 |
| Payload identity | `dark.exe -x` MSI → sha256 `File/VolundexExe`; `7z x` setup → sha256 `volundex.exe`; `sha256sum build2/volundex.exe` | all `d07a07d5a244a60cdd2d4a6f95198f5558eef22c51090e2a2265639b7d745c5d` |
| Per-machine NSIS | `llvm-strings -a dist/volundex-setup-1.0.0.exe \| grep requestedExecutionLevel`; `grep -n 'InstallDir\|RequestExecutionLevel' installer/volundex.nsi` | `requireAdministrator`; `InstallDir "$PROGRAMFILES64\Volundex"`; `RequestExecutionLevel admin` |
| MSI identity/scope | `dark.exe … dist/volundex-1.0.0.msi` → grep wxs | Product `{7F37B45B-…}`, UpgradeCode `{F707E891-…}`, `ALLUSERS=1`, `REBOOT=ReallySuppress`, no ARPNOMODIFY; `Environment … System="yes"` |
| Installer runtime | `deployment\Installer-Battery3.ps1` (elevated) | **VERIFIED LIVE** (install, repair, reinstall, uninstall, PATH invariance, INSTALLDIR override, NSIS silent round trip; [RELEASE-RUN.md](RELEASE-RUN.md) §7); 1.0.1 upgrade still UNVERIFIED |
| SBOM | `python3 tools/sbom.py --verify` | ten verified files, exit 0 |
| Imports | `llvm-objdump -p build2/volundex.exe \| grep 'DLL Name'` | no wininet/winhttp/urlmon/dnsapi/bcrypt; WS2_32 + NETAPI32 only network-capable |
| Unelevated new-surface refusals | `./build-cli/volundex.exe scan src --vss-create`; `service install`; `service run`; `service status` | VSS create exit 2; service install exit 2; service run exit 2; `service Volundex: not installed` |
| Restricted mode | `./build-cli/volundex.exe schedule --path src --restricted-mode`; `VOLUNDEX_RESTRICTED=1 ...` | exit 2, `restricted mode: modifying scheduled tasks is disabled` |

The `deployment\Release.ps1` run that built the current `dist/`, the status of elevated acceptance for those packages and the remaining open items are recorded in one place: [RELEASE-RUN.md](RELEASE-RUN.md) §0 (current) and §7 (history); transcript release-run.log.

**Still UNVERIFIED:** 1.0.1 upgrade; Intune tenant deployment, external penetration test, fuzzing,
WDAC/AppLocker/Defender outcome with the unsigned binary.
