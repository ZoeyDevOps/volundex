# Volundex at 20,000 endpoints — Intune deployment and operations pack

Audience: the endpoint engineering lead who has to answer *"why is this safe to roll to 20k machines?"* — not a buyer, not a marketer. Every number about the artefacts was produced by a command in the appendix, run against `dist\` and `build2\` on 2026-12-19. The `deployment\Release.ps1` run that built the current `dist/`, the status of elevated acceptance for those packages and the remaining open items are recorded in one place: [RELEASE-RUN.md](RELEASE-RUN.md) §0 (current) and §7 (history); transcript release-run.log. The performance figures in §6 are quoted from the named documents and labelled as such. If a statement could not be verified, it says **unverified** instead of guessing.

| | |
|---|---|
| Document date | 2026-12-22 (run-27 rebuild; artefact numbers from `dist\`/`build2\` and the working tree) |
| Product | Volundex 1.0.0 |
| Scope | 20,000 Windows 10/11 x64 endpoints, Intune-managed, Company Portal available, AppLocker/WDAC and Defender likely enforced |
| Artefacts described | `dist\volundex-1.0.0.msi`, `dist\volundex-setup-1.0.0.exe`, `dist\volundex-1.0.0.sbom.json`, `build2\volundex.exe` |
| Sources of truth | the four files above, `installer\Product.wxs`, `installer\volundex.nsi`, `deployment\*.ps1`, `tools\sbom.py` |
| Status words | **SHIPPED** = in 1.0.0 · **NOT IMPLEMENTED** = design proposal only · **UNVERIFIED** = reasoned from the artefact, not executed |

## 1. Deployment model

Three artefacts install the same executable (6,240,256 B, SHA-256 `d07a07d5…`, in the current 2026-12-22 packages; the previous 2026-12-14 packages carried 4,027,904 B / `92776cfc…`); the MSI and the NSIS setup are **both per-machine and both require elevation** (same ProductCode), and the PowerShell script is the third route:

| Artefact | Scope | Installs to | Registry | Elevation | At 20k |
|---|---|---|---|---|---|
| `volundex-1.0.0.msi` (WiX 3.14.1.8722) | **per-machine** (`ALLUSERS=1`, `ProgramFiles64Folder`, `InstallPrivileges="elevated"`) | `%ProgramFiles%\Volundex` | `HKLM\...\Uninstall\{7F37B45B-…}` | **required** (UAC) | **Yes — the estate-deployment artefact** |
| `volundex-setup-1.0.0.exe` (NSIS 3.10) | **per-machine** (`RequestExecutionLevel admin`, manifest `requireAdministrator`) | `%ProgramFiles%\Volundex` | `HKLM\...\Uninstall\{7F37B45B-…}` (same ProductCode) | **required** (UAC) | Yes — packaged alternative to the MSI; one detection rule covers both |
| `deployment\Install-Volundex.ps1` and its complete payload (section 3) | **per-machine** | `%ProgramFiles%\Volundex` | `HKLM\...\Uninstall\Volundex` | SYSTEM / admin | Yes — the script alternative |

### Identity, read out of the built MSI

| Property | Value | Where it was read |
|---|---|---|
| ProductCode | `{7F37B45B-BE11-58D8-BC78-A21C1AE2E6F3}` | `Property` table |
| UpgradeCode | `{F707E891-D18F-4C33-803E-E0BF16A31C2E}` | `Property` table |
| ProductVersion | `1.0.0` | `Property` table |
| ProductLanguage | `1033` | `Property` table |
| `ALLUSERS` | `1` | `Property` table |
| Platform | `x64;1033` | Summary information, pid 7 |
| Installer version | `500` (Windows Installer 5.0) | Summary information, pid 14 |
| Created by | `Windows Installer XML Toolset (3.14.1.8722)` | Summary information, pid 18 |

Both GUIDs are **pinned in `installer\Product.wxs`**, not generated per build:

- The ProductCode is `uuid5(DNS, "dendro.permachine.x64:1.0.0")`. Rebuilding 1.0.0 produces the same code, so Intune/SCCM detection keeps working, and so does a repair (`msiexec /fa`, which uses the cached original package). Shipping 1.0.1 **must** produce a different one, or `MajorUpgrade` treats the new package as the old one.
- **A rebuilt package of the same version is not an upgrade.** Each build gets a new PackageCode. On a machine that already holds an earlier build of 1.0.0, `msiexec /i` of a rebuilt 1.0.0 fails with **1638**, and `MajorUpgrade` cannot help because the ProductCode is the same. Several 1.0.0 builds exist (`tools/pins.json` `history`). Before a re-spun 1.0.0, such as the first signed or rebranded package, reaches a ring, uninstall earlier 1.0.0 builds from lab and pilot machines, or ship it as 1.0.1 (independent review O55-05; [installer/README.md](../installer/README.md#rebuilding-the-same-version-error-1638)).
- The UpgradeCode is the product lineage and must never change. `MajorUpgrade` (`AllowSameVersionUpgrades="yes"`) uses it to find and remove an older install — including the abandoned per-user product, whose ProductCode was `{0F173C4E-72B8-58C6-B2A2-1CE3C9A239D1}`. That GUID is **not** this product: do not put it in an uninstall command, and do not ship a `.wixpdb` that still contains it.

### Command lines

```powershell
# per-machine MSI, silent, no restart (Intune/SCCM System context)
msiexec.exe /i "volundex-1.0.0.msi" /qn /norestart
# per-machine MSI plus the optional user-PATH entry
msiexec.exe /i "volundex-1.0.0.msi" /qn /norestart ADDLOCAL=PathFeature
# uninstall by ProductCode (the only correct GUID for 1.0.0)
msiexec.exe /x "{7F37B45B-BE11-58D8-BC78-A21C1AE2E6F3}" /qn /norestart

