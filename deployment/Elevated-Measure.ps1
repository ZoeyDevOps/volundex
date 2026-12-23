#Requires -Version 5.1
# Volundex elevated measurements: the paths no unelevated test can reach.
#   1. Event Log: entries without and with a registered source, --register-source,
#      serve audit events (1002), and that no API token reaches the log.
#   2. MFT engine on the system volume: the default (auto) engine, totals against
#      the walker and against the volume's own used space, per top-level folder,
#      then the repeat bench (scripts\bench-mft.ps1). Runs alone; do not use the
#      machine meanwhile.
#   3. On a temporary virtual disk (a VHDX file in %TEMP%): both engines against a
#      tree of known content, including one file with many hard links (also with the
#      folder of its first name excluded), one that shrank after it was named, one
#      with an alternate stream and one compressed the CompactOS way. Then VSS:
#      --vss-create with the VSS service as found (normally stopped, it is
#      demand-started) and again with it running, through a junction, with a
#      full-path exclusion, duplicates of a file that is locked on the live volume,
#      --vss-keep, and clean-up. Before that, a saved scan is brought up to date
#      from the NTFS change journal (volundex refresh) and compared with a new scan.
#   4. The same content read from the detached image files: the VHDX above (MBR)
#      and a dynamic VHD (GPT), both written by Windows.
# A FAIL is a measured product result, not a script error.
#
# What it changes, and undoes: the Volundex event source key (removed again unless
# it existed before), the virtual disk (detached and deleted; its shadow copies
# live on it and go with it, so the system volume's own shadow copies are never
# at risk) and temp files. Event log entries it writes stay in the log.
# Log: %TEMP%\volundex-elevated-measure.log, with PACKAGE-HEADER and RESULT lines.
# Results for the current packages: docs/RELEASE-RUN.md.
param([string]$Exe = '', [switch]$SkipEventLog, [switch]$SkipMft, [switch]$SkipBench, [switch]$SkipVss)
$ErrorActionPreference = 'Continue'
$root    = Split-Path -Parent $PSScriptRoot
if (-not $Exe) { $Exe = Join-Path $root 'build2\volundex.exe' }
$log     = Join-Path $env:TEMP 'volundex-elevated-measure.log'
$work    = Join-Path $env:TEMP ('volundex-measure-' + $PID)
$srcKey  = 'HKLM:\SYSTEM\CurrentControlSet\Services\EventLog\Application\Volundex'
$vol     = $env:SystemDrive            # C:
$port    = 8798
$pass = 0; $fail = 0
function Say($s) { Add-Content -Path $log -Value $s -Encoding UTF8; Write-Host $s }
function Check($n, $ok, $d) { if ($ok) { $script:pass++; Say "PASS  $n  $d" } else { $script:fail++; Say "FAIL  $n  $d" } }
function Sha($p) { (Get-FileHash -LiteralPath $p -Algorithm SHA256).Hash.ToLower() }
function Volundex([string[]]$a) {
  $o = & $exe @a 2>&1 | ForEach-Object { "$_" }
  return @{ rc = $LASTEXITCODE; out = ($o -join "`n") }
}
function Short($s, $n = 260) { $t = ("$s" -replace '\s+', ' ').Trim(); if ($t.Length -gt $n) { $t.Substring(0, $n) + '...' } else { $t } }
# Entries written by source "Volundex" since $t, oldest first.
function Events($t) {
  $x = "*[System[Provider[@Name='Volundex'] and TimeCreated[@SystemTime>='" + $t.ToUniversalTime().ToString('o') + "']]]"
  @(Get-WinEvent -LogName Application -FilterXPath $x -ErrorAction SilentlyContinue | Sort-Object RecordId)
}
function EventText($e) { if ($e.Properties.Count) { "$($e.Properties[0].Value)" } else { '' } }
# ReportEvent is asynchronous: wait for the entry, not for a fixed time.
function WaitEvents($t, $min) { for ($i = 0; $i -lt 50; $i++) { $e = Events $t; if ($e.Count -ge $min) { return $e }; Start-Sleep -Milliseconds 100 }; return (Events $t) }

Set-Content -Path $log -Value ("elevated-measure " + (Get-Date -Format o)) -Encoding UTF8
$admin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
Say "elevated=$admin"
if (-not $admin) { Say 'FAIL  not elevated'; Say 'RESULT 0 passed, 1 failed'; exit 1 }
Say ("PACKAGE-HEADER volundex.exe sha256={0} bytes={1}" -f (Sha $exe), (Get-Item -LiteralPath $exe).Length)
New-Item -ItemType Directory -Path $work -Force | Out-Null
# A private LOCALAPPDATA for the child processes: results must not depend on this
# user's settings.json (threads, priority, excludes, event log) or touch their
# history and audit log.
$env:LOCALAPPDATA = Join-Path $work 'appdata'
New-Item -ItemType Directory -Path $env:LOCALAPPDATA -Force | Out-Null
$base = @('--no-history')

