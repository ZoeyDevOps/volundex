# Volundex — compliance control mapping

Volundex holds **no certification**. It has not been assessed by a certification body, holds no
ISO/IEC 27001 certificate, no Common Criteria evaluation and no SOC 2 report, and nothing in this
document should be read as claiming one. What follows is a mapping of the controls a reviewer
would otherwise have to reconstruct by reading 65,500 lines of C++ (93 files under `src/`, measured with `wc -l src/*.cpp src/*.h` on 2026-12-22): for each control, the file,
flag or command that implements it, and the residual risk that remains.

Where a control is not implemented, the row says so. The gap table in §8 is not decoration; it is
the part of this document most likely to be used.

| Field | Value |
|---|---|
| Document | `docs/COMPLIANCE.md` |
| Product | Volundex 1.0.0, Windows x64 |
| Document date | 2026-12-18 (last refreshed against `build-cli/volundex.exe`, 6,240,256 bytes, SHA-256 `d07a07d5…`, built 2026-12-18) |
| Document owner | Maintainer (security) |
| Next review | 2027-03-31, and on every minor release |
| Certification claimed | **None** |
| Companion documents | `SECURITY.md`, `docs/SECURITY-POSTURE.md`, `docs/ACCESSIBILITY.md`, `docs/PROVENANCE.md`, `sbom/volundex.cdx.json`, the capability matrix, `docs/VSS-SERVICE-SCHEDULE.md` |
| Change control | Edits via pull request with DCO sign-off, per `CONTRIBUTING.md` |

### Legend

| Status | Meaning |
|---|---|
| **[Implemented]** | The mechanism exists in shipped code and can be demonstrated with the command or file named in the row. |
| **[Partial]** | A mechanism exists but does not cover the whole control, or covers it only by design decision rather than by enforced behaviour. The row states what is missing. |
| **[Process]** | Satisfied by a documented human process, not by code. The document that defines the process is named. |
| **[Gap]** | Not implemented. Carried in §8 with an owner and a target quarter. |

---

## 1. Scope and applicability

### 1.1 What the product is

Volundex is a local, single-user, read-only disk-space analyzer for Windows. It enumerates
filesystem metadata, aggregates it into an in-memory tree, and renders that tree through a CLI or
a local HTTP user interface. It has no cloud/server backend, no account system, no update channel and
no telemetry; an optional Windows service host (`volundex service install`) is a local process wrapper around the same loopback listener.

| Attribute | Value | How to verify |
|---|---|---|
| Product | Volundex, open-source disk-space analyzer | `volundex --version` |
| Version | 1.0.0 (released 2026-12-13) | `CHANGELOG.md` |
| Licence | Apache-2.0 | `LICENSE`, `NOTICE` |
| Artefact | `volundex.exe`, PE32+ x64, 6,240,256 bytes (2026-12-22 release build; `build-cli` = `build2` = packaged payload) | `stat -c %s build-cli/volundex.exe`; `volundex doctor` prints the size |
| SHA-256 | Full SHA-256 `d07a07d5a244a60cdd2d4a6f95198f5558eef22c51090e2a2265639b7d745c5d` for the 2026-12-22 release build — publish this hash with the tagged artefact | `sha256sum build-cli/volundex.exe` (2026-12-18); identical in `build2/volundex.exe` and both installer payloads |
| VERSIONINFO resource | Present, 1.0.0 | `volundex selftest` case `version/resource` |
| Imported DLLs | `WS2_32`, `SHELL32`, `ADVAPI32`, `NETAPI32`, `KERNEL32`, UCRT `api-ms-win-crt-*` — no `wininet`, `winhttp`, `urlmon`, `dnsapi`, `bcrypt` | `llvm-objdump -p build-cli/volundex.exe \| grep "DLL Name"` (2026-12-14; imports unchanged by the latest additions: `VSSAPI` for VSS enumerate/create/delete, `NETAPI32` read-only `NetShareEnum`) |
| Installers | Current 2026-12-22: WiX 3.14 MSI (3,104,768 B, SHA-256 `8d7e7001…`), NSIS setup (2,237,868 B, SHA-256 `da665740…`), both per-machine/elevated, payload 6,240,256 B `d07a07d5…` / 1428 checks; release run and elevated acceptance: [RELEASE-RUN.md](RELEASE-RUN.md) §0 (current) and §7 (history). Previous 2026-12-14 21:15 packages (MSI 2,027,520 B, setup 1,528,555 B, payload 4,027,904 B / 845 checks) are superseded | `stat -c %s dist/*`; `sha256sum dist/*` |
| Platform | Windows 10 1809 / Server 2019 x64 and later; ARM64 not supported in 1.x | `CONTRIBUTING.md` |
| Runtime dependencies | None — static C++ runtime, no VC++ redistributable, no .NET, no WebView2 | `volundex doctor` |
| Privileges | Standard user by default; elevation optional and always user-initiated; `service install`, `--vss-create`, `--machine` context menu and `--register-source` require an already-elevated shell and refuse exit 2 otherwise | `docs/SECURITY-POSTURE.md` §4 |
| Persistent processes | None by default; nothing runs after the window closes. Optional `volundex service install` registers the Windows service `Volundex` (loopback HTTP, token in the service Environment value) | `volundex service status` |

### 1.2 What data it touches

This is the whole data inventory. There is no other category.

| Data | Where it comes from | Where it lives | Persists? | Leaves the machine? |
|---|---|---|---|---|
| Names, paths, sizes, allocated sizes, timestamps, attributes, item counts | `NtQueryDirectoryFile` (`src/walk.cpp`) or the NTFS `$MFT` (`src/mft.cpp`) | Process memory, 128 bytes per node (`sizeof(Node)`, measured by compile probe) plus name blob | No | No |
| File **content** | Read only when the user runs a content search (`GET /api/v1/scans/{id}/grep`, `GET …/content` or `find --content`; engine in `src/content.cpp`) or metadata/column lookup | Bounded read buffers (64 MiB file cap, 16 MiB read cap for OOXML/PDF/ZIP/gzip; query `content:` reads 64 KiB with a 512 MiB sweep budget); matches are returned as paths, never as content | No | No |
| Owner SID (single path) | `GetNamedSecurityInfoW` on request (`src/tree.cpp:414`) | Process memory | No | No |
| Scan history | Root path, Unix time, size, allocated, file and folder counts (`src/history.cpp:98`) | `%LOCALAPPDATA%\Volundex\history.tsv` | Yes, capped at 5,000 lines (`src/history.cpp:23`) | No |
| API audit log | UTC timestamp, action, method, path (query stripped), status, peer `ip:port`, response bytes, `token:"redacted"` (optional detail) (`src/audit.cpp`) | `%LOCALAPPDATA%\Volundex\audit.log` (+ `.1`, `.2`) | Yes, 8 MiB × up to three files (`kAuditMaxBytes`, `kAuditRotations`) | No |
| Metadata (author/title/company/camera/software) | OOXML docProps, PDF Info and JPEG EXIF headers read on request by `find --query` / metadata shortcuts or export columns (`src/metadata.cpp`); Windows Property System for `itemtype`/`cameramodel` | Process memory | No | No |
| Snapshots | The whole tree above, serialised (`src/snapshot.cpp`, format documented at the file head; current writer format v6) | A path the user names, default `%LOCALAPPDATA%\Volundex\snapshots\*.volundex` | Yes, user-owned | No |
| Saved search templates | Template name/query/kind/limit/paths, user-created (`src/main.cpp`) | `%LOCALAPPDATA%\Volundex\search-templates.json` | Yes, user-owned | No |
| Saved UNC shares | Share UNC and optional label, user-created (`src/main.cpp`) | `%LOCALAPPDATA%\Volundex\shares.json` | Yes, user-owned | No |
| Task plans | Scheduled scan/export plan JSON (`schedule` / `run --plan`) | `%LOCALAPPDATA%\Volundex\tasks\<slug>.json` | Yes, user-owned | No |
| Service token/port | Generated or `--token FILE` value on `volundex service install` (`src/main.cpp`) | `HKLM\SYSTEM\CurrentControlSet\Services\Volundex\Environment` (`VOLUNDEX_SERVICE_TOKEN`, `VOLUNDEX_SERVICE_PORT`) | Yes, when the optional service is installed (plaintext registry) | No |
| Exports | The tree in CSV, JSON, HTML, PDF, XLSX, XLS, XML, SQLite, text or RTF (`src/report.cpp`) | The exact path the user names | Yes, user-owned | No, unless the user moves the file |
| Computer name | `GetComputerNameW` (`src/api.cpp:516`) | Returned by `/api/v1/meta` to an authenticated local client | No | No |
| API token | Generated per process (`src/main.cpp:833`) | Process memory, the printed console line, the browser cookie | No — never written to disk | No |

