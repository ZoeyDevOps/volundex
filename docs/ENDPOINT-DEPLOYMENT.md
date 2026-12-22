# Volundex 1.0.0 — Endpoint deployment (Intune / SCCM / GPO)

**Audience:** workplace/endpoint engineering. Values below come from the built artefacts and
`installer/Product.wxs` / `installer/volundex.nsi`; commands are copy-paste. The `deployment\Release.ps1` run that built the current `dist/`, the status of elevated acceptance for those packages and the remaining open items are recorded in one place: [RELEASE-RUN.md](RELEASE-RUN.md) §0 (current) and §7 (history); transcript release-run.log. **Still UNVERIFIED:**
1.0.1 upgrade, Intune tenant
processing, WDAC/AppLocker/Defender outcome for the unsigned package, and the interactive wizard
click-through.

## 1. Packages and scope

Both packages are **per-machine, x64, and require elevation**; they install the same payload
and share one ProductCode (one detection rule covers both). Do **not** deploy both on one
machine: they share the ARP key.

| Artefact | Size | SHA-256 (2026-12-22 build) | Engine | Scope |
|---|---:|---|---|---|
| `dist/volundex-1.0.0.msi` | 3,104,768 B | `8d7e700102fd0db8aa8a98bce930b9dff89567f657f1f86ca9449cd26f6ba8ee` | Windows Installer (WiX 3.14.1.8722) | per-machine, elevated |
| `dist/volundex-setup-1.0.0.exe` | 2,237,868 B | `da6657403f166a5232882de984d7f1835641773716a1f66c7d521cf746ac926f` | NSIS 3.10 | per-machine, `requireAdministrator` |
| Payload `volundex.exe` inside both | 6,240,256 B (6.0 MiB) | `d07a07d5a244a60cdd2d4a6f95198f5558eef22c51090e2a2265639b7d745c5d` | static x64 C++20 | — |

- **Identity (MSI `Property` table, read via `dark.exe` unpack):** ProductCode
  `{7F37B45B-BE11-58D8-BC78-A21C1AE2E6F3}`, UpgradeCode
  `{F707E891-D18F-4C33-803E-E0BF16A31C2E}`, Version `1.0.0`, `ALLUSERS=1`,
  `REBOOT=ReallySuppress`. ProductCode is version-derived (UUIDv5): 1.0.1 is
  `{33EAA486-33B4-51E5-B4BB-61EECBF7D665}`; UpgradeCode never changes.
- **Identity (NSIS):** `InstallDir "$PROGRAMFILES64\Volundex"`, `RequestExecutionLevel admin`,
  manifest `requestedExecutionLevel level="requireAdministrator"`, ARP key is the **same**
  ProductCode GUID (passed as `APP_ARP_ID` at build).
- **Requirements:** Windows 10 1809/Server 2019 x64 or later (fleet baseline suggested 21H2
  `10.0.19044`); 32-bit Windows refused; ARM64 unsupported in 1.x. No runtime/VC++/WebView2.

> **Resolved (2026-12-16):** earlier revisions of `docs/ENTERPRISE-DEPLOYMENT.md` and
> `deployment/README.md` described the NSIS setup as per-user/`asInvoker`; both now document
> the built per-machine `requireAdministrator` package and the 2026-12-18 rebuilt artefacts.

## 2. Intune — Win32 app (NSIS setup)

Package `dist\volundex-setup-1.0.0.exe` with the Microsoft Win32 Content Prep Tool
(`IntuneWinAppUtil.exe -c <folder> -s volundex-setup-1.0.0.exe -o <out>`), then add a
**Windows app (Win32)**:

| Field | Value |
|---|---|
| Install command | `volundex-setup-1.0.0.exe /S /LOG="%TEMP%\volundex-setup.log"` |
| Uninstall command | `"C:\Program Files\Volundex\uninstall.exe" /S` |
| Install behavior | **System** |
| Device restart behavior | No specific action (nothing requests a reboot) |
| Return codes | `0` success · `3010` success/reboot (anomaly for this product) · `1603` failed · `1618` retry · `1602` user cancel (interactive only) |
| OS architecture | x64 |
| Minimum OS | Windows 10 21H2 (10.0.19044) |
| Detection | Script rule `deployment\Detect-Volundex.ps1` **or** registry rule below |

