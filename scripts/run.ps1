#Requires -Version 5.1
<#
.SYNOPSIS
    Runs build\volundex.exe, defaulting to the local web UI.

.DESCRIPTION
    With no arguments, starts `volundex serve --open` and blocks until the server
    exits (Ctrl+C). The port is chosen by the OS and printed, so a second session
    does not collide with the first. Any arguments are passed through to volundex
    unchanged.

.PARAMETER Passthru
    Arguments forwarded to volundex.exe.

.EXAMPLE
    .\scripts\run.ps1

.EXAMPLE
    .\scripts\run.ps1 scan C:\Users --engine walk --human

.EXAMPLE
    .\scripts\run.ps1 serve --port 9000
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

Write-Verbose "Running: $exe $($Passthru -join ' ')"
& $exe @Passthru
exit $LASTEXITCODE
