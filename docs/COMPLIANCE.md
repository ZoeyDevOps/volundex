# Compliance

For the person who has to answer: *may we use this, and what do I write in the audit file?*

**The short answer.** Volundex reads file names and sizes on the computer it runs on. It changes
nothing in the folders it scans, and it has no code to send anything to the internet. This page
shows per control what Volundex covers, what is left for you, and what is still open.

> [!IMPORTANT]
> Volundex holds **no certificate**, and no outside party has tested it yet. ISO/IEC 27001 certifies an
> organisation, never a program. What you find here is a mapping that you can reuse in your own
> Statement of Applicability, with a way to check each claim yourself.

**On this page:** [Facts for your file](#1-facts-for-your-file) ·
[Data](#2-what-data-it-touches) ·
[ISO/IEC 27001](#3-isoiec-270012022-annex-a) ·
[Product quality and secure code](#4-product-quality-and-secure-code) ·
[Cyber Resilience Act](#5-eu-cyber-resilience-act) ·
[Accessibility](#6-accessibility) ·
[GDPR](#7-gdpr) ·
[What is still open](#8-what-is-still-open) ·
[Check it yourself](#9-check-it-yourself)

## 1. Facts for your file

| Question | Answer |
|---|---|
| What is it? | A disk space analyzer for Windows and Linux. It runs on the computer itself. |
| Who makes it? | An independent open-source project, under the [Apache 2.0](../LICENSE) licence. |
| Does it need the internet? | No. It has no account, update check, licence check or crash report. |
| Does it need administrator rights? | No. Rights are optional. They make a scan of a whole NTFS drive faster, and deleting needs them. |
| Can it delete files? | Yes, since 1.1: on Windows, for an administrator who turns on [Admin mode](DELETE.md). Off by default, and a policy can take it away. |
| Does something keep running? | No. When the window closes, the program ends. A Windows service exists for teams that want one, and is off unless you install it. |
| What does it need to run? | Nothing. It is one file, without .NET, Java or a runtime to keep patched. |
| Where are the file hashes and test results? | In the [test report](RELEASE-RUN.md). |
| What is inside? | The [parts list](../sbom/volundex.cdx.json) (SBOM, CycloneDX 1.5) and the [licences](PROVENANCE.md). |
| Can I check that the file belongs to the code? | Yes. [Build it yourself](REPRODUCIBLE-BUILDS.md) and compare the hash. |

## 2. What data it touches

This is the whole list. None of it leaves the computer, unless a person moves a file.

| Data | Where it stays | How long |
|---|---|---|
| Names, folders, sizes, dates and attributes | Memory | Until the window closes |
| Text inside files, only when someone searches for text or properties | Small read buffers; only the path of a match is shown | Until the search ends |
| The owner of a file, when asked | Memory | Until the window closes |
| Scan history: folder, time and totals | `%LOCALAPPDATA%\Volundex\history.tsv` | At most 5,000 lines; `--no-history` turns it off |
| Audit log of the local API | `%LOCALAPPDATA%\Volundex\audit.log` | 8 MiB, three files at most |
| Saved scans (snapshots) | The user's Volundex folder, or a place they choose | Until the user deletes them |
| Exports and reports | The file the user names | Until the user deletes them |
| Settings, saved searches, shares and schedules | `%LOCALAPPDATA%\Volundex` | Until the user deletes them |
| The access token | Memory. For the optional service: a registry key only administrators can read | Until the program ends, or the service is removed |

On Linux the folder is `~/.local/share/volundex`, readable by its owner only.

## 3. ISO/IEC 27001:2022 Annex A

**Covered** means that the program does it and you can show it. **Shared** means that Volundex gives you the
means and you make the decision. **Open** means that it is not there yet.

| Control | Status | What Volundex does | What is left for you |
|---|---|---|---|
| **A.5.9** Inventory of assets | Shared | One program with a version, a published hash and a parts list. Installs under one fixed product code. | Add it to your software inventory. |
| **A.5.10** Acceptable use | Shared | Says plainly what it reads. A scan never changes a file. Deleting is a separate mode with a preview, a confirmation and an audit trail. | Say who may scan which folders, and whether anyone may delete with it (`allow-delete`). |
| **A.5.15** Access control | Covered | Every request to the local API needs a token. Windows decides which folders a user can see; Volundex adds no way around that. | Decide who may run it as administrator. |
| **A.5.17** Authentication information | Covered | A random 128-bit token at every start. The [sign-in link works once](SECURITY-POSTURE.md#loopback-is-not-per-user-isolation), for ten minutes. The token is never in an address and never in a log file. | Keep tokens you choose yourself in a protected file (`--token-file`). |
| **A.5.23** Cloud services | Not applicable | There is no cloud part. | Nothing. |
| **A.5.34** Privacy and personal data | Shared | Collects nothing for the makers. See [GDPR](#7-gdpr). | Treat saved scans as confidential. |
| **A.8.2** Privileged access rights | Shared | Works without administrator rights. A [restricted mode](GUIDE.md) keeps settings, schedules, menus and deleting closed for other users. Volundex never raises its own rights. | Give administrator rights only where the fast scan is needed. |
| **A.8.3** Access to information | Covered | The user sees what Windows lets them see. Folders that could not be opened are counted and shown. | Protect exports like any other file. |
| **A.8.4** Access to source code | Covered | The code is public. The main branch and releases belong to one maintainer. | Nothing. |
| **A.8.5** Secure authentication | Covered | Tokens are compared in constant time. The cookie is `HttpOnly` and `SameSite=Strict`. | Nothing. |
| **A.8.7** Protection against malware | Shared | Never runs or opens what it scans. Built with Control Flow Guard, ASLR and DEP; the [build checks](../tools/check_pe_hardening.py) this. | Allow it by hash until the files are signed. |
| **A.8.8** Technical vulnerabilities | Shared | A [process with deadlines](../SECURITY.md): an answer within 3 business days and a view within 10. The parts list feeds your scanner. | Follow new releases. There is no automatic update, on purpose. |
| **A.8.9** Configuration management | Covered | [Group Policy template](POLICY.md) with 14 settings that a user cannot loosen. `volundex settings show` tells where each value came from. | Choose your baseline. |
| **A.8.10** Deletion of information | Shared | Files can be deleted in [Admin mode](DELETE.md). This is a normal delete and **not a secure wipe**, and the Recycle Bin keeps the data until it is emptied. `--no-history` keeps no history. The setup can remove saved scans when it uninstalls. | Use a wiping tool or drive encryption where a standard asks for it. Remove `history.tsv` when a device leaves (gap G-7). |
| **A.8.11** Data masking | Open | Exports hold full paths. | Export only the folder you need (gap G-12). |
| **A.8.12** Data leakage prevention | Shared | Has no HTTP client, mail or upload. | Exports are normal files, so your own rules apply. |
| **A.8.15** Logging | Covered | The audit log records sign-ins, refused requests, scans, saved scans, changed settings, Admin mode and every step of a delete, with time, address and, for a delete, the account. Tokens are left out. Windows Event Log is optional. | Collect the log. It is a plain file, so it can be changed by its owner. |
| **A.8.16** Monitoring | Shared | [Prometheus metrics](GUIDE.md#http-api) and clear exit codes for your monitoring. | Connect them and set the alarms. |
| **A.8.18** Privileged utility programs | Shared | Since 1.1 it can delete files when an administrator turns that on. It needs rights the person already has, asks every time, refuses the files of Windows, and writes each step to the audit log. It cannot get around access rights. | Decide who may use it. Set `allow-delete` to `false` where nobody should. |
| **A.8.19** Installing software | Covered | Silent MSI and setup, [Intune scripts](ENTERPRISE-DEPLOYMENT.md) with detection, and a tested upgrade and removal. | Pilot it first, then roll out. |
| **A.8.20** Network security | Covered | Listens on `127.0.0.1` only. Any other address needs a machine policy and a token. | Keep it that way, or put TLS in front. |
| **A.8.21** Security of network services | Covered | Checks the host, the origin, the request type and the size before it does anything. | Nothing. |
| **A.8.24** Cryptography | Shared | Uses the system's random source. Files and local traffic are not encrypted. | Use BitLocker or LUKS. |
| **A.8.25** Secure development | Shared | Two compilers on Windows and one on Linux run all tests at every change. Builds are repeatable. | Read the [open points](#8-what-is-still-open). |
| **A.8.26** Application security requirements | Covered | Written down in the [threat model](THREAT-MODEL.md), with the attacker we assume. | Compare it with your own. |
| **A.8.28** Secure coding | Covered | Every reader of outside data checks its limits first. See [the weaknesses we test for](#4-product-quality-and-secure-code). | Nothing. |
| **A.8.29** Security testing | Shared | More than 1,600 checks on Windows and 1,000 on Linux, with damaged and hostile files among them. Anyone can run them: `volundex selftest`. | An outside test has not been done (gap G-2). |
| **A.8.31** Separate environments | Covered | Releases are built on clean machines, apart from development. | Test in your own pilot group. |
| **A.8.32** Change management | Covered | Public history, version numbers with a meaning and a [changelog](../CHANGELOG.md). | Add the version to your change ticket. |

## 4. Product quality and secure code

**ISO/IEC 25010:2023**, the standard for software quality, asks nine questions. In short:

| Quality | Where Volundex stands |
|---|---|
| Functional suitability | Totals match PowerShell to the byte on a tree of 75,432 files. Hard links are counted once. |
| Performance efficiency | The fastest of four programs [in our test](COMPARISON.md#speed-measured). |
| Compatibility | Made for Windows 10 and 11, Windows Server 2019 and later, Ubuntu and Debian. [Tested](RELEASE-RUN.md) on Windows 11, Windows Server 2025 and Ubuntu 24.04. Ten export formats. No ARM64 build yet. |
| Interaction capability | Works with a keyboard, in five languages. A test with a screen reader is still to be done. |
| Reliability | A damaged file gives an error, not a crash. This is part of the tests. |
| Security | Scans only read, local only, sign-in needed. Not yet signed, and not yet tested by an outside party. |
| Maintainability | C++20 without packages from others. The tests are inside the program. |
| Flexibility | Command line, web API, policy settings, service and scheduler. |
| Safety | A scan cannot change anything. Deleting is a guarded path of its own: off by default, administrator only, previewed, confirmed, Recycle Bin first. What is left is a person who confirms the wrong thing. |

**ISO/IEC 5055:2021** measures weaknesses in code. We have no official score. This is our own list of the
weaknesses that matter most for a program like this:

| Weakness | What stops it |
|---|---|
| CWE-119, 125, 787: reading or writing outside a buffer | Every reader of files, drives and requests checks sizes before it copies. Damaged input is part of the tests. |
| CWE-190: numbers that overflow | Limits are checked by subtracting, so that a huge number cannot wrap around. |
| CWE-59, 367: following a link, or a file swapped between check and use | A permanent delete works on the opened item and never follows a link. For the Recycle Bin a small gap stays, see [the threat model](THREAT-MODEL.md#b5-deleting). |
| CWE-22: escaping to another folder | The web page comes from inside the program. Saved scans must have a plain file name. |
| CWE-352: another website uses your session | Checks on host, origin and request type, and a cookie that does not travel to other sites. |
| CWE-598: secrets in an address | The token is never part of an address. The key in a sign-in link works once. |
| CWE-918: tricking the server into connecting elsewhere | Network paths are refused in the web API. There is no web client inside. |
| CWE-1333: a search pattern that never finishes | Regular expressions have their own matcher. Its work grows with the length of the text and not faster. |
| CWE-400: using up memory or time | Limits on requests, results, searches and history. A very large drive still needs memory in proportion. |

## 5. EU Cyber Resilience Act

Regulation (EU) 2024/2847 applies to products that are sold or supplied as a business. Reporting duties apply from
11 September 2026 and the rest from 11 December 2027. A free open-source project like this one has lighter duties. A company that
puts Volundex in its own product becomes the manufacturer and takes on all of them.

| The Act asks for | Status | Where |
|---|---|---|
| Secure by default | Covered | Local only, sign-in needed, scans only read, deleting off. [Security overview](SECURITY-POSTURE.md) |
| A risk assessment | Shared | [Threat model](THREAT-MODEL.md), not yet in the format of the Act |
| A parts list | Covered | [SBOM](../sbom/volundex.cdx.json), made for every release |
| A way to report problems, with deadlines | Covered | [Security policy](../SECURITY.md) |
| Updates during a stated period | Shared | The newest version gets fixes. The end date is not set yet (gap G-5) |
| Technical documentation | Shared | [Architecture](ARCHITECTURE.md), threat model, tests and changelog; not bundled as one file |
| CE mark | Open | None, and none is claimed |

## 6. Accessibility

The goal is WCAG 2.2 level AA, which EN 301 549 and the European Accessibility Act build on. Keyboard use, contrast,
clear focus, less motion and small windows are tested at every change. **We do not claim that Volundex conforms**: a test by a
person with a screen reader is still missing. The [accessibility report](ACCESSIBILITY.md) goes through every criterion.

## 7. GDPR

The makers receive nothing, so they are neither controller nor processor. Your organisation decides why and where to scan.

| Question | Answer |
|---|---|
| Is there personal data in a scan? | Often. A path such as `C:\Users\j.smit\2026-salary.xlsx` tells something about a person. |
| Who is responsible? | The organisation that runs the scan. |
| What is a sensible legal basis? | Usually legitimate interest, for managing company devices. If you scan staff devices on a schedule, do a DPIA first and involve your works council. |
| Is it kept to a minimum? | Volundex reads names and sizes. It looks inside files only when someone searches for text or properties. |
| How long is it kept? | You decide. History is limited and can be turned off. Saved scans stay until someone deletes them. |
| How do I erase it? | Delete the saved scans, exports and `history.tsv` in the user's Volundex folder. |
| Does data go outside the EU? | No. It does not go anywhere. |
| Is it encrypted? | Not by Volundex. A saved scan is a readable list of file names, so use disk encryption and normal access rights. |

This is practical information and not legal advice.

## 8. What is still open

We would rather tell you than let you find out.

| | What | What it means for you | Planned |
|---|---|---|---|
| G-1 | The files are not signed yet | Windows warns at the first start. Allow the program by hash, or sign it with your own certificate. | As soon as the certificate is there |
| G-2 | No test by an outside party | All tests are our own, including the [test with damaged files](FUZZING.md). You are welcome to do one: see the [security policy](../SECURITY.md). | 2027 |
| G-3 | No test with a screen reader by a person | We cannot claim WCAG conformance. | First half of 2027 |
| G-5 | No end date for the support of 1.x | You cannot plan the last update yet. | First half of 2027 |
| G-6 | Saved scans have a checksum but no signature | Volundex notices damage, but not a careful change by someone else. | 2027 |
| G-7 | `history.tsv` stays after removal | Delete it by hand, or use `--no-history`. | First half of 2027 |
| G-8 | Private reports go through GitHub only | There is no security mailbox or PGP key. | First half of 2027 |
| G-12 | Exports show full paths; the web API has no TLS | Export less, and keep the API on the computer itself. | 2027 |
| G-14 | The optional service keeps its token in the registry | Only administrators and the system can read that key. | 2027 |

## 9. Check it yourself

| Run | You should see |
|---|---|
| `Get-FileHash volundex.exe` | The hash from the release |
| `volundex delete C:\Windows\win.ini --dry-run` | A refusal: Windows needs this |
| `volundex doctor` | The build, your rights, the data folder and the network use |
| `volundex selftest` | `ALL TESTS PASSED` |
| `volundex serve --bind 0.0.0.0` | A refusal, because no policy allows it |
| `curl.exe -s -o NUL -w "%{http_code}" http://127.0.0.1:8787/api/v1/meta`, while `volundex serve --port 8787` runs | `401`: no token, no answer |
| `Get-NetTCPConnection -OwningProcess (Get-Process volundex).Id` | Only addresses on this computer |

More checks are in the [security overview](SECURITY-POSTURE.md#8-check-it-yourself). If a result differs from this page, the
page is wrong: please [tell us](https://github.com/ZoeyDevOps/volundex/issues/new/choose).