# ---- 1. Event Log -----------------------------------------------------------
if (-not $SkipEventLog) {
Say ''; Say '== Event Log'
$hadSource = Test-Path $srcKey
Say "source registered before: $hadSource"
$nodir = Join-Path $work 'no-such-dir'
if (-not $hadSource) {
  $t = Get-Date
  $r = Volundex (@('scan', $nodir, '--eventlog') + $base)
  $e = WaitEvents $t 1
  Check 'unregistered: a failed scan writes one 1001 Error' ($r.rc -ne 0 -and $e.Count -eq 1 -and $e[0].Id -eq 1001 -and $e[0].Level -eq 2) ("rc=$($r.rc) events=$($e.Count)")
  Check 'unregistered: the entry says how to register the source' ($e.Count -and (EventText $e[0]) -match 'not registered.*--register-source') (Short (EventText $e[0]))
}
$r = Volundex @('--register-source')
$k = Get-ItemProperty $srcKey -ErrorAction SilentlyContinue
Check '--register-source succeeds' ($r.rc -eq 0 -and $k) ("rc=$($r.rc) " + (Short $r.out))
Check 'source values are set' ($k -and $k.EventMessageFile -eq $exe -and $k.TypesSupported -eq 7) ("EventMessageFile=$($k.EventMessageFile) TypesSupported=$($k.TypesSupported)")
$t = Get-Date
$r = Volundex (@('scan', $nodir, '--eventlog') + $base)
$e = WaitEvents $t 1
Check 'registered: a failed scan writes one 1001 Error' ($e.Count -eq 1 -and $e[0].Id -eq 1001 -and $e[0].Level -eq 2) ("rc=$($r.rc) events=$($e.Count)")
Check 'registered: the text carries no fallback notice' ($e.Count -and (EventText $e[0]) -match '^scan failed: ' -and (EventText $e[0]) -notmatch 'not registered') (Short (EventText $e[0]))
Check 'registered: Event Viewer can render the message' ($e.Count -and "$($e[0].Message)" -match 'scan failed') ("rendered=[" + (Short $e[0].Message 120) + "]")

$tok = -join ((1..32) | ForEach-Object { '{0:x}' -f (Get-Random -Maximum 16) })
$fix = Join-Path $work 'tree'; New-Item -ItemType Directory -Path (Join-Path $fix 'sub') -Force | Out-Null
[IO.File]::WriteAllBytes((Join-Path $fix 'one.bin'), (New-Object byte[] 5000))
[IO.File]::WriteAllBytes((Join-Path $fix 'sub\two.bin'), (New-Object byte[] 70000))
[IO.File]::WriteAllText((Join-Path $fix 'three.txt'), 'hello')
$t = Get-Date
$srv = Start-Process $exe -ArgumentList @('serve', '--port', "$port", '--token', $tok, '--eventlog') -PassThru -WindowStyle Hidden
$up = $false
for ($i = 0; $i -lt 100 -and -not $up; $i++) { try { $up = (Invoke-WebRequest -UseBasicParsing "http://127.0.0.1:$port/healthz" -TimeoutSec 2).StatusCode -eq 200 } catch { Start-Sleep -Milliseconds 100 } }
try { Invoke-WebRequest -UseBasicParsing "http://127.0.0.1:$port/api/v1/meta" -TimeoutSec 5 | Out-Null } catch {}
$job = $null
try { $job = Invoke-WebRequest -UseBasicParsing "http://127.0.0.1:$port/api/v1/scans" -Method Post -ContentType 'application/json' -Headers @{ Authorization = "Bearer $tok" } -Body (@{ path = $fix } | ConvertTo-Json) -TimeoutSec 10 } catch { Say ("  scan request error: " + $_.Exception.Message) }
$e = WaitEvents $t 3
Stop-Process -Id $srv.Id -Force -ErrorAction SilentlyContinue
foreach ($x in $e) { Say ("  event id=$($x.Id) level=$($x.Level) " + (Short (EventText $x) 170)) }
Check 'serve writes its audit trail as 1002' ($up -and $e.Count -ge 3 -and -not ($e | Where-Object { $_.Id -ne 1002 })) ("events=$($e.Count)")
Check 'serve: start-up is Information, a refused login is Warning' (($e | Where-Object { $_.Level -eq 4 -and (EventText $_) -match 'bind\.listen' }) -and ($e | Where-Object { $_.Level -eq 3 -and (EventText $_) -match 'auth|401' })) ''
Check 'no API token in any event' (-not ($e | Where-Object { (EventText $_) -match $tok })) ''
$tok = $null
if (-not $hadSource) {
  Remove-Item -LiteralPath $srcKey -Recurse -Force -ErrorAction SilentlyContinue
  Check 'event source removed again (machine as before)' (-not (Test-Path $srcKey)) ''
}
}

