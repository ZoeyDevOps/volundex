# Removes a per-machine Volundex install created by Install-Volundex.ps1.
#
# Exit code is the contract with Intune/SCCM: 0 only when everything that was
# asked for actually happened. The previous version ended in `exit 0` on every
# path, so a locked file, a denied registry write or a surviving directory was
# reported to the fleet as a successful removal (internal audit).
#
# It also removes the `volundex schedule` tasks that point at the exe being
# deleted - otherwise every device keeps a Task Scheduler entry whose action is
# a missing file - and the shell integration keys (the machine-wide form from
# Install-Volundex.ps1 -ContextMenu, and per-user registrations in loaded
# profiles), so no right-click menu is left pointing at a deleted exe. And
# -PurgeSnapshots now deletes snapshots only. history.tsv
# is user data that ENTERPRISE-DEPLOYMENT.md §8 says survives every uninstall
# path; the old code deleted it with `-Recurse` while printing that it had only
# purged snapshots.
[CmdletBinding()]
param(
    [string]$InstallDir = (Join-Path $env:ProgramFiles 'Volundex'),
    [switch]$PurgeSnapshots,
    [switch]$KeepPath,
    [switch]$Quiet
)

$ErrorActionPreference = 'Stop'

function Say {
    param([string]$Message)
    if (-not $Quiet) { Write-Host $Message }
}

$id = [Security.Principal.WindowsIdentity]::GetCurrent()
$principal = New-Object Security.Principal.WindowsPrincipal($id)
if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    throw 'Uninstall-Volundex.ps1 must run elevated.'
}

$exe          = Join-Path $InstallDir 'volundex.exe'
$uninstallKey = 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\Volundex'
$shortcut     = Join-Path $env:ProgramData 'Microsoft\Windows\Start Menu\Programs\Volundex.lnk'
$envKey       = 'SYSTEM\CurrentControlSet\Control\Session Manager\Environment'

# --- shell integration -------------------------------------------------------
# Two forms can exist: the machine-wide keys Install-Volundex.ps1 -ContextMenu
# writes under HKLM\Software\Classes, and a per-user registration made with
# `volundex --register-context-menu`. HKCU\Software\Classes is a view of
# HKU\<SID>_Classes, so a per-user entry physically lives in that user's hive:
# loaded hives are cleaned here, and an offline profile keeps its own entry
# until that user runs `volundex --unregister-context-menu` (there is no safe way
# to edit a hive nobody has mounted).
$contextMenuSubkeys = @('Directory\shell\Volundex', 'Directory\Background\shell\Volundex')
$contextMenuKeys = @(
    'HKLM:\Software\Classes\Directory\shell\Volundex',
    'HKLM:\Software\Classes\Directory\Background\shell\Volundex'
)

function Get-PerUserContextMenuKeys {
    $found = @()
    foreach ($hive in @(Get-ChildItem -LiteralPath 'Registry::HKEY_USERS' -ErrorAction SilentlyContinue)) {
        $name = $hive.PSChildName
        if ($name -notlike '*_Classes') { continue }
        foreach ($sub in $contextMenuSubkeys) {
            $path = 'Registry::HKEY_USERS\' + $name + '\' + $sub
            if (Test-Path -LiteralPath $path) { $found += $path }
        }
    }
    return $found
}

$existed = (Test-Path -LiteralPath $InstallDir) -or
           (Test-Path -LiteralPath $uninstallKey) -or
           (Test-Path -LiteralPath $shortcut) -or
           (@($contextMenuKeys | Where-Object { Test-Path -LiteralPath $_ }).Count -gt 0)

# Every step is attempted even if an earlier one fails, so one locked file does
# not leave the registry entry, the PATH entry and the shortcut behind. Each
# failure is remembered and turned into a non-zero exit at the end.
$failures = New-Object System.Collections.Generic.List[string]
function Step {
    param([string]$Name, [scriptblock]$Body)
    try {
        & $Body
    } catch {
        $script:failures.Add("${Name}: $($_.Exception.Message)")
        Write-Warning "${Name} failed: $($_.Exception.Message)"
    }
}

