# How Volundex compares

This is the long form of the table in the README. Two ground rules:

- **Only public information.** What other products do comes from their own pages and release notes, read on
  20 December 2026 (sources at the end). Features move between versions and editions, so check before you buy.
- **Volundex loses some rows**, and this page says so.

## The table

| | **Volundex 1.1** | TreeSize Free | TreeSize Professional 9.9 | WinDirStat 2.9 | WizTree 4.35 |
|---|---|---|---|---|---|
| **Licence** | Open source, Apache-2.0 | Closed, private use only | Closed, per user per year | Open source, GPL-3.0 | Closed, free for private use |
| **Price for a business** | Free | Not allowed | From €41 per user per year | Free | From $100 per year for up to 5 staff |
| **Reads the NTFS file table (MFT)** | Yes, as administrator | Yes | Yes | Yes, since 2.5 | Yes |
| **Chart** | Rings, blocks, 3D blocks, cushion, pie | Treemap | Pie, bars, treemap, 3D | Cushion treemap | Treemap |
| **Results while scanning** | Yes, folder by folder | Not checked | Yes | Not checked | Not checked |
| **Duplicate finder** | By content, or by name, size, date | No | By content, or by name, size, date | By content | By name, size and date only |
| **Compare two scans** | Yes | No | Yes | Not mentioned | Not mentioned |
| **Owners and permissions** | Owners in the app; permissions in exports | Owner column | Yes, and it can change owners | Yes | Not mentioned |
| **Delete, move or deduplicate** | Delete only: for an administrator, in [Admin mode](DELETE.md), Recycle Bin first | Not checked | Yes | Yes | Delete and rename |
| **SharePoint, S3, Azure, Google Drive** | No | No | Yes | Not mentioned | Not mentioned |
| **Report formats** | CSV, JSON, HTML, XML, XLSX, XLS, PDF, RTF, SQLite, text | PDF | CSV, HTML, Excel, PDF, SQLite, text | CSV, JSON | CSV, treemap image |
| **E-mailed reports** | No | No | Yes | Not mentioned | Not mentioned |
| **Scheduled scans** | Yes, through Task Scheduler | No | Yes, through Task Scheduler | Through the command line | Through the command line |
| **Command line** | Yes | No | Yes | Yes | Export only |
| **HTTP API and Prometheus metrics** | Yes | No | No | Not mentioned | Not mentioned |
| **Group Policy template** | Yes | Not mentioned | Yes | Not mentioned | Not mentioned |
| **Linux** | Yes (Ubuntu and Debian, x86-64) | No | No, but it scans Linux over SSH | Not mentioned | Yes, a separate app; also macOS |
| **Interface languages** | 5 | Not checked | 24 | Many | Many |
| **Support contract** | No | No | Yes | No | Yes |

"Not mentioned" means the pages we read say nothing about it. It is not proof that a feature is missing.

## Speed, measured

These numbers are from **version 1.0**. Middle time of three runs, one program at a time with nothing else running. The scans as administrator are from
21 December 2026, the others from 20 December:

| | **Volundex** | WizTree | WinDirStat | TreeSize |
|---|---|---|---|---|
| **All of `C:` as administrator** | **2.8 s** | 4.7 s | 5.8 s | 44.4 s |
| **All of `C:` without administrator rights** | **15.0 s** | 16.3 s | 26.0 s | 41.9 s |
| **`C:\Windows` without administrator rights** | **2.6 s** | 2.9 s | 4.1 s | 10.1 s |
| **Most memory used, `C:` as administrator** | 1,221 MB | 1,601 MB | 1,279 MB | **646 MB** |
| **Most memory used, `C:` without** | **789 MB** | 1,399 MB | 872 MB | 895 MB |

- **What was scanned:** 1.3 TiB with 2.9 million file names in about 560,000 folders, on a Samsung 990 PRO NVMe drive with a
  Ryzen 9 9950X3D and Windows 11 Pro. The drive also holds two test folders more than 4,000 levels deep, which slow
  every program that walks the folders. `C:\Windows` has 182,000 file names in 140,000 folders and nothing like that.
