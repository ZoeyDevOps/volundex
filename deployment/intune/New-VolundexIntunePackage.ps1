<#
.SYNOPSIS
    Builds the .intunewin package for the per-machine Volundex app.

.DESCRIPTION
    Wraps the Microsoft Win32 Content Prep Tool: validates the payload, runs
    IntuneWinAppUtil with -c/-s/-o, verifies the output, and prints the exact
    values to paste into the Intune app wizard.

    The .intunewin is the version: keep the output file with the build it came
    from, and never overwrite it in place.

.PARAMETER SourceDir
    Flat folder containing volundex.exe, VolundexApp.exe, Install-Volundex.ps1,
    Uninstall-Volundex.ps1, Detect-Volundex.ps1, LICENSE, NOTICE and the setup file
    named by -SetupFile. Every one of them is required: VolundexApp.exe is the
    All Users Start Menu shortcut's target, so a payload without it installs an app
    whose primary entry point is dead.

.PARAMETER SetupFile
    Entry point inside SourceDir. Default: Invoke-VolundexIntune.ps1.

.PARAMETER IntuneWinAppUtil
    Path to IntuneWinAppUtil.exe from the Microsoft Win32 Content Prep Tool.

.PARAMETER OutDir
    Output folder for the .intunewin.

.EXAMPLE
    .\New-VolundexIntunePackage.ps1 -SourceDir C:\pkg\Volundex -IntuneWinAppUtil C:\Tools\IntuneWinAppUtil.exe
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][string]$SourceDir,
    [string]$SetupFile = 'Invoke-VolundexIntune.ps1',
    [string]$IntuneWinAppUtil = 'C:\Tools\IntuneWinAppUtil.exe',
    [string]$OutDir = (Join-Path (Get-Location) 'out')
)

$ErrorActionPreference = 'Stop'

if (-not (Test-Path -LiteralPath $SourceDir -PathType Container)) { throw "SourceDir not found: $SourceDir" }
if (-not (Test-Path -LiteralPath $IntuneWinAppUtil -PathType Leaf)) { throw "IntuneWinAppUtil.exe not found: $IntuneWinAppUtil" }

$setupPath = Join-Path $SourceDir $SetupFile
if (-not (Test-Path -LiteralPath $setupPath -PathType Leaf)) { throw "Setup file not found in SourceDir: $setupPath" }

$required = @($SetupFile, 'volundex.exe', 'VolundexApp.exe', 'LICENSE', 'NOTICE', 'Install-Volundex.ps1', 'Uninstall-Volundex.ps1', 'Detect-Volundex.ps1')
$missing = @($required | Where-Object { -not (Test-Path -LiteralPath (Join-Path $SourceDir $_) -PathType Leaf) })
if ($missing.Count -gt 0) { throw "Payload incomplete. Missing: $($missing -join ', ')" }

New-Item -ItemType Directory -Path $OutDir -Force | Out-Null

Write-Output "Payload:  $SourceDir"
Write-Output "Setup:    $SetupFile"
Write-Output "Output:   $OutDir"
Write-Output ''
Write-Output 'Payload hashes (record these in the change ticket):'
Get-ChildItem -LiteralPath $SourceDir -File | Sort-Object Name | ForEach-Object {
    '{0,-28} {1,10}  {2}' -f $_.Name, $_.Length, (Get-FileHash -LiteralPath $_.FullName -Algorithm SHA256).Hash
}

Write-Output ''
Write-Output 'Running IntuneWinAppUtil...'
& $IntuneWinAppUtil -c $SourceDir -s $SetupFile -o $OutDir -q
if ($LASTEXITCODE -ne 0) { throw "IntuneWinAppUtil failed with exit code $LASTEXITCODE" }

$base = [IO.Path]::GetFileNameWithoutExtension($SetupFile)
$out  = Join-Path $OutDir "$base.intunewin"
if (-not (Test-Path -LiteralPath $out)) { throw "Expected output not produced: $out" }

Write-Output ''
Write-Output "Built: $out"
Write-Output ("Size : {0:N0} bytes" -f (Get-Item -LiteralPath $out).Length)
Write-Output ("SHA256: {0}" -f (Get-FileHash -LiteralPath $out -Algorithm SHA256).Hash)
Write-Output ''
Write-Output 'Intune app configuration:'
Write-Output '  Install command   : powershell.exe -NoProfile -ExecutionPolicy Bypass -File "Invoke-VolundexIntune.ps1" -Action Install -NoPath'
Write-Output '  Uninstall command : powershell.exe -NoProfile -ExecutionPolicy Bypass -File "Invoke-VolundexIntune.ps1" -Action Uninstall'
Write-Output '  Install behavior  : System'
Write-Output '  Restart behavior  : No specific action'
Write-Output '  Requirements      : x64, Windows 10 21H2 (10.0.19044) or later'
Write-Output '  Detection         : custom script (HKLM DisplayVersion + SHA256), see deployment\README.md "Detection rules"'