# the script route (also per-machine, if you prefer it to the MSI)
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "Install-Volundex.ps1" -NoPath
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "Uninstall-Volundex.ps1"
```

`-NoPath` is the change-control-friendly default: a machine-wide `PATH` edit is a configuration-baseline change on most estates and is the classic "installer broke another product" incident. The Start Menu shortcut still works without it. `Install-Volundex.ps1` rewrites `PATH` through the raw registry so the value type (`REG_EXPAND_SZ` vs `REG_SZ`) survives. The MSI's `PathFeature` cannot (Windows Installer's Environment table always writes `REG_SZ`) and does not de-duplicate — see §5.

### Why per-machine is the 20k route

- **No user context.** Intune installs it as SYSTEM — shared devices, kiosks and freshly imaged machines get it on day one without waiting for a sign-in. Both per-machine packages (MSI and NSIS) support this shape.
- **Program Files ACLs.** The exe is writable only by Administrators and SYSTEM. A per-user install sits in a profile directory the user can overwrite, which defeats path-based WDAC rules and hash-based integrity checks.
- **One copy per device, not per user.** A per-user install on a 6-user shared workstation installs six times and appears six times in inventory.
- **HKLM detection is visible to Intune's SYSTEM-context agent.** Per-user `HKCU` keys are not.

### Why the NSIS setup is an alternative, not the required Intune LOB route

`installer\volundex.nsi` is per-machine by authoring: `InstallDir "$PROGRAMFILES64\Volundex"` (line 124), `RequestExecutionLevel admin` (line 126), an HKLM uninstall key under the shared ProductCode, and the built setup's embedded manifest says `requestedExecutionLevel level="requireAdministrator"`. It is a valid packaged alternative and shares the ProductCode with the MSI (one detection rule covers either), but Intune's LOB flow expects an `.msi`; use the MSI for Required deployment and keep NSIS for interactive or non-Intune scripts. The old per-user (`asInvoker`, `%LOCALAPPDATA%`) NSIS package is gone.

### Exit codes that matter

| Code | Meaning | How to treat it |
|---|---|---|
| `0` | Success | Installed and verified |
| `3010` | Success, reboot required | **Volundex never requests a reboot** — no service, driver or file-in-use replacement. If you see 3010, treat it as an anomaly and read the wrapper log |
| `1603` | Fatal error during installation | Failure. The wrapper maps every PowerShell exception to 1603 so Intune reports one recognisable code |
| `1618` | Another installation in progress | Not a failure — configure Intune to retry |
| `1` | Unhandled PowerShell exception | Only from an unwrapped script; the wrapper converts it to 1603 |
| `2` | Reserved by the CLI (`--fail-over` exceeded, or `serve` refusing a routable bind without a token) | Never an installer code; do not add it to the return-code list |

**No reboot is required, at install or uninstall.** Nothing is registered to start: the built MSI has no `ServiceInstall` or `ServiceControl` table, no scheduled task and no `Run` value. `Install-Volundex.ps1` stops a running `volundex.exe` before copying, which is its only interaction with a running instance.

## 2. Intune packaging

### (a) Line-of-business MSI upload — the preferred fleet route

1. **Apps → All apps → Add → App type: Line-of-business app** → select `volundex-1.0.0.msi`.
2. **App information**: name `Volundex`, publisher `The Volundex Authors`, version `1.0.0`.
3. **Program**: install `msiexec /i "volundex-1.0.0.msi" /qn /norestart`; uninstall `msiexec /x "{7F37B45B-BE11-58D8-BC78-A21C1AE2E6F3}" /qn /norestart`; **Install behavior: System** (the package is per-machine; `ProgramFiles64Folder` and `ALLUSERS=1` resolve to the machine locations and Windows Installer prompts for elevation itself).
4. **Requirements**: OS architecture **x64**, minimum OS **Windows 10 21H2 (10.0.19044)**. (The binary's own floor is lower — it imports only UCRT API sets, which exist from Windows 10 1809 — but 21H2 is the supported fleet baseline; Windows 11 is included.)
5. **Detection**: MSI product code — Intune reads it from the package, and the ProductCode is pinned, so it does not change until you ship a new version. **Assignments**: §3.

Two things to know before you press upload:

- **The local elevated install is verified; the Intune tenant flow is not.** The package declares everything Device context needs (`ALLUSERS=1`, `ProgramFiles64Folder\Volundex`, `InstallPrivileges="elevated"`, a real `Feature` table and the WixUI maintenance dialogs), and the elevated `Installer-Battery3.ps1` covers silent MSI install/repair/reinstall/uninstall, PATH invariance, INSTALLDIR override and an NSIS silent round trip ([RELEASE-RUN.md](RELEASE-RUN.md) §7). **UNVERIFIED:** no Intune tenant has been pointed at 1.0.0; verify on one device in ring 0.
- **Do not use "Install behavior: User".** It would run the per-machine package in the user's context, where Windows Installer has to elevate per user and every new user replays the install. The package is not authored for that.

### (b) Win32 app via the Microsoft Win32 Content Prep Tool — the script route

Stage a flat payload (`-c` packages the whole folder):

```
C:\pkg\Volundex\
  volundex.exe                 # 6,240,256 bytes (d07a07d5…) in the 2026-12-22 dist payload; previous 21:15 payload was 4,027,904 bytes, x64, static, no runtime dependencies
  VolundexApp.exe              # 371,712 bytes (3cdc4463…) from the same build: the All Users Start Menu shortcut and the Explorer menu run it
  LICENSE
  NOTICE
  Invoke-VolundexIntune.ps1    # wrapper: transcript + exit-code mapping (deployment\intune)
  Install-Volundex.ps1         # deployment\Install-Volundex.ps1, unchanged
  Uninstall-Volundex.ps1       # deployment\Uninstall-Volundex.ps1, unchanged
  Detect-Volundex.ps1          # deployment\Detect-Volundex.ps1, unchanged
