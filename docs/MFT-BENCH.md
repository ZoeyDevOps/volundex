# Measuring Volundex's MFT engine on a real volume

**22 December 2026 · Run 27.** The system volume produced no valid speed comparison.
Both engines reached two depth limits per repeat. Logical bytes varied even when the MFT
file count stayed at 1,642,572. The walker reported 22 unreadable entries per repeat and
1,642,489 / 1,642,493 / 1,642,496 files. The separate initial walk reported 27 unreadable
entries, 22 of them denied opens. A depth warning identified an existing test directory.
These observations cannot identify individual file changes or isolate the cost of the deep tree.

On a controlled NTFS volume, both engines measured 209 files and 4,987,958 logical bytes,
210 files and 4,996,150 bytes after adding one file, then the original totals after removal.
All five repeats at each stage agreed. The automated test also rejects byte-only changes
with constant counts. See [the release record](RELEASE-RUN.md) section 0.

> **Previous status (2026-12-19): measured elevated on a live `C:`.** The run found more defects than the two
> below: a crash, dropped hard-link names, stale sizes and wrong names. All are fixed; see
> "Elevated re-measure" in section 11. Figures per package set: [RELEASE-RUN.md](RELEASE-RUN.md) §7.
>
> The 2026-12-13 elevated run of `--engine mft` against `C:\` (NTFS, 1.2 TiB
> used) completed: **2.454 s best of three, 1,436,936 files, 525,680 folders,
> 1.2 TiB logical and 1.2 TiB on disk (~585,000 files/s)**, against the
> walker's 7.120 s (best of 3, warm cache) and 216,668 files/s on the same
> volume - roughly 2.9x. Binary `4c67b5fdb098ce12`. A single cold MFT run of the
> same build measured 5.853 s, and the walker's single cold run 12.018 s — both
> recorded in `docs/BENCHMARK-TREESIZE.md`, together with the same-volume
> TreeSize Professional 9.9.1 head-to-head (54.470 s / 60.409 s).
>
> **Those measurements were taken with a parser that is now known to be wrong,
> so they are historical throughput evidence only, not a valid size or count
> measurement.** Two defects were found:
>
> 1. the measured build parsed raw `$MFT` records read with `ReadFile` without
>    applying the update-sequence fixup (audit finding B1). The current source
>    applies the fixup to every raw record - record 0's IOCTL buffer is the only
>    pre-fixed-up input - and a failed check drops the record with a counted
>    error;
> 2. non-resident *named* attributes (`:Zone.Identifier`, `:WofCompressedData`,
>    `:docprops`, ...) had their non-resident tail located after the attribute
>    name instead of at the fixed on-disk offsets 0x10..0x40. The size fields
>    were then read out of the name/runlist bytes, producing random 64-bit
>    sizes (which the 256 TiB plausibility guard zeroed and logged as "~33,000
>    implausible records" on the 2026-12-13 run) and aborting the attribute
>    walk before later attributes were seen.
>
> Both are now covered by synthetic-record tests (section 11), and the `~6.9%`
> MFT-vs-walker count gap was investigated and tied to parser losses (records
> dropped at corrupted attribute walks and extension-record names that were
> never placed when the extension arrived after its base), not to ADS, reparse
> or directory-count differences.

This document describes the one-command harness in `scripts/bench-mft.ps1`, what
its numbers mean, what they do not mean, and how to recognise each way the MFT
engine can fail on a real machine.

---

## 1. What this is

`scripts/bench-mft.ps1` is a PowerShell 5.1 script whose only job is to make the
MFT fast path measurable by an administrator. It:

1. refuses to run unless the PowerShell session is elevated;
2. resolves `volundex.exe`, the target volume, the file system and the free space;
3. runs `volundex.exe bench <volume> --engine mft --repeat N` and
   `volundex.exe bench <volume> --engine walk --repeat N`, capturing both outputs;
4. prints a comparison table and the percentage difference;
5. writes one JSON file recording the timestamp, volume, both results, their raw
   output, and the SHA-256 of the binary.

It never deletes anything, never clears a cache, never touches the registry, and
writes exactly one file: the JSON result.

The reason this exists is narrow and specific. The MFT reader is the product's
headline performance path and the least proven code in it: its parser passes a
synthetic test suite, but until 2026-12-13 no build had ever read `$MFT` from a
mounted volume, because that requires an elevated handle. `volundex selftest`
cannot exercise it against a volume, CI cannot exercise it, and an ordinary
`volundex bench` run cannot exercise it. This harness was the missing instrument;
its first real result is in the banner above and in `docs/BENCHMARK-TREESIZE.md`.

---

## 2. What the benchmark measures — and what it does not

### What it measures

- **Whole-volume scan wall time** for one engine, on one mounted volume, on one
  machine, for one build. `bench` includes tree construction and aggregation,
  not just the raw read.
- **files/s** — files divided by elapsed time. Files only; directories are not
  counted in this rate (they are counted in the Files/Folders columns).
- **MiB/s** — logical bytes divided by elapsed time. The engine's own timing uses
  logical size (`EndOfFile`), not on-disk allocation, and a warm run can exceed
  physical disk bandwidth because the data is in the page cache.
- **Best of N runs** (`--repeat`, default 3). The fastest run is compared, which
  suppresses scheduling noise but is a steady-state number, not an average.
- **Files and folders** reported by each engine, used as a sanity check that the
  two engines saw the same tree.

Both engines run with their default thread settings. `--threads` affects the
walker; the MFT reader streams `$MFT` on one thread. The harness does not tune
either engine, because the question is what the product does as shipped, not
what a hand-tuned walker can do.

The harness uses explicit `--engine mft` and `--engine walk`, never `auto`.
`auto` falls back to the walker when the volume handle cannot be opened, so an
`auto` run could label a walker number as the fast path. An explicit `mft` run
fails instead of falling back; that failure is the measurement.

### What it does not measure

- **Cold cache, controlled.** The first repeat of whichever engine runs first
  pays the cold cost; later repeats are warm. The best-of-N number is therefore
  warm-biased. The harness deliberately does not clear the standby list or
  reboot: that is a system-wide mutation and outside a read-only benchmark's
  remit. For a cold comparison, run the script immediately after a reboot and
  read the per-run lines rather than the best-of line.
- **Other volume shapes.** One run covers one volume. ReFS, deduplicated NTFS,
  4K-native disks, Storage Spaces, VHDs, USB media and volumes with more than
  64 million MFT records each need their own run. See §7 for known limits.
- **The rest of the product.** Exports, snapshots, diff, the treemap and the HTTP
  API are different code paths; a fast `bench` says nothing about them.
- **Memory, CPU, I/O counters or power.** `bench` prints time and rates only. A
  fast scan that needs several hundred MB of RAM is a real trade-off, and this
  harness does not quantify it.
- **A statistically defensible result.** Three repeats give a best-of, not a
  confidence interval. The per-run lines are printed and recorded so variance is
  visible; it is not analysed.
- **Accuracy of sizes.** File and folder counts are compared between engines.
  The total logical and on-disk sizes printed on each `Done in` line are rounded
  to human units and are not compared. If a size mismatch matters, run
  `volundex scan <volume> --engine mft --json ...` and the same with `--engine walk`,
  then compare the reports; that is a separate exercise. The MFT parser fixes
  of 2026-12-14 change size totals, so a size comparison must be made on a
  build that includes them (see section 11).
- **A comparison with other products.** Nothing here runs TreeSize, WizTree or
  WinDirStat. A cross-product claim needs those tools run against the same
  volume, on the same machine, in the same cache state, on the same day.

---

## 3. Why the MFT engine needs elevation

The engine reads the Master File Table as raw bytes. It opens the volume device
with `CreateFileW` on `\\.\C:`, requesting `GENERIC_READ` — that is,
`FILE_READ_DATA` on the raw volume.

```text
CreateFileW(L"\\\\.\\C:", GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL)
```

Windows grants read access to a volume device only to an administrator (and to
SYSTEM). This is not an NTFS permission and not a Volundex policy: NTFS file ACLs
describe files, while `\\.\C:` is the block device underneath the file system.
An ordinary user's token is denied by the device object's security descriptor,
`CreateFileW` fails with `ERROR_ACCESS_DENIED` (5), and Volundex turns that into:

```text
error: MFT engine requires administrator privileges (open the volume handle)
```

The same rule applies to every MFT-based analyzer on Windows. There is no
unprivileged switch for this: the device object's ACL admits Administrators and
SYSTEM, and neither a file ACL nor a share permission changes that. Volundex does
not install a service or a driver and does not elevate itself — it uses the
administrator token it was started with (`src/mft.cpp`, `src/dispatch.cpp`).

Because of that, the harness refuses to run unelevated. A harness that silently
ran only the walker and printed a one-row "comparison" would hide the one fact
an administrator needs to know.

---

## 4. Running it

### Requirements

- Windows 10 1809+ or Windows 11, x64.
- PowerShell 5.1 (the script is 5.1-compatible; it uses no ternary operator, no
  `??`, and no `-Parallel`).
- An **elevated** PowerShell: right-click *Windows PowerShell* → *Run as
  administrator*, or `Start-Process powershell -Verb RunAs`. Verify with
  `whoami /groups | findstr S-1-16-12288` (High Mandatory Level) or `net session`.
- A local NTFS volume with a drive letter. The system drive is the default.
- `volundex.exe`. The script looks for `build\volundex.exe`, then `dist\volundex.exe`,
  the per-user install, Program Files, then `PATH`; `-Exe` overrides.

### The command

```powershell
cd C:\path\to\volundex
.\scripts\bench-mft.ps1
```

With an explicit volume, more repeats, and a named result file:

```powershell
.\scripts\bench-mft.ps1 -Volume D: -Repeat 5 `
    -OutFile C:\Reports\volundex-mft-D-2026-12-13.json
```