Content search deserves one sentence of its own because it is the only path by which Volundex reads
the *inside* of a file: it opens read-only (`GENERIC_READ`, `FILE_SHARE_READ | FILE_SHARE_WRITE |
FILE_SHARE_DELETE`), runs under bounded caps (64 MiB file cap and 16 MiB read cap for the
OOXML/PDF/ZIP/gzip engine; the query `content:` variant reads the first 64 KiB with a 512 MiB
per-sweep budget), returns only the matching path and size, and writes nothing. The needle is not logged.

### 1.3 Deployment models and what changes

| Model | Installed by | Elevation | Engine available | Compliance consequence |
|---|---|---|---|---|
| Portable CLI | Copy one file | None | Walker | No install artefacts at all |
| Per-user install | `scripts/install.ps1` (development/personal route) | None | Walker | Uninstall key under `HKCU` only |
| Per-machine / fleet | MSI, NSIS setup, or `deployment\Install-Volundex.ps1` via Intune or SCCM | Admin for install only | Walker; MFT if the operator runs it elevated | Detection script, version pinning and hash allow-listing become the customer's controls |
| Windows service (optional) | `volundex service install` from an elevated shell | Admin for install, SCM start/stop | Loopback HTTP with token; service runs as LocalSystem | Creates the `Volundex` service key and stores token/port in its Environment value; verified elevated ([RELEASE-RUN.md](RELEASE-RUN.md) §7) |

### 1.4 Applicability

| Instrument | Applies? | Basis | Addressed in |
|---|---|---|---|
| ISO/IEC 27001:2022 Annex A | Partly | Volundex is a tool an ISMS may deploy and assess; the mapping lets a customer reuse their own Annex A rows | §2 |
| ISO/IEC 25010:2023 | Yes | Product quality characteristics are measurable here without a certification regime | §3 |
| ISO/IEC 5055:2021 | Yes, as a structural checklist | No formal score exists; the CWE mapping is honest about that | §4 |
| Regulation (EU) 2024/2847 (CRA) | Conditionally | Applies to products placed on the market in the course of commercial activity from 2027-12-11 | §5 |
| EN 301 549 v3.2.1 / WCAG 2.2 AA / Directive (EU) 2019/882 | Conditionally | The UI is web content; obligations attach to whoever places it on the market | §6 |
| GDPR (Regulation (EU) 2016/679) | Yes, for the deployer | File names and paths are personal data when they identify a person | §7 |

---

## 2. ISO/IEC 27001:2022 Annex A

Rows are ordered by Annex A number. "Mechanism" names a file, a flag or a command; where the
mechanism is a process, the document that defines it is named instead.

