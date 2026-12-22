#Requires -Version 5.1
<#
.SYNOPSIS
    Measure Volundex's MFT engine against its directory walker on one real volume.

.DESCRIPTION
    Volundex's MFT engine is the fast path: it reads $MFT directly instead of
    walking directories. It is also the least proven path in the product, because
    it needs an elevated handle on \\.\C: and therefore cannot be exercised by an
    ordinary unprivileged test run. This script makes that path measurable in one
    command, on a real mounted volume, and records the result against the build
    that produced it.

    It refuses to run unelevated, resolves volundex.exe and the target volume,
    prints the volume's file system and free space, runs

        volundex.exe bench <volume> --engine mft  --repeat N
        volundex.exe bench <volume> --engine walk --repeat N

    and then prints a comparison table and the percentage difference. The JSON
    result names the binary by SHA-256 so a number can never be detached from the
    build it came from.

    It never deletes anything and writes exactly one file: the JSON result.

.PARAMETER Volume
    Drive-letter volume root to test: C:, C:\ or just C. Default: the system
    drive. The MFT engine only accepts a volume root; folder paths and UNC
    shares are rejected rather than silently measured with the walker.

.PARAMETER Exe
    Path to volundex.exe. Default: build\volundex.exe in this repository, then
    dist\volundex.exe, the per-user install, Program Files, then PATH.

.PARAMETER Repeat
    Passed to volundex as --repeat. Default: 3 (allowed range 1..50). Each engine
    runs this many times and the fastest run is compared.

.PARAMETER OutFile
    Where to write the JSON result. Default: next to volundex.exe, named
    volundex-bench-<drive>-<yyyyMMdd-HHmmss>.json. An existing file is never
    overwritten.

.PARAMETER Selftest
    Check recorded-sample parsing and comparison eligibility without elevation.

.PARAMETER Help
    Print usage and exit 0. Works without elevation.

.EXAMPLE
    .\scripts\bench-mft.ps1

.EXAMPLE
    .\scripts\bench-mft.ps1 -Volume D: -Repeat 5 -OutFile C:\Reports\mft-d.json

.NOTES
    Exit codes: 0 both engines measured and JSON written; 1 an engine failed, its
    output could not be parsed, or the engine counts disagree (JSON is still
    written); 2 the harness could not run (not elevated, bad argument, exe or
    volume missing, JSON unwritable).

    See docs/MFT-BENCH.md for what the numbers do and do not mean.
