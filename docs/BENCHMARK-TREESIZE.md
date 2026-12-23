# The speed test, run by run

These are all the runs behind the speed numbers on the [front page](../README.md) and in the [comparison](COMPARISON.md#speed-measured). The middle
one of three counts.

**The computer:** AMD Ryzen 9 9950X3D, 64 GB of memory, Samsung 990 PRO of 4 TB, Windows 11 Pro. The `C:` drive held 1.3 TiB in
2.9 million file names.

**The programs:** Volundex 1.0.0, WizTree 4.35, WinDirStat 2.9.3 and TreeSize Professional 9.9.1 (trial).

## As administrator, 21 December 2026

Seconds for all of `C:`, in the order of the rounds.

| | Volundex | WizTree | WinDirStat | TreeSize |
|---|---|---|---|---|
| Seconds | 2.79, 2.76, 2.77 | 4.69, 4.75, 4.72 | 5.72, 7.53, 5.81 | 44.89, 42.05, 44.35 |
| Most memory | 1,221 MB | 1,601 MB | 1,279 MB | 646 MB |
| File names counted | 2,907,756 | 2,907,781 | 2,907,768 | 2,909,146 |

- **Order:** Volundex, WizTree, WinDirStat, TreeSize; then the reverse; then WizTree, Volundex, WinDirStat, TreeSize. One Volundex run
  before that, 5.48 s, was the warm-up and does not count.
- **WinDirStat** always writes a list of every file. The time above ends where that list starts. With the writing it took 10.29, 12.18 and 10.52 s.

## Without administrator rights, 20 December 2026

| Scan | Volundex | WizTree | WinDirStat | TreeSize |
|---|---|---|---|---|
| `C:` | 14.97, 14.89, 14.98 | 16.46, 16.02, 16.28 | 26.28, 25.99, 25.51 | 42.34, 41.14, 41.91 |
| `C:\Windows` | 2.56, 2.60, 2.54 | 2.89, 2.72, 2.91 | 4.08, 4.00, 4.05 | 9.80, 10.12, 10.10 |

On the same day we also ran the test as administrator, before the drive got new firmware and the computer was restarted. Every program was slower then:

| Scan | Volundex | WizTree | WinDirStat | TreeSize |
|---|---|---|---|---|
| `C:` as administrator | 4.61, 5.64, 4.71 | 5.47, 5.51, 5.53 | 8.47, 8.87, 6.79 | 67.05, 62.70, 64.80 |

## What we did not count

- A first round without administrator rights, in which Windows was scanning the files of the test itself. After that, every run waited for
  a quiet computer.
- The first quiet round without administrator rights. Volundex needed 18.53, 19.24 and 18.91 s and WizTree 15.76, 16.38 and 15.79 s, so WizTree won. It showed that
  Volundex kept two very deep folders for the end and then walked them alone. We fixed that, and ran the round again with all four programs.

## What this test does not show

- **One computer, one drive.** A laptop, a hard disk or a server can give another order.
- **File information in memory.** The first scan after a restart is slower for every program.
- **Windows does more than the test.** Virus protection stayed on, for all four.
- **Later versions of Volundex.** Version 1.1 was timed [next to version 1.0](COMPARISON.md#since-version-10), and not against the others.

## Do it yourself

Use an idle computer, run each command three times and take the middle one. For the first table, start as administrator.

```powershell
Measure-Command { .\volundex.exe scan C:\ }
Measure-Command { .\WizTree64.exe "C:" /export=out.csv /admin=1 /exportfiles=0 /exportmaxdepth=1 | Out-Default }
Measure-Command { .\WinDirStat.exe /SaveTo out.csv C:\ | Out-Default }
Measure-Command { .\TreeSize.exe /NOGUI /EXPAND 1 /SIZEUNIT 0 /CSV out.csv /SCAN C:\ | Out-Default }
```

`volundex bench C:\ --repeat 3` measures Volundex alone, and `scripts\bench-mft.ps1` compares its two ways of reading a drive. Did you get another
result? [Tell us](https://github.com/ZoeyDevOps/volundex/issues/new/choose), also when Volundex lost.
