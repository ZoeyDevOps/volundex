# Deploying Volundex in a managed fleet

Two install shapes, one scope: **per-machine**. The MSI and the NSIS setup both require
elevation and install to `%ProgramFiles%\Volundex`; there is no per-user install.

| Shape | Installs to | Admin | Best for |
|---|---|---|---|
| **Per-machine — MSI** (`dist\volundex-1.0.0.msi`) | `%ProgramFiles%\Volundex`, `HKLM\...\Uninstall\{7F37B45B-…}` (ProductCode), All Users Start Menu; optional machine (system) `PATH` via `ADDLOCAL=PathFeature` | Yes (UAC prompt) | Intune LOB app, SCCM application, golden image — **the estate-deployment artefact** |
| **Per-machine — script** (`deployment\Install-Volundex.ps1`) | `%ProgramFiles%\Volundex`, `HKLM\...\Uninstall\Volundex`, machine `PATH`, All Users Start Menu | Yes | Intune Win32 app, SCCM application, golden image |
| **Per-machine — NSIS setup** (`dist\volundex-setup-1.0.0.exe`) | same identity as the MSI: `%ProgramFiles%\Volundex`, same ProductCode/ARP row, `/S` silent | Yes (`requireAdministrator`) | vendors that prefer a classic setup.exe |

All routes copy the same two programs. `VolundexApp.exe` (about 0.4 MB) only opens the app window; `volundex.exe` does the work: `6,240,256 B`, sha256 `d07a07d5…`, the payload
in both current packages. The `deployment\Release.ps1` run that built the current `dist/`, the status of elevated acceptance for those packages and the remaining open items are recorded in one place: [RELEASE-RUN.md](../docs/RELEASE-RUN.md) §0 (current) and §7 (history); transcript release-run.log. The previous 2026-12-14 `dist/` packages carried
`4,027,904 B`, sha256 `92776cfc…` (superseded). The installers register no service, scheduled
task, driver or shell extension; the optional `volundex service install` and `volundex schedule`
are opt-in per machine. The MFT engine, VSS snapshots and Event Log writes are measured elevated
by `Elevated-Measure.ps1` ([RELEASE-RUN.md](../docs/RELEASE-RUN.md) §7). Still UNVERIFIED: the 1.0.1 upgrade path.

## Payload layout for Intune / SCCM

```
Volundex-<version>/
  volundex.exe            # from build-cli\ or dist\, with its VERSIONINFO resource
  VolundexApp.exe         # from the same build; the Start menu shortcut runs it
  LICENSE
  NOTICE
  Install-Volundex.ps1
  Uninstall-Volundex.ps1
  Detect-Volundex.ps1
```

Intune Win32 app:
- **Install command:** `powershell.exe -NoProfile -ExecutionPolicy Bypass -File Install-Volundex.ps1`
- **Uninstall command:** `powershell.exe -NoProfile -ExecutionPolicy Bypass -File Uninstall-Volundex.ps1`
- **Install behavior:** System
- **Detection:** custom script `Detect-Volundex.ps1` (exit 0 + version on stdout = installed). It reads the
  ProductCode key first and falls back to the friendly `Uninstall\Volundex` key this route writes, so the
  same script detects the MSI, the NSIS setup and the script route.
- **Return codes:** 0 = success, 1603 = failed. The uninstaller returns non-zero when
  anything it was asked to remove survives, so a locked file shows up as a failed
  uninstall instead of a silent success.

