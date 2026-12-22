# Volundex installers

Two release packages are produced from this directory. **Both are per-machine
and both require elevation**; they install the same payload and register under
the same ProductCode, so one Intune/SCCM detection rule covers either.

| Artefact | Built from | What it is |
|---|---|---|
| `dist\volundex-setup-<version>.exe` | `volundex.nsi` (NSIS 3.10) | Setup wizard: licence, install directory, options (system PATH / shortcuts), progress, finish. `RequestExecutionLevel admin`. |
| `dist\volundex-<version>.msi` | `Product.wxs` (WiX v3.14) | Windows Installer package for scripted / GPO / Intune deployment (`msiexec /i volundex-<version>.msi /qn`). `ALLUSERS=1`, `WixUI_InstallDir`. |

`<version>` is read from the packaged `volundex.exe` VERSIONINFO resource, which
CMake generates from `src\volundex_version.h`. Neither script hardcodes a version.

The full estate runbook (Intune command lines, detection rule, exit codes,
rollback) is `docs\ENTERPRISE-INSTALL.md`; this file is the build-side summary.

## What the packages write

* files in `%ProgramFiles%\Volundex` (64-bit Program Files)
* a Start Menu folder `Volundex`; the `Volundex` shortcut runs
  `VolundexApp.exe`, which opens the app without a console window
* an uninstall entry under
  `HKLM\Software\Microsoft\Windows\CurrentVersion\Uninstall\{7F37B45B-BE11-58D8-BC78-A21C1AE2E6F3}`,
  with `DisplayName`, `DisplayVersion`, `Publisher`, `DisplayIcon`,
  `InstallLocation` and the standard `ModifyPath` / `UninstallString`
* **optionally** the install folder appended to the **system** PATH
  (`HKLM\...\Session Manager\Environment\Path`) — opt-in and off by default:
  MSI via `ADDLOCAL=PathFeature`, NSIS via the wizard checkbox or `/ADD_PATH`
* no service, no scheduled task, no driver

A running Volundex does not block the setup. The NSIS setup moves a program that is
in use aside, so the open window keeps working until it is closed, and Windows
removes the old file at the next restart; no restart is requested.

Snapshots (`%LOCALAPPDATA%\Volundex\snapshots`) are per-user data and are never
touched by either installer or by uninstall.

## Identity (recorded for upgrades)

* **UpgradeCode** (fixed, never change): `F707E891-D18F-4C33-803E-E0BF16A31C2E`.
  It is how a newer package finds and removes the older one.
* **ProductCode** (fixed per version): `{7F37B45B-BE11-58D8-BC78-A21C1AE2E6F3}`
  for 1.0.0, derived (UUIDv5) so a rebuild of the same version produces the same
  code. The NSIS setup uses the same GUID as its uninstall key, so the two
  packages are one product to Add/Remove Programs and to a detection rule.
* `MajorUpgrade Schedule="afterInstallValidate" AllowSameVersionUpgrades="yes"`
  so reinstalling 1.0.0 replaces the previous 1.0.0 cleanly.

`build-installers.ps1` reads the MSI's tables back after `light.exe` and fails
the build if the ProductCode is not a pinned GUID or the version differs from
the exe's.

## Modify and Repair

`WixUI_InstallDir` (from the WiX UI library) authors `ARPNOMODIFY=1` into the
Property table. Windows Installer turns that into ARP `NoModify=1` and rewrites
`ModifyPath` to `MsiExec /X`, which hides the Change button. It cannot be
overridden in source (duplicate symbol), so:

* `deployment\strip-arnomodify.ps1` deletes the row from the built MSI;
* `build-installers.ps1` runs it on every build and fails if `ARPNOMODIFY`
  comes back.

`ARPINSTALLLOCATION` is set after `CostFinalize` so the ARP row carries a real
`InstallLocation` (Intune detection reads it).

Result on an installed machine: Settings → Apps → Volundex shows **Modify** and
**Uninstall**; Modify opens MaintenanceWelcomeDlg → MaintenanceTypeDlg
(Change / Repair / Remove); `msiexec /fomus volundex-1.0.0.msi /qn` repairs.

## PATH handling

* MSI: the Windows Installer `Environment` table (`System="yes"`), so the entry
  is machine-wide and is removed on uninstall. Windows Installer writes
  environment values as `REG_SZ`, so an existing `REG_EXPAND_SZ` system PATH
  keeps its contents but can lose the type.
* NSIS: the package ships `volundex-path.exe` (compiled from `path-helper.cpp`),
  which appends or removes exactly one entry, preserves the value's type and
  broadcasts `WM_SETTINGCHANGE`. NSIS strings cap at 1024 characters, which is
  why the helper exists.

## Rebuild

```powershell
.\deployment\Release.ps1        # build2 -> selftest -> payload -> both installers -> SBOM
```

or just the packages:

```powershell
.\installer\build-installers.ps1
```

`build-installers.ps1` locates the toolchains, rebuilds `installer\bin\volundex-path.exe`
when `path-helper.cpp` changed, stages `build\installer-payload`, runs `makensis`
and `candle`/`light`, strips `ARPNOMODIFY`, asserts the ARP contract, and prints
both output paths and sizes.

