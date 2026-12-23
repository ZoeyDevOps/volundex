# Volundex installer acceptance battery (enterprise), elevated, unattended.
# Covers every claim in docs/ENTERPRISE-INSTALL.md that needs a real install:
# cleanup of any previous install, silent install, PATH invariance, ARP contract,
# detection-rule values, INSTALLDIR override (Intune), repair, reinstall,
# uninstall cleanliness, NSIS silent round trip, and a handover install.
$ErrorActionPreference = 'Continue'
$root   = Split-Path -Parent $PSScriptRoot   # the project folder, wherever it is
$msi    = Join-Path $root 'dist\volundex-1.1.0.msi'
$setup  = Join-Path $root 'dist\volundex-setup-1.1.0.exe'
$payload = Join-Path $root 'build2\volundex.exe'
$sbom   = Join-Path $root 'dist\volundex-1.1.0.sbom.json'
$log    = Join-Path $env:TEMP 'volundex-battery3.log'
$pf     = Join-Path $env:ProgramFiles 'Volundex'
$pf86   = Join-Path ${env:ProgramFiles(x86)} 'Volundex'
$code   = '{A1D5ADE1-74E5-554F-86BB-EAC2276A4B11}'
$arpKey = "HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\$code"
$pass = 0; $fail = 0
function Say($s) { Add-Content -Path $log -Value $s -Encoding UTF8; Write-Host $s }
function Check($n, $ok, $d) { if ($ok) { $script:pass++; Say "PASS  $n  $d" } else { $script:fail++; Say "FAIL  $n  $d" } }
function RawPath { (Get-ItemProperty 'HKLM:\SYSTEM\CurrentControlSet\Control\Session Manager\Environment' -Name Path).Path }
function PathKind { (Get-Item 'HKLM:\SYSTEM\CurrentControlSet\Control\Session Manager\Environment').GetValueKind('Path') }
function Msi($a) { (Start-Process msiexec -ArgumentList $a -Wait -PassThru).ExitCode }
function Arp { Get-ItemProperty $arpKey -ErrorAction SilentlyContinue }
function ArpKeys { @(Get-ChildItem 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall' |
                     Where-Object { $_.PSChildName -eq $code -or $_.PSChildName -eq 'Volundex' }).Count }
