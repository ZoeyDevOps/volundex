# Security policy

<!-- Maintainers: this policy depends on Settings > Code security > Private
     vulnerability reporting being enabled for the repository. The route below
     is the only private channel, so a repository without it has no intake. -->

## Supported versions

| Version | Supported |
|---|---|
| 1.0.x | Yes — security fixes are shipped in patch releases |
| < 1.0 | No — pre-release builds, not supported |

Only the latest patch release of a supported minor version receives fixes. There are no long-term-support branches.

## Reporting a vulnerability

**Do not open a public issue, pull request or discussion for a security problem.**

Use GitHub's private vulnerability reporting: open <https://github.com/ZoeyDevOps/volundex/security/advisories/new> (the repository's **Security** tab, **Report a vulnerability**). That starts a private security advisory which only the maintainers can read, so the report, the discussion and the fix stay private until a fixed release exists.

If you cannot use GitHub, open an issue containing only the words *security contact request* — no details, no reproducer, nothing about the bug — and a private channel will be arranged before you send anything sensitive.

If you need PGP, say so in the advisory before attaching anything sensitive and a key will be arranged.

A useful report contains:

- the Volundex version (`volundex --version`) and the Windows build (`winver`),
- the command line or HTTP request that triggers the problem,
- what you expected and what happened,
- a crashing input or snapshot file if you have one, and
- whether the process was elevated at the time.

What to expect:

| Stage | Target |
|---|---|
| Acknowledgement | 3 business days |
| Initial assessment (severity, affected versions) | 10 business days |
| Fix or documented mitigation | 90 days from acknowledgement |
| Public disclosure | Coordinated, after a fixed release is available |

Credit is given in the release notes unless you ask to stay anonymous. If a report is out of scope, you will get an explanation rather than silence.

## Threat model

Volundex is a local, single-user analysis tool that runs with whatever privileges it was started with. The threat model follows from that.

**Assets.** The file names, sizes and timestamps of everything on the scanned volume; the contents of snapshots and exports; the integrity of the process while it runs elevated.

**Assumed attacker.** A local unprivileged process or a web page in the user's browser that can reach `127.0.0.1`, plus an attacker who can hand the user a malicious `.volundex` file or a malicious HTTP request. Remote network attackers are only relevant if the operator deliberately binds to a non-loopback address.

### In scope

- **The HTTP server is local-only by default.** `volundex serve` binds `127.0.0.1`. Reaching it requires code already running on the machine, which limits what an attack can gain.
- **Path traversal is structurally prevented.** The UI is embedded into the binary at build time and served from a fixed in-memory table keyed by literal request path. No request path is ever concatenated onto a filesystem path, so `..`, UNC paths, ADS suffixes and encoded separators cannot escape anything — there is nothing to escape to. A request that does not match a route returns 404.
- **A token protects the API by default.** `volundex serve` listens on `127.0.0.1` unless you pass `--bind`, and it generates an API token at start-up unless you give your own with `--token` (`--no-token` turns this off and is not recommended). Every request that does not present the token is rejected with `401` — accepted forms are `Authorization: Bearer TOKEN`, `?token=TOKEN` on first load, and the `HttpOnly` cookie that the first load sets. The browser window Volundex opens itself is started with a key that works once, because other programs can read a command line. This is authentication, not encryption: the API speaks plain HTTP and the documentation says so. Tunnel it if it must cross a network you do not control.
- **No self-elevation.** MFT mode *uses* administrator rights that the process already holds. Volundex never calls `ShellExecute` with `runas`. `scripts\run-elevated.ps1` is a user-invoked `Start-Process -Verb RunAs`, so elevation only ever happens through a UAC prompt the user sees and approves. An unprivileged Volundex stays unprivileged, whatever it is asked to scan.
- **Privileged changes happen only on an explicit command.** A scan, `serve` or an export never touches system configuration. Four opt-in commands do, and they are the privileged surface to review:
  - `volundex service install` (administrator) creates the `Volundex` Windows service: auto-start, **runs as LocalSystem**, serves the loopback API on `127.0.0.1` with a token. The token and port live in the service key's `Environment` value under `HKLM\SYSTEM\CurrentControlSet\Services\Volundex`, which gets a protected SYSTEM + Administrators DACL before the token is written. The command refuses to register an executable that a non-administrator could replace, or plant a DLL beside, so install from `%ProgramFiles%\Volundex` (the MSI or setup puts it there). `volundex service uninstall` removes it.
  - `volundex schedule` registers scans with Task Scheduler via `%SystemRoot%\System32\schtasks.exe`, always started by its absolute path. Tasks it generates run as the creating user with an interactive token at least privilege (`InteractiveToken`, `LeastPrivilege`). `schedule --import-task FILE --apply` registers a task from an XML file as given, so review the file first. `schedule --remove` deletes a task.
  - `--register-source` (administrator) registers the `Volundex` Event Log source under `HKLM\SYSTEM\CurrentControlSet\Services\EventLog\Application`. There is no unregister command: delete that `Volundex` key to remove it.
  - `--register-context-menu` adds "Analyse with Volundex" under `HKCU`, or under `HKLM` for all users with `--machine` (administrator). `--unregister-context-menu` removes it.

  `--restricted-mode` (or `VOLUNDEX_RESTRICTED=1`) refuses `schedule` create/remove, the context menu and `--register-source` on managed machines.
