# Test report — Volundex 1.0.0

What we tested on the files that will become version 1.0.0, what came out, and what is not tested yet. To repeat it, see
[Test it yourself](../TEST-PLAN.md).

**The files are not signed yet.** They are built by the public [release workflow](../.github/workflows/release.yml), not on somebody's PC. Last update: 23 December 2026.

## Results

| Test | What it covers | Passed | Failed |
|---|---|---:|---:|
| Self-test, Windows | Every part of the program, built into it: `volundex selftest` | 1,506 | 0 |
| Self-test, Windows with two other compilers | The same, built with MSVC and with clang-cl | 1,503 and 1,503 | 0 |
| Self-test, Linux | The same for Ubuntu 24.04 (six checks need Windows or root and are skipped) | 1,055 | 0 |
| The page in a browser | 15 window sizes, five languages, keyboard, contrast, wider text | 261 | 0 |
| Signing in | The link works once, wrong keys, old links, other addresses | 12 | 0 |
| Damaged input | [Every reader](FUZZING.md), with changed and broken files | 12 of 12 readers | 0 |
| Both installers, opened again | The same files inside as in the ZIP; the setup can be rebuilt from its parts | 6 | 0 |
| **As administrator, on a clean computer** | | | |
| Installing and removing | MSI and setup: files, entry, shortcuts, PATH, damaged and wrong use | 35 | 0 |
| Fast scan, shadow copies, change journal | Known files on a real NTFS disk, compared one by one with the ordinary scan | 58 | 0 |
| Service, event log and rights | Installing, starting, protecting and removing the service | 36 | 0 |
| Update while the app is open | The window closes neatly, nothing is left behind (see the note) | 19 | 0 |
| Company policy | Every locked setting, from the registry and from a file | 12 | 0 |

The administrator tests run on fresh Windows Server 2025 computers at GitHub for every candidate, straight after the build.
Those computers have no User Account Control, so one check is left out there: that the app hands the browser ordinary rights and
not those of the administrator. It passed on a Windows 11 PC.

## Updating from one version to the next

Tried on one Windows 11 PC, with version 1.0.0 and a test build called 1.0.1.

| Installed | You start | What happens |
|---|---|---|
| 1.0.0 MSI | 1.0.1 MSI | It updates. One entry stays, for the new version. |
| 1.0.0 setup | 1.0.1 setup | It updates. One entry stays, for the new version. |
| 1.0.0 MSI | 1.0.1 setup | It refuses (code 1638) and changes nothing. |
| 1.0.0 setup | 1.0.1 MSI | It refuses (code 1603) and changes nothing. |

So stay with the kind of installer you started with.

## The files

Built from the public source, twice, on two different computers: the programs are the same, byte for byte.

| Artefact | Size | SHA-256 |
|---|---:|---|
| `build-cli/volundex.exe` | 6,268,928 B | `4ddd3677c43992ef30a8cd0f41228012b668a1f84b09bd247f8d0ab3fae0f4e2` |
| `build2/volundex.exe` | 6,268,928 B | `4ddd3677c43992ef30a8cd0f41228012b668a1f84b09bd247f8d0ab3fae0f4e2` |
| `dist/volundex-1.0.0.msi` | 3,100,672 B | `78b1a73072de2d9534d7bea8f01f612592bbf0b80d77a134a02f06392bb3d44a` |
| `dist/volundex-setup-1.0.0.exe` | 2,231,949 B | `e3c846d808954dcd941af1f0bfb5030719e699053d4649cc75f9a89bac09f568` |
| `dist/volundex-1.0.0.sbom.json` | 22,665 B | `73b837f9e89a68147d282ba57b73741748023877ddfc5a66a5f3ba37db195be0` |
| `sbom/volundex.cdx.json` | 22,665 B | `73b837f9e89a68147d282ba57b73741748023877ddfc5a66a5f3ba37db195be0` |

`tools\sbom.py --verify` compares the parts list with the MSI, the setup, `build2\volundex.exe` and these files:

| File | Size | SHA-256 |
|---|---:|---|
| `build2/VolundexApp.exe` | 371,712 B | `3cdc4463b5a1ef7e472a31092292c8cf7e36393e7ec92213eb2001e779da9bf0` |
| `installer/bin/volundex-path.exe` | 333,312 B | `b24982dcb2750804a918e75ff68705c37e88c2ea2892ac922288fbc2a9e3bc3f` |
| `web/index.html` | 70,602 B | `cd6e2efc55f583cc48f193d9493af89dce5217b9aa376ba2ea778bd798921151` |
| `web/app.js` | 609,903 B | `b0b6ad35d1d5ecb86e7f7f377059ec3cc29044948c892f21fa8d7eb60c002dd3` |
| `web/styles.css` | 124,969 B | `a43f2a0f5dfd3b5330779cff06d08922e9c591ad1698570c0acf770c88f7af41` |
| `web/favicon.ico` | 17,542 B | `1270b631d411b5c4319ab70141f037107ffa831b3a742e0fbfad3d06743472ce` |
| `web/icon.svg` | 402 B | `b69403c667dc1c46a4723f6ddc2f989ae60da4fba6e2a3bdf6ea6fedb007d11b` |

The installers hold the time they were made, so a second build of the MSI or setup has another hash. What is inside is the same.

## Not tested yet

| What | Why it matters |
|---|---|
| Signed files | Without a signature, Windows SmartScreen and App Control may stop the program |
| Intune and the Company Portal with real, managed computers | The scripts and commands are tested, the service itself is not |
| A person with a screen reader | See [Accessibility](ACCESSIBILITY.md) |
| Windows 10, Windows Server older than 2025, Windows on ARM, disks with other cluster sizes than 4 KB for the fast scan | Volundex may work there; we have not seen it |
| A test by an outside party | All of this is our own work |
