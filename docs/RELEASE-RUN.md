# Test report — Volundex 1.1.0

What we tested on the files that will become version 1.1.0, what came out, and what is not tested yet. To repeat it, see
[Test it yourself](../TEST-PLAN.md). The report of version 1.0.0 is [in its own version of this page](https://github.com/ZoeyDevOps/volundex/blob/8d8c655d21ad85ee59f8747e06226860773d3127/docs/RELEASE-RUN.md).

**The files are not signed yet.** They are built by the public [release workflow](../.github/workflows/release.yml), not on somebody's PC. Last update: 24 December 2026.

**This is a candidate.** The final files are built once more, from the main branch, and this page then gets their hashes.

## Results

| Test | What it covers | Passed | Failed |
|---|---|---:|---:|
| Self-test, Windows, ordinary rights | Every part of the program, built into it: `volundex selftest`, on Windows 11 | 1,687 | 0 |
| Self-test, Windows, as administrator | The same on Windows Server 2025, for the released program and for builds with MSVC and clang-cl | 1,684 each | 0 |
| Self-test, Linux | The same for Ubuntu 24.04 (six checks need Windows or root and are skipped) | 1,062 | 0 |
| The page in a browser | 15 window sizes, five languages, keyboard, contrast, wider text, and the questions before a delete | 287 | 0 |
| Signing in | The link works once, wrong keys, old links, other addresses | 12 | 0 |
| Damaged input | [Every reader](FUZZING.md), with changed and broken files | 12 of 12 readers | 0 |
| Both installers, opened again | The same files inside as in the ZIP; the setup can be rebuilt from its parts | 47 | 0 |
| **As administrator, on a clean computer** | | | |
| Installing and removing | MSI and setup: files, entry, shortcuts, PATH, damaged and wrong use | 39 | 0 |
| Updating from version 1.0.0 | The real packages of 1.0.0, for both kinds of installer | 33 | 0 |
| **Deleting** | The real Recycle Bin and its limit, permanent deletes, links, protected places, changed files, policy, service | 63 | 0 |
| Fast scan, shadow copies, change journal | Known files on a real NTFS disk, compared one by one with the ordinary scan | 61 | 0 |
| Service, event log and rights | Installing, starting, protecting and removing the service | 36 | 0 |
| Update while the app is open | The window closes neatly, nothing is left behind (see the note) | 19 | 0 |
| Company policy | Every locked setting, from the registry and from a file | 14 | 0 |

**Why the self-test has two numbers.** Of all checks, 1,683 are the same. With ordinary rights there are four more: they check that Windows refuses
shadow copies to such a user, and that Volundex says so. As administrator there is one more, that reads the list of shadow copies.
On a computer that has shadow copies, an administrator gets a few more.

The administrator tests run on fresh Windows Server 2025 computers at GitHub for every candidate, straight after the build.
Those computers have no User Account Control, so one check is left out there: that the app hands the browser ordinary rights and
not those of the administrator. It passed on a Windows 11 PC with version 1.0.0; that part has not changed.

## Updating from version 1.0.0

Tried with the real packages of version 1.0.0, by [Elevated-Update.ps1](../deployment/Elevated-Update.ps1).

| Installed | You start | What happens |
|---|---|---|
| 1.0.0 MSI | 1.1.0 MSI | It updates. One entry stays, for the new version. |
| 1.0.0 setup | 1.1.0 setup | It updates. One entry stays, for the new version. |
| 1.0.0 MSI | 1.1.0 setup | It refuses (code 1638) and changes nothing. |
| 1.0.0 setup | 1.1.0 MSI | It refuses (code 1603) and changes nothing. |
| 1.1.0 MSI | 1.0.0 MSI | It refuses (code 1603) and changes nothing. |

So stay with the kind of installer you started with. An update keeps your saved scans, and the folder in PATH if you chose that.

## The files

Built from the public source, twice, on two different computers: the programs are the same, byte for byte.

| Artefact | Size | SHA-256 |
|---|---:|---|
| `build-cli/volundex.exe` | 7,015,424 B | `50e967d79cc7f30a3950301618f040d24557564d7bb682399bdc19d325239a47` |
| `build2/volundex.exe` | 7,015,424 B | `50e967d79cc7f30a3950301618f040d24557564d7bb682399bdc19d325239a47` |
| `dist/volundex-1.1.0.msi` | 3,411,968 B | `382ce4524c572798c4667db6f6036084ccd27b7fc5e54da720c66dbac5152731` |
| `dist/volundex-setup-1.1.0.exe` | 2,458,985 B | `1a76ec8f8a410300e36355e44e574a12dfc45e01346caad0614bb13daa80d02c` |
| `dist/volundex-1.1.0.sbom.json` | 22,665 B | `a6c07a4b21ed8f9e46927d0c52695caeda5b278fdef901276058b808cbae0ab0` |
| `sbom/volundex.cdx.json` | 22,665 B | `a6c07a4b21ed8f9e46927d0c52695caeda5b278fdef901276058b808cbae0ab0` |

`tools\sbom.py --verify` compares the parts list with the MSI, the setup, `build2\volundex.exe` and these files:

| File | Size | SHA-256 |
|---|---:|---|
| `build2/VolundexApp.exe` | 371,712 B | `16e49bd7e4ba3f29f58a559b523eb73e22858125834da4154a962fb54b2686e3` |
| `installer/bin/volundex-path.exe` | 333,312 B | `b24982dcb2750804a918e75ff68705c37e88c2ea2892ac922288fbc2a9e3bc3f` |
| `web/index.html` | 74,158 B | `f324dc502dfe95402b03b0fa4bcdfa6a13b9a14dd9a4be26d5d11abab8d74b0b` |
| `web/app.js` | 681,277 B | `dd894f0bb1d067e96c3a98d4bbb3d16c0acf08dce62b3fac9374a373658f8a2e` |
| `web/styles.css` | 131,308 B | `4f05e6f387226000412d139981c7adfef9ab00ffcbae4c386e782b88b78fa1ed` |
| `web/favicon.ico` | 17,542 B | `1270b631d411b5c4319ab70141f037107ffa831b3a742e0fbfad3d06743472ce` |
| `web/icon.svg` | 402 B | `b69403c667dc1c46a4723f6ddc2f989ae60da4fba6e2a3bdf6ea6fedb007d11b` |

`web/app.js` is the script that the build puts together from `web/js/`.

The installers hold the time they were made, so a second build of the MSI or setup has another hash. What is inside is the same.

## Not tested yet

| What | Why it matters |
|---|---|
| Signed files | Without a signature, Windows SmartScreen and App Control may stop the program |
| Intune and the Company Portal with real, managed computers | The scripts and commands are tested, the service itself is not |
| Deleting as administrator on Windows 11 | The test with the real Recycle Bin ran on Windows Server 2025. On Windows 11 the self-test deletes its own test files, with ordinary rights |
| A person with a screen reader | See [Accessibility](ACCESSIBILITY.md) |
| Windows 10, Windows Server older than 2025, Windows on ARM, disks with other cluster sizes than 4 KB for the fast scan | Volundex may work there; we have not seen it |
| A test by an outside party | All of this is our own work |
