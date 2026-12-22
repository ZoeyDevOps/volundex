# One-shot: remove any installed Volundex, install the stripped MSI, read ARP back.
$ErrorActionPreference = 'Continue'
$msi  = Join-Path (Split-Path -Parent $PSScriptRoot) 'dist\volundex-1.0.0.msi'
$code = '{7F37B45B-BE11-58D8-BC78-A21C1AE2E6F3}'
$log  = Join-Path $env:TEMP 'volundex-install-verify.log'
$pass = 0; $fail = 0
function Say($s) { Add-Content -Path $log -Value $s -Encoding UTF8 }
function Check($n, $ok, $d) { if ($ok) { $script:pass++; Say "PASS  $n  $d" } else { $script:fail++; Say "FAIL  $n  $d" } }

Set-Content -Path $log -Value ("install-verify " + (Get-Date -Format o)) -Encoding UTF8
Say ("elevated=" + ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator))

# 1. remove whatever is installed (x86 build from the Advanced experiment included)
$rc = (Start-Process msiexec -ArgumentList @('/x', $code, '/qn', '/norestart') -Wait -PassThru).ExitCode
Say "uninstall rc=$rc (1605 = was not installed)"
Start-Sleep 3
Check 'old install gone' (-not (Test-Path (Join-Path $env:ProgramFiles 'Volundex'))) 'Program Files'
Check 'x86 install gone' (-not (Test-Path (Join-Path ${env:ProgramFiles(x86)} 'Volundex'))) 'Program Files (x86)'

# 2. install the stripped package
$rc = (Start-Process msiexec -ArgumentList @('/i', "`"$msi`"", '/qn', '/norestart') -Wait -PassThru).ExitCode
Say "install rc=$rc"
Check 'install exit 0' ($rc -eq 0) "rc=$rc"

# 3. where did it land, and did it run
$pf   = Join-Path $env:ProgramFiles 'Volundex\volundex.exe'
$pf86 = Join-Path ${env:ProgramFiles(x86)} 'Volundex\volundex.exe'
$where = if (Test-Path $pf) { $pf } elseif (Test-Path $pf86) { $pf86 } else { '(not found)' }
Check 'installed under Program Files (x64)' (Test-Path $pf) $where
if (Test-Path $where) {
  Check 'installed exe runs' ((& $where --version) -match '1\.0\.0') (& $where --version)
}

# 4. the ARP contract, read straight from the registry
$k = Get-ItemProperty "HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\$code" -ErrorAction SilentlyContinue
Check 'ARP entry present' ($null -ne $k) $(if ($k) { $k.DisplayName } else { '(none)' })
$noMod  = if ($k) { $k.NoModify } else { '<no key>' }
$modPth = if ($k) { $k.ModifyPath } else { '<no key>' }
$sysCmp = if ($k) { $k.SystemComponent } else { '<no key>' }
Say ("  NoModify   = [" + $noMod + "]")
Say ("  ModifyPath = [" + $modPth + "]")
Say ("  SystemComponent = [" + $sysCmp + "]")
Check 'NoModify absent'          ($null -eq $noMod) ("[" + $noMod + "]")
Check 'ModifyPath uses /I'       ($modPth -match 'MsiExec\.exe /I') $modPth
Check 'SystemComponent not set'  ($null -eq $sysCmp) ("[" + $sysCmp + "]")

# 5. repair path actually works end to end
$canRepair = (Start-Process msiexec -ArgumentList @('/fa', $code, '/qn', '/norestart') -Wait -PassThru).ExitCode
Check 'msiexec /fa (Repair) exit 0' ($canRepair -eq 0) "rc=$canRepair"

Say ''
Say ("RESULT " + $pass + " passed, " + $fail + " failed")
exit $(if ($fail -eq 0) { 0 } else { 1 })
