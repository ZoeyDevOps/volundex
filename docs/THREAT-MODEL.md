# Threat model

What could go wrong, what stops it, and what is left. Written for a security reviewer. It covers Volundex 1.0 on Windows; the
Linux build shares the readers and the web API. The method is STRIDE, per boundary.

See also: [security overview](SECURITY-POSTURE.md) · [compliance](COMPLIANCE.md) · [report a problem](../SECURITY.md)

## 1. What we protect

| Asset | Why it matters |
|---|---|
| Names, folders, sizes, owners and dates from a scan | They show which people, projects and software there are. |
| Saved scans and exports | The same list as a readable file. |
| The access token of the local API | Gives access to every open scan, and can start a new one. |
| Everything outside Volundex's own folder | Volundex promises not to change it. |
| `history.tsv`, `audit.log`, settings, shares, templates and schedules | Local files of the user; they show which folders were scanned. |
| The token of the optional Windows service | The service runs with high rights. |
| Program files, the uninstall entry, `PATH` | A user without administrator rights must not be able to change them. |

**The attacker we assume:** another user or program on the same computer without administrator rights; a web page in the
user's browser; someone who supplies a damaged or hostile ZIP, saved scan, disk image, settings or policy file; a user who starts the installer.

**Outside this model:** someone who is already administrator, malware in the kernel, physical access, a compromised compiler,
and an attacker elsewhere on the network, because nothing listens there by default. A program that runs as the *same* user can read
that user's memory, and therefore the token.

## 2. The boundaries

```
B1  other user, program or web page  --HTTP on 127.0.0.1-->  volundex serve
B2  hostile file (ZIP, saved scan, VHD, NTFS index, settings, policy)  -->  the readers
B3  user without rights  --UAC-->  installer, uninstaller, service, raw volume access
B4  a path from the API or command line  -->  a file that Volundex writes
```

### B1: the local web API

| | Threat | What stops it | What is left |
|---|---|---|---|
| S | Another user or a web page uses the API | A random 128-bit token per start, compared in constant time. A browser gets it as an `HttpOnly; SameSite=Strict` cookie. `Host`, `Origin`, `Sec-Fetch-Site` and `Content-Type` are checked. | A program of the same user can read the token. `--no-token` turns the check off, on this computer only. |
| S | Someone picks up the sign-in link from a history, a log or a command line | The link holds a key and not the token. The key works once, for ten minutes; the one for Volundex's own window for two. Output to a file or journal holds neither. | Until it is used, a link can be used by whoever sees the terminal. |
| S | Someone creates the service's folder first and plants a token they know | The token file only counts when SYSTEM, Administrators or TrustedInstaller own the file and its folder and neither is a link. Any other folder is moved aside. | None known |
| T | The API writes outside the folder for saved scans | The full folder is compared, with `..`, network, device and drive-relative paths refused, and names that Windows would change. | A junction that the same user puts inside that folder is followed. |
| T | A wrong option silently does something else | Unknown engines, wrong types and malformed numbers get `400`. | None known |
| R | Nobody knows who used the API | The audit log records sign-ins, refusals, scans, saved scans and removals. The Windows Event Log is optional. | The log is a plain file of the user. It can be changed and is not sent anywhere. |
| I | An error shows too much | Errors are short and hold no full path of Volundex's own folders. | Whoever has the token can see the scanned paths and the computer name. |
| D | Slow or many connections block the API | Deadlines of 5 seconds for headers and 30 for a body, at most 128 connections and 64 MiB per request. The health check has its own workers. | With the token you can start large scans, which use memory and disk. |
| E | The API is used to reach other files or devices | Network paths, devices and hidden forms of them are refused. Archives must lie under a scanned folder. | If you start `serve` as administrator, the API can read what an administrator can read. |
| E | The browser gets administrator rights from Volundex | It is started with the ordinary rights of the signed-in user. | With UAC switched off there are no lesser rights to use. |
| E | "Show in Explorer" opens something harmful | Only in the app window. The path must be part of a finished scan, and Explorer selects it without opening it. | None known |

### B2: hostile files

