# Volundex 1.0.0 — Enterprise Install Runbook

Audience: IT admins rolling Volundex out to a Windows estate (Intune, SCCM, GPO)
and support engineers verifying or troubleshooting an endpoint.

**Verification status:** The `deployment\Release.ps1` run that built the current `dist/`, the status of elevated acceptance for those packages and the remaining open items are recorded in one place: [RELEASE-RUN.md](RELEASE-RUN.md) §0 (current) and §7 (history); transcript release-run.log. The battery covers silent MSI install, repair, reinstall, uninstall, PATH invariance, the INSTALLDIR override, an NSIS silent round trip and the handover install. `Elevated-Checks.ps1` covers the MSI/setup mutual exclusion in both directions (the setup exits 1638 over the MSI; the MSI's launch condition refuses over the setup with 1603), the `service install` location guard and the service lifecycle. Payload `build2/volundex.exe` = `build-cli/volundex.exe` = 6,240,256 B, SHA-256 `d07a07d5…`; MSI 3,104,768 B `8d7e7001…`; setup 2,237,868 B `da665740…`; both SBOM copies verify. **Still UNVERIFIED:** 1.0.1 MajorUpgrade (scratch candidate available), Intune tenant processing, NSIS opt-in snapshot deletion. Record: [RELEASE-RUN.md](RELEASE-RUN.md) §0 (current) and §7 (history).

Packages (produced by `installer\build-installers.ps1`):

| Artefact                     | Engine            | Scope        | ARP key (detection)                          |
|------------------------------|-------------------|--------------|----------------------------------------------|
| `dist\volundex-1.0.0.msi`      | Windows Installer | per-machine  | `HKLM\...\Uninstall\{7F37B45B-BE11-58D8-BC78-A21C1AE2E6F3}` |
| `dist\volundex-setup-1.0.0.exe`| NSIS 3.10         | per-machine  | **the same GUID key** (passed as `APP_ARP_ID` at build time) |

One detection rule (ProductCode + DisplayVersion) covers both packages. Do not
deploy both on one machine: they share the ARP key, and uninstalling one would
drop the other's Settings > Apps entry.

Identity rules (do not break them):

- **UpgradeCode `{F707E891-D18F-4C33-803E-E0BF16A31C2E}`** is the product
  lineage. It is pinned in `installer\Product.wxs` and asserted by the build;
  never change it.
- **ProductCode is version-derived**: `uuid5(dns, "dendro.permachine.x64:<v>")`.
  1.0.0 → `{7F37B45B-BE11-58D8-BC78-A21C1AE2E6F3}`, 1.0.1 →
  `{33EAA486-33B4-51E5-B4BB-61EECBF7D665}`. `build-installers.ps1` derives and
  prints it on every build, hard-codes it into the NSIS ARP key, and **fails the
  build** if the MSI's ProductCode does not match — so updating
  `installer\Product.wxs` (the pinned `Product Id`) is mandatory on every
  version bump.

## Privileges required

- MSI: install/repair/uninstall need an elevated context. Intune/SCCM deliver
  this natively (SYSTEM). Per-user elevation is the UAC prompt.
- NSIS setup: `RequestExecutionLevel admin` — every launch (GUI or `/S`) is
  elevated; GUI users get one UAC prompt.
- The package refuses 32-bit Windows (x64 payload); 32-bit Windows NTFS-on-ARM
  emulation is not supported.

## What is written where

| Item                 | Location |
|----------------------|----------|
| Program files        | `%ProgramFiles%\Volundex` (override with `INSTALLDIR=`) |
| ARP / Settings>Apps  | `HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\{ProductCode}` (64-bit view) |
| Private product key  | `HKLM\SOFTWARE\TheVolundexAuthors\Volundex` (InstallDir, Version; NSIS) / PathEntry + StartMenu markers (MSI) |
| Shortcuts            | All-users Start Menu (`Volundex`, `Volundex CLI`); desktop shortcut is opt-in (NSIS checkbox / not authored in MSI) |
| PATH                 | Only when enabled: machine PATH (`HKLM\...\Session Manager\Environment\Path`), appended last, removed on uninstall. **Off by default** in both packages |
| Log files            | MSI: `msiexec /l*v` target; NSIS: `%TEMP%\volundex-setup-<v>.log` (or `/LOG=`) |
| User data            | `%LOCALAPPDATA%\Volundex\snapshots` — never removed except by the NSIS uninstaller's explicit "delete my snapshots" opt-in |

MSI properties of note: `ALLUSERS=1`, `REBOOT=ReallySuppress`, no
ARPNOMODIFY/ARPSYSTEMCOMPONENT/ARPNOREPAIR (Change/Repair/Remove work in
Settings > Apps), `MajorUpgrade` pinned to the lineage UpgradeCode.

The NSIS setup registers the same ARP row but writes `NoModify=1` and `NoRepair=1`
(`installer\volundex.nsi:396-397`) because its uninstaller cannot repair: Settings > Apps
offers **Remove** only for an NSIS install, and a re-run of the setup is the repair path.

## Intune (Win32 app) — NSIS setup

Intune Content Prep Tool on `dist\volundex-setup-1.0.0.exe`, then:

- **Install command** (program runs as SYSTEM, machine-wide):

  ```
  volundex-setup-1.0.0.exe /S /LOG="%TEMP%\volundex-setup.log"
  ```

  Opt-ins for silent runs: `/ADD_PATH` (machine PATH), `/DESKTOP` (desktop
  shortcut). A custom directory: `/S /D=C:\Tools\Volundex` (must be the LAST
  argument, no quotes even with spaces — NSIS rule).

- **Uninstall command**:

  ```
  "C:\Program Files\Volundex\uninstall.exe" /S
  ```

- **Detection rule** (custom script): `deployment\Detect-Volundex.ps1` — exit 0 =
  installed. Equivalent manual registry rule:

  ```
  Path:  HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\{7F37B45B-BE11-58D8-BC78-A21C1AE2E6F3}
  Value: DisplayVersion   Equals: 1.0.0
  ```

  Do NOT key on `Uninstall\Volundex` — no MSI install writes a friendly key name;
  a rule built on it reports "not installed" on good endpoints.

- **Return codes**: 0 = success, 3010 = reboot required (MSI only; the NSIS
  setup never returns 3010), 1603 = failure, 1602 = cancelled by user,
  1638 = an earlier build of the same version (MSI) or any Volundex MSI (NSIS
  setup) is already installed. See the troubleshooting table.

## Intune (LOB/MSI app) — MSI

Upload `dist\volundex-1.0.0.msi` as a **Line-of-Business app** (x64), or wrap for
Win32 with the same detection rule. Deploy command lines:

```
:: install (Intune adds /qn automatically for LOB; for Win32 wrap use)
msiexec /i volundex-1.0.0.msi /qn REBOOT=ReallySuppress /l*v "%TEMP%\volundex-install.log"

:: custom install directory (public property, honoured because the Directory
:: Id is all-caps and WixUI_InstallDir binds WIXUI_INSTALLDIR to it)
msiexec /i volundex-1.0.0.msi INSTALLDIR=C:\Tools\Volundex /qn REBOOT=ReallySuppress /l*v "%TEMP%\volundex-install.log"

:: opt-in machine PATH at install time
msiexec /i volundex-1.0.0.msi ADDLOCAL=PathFeature /qn REBOOT=ReallySuppress

:: repair / change (maintenance UI offers Change-Repair-Remove)
msiexec /fau {7F37B45B-BE11-58D8-BC78-A21C1AE2E6F3} /qn

:: uninstall
msiexec /x {7F37B45B-BE11-58D8-BC78-A21C1AE2E6F3} /qn REBOOT=ReallySuppress
```

Uninstall removes the install directory, the ARP row, the Start Menu shortcuts
and any PATH entry the package added.

Upgrade 1.0.0 → 1.0.1: deploy the 1.0.1 MSI as an update; `MajorUpgrade`
(UpgradeCode above) removes 1.0.0 in place — no duplicate ARP entry, no
side-by-side install. Downgrades are blocked with a clear error.
With the setup program, run the new setup over the old one. It replaces the
entry in Settings > Apps. Do not mix the two: each refuses to install over the other.

## Company Portal notes

- Deploy as **required**, not available-only, for silent delivery; an
  "available" install runs the NSIS wizard with a UAC prompt for the user.
- Do not set "Allow user to uninstall" for the NSIS package if you rely on the
  ARP key: the uninstaller removes the shared key.
- The wizard for interactive installs: Welcome → License → Install dir →
  Options (system PATH checkbox **off by default**, desktop shortcut checkbox
  off) → Summary → Progress → Finish (run Volundex checkbox).

## SCCM / GPO equivalents

- **SCCM Application**: MSI deployment type with the install/uninstall strings
  above; detection method = Windows Installer product code
  `{7F37B45B-BE11-58D8-BC78-A21C1AE2E6F3}` or the registry rule above.
- **GPO software deployment** (MSI-only): assign the MSI to computers; MSI/GPO
  always installs per-machine synchronously. `REBOOT=ReallySuppress` is baked
  into the package; no restart injection needed.

## Verifying a good install on an endpoint

```
:: 1. registration + version
reg query "HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\{7F37B45B-BE11-58D8-BC78-A21C1AE2E6F3}" /v DisplayVersion
::    -> DisplayVersion    REG_SZ    1.0.0

:: 2. payload
"C:\Program Files\Volundex\volundex.exe" --version
::    -> Volundex 1.0.0

:: 3. maintenance entry point (MSI installs; Windows generates ModifyPath at
::    install time - it is never in the package, that is expected)
reg query "HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\{7F37B45B-BE11-58D8-BC78-A21C1AE2E6F3}" /v ModifyPath
::    -> MsiExec.exe /I{7F37B45B-...}   (Change/Repair/Remove work)

:: 4. detection script
powershell -NoProfile -File Detect-Volundex.ps1
::    -> Volundex 1.0.0 at C:\Program Files\Volundex\volundex.exe, exit 0
```

## Rollback

1. Uninstall: `msiexec /x {ProductCode} /qn` (or `uninstall.exe /S`).
2. If the MSI uninstall fails with a locked file: stop any running
   `volundex.exe`, then re-run; the installer rollbacks atomically (no half tree
   is left on failure — Windows Installer transactional behavior).
3. If PATH was enabled, confirm
   `HKLM\...\Session Manager\Environment\Path` no longer contains the install
   directory; re-add manually only if the uninstall was interrupted.
4. Re-deploying the same version: `msiexec /fau {ProductCode}` repairs;
   re-running the NSIS setup reinstalls over the same directory.

## Troubleshooting table

| Exit code | Meaning | What to do |
|-----------|---------|------------|
| 0 | Success | Verify with the checklist above. |
| 1603 | Fatal install error (MSI: media/ACL/disk/32-bit refusal, or the launch condition "Volundex is already installed by the setup program"; NSIS: `/S` run failed, incl. 32-bit Windows refusal or file copy failure) | Read `volundex-install.log` (search `value 3`) or `volundex-setup-<v>.log`. Typical: not writable Program Files, pending file locks, non-elevated context. If the log shows the setup-program launch condition, remove the NSIS install first (see 1638). Fix, then re-run; MSI leaves no half-installed tree. |
| 1618 | Another installation is already in progress | Re-run after the competing install finishes; sequence deployments so MSI/NSIS never overlap. |
| 1619 | Installation package could not be opened | The package path is wrong or the file did not finish downloading/decrypting. Re-stage the package; check DP/Content distribution. |
| 3010 | Success, reboot required | Reboot the endpoint (maintenance window). The MSI suppresses reboots itself, so 3010 usually means the OS already had a pending reboot. |
| 1638 | Another version of this product is already installed | **MSI:** an earlier *build of the same version* is installed (same ProductCode, different PackageCode, e.g. a lab machine that took a pre-release 1.0.0); uninstall it first, or ship the new build as the next version. **NSIS setup:** a Volundex MSI (any version, found by UpgradeCode) is installed, and the setup refuses to install on top of it (`refused:` line in `volundex-setup-<v>.log`). Repair, upgrade or remove it with the MSI instead. The two packages are mutually exclusive in both directions. |

NSIS-only codes: 1602 = cancelled by the user (interactive run), 1638 = a
Volundex MSI is already installed. Silent runs never show UI and return
0/1603/1638.

## Build & release checklist

```
powershell -File installer\build-installers.ps1     # builds + strips ARPNOMODIFY + asserts identity
powershell -File deployment\Test-Both-Installers.ps1 # read-only artefact audit (dark.exe + 7z)
```

The audit unpacks both artefacts and asserts: ALLUSERS=1, install directory,
absence of ARPNOMODIFY/ARPSYSTEMCOMPONENT/ARPNOREPAIR, ProductCode, feature
count, REBOOT=ReallySuppress, machine-PATH encoding, payload sha256 equality
against `build2\volundex.exe` for BOTH packages, NSIS `requireAdministrator`
manifest, and a byte-identical deterministic recompile of the NSIS wizard.
Expect `RESULT 38 passed, 0 failed`, exit 0.

The 1.0.0 packages are unsigned. A signed release comes from
`deployment\Release.ps1 -Sign`, never from signing `dist\` afterwards. It signs
`volundex.exe`, `volundex-path.exe` and the uninstaller as well as both packages,
and it refuses to run while the `<owner>` placeholder URL remains
(`python tools\publisher_url.py --check`). See `installer\README.md` §Signing,
and §Rebuilding the same version for the 1638 rule before a re-spun 1.0.0
reaches any ring.
