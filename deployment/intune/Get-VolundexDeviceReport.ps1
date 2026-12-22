<#
.SYNOPSIS
    Read-only diagnostic report for a Volundex endpoint.

.DESCRIPTION
    Collects the facts an L2/L3 engineer needs to triage a Volundex deployment or
    runtime problem, into one JSON file. Reads only: no service start, no scan,
    no registry writes, no configuration change.

    Attach the JSON (and the output of `volundex.exe doctor`) to the ticket. This
    captures local state on demand, including installed files when a signature or
    hash lookup fails. "Unavailable" is not a trusted signature. A missing hash
    is reported as null. Review paths and user information before sharing.

.PARAMETER OutFile
    Where to write the JSON. Defaults to %TEMP%\volundex-report-<UTC>.json.

.PARAMETER EventDays
    How many days of AppLocker and Defender events to include (default 7).

.EXAMPLE
    powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\Get-VolundexDeviceReport.ps1
#>
[CmdletBinding()]
param(
    [string]$OutFile,
    [int]$EventDays = 7
)

$ErrorActionPreference = 'SilentlyContinue'

if (-not $OutFile) {
    $OutFile = Join-Path $env:TEMP ("volundex-report-{0}.json" -f (Get-Date).ToUniversalTime().ToString('yyyyMMddTHHmmssZ'))
}

$programFiles = if ($env:ProgramW6432) { $env:ProgramW6432 } else { $env:ProgramFiles }

$id = [Security.Principal.WindowsIdentity]::GetCurrent()
$principal = New-Object Security.Principal.WindowsPrincipal($id)
$elevated = $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)

$report = [ordered]@{
    generated_utc = (Get-Date).ToUniversalTime().ToString('o')
    host          = [ordered]@{
        name          = $env:COMPUTERNAME
        user          = "$env:USERDOMAIN\$env:USERNAME"
        elevated      = $elevated
        powershell    = $PSVersionTable.PSVersion.ToString()
        os            = (Get-CimInstance Win32_OperatingSystem | Select-Object Caption, Version, BuildNumber, OSArchitecture)
    }
    install       = [ordered]@{}
    registry      = [ordered]@{}
    runtime       = [ordered]@{}
    data          = [ordered]@{}
    scheduled     = @()
    events        = [ordered]@{}
    intune_logs   = @()
    doctor        = $null
}

# ------------------------------------------------------------------ install
$candidates = @(
    (Join-Path $programFiles 'Volundex'),
    (Join-Path $env:LOCALAPPDATA 'Programs\Volundex')
)
$found = @()
foreach ($dir in $candidates) {
    $exe = Join-Path $dir 'volundex.exe'
    if (Test-Path -LiteralPath $exe -PathType Leaf) {
        $item = Get-Item -LiteralPath $exe -Force
        if ($null -eq $item) { continue }

        # Keep inventory and trust separate. A failed provider can return no
        # object even though the file exists. Never reuse the previous result.
        $sig = $null
        $digest = $null
        try { $sig = Get-AuthenticodeSignature -LiteralPath $exe -ErrorAction Stop }
        catch { Write-Verbose "Could not read the signature of $exe" }
        try { $digest = (Get-FileHash -LiteralPath $exe -Algorithm SHA256 -ErrorAction Stop).Hash }
        catch { Write-Verbose "Could not hash $exe" }
        $found += [ordered]@{
            path           = $exe
            bytes          = $item.Length
            file_version   = $item.VersionInfo.FileVersion        # from the VERSIONINFO resource CMake generates
            product_version = $item.VersionInfo.ProductVersion
            sha256         = $digest
            signature      = if ($null -ne $sig.Status) { $sig.Status.ToString() } else { 'Unavailable' }
            signer         = if ($sig.SignerCertificate) { $sig.SignerCertificate.Subject } else { $null }
            last_write_utc = $item.LastWriteTimeUtc.ToString('o')
        }
    }
}
$report.install['executables'] = $found
$report.install['machine_path_has_volundex'] = $null
$rawPath = [Microsoft.Win32.Registry]::LocalMachine.OpenSubKey('SYSTEM\CurrentControlSet\Control\Session Manager\Environment')
if ($rawPath) {
    $machinePath = [string]$rawPath.GetValue('Path', '', [Microsoft.Win32.RegistryValueOptions]::DoNotExpandEnvironmentNames)
    $report.install['machine_path_has_volundex'] = ($machinePath -split ';' | Where-Object { $_ -like '*\Volundex' }).Count -gt 0
    $rawPath.Close()
}