| | Threat | What stops it | What is left |
|---|---|---|---|
| S | A file name misleads the reader | Names with control characters, `..` or an absolute path in an archive are refused and counted. | Names with unusual Unicode, such as reversed text, are shown as they are. |
| T | A saved scan was changed | A checksum, and a check of the sizes before memory is used. | The checksum finds damage. It is not a signature, so a careful change can pass. |
| T | A damaged ZIP, disk image or NTFS index crashes the program | Limits on the number of entries, sizes and compression ratio. Every offset is checked before use. Unsupported kinds of disk image are refused by name. [Millions of damaged files](FUZZING.md) are tried on every reader. | The readers are our own C++, and no outside party has tested them. |
| R | A partial scan looks complete | Refused entries, warnings and a depth limit are kept in the saved scan and shown. | Very old saved scans do not hold this. |
| I | A name becomes a formula or script in a report | HTML and XML are escaped, Excel files hold text only, and in CSV a leading `=` is made harmless. | An old spreadsheet can still treat other characters as a formula. |
| D | An archive bomb | Sizes, ratio and depth have limits, and searching inside files has a budget. | Scanning millions of files really does take memory. |
| E | Content is executed | Nothing that is scanned is started, loaded or interpreted. The page has a strict content security policy. | As in every C++ program, a memory error cannot be excluded. CFG, ASLR, DEP and stack protection make abuse harder. |

### B3: installing, removing and administrator rights

| | Threat | What stops it | What is left |
|---|---|---|---|
| S | A changed installer pretends to be Volundex | Published hashes, a parts list and builds that you can repeat. | **The files are not signed yet.** Compare the hash. |
| T | A user changes the installed program | It lies in `Program Files`, writable for administrators only. | None known |
| T | Something interferes with the installer's temporary files | They have an unpredictable name in the administrator's own folder. | A program of the same administrator can still interfere. |
| D | An update leaves the old version behind | Updates of the MSI and the setup are [tested](RELEASE-RUN.md); each refuses to install over the other kind. | Test the update in a pilot group first. |
| E | The installer adds more than you asked for | No service, driver, scheduled task or start-up item. `PATH` only when you choose it. | The service, the menu for all users and the event source are separate administrator commands. |
| E | A command raises its own rights | Volundex never asks for more rights. Without them, those commands stop with an explanation. | The optional service runs as LocalSystem. Install it only if you need it. |

### B4: files that Volundex writes

| | Threat | What stops it | What is left |
|---|---|---|---|
| T | An export lands somewhere else | The command line writes only to the exact file you name, and never in a scanned folder by itself. | You can overwrite your own files with it. |
| T | A settings or policy file changes the behaviour | They are data with a fixed list of keys. An unknown key or a wrong type is refused. Policy wins over the user. | A user may change their own settings where policy does not lock them. |
| I | Other users read a saved scan | It gets the rights of the folder it is in; the default folder belongs to the user. | It is not encrypted. Do not put it in a shared or synchronised folder. |
| D | The program stops while it saves | A half file is recognised by its checksum when you open it. | The file has to be made again. |

## 3. What is left, in one list

1. The programs and installers are not signed.
2. No outside party has tested Volundex.
3. The API has no TLS, and saved scans and exports are not encrypted.
4. Whoever has the token has all rights of that session. There are no separate users.
5. The audit log can be changed by the user who owns it.
6. Searching inside files tells a token holder whether a text occurs in a scanned folder. It shows the path, not the text.
7. Network paths that a user types on the command line make Windows sign in to that server, with the user's own account.
8. `history.tsv` stays behind when you remove Volundex.
9. The scan with administrator rights is tested on two computers (Windows 11 and Windows Server 2025), on NTFS with 4 KB clusters.

Owners and dates for these are in [Compliance](COMPLIANCE.md#8-what-is-still-open).

## 4. Check it

| What | How | Expected |
|---|---|---|
| Sign-in | `python tools/check_sign_in.py volundex.exe` | A link works once; no key or token in a log |
| Guards on the API | The commands in the [security overview](SECURITY-POSTURE.md#guards-on-the-local-api) | `421`, `403` and `415` |
| Hostile files, paths and requests | `volundex selftest` | `ALL TESTS PASSED` |
| Install, update, remove, service and policy | The scripts in [deployment](../deployment/README.md), as administrator on a test computer | Every line `PASS` |