#>
[CmdletBinding()]
param(
    [string]$Volume = '',
    [string]$Exe = '',
    [int]$Repeat = 3,
    [string]$OutFile = '',
    [switch]$Selftest,
    [switch]$Help
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

$ScriptVersion = '1.1.0'
$CountTolerancePercent = 1.0
$InvariantCulture = [System.Globalization.CultureInfo]::InvariantCulture

# --------------------------------------------------------------------- output

function Write-Usage {
    Write-Host @'
bench-mft.ps1 - measure Volundex's MFT engine against its walker

SYNOPSIS
    One command, run from an elevated PowerShell, that makes Volundex's fast path
    measurable on a real volume.

USAGE
    .\scripts\bench-mft.ps1 [-Volume C:] [-Exe <volundex.exe>] [-Repeat 3] [-OutFile <file.json>]

WHAT IT DOES
    1. Refuses to run unless this PowerShell is elevated (the MFT engine needs
       an administrator handle on the raw volume).
    2. Resolves volundex.exe and the target volume, and prints the file system and
       free space.
    3. Runs, capturing the output of both:
           volundex.exe bench <volume> --engine mft  --repeat N
           volundex.exe bench <volume> --engine walk --repeat N
    4. Prints a comparison table and the percentage difference.
    5. Writes one JSON file naming the build by SHA-256 and recording both
       results, their raw output, and the volume details.

PARAMETERS
    -Volume    Drive-letter volume root: C:, C:\ or C. Default: system drive.
    -Exe       Path to volundex.exe. Default: build\volundex.exe in this repo, then
               dist\volundex.exe, the per-user install, Program Files, then PATH.
    -Repeat    Passed to volundex as --repeat. Default 3 (allowed 1..50).
    -OutFile   JSON output path. Default: next to volundex.exe. Existing files are
               not overwritten.
    -Help      Print this text and exit 0. Works without elevation.

EXIT CODES
    0  both engines measured and the JSON was written
    1  an engine failed, its output could not be parsed, or the engines' file
       counts disagree (the JSON is still written)
    2  the harness could not run (not elevated, bad volume, exe missing,
       output path not writable)

SAFETY
    This script never deletes anything and writes only the JSON file. It does
    not clear the cache, touch the registry, or change any system setting.

WHAT A RESULT MEANS
    One file describes one build on one volume on one machine. It is not a
    fleet-wide speed claim, and until it has been produced on a real volume in
    an elevated session, no Volundex MFT throughput claim is defensible.
'@
}

function Write-ElevationRequired {
    Write-Host ''
    Write-Host 'bench-mft.ps1 requires an elevated PowerShell.' -ForegroundColor Red
    Write-Host ''
    Write-Host 'Why:  the MFT engine opens the raw volume handle \\.\C: with FILE_READ_DATA to'
    Write-Host '      read the Master File Table. Windows grants that handle only to an'
    Write-Host '      administrator; unelevated, CreateFileW fails with ERROR_ACCESS_DENIED and'
    Write-Host '      the engine stops with:'
    Write-Host ''
    Write-Host '        error: MFT engine requires administrator privileges (open the volume handle)'
    Write-Host ''
    Write-Host '      Nothing can be measured through a handle that cannot be opened, so this'
    Write-Host '      script refuses to start rather than printing a walk-only "comparison".'
    Write-Host ''
    Write-Host 'How:  open PowerShell with "Run as administrator" (or run'
    Write-Host '      Start-Process powershell -Verb RunAs), cd to this repository, then run:'
    Write-Host ''
    Write-Host '        .\scripts\bench-mft.ps1'
    Write-Host ''
    Write-Host 'Exit code 2. -Help works without elevation.'
}

# ------------------------------------------------------------------ formatting

function Format-Int64 {
    param([int64]$Value)
    return $Value.ToString('N0', $InvariantCulture)
}

function Format-Decimal {
    param(
        [double]$Value,
        [string]$Format
    )
    return $Value.ToString($Format, $InvariantCulture)
}

function Format-Bytes {
    param([int64]$Bytes)
    if ($Bytes -lt 0) { return 'unknown' }
    if ($Bytes -ge [double]1099511627776) {
        return ($Bytes / [double]1099511627776).ToString('0.00', $InvariantCulture) + ' TiB'
    }
    if ($Bytes -ge [double]1073741824) {
        return ($Bytes / [double]1073741824).ToString('0.0', $InvariantCulture) + ' GiB'
    }
    if ($Bytes -ge [double]1048576) {
        return ($Bytes / [double]1048576).ToString('0.1', $InvariantCulture) + ' MiB'
    }
    if ($Bytes -ge [double]1024) {
        return ($Bytes / [double]1024).ToString('0', $InvariantCulture) + ' KiB'
    }
    return $Bytes.ToString($InvariantCulture) + ' B'
}

# ------------------------------------------------------------------ pre-flight

function Test-Elevated {
    $identity = [Security.Principal.WindowsIdentity]::GetCurrent()
    $principal = New-Object Security.Principal.WindowsPrincipal($identity)
    return $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
}

function ConvertTo-VolumeRoot {
    param([string]$Value)

    $text = $Value
    if ([string]::IsNullOrWhiteSpace($text)) { $text = $env:SystemDrive }
    $text = $text.Trim()

    if ($text -match '^([A-Za-z])(:\\?)?$') {
        return $matches[1].ToUpperInvariant() + ':\'
    }
    if ($text.StartsWith('\\')) {
        throw ("'{0}' is a network path. The MFT engine reads the local volume's `$MFT; map the share or choose a local volume." -f $text)
    }
    throw ("'{0}' is not a volume root. The MFT engine only accepts a drive letter such as C: or C:\, and a folder path cannot be compared engine-for-engine." -f $text)
}

function Get-VolumeInfo {
    param([string]$Root)

    $letter = $Root.Substring(0, 1)
    $result = $null

    try {
        $v = Get-Volume -DriveLetter $letter -ErrorAction Stop
        if ($null -ne $v) {
            $total = [int64]$v.Size
            $free = [int64]$v.SizeRemaining
            $freePercent = 0.0
            if ($total -gt 0) { $freePercent = [math]::Round(($free / [double]$total) * 100.0, 1) }
            $result = [pscustomobject]@{
                Root        = $Root
                Letter      = $letter
                FileSystem  = [string]$v.FileSystemType
                Label       = [string]$v.FileSystemLabel
                DriveType   = [string]$v.DriveType
                TotalBytes  = $total
                FreeBytes   = $free
                FreePercent = $freePercent
                Source      = 'Get-Volume'
            }
        }
    }
    catch {
        $result = $null
    }

    if ($null -eq $result) {
        try {
            $d = Get-CimInstance -ClassName Win32_LogicalDisk -Filter ("DeviceID='{0}:'" -f $letter) -ErrorAction Stop
            if ($null -ne $d) {
                $typeName = 'Unknown'
                switch ([int]$d.DriveType) {
                    2 { $typeName = 'Removable' }
                    3 { $typeName = 'Fixed' }
                    4 { $typeName = 'Network' }
                    5 { $typeName = 'CD-ROM' }
                    6 { $typeName = 'RAM' }
                    default { $typeName = 'Unknown' }
                }
                $total = [int64]$d.Size
                $free = [int64]$d.FreeSpace
                $freePercent = 0.0
                if ($total -gt 0) { $freePercent = [math]::Round(($free / [double]$total) * 100.0, 1) }
                $result = [pscustomobject]@{
                    Root        = $Root
                    Letter      = $letter
                    FileSystem  = [string]$d.FileSystem
                    Label       = [string]$d.VolumeName
                    DriveType   = $typeName
                    TotalBytes  = $total
                    FreeBytes   = $free
                    FreePercent = $freePercent
                    Source      = 'Win32_LogicalDisk'
                }
            }
        }
        catch {
            $result = $null
        }
    }

    return $result
}

function Get-FixedVolumes {
    $list = New-Object System.Collections.ArrayList
    try {
        $volumes = Get-Volume -ErrorAction Stop
        foreach ($v in $volumes) {
            if ($null -eq $v.DriveLetter) { continue }
            if ([string]$v.DriveType -ne 'Fixed') { continue }
            [void]$list.Add([pscustomobject]@{
                Root       = ([string]$v.DriveLetter).ToUpperInvariant() + ':\'
                FileSystem = [string]$v.FileSystemType
                TotalBytes = [int64]$v.Size
                FreeBytes  = [int64]$v.SizeRemaining
            })
        }
    }
    catch {
        return @()
    }
    return @($list.ToArray() | Sort-Object -Property Root)
}

function Resolve-VolundexExe {
    param([string]$Requested)

    $candidates = New-Object System.Collections.ArrayList

    if (-not [string]::IsNullOrWhiteSpace($Requested)) {
        [void]$candidates.Add($Requested)
    }
    else {
        $repoRoot = Split-Path -Parent $PSScriptRoot
        [void]$candidates.Add((Join-Path $repoRoot 'build\volundex.exe'))
        [void]$candidates.Add((Join-Path $repoRoot 'dist\volundex.exe'))
        if ($env:LOCALAPPDATA) {
            [void]$candidates.Add((Join-Path $env:LOCALAPPDATA 'Programs\Volundex\volundex.exe'))
        }
        if ($env:ProgramFiles) {
            [void]$candidates.Add((Join-Path $env:ProgramFiles 'Volundex\volundex.exe'))
        }
        $onPath = Get-Command -Name 'volundex.exe' -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1
        if ($null -ne $onPath) { [void]$candidates.Add($onPath.Source) }
    }

    foreach ($candidate in $candidates) {
        if (Test-Path -LiteralPath $candidate -PathType Leaf) {
            return (Get-Item -LiteralPath $candidate).FullName
        }
    }

    if (-not [string]::IsNullOrWhiteSpace($Requested)) {
        throw ("volundex.exe not found at '{0}'." -f $Requested)
    }
    throw ("volundex.exe not found. Looked in: {0}. Build it first (.\scripts\build.ps1) or pass -Exe <path>." -f ($candidates -join '; '))
}

function Get-MachineContext {
    $os = [Environment]::OSVersion.VersionString
    $cpu = ''
    try {
        $cim = Get-CimInstance -ClassName Win32_OperatingSystem -ErrorAction Stop
        if ($null -ne $cim -and $cim.Caption) {
            $os = ([string]$cim.Caption).Trim() + ' ' + [string]$cim.Version
        }
    }
    catch {
        $os = [Environment]::OSVersion.VersionString
    }
    try {
        $proc = Get-CimInstance -ClassName Win32_Processor -ErrorAction Stop | Select-Object -First 1
        if ($null -ne $proc) { $cpu = ([string]$proc.Name).Trim() }
    }
    catch {
        $cpu = ''
    }
    return [pscustomobject]@{
        Name              = [Environment]::MachineName
        Os                = $os
        Cpu               = $cpu
        LogicalProcessors = [Environment]::ProcessorCount
    }
}

# ------------------------------------------------------------------- benchmark

function Invoke-VolundexBench {
    param(
        [string]$ExePath,
        [string]$VolumeRoot,
        [string]$Engine,
        [int]$RepeatCount
    )

    $cmdArgs = @('bench', $VolumeRoot, '--engine', $Engine, '--repeat', [string]$RepeatCount)
    $commandLine = ('"{0}" bench {1} --engine {2} --repeat {3}' -f $ExePath, $VolumeRoot, $Engine, $RepeatCount)

    $clock = [System.Diagnostics.Stopwatch]::StartNew()
    $previousPreference = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    $startError = $null
    $exitCode = 0
    $lines = @()
    try {
        $global:LASTEXITCODE = 0
        $lines = @(& $ExePath @cmdArgs 2>&1 | ForEach-Object { [string]$_ })
        $exitCode = $LASTEXITCODE
    }
    catch {
        $startError = $_.Exception.Message
        $exitCode = -1
    }
    finally {
        $ErrorActionPreference = $previousPreference
        $clock.Stop()
    }

    return ConvertFrom-BenchTranscript -Lines $lines -Engine $Engine -RepeatCount $RepeatCount `
        -CommandLine $commandLine -ExitCode $exitCode -StartError $startError -Duration $clock.Elapsed.TotalSeconds
}

function ConvertFrom-BenchTranscript {
    param([string[]]$Lines, [string]$Engine, [int]$RepeatCount, [string]$CommandLine,
          [int]$ExitCode, $StartError, [double]$Duration)

    $runs = New-Object System.Collections.ArrayList
    $reportedEngines = New-Object System.Collections.ArrayList
    $errorLines = New-Object System.Collections.ArrayList
    $doneFiles = New-Object System.Collections.ArrayList
    $doneFolders = New-Object System.Collections.ArrayList
    $bestSeconds = $null
    $bestFilesPerSecond = $null
    $bestMibPerSecond = $null
    $bestOf = 0
    $selected = 0
    $samples = @{}
    $malformed = $false
    $summaryCount = 0
    $selectionCount = 0

    foreach ($line in $lines) {
        if ($line -match '^\s*error:') {
            [void]$errorLines.Add($line)
        }
        elseif ($line -match '^\s*run\s+(\d+):\s+([0-9]+(?:\.[0-9]+)?)s\s+([0-9]+)\s+files/s\s+([0-9]+(?:\.[0-9]+)?)\s+MiB/s\s+engine=(\S+)\s*$') {
            $run = [pscustomobject]@{
                index          = [int]$matches[1]
                seconds        = [double]::Parse($matches[2], $InvariantCulture)
                filesPerSecond = [double]::Parse($matches[3], $InvariantCulture)
                mibPerSecond   = [double]::Parse($matches[4], $InvariantCulture)
                engine         = $matches[5]
                files          = $null
                folders        = $null
                bytes          = $null
                unreadable     = $null
                depthStops     = $null
            }
            [void]$runs.Add($run)
            if ($reportedEngines -notcontains $run.Engine) { [void]$reportedEngines.Add($run.Engine) }
        }
        elseif ($line -match '^\s*best of\s+(\d+):\s+([0-9]+(?:\.[0-9]+)?)s\s+([0-9]+)\s+files/s\s+([0-9]+(?:\.[0-9]+)?)\s+MiB/s\s*$') {
            $summaryCount++
            $bestOf = [int]$matches[1]
            $bestSeconds = [double]::Parse($matches[2], $InvariantCulture)
            $bestFilesPerSecond = [double]::Parse($matches[3], $InvariantCulture)
            $bestMibPerSecond = [double]::Parse($matches[4], $InvariantCulture)
        }
        elseif ($line -match '^\s*sample (\d+): files=(\d+) folders=(\d+) bytes=(\d+) unreadable=(\d+) depth_stops=(\d+)\s*$') {
            $id = [int]$matches[1]
            if ($samples.ContainsKey($id)) { $malformed = $true }
            $samples[$id] = [pscustomobject]@{
                files = [uint64]$matches[2]
                folders = [uint64]$matches[3]
                bytes = [uint64]$matches[4]
                unreadable = [uint64]$matches[5]
                depthStops = [uint64]$matches[6]
            }
        }
        elseif ($line -match '^\s*selected run: (\d+)\s*$') {
            $selectionCount++
            $selected = [int]$matches[1]
        }
        elseif ($line -match '^\s*Done in\s+[0-9.]+s\s+([0-9]+)\s+files,\s+([0-9]+)\s+folders,') {
            [void]$doneFiles.Add([int64]$matches[1])
            [void]$doneFolders.Add([int64]$matches[2])
        }
    }

    $files = $null
    $folders = $null
    $unreadableEntries = $null
    $partial = $false
    $bytesStable = $true
    $countsStable = $true
    # Older executables logged the counts but no winning index. Never pair
    # the last count with the fastest time or infer a winner from rounded times.
    $legacy = $samples.Count -eq 0 -and $selectionCount -eq 0
    if ($runs.Count -ne $RepeatCount -or $summaryCount -ne 1 -or $bestOf -ne $RepeatCount) {
        $malformed = $true
    }
    if ($legacy) {
        if ($doneFiles.Count -ne $RepeatCount) { $malformed = $true }
    } elseif ($samples.Count -ne $RepeatCount -or $selectionCount -ne 1 -or
              $selected -lt 1 -or $selected -gt $RepeatCount) { $malformed = $true }
    for ($i = 0; $i -lt $runs.Count; $i++) {
        $row = $runs[$i]
        if ($row.index -ne ($i + 1)) { $malformed = $true }
        if ($legacy -and $i -lt $doneFiles.Count) {
            $row.files = $doneFiles[$i]
            $row.folders = $doneFolders[$i]
        } elseif ($samples.ContainsKey($row.index)) {
            $sample = $samples[$row.index]
            foreach ($field in 'files','folders','bytes','unreadable','depthStops') {
                $row.$field = $sample.$field
            }
            if ($row.unreadable -or $row.depthStops) { $partial = $true }
        } else { $malformed = $true }
        if ($row.files -ne $runs[0].files -or $row.folders -ne $runs[0].folders) {
            $countsStable = $false
        }
        if ($row.bytes -ne $runs[0].bytes) { $bytesStable = $false }
        if ($row.seconds -lt $bestSeconds) { $malformed = $true }
    }
    if (-not $malformed -and -not $legacy) {
        $winner = $runs[$selected - 1]
        if ($winner.seconds -ne $bestSeconds -or $winner.filesPerSecond -ne $bestFilesPerSecond -or
            $winner.mibPerSecond -ne $bestMibPerSecond) { $malformed = $true }
        $files = $winner.files
        $folders = $winner.folders
        $unreadableEntries = $winner.unreadable
    } elseif ($legacy -and $countsStable -and $runs.Count) {
        $files = $runs[0].files
        $folders = $runs[0].folders
    }

    $status = 'ok'
    $statusDetail = ''
    if ($null -ne $startError) {
        $status = 'failed'
        $statusDetail = 'volundex.exe could not be started: ' + $startError
    }
    elseif ($exitCode -ne 0) {
        $status = 'failed'
        if ($errorLines.Count -eq 0) {
            $statusDetail = 'volundex exited with code ' + $exitCode + ' without printing an "error:" line'
        }
    }
    elseif ($null -eq $bestSeconds -or $null -eq $bestFilesPerSecond -or $null -eq $bestMibPerSecond) {
        $status = 'unparsed'
        $statusDetail = 'volundex exited 0 but its output had no "best of N:" line; this harness may be out of date with the CLI output format'
    }
    elseif ($malformed) {
        $status = 'unparsed'
        $statusDetail = 'Missing, duplicate or inconsistent run data. No comparison can be made.'
    }
    elseif ($reportedEngines.Count -ne 1 -or $reportedEngines -notcontains $Engine) {
        $status = 'engine-mismatch'
        $statusDetail = ("requested engine '{0}' but volundex reported '{1}'" -f $Engine, ($reportedEngines -join ', '))
    }

    return [pscustomobject]@{
        engine            = $Engine
        command           = $commandLine
        exitCode          = $exitCode
        status            = $status
        statusDetail      = $statusDetail
        bestSeconds       = $bestSeconds
        filesPerSecond    = $bestFilesPerSecond
        mibPerSecond      = $bestMibPerSecond
        bestOf            = $bestOf
        files             = $files
        folders           = $folders
        unreadableEntries = $unreadableEntries
        countsStable      = $countsStable
        bytesStable       = $(if ($legacy) { $null } else { $bytesStable })
        selectedRun       = $(if ($legacy) { $null } else { $selected })
        coverage          = $(if ($malformed -or $legacy) { 'unknown' } elseif ($partial) { 'partial' } else { 'complete' })
        runs              = @($runs.ToArray())
        output            = @($lines)
        errorText         = ($errorLines -join [Environment]::NewLine)
        durationSeconds   = [math]::Round($Duration, 3)
    }
}

function Compare-BenchResults {
    param($Mft, $Walk)

    $comparison = [ordered]@{
        available              = $false
        throughputDeltaPercent = $null
        timeDeltaPercent       = $null
        speedup                = $null
        timeSavedSeconds       = $null
    }

    $counts = Compare-BenchCounts -Mft $Mft -Walk $Walk
    if ($Mft.Status -eq 'ok' -and $Walk.Status -eq 'ok' -and $Walk.FilesPerSecond -gt 0 -and
        $Mft.BestSeconds -gt 0 -and $Walk.BestSeconds -gt 0 -and $counts.withinTolerance -and
        $Mft.CountsStable -and $Walk.CountsStable -and $Mft.BytesStable -and $Walk.BytesStable -and
        $Mft.Coverage -eq 'complete' -and $Walk.Coverage -eq 'complete') {
        $speedup = $Mft.FilesPerSecond / $Walk.FilesPerSecond
        $comparison['available'] = $true
        $comparison['speedup'] = [math]::Round($speedup, 3)
        $comparison['throughputDeltaPercent'] = [math]::Round(($speedup - 1.0) * 100.0, 1)
        $comparison['timeSavedSeconds'] = [math]::Round($Walk.BestSeconds - $Mft.BestSeconds, 3)
        if ($Walk.BestSeconds -gt 0) {
            $comparison['timeDeltaPercent'] = [math]::Round((($Walk.BestSeconds - $Mft.BestSeconds) / $Walk.BestSeconds) * 100.0, 1)
        }
    }

    return $comparison
}

function Compare-BenchCounts {
    param($Mft, $Walk)

    $check = [ordered]@{
        tolerancePercent   = $CountTolerancePercent
        fileDeltaPercent   = $null
        folderDeltaPercent = $null
        withinTolerance    = $null
    }

    if ($null -eq $Mft.Files -or $null -eq $Walk.Files -or
        $null -eq $Mft.Folders -or $null -eq $Walk.Folders) { return $check }

    # Cast both sides before subtracting unsigned counts. A zero baseline
    # agrees only with zero and must never hide an extra file or folder.
    $fileDelta = [math]::Abs([double]$Mft.Files - [double]$Walk.Files) * 100.0 / [math]::Max(1.0, [double]$Walk.Files)
    $folderDelta = [math]::Abs([double]$Mft.Folders - [double]$Walk.Folders) * 100.0 / [math]::Max(1.0, [double]$Walk.Folders)

    $check['fileDeltaPercent'] = [math]::Round($fileDelta, 4)
    $check['folderDeltaPercent'] = [math]::Round($folderDelta, 4)
    $check['withinTolerance'] = ($fileDelta -le $CountTolerancePercent -and $folderDelta -le $CountTolerancePercent)

    return $check
}

# ------------------------------------------------------------------ reporting

function Write-BenchOutputBlock {
    param(
        [string]$Label,
        $Result
    )

    Write-Host ('--- {0} output (verbatim) ---' -f $Label)
    if ($Result.Output.Count -eq 0) {
        Write-Host '(no output)'
    }
    else {
        foreach ($line in $Result.Output) {
            Write-Host $line
        }
    }
    Write-Host ('--- end {0} output ---' -f $Label)

    if ($Result.Status -ne 'ok') {
        Write-Host ''
        Write-Host ('{0} engine FAILED (exit {1}).' -f $Label.ToUpperInvariant(), $Result.ExitCode) -ForegroundColor Red
        if ($Result.StatusDetail) {
            Write-Host $Result.StatusDetail -ForegroundColor Red
        }
        if ($Result.ErrorText) {
            Write-Host 'The tool''s own error text, verbatim:' -ForegroundColor Red
            foreach ($line in ($Result.ErrorText -split "`r?`n")) {
                Write-Host $line -ForegroundColor Red
            }
        }
    }
}

function Format-BenchRow {
    param($Result)

    if ($Result.Status -ne 'ok') {
        return ('  {0,-7} {1,10} {2,12} {3,10} {4,12} {5,10}' -f $Result.Engine, 'FAILED', '-', '-', '-', '-')
    }

    $files = '-'
    if ($null -ne $Result.Files) { $files = Format-Int64 -Value $Result.Files }
    $folders = '-'
    if ($null -ne $Result.Folders) { $folders = Format-Int64 -Value $Result.Folders }

    return ('  {0,-7} {1,10} {2,12} {3,10} {4,12} {5,10}' -f `
        $Result.Engine,
        (Format-Decimal -Value $Result.BestSeconds -Format '0.000'),
        (Format-Int64 -Value ([int64]$Result.FilesPerSecond)),
        (Format-Decimal -Value $Result.MibPerSecond -Format '0.0'),
        $files,
        $folders)
}

