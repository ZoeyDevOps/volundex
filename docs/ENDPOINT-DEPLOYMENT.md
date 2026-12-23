# Endpoint tools: Intune, Configuration Manager and Group Policy

Copy-and-paste recipes for the endpoint team. For the plan around it (rings, updates, going back) see the
[company rollout](ENTERPRISE-DEPLOYMENT.md).

**Tested:** silent installing, repairing, updating and removing, on real computers; see the [test report](RELEASE-RUN.md).
**Not tested by us yet:** an Intune tenant, and how WDAC, AppLocker and Defender judge the unsigned packages. Start with a test device.

## 1. Packages and scope

Both packages are **per-machine, x64, and require elevation**; they install the same payload
and share one ProductCode (one detection rule covers both). Do **not** deploy both on one
machine: they share the ARP key.

| File | Made with | Scope |
|---|---|---|
| `volundex-1.1.0.msi` | WiX 3.14.1.8722 (Windows Installer) | per-machine, elevated |
| `volundex-setup-1.1.0.exe` | NSIS 3.10 | per-machine, `requireAdministrator` |

Sizes and hashes are in the [test report](RELEASE-RUN.md) and in the `SHA256SUMS` of every release.

- **Identity (MSI `Property` table, read via `dark.exe` unpack):** ProductCode
  `{A1D5ADE1-74E5-554F-86BB-EAC2276A4B11}`, UpgradeCode
  `{F707E891-D18F-4C33-803E-E0BF16A31C2E}`, Version `1.1.0`, `ALLUSERS=1`,
  `REBOOT=ReallySuppress`. ProductCode is version-derived (UUIDv5): 1.0.1 is
  `{33EAA486-33B4-51E5-B4BB-61EECBF7D665}`; UpgradeCode never changes.
- **Identity (NSIS):** `InstallDir "$PROGRAMFILES64\Volundex"`, `RequestExecutionLevel admin`,
  manifest `requestedExecutionLevel level="requireAdministrator"`, ARP key is the **same**
  ProductCode GUID (passed as `APP_ARP_ID` at build).
- **Requirements:** Windows 10 1809/Server 2019 x64 or later (fleet baseline suggested 21H2
  `10.0.19044`); 32-bit Windows refused; ARM64 unsupported in 1.x. No runtime/VC++/WebView2.

## 2. Intune — Win32 app (NSIS setup)

Package `dist\volundex-setup-1.1.0.exe` with the Microsoft Win32 Content Prep Tool
(`IntuneWinAppUtil.exe -c <folder> -s volundex-setup-1.1.0.exe -o <out>`), then add a
**Windows app (Win32)**:

| Field | Value |
|---|---|
| Install command | `volundex-setup-1.1.0.exe /S /LOG="%TEMP%\volundex-setup.log"` |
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

Add **Line-of-business app**, select `dist\volundex-1.1.0.msi`, then:

| Field | Value |
|---|---|
| Install command | `msiexec /i "volundex-1.1.0.msi" /qn /norestart REBOOT=ReallySuppress /l*v "%TEMP%\volundex-install.log"` |
| Uninstall command | `msiexec /x "{A1D5ADE1-74E5-554F-86BB-EAC2276A4B11}" /qn /norestart` |
| Install behavior | **System** |
| Detection | MSI product code (Intune reads it from the package) and/or the registry rule below |

Optional: `INSTALLDIR=C:\Tools\Volundex` (public property) or `ADDLOCAL=PathFeature` (machine
PATH, off by default; the MSI Environment row writes `REG_SZ` and does not de-duplicate — see
`installer\README.md`). Repair/Change: `msiexec /fau {A1D5ADE1-74E5-554F-86BB-EAC2276A4B11} /qn`.

## 4. Detection rules

**Preferred — ProductCode + DisplayVersion (works for MSI and NSIS):**

```
Path:  HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\{A1D5ADE1-74E5-554F-86BB-EAC2276A4B11}
Value: DisplayVersion
Equals: 1.1.0
```

PowerShell equivalent (`deployment\Detect-Volundex.ps1` also checks `InstallLocation\volundex.exe`;
pass `-ProductCode`/`-Version` when the ProductCode changes on a version bump):

```powershell
$code = '{A1D5ADE1-74E5-554F-86BB-EAC2276A4B11}'
$msi  = New-Object -ComObject WindowsInstaller.Installer
if ($msi.ProductState($code) -ne 5) { exit 1 }
$v = (Get-ItemProperty -LiteralPath "HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\$code" -ErrorAction Stop).DisplayVersion
if ($v -ne '1.1.0') { exit 1 }
exit 0
```