Silent opt-ins: `/ADD_PATH` (machine PATH; off by default), `/DESKTOP` (desktop shortcut; not
created by default). Custom directory: `/S /D=C:\Tools\Volundex` — `/D=` must be the **last**
argument, unquoted even for spaces (NSIS rule). `installer\README.md` notes the wizard option
defaults.

## 3. Intune — LOB MSI (preferred)

Add **Line-of-business app**, select `dist\volundex-1.0.0.msi`, then:

| Field | Value |
|---|---|
| Install command | `msiexec /i "volundex-1.0.0.msi" /qn /norestart REBOOT=ReallySuppress /l*v "%TEMP%\volundex-install.log"` |
| Uninstall command | `msiexec /x "{7F37B45B-BE11-58D8-BC78-A21C1AE2E6F3}" /qn /norestart` |
| Install behavior | **System** |
| Detection | MSI product code (Intune reads it from the package) and/or the registry rule below |

Optional: `INSTALLDIR=C:\Tools\Volundex` (public property) or `ADDLOCAL=PathFeature` (machine
PATH, off by default; the MSI Environment row writes `REG_SZ` and does not de-duplicate — see
`installer\README.md`). Repair/Change: `msiexec /fau {7F37B45B-BE11-58D8-BC78-A21C1AE2E6F3} /qn`.

## 4. Detection rules

**Preferred — ProductCode + DisplayVersion (works for MSI and NSIS):**

```
Path:  HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\{7F37B45B-BE11-58D8-BC78-A21C1AE2E6F3}
Value: DisplayVersion
Equals: 1.0.0
```

PowerShell equivalent (`deployment\Detect-Volundex.ps1` also checks `InstallLocation\volundex.exe`;
pass `-ProductCode`/`-Version` when the ProductCode changes on a version bump):

```powershell
$code = '{7F37B45B-BE11-58D8-BC78-A21C1AE2E6F3}'
$msi  = New-Object -ComObject WindowsInstaller.Installer
if ($msi.ProductState($code) -ne 5) { exit 1 }
$v = (Get-ItemProperty -LiteralPath "HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\$code" -ErrorAction Stop).DisplayVersion
if ($v -ne '1.0.0') { exit 1 }
exit 0
```

**File + version (fallback / belt-and-braces):**

```powershell
$exe = Join-Path ${env:ProgramW6432} 'Volundex\volundex.exe'
if (-not (Test-Path -LiteralPath $exe)) { exit 1 }
if ((Get-Item -LiteralPath $exe).VersionInfo.ProductVersion -ne '1.0.0') { exit 1 }
# optional integrity: compare Get-FileHash -Algorithm SHA256 to the approved payload hash
# (d07a07d5… for the 2026-12-22 release; previous 21:15 payload was 92776cfc…; re-pin after any rebuild)
exit 0
```

- Do **not** key on `HKLM\...\Uninstall\Volundex`: neither the MSI nor the NSIS setup writes that
  friendly key (only the script route `Install-Volundex.ps1` does). A rule on it reports good
  endpoints absent.
- `Detect-Volundex.ps1` requires `InstallLocation` to be populated. The MSI sets
  `ARPINSTALLLOCATION=[INSTALLDIR]` after `CostFinalize` (`SetARPINSTALLLOCATION` custom action,
  present in the unpacked package), but the **live value is UNVERIFIED**; the ProductCode +
  DisplayVersion registry rule does not depend on it.
- `InstallLocation` empty in an early build was a real detection defect; if a device shows
  installed but has no `InstallLocation`, use the registry rule and file check.

## 5. What is written where