The README embedded in both packages is staged from the repository root `README.md`
by `deployment\Release.ps1` (step 3) into `build\installer-payload`; it is regenerated
on every release run, so rerun `deployment\Release.ps1` after editing `README.md` or the
installed copy will lag the repository. The same release run regenerates both SBOMs
and calls `tools/pin_release.py`, which updates the pinned hashes/sizes below (and in
the other active docs) from `tools/pins.json` and fails the release unless
`tools/check_docs_truth.py` is clean. Treat the literals below as release outputs,
not hand-maintained values.

The `deployment\Release.ps1` run that built the current `dist/`, the status of elevated acceptance for those packages and the remaining open items are recorded in one place: [RELEASE-RUN.md](../docs/RELEASE-RUN.md) §0 (current) and §7 (history); transcript release-run.log.
`selftest` is **1428 PASS / 0 FAIL**, exit 0. Payload
`build2/volundex.exe` is 6,240,256 B, SHA-256 `d07a07d5…` (identical to `build-cli`);
`dist/volundex-1.0.0.msi` is 3,104,768 B `8d7e7001…`, `dist/volundex-setup-1.0.0.exe` is
2,237,868 B `da665740…`, and `tools/sbom.py --verify` passes on both SBOM copies. The
pending checks and the 1.0.1 upgrade result are in [the current run](../docs/RELEASE-RUN.md). Switches: `-BinPath <path-to-volundex.exe>` (default
`build2\volundex.exe`, then `build\volundex.exe`) and `-SkipHelper`.

## Prerequisites

Portable toolchains — no admin install, no winget:

* **NSIS 3.10** — extracted to `C:\work\tools\nsis`. Override with
  `MAKENSIS` or `NSIS_HOME`.
* **WiX v3.14 binaries** — `C:\work\tools\wix314`. Override with
  `WIX` or `WIX_HOME`.
* **clang++** (llvm-mingw) for the PATH helper. Override with `CLANGXX`.
* **Python 3** only if `volundex.ico` or `License.rtf` has to be regenerated:

```
python installer\tools\make_icon.py          # 256/48/32/16 px ICO
python installer\tools\make_license_rtf.py   # Apache-2.0 text -> RTF for WixUI
```

## Signing

The current 1.0.0 artefacts are unsigned. A signed release is built by the
pipeline itself, never by signing `dist\` afterwards. Signing only the two
packages would leave the program that actually runs (`volundex.exe`), the PATH
helper and the NSIS uninstaller unsigned inside signed wrappers, and
WDAC/AppLocker publisher rules would not match (independent review O55-02).

Before the first signed build:

1. Set the public URL. It replaces the `https://github.com/<owner>/volundex`
   placeholder in `installer\publisher.json` (both installers' Help/About
   links), `README.md`, `CHANGELOG.md` and `SECURITY.md`:

   ```powershell
   python tools\publisher_url.py --set https://github.com/OWNER/volundex
   python tools\publisher_url.py --check
   ```

   `-Sign` refuses to run while the placeholder remains.

2. Put the code-signing certificate where signtool can select it without a
   password on the command line: the certificate store (`/sha1 THUMBPRINT`)
   or a signing provider (`/dlib …`). `-SignArgs` containing `/p` is refused,
   because the signing command is also written to `build\sign-file.cmd` for
   makensis.

Then run the release pipeline from a PowerShell prompt:

```powershell
.\deployment\Release.ps1 -Sign -SignArgs '/fd','SHA256','/tr','http://timestamp.digicert.com','/td','SHA256','/sha1','<thumbprint>'
```

`installer\build-installers.ps1 -Sign` (which `Release.ps1` calls) signs in
the only order that works, and verifies each signature with `signtool verify /pa`:

| # | File | When |
|---|---|---|
| 1 | `installer\bin\volundex-path.exe` | before staging (kept if already validly signed) |
| 2 | `build2\volundex.exe` (in place) | before staging, so the staged, packaged, SBOM-listed and pinned exe is the signed one (kept if already validly signed) |
| 3 | NSIS `uninstall.exe` | inside makensis, via `!uninstfinalize`, before it is embedded: the only point it can be signed |
| 4 | `dist\volundex-setup-<v>.exe` | after makensis |
| 5 | `dist\volundex-<v>.msi` | last, after `strip-arnomodify.ps1` rewrote it and every read-back check passed |

`Release.ps1 -Sign` then adds three checks: the publisher URL is set, all of
the files above except the uninstaller carry a `Valid` Authenticode signature
(`Get-AuthenticodeSignature`), and the **signed** `volundex.exe` passes the
selftest. Signing changes the hash of `volundex.exe`, so every pin, the SBOMs
and the docs are re-pinned to the signed bytes by the same run. After a signed
build, run `deployment\Installer-Battery3.ps1` elevated on exactly those
packages.

## Rebuilding the same version (error 1638)

The ProductCode is derived from the version (`uuid5`), but every build gets a
new PackageCode. A machine that holds **any earlier build of the same
version** therefore rejects `msiexec /i` of a rebuilt package with
error 1638 ("another version of this product is already installed").
`MajorUpgrade` cannot help, because the ProductCode is identical. Repair
(`msiexec /fa {ProductCode}`) still works, because it uses the cached
original package.

So, before a re-spun package of an already-distributed version (for example,
the first signed or rebranded 1.0.0) goes out, choose one of these:

- bump the version (1.0.1 gets a new ProductCode, and `MajorUpgrade` replaces
  1.0.0 in place); or
- confirm that no earlier build of that version is installed anywhere, and
  uninstall it from lab and pilot machines first.
