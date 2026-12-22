# Per-machine installer for managed fleets (Intune / SCCM / golden image).
# Copies the single executable to Program Files, writes an HKLM uninstall entry,
# adds the install dir to the machine PATH, and creates an All Users shortcut.
# No service, no scheduled task, no driver, and no shell extension DLL: with
# -ContextMenu it adds two registry keys that make Explorer run volundex.exe.
#
# Re-running with -Repair is the maintenance flow behind Settings > Apps:
# ModifyPath in the HKLM uninstall entry points at the copy of this script in
# the install directory with -Repair, so the Modify button verifies and fixes
# an existing install without any MSI and without the original payload share
# (it uses the payload recorded at install time, and fails loudly rather than
# inventing anything when that payload is gone).
[CmdletBinding()]
param(
    [string]$SourceDir = '',
    [string]$InstallDir = (Join-Path $env:ProgramFiles 'Volundex'),
    [switch]$NoPath,
    [switch]$Repair,
    # Opt-in, default off. Adds "Analyse with Volundex" to the right-click menu of
    # every folder, for every user on this machine (HKLM\Software\Classes).
    # -ContextMenu:$false removes a registration made by an earlier install.
    [switch]$ContextMenu
)

$ErrorActionPreference = 'Stop'

$regUninstallKey = 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\Volundex'
# Private product key: records what a repair needs to know (payload location,
# payload hash, whether the PATH entry belongs to this install). It is not the
# uninstall entry and is removed with everything else by Uninstall-Volundex.ps1.
$regProductKey   = 'HKLM:\SOFTWARE\TheVolundexAuthors\Volundex'
$payloadFiles    = @('volundex.exe', 'VolundexApp.exe', 'LICENSE', 'NOTICE')
$scriptFiles     = @('Install-Volundex.ps1', 'Uninstall-Volundex.ps1')

function Assert-Admin {
    $id = [Security.Principal.WindowsIdentity]::GetCurrent()
    $p  = New-Object Security.Principal.WindowsPrincipal($id)
    if (-not $p.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
        throw 'Install-Volundex.ps1 must run elevated (Intune "System" context, or an admin PowerShell).'
    }
}

function Get-ExeVersion {
    # The version comes from the binary's VERSIONINFO resource, which CMake
    # generates from src\volundex_version.h. It is the only value Intune, SCCM,
    # ARP and Detect-Volundex.ps1 can compare, so refuse a binary without one:
    # silently registering "1.0.0" (the old fallback) meant every future release
    # was indistinguishable from the first (internal audit B4, R-5).
    param([string]$Path)
    if (-not (Test-Path -LiteralPath $Path)) { throw "volundex.exe not found at $Path." }
    $info = (Get-Item -LiteralPath $Path).VersionInfo
    if ([string]::IsNullOrWhiteSpace($info.ProductVersion)) {
        throw "volundex.exe at $Path has no VERSIONINFO ProductVersion, so it cannot be detected, compared, repaired or upgraded. Rebuild it from source (scripts\build.ps1) and redeploy."
    }
    $v = $info.ProductVersion.Trim()
    if ($v -notmatch '^\d+\.\d+\.\d+$') {
        throw "volundex.exe reports ProductVersion '$v'; expected a plain x.y.z."
    }
    return $v
}