# The prompt in the Start menu must be the 64-bit one, opened in the install folder.
function CheckPrompt($n, $dir) {
  $lnk = Join-Path $env:ProgramData 'Microsoft\Windows\Start Menu\Programs\Volundex\Volundex CLI.lnk'
  $l = if (Test-Path -LiteralPath $lnk) { (New-Object -ComObject WScript.Shell).CreateShortcut($lnk) }
  $to = if ($l) { $l.TargetPath + ' ' + $l.Arguments } else { 'MISSING' }
  Check "$n command prompt is the 64-bit one" ($l -and $l.TargetPath -eq "$env:SystemRoot\System32\cmd.exe") $to
  Check "$n command prompt opens the install folder" `
    ($l -and $l.Arguments -match '^/k cd /d "([^"]+)"$' -and $Matches[1].TrimEnd('\') -eq $dir.TrimEnd('\')) $to
}
function PkgInfo($p) {
  if (-not (Test-Path -LiteralPath $p)) { return @{ sha = 'MISSING'; bytes = -1 } }
  return @{ sha = (Get-FileHash -LiteralPath $p -Algorithm SHA256).Hash.ToLower();
            bytes = (Get-Item -LiteralPath $p).Length }
}

Set-Content -Path $log -Value ("battery3 " + (Get-Date -Format o)) -Encoding UTF8
# Provenance header: the exact package bytes this run installs and tests.
$utc      = (Get-Date).ToUniversalTime().ToString('yyyy-MM-ddTHH:mm:ssZ')
$pkgExe   = PkgInfo $payload
$pkgMsi   = PkgInfo $msi
$pkgSetup = PkgInfo $setup
$pkgSbom  = PkgInfo $sbom
Say ("PACKAGE-HEADER utc=" + $utc)
Say ("PACKAGE-HEADER build2\volundex.exe           sha256=" + $pkgExe.sha   + " bytes=" + $pkgExe.bytes)
Say ("PACKAGE-HEADER dist\volundex-1.1.0.msi       sha256=" + $pkgMsi.sha   + " bytes=" + $pkgMsi.bytes)
Say ("PACKAGE-HEADER dist\volundex-setup-1.1.0.exe sha256=" + $pkgSetup.sha + " bytes=" + $pkgSetup.bytes)
Say ("PACKAGE-HEADER dist\volundex-1.1.0.sbom.json sha256=" + $pkgSbom.sha  + " bytes=" + $pkgSbom.bytes)
$path0 = RawPath; $kind0 = PathKind
Say ("elevated=" + ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator))
Say ("pre: PATH kind=$kind0 len=" + $path0.Length)

# ---- 0. remove anything installed, including the x86 leftover -------------
$rc = Msi @('/x', $code, '/qn', '/norestart'); Say "cleanup uninstall rc=$rc"
Start-Sleep 3
if (Test-Path $pf86) { Say "NOTE  x86 leftover still present at $pf86" }
Check 'no install under Program Files'      (-not (Test-Path $pf)) $pf
Check 'no install under Program Files x86'  (-not (Test-Path $pf86)) $pf86
Check 'no ARP entry before install'         ($null -eq (Arp)) $arpKey

# ---- 1. silent install ----------------------------------------------------
$rc = Msi @('/i', "`"$msi`"", '/qn', '/norestart', '/l*v', "`"$env:TEMP\volundex-install-v.log`"")
Check 'silent install exit 0' ($rc -eq 0) "rc=$rc"
Check 'exe under Program Files (x64)' (Test-Path (Join-Path $pf 'volundex.exe')) $pf
Check 'not installed under x86' (-not (Test-Path $pf86)) $pf86
CheckPrompt 'msi' $pf
if (Test-Path (Join-Path $pf 'volundex.exe')) {
  $v = (& (Join-Path $pf 'volundex.exe') --version) 2>&1
  Check 'installed exe runs' ($v -match '1\.1\.0') $v
}
Check 'machine PATH unchanged' ((RawPath) -eq $path0) ("len " + (RawPath).Length)
Check 'machine PATH kind kept' ((PathKind) -eq $kind0) (PathKind)

# ---- 2. ARP contract + detection-rule values ------------------------------
$a = Arp
Check 'exactly one ARP entry'   ((ArpKeys) -eq 1) ("count=" + (ArpKeys))
Check 'DisplayName is Volundex'   ($a.DisplayName -eq 'Volundex') $a.DisplayName
Check 'DisplayVersion 1.1.0'    ($a.DisplayVersion -eq '1.1.0') $a.DisplayVersion
Check 'NoModify absent'         ($null -eq $a.NoModify) ("[" + $a.NoModify + "]")
Check 'NoRepair absent'         ($null -eq $a.NoRepair) ("[" + $a.NoRepair + "]")
Check 'ModifyPath is /I'        ($a.ModifyPath -match 'MsiExec\.exe /I') $a.ModifyPath
Check 'SystemComponent absent'  ($null -eq $a.SystemComponent) ("[" + $a.SystemComponent + "]")
Check 'InstallLocation set'     (-not [string]::IsNullOrEmpty($a.InstallLocation)) $a.InstallLocation

# ---- 3. repair restores a damaged binary ----------------------------------
$exe = Join-Path $pf 'volundex.exe'
$h0 = (Get-FileHash $exe -Algorithm SHA256).Hash.Substring(0,16)
try { Add-Content -Path $exe -Value 'CORRUPT' -Encoding ASCII } catch { Say ("corrupt: " + $_.Exception.Message) }
Check 'file really was damaged' ((Get-FileHash $exe).Hash.Substring(0,16) -ne $h0) ''
$rc = Msi @('/fa', $code, '/qn', '/norestart')
Check 'repair exit 0' ($rc -eq 0) "rc=$rc"
Check 'repair restored the exact binary' ((Get-FileHash $exe).Hash.Substring(0,16) -eq $h0) ''

