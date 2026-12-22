#Requires -Version 5.1
<#
.SYNOPSIS
    Installs Volundex for the current user. No administrator rights required.

.DESCRIPTION
    Copies volundex.exe to %LOCALAPPDATA%\Programs\Volundex, adds that directory
    to the user PATH if it is missing, and registers an uninstall entry under
    HKCU so the app appears in Settings > Apps with a working uninstall
    command. Nothing is written to HKLM and no service is installed.

    Use -Uninstall to reverse all three changes.

.PARAMETER Source
    volundex.exe to install. Default: build\volundex.exe in this repository.

.PARAMETER InstallDir
    Destination directory. Default: %LOCALAPPDATA%\Programs\Volundex

.PARAMETER Version
    Version recorded in the uninstall entry. Default: read from the installed
    exe's VERSIONINFO resource (generated from src\volundex_version.h), so a build
    never registers as an older release.

.PARAMETER Uninstall
    Remove the installed copy, the PATH entry and the registry entry.

.PARAMETER ContextMenu
    Opt-in, default off. Adds "Analyse with Volundex" to the right-click menu of
    every folder for this user only (HKCU\Software\Classes). No administrator
    rights are needed and no shell extension is loaded: Explorer runs
    volundex.exe directly. -Uninstall removes it again.

.EXAMPLE
    .\scripts\install.ps1

.EXAMPLE
    .\scripts\install.ps1 -ContextMenu

.EXAMPLE
    .\scripts\install.ps1 -Source C:\build\volundex.exe -Version 1.0.0

.EXAMPLE
    .\scripts\install.ps1 -Uninstall