`-Help` prints usage and exits 0 without elevation, so it is safe to run from an
ordinary prompt.

### Parameters

| Parameter | Default | Meaning |
|---|---|---|
| `-Volume` | system drive | `C:`, `C:\` or `C`. A folder path or UNC share is rejected: the MFT engine can only start at a volume root, and comparing a folder walk against a whole-volume MFT scan would not be like-for-like. |
| `-Exe` | discovery order above | Path to `volundex.exe`. |
| `-Repeat` | `3` | Passed through as `--repeat`; 1–50. Each engine is run this many times; the fastest run is compared. |
| `-OutFile` | next to the exe | JSON result path. Existing files are never overwritten. |
| `-Help` | — | Usage, exit 0. |

### Exit codes

| Code | Meaning |
|---|---|
| `0` | Both engines completed and the JSON was written. |
| `1` | An engine failed, its output could not be parsed, the requested engine was not the engine that ran, or the two engines reported different file/folder counts (the accuracy check failed). The JSON is still written, with the failure recorded. |
| `2` | The harness could not run: not elevated, bad `-Volume`/`-Repeat`, network or optical drive, exe missing, output path missing/unwritable/existing. |

Exit code 1 is not a harness malfunction; it means the run did not produce a
valid measurement — an engine failed, its output could not be parsed, or the two
engines disagreed about the tree. The tool's own error text is printed verbatim
before the exit.

### What it executes

The two commands, exactly as shown by the harness:

```text
"C:\path\to\volundex.exe" bench C:\ --engine mft  --repeat 3
"C:\path\to\volundex.exe" bench C:\ --engine walk --repeat 3
```

MFT runs first, so if the MFT engine is the one that fails, the failure appears
before the long walk. Each command is run to completion; stderr and stdout are
captured together and printed under `--- mft output (verbatim) ---` and
`--- walk output (verbatim) ---`. No output is paraphrased, and a failure prints
the tool's `error:` line again in red.

---

## 5. Reading the result

The console prints a table shaped like this (values are placeholders; this is
the format, not a measurement):

```text
Comparison (best of --repeat; files/s counts files only, MiB/s is logical bytes)
  Engine      Best s      files/s      MiB/s        Files    Folders
  ------      ------      -------      -----        -----    -------
  mft          <...>        <...>      <...>        <...>      <...>
  walk         <...>        <...>      <...>        <...>      <...>
