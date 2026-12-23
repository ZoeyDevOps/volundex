# Updates Volundex 1.0.0 to this version with the real packages of 1.0.0, as administrator, unattended.
#
#   powershell -ExecutionPolicy Bypass -File deployment\Elevated-Update.ps1 -Previous <folder with the 1.0.0 packages>
#
# It installs and removes Volundex, so use a test computer. It refuses to start when Volundex is already installed.
#   MSI over MSI, setup over setup    one entry stays, the new files are in place, chosen options and saved scans are kept
#   MSI over setup, setup over MSI    refused, nothing changed
#   1.0.0 over this version           refused by Windows Installer, nothing changed
param([Parameter(Mandatory = $true)][string]$Previous)
$ErrorActionPreference = 'Continue'
$root    = Split-Path -Parent $PSScriptRoot
$newMsi  = Join-Path $root 'dist\volundex-1.1.0.msi'
$newSet  = Join-Path $root 'dist\volundex-setup-1.1.0.exe'
$payload = Join-Path $root 'build2\volundex.exe'
$Previous = [IO.Path]::Combine((Get-Location).Path, $Previous)
$oldMsi  = Join-Path $Previous 'volundex-1.0.0.msi'
$oldSet  = Join-Path $Previous 'volundex-setup-1.0.0.exe'
$oldExe  = '4ddd3677c43992ef30a8cd0f41228012b668a1f84b09bd247f8d0ab3fae0f4e2'
$want    = @{ $oldMsi = '78b1a73072de2d9534d7bea8f01f612592bbf0b80d77a134a02f06392bb3d44a'
              $oldSet = 'e3c846d808954dcd941af1f0bfb5030719e699053d4649cc75f9a89bac09f568' }