# ---- 4. reinstall over the top keeps one entry ---------------------------
$rc = Msi @('/i', "`"$msi`"", '/qn', '/norestart')
Check 'reinstall exit 0' ($rc -eq 0) "rc=$rc"
Check 'still one ARP entry' ((ArpKeys) -eq 1) ("count=" + (ArpKeys))

# ---- 5. uninstall is clean -----------------------------------------------
$rc = Msi @('/x', $code, '/qn', '/norestart')
Check 'uninstall exit 0' ($rc -eq 0) "rc=$rc"
Start-Sleep 2
Check 'install dir removed' (-not (Test-Path $pf)) $pf
Check 'ARP entry removed'   (-not (Test-Path $arpKey)) $arpKey
Check 'PATH byte-identical after uninstall' ((RawPath) -eq $path0) ("len " + (RawPath).Length)
Check 'PATH kind still ' + $kind0 ((PathKind) -eq $kind0) (PathKind)

# ---- 6. INSTALLDIR override (what Intune passes) -------------------------
$alt = Join-Path $env:TEMP 'VolundexAlt'
$rc = Msi @('/i', "`"$msi`"", '/qn', '/norestart', "INSTALLDIR=`"$alt`"")
$altExe = Join-Path $alt 'volundex.exe'
$landed = if (Test-Path $altExe) { 'temp' } elseif (Test-Path (Join-Path $pf 'volundex.exe')) { 'programfiles' } else { 'nowhere' }
Say ("INSTALLDIR override rc=$rc landed=$landed")
if ($landed -eq 'temp') { Check 'INSTALLDIR override honoured' $true $alt }
else { Check 'INSTALLDIR override honoured' $false ("landed=$landed - the MSI ignored the public property") }
$rc = Msi @('/x', $code, '/qn', '/norestart'); Say "override uninstall rc=$rc"
Start-Sleep 2

# ---- 7. NSIS silent round trip -------------------------------------------
$nsis = Join-Path $env:TEMP 'VolundexNsis3'
$p = Start-Process $setup -ArgumentList @('/S', "/D=$nsis") -Wait -PassThru
Check 'nsis silent install exit 0' ($p.ExitCode -eq 0) ("rc=" + $p.ExitCode)
$nx = Join-Path $nsis 'volundex.exe'
Check 'nsis exe present' (Test-Path $nx) $nx
CheckPrompt 'nsis' $nsis
$un = Join-Path $nsis 'uninstall.exe'
if (Test-Path $un) {
  $p = Start-Process $un -ArgumentList @('/S') -Wait -PassThru
  Start-Sleep 2
  Check 'nsis silent uninstall exit 0' ($p.ExitCode -eq 0) ("rc=" + $p.ExitCode)
  Check 'nsis exe gone' (-not (Test-Path $nx)) $nsis
} else { Say 'NOTE  nsis uninstaller not found' }
Check 'machine PATH untouched by nsis' ((RawPath) -eq $path0) ''

# ---- 8. handover install --------------------------------------------------
$rc = Msi @('/i', "`"$msi`"", '/qn', '/norestart')
Check 'handover install exit 0' ($rc -eq 0) "rc=$rc"
Check 'handover exe present' (Test-Path (Join-Path $pf 'volundex.exe')) $pf

Say ''
$endExe   = PkgInfo $payload
$endMsi   = PkgInfo $msi
$endSetup = PkgInfo $setup
$endSbom  = PkgInfo $sbom
if (($endExe.sha -ne $pkgExe.sha) -or ($endMsi.sha -ne $pkgMsi.sha) -or
    ($endSetup.sha -ne $pkgSetup.sha) -or ($endSbom.sha -ne $pkgSbom.sha)) {
  Say 'NOTE package files changed while the battery was running'
}
Say ("PACKAGE sha256 exe=" + $endExe.sha + " msi=" + $endMsi.sha + " setup=" + $endSetup.sha + " sbom=" + $endSbom.sha)
Say ("PACKAGE bytes exe=" + $endExe.bytes + " msi=" + $endMsi.bytes + " setup=" + $endSetup.bytes + " sbom=" + $endSbom.bytes)
Say ("RESULT " + $pass + " passed, " + $fail + " failed")
exit $(if ($fail -eq 0) { 0 } else { 1 })
