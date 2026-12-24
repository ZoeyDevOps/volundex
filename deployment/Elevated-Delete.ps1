#Requires -Version 5.1
# Volundex elevated delete test: what `volundex delete` and Admin mode do to real
# files, with administrator rights and the real Recycle Bin.
#
# It makes its own virtual disk (a VHDX file in %TEMP%), and every delete in here
# names a path on that disk. The three exceptions are previews (--dry-run) of
# places that must be refused. The disk is detached and removed at the end, its
# Recycle Bin with it.
#
# Use a test computer: it also registers the Volundex service for a moment, when
# the MSI is installed. Run it after Elevated-Checks.ps1.
# Log: %TEMP%\volundex-elevated-delete.log, with PACKAGE-HEADER and RESULT lines.
param([string]$Exe = '')
$ErrorActionPreference = 'Continue'
$root = Split-Path -Parent $PSScriptRoot
if (-not $Exe) { $Exe = Join-Path $root 'build2\volundex.exe' }
$log  = Join-Path $env:TEMP 'volundex-elevated-delete.log'
$work = Join-Path $env:TEMP ('volundex-delete-test-' + $PID)
$vhd  = Join-Path $work 'delete.vhdx'
$port = 8799; $svcPort = 8797
$testKey = 'HKCU:\Software\VolundexDeleteTest'
$pass = 0; $fail = 0
function Say($s) { Add-Content -Path $log -Value $s -Encoding UTF8; Write-Host $s }
function Check($n, $ok, $d) { if ($ok) { $script:pass++; Say "PASS  $n  $d" } else { $script:fail++; Say "FAIL  $n  $d" } }
function Short($s, $n = 260) { $t = ("$s" -replace '\s+', ' ').Trim(); if ($t.Length -gt $n) { $t.Substring(0, $n) + '...' } else { $t } }
function Sha($p) { if (Test-Path -LiteralPath $p) { (Get-FileHash -LiteralPath $p -Algorithm SHA256).Hash.ToLower() } else { 'MISSING' } }
function Volundex([string[]]$a) {
  $o = & $exe @a 2>&1 | ForEach-Object { "$_" }
  return @{ rc = $LASTEXITCODE; out = ($o -join "`n") }
}
# One delete on the test disk. Anything else is a mistake in this script.
function Remove([string]$path, [string[]]$more) {
  if (-not $path.StartsWith("${drive}:\t\")) { throw "not on the test disk: $path" }
  $r = Volundex (@('delete', $path, '--admin-mode', '--json') + $more)
  $j = $null; try { $j = ($r.out -split "`n" | Where-Object { $_ -match '^\{' } | Select-Object -First 1) | ConvertFrom-Json } catch { }
  return @{ rc = $r.rc; out = $r.out; json = $j }
}
$forever = @('--permanent', '--confirm', 'DELETE')
function There($p) { Test-Path -LiteralPath $p }
function New-File($p, $text = 'four') { New-Item -ItemType Directory -Path (Split-Path $p) -Force | Out-Null; [IO.File]::WriteAllText($p, $text) }
# A file with a length and almost nothing on the disk.
function New-Hole($p, [long]$bytes) { New-File $p 'x'; & fsutil.exe sparse setflag $p | Out-Null; & fsutil.exe file seteof $p $bytes | Out-Null }
function Codes($r) { @($r.json.failures | ForEach-Object { $_.code }) -join ',' }
function Api($method, $path, $body = $null, $adminToken = '') {
  $h = @{ Authorization = "Bearer $token" }
  if ($adminToken) { $h['X-Volundex-Admin'] = $adminToken }
  $p = @{ Uri = "http://127.0.0.1:$port/api/v1$path"; Method = $method; Headers = $h; UseBasicParsing = $true; TimeoutSec = 60 }
  if ($null -ne $body) { $p.Body = ($body | ConvertTo-Json -Compress -Depth 5); $p.ContentType = 'application/json' }
  try { $r = Invoke-WebRequest @p; $code = [int]$r.StatusCode; $text = $r.Content }
  catch {
    $code = [int]$_.Exception.Response.StatusCode; $text = "$($_.ErrorDetails.Message)"
    if (-not $text -and $_.Exception.Response.GetResponseStream) { $s = $_.Exception.Response.GetResponseStream(); $s.Position = 0; $text = (New-Object IO.StreamReader $s).ReadToEnd() }
  }
  $j = $null; try { $j = $text | ConvertFrom-Json } catch { }
  return @{ code = $code; json = $j; text = $text }
}

Add-Type -TypeDefinition @'
using System; using System.Runtime.InteropServices;
public static class Bin {
  [StructLayout(LayoutKind.Sequential)] struct Info { public int cb; public long size, items; }
  [DllImport("shell32", CharSet = CharSet.Unicode)] static extern int SHQueryRecycleBinW(string root, ref Info i);
  public static long Items(string root) { var i = new Info(); i.cb = Marshal.SizeOf(typeof(Info)); return SHQueryRecycleBinW(root, ref i) == 0 ? i.items : 0; }
}
public static class Links {
  [DllImport("kernel32", CharSet = CharSet.Unicode, SetLastError = true)] public static extern bool CreateHardLinkW(string name, string existing, IntPtr sa);
}
'@

Set-Content -Path $log -Value ('elevated-delete ' + (Get-Date -Format o)) -Encoding UTF8
$admin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
$session = (Get-Process -Id $PID).SessionId
Say "elevated=$admin session=$session"
if (-not $admin) { Say 'FAIL  not elevated'; Say 'RESULT 0 passed, 1 failed'; exit 1 }
Say ("PACKAGE-HEADER volundex.exe sha256={0} bytes={1}" -f (Sha $exe), (Get-Item -LiteralPath $exe).Length)
New-Item -ItemType Directory -Path $work -Force | Out-Null
$oldLocal = $env:LOCALAPPDATA; $oldPolicy = $env:VOLUNDEX_POLICY_REGISTRY
$env:LOCALAPPDATA = Join-Path $work 'appdata'          # settings and audit log of this test only
New-Item -ItemType Directory -Path $env:LOCALAPPDATA -Force | Out-Null
$drive = [char[]](82..90 + 71..81) | Where-Object { -not (Test-Path "${_}:\") } | Select-Object -First 1
$serve = $null; $binKey = $null

try {
  # ---- 1. the disk and the files on it -----------------------------------------
  Say ''; Say '== test disk'
  $f = Join-Path $work 'diskpart.txt'
  Set-Content -LiteralPath $f -Encoding ASCII -Value @("create vdisk file=`"$vhd`" maximum=1024 type=expandable", "select vdisk file=`"$vhd`"",
    'attach vdisk', 'create partition primary', 'format fs=ntfs quick label=VOLUNDEXDEL', "assign letter=$drive")
  $o = & diskpart.exe /s $f 2>&1 | Out-String
  $v = Get-Volume -DriveLetter $drive -ErrorAction SilentlyContinue
  $ready = $v -and $v.FileSystemLabel -eq 'VOLUNDEXDEL' -and $v.FileSystem -eq 'NTFS' -and "${drive}:" -ne $env:SystemDrive
  Check 'the test disk is a new NTFS disk, not the system drive' $ready ("${drive}: " + $(if (-not $ready) { Short $o 400 }))
  if (-not $ready) { throw 'no test disk' }
  $t = "${drive}:\t"
  New-Item -ItemType Directory -Path $t | Out-Null

  # ---- 2. too large for the Recycle Bin ------------------------------------------
  # Windows deletes such an item for good when nobody stops it. This comes first:
  # a new disk has no limit until somebody asks Windows about its bin.
  Say ''; Say '== too large for the Recycle Bin'
  $guid = [regex]::Match((& mountvol.exe "${drive}:\" /L | Out-String), '\{[^}]+\}').Value
  if (-not $guid) { throw 'the test disk has no volume number' }
  $binKey = "HKCU:\Software\Microsoft\Windows\CurrentVersion\Explorer\BitBucket\Volume\$guid"
  function Limit { (Get-ItemProperty -LiteralPath $binKey -Name MaxCapacity -ErrorAction SilentlyContinue).MaxCapacity }
  $before = Limit
  New-Hole "$t\big\hole.bin" 500MB
  $x = Remove "$t\big\hole.bin" @('--yes')
  Check 'a file over the limit is refused, on a disk whose bin was never used' ($null -eq $before -and $x.rc -eq 2 -and $x.json.code -eq 'recycle-capacity' -and (There "$t\big\hole.bin")) "limit '$before' -> '$(Limit)' MB, $(Short $x.out)"
  $max = [long](Limit) * 1MB
  foreach ($i in 1..3) { New-Hole "$t\big\folder\$i.bin" ([long]($max / 2)) }
  $x = Remove "$t\big\folder" @('--yes')
  Check 'so is a folder with files that are too large together' ($x.rc -eq 2 -and $x.json.code -eq 'recycle-capacity' -and (There "$t\big\folder\1.bin") -and (There "$t\big\folder\3.bin")) (Short $x.out)
  New-Hole "$t\big\over.bin" ($max + 1)
  $x = Remove "$t\big\over.bin" @('--yes')
  Check 'one byte over the limit is refused' ($max -gt 0 -and $x.rc -eq 2 -and (There "$t\big\over.bin")) (Short $x.out)
  New-Hole "$t\big\exact.bin" $max
  $n0 = [Bin]::Items("${drive}:\")
  $x = Remove "$t\big\exact.bin" @('--yes')
  Check 'exactly the limit goes to the bin' ($x.rc -eq 0 -and -not (There "$t\big\exact.bin") -and [Bin]::Items("${drive}:\") -eq $n0 + 1) ("items $n0 -> $([Bin]::Items("${drive}:\")) " + (Short $x.out))
  New-Hole "$t\big\small.bin" 1MB
  $x = Remove "$t\big\small.bin" @('--yes')
  Check 'a full bin is refused, so that Windows does not empty it' ($x.rc -eq 2 -and $x.json.code -eq 'recycle-capacity' -and (There "$t\big\small.bin") -and [Bin]::Items("${drive}:\") -eq $n0 + 1) (Short $x.out)
  Clear-RecycleBin -DriveLetter $drive -Force -ErrorAction SilentlyContinue
  Set-ItemProperty -LiteralPath $binKey -Name NukeOnDelete -Value 1 -Type DWord
  $x = Remove "$t\big\small.bin" @('--yes')
  Check 'a bin that is turned off is refused' ($x.rc -eq 2 -and $x.json.code -eq 'recycle-unavailable' -and (There "$t\big\small.bin")) (Short $x.out)
  Set-ItemProperty -LiteralPath $binKey -Name NukeOnDelete -Value 0 -Type DWord

  # ---- 3. permanent delete ----------------------------------------------------
  Say ''; Say '== permanent delete'
  $bin0 = [Bin]::Items("${drive}:\")
  New-File "$t\a\one.txt"; New-File "$t\a\two.txt" 'stays'; $two = Sha "$t\a\two.txt"
  $x = Remove "$t\a\one.txt" $forever
  Check 'a file is gone, exit 0' ($x.rc -eq 0 -and -not (There "$t\a\one.txt")) (Short $x.out)
  Check 'the file next to it is untouched' ((Sha "$t\a\two.txt") -eq $two) ''
  foreach ($i in 1..12) { New-File "$t\tree\d$($i % 3)\e\f$i.bin" }
  $x = Remove "$t\tree" $forever
  Check 'a folder goes with all that is in it' ($x.rc -eq 0 -and -not (There "$t\tree") -and [int]$x.json.done.files -eq 12) (Short $x.out)
  $long = "$t\long" + ('\' + ('n' * 60)) * 6
  [void][IO.Directory]::CreateDirectory("\\?\$long"); [IO.File]::WriteAllText("\\?\$long\deep.txt", 'deep')
  $x = Remove "$t\long" $forever
  Check 'a path longer than 260 characters' ($x.rc -eq 0 -and -not (There "$t\long")) ("length " + "$long\deep.txt".Length)
  foreach ($i in 1..120) { New-File "$t\many\$i.txt" }
  $x = Remove "$t\many" $forever
  Check 'more than 100 items need their number' ($x.rc -eq 2 -and $x.json.code -eq 'confirm-count-mismatch' -and (There "$t\many\120.txt")) (Short $x.out)
  $x = Remove "$t\many" ($forever + @('--confirm-count', '121'))
  Check 'with the number they go' ($x.rc -eq 0 -and -not (There "$t\many")) (Short $x.out)
  $x = Remove "$t\a\two.txt" @('--permanent', '--confirm', 'delete')
  Check 'another word than DELETE changes nothing' ($x.rc -eq 2 -and (There "$t\a\two.txt")) (Short $x.out)
  $x = Remove "$t\a\two.txt" @('--permanent', '--yes')
  Check '--yes does not confirm a permanent delete' ($x.rc -eq 2 -and (There "$t\a\two.txt")) (Short $x.out)
  Check 'nothing of this went through the Recycle Bin' ([Bin]::Items("${drive}:\") -eq $bin0) ("items " + [Bin]::Items("${drive}:\"))

  # ---- 4. files that need a second look -----------------------------------------
  Say ''; Say '== read-only, hidden, system, in use, no access'
  foreach ($k in @(@('ReadOnly', '--force-readonly'), @('Hidden', '--force-hidden'), @('System', '--force-system'))) {
    $p = "$t\attr\$($k[0]).txt"; New-File $p; New-File "$t\attr\plain-$($k[0]).txt"
    [IO.File]::SetAttributes($p, [IO.FileAttributes]$k[0])
    $x = Remove "$t\attr" $forever
    Check "$($k[0]): left in place and counted" ($x.rc -eq 1 -and (There $p) -and -not (There "$t\attr\plain-$($k[0]).txt") -and [int]$x.json.skipped -ge 1) (Short $x.out)
    if ($k[0] -eq 'System') {
      $x = Remove $p ($forever + $k[1])
      Check 'System: also needs its full path' ($x.rc -eq 2 -and $x.json.code -eq 'confirm-path-required' -and (There $p)) (Short $x.out)
      $x = Remove $p ($forever + $k[1] + '--confirm-path' + $p)
    } else { $x = Remove $p ($forever + $k[1]) }
    Check "$($k[0]): goes with $($k[1])" ($x.rc -eq 0 -and -not (There $p)) (Short $x.out)
  }
  New-File "$t\use\open.txt"; New-File "$t\use\free.txt"
  $h = [IO.File]::Open("$t\use\open.txt", 'Open', 'Read', 'None')
  $x = Remove "$t\use" $forever
  $h.Close()
  Check 'a file in use stays, the others go, exit 1' ($x.rc -eq 1 -and (There "$t\use\open.txt") -and -not (There "$t\use\free.txt") -and (Codes $x) -match 'file-in-use') (Codes $x)
  New-File "$t\deny\kept.txt"
  & icacls.exe "$t\deny\kept.txt" /deny '*S-1-1-0:(DE)' | Out-Null; & icacls.exe "$t\deny" /deny '*S-1-1-0:(DC)' | Out-Null
  $x = Remove "$t\deny\kept.txt" $forever
  Check 'a file we have no right to delete stays, exit 1' ($x.rc -eq 1 -and (There "$t\deny\kept.txt") -and (Codes $x) -match 'access-denied') (Short $x.out)

  # ---- 5. links -----------------------------------------------------------------
  Say ''; Say '== links'
  New-File "$t\target\keep.txt" 'keep me'; $keep = Sha "$t\target\keep.txt"
  New-File "$t\links\plain.txt"
  & cmd.exe /c mklink /J "$t\links\junction" "$t\target" | Out-Null
  & cmd.exe /c mklink /D "$t\links\symdir" "$t\target" | Out-Null
  & cmd.exe /c mklink "$t\links\symfile" "$t\target\keep.txt" | Out-Null
  $x = Remove "$t\links" $forever
  Check 'a folder that holds a link is refused whole' ($x.rc -eq 2 -and $x.json.code -eq 'contains-link' -and (There "$t\links\plain.txt")) (Short $x.out)
  foreach ($n in 'junction', 'symdir', 'symfile') {
    $x = Remove "$t\links\$n" $forever
    $names = @(Get-ChildItem -LiteralPath "$t\links" -Force | ForEach-Object Name)
    Check "$n`: the link goes, its target stays" ($x.rc -eq 0 -and $names -notcontains $n -and (Sha "$t\target\keep.txt") -eq $keep) (Short $x.out)
  }
  New-File "$t\hard\a.bin" ('x' * 5000); [void][Links]::CreateHardLinkW("$t\hard\b.bin", "$t\hard\a.bin", [IntPtr]::Zero)
  $x = Remove "$t\hard\a.bin" $forever
  Check 'one name of a file with two: the other still reads, nothing counts as freed' ($x.rc -eq 0 -and (Get-Item "$t\hard\b.bin").Length -eq 5000 -and [int64]$x.json.freed -eq 0) (Short $x.out)
  $x = Remove "$t\hard\b.bin" $forever
  Check 'the last name frees the space' ($x.rc -eq 0 -and [int64]$x.json.freed -ge 5000) (Short $x.out)

  # ---- 6. places that are never or not easily deleted ---------------------------
  Say ''; Say '== protected places'
  $x = Volundex @('delete', "$env:SystemRoot\System32", '--dry-run', '--permanent')
  Check 'Windows is refused' ($x.rc -eq 2 -and $x.out -match 'never deletes') (Short $x.out)
  $x = Volundex @('delete', "${drive}:\", '--dry-run', '--permanent')
  Check 'the root of a drive is refused' ($x.rc -eq 2) (Short $x.out)
  $x = Volundex @('delete', $env:ProgramData, '--dry-run', '--permanent', '--json')
  Check 'ProgramData is refused or needs its full path' ($x.rc -eq 2 -or $x.out -match '--confirm-path') (Short $x.out)

  $old = "${drive}:\Windows.old"                        # on the test disk
  New-File "$old\one.txt"
  $x = Volundex @('delete', $old, '--admin-mode', '--yes', '--json')
  Check 'an important place needs its full path for the Recycle Bin too' ($x.rc -eq 2 -and $x.out -match 'confirm-path-required' -and (There "$old\one.txt")) (Short $x.out)
  $x = Volundex @('delete', $old, '--admin-mode', '--yes', '--json', '--confirm-path', $old)
  Check 'with the path it goes there' ($x.rc -eq 0 -and -not (There $old)) (Short $x.out)

  # ---- 7. the Recycle Bin -------------------------------------------------------
  Say ''; Say '== Recycle Bin'
  New-File "$t\bin\report.txt" 'bring me back'; $h0 = Sha "$t\bin\report.txt"; $n0 = [Bin]::Items("${drive}:\")
  $x = Remove "$t\bin\report.txt" @('--yes')
  Check 'a file moves to the Recycle Bin' ($x.rc -eq 0 -and -not (There "$t\bin\report.txt") -and [Bin]::Items("${drive}:\") -eq $n0 + 1) ("items $n0 -> $([Bin]::Items("${drive}:\")) " + (Short $x.out))
  Check 'and frees nothing' ([int64]$x.json.freed -eq 0) ''
  $shell = New-Object -ComObject Shell.Application
  $entry = @($shell.Namespace(10).Items() | Where-Object { $_.ExtendedProperty('System.Recycle.DeletedFrom') -eq "$t\bin" })
  Check 'it is there with the folder it came from' ($entry.Count -eq 1) ("found $($entry.Count)")
  if ($entry.Count -eq 1) { $entry[0].InvokeVerb('undelete'); for ($i = 0; $i -lt 50 -and -not (There "$t\bin\report.txt"); $i++) { Start-Sleep -Milliseconds 200 } }
  Check 'Windows restores it, byte for byte' ((Sha "$t\bin\report.txt") -eq $h0) ''
  foreach ($i in 1..5) { New-File "$t\bin\folder\sub\$i.txt" }
  $n0 = [Bin]::Items("${drive}:\")
  $x = Remove "$t\bin\folder" @('--yes')
  Check 'a folder moves as one entry' ($x.rc -eq 0 -and -not (There "$t\bin\folder") -and [Bin]::Items("${drive}:\") -eq $n0 + 1) ("items $n0 -> $([Bin]::Items("${drive}:\")) " + (Short $x.out))
  $x = Remove "$t\bin\report.txt" @()
  Check 'without --yes and without a terminal nothing happens' ($x.rc -eq 2 -and $x.json.code -eq 'confirm-required' -and (There "$t\bin\report.txt")) (Short $x.out)

  # ---- 8. switches that turn it off ----------------------------------------------
  Say ''; Say '== restricted, read-only, policy'
  foreach ($s in '--restricted-mode', '--read-only') {
    $x = Remove "$t\bin\report.txt" @('--yes', $s)
    Check "refused with $s" ($x.rc -eq 2 -and (There "$t\bin\report.txt")) (Short $x.out)
  }
  $x = Volundex @('delete', "$t\bin\report.txt", '--yes')
  Check 'refused without --admin-mode' ($x.rc -eq 2 -and (There "$t\bin\report.txt")) (Short $x.out)
  $env:VOLUNDEX_POLICY_REGISTRY = 'HKCU\Software\VolundexDeleteTest'
  New-Item $testKey -Force | Out-Null
  New-ItemProperty $testKey -Name 'allow-permanent-delete' -PropertyType DWord -Value 0 | Out-Null
  $x = Remove "$t\bin\report.txt" $forever
  Check 'policy: no permanent delete' ($x.rc -eq 2 -and $x.json.code -match 'policy' -and (There "$t\bin\report.txt")) (Short $x.out)
  $x = Remove "$t\bin\report.txt" @('--yes')
  Check 'policy: the Recycle Bin still works' ($x.rc -eq 0 -and -not (There "$t\bin\report.txt")) (Short $x.out)
  New-File "$t\bin\report.txt"
  New-ItemProperty $testKey -Name 'allow-delete' -PropertyType DWord -Value 0 | Out-Null
  $x = Remove "$t\bin\report.txt" @('--yes')
  Check 'policy: no delete at all' ($x.rc -eq 2 -and $x.json.code -match 'policy' -and (There "$t\bin\report.txt")) (Short $x.out)
  $env:VOLUNDEX_POLICY_REGISTRY = $oldPolicy

  # ---- 9. Admin mode over the API ------------------------------------------------
  Say ''; Say '== Admin mode over the API'
  $token = -join ((1..32) | ForEach-Object { '{0:x}' -f (Get-Random -Maximum 16) })
  foreach ($n in 'one', 'two', 'three') { New-File "$t\api\$n.txt" $n }
  $serve = Start-Process $exe -ArgumentList @('serve', '--port', "$port", '--token', $token) -WindowStyle Hidden -PassThru
  for ($i = 0; $i -lt 75; $i++) { if ((Api GET '/meta').code -eq 200) { break }; Start-Sleep -Milliseconds 200 }
  $id = (Api POST '/scans' @{ path = "$t\api" }).json.id
  for ($i = 0; $i -lt 100 -and (Api GET "/scans/$id").json.state -ne 'done'; $i++) { Start-Sleep -Milliseconds 100 }
  $kids = @{}; (Api GET "/scans/$id/children/0").json.children | ForEach-Object { $kids[$_.name] = $_.id }
  $ask = @{ scan = $id; nodes = @($kids['one.txt']); mode = 'permanent' }
  Check 'a delete without Admin mode is refused' ((Api POST '/delete/preview' $ask).code -eq 403) ''
  $on = Api POST '/admin/mode' @{ enable = $true }; $key = "$($on.json.token)"
  Check 'Admin mode can be turned on' ($on.code -eq 200 -and $key) "status $($on.code) $(if ($on.code -ne 200) { Short $on.text })"
  $p = Api POST '/delete/preview' $ask $key
  $go = @{ planId = $p.json.planId; scan = $id; mode = 'recycle'; items = 1; confirm = 'DELETE' }
  $e = Api POST '/delete' $go $key
  Check 'a plan for one kind of delete does not run as the other' ($p.code -eq 200 -and $e.code -ge 400 -and (There "$t\api\one.txt")) "status $($p.code), $($e.code) $($e.json.code)"
  $p = Api POST '/delete/preview' $ask $key
  Start-Sleep -Milliseconds 50; [IO.File]::WriteAllText("$t\api\one.txt", 'changed after the preview')
  $go = @{ planId = $p.json.planId; scan = $id; mode = 'permanent'; items = 1; confirm = 'DELETE' }
  $e = Api POST '/delete' $go $key
  Check 'a file that changed after the preview is refused with 409' ($e.code -eq 409 -and (There "$t\api\one.txt")) "status $($e.code) $($e.json.code)"
  $p = Api POST '/delete/preview' $ask $key
  Check 'a file that changed since the scan is refused with 409' ($p.code -eq 409 -and $p.json.code -eq 'changed-since-scan' -and -not $p.json.planId) "status $($p.code) $($p.json.code)"
  $ask.nodes = @($kids['two.txt'])
  $p = Api POST '/delete/preview' $ask $key
  $go.planId = $p.json.planId
  $e = Api POST '/delete' $go $key
  $job = $null; for ($i = 0; $i -lt 100; $i++) { $job = (Api GET "/delete/$($e.json.id)").json; if ($job.state -in 'completed', 'partial', 'failed', 'cancelled') { break }; Start-Sleep -Milliseconds 100 }
  Check 'a confirmed delete runs and leaves the rest' ($e.code -eq 202 -and $job.state -eq 'completed' -and -not (There "$t\api\two.txt") -and (There "$t\api\three.txt")) "status $($e.code) $($job.state)"
  Check 'the scan without it has a new number' ($job.newScan -and $job.newScan -ne $id -and (Api GET "/scans/$($job.newScan)").code -eq 200 -and (Api GET "/scans/$id").code -eq 404) "$($job.newScan)"
  $e = Api POST '/delete' $go $key
  Check 'the same plan does not run twice' ($e.code -ge 400 -and $e.code -lt 500) "status $($e.code) $($e.json.code)"
  # The limit gets smaller after the preview. Windows then asks whether to delete
  # for good, and Volundex has to say no.
  New-Hole "$t\late\large.bin" ([long]($max / 2))
  $late = (Api POST '/scans' @{ path = "$t\late" }).json.id
  for ($i = 0; $i -lt 100 -and (Api GET "/scans/$late").json.state -ne 'done'; $i++) { Start-Sleep -Milliseconds 100 }
  $kid = @((Api GET "/scans/$late/children/0").json.children)[0].id
  $p = Api POST '/delete/preview' @{ scan = $late; nodes = @($kid); mode = 'recycle' } $key
  Set-ItemProperty -LiteralPath $binKey -Name MaxCapacity -Value 5 -Type DWord
  $e = Api POST '/delete' @{ planId = $p.json.planId; scan = $late; mode = 'recycle'; items = 1 } $key
  $r = $null; for ($i = 0; $i -lt 150; $i++) { $r = (Api GET "/delete/$($e.json.id)").json; if ($r.state -in 'completed', 'partial', 'failed', 'cancelled') { break }; Start-Sleep -Milliseconds 100 }
  $why = @($r.result.failures)[0]
  Check 'when Windows wants to delete for good after all, the answer is no' ($p.code -eq 200 -and $r.state -eq 'failed' -and $why.code -eq 'recycle-refused-by-shell' -and $why.error -match 'said no' -and (There "$t\late\large.bin")) "status $($p.code), $($e.code) $($r.state), there: $(There "$t\late\large.bin"), $(Short ($why | ConvertTo-Json -Compress))"
  Set-ItemProperty -LiteralPath $binKey -Name MaxCapacity -Value ([int]($max / 1MB)) -Type DWord
  [void](Api POST '/admin/mode' @{ enable = $false })
  $ask.scan = $job.newScan
  Check 'turned off means off' ((Api POST '/delete/preview' $ask $key).code -eq 403) ''
  Stop-Process -Id $serve.Id -Force; [void]$serve.WaitForExit(10000); $serve = $null

  $lines = @(Get-ChildItem -LiteralPath $env:LOCALAPPDATA -Recurse -Filter 'audit*' -File | Get-Content -Encoding UTF8)
  $acts = @($lines | ForEach-Object { try { ($_ | ConvertFrom-Json).action } catch { } })
  $need = 'admin.on', 'admin.off', 'delete.preview', 'delete.begin', 'delete.complete', 'delete.refused'
  $gone = @($need | Where-Object { $acts -notcontains $_ })
  Check 'the audit log has every step' ($gone.Count -eq 0) ("lines $($lines.Count), missing: " + ($gone -join ' '))
  Check 'and neither of the two tokens' ($key -and -not @($lines | Where-Object { $_.Contains($key) -or $_.Contains($token) })) ''

  # ---- 10. the service --------------------------------------------------------------
  $installed = Join-Path $env:ProgramFiles 'Volundex\volundex.exe'
  if (Test-Path -LiteralPath $installed) {
    Say ''; Say '== the Windows service'
    if (Get-Service Volundex -ErrorAction SilentlyContinue) { throw 'a Volundex service is there already' }
    $tokFile = Join-Path $work 'service-token.txt'; Set-Content -LiteralPath $tokFile -Value $token -NoNewline -Encoding ASCII
    $o = & $installed service install --port $svcPort --token $tokFile 2>&1 | Out-String
    Start-Service Volundex -ErrorAction SilentlyContinue
    $port = $svcPort
    for ($i = 0; $i -lt 75; $i++) { if ((Api GET '/meta').code -eq 200) { break }; Start-Sleep -Milliseconds 200 }
    $m = Api GET '/meta'; $on = Api POST '/admin/mode' @{ enable = $true }
    Check 'the service has no Admin mode' ($m.code -eq 200 -and -not $m.json.admin.available -and $on.code -eq 403 -and $on.json.code -match 'service') "status $($on.code) $($on.json.code)"
    Stop-Service Volundex -ErrorAction SilentlyContinue
    & $installed service uninstall 2>&1 | Out-Null
    Check 'the service is removed again' (-not (Get-Service Volundex -ErrorAction SilentlyContinue)) ''
  } else { Say 'NOTE  Volundex is not installed, so the service part is left out' }
}
catch { Check 'the test ran to its end' $false (Short "$_ $($_.InvocationInfo.PositionMessage)" 500) }
finally {
  Say ''; Say '== clean up'
  if ($serve -and -not $serve.HasExited) { Stop-Process -Id $serve.Id -Force }
  $env:LOCALAPPDATA = $oldLocal; $env:VOLUNDEX_POLICY_REGISTRY = $oldPolicy
  Remove-Item $testKey -Recurse -Force -ErrorAction SilentlyContinue
  if ($binKey) { Remove-Item -LiteralPath $binKey -Force -ErrorAction SilentlyContinue }   # of the test disk
  if (Test-Path -LiteralPath $vhd) {
    for ($i = 0; $i -lt 20; $i++) {
      try { Dismount-DiskImage -ImagePath $vhd -ErrorAction Stop | Out-Null } catch { }
      try { [IO.File]::Open($vhd, 'Open', 'ReadWrite', 'None').Close(); break } catch { Start-Sleep -Seconds 3 }
    }
  }
  Remove-Item -LiteralPath $work -Recurse -Force -ErrorAction SilentlyContinue
  Check 'the test disk and the policy key are gone' (-not (Test-Path -LiteralPath $vhd) -and -not (Test-Path $testKey)) ''
}
Say "RESULT $pass passed, $fail failed"
exit [int]($fail -gt 0)