| Control | Status | Mechanism / evidence | Residual risk or note |
|---|---|---|---|
| **A.5.9** Inventory of assets | [Implemented] | The inventory is the release itself: one artefact with a published SHA-256 (`d07a07d5…` for the 2026-12-22 release build), a CycloneDX 1.5 component list at `sbom/volundex.cdx.json` (15 top-level records including six file entries, four libraries or installer components and five build tools. Five UI files are nested under the asset group. Verification covers ten individual files; repository copy regenerated 2026-12-22 and verifies), and the capability inventory in the capability matrix (130 rows, 111 Implemented / 8 Partial / 11 Missing (85.4% strict, 88.5% weighted). In scope, 120 rows yield 92.5% strict and 95.8% weighted). Customer-side device inventory is the deployer's Intune `Detect-Volundex.ps1` | No CMDB record ships with the product; the customer owns host-level inventory |
| **A.5.10** Acceptable use of assets | [Implemented] | Use is constrained by construction, not by policy text: no scan path opens a write or delete handle; there is no delete, move, rename or write path into a scanned tree. Deletions are limited to the product's own artefacts: audit-log rotation drops the oldest generation (`src/audit.cpp`), `schedule --remove` deletes its task plan, `--vss-create` deletes the shadow it created, `service uninstall` deletes the service, `find --delete-template` removes a stored template, and selftests clean their temp fixtures. Licence terms in `LICENSE`; provenance in `NOTICE` | Acceptable-use *policy* for end users is the deployer's document, not ours |
| **A.5.17** Authentication information | [Implemented] | Per-process 128-bit token generated at startup (`src/main.cpp:833-836`), accepted as `Authorization: Bearer`, `?token=` or the `HttpOnly; SameSite=Strict` cookie set at `src/api.cpp:488`. No credential is written to disk by `serve`; `volundex service install` stores the service token in the service `Environment` registry value (plaintext HKLM) | Token entropy comes from `std::random_device`, not an explicit `BCryptGenRandom` call (`bcrypt` is not imported). Acceptable for a loopback session token, weaker than an audited CSPRNG; service token persistence is plaintext |
| **A.5.23** Information security for cloud services | [Implemented] — not applicable | There is no cloud service, no API client and no name resolution. The binary imports no `wininet`, `winhttp`, `urlmon`, `dnsapi` or `mpr`; `llvm-objdump -p build-cli/volundex.exe` shows `WS2_32` for the loopback listener and `NETAPI32` for `NetShareEnum` — a read-only share listing run only when the user invokes `volundex shares [--remote \\HOST]`, with the current logon and no credential storage | If run inside a cloud-hosted Windows VM, the shared-responsibility split is the host's. Volundex adds no cloud surface in either direction |
| **A.8.4** Access to source code | [Partial] | Source is published under Apache-2.0; every commit needs DCO sign-off (`CONTRIBUTING.md`); the tree contains no key material | No secret scanning in CI (no gitleaks/trufflehog step in `.github/workflows/ci.yml`); branch protection is a repository setting, not evidenced here |
| **A.8.7** Protection against malware | [Partial] | Volundex never executes, loads or interprets scanned content. It writes PDF/XLSX/XML and parses bounded headers/streams only during explicit content/metadata search; the parsers that accept untrusted bytes are the snapshot reader, the `$MFT` reader, ZIP/VHD readers and the bounded content/metadata readers (`src/content.cpp`, `src/metadata.cpp`), all bounds-checked and covered by synthetic tests | The binary is unsigned, so SmartScreen and some AV heuristics will treat first contact as unknown reputation. See G-1 |
| **A.8.8** Management of technical vulnerabilities | [Partial] | Published CVD process in `SECURITY.md` (3 / 10 / 90 day targets, supported-version table for 1.0.x); zero third-party dependencies, so no dependency CVE stream to track; `volundex selftest` reproduces parser state on any machine | No CVE feed subscription for the Windows APIs used, no formal pen test (G-2), no advisory archive page. Rebuild-and-redistribute is the only patch channel because there is no auto-update |
| **A.8.9** Configuration management | [Implemented] | Strict JSON settings at `%LOCALAPPDATA%\Volundex\settings.json` (`settings init/check/export/import/reset`, unknown key + byte offset refusal); machine policy floor at `HKLM\SOFTWARE\Policies\Volundex` + `%ProgramFiles%\Volundex\policy.json` (policy > `--settings`/user > defaults; conflicting flag exits 2 naming the key; `allow-bind` default deny); `volundex settings show --json` reports the source per key; `volundex doctor` reports the effective configuration. Baseline install is versioned in `deployment/Install-Volundex.ps1` + `Detect-Volundex.ps1`; `--restricted-mode`/`VOLUNDEX_RESTRICTED=1` hides admin edits for non-admins while scans/reports keep working | Scheduled tasks created by `volundex schedule` write `%LOCALAPPDATA%\Volundex\tasks\<slug>.json` and `scheduled-task.xml` into the data directory — mutable artefacts outside version control, by design. Policy engine is in the working tree: 22 `policy/*` selftests on the current 1428-check binary and the identical `dist/` payload. `shares.json` and `search-templates.json` are user-editable local config files |
| **A.8.10** Information deletion | [Partial] | Uninstall removes program files, Start Menu entries and the `HKCU` uninstall key (`installer/Product.wxs`, `installer/volundex.nsi:184-196`); snapshots are deleted only when the user ticks the NSIS opt-in box (`installer/volundex.nsi:202-209`); `--no-history` suppresses history recording | `%LOCALAPPDATA%\Volundex\history.tsv` survives uninstall in both installers. No secure-erase function: deletion is ordinary file deletion, recoverable from the volume until overwritten (G-7) |
| **A.8.11** Data masking | [Gap] | No redaction, pseudonymisation or path truncation exists in any export writer (`src/report.cpp`) or in the HTML report. Full paths are the product's value | An export is an inventory of a filesystem and identifies users, projects and software. Mitigation today is procedural: export a subtree, or keep the file inside the ACL boundary |
| **A.8.12** Data loss prevention | [Partial] | Volundex cannot be a DLP egress channel: no HTTP client, no mail, no DNS, no clipboard-to-network path. It supports DLP *discovery* — it answers where data lives and how large it is | It is not a DLP control and does not classify content. It will happily export a full path list to any location the user can write; that is the deployer's DLP policy to constrain |
| **A.8.15** Logging | [Partial] | `serve` writes JSON Lines to `%LOCALAPPDATA%\Volundex\audit.log` for `scan.start`, `snapshot.write`, `scan.delete`, `auth.failure` (401/403), `request.rejected` (415/421), `bind.listen/refused/failed` and CLI `settings.change`; token value redacted, 8 MiB rotation ×3 files; `--log-level quiet\|error\|warn\|info\|debug` drives a real stderr diagnostic stream (`src/audit.cpp`). Optional Windows Event Log sink, source `Volundex`: Event ID **1001** Error for a failed CLI scan and **1002** Warning/Error/Information for audit/serve events when `eventlog: true`. `history.tsv` records CLI **and API** scans. `volundex service install` stores the service token in the service Environment value (plaintext HKLM) | Audit log is a plain local file, not append-only or tamper-evident; no remote shipping; Event Log requires `--register-source` elevated; live 1001/1002 entries are measured ([RELEASE-RUN.md](RELEASE-RUN.md) §7); service token persistence is plaintext registry |
| **A.8.16** Monitoring activities | [Implemented] | `GET /metrics` (auth required) emits Prometheus text with eight gauge families (measured on 2026-12-22); `%LOCALAPPDATA%\Volundex\history.tsv` records one line per scan (CLI and API), capped at 5,000 (`src/history.cpp:23`); `--fail-over SIZE` returns exit status 2 for scheduler and monitoring checks (README §Exit status); `audit.log` records audited API actions | The four-gauge drift between this row and the handler was resolved 2026-12-13 (G-9): both now name the seven gauge families the binary emits. No central collection; log forwarding is the deployer's job |
| **A.8.19** Installation on operational systems | [Implemented] | MSI built with WiX 3.14 (`installer/Product.wxs`), NSIS setup (`installer/volundex.nsi`), Intune/SCCM packaging in `deployment/README.md` with install, uninstall and detection scripts, return codes 0/3010/1603 and a documented `Detect-Volundex.ps1` contract | Unsigned (G-1), so a WDAC/AppLocker publisher rule requires the customer to re-sign or allow by hash |
| **A.8.20** Networks | [Implemented] | Listener binds `127.0.0.1` by default. Every process gets a token whether one is supplied or not; a non-loopback `--bind` is refused with exit 2 unless machine policy sets `allow-bind=true` **and** a token is supplied (`src/main.cpp`, verified 2026-12-14: `serve --bind 0.0.0.0 --no-token` exits 2 naming `allow-bind`). No HTTP client and no general outbound path exists in the code; the only user-invoked outbound SMB paths are `volundex shares --remote \\HOST` and CLI scans of a UNC target. No inbound firewall rule is needed because loopback is not reachable off-box | If an operator deliberately binds a routable address, the API speaks plain HTTP — the token is then exposed to the wire. `TEST-PLAN.md` E2 shows `--bind 0.0.0.0` alone, which is stale: the refusal needs `--no-token` and, with policy present, `allow-bind=false` (G-9) |
| **A.8.21** Security of network services | [Implemented] | Four independent request guards on every API call: exact `Host` allow-list (`127.0.0.1`, `localhost`, `[::1]`), loopback-only `Origin` parse, `Sec-Fetch-Site: cross-site` rejection, and an exact MIME-essence `Content-Type: application/json` gate on POST (`src/api.cpp:412-478`). 64 KiB header cap, 64 MiB body cap (`src/http.cpp:24-25`) | No TLS by design (`docs/ARCHITECTURE.md` §Why the HTTP layer is hand-rolled); no rate limiting, which is acceptable for a loopback service and stated as out of scope in `SECURITY.md` |
| **A.8.24** Use of cryptography | [Partial] | Explicit position, stated rather than implied: **no data at rest is encrypted, and no channel is encrypted.** The session token is held in process memory and not persisted by `serve`; `volundex service install` stores the service token in the service Environment value (plaintext HKLM). Snapshots are plaintext by format design (`src/snapshot.cpp` file header). Confidentiality at rest is delegated to BitLocker (`docs/SECURITY-POSTURE.md` §6) | Residual risk: a snapshot is readable by any process that can read the file's ACL; a page or hibernation file may retain the token; `--bind` beyond loopback sends the token in clear; the optional service stores its token in the registry. Snapshots carry a CRC-32 trailer (v3+) that detects corruption but is not a MAC/signature, and no encryption at rest (G-6) |
| **A.8.25** Secure development life cycle | [Partial] | CI on two independent toolchains (MSVC and clang-cl) with `selftest` as a gate (`.github/workflows/ci.yml`); review before merge; DCO; SemVer + Keep-a-Changelog; an adversarial review run against the development brief, with its findings ranked and fixed in-tree | No documented release checklist, no signed commits, no provenance attestation (SLSA/Sigstore) for the artefact. `docs/PROVENANCE.md` §5 records what bit-reproducibility does and does not yet hold |
| **A.8.26** Application security requirements | [Implemented] | Requirements are written before the code in `SECURITY.md` §Threat model: assets, assumed attacker, and explicit in-scope/out-of-scope lists. The five design requirements — loopback only, token for anything else, no egress, read-only, snapshots are hostile input — are each testable and each appear in `TEST-PLAN.md` §E and §A | Threat model is prose, not a formal attack-tree or LINDDUN analysis |
| **A.8.28** Secure coding | [Implemented] | Rules in `CONTRIBUTING.md` (no recursion over the tree, RAII for every handle, fixed-width types on disk, `static_assert` on layout, no exceptions in hot paths) plus the specific hardening: 64-bit-safe bounds (`src/tree.cpp:62,79`), `vlen > len \|\| voff > len - vlen` in the MFT attribute walk (`src/mft.cpp:658`), UNC refusal (`src/api.cpp:165,224`), CSRF quartet (`src/api.cpp:412-478`), and binary hardening: the non-MSVC build compiles with `-mguard=cf -fstack-protector-strong` and links `-mguard=cf`; the PE load config carries the GuardCF function table (`GuardFlags 0x10500`, 1,334 entries) and a stack cookie (`llvm-readobj --coff-load-config`) | Rules are enforced in review by humans, not by an automated linter; there is no `.clang-format` or `.clang-tidy` in the tree by choice |
| **A.8.29** Security testing in development and acceptance | [Partial] | `volundex selftest` ships inside the binary and emitted **1428 passing checks, 0 failures, exit 0** on `build-cli/volundex.exe`, `build2/volundex.exe` and the current `dist/` payload (`volundex selftest \| grep -c "^PASS"` → 1428 PASS / 0 FAIL, exit 0; 2026-12-22); the previous 2026-12-14 dist payload emitted 845. Coverage spans the core tree/JSON, snapshot naming and checksums, snapshot v3/v4/v5 loading and v5 provenance, the refused v1/v2 downgrade, the v4/v5 USN checkpoint round trip, NTFS record bounds and the MFT parser, the query language (incl. `group:`), scan filters and targets, zip inspection, content search (text/OOXML/PDF/ZIP/ODS/gzip), metadata, drives/shares/watch, saved shares and search templates, detail columns and compression ratio, VSS helpers/refusals, service helpers/refusals, restricted mode, export writers, settings/policy (`policy/*` 22 checks), leveled log diagnostics and the API audit trail (`audit/*` 48 checks, `loglevel/*` 21 checks), web UI (8 native `web/*` assertions plus 248 browser cases), and shell integration; the HTTP parser refuses two conflicting `Content-Length` fields with 400 before the body is read (`http/conflicting-content-length`), and the selftest sweeps its `%TEMP%\volundex-selftest-*` leftovers after all suites; the parser cases are synthetic malicious inputs (`runlist/truncated-rejected`, `fixup/corrupted-sectors-rejected`, `attrs/overrun-rejected`). Adversarial review findings and their fixes are recorded in the internal review record; `TEST-PLAN.md` is the acceptance script for a customer | No fuzzing harness in the repository, no SAST/SCA job in CI, no independent pen test (G-2). `TEST-PLAN.md` reflects the 1428-check suite and 2026-12-22 artefacts (G-10 closed 2026-12-16, re-synced 2026-12-19). Still UNVERIFIED: 1.0.1 upgrade |
| **A.8.31** Separation of development, test and production | [Partial] | There is no production environment to separate: development builds are local, and the release artefact is built by CI on a clean `windows-latest` runner (`.github/workflows/ci.yml`). Test data is the checkout itself | No staging ring or smoke environment; a release is "whatever CI built on the tagged commit" |