- **How:** three rounds in changing order after a warm-up, so the metadata was in the cache. Each run waited until the
  PC was quiet. Virus protection stayed on. WizTree and TreeSize also wrote a short result file; the time of WinDirStat
  ends where it starts to write its list of all files. Volundex ran as a command; the other three are window programs,
  run with their own export commands.
- **What it does not show:** one computer and one drive. Hard disks, laptops, file servers and a first scan after
  starting the PC can give another order. As administrator Volundex needed 41% less time than WizTree and won all three
  rounds; without administrator rights the lead is small, 8 to 11%.
- **Do not compare the rows with each other:** between the two days the drive got new firmware and the PC was restarted.
  All four programs were faster as administrator afterwards, so part of the gain since 20 December is not Volundex's.
- **Builds:** Volundex 1.0.0, TreeSize 9.9.1, WizTree 4.35, WinDirStat 2.9.3. The rounds are from 20 and 21 December
  2026. Later builds of Volundex were not timed again against the others.

Every single run is in [BENCHMARK-TREESIZE.md](BENCHMARK-TREESIZE.md).

**They all find the same files.** As administrator, on 20 December, Volundex counted 2,955,360 file names, WizTree 2,955,398 and WinDirStat
2,955,388; the drive was in use. The other three add up every hard link. Volundex counts the file behind it once and
reports the difference, 37.7 GiB on this drive. With hard links counted the same way, its total was within 0.01% of
TreeSize's.

### Since version 1.0

Version 1.1 reads folders in a better way when you are not an administrator. We timed it next to version 1.0 on 23 December 2026, on the same
computer, as a normal user. **The other programs were not timed again**, so this does not say how far 1.1 is ahead of them.

| Without administrator rights | Version 1.0 | Version 1.1 | |
|---|---|---|---|
| `C:\Windows`, 127,699 files | 3.0 s | **1.6 s** | 47% less |
| All of `C:`, without two test folders | 8.7 s | **8.2 s** | 5% less |
| The same `C:` with those two test folders | 74.5 s | **13.8 s** | 81% less |

- **What changed.** Version 1.0 also asked for the short 8.3 name of every file, which nobody sees. For that, Windows has to look up each file on its own.
  In one Windows folder with 39,281 files, leaving it out took the time from 2.1 seconds to 0.02.
- **What to expect.** On a normal drive the gain is small, because opening the folders takes most of the time. It is large in folders with very many files.
  On a computer at GitHub with 1.17 million files we saw no real difference: 8.9 seconds before, 8.8 now, each the best of three.
- **The two test folders** are more than 4,000 levels deep. Nobody has such folders by accident, so do not count on the last row. In
  version 1.0 one of them alone took 44 seconds, now 7. On 20 December version 1.0 still read the whole drive in 15.0 seconds, with these folders. Since then this
  computer opens very long paths more slowly. We do not know why.
- **How.** `volundex bench --engine walk`, one run at a time, both versions in turn: three rounds for the first and last row, six for the
  second, and the middle time. The information was in memory. The computer was in normal use, about a tenth busy. Both versions found the same files, folders and
  bytes in `C:\Windows`, to the byte. The rest of `C:` changed a little during the test.

**More threads are not faster.** Seconds for version 1.1, the middle of three rounds:

| Threads | 1 | 4 | 8 | 16 | 24 | 32 |
|---|---|---|---|---|---|---|
| `C:\Windows` | 7.43 | 2.97 | 1.85 | 1.53 | 1.63 | 1.60 |
| All of `C:`, without the test folders | – | – | 8.44 | 8.21 | 8.32 | 8.25 |
| All of `C:`, with them | 45.07 | 18.55 | 13.34 | 13.55 | 13.99 | 13.77 |

From 8 threads on the differences are small, and no number wins everywhere. So the standard is still one thread for every core. The single
number for 1 thread on all of `C:` is one run.

