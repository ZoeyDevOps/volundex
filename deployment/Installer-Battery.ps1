# Volundex installer battery - elevated, unattended, every step logged.
# Covers: machine PATH invariance, MSI fresh install, repair, reinstall,
# uninstall, NSIS silent install/uninstall, and the in-use (locked exe) case.
$ErrorActionPreference = 'Continue'
$root  = Split-Path -Parent $PSScriptRoot   # the project folder, wherever it is
$msi   = Join-Path $root 'dist\volundex-1.0.0.msi'
$setup = Join-Path $root 'dist\volundex-setup-1.0.0.exe'
$log   = Join-Path $env:TEMP 'volundex-installer-battery.log'
$inst  = Join-Path $env:ProgramFiles 'Volundex'
$exe   = Join-Path $inst 'volundex.exe'
$probe = Join-Path $env:TEMP 'volundex-msi-probe.txt'
$pass = 0; $fail = 0

function Say($s) { $s | Tee-Object -FilePath $log -Append }
function Check($name, $ok, $detail) {
  if ($ok) { $script:pass++; Say "PASS  $name  $detail" }
  else     { $script:fail++; Say "FAIL  $name  $detail" }
}
function MachinePathRaw {
  (Get-ItemProperty 'HKLM:\SYSTEM\CurrentControlSet\Control\Session Manager\Environment' -Name Path).Path
}
function MachinePathKind {
  (Get-Item 'HKLM:\SYSTEM\CurrentControlSet\Control\Session Manager\Environment').GetValueKind('Path')
}

Set-Content -Path $log -Value ("Volundex installer battery " + (Get-Date -Format o)) -Encoding UTF8
Say ("elevated = " + ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator))

# ---------------------------------------------------------------- pre-state
$path0 = MachinePathRaw
$kind0 = MachinePathKind
Say ("pre PATH kind=$kind0 length=" + $path0.Length)
if (Test-Path $inst) { Say 'pre-existing Program Files\Volundex present; removing first'; & msiexec /x $msi /qn | Out-Null; Start-Sleep 3 }

# ------------------------------------------------------------ 1 MSI install
$p = Start-Process msiexec -ArgumentList @('/i', "`"$msi`"", '/qn', '/norestart', '/l*v', "`"$probe`"") -Wait -PassThru
Check 'msi fresh install exit 0' ($p.ExitCode -eq 0) ("exit=" + $p.ExitCode)
Check 'exe installed'            (Test-Path $exe) $exe
if (Test-Path $exe) {
  $v = (& $exe --version) 2>&1
  Check 'installed exe runs'     ($LASTEXITCODE -eq 0 -and $v -match '1\.0\.0') $v
  $h0 = (Get-FileHash $exe -Algorithm SHA256).Hash.Substring(0,16)
  Say ("installed exe sha " + $h0)
}
$path1 = MachinePathRaw
Check 'machine PATH unchanged by install' ($path1 -eq $path0) ("len " + $path1.Length + " vs " + $path0.Length)
Check 'machine PATH kind preserved'       ((MachinePathKind) -eq $kind0) (MachinePathKind)

$arp = Get-ItemProperty 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\{7F37B45B-BE11-58D8-BC78-A21C1AE2E6F3}' -ErrorAction SilentlyContinue
Check 'ARP entry present'        ($null -ne $arp) $arp.DisplayName
if ($arp) {
  Check 'ARP NoModify absent'    ($null -eq $arp.NoModify) ("NoModify=" + $arp.NoModify)
  Check 'ARP NoRepair absent'    ($null -eq $arp.NoRepair) ("NoRepair=" + $arp.NoRepair)
  Check 'ARP ModifyPath uses /I' ($arp.ModifyPath -match '/I') $arp.ModifyPath
}

# ----------------------------------------------- 2 in-use: reinstall while running
$proc = Start-Process $exe -ArgumentList @('serve','--port','8899','--token','bt') -PassThru
Start-Sleep 2
$p = Start-Process msiexec -ArgumentList @('/i', "`"$msi`"", '/qn', '/norestart') -Wait -PassThru
Check 'reinstall while exe running' ($p.ExitCode -eq 0 -or $p.ExitCode -eq 3010) ("exit=" + $p.ExitCode)
Stop-Process -Id $proc.Id -Force -ErrorAction SilentlyContinue

# ----------------------------------------------------------------- 3 repair
Add-Content -Path $exe -Value 'CORRUPT' -Encoding ASCII -ErrorAction SilentlyContinue
try { Add-Content -Path $exe -Value 'CORRUPT' } catch { Say ("corrupt attempt: " + $_.Exception.Message) }
$p = Start-Process msiexec -ArgumentList @('/fa', "`"$msi`"", '/qn', '/norestart') -Wait -PassThru
Check 'repair (reinstall all files) exit 0' ($p.ExitCode -eq 0) ("exit=" + $p.ExitCode)
if (Test-Path $exe) {
  $h1 = (Get-FileHash $exe -Algorithm SHA256).Hash.Substring(0,16)
  Check 'repair restored the binary' ($h1 -eq $h0) ($h1 + ' vs ' + $h0)
}

# ------------------------------------------------------------- 4 uninstall
$p = Start-Process msiexec -ArgumentList @('/x', "`"$msi`"", '/qn', '/norestart') -Wait -PassThru
Check 'msi uninstall exit 0' ($p.ExitCode -eq 0) ("exit=" + $p.ExitCode)
Check 'install dir removed'  (-not (Test-Path $inst)) $inst
$arp2 = Get-ItemProperty 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\{7F37B45B-BE11-58D8-BC78-A21C1AE2E6F3}' -ErrorAction SilentlyContinue
Check 'ARP entry removed'    ($null -eq $arp2) 'gone'
$path2 = MachinePathRaw
Check 'machine PATH byte-identical after uninstall' ($path2 -eq $path0) ("len " + $path2.Length)
Check 'machine PATH kind still ' + $kind0 ((MachinePathKind) -eq $kind0) (MachinePathKind)

# ---------------------------------------------------------------- 5 NSIS
$nsisDir = Join-Path $env:TEMP 'VolundexNsis'
$p = Start-Process $setup -ArgumentList @('/S', "/D=$nsisDir") -Wait -PassThru
Check 'nsis silent install exit 0' ($p.ExitCode -eq 0) ("exit=" + $p.ExitCode)
$nsisExe = Join-Path $nsisDir 'volundex.exe'
Check 'nsis installed exe'         (Test-Path $nsisExe) $nsisExe
$un = Join-Path $nsisDir 'uninstall.exe'
if (Test-Path $un) {
  $p = Start-Process $un -ArgumentList @('/S') -Wait -PassThru
  Start-Sleep 2
  Check 'nsis silent uninstall exit 0' ($p.ExitCode -eq 0) ("exit=" + $p.ExitCode)
  Check 'nsis dir removed'             (-not (Test-Path $nsisExe)) $nsisDir
} else { Say 'NOTE  nsis uninstaller not found' }
Check 'machine PATH still untouched'  ((MachinePathRaw) -eq $path0) 'nsis uses per-user PATH only'

# ---------------------------------------------------------------- 6 reinstall
$p = Start-Process msiexec -ArgumentList @('/i', "`"$msi`"", '/qn', '/norestart') -Wait -PassThru
Check 'final install for handover exit 0' ($p.ExitCode -eq 0) ("exit=" + $p.ExitCode)
Check 'handover exe present'              (Test-Path $exe) $exe

Say ''
Say ("RESULT " + $pass + " passed, " + $fail + " failed")
exit $(if ($fail -eq 0) { 0 } else { 1 })
