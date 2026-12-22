<#
.SYNOPSIS
    Intune install/uninstall wrapper for the per-machine Volundex installation.

.DESCRIPTION
    Runs deployment\Install-Volundex.ps1 or deployment\Uninstall-Volundex.ps1, writes a
    transcript where Intune's "Collect diagnostics" will pick it up, verifies the
    post-condition, and returns an exit code Intune understands.

    Exit codes:
        0     success (install verified, or uninstall verified / already absent)
        1603  fatal error - the transcript has the reason
        3010  never returned: Volundex installs no service, driver or filter driver,
              so it never sets reboot-pending. If Windows Installer reports 3010
              for a wrapper you wrote yourself, treat it as an anomaly.

    This wrapper does not modify the product, the registry or the PATH beyond what
    Install-Volundex.ps1 / Uninstall-Volundex.ps1 already do.

.PARAMETER Action
    Install or Uninstall.

.PARAMETER SourceDir
    Folder holding volundex.exe and the two deployment scripts. Defaults to the
    script's own folder (which is how Intune lays out the .intunewin payload).

.PARAMETER NoPath
    Do not touch the machine PATH. Recommended default for fleet deployment: a
    machine-wide PATH edit is a configuration-baseline change on most estates.
    The All Users Start Menu shortcut still works without it.

.PARAMETER ContextMenu
    Opt-in, default off. Adds "Analyse with Volundex" to the Explorer right-click
    menu for every user (HKLM\Software\Classes) through Install-Volundex.ps1
    -ContextMenu. When the switch is absent the installer leaves whatever the
    previous install recorded, so re-running an app definition that does not
    mention it neither adds nor silently removes the menu.

.EXAMPLE
    powershell.exe -NoProfile -ExecutionPolicy Bypass -File "Invoke-VolundexIntune.ps1" -Action Install -NoPath

.EXAMPLE
    powershell.exe -NoProfile -ExecutionPolicy Bypass -File "Invoke-VolundexIntune.ps1" -Action Install -ContextMenu

.NOTES
    Part of the Volundex enterprise deployment pack. Apache-2.0.
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [ValidateSet('Install', 'Uninstall')]
    [string]$Action,

    [string]$SourceDir = '',

    [switch]$NoPath,

    [switch]$ContextMenu
)

$ErrorActionPreference = 'Stop'

# $PSScriptRoot is not reliably populated inside a param() default when the script
# is started with -File, so resolve it after binding.
if (-not $SourceDir) {
    $SourceDir = if ($PSScriptRoot) { $PSScriptRoot } else { (Get-Location).Path }
}

# ---------------------------------------------------------------- logging
# Prefer the Intune Management Extension log folder: "Collect diagnostics" from
# the Intune portal zips it, so the transcript reaches support without a remote
# session. Fall back to TEMP when the agent is not installed (manual testing).
function Get-VolundexLogPath {
    param([string]$Action)
    $stamp = (Get-Date).ToUniversalTime().ToString('yyyyMMddTHHmmssZ')
    $candidates = @(
        (Join-Path $env:ProgramData 'Microsoft\IntuneManagementExtension\Logs'),
        (Join-Path $env:TEMP 'Volundex')
    )
    foreach ($dir in $candidates) {
        try {
            if (-not (Test-Path -LiteralPath $dir)) { New-Item -ItemType Directory -Path $dir -Force | Out-Null }
            return (Join-Path $dir ("Volundex-{0}-{1}.log" -f $Action, $stamp))
        } catch { continue }
    }
    return $null
}

$logPath = Get-VolundexLogPath -Action $Action
$transcript = $false
if ($logPath) {
    try { Start-Transcript -LiteralPath $logPath -Force | Out-Null; $transcript = $true } catch { }
}

# 64-bit view of Program Files even if a 32-bit PowerShell starts this script.
$programFiles = if ($env:ProgramW6432) { $env:ProgramW6432 } else { $env:ProgramFiles }
$installDir = Join-Path $programFiles 'Volundex'
$exe = Join-Path $installDir 'volundex.exe'
$uninstallKey = 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\Volundex'

$exitCode = 1603
try {
    Write-Output "Volundex Intune wrapper: Action=$Action SourceDir=$SourceDir InstallDir=$installDir NoPath=$NoPath"
    Write-Output "Log: $logPath"

    $identity = [Security.Principal.WindowsIdentity]::GetCurrent()
    $principal = New-Object Security.Principal.WindowsPrincipal($identity)
    if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
        throw "Not running elevated. Intune must run this app with Install behavior 'System'."
    }

    if ($Action -eq 'Install') {
        $installer = Join-Path $SourceDir 'Install-Volundex.ps1'
        if (-not (Test-Path -LiteralPath $installer)) { throw "Install-Volundex.ps1 not found in $SourceDir" }
        if (-not (Test-Path -LiteralPath (Join-Path $SourceDir 'volundex.exe'))) { throw "volundex.exe not found in $SourceDir" }

        # Run the installer in its own process: it ends with `exit N`, which would
        # otherwise terminate this wrapper before it can verify the result or
        # flush the transcript. The child's exit code is the contract.
        $childArgs = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', $installer,
                       '-SourceDir', $SourceDir, '-InstallDir', $installDir)
        if ($NoPath) { $childArgs += '-NoPath' }
        if ($ContextMenu) { $childArgs += '-ContextMenu' }
        $childOut = & powershell.exe @childArgs 2>&1
        $childCode = $LASTEXITCODE
        $childOut | ForEach-Object { Write-Output $_ }
        if ($childCode -ne 0) { throw "Install-Volundex.ps1 returned $childCode" }

        # Post-condition: file present, registered, version readable.
        if (-not (Test-Path -LiteralPath $exe)) { throw "Install completed but $exe is missing." }
        $entry = Get-ItemProperty -LiteralPath $uninstallKey -ErrorAction SilentlyContinue
        if (-not $entry -or -not $entry.DisplayVersion) { throw "Install completed but the HKLM uninstall entry is missing." }
        $hash = (Get-FileHash -LiteralPath $exe -Algorithm SHA256).Hash
        Write-Output "Verified: Volundex $($entry.DisplayVersion) at $exe"
        Write-Output "SHA256: $hash"
        $exitCode = 0
    }
    else {
        $uninstaller = Join-Path $SourceDir 'Uninstall-Volundex.ps1'
        if (-not (Test-Path -LiteralPath $uninstaller)) { throw "Uninstall-Volundex.ps1 not found in $SourceDir" }

        if (-not (Test-Path -LiteralPath $exe) -and -not (Test-Path -LiteralPath $uninstallKey)) {
            Write-Output 'Volundex is not installed; nothing to do.'
            $exitCode = 0
        }
        else {
            $childArgs = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', $uninstaller,
                           '-InstallDir', $installDir)
            $childOut = & powershell.exe @childArgs 2>&1
            $childCode = $LASTEXITCODE
            $childOut | ForEach-Object { Write-Output $_ }
            if ($childCode -ne 0) { throw "Uninstall-Volundex.ps1 returned $childCode" }

            if (Test-Path -LiteralPath $exe) { throw "Uninstall completed but $exe still exists." }
            if (Test-Path -LiteralPath $uninstallKey) { throw "Uninstall completed but the HKLM uninstall entry still exists." }
            Write-Output 'Verified: Volundex removed.'
            $exitCode = 0
        }
    }
}
catch {
    Write-Output "ERROR: $($_.Exception.Message)"
    Write-Output $_.ScriptStackTrace
    $exitCode = 1603
}
finally {
    if ($transcript) { try { Stop-Transcript | Out-Null } catch { } }
}

exit $exitCode
