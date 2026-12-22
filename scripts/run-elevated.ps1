#Requires -Version 5.1
<#
.SYNOPSIS
    Runs volundex elevated, so the fast MFT engine is available.

.DESCRIPTION
    MFT scanning needs a read handle on \\.\C:, which Windows only grants to
    an elevated process. This script relaunches build\volundex.exe through
    Start-Process -Verb RunAs, which shows the normal UAC consent prompt, with
    the same arguments you passed here.

    This is the only supported way to get the MFT engine: Volundex never
    elevates itself, never installs a service and never writes to HKLM.
    Without elevation it uses the unprivileged walker.

    With no arguments, starts `volundex serve --open`. The server asks the OS for
    a free TCP port and opens the browser at the port it actually bound, so two
    sessions on the same machine do not fight over 8787.

.PARAMETER Passthru
    Arguments forwarded to volundex.exe unchanged.

.EXAMPLE
    .\scripts\run-elevated.ps1

.EXAMPLE
    .\scripts\run-elevated.ps1 scan C:\ --engine mft --snapshot C:\Reports\c.volundex

.EXAMPLE
    .\scripts\run-elevated.ps1 bench C:\ --repeat 3
#>
[CmdletBinding()]
param(
    [Parameter(ValueFromRemainingArguments = $true)]
    [string[]]$Passthru
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

$RepoRoot = Split-Path -Parent $PSScriptRoot
$exe = Join-Path $RepoRoot 'build\volundex.exe'

if (-not (Test-Path -LiteralPath $exe)) {
    throw "volundex.exe not found at '$exe'. Build it first: .\scripts\build.ps1"
}

if (-not $Passthru -or $Passthru.Count -eq 0) {
    $Passthru = @('serve', '--open')
}

# Quote arguments that contain whitespace so Start-Process hands them to the
# child intact.
$quoted = @()
foreach ($arg in $Passthru) {
    if ($arg -match '[\s"]') {
        $quoted += '"' + ($arg -replace '"', '\"') + '"'
    }
    else {
        $quoted += $arg
    }
}
$argumentLine = $quoted -join ' '

$identity = [Security.Principal.WindowsIdentity]::GetCurrent()
$principal = New-Object Security.Principal.WindowsPrincipal($identity)
$alreadyAdmin = $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)

if ($alreadyAdmin) {
    Write-Host 'Already elevated; running directly.'
    & $exe @Passthru
    exit $LASTEXITCODE
}

Write-Host "Requesting elevation for: $exe $argumentLine"
try {
    Start-Process -FilePath $exe -ArgumentList $argumentLine -Verb RunAs | Out-Null
}
catch {
    throw "Elevation was refused or failed: $($_.Exception.Message) Volundex still runs unprivileged with --engine walk."
}