| Item | Location | Notes |
|---|---|---|
| Program files | `%ProgramFiles%\Volundex\` (`volundex.exe`, `VolundexApp.exe`, `LICENSE`, `NOTICE`, `README.md`; NSIS also `uninstall.exe`) | ACLs: Administrators/SYSTEM write, users read/execute |
| ARP / Settings > Apps | `HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\{7F37B45B-BE11-58D8-BC78-A21C1AE2E6F3}` | DisplayName, DisplayVersion, Publisher, DisplayIcon, InstallLocation (MSI via SetProperty; verified live 35/35, 2026-12-16), UninstallString, QuietUninstallString, ModifyPath (MSI generated at install); NSIS sets NoModify=1/NoRepair=1 truthfully |
| Product key | `HKLM\SOFTWARE\TheVolundexAuthors\Volundex` | NSIS: `InstallDir`, `Version`; MSI: `PathEntry`/`StartMenu` markers |
| Start Menu (all users) | `%ProgramData%\Microsoft\Windows\Start Menu\Programs\Volundex\` — `Volundex` (`VolundexApp.exe`), `Volundex CLI` | MSI's shortcut component uses an HKCU keypath (`HKCU\Software\TheVolundexAuthors\Volundex\StartMenu=1`) for the installing user (Windows Installer ICE requirement) |
| Machine PATH | `HKLM\...\Session Manager\Environment\Path` | **Opt-in only**: MSI `ADDLOCAL=PathFeature`; NSIS checkbox/`/ADD_PATH`. Removed on uninstall. |
| Desktop shortcut | All-users desktop | NSIS opt-in only (`/DESKTOP` or checkbox); not authored in MSI |
| Per-user data | `%LOCALAPPDATA%\Volundex\` — `snapshots\*.volundex`, `history.tsv`, `settings.json`, `ui.json` (theme, language, layout, last path and searches of the app window), `scheduled-task.xml` | Not created by install; **not removed** by MSI/NSIS uninstall except NSIS opt-in "delete my snapshots"; `history.tsv` always remains. System-context scans write under `C:\Windows\System32\config\systemprofile\AppData\Local\Volundex\` |
| Installer logs | MSI `msiexec /l*v <path>`; NSIS `/LOG=<path>` or `%TEMP%\volundex-setup-<v>.log` | No product log file; `volundex doctor` is the runtime self-report |
| Event Log source | `HKLM\SYSTEM\CurrentControlSet\Services\EventLog\Application\Volundex` | **Not written by installers**; manual `volundex --register-source` (elevated) if the Event Log sink is wanted; not removed on uninstall |
| Policy | `HKLM\SOFTWARE\Policies\Volundex`, `%ProgramFiles%\Volundex\policy.json` | In the working tree and the 2026-12-22 dist payload (22 `policy/*` checks). Admin-managed. |
| Context menu | `HKCU\Software\Classes\Directory\shell\Volundex*` (per-user) or HKLM with `--machine` | Opt-in, not created by installers; remove with `volundex --unregister-context-menu [--machine]` |

No service, driver, shell extension, Run key, or scheduled task is installed. No REBOOT
required. **VERIFIED LIVE 35/35 on the 2026-12-16 packages:** the elevated `Installer-Battery3.ps1` checked the
HKLM ARP row after install (`ModifyPath` is `/I`, `InstallLocation` set, `NoModify`/`NoRepair`
absent) and repair restored the exact binary; run the ring-0 check below on your own device.

**Ring-0 verification (elevated):**

```
reg query "HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\{7F37B45B-BE11-58D8-BC78-A21C1AE2E6F3}" /v DisplayVersion
reg query "HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\{7F37B45B-BE11-58D8-BC78-A21C1AE2E6F3}" /v InstallLocation
reg query "HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\{7F37B45B-BE11-58D8-BC78-A21C1AE2E6F3}" /v ModifyPath
"C:\Program Files\Volundex\volundex.exe" --version
powershell -NoProfile -File Detect-Volundex.ps1
```

## 6. EDR / AV notes

- **Single static PE32+ x64 exe**, release payload 6,240,256 B (6.0 MiB), identical to
  `build-cli/volundex.exe` and packaged in both 2026-12-22 installers (previous 2026-12-14
  payload: 4,027,904 B / 3.84 MiB). No DLLs, no VC++ runtime, no .NET, no WebView2, no
  installer-time service/driver/shell extension.
- **Process chain of the app:** `explorer.exe` → `VolundexApp.exe` (ends within seconds) → `volundex.exe serve --app`
  (no window, 127.0.0.1 only) → `msedge.exe` or `chrome.exe` with `--app=http://127.0.0.1:<port>/`. `volundex.exe` ends
  about 5 seconds after its last window closes, or after 5 minutes without a sign of life if the browser crashed.
  Application control (WDAC, AppLocker) must allow both programs.
- **Imports** (release payload): `ADVAPI32`, `GDI32`, `KERNEL32`, `NETAPI32`, `ole32`,
  `SHELL32`, `USER32`, `VSSAPI`, `WINSPOOL`, `WS2_32` + 13 UCRT `api-ms-win-crt-*`. No
  `wininet`/`winhttp`/`urlmon`/`dnsapi`. `WS2_32` is the loopback listener; `NETAPI32` is
  `volundex shares [--remote HOST]`; `VSSAPI` maps existing shadow copies.
- **No network** by default: loopback listener only (`127.0.0.1`, OS-chosen port). No telemetry,
  no update check, no HTTP client. The only outbound-capable command is `shares --remote`
  (user-invoked SMB enumeration). Block `volundex.exe` internet egress as a belt-and-braces rule.
- **Elevation:** install runs elevated (SYSTEM under Intune). The product runs as a standard
  user for walker scans; `volundex scan --engine mft` (and `--vss`/refresh) needs an elevated
  shell. Do not run `serve` elevated unless MFT-through-API is intended.
- **Unsigned:** no Authenticode on `volundex.exe`, MSI, or setup. SmartScreen/Defender reputation
  is unknown on first contact; WDAC/AppLocker publisher rules cannot be used. Use a hash
  allowlist (payload `d07a07d5…` for the 2026-12-22 build; MSI `8d7e7001…`; setup `da665740…`; previous 2026-12-14 payload `92776cfc…`) or
  re-sign in your pipeline. Sign the setup **after** `makensis` and the MSI **after**
  `light.exe` (both rewrite the file), then re-pin hashes.
- **Installer specifics:** NSIS extracts `volundex-path.exe` to `%PLUGINSDIR\%TEMP%\nsXXXX.tmp`
  and runs it elevated only when the PATH option is chosen (F-09 accepted, same-user race).
  MSI custom action only sets `ARPINSTALLLOCATION`. Selftest/debug code uses predictable temp
  names (`volundex-selftest-dup`, `volundex-mft-debug.log`) — normal scans do not (F-07 open).
- **Testing notes:** unsigned first-seen binary may trigger Defender/SmartScreen; test on a
  ring-0 device with your ASR/AppLocker policy. `volundex selftest` is safe to run on an endpoint
  but creates/deletes temporary fixtures in `%TEMP%`; `volundex doctor` is read-only except a
  momentary `.volundex-write-probe` in `%LOCALAPPDATA%\Volundex`.

## 7. SCCM / GPO equivalents

- **SCCM Application:** MSI deployment type; install `msiexec /i volundex-1.0.0.msi /qn /norestart REBOOT=ReallySuppress`;
  uninstall `msiexec /x "{7F37B45B-…}" /qn /norestart`; detection = Windows Installer product
  code or the registry DisplayVersion rule above. For the NSIS exe, use an Application with a
  script deployment type (`/S`); detection = ProductCode/DisplayVersion. Run as **System**.
- **Group Policy settings:** import `deployment\policy\Volundex.admx`; see `docs\POLICY.md`.
- **GPO software installation (MSI only):** assign the MSI to computers; MSI/GPO installs
  per-machine synchronously; `REBOOT=ReallySuppress` is baked in. Detection via the MSI product
  code. GPO cannot deploy the NSIS exe directly (wrap it as a startup/scheduled script if
  required, but Intune/SCCM is the supported route).
- **Script route (alternative):** `deployment\Install-Volundex.ps1` / `Uninstall-Volundex.ps1` /
  `Detect-Volundex.ps1` write ARP under `Uninstall\Volundex` (different key). Use its own detection
  rule; do not mix MSI and script routes in one ring.

## 8. Upgrade, rollback and uninstall

**Upgrade (MSI):** `MajorUpgrade Schedule="afterInstallValidate" AllowSameVersionUpgrades="yes"`
on the fixed UpgradeCode. Deploy 1.0.1 (new ProductCode, same UpgradeCode) as an update; the
old product is removed in place; downgrades are blocked (`LaunchCondition`). **NSIS:** run the
new setup over the same directory. **Script/PS1:** re-run the installer; no downgrade guard.
**User data:** `%LOCALAPPDATA%\Volundex\history.tsv` and `snapshots\*.volundex` are outside the
install dir and untouched by install/upgrade/uninstall (MSI; NSIS keeps them unless the opt-in
delete is ticked). Snapshots carry a format version: current source and the 2026-12-22 payload
both read v3-v6 (as did the previous 21:15 payload). **UNVERIFIED:** the 1.0.1 MajorUpgrade
path (scratch candidate available).

**Rollback:**
1. `msiexec /x "{7F37B45B-BE11-58D8-BC78-A21C1AE2E6F3}" /qn /norestart` (or NSIS
   `"C:\Program Files\Volundex\uninstall.exe" /S`).
2. Install the previous approved package. MSI downgrades are blocked, so remove first.
3. If PATH was enabled, confirm the install dir is gone from
   `HKLM\...\Session Manager\Environment\Path`; re-add only if the uninstall was interrupted.
4. Snapshots/history survive by design; purge per policy if required (see SECOPS).

**Uninstall:** removes Program Files, ARP row, all-users Start Menu shortcuts, and any PATH
entry the package added. It does **not** remove `%LOCALAPPDATA%\Volundex` data (NSIS offers an
opt-in snapshot delete; `history.tsv` always remains), the Event Log source if registered, or
the policy files. Use `--unregister-context-menu` if the opt-in menu was registered.

## 9. Evidence

| Claim | Command | Observed |
|---|---|---|
| MSI identity/scope | `dark.exe -x <dir> dist/volundex-1.0.0.msi` + unpacked `.wxs` | Product `{7F37B45B-…}`, UpgradeCode `{F707E891-…}`, Version 1.0.0, `ALLUSERS=1`, `REBOOT=ReallySuppress`, no ARPNOMODIFY/ARPSYSTEMCOMPONENT/ARPNOREPAIR, `Environment … System="yes"`, `SetARPINSTALLLOCATION` |
| MSI payload | `sha256sum <extracted>/File/VolundexExe build2/volundex.exe` | both `d07a07d5a244a60cdd2d4a6f95198f5558eef22c51090e2a2265639b7d745c5d` |
| NSIS manifest/scope | `llvm-strings -a dist/volundex-setup-1.0.0.exe \| grep requestedExecutionLevel`; `grep -n 'InstallDir\|RequestExecutionLevel' installer/volundex.nsi` | `requireAdministrator`; `%PROGRAMFILES64%\Volundex`; `RequestExecutionLevel admin` |
| NSIS payload/helper | `7z x dist/volundex-setup-1.0.0.exe` → sha256 | `volundex.exe` == build2 hash; `$PLUGINSDIR/volundex-path.exe` == `installer/bin/volundex-path.exe` (`407f7071…`) |
| SBOM | `python3 tools/sbom.py --verify` | ten verified files, exit 0; `dist/` has exactly MSI, setup, SBOM; repo `sbom/volundex.cdx.json` also verifies |
| MSI unpack table checks | `grep -n 'ARPNOMODIFY\|ARPSYSTEMCOMPONENT\|ARPNOREPAIR' <unpacked>.wxs` | no output |
| version resource | `./build2/volundex.exe --version`; `(Get-Item …).VersionInfo.ProductVersion` | `Volundex 1.0.0` (ProductVersion 1.0.0) |
| Detection script | `deployment/Detect-Volundex.ps1` source | checks both registry views for the ProductCode, then the friendly Volundex key if absent. Requires DisplayVersion and a real `InstallLocation\volundex.exe` file |
| Install/uninstall runtime | `deployment\Installer-Battery3.ps1` elevated | **Previous run 26** (MSI install/repair/reinstall/uninstall, PATH invariance, INSTALLDIR override, NSIS silent round trip); current status in [RELEASE-RUN.md](RELEASE-RUN.md) section 0 |
| Hash list | `sha256sum dist/volundex-1.0.0.msi dist/volundex-setup-1.0.0.exe build2/volundex.exe` | values in §1 |

**Still UNVERIFIED:** 1.0.1 MajorUpgrade; Intune tenant processing; WDAC/AppLocker/Defender outcome for
the unsigned package; interactive wizard click-through. Elevated silent MSI/NSIS install,
repair, reinstall, uninstall, PATH invariance and INSTALLDIR override are verified live
([RELEASE-RUN.md](RELEASE-RUN.md) §7).