#>
[CmdletBinding()]
param(
    [string]$Source = '',

    [string]$InstallDir = (Join-Path $env:LOCALAPPDATA 'Programs\Volundex'),

    [string]$Version = '',

    [switch]$Uninstall,

    [switch]$ContextMenu
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

$RepoRoot = Split-Path -Parent $PSScriptRoot
$RegKey = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Uninstall\Volundex'
$ExeName = 'volundex.exe'

function Get-UserPath {
    $value = [Environment]::GetEnvironmentVariable('Path', 'User')
    if ($null -eq $value) { return '' }
    return $value
}

function Test-PathEntry {
    param([string]$PathValue, [string]$Directory)
    $needle = $Directory.TrimEnd('\')
    foreach ($part in ($PathValue -split ';')) {
        if ($part -and ($part.TrimEnd('\') -ieq $needle)) { return $true }
    }
    return $false
}

function Add-UserPathEntry {
    param([string]$Directory)

    $current = Get-UserPath
    if (Test-PathEntry -PathValue $current -Directory $Directory) {
        Write-Host "User PATH already contains $Directory"
        return
    }

    # Append without normalising what is already there: no trimming of trailing
    # ';' and no collapsing of empty segments, so a failed install cannot rewrite
    # unrelated PATH entries.
    $updated = if ([string]::IsNullOrEmpty($current)) { $Directory }
               elseif ($current.EndsWith(';')) { $current + $Directory }
               else { $current + ';' + $Directory }
    [Environment]::SetEnvironmentVariable('Path', $updated, 'User')
    Write-Host "Added $Directory to the user PATH (open a new terminal to pick it up)."
}

function Remove-UserPathEntry {
    param([string]$Directory)

    $current = Get-UserPath
    if (-not $current) { return }

    # Keep every other segment exactly as it was, including empty ones (a PATH
    # with ';;' must come back with ';;'): only the matching entry is dropped.
    $needle = $Directory.TrimEnd('\')
    $kept = New-Object System.Collections.Generic.List[string]
    foreach ($part in ($current -split ';')) {
        if ($part -and ($part.TrimEnd('\') -ieq $needle)) { continue }
        $kept.Add($part)
    }

    $updated = ($kept -join ';')
    if ($updated -ne $current) {
        [Environment]::SetEnvironmentVariable('Path', $updated, 'User')
        Write-Host "Removed $Directory from the user PATH."
    }
}

function Remove-InstallDir {
    param([string]$Directory)
    if (Test-Path -LiteralPath $Directory) {
        Remove-Item -LiteralPath $Directory -Recurse -Force
        Write-Host "Removed $Directory"
    }
}

# --- Explorer context menu (opt-in, per user) --------------------------------
# The same two keys `volundex --register-context-menu` writes. The binary writes
# and reads them back; these helpers only verify and clean up, so this script
# cannot invent a key layout of its own.
$ContextMenuKeys = @(
    'HKCU:\Software\Classes\Directory\shell\Volundex',
    'HKCU:\Software\Classes\Directory\Background\shell\Volundex'
)

function Get-ContextMenuState {
    $rows = @()
    foreach ($key in $ContextMenuKeys) {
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

function Register-ContextMenu {
    param([string]$ExePath)
    if (-not (Test-Path -LiteralPath $ExePath)) {
        throw "volundex.exe not found at $ExePath; nothing was registered in the shell."
    }
    $output = & $ExePath --register-context-menu 2>&1
    $code = $LASTEXITCODE
    foreach ($line in @($output)) { Write-Host "  $line" }
    if ($code -ne 0) {
        throw ("volundex.exe --register-context-menu returned {0}; the exact key and the error are above. Nothing is left half-registered." -f $code)
    }
    $state = @(Get-ContextMenuState)
    $bad = @($state | Where-Object { $_.Command.IndexOf($ExePath, [StringComparison]::OrdinalIgnoreCase) -lt 0 })
    if ($state.Count -ne $ContextMenuKeys.Count -or $bad.Count -gt 0) {
        throw 'the context-menu keys do not point at this install after registration.'
    }
}

function Remove-ContextMenu {
    param([string]$ExePath)
    if (Test-Path -LiteralPath $ExePath) {
        & $ExePath --unregister-context-menu 2>&1 | ForEach-Object { Write-Host "  $_" }
    }
    foreach ($key in $ContextMenuKeys) {
        if (Test-Path -LiteralPath $key) {
            Remove-Item -LiteralPath $key -Recurse -Force
            Write-Host "  removed $key"
        }
    }
    if (@(Get-ContextMenuState).Count -gt 0) {
        throw 'the Explorer context menu could not be removed.'
    }
}

# ---------------------------------------------------------------------------
# Uninstall
# ---------------------------------------------------------------------------

if ($Uninstall) {
    if (Test-Path -LiteralPath $RegKey) {
        Remove-Item -LiteralPath $RegKey -Recurse -Force
        Write-Host 'Removed the uninstall registry entry.'
    }
    Remove-UserPathEntry -Directory $InstallDir
    Remove-ContextMenu -ExePath (Join-Path $InstallDir $ExeName)
    Remove-InstallDir -Directory $InstallDir
    Write-Host 'Volundex uninstalled.'
    return
}

# ---------------------------------------------------------------------------
# Install
# ---------------------------------------------------------------------------

if (-not $Source) {
    $Source = Join-Path $RepoRoot 'build\volundex.exe'
}

if (-not (Test-Path -LiteralPath $Source)) {
    throw "Executable not found at '$Source'. Build it first with .\scripts\build.ps1, or pass -Source <path to volundex.exe>."
}

$Source = (Resolve-Path -LiteralPath $Source).ProviderPath
if (-not (Test-Path -LiteralPath $InstallDir)) {
    New-Item -ItemType Directory -Path $InstallDir -Force | Out-Null
}

$target = Join-Path $InstallDir $ExeName
if ($Source -ne $target) {
    Copy-Item -LiteralPath $Source -Destination $target -Force
    # The app launcher, when the source folder has it: double-click and "Analyse
    # with Volundex" then open the app instead of a console window.
    $appSource = Join-Path (Split-Path -Parent $Source) 'VolundexApp.exe'
    if (Test-Path -LiteralPath $appSource) { Copy-Item -LiteralPath $appSource -Destination (Split-Path -Parent $target) -Force }
}
Write-Host "Installed $target"

$sizeKb = [int][math]::Ceiling((Get-Item -LiteralPath $target).Length / 1KB)

# Version from the binary, not from a constant: DisplayVersion is what Settings >
# Apps, Intune detection and support scripts compare (internal audit B4).
if (-not $Version) {
    $versionInfo = (Get-Item -LiteralPath $target).VersionInfo
    if ([string]::IsNullOrWhiteSpace($versionInfo.ProductVersion)) {
        throw "volundex.exe at $target has no VERSIONINFO ProductVersion, so the uninstall entry would carry no usable version. Rebuild it (scripts\build.ps1)."
    }
    $Version = $versionInfo.ProductVersion.Trim()
}

# ---------------------------------------------------------------------------
# Uninstaller (generated next to the exe, so the uninstall entry works even if
# the repository is deleted)
# ---------------------------------------------------------------------------

$uninstallerPath = Join-Path $InstallDir 'uninstall.ps1'
$template = @'
# Volundex uninstaller (generated by install.ps1)
$ErrorActionPreference = 'Stop'

$installDir = '__INSTALL_DIR__'
$regKey = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Uninstall\Volundex'

# Remove the user PATH entry, if present.
$current = [Environment]::GetEnvironmentVariable('Path', 'User')
if ($current) {
    $needle = $installDir.TrimEnd('\')
    $kept = @()
    foreach ($part in ($current -split ';')) {
        if (-not $part) { continue }
        if ($part.TrimEnd('\') -ieq $needle) { continue }
        $kept += $part
    }
    [Environment]::SetEnvironmentVariable('Path', ($kept -join ';'), 'User')
}

# Remove the uninstall entry.
if (Test-Path -LiteralPath $regKey) {
    Remove-Item -LiteralPath $regKey -Recurse -Force
}

# Remove the Explorer context menu, if this user turned it on.
foreach ($key in @('HKCU:\Software\Classes\Directory\shell\Volundex',
                   'HKCU:\Software\Classes\Directory\Background\shell\Volundex')) {
    if (Test-Path -LiteralPath $key) {
        Remove-Item -LiteralPath $key -Recurse -Force -ErrorAction SilentlyContinue
    }
}

# Delete the install directory after this process exits, because this script
# is running from inside it.
$command = 'timeout /t 2 /nobreak >nul & rd /s /q "' + $installDir + '"'
Start-Process -FilePath $env:ComSpec -ArgumentList '/c', $command -WindowStyle Hidden

Write-Host 'Volundex uninstalled.'
'@

$uninstaller = $template.Replace('__INSTALL_DIR__', $InstallDir)
Set-Content -LiteralPath $uninstallerPath -Value $uninstaller -Encoding ASCII
Write-Host "Wrote $uninstallerPath"

# ---------------------------------------------------------------------------
# PATH and Add/Remove Programs entry
# ---------------------------------------------------------------------------

Add-UserPathEntry -Directory $InstallDir

if (-not (Test-Path -LiteralPath $RegKey)) {
    New-Item -Path $RegKey -Force | Out-Null
}

$uninstallString = 'powershell.exe -NoProfile -ExecutionPolicy Bypass -File "{0}"' -f $uninstallerPath

$properties = [ordered]@{
    DisplayName     = 'Volundex'
    DisplayVersion  = $Version
    Publisher       = 'The Volundex Authors'
    DisplayIcon     = $target
    InstallLocation = $InstallDir
    UninstallString = $uninstallString
    EstimatedSize   = $sizeKb
    NoModify        = 1
    NoRepair        = 1
}

foreach ($name in $properties.Keys) {
    $value = $properties[$name]
    $type = if ($value -is [int]) { 'DWord' } else { 'String' }
    New-ItemProperty -Path $RegKey -Name $name -Value $value -PropertyType $type -Force | Out-Null
}

Write-Host "Registered uninstall entry under $RegKey"

if ($ContextMenu) {
    Write-Host 'Shell integration: adding "Analyse with Volundex" to the right-click menu for this user...'
    Register-ContextMenu -ExePath $target
    Write-Host '  [ok] both HKCU keys exist and run this install'
} else {
    Write-Host 'Shell integration: not requested (-ContextMenu is opt-in); nothing was registered.'
}

Write-Host ''
Write-Host 'Volundex is installed. Open a new terminal, then try:'
Write-Host '  volundex --version'
Write-Host '  volundex serve --open'
Write-Host ''
Write-Host 'Uninstall from Settings > Apps, or run:'
Write-Host "  powershell -NoProfile -ExecutionPolicy Bypass -File `"$uninstallerPath`""