# ----------------------------------------------------------------- registry
# The ARP row has more than one possible home and the report shows whichever is
# really there: the MSI and the NSIS setup register under the ProductCode key,
# the script route (deployment\Install-Volundex.ps1) under the friendly
# "Volundex" key, and the per-user route (scripts\install.ps1) under HKCU.
# Reading only the friendly HKLM key made every MSI install report
# registry.hklm = {}; an L2/L3 ticket for the estate route lost the ARP identity.
function Get-ArpRow {
    # 64-bit view first, then 32-bit: the packages are x64, but the tool reading
    # this report need not be. Returns all values of the key, or $null.
    param([Microsoft.Win32.RegistryHive]$Hive, [string]$SubKey)
    foreach ($view in [Microsoft.Win32.RegistryView]::Registry64, [Microsoft.Win32.RegistryView]::Registry32) {
        $base = [Microsoft.Win32.RegistryKey]::OpenBaseKey($Hive, $view)
        try {
            $key = $base.OpenSubKey($SubKey, $false)
            if ($key) {
                $row = [ordered]@{}
                foreach ($name in $key.GetValueNames()) { $row[$name] = $key.GetValue($name) }
                $key.Close()
                return ,$row
            }
        } finally {
            if ($base) { $base.Dispose() }
        }
    }
    return $null
}

function Get-ArpBlock {
    # One report block for a set of candidate keys. The flat fields a consumer
    # already reads (DisplayName, DisplayVersion, Publisher, InstallLocation,
    # UninstallString, ...) are lifted from the first key that exists; `key`
    # names it ($null when none exists) and `keys` keeps every candidate with
    # all of its values, so no key that holds data is hidden.
    param([System.Collections.Specialized.OrderedDictionary]$Candidates)
    $rows = [ordered]@{}
    foreach ($label in $Candidates.Keys) {
        $rows[$label] = Get-ArpRow -Hive $Candidates[$label][0] -SubKey $Candidates[$label][1]
    }
    $primary = $null
    foreach ($label in $rows.Keys) {
        if ($null -ne $rows[$label]) { $primary = $label; break }
    }
    $block = [ordered]@{}
    if ($primary) {
        foreach ($f in 'DisplayName', 'DisplayVersion', 'Publisher', 'InstallLocation', 'UninstallString', 'ModifyPath', 'WindowsInstaller', 'NoModify', 'NoRepair') {
            if ($rows[$primary].Contains($f)) { $block[$f] = $rows[$primary][$f] }
        }
    }
    $block['key']  = $primary
    $block['keys'] = $rows
    return ,$block
}

$report.registry['hklm'] = Get-ArpBlock ([ordered]@{
    'HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\{7F37B45B-BE11-58D8-BC78-A21C1AE2E6F3}' = @([Microsoft.Win32.RegistryHive]::LocalMachine, 'SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\{7F37B45B-BE11-58D8-BC78-A21C1AE2E6F3}')
    'HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\Volundex'                              = @([Microsoft.Win32.RegistryHive]::LocalMachine, 'SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\Volundex')
})
$report.registry['hkcu_current_user'] = Get-ArpBlock ([ordered]@{
    'HKCU\Software\Microsoft\Windows\CurrentVersion\Uninstall\Volundex'                              = @([Microsoft.Win32.RegistryHive]::CurrentUser, 'Software\Microsoft\Windows\CurrentVersion\Uninstall\Volundex')
    'HKCU\Software\Microsoft\Windows\CurrentVersion\Uninstall\{7F37B45B-BE11-58D8-BC78-A21C1AE2E6F3}' = @([Microsoft.Win32.RegistryHive]::CurrentUser, 'Software\Microsoft\Windows\CurrentVersion\Uninstall\{7F37B45B-BE11-58D8-BC78-A21C1AE2E6F3}')
})

# ------------------------------------------------------------------ runtime
$procs = @(Get-Process volundex)
$report.runtime['process_count'] = $procs.Count
$report.runtime['processes'] = $procs | Select-Object Id, StartTime, @{n = 'WorkingSetMB'; e = { [math]::Round($_.WorkingSet64 / 1MB, 1) } }, CPU
$sockets = @()
foreach ($p in $procs) {
    $sockets += Get-NetTCPConnection -OwningProcess $p.Id |
        Select-Object State, LocalAddress, LocalPort, RemoteAddress, RemotePort
}
$report.runtime['sockets'] = $sockets
$report.runtime['services'] = @(Get-Service *volundex* | Select-Object Name, Status)
$report.runtime['scheduled'] = @(Get-ScheduledTask *volundex* | Select-Object TaskName, TaskPath, State)