function Get-VolundexDataDirs {
    param(
        [string]$ProfilesRoot = (Join-Path $env:SystemDrive 'Users'),
        [string]$SystemProfileRoot = (Join-Path $env:SystemRoot 'System32\config\systemprofile')
    )
    $dirs = @()
    if (Test-Path -LiteralPath $ProfilesRoot) {
        foreach ($profile in @(Get-ChildItem -LiteralPath $ProfilesRoot -Directory -ErrorAction SilentlyContinue)) {
            $d = Join-Path $profile.FullName 'AppData\Local\Volundex'
            if (Test-Path -LiteralPath $d) { $dirs += $d }
        }
    }
    # A System-context scan (Intune remediation, ENTERPRISE §6) writes into the
    # SYSTEM profile, which a per-user sweep never finds.
    $sys = Join-Path $SystemProfileRoot 'AppData\Local\Volundex'
    if (Test-Path -LiteralPath $sys) { $dirs += $sys }
    return $dirs
}

function Remove-VolundexSnapshots {
    <#
      Deletes <data dir>\snapshots for each data dir and nothing else.
      history.tsv is deliberately not touched: ENTERPRISE-DEPLOYMENT.md §8 says
      it survives every uninstall path, and a compliance removal is a separate,
      documented purge.
    #>
    param([string[]]$DataDirs)
    $removed = 0
    foreach ($d in $DataDirs) {
        if ([string]::IsNullOrWhiteSpace($d)) { continue }
        $snap = Join-Path $d 'snapshots'
        if (Test-Path -LiteralPath $snap) {
            Remove-Item -LiteralPath $snap -Recurse -Force -ErrorAction Stop
            $removed++
            Say "  removed $snap"
        }
    }
    return $removed
}