```

### The columns

- **Best s** — the fastest of the `--repeat` runs. Compare this, not an average
  you compute from the per-run lines; the per-run lines are there to show whether
  the runs varied wildly.
- **files/s** — files only. The MFT engine and the walker both de-duplicate
  hardlinks on NTFS (one inode counted once, extra names flagged `NF_HARDLINK`),
  so this is an inode rate for both, not a directory-entry rate.
- **MiB/s** — logical bytes per second. It is not physical I/O: on a warm run the
  metadata is in the page cache, and both numbers can exceed the disk's
  sequential read bandwidth.
- **Files / Folders** come from the fastest sample identified by `selectedRun`. A tie keeps the first observation. Each row of `runs` retains exact counts, logical bytes, unreadable entries and depth stops.
- A change in logical bytes alone now triggers the CLI benchmark warning. The elevated test verifies the rounded ratio for eligible runs and requires it to be absent otherwise.
- `countsStable` and `bytesStable` compare every repeat to the first. `coverage` is partial if any sample has a read error or depth stop. An older executable without sample records has unknown coverage.
- `powershell -NoProfile -File scripts\bench-mft.ps1 -Selftest` checks transcript parsing and comparison eligibility without touching a volume. The elevated measurement script separately runs five repeats per engine before, during and after a single-file change on a temporary NTFS volume.

### The percentage difference

The harness prints two percentages, both computed against the walker as the
baseline:

```text
MFT vs walk: +<...>% files/s  (<...>x)
             +<...>% wall time, <...> s saved per scan
```

- throughput difference = `(mft files/s ÷ walk files/s − 1) × 100`;
- wall-time difference = `(walk best s − mft best s) ÷ walk best s × 100`.

A negative throughput percentage means the MFT engine was **slower** than the
walker. That is a valid result and must be reported as one; the walker is the
safe default and `--engine auto` already falls back to it. Do not quietly drop a
negative result.

### The accuracy check

File and folder counts must agree within **1%** (the tolerance is in the script
as `$CountTolerancePercent`). If they do not, the harness prints a red warning
and adds a line to the JSON `warnings` array:

```text
WARNING: counts differ by <...>% files / <...>% folders, beyond the 1.0% tolerance.
A faster scan that sees a different number of files is not a valid speed result.
```

A speed win with a different tree is a parser bug, not a performance result. The
most likely causes are a truncated `$MFT` read (the engine stops at 64 million
records), unresolved parent references (orphans are attached to the root and
counted), or a walker that could not read some directories (check the
`Unreadable entries` line). Keep the JSON and file it as a bug; do not publish
the number. The harness exits 1 when this check fails, so a scripted run cannot
mistake it for a valid result.

When the two counts differ, read section 11 before assuming which engine is
wrong. They are not expected to be identical by construction:

- both engines count unique inodes on NTFS (hardlink extra names are flagged
  and counted as links, not files); alternate data streams are attributes, not
  files, in both;
- reparse-point directories are counted as folders and not followed by either
  engine unless `--follow-reparse` is given;
- the MFT engine omits NTFS metafiles (record numbers below 24 and `$Extend`'s
  children) unless `--include-meta` is given, while the walker lists every
  directory entry it can read;
- the walker cannot see files inside directories it lacks permission to open,
  while the MFT engine reads their records. On a real system volume the walker
  can therefore report *fewer* files than the MFT engine, not more.

The 2026-12-13 gap (~6.9% fewer files from MFT) predates the parser fixes in
section 11 and was a parser loss, not an accounting difference.

### The raw output

Each engine's complete output is printed before the table and stored in the
JSON. The lines that matter:

```text
Done in <...>s  <files> files, <folders> folders, <...> logical, <...> on disk  (walk)
  run 1: <...>s  <...> files/s  <...> MiB/s  engine=walk
  best of 2: <...>s  <...> files/s  <...> MiB/s
