#Requires -Version 5.1
# Volundex installer and service acceptance.
# Run elevated, after deployment\Installer-Battery3.ps1. It needs a real install,
# Windows Installer and the SCM, which no unelevated selftest can reach:
#   1. MSI installed -> the NSIS setup refuses with 1638 and changes nothing (O55-04)
#   2. setup installed -> the MSI's launch condition refuses and changes nothing (O55-04)
#   3. `volundex service install` refuses an exe a non-admin could replace (O55-07),
#      and the real service lifecycle from %ProgramFiles%\Volundex works: install
#      with a known --token FILE, protected service-key DACL, start, loopback
#      /healthz, 401 without the token and 200 with the install token,
#      `service status`, a Stop-Service that itself succeeds, uninstall.
#      A second start/stop cycle must behave the same, and a stop must also
#      succeed while a client holds a half-sent request open.
# Results per package set: docs/RELEASE-RUN.md, section 7.
# Ends in the battery's handover state: the MSI installed, no Volundex service.
# Log: %TEMP%\volundex-elevated-checks.log, with PACKAGE-HEADER hashes and a RESULT line.
param([switch]$AclSelftest)

# Use SIDs throughout. Require both principals, effective grants, and a
# protected ACL. OWNER RIGHTS is valid only on the admin-owned folder.
function Test-VolundexAccess($Acl, [switch]$Folder) {
    if (-not $Acl -or -not $Acl.AreAccessRulesProtected) { return $false }
    $required = @('S-1-5-18', 'S-1-5-32-544')
    $allowed = $required
    if ($Folder) {
        if ($Acl.GetOwner([Security.Principal.SecurityIdentifier]).Value -notin $required) { return $false }
        $allowed += 'S-1-3-4'
    }
    $grants = @()
    foreach ($rule in $Acl.GetAccessRules($true, $true, [Security.Principal.SecurityIdentifier])) {
        $sid = $rule.IdentityReference.Value
        if ($sid -notin $allowed -or $rule.AccessControlType -ne 'Allow') { return $false }
        if ($rule.PropagationFlags -band [Security.AccessControl.PropagationFlags]::InheritOnly) { continue }
        if ($Folder) {
            if ($rule.FileSystemRights -ne [Security.AccessControl.FileSystemRights]::FullControl) { return $false }
        } elseif ($rule.RegistryRights -ne [Security.AccessControl.RegistryRights]::FullControl -and
                  [int]$rule.RegistryRights -ne 0x10000000) { return $false }
        $grants += $sid
    }
    return ($required[0] -in $grants -and $required[1] -in $grants)
}

if ($AclSelftest) {
    $ErrorActionPreference = 'Stop'
    $cases = @(
        @('O:BAD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;FA;;;OW)', $true, $true),
        @('O:BUD:P(A;;FA;;;SY)(A;;FA;;;BA)(A;;FA;;;OW)', $true, $false),
        @('O:BAD:P(A;;FA;;;SY)', $true, $false),
        @('O:BAD:P(A;;FA;;;SY)(A;;FA;;;BA)(A;;FR;;;BU)', $true, $false),
        @('O:BAD:(A;;FA;;;SY)(A;;FA;;;BA)', $true, $false),
        @('O:BAD:P(A;;FR;;;SY)(A;;FA;;;BA)', $true, $false),
        @('D:P(A;;KA;;;SY)(A;;KA;;;BA)', $false, $true),
        @('D:P(A;;KA;;;SY)(A;;KA;;;BA)(A;;KA;;;OW)', $false, $false),
        @('D:P(D;;KA;;;SY)(A;;KA;;;BA)', $false, $false)
    )
    foreach ($case in $cases) {
        $obj = if ($case[1]) { New-Object Security.AccessControl.DirectorySecurity }
               else { New-Object Security.AccessControl.RegistrySecurity }
        $obj.SetSecurityDescriptorSddlForm($case[0])
        if ((Test-VolundexAccess $obj -Folder:$case[1]) -ne $case[2]) { throw "ACL fixture failed $($case[0])" }
    }
    Write-Output "ACL fixtures $($cases.Count) passed"
    exit 0
}