- **No telemetry and no network egress.** The process opens no outbound connections: no update check, no crash upload, no analytics, no DNS lookups. The only socket it creates is the listening socket for `serve`. This is verifiable — run it with a network monitor, or read `src/http.cpp`.
- **Snapshots and request bodies are untrusted input.** A `.volundex` file is a binary format that may have been produced by anything. The reader validates the header, version and lengths, and fails to load rather than parsing past a boundary. HTTP bodies are size-limited, `Content-Length` only, with capped request line and header sizes.
- **Read-only by construction.** Volundex does not delete, move, rename, compress or write to scanned paths. Exports and snapshots are written only where `--json`, `--csv`, `--html`, `--snapshot`, `--out` or the API's snapshot endpoint point them.

### Out of scope

- **Denial of service from your own machine.** Scanning `C:\` is supposed to use the disk heavily; a local user who can already run programs can also just run Volundex. There is no rate limiting on the API and none is planned for a loopback service.
- **Anything an elevated process can read.** If you run Volundex as administrator, it can read files your account cannot. That is the point of MFT mode and it is why the elevation prompt is explicit.
- **Snapshot confidentiality.** A `.volundex` file lists every path on the volume, including names under folders you considered private. It is not encrypted. Treat snapshots and exports as sensitive as the filenames they contain, and do not attach them to public issues.
- **Hardening headers beyond the current set.** The UI is served with a strict `Content-Security-Policy` (`default-src 'none'`, `script-src 'self'`, `style-src 'self'`, `font-src 'none'`, `frame-ancestors 'none'`), `X-Content-Type-Options: nosniff`, `Referrer-Policy: no-referrer` and an `HttpOnly; SameSite=Strict` token cookie. It is not a general-purpose web application, and headers aimed at public web hosting (HSTS and the like) are not planned for a loopback HTTP service.
- **Physical access, compromised administrator accounts, and malicious drivers.** If an attacker is already administrator on the box, Volundex's own guarantees are irrelevant.

## Hardening recommendations

1. Keep the default loopback bind. Only pass `--bind` when you actually need remote access, and always with `--token`.
2. Run unprivileged when you do not need MFT speed. The walker is slower but the blast radius is your own ACLs.
3. Store snapshots and exports somewhere with restrictive permissions; they are inventories of your filesystem.
4. Pin a release by checksum when deploying to many machines, and update on patch releases — 1.0.x is where fixes land.

## CRA-aligned vulnerability handling

The EU Cyber Resilience Act (Regulation (EU) 2024/2847) puts vulnerability handling, component transparency and secure-update duties on manufacturers of products with digital elements. Volundex is a free, Apache-2.0, single-maintainer project rather than a commercial product, but the handling process below is written to the shape the CRA asks for, so that an operator who has to file this in a supplier register has something accurate to file. Nothing here claims compliance with the CRA or with any other regime: it describes a process, and the *Known gaps against the CRA* section below lists where the process is thinner than the regulation.

### Supported versions

| Version | Security fixes | Notes |
|---|---|---|
| 1.0.x (latest patch) | Yes | Fixes ship as a patch release on the 1.0 line. |
| 1.0.x (earlier patches) | No | Upgrade to the latest patch; that is the remediation. |
| < 1.0 (pre-release builds) | No | Development builds, not supported. |

There is one supported version at a time and no LTS branch: the supported version is the latest patch release of 1.0.x, and that is the version a fix will be built against.

### Severity and fix targets

Severity is assessed with CVSS v3.1 (a v4.0 vector may also be published), adjusted for exploitability in Volundex's actual deployment: loopback-only by default, no network egress, and a threat model in which the attacker is already local.

| Severity | CVSS v3.1 base | Target from triage to fixed release |
|---|---|---|
| Critical | 9.0–10.0 | **30 days** |
| High | 7.0–8.9 | **90 days** |
| Medium | 4.0–6.9 | 180 days, or the next scheduled release |
| Low | 0.1–3.9 | Next scheduled release |

These are targets, not contractual SLAs, and a target can be met by a documented mitigation rather than a code change — for example "do not run `serve` with `--bind` on an untrusted network" is a legitimate mitigation for a server-side issue, and will be stated as such in the advisory rather than passed off as a fix.

### Private reporting route

- **GitHub private vulnerability reporting: Security tab → *Report a vulnerability*.** This is the only private channel; it is the same route as the *Reporting a vulnerability* section above. Nothing about a report belongs in a public issue, pull request or discussion.
- Do **not** open a public issue, pull request or discussion for a suspected vulnerability.
- Encryption: say in the advisory that you need PGP before attaching anything sensitive, and a key will be arranged.
- Include what the section above asks for — version, Windows build, the command line or HTTP request, expected versus actual, a reproducer if you have one, and whether the process was elevated.

Reports are handled by the maintainer. There is no security team, no on-call rotation and no 24×7 address; the timelines below assume one person reading advisories on business days in Amsterdam time (CET/CEST).

### What the reporter gets back

| Stage | Commitment |
|---|---|
| Acknowledgement | Target **3 business days**, committed maximum **5 business days**. The tighter 3-day target in the *Reporting a vulnerability* section still applies; the 5-day figure is the outer bound you can rely on. |
| Triage and assessment | Within **10 business days**: the severity you are being given, the versions affected, whether a CVE will be requested, and whether the report is in scope. |
| Fix or mitigation | Within the severity target above. A fixed build is published as a patch release; the advisory names the version that contains it. |
| Credit | Named in the advisory and release notes, or anonymous if you prefer. Say which when you report. |
| Closure | A short write-up of the root cause once the fix ships, unless publishing it would help someone exploit an unpatched installation. |

If a report is out of scope you get an explanation and a pointer to where it belongs, not silence. If the maintainer disagrees with your severity assessment, you get the reasoning and the CVSS vector used, and you are free to publish your own.

### Disclosure

Coordinated disclosure, default embargo of **90 days** from acknowledgement or until a fixed release is available, whichever comes first. Earlier disclosure by agreement is fine; so is a longer embargo if a fix genuinely needs it, as long as that is agreed rather than assumed. Credit and a link to the fixed release are published with the advisory.

CVEs are requested for issues that affect a released version and are judged exploitable in a realistic deployment. Hardening suggestions and issues that require an attacker who is already administrator do not usually get one.

### Component transparency

- **SBOM:** [`sbom/volundex.cdx.json`](sbom/volundex.cdx.json), CycloneDX 1.5, regenerated per release by `python3 tools/sbom.py`.
- **Third-party code:** none in the source. Compiled into the programs are parts of the compiler's standard libraries (LLVM's libc++, libc++abi, libunwind and compiler-rt, and the mingw-w64 runtime), and the installers contain the NSIS engine and the WiX dialogs. The SBOM lists each with its version, licence and the file that holds it; [`NOTICE`](NOTICE) has the texts. A flaw in one of them is fixed by a new Volundex release.
- **Build provenance:** [`docs/PROVENANCE.md`](docs/PROVENANCE.md) — toolchain versions, build commands, checksum verification, signing status. [`.github/workflows/release.yml`](.github/workflows/release.yml) builds and tests the packages, compares the program with the tested one and publishes `SHA256SUMS` next to the files. It has read access only. A maintainer turns its files into a release with [`tools/draft_release.py`](tools/draft_release.py), which never replaces a published file.
- **Consequence for vulnerability reports:** a CVE in a JavaScript framework, an HTTP parser library or a compression library cannot affect Volundex, because none is present. A report that turns out to assume one will be answered with that fact rather than a patch.

### Known gaps against the CRA

Stated here rather than discovered later by an auditor:

1. **No automatic update mechanism.** Volundex never checks for updates and never phones home — a deliberate design choice. The cost is that it cannot notify users of a security release. Operators must watch the repository's releases, or pin and re-evaluate on their own cadence. This is the largest gap against the CRA's secure-update and free-security-update duties.
2. **Releases are not code-signed**, so a user cannot verify a fix came from the maintainer; verification is by SHA-256 against the SBOM (see PROVENANCE.md).
3. **No 24×7 intake, no dedicated security contact, no PGP key published by default** — a key is arranged on request.
4. **Single-maintainer bus factor.** If the maintainer is unavailable, reports sit. There is no second triager.
5. **No formal security testing programme** — no fuzzing in CI, no external audit. `volundex selftest` covers the NTFS parser cases that were written by hand, and the snapshot reader was reviewed against malformed inputs (see `research/`), but that is not a fuzzing campaign.

### No bug bounty

**There is no bug bounty and no payment for vulnerability reports.** Volundex is an unfunded Apache-2.0 project; nobody is paid to triage or fix, and no reward, swag or recognition programme exists. Reports are handled because they are the right thing to do, and credit in the advisory is the only thing offered. Please do not send a report expecting compensation, and please do not treat the absence of a bounty as a reason to disclose without notice.