### 2.1 The monitoring surface, itemised

A.8.16 is the control most often asked for by name, so the endpoints are listed explicitly.

| Endpoint | Auth | Emits | Contains personal data? |
|---|---|---|---|
| `GET /healthz` | None | `{"ok":true}` | No |
| `GET /metrics` | Token | Eight gauge types include `volundex_scans`, `volundex_scan_files`, `volundex_scan_bytes`, `volundex_scan_done`, `volundex_scan_duration_seconds`, `volundex_scan_errors`, `volundex_scan_denied_opens`, `volundex_scan_files_per_second`, with id and path labels on the per-scan series (verified on 2026-12-22) | Path label, yes |
| `GET /api/v1/meta` | Token | Product, version, computer name, scan count, engine availability | Computer name, yes |
| `GET /api/v1/scans` | Token | Per-scan state, engine, elapsed, files, dirs, bytes, errors | Paths, yes |
| `GET /api/v1/scans/{id}/history` | Token | The `history.tsv` series for one root | Paths, yes |

`/healthz` is deliberately unauthenticated so a supervisor can liveness-check the process without
holding the token; it returns no data. Everything that names a path requires the token.

---

## 3. ISO/IEC 25010:2023 product quality

One row per characteristic of the 2023 model. Each "measurement" is something a reviewer can
repeat, not an adjective.