**Bringing a saved scan up to date.** An administrator can do this with [`volundex refresh`](GUIDE.md#usn-incremental-refresh). It
reads from Windows what changed and looks only at that. We made 50 new files on a drive with 1.17 million files, three times, on a
computer at GitHub. Every time includes saving the result:

| | Middle of three | All three |
|---|---|---|
| `volundex refresh` | **2.2 s** | 2.13, 2.22, 2.25 |
| New scan, from the file index | 5.3 s | 4.94, 5.31, 6.03 |
| New scan, folder by folder | 9.7 s | 9.61, 9.67, 11.81 |

This does not help without administrator rights: Volundex needs them to read the list of changes, and the saved scan must be made by
an administrator too. If anything is wrong with that list, `refresh` changes nothing and asks for a new scan.

## Where Volundex is ahead

- **Speed.** The fastest of the four in the test above, both with and without administrator rights.
- **Answers while you wait.** Folders, sizes and the ring chart fill in from the first moment of a scan. When Volundex
  reads the file table as administrator, folder sizes exist only at the end, so there you see counters for a few seconds.
- **Safe to hand out.** A scan only reads. Deleting is off until an administrator turns it on, it asks every time, and a policy can
  [switch it off for everyone](DELETE.md#switch-it-off). Volundex sends nothing anywhere.
- **Built to be automated.** The app, the command line and the API run on the same engine: start scans, search, export
  and compare from scripts, and collect metrics with Prometheus.
- **Scans that last.** A saved scan is a documented format. `volundex diff` shows what grew, whichever method made the
  two scans, and an old scan can be opened or exported again without the drive.
- **Small and open.** One program file of about 7 MB, no runtime, and source code that you can read before you give it
  administrator rights.

## Where the others are ahead

- **TreeSize Professional** scans SharePoint, Google Drive, Amazon S3, Azure, WebDAV, Outlook and Linux over SSH. It can
  clean up, deduplicate and change owners, sends reports by e-mail, speaks 24 languages and comes with support. It has
  25 years of field experience. If you need any two of those, it is worth its price.
- **WinDirStat** is mature, free and open source. It can also move what it finds, and it shows permissions in the app.
- **WizTree** is nearly as fast as Volundex, or as fast on another computer, and it is available for Windows, Linux and macOS.

## What Volundex does not do

We keep a list of 130 functions of TreeSize Professional, the program here that can do the most. Counted again for 1.1 on 23 December 2026,
Volundex has **111 of them completely, 8 partly and 11 not**. Deleting a file by hand is not on that list.

**Left out on purpose, also in 1.1:**

- **No cloud or remote stores:** SharePoint, Google Drive, Amazon S3, Azure, WebDAV, Outlook, SSH or phones, and no sign-in for them.
  Volundex scans what Windows can open as a path, network shares included. A program that never connects to the internet is worth more to us.
- **No overview of all your computers.** There is no central server or index. Each computer is scanned on its own; the API and the exports are
  there to combine them.
- **No automatic clean-up.** Volundex does not delete on a schedule or from a search result, and does not replace double files with links.
  It deletes what a person selects and confirms. It does not move, rename or wipe files.
- **No e-mail.** A scheduled scan writes its report to a folder.
- **No automatic updates and no crash reports**, because both need the internet. There is no licence to activate either.
- **No ribbon.** The window is a page that lives inside the program.

**Not there yet:**

- **Dragging a folder** from Explorer into the window.
- **Permissions in the app.** Owners have their own view; permissions appear only in exports (`--columns acl`).
- **Partly there:** 31 columns, and not every property that Explorer knows; search on author, title, company, camera and software, and
  not on tags; charts as PNG and BMP, and not as JPEG or GIF; new sheets in `.xlsx`, and not in `.xls`; five languages, and not 24;
  installing for the whole computer, and not for one user; a PDF without charts; and a list of double files to keep, without a step that acts on it.
- **A support contract.**
- **Less field experience.** Volundex is new. Its file-table reader was tested on one large drive, on small test volumes
  and with `volundex selftest`, but not on ReFS, 4K-native, BitLocker or deduplicated volumes.

## Sources

- TreeSize: [editions](https://www.jam-software.com/treesize/editions.shtml),
  [features](https://www.jam-software.com/treesize/features.shtml),
  [changes](https://www.jam-software.com/treesize/changes.shtml), and the help of the installed version 9.9.1.
- WinDirStat: [change log](https://github.com/windirstat/windirstat/blob/master/CHANGELOG.md),
  [releases](https://github.com/windirstat/windirstat/releases).
- WizTree: [what's new](https://diskanalyzer.com/whats-new), [guide](https://diskanalyzer.com/guide),
  [licences](https://diskanalyzer.com/donate).
