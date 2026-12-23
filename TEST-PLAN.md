# Test it yourself

A checklist for the person who has to approve Volundex. It takes about 45 minutes. Use a test computer for the steps marked
**admin**. Write down what you see; if it is not what the table says, please [tell us](SUPPORT.md).

What we tested ourselves on the current build is in the [test report](docs/RELEASE-RUN.md).

## 1. Is it the right file?

| Step | You should see |
|---|---|
| `Get-FileHash .\volundex.exe` | The hash in `SHA256SUMS` of the download |
| `.\volundex.exe --version` | `Volundex 1.1.0` |
| `.\volundex.exe doctor` | Version, size, rights, folders, and what it does with the network |
| `.\volundex.exe selftest` | `ALL TESTS PASSED` |
| The first check of the [security overview](docs/SECURITY-POSTURE.md#2-network-surface--one-loopback-listener-no-client) | `False` four times: no code for the internet |

## 2. Install and remove (admin)

| Step | You should see |
|---|---|
| Run the MSI or the setup | Windows asks for permission; one entry "Volundex" under Apps |
| `Get-Service *volundex*; Get-ScheduledTask *volundex*` | Nothing |
| Start Volundex from the Start menu | One window, no console window |
| Close that window | `volundex.exe` is gone from Task Manager within ten seconds |
| Start the other kind of installer | It refuses and says why |
| Remove Volundex under Apps | The program folder, the entry and the shortcut are gone. Your saved scans are still there. |

## 3. Look at a disk

| Step | You should see |
|---|---|
| Scan your own user folder | Folders and sizes fill in during the scan |
| Compare one folder with **Properties** in Explorer | The same size and number of files |
| Click a slice of the rings, then press Backspace | One folder deeper, and back |
| Choose Blocks, Iso, Cushion and Pie | The same folders in another picture |
| Type in **Find by name** | Only matching items |
| Open Extensions, Owners, Ages, Top files and Duplicates | A list with sizes, and no error |
| Switch the language and the theme | Every word changes; everything stays readable |
| Use only the keyboard: Tab, arrows, Enter, Escape | You can reach and use everything, and always see where you are |
| Scan a folder you may not open | A message that names what could not be read |

## 4. Delete, on purpose (admin)

Make a folder `D:\try` with a few files that nobody needs. If there is no `D:`, any folder on `C:` will do, but not inside `C:\Windows`.

| Step | You should see |
|---|---|
| Start Volundex the normal way and press **Admin mode** | It explains that Volundex has to be started as administrator |
| Start it as administrator, scan `D:\try`, right-click a file | **Delete…** is grey until Admin mode is on |
| Turn on Admin mode, choose **Delete…**, press Escape | Nothing is deleted |
| The same, and choose **Move to the Recycle Bin** | The file is in the Recycle Bin, and you can put it back |
| Change a file in the folder, then delete the folder without a new scan | It refuses: the folder changed. Nothing is deleted |
| Do nothing for ten minutes | Admin mode is off |
| `volundex delete C:\Windows\win.ini --dry-run` | It refuses, also for an administrator |
| Set the policy `allow-delete` to `false` and start again | Admin mode cannot be turned on any more |
| Look at `%LOCALAPPDATA%\Volundex\audit.log` | A line for Admin mode and for every step of a delete |

## 5. Save, compare and export

```powershell
.\volundex.exe snapshot C:\Users --out before.volundex
# make or delete a large file, then:
.\volundex.exe snapshot C:\Users --out after.volundex
.\volundex.exe diff before.volundex after.volundex --top 10
.\volundex.exe export after.volundex --format xlsx --out report.xlsx
```

You should see your change at the top of the list, and a workbook that opens in Excel without a warning.

## 6. The local web API

| Step | You should see |
|---|---|
| `.\volundex.exe serve` | An address on `127.0.0.1`, a link that works once, and an access token |
| Open the link twice | The first time the app, the second time the sign-in box |
| Open the address without the link | The sign-in box |
| `curl.exe -i http://127.0.0.1:<port>/api/v1/meta` | `401` |
| The same with `-H "Host: example.com"` | `421` |
| `.\volundex.exe serve --bind 0.0.0.0` | It refuses and names the policy setting |
| Look at `%LOCALAPPDATA%\Volundex\audit.log` | A line for every sign-in and refusal, never the token |

## 7. Rules for the whole company (admin)

| Step | You should see |
|---|---|
| Copy [the template](deployment/policy) and set "Maximum folder depth" | `volundex settings show --json` names the policy as the source |
| Try a deeper `--depth` as a user | It stays at your limit |
| `deployment\Elevated-Policy.ps1` | Every line `PASS` |

## 8. Automatic tests (admin, test computer only)

| Script | What it tests |
|---|---|
| `deployment\Installer-Battery3.ps1` | Installing, repairing and removing, for both packages |
| `deployment\Elevated-Checks.ps1` | The service, its token and the rule that the two installers do not mix |
| `deployment\Elevated-AppInUse.ps1` | Updating and removing while the app is open |
| `deployment\Elevated-Measure.ps1` | Scans with administrator rights, shadow copies, disk images, the change journal and the event log |
| `deployment\Elevated-Update.ps1 -Previous <folder>` | Updating the real packages of version 1.0.0 to this version, for both packages. It keeps the PATH option and saved scans |
| `deployment\Elevated-Delete.ps1` | Deleting: the real Recycle Bin, permanent deletes, links, protected places, policy and the service. It works on a virtual disk of its own |

Each one ends with `RESULT n passed, 0 failed`. They install and remove Volundex, so do not run them on a computer that needs it.

## Sign off

| | Name | Date | Result |
|---|---|---|---|
| Endpoint team | | | |
| Security team | | | |