$ErrorActionPreference = 'Continue'
$root    = Split-Path -Parent $PSScriptRoot
$msi     = Join-Path $root 'dist\volundex-1.0.0.msi'
$setup   = Join-Path $root 'dist\volundex-setup-1.0.0.exe'
$payload = Join-Path $root 'build2\volundex.exe'
$log     = Join-Path $env:TEMP 'volundex-elevated-checks.log'
$pf      = Join-Path $env:ProgramFiles 'Volundex'
$code    = '{7F37B45B-BE11-58D8-BC78-A21C1AE2E6F3}'
$upgrade = '{F707E891-D18F-4C33-803E-E0BF16A31C2E}'
$arpKey  = "HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\$code"
$vendor  = 'HKLM:\SOFTWARE\TheVolundexAuthors\Volundex'
$svcPort = 8797
$pass = 0; $fail = 0
function Say($s) { Add-Content -Path $log -Value $s -Encoding UTF8; Write-Host $s }
function Check($n, $ok, $d) { if ($ok) { $script:pass++; Say "PASS  $n  $d" } else { $script:fail++; Say "FAIL  $n  $d" } }
function Msi($a) { (Start-Process msiexec -ArgumentList $a -Wait -PassThru).ExitCode }
function Arp { Get-ItemProperty $arpKey -ErrorAction SilentlyContinue }
function MsiProducts { $i = New-Object -ComObject WindowsInstaller.Installer; @($i.RelatedProducts($upgrade)) }
function SetupMarker { (Get-ItemProperty $vendor -Name InstallDir -ErrorAction SilentlyContinue).InstallDir }
function Sha($p) { if (Test-Path -LiteralPath $p) { (Get-FileHash -LiteralPath $p -Algorithm SHA256).Hash.ToLower() } else { 'MISSING' } }
function WaitGone($p, $sec) { for ($i = 0; $i -lt $sec; $i++) { if (-not (Test-Path -LiteralPath $p)) { return $true }; Start-Sleep 1 }; return $false }
function Volundex($exe, [string[]]$a) {
  $o = & $exe @a 2>&1 | ForEach-Object { "$_" }
  # Never log a generated service token.
  $o = $o | ForEach-Object { if ($_ -match 'token\s+generated:') { '  token   generated: <redacted>' } else { $_ } }
  return @{ rc = $LASTEXITCODE; out = ($o -join "`n") }
}

Set-Content -Path $log -Value ("elevated-checks " + (Get-Date -Format o)) -Encoding UTF8
$admin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
Say ("elevated=" + $admin)
if (-not $admin) { Say 'FAIL  not elevated'; Say 'RESULT 0 passed, 1 failed'; exit 1 }
Say ("PACKAGE-HEADER utc=" + (Get-Date).ToUniversalTime().ToString('yyyy-MM-ddTHH:mm:ssZ'))
foreach ($p in @($payload, $msi, $setup)) { Say ("PACKAGE-HEADER {0} sha256={1} bytes={2}" -f (Split-Path $p -Leaf), (Sha $p), (Get-Item -LiteralPath $p).Length) }