$oldCode = '{7F37B45B-BE11-58D8-BC78-A21C1AE2E6F3}'
$newCode = '{A1D5ADE1-74E5-554F-86BB-EAC2276A4B11}'
$family  = '{F707E891-D18F-4C33-803E-E0BF16A31C2E}'
$arpRoot = 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall'
$pf      = Join-Path $env:ProgramFiles 'Volundex'
$exe     = Join-Path $pf 'volundex.exe'
$menu    = Join-Path $env:ProgramData 'Microsoft\Windows\Start Menu\Programs\Volundex'
$log     = Join-Path $env:TEMP 'volundex-elevated-update.log'
$pass = 0; $fail = 0
function Say($s) { Add-Content -Path $log -Value $s -Encoding UTF8; Write-Host $s }
function Check($n, $ok, $d) { if ($ok) { $script:pass++; Say "PASS  $n  $d" } else { $script:fail++; Say "FAIL  $n  $d" } }
function Finish { Say "RESULT $pass passed, $fail failed"; if ($fail) { exit 1 } else { exit 0 } }
function Sha($p) { if (Test-Path -LiteralPath $p) { (Get-FileHash -LiteralPath $p -Algorithm SHA256).Hash.ToLower() } else { 'MISSING' } }
function Msi($a) { (Start-Process msiexec -ArgumentList $a -Wait -PassThru).ExitCode }
function Setup($p, $a) { $r = Start-Process $p -ArgumentList $a -Wait -PassThru; $r.ExitCode }
function Until([scriptblock]$ok, [int]$sec) { for ($i = 0; $i -lt $sec * 4; $i++) { if (& $ok) { return $true }; Start-Sleep -Milliseconds 250 }; return [bool](& $ok) }
function Entries { @(Get-ChildItem $arpRoot | Where-Object { (Get-ItemProperty $_.PSPath).DisplayName -eq 'Volundex' }) }
function Products { @((New-Object -ComObject WindowsInstaller.Installer).RelatedProducts($family)) }
function MachinePath { (Get-Item 'HKLM:\SYSTEM\CurrentControlSet\Control\Session Manager\Environment').GetValue('Path', '', 'DoNotExpandEnvironmentNames') }
function InPath { @((MachinePath) -split ';' | Where-Object { $_.TrimEnd('\') -eq $pf }).Count }
function Prompt { $l = Join-Path $menu 'Volundex CLI.lnk'; if (Test-Path -LiteralPath $l) { (New-Object -ComObject WScript.Shell).CreateShortcut($l).TargetPath } else { 'MISSING' } }
function State { '{0} | {1} | {2}' -f (Sha $exe), ((Entries | ForEach-Object { $_.PSChildName }) -join ','), (MachinePath) }

# The state after an update, the same for both packages.
function CheckNew($n) {
  $e = Entries
  Check "$n one entry in Settings, for 1.1.0" ($e.Count -eq 1 -and $e[0].PSChildName -eq $newCode -and (Get-ItemProperty $e[0].PSPath).DisplayVersion -eq '1.1.0') (($e | ForEach-Object { $_.PSChildName }) -join ',')
  Check "$n the program is the new one" ((Sha $exe) -eq (Sha $payload)) (Sha $exe)
  Check "$n it starts and says 1.1.0" ("$(& $exe --version 2>&1)" -match '1\.1\.0') ''
  Check "$n the command prompt is now the 64-bit one" ((Prompt) -eq "$env:SystemRoot\System32\cmd.exe") (Prompt)
  Check "$n PATH still holds the folder once" ((InPath) -eq 1) ("times=" + (InPath))
  Check "$n the saved scan is untouched" ((Sha $kept) -eq $keptSha) $kept
}
function CheckClean($n) {
  Check "$n nothing is left after removing it" ((Until { -not (Test-Path -LiteralPath $exe) -and (Entries).Count -eq 0 } 30) -and -not (Test-Path -LiteralPath $menu)) $pf
  Check "$n PATH is as it was" ((MachinePath) -eq $path0) ''
  Check "$n the saved scan is still there" ((Sha $kept) -eq $keptSha) ''
}

Set-Content -Path $log -Value ('elevated-update ' + (Get-Date -Format o)) -Encoding UTF8
$admin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $admin) { Check 'running as administrator' $false ''; Finish }
if ((Entries).Count -or (Products).Count -or (Test-Path -LiteralPath $exe)) { Check 'Volundex is not installed yet' $false 'remove it first, or use another computer'; Finish }
foreach ($p in $want.Keys) { Check ("real package of 1.0.0: " + (Split-Path $p -Leaf)) ((Sha $p) -eq $want[$p]) (Sha $p) }
if ($fail) { Finish }
foreach ($p in $payload, $newMsi, $newSet) { Say ('PACKAGE-HEADER {0} sha256={1}' -f (Split-Path $p -Leaf), (Sha $p)) }
$path0 = MachinePath

# A saved scan in the place where the app keeps them, to see that no update touches it.
$keptDir = Join-Path $env:LOCALAPPDATA 'Volundex\snapshots'
New-Item -ItemType Directory -Force -Path $keptDir | Out-Null
$kept = Join-Path $keptDir ('update-test-' + [Guid]::NewGuid().ToString('N') + '.volundex')
& $payload snapshot $PSScriptRoot --out $kept *> $null
$keptSha = Sha $kept
Check 'a saved scan to keep' ($keptSha -ne 'MISSING') $kept

# ---- 1. MSI: 1.0.0 with the PATH option, then this version ------------------
$rc = Msi @('/i', "`"$oldMsi`"", 'ADDLOCAL=ProductFeature,PathFeature', '/qn', '/norestart')
Check 'msi 1.0.0 installs' ($rc -eq 0 -and (Sha $exe) -eq $oldExe -and (Products) -contains $oldCode) "rc=$rc"
Check 'msi 1.0.0 put its folder in PATH' ((InPath) -eq 1) ''
$before = State
$rc = Setup $newSet @('/S')
Check 'the new setup over the 1.0.0 MSI is refused' ($rc -eq 1638 -and (State) -eq $before) "rc=$rc"
$rc = Msi @('/i', "`"$newMsi`"", '/qn', '/norestart', '/l*v', "`"$env:TEMP\volundex-update-msi.log`"")
Check 'msi update ends with 0' ($rc -eq 0) "rc=$rc"
Check 'msi Windows Installer knows one Volundex, the new one' ((Products).Count -eq 1 -and (Products) -contains $newCode) ((Products) -join ',')
CheckNew 'msi'
$before = State
$rc = Msi @('/i', "`"$oldMsi`"", '/qn', '/norestart')
Check 'msi 1.0.0 over 1.1.0 is refused' ($rc -ne 0 -and (State) -eq $before) "rc=$rc"
$rc = Msi @('/x', $newCode, '/qn', '/norestart')
Check 'msi removing ends with 0' ($rc -eq 0) "rc=$rc"
CheckClean 'msi'

# ---- 2. Setup: 1.0.0 with the PATH option, then this version ----------------
$rc = Setup $oldSet @('/S', '/ADD_PATH')
Check 'setup 1.0.0 installs' ($rc -eq 0 -and (Sha $exe) -eq $oldExe -and (Entries).Count -eq 1) "rc=$rc"
Check 'setup 1.0.0 put its folder in PATH' ((InPath) -eq 1) ''
$before = State
$rc = Msi @('/i', "`"$newMsi`"", '/qn', '/norestart')
Check 'the new MSI over the 1.0.0 setup is refused' ($rc -eq 1603 -and (Products).Count -eq 0 -and (State) -eq $before) "rc=$rc"
$rc = Setup $newSet @('/S')
Check 'setup update ends with 0' ($rc -eq 0) "rc=$rc"
CheckNew 'setup'
$rc = Setup (Join-Path $pf 'uninstall.exe') @('/S')
Check 'setup removing ends with 0' ($rc -eq 0) "rc=$rc"
CheckClean 'setup'

Remove-Item -LiteralPath $kept -ErrorAction SilentlyContinue
Finish