**File + version (fallback / belt-and-braces):**

```powershell
$exe = Join-Path ${env:ProgramW6432} 'Volundex\volundex.exe'
if (-not (Test-Path -LiteralPath $exe)) { exit 1 }
if ((Get-Item -LiteralPath $exe).VersionInfo.ProductVersion -ne '1.1.0') { exit 1 }
# optional integrity: compare Get-FileHash -Algorithm SHA256 to the approved payload hash
exit 0
```

- Do **not** key on `HKLM\...\Uninstall\Volundex`: neither the MSI nor the NSIS setup writes that
  friendly key (only the script route `Install-Volundex.ps1` does). A rule on it reports good
  endpoints absent.
- `Detect-Volundex.ps1` requires `InstallLocation` to be populated. The MSI sets
  `ARPINSTALLLOCATION=[INSTALLDIR]` for that. The registry rule on ProductCode and DisplayVersion does not depend on it.

## 5. What is written where

| Item | Location | Notes |
|---|---|---|
| Program files | `%ProgramFiles%\Volundex\` (`volundex.exe`, `VolundexApp.exe`, `LICENSE`, `NOTICE`, `README.md`; NSIS also `uninstall.exe`) | ACLs: Administrators/SYSTEM write, users read/execute |
| ARP / Settings > Apps | `HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\{A1D5ADE1-74E5-554F-86BB-EAC2276A4B11}` | DisplayName, DisplayVersion, Publisher, DisplayIcon, InstallLocation, UninstallString, QuietUninstallString, ModifyPath (MSI generated at install); NSIS sets NoModify=1/NoRepair=1 truthfully |
| Product key | `HKLM\SOFTWARE\TheVolundexAuthors\Volundex` | NSIS: `InstallDir`, `Version`; MSI: `PathEntry`/`StartMenu` markers |
| Start Menu (all users) | `%ProgramData%\Microsoft\Windows\Start Menu\Programs\Volundex\` — `Volundex` (`VolundexApp.exe`), `Volundex CLI` | MSI's shortcut component uses an HKCU keypath (`HKCU\Software\TheVolundexAuthors\Volundex\StartMenu=1`) for the installing user (Windows Installer ICE requirement) |
| Machine PATH | `HKLM\...\Session Manager\Environment\Path` | **Opt-in only**: MSI `ADDLOCAL=PathFeature`; NSIS checkbox/`/ADD_PATH`. Removed on uninstall. |
| Desktop shortcut | All-users desktop | NSIS opt-in only (`/DESKTOP` or checkbox); not authored in MSI |
| Per-user data | `%LOCALAPPDATA%\Volundex\` — `snapshots\*.volundex`, `history.tsv`, `settings.json`, `ui.json` (theme, language, layout, last path and searches of the app window), `scheduled-task.xml` | Not created by install; **not removed** by MSI/NSIS uninstall except NSIS opt-in "delete my snapshots"; `history.tsv` always remains. System-context scans write under `C:\Windows\System32\config\systemprofile\AppData\Local\Volundex\` |
| Installer logs | MSI `msiexec /l*v <path>`; NSIS `/LOG=<path>` or `%TEMP%\volundex-setup-<v>.log` | No product log file; `volundex doctor` is the runtime self-report |
| Event Log source | `HKLM\SYSTEM\CurrentControlSet\Services\EventLog\Application\Volundex` | **Not written by installers**; manual `volundex --register-source` (elevated) if the Event Log sink is wanted; not removed on uninstall |
| Policy | `HKLM\SOFTWARE\Policies\Volundex`, `%ProgramFiles%\Volundex\policy.json` | Managed by the administrator; see [POLICY.md](POLICY.md) |
| Context menu | `HKCU\Software\Classes\Directory\shell\Volundex*` (per-user) or HKLM with `--machine` | Opt-in, not created by installers; remove with `volundex --unregister-context-menu [--machine]` |

No service, driver, shell extension, Run key, or scheduled task is installed. No REBOOT
required. `deployment\Installer-Battery3.ps1` checks the uninstall entry and that a repair restores the exact files.

**Ring-0 verification (elevated):**

```
reg query "HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\{A1D5ADE1-74E5-554F-86BB-EAC2276A4B11}" /v DisplayVersion
reg query "HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\{A1D5ADE1-74E5-554F-86BB-EAC2276A4B11}" /v InstallLocation
reg query "HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\{A1D5ADE1-74E5-554F-86BB-EAC2276A4B11}" /v ModifyPath
"C:\Program Files\Volundex\volundex.exe" --version
powershell -NoProfile -File Detect-Volundex.ps1
```

## 6. EDR / AV notes

- **One static x64 program** of about 6 MB. No DLLs of its own, no VC++ runtime, no .NET, no WebView2, no
  installer-time service/driver/shell extension.
- **Process chain of the app:** `explorer.exe` → `VolundexApp.exe` (ends within seconds) → `volundex.exe serve --app`
  (no window, 127.0.0.1 only) → `msedge.exe` or `chrome.exe` with `--app=http://127.0.0.1:<port>/`. `volundex.exe` ends
  about 5 seconds after its last window closes, or after 5 minutes without a sign of life if the browser crashed.
  Application control (WDAC, AppLocker) must allow both programs.