```

The `engine=` field is checked against the requested engine. If `--engine mft`
ever reports `engine=walk`, the harness marks the run `engine-mismatch` and exits
1 rather than presenting a walker number as the fast path. An
`N entries could not be read` line is recorded as `unreadableEntries`; the
walker may have some, the MFT engine normally has none because it reads records,
not directory entries.

---

## 6. The JSON result file

Default path: next to `volundex.exe`, named
`volundex-bench-<drive>-<yyyyMMdd-HHmmss>.json` (for example
`volundex-bench-C-20261226-224012.json`). `-OutFile` overrides it. An existing file
is never overwritten; choose another path. The parent directory must already
exist — the harness will not create it.

The document is UTF-8 without BOM and has this shape (placeholders, not a
result):

```json
{
  "tool": "bench-mft.ps1",
  "scriptVersion": "1.0.0",
  "schemaVersion": 1,
  "generatedUtc": "<ISO-8601>",
  "generatedLocal": "<ISO-8601 with offset>",
  "host": {
    "name": "<machine>",
    "os": "<caption and version>",
    "cpu": "<processor model>",
    "logicalProcessors": 0,
    "elevated": true
  },
  "volundex": {
    "path": "<absolute path>",
    "sha256": "<64 hex characters>",
    "sizeBytes": 0,
    "lastWriteTimeUtc": "<ISO-8601>",
    "version": "Volundex 1.0.0"
  },
  "volume": {
    "root": "C:\\",
    "fileSystem": "NTFS",
    "label": "<volume label>",
    "driveType": "Fixed",
    "totalBytes": 0,
    "freeBytes": 0,
    "freePercent": 0.0
  },
  "repeat": 3,
  "engines": {
    "mft": {
      "engine": "mft",
      "command": "\"<exe>\" bench C:\\ --engine mft --repeat 3",
      "exitCode": 0,
      "status": "ok",
      "statusDetail": "",
      "bestSeconds": 0.0,
      "filesPerSecond": 0,
      "mibPerSecond": 0.0,
      "bestOf": 3,
      "files": 0,
      "folders": 0,
      "unreadableEntries": 0,
      "countsStable": true,
      "runs": [{ "index": 1, "seconds": 0.0, "filesPerSecond": 0, "mibPerSecond": 0.0, "engine": "mft" }],
      "output": ["<verbatim CLI output line>"],
      "errorText": "",
      "durationSeconds": 0.0
    },
    "walk": { }
  },
  "comparison": {
    "available": true,
    "throughputDeltaPercent": 0.0,
    "timeDeltaPercent": 0.0,
    "speedup": 1.0,
    "timeSavedSeconds": 0.0
  },
  "countCheck": {
    "tolerancePercent": 1.0,
    "fileDeltaPercent": 0.0,
    "folderDeltaPercent": 0.0,
    "withinTolerance": true
  },
  "warnings": [],
  "notes": ["<explanatory strings>"]
}
```

`status` is one of (the `walk` object has exactly the same shape as `mft`):

| Status | Meaning |
|---|---|
| `ok` | The engine completed and its `best of N` line parsed. |
| `failed` | Non-zero exit, or the exe could not be started. `exitCode` and `errorText` carry the evidence. |
| `unparsed` | Exit 0 but the output was not usable evidence (no `best of N` line, or missing/duplicate/inconsistent run, sample or selection records). Treat as a harness/format problem; `statusDetail` says the run, sample or selection records were missing, duplicate or inconsistent. |
| `engine-mismatch` | The engine named in the output is not the engine requested. |

`comparison.available` must be true before using the difference or speedup. It requires two successful engines, matching counts within tolerance, consistent counts and logical bytes across repeats, complete coverage and measurable durations. The script stores null ratios for ineligible runs. A completed measurement can return 0 with no comparison. Engine failures, inconsistent sample records and count mismatches beyond tolerance return 1.

The file contains the machine name, volume label and absolute exe path. Review
it before attaching it to a public issue.

---

## 7. Expected failure modes

Every message below is either printed by the harness itself or appears verbatim
in the captured output before the harness exits 1 (engine failure) or 2 (harness
refusal). Windows error text in parentheses comes from `FormatMessage`, so it is
localised: a Dutch or German Windows will show the same English prefix with a
translated parenthetical. The stable part is the text before the parentheses.

| Situation | What you see | Meaning / what to do |
|---|---|---|
| Not elevated | Harness: `bench-mft.ps1 requires an elevated PowerShell.` (exit 2). Direct CLI: `error: MFT engine requires administrator privileges (open the volume handle)` (exit 1). | The raw volume handle was denied. Relaunch elevated. `-Help` and `-Selftest` work unelevated. |
| Volume is FAT32 or exFAT | `error: mft: FSCTL_GET_NTFS_VOLUME_DATA failed (Incorrect function.) - is this an NTFS volume?` | There is no `$MFT` to read. The harness pre-warns that the volume `reports file system 'FAT32', not NTFS` and still records the failure; the walk result remains valid. Run the benchmark on an NTFS volume. |
| Volume is ReFS | The same `FSCTL_GET_NTFS_VOLUME_DATA failed` message. | ReFS is not NTFS and has no `$MFT`. The walker works; the MFT engine cannot. Use a ReFS run only as a walker baseline. |
| BitLocker, OS volume, unlocked | No error. | BitLocker is transparent below NTFS; once the volume is unlocked the raw read is decrypted normally. Nothing special is required. |
| BitLocker, data volume, locked | Either `bench-mft: no volume information for 'E:\'...` (exit 2) if the volume has no letter, or `error: mft: FSCTL_GET_NTFS_VOLUME_DATA failed (<Windows message>) - is this an NTFS volume?` because NTFS is not mounted on a locked volume. | Unlock it first (`manage-bde -status`, then `manage-bde -unlock E: -RecoveryPassword ...`) and rerun. A locked volume cannot be benchmarked; the walker cannot see its files either. |
| Volume held by chkdsk, format or an imaging tool | `error: mft: cannot open \\.\C: - The process cannot access the file because it is being used by another process.` or `FSCTL_GET_NTFS_VOLUME_DATA failed (Access is denied.)` | Another process holds an exclusive lock on the volume. Volundex opens with `FILE_SHARE_READ \| WRITE \| DELETE`, so ordinary file activity does not block it — only an exclusive volume lock does. Finish or cancel the other operation, then rerun. |
| Elevated but still access denied | `error: MFT engine requires administrator privileges (open the volume handle)` | The token is filtered (UAC elevation was not actually applied to this process), or endpoint security blocks raw volume opens. Check `whoami /groups` for High Mandatory Level and the security product's logs. |
| Path is a folder, not a volume root | Direct CLI: `error: the MFT engine only accepts a volume root such as C:\`. Harness rejects earlier with `'C:\Windows' is not a volume root...` (exit 2). | MFT cannot start inside a directory. Pass `-Volume C:`. |
| Path is a UNC share or network drive | Harness: `'\\server\share' is a network path...` or `'Z:\' is a network drive...` (exit 2). | A share has no local `$MFT`; a network walk measures the network, not the engine. |
| Almost empty or freshly formatted volume | `error: MFT returned an empty tree` | `scan_dispatch` requires more than 16 nodes before it accepts an MFT result; a blank volume can legitimately produce fewer. Benchmark a populated volume. |
| Build compiled with the stub engine | `error: this build was compiled without the MFT engine (VOLUNDEX_STUB_MFT=ON)` | CI smoke builds use `-DVOLUNDEX_STUB_MFT=ON`. Use a release or normal build. |
| Volume removed or locked during the scan | `error: mft: no $MFT records could be read: <reason>` if nothing was read, or an `N entries could not be read` line if the read failed after some records. | The read failed mid-stream. Reattach the volume, stop the locking process, rerun. |
| Corrupt MFT records | Scan may still complete; output includes an `N entries could not be read` line. | The parser counts and skips bad records rather than aborting. A large count on a healthy volume is a parser bug worth filing, with the JSON. |
| More than 64 million MFT records | No explicit error; the MFT file count comes out low. | `src/mft.cpp` stops at `kHardCapRecords = 64M` records. On such a volume the count check against the walker will fail and the harness warns. This is a known limit, not a supported case. |