function Write-ComparisonTable {
    param(
        $Mft,
        $Walk,
        $Comparison,
        $CountCheck
    )

    Write-Host ''
    Write-Host 'Comparison (best of --repeat; files/s counts files only, MiB/s is logical bytes)' -ForegroundColor Cyan
    Write-Host ('  {0,-7} {1,10} {2,12} {3,10} {4,12} {5,10}' -f 'Engine', 'Best s', 'files/s', 'MiB/s', 'Files', 'Folders')
    Write-Host ('  {0,-7} {1,10} {2,12} {3,10} {4,12} {5,10}' -f '------', '------', '-------', '-----', '-----', '-------')
    Write-Host (Format-BenchRow -Result $Mft)
    Write-Host (Format-BenchRow -Result $Walk)

    Write-Host ''
    if ($Comparison.Available) {
        $deltaText = Format-Decimal -Value $Comparison.ThroughputDeltaPercent -Format '+0.0;-0.0;0.0'
        $speedupText = Format-Decimal -Value $Comparison.Speedup -Format '0.00'
        Write-Host ('  MFT vs walk: {0}% files/s  ({1}x)' -f $deltaText, $speedupText)

        $timePercentText = Format-Decimal -Value $Comparison.TimeDeltaPercent -Format '+0.0;-0.0;0.0'
        $savedText = Format-Decimal -Value ([math]::Abs($Comparison.TimeSavedSeconds)) -Format '0.000'
        if ($Comparison.TimeSavedSeconds -ge 0) {
            Write-Host ('               {0}% wall time, {1} s saved per scan' -f $timePercentText, $savedText)
        }
        else {
            Write-Host ('               {0}% wall time, {1} s more per scan' -f $timePercentText, $savedText)
        }
    }
    else {
        Write-Host '  Speed comparison withheld. Both runs need stable counts, complete coverage and matching workloads.' -ForegroundColor Yellow
    }

    if ($Mft.UnreadableEntries -gt 0 -or $Walk.UnreadableEntries -gt 0) {
        Write-Host ('  Unreadable entries: mft {0}, walk {1}' -f (Format-Int64 -Value $Mft.UnreadableEntries), (Format-Int64 -Value $Walk.UnreadableEntries))
    }

    if ($null -ne $CountCheck.WithinTolerance) {
        if ($CountCheck.WithinTolerance) {
            Write-Host ('  Accuracy check: counts agree within {0}% (files {1} vs {2}, folders {3} vs {4}).' -f `
                (Format-Decimal -Value $CountCheck.TolerancePercent -Format '0.0'),
                (Format-Int64 -Value $Mft.Files),
                (Format-Int64 -Value $Walk.Files),
                (Format-Int64 -Value $Mft.Folders),
                (Format-Int64 -Value $Walk.Folders))
        }
        else {
            Write-Host ('  WARNING: counts differ by {0}% files / {1}% folders, beyond the {2}% tolerance.' -f `
                (Format-Decimal -Value $CountCheck.FileDeltaPercent -Format '0.00'),
                (Format-Decimal -Value $CountCheck.FolderDeltaPercent -Format '0.00'),
                (Format-Decimal -Value $CountCheck.TolerancePercent -Format '0.0')) -ForegroundColor Red
            Write-Host '  A faster scan that sees a different number of files is not a valid speed result.' -ForegroundColor Red
            Write-Host '  Treat the MFT row as suspect, keep the JSON, and file it as a parser bug.' -ForegroundColor Red
        }
    }
}