# --------------------------------------------------------------------- data
$dataDirs = @(
    (Join-Path $env:LOCALAPPDATA 'Volundex'),
    (Join-Path $env:ProgramData 'Volundex'),
    'C:\Windows\System32\config\systemprofile\AppData\Local\Volundex'
)
$data = @()
foreach ($d in $dataDirs) {
    if (-not (Test-Path -LiteralPath $d)) { continue }
    $history = Join-Path $d 'history.tsv'
    $snapDir = Join-Path $d 'snapshots'
    $snaps = @(Get-ChildItem -LiteralPath $snapDir -Filter *.volundex -File)
    $data += [ordered]@{
        path               = $d
        history_lines      = if (Test-Path -LiteralPath $history) { @(Get-Content -LiteralPath $history).Count } else { 0 }
        history_bytes      = if (Test-Path -LiteralPath $history) { (Get-Item -LiteralPath $history).Length } else { 0 }
        # [string] strips Get-Content's PSPath/PSDrive note properties, which would
        # otherwise serialize a whole provider object graph into the JSON.
        history_last_lines = if (Test-Path -LiteralPath $history) { @(Get-Content -LiteralPath $history -Tail 5 | ForEach-Object { [string]$_ }) } else { @() }
        snapshots          = $snaps.Count
        snapshot_bytes     = if ($snaps.Count) { ($snaps | Measure-Object Length -Sum).Sum } else { 0 }
    }
}
$report.data['directories'] = $data

# ------------------------------------------------------------------- events
$since = (Get-Date).AddDays(-1 * $EventDays)
function Get-EventSlice {
    param([string]$LogName, [int[]]$Id)
    try {
        # Only events that name volundex: an unfiltered AppLocker/Defender slice is
        # megabytes of unrelated executables and buries the signal in a ticket.
        Get-WinEvent -FilterHashtable @{ LogName = $LogName; StartTime = $since; Id = $Id } -MaxEvents 300 -ErrorAction Stop |
            Where-Object { $_.Message -match 'volundex' } |
            Select-Object -First 50 |
            Select-Object TimeCreated, Id, ProviderName, @{n = 'FirstLine'; e = {
                $first = [string](($_.Message -split "`r?`n")[0]) -replace '\s+', ' '
                if ($first.Length -gt 240) { $first.Substring(0, 240) } else { $first }
            } }
    } catch { @() }
}
$report.events['applocker_exe'] = @(Get-EventSlice -LogName 'Microsoft-Windows-AppLocker/EXE and DLL' -Id 8003, 8004, 8005)
$report.events['defender']     = @(Get-EventSlice -LogName 'Microsoft-Windows-Windows Defender/Operational' -Id 1116, 1117)

# -------------------------------------------------------------- intune logs
$logDir = Join-Path $env:ProgramData 'Microsoft\IntuneManagementExtension\Logs'
if (Test-Path -LiteralPath $logDir) {
    $report.intune_logs = @(Get-ChildItem -LiteralPath $logDir -Filter *.log -File |
        Sort-Object LastWriteTime -Descending | Select-Object -First 20 Name, Length, LastWriteTime)
}

# -------------------------------------------------------------------- doctor
$exe = $null
foreach ($c in $found) { if ($c.path) { $exe = $c.path; break } }
if ($exe) {
    try { $report.doctor = (& $exe doctor 2>&1 | Out-String).Trim() } catch { $report.doctor = "doctor failed: $($_.Exception.Message)" }
}

$json = $report | ConvertTo-Json -Depth 8
# UTF-8 without BOM: a BOM breaks strict JSON parsers on the support side.
try {
    [IO.File]::WriteAllText($OutFile, $json, (New-Object System.Text.UTF8Encoding($false)))
} catch {
    Write-Error "Could not write the Volundex device report to $OutFile. $($_.Exception.Message)" -ErrorAction Stop
}

Write-Output "Volundex device report written to: $OutFile"
Write-Output ("  installs found : {0}" -f $found.Count)
Write-Output ("  elevated       : {0}" -f $elevated)
Write-Output ("  processes      : {0}" -f $procs.Count)
Write-Output ("  doctor output  : {0}" -f $(if ($exe) { 'captured' } else { 'n/a - not installed' }))