Two messages are worth recognising because they are not engine failures:

- `error: target does not exist: Z:\` — the drive is not mounted. The harness
  catches this in pre-flight and exits 2 before running anything.
- `error: mft: unsupported path "..." (expected C:, C:\ or \\.\C:)` — the MFT
  reader itself rejects the path shape. The harness normalises `C`, `C:` and
  `C:\` to `C:\` before this can happen.

---

## 8. Interpreting the result

### Now that one elevated run exists (2026-12-13)

An elevated run against `C:\` completed on 2026-12-13 — see the banner and
`docs/BENCHMARK-TREESIZE.md` for the same-volume head-to-head against TreeSize
Professional 9.9.1 (2.454 s warm best-of-3 / 5.853 s cold vs 54.470 s / 60.409 s).
The checklist below is what made that number quotable, and it is what makes the
*next* volume's number quotable:

1. the JSON's `volundex.sha256` matches the binary being discussed;
2. `engines.mft.status` and `engines.walk.status` are both `ok`;
3. `countCheck.withinTolerance` is `true`, and the counts are close, not merely
   inside a generous tolerance;
4. the two engines were measured in the same session, on the same volume, with
   the same `--repeat`;
5. the claim states warm or cold cache, and does not generalise the best-of
   number to a cold first scan;
6. the volume shape is stated (NTFS version, BitLocker on/off, dedupe, 4K
   native, HDD/SSD/VDI).

Two caveats travel with every number quoted from the 2026-12-13 run: its parser
was defective (skipped update-sequence fixup and misread non-resident named
attributes), so its ~33,000 zeroed records and 1.2 TiB total are not valid and
must not be quoted as size results; and TreeSize has been run on this volume
but WizTree has not, so relative claims exist only against TreeSize. The parser
has since been fixed, and the volume was re-measured on 2026-12-19 (section 11).

Anything less is an anecdote. A JSON is evidence; a console screenshot is not,
because it cannot be tied to a binary.

### If the MFT engine is slower, or fails

Report it. The walker is the always-available engine and `--engine auto` falls
back to it in production, so a slow or broken MFT path does not lose data — it
loses the speed story. That is precisely the fact the benchmark exists to
surface, and the JSON is the artifact to attach to the bug.

The `auto` fallback also means a failure can go unnoticed in normal use: the
scan succeeds, just with `engine=walk`. The only way to know which engine a
production scan used is the engine field in its output. A benchmark that shows
`mft` failing is therefore more valuable than a silent fallback.

### One machine is not a fleet

A result from one workstation does not predict a VDI host, a file server with
tens of millions of files, a laptop with a slow SSD, or a volume with dedupe
enabled. Treat the first JSON as the proof that the path works at all, then
measure the volume shapes that matter to the deployment. `README.md`'s existing
walker numbers are explicitly one machine; the MFT numbers will be too.

---

## 9. Recording a result (TEST-PLAN D2)

`TEST-PLAN.md` D2 asks for an elevated MFT scan; D3 asks for a clean unelevated
refusal. This harness is the D2 instrument:

1. open an elevated PowerShell in the repository;
2. run `.\scripts\bench-mft.ps1 -Volume C: -Repeat 3`;
3. archive the JSON next to the release artifact (or in the review ticket) and
   record its path and the `volundex.sha256` value in the D2 sign-off;
4. if the MFT row is `FAILED`, paste the verbatim `error:` line from the JSON
   `errorText` field — that is the evidence for why the fast path failed on that
   volume.

D3 is the harness's own pre-flight check: run it unelevated and it refuses with
exit 2 before `volundex.exe` is started. The direct-CLI equivalent remains
`volundex scan C:\ --engine mft`, which exits 1 with the engine's `error:` line.

The script itself is the repeatable instrument. A reviewer with the same binary
and a similar volume can rerun it and compare hashes; that is the property a
screenshot lacks.

---

## 10. What remains unproven

Elevated runs against one system volume exist (see the banner and section 11). What
they did **not** settle:

- **Real-volume parsing, settled for one volume on 2026-12-19.** The 2026-12-13 run proved
  record 0, the `$MFT` runlist, name and parent resolution and hardlink
  de-duplication work on a live NTFS volume, but it also exposed the parser
  defects described in section 11: ~33,000 records carried impossible sizes
  (counted as errors and zeroed) because raw records were parsed without the
  update-sequence fixup and non-resident named attributes were read at the wrong
  offset. The fixed engine read the same volume with 0 unreadable entries and counts
  within 0.1% of the walker's (section 11).
- **Performance, one machine.** The current engine took 4.18 s against 21.20 s for the walker (best of 3, 1,567,694 files); cold-cache, large-volume and other-filesystem behaviour are
  not. One number is not a benchmark suite.
- **Volume shapes.** ReFS, BitLocker (locked and unlocked data volumes), NTFS
  deduplication, 4K-native disks, Storage Spaces, VHD/VHDX, USB and network
  shares have not been measured. Several of them cannot use MFT at all; the
  documentation above states which.
- **Large volumes.** The 64-million-record cap has never been reached in a test,
  and the point at which memory use becomes a problem on a real MFT scan is
  unknown. The walker's memory profile does not predict the MFT reader's.
- **Corrupt or hostile metadata.** Synthetic malformed records are covered; a
  real volume with a damaged `$MFT`, a stale fixup or an unusual record size is
  not.
- **Cross-product comparison, partial.** TreeSize Professional 9.9.1 has now
  been run against the same volume (`docs/BENCHMARK-TREESIZE.md`, 2026-12-13);
  WizTree and WinDirStat have not, so no relative claim exists for them.
- **A cold-cache MFT number, closed for one volume.** The harness itself does
  not purge caches, but a single cold first run was recorded on 2026-12-13
  (5.853 s) immediately after the warm best-of-3; a controlled post-reboot
  procedure across volume shapes is still missing.

None of these gaps is closed by writing more documentation. Each one closes when
a JSON file exists that names the build, the volume and the machine.

---

## 11. Parser fixes, synthetic evidence and the live re-measure

### What was wrong

Two defects in `src/mft.cpp` produced untrustworthy MFT totals and counts:

1. **Raw records were parsed without the update-sequence fixup** (in the build
   that produced the 2026-12-13 measurements). `ReadFile` returns the on-disk
   record with the USN sitting in the last two bytes of every 512-byte stride.
   Every 8-byte-aligned size field that spans offset 0x1FE (510) had its top two
   bytes replaced by that USN, so the value became at least 2^48 and failed the
   256 TiB plausibility check in `ntfs::plausible_record_size`; those records
   were counted as errors and zeroed. Corrupted attribute `length` fields also
   stopped the attribute walk early, losing the attributes (and sometimes the
   FILE_NAME) that followed. The current source calls `ntfs::apply_fixup()` on
   every record read raw, and record 0 from the IOCTL is the only pre-fixed-up
   buffer that tolerates a failed check.
2. **Non-resident named attributes were decoded with the wrong tail offset.**
   The parser located the non-resident `$DATA` fields after the attribute name
   (`attribute + align(name_offset + 2*name_length)`). On NTFS the non-resident
   fields are at fixed offsets from the attribute start - lowest_vcn 0x10,
   highest_vcn 0x18, runlist_offset 0x20, allocated_size 0x28, data_size 0x30,
   initialized_size 0x38, optional compressed_size 0x40 - and the name is stored
   *after* them (at 0x40, or 0x48 when compressed_size is present). For every
   named non-resident stream (`:Zone.Identifier`, `:WofCompressedData`,
   `:docprops`, ...) the old tail landed on the mapping-pairs array, so
   `alloc_size`/`data_size`/`compressed_size` were read from runlist bytes,
   `lowest_vcn` was usually non-zero (silently dropping the stream) and the
   validation of `runlist_offset` commonly marked the attribute block malformed,
   aborting the walk before later attributes. That is a direct source of both
   impossible 64-bit sizes and lost records.

### What changed in `src/mft.cpp`

- `ntfs::attr_iter_next` reads non-resident fields at the fixed offsets above,
  independent of `name_length`/`name_offset`; presence of `compressed_size` is
  tested by `length >= 0x48` (compressed or sparse flag), not by a shifted tail.
  The same rule is used in `data_part_sizes`.
- Base-record parsing was split into `parse` (fills a `base_core`) and
  `finalize_base` (merge extensions, compute sizes under the plausibility guard,
  build the inode breadth, place names and hardlinks).
- A base record whose only `FILE_NAME` is in an extension record is no longer
  dropped when the extension arrives after it: the parsed base is kept in
  `deferred_names` and finalized by `place_deferred_names`.
- A base emitted with only stale `FILE_NAME` sizes because its `$DATA` was in a
  later extension is kept in `deferred_data`; the late extension recomputes
  `size`, `alloc`, ADS totals, compression triple and slack on the node and
  adjusts `ScanStats::bytes`.
- `merge_late_extensions` now also counts named streams delivered late, rejects
  implausible extension sizes instead of patching them onto a node, and
  `scan_mft` runs `resolve_pending` once more after it so entries queued behind
  a late-parented record are placed rather than stranded. Orphaned inodes are
  registered in `frn_map` so later names/extensions find them.
- `debug_dump_record` tolerates a null debug sink (the selftests have none).

### Count gap: why MFT and the walker disagree

The ~6.9% gap in the 2026-12-13 table (1,436,936 MFT files vs 1,542,780 walker
files) was measured before these fixes. It is consistent with parser losses:
records whose attribute walk aborted before `FILE_NAME`, and extension-record
names (`$ATTRIBUTE_LIST`) that arrived after the base and were dropped or left
weightless. It is not explained by directory-versus-file classification (both
engines use the record/dir attribute), alternate data streams (neither counts
an ADS as a file) or reparse handling (neither follows reparse directories by
default). Two structural differences remain and are expected:

- the MFT engine excludes NTFS metafiles (`record index < 24` and `$Extend`'s
  children) unless `--include-meta` is given; the walker sees them;
- the walker skips directories it cannot open (counted as unreadable entries)
  while the MFT engine still reads their records, so MFT can legitimately
  report **more** files than the walker on a real system volume.

*Update 2026-12-19:* live counts now exist, see "Elevated re-measure, 2026-12-19" below.

### Synthetic test evidence

`volundex selftest` now exercises the parser with synthetic MFT record buffers in
the `ntfs` group (`volundex selftest` does not need elevation):

| Check | What it pins |
|---|---|
| `attrs/named-nonresident-fixed-offsets` | Named non-resident `$DATA` with name at 0x40, sizes at 0x28/0x30 > 4 GiB, runlist after the name |
| `mft/named-nonresident-real-layout` | End-to-end record with `:Zone.Identifier` on the real layout: `alloc` and `ads_bytes` include the named stream, `size` does not, 0 errors |
| `mft/size-fields-over-4gib` | 64-bit `data_size`/`alloc_size` above 4 GiB for an unnamed stream and a named stream |
| `mft/zero-length-file` | Resident `$DATA` with `value_len 0` counts one zero-byte file |
| `mft/impossible-size-clamped-counted` | A > 256 TiB record is zeroed, counted as an error and never summed |
| `mft/corrupt-fixup-dropped-counted` | A record failing the USA check is dropped and counted as an error |
| `mft/extension-late-name-only-base` | Base with no `FILE_NAME` is finalized from a later extension instead of dropped |
| `mft/extension-late-named-stream` | Named `$DATA` arriving in a later extension adds its alloc and ADS bytes |
| `mft/extension-late-data-replaces-fallback` | A continuation-only base gets its authoritative `$DATA` sizes when the first extent arrives late |

The pre-change suite baseline on this checkout was **845 PASS / 0 FAIL** (previous 2026-12-14 build; current 2026-12-22 build: 1428 PASS / 0 FAIL); these
nine checks are new and pass, as do the existing MFT cases
(`mft/compressed-size-from-0x40`, `mft/sparse-size-from-0x40`,
`mft/wof-named-stream-counted`, `mft/extension-before-base-merged`,
`mft/extension-after-base-patched`, `mft/ads-named-streams-summed`, ...). The
suite also contains other groups that may change independently; check
`volundex selftest` on the exact binary being measured.

### Elevated re-measure — exact commands

Run from an **elevated** PowerShell or cmd prompt in the repository root, on a
build that includes this change:

```text
cd <the repository>
set PATH=C:\work\tools\re\toolchain\llvm-mingw-20261104-ucrt-x86_64\bin;C:\work\tools\re\toolchain\cmake-4.4.5-windows-x86_64\bin;C:\work\tools\re\toolchain\ninja;%PATH%
cmake --build build-cli
build-cli\volundex.exe bench C:\ --engine mft --repeat 3
build-cli\volundex.exe bench C:\ --engine walk --repeat 3
```

Or, for the table + JSON with binary hash:

```powershell
.\scripts\bench-mft.ps1 -Volume C: -Repeat 3
```

What to verify before quoting a number: `Done in` from MFT reports **0 entries
could not be read** (no implausible records, no malformed attribute blocks), the
file/folder counts are within the harness tolerance, and the JSON's
`volundex.sha256` matches the binary. Record the JSON path and SHA-256 in the D2
sign-off. `deployment\Elevated-Measure.ps1` does all of this in one go.

---

### Elevated re-measure, 2026-12-19: what a real volume showed

`deployment\Elevated-Measure.ps1` runs both engines on the system volume and on a small disk with known
content. On a `C:` with 1.57 million files and 1.36 million extra hard-link names it found:

| Defect | Effect on this volume | Fix in `src/mft.cpp` |
|---|---|---|
| A reference into the node array was kept while the array grew | **Crash**, every run. Any volume with more names than MFT records was exposed | Values are copied first (`emit_late_names`) |
| Only 32 names were kept per file | 235,201 hard-link names missing, each counted as "could not be read" | Limit raised to 1,024, the NTFS maximum |
| The size stored with a file's *name* could raise the size of its *data* | 9,096 files that had shrunk, 105.7 GB too much | `$DATA` decides whenever it is present |
| The long name sat in a later extension record | 5,550 entries listed under their 8.3 alias, the real name as a hard link | Such records wait for their long name (`place_deferred_names`) |
| Contents of `$Extend`'s folders lost their parent | Entries attached to the volume root, and a false error | Left out together with their folder |
| Reserved records 12-15 have no name | 4 false read errors on every NTFS volume | Ignored |

Each has a regression test in `volundex selftest` that was checked to fail when the defect is put back.

### Independent review, 2026-12-19

Two reviewers who had not written the code read the MFT engine and the VSS code. What they found in the
MFT engine and the image reader was reproduced with test images first, then fixed:

| Defect | Effect | Now |
|---|---|---|
| A hard-linked file's first name was excluded | Its bytes were gone from the totals, although other names stayed | Another name carries them |
| The typed exclusions and `--only-*` filters did the same, in both engines | As above; the file count could wrap to 18446744073709551604 | One shared routine, checked against 120,000 random volumes |
| `$MFT` could only be read in part | Reported as a finished scan | The scan fails; `auto` uses the walker |
| Named streams were added to a file's size | CompactOS files counted twice: full size plus compressed data | Size is the unnamed stream |
| One unreadable folder record | Everything below it was flattened into the root | Only the top of the branch moves |
| Every folder waiting for the next record | Minutes (92 s for 65,536 folders) | Milliseconds |
| Folder chains of 100,000 levels in an image | Crash | Stops at 4,096 levels and says so |
| VHDX reader: entry count and block size unchecked; wrong field layout | Crash on a crafted file, and **every real VHDX refused** | Checked and read as documented in [MS-VHDX] |
| Dynamic VHD: sector bitmap read from the wrong end | Sectors of partly filled blocks mixed up | First sector is the highest bit |

Each has a selftest that was checked to fail when the defect is put back (23 of 23). Random volumes
(300,000, with and without exclusions and `--no-dedupe`) match an independent calculation, and 30,000
damaged record sets and 7,500 damaged images ran clean under AddressSanitizer and UBSan.

Known limits: sequence numbers are not compared, so leftovers of a deleted file in a damaged table are
taken at face value. The walker shows CompactOS-compressed files as 0 bytes on disk (Windows reports
them that way in a folder listing); the MFT engine shows the real figure.

The walker cannot open `System Volume Information`, even elevated. The MFT engine counts it, so its
total is higher by the size of the volume's shadow copies.

**Result with all fixes, on the release packages of 2026-12-19:** 4.18 s against 21.20 s for the walker (best of 3, 1,567,694 files),
5.1 times faster (3.6 to 5.1 across that day's runs); 0 unreadable entries; 1,359,770 extra hard-link names against
1,359,769; space on disk 0.37% below what Windows reports as used. The volume was in
use and counts moved slightly between repeats. Full table and caveats: [RELEASE-RUN.md](RELEASE-RUN.md) §7.

## 12. Related documents

- `README.md` §Performance — the measured walker and MFT numbers, including the
  totals caveat.
- `docs/BENCHMARK-TREESIZE.md` — the same-volume head-to-head against TreeSize
  Professional 9.9.1, with its caveats.
- `TEST-PLAN.md` D2/D3 — the manual version of this measurement and the
  unelevated refusal check.
- `docs/COMPLIANCE.md` G-4 — the gap this harness closed, and the residual
  record-parsing defect it left open.
- `docs/ENTERPRISE-DEPLOYMENT.md` R-3 — the deployment risk that depends on it.
- `docs/ARCHITECTURE.md` — how the MFT reader and the walker fit together.
- `SECURITY.md` — why Volundex never elevates itself or installs a service.