# --- scheduled tasks created by `volundex schedule` ----------------------------
# Tasks are named by the user ("Volundex nightly scan" by default) and store the
# exe path as the action, so match on the action rather than guessing names.
function Get-VolundexTasks {
    param([string]$ExePath, [string]$Prefix)
    $found = @()
    if (Get-Command -Name Get-ScheduledTask -ErrorAction SilentlyContinue) {
        $tasks = @(Get-ScheduledTask -ErrorAction SilentlyContinue)
    } else {
        $tasks = @(Get-CimInstance -Namespace 'Root/Microsoft/Windows/TaskScheduler' `
                                   -ClassName MSFT_ScheduledTask -ErrorAction SilentlyContinue)
    }
    foreach ($task in $tasks) {
        if (-not $task) { continue }
        foreach ($action in @($task.Actions)) {
            if (-not $action) { continue }
            $exec = $null
            if ($action.PSObject.Properties['Execute']) { $exec = [string]$action.Execute }
            if ([string]::IsNullOrWhiteSpace($exec)) { continue }
            $exec = $exec.Trim('"').Trim()
            if (($exec -ieq $ExePath) -or $exec.StartsWith($Prefix, [StringComparison]::OrdinalIgnoreCase)) {
                $found += $task
                break
            }
        }
    }
    return $found
}

$dirPrefix = $InstallDir.TrimEnd('\') + '\'


# --- stopping this install's processes ---------------------------------------
# Only processes running from the directory being removed. On RDS/AVD a blanket
# `Get-Process volundex | Stop-Process -Force` kills other users' sessions and
# per-user installs this uninstall has nothing to do with.
Step 'stop running instances of this install' {
    foreach ($proc in @(Get-Process -Name volundex -ErrorAction SilentlyContinue)) {
        $path = $null
        try { $path = $proc.Path } catch { $path = $null }
        if (-not $path) { continue }
        if (-not ($path -ieq $exe -or $path.StartsWith($dirPrefix, [StringComparison]::OrdinalIgnoreCase))) {
            Say "  leaving pid $($proc.Id) alone ($path is not this install)"
            continue
        }
        Say "  stopping Volundex pid $($proc.Id)"
        $proc | Stop-Process -Force -ErrorAction Stop
        [void]$proc.WaitForExit(5000)
    }
}

# --- scheduled tasks ---------------------------------------------------------
# $script: because Step runs the body in a child scope: a bare assignment there
# would not be visible in the summary below.
$script:taskCount = 0
Step 'remove volundex schedule tasks' {
    $tasks = @(Get-VolundexTasks -ExePath $exe -Prefix $dirPrefix)
    $script:taskCount = $tasks.Count
    foreach ($task in $tasks) {
        Say "  unregistering task '$($task.TaskName)' in '$($task.TaskPath)'"
        $task | Unregister-ScheduledTask -Confirm:$false -ErrorAction Stop
    }
}

# --- registry ----------------------------------------------------------------
Step 'remove the uninstall entry' {
    if (Test-Path -LiteralPath $uninstallKey) {
        Remove-Item -LiteralPath $uninstallKey -Recurse -Force -ErrorAction Stop
    }
}

# Install-Volundex.ps1 records repair data (payload location, payload hash, PATH
# marker) under this key. Leaving it behind would be registry residue after a
# "complete removal", and a stale payload hash would poison the next install's
# repair flow.
Step 'remove the Volundex product key' {
    $productKey = 'HKLM:\SOFTWARE\TheVolundexAuthors\Volundex'
    if (Test-Path -LiteralPath $productKey) {
        Remove-Item -LiteralPath $productKey -Recurse -Force -ErrorAction Stop
    }
}

Step 'remove the machine-wide shell integration' {
    foreach ($key in $contextMenuKeys) {
        if (Test-Path -LiteralPath $key) {
            Remove-Item -LiteralPath $key -Recurse -Force -ErrorAction Stop
            Say "  removed $key"
        }
    }
}

Step 'remove per-user shell integration from loaded profiles' {
    foreach ($key in @(Get-PerUserContextMenuKeys)) {
        Remove-Item -LiteralPath $key -Recurse -Force -ErrorAction Stop
        Say "  removed $key"
    }
}

if (-not $KeepPath) {
    Step 'remove the machine PATH entry' {
        $raw = [Microsoft.Win32.Registry]::LocalMachine.OpenSubKey($envKey, $true)
        if ($raw) {
            try {
                $cur  = [string]$raw.GetValue('Path', '', [Microsoft.Win32.RegistryValueOptions]::DoNotExpandEnvironmentNames)
                $kind = $raw.GetValueKind('Path')
                if ($cur) {
                    # Keep every other segment byte-for-byte, including empty
                    # ones: a machine PATH with ';;' must not come back with the
                    # empty segment dropped, or the uninstall silently rewrites
                    # unrelated entries.
                    $needle = $InstallDir.TrimEnd('\')
                    $parts = New-Object System.Collections.Generic.List[string]
                    foreach ($part in ($cur -split ';')) {
                        if ($part -and ($part.TrimEnd('\') -ieq $needle)) { continue }
                        $parts.Add($part)
                    }
                    $raw.SetValue('Path', ($parts -join ';'), $kind)
                    Say "  removed $InstallDir from the machine PATH (kind preserved: $kind)"
                }
            } finally {
                $raw.Close()
            }
        }
    }
}

# --- shortcuts and files -----------------------------------------------------
Step 'remove the Start Menu shortcut' {
    if (Test-Path -LiteralPath $shortcut) {
        Remove-Item -LiteralPath $shortcut -Force -ErrorAction Stop
    }
}

Step 'remove the install directory' {
    if (-not (Test-Path -LiteralPath $InstallDir)) { return }
    try {
        Remove-Item -LiteralPath $InstallDir -Recurse -Force -ErrorAction Stop
    } catch {
        # A just-stopped process can hold the image for a moment.
        Start-Sleep -Milliseconds 750
        Remove-Item -LiteralPath $InstallDir -Recurse -Force -ErrorAction Stop
    }
}

# --- user snapshots (opt-in) -------------------------------------------------
# Snapshots only. history.tsv stays: ENTERPRISE-DEPLOYMENT.md §8 says it
# survives every uninstall path, and a compliance removal is a separate,
# documented purge. Deleting scan history under a switch named -PurgeSnapshots
# was a documentation violation, not a feature.
$dataDirs = @(Get-VolundexDataDirs)

if ($PurgeSnapshots) {
    Step 'purge user snapshots' {
        $removed = Remove-VolundexSnapshots -DataDirs $dataDirs
        Say "  snapshot folders removed: $removed. Scan history (history.tsv) was kept;"
        Say '  delete %LOCALAPPDATA%\Volundex for a compliance removal (ENTERPRISE-DEPLOYMENT.md section 8).'
    }
} elseif ($dataDirs.Count -gt 0) {
    Say "  snapshots and history kept in $($dataDirs.Count) profile(s); add -PurgeSnapshots to delete the snapshots"
}

# --- verification ------------------------------------------------------------
# "Volundex removed" on stdout is not evidence; check the filesystem and registry.
$problems = New-Object System.Collections.Generic.List[string]
if (Test-Path -LiteralPath $exe)          { $problems.Add("volundex.exe still exists at $exe") }
if (Test-Path -LiteralPath $InstallDir)   { $problems.Add("the install directory $InstallDir still exists") }
if (Test-Path -LiteralPath $uninstallKey) { $problems.Add("the uninstall entry $uninstallKey still exists") }
if (Test-Path -LiteralPath 'HKLM:\SOFTWARE\TheVolundexAuthors\Volundex') {
    $problems.Add('the Volundex product key HKLM:\SOFTWARE\TheVolundexAuthors\Volundex still exists')
}
if (Test-Path -LiteralPath $shortcut)     { $problems.Add("the Start Menu shortcut $shortcut still exists") }
foreach ($key in $contextMenuKeys) {
    if (Test-Path -LiteralPath $key) {
        $problems.Add("the shell integration key $key still exists")
    }
}
$leftContext = @(Get-PerUserContextMenuKeys)
if ($leftContext.Count -gt 0) {
    $problems.Add('a per-user shell integration entry survived in a loaded profile: ' + ($leftContext -join ', '))
}
if (-not $KeepPath) {
    $raw = [Microsoft.Win32.Registry]::LocalMachine.OpenSubKey($envKey, $false)
    if ($raw) {
        try {
            $cur = [string]$raw.GetValue('Path', '', [Microsoft.Win32.RegistryValueOptions]::DoNotExpandEnvironmentNames)
            foreach ($part in ($cur -split ';')) {
                if ($part -and $part.TrimEnd('\') -eq $InstallDir.TrimEnd('\')) {
                    $problems.Add("the machine PATH still contains $InstallDir")
                    break
                }
            }
        } finally {
            $raw.Close()
        }
    }
}
$leftTasks = @(Get-VolundexTasks -ExePath $exe -Prefix $dirPrefix)
if ($leftTasks.Count -gt 0) {
    $names = ($leftTasks | ForEach-Object { $_.TaskName }) -join ', '
    $problems.Add("scheduled task(s) still point at this install: $names")
}

foreach ($p in $problems) { $failures.Add($p) }

Write-Host ''
if ($failures.Count -eq 0) {
    if ($script:taskCount -gt 0) { Say "Removed Volundex ($script:taskCount scheduled task(s) unregistered)." }
    elseif ($existed)     { Say 'Removed Volundex.' }
    else                  { Say "Volundex was not installed in $InstallDir; nothing to remove." }
    exit 0
}

Write-Host "Volundex removal FAILED - $($failures.Count) problem(s):" -ForegroundColor Red
foreach ($f in $failures) { Write-Host "  - $f" -ForegroundColor Red }
Write-Host 'Nothing above was silently ignored: the exit code is 1 so Intune/SCCM reports it.' -ForegroundColor Red
exit 1
