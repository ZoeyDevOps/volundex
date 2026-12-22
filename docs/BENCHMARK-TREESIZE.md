# Head-to-head: Volundex vs TreeSize Professional 9.9.1

## 21 December 2026, four programs as administrator (current)

Seconds per run for all of `C:`, in the order of the rounds, with the packages of release run 18
(then still named Dendro: `dendro.exe` `f9da1ecc9b94af65…`), 11:47 to 11:51 UTC. Every run started on a quiet PC.

| | Volundex 1.0.0 | WizTree 4.35 | WinDirStat 2.9.3 | TreeSize 9.9.1 |
|---|---|---|---|---|
| Seconds | 2.79, 2.76, 2.77 | 4.69, 4.75, 4.72 | 5.72, 7.53, 5.81 | 44.89, 42.05, 44.35 |
| Most memory | 1,221 MB | 1,601 MB | 1,279 MB | 646 MB |
| File names counted | 2,907,756 | 2,907,781 | 2,907,768 | 2,909,146 |

- **Order:** Volundex, WizTree, WinDirStat, TreeSize; then the reverse; then WizTree, Volundex, WinDirStat, TreeSize. One
  Volundex run before that, 5.48 s, was the warm-up and does not count.
- **Compared with the day before,** the drive had new firmware (Samsung 990 PRO, 8B2QJXD7 instead of 4B2QJXD7) and the PC
  had been restarted. All four programs were faster than on 20 December, so only part of the gain comes from Volundex.
- **WinDirStat** with writing its list: 10.29, 12.18 and 10.52 s. Commands and limits are the same as below.

## 20 December 2026, four programs (current without administrator rights)

Seconds per run, in the order of the rounds. The middle value counts in [COMPARISON.md](COMPARISON.md), which also has
the limits of this test.

| Scan | Volundex 1.0.0 | WizTree 4.35 | WinDirStat 2.9.3 | TreeSize 9.9.1 |
|---|---|---|---|---|
| `C:` as administrator | 4.61, 5.64, 4.71 | 5.47, 5.51, 5.53 | 8.47, 8.87, 6.79 | 67.05, 62.70, 64.80 |
| `C:` without | 14.97, 14.89, 14.98 | 16.46, 16.02, 16.28 | 26.28, 25.99, 25.51 | 42.34, 41.14, 41.91 |
| `C:\Windows` without | 2.56, 2.60, 2.54 | 2.89, 2.72, 2.91 | 4.08, 4.00, 4.05 | 9.80, 10.12, 10.10 |