- **Imports** (release payload): `ADVAPI32`, `GDI32`, `KERNEL32`, `NETAPI32`, `ole32`,
  `PROPSYS`, `SHELL32`, `USER32`, `VERSION`, `VSSAPI`, `WINSPOOL`, `WS2_32` + 13 UCRT `api-ms-win-crt-*`. No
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
  allowlist with the hashes from `SHA256SUMS`, or
  re-sign in your pipeline. Sign the setup **after** `makensis` and the MSI **after**
  `light.exe` (both rewrite the file), then re-pin hashes.
- **Installer specifics:** NSIS extracts `volundex-path.exe` to `%PLUGINSDIR\%TEMP%\nsXXXX.tmp`
  and runs it elevated only when the PATH option is chosen.
  MSI custom action only sets `ARPINSTALLLOCATION`. Selftest/debug code uses predictable temp
  names (`volundex-selftest-dup`, `volundex-mft-debug.log`) — normal scans do not.
- **Testing notes:** unsigned first-seen binary may trigger Defender/SmartScreen; test on a
  ring-0 device with your ASR/AppLocker policy. `volundex selftest` is safe to run on an endpoint
  but creates/deletes temporary fixtures in `%TEMP%`; `volundex doctor` is read-only except a
  momentary `.volundex-write-probe` in `%LOCALAPPDATA%\Volundex`.

## 7. SCCM / GPO equivalents

- **SCCM Application:** MSI deployment type; install `msiexec /i volundex-1.1.0.msi /qn /norestart REBOOT=ReallySuppress`;
  uninstall `msiexec /x "{A1D5ADE1-…}" /qn /norestart`; detection = Windows Installer product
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
on the fixed UpgradeCode. An MSI update needs a new ProductCode and the same UpgradeCode.
The 1.0.1 fixture is for testing only. The package defines a downgrade condition. **NSIS:** run the
new setup over the same directory. **Script/PS1:** re-run the installer; no downgrade guard.
**User data:** `%LOCALAPPDATA%\Volundex\history.tsv` and `snapshots\*.volundex` are outside the
install dir and untouched by install/upgrade/uninstall (MSI; NSIS keeps them unless the opt-in
delete is ticked). Snapshots carry a format version; 1.0 reads versions 3 to 6.

**Rollback:**
1. `msiexec /x "{A1D5ADE1-74E5-554F-86BB-EAC2276A4B11}" /qn /norestart` (or NSIS
   `"C:\Program Files\Volundex\uninstall.exe" /S`).
2. Install the previous approved package. MSI downgrades are blocked, so remove first.
3. If PATH was enabled, confirm the install dir is gone from
   `HKLM\...\Session Manager\Environment\Path`; re-add only if the uninstall was interrupted.
4. Snapshots/history survive by design; purge per policy if required (see SECOPS).

**Uninstall:** removes Program Files, ARP row, all-users Start Menu shortcuts, and any PATH
entry the package added. It does **not** remove `%LOCALAPPDATA%\Volundex` data (NSIS offers an
opt-in snapshot delete; `history.tsv` always remains), the Event Log source if registered, or
the policy files. Use `--unregister-context-menu` if the opt-in menu was registered.

## 9. Check the packages yourself

| What | Command | You should see |
|---|---|---|
| Both packages, inside and out | `deployment\Test-Both-Installers.ps1` | Every line `PASS`. The test installs nothing |
| Install, repair, remove | `deployment\Installer-Battery3.ps1`, as administrator on a test computer | `RESULT 39 passed, 0 failed` |
| Updating from 1.0.0 | `deployment\Elevated-Update.ps1 -Previous <folder>`, as administrator on a test computer without Volundex | Every line `PASS` |
| Deleting | `deployment\Elevated-Delete.ps1`, as administrator on a test computer; it works on a virtual disk of its own | Every line `PASS` |
| Parts list | `python tools/sbom.py --verify` | Every file matches |
| Detection | `deployment\Detect-Volundex.ps1` after installing | Exit code 0 and one line with the version |
