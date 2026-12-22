# Why Volundex — the page for endpoint management

Audience: the lead deciding whether a disk-usage analyzer may run on 20,000 Windows
endpoints. Every number here has a source document in this repository; the last column
or the caveats line says what was **not** verified. Speed and volume measurements date
from **2026-12-13** (one machine: AMD Ryzen 9 9950X3D, 64 GB DDR5, Samsung 990 PRO NVMe,
Windows 11 Pro 25H2; one volume: `C:\`, NTFS, 3.6 TB capacity). The binary and its
capability list were re-verified on **2026-12-18**.

## What it is

`volundex.exe` is a single static x64 binary, **6,240,256 bytes measured** (2026-12-22 release build, SHA-256 `d07a07d5…`; `build-cli`, `build2` and both packages carry the same bytes; the previous 2026-12-15 build was `2082c080…` and the previous 2026-12-14 `dist/` payload was stale at 4,027,904 bytes) — no installer
requirement, no DLLs, no .NET, no runtime to deploy beyond the UCRT that ships with
Windows 10/11. It reads the NTFS Master File Table directly when the process is elevated
and the target is a volume root; otherwise it walks the filesystem unprivileged. Both
engines produce the same tree model: treemap UI (including 3D cushion mode), folder tree, top files, extension and
age breakdowns, duplicate finder, ten export formats (CSV, JSON, HTML, XML, XLSX, XLS, PDF,
SQLite, text, RTF) plus `.volundex` snapshots — all written in-process, no report library.

| Property | Value | Verified how |
|---|---|---|
| Binary size | 6,240,256 B in `build-cli`, `build2` and the 2026-12-22 dist payload (previous 2026-12-14 payload: 4,027,904 B) | `stat -c %s build-cli/volundex.exe`; `volundex doctor` prints it (2026-12-18) |
| Third-party dependencies | Zero (system DLLs only: ADVAPI32, GDI32, KERNEL32, NETAPI32, ole32, SHELL32, USER32, VSSAPI, WINSPOOL, WS2_32 plus 13 UCRT `api-ms-win-crt-*` API sets) | `llvm-objdump -p build-cli/volundex.exe \| grep "DLL Name"`, 2026-12-14 |
| VERSIONINFO resource | Present, 1.0.0 | `volundex selftest` case `version/resource` (2026-12-14) |
| Test suite | `volundex selftest` — **1428 checks, all passing** (0 failures, exit 0) on `build-cli`, `build2` and the 2026-12-22 dist payload (previous 2026-12-14 payload: 845) | run 2026-12-19 (`TEST-PLAN.md` A3) |
| Licence / provenance | Apache-2.0; all source is our own, the linked standard libraries are listed | `NOTICE`, `docs/PROVENANCE.md` |

## What it does that TreeSize Professional does not

TreeSize Professional 9.9.1 is the incumbent. It is a good analyzer; these are the rows
where it has no equivalent:

| Capability | TreeSize Pro 9.9.1 | Volundex 1.0.0 |
|---|---|---|
| Deployment unit | 77.3 MB installed application | One 6.0 MiB static exe |
| Telemetry / egress | Cloud sources and mail are product features | **None.** No HTTP client, no DNS, no outbound connection in the import table (NETAPI32 is used only to enumerate shares on request, `volundex shares`; a CLI scan of a UNC path is the other user-invoked SMB path) |
| JSON API over HTTP | No | Yes — every UI view is a documented endpoint, loopback-bound |
| Prometheus metrics | No | Yes — `/metrics` gauges per scan |
| Query language | Search filters in a GUI | `find --query 'size:>1G ext~iso,ext~mkv mtime:<30d'` — 18 properties plus `group:` file-type filters and `content:` predicates, comparison/text/regex operators, AND/OR/parens, from the CLI and `GET …/find` |
| USN change-journal refresh | Every documented scan is a full scan | `volundex refresh <snapshot>` applies the NTFS journal to a checkpointed snapshot instead of rescanning (see caveats below) |
| Snapshot + CLI diff | Proprietary saved scans (`.sqlite`), GUI compare | Documented `.volundex` format; `volundex diff old new` is one command |
| Hardlink accounting | Counts each hardlink name as a file | Counts each inode once (extra names are zero-byte `NF_HARDLINK` nodes) |
| Open source | No | Yes (Apache-2.0) |

Why hardlink accounting matters: on the measured volume, TreeSize reported
**2,871,448 files**; Volundex's walker saw **1,542,780 files + 1,326,421 hardlink names =
2,869,201**, within 0.1% of TreeSize's figure — same universe of names, different
accounting. A `WinSxS`-heavy volume is where the two numbers diverge by ~46%, and only
one of them reflects how much data would move if you deleted the files.

What the USN refresh row does **not** claim: the elevated round trip — `scan C:\ --engine
mft --usn --snapshot`, then `volundex refresh` — has not been executed on a live volume yet.
What has been verified, unelevated, is the failure discipline: an unelevated `--usn` scan
writes a snapshot with no checkpoint and says so; `refresh` on such a snapshot refuses
with exit 2 and prints the command that would produce one (`volundex refresh …` run
2026-12-14). The checkpoint lives in snapshot format v4 and v5; the current format is v5 (v5 adds refusal/warning provenance). Versions 3–5 files still load
(`snapshot/legacy-v3` selftest); versions 1–2 are refused. A v3 file has no checkpoint.

## Measured speed

Same machine, same volume, same elevation, within minutes of each other.

> **Historical (pre-fix 2026-12-13 build).** Later MFT parser fixes invalidated these figures. The
> current engine is measured in [RELEASE-RUN.md](RELEASE-RUN.md) §7; TreeSize was not re-timed.

| Tool | Engine | Run | Wall clock |
|---|---|---|---|
| Volundex 1.0.0 | MFT, elevated | warm, best of 3 | **2.454 s** (~585,000 files/s; 1,436,936 files / 1.2 TiB) |
| Volundex 1.0.0 | MFT, elevated | cold | **5.853 s** |
| Volundex 1.0.0 | directory walker | cold | **12.018 s** |
| TreeSize Professional 9.9.1 (trial) | MFT, elevated | run 1 / run 2 | **54.470 s** / **60.409 s** |

That is **9× to 24×** faster, and even Volundex's slow (walker) path beat TreeSize's
elevated scan by 4.5×.

Caveats that travel with that table — none of them optional:

- **One machine, one volume.** An NVMe workstation. Ratios may narrow on spinning disks
  or contended storage, where both tools become I/O-bound.
- **Trial-edition TreeSize.** The scan engine is the same; the licence gates features,
  not the scan. TreeSize's run also included its CSV report output.
- **TreeSize's unelevated run was faster (39 s) than its elevated one** — unexplained,
  recorded as measured.
- **File-count comparison is accounting, not coverage** (see hardlinks above).
- **MFT totals are measured against Windows and the walker.** On 2026-12-19 the elevated scan read
  1,567,694 files with 0 unreadable entries. File, folder and hard-link counts were within 0.1% of
  the walker's, and space on disk was 0.37% below what Windows reports as used
  ([RELEASE-RUN.md](RELEASE-RUN.md) §7). One machine, one volume - re-measure per volume class.

Full methodology and reproduction commands: `docs/BENCHMARK-TREESIZE.md`,
`docs/MFT-BENCH.md`.

## Deployment via Intune

Documented end-to-end in `docs/ENTERPRISE-DEPLOYMENT.md` (Intune package built and
smoke-tested on 2026-12-13; **the install script has not been executed on a real managed
box yet** — that is ring-0 work, risk R-4).

- PowerShell wrapper (`Invoke-VolundexIntune.ps1`) packaged with `IntuneWinAppUtil`;
  per-machine MSI and NSIS setup are the variants that exist (no per-user package).
- **Detection:** script rule (version/hash from `HKLM` uninstall key) — native
  file-version detection is now possible: the exe carries a VERSIONINFO resource (1.0.0,
  verified by the `version/resource` selftest on 2026-12-14), though the deployment
  scripts still use the hash rule.
- **Fleet collection pattern:** Intune proactive remediations, system context, weekly
  off-hours, running `volundex.exe scan C:\ --quiet --fail-over 500G`. Exit code is the
  signal: 0 within budget, 2 over budget, 1 failed. No parsing, no telemetry.
- **The update channel is Intune itself.** Volundex has no self-update, no phone-home, no
  update check; re-deploying the package is the only upgrade path.
- No service, no driver, no HKLM write by default (the installer writes one HKLM
  uninstall key in the per-machine route; optional `volundex service install` and
  `--register-source` write HKLM only when an administrator invokes them).

## Security posture

Full model: `SECURITY.md`, `docs/SECURITY-POSTURE.md`, independent review in
`docs/PRODUCTION-REVIEW.md` (2026-12-13).

| Control | Status |
|---|---|
| Network surface | Binds `127.0.0.1` only by default; a routable `--bind` is refused, exit 2, unless machine policy sets `allow-bind=true` and a token is supplied (fail-closed) |
| Outbound connections | None automatically — no update check, no crash reporting, no analytics, no name resolution. User-invoked SMB paths: `shares --remote` and CLI UNC-target scans |
| Elevation | Consumes rights the process already has; never self-elevates. Optional `volundex service install\|run` and `--vss-create` require an already-elevated shell and refuse exit 2 otherwise |
| File writes | Only the exports you ask for; read-only against the scanned tree; plus local `history.tsv` (every CLI/API scan), `audit.log` (serve, JSON Lines, 8 MiB rotation, token redacted), `shares.json`, `search-templates.json`, `settings.json` and `tasks/*.json`; `service install` writes the service `Environment` (including token) to HKLM |
| Auth | Per-process 128-bit bearer token, never persisted on normal `serve`; `volundex service install` stores the service token in the service `Environment` registry value |
| Local audit / logging | `%LOCALAPPDATA%\Volundex\audit.log` (audited API actions, auth failures, gate rejections, bind events; Event ID 1002 mirror with `--eventlog`); failed CLI scans Event ID 1001; `--log-level quiet\|error\|warn\|info\|debug` drives stderr diagnostics |
| Machine policy | `HKLM\SOFTWARE\Policies\Volundex` + `%ProgramFiles%\Volundex\policy.json`; policy > `--settings`/user > defaults; unknown keys/types fail closed; `allow-bind` default deny; `volundex settings show --json` shows sources |
| Build integrity | Reproducible exe: `-Wl,--no-insert-timestamp` / `/Brepro`, PE `TimeDateStamp` 0, two clean builds equal SHA-256 |
| Binary hardening | Control Flow Guard function table (`GuardFlags 0x10500`, 1,334 entries) and a stack cookie; the non-MSVC build compiles with `-mguard=cf -fstack-protector-strong` and links `-mguard=cf` |
| Input hardening | Snapshot loader and MFT attribute walk use verified subtractive bounds; adversarial source review found 1 High (fixed), 4 Medium, 8 Low findings, each traced to file and line |

**Not yet true — do not assume otherwise** (re-checked 2026-12-18 against
`build-cli/volundex.exe`, 6,240,256 bytes, SHA-256 `d07a07d5…`):

- **The 1.0.1 upgrade is UNVERIFIED.** Everything else that needs elevation (installers, service
  lifecycle, MFT engine, VSS, Event Log) is covered by three scripts; results per package set are in [RELEASE-RUN.md](RELEASE-RUN.md) §7.
- **Unsigned.** Binaries and installers carry no Authenticode signature: SmartScreen
  reputation, WDAC publisher rules and AppLocker publisher rules are unsatisfiable until
  signing lands. Integrity rests on the published SHA-256 only.
- **No independent penetration test.** The parsers have been reviewed in-house and
  attacked by synthetic selftests, never by a third party.
- **No cloud or remote stores.** SharePoint, S3/Azure Blob, Google Drive, Outlook/Exchange,
  WebDAV, MTP devices and SSH targets are absent — by scope, not oversight (`volundex shares
  --remote \\HOST` enumerates SMB shares, and CLI scans can target a plain UNC path, but
  there is no cloud connector or remote filesystem protocol beyond SMB).
- **VHD/VHDX ingestion exists**: `volundex scan image.vhd --vhd` reads a fixed/dynamic VHD or VHDX image directly (no mount, no elevation); differencing disks and VHDX log replay are refused by name.
- **VSS snapshots leave the writers out.** `volundex scan PATH --vss-create [--vss-keep]` gives a crash-consistent view: right for measuring sizes, not a backup. Measured elevated on a small test volume ([RELEASE-RUN.md](RELEASE-RUN.md) §7).
- **No IFilter full-text search.** Content search covers plain text, HTML, OOXML
  (docx/xlsx/pptx), PDF streams, ZIP/ODS/EPUB/JAR entries and gzip text; exotic formats
  (tar, 7z, rar, etc.) are refused by name with a reason.
- **Windows service hosting is opt-in and runs as LocalSystem.** `volundex service install|uninstall|status|run` registers the service `Volundex` through the SCM; install/uninstall/run refuse with exit 2 unelevated, `service status` works read-only, and `deployment/Elevated-Checks.ps1` exercises the elevated lifecycle ([RELEASE-RUN.md](RELEASE-RUN.md) §7). The installer packages do not create a service. The service runs as LocalSystem and stores its token in the service Environment registry value.
- **Shell integration is per-user by default.** The Explorer context menu writes `HKCU` keys by
  default; the all-users `HKLM` form exists (`--machine`) but needs an elevated shell, and
  neither installer registers it; there is no shell-extension DLL.
- **The USN refresh's elevated path is unverified end-to-end** (see the USN caveats in
  the differentiators section above).
- **Multi-language UI is partial:** 5 locales (en/nl/de/fr/es) cover the web UI including toasts and dynamic titles (855 keys); the Help pages are translated too; messages from the server and the command line are English.

## Bottom line

Volundex is a 6.0 MiB read-only analyzer that scans a system volume in seconds instead of a
minute, answers machine-readable questions a GUI cannot (API, metrics, CLI diff, a query
language, a USN change-journal refresh), counts disk usage the way the filesystem
actually stores it, sends nothing anywhere, and deploys the same way every other Intune
package does. Signing, an external pen test, the elevated VSS/service success paths, and
a fleet-scale measurement (ring 0) are the items between "evaluated on one workstation"
and "rolled out".