function Get-Sha256 {
    param([string]$Path)
    if (-not (Test-Path -LiteralPath $Path)) { return $null }
    return (Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash
}

function Copy-PayloadFiles {
    param([string]$From, [string]$To)
    New-Item -ItemType Directory -Path $To -Force | Out-Null
    foreach ($f in $payloadFiles) {
        $src = Join-Path $From $f
        if (Test-Path -LiteralPath $src) { Copy-Item -LiteralPath $src -Destination $To -Force }
    }
    foreach ($f in $scriptFiles) {
        $src = Join-Path $From $f
        if (Test-Path -LiteralPath $src) { Copy-Item -LiteralPath $src -Destination $To -Force }
    }
}

function Write-UninstallEntry {
    # NoModify/NoRepair are deliberately absent: those values are what hides
    # the Modify and Repair buttons in Settings > Apps (the reason this file
    # used to make repair impossible). ModifyPath points at the copy of this
    # script in the install directory in repair mode, so the Modify button
    # runs the same verify-and-fix flow -Repair gives on the command line.
    param([string]$Version)
    New-Item -Path $regUninstallKey -Force | Out-Null
    # An install upgraded from a build that wrote them keeps the old values
    # unless they are removed explicitly.
    foreach ($stale in 'NoModify', 'NoRepair') {
        if (Get-ItemProperty -LiteralPath $regUninstallKey -Name $stale -ErrorAction SilentlyContinue) {
            Remove-ItemProperty -LiteralPath $regUninstallKey -Name $stale -Force
        }
    }
    $target = Join-Path $InstallDir 'volundex.exe'
    $uninst = Join-Path $InstallDir 'Uninstall-Volundex.ps1'
    $modify = Join-Path $InstallDir 'Install-Volundex.ps1'
    $sizeKb = [int](((Get-ChildItem -LiteralPath $InstallDir -File | Measure-Object Length -Sum).Sum) / 1KB)
    $props = [ordered]@{
        DisplayName     = 'Volundex'
        DisplayVersion  = $Version
        Publisher       = 'The Volundex Authors'
        DisplayIcon     = $target
        InstallLocation = $InstallDir
        EstimatedSize   = $sizeKb
        Comments        = 'Local disk space analyzer. No telemetry, no network egress.'
        ModifyPath      = "powershell.exe -NoProfile -ExecutionPolicy Bypass -File `"$modify`" -Repair"
        UninstallString = "powershell.exe -NoProfile -ExecutionPolicy Bypass -File `"$uninst`""
        QuietUninstallString = "powershell.exe -NoProfile -ExecutionPolicy Bypass -File `"$uninst`" -Quiet"
    }
    foreach ($k in $props.Keys) {
        $type = if ($props[$k] -is [int]) { 'DWord' } else { 'String' }
        New-ItemProperty -Path $regUninstallKey -Name $k -Value $props[$k] -PropertyType $type -Force | Out-Null
    }
}

function Set-ProductKeyValues {
    param([string]$Version, [string]$PayloadDir, [bool]$ContextMenu = $false)
    New-Item -Path $regProductKey -Force | Out-Null
    $values = [ordered]@{
        DisplayVersion  = $Version
        SourceDir       = $PayloadDir
        VolundexExeSHA256 = (Get-Sha256 (Join-Path $PayloadDir 'volundex.exe'))
        PathEntry       = [string][int](-not $NoPath)
        # '1' only when this install put the Explorer menu in place, so repair
        # re-asserts it and a later install does not silently drop it.
        ContextMenu     = [string][int]$ContextMenu
    }
    foreach ($k in $values.Keys) {
        New-ItemProperty -Path $regProductKey -Name $k -Value $values[$k] -PropertyType 'String' -Force | Out-Null
    }
}

function Set-MachinePath {
    # Rewritten through the raw registry so the value TYPE is preserved. A plain
    # Set-ItemProperty would write REG_SZ and stop every %VAR% entry in the machine
    # PATH from expanding - the classic way an installer breaks other products.
    param([bool]$Add)
    $raw = [Microsoft.Win32.Registry]::LocalMachine.OpenSubKey(
        'SYSTEM\CurrentControlSet\Control\Session Manager\Environment', $true)
    if (-not $raw) { return }
    try {
        $cur  = [string]$raw.GetValue('Path', '', [Microsoft.Win32.RegistryValueOptions]::DoNotExpandEnvironmentNames)
        $kind = $raw.GetValueKind('Path')
        $parts = @($cur -split ';' | Where-Object { $_ -and $_.TrimEnd('\') -ne $InstallDir.TrimEnd('\') })
        if ($Add) {
            if ($parts -notcontains $InstallDir) {
                $new = ($parts + $InstallDir) -join ';'
                $raw.SetValue('Path', $new, $kind)
                Write-Host "Added $InstallDir to the machine PATH (kind preserved: $kind)"
            } else {
                Write-Host "Machine PATH already contains $InstallDir (kind preserved: $kind)"
            }
        }
    } finally {
        $raw.Close()
    }
}

function Test-PathContainsInstallDir {
    $raw = [Microsoft.Win32.Registry]::LocalMachine.OpenSubKey(
        'SYSTEM\CurrentControlSet\Control\Session Manager\Environment', $false)
    if (-not $raw) { return $false }
    try {
        $cur = [string]$raw.GetValue('Path', '', [Microsoft.Win32.RegistryValueOptions]::DoNotExpandEnvironmentNames)
        foreach ($part in ($cur -split ';')) {
            if ($part -and ($part.TrimEnd('\') -ieq $InstallDir.TrimEnd('\'))) { return $true }
        }
        return $false
    } finally {
        $raw.Close()
    }
}

function Set-StartMenuShortcut {
    # VolundexApp.exe opens the app without a console window; it needs no
    # arguments and passes no --port. The server asks the OS for a free port and opens the browser at the
    # one it actually bound. A fixed 8787 plus SO_EXCLUSIVEADDRUSE means the second
    # user session on an RDS/AVD/Citrix host fails to bind, prints an error into a
    # console that closes, and the user sees nothing at all (internal audit M10).
    $target = Join-Path $InstallDir 'VolundexApp.exe'
    # A shortcut to a missing VolundexApp.exe opens nothing (and used to be saved
    # as a dead .lnk while the install still reported success). The payload is
    # incomplete; say so and fail instead of writing a broken primary entry point.
    if (-not (Test-Path -LiteralPath $target -PathType Leaf)) {
        throw "VolundexApp.exe is missing from $InstallDir, so the All Users Start Menu shortcut would open nothing. Ship the full payload (volundex.exe, VolundexApp.exe, LICENSE, NOTICE) and run the installer again."
    }
    $sm = Join-Path $env:ProgramData 'Microsoft\Windows\Start Menu\Programs'
    try {
        $shell = New-Object -ComObject WScript.Shell
        $lnk = $shell.CreateShortcut((Join-Path $sm 'Volundex.lnk'))
        $lnk.TargetPath = $target
        $lnk.WorkingDirectory = $InstallDir
        $lnk.Description = 'See what fills your disk'
        $lnk.IconLocation = $target
        $lnk.Save()
        return $true
    } catch {
        Write-Warning "Start Menu shortcut was not created: $($_.Exception.Message)"
        return $false
    }
}

# --- shell integration (opt-in) ---------------------------------------------
# Two keys under HKLM\Software\Classes tell Explorer to run
# `VolundexApp.exe "<folder>"` for every user on the machine. They are written
# by the product binary (`--register-context-menu --machine`), not by this
# script, so the machine-wide form cannot drift from the per-user form a
# standard user gets with `volundex --register-context-menu`. What this script
# adds is the read-back: nothing is called registered until the command value
# points at the exe this install just copied.
$contextMenuKeys = @(
    'HKLM:\Software\Classes\Directory\shell\Volundex',
    'HKLM:\Software\Classes\Directory\Background\shell\Volundex'
)

function Get-ContextMenuState {
    # Every context-menu key that exists, with its command value. A key with no
    # command value still shows a menu entry that does nothing, so "present" and
    # "works" are reported separately.
    $rows = @()
    foreach ($key in $contextMenuKeys) {
        if (-not (Test-Path -LiteralPath $key)) { continue }
        $command = ''
        $commandKey = Join-Path $key 'command'
        if (Test-Path -LiteralPath $commandKey) {
            $command = [string](Get-ItemProperty -LiteralPath $commandKey -ErrorAction SilentlyContinue).'(default)'
        }
        $rows += [pscustomobject]@{ Key = $key; Command = $command }
    }
    return $rows
}

function Assert-ContextMenuForExe {
    param([string]$ExePath)
    # The menu opens the app that is installed next to volundex.exe.
    $app = Join-Path (Split-Path -Parent $ExePath) 'VolundexApp.exe'
    if (Test-Path -LiteralPath $app) { $ExePath = $app }
    $problems = @()
    $state = @(Get-ContextMenuState)
    if ($state.Count -ne $contextMenuKeys.Count) {
        $problems += ('expected {0} keys, found {1}' -f $contextMenuKeys.Count, $state.Count)
    }
    foreach ($row in $state) {
        if (-not $row.Command) {
            $problems += "$($row.Key) has no command value"
            continue
        }
        if ($row.Command.IndexOf($ExePath, [StringComparison]::OrdinalIgnoreCase) -lt 0) {
            $problems += ("{0} runs '{1}', not {2}" -f $row.Key, $row.Command, $ExePath)
        }
    }
    return $problems
}

function Register-ContextMenu {
    param([string]$ExePath)
    if (-not (Test-Path -LiteralPath $ExePath)) {
        throw "volundex.exe not found at $ExePath; nothing was registered in the shell."
    }
    $output = & $ExePath --register-context-menu --machine 2>&1
    $code = $LASTEXITCODE
    foreach ($line in @($output)) { Write-Host "    $line" }
    if ($code -ne 0) {
        throw ("volundex.exe --register-context-menu --machine returned {0}; the exact key and the error are above. Nothing is left half-registered: the command rolls back any key it had already written." -f $code)
    }
    $problems = @(Assert-ContextMenuForExe -ExePath $ExePath)
    if ($problems.Count -gt 0) {
        throw ('the shell integration keys are not right after registration: ' + ($problems -join '; '))
    }
}

function Remove-ContextMenu {
    param([string]$ExePath)
    $removed = @()
    if (Test-Path -LiteralPath $ExePath) {
        # The binary deletes and reads back. A build that predates the flag exits
        # non-zero; the direct removal below covers that, and the read-back at
        # the end is the verdict either way.
        $output = & $ExePath --unregister-context-menu --machine 2>&1
        foreach ($line in @($output)) { Write-Host "    $line" }
    }
    foreach ($key in $contextMenuKeys) {
        if (Test-Path -LiteralPath $key) {
            Remove-Item -LiteralPath $key -Recurse -Force -ErrorAction Stop
            $removed += $key
        }
    }
    $left = @(Get-ContextMenuState)
    if ($left.Count -gt 0) {
        throw ('the shell integration keys could not be removed: ' + (($left | ForEach-Object { $_.Key }) -join '; '))
    }
    return $removed
}

function Get-ShadowInstalls {
    # A per-user install shadows a machine install: the user PATH is searched
    # before the machine PATH, so a stale HKCU copy in %LOCALAPPDATA%\Programs\Volundex
    # wins and the fleet ends up running an old binary while the deployment
    # reports success. Scan every profile, not $env:LOCALAPPDATA: under Intune's
    # SYSTEM context that is the SYSTEM profile, which is never the one that shadows.
    $shadows = @()
    Get-ChildItem -Path (Join-Path $env:SystemDrive 'Users') -Directory -ErrorAction SilentlyContinue |
        ForEach-Object {
            $p = Join-Path $_.FullName 'AppData\Local\Programs\Volundex\volundex.exe'
            if (Test-Path -LiteralPath $p) { $shadows += $p }
        }
    return $shadows
}

function Resolve-PayloadDir {
    <#
      Find a volundex.exe a repair can copy from, in priority order:
        1. an explicit -SourceDir,
        2. the directory this script runs from (the Intune/SCCM payload share),
        3. the payload recorded at install time.
      A candidate is only accepted if its exe carries VERSIONINFO and hashes to
      the value recorded at install time, so a corrupt or wrong-build payload
      never becomes the repair source. Returns $null when no candidate is good.
    #>
    $recorded = $null
    if (Test-Path -LiteralPath $regProductKey) {
        $recorded = (Get-ItemProperty -LiteralPath $regProductKey -ErrorAction SilentlyContinue)
    }
    $wantHash = $null
    if ($recorded -and $recorded.VolundexExeSHA256) { $wantHash = [string]$recorded.VolundexExeSHA256 }

    $candidates = New-Object System.Collections.Generic.List[object]
    if ($SourceDir) { $candidates.Add(@('explicit -SourceDir', $SourceDir)) }
    $here = $PSScriptRoot
    if ($here -and (Test-Path -LiteralPath (Join-Path $here 'volundex.exe')) -and
        ($here.TrimEnd('\') -ine $InstallDir.TrimEnd('\'))) {
        $candidates.Add(@('the directory this script runs from', $here))
    }
    if ($recorded -and $recorded.SourceDir) { $candidates.Add(@('the payload recorded at install time', [string]$recorded.SourceDir)) }

    foreach ($c in $candidates) {
        $label = $c[0]; $dir = $c[1]
        if ([string]::IsNullOrWhiteSpace($dir) -or -not (Test-Path -LiteralPath (Join-Path $dir 'volundex.exe'))) {
            Write-Host "  payload candidate $label ($dir) has no volundex.exe"
            continue
        }
        try {
            $v = Get-ExeVersion (Join-Path $dir 'volundex.exe')
        } catch {
            Write-Warning ("  payload candidate {0} ({1}) rejected: {2}" -f $label, $dir, $_.Exception.Message)
            continue
        }
        $hash = Get-Sha256 (Join-Path $dir 'volundex.exe')
        if ($wantHash -and $hash -ne $wantHash) {
            Write-Warning ("  payload candidate {0} ({1}) rejected: its volundex.exe hashes {2}, but the installed build was recorded as {3} - repairing from it could replace Volundex with something else." -f $label, $dir, $hash, $wantHash)
            continue
        }
        if (-not $wantHash) {
            Write-Warning "  no recorded payload hash for this install (installed before this repair support); accepting $dir after a version check only."
        }
        Write-Host "  repair payload: $dir (volundex.exe $v)"
        return $dir
    }
    return $null
}

# ============================================================================
# REPAIR
# ============================================================================
if ($Repair) {
    Assert-Admin
    Write-Host "Repairing the Volundex install in $InstallDir"
    $installed = Join-Path $InstallDir 'volundex.exe'

    $entry = Get-ItemProperty -LiteralPath $regUninstallKey -ErrorAction SilentlyContinue
    $installedVersion = $null
    if (Test-Path -LiteralPath $installed) {
        try { $installedVersion = (Get-Item -LiteralPath $installed).VersionInfo.ProductVersion.Trim() } catch { }
    }

    # --- 1. a usable payload -------------------------------------------------
    Write-Host 'Locating a repair payload:'
    $payload = Resolve-PayloadDir
    if (-not $payload) {
        Write-Host ''
        throw @"
No trustworthy repair payload was found (tried -SourceDir, this script's directory, and the payload recorded in $regProductKey).
Nothing was modified. Re-run the installer from the deployment payload instead:
    powershell.exe -NoProfile -ExecutionPolicy Bypass -File Install-Volundex.ps1 [-SourceDir <dir with volundex.exe>]
"@
    }
    $payloadVersion = Get-ExeVersion (Join-Path $payload 'volundex.exe')

    # --- 2. the payload must be the same build as what is registered ---------
    if ($entry -and $entry.DisplayVersion) {
        if ($payloadVersion -ne [string]$entry.DisplayVersion) {
            throw ("the repair payload is volundex {0} but this install is registered as {1}. A repair must never swap versions - install or uninstall properly instead (a payload with a matching build, or Uninstall-Volundex.ps1)." -f $payloadVersion, $entry.DisplayVersion)
        }
    }
    if ($installedVersion -and $installedVersion -ne $payloadVersion) {
        throw ("the installed volundex.exe at {0} reports version '{1}' but the payload is {2}. That is an upgrade, not a repair; nothing was modified." -f $installed, $installedVersion, $payloadVersion)
    }

    # --- 3. re-copy what is missing or modified ------------------------------
    # Compare per file and copy only what differs, so a healthy install is not
    # rewritten (a repair must be idempotent).
    $fixed = New-Object System.Collections.Generic.List[string]
    $clean = New-Object System.Collections.Generic.List[string]
    foreach ($f in @($payloadFiles + $scriptFiles)) {
        $src = Join-Path $payload $f
        $dst = Join-Path $InstallDir $f
        if (-not (Test-Path -LiteralPath $src)) {
            if (-not (Test-Path -LiteralPath $dst)) {
                Write-Warning "  $f exists neither in the payload nor in the install directory"
            }
            continue
        }
        if ((Test-Path -LiteralPath $dst) -and ((Get-Sha256 $src) -eq (Get-Sha256 $dst))) {
            $clean.Add($f)
            continue
        }
        Copy-Item -LiteralPath $src -Destination $dst -Force
        $fixed.Add($f)
        Write-Host "  restored $f (was missing or modified)"
    }
    if ($fixed.Count -eq 0) {
        Write-Host ('  files verified clean (no copies needed): ' + ($clean -join ', '))
    }

    # --- 4. registration, shortcut, PATH -------------------------------------
    Write-Host 'Re-writing the uninstall entry (ModifyPath, no NoModify/NoRepair), shortcut and PATH state:'
    $productVersion = if ($entry -and $entry.DisplayVersion) { [string]$entry.DisplayVersion } else { $payloadVersion }
    Write-UninstallEntry -Version $productVersion
    Write-Host "  uninstall entry rebuilt (DisplayVersion $productVersion, taken from the payload's VERSIONINFO)"
    $shortcutOk = Set-StartMenuShortcut
    $recordedPathEntry = $false
    $recordedContext = $false
    if (Test-Path -LiteralPath $regProductKey) {
        $pk = Get-ItemProperty -LiteralPath $regProductKey -ErrorAction SilentlyContinue
        if ($pk -and $pk.PathEntry -eq '1') { $recordedPathEntry = $true }
        if ($pk -and $pk.ContextMenu -eq '1') { $recordedContext = $true }
    }
    if (-not (Test-Path -LiteralPath $regProductKey)) {
        Set-ProductKeyValues -Version $productVersion -PayloadDir $payload -ContextMenu $recordedContext
        $recordedPathEntry = (-not $NoPath)
    }
    if ($recordedPathEntry) {
        Set-MachinePath -Add $true
    } else {
        Write-Host '  PATH entry was not part of this install (-NoPath); leaving the machine PATH alone'
    }
    # A repair never invents the shell integration and never removes it: it
    # re-asserts exactly what the install recorded.
    if ($PSBoundParameters.ContainsKey('ContextMenu') -and ([bool]$ContextMenu -ne $recordedContext)) {
        $was = if ($recordedContext) { 'registered' } else { 'not registered' }
        Write-Warning ("-ContextMenu was passed to -Repair, but a repair follows what the install recorded ($was). Re-run the installer without -Repair to change it.")
    }
    if ($recordedContext) {
        Write-Host 'Re-asserting the shell integration ("Analyse with Volundex", HKLM):'
        Register-ContextMenu -ExePath $installed
        Write-Host '  [ok] read back: both HKLM keys point at this install'
    } else {
        Write-Host '  shell integration was not part of this install; leaving the shell alone'
    }

    # --- 5. verify, and say exactly what was verified -------------------------
    Write-Host 'Verification:'
    $problems = New-Object System.Collections.Generic.List[string]
    $gotHash  = Get-Sha256 $installed
    $wantHash = Get-Sha256 (Join-Path $payload 'volundex.exe')
    if ($gotHash -eq $wantHash) {
        Write-Host ("  [ok] $installed hashes to the payload build ({0})" -f $gotHash)
    } else {
        $problems.Add("volundex.exe at $installed still hashes $gotHash, payload is $wantHash")
    }
    $checkEntry = Get-ItemProperty -LiteralPath $regUninstallKey -ErrorAction SilentlyContinue
    if ($checkEntry -and $checkEntry.ModifyPath -and -not $checkEntry.NoModify -and -not $checkEntry.NoRepair) {
        Write-Host '  [ok] uninstall entry present with ModifyPath, NoModify/NoRepair removed'
    } else {
        $problems.Add('the uninstall entry is missing ModifyPath or still carries NoModify/NoRepair')
    }
    if (Test-Path -LiteralPath (Join-Path $env:ProgramData 'Microsoft\Windows\Start Menu\Programs\Volundex.lnk')) {
        Write-Host '  [ok] All Users Start Menu shortcut present'
    } else {
        $problems.Add('the Start Menu shortcut could not be created')
    }
    if ($recordedPathEntry) {
        if (Test-PathContainsInstallDir) {
            Write-Host '  [ok] machine PATH contains the install directory'
        } else {
            $problems.Add('the machine PATH entry could not be re-asserted')
        }
    }
    if ($recordedContext) {
        $ctxProblems = @(Assert-ContextMenuForExe -ExePath $installed)
        if ($ctxProblems.Count -eq 0) {
            Write-Host '  [ok] both HKLM context-menu keys point at this install'
        } else {
            foreach ($p in $ctxProblems) { $problems.Add('shell integration: ' + $p) }
        }
    }
    if ($fixed.Count -gt 0) {
        Write-Host ('  [ok] restored: ' + ($fixed -join ', '))
    }

    if ($problems.Count -gt 0) {
        Write-Host ''
        Write-Host "REPAIR FAILED - $($problems.Count) problem(s):" -ForegroundColor Red
        foreach ($p in $problems) { Write-Host "  - $p" -ForegroundColor Red }
        exit 1
    }
    Write-Host "Volundex $productVersion repaired and verified in $InstallDir."
    exit 0
}

# ============================================================================
# INSTALL
# ============================================================================
Assert-Admin

$shadows = Get-ShadowInstalls
if ($shadows.Count -gt 0) {
    Write-Warning ('A per-user Volundex install exists and will be run instead of this machine install: ' +
        ($shadows -join '; ') + '. It has its own uninstaller (uninstall.exe /S) - remove it, ' +
        'or deploy the per-user package only.')
}

if (-not $SourceDir) { $SourceDir = $PSScriptRoot }
$exe = Join-Path $SourceDir 'volundex.exe'
foreach ($file in 'volundex.exe', 'VolundexApp.exe', 'LICENSE', 'NOTICE') {
    if (-not (Test-Path -LiteralPath (Join-Path $SourceDir $file) -PathType Leaf)) {
        throw "$file missing from the source payload at $SourceDir. No changes were made."
    }
}
$ver = Get-ExeVersion $exe
$target = Join-Path $InstallDir 'volundex.exe'

# The uninstaller is part of what gets installed. Without it the ARP entry would
# fall back to deleting a single file and leave the PATH entry, the shortcut and
# any `volundex schedule` task behind.
$uninstSrc = Join-Path $SourceDir 'Uninstall-Volundex.ps1'
if (-not (Test-Path -LiteralPath $uninstSrc)) {
    throw "Uninstall-Volundex.ps1 is missing next to Install-Volundex.ps1 ($SourceDir). Ship the full payload; an install without an uninstaller is not deployable."
}

# Stop only instances of THIS install path. The old blanket
# `Get-Process volundex | Stop-Process -Force` killed every user's session and
# every per-user copy on the box, which on an RDS/AVD host is a room full of
# people losing their window - and it did it without a word
# (internal audit "Install kills other users' sessions").
$mine = @()
$foreign = @()
foreach ($proc in @(Get-Process -Name volundex -ErrorAction SilentlyContinue)) {
    $path = $null
    try { $path = $proc.Path } catch { $path = $null }
    if ($path -and ($path -ieq $target)) { $mine += $proc }
    elseif ($path) { $foreign += "pid $($proc.Id): $path" }
}
foreach ($proc in $mine) {
    Write-Host "Stopping Volundex pid $($proc.Id) from $target"
    try {
        $proc | Stop-Process -Force -ErrorAction Stop
        [void]$proc.WaitForExit(5000)
    } catch {
        throw "could not stop pid $($proc.Id) ($($_.Exception.Message)). Close Volundex on that session and retry; nothing was replaced."
    }
}
if ($foreign.Count -gt 0) {
    Write-Warning ("Leaving {0} other Volundex process(es) running - they are not from {1} and are not part of this install:`n  {2}" -f $foreign.Count, $InstallDir, ($foreign -join "`n  "))
}

Copy-PayloadFiles -From $SourceDir -To $InstallDir

# Prove the copy landed and is the same build before writing any registration.
$installedInfo = (Get-Item -LiteralPath $target).VersionInfo
if ([string]::IsNullOrWhiteSpace($installedInfo.ProductVersion) -or $installedInfo.ProductVersion.Trim() -ne $ver) {
    throw "the installed copy at $target reports version '$($installedInfo.ProductVersion)', not '$ver'. Antivirus quarantine or a locked file? Nothing was registered."
}

# VolundexApp.exe is the All Users Start Menu shortcut's target and the Explorer
# menu's command. A payload without it installs an app whose primary entry point
# is dead, so refuse before anything is registered (a short payload used to be
# copied silently and reported as a success).
$appTarget = Join-Path $InstallDir 'VolundexApp.exe'
if (-not (Test-Path -LiteralPath $appTarget -PathType Leaf)) {
    throw "VolundexApp.exe was not copied to $appTarget (payload directory: $SourceDir). Nothing was registered; ship the full payload: volundex.exe, VolundexApp.exe, LICENSE, NOTICE."
}

# --- uninstall entry (HKLM, 64-bit view) -------------------------------------
$uninst = Join-Path $InstallDir 'Uninstall-Volundex.ps1'
if (-not (Test-Path -LiteralPath $uninst)) {
    throw "Uninstall-Volundex.ps1 could not be copied to $uninst; refusing to register an uninstall entry that cannot uninstall."
}
# Install-Volundex.ps1 itself is installed too: the ModifyPath value in the
# uninstall entry points at this copy with -Repair, so the Modify button in
# Settings > Apps works even when the original payload share is gone.
$instSelf = Join-Path $InstallDir 'Install-Volundex.ps1'
if (-not (Test-Path -LiteralPath $instSelf)) {
    throw "Install-Volundex.ps1 could not be copied to $instSelf; the ModifyPath value needs it, so refusing to register an entry whose Modify button would not work."
}
Write-UninstallEntry -Version $ver

# --- shell integration: what did the operator ask for? ----------------------
# Default off: a fresh install registers nothing in the shell. Saying nothing
# on an install that already recorded the menu keeps it, so a routine
# re-install or upgrade does not silently drop a feature the fleet was told it
# had; -ContextMenu:$false removes it explicitly.
$contextDecided = $PSBoundParameters.ContainsKey('ContextMenu')
$contextRequested = $false
$contextCarried = $false
if ($contextDecided) {
    $contextRequested = [bool]$ContextMenu
} elseif (Test-Path -LiteralPath $regProductKey) {
    $previousContext = Get-ItemProperty -LiteralPath $regProductKey -ErrorAction SilentlyContinue
    if ($previousContext -and $previousContext.ContextMenu -eq '1') {
        $contextRequested = $true
        $contextCarried = $true
    }
}

Set-ProductKeyValues -Version $ver -PayloadDir $SourceDir -ContextMenu $contextRequested

# --- machine PATH ------------------------------------------------------------
if (-not $NoPath) {
    Set-MachinePath -Add $true
}

# --- All Users Start Menu shortcut -------------------------------------------
Set-StartMenuShortcut | Out-Null

# --- shell integration (opt-in) ----------------------------------------------
if ($contextRequested) {
    if ($contextCarried) {
        Write-Host 'Shell integration: keeping the "Analyse with Volundex" menu recorded by the previous install.'
    }
    Write-Host 'Shell integration: adding "Analyse with Volundex" to the right-click menu for all users (HKLM)...'
    Register-ContextMenu -ExePath $target
    Write-Host '  [ok] read back: both HKLM keys exist and open this install''s VolundexApp.exe'
} elseif ($contextDecided) {
    Write-Host 'Shell integration: -ContextMenu:$false - removing any machine-wide registration.'
    $goneContext = @(Remove-ContextMenu -ExePath $target)
    if ($goneContext.Count -gt 0) { Write-Host ('  removed ' + ($goneContext -join ', ')) }
    else { Write-Host '  nothing was registered' }
} else {
    Write-Host 'Shell integration: not requested (-ContextMenu is opt-in); nothing was registered in the shell.'
}

Write-Host "Installed Volundex $ver to $InstallDir"
Write-Host "Repair entry point: ModifyPath = 'powershell.exe -NoProfile -ExecutionPolicy Bypass -File `"$instSelf`" -Repair'"
exit 0