function New-ResultDocument {
    param(
        [string]$ExePath,
        [string]$ExeSha256,
        [int64]$ExeSizeBytes,
        [string]$ExeLastWriteUtc,
        [string]$VolundexVersion,
        $Machine,
        $VolumeInfo,
        [int]$RepeatCount,
        [bool]$IsElevated,
        $MftResult,
        $WalkResult,
        $Comparison,
        $CountCheck,
        $Warnings
    )

    $warningList = New-Object System.Collections.ArrayList
    if ($null -ne $Warnings) {
        foreach ($warning in @($Warnings)) {
            if ($null -ne $warning -and [string]$warning -ne '') {
                [void]$warningList.Add([string]$warning)
            }
        }
    }

    return [ordered]@{
        tool          = 'bench-mft.ps1'
        scriptVersion = $ScriptVersion
        schemaVersion = 1
        generatedUtc  = [DateTime]::UtcNow.ToString('o', $InvariantCulture)
        generatedLocal = [DateTime]::Now.ToString('o', $InvariantCulture)
        host          = [ordered]@{
            name              = $Machine.Name
            os                = $Machine.Os
            cpu               = $Machine.Cpu
            logicalProcessors = $Machine.LogicalProcessors
            elevated          = $IsElevated
        }
        volundex        = [ordered]@{
            path             = $ExePath
            sha256           = $ExeSha256
            sizeBytes        = $ExeSizeBytes
            lastWriteTimeUtc = $ExeLastWriteUtc
            version          = $VolundexVersion
        }
        volume        = [ordered]@{
            root        = $VolumeInfo.Root
            fileSystem  = $VolumeInfo.FileSystem
            label       = $VolumeInfo.Label
            driveType   = $VolumeInfo.DriveType
            totalBytes  = $VolumeInfo.TotalBytes
            freeBytes   = $VolumeInfo.FreeBytes
            freePercent = $VolumeInfo.FreePercent
        }
        repeat        = $RepeatCount
        engines       = [ordered]@{
            mft  = $MftResult
            walk = $WalkResult
        }
        comparison    = $Comparison
        countCheck    = $CountCheck
        warnings      = @($warningList.ToArray())
        notes         = @(
            'selectedRun identifies the fastest row. Its counts and rates come from that same run.'
            'filesPerSecond counts files only; mibPerSecond uses logical bytes, not on-disk allocation.'
            'When comparison.available is false, use these observations only for diagnosis.'
        )
    }
}