# ---- 2. MFT -----------------------------------------------------------------
if (-not $SkipMft) {
  Say ''; Say '== MFT engine'
  function Engine($name) {
    $csv = Join-Path $work "$name.csv"
    $r = Volundex (@('scan', "$vol\", '--engine', $name, '--log-level', 'info', '--csv', $csv, '--depth', '1') + $base)
    $m = [regex]::Match($r.out, 'scan: done engine=(\w+) files=(\d+) dirs=(\d+) bytes=(\d+) elapsed_s=([\d.]+)')
    $rows = @{}; $alloc = [int64]0
    if (Test-Path $csv) {
      $all = @(Import-Csv $csv)
      $alloc = [int64]$all[0].allocated
      foreach ($x in $all | Select-Object -Skip 1) { $rows[$x.path.ToLower()] = $x }
    }
    $warn = @($r.out -split "`n" | Where-Object { $_ -match 'warning|implausible|malformed|could not be read|error' })
    if ($r.rc -lt 0) { $warn += ('process crashed: exit code 0x{0:X8}' -f $r.rc) }
    return [pscustomobject]@{ rc = $r.rc; ok = $m.Success; engine = $m.Groups[1].Value; files = [int64]("0" + $m.Groups[2].Value); dirs = [int64]("0" + $m.Groups[3].Value)
      links = [int64]("0" + [regex]::Match($r.out, '(\d+) extra hardlink').Groups[1].Value)
      bytes = [int64]("0" + $m.Groups[4].Value); secs = $m.Groups[5].Value; alloc = $alloc; rows = $rows; warn = $warn; out = $r.out }
  }
  $v = Get-Volume -DriveLetter $vol[0]; $used = [int64]($v.Size - $v.SizeRemaining)
  Say ("volume $vol $($v.FileSystem) size=$($v.Size) used=$used")
  (& fsutil.exe fsinfo ntfsinfo $vol) | Where-Object { $_ -match 'Mft Valid|Bytes Per (Sector|Cluster|FileRecord)' } | ForEach-Object { Say ("  " + ($_ -replace '\s+', ' ').Trim()) }
  $auto = Volundex (@('scan', "$vol\") + $base)
  $al = @($auto.out -split "`n" | Where-Object { $_ -match '^Done in|error|engine' } | Select-Object -Last 1)
  Check 'the default engine completes an elevated scan of the system volume' ($auto.rc -eq 0) ("rc={0} (0x{0:X8}) {1}" -f $auto.rc, (Short $al))
  $mft = Engine 'mft'; $walk = Engine 'walk'
  foreach ($x in $mft, $walk) {
    Say ("  [{0}] rc={1} files={2} dirs={3} bytes={4} allocated={5} elapsed_s={6}" -f $x.engine, $x.rc, $x.files, $x.dirs, $x.bytes, $x.alloc, $x.secs)
    foreach ($w in $x.warn) { Say ("    " + (Short $w 220)) }
  }
  Check 'MFT scan of the system volume succeeds with the MFT engine' ($mft.ok -and $mft.rc -eq 0 -and $mft.engine -eq 'mft') (Short ($mft.out -split "`n" | Select-Object -Last 2))
  Check 'walker succeeds on the same volume' ($walk.ok -and $walk.rc -eq 0) ''
  # The volume is in use, so a handful of records can change under the scan; a
  # systematic defect shows up in the thousands.
  $unread = @($mft.warn | ForEach-Object { $m = [regex]::Match($_, '(\d+) entries could not be read'); if ($m.Success) { [int64]$m.Groups[1].Value } }) + 0 | Select-Object -First 1
  Check 'MFT engine reads the volume (at most 25 unreadable entries)' ($mft.ok -and $unread -le 25) ("unreadable=$unread")
  Check 'no implausible or malformed MFT records' ($mft.ok -and -not ($mft.warn | Where-Object { $_ -match 'implausible|malformed' })) ''
  if ($mft.ok -and $walk.ok -and $walk.files) {
    $df = 100.0 * ($mft.files - $walk.files) / $walk.files; $dd = 100.0 * ($mft.dirs - $walk.dirs) / $walk.dirs
    $da = 100.0 * ($mft.alloc - $used) / $used
    Check 'file count within 1% of the walker' ([math]::Abs($df) -le 1) ("{0:N2}%" -f $df)
    Check 'folder count within 1% of the walker' ([math]::Abs($dd) -le 1) ("{0:N2}%" -f $dd)
    # Windows keeps shadow copies in System Volume Information, which even an
    # elevated walker may not open; only the MFT engine counts them.
    $svi = "$vol\system volume information"
    $own = if ($mft.rows[$svi]) { [int64]$mft.rows[$svi].size } else { 0 }
    if ($walk.rows[$svi]) { $own -= [int64]$walk.rows[$svi].size }
    $db = $mft.bytes - $own - $walk.bytes; $ds = 100.0 * $db / $walk.bytes
    Check 'logical total within 1% of the walker, without System Volume Information' ([math]::Abs($ds) -le 1) ("{0:N2}% ({1:N1} GiB; left out {2:N1} GiB)" -f $ds, ($db / 1GB), ($own / 1GB))
    $dl = 100.0 * ($mft.links - $walk.links) / $walk.links
    Check 'extra hard-link names within 0.1% of the walker' ([math]::Abs($dl) -le 0.1) ("{0:N3}% ({1} vs {2})" -f $dl, $mft.links, $walk.links)
    Check 'allocated total within 5% of the used space Windows reports' ([math]::Abs($da) -le 5) ("{0:N2}% ({1:N1} GiB vs {2:N1} GiB)" -f $da, ($mft.alloc / 1GB), ($used / 1GB))
    $names = @($mft.rows.Keys) + @($walk.rows.Keys) | Sort-Object -Unique
    $diff = foreach ($n in $names) {
      $a = $mft.rows[$n]; $b = $walk.rows[$n]
      $sa = if ($a) { [int64]$a.size } else { 0 }; $sb = if ($b) { [int64]$b.size } else { 0 }
      $fa = if ($a) { [int64]$a.files } else { 0 }; $fb = if ($b) { [int64]$b.files } else { 0 }
      [pscustomobject]@{ path = $n; size = $sa - $sb; files = $fa - $fb; mft = $sa; walk = $sb }
    }
    Say '  largest top-level differences (mft - walk):'
    $diff | Sort-Object { [math]::Abs($_.size) } -Descending | Select-Object -First 8 | ForEach-Object { Say ("    {0}  bytes={1} (mft {2}, walk {3})  files={4}" -f $_.path, $_.size, $_.mft, $_.walk, $_.files) }
  }
  if (-not $SkipBench) {
  $json = Join-Path $work 'bench.json'
  $b = & powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $root 'scripts\bench-mft.ps1') -Volume $vol -Exe $exe -Repeat 3 -OutFile $json 2>&1 | ForEach-Object { "$_" }
  $brc = $LASTEXITCODE
  $b | Where-Object { $_ -match '^\s*run \d|best of|faster|slower|differ|%|WARN|within' } | ForEach-Object { Say ("  bench " + (Short $_ 200)) }
  Check 'bench-mft.ps1 completes and accepts the counts' ($brc -eq 0) "rc=$brc"
  if (Test-Path $json) {
    $record = Get-Content -LiteralPath $json -Raw | ConvertFrom-Json
    $complete = $true
    foreach ($engine in $record.engines.mft, $record.engines.walk) {
      $complete = $complete -and $engine.runs.Count -eq 3 -and $engine.selectedRun -in 1,2,3
      if ($complete) {
        $best = $engine.runs[$engine.selectedRun - 1]
        $complete = $best.files -eq $engine.files -and $best.seconds -eq $engine.bestSeconds -and $best.filesPerSecond -eq $engine.filesPerSecond
      }
      Say ("  {0} selected={1} coverage={2} counts={3}" -f $engine.engine, $engine.selectedRun, $engine.coverage, ($engine.runs.files -join ','))
    }
    Check 'both benchmark summaries match the selected observation' $complete ''
    $a = $record.engines.mft; $b = $record.engines.walk
    $eligible = $a.countsStable -and $b.countsStable -and $a.bytesStable -and $b.bytesStable -and
                $a.coverage -eq 'complete' -and $b.coverage -eq 'complete' -and $record.countCheck.withinTolerance
    $eligible = $eligible -and $a.status -eq 'ok' -and $b.status -eq 'ok' -and
                $a.bestSeconds -gt 0 -and $b.bestSeconds -gt 0 -and $b.filesPerSecond -gt 0
    $valid = if ($eligible) {
      $record.comparison.available -and $null -ne $record.comparison.speedup -and
        $record.comparison.speedup -eq [math]::Round(($a.filesPerSecond / $b.filesPerSecond), 3)
    } else {
      -not $record.comparison.available -and $null -eq $record.comparison.speedup
    }
    Check 'speed ratio matches selected rates exactly when eligible' $valid "eligible=$eligible available=$($record.comparison.available)"
  } else { Check 'benchmark wrote its measurement record' $false '' }
  if (Test-Path $json) { Copy-Item $json (Join-Path $env:TEMP 'volundex-elevated-measure-bench.json') -Force }

  # How long does it take to bring a saved scan up to date, next to a new scan?
  # Only on a throw-away test computer a missing journal is made on the system drive.
  Say ''; Say '== a saved scan brought up to date, next to a new scan'
  & fsutil.exe usn queryjournal $vol 2>&1 | Out-Null; $journal = $LASTEXITCODE -eq 0
  if (-not $journal -and $env:CI) { & fsutil.exe usn createjournal m=33554432 a=8388608 $vol 2>&1 | Out-Null; $journal = $LASTEXITCODE -eq 0 }
  if ($journal) {
    $saved = Join-Path $work 'whole.volundex'; $other = Join-Path $work 'other.volundex'; $few = Join-Path $work 'few'
    New-Item -ItemType Directory -Path $few -Force | Out-Null
    function Timed([string[]]$a) { $c = [Diagnostics.Stopwatch]::StartNew(); $x = Volundex $a; $x.secs = $c.Elapsed.TotalSeconds; $x }
    function Middle($v) { @($v | Sort-Object)[1] }
    $x = Volundex (@('scan', "$vol\", '--engine', 'mft', '--usn', '--snapshot', $saved) + $base)
    Check 'the whole drive is saved with its position in the journal' ($x.rc -eq 0 -and $x.out -notmatch 'warning: --usn') "rc=$($x.rc)"
    $up = @(); $table = @(); $folders = @(); $good = $true
    foreach ($round in 1..3) {
      foreach ($i in 1..50) { [IO.File]::WriteAllText("$few\$round-$i.txt", "round $round") }
      $r = Timed @('refresh', $saved)
      $m = Timed (@('scan', "$vol\", '--engine', 'mft', '--snapshot', $other) + $base)
      $w = Timed (@('scan', "$vol\", '--engine', 'walk', '--snapshot', $other) + $base)
      $added = [int]('0' + [regex]::Match($r.out, '(\d+) added').Groups[1].Value)
      $good = $good -and $r.rc -eq 0 -and $m.rc -eq 0 -and $w.rc -eq 0 -and $added -ge 50
      $up += $r.secs; $table += $m.secs; $folders += $w.secs
      Say ('  round {0}: refresh {1:N2} s ({2} added), new scan from the file table {3:N2} s, new scan folder by folder {4:N2} s' -f $round, $r.secs, $added, $m.secs, $w.secs)
    }
    Check 'refresh finds 50 new files on the whole drive, three times' $good (Short $r.out)
    Check 'refresh takes less time than a new scan folder by folder' ((Middle $up) -lt (Middle $folders)) ('middle of three, with saving: refresh {0:N2} s, file table {1:N2} s, folder by folder {2:N2} s' -f (Middle $up), (Middle $table), (Middle $folders))
  } else { Say "  skipped: $vol has no change journal" }
  }
}

# ---- 3. temporary virtual disk: known content, then VSS ---------------------
function Shadows { @(Get-CimInstance Win32_ShadowCopy -ErrorAction SilentlyContinue | ForEach-Object { $_.ID.ToUpper() }) }
function DiskPart([string[]]$lines) {
  $f = Join-Path $work 'diskpart.txt'; Set-Content -LiteralPath $f -Value $lines -Encoding ASCII
  $o = & diskpart.exe /s $f 2>&1 | ForEach-Object { "$_" }
  return @{ rc = $LASTEXITCODE; out = ($o -join "`n") }
}
# Not with DiskPart: on Windows Server 2025 it answers "already detached" and leaves the disk attached.
# Windows can hold on to a disk for a moment (virus scanner, shadow copies).
function Detach([string]$file) {
  $why = ''
  for ($i = 0; $i -lt 20; $i++) {
    try { Dismount-DiskImage -ImagePath $file -ErrorAction Stop | Out-Null } catch { $why = "$_" }
    try { [IO.File]::Open($file, 'Open', 'ReadWrite', 'None').Close(); if ($i) { Say "  the disk was released after $($i * 3) seconds" }; return } catch { Start-Sleep -Seconds 3 }
  }
  Say "  the disk is still in use after a minute (attached: $((Get-DiskImage -ImagePath $file).Attached)): $(Short $why 400)"
}
# Known content in <root>\truth. Returns what a correct scan of it must report.
function MakeTruth($volRoot) {
  $truth = "$volRoot\truth"; $sum = [int64]0; $zero = [int64]0
  for ($i = 0; $i -lt 200; $i++) {
    $dir = "$truth\folder-$($i % 20)"; if ($i -lt 20) { New-Item -ItemType Directory -Path $dir -Force | Out-Null }
    $n = 37 * $i + 1; [IO.File]::WriteAllBytes("$dir\file-$i.bin", (New-Object byte[] $n)); $sum += $n
    if ($i % 20 -eq 0) { $zero += $n }
  }
  [IO.File]::WriteAllBytes("$truth\folder-0\linked.bin", (New-Object byte[] 123456)); $sum += 123456
  for ($i = 1; $i -lt 150; $i++) { New-Item -ItemType HardLink -Path ("$truth\folder-$($i % 20)\a-deliberately-long-hard-link-name-{0:D4}-of-the-same-file.bin" -f $i) -Target "$truth\folder-0\linked.bin" | Out-Null }
  # Named while it was 8 MiB, then cut to 4321 bytes: NTFS leaves the old size
  # in the name record, and only the data attribute tells the truth.
  [IO.File]::WriteAllBytes("$truth\folder-1\was-big.bin", (New-Object byte[] 8388608))
  Rename-Item -LiteralPath "$truth\folder-1\was-big.bin" -NewName 'shrunk.bin'
  $fs = [IO.File]::Open("$truth\folder-1\shrunk.bin", 'Open', 'Write'); $fs.SetLength(4321); $fs.Close(); $sum += 4321
  # 100 bytes and a 5000-byte alternate stream: the size of the file is 100.
  [IO.File]::WriteAllBytes("$truth\folder-2\with-stream.txt", (New-Object byte[] 100)); $sum += 100
  Set-Content -LiteralPath "$truth\folder-2\with-stream.txt" -Stream extra -Value ('y' * 5000) -NoNewline
  # CompactOS compression: 1 MiB long, the compressed data in a stream of its own.
  [IO.File]::WriteAllBytes("$truth\folder-3\compact.txt", [Text.Encoding]::ASCII.GetBytes('abcdefgh' * 131072)); $sum += 1048576
  $c = & compact.exe /c /exe:xpress4k "$truth\folder-3\compact.txt" 2>&1 | ForEach-Object { "$_" }
  Say ('  compact.exe: ' + (Short ($c -join ' ') 200))
  # Without folder-0 its ten files go, but linked.bin has 142 names elsewhere.
  return [pscustomobject]@{ path = $truth; files = 204; folders = 20; size = $sum; exFiles = 194; exFolders = 19; exSize = $sum - $zero; exLinks = 141 }
}
# Only this temporary NTFS volume is flushed. Test output stays on the host.
function Test-BenchmarkRepeatability([string]$Drive, [string]$Fixture) {
  $marker = Join-Path $Fixture 'bench-change.bin'
  $baseline = @{}
  foreach ($stage in 'baseline','added','restored') {
    if ($stage -eq 'added') { [IO.File]::WriteAllBytes($marker, (New-Object byte[] 8192)) }
    if ($stage -eq 'restored') { Remove-Item -LiteralPath $marker -ErrorAction Stop }
    Write-VolumeCache -DriveLetter $Drive -ErrorAction Stop
    foreach ($engine in 'mft','walk') {
      $result = Volundex (@('bench', ($Drive + ':\'), '--engine', $engine, '--repeat', '5',
                            '--exclude', 'System Volume Information', '--exclude', '$RECYCLE.BIN') + $base)
      $rows = [regex]::Matches($result.out, '(?m)^\s*sample \d+: files=(\d+) folders=(\d+) bytes=(\d+) unreadable=0 depth_stops=0\s*$')
      $ok = $result.rc -eq 0 -and $rows.Count -eq 5
      if ($ok) {
        $first = $rows[0].Groups
        if ($stage -eq 'baseline') {
          $baseline[$engine] = @{files=[int64]$first[1].Value; dirs=[int64]$first[2].Value; bytes=[int64]$first[3].Value}
        }
        $ref = $baseline[$engine]
        $delta = [int]($stage -eq 'added')
        foreach ($row in $rows) {
          $ok = $ok -and $null -ne $ref -and $ref.files -ge 209 -and
                [int64]$row.Groups[1].Value -eq ($ref.files + $delta) -and
                [int64]$row.Groups[2].Value -eq $ref.dirs -and
                [int64]$row.Groups[3].Value -eq ($ref.bytes + 8192 * $delta)
        }
      }
      $detail = if ($ok) { $rows[0].Value.Trim() } else { Short $result.out 650 }
      Check "$engine controlled benchmark $stage (5 repeats)" $ok $detail
    }
  }
}

function TruthRow($csv, $path) { if (Test-Path $csv) { Import-Csv $csv | Where-Object { $_.path -eq $path } } }
function Links($out) { [int]('0' + [regex]::Match($out, '(\d+) extra hardlink').Groups[1].Value) }
# The image files, with no drive letter involved.
function CheckImage($label, $image, $t) {
  $csv = Join-Path $work "image-$label.csv"
  $x = Volundex (@('scan', $image, '--vhd', '--csv', $csv, '--depth', '1') + $base)
  $row = TruthRow $csv ($image + $t.path.Substring(2))
  Say ('    ' + (Short (@($x.out -split "`n" | Where-Object { $_ -match '^VHD|error' }) -join ' ') 300))
  Check "$label image scans exactly, without mounting it" ($x.rc -eq 0 -and $row -and [int64]$row.size -eq $t.size -and [int]$row.files -eq $t.files -and [int]$row.folders -eq $t.folders -and (Links $x.out) -eq 149) ("rc=$($x.rc) files=$($row.files) folders=$($row.folders) size=$($row.size) links=$(Links $x.out)")
}
if (-not $SkipVss) {
  Say ''; Say '== temporary virtual disk'
  $used2 = (Get-PSDrive -PSProvider FileSystem).Name
  $R = ([char[]](90..82) | Where-Object { $used2 -notcontains [string]$_ } | Select-Object -First 1)
  $vhd = Join-Path $work 'measure.vhdx'; $vhd2 = Join-Path $work 'measure.vhd'; $t = $null
  try {
    $d = DiskPart @("create vdisk file=`"$vhd`" maximum=4096 type=expandable", "select vdisk file=`"$vhd`"", 'attach vdisk', 'create partition primary', 'format fs=ntfs quick label=VOLUNDEXTEST', "assign letter=$R")
    $ready = $d.rc -eq 0 -and (Test-Path "${R}:\")
    Check 'temporary NTFS disk is ready' $ready ("${R}: rc=$($d.rc) " + $(if (-not $ready) { Short $d.out 400 }))
    if ($ready) {
      $t = MakeTruth "${R}:"; $truth = $t.path
      $vfix = "${R}:\tree"; New-Item -ItemType Directory -Path "$vfix\sub" -Force | Out-Null
      [IO.File]::WriteAllBytes("$vfix\one.bin", (New-Object byte[] 5000)); [IO.File]::WriteAllBytes("$vfix\sub\two.bin", (New-Object byte[] 70000)); [IO.File]::WriteAllText("$vfix\three.txt", 'hello')
      $vdup = "${R}:\dup"; New-Item -ItemType Directory -Path "$vdup\sub" -Force | Out-Null
      $rnd = New-Object byte[] 1500000; (New-Object Random 7).NextBytes($rnd)
      [IO.File]::WriteAllBytes("$vdup\a.bin", $rnd); [IO.File]::WriteAllBytes("$vdup\sub\b.bin", $rnd)
      & cmd.exe /c "mklink /J ${R}:\link $vfix" 2>&1 | Out-Null
      Write-VolumeCache -DriveLetter $R     # the MFT engine reads the disk, not the cache
      if (-not $SkipBench) { Test-BenchmarkRepeatability $R $truth }
      foreach ($eng in 'mft', 'walk') {
        $csv = Join-Path $work "truth-$eng.csv"
        $x = Volundex (@('scan', "${R}:\", '--engine', $eng, '--csv', $csv, '--depth', '3') + $base)
        $row = TruthRow $csv $truth
        Check "$eng engine is exact on known content ($($t.files) files, $($t.folders) folders, $($t.size) bytes)" ($x.rc -eq 0 -and $row -and [int64]$row.size -eq $t.size -and [int]$row.files -eq $t.files -and [int]$row.folders -eq $t.folders) ("rc=$($x.rc) files=$($row.files) folders=$($row.folders) size=$($row.size)")
        $ur = [regex]::Match($x.out, '(\d+) entries could not be read').Groups[1].Value
        # The walker may not open System Volume Information: one unreadable entry.
        $may = if ($eng -eq 'walk') { 1 } else { 0 }
        Check "$eng engine finds all 149 extra hard-link names, $may unreadable at most" ((Links $x.out) -eq 149 -and [int]"0$ur" -le $may) ("links=$(Links $x.out) unreadable=$([int]"0$ur")")
        $s1 = TruthRow $csv "$truth\folder-2\with-stream.txt"; $s2 = TruthRow $csv "$truth\folder-3\compact.txt"
        Check "$eng engine: streams do not add to a file's size (100 and 1048576 bytes)" ($s1 -and $s1.size -eq '100' -and $s2 -and $s2.size -eq '1048576') ("with-stream=$($s1.size) compact=$($s2.size), on disk $($s2.allocated)")
        $csv = Join-Path $work "ex-$eng.csv"
        $x = Volundex (@('scan', "${R}:\", '--engine', $eng, '--exclude', 'folder-0', '--csv', $csv, '--depth', '1') + $base)
        $row = TruthRow $csv $truth
        Check "$eng engine keeps a file whose first name is excluded ($($t.exFiles) files, $($t.exSize) bytes, 141 extra names)" ($x.rc -eq 0 -and $row -and [int64]$row.size -eq $t.exSize -and [int]$row.files -eq $t.exFiles -and [int]$row.folders -eq $t.exFolders -and (Links $x.out) -eq $t.exLinks) ("rc=$($x.rc) files=$($row.files) folders=$($row.folders) size=$($row.size) links=$(Links $x.out)")
      }

      Say ''; Say '== change journal (volundex refresh)'
      # A saved scan plus the journal must equal a new scan: names, kinds and sizes.
      $u = "${R}:\journal"; New-Item -ItemType Directory -Path "$u\old", "$u\box", "$u\swap" -Force | Out-Null
      foreach ($n in 'stays.txt', 'goes.txt', 'renamed-from.txt', 'moves.txt', 'box\in the box.txt', 'swap\before.txt') { [IO.File]::WriteAllText("$u\$n", "content of $n") }
      foreach ($n in 'grows.bin', 'shrinks.bin', 'several names.bin') { [IO.File]::WriteAllBytes("$u\$n", (New-Object byte[] 60000)) }
      New-Item -ItemType HardLink -Path "$u\old\second name.bin" -Target "$u\several names.bin" | Out-Null
      & fsutil.exe usn createjournal m=33554432 a=4194304 "${R}:" 2>&1 | Out-Null
      Write-VolumeCache -DriveLetter $R
      $snap = Join-Path $work 'journal.volundex'
      function JournalRows([string]$file) {
        $csv = Join-Path $work 'journal.csv'
        $x = Volundex @('export', $file, '--format', 'csv', '--out', $csv)
        if ($x.rc -ne 0) { return @("export rc=$($x.rc)") }
        @(Import-Csv -LiteralPath $csv | Where-Object { $_.path -like "$u*" } | ForEach-Object { "$($_.type) $($_.path) $($_.size) bytes" } | Sort-Object)
      }
      function JournalCheck([string]$name, $x) {
        $got = JournalRows $snap
        $new = Join-Path $work 'journal-new.volundex'
        $y = Volundex (@('scan', "${R}:\", '--engine', 'mft', '--snapshot', $new) + $base)
        $expect = JournalRows $new
        $differ = @(Compare-Object $expect $got | ForEach-Object { "$($_.SideIndicator) $($_.InputObject)" })
        Check "$name ($($expect.Count) rows)" ($x.rc -eq 0 -and $y.rc -eq 0 -and $expect.Count -ge 10 -and $differ.Count -eq 0) ("rc=$($x.rc) rows=$($got.Count) of $($expect.Count) " + ($differ -join '; ') + ' ' + (Short $x.out))
      }
      $x = Volundex (@('scan', "${R}:\", '--engine', 'mft', '--usn', '--snapshot', $snap) + $base)
      $first = JournalRows $snap
      Check 'a scan with --usn saves its position in the journal' ($x.rc -eq 0 -and $first.Count -eq 14 -and $x.out -notmatch 'warning: --usn') ("rc=$($x.rc) rows=$($first.Count) " + (Short $x.out))
      $x = Volundex @('refresh', $snap)
      Check 'refresh without changes leaves the list as it was' ($x.rc -eq 0 -and ((JournalRows $snap) -join '|') -eq ($first -join '|')) (Short $x.out)
      [IO.File]::WriteAllText("$u\new.txt", 'new'); New-Item -ItemType Directory -Path "$u\new-folder" | Out-Null
      [IO.File]::WriteAllText("$u\new-folder\inside.txt", 'inside'); Remove-Item -LiteralPath "$u\goes.txt"
      Rename-Item -LiteralPath "$u\renamed-from.txt" -NewName 'renamed-to.txt'; Move-Item -LiteralPath "$u\moves.txt" -Destination "$u\old\moves.txt"
      Write-VolumeCache -DriveLetter $R
      JournalCheck 'refresh after new, deleted, renamed and moved items equals a new scan' (Volundex @('refresh', $snap))
      [IO.File]::WriteAllBytes("$u\grows.bin", (New-Object byte[] 250000))
      $fs = [IO.File]::Open("$u\shrinks.bin", 'Open', 'Write'); $fs.SetLength(123); $fs.Close()
      Move-Item -LiteralPath "$u\box" -Destination "$u\old\moved box"; [IO.File]::WriteAllText("$u\old\moved box\later.txt", 'later')
      Remove-Item -LiteralPath "$u\swap" -Recurse; New-Item -ItemType Directory -Path "$u\swap" | Out-Null; [IO.File]::WriteAllText("$u\swap\after.txt", 'after')
      Remove-Item -LiteralPath "$u\several names.bin"
      Write-VolumeCache -DriveLetter $R
      JournalCheck 'refresh after new sizes, a moved and a replaced folder and a lost second name equals a new scan' (Volundex @('refresh', $snap))
      & fsutil.exe usn deletejournal /d "${R}:" 2>&1 | Out-Null
      & fsutil.exe usn createjournal m=33554432 a=4194304 "${R}:" 2>&1 | Out-Null
      $x = Volundex @('refresh', $snap)
      Check 'refresh refuses a journal that was replaced' ($x.rc -eq 2 -and $x.out -match 'full scan') ("rc=$($x.rc) " + (Short $x.out))

      Say ''; Say '== VSS (on the temporary disk)'
      # Read the service state before anything here queries shadow copies: the
      # query itself would start the service.
      $state = (Get-Service VSS).Status; Say "VSS service as found: $state ($((Get-Service VSS).StartType))"
      $ours = New-Object System.Collections.ArrayList
      function VssScan($label, [string[]]$extra, $target = $vfix) {
        $j = Join-Path $work "vss-$label.json"; $h = ''
        $x = Volundex (@('scan', $target, '--vss-create', '--json', $j) + $extra + $base)
        foreach ($m in [regex]::Matches($x.out, 'snapshot (\{[0-9A-Fa-f-]{36}\}) created')) { [void]$ours.Add($m.Groups[1].Value.ToUpper()) }
        Say ("  [$label] rc=$($x.rc)")
        foreach ($l in $x.out -split "`n" | Where-Object { $_ -match 'VSS|error|warning|Done in|Scanning' }) { Say ("    " + (Short $l 330)) }
        $report = if (Test-Path -LiteralPath $j -PathType Leaf) {
          Get-Content -LiteralPath $j -Raw -Encoding UTF8 | ConvertFrom-Json
        }
        return [pscustomobject]@{ rc = $x.rc; out = $x.out; size = $report.totals.size; files = $report.totals.files; root = $report.root; source = $report.source }
      }
      $x = VssScan 'as-found' @()
      Check "--vss-create works with the VSS service as found ($state)" ($x.rc -eq 0 -and $x.files -eq '3' -and $x.size -eq '75005') ("rc=$($x.rc) files=$($x.files) size=$($x.size)")
      $before = Shadows       # starts the service if it was stopped
      if ((Get-Service VSS).Status -ne 'Running') { Start-Service VSS -ErrorAction SilentlyContinue }
      Say "VSS service now: $((Get-Service VSS).Status); shadow copies on this machine: $($before.Count)"
      $x = VssScan 'running' @()
      Check '--vss-create scans the shadow copy (3 files, 75005 bytes)' ($x.rc -eq 0 -and $x.files -eq '3' -and $x.size -eq '75005') ("rc=$($x.rc) files=$($x.files) size=$($x.size) root=$($x.root)")
      Check 'the report names the live folder, and the shadow copy as its source' ($x.root -eq $vfix -and $x.source -match '^VSS snapshot \{[0-9A-Fa-f-]{36}\} taken \d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2} UTC$') ("root=$($x.root) source=$($x.source)")
      $x = VssScan 'junction' @() "${R}:\link"
      Check '--vss-create follows a target that is a junction, inside the shadow copy' ($x.rc -eq 0 -and $x.files -eq '3' -and $x.size -eq '75005') ("rc=$($x.rc) files=$($x.files) size=$($x.size)")
      $x = VssScan 'exclude' @('--exclude', "$vfix\sub")
      Check '--vss-create honours a full-path exclusion' ($x.rc -eq 0 -and $x.files -eq '2' -and $x.size -eq '5005') ("rc=$($x.rc) files=$($x.files) size=$($x.size)")
      # One copy is locked on the live volume, so only the shadow copy can be read.
      $lock = [IO.File]::Open("$vdup\a.bin", 'Open', 'ReadWrite', 'None')
      $j = Join-Path $work 'vss-dupes.json'
      $x = Volundex (@('dupes', $vdup, '--vss-create', '--json', $j) + $base)
      $lock.Close()
      foreach ($m in [regex]::Matches($x.out, 'snapshot (\{[0-9A-Fa-f-]{36}\}) created')) { [void]$ours.Add($m.Groups[1].Value.ToUpper()) }
      $g = if (Test-Path $j) { Get-Content $j -Raw | ConvertFrom-Json }
      Check 'dupes --vss-create compares the files in the shadow copy' ($x.rc -eq 0 -and $g -and @($g.groups).Count -eq 1 -and $g.total_wasted -eq 1500000) ("rc=$($x.rc) groups=$(@($g.groups).Count) wasted=$($g.total_wasted)")
      Check '--vss-create leaves no shadow copy behind' (-not (Shadows | Where-Object { $ours -contains $_ })) ''
      $n = $ours.Count
      $x = VssScan 'keep' @('--vss-keep')
      $kept = if ($ours.Count -gt $n) { $ours[$ours.Count - 1] } else { '' }
      Check '--vss-keep leaves the shadow copy in place' ($kept -and (Shadows) -contains $kept) ("id=$kept")
      if ($kept -and (Shadows) -contains $kept) {
        # Treat the tool's message as data. Only remove the new fixture by
        # exact ID, never execute a command parsed from a child process.
        $cmd = [regex]::Match($x.out, 'delete it, elevated, with `([^`]+)`').Groups[1].Value
        $expected = 'powershell "Get-CimInstance Win32_ShadowCopy | Where-Object ID -eq ''' + $kept + ''' | Remove-CimInstance"'
        $valid = $cmd -eq $expected -and $kept -match '^\{[A-F0-9-]{36}\}$' -and $before -notcontains $kept
        if ($valid) {
          Get-CimInstance Win32_ShadowCopy | Where-Object ID -eq $kept | Remove-CimInstance
        }
        Check 'printed cleanup matches the retained copy and removes only its ID' ($valid -and -not ((Shadows) -contains $kept)) "id=$kept"
      }
      foreach ($s in @(Get-CimInstance Win32_ShadowCopy -ErrorAction SilentlyContinue | Where-Object { $ours -contains $_.ID.ToUpper() -and $before -notcontains $_.ID })) { Say "  removing leftover $($s.ID)"; $s | Remove-CimInstance }
      $after = Shadows
      Check 'every earlier shadow copy is still there' (-not ($before | Where-Object { $after -notcontains $_ })) ("before=$($before.Count) after=$($after.Count)")
    }
  } finally {
    if (Test-Path -LiteralPath $vhd) {
      Detach $vhd
      if ($t) { Say ''; Say '== disk images written by Windows'; CheckImage 'VHDX (dynamic, MBR)' $vhd $t }
      Remove-Item -LiteralPath $vhd -Force -ErrorAction SilentlyContinue
      Check 'temporary disk removed again' (-not (Test-Path -LiteralPath $vhd) -and -not (Test-Path "${R}:\")) ''
    }
  }
  if ($t) {
    try {
      $t = $null
      $d = DiskPart @("create vdisk file=`"$vhd2`" maximum=1024 type=expandable", "select vdisk file=`"$vhd2`"", 'attach vdisk', 'convert gpt', 'create partition primary', 'format fs=ntfs quick label=VOLUNDEXTEST', "assign letter=$R")
      if ($d.rc -eq 0 -and (Test-Path "${R}:\")) { $t = MakeTruth "${R}:"; Write-VolumeCache -DriveLetter $R }
      else { Check 'second temporary disk is ready' $false (Short $d.out 400) }
    } finally {
      if (Test-Path -LiteralPath $vhd2) {
        Detach $vhd2
        if ($t) { CheckImage 'VHD (dynamic, GPT)' $vhd2 $t }
        Remove-Item -LiteralPath $vhd2 -Force -ErrorAction SilentlyContinue
        Check 'second temporary disk removed again' (-not (Test-Path -LiteralPath $vhd2) -and -not (Test-Path "${R}:\")) ''
      }
    }
  }
}

Remove-Item -LiteralPath $work -Recurse -Force -ErrorAction SilentlyContinue
Say ''
Say ("PACKAGE sha256 exe=" + (Sha $exe))
Say ("RESULT " + $pass + " passed, " + $fail + " failed")
exit $(if ($fail -eq 0) { 0 } else { 1 })
