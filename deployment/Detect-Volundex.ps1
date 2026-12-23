# Intune / SCCM / GPO detection script for Volundex.
# Exit 0 + a version line = installed. Exit 1 = not installed.
#
# There are two ARP key shapes and this script reads BOTH, in this order:
#
#   1. the product's ProductCode key plus its DisplayVersion - the contract the
#      MSI and the NSIS setup honour:
#
#   HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\
#     {A1D5ADE1-74E5-554F-86BB-EAC2276A4B11}
#       DisplayVersion = 1.1.0
#       InstallLocation\..\volundex.exe must exist
#
#      The MSI (x64 package, ALLUSERS=1) writes that key under its ProductCode,
#      and the per-machine NSIS setup (installer\volundex.nsi, APP_ARP_ID) writes
#      the same GUID key, so ONE detection rule covers both packages.
#
#   2. the friendly key the script route (deployment\Install-Volundex.ps1)
#      writes instead - that installer never writes the ProductCode key:
#
#   HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\Volundex
#     DisplayVersion = 1.1.0
#     InstallLocation = C:\Program Files\Volundex
#
#      It is read only when the ProductCode key is absent (a fallback), and the
#      same DisplayVersion + InstallLocation\volundex.exe checks apply. So the
#      MSI, the NSIS setup and the script route are all detected by this script.
#
# DO NOT build a manual registry rule on the friendly name "Uninstall\Volundex":
# no MSI or NSIS install writes one (their native row is the ProductCode key), so
# a rule that names only that key reports "not installed" on a good MSI endpoint.
# The script can afford the fallback because it checks both locations; a
# single-location registry rule cannot. The equivalent manual rule is the
# ProductCode one below; for the script route use the script or an HKLM
# DisplayVersion check on Uninstall\Volundex.
#
# A manual registry-based Intune rule is equivalent:
#   Path:   HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\
#           {A1D5ADE1-74E5-554F-86BB-EAC2276A4B11}
#   Value:  DisplayVersion
#   Equals: 1.1.0
#
# The ProductCode is version-derived (uuid5(dns, "dendro.permachine.x64:<v>"),
# see installer\Product.wxs); ship 1.0.1 and BOTH this script's defaults and the
# Intune rule's values must change with it. installer\build-installers.ps1
# derives and prints the code for every build.
#
# Usage:  Detect-Volundex.ps1                              (defaults below)
#         Detect-Volundex.ps1 -ProductCode {33EAA486-...} -Version 1.0.1
param(
    [string]$ProductCode = '{A1D5ADE1-74E5-554F-86BB-EAC2276A4B11}',
    [string]$Version = '1.1.0'
)
$ErrorActionPreference = 'SilentlyContinue'

if ($ProductCode -notmatch '^\{[0-9A-Fa-f-]{36}\}$') {
    Write-Output "Detect-Volundex: ProductCode '$ProductCode' is not a GUID."
    exit 1
}

# The product is an x64 package registered in the 64-bit registry view. Read
# that view explicitly so a 32-bit PowerShell (SCCM 32-bit client agent) still
# sees the same key.
$uninstallKeyPath = "SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\$ProductCode"
$entry = $null
foreach ($view in [Microsoft.Win32.RegistryView]::Registry64, [Microsoft.Win32.RegistryView]::Registry32) {
    $base = [Microsoft.Win32.RegistryKey]::OpenBaseKey([Microsoft.Win32.RegistryHive]::LocalMachine, $view)
    try {
        $key = $base.OpenSubKey($uninstallKeyPath, $false)
        if ($key) {
            $entry = [ordered]@{}
            foreach ($name in $key.GetValueNames()) { $entry[$name] = $key.GetValue($name) }
            $key.Close()
            break
        }
    } finally {
        if ($base) { $base.Dispose() }
    }
}

if (-not $entry) {
    # Fallback: the script route (Install-Volundex.ps1) registers a friendly key
    # instead of the ProductCode key. Same two views and the same checks as
    # above, so a 32-bit SCCM agent still reads the 64-bit registry.
    $friendlyKeyPath = 'SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\Volundex'
    foreach ($view in [Microsoft.Win32.RegistryView]::Registry64, [Microsoft.Win32.RegistryView]::Registry32) {
        $base = [Microsoft.Win32.RegistryKey]::OpenBaseKey([Microsoft.Win32.RegistryHive]::LocalMachine, $view)
        try {
            $key = $base.OpenSubKey($friendlyKeyPath, $false)
            if ($key) {
                $entry = [ordered]@{}
                foreach ($name in $key.GetValueNames()) { $entry[$name] = $key.GetValue($name) }
                $key.Close()
                break
            }
        } finally {
            if ($base) { $base.Dispose() }
        }
    }
}

if (-not $entry) { exit 1 }

# DisplayVersion must match: ARP alone proves presence, the version proves
# the detection rule belongs to the deployed build.
$displayVersion = $entry['DisplayVersion']
if (-not $displayVersion) { exit 1 }
if ("$displayVersion" -ne $Version) {
    Write-Output "Detect-Volundex: found Volundex $displayVersion, detection rule expects $Version."
    exit 1
}

# File check on top: a manually copied exe without registration is correctly
# reported absent, and a stale registration pointing nowhere is too.
$installLocation = $entry['InstallLocation']
if (-not $installLocation) { exit 1 }
$exe = Join-Path $installLocation 'volundex.exe'
if (-not (Test-Path -LiteralPath $exe -PathType Leaf)) { exit 1 }

Write-Output "Volundex $displayVersion at $exe"
exit 0
