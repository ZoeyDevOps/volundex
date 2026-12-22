<div align="center">

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/media/banner-dark.svg">
  <img src="docs/media/banner-light.svg" alt="Volundex. See what fills your disk." width="100%">
</picture>

<br>

[![Licence: Apache 2.0](https://img.shields.io/badge/licence-Apache_2.0-BA1F5A)](LICENSE)
![Windows 10 and 11](https://img.shields.io/badge/Windows-10_%7C_11-0179A3)
![Ubuntu and Debian](https://img.shields.io/badge/Linux-Ubuntu_%7C_Debian-EE5D2B)
![One file of 6 MB](https://img.shields.io/badge/size-one_6_MB_file-009085)
![No tracking](https://img.shields.io/badge/tracking-none-7F57DE)

**[Speed](#fast-really-fast)** · **[Get started](#get-started)** · **[For companies](#made-for-companies-too)** · **[Compare](#how-it-compares)** · **[Guide](docs/GUIDE.md)**

</div>

Your disk is full. Volundex shows you why, in seconds.

It scans a drive or folder and draws what takes the space. Click a slice to go deeper. That is all you need to know to use it.

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/media/app-dark.png">
  <img src="docs/media/app-light.png" alt="Volundex after a scan: the total size, how old the files are, the folders, their contents and a ring chart" width="100%">
</picture>

## Fast. Really fast.

We gave four programs the same full drive and a stopwatch.

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/media/speed-dark.svg">
  <img src="docs/media/speed-light.svg" alt="Time to scan a full C: drive as administrator: Volundex 2.8 seconds, WizTree 4.7, WinDirStat 5.8, TreeSize 44.4" width="100%">
</picture>

- **WizTree** is known for its speed. It took 1.7 times as long.
- **WinDirStat** took twice as long.
- **TreeSize** was still busy when Volundex could have finished its 16th scan.

No administrator rights? Volundex was still first: 15.0 seconds, against 16.3, 26.0 and 41.9.

<sub>This was one fast PC, so your times will differ. Without administrator rights the lead over WizTree is small. [See every run and how we tested](docs/COMPARISON.md#speed-measured), then try it on your own drive.</sub>

## Why you will like it

- 🎯 **You see it at once.** A clear picture of your disk. The biggest folders get their own colour.
- ⚡ **No waiting.** Folders and sizes fill in while the scan is still running.
- 🕰️ **Find old files.** One strip shows what nobody has touched for years.
- 👯 **Find double files.** Compares what is inside the files, not only their names.
- 📈 **See what grew.** Save a scan today, compare it next month.
- 🛡️ **Safe to use.** It only reads. It never deletes, moves or changes your files.
- 🔒 **Private.** No account, no tracking, no ads. Nothing leaves your computer.
- 🌍 **Five languages.** English, Dutch, German, French and Spanish. Light and dark.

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

## Get started

> [!NOTE]
> Version 1.0.0 is in its last tests. The installers will appear on the [Releases](https://github.com/ZoeyDevOps/volundex/releases) page. Until then you can build it yourself in a few minutes.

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
```

The [guide](docs/GUIDE.md) has every command and option.

## Made for companies too

- **Easy to roll out:** silent MSI and setup, with ready scripts for [Microsoft Intune](docs/ENTERPRISE-DEPLOYMENT.md).
- **You stay in control:** a [Group Policy template](docs/POLICY.md) with 12 settings that users cannot loosen.
- **Fits your tools:** ten export formats, a [local web API](docs/GUIDE.md#http-api) and Prometheus metrics.
- **Runs on a schedule:** through Task Scheduler or as a Windows service.
- **Ready for your security team:** [security overview](docs/SECURITY-POSTURE.md), [threat model](docs/THREAT-MODEL.md), [parts list (SBOM)](sbom/volundex.cdx.json) and an audit log.
- **One price for everyone:** free. For one PC or for all of them.

## How it compares

| | **Volundex** | WizTree | WinDirStat | TreeSize Pro |
|---|:---:|:---:|:---:|:---:|
| **Full `C:` scan in our test** | **2.8 s** | 4.7 s | 5.8 s | 44.4 s |
| **Price for a business** | **Free** | From $100 a year | Free | From €41 per user a year |
| **Open source** | ✅ | ❌ | ✅ | ❌ |
| **Finds double files by content** | ✅ | ❌ | ✅ | ✅ |
| **Compares two scans** | ✅ | – | – | ✅ |
| **Web API and Prometheus** | ✅ | – | – | ❌ |
| **Deletes files for you** | ❌ | ✅ | ✅ | ✅ |
| **Scans SharePoint, S3 and other clouds** | ❌ | – | – | ✅ |

<sub>From the makers' own pages, read on 20 December 2026. A dash means they do not mention it. We lose a few rows too: [the full, honest comparison](docs/COMPARISON.md).</sub>

## Learn more

| I want to… | Read |
|---|---|
| know every command and option | [Guide](docs/GUIDE.md) |
| install it on many computers | [Company rollout](docs/ENTERPRISE-DEPLOYMENT.md) · [Installers](docs/ENTERPRISE-INSTALL.md) |
| check that it is safe | [Security overview](docs/SECURITY-POSTURE.md) · [Report a problem](SECURITY.md) |
| know how it works inside | [Architecture](docs/ARCHITECTURE.md) |
| use it with a keyboard or screen reader | [Accessibility](docs/ACCESSIBILITY.md) |
| see what changed | [Changelog](CHANGELOG.md) |

## Help make it better

Found a bug or have an idea? [Open an issue](https://github.com/ZoeyDevOps/volundex/issues/new/choose). Want to write code? Start with [CONTRIBUTING](CONTRIBUTING.md). If Volundex helped you, a ⭐ helps others find it.

## Licence

[Apache 2.0](LICENSE). Free to use, change and share, also at work.

<sub>Volundex is an independent project. TreeSize, WizTree and WinDirStat are names of their owners, who have nothing to do with Volundex.</sub>