function Write-ResultJson {
    param(
        [string]$Path,
        $Document
    )
    $json = ConvertTo-Json -InputObject $Document -Depth 12
    $encoding = New-Object System.Text.UTF8Encoding($false)
    [System.IO.File]::WriteAllText($Path, $json + [Environment]::NewLine, $encoding)
}

# ------------------------------------------------------------------------ main

trap {
    Write-Host ''
    Write-Host ('bench-mft: unexpected failure near line {0}: {1}' -f $_.InvocationInfo.ScriptLineNumber, $_.Exception.Message) -ForegroundColor Red
    exit 2
}

if ($Selftest) {
    $fixture = @(
        'run 1: 2.000s  500 files/s  1.0 MiB/s  engine=mft',
        'sample 1: files=1000 folders=0 bytes=2097152 unreadable=0 depth_stops=0',
        'run 2: 1.000s  1000 files/s  2.0 MiB/s  engine=mft',
        'sample 2: files=1000 folders=0 bytes=2097152 unreadable=0 depth_stops=0',
        'selected run: 2', 'best of 2: 1.000s  1000 files/s  2.0 MiB/s'
    )
    function Read-Fixture([string[]]$Rows) {
        ConvertFrom-BenchTranscript -Lines $Rows -Engine mft -RepeatCount 2 -ExitCode 0
    }
    $good = Read-Fixture $fixture
    if ($good.Status -ne 'ok' -or -not (Compare-BenchResults $good $good).available) { throw 'stable sample' }
    $changed = Read-Fixture ($fixture -replace 'sample 1: files=1000','sample 1: files=1001')
    if ($changed.countsStable -or $changed.files -ne 1000 -or $changed.runs[0].files -ne 1001 -or
        (Compare-BenchResults $changed $good).available) { throw 'one-file change' }
    $first = Read-Fixture @('run 1: 1.000s  1000 files/s  2.0 MiB/s  engine=mft',
        $fixture[1], 'run 2: 2.000s  500 files/s  1.0 MiB/s  engine=mft',
        'sample 2: files=999 folders=0 bytes=2097152 unreadable=0 depth_stops=0','selected run: 1',$fixture[5])
    if ($first.status -ne 'ok' -or $first.files -ne 1000 -or $first.selectedRun -ne 1) { throw 'selected observation' }
    $different = $fixture.Clone()
    $different[1] = $different[1].Replace('2097152','2097153')
    $bytes = Read-Fixture $different
    if ((Compare-BenchResults $bytes $good).available) { throw 'logical byte drift' }
    $partial = Read-Fixture ($fixture -replace 'unreadable=0','unreadable=1')
    if ((Compare-BenchResults $partial $good).available) { throw 'partial read' }
    $depth = Read-Fixture ($fixture -replace 'depth_stops=0','depth_stops=1')
    if ((Compare-BenchResults $good $depth).available) { throw 'truncated scan' }
    if ((Read-Fixture ($fixture -replace 'selected run: 2','selected run: 1')).status -eq 'ok') { throw 'wrong winner' }
    if ((Read-Fixture ($fixture -notmatch 'sample 2:')).status -eq 'ok') { throw 'missing row' }
    if ((Read-Fixture ($fixture + $fixture[1])).status -eq 'ok') { throw 'duplicate row' }
    if ((Read-Fixture ($fixture -replace '1.0 MiB/s  engine=mft','1.0 MiB/s  engine=walk')).status -eq 'ok') { throw 'mixed engines' }
    $extra = Read-Fixture ($fixture -replace 'folders=0','folders=1')
    if ((Compare-BenchResults $extra $good).available) { throw 'folder count differs from zero' }
    $done = 'Done in 1.00s  1000 files, 0 folders,'
    $legacy = Read-Fixture @($done,$fixture[0],$done,$fixture[2],$fixture[5])
    if ($legacy.status -ne 'ok' -or (Compare-BenchResults $legacy $good).available) { throw 'legacy evidence' }
    Write-Output 'Benchmark fixtures 12 passed'
    exit 0
}

