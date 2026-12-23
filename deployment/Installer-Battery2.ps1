# Volundex installer battery v2 - every phase guarded, results appended to a log.
$ErrorActionPreference = 'Continue'
$root  = Split-Path -Parent $PSScriptRoot   # the project folder, wherever it is
$msi   = Join-Path $root 'dist\volundex-1.1.0.msi'
$setup = Join-Path $root 'dist\volundex-setup-1.1.0.exe'
$log   = Join-Path $env:TEMP 'volundex-battery2.log'
$inst  = Join-Path $env:ProgramFiles 'Volundex'
$exe   = Join-Path $inst 'volundex.exe'
$code  = '{A1D5ADE1-74E5-554F-86BB-EAC2276A4B11}'
$arpKey = "HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\$code"
$legacy = 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\Volundex'
$pass = 0; $fail = 0
function Say($s) { Add-Content -Path $log -Value $s -Encoding UTF8 }
function Check($n, $ok, $d) { if ($ok) { $script:pass++; Say "PASS  $n  $d" } else { $script:fail++; Say "FAIL  $n  $d" } }
function RawPath { (Get-ItemProperty 'HKLM:\SYSTEM\CurrentControlSet\Control\Session Manager\Environment' -Name Path).Path }
function PathKind { (Get-Item 'HKLM:\SYSTEM\CurrentControlSet\Control\Session Manager\Environment').GetValueKind('Path') }
function Msi($args_) { $p = Start-Process msiexec -ArgumentList $args_ -Wait -PassThru; return $p.ExitCode }

Set-Content -Path $log -Value ("battery2 " + (Get-Date -Format o)) -Encoding UTF8
$path0 = RawPath; $kind0 = PathKind
Say ("pre PATH kind=$kind0 len=" + $path0.Length + " elevated=" + ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator))

try {
  if (Test-Path $inst) {  $rc = Msi @('/x', $code, '/qn', '/norestart'); Start-Sleep 3; Say "phase0 uninstall rc=$rc" }
  if (Test-Path $legacy) { Remove-Item $legacy -Recurse -Force -ErrorAction SilentlyContinue }
} catch { Say ("phase0 error: " + $_.Exception.Message) }

