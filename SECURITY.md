# Security

Found a way to make Volundex do something it should not? Please tell us in private. We answer, we fix it and we
name you, if you like.

<!-- Maintainers: the private route needs Settings > Code security > Private vulnerability reporting. -->

## Report a problem

**Please do not open a public issue for a security problem.**

1. Go to [Report a vulnerability](https://github.com/ZoeyDevOps/volundex/security/advisories/new). Only you and the maintainer can read it.
2. Tell us the version (`volundex --version`), your system, what you did, what you expected and what happened.
3. Add a file or request that shows it, if you have one. Tell us whether you ran Volundex as administrator.

Cannot use GitHub for this? Open an issue with only the words *security contact request* and no details. You will get a
private way to reach us. Need PGP? Say so before you send anything sensitive.

| What you can expect | When |
|---|---|
| An answer from a person | Within 3 business days |
| Our view: how serious, which versions, what next | Within 10 business days |
| A fix, critical problem (CVSS 9.0 and up) | Within 30 days after that |
| A fix, high (7.0 to 8.9) | Within 90 days after that |
| A fix, medium or low | Within 180 days, or in the next release |
| Publication | Together, when a fixed version is out, or 90 days after our first answer |

These are goals and not a contract. One maintainer reads the reports, on business days in Amsterdam time. If we disagree with
you, you get our reasons and the CVSS score we used. Credit is yours in the advisory and the release notes, unless
you want to stay anonymous. There is no bug bounty: Volundex has no income.

## Supported versions

| Version | Security fixes |
|---|---|
| The newest version, 1.1 | Yes |
| Older versions | No, please update to the newest one |
| Before 1.0 | No |

Volundex never looks for updates by itself. To hear about a new version, choose **Watch > Custom > Releases** on this page.

## Safe use

1. Keep the API on your own computer, which is the default. Use `--bind` only when you must, and never without a token.
2. Run it as administrator only when you want the fast scan of a whole drive.
3. Treat saved scans and exports as confidential. They list every file name.
4. Rolling out to many computers? [Pin the version by hash](docs/ENTERPRISE-DEPLOYMENT.md) and test the update first.

## What we protect, and against whom

**What matters:** the names, sizes and dates of your files, your saved scans, and the program itself while it runs with administrator rights.

**The attacker we think of:** another user or program on your computer without special rights, a web page in your
browser, or someone who sends you a damaged scan file. A computer elsewhere on the network only matters when you open the API
to it. The [threat model](docs/THREAT-MODEL.md) has the details.

- **The HTTP server is local-only by default.** `volundex serve` binds `127.0.0.1`. Reaching it requires code already running on the machine, which limits what an attack can gain.
- **Path traversal is structurally prevented.** The UI is embedded into the binary at build time and served from a fixed in-memory table keyed by literal request path. No request path is ever concatenated onto a filesystem path, so `..`, UNC paths, ADS suffixes and encoded separators cannot escape anything — there is nothing to escape to. A request that does not match a route returns 404.
- **A token protects the API by default.** `volundex serve` listens on `127.0.0.1` unless you pass `--bind`, and it generates an API token at start-up unless you give your own with `--token` (`--no-token` turns this off and is not recommended). Every request that does not present the token is rejected with `401` — accepted forms are `Authorization: Bearer TOKEN` and an `HttpOnly` cookie. A browser gets that cookie from a sign-in link that works once, or by entering the token. The token is never part of an address, and neither the link nor the token is printed when the output goes to a file. This is authentication, not encryption: the API speaks plain HTTP and the documentation says so. Tunnel it if it must cross a network you do not control.
- **No self-elevation.** MFT mode *uses* administrator rights that the process already holds. Volundex never calls `ShellExecute` with `runas`. `scripts\run-elevated.ps1` is a user-invoked `Start-Process -Verb RunAs`, so elevation only ever happens through a UAC prompt the user sees and approves. An unprivileged Volundex stays unprivileged, whatever it is asked to scan.
- **Privileged changes happen only on an explicit command.** A scan, `serve` or an export never touches system configuration. Four opt-in commands do. Together with deleting (below) they are the privileged surface to review:
  - `volundex service install` (administrator) creates the `Volundex` Windows service: auto-start, **runs as LocalSystem**, serves the loopback API on `127.0.0.1` with a token. The token and port live in the service key's `Environment` value under `HKLM\SYSTEM\CurrentControlSet\Services\Volundex`, which gets a protected SYSTEM + Administrators DACL before the token is written. The command refuses to register an executable that a non-administrator could replace, or plant a DLL beside, so install from `%ProgramFiles%\Volundex` (the MSI or setup puts it there). `volundex service uninstall` removes it.
  - `volundex schedule` registers scans with Task Scheduler via `%SystemRoot%\System32\schtasks.exe`, always started by its absolute path. Tasks it generates run as the creating user with an interactive token at least privilege (`InteractiveToken`, `LeastPrivilege`). `schedule --import-task FILE --apply` registers a task from an XML file as given, so review the file first. `schedule --remove` deletes a task.
  - `--register-source` (administrator) registers the `Volundex` Event Log source under `HKLM\SYSTEM\CurrentControlSet\Services\EventLog\Application`. There is no unregister command: delete that `Volundex` key to remove it.
  - `--register-context-menu` adds "Analyse with Volundex" under `HKCU`, or under `HKLM` for all users with `--machine` (administrator). `--unregister-context-menu` removes it.

  `--restricted-mode` (or `VOLUNDEX_RESTRICTED=1`) refuses `schedule` create/remove, the context menu, `--register-source` and deleting on managed machines.
- **No telemetry and no network egress.** The process opens no outbound connections: no update check, no crash upload, no analytics, no DNS lookups. The only socket it creates is the listening socket for `serve`. This is verifiable — run it with a network monitor, or read `src/http.cpp`.
- **Snapshots and request bodies are untrusted input.** A `.volundex` file is a binary format that may have been produced by anything. The reader validates the header, version and lengths, and fails to load rather than parsing past a boundary. HTTP bodies are size-limited, `Content-Length` only, with capped request line and header sizes.
- **Scans are read-only.** No scan opens a file or folder for writing. Volundex does not move, rename, compress or write in scanned paths.
- **Deleting is one separate, guarded path.** It exists on Windows only, in a process that already has administrator rights, after someone turned on Admin mode, which ends after ten unused minutes. Every delete is previewed, compared with the disk again, and confirmed. The Recycle Bin is the default, and a permanent delete needs the typed word `DELETE`. Windows, drive roots and boot files are always refused, and links are never followed. It is off in the Windows service, in restricted and read-only mode, without a token, and when a policy says so. Admin mode prevents accidents; it is not a security boundary against someone who is already administrator. [The details](docs/DELETE.md).
- **Output goes where you point it.** Exports and snapshots are written only where `--json`, `--csv`, `--html`, `--snapshot`, `--out` or the API's snapshot endpoint point them.

## Outside our promise

- **Denial of service from your own machine.** Scanning `C:\` is supposed to use the disk heavily; a local user who can already run programs can also just run Volundex. There is no rate limiting on the API and none is planned for a loopback service.
- **Anything an elevated process can read.** If you run Volundex as administrator, it can read files your account cannot. That is the point of MFT mode and it is why the elevation prompt is explicit.
- **Snapshot confidentiality.** A `.volundex` file lists every path on the volume, including names under folders you considered private. It is not encrypted. Treat snapshots and exports as sensitive as the filenames they contain, and do not attach them to public issues.
- **Hardening headers beyond the current set.** The UI is served with a strict `Content-Security-Policy` (`default-src 'none'`, `script-src 'self'`, `style-src 'self'`, `font-src 'none'`, `frame-ancestors 'none'`), `X-Content-Type-Options: nosniff`, `Referrer-Policy: no-referrer` and an `HttpOnly; SameSite=Strict` token cookie. It is not a general-purpose web application, and headers aimed at public web hosting (HSTS and the like) are not planned for a loopback HTTP service.
- **Physical access, compromised administrator accounts, and malicious drivers.** If an attacker is already administrator on the box, Volundex's own guarantees are irrelevant.

## Know what is inside

- **[Parts list (SBOM)](sbom/volundex.cdx.json)** in CycloneDX 1.5, made again for every release.
- **No packages from others in the source.** The compiler adds parts of its own standard libraries, and the installers contain
  the NSIS engine and the WiX dialogs. The parts list names each with its version and licence; [NOTICE](NOTICE) has the texts.
  A flaw in one of them is fixed by a new Volundex release.
- **Damaged files on purpose.** Every change is [tested with damaged and hostile input](docs/FUZZING.md) for the parts that read files.
- **Builds you can repeat.** [Build the program yourself](docs/REPRODUCIBLE-BUILDS.md) and compare it with ours, byte for byte.
- **A careful release.** The [release workflow](.github/workflows/release.yml) builds and tests with read access only, and
  publishes the checksums next to the files. A person makes the release.

## What we do not have yet

- The files are not signed. Compare the SHA-256 until they are.
- No outside party has tested Volundex.
- One person maintains the project. If that person is away, a report waits.

The full list, with ISO 27001, the Cyber Resilience Act and the GDPR, is in [Compliance](docs/COMPLIANCE.md).