if ($Help) {
    Write-Usage
    exit 0
}

if ($Repeat -lt 1 -or $Repeat -gt 50) {
    Write-Host ''
    Write-Host ('bench-mft: -Repeat must be between 1 and 50 (got {0}).' -f $Repeat) -ForegroundColor Red
    exit 2
}

if (-not (Test-Elevated)) {
    Write-ElevationRequired
    exit 2
}

try {
    $volumeRoot = ConvertTo-VolumeRoot -Value $Volume
}
catch {
    Write-Host ''
    Write-Host ('bench-mft: ' + $_.Exception.Message) -ForegroundColor Red
    Write-Host 'Run: .\scripts\bench-mft.ps1 -Help'
    exit 2
}

$volumeInfo = Get-VolumeInfo -Root $volumeRoot
if ($null -eq $volumeInfo) {
    Write-Host ''
    Write-Host ("bench-mft: no volume information for '{0}'. Is the drive mounted and does it have a letter?" -f $volumeRoot) -ForegroundColor Red
    exit 2
}
if ($volumeInfo.DriveType -eq 'Network') {
    Write-Host ''
    Write-Host ("bench-mft: '{0}' is a network drive. A network share has no local `$MFT, and walking it says nothing about the MFT engine." -f $volumeRoot) -ForegroundColor Red
    exit 2
}
if ($volumeInfo.DriveType -eq 'CD-ROM' -or $volumeInfo.DriveType -eq 'NoRootDirectory') {
    Write-Host ''
    Write-Host ("bench-mft: '{0}' is a {1}, not a writable NTFS volume; there is nothing to measure." -f $volumeRoot, $volumeInfo.DriveType) -ForegroundColor Red
    exit 2
}