| Characteristic | Position | Measurement or mechanism | Status |
|---|---|---|---|
| Functional suitability | 111 Implemented / 8 Partial / 11 Missing (85.4% strict, 88.5% weighted). In scope, 120 rows yield 92.5% strict and 95.8% weighted. Ten omissions are intentional. Explorer drag-and-drop remains missing. | the capability matrix records 130 capability rows with a status each; accuracy is asserted against PowerShell on a 75,432-file tree — 12,435,646,395 bytes reported byte-identically; `volundex selftest` passes 1428 checks on the working tree and the current 2026-12-22 dist payload (the previous 2026-12-14 payload: 845) | [Implemented] |
| Performance efficiency | Walker and MFT measured on one machine and one volume; cross-tool number exists against TreeSize only | `volundex bench --repeat 3` → 930,095 files/s warm on 75,432 files / 11.6 GiB; 729,268 files/s on 2.36 M files warm; 162,317 files/s cold. MFT, elevated, on `C:\`: 2.454 s warm best-of-3 (pre-fix 2026-12-13 build, historical; current engine: [RELEASE-RUN.md](RELEASE-RUN.md) §7) (~585,000 files/s), 5.853 s cold; walker 12.018 s cold; TreeSize Professional 9.9.1 on the same volume 54.470 s / 60.409 s — see `README.md` §Performance, `docs/BENCHMARK-TREESIZE.md`, `docs/MFT-BENCH.md`. The MFT totals defect is closed (2026-12-14): the elevated re-run reports 0 implausible records, 1,656,137 files and 1.49 TB allocated against 1.43 TB used (+3.8%, the expected sparse/compressed difference) | [Implemented] |
| Compatibility | Windows x64 only, but zero runtime prerequisites | Single static PE32+ importing only system DLLs; MSI, NSIS, portable zip and Intune package; exports in ten formats (CSV, JSON, HTML, PDF, XLSX, XLS, XML, SQLite, text, RTF) that open in Excel, LibreOffice, any PDF reader and any SQLite client. ARM64 unsupported in 1.x (`CONTRIBUTING.md`) | [Partial] |
| Interaction capability | Keyboard-operable in parts; mouse-complete | `docs/ACCESSIBILITY.md` — WCAG 2.2 AA gap assessment, **not yet conformant** (2026-12-18 recount: 32 Met-marked = 29 Met + 3 Met with AT unverified, 7 Partial, 9 N/A, 2 UNVERIFIED of 50; no AT pass). ARIA roles/labels and live regions are present in `web/index.html` (scan tabs `role="tablist"`, language selector `aria-label` + translated `data-i18n-aria` labels); error association via `aria-invalid`/`aria-describedby` with inline `role="alert"`; `:focus-visible`, `prefers-reduced-motion`, `forced-colors` and `prefers-contrast` blocks in `web/styles.css` (forced-colors/High Contrast untested); contrast: all text tokens ≥5.46:1, control boundaries 3.08–3.62:1 | [Partial] — see §6 |
| Reliability | Deterministic on hostile input; no resident state by default (optional service host) | 1428 self-tests on the working tree and the current 2026-12-22 dist payload (previous 2026-12-14 payload: 845), including malformed snapshot, corrupted `$MFT`, content-parser bounds and USN-checkpoint cases; every HTTP handler wrapped in `try/catch` (`src/http.cpp:214-221`) so a parse failure returns 500 instead of terminating; snapshot diffed against itself is the project's cheapest invariant (`CONTRIBUTING.md`) | [Implemented] |
| Security | §2 is the answer; the short version is no egress, loopback only, token, read-only | `SECURITY.md`, `docs/SECURITY-POSTURE.md`, and the 7-step verifiable assertion list in §8 of that file | [Partial] — unsigned, untested by a third party |
| Maintainability | 65,500 lines of C++20 in 93 source/header files, no third-party source, one build system | `wc -l src/*.cpp src/*.h` (2026-12-22: 54 .cpp, 39 .h); `CMakeLists.txt` + Ninja; SPDX headers on every file; `CONTRIBUTING.md` style rules; `selftest` compiled from the same translation units as the product; reproducible build flags (`-Wl,--no-insert-timestamp` / `/Brepro`) | [Implemented] |
| Flexibility | Adaptable at the boundary, closed in the middle | CLI (29 command names: `scan`, `du`, `top`, `find`, `dupes`, `unique`, `snapshot`, `diff`, `compare`, `refresh`, `export`, `zip`, `chart`, `print`, `serve`, `schedule`, `run`, `history`, `open`, `excludes`, `bench`, `drives`, `shares`, `service`, `watch`, `doctor`, `selftest`, `profile`, `settings`), local HTTP API (per-view routes including the query language, bounded content search and ZIP inspection), ten export formats, snapshots and diff, settings file and machine policy, Task Scheduler XML and task plans, optional Windows service host. No plugin system — deliberate: every extension point is a new attack surface | [Implemented] |
| Safety | Read-only by construction; fails closed | No delete/move/rename/write into a scanned tree; product deletions are limited to its own data-dir files and explicit elevated objects (audit rotation, schedule plan removal, the VSS shadow created by `--vss-create`, `service uninstall`, stored template removal, selftest temp files). Refusals are explicit and non-negotiable: UNC target in the HTTP API (`src/api.cpp:224`; CLI accepts plain UNC by design), routable bind with `--no-token` (exit 2), MFT without elevation (exit 1, both verified 2026-12-13), VSS create and service install without elevation (exit 2, verified 2026-12-15). Denied paths are counted, never retried with other credentials | [Implemented] |

---

## 4. ISO/IEC 5055:2021 structural weaknesses

**No formal ISO/IEC 5055 score has been produced.** There is no CISQ-certified analyser run, no
per-KLOC weakness density, and no automated measurement in CI. What follows is a hand-mapped
checklist of the eight CWEs behind the standard's security and reliability categories, each traced
to the code that handles it, with the review that found the original defects named where one exists.

| CWE | Weakness | Where it is handled | Status |
|---|---|---|---|
| CWE-119 | Improper restriction of operations within a memory buffer | Every parser that accepts untrusted bytes is bounds-checked: snapshot node names (`src/snapshot.cpp:183`), MFT attributes (`src/mft.cpp:658`), HTTP header and body (`src/http.cpp:199-205`) | [Implemented] |
| CWE-125 | Out-of-bounds read | `src/mft.cpp:658` rejects `vlen > len \|\| voff > len - vlen` before any attribute value is read. This exact check replaced a 32-bit addition that wrapped; the defect and its trigger are recorded as finding 3 in the internal review record | [Implemented] |
| CWE-787 | Out-of-bounds write | The snapshot loader compares declared node count, name blob and root label against the file size before allocating (`src/snapshot.cpp:146`), and clamps any parent index that does not point strictly backwards. Finding 2 in the internal review record | [Implemented] |
| CWE-190 | Integer overflow or wraparound | The fix pattern is subtraction instead of addition: `n.name_len > names.size() - n.name_off` (`src/tree.cpp:62,79`, `src/snapshot.cpp:183`). The original `name_off + name_len` wrap is finding 2(a) in the internal review record | [Implemented] |
| CWE-22 | Path traversal | Structurally impossible rather than checked: the UI is compiled into the binary and routed from a fixed in-memory table keyed by literal request path (`src/api.cpp:480-510`), and no request path is ever concatenated onto a filesystem path. Snapshot and diff paths are validated separately (`src/api.cpp:155-230`) | [Implemented] |
| CWE-352 | Cross-site request forgery | `Host` allow-list, loopback-only `Origin`, `Sec-Fetch-Site: cross-site` rejection, and an exact JSON MIME-essence gate that forces a preflight (`src/api.cpp:412-478`). The `HttpOnly; SameSite=Strict` cookie never travels cross-site. Guard table and reproduction commands in `docs/SECURITY-POSTURE.md` §5.1 | [Implemented] |
| CWE-918 | Server-side request forgery | UNC targets (`\\host\share`, `//host/share`) are refused in scan requests and in snapshot/diff paths (`src/api.cpp:165,224`) because opening one makes Windows authenticate to a remote host. There is no HTTP client and no DNS resolver to redirect in the first place | [Implemented] |
| CWE-400 | Uncontrolled resource consumption | Header cap 64 KiB and body cap 64 MiB (`src/http.cpp:24-25`); content search bounded per file and per request (`src/api.cpp:803-804`); every result limit clamped to 1–5,000 (`src/api.cpp:642-763`); `history.tsv` capped at 5,000 lines; snapshot allocation predicted from file size before `resize` | [Partial] — running scans are retained in memory until deleted (`ScanRegistry`, `src/api.h:52`) and DELETE does not interrupt an in-flight walk. Loopback only, so the DoS is self-inflicted; `SECURITY.md` lists it as out of scope |

Two things this table does not claim: that the codebase is free of these weaknesses, and that the
hand-mapping would survive a machine analyser. It is a record of what was fixed, where, and on
what evidence.

---

## 5. EU Cyber Resilience Act — Regulation (EU) 2024/2847

The CRA entered into force on 2024-12-10. Reporting obligations under Article 14 apply from
**2026-09-11**; the remaining obligations apply from **2027-12-11**. Volundex 1.0.0 predates
conformity assessment, and no CE mark is applied.

| Obligation | Status | Mechanism / evidence | Note |
|---|---|---|---|
| Security by design and by default (Art. 13(1), Annex I Part I) | [Implemented] | Read-only by construction; loopback bind by default; token required for anything else; no egress code path. `SECURITY.md` §Threat model states the design requirements before the implementation | The strongest evidence is absence: no HTTP client, no update channel, no privileged helper |
| Risk-based approach and documented assessment | [Partial] | `SECURITY.md` §Threat model: assets, assumed attacker, in-scope and out-of-scope lists, hardening recommendations. `docs/SECURITY-POSTURE.md` adds the attack-surface table | Not a CRA-format risk assessment with likelihood/impact scoring; no Annex VII technical file |
| Component inventory / SBOM (Annex I Part II) | [Implemented] | `sbom/volundex.cdx.json` — CycloneDX 1.5, generated by `tools/sbom.py`, the shipped files, the embedded page, the third-party code compiled into them (LLVM and mingw-w64 runtime libraries, NSIS engine, WiX dialogs) with licences and a dependency graph, and the five build tools | The list is short by design, not by omission — every import is an OS DLL: `WS2_32`, `SHELL32`, `ADVAPI32`, `NETAPI32` (`NetShareEnum`, `volundex shares`), `VSSAPI` (read-only shadow enumeration), `ole32`, `WINSPOOL.DRV`, `GDI32`, `KERNEL32`, `USER32` plus 13 `api-ms-win-crt-*` API sets |
| Coordinated vulnerability disclosure (Annex I Part II) | [Implemented] | `SECURITY.md`: GitHub private vulnerability reporting, 3 / 10 / 90 day targets, supported-version table, coordinated disclosure, credit policy. `docs/SECURITY-POSTURE.md` gives reviewers reproducible checks | No dedicated security mailbox or PGP key; the private route is GitHub's Security tab only — G-8 |
| Security updates for a stated support period (Art. 13(8)) | [Partial] | `SECURITY.md` states that 1.0.x receives fixes in patch releases and that there are no LTS branches; updates are delivered as a new signed artefact the customer deploys | No stated end date for the support period, and no auto-update by design, so the customer's patch cadence is the real control (G-5) |
| Vulnerability reporting to ENISA / CSIRT (Art. 14) | [Process] | Not applicable to a non-commercial open-source project today; becomes a manufacturer obligation the moment the product is placed on the market commercially | No internal runbook for a 24-hour early warning; the Article 14 clock has already been running since 2026-09-11 for any commercial placement |
| Technical documentation (Annex VII) | [Partial] | `docs/ARCHITECTURE.md`, `docs/SECURITY-POSTURE.md`, `TEST-PLAN.md`, `CHANGELOG.md` and this document together cover design, risk, tests and changes | Not assembled as a single Annex VII file with a conformity declaration |
| CE marking and conformity assessment (Art. 30-31, Annex VIII) | [Gap] | None. No CE mark, no EU declaration of conformity, no notified body or self-assessment record | A disk analyzer is not in Annex III ("important products"), so the route would be internal control (Annex VIII Part I) — self-assessment, no notified body. Still a manufacturer obligation, not an author one |
| User information (Annex II) | [Implemented] | `README.md` §Security and §Install, `SECURITY.md` §Hardening recommendations, `docs/SECURITY-POSTURE.md` §6 data classification, and the `volundex doctor` self-report | Written for a technical reader; not reviewed against Annex II's checklist wording |

### 5.1 Where the obligation actually lands

The CRA applies to products "placed on the market in the course of a commercial activity". A free
Apache-2.0 component distributed from a public repository, with no monetisation, no paid support
and no hosted service, is not that. Two consequences follow, and they point in opposite directions:

- **As published**, Volundex is at most an *open-source software steward* under Article 24: the
  duties are to have a cybersecurity policy and to cooperate with market surveillance authorities.
  A steward does not CE mark. `SECURITY.md` and this document are the beginning of that policy;
  they are not a complete one.
- **As soon as a vendor bundles Volundex into a commercial product**, that vendor becomes the
  manufacturer. It owns the conformity assessment, the CE mark, the Annex VII file, the Article 14
  reporting channel and the support-period commitment. It cannot inherit any of that from this
  repository, and nothing here should be read as offering it.

The honest summary: Volundex is built as though the CRA applied — no egress, CVD, SBOM, security
updates — because those are good engineering, not because a certificate exists.

---

## 6. EN 301 549 v3.2.1, WCAG 2.2 AA and the European Accessibility Act

The normative detail lives in **`docs/ACCESSIBILITY.md`**, published with this document. This
section is the compliance-view summary and deliberately does not duplicate it; where the two
disagree, the accessibility statement governs on accessibility facts and this document governs on
control status.

Directive (EU) 2019/882 (the European Accessibility Act) has applied since **2025-06-28**. EN 301
549 v3.2.1 is the harmonised standard that gives a presumption of conformity; WCAG 2.2 AA is the
level it points at for web content.

| Clauses | Requirement | Evidence in Volundex | Status |
|---|---|---|---|
| EN 301 549 §9.1-9.4 (web content, via WCAG 2.2 A/AA) | Perceivable, operable, understandable, robust | Criteria assessed against the shipped bundle (2026-12-18 recount): landmarks and labelled groups, treegrid/table/dialog roles and states, `aria-rowindex`, `#scan-status` polite live region, skip link, modal `inert` focus containment, treemap `aria-label`/text alternative, inline `aria-invalid` + `role="alert"` error association | [Partial] — **WCAG 2.2 AA gap assessment — not yet conformant (2026-12-18 recount: 32 Met-marked = 29 Met + 3 Met with AT unverified, 7 Partial, 9 N/A, 2 UNVERIFIED of 50; no AT pass)**; per-criterion table in `docs/ACCESSIBILITY.md` §4 |
| EN 301 549 §9.2.1 / WCAG 2.1.1 (keyboard) | All functionality operable from a keyboard | Tree grid arrows/Enter/Space/Home/End/type-ahead; table grid arrows/Enter/Space/Ctrl+C; treemap arrows/Enter/Space/Esc; tabs arrow keys; sortable headers Enter/Space; splitter arrows/Home/End; dialog Esc (`docs/ACCESSIBILITY.md` §4) | [Implemented except named partials — type-ahead not disableable; no pause control 2.2.2] |
| EN 301 549 §9.1.4.3 / WCAG 1.4.3, 1.4.11 (contrast) | 4.5:1 text, 3:1 non-text | All text tokens ≥5.46:1 on every surface (light and dark); `--ctl-border` control boundaries 3.08–3.62:1; `--tm-other-line` 3.34/3.05:1; focus ring 9.55/6.16:1; treemap label fill enforced ≥4.8:1 (`docs/ACCESSIBILITY.md` §3) | [Implemented] — computed, not pixel-sampled |
| EN 301 549 §9.2.4.7 / WCAG 2.4.7 (focus visible) | Visible focus indicator | Global `:focus-visible` 2 px `--focus` outline; containers/tabs/gutters/treemap have inset rings (`docs/ACCESSIBILITY.md` §4) | [Implemented] |
| EN 301 549 §9.2.3.3 / WCAG 2.3.3 (animation) | Respect reduced-motion | `@media (prefers-reduced-motion: reduce)` plus JS `reducedMotion()` guard on treemap zoom | [Implemented] |
| EN 301 549 §11 (software) and §12 (documentation and support) | Software must expose its controls to assistive technology; documentation must be accessible | The UI is rendered by the user's own Edge/Chrome, so the accessibility tree is Chromium's; browser audit at 764×429 and 1280×800 recorded; product documentation is plain Markdown | [Partial] — no NVDA/JAWS/Narrator pass, no physical high-contrast theme test or comprehensive audit (G-3). The browser tests emulate forced colors |
| Directive (EU) 2019/882 scope | Applies to in-scope products and services placed on the EU market | The microenterprise exemption in Art. 4(5) covers *service* providers only; a product supplier cannot rely on it. A free, non-commercial tool is outside the commercial-activity scope, but any organisation deploying it — especially a public body — may still be bound by its own procurement or accessibility policy | [Process] |

The treemap is still the honest weak point: it is a `<canvas>` with a dynamic `aria-label` and a
text alternative (`#tm-alt`) and keyboard navigation (arrows/Enter/Space/Esc), but its tiles are
not individually exposed as accessible objects. The tree grid next to it carries the same data in
an accessible structure, which is the mitigation. Reflow below 320 CSS px and 200 % text remain
partial/unmeasured (1.4.10, 1.4.4); no screen-reader, forced-colors or automated scanner pass has
been run, so none of this is a certification. `docs/ACCESSIBILITY.md` §6 lists the remaining gaps in
priority order.

---

## 7. Data protection (GDPR)

Volundex the software processes nothing on its own behalf: the authors receive no data, operate no
service and are not a processor. The processing happens on the deployer's machine, under the
deployer's control. The questions below are the ones a DPO will actually ask.

| Question | Answer | Evidence |
|---|---|---|
| Does Volundex process personal data? | Yes, indirectly. A path such as `C:\Users\j.smit\Documents\2026-salaris.xlsx` identifies a person and reveals subject matter. File names, paths and owner SIDs are personal data when linked to an identifiable person; sizes and timestamps are metadata about that person's activity | `docs/SECURITY-POSTURE.md` §6 data classification |
| Who is the controller? | The organisation that deploys Volundex. The authors are not a controller or processor: no data is transmitted to them and no service is operated | §1.2 — every data category persists only on the local machine |
| What is the lawful basis? | For an employer scanning corporate devices: legitimate interests (Art. 6(1)(f)), or legal obligation (Art. 6(1)(c)) for records-retention work. Employee monitoring adds Art. 88 and national implementing rules — in the Netherlands the UAVG, with works-council consultation where the tool becomes monitoring. Consent is a poor fit for employer-mandated tooling | Deployer's determination; the software does not record a basis |
| Is it a systematic monitoring system? | A scan is a point-in-time inventory, not continuous monitoring. Scheduled scans (`volundex schedule`) approach monitoring and should be covered by the deployer's DPIA if they cover employee devices | `src/main.cpp:709-726` Task Scheduler XML, `LeastPrivilege` |
| Data minimisation | The scan reads metadata only. Content is read only on an explicit content search, which is bounded, read-only and returns paths rather than content | `src/api.cpp:799-830` |
| Retention and storage limitation | `history.tsv` is capped at 5,000 lines and drops the oldest quarter on overflow (`src/history.cpp:23,101-108`). Snapshots and exports are user-owned files with no automatic expiry — retention is the deployer's policy | `src/history.cpp` |
| Erasure (Art. 17) | Delete the snapshot or export file; delete `history.tsv` to remove the scan series; run `--no-history` to prevent future records. Uninstall removes program files but leaves `history.tsv` behind (G-7) | `installer/volundex.nsi:184-209`, `installer/Product.wxs` |
| Transfers outside the EEA (Art. 44) | None. No network egress exists in the binary, so there is no transfer, no sub-processor and no third-country safeguard to document | `llvm-objdump -p build-cli/volundex.exe` — no HTTP client, no DNS |
| Security of processing (Art. 32) | Access control is the filesystem ACL on `%LOCALAPPDATA%`, plus BitLocker for at-rest encryption. The application adds a session token for its API but does not encrypt its own files. State this plainly in any DPIA: a snapshot is plaintext | §2 A.8.24 |
| Records of processing (Art. 30) | Not applicable to the authors. The deployer's RoPA should list "disk inventory of endpoint volumes" with the categories above | — |

The practical warning for a deployer: a snapshot is a complete filename inventory of a volume. It
is exactly the artefact a DPIA would call sensitive, and it is not encrypted. Treat it as
confidential, keep it inside the ACL boundary, and do not attach one to an issue or a ticket.

---

## 8. Open gaps

Each gap has one owner role and a target quarter. Quarters are calendar quarters; the first is the
one after this document's date.

| ID | Gap | Why it matters | Owner | Target |
|---|---|---|---|---|
| G-1 | Binaries and installers are unsigned; no Authenticode, no timestamp, no SmartScreen reputation | WDAC/AppLocker publisher rules, SmartScreen prompts and any customer "trusted publisher" control cannot be satisfied; integrity rests on a published SHA-256 only. `docs/PROVENANCE.md` §4 states the same limit | Maintainer (release engineering) | 2027-Q1 |
| G-2 | No independent penetration test and no formal static-analysis (ISO 5055) score; the SBOM is produced by `tools/sbom.py` at release rather than by the build system | §2 A.8.29 and §4 rest on internal review and self-tests. A third party has never tried to break the parsers, and the CWE mapping is hand-made | Maintainer (security) | 2027-Q2 |
| G-3 | No screen-reader audit (NVDA/JAWS/Narrator), no physical high-contrast theme test or comprehensive automated accessibility audit; contrast failures were fixed in the 2026-12-14 accessibility pass (all text tokens ≥5.46:1; control boundaries 3.08–3.62:1); UI localisation is partial (5 locales en/nl/de/fr/es, web chrome only, 855 keys) | §6 claims structure, not conformance. WCAG 2.2 AA cannot be asserted without an audit, and the treemap is canvas-only (G-3) | Accessibility workstream | 2027-Q1 |
| G-4 | ~~MFT record parsing incomplete~~ - **closed 2026-12-14** | The skipped update-sequence fixup on raw `$MFT` records was the root cause. The elevated re-run reports 0 implausible records, 1,656,137 files (+15.3%) and 1.49 TB allocated against 1.43 TB used (+3.8%). Re-measurement is still owed on ReFS, 4Kn-native and BitLocker volumes | Maintainer (engine) | Closed on NTFS 4K |
| G-5 | Support period has no stated end date; no LTS branch; no auto-update | CRA Art. 13(8) expects a support period the customer can plan against. `SECURITY.md` says "1.0.x" and stops there | Maintainer (security) | 2027-Q1 |
| G-6 | No MAC or signature on snapshots (CRC-32 trailer since v3 detects corruption only); no encryption at rest | A rewritten snapshot with a recomputed CRC is accepted. Confidentiality depends entirely on the volume's ACL and BitLocker | Maintainer (engine) | 2027-Q3 |
| G-7 | `history.tsv` survives uninstall in both installers; no secure-erase path | Erasure requests need a manual step the uninstaller does not prompt for; deleted files remain recoverable until overwritten | Maintainer (installer) | 2027-Q2 |
| G-8 | No dedicated security mailbox or PGP key; private reporting is GitHub's Security tab only | CVD is only real if the channel is monitored; `SECURITY.md` documents GitHub private vulnerability reporting and an issue-based contact-request fallback | Maintainer (security) | 2027-Q1 |
| G-9 | The packaged README lists seven gauge families. Run 27 added `volundex_scan_denied_opens`. | A reader can miss a diagnostic signal. The monitoring table above lists all eight. | Maintainer (docs) | Correct the packaged README when the publisher URL is set and verify the extracted copy against `GET /metrics`. |
| G-10 | `volundex doctor` historically labelled the suite "25 core + 11 NTFS parser checks" | Resolved: the binary emitted 268 checks on 2026-12-13, **1087 checks on the 2026-12-15 working tree and the 2026-12-16 release payload**, and **1428 checks on the 2026-12-22 working tree and release payload** (0 failures, exit 0); `doctor` points at `volundex selftest` rather than restating a count. `TEST-PLAN.md` was re-synced to 1428 checks and the 2026-12-22 artefacts on 2026-12-19 (earlier 1087 checks / 2026-12-16 artefacts on 2026-12-16) | Maintainer (docs) | Closed 2026-12-16; re-synced 2026-12-18 |
| G-12 | No redaction or path masking in exports; no TLS if `--bind` is used off-box | A.8.11 is a gap and A.8.24's plaintext exposure gets worse the moment someone binds beyond loopback | Maintainer (product) | 2027-Q3 |
| G-13 | ~~VSS snapshot creation success path UNVERIFIED~~ - **closed 2026-12-19** | The first elevated run showed it could not work; it was fixed (`src/vss.cpp`), and creation, scan, clean-up and `--vss-keep` are measured by `deployment\Elevated-Measure.ps1` ([RELEASE-RUN.md](RELEASE-RUN.md) §7). Writers are left out by design: the view is crash-consistent | Maintainer (engine) | Closed |
| G-14 | Windows service host (`service install\|uninstall\|status\|run`): elevated lifecycle exercised by `deployment/Elevated-Checks.ps1` ([RELEASE-RUN.md](RELEASE-RUN.md) §7), fallback-token path not; service token is stored plaintext in the service Environment value | `CreateService`/`DeleteService`, SCM start/stop, service HTTP serving and token persistence could not be executed without elevation; unelevated refusals and `service status` are verified, and 28 `service/*` checks pass | Maintainer (engine) | 2027-Q1 |

---

## Appendix A — evidence commands

Run these on the machine under review; each row proves the claim in the section named. Output, not
assertion.

| # | Command | Proves | Section |
|---|---|---|---|
| 1 | `sha256sum build-cli/volundex.exe` | Artefact identity; compare against the hash published with the release | §1.1 |
| 2 | `llvm-objdump -p build-cli/volundex.exe \| grep -i "DLL Name"` | No HTTP client, no DNS, no `bcrypt`; `NETAPI32` present for read-only share enumeration only | §2 A.5.23, A.8.24 |
| 3 | `volundex doctor` | Build, elevation, data directory, network surface, self-test entry point | §1.1, §2 A.8.9 |
| 4 | `volundex selftest` | 1428 checks on 2026-12-22 (`build-cli`, `build2` and the dist payload; the previous 2026-12-14 payload was 845) — parser, tree, snapshot (v3-v6 legacy + provenance + checkpoint), USN decode/verdict, query (incl. `group:`), filters, zip, content search (text/OOXML/PDF/ZIP/ODS/gzip), metadata, drives, shares, saved shares, search templates, watch, detail columns, compression ratio, VSS, service, restricted mode, export writers, policy/settings, log-level/audit, web UI (i18n/tabs/UIA), shell integration — exit non-zero on failure | §2 A.8.29, §4 |
| 5 | `curl.exe -s -o NUL -w "%{http_code}" -H "Host: evil.com" http://127.0.0.1:8787/api/v1/meta` → `421` | DNS-rebinding guard | §2 A.8.21 |
| 6 | `curl.exe -s -o NUL -w "%{http_code}" -X POST -H "Content-Type: text/plain" -d "{}" http://127.0.0.1:8787/api/v1/scans` → `415` | MIME-essence gate and preflight forcing | §4 CWE-352 |
| 7 | `Get-NetTCPConnection -OwningProcess (Get-Process volundex).Id` | One `LISTEN` on 127.0.0.1, zero `Established` | §2 A.8.20 |
| 8 | `volundex serve --bind 0.0.0.0 --no-token` → refusal, exit 2 (verified 2026-12-13) | Fail-closed network policy | §3 Safety |
| 9 | `volundex scan C:\Windows\System32 --engine walk` | Hardlink-aware totals — prints `N extra hardlink name(s) not counted twice (X reclaimed)`. Observed 2026-12-13: 386 names, 883.8 MiB reclaimed | §3 Functional suitability |
| 10 | `volundex bench <folder> --repeat 3` | Throughput claim, reproducible on the reviewer's hardware | §3 Performance efficiency |

Where any of these disagree with the text, the command wins and this document has a defect.