# ---- 1. setup over the MSI must refuse (1638) and change nothing -----------
if ((MsiProducts).Count -eq 0) {
  $rc = Msi @('/i', "`"$msi`"", '/qn', '/norestart'); Say "precondition MSI install rc=$rc"
}
Check 'MSI installed before the setup run' ((MsiProducts) -contains $code) ((MsiProducts) -join ',')
$exeBefore = Sha (Join-Path $pf 'volundex.exe')
$arpBefore = Arp
$nsisLog = Join-Path $env:TEMP 'volundex-setup-over-msi.log'
Remove-Item -LiteralPath $nsisLog -ErrorAction SilentlyContinue
$p = Start-Process $setup -ArgumentList @('/S', "/LOG=$nsisLog") -Wait -PassThru
Check 'setup over the MSI exits 1638' ($p.ExitCode -eq 1638) ("rc=" + $p.ExitCode)
$nl = if (Test-Path -LiteralPath $nsisLog) { Get-Content -LiteralPath $nsisLog -Raw } else { '' }
Check 'setup log records the refusal' ($nl -match 'refused: the Volundex MSI') (($nl -split "`n" | Select-String 'refused') -join ' ')
$arpAfter = Arp
Check 'MSI ARP entry untouched' ($arpAfter -and $arpAfter.WindowsInstaller -eq 1 -and $arpAfter.UninstallString -eq $arpBefore.UninstallString -and -not $arpAfter.QuietUninstallString) ("" + $arpAfter.UninstallString)
Check 'MSI files untouched' (((Sha (Join-Path $pf 'volundex.exe')) -eq $exeBefore) -and -not (Test-Path (Join-Path $pf 'uninstall.exe'))) $pf
Check 'no setup registration written' (-not (SetupMarker)) $vendor

# ---- 2. MSI over the setup must refuse (launch condition) ------------------
$rc = Msi @('/x', $code, '/qn', '/norestart'); Start-Sleep 2
Check 'MSI removed for the mirror case' ($rc -eq 0 -and (MsiProducts).Count -eq 0) "rc=$rc"
$p = Start-Process $setup -ArgumentList @('/S') -Wait -PassThru; Start-Sleep 2
Check 'setup installs when no MSI is present' ($p.ExitCode -eq 0 -and (Test-Path (Join-Path $pf 'uninstall.exe'))) ("rc=" + $p.ExitCode)
Check 'setup wrote its InstallDir marker' ([bool](SetupMarker)) ("" + (SetupMarker))
$msiLog = Join-Path $env:TEMP 'volundex-msi-over-setup.log'
$rc = Msi @('/i', "`"$msi`"", '/qn', '/norestart', '/l*v', "`"$msiLog`"")
Check 'MSI over the setup is refused' ($rc -eq 1603) "rc=$rc"
$ml = if (Test-Path -LiteralPath $msiLog) { Get-Content -LiteralPath $msiLog -Raw } else { '' }
Check 'MSI log names the setup-program launch condition' ($ml -match 'already installed by the setup program') ''
Check 'Windows Installer registered nothing' ((MsiProducts).Count -eq 0) ((MsiProducts) -join ',')
$a = Arp
Check 'setup ARP entry untouched' ($a -and "$($a.UninstallString)" -match 'uninstall\.exe' -and -not $a.WindowsInstaller) ("" + $a.UninstallString)
# The NSIS uninstaller re-launches itself from %TEMP%, so -Wait returns early:
# wait for the files and then for the registry cleanup that follows them.
$p = Start-Process (Join-Path $pf 'uninstall.exe') -ArgumentList @('/S') -Wait -PassThru
$gone = WaitGone (Join-Path $pf 'volundex.exe') 30
for ($i = 0; $i -lt 30 -and ((Arp) -or (SetupMarker)); $i++) { Start-Sleep 1 }
Check 'setup uninstalls cleanly' ($p.ExitCode -eq 0 -and $gone -and -not (Arp) -and -not (SetupMarker)) ("rc=" + $p.ExitCode)

# ---- 3. service location guard and lifecycle (O55-07) -----------------------
$tmpDir = Join-Path $env:TEMP ('volundex-svc-guard-' + $PID)
New-Item -ItemType Directory -Path $tmpDir -Force | Out-Null
$tmpExe = Join-Path $tmpDir 'volundex.exe'
Copy-Item -LiteralPath $payload -Destination $tmpExe -Force
$r = Volundex $tmpExe @('service', 'install', '--port', "$svcPort")
Check 'service install refuses an exe in %TEMP%' ($r.rc -eq 2 -and $r.out -match 'refusing to register') (($r.out -split "`n" | Select-Object -First 1))
Check 'no Volundex service was created' ($null -eq (Get-Service Volundex -ErrorAction SilentlyContinue)) ''
Remove-Item -LiteralPath $tmpDir -Recurse -Force -ErrorAction SilentlyContinue

$rc = Msi @('/i', "`"$msi`"", '/qn', '/norestart')
Check 'MSI installs again (handover)' ($rc -eq 0 -and (MsiProducts) -contains $code) "rc=$rc"
$exe = Join-Path $pf 'volundex.exe'
# A known token through --token FILE, so the API can be called with exactly the
# token `service install` stored. It is never written to the log.
$tokFile = Join-Path $env:TEMP ('volundex-svc-token-' + $PID + '.txt')
$tok = -join ((1..32) | ForEach-Object { '{0:x}' -f (Get-Random -Maximum 16) })
Set-Content -LiteralPath $tokFile -Value $tok -NoNewline -Encoding ASCII
$r = Volundex $exe @('service', 'install', '--port', "$svcPort", '--token', $tokFile)
Remove-Item -LiteralPath $tokFile -Force -ErrorAction SilentlyContinue
Check 'service install from Program Files succeeds' ($r.rc -eq 0 -and $r.out -match 'service Volundex installed') ("rc=" + $r.rc)
$img = (Get-ItemProperty 'HKLM:\SYSTEM\CurrentControlSet\Services\Volundex' -Name ImagePath -ErrorAction SilentlyContinue).ImagePath
Check 'service binary is the Program Files exe' ($img -eq ('"' + $exe + '" service run')) "$img"
$acl = Get-Acl 'HKLM:\SYSTEM\CurrentControlSet\Services\Volundex' -ErrorAction SilentlyContinue
# By number: the names of these accounts differ per language of Windows.
$sids = { param($a) @($a.GetAccessRules($true, $true, [Security.Principal.SecurityIdentifier]) | ForEach-Object { $_.IdentityReference.Value } | Sort-Object -Unique) }
$who = @(if ($acl) { & $sids $acl })
$onlyAdmins = Test-VolundexAccess $acl
Check 'service key DACL is protected, SYSTEM + Administrators only' $onlyAdmins ($who -join ', ')
$started = $false
try { Start-Service Volundex -ErrorAction Stop; (Get-Service Volundex).WaitForStatus('Running', [TimeSpan]::FromSeconds(20)); $started = $true } catch { Say ("  start error: " + $_.Exception.Message) }
Check 'service starts (Running)' ($started -and (Get-Service Volundex).Status -eq 'Running') ("" + (Get-Service Volundex -ErrorAction SilentlyContinue).Status)
$health = $null; $meta = $null
for ($i = 0; $i -lt 10 -and -not $health; $i++) {
  try { $health = Invoke-WebRequest -UseBasicParsing -Uri "http://127.0.0.1:$svcPort/healthz" -TimeoutSec 3 } catch { Start-Sleep 1 }
}
Check 'service answers /healthz on loopback' ($health -and $health.StatusCode -eq 200 -and $health.Content -match '"ok":true') ("" + $(if ($health) { $health.StatusCode } else { 'no answer' }))
$code401 = 0
try { Invoke-WebRequest -UseBasicParsing -Uri "http://127.0.0.1:$svcPort/api/v1/meta" -TimeoutSec 3 | Out-Null; $code401 = 200 } catch { if ($_.Exception.Response) { $code401 = [int]$_.Exception.Response.StatusCode } }
Check 'service API requires the token (401)' ($code401 -eq 401) "status=$code401"
# The token given to `service install` must be the one the running service
# enforces (it must not be replaced by a fresh one at first start).
$code200 = 0
try { $code200 = (Invoke-WebRequest -UseBasicParsing -Uri "http://127.0.0.1:$svcPort/api/v1/meta" -Headers @{ Authorization = "Bearer $tok" } -TimeoutSec 3).StatusCode } catch { if ($_.Exception.Response) { $code200 = [int]$_.Exception.Response.StatusCode } }
Check 'service API accepts the token given to service install (200)' ($code200 -eq 200) "status=$code200"
$tokenFile = Join-Path $env:ProgramData 'Volundex\service-token.txt'
Check 'first start minted no replacement token file' (-not (Test-Path -LiteralPath $tokenFile)) $tokenFile
$r = Volundex $exe @('service', 'status')
Check 'volundex service status reports it running' ($r.out -match 'installed, state running') ($r.out -replace "`n", ' ')
# Strict: the SCM stop request itself must succeed (sc stop / Stop-Service /
# management tooling see its result), not merely end with the service stopped.
$stopOk = $false; $stopErr = ''
try { Stop-Service Volundex -ErrorAction Stop; (Get-Service Volundex).WaitForStatus('Stopped', [TimeSpan]::FromSeconds(20)); $stopOk = $true } catch { $stopErr = $_.Exception.Message; Say ("  stop error: " + $stopErr) }
for ($i = 0; $i -lt 20 -and (Get-Service Volundex -ErrorAction SilentlyContinue).Status -ne 'Stopped'; $i++) { Start-Sleep 1 }
Check 'Stop-Service succeeds (SCM stop request answered)' $stopOk $stopErr
Check 'service ends stopped' ((Get-Service Volundex -ErrorAction SilentlyContinue).Status -eq 'Stopped') ''
$q = (& sc.exe queryex Volundex) -join "`n"
Check 'service stopped without an error code' ($q -match 'WIN32_EXIT_CODE\s*:\s*0\b' -and $q -match 'PID\s*:\s*0\b') (($q -split "`n" | Select-String 'WIN32_EXIT_CODE') -join ' ').Trim()

# Second cycle: the token survives a restart, and a stop is answered in bounded
# time even though a client holds a request open (the server waits 3 s for it).
$again = $false; $code2 = 0; $stop2 = $false; $secs = -1; $client = $null
try {
  Start-Service Volundex -ErrorAction Stop; (Get-Service Volundex).WaitForStatus('Running', [TimeSpan]::FromSeconds(20)); $again = $true
  for ($i = 0; $i -lt 10 -and $code2 -ne 200; $i++) {
    try { $code2 = (Invoke-WebRequest -UseBasicParsing -Uri "http://127.0.0.1:$svcPort/api/v1/meta" -Headers @{ Authorization = "Bearer $tok" } -TimeoutSec 3).StatusCode } catch { if ($_.Exception.Response) { $code2 = [int]$_.Exception.Response.StatusCode; break }; Start-Sleep 1 }
  }
  $client = New-Object Net.Sockets.TcpClient('127.0.0.1', $svcPort)
  $half = [Text.Encoding]::ASCII.GetBytes("POST /api/v1/scans HTTP/1.1`r`nHost: 127.0.0.1:$svcPort`r`nAuthorization: Bearer $tok`r`nContent-Type: application/json`r`nContent-Length: 50`r`n`r`n{")
  $client.GetStream().Write($half, 0, $half.Length); $client.GetStream().Flush()
  Start-Sleep -Milliseconds 500   # let a worker pick the request up
  $sw = [Diagnostics.Stopwatch]::StartNew()
  Stop-Service Volundex -ErrorAction Stop; (Get-Service Volundex).WaitForStatus('Stopped', [TimeSpan]::FromSeconds(20))
  $secs = [math]::Round($sw.Elapsed.TotalSeconds, 1); $stop2 = $true
} catch { Say ("  second cycle error: " + $_.Exception.Message) } finally { if ($client) { $client.Close() } }
$tok = $null
Check 'install token still accepted after a restart (200)' ($again -and $code2 -eq 200) "status=$code2"
Check 'Stop-Service succeeds with a request held open' ($stop2 -and $secs -lt 15) "after $secs s"

# Third cycle: the service has lost its stored token, and before us an ordinary
# user made the folder of the token file and put a token there that they know.
# Everybody may create folders in %ProgramData%.
$trap = Join-Path $env:ProgramData 'Volundex'
if ((Test-Path -LiteralPath $trap) -and -not (Get-ChildItem -LiteralPath $trap -Force)) { Remove-Item -LiteralPath $trap }
if (Test-Path -LiteralPath $trap) { Check 'planted token folder: nothing there before the test' $false $trap } else {
  $plant = -join ((1..32) | ForEach-Object { '{0:x}' -f (Get-Random -Maximum 16) })
  New-Item -ItemType Directory -Path $trap | Out-Null
  Set-Content -LiteralPath $tokenFile -Value $plant -NoNewline -Encoding ASCII
  foreach ($x in $tokenFile, $trap) { $a = Get-Acl -LiteralPath $x; $a.SetOwner([Security.Principal.WindowsIdentity]::GetCurrent().User); Set-Acl -LiteralPath $x -AclObject $a }
  $key = 'HKLM:\SYSTEM\CurrentControlSet\Services\Volundex'
  $left = @((Get-ItemProperty $key).Environment | Where-Object { $_ -notmatch '^VOLUNDEX_SERVICE_TOKEN=' })
  Set-ItemProperty $key -Name Environment -Value ([string[]]$left) -Type MultiString
  $with = { param($t) try { (Invoke-WebRequest -UseBasicParsing -Uri "http://127.0.0.1:$svcPort/api/v1/meta" -Headers @{ Authorization = "Bearer $t" } -TimeoutSec 3).StatusCode } catch { if ($_.Exception.Response) { [int]$_.Exception.Response.StatusCode } else { 0 } } }
  $codeTrap = 0; $codeOwn = 0
  try {
    Start-Service Volundex -ErrorAction Stop; (Get-Service Volundex).WaitForStatus('Running', [TimeSpan]::FromSeconds(20))
    for ($i = 0; $i -lt 10 -and $codeTrap -eq 0; $i++) { $codeTrap = & $with $plant; if ($codeTrap -eq 0) { Start-Sleep 1 } }
    $codeOwn = & $with ((Get-Content -LiteralPath $tokenFile -Raw).Trim())
  } catch { Say ("  third cycle error: " + $_.Exception.Message) }
  Check 'planted token is refused (401)' ($codeTrap -eq 401) "status=$codeTrap"
  Check 'service made its own token, and it works (200)' ($codeOwn -eq 200) "status=$codeOwn"
  $acl = Get-Acl -LiteralPath $trap
  $who = & $sids $acl
  $owner = $acl.GetOwner([Security.Principal.SecurityIdentifier]).Value
  Check 'token folder is new: owned by and open to SYSTEM + Administrators only' (Test-VolundexAccess $acl -Folder) ("owner $owner; " + ($who -join ', ') + ' (S-1-3-4 is whoever owns it)')
  $moved = @(Get-ChildItem -LiteralPath $env:ProgramData -Directory -Filter 'Volundex.untrusted-*' | Where-Object { (Get-Content -LiteralPath (Join-Path $_.FullName 'service-token.txt') -Raw -ErrorAction SilentlyContinue) -eq $plant })
  Check 'the planted folder was moved aside, not deleted' ($moved.Count -eq 1) (($moved | ForEach-Object Name) -join ',')
  try { Stop-Service Volundex -ErrorAction Stop } catch { Say ("  third stop error: " + $_.Exception.Message) }
  foreach ($d in $moved) { Remove-Item -LiteralPath $d.FullName -Recurse -Force }
  Remove-Item -LiteralPath $tokenFile -Force -ErrorAction SilentlyContinue
  if ((Test-Path -LiteralPath $trap) -and -not (Get-ChildItem -LiteralPath $trap -Force)) { Remove-Item -LiteralPath $trap }
}
$r = Volundex $exe @('service', 'uninstall')
Start-Sleep 2
Check 'service uninstall removes it' ($r.rc -eq 0 -and $null -eq (Get-Service Volundex -ErrorAction SilentlyContinue)) ("rc=" + $r.rc)

Say ''
Say ("PACKAGE sha256 exe=" + (Sha $payload) + " msi=" + (Sha $msi) + " setup=" + (Sha $setup))
Say ("RESULT " + $pass + " passed, " + $fail + " failed")
exit $(if ($fail -eq 0) { 0 } else { 1 })