try {
  $rc = Msi @('/i', "`"$msi`"", '/qn', '/norestart', '/l*v', "`"$env:TEMP\volundex-msi2.log`"")
  Check 'fresh install exit 0' ($rc -eq 0) "rc=$rc"
  Check 'exe present' (Test-Path $exe) $exe
  if (Test-Path $exe) {
    $sha = (Get-FileHash $exe -Algorithm SHA256).Hash.Substring(0,16)
    Check 'installed binary is the current build' ($sha -eq 'A421F582F3AA4B82') $sha
    $v = (& $exe --version) 2>&1
    Check 'installed exe runs' ($v -match '1\.1\.0') $v
  }
  Check 'PATH unchanged' ((RawPath) -eq $path0) ("len " + (RawPath).Length)
  Check 'PATH kind kept' ((PathKind) -eq $kind0) (PathKind)
} catch { Say ("phase1 error: " + $_.Exception.Message) }

try {
  $keys = @(Get-ChildItem 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall' |
            Where-Object { $_.PSChildName -eq $code -or $_.PSChildName -eq 'Volundex' })
  Check 'exactly one ARP entry' ($keys.Count -eq 1) ("count=" + $keys.Count)
  $p = Get-ItemProperty $arpKey -ErrorAction SilentlyContinue
  Check 'NoModify absent'  ($null -eq $p.NoModify) ("NoModify=" + $p.NoModify)
  Check 'NoRepair absent'  ($null -eq $p.NoRepair) ("NoRepair=" + $p.NoRepair)
  Check 'ModifyPath uses /I' ($p.ModifyPath -match '/I') $p.ModifyPath
  Check 'UninstallString uses /X' ($p.UninstallString -match '/X') $p.UninstallString
  Check 'SystemComponent not set' ($null -eq $p.SystemComponent) ("sc=" + $p.SystemComponent)
  Check 'DisplayName present' ($p.DisplayName -eq 'Volundex') $p.DisplayName
} catch { Say ("phase2 error: " + $_.Exception.Message) }

try {
  $h0 = (Get-FileHash $exe -Algorithm SHA256).Hash.Substring(0,16)
  try { Add-Content -Path $exe -Value 'CORRUPT' -Encoding ASCII } catch { Say ("corrupt write: " + $_.Exception.Message) }
  $hBad = (Get-FileHash $exe -Algorithm SHA256).Hash.Substring(0,16)
  Check 'file was actually damaged' ($hBad -ne $h0) $hBad
  $rc = Msi @('/fa', $code, '/qn', '/norestart')
  Check 'repair exit 0' ($rc -eq 0) "rc=$rc"
  $h1 = (Get-FileHash $exe -Algorithm SHA256).Hash.Substring(0,16)
  Check 'repair restored the exact binary' ($h1 -eq $h0) ($h1 + ' vs ' + $h0)
} catch { Say ("phase3 error: " + $_.Exception.Message) }

try {
  $rc = Msi @('/i', "`"$msi`"", '/qn', '/norestart')
  Check 'reinstall exit 0' ($rc -eq 0) "rc=$rc"
  $n = @(Get-ChildItem 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall' | Where-Object { $_.PSChildName -eq $code -or $_.PSChildName -eq 'Volundex' }).Count
  Check 'still one ARP entry' ($n -eq 1) ("count=" + $n)
} catch { Say ("phase4 error: " + $_.Exception.Message) }

try {
   $rc = Msi @('/x', $code, '/qn', '/norestart')
  Check 'uninstall exit 0' ($rc -eq 0) "rc=$rc"
  Start-Sleep 2
  Check 'install dir removed' (-not (Test-Path $inst)) $inst
  Check 'ARP entry removed' (-not (Test-Path $arpKey)) $arpKey
  Check 'no legacy key left' (-not (Test-Path $legacy)) $legacy
  Check 'PATH byte-identical after uninstall' ((RawPath) -eq $path0) ("len " + (RawPath).Length)
  Check 'PATH kind still ' + $kind0 ((PathKind) -eq $kind0) (PathKind)
} catch { Say ("phase5 error: " + $_.Exception.Message) }

try {
  $dir = Join-Path $env:TEMP 'VolundexNsis'
  if (Test-Path $dir) { Remove-Item $dir -Recurse -Force -ErrorAction SilentlyContinue }
  $p = Start-Process $setup -ArgumentList @('/S', "/D=$dir") -Wait -PassThru
  Check 'nsis silent install exit 0' ($p.ExitCode -eq 0) ("rc=" + $p.ExitCode)
  $nx = Join-Path $dir 'volundex.exe'
  Check 'nsis exe present' (Test-Path $nx) $nx
  $un = Join-Path $dir 'uninstall.exe'
  if (Test-Path $un) {
    $p = Start-Process $un -ArgumentList @('/S') -Wait -PassThru
    Start-Sleep 2
    Check 'nsis silent uninstall exit 0' ($p.ExitCode -eq 0) ("rc=" + $p.ExitCode)
    Check 'nsis exe gone' (-not (Test-Path $nx)) $dir
  } else { Say 'NOTE  nsis uninstaller absent' }
  Check 'machine PATH untouched by nsis' ((RawPath) -eq $path0) ''
} catch { Say ("phase6 error: " + $_.Exception.Message) }

try {
  $rc = Msi @('/i', "`"$msi`"", '/qn', '/norestart')
  Check 'handover install exit 0' ($rc -eq 0) "rc=$rc"
  Check 'handover exe present' (Test-Path $exe) $exe
} catch { Say ("phase7 error: " + $_.Exception.Message) }

Say ''
Say ("RESULT " + $pass + " passed, " + $fail + " failed")
exit $(if ($fail -eq 0) { 0 } else { 1 })