try {
    $exePath = Resolve-VolundexExe -Requested $Exe
}
catch {
    Write-Host ''
    Write-Host ('bench-mft: ' + $_.Exception.Message) -ForegroundColor Red
    exit 2
}

try {
    $exeItem = Get-Item -LiteralPath $exePath -ErrorAction Stop
    $exeSha256 = (Get-FileHash -LiteralPath $exePath -Algorithm SHA256 -ErrorAction Stop).Hash.ToLowerInvariant()
}
catch {
    Write-Host ''
    Write-Host ('bench-mft: cannot read ''{0}'': {1}' -f $exePath, $_.Exception.Message) -ForegroundColor Red
    exit 2
}

$volundexVersion = $null
$previousPreference = $ErrorActionPreference
$ErrorActionPreference = 'Continue'
try {
    $global:LASTEXITCODE = 0
    $versionLines = @(& $exePath '--version' 2>&1 | ForEach-Object { [string]$_ })
    if ($LASTEXITCODE -eq 0 -and $versionLines.Count -gt 0) {
        $volundexVersion = ($versionLines -join ' ').Trim()
    }
}
catch {
    $volundexVersion = $null
}
finally {
    $ErrorActionPreference = $previousPreference
}

# Resolve the output path before spending minutes on the benchmark, so a bad
# -OutFile fails immediately instead of after the scan.
if ([string]::IsNullOrWhiteSpace($OutFile)) {
    $outFullPath = Join-Path (Split-Path -Parent $exePath) ('volundex-bench-' + $volumeRoot.Substring(0, 1) + '-' + (Get-Date -Format 'yyyyMMdd-HHmmss') + '.json')
}
else {
    try {
        $outFullPath = $PSCmdlet.SessionState.Path.GetUnresolvedProviderPathFromPSPath($OutFile)
    }
    catch {
        Write-Host ''
        Write-Host ('bench-mft: cannot resolve -OutFile ''{0}'': {1}' -f $OutFile, $_.Exception.Message) -ForegroundColor Red
        exit 2
    }
}
$outDir = [System.IO.Path]::GetDirectoryName($outFullPath)
if ([string]::IsNullOrEmpty($outDir)) { $outDir = (Get-Location).Path }
if (-not (Test-Path -LiteralPath $outDir -PathType Container)) {
    Write-Host ''
    Write-Host ("bench-mft: output directory '{0}' does not exist; refusing to create it. Pass an -OutFile in an existing directory." -f $outDir) -ForegroundColor Red
    exit 2
}
if (Test-Path -LiteralPath $outFullPath -PathType Container) {
    Write-Host ''
    Write-Host ("bench-mft: -OutFile '{0}' is a directory; pass a file path." -f $outFullPath) -ForegroundColor Red
    exit 2
}
if (Test-Path -LiteralPath $outFullPath -PathType Leaf) {
    Write-Host ''
    Write-Host ("bench-mft: '{0}' already exists; refusing to overwrite it. Pass a different -OutFile." -f $outFullPath) -ForegroundColor Red
    exit 2
}

$machine = Get-MachineContext
# @() re-collects the function's output: a function that returns one volume
# would otherwise hand back a scalar, and .Count would fail under StrictMode.
$fixedVolumes = @(Get-FixedVolumes)
$warnings = New-Object System.Collections.ArrayList

Write-Host ''
Write-Host ('Volundex MFT benchmark  (script {0})' -f $ScriptVersion) -ForegroundColor Cyan
Write-Host ('  exe        {0}' -f $exePath)
Write-Host ('  sha256     {0}' -f $exeSha256)
if ($volundexVersion) { Write-Host ('  version    {0}' -f $volundexVersion) }
Write-Host ('  host       {0}' -f $machine.Name)
Write-Host ('  os         {0}' -f $machine.Os)
if ($machine.Cpu) { Write-Host ('  cpu        {0} ({1} logical processors)' -f $machine.Cpu, $machine.LogicalProcessors) }

