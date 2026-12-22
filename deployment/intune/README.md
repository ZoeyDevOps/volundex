# Intune deployment pack for Volundex

Operational artefacts for the 20,000-endpoint rollout. The rationale, ring gates,
security evidence and risk register live in
[`docs/ENTERPRISE-DEPLOYMENT.md`](../../docs/ENTERPRISE-DEPLOYMENT.md) — this folder is
the copy/paste half.

| File | Purpose | Runs where |
|---|---|---|
| `Invoke-VolundexIntune.ps1` | Install/uninstall wrapper: transcript into the Intune log folder, verified post-condition, exit `0`/`1603` | Endpoint, System context |
| `New-VolundexIntunePackage.ps1` | Builds the `.intunewin` with the Win32 Content Prep Tool and prints the app fields | Build machine |
| `Get-VolundexDeviceReport.ps1` | Read-only JSON diagnostic bundle for a ticket | Endpoint, any user |
| `policy.example.json` | Machine policy example for `%ProgramFiles%\Volundex\policy.json` (same parser as settings; see `docs\POLICY.md`). Registry equivalent: `HKLM\SOFTWARE\Policies\Volundex` | Endpoint, deploy with the install |

The wrapper expects the payload folder to be flat:

```
volundex.exe  VolundexApp.exe  LICENSE  NOTICE
Install-Volundex.ps1  Uninstall-Volundex.ps1  Detect-Volundex.ps1
Invoke-VolundexIntune.ps1
```

`VolundexApp.exe` is the app launcher the All Users Start Menu shortcut runs (and the
Explorer menu's command); `New-VolundexIntunePackage.ps1` refuses a payload without it,
and `Install-Volundex.ps1` fails rather than leave a shortcut pointing at nothing.

`Install-Volundex.ps1`, `Uninstall-Volundex.ps1` and `Detect-Volundex.ps1` come from
`deployment\` unchanged; only the wrapper is new. `Detect-Volundex.ps1` reads the
ProductCode key first and falls back to the friendly `Uninstall\Volundex` key this route
writes, so it detects the MSI, the NSIS setup and this script route with one rule.

## Values to paste into the Intune app wizard

| Field | Value |
|---|---|
| App type | Windows app (Win32) |
| Install command | `powershell.exe -NoProfile -ExecutionPolicy Bypass -File "Invoke-VolundexIntune.ps1" -Action Install -NoPath` |
| Uninstall command | `powershell.exe -NoProfile -ExecutionPolicy Bypass -File "Invoke-VolundexIntune.ps1" -Action Uninstall` |
| Install behavior | System |
| Device restart behavior | No specific action |
| Return codes | `0` success · `3010` soft reboot (logged as anomaly) · `1603` failed · `1618` retry |
| OS architecture | x64 |
| Minimum OS | Windows 10 21H2 `10.0.19044` |
| Detection | Script rule from `docs\ENTERPRISE-DEPLOYMENT.md` §2 (DisplayVersion + SHA256) |

Build the package with:

```powershell
.\New-VolundexIntunePackage.ps1 -SourceDir C:\pkg\Volundex `
    -IntuneWinAppUtil C:\Tools\IntuneWinAppUtil.exe -OutDir C:\pkg\out
```

## Two things that are easy to get wrong

- **Set Install behavior to "Device", not "User".** Both packages are per-machine: the
  MSI is authored `InstallScope="perMachine"` (`ALLUSERS=1`, `ProgramFiles64Folder`,
  `InstallPrivileges="elevated"`) and the NSIS setup requests `requireAdministrator`.
  In User context the installer cannot write `C:\Program Files` or the HKLM uninstall
  key, so installation/detection fails (or needs elevation the user does not have).
  Use Device context with the wrapper above.
- **`-NoPath` is deliberate.** It keeps the machine `PATH` out of the change. Drop it only
  if you have approved a machine-wide environment change; the All Users Start Menu
  shortcut works either way.

## Ring assignment

| Ring | Group | Devices | Dwell |
|---|---|---|---|
| 0 | `GRP-Volundex-Ring0-IT` | 50 | 5 business days |
| 1 | `GRP-Volundex-Ring1-Early` | 500 | 10 business days |
| 2 | `GRP-Volundex-Ring2-Fleet` | 19,450 | 15 business days |

Pause by removing the Required assignment (stops new installs, leaves existing installs);
roll back with an Uninstall assignment on the same group. Nothing here reports to a Volundex
backend — success is Intune install status plus the wrapper's exit code.