SCCM: same three scripts as an Application with a PowerShell deployment type; detection
method = "Registry" on `HKEY_LOCAL_MACHINE\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\Volundex`,
value `DisplayVersion`, string = **the version you are deploying** (the installer writes it
from the exe's VERSIONINFO; it is not hard-coded to 1.0.0 any more).

### Detection rules: which one to use

| Route | Use | Do not use |
|---|---|---|
| `Install-Volundex.ps1` (Intune/SCCM script) | `Detect-Volundex.ps1` (it reads the ProductCode key first, then the friendly `Uninstall\Volundex` key this route writes), or an HKLM `DisplayVersion` check on `Uninstall\Volundex` | An MSI `ProductState`/ProductCode rule: the script route never installs the MSI, so it fails on every device and Intune reinstalls on every check-in |
| `.msi` (per-machine) | `ProductCode` `{7F37B45B-BE11-58D8-BC78-A21C1AE2E6F3}` + version rule (`ProductCode` is pinned per release), file version, or `Detect-Volundex.ps1` (it reads the ProductCode key) | A registry rule that names `Uninstall\Volundex` only: the MSI registers under `Uninstall\{ProductCode}` and never writes the friendly key, so such a rule reports an MSI install as absent |

The exe now carries `FileVersion`/`ProductVersion` (generated from
`src\volundex_version.h`), so `(Get-Item volundex.exe).VersionInfo.ProductVersion` is a
usable detection input on both routes. `Install-Volundex.ps1` refuses to install a
binary that has no version resource, and the uninstaller refuses to claim success
it did not achieve.

## Shell integration: "Analyse with Volundex" in the right-click menu

Opt-in, off by default, and not a shell extension: two registry keys tell Explorer to run
`VolundexApp.exe "<folder>"`, which opens the app and scans that folder. Nothing is loaded into `explorer.exe`, so there is no
DLL to sign, no process to keep running and no boot-time cost.

| Form | Keys | Who can write it |
|---|---|---|
| Per user (self-service) | `HKCU\Software\Classes\Directory\shell\Volundex` and `HKCU\Software\Classes\Directory\Background\shell\Volundex` | the user, **no admin** |
| Machine-wide (fleet) | the same two paths under `HKLM\Software\Classes` | an elevated shell |

```powershell
volundex --register-context-menu               # current user, no admin
volundex --register-context-menu --print-only  # print keys and values, write nothing
volundex --unregister-context-menu             # remove them again
```

Values written, in both forms:

```
<...>\Volundex          (Default)  "Analyse with Volundex"
                      Icon       "C:\Program Files\Volundex\volundex.exe,0"
<...>\Volundex\command  (Default)  "C:\Program Files\Volundex\VolundexApp.exe" "%1"
```

`%1` is the folder that was clicked; the `Directory\Background` key uses `%V`, the folder
whose empty space was clicked. Where only `volundex.exe` is present the command is
`volundex.exe scan "%1" --pause`: a console with the size summary that waits for a key.
`--register-context-menu --print-only` prints the exact command before anything is written.

The command reads every value back after writing it. If a key cannot be written
(policy-locked ACL, `--machine` without elevation) it names the exact key and the Win32
error, restores the keys it had already written and exits non-zero: there is no
half-registered menu.

* `Install-Volundex.ps1 -ContextMenu` writes the machine-wide form through the binary, records
  the choice under `HKLM\SOFTWARE\TheVolundexAuthors\Volundex` (`ContextMenu=1`), re-asserts it
  on `-Repair` and verifies both keys point at the installed exe.
  `-ContextMenu:$false` removes a registration an earlier install made; leaving the switch
  out keeps whatever the previous install recorded.
* `Uninstall-Volundex.ps1` removes the machine keys and any per-user entry in a loaded profile,
  and fails the uninstall if one survives.
* `scripts\install.ps1 -ContextMenu` (per-user, no admin) does the same for one user.

## Why there is no firewall or proxy rule to add

Volundex binds `127.0.0.1` only and imports no HTTP client. There is no outbound traffic to
allow, and the loopback listener needs no inbound rule because it is not reachable off-box.
If your baseline forbids any listening socket, run the CLI only (`volundex scan`, `volundex du`,
`volundex top`) and never run `volundex serve` — every analysis feature is available without the
UI, and no socket is opened in CLI mode.

## AppLocker / WDAC

The executable is unsigned in this build. A release built with `Release.ps1 -Sign` (see
[Signing](#signing)) signs `volundex.exe` itself, not only the MSI/setup wrappers, so a
publisher rule matches the installed binary. Until then, allow by file hash / path:

```powershell
# Publisher rule after signing with your internal CA:
#   New-CIPolicyRule -DriverFilePath .\volundex.exe -Level Publisher
# Hash rule (brittle across versions, fine for a pinned pilot):
#   New-CIPolicyRule -DriverFilePath .\volundex.exe -Level FileHash
```

Note that the MFT engine only works when the process is elevated; if your endpoint policy
blocks elevation for standard users, the walker is the effective engine and accuracy is
unchanged — only scan time differs.

## Signing

The 1.0.0 artefacts in `dist\` are unsigned. Do **not** sign them after the fact with
`signtool` on the MSI and the setup alone. That leaves `volundex.exe`, `volundex-path.exe` and the
NSIS uninstaller unsigned inside signed packages, and publisher rules will not match the
installed binary. A signed release is produced by the pipeline:

```powershell
python tools\publisher_url.py --set https://github.com/OWNER/volundex   # once; -Sign refuses the <owner> placeholder
.\deployment\Release.ps1 -Sign -SignArgs '/fd','SHA256','/tr','http://timestamp.digicert.com','/td','SHA256','/sha1','<thumbprint>'
```

It signs `volundex-path.exe` and `build2\volundex.exe`, then `uninstall.exe` inside makensis, then
the setup, and the MSI last. It verifies every signature and re-runs the selftest on the
signed exe, then re-pins the SBOMs and docs to the signed hashes. Select the certificate from
the store (`/sha1`) or a signing provider (`/dlib`): a PFX password (`/p`) is refused. Run it
from a PowerShell prompt; `powershell -File` turns the `-SignArgs` array into one string.
[installer/README.md](../installer/README.md#signing) has the order and the reasons for it.

A re-spun package of an already-distributed version keeps the ProductCode and gets a new
PackageCode. Machines holding an earlier build of that version then reject it with **1638**
(see [installer/README.md](../installer/README.md#rebuilding-the-same-version-error-1638)).
Bump the version, or clear the earlier build from lab and pilot machines first.

Until a signed release exists, expect SmartScreen and "unknown publisher" prompts on first run,
and plan for your SecOps exception process.

## Removal

Per-machine: `msiexec /x "{7F37B45B-BE11-58D8-BC78-A21C1AE2E6F3}"` for the MSI route,
`Uninstall-Volundex.ps1` for the script route (or Apps & Features → Volundex).
Per-user: Settings → Apps → Volundex, or the generated uninstaller.

## Modify and Repair (per-machine script route)

The HKLM uninstall entry `Install-Volundex.ps1` writes never contains
`NoModify`/`NoRepair` (the values that hid the Modify and Repair buttons in
Settings > Apps and made the install unrepairable), and it carries

```
ModifyPath = powershell.exe -NoProfile -ExecutionPolicy Bypass -File
             "C:\Program Files\Volundex\Install-Volundex.ps1" -Repair
```

so the **Modify** button runs a repair without the MSI and without the
original payload share: the installer copies itself into the install
directory and records the payload location plus the payload's SHA-256 under
`HKLM\SOFTWARE\TheVolundexAuthors\Volundex`. On the command line the same flow is
`Install-Volundex.ps1 -Repair`, which:

* picks a repair payload (explicit `-SourceDir`, then the directory the script
  runs from, then the payload recorded at install time) — a candidate is
  accepted only if its `volundex.exe` carries VERSIONINFO and hashes to the
  recorded build, so a corrupt or wrong-version payload never becomes the
  repair source and **a repair can never swap versions**;
* re-copies only files that are missing or hash-modified (`volundex.exe`,
  LICENSE, NOTICE and both deployment scripts), so a healthy install is not
  rewritten — the repair is idempotent;
* rebuilds the HKLM uninstall entry (`ModifyPath` present, `NoModify`/
  `NoRepair` removed even on installs upgraded from older builds), re-creates
  the All Users shortcut and re-asserts the machine PATH entry only when the
  install actually created one (`-NoPath` installs are left alone);
* prints exactly what it verified (file hashes, registry, shortcut, PATH) and
  **exits 1**, listing what survived, when anything could not be restored —
  including when no trustworthy payload exists at all.

Per-machine removal still: `Uninstall-Volundex.ps1` (or Apps & Features → Volundex).
Per-user: Settings → Apps → Volundex, or the generated uninstaller.

The per-machine uninstaller:

* stops only `volundex.exe` processes running from **this** install path (other users'
  sessions and per-user installs are left alone, with a warning);
* unregisters every `volundex schedule` task whose action points at this install, so no
  Task Scheduler entry is left aiming at a deleted exe;
* removes the HKLM entry, the machine PATH entry, the All Users shortcut and the folder;
* verifies each of those afterwards and exits **1** (listing what survived) if any did not
  happen — it used to exit 0 on every path, including failures;
* `-PurgeSnapshots` deletes `%LOCALAPPDATA%\Volundex\snapshots` for every profile plus the
  SYSTEM profile. It does **not** delete `history.tsv`: scan history is user data that
  survives every uninstall path (ENTERPRISE-DEPLOYMENT.md §8). A compliance removal
  deletes `%LOCALAPPDATA%\Volundex` separately:

```powershell
Get-ChildItem 'C:\Users\*' -Directory | ForEach-Object {
    Remove-Item -LiteralPath (Join-Path $_.FullName 'AppData\Local\Volundex') -Recurse -Force -ErrorAction SilentlyContinue
}
Remove-Item 'C:\Windows\System32\config\systemprofile\AppData\Local\Volundex' -Recurse -Force -ErrorAction SilentlyContinue
```