$volumeLine = ('{0}  {1}  {2}' -f $volumeRoot, $volumeInfo.FileSystem, $volumeInfo.DriveType)
if ($volumeInfo.Label) { $volumeLine = $volumeLine + '  "' + $volumeInfo.Label + '"' }
Write-Host ('  volume     {0}' -f $volumeLine)
Write-Host ('  capacity   {0} total, {1} free ({2}% free)' -f `
    (Format-Bytes -Bytes $volumeInfo.TotalBytes),
    (Format-Bytes -Bytes $volumeInfo.FreeBytes),
    (Format-Decimal -Value $volumeInfo.FreePercent -Format '0.0'))
Write-Host ('  repeat     {0} per engine (best of {0} is compared)' -f $Repeat)

if ($fixedVolumes.Count -gt 0) {
    Write-Host '  volumes'
    foreach ($v in $fixedVolumes) {
        $marker = ''
        if ($v.Root -eq $volumeRoot) { $marker = '   <- selected' }
        Write-Host ('             {0}  {1,-6} {2,10} free of {3,10}{4}' -f `
            $v.Root, $v.FileSystem, (Format-Bytes -Bytes $v.FreeBytes), (Format-Bytes -Bytes $v.TotalBytes), $marker)
    }
}

if ($volumeInfo.FileSystem -ne 'NTFS') {
    $warningText = ("volume {0} reports file system '{1}', not NTFS; the MFT engine can only read NTFS and is expected to fail" -f $volumeRoot, $volumeInfo.FileSystem)
    [void]$warnings.Add($warningText)
    Write-Host ''
    Write-Host ('WARNING: ' + $warningText) -ForegroundColor Yellow
    Write-Host '         The walk result will still be recorded so the failure is diagnosable.' -ForegroundColor Yellow
}
if ($volumeInfo.DriveType -eq 'Removable') {
    $warningText = "volume $volumeRoot is removable media; throughput reflects the USB device, not the machine's internal disk"
    [void]$warnings.Add($warningText)
    Write-Host ''
    Write-Host ('WARNING: ' + $warningText) -ForegroundColor Yellow
}

Write-Host ''
Write-Host ('Running: "{0}" bench {1} --engine mft --repeat {2}' -f $exePath, $volumeRoot, $Repeat) -ForegroundColor Cyan
$mft = Invoke-VolundexBench -ExePath $exePath -VolumeRoot $volumeRoot -Engine 'mft' -RepeatCount $Repeat
Write-Host ''
Write-BenchOutputBlock -Label 'mft' -Result $mft

Write-Host ''
Write-Host ('Running: "{0}" bench {1} --engine walk --repeat {2}' -f $exePath, $volumeRoot, $Repeat) -ForegroundColor Cyan
$walk = Invoke-VolundexBench -ExePath $exePath -VolumeRoot $volumeRoot -Engine 'walk' -RepeatCount $Repeat
Write-Host ''
Write-BenchOutputBlock -Label 'walk' -Result $walk

$comparison = Compare-BenchResults -Mft $mft -Walk $walk
$countCheck = Compare-BenchCounts -Mft $mft -Walk $walk
Write-ComparisonTable -Mft $mft -Walk $walk -Comparison $comparison -CountCheck $countCheck

if (-not $comparison.Available) {
    [void]$warnings.Add('Speed comparison withheld. Inspect countsStable, bytesStable, coverage, countCheck and the per-run observations.')
}
if (-not $mft.CountsStable) {
    $warningText = 'the MFT engine reported different file or folder counts between repeats; the tree is not stable and the speed number is suspect'
    [void]$warnings.Add($warningText)
    Write-Host ''
    Write-Host ('WARNING: ' + $warningText) -ForegroundColor Yellow
}
if (-not $walk.CountsStable) {
    $warningText = 'the walker reported different file or folder counts between repeats; the tree changed during the benchmark'
    [void]$warnings.Add($warningText)
    Write-Host ''
    Write-Host ('WARNING: ' + $warningText) -ForegroundColor Yellow
}
if ($null -ne $countCheck.WithinTolerance -and -not $countCheck.WithinTolerance) {
    [void]$warnings.Add(("MFT and walk file counts differ by {0}% (tolerance {1}%); treat the MFT result as suspect" -f $countCheck.FileDeltaPercent, $CountTolerancePercent))
}

$document = New-ResultDocument -ExePath $exePath -ExeSha256 $exeSha256 -ExeSizeBytes ([int64]$exeItem.Length) `
    -ExeLastWriteUtc $exeItem.LastWriteTimeUtc.ToString('o', $InvariantCulture) -VolundexVersion $volundexVersion `
    -Machine $machine -VolumeInfo $volumeInfo -RepeatCount $Repeat -IsElevated (Test-Elevated) `
    -MftResult $mft -WalkResult $walk -Comparison $comparison -CountCheck $countCheck -Warnings $warnings

try {
    Write-ResultJson -Path $outFullPath -Document $document
}
catch {
    Write-Host ''
    Write-Host ('bench-mft: could not write the JSON result to ''{0}'': {1}' -f $outFullPath, $_.Exception.Message) -ForegroundColor Red
    Write-Host 'The benchmark itself ran; rerun with -OutFile pointing at a writable directory.'
    exit 2
}

Write-Host ''
Write-Host ('JSON written: {0}' -f $outFullPath) -ForegroundColor Cyan
Write-Host ('Build SHA-256: {0}' -f $exeSha256)
Write-Host 'Keep this file with the release: it is the evidence tying these numbers to this binary.'

Write-Host ''
if ($mft.Status -ne 'ok') {
    Write-Host 'RESULT: MFT engine FAILED - the fast path was not measured successfully on this volume.' -ForegroundColor Red
    Write-Host 'The walker result, if present, is a control; do not quote an MFT speed figure.'
    exit 1
}
if ($walk.Status -ne 'ok') {
    Write-Host 'RESULT: the walker failed; the comparison is incomplete.' -ForegroundColor Red
    exit 1
}
if ($null -ne $countCheck.WithinTolerance -and -not $countCheck.WithinTolerance) {
    Write-Host 'RESULT: both engines ran, but their file counts disagree; this is not a valid speed result.' -ForegroundColor Red
    exit 1
}
if (-not $comparison.Available) {
    Write-Host 'RESULT: measurements recorded. No speed comparison is available for this sample.' -ForegroundColor Yellow
    exit 0
}
Write-Host 'RESULT: both engines completed. This is one build on one volume on one machine.' -ForegroundColor Green
Write-Host 'A cross-product speed claim additionally needs the same measurement on the same volume.'
exit 0