```

`New-VolundexIntunePackage.ps1` refuses a payload that lacks any of these files (it used to
check only `volundex.exe` and the three scripts, so a package could ship without
`VolundexApp.exe` and install "successfully" with a dead Start Menu shortcut), and
`Install-Volundex.ps1` now throws when `VolundexApp.exe` is missing instead of saving a shortcut
to nothing.

```cmd
IntuneWinAppUtil.exe -c "C:\pkg\Volundex" -s "Invoke-VolundexIntune.ps1" -o "C:\pkg\out"
```

Then **Apps → Add → Windows app (Win32)** → upload `Volundex.intunewin`:

| Field | Value |
|---|---|
| Name / version / publisher | `Volundex` / `1.0.0` / `The Volundex Authors` |
| Install command | `powershell.exe -NoProfile -ExecutionPolicy Bypass -File "Invoke-VolundexIntune.ps1" -Action Install -NoPath` |
| Uninstall command | `powershell.exe -NoProfile -ExecutionPolicy Bypass -File "Invoke-VolundexIntune.ps1" -Action Uninstall` |
| Install behavior | **System** |
| Device restart behavior | **No specific action** (Volundex never sets reboot-pending) |
| Return codes | `0` Success · `3010` Soft reboot (accepted, logged as anomaly) · `1603` Failed · `1618` Retry |
| Requirements | OS architecture **x64**; minimum OS **Windows 10 21H2 10.0.19044** or later |
| Detection | see below — script rule, **not** a product-code rule |

### Detection rules: the two routes write different registry keys

This is the trap that fails 100% of a fleet: `Install-Volundex.ps1` writes `HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\Volundex`, while the MSI registers under `HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\{7F37B45B-…}`. A detection rule for one does not see the other.

**MSI route — product code (works because it is pinned):**

```powershell
$code = '{7F37B45B-BE11-58D8-BC78-A21C1AE2E6F3}'
$msi  = New-Object -ComObject WindowsInstaller.Installer
if ($msi.ProductState($code) -ne 5) { exit 1 }
exit 0
```

**Script route — registry + file presence** (`Install-Volundex.ps1` writes this key; the MSI and the NSIS setup never do. `deployment\Detect-Volundex.ps1` reads the ProductCode key first and falls back to this friendly key when the ProductCode key is absent, so that one script detects all three install shapes — MSI, NSIS setup and script route):

```powershell
$k = 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\Volundex'
if (-not (Test-Path $k)) { exit 1 }
if (-not (Test-Path (Join-Path $env:ProgramFiles 'Volundex\volundex.exe'))) { exit 1 }
exit 0
```

Do **not** join the two rules with AND across a mixed fleet: each device will satisfy exactly one. Pick the rule that matches the route you shipped, or use `Detect-Volundex.ps1`, which covers both keys.

**Version detection works on 1.0.0.** The binary carries a `VERSIONINFO` resource — `FileVersion 1.0.0`, `ProductVersion 1.0.0`, `FileDescription`, `CompanyName`, `ProductName`, `LegalCopyright`, `OriginalFilename`, language `1033` — and `installer\build-installers.ps1` takes the MSI/setup version from it, so a stale version cannot be baked into the installers:

```powershell
(Get-Item 'C:\Program Files\Volundex\volundex.exe').VersionInfo.ProductVersion
# 1.0.0
```

A Version rule still only tells you what file is present, not whether the install is intact. For a belt-and-braces rule, add the hash:

```powershell
$ErrorActionPreference = 'Stop'
try { $v = (Get-ItemProperty -LiteralPath 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\Volundex').DisplayVersion } catch { exit 1 }
if ($v -ne '1.0.0') { exit 1 }
$exe = Join-Path ${env:ProgramW6432} 'Volundex\volundex.exe'
if (-not (Test-Path -LiteralPath $exe)) { exit 1 }
$want = '<SHA256 of the approved build>'          # sha256sum dist/volundex-1.0.0.msi's payload, or Get-FileHash
$got  = (Get-FileHash -LiteralPath $exe -Algorithm SHA256).Hash
if ($got -ne $want) { Write-Output "hash mismatch: $got"; exit 1 }
Write-Output "Volundex $v at $exe"; exit 0
```

The approved build's own hash is `d07a07d5a244a60cdd2d4a6f95198f5558eef22c51090e2a2265639b7d745c5d` for the 6,240,256-byte `volundex.exe` that both 2026-12-22 installers embed (§5, §Appendix). The previous build was `92776cfce244919a37120f2ac186d3e8303a9f95ae37e00364b1620d839e3711` (4,027,904 B, 2026-12-14 dist) and the previous 2026-12-15 working-tree build was `2082c0809d6e7bd0e1b382ee5cacab737bbad558d98c5da41f102dacc4197c9f` (5,057,536 B); both are superseded by the packaged 2026-12-22 build.

## 3. Assignment and rollout

Three rings, each a static Entra group, each with its own gate. Thresholds are **targets you set**, not measurements — 1.0.0 has not been deployed to a fleet.

| Ring | Devices | Dwell | Watch | Gate to next ring |
|---|---|---|---|---|
| **0 — IT pilot** | 50 (endpoint engineering + service desk, mixed hardware) | 5 business days | Install success, transcript contents, Defender/AppLocker events, scan time on the largest local volume, working set while scanning | 100% install success, zero unexplained AV/AppLocker blocks |
| **1 — Early** | 500 (3 hardware models, Win10 21H2 + Win11 23H2, one VDI pool) | 10 business days | Detection agreement (installed vs reported), 1618 retry rate, ticket themes, storage queue impact at 02:00 | ≥ 99.5% install success, ≥ 99% detection agreement, no storage-array regression |
| **2 — Remainder** | 19,450, in two waves (25% / 75%) if your change window needs it | 15 business days | Same, plus tickets per 1,000 devices and an uninstall/rollback drill on 20 devices | Fleet steady state |

- **Pause = remove the assignment, not delete the app.** Removing the Required assignment stops new installs and leaves the app installed; it does not uninstall. To roll a ring back, add an **Uninstall** assignment for that group (Win32 apps support intent `Uninstall`), or exclude the group and assign a rollback app.
- **No telemetry means no product dashboard.** Success is read from (i) Intune's per-device install status, (ii) the installer's exit code, and (iii) a read-only Intune platform script. Volundex sends nothing — no endpoint, no install ID, no counter (§5). Do not expect a Volundex console.
- **Company Portal stays useful for the self-service script route.** `scripts\install.ps1` installs per-user (no admin) for personal or unmanaged devices; neither MSI nor NSIS is per-user, so do not advertise them as self-service. The script route is not part of the Required deployment and must not be assigned to the same groups.
- **Ring 0 must include one AppLocker/WDAC-enforced device and one with Defender ASR on.** That is where an unsigned binary fails, and you want it at 50 devices, not 19,450.

## 4. Configuration at scale

**Machine policy is implemented.** The full contract — keys, types, precedence,
failure messages — is `docs/POLICY.md`; this section is the deployment view.

### Sources and precedence

Per key, highest first: `HKLM\SOFTWARE\Policies\Volundex` (`REG_SZ`/`REG_DWORD`,
GPO or Intune) → `%ProgramFiles%\Volundex\policy.json` (admin-writable file next
to the exe) → user settings (`%LOCALAPPDATA%\Volundex\settings.json`, or
`--settings FILE` for one run) → built-in defaults. Policy cannot be weakened:
`--settings` or an explicit conflicting flag exits 2 naming the key
(`policy key 'threads' is enforced by machine policy (4) and cannot be
overridden by --settings (8)`). A malformed policy file is a hard error (exit 2,
file + key + byte offset) — it fails closed, not open.

### Policy file

`%ProgramFiles%\Volundex\policy.json` uses the strict settings parser (unknown
keys refused, `//` comments allowed, `version` optional and must be `1`):

```json
{
  "version": 1,
  "engine": "auto",
  "threads": 4,
  "priority": "idle",
  "exclude": ["*\\node_modules\\*", "*\\temp\\*"],
  "max-depth": 32,
  "eventlog": true,
  "schedule-minutes": 1440,
  "allow-bind": false
}
```

| Key | Type | Effect |
|---|---|---|
| `engine` | string | `auto`, `mft`, `walk` |
| `threads` | int 0–4096 | worker threads (0 = all cores) |
| `priority` | string | `idle`, `lowest`, `normal`, `above`, `highest` |
| `exclude` | string[] | subtrees the engine never counts (glob; `;`-separated `REG_SZ` in the registry) |
| `only-ext`, `only-newer`, `only-owner` | string | include-only filters (extensions, age, owner glob) |
| `only-archive-bit` | bool | keep only files with the archive bit |
| `max-depth` | int 0–4096 | scan depth below the root (0 = unlimited) |
| `eventlog` | bool | failed scans also write the Windows Application log |
| `schedule-minutes` | int 0–1000000 | interval carried with settings (0 = not scheduled) |
| `allow-bind` (alias `allow-remote`) | bool, default **false** | whether `serve` may bind a non-loopback address |

`allow-bind` is policy-only and defaults to false: out of the box `volundex serve`
refuses `--bind 0.0.0.0` with exit 2 naming the key, and even with
`allow-bind=true` the token requirement for a routable bind still applies.

Keys refused in policy (they redirect reads/writes or widen the surface):
`targets`, `export`, `include-meta`, `follow-reparse`, `no-dedupe`,
`log-level`, and any unknown key.

### Deploying the policy without adding a service

- **Intune platform script** (System context, 64-bit PowerShell):

```powershell
$dir = 'C:\Program Files\Volundex'
Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'policy.json') -Destination (Join-Path $dir 'policy.json') -Force
icacls (Join-Path $dir 'policy.json') /inheritance:r /grant:r 'SYSTEM:(F)' 'Administrators:(F)' 'Users:(R)'
```

  `deployment/intune/policy.example.json` is a ready example. (Installing with
  the MSI leaves existing files in `Program Files\Volundex` alone; the MSI does
  not ship or remove a policy file.)
- **Group Policy template**: `deployment\policy\Volundex.admx` (12 settings; see `docs\POLICY.md`). This is the
  easiest route for a domain, and Intune can import it too.
- **GPO registry preference**: `HKLM\SOFTWARE\Policies\Volundex`, value names =
  policy keys (`REG_DWORD` for integer/boolean keys, `REG_SZ` for strings;
  `exclude` as a `;`-separated `REG_SZ` or `REG_MULTI_SZ`). Registry wins over
  the same key in `policy.json`.
- **GPO file preference**: source `\\<domain>\NETLOGON\Volundex\policy.json`,
  target `C:\Program Files\Volundex\policy.json`, action Replace, reapply cleared.
- **No service is required, no watcher, no reload:** policy is read once per process, so a
  change lands on the next launch. (An optional built-in `volundex service install` host exists,
  but machine policy does not require or create it.)

### Honest limitations for the reviewer

- **A policy file is a guardrail, not a security boundary.** A user who copies
  `volundex.exe` elsewhere and runs it is not governed by it. Enforcement is
  AppLocker/WDAC plus least privilege; the policy exists so the 90% case — a
  user clicking the Start Menu shortcut — matches your data-handling rules.
- There is **no root allowlist**: an earlier draft's `allowed_roots` was never
  implemented, so policy narrows the scan with `exclude` / `only-*` filters but
  cannot restrict which root path is requested.
- **No central audit viewer, but a local audit trail exists.** `serve` writes `%LOCALAPPDATA%\Volundex\audit.log` (JSON Lines, 8 MiB rotation, token redacted) for mutating API actions, auth failures, gate rejections and bind events; `--log-level quiet|error|warn|info|debug` drives a real stderr diagnostic stream; `--eventlog` mirrors audit/serve events to the Windows Application log as source `Volundex`, Event ID 1002 (failed scans use 1001). These are in the working tree and in the current `dist/` payload (6,240,256 B, 1428 checks); only the old 21:15 `dist/` payload of 2026-12-14 predated them (it had snapshot v5, policy and the 845-check suite). See `docs/SECOPS.md`. `--restricted-mode`/`VOLUNDEX_RESTRICTED=1` refuses admin edits for non-admins without blocking scans/reports.

## 5. Security posture for the reviewer

Every claim has the command that falsifies it. Run these on the ring-0 device and attach the output; the exact commands are in the appendix.

### Import table — every import is an operating-system DLL

`llvm-objdump -p build2\volundex.exe` (or `dumpbin /imports`) lists exactly these DLL names:

```
WS2_32.dll  SHELL32.dll  ADVAPI32.dll  NETAPI32.dll  VSSAPI.DLL  ole32.dll
WINSPOOL.DRV  GDI32.dll  KERNEL32.dll  USER32.dll
api-ms-win-crt-{stdio,runtime,environment,string,locale,time,convert,math,heap,
                private,filesystem,multibyte,utility}-l1-1-0.dll   (13 API sets)
```

State it that way, not as "only three DLLs" — 13 UCRT API sets are present and a reviewer will find them. Two imports need an explanation rather than a defence:

| Import | Why it is there |
|---|---|
| `NETAPI32.dll` | `NetShareEnum` (and `NetApiBufferFree`) for `volundex shares [--remote \\HOST]` — a **read-only** local or single-host SMB share listing with the current logon, no credential storage, nothing mounted. Source: `src\shares.cpp`; linked in `CMakeLists.txt:130`. |
| `VSSAPI.DLL` | `IVssBackupComponents` for enumerating shadow copies and, only with the explicit `volundex scan PATH --vss-create [--vss-keep]`, creating and deleting a local shadow copy (requires elevation; unelevated exit 2; measured elevated, [RELEASE-RUN.md](RELEASE-RUN.md) §7). Source: `src\vss.cpp`. |
| `ADVAPI32.dll` SCM | Already imported for tokens/ACLs; also used only by the optional `volundex service install\|uninstall\|status\|run` host (`CreateServiceW`, `DeleteService`, `StartServiceCtrlDispatcherW`). The installers create no service. |

What is **not** imported, and therefore cannot be called: no HTTP client and no name resolution — `wininet`, `winhttp`, `urlmon`, `dnsapi` and `mpr` are all absent from the import table, so there is no HTTP path that can contact a remote host. The only outbound-capable paths are user-invoked SMB operations: `volundex shares --remote \\HOST` and CLI scans of a plain UNC target (both use the current logon; the HTTP API refuses UNC). `volundex doctor` prints that no-HTTP-client statement at run time.

### PATH handling — two mechanisms, both reversible

**MSI `PathFeature` (opt-in, off by default, `msiexec /i … ADDLOCAL=PathFeature`):** the Environment table row is

```
Environment | Name      | Value_            | Component_
VolundexPath  | =-PATH    | [~];[INSTALLDIR]  | PathEnvironment
```

- Name prefix `=-` → set on install, removed on uninstall; uninstall deletes exactly the segment this package appended.
- Value `[~];[INSTALLDIR]` → append `C:\Program Files\Volundex` to the existing value.
- `System="no"` → the row targets the **user** `HKCU\Environment\Path` (keypath = HKCU `Software\TheVolundexAuthors\Volundex\PathEntry`), even though the package is per-machine.
- **Known limitation:** the Windows Installer Environment table always writes `REG_SZ`, so on a machine whose PATH is `REG_EXPAND_SZ` it freezes other products' `%VAR%` entries; and it does not de-duplicate. The MSI's UI offers no feature-selection page (`WixUI_InstallDir` is licence → install dir → progress; the `Dialog` table has `InstallDirDlg` and no `CustomizeDlg`), so `PathFeature` is reachable only through `ADDLOCAL` on the command line. That is why it is off by default and why `deployment\Install-Volundex.ps1` is the better PATH mechanism.

**NSIS `volundex-path.exe`:** adds/removes the single entry under `HKLM\...\Session Manager\Environment\Path` (the installer passes `--machine`), keeps the original value type (`REG_SZ`/`REG_EXPAND_SZ`), round-trips a trailing `;`, de-duplicates and broadcasts `WM_SETTINGCHANGE`. The helper inside `volundex-setup-1.0.0.exe` is `installer\bin\volundex-path.exe` (`407f707107a6e5052c860ec8421a590cf6ff2494e4e0a4cf8d63456eeb351e9e`, 333,312 B): `installer\build-installers.ps1` copies that file into the payload and `installer\volundex.nsi:416,461` embeds it as `$PLUGINSDIR\volundex-path.exe`; the appendix command extracts it for a byte comparison.

### ARP contract in the built package

Read from the MSI database, not from the source:

```
Property:  ALLUSERS=1            ProductCode={7F37B45B-…}   UpgradeCode={F707E891-…}
           no ARPNOMODIFY, no ARPSYSTEMCOMPONENT, no ARPNOREPAIR, no ARPNOREMOVE
Directory: INSTALLDIR | ProgramFiles64Folder | Volundex
Feature:   ProductFeature (Level 1, Display=expand) / PathFeature (Level 1000, off by default)
Registry:  two HKCU integer markers only (PathEntry, StartMenu) — no ARP twin,
           no NoModify/NoRepair/ModifyPath rows
```

`WixUI_InstallDir` authors `ARPNOMODIFY=1` into the Property table, which makes Windows register the product with `NoModify=1` and `ModifyPath=MsiExec /X` — the Change button disappears. The 1.0.0 build strips that row: `installer\build-installers.ps1` calls `deployment\strip-arnomodify.ps1` after `light.exe` and fails the build if the strip does not confirm. The Property dump above is the evidence that it worked on the shipped package.

Windows Installer computes the live uninstall values. Read the actual machine entry after installation. Compare the package headers on the attended logs with the current release pins before relying on any result. [RELEASE-RUN.md](RELEASE-RUN.md) distinguishes the previous run 26 evidence from the run 27 checks.

### Unsigned

`Get-AuthenticodeSignature` returns `NotSigned` for the MSI, the NSIS setup and `volundex.exe`. Until signing exists (R-1), distribute by hash pinning: the three artefact hashes are in §Appendix and in `dist\volundex-1.0.0.sbom.json`.

### What a scan actually reads

| Operation | Reads | Does not read |
|---|---|---|
| Directory walk / MFT parse | Names, sizes, allocated sizes, timestamps, attributes, item counts | File contents |
| `find`, `du`, `top`, exports | The same metadata already in memory (plus metadata/columns explicitly requested, e.g. ACL, version resource, OOXML/PDF/EXIF headers) | File contents unless a content search/column is explicitly requested |
| `volundex dupes` | **Contents**, only for same-size candidates, capped at 400,000 files hashed (`hash_budget` in `src\common.h`, applied by the duplicate pass in `src\tree.cpp`) | Everything else |
| `volundex find --content` / `/grep` | **Bounded content slices** read `GENERIC_READ` (64 MiB file cap, 16 MiB read cap; OOXML/PDF/ZIP/ODS/gzip), returns matching paths only | Files outside the scanned root |
| Snapshot / export | — | Writes only to the path you name; never to a scanned root |
| `scan --vss-create` | Creates/deletes a local shadow copy via VSSAPI (elevated only) | Remote volumes, UNC targets |

There is no delete, move or rename function in the product; the only exception is VSS shadow-copy deletion after a `--vss-create` scan (elevated, explicit). Denied paths are counted and reported, never retried with other credentials.

```powershell
Get-AuthenticodeSignature .\volundex.exe | Select-Object Status    # NotSigned on 1.0.0
.\volundex.exe doctor                                              # build, elevation, data dir, network statement
.\volundex.exe selftest                                            # ALL TESTS PASSED
Get-Service *volundex*; Get-ScheduledTask *volundex*                 # both empty after install (before any explicit `volundex service install` / `volundex schedule`)
```

## 6. Scale and performance

**Quoted from the named documents; not re-measured for this revision.** Treat them as an order of magnitude, then measure ring 0. The MFT rows (2.454 s / 5.853 s) and the TreeSize comparison rows are from the **pre-fix 2026-12-13 build (historical)**; for the current engine see [RELEASE-RUN.md](RELEASE-RUN.md) §7.

| Scenario | Volume | Result | Source |
|---|---|---|---|
| Walk, warm cache | 1.1 M files | 3.6 s → ~300 k files/s | measured, single machine |
| Walk, warm cache | 2.36 M files / 367 GiB | 3.24 s → 729 k files/s | `README.md` bench table |
| Walk, cold cache | 2.36 M files / 367 GiB | 14.5 s → 162 k files/s | `README.md` bench table |
| MFT engine, elevated, warm best of 3 | `C:\` — 1,436,936 files / 1.2 TiB | 2.454 s → ~585 k files/s | `docs/BENCHMARK-TREESIZE.md`, `docs/MFT-BENCH.md` |
| MFT engine, elevated, single cold run | same volume | 5.853 s | `docs/BENCHMARK-TREESIZE.md` |
| Walk, single cold run | same volume | 12.018 s | `docs/BENCHMARK-TREESIZE.md` |
| TreeSize Professional 9.9.1 (trial), MFT, elevated | same volume | 54.470 s / 60.409 s | `docs/BENCHMARK-TREESIZE.md` |
| Duplicate pass | 11.6 GiB | 0.54 s, 5 groups | `README.md` bench table |

**Planning figure per endpoint:** 150–300 k files/s warm, ~100–160 k cold with the walker; the MFT engine measured ~585 k files/s warm on a 1.4 M-file system volume. A 500 k-file laptop volume is 2–5 s warm and up to 10 s cold; a 2 M-file developer workstation 7–20 s. The expensive case is not CPU but cold-cache random metadata I/O — spinning disks, and VDI hosts where 500 VMs scan in the same minute.

The working-tree binary on disk and the 2026-12-22 `dist/` payload are both **6,240,256 bytes (6.0 MiB)**, which `volundex doctor` also prints; the previous 2026-12-14 21:15 payload was 4,027,904 bytes (3.8 MiB).

### Memory model

The resident tree is a flat arena: `sizeof(Node)` is **128 bytes** — compiling `sizeof(volundex::Node)` against `src/common.h` with the 1.0.0 toolchain prints `128` (command in the appendix). An earlier revision of this document said 72 bytes and then 120 bytes, from before the per-node `errors` and MFT-breadth fields (ADS, compression triple, slack, creation time) were complete. Both the working tree and the 21:15 `dist/` payload use the 128-byte node. On top of the node array sits a UTF-16 name arena at 2 bytes per character.

| Entries | Node array (× 128 B) | Budget at the measured 131.8 B/entry (120-byte build) |
|---|---|---|
| 500 k | 64 MB | ~66 MB |
| 2 M | 256 MB | ~264 MB |
| 2.36 M | 302 MB | ~311 MB |
| 3.38 M (actually measured) | 433 MB | **425 MiB measured** (131.8 B/node, 120-byte build) |

The "48 bytes per node" of the snapshot format is the **on-disk record**, not the in-memory node. Budget from measurement, not from the struct: `docs\UI-PERF.md` §3 records **131.8 B/node** resident on a 3.38 M-node scan (425 MiB) and 153 B/node on a 363 k-entry scan with the baseline excluded. A transient `/top` query adds ~200 MB at peak. Working set drops when the process exits; nothing is retained between runs.

### Scheduling recommendation

- **Weekly, outside business hours, per user, when the device is idle.** Daily is unnecessary for capacity planning and triples the I/O.
- **Do not use `volundex schedule` as the fleet mechanism.** It creates a *per-user* task with `LogonType InteractiveToken`, so it only runs while that user is signed in — useless on shared and kiosk devices, invisible to Intune.
- **For fleet-wide collection use Intune proactive remediations** (System context, weekly, 02:00–05:00) running `volundex.exe scan C:\ --quiet --fail-over 500G`. The exit code is the signal: `0` within budget, `2` over, `1` failed. Fleet alerting with no telemetry and no service.
- **Stagger by ring or site**, not all at 02:00: 20,000 simultaneous scans saturate a SAN's metadata path even though each is cheap.
- **Exclude `%LOCALAPPDATA%\Volundex\snapshots` from cloud sync and folder redirection.** A snapshot lists every path on the volume.

## 7. Upgrade and rollback

Volundex has **no self-update and no update channel**. Intune is the only update mechanism — which is the property to tell a reviewer.

| Route | Mechanism | Notes |
|---|---|---|
| Per-machine MSI | MSI major upgrade | `UpgradeCode` is fixed at `{F707E891-…}`; `ProductCode` is pinned per **version**, so it is stable across rebuilds of 1.0.0 and changes for 1.0.1. `MajorUpgrade` with `AllowSameVersionUpgrades="yes"` replaces a same-version install, and blocks a downgrade (`LaunchCondition: NOT WIX_DOWNGRADE_DETECTED`) |
| Per-machine PS1 | Re-run the installer with the new `volundex.exe` | Stops a running instance, overwrites the exe, rewrites the HKLM entry. **No downgrade guard**, so rollback is equally easy |
| NSIS setup (per-machine) | Re-run the setup | Per-machine; shares the ProductCode with the MSI |

**Supersedence (Win32 app):** Apps → Volundex 1.1.0 → Properties → Supersedence → Add → select 1.0.0 → **Uninstall previous version: Yes**. Supersedence only works between Win32 apps; a LOB MSI app cannot supersede a Win32 app, so do not mix routes mid-flight.

**Pin a version:** the `.intunewin` or the MSI *is* the version. Keep the approved artefact in the package share, set the app display version to the build, and never overwrite the file in place — upload a new app and supersede. Quote the artefact hash when you hand it over; it is the only identity an unsigned package has.

**Rollback:**

```powershell
# script route: run the previous payload; no uninstall needed
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "Invoke-VolundexIntune.ps1" -Action Install

# MSI route: downgrade is blocked, so remove then install the older package
msiexec.exe /x "{7F37B45B-BE11-58D8-BC78-A21C1AE2E6F3}" /qn /norestart
msiexec.exe /i "volundex-1.0.0.msi" /qn /norestart
```

**User data across an upgrade:** `%LOCALAPPDATA%\Volundex\history.tsv`, `audit.log` and `snapshots\*.volundex` live outside the install directory and are untouched by install, upgrade or uninstall on either route. `history.tsv` is a versionless TSV (append-only, capped at 5,000 lines); snapshots carry a format version in the 36-byte header. 1.0.x reads versions 3–6 and writes version 6 (`kMinSnapshotVersion = 3`, `kSnapshotVersion = 6` in `src/snapshot.cpp`); versions 1–2 are refused (they predate the CRC-32 trailer). Whether a future format is readable by 1.0 is **UNVERIFIED** — pin the snapshot format or accept that a rollback may strand post-upgrade snapshots.

## 8. Uninstall and data removal

| What | Per-machine MSI | Per-machine PS1 | Per-machine NSIS |
|---|---|---|---|
| Install folder | Removed (`RemoveFolder` on `INSTALLDIR`) | Removed | Removed |
| Uninstall entry | `HKLM\...\Uninstall\{7F37B45B-…}` removed by Windows Installer | `HKLM\...\Uninstall\Volundex` removed | `HKLM\...\Uninstall\{7F37B45B-…}` removed |
| Start Menu shortcut | All Users folder removed | All Users `.lnk` removed | All Users folder removed |
| `PATH` entry | Removed if `PathFeature` was installed (`=-` prefix) | Removed (type preserved) | Removed if added (`--machine` helper) |
| `%LOCALAPPDATA%\Volundex\snapshots` | **Kept** | **Kept** (`-PurgeSnapshots` deletes) | Deleted only if the opt-in box is ticked |
| `%LOCALAPPDATA%\Volundex\history.tsv` | **Kept** | **Kept** | **Kept** |

**Known gap, tracked as G-7 in `docs\COMPLIANCE.md`: `history.tsv` survives every uninstall path.** It holds the root path, timestamp, size and file/folder counts of every scan a user ran — enough to disclose what was scanned and when. Mitigation until fixed: add `--no-history` to scheduled scans (a machine-policy equivalent is proposed in §4 but **NOT IMPLEMENTED**), and purge on compliance-driven removals:

```powershell
Get-ChildItem 'C:\Users' -Directory | ForEach-Object { Remove-Item -LiteralPath (Join-Path $_.FullName 'AppData\Local\Volundex') -Recurse -Force -ErrorAction SilentlyContinue }; Remove-Item 'C:\Windows\System32\config\systemprofile\AppData\Local\Volundex' -Recurse -Force -ErrorAction SilentlyContinue
```

Keep the `systemprofile` path: a System-context scan (proactive remediation, §6) writes `history.tsv` into the SYSTEM profile, where a per-user cleanup never finds it. Deletion is ordinary file deletion — recoverable until the blocks are reused; there is no secure-erase function, a documented limitation rather than an oversight.

## 9. Support model at 20,000

No telemetry means no fleet dashboard. Support is built from four things that exist: exit codes, on-device logs, a read-only diagnostic export, and Intune's own install status.

| Signal | Location | Written by |
|---|---|---|
| Install exit code | Intune app install status | `Invoke-VolundexIntune.ps1` |
| Install/uninstall transcript | `C:\ProgramData\Microsoft\IntuneManagementExtension\Logs\Volundex-<Action>-<UTC>.log` | `Invoke-VolundexIntune.ps1` |
| Intune agent logs | same folder: `IntuneManagementExtension.log`, `AppWorkload.log`, `AgentExecutor.log` | Intune |
| App self-report | `volundex.exe doctor` (stdout) | product |
| Parser test result | `volundex.exe selftest` (stdout, exit code) | product |
| Scan history | `%LOCALAPPDATA%\Volundex\history.tsv` (per user) | product |
| API audit log | `%LOCALAPPDATA%\Volundex\audit.log` (+ `.1`, `.2`; JSON Lines, 8 MiB rotation, token redacted) | `serve` (in working tree and 2026-12-22 dist payload) |
| stderr diagnostics | optional `--log-level info\|debug` stream | product |
| Scheduled tasks | `Get-ScheduledTask *volundex*` | `volundex schedule`, if used |
| Windows service | `Get-Service Volundex` | `volundex service install`, if used (elevated) |
| **Product log file** | **no conventional log file** — `audit.log` is the persistent trail when `serve` runs | — |

The missing conventional log is deliberate: nothing resident by default, nothing to rotate beyond the 8 MiB audit rotation. The installer transcript covers deployment problems; `doctor` covers runtime ones; `audit.log` covers audited API/CLI changes when `serve` has run. **Diagnostic bundle:** `deployment\intune\Get-VolundexDeviceReport.ps1 -OutFile C:\Temp\volundex-report.json` — read-only, collects version/hash/signature, the ARP entry, process and socket state, data-directory sizes, scheduled tasks, and 7 days of AppLocker and Defender events. Attach the JSON plus `volundex doctor` output to the ticket.

| Symptom | First check | Likely cause | Action |
|---|---|---|---|
| Intune reports **1603** | wrapper transcript | AV quarantined the exe; AppLocker block; not elevated | Allow by hash/publisher; verify `Install behavior: System` |
| Installed but Intune says **not installed** | detection script output | Wrong detection rule for the route (MSI ProductCode vs `Uninstall\Volundex` key); wrong hive; hash pinned to another build | Use the §2 rule that matches the route; re-pin the hash |
| Reinstalls on **every** check-in | detection rule | A product-code rule on the script route, or a hash rule against a rebuild | Fix the rule; MSI ProductCode only changes with the version |
| `serve` starts, browser shows **401** | URL contains `?token=` | Token dropped from a bookmark or copied shortcut | Relaunch from the Start Menu shortcut |
| `serve` exits **2** | stderr | Non-loopback `--bind` without `--token` | Drop `--bind`, or add `--token` |
| Slow scan on one model | `volundex bench <vol> --repeat 3` | Cold cache, HDD, VDI contention, AV filter driver | Off-hours schedule; compare `--engine walk` vs `mft` |
| Unreadable entries reported | `doctor` (elevation) | Standard user, no `SeManageVolume` | Expected: walker is the engine, accuracy unchanged |
| High memory | Task Manager during scan | 2 M+ entries at ~128 B each (working tree; see §6) | Expect ~264 MB for 2 M entries; narrow the scan with `exclude` in machine policy (`docs/POLICY.md`) or scan a subfolder |
| UI won't open | `Get-NetTCPConnection -LocalPort 8787` | Port already bound by another instance | Use `--port` |

**Tiers.** L1/service desk: KB article, Company Portal reinstall, `doctor` output, port check — no product knowledge needed. L2/endpoint engineering: diagnostic bundle, Intune logs, detection-rule fix, AV exclusion requests. L3/maintainer: bundle + `selftest` result + minimal repro (volume size, engine, file count); no remote session needed because the bundle is self-contained. Ticket volumes are unknown until ring 1 completes — size the desk from ring 1's tickets per 1,000 devices, not from this document.

## 10. Open risks

| ID | Risk | Impact | Owner | Mitigation | Status |
|---|---|---|---|---|---|
| R-1 | **Binaries unsigned** (`Get-AuthenticodeSignature` → `NotSigned` on exe, MSI and setup) | SmartScreen unknown-publisher prompts; enforced WDAC blocks execution; hash rules break every rebuild | Release engineering | Sign exe + MSI with an EV/OV cert; publish a WDAC **publisher** rule. Hash rules are pilot-only | Open — blocks enforced WDAC |
| R-2 | **No external penetration test** | Unknown unknowns in the HTTP surface and snapshot parser | Security | Internal reviews exist and are reproducible: `docs\SECURITY-PENTEST-LOCAL.md` (installer/artefacts), `docs\SECURITY-PENTEST-API.md`, `docs\SECURITY-PENTEST-INPUT.md`, plus `docs\SECURITY-POSTURE.md` §5. Schedule an external test before ring 2 | Open |
| R-3 | **MFT engine validated on one volume only; ReFS/4Kn/BitLocker re-measure owed** | The 2026-12-14 fix closed the skipped update-sequence fixup defect: elevated re-run reports 0 implausible records, 1,656,137 files (+15.3%) and 1.49 TB allocated against 1.43 TB used (+3.8%); other volume shapes are unmeasured (quoted from `docs\MFT-BENCH.md` and `docs\BENCHMARK-TREESIZE.md`, not re-measured here) | Maintainer | Re-measure on ReFS/4Kn/BitLocker; `TEST-PLAN.md` D2 on ring 0; `auto` falls back to the walker | Closed on NTFS 4K — re-measure owed |
| R-4 | **Install script executed on one real box; no fleet-shaped test yet** | Batch 2026-12-13: script install created Program Files\Volundex, HKLM uninstall entry and All Users shortcut; machine PATH kept `ExpandString` type; uninstall restored PATH byte-identically. On the 2026-12-16 packages elevated `Installer-Battery3.ps1` passed 35/35 on the packaged MSI and NSIS setup (install, repair, reinstall, uninstall, PATH invariance, INSTALLDIR override). Not yet tested: non-English Windows, WDAC-enforced host, Intune-managed ring, upgrade-in-place 1.0.1 | Endpoint engineering | Ring 0 on 5 VMs incl. one non-English and one WDAC-enforced; capture wrapper transcripts | Partially closed |
| R-5 | ~~No `VERSIONINFO` resource~~ | **Closed.** `volundex.exe` carries `FileVersion`/`ProductVersion` `1.0.0`, and `installer\build-installers.ps1` derives the MSI/setup version from it | Maintainer | — | **Fixed in 1.0.0** |
| R-6 | ~~No per-machine MSI~~ | **Closed.** `volundex-1.0.0.msi` is per-machine (`ALLUSERS=1`, `ProgramFiles64Folder\Volundex`, `InstallPrivileges="elevated"`) with a pinned ProductCode; the LOB MSI route is the estate route | Maintainer | — | **Fixed in 1.0.0** |
| R-7 | **`history.tsv` survives uninstall** (G-7) | Scan-path residue after removal | Maintainer | §8 cleanup script; `--no-history` in scheduled scans | Open |
| R-8 | ~~Policy file is a proposal only~~ | **Partially closed.** Machine policy is implemented (see §4 and `docs\POLICY.md`): `HKLM\SOFTWARE\Policies\Volundex` + `%ProgramFiles%\Volundex\policy.json`, keys `engine`, `threads`, `priority`, `exclude`, `only-ext`/`only-newer`/`only-owner`/`only-archive-bit`, `max-depth`, `eventlog`, `schedule-minutes`, `allow-bind` (default **deny** for a non-loopback `serve`). No key suppresses `history.tsv`, and there is no root allowlist | Maintainer | Use `--no-history` in scheduled scans; add a history key if the estate requires it | **Partially closed** |
| R-9 | ~~`installer\build-installers.ps1` cannot rebuild the shipped MSI~~ | **Closed.** The stale `ModifyPath` Registry-row assertion is gone (`build-installers.ps1:391` is now a comment) and `deployment\Release.ps1` runs `build-installers.ps1` to completion without error (release gate 9/9 (earlier 9-check script revision) on 2026-12-16) | Installer task | — | **Fixed — release gate passes** |
| R-10 | ~~Installed ARP row unobserved~~ | **Closed.** Elevated `deployment\Installer-Battery3.ps1` against the packaged MSI: 35 passed / 0 failed on 2026-12-16, including `ModifyPath is /I` (`MsiExec.exe /I{7F37B45B-BE11-58D8-BC78-A21C1AE2E6F3}`), `InstallLocation set C:\Program Files\Volundex\` and repair restoring the exact binary | Endpoint engineering | — | **Fixed — verified live 2026-12-16** |
| R-11 | ~~Stale `dist/` packages~~ | **Closed 2026-12-18.** The `deployment\Release.ps1` run that built the current `dist/`, the status of elevated acceptance for those packages and the remaining open items are recorded in one place: [RELEASE-RUN.md](RELEASE-RUN.md) §0 (current) and §7 (history); transcript release-run.log; payload `d07a07d5…` 6,240,256 B; both SBOM copies verify. Earlier packages (the 2026-12-18 runs, the 2026-12-17 1184-check run and the previous 2026-12-14 4,027,904 B / 845-check packages) are superseded | Release engineering | — | **Closed** |
| R-12 | **Version upgrades** | A scratch 1.0.1 candidate is available for the attended trial. See [RELEASE-RUN.md](RELEASE-RUN.md) section 0 for live evidence. | Maintainer | Verify both installer formats, the old registration, the replacement files and the restored baseline. | Pending live evidence |

## Appendix — how to verify this document

Every claim above is reproducible with the commands below. Run them from the repository root on the machine that holds `dist\` and `build2\`; `dark.exe` is from WiX Toolset 3.14 (version 3.14.1.8722).

### Sizes and hashes

```bash
sha256sum dist/volundex-1.0.0.msi dist/volundex-setup-1.0.0.exe dist/volundex-1.0.0.sbom.json \
          build2/volundex.exe installer/bin/volundex-path.exe
```

```powershell
Get-FileHash dist\volundex-1.0.0.msi, dist\volundex-setup-1.0.0.exe,
             dist\volundex-1.0.0.sbom.json, build2\volundex.exe -Algorithm SHA256 |
  Format-Table Hash, Path
```

Expected (2026-12-22 run-27, the artefacts this document describes):

| File | Bytes | SHA-256 |
|---|---|---|
| `dist\volundex-1.0.0.msi` | 3,104,768 | `8d7e700102fd0db8aa8a98bce930b9dff89567f657f1f86ca9449cd26f6ba8ee` |
| `dist\volundex-setup-1.0.0.exe` | 2,237,868 | `da6657403f166a5232882de984d7f1835641773716a1f66c7d521cf746ac926f` |
| `dist\volundex-1.0.0.sbom.json` | 22,665 | `774fe3f5bfc26ff598a435274b2b2cc44de4d7a46bcd1c4d94891e75a7fa0652` |
| `build2\volundex.exe` (in both packages) | 6,240,256 | `d07a07d5a244a60cdd2d4a6f95198f5558eef22c51090e2a2265639b7d745c5d` |
| `installer\bin\volundex-path.exe` | 333,312 | `407f707107a6e5052c860ec8421a590cf6ff2494e4e0a4cf8d63456eeb351e9e` |
| `build-cli\volundex.exe` (same bytes) | 6,240,256 | `d07a07d5a244a60cdd2d4a6f95198f5558eef22c51090e2a2265639b7d745c5d` |

Previous 2026-12-14 21:15 artefacts (superseded, kept as history): MSI 2,027,520 B `a98a15f4…`, setup 1,528,555 B `7cf914d5…`, SBOM 16,266 B `c26c6cd0…`, `build2\volundex.exe` 4,027,904 B `92776cfc…`; the 2026-12-15 working-tree build was `build-cli\volundex.exe` 5,057,536 B `2082c080…`.

The SBOM hash in that table changes whenever the BOM is regenerated (its timestamp changes); the four artefact hashes are the ones to pin. Verify the BOM against the folder, not by eye:

```bash
python3 tools/sbom.py --verify dist/volundex-1.0.0.sbom.json
```

It recomputes every hash and size, fails if a described file is missing, and fails if `dist\` contains a file no component describes (the `.wixpdb` case). `--out` runs the same check on the file it just wrote.

### MSI tables (identity, scope, features, ARP, PATH)

Unpack the package:

```powershell
dark.exe -x out -o unpacked.wxs dist\volundex-1.0.0.msi
Select-String -Path unpacked.wxs -Pattern 'Property Id="ALLUSERS"|Product Id=|UpgradeCode=' |
  ForEach-Object { $_.Line.Trim() }
```

Or read the database directly (read-only, mode 0) — this is the dump quoted in §1, §2 and §5:

```powershell
$msi  = 'C:\Users\<you>\volundex\dist\volundex-1.0.0.msi'
$inst = New-Object -ComObject WindowsInstaller.Installer
$db   = $inst.GetType().InvokeMember('OpenDatabase','InvokeMethod',$null,$inst,@($msi,0))
foreach ($sql in @(
  'SELECT Property,Value FROM Property ORDER BY Property',
  'SELECT Directory,Directory_Parent,DefaultDir FROM Directory',
  'SELECT Feature,Title,Level,Display FROM Feature',
  'SELECT * FROM Environment',
  'SELECT * FROM Registry')) {
  "=== $sql ==="
  $v = $db.GetType().InvokeMember('OpenView','InvokeMethod',$null,$db,@($sql))
  $v.GetType().InvokeMember('Execute','InvokeMethod',$null,$v,$null)
  while ($r = $v.GetType().InvokeMember('Fetch','InvokeMethod',$null,$v,$null)) {
    $n = $r.GetType().InvokeMember('FieldCount','GetProperty',$null,$r,$null)
    $cells = @()
    for ($i = 1; $i -le $n; $i++) {
      $cells += [string]$r.GetType().InvokeMember('StringData','GetProperty',$null,$r,@($i))
    }
    $cells -join ' | '
  }
}
```

It prints, in order, the `Property` table (ProductCode, UpgradeCode, ALLUSERS, ProductVersion,
`WixUI_Mode`), the `Directory` table (`INSTALLDIR | ProgramFiles64Folder | Volundex`), the
`Feature` table (`ProductFeature` 1, `PathFeature` 1000), the `Environment` row
(`VolundexPath | =-PATH | [~];[INSTALLDIR] | PathEnvironment`) and the two `Registry` rows.

Want to know whether a table exists at all (this is how "no `ServiceInstall` table" and "no `ServiceControl` table" were established)?

```powershell
$t = $db.GetType().InvokeMember('OpenView','InvokeMethod',$null,$db,@('SELECT Name FROM _Tables'))
$t.GetType().InvokeMember('Execute','InvokeMethod',$null,$t,$null)
while ($r = $t.GetType().InvokeMember('Fetch','InvokeMethod',$null,$t,$null)) { [string]$r.GetType().InvokeMember('StringData','GetProperty',$null,$r,@(1)) }
```

Summary information (platform, installer version, creating tool):

```powershell
$si = $inst.GetType().InvokeMember('SummaryInformation','GetProperty',$null,$inst,@($msi,0))
foreach ($propId in 7,14,18) { "pid $propId = " + ($si.GetType().InvokeMember('Property','GetProperty',$null,$si,@($propId)) -join '') }
# pid 7 = x64;1033   pid 14 = 500   pid 18 = Windows Installer XML Toolset (3.14.1.8722)
```

### Payload provenance (both installers embed the same bytes)

```bash
# MSI cabinet
dark.exe -x msiout -o msiout/decomp.wxs dist/volundex-1.0.0.msi
sha256sum msiout/File/*

# NSIS setup (7-Zip opens NSIS 3.x containers)
7z x -odistout dist/volundex-setup-1.0.0.exe
sha256sum distout/volundex.exe distout/LICENSE distout/NOTICE distout/README.md 'distout/$PLUGINSDIR/volundex-path.exe'
```

Both must print `d07a07d5…745c5d` for the packaged `volundex.exe` (identical to `build-cli`; the previous 2026-12-15 build was `2082c080…` and the previous 2026-12-14 packages `92776cfc…`), and the NSIS `$PLUGINSDIR\volundex-path.exe` must print `407f7071…b351e9e`. The staged LICENSE (11,358 B), NOTICE and README.md must hash-match the repository copies.

### VERSIONINFO and imports of the exe

```powershell
(Get-Item build2\volundex.exe).VersionInfo | Format-List FileVersion,ProductVersion,FileDescription,CompanyName,ProductName
# FileVersion 1.0.0 · ProductVersion 1.0.0 · FileDescription "Volundex - open-source disk space intelligence"
```

```bash
llvm-objdump -p build2/volundex.exe | grep "DLL Name"        # or: dumpbin /imports build2\volundex.exe
llvm-objdump -p build2/volundex.exe | grep -Ei "wininet|winhttp|urlmon|dnsapi|mpr"   # must print nothing
```

The first command must list `NETAPI32.dll` and `VSSAPI.DLL` among the 10 system DLLs plus 13 `api-ms-win-crt-*` sets; the second must print nothing.

### NSIS install scope

```bash
strings -a dist/volundex-setup-1.0.0.exe | grep -o 'requestedExecutionLevel level="[a-zA-Z]*"'
# requestedExecutionLevel level="requireAdministrator"
```

```powershell
(Get-Item dist\volundex-setup-1.0.0.exe).VersionInfo | Format-List FileVersion,ProductVersion,FileDescription
# FileVersion 1.0.0.0 · ProductVersion 1.0.0 · FileDescription "Volundex 1.0.0 Setup"
```

`installer\volundex.nsi:124-126` (`InstallDir "$PROGRAMFILES64\Volundex"`, `InstallDirRegKey`, `RequestExecutionLevel admin`) states the same thing in source.

### Signing state

```powershell
Get-AuthenticodeSignature dist\volundex-1.0.0.msi, dist\volundex-setup-1.0.0.exe, build2\volundex.exe |
  Format-Table Status, Path -AutoSize     # NotSigned, NotSigned, NotSigned
```

### Toolchain versions quoted in the SBOM

```bash
clang++ --version      # clang version 23.1.5 ... Target: x86_64-w64-windows-gnu
cmake --version        # cmake version 4.4.5
ninja --version        # 1.13.2
makensis /VERSION      # v3.10
dark.exe               # WiX Toolset 3.14.1.8722
```

### Performance and memory numbers in §6

Those are quoted, not re-measured here. Re-derive them from the named files:

```bash
grep -n "2.454\|5.853\|12.018" docs/BENCHMARK-TREESIZE.md
grep -n "3.24\|14.5\|729" README.md
grep -n "131.8\|153" docs/UI-PERF.md
```

The one structural number that is *not* quoted — `sizeof(Node)`, the per-entry node-array cost in §6 — comes from compiling a one-line probe against the header:

```powershell
@'
#include "common.h"
#include <cstdio>
int main() { std::printf("%zu\n", sizeof(volundex::Node)); }
'@ | Set-Content -Path "$env:TEMP\node_size.cpp" -Encoding ascii
clang++ -std=c++20 -I src "$env:TEMP\node_size.cpp" -o "$env:TEMP\node_size.exe"
& "$env:TEMP\node_size.exe"      # 128 (working tree and 2026-12-22 dist payload)
```

`src\common.h` notes that the node was widened past 120 bytes; the compile probe prints the current 128-byte size, so the two check each other.

Anything above that disagrees with your ring-0 device is a defect: file it, do not paper over it.
