<div align="center">

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/media/banner-dark.svg">
  <img src="docs/media/banner-light.svg" alt="Volundex. See what fills your disk." width="100%">
</picture>

<br>

[![Tests](https://github.com/ZoeyDevOps/volundex/actions/workflows/ci.yml/badge.svg?branch=main)](https://github.com/ZoeyDevOps/volundex/actions/workflows/ci.yml)
[![Licence: Apache 2.0](https://img.shields.io/badge/licence-Apache_2.0-BA1F5A)](LICENSE)
![Windows 10 and 11](https://img.shields.io/badge/Windows-10_%7C_11-0179A3)
![Ubuntu and Debian](https://img.shields.io/badge/Linux-Ubuntu_%7C_Debian-EE5D2B)
![One file of 7 MB](https://img.shields.io/badge/size-one_7_MB_file-009085)
![No tracking](https://img.shields.io/badge/tracking-none-7F57DE)

**[Speed](#fast-really-fast)** · **[Safety](#safe-by-design)** · **[Get started](#get-started)** · **[For companies](#made-for-companies-too)** · **[Compare](#how-it-compares)** · **[Questions](#questions)** · **[Guide](docs/GUIDE.md)**

</div>

Your disk is full. Volundex shows you why, in seconds.

1. **Pick** a drive or folder.
2. **Look** at the picture. The biggest slice is your biggest problem.
3. **Click** to go deeper, until you find what to clean up.

<picture>
  <source media="(prefers-reduced-motion: reduce) and (prefers-color-scheme: dark)" srcset="docs/media/app-dark.png">
  <source media="(prefers-reduced-motion: reduce)" srcset="docs/media/app-light.png">
  <source media="(prefers-color-scheme: dark)" srcset="docs/media/demo-dark.gif">
  <img src="docs/media/demo-light.gif" alt="A short demo: a folder is scanned, the ring chart opens, the view changes to the cushion map, and a double click zooms into one folder" width="100%">
</picture>

## Fast. Really fast.

We gave four programs the same full drive and a stopwatch.

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/media/speed-dark.svg">
  <img src="docs/media/speed-light.svg" alt="Time to scan a full C: drive as administrator: Volundex 2.8 seconds, WizTree 4.7, WinDirStat 5.8, TreeSize 44.4" width="100%">
</picture>

- **WizTree** is known for its speed. It took 1.7 times as long.
- **WinDirStat** took twice as long.
- **TreeSize** was still busy when Volundex could have finished its 15th scan.

No administrator rights? Volundex was still first: 15.0 seconds, against 16.3, 26.0 and 41.9.

<sub>This was version 1.0 on one fast PC, so your times will differ. Without administrator rights the lead over WizTree is small. [See every run and how we tested](docs/COMPARISON.md#speed-measured), then try it on your own drive.</sub>

## Why you will like it

- **You see it at once.** A clear picture of your disk. The biggest folders get their own colour.
- **No waiting.** Folders and sizes fill in while the scan is still running.
- **Clean up with care.** New in 1.1: send what you find to the Recycle Bin, in an [Admin mode](docs/DELETE.md) that is off until you need it.
- **Find old files.** One strip shows what nobody has touched for years.
- **Find double files.** Volundex compares what is inside the files, not only their names.
- **See what grew.** Save a scan today, compare it next month.
- **Speaks your language.** English, Dutch, German, French and Spanish. Light and dark.

### Pick the picture you like

<table>
<tr><th width="50%">Rings</th><th width="50%">Cushion</th></tr>
<tr>
<td>

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/media/map-rings-dark.png">
  <img src="docs/media/map-rings-light.png" alt="Ring chart: every ring outwards is one folder deeper" width="100%">
</picture>

</td>
<td>

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/media/map-cushion-dark.png">
  <img src="docs/media/map-cushion-light.png" alt="Cushion map: the bigger the block, the more space it takes" width="100%">
</picture>

</td>
</tr>
<tr><td align="center">Every ring outwards is one folder deeper.</td><td align="center">The bigger the block, the more space it takes.</td></tr>
</table>

Blocks, 3D blocks and a pie are one click away.

## Safe by design

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/media/safety-dark.svg">
  <img src="docs/media/safety-light.svg" alt="Six promises: a scan only reads, your data stays on your computer, a sign-in link works once, the code is open, every build gives the same file, and there is a full parts list" width="100%">
</picture>

In some disk tools, one wrong click can cost you your files. In Volundex deleting is off until an administrator turns it on. Then it
shows what will go, asks every time, and uses the Recycle Bin unless you say otherwise.

<div align="center">

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/media/delete-dark.png">
  <img src="docs/media/delete-light.png" alt="The question before a delete: which folder, how many files and how much space, whose Recycle Bin it goes to, and the buttons Cancel and Move to the Recycle Bin" width="60%">
</picture>

</div>

| The promise | Check it yourself |
|---|---|
| **A scan only reads.** Deleting is a separate step: off by default, for administrators only, and never without a question. | [How deleting works, and what it refuses](docs/DELETE.md) |
| **Nothing leaves your computer.** There is no account, tracking or update check, and no code that could call home. | [Seven checks to run](docs/SECURITY-POSTURE.md#8-check-it-yourself) |
| **Only you can open it.** The window needs a sign-in link that works once. Others on the same PC are kept out. | [Who can reach the API](docs/SECURITY-POSTURE.md#loopback-is-not-per-user-isolation) |
| **You get what we built.** Anyone can build the same file, byte for byte. | [Build it twice](docs/REPRODUCIBLE-BUILDS.md) |
| **No hidden parts.** Every part inside is on one list. | [Parts list (SBOM)](sbom/volundex.cdx.json) |
| **It is tested.** Every change must pass more than 1,600 checks on Windows, more than 1,000 on Linux, and a test with damaged files. | [Test results](docs/RELEASE-RUN.md) |

**Working with ISO 27001, the Cyber Resilience Act or the GDPR?** [This page](docs/COMPLIANCE.md) shows, control by control, what Volundex covers, what is left for you, and what is still open.

## Get started

> [!NOTE]
> This page describes version 1.1.0, which is in its last tests. Finished versions are on the [Releases](https://github.com/ZoeyDevOps/volundex/releases) page. You can also build it yourself in a few minutes.

You need [CMake](https://cmake.org/download/) 3.25 or newer, [Ninja](https://ninja-build.org/) and clang from [llvm-mingw](https://github.com/mstorsjo/llvm-mingw/releases).

```powershell
git clone https://github.com/ZoeyDevOps/volundex.git
cd volundex
.\scripts\build.ps1
.\build\VolundexApp.exe
```

Pick a drive and press **Scan**. For the fastest scan of a whole drive, start it as administrator.

On Ubuntu or Debian, see [Volundex on Linux](docs/LINUX.md).

### Like the command line?

```powershell
volundex scan C:\                                    # what takes the space?
volundex top D:\ --count 10                          # the 10 biggest files
volundex dupes C:\Users --by content                 # files you have twice
volundex find C:\ --query "size:>1G mtime:<30d"      # big and recent
volundex diff last-month.volundex today.volundex     # what grew?
volundex delete D:\old --dry-run                     # what would go? changes nothing
```

The [guide](docs/GUIDE.md) has every command and option.

## Made for companies too

- **Easy to roll out:** silent MSI and setup, with ready scripts for [Microsoft Intune](docs/ENTERPRISE-DEPLOYMENT.md).
- **You stay in control:** a [Group Policy template](docs/POLICY.md) with 14 settings that users cannot loosen. One of them switches deleting off for everyone.
- **Fits your tools:** ten export formats, a [local web API](docs/GUIDE.md#http-api) and Prometheus metrics.
- **Runs on a schedule:** through Task Scheduler or as a Windows service.
- **Ready for your security team:** [ISO 27001 mapping](docs/COMPLIANCE.md), [security overview](docs/SECURITY-POSTURE.md), [threat model](docs/THREAT-MODEL.md) and an audit log.
- **One price for everyone:** free. For one PC or for all of them.

## How it compares

| | **Volundex** | WizTree | WinDirStat | TreeSize Pro |
|---|:---:|:---:|:---:|:---:|
| **Full `C:` scan in our test** | **2.8 s** | 4.7 s | 5.8 s | 44.4 s |
| **Price for a business** | **Free** | From $100 a year | Free | From €41 per user a year |
| **Open source** | **Yes** | No | Yes | No |
| **Finds double files by content** | **Yes** | No | Yes | Yes |
| **Compares two scans** | **Yes** | – | – | Yes |
| **Web API and Prometheus** | **Yes** | – | – | No |
| **Deleting is off until you turn it on** | **Yes** | – | – | – |
| **Scans SharePoint, S3 and other clouds** | No | – | – | Yes |

**Left out on purpose:** scanning cloud stores, one overview of all your computers, automatic clean-up, reports by e-mail and automatic updates. [Why, and what else is missing](docs/COMPARISON.md#what-volundex-does-not-do).

<sub>From the makers' own pages, read on 20 December 2026. A dash means they do not mention it. We lose a few rows too: [the full, honest comparison](docs/COMPARISON.md).</sub>

## Questions

<details>
<summary><b>Does it delete my files?</b></summary><br>

Not by itself. A scan only reads. If you want to clean up, start Volundex as administrator and turn on Admin mode. It then shows what will go, asks every time, and uses the Recycle Bin unless you choose otherwise. Your company can switch deleting off. [How it works](docs/DELETE.md).
</details>

<details>
<summary><b>Do I need to be an administrator?</b></summary><br>

No. It works for everyone. As administrator it can read a whole Windows drive much faster, and it also sees protected folders.
</details>

<details>
<summary><b>Does it send anything to the internet?</b></summary><br>

No. There is no account, no tracking and no update check. The app runs in a window on your own computer.
</details>

<details>
<summary><b>Is it really free, also at work?</b></summary><br>

Yes. The [licence](LICENSE) lets you use it on one computer or on thousands, without paying.
</details>

<details>
<summary><b>Why does Windows ask if I trust it?</b></summary><br>

Volundex is new and its files are not signed yet, so Windows does not know them. The code is open, so you or your IT team can check it and build it yourself.
</details>

<details>
<summary><b>Is there a version for Mac?</b></summary><br>

Not today. Volundex runs on Windows 10 and 11, and on Ubuntu and Debian.
</details>

## Learn more

| I want to… | Read |
|---|---|
| know every command and option | [Guide](docs/GUIDE.md) |
| delete what I found, safely | [Deleting files](docs/DELETE.md) |
| install it on many computers | [Company rollout](docs/ENTERPRISE-DEPLOYMENT.md) · [Installers](docs/ENTERPRISE-INSTALL.md) |
| check that it is safe | [Security overview](docs/SECURITY-POSTURE.md) · [Threat model](docs/THREAT-MODEL.md) · [Report a problem](SECURITY.md) |
| fill in an audit | [Compliance](docs/COMPLIANCE.md) · [Parts and licences](docs/PROVENANCE.md) |
| know how it works inside | [Architecture](docs/ARCHITECTURE.md) |
| use it with a keyboard or screen reader | [Accessibility](docs/ACCESSIBILITY.md) |
| see what changed | [Changelog](CHANGELOG.md) |

## Help make it better

Found a bug or have an idea? [Open an issue](https://github.com/ZoeyDevOps/volundex/issues/new/choose). Want to write code? Start with [CONTRIBUTING](CONTRIBUTING.md). If Volundex helped you, a star helps others find it.

## Licence

[Apache 2.0](LICENSE). Free to use, change and share, also at work.

<sub>Volundex is an independent project. TreeSize, WizTree and WinDirStat are names of their owners, who have nothing to do with Volundex.</sub>