- **Commands:** `volundex scan C:\`; `WizTree64.exe "C:" /export=out.csv /admin=0|1 /exportfiles=0 /exportmaxdepth=1`;
  `WinDirStat.exe /SaveTo out.csv C:\`; `TreeSize.exe /NOGUI /EXPAND 1 /SIZEUNIT 0 /CSV out.csv /SCAN C:\`.
- **WinDirStat** always writes every file. Its time ends where that file appears; with the writing, `C:` took 12 to 15 s
  as administrator and 31 s without.
- **Not used:** a first round without administrator rights, in which Windows was scanning the files of the test itself.
  From then on each run waited for a quiet PC.
- **The scan got faster during this test.** In the first quiet round Volundex needed 18.53, 19.24 and 18.91 s for `C:`
  without administrator rights, and WizTree 15.76, 16.38 and 15.79 s. Volundex left two very deep folders for the end and
  then walked them alone. A worker now goes on into a folder it found, which also helps other deep folders. Old against
  new, alternating: 18.45 and 18.74 s against 14.53 and 14.58 s, with the same files and sizes.

## 20 December 2026, against TreeSize only (earlier build that day)

| Run | Program | Wall clock | Peak memory |
|---|---|---|---|
| 1 | TreeSize 9.9.1 | 50.54 s | 900 MB |
| 2 | TreeSize 9.9.1 | 42.87 s | 894 MB |
| 3 | Volundex 1.0.0 | **19.24 s** | 813 MB |
| 4 | TreeSize 9.9.1 | 43.05 s | 763 MB |
| 5 | Volundex 1.0.0 | **20.89 s** | 813 MB |

- **Commands:** `volundex scan C:\` and `TreeSize.exe /NOGUI /EXPAND 1 /SIZEUNIT 0 /CSV out.csv /SCAN C:\`, timed from
  start to exit, nothing else running. Both walk the folders; neither may read the MFT without administrator rights.
- **Machine:** Ryzen 9 9950X3D, Samsung 990 PRO 4 TB, Windows 11 Pro, metadata already in the cache.
- **Totals:** TreeSize 1,449,691,951,753 bytes in 2,946,517 names. Volundex counted 1,568,170 files once and set 1,376,574
  extra hard-link names (37.7 GiB) apart; with `--no-dedupe` it sees 2,944,746 names. The byte totals then differ by
  less than 0.01%. The drive was in use, so small differences are expected.
- **Limits:** one computer, one drive, two and three runs. TreeSize ran with the settings of this installation, in which
  "Track NTFS hardlinks" is off. It may also collect statistics that Volundex reads later. Two earlier Volundex runs in this
  session failed on a quoting mistake in the test script and are not listed.

# 13 December 2026, as administrator (historical)

Measured 2026-12-13 on the same machine, same volume (`C:\`, NTFS, 3.6 TB, 1.3 TB used),
same elevation, within minutes of each other. Both tools were cold on the first run of
their session and warm on later runs.

Binaries under test: TreeSize `TreeSize.exe` SHA-256 prefix `99DF5F575F69302D`,
Volundex `volundex.exe` SHA-256 prefixes `1991AB775CF18639` (single cold runs) and
`4C67B5FDB098CE12` (best-of-3 warm).

> **Historical (pre-fix 2026-12-13 build).** A skipped update-sequence fixup in Volundex's raw
> `$MFT` parser was fixed on 2026-12-14; it invalidated the size/count figures and the timings
> of this run. Treat the 9×–24× head-to-head below as historical throughput evidence only,
> not a valid size or count measurement. The current engine was re-measured
> on 2026-12-19 against Volundex's own walker (`docs/RELEASE-RUN.md` §7), not against TreeSize.

| Tool | Engine | Run | Wall clock | Files reported |
|---|---|---|---|---|
| TreeSize 9.9.1 (trial) | MFT, elevated, `/NOGUI /SCAN C:\ /CSV` | 1 | **54.470 s** | 2,871,448 |
| TreeSize 9.9.1 (trial) | MFT, elevated, same command | 2 | **60.409 s** | 2,871,448 |
| TreeSize 9.9.1 (trial) | unelevated (no MFT access) | 1 | 39.440 s | — |
| Volundex `1991AB775CF18639` | `--engine mft`, single cold run | 1 | **5.853 s** | 1,436,936 |
| Volundex `1991AB775CF18639` | `--engine walk`, single cold run | 1 | 12.018 s | 1,542,780 |
| Volundex `4C67B5FDB098CE12` | `--engine mft`, best of 3 warm | 3 | **2.454 s** | 1,436,936 |

**Volundex's MFT path is 9× to 24× faster than TreeSize on this volume** (cold to warm),
and even Volundex's *slow* engine — the directory walker — is 4.5× faster than TreeSize's
elevated scan.

## Why the file counts differ

TreeSize reports 2,871,448 files; Volundex's walker reports 1,542,780 and additionally
attributes **1,326,421 hardlink names** not counted twice. 1,542,780 + 1,326,421 =
2,869,201, within 0.1% of TreeSize's figure. Both tools see the same universe of names;
they differ in whether a hardlink is counted once (Volundex) or per name (TreeSize). On a
volume with a large `WinSxS`, that is a ~46% difference in the reported file count and a
real difference in the size total.

## What this benchmark is not

- **One machine, one volume.** A 9950X3D with a Samsung 990 PRO. Numbers on a laptop SSD
  or a spinning disk will differ, and the ratio may narrow on slow storage where both
  tools become I/O-bound.
- **TreeSize's run includes its CSV report.** `/CSV` writes a 23-line summary report,
  which costs a second or two; attributing 5 s to it still leaves a >8× gap.
- **Trial edition.** TreeSize was running unlicensed 9.9.1. Its paid edition runs the
  same scan engine; the licence gates features, not the scan.
- **TreeSize's unelevated run was *faster* (39 s) than its elevated one (54–60 s).** That
  is unexplained and recorded as measured, not explained away: it may be doing extra work
  when elevated (ACL/owner collection is visible in its report), or the trial adds
  overhead. No adjustment was made for it.
- **Superseded by a 2026-12-14 re-measurement.** The zeroed records were a skipped update-sequence fixup; after the fix the elevated run reports 0 implausible records, 1,656,137 files and 1.49 TB allocated. Every number in the table above predates that fix.
- **Volundex's pre-fix MFT listed 6.9% fewer files than its own walker** (1,436,936 vs 1,542,780) — a raw-record parser defect fixed on 2026-12-14, not a TreeSize count difference. TreeSize's 2,871,448 names sit 86% above the walker's 1,542,780 because TreeSize counts hardlinks per name while the walker lists 1,326,421 hardlink names separately (2,869,201 total, within 0.1%). A faster scan of slightly incomplete data is still slightly incomplete data (see the superseded note above).

## Reproducing it

```powershell
# TreeSize, elevated, timed
Measure-Command { & "C:\Users\Anna\AppData\Local\Programs\JAM Software\TreeSize\TreeSize.exe" `
    /NOGUI /SCAN "C:\" /CSV "$env:TEMP\ts.csv" }

# Volundex, elevated, timed (repeat 3 for a warm best-of-3)
.\volundex.exe bench C:\ --engine mft --repeat 3
.\volundex.exe bench C:\ --engine walk --repeat 3
```

`scripts/bench-mft.ps1` automates the Volundex half and stamps the result with the binary's
SHA-256; see `docs/MFT-BENCH.md`.
