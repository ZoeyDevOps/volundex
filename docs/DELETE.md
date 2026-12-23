# Deleting files

Volundex shows what fills a disk. Since version 1.1 it can also delete what you find, on Windows. This page says how, what it
refuses, and what can still go wrong.

**Short version:** deleting is off. An administrator turns it on for the moment, every delete is shown first and asks for a yes,
and the Recycle Bin is the normal way.

## Turn it on

1. Close Volundex. Right-click it in the Start menu and choose **Run as administrator**. Volundex never asks Windows for more
   rights by itself.
2. Scan the folder.
3. Press **Admin mode** at the top and turn it on.

Admin mode ends when you do not use it for ten minutes, when you turn it off, and when you close or reload the page. It is never
saved: at the next start it is off again.

**Admin mode protects you from an accident, not from an attacker.** The administrator rights are the real lock. Someone who
already has them does not need Volundex to delete a file.

## Delete something

Select a file or folder and press **Delete…**, or right-click it. Volundex reads the item on the disk again and shows what is in
it. No key deletes by itself, and the keyboard starts on **Cancel**.

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="media/delete-dark.png">
  <img src="media/delete-light.png" alt="The question before a delete: which folder, how many files and how much space, whose Recycle Bin it goes to, and the buttons Cancel and Move to the Recycle Bin" width="560">
</picture>

| | Recycle Bin | Permanent |
|---|---|---|
| How to choose it | The normal button | A second step: **Delete permanently instead…** |
| How to confirm | One press | Type `DELETE`. For more than 100 items or 1 GiB also the number of items |
| Can you get it back? | Yes, from the Recycle Bin | **No** |
| Does it free space? | **Not until you empty the bin** | Yes, right away |

- If something cannot go to the Recycle Bin, Volundex stops and says so. It never deletes permanently instead.
- There is no "do not ask again", and no undo in Volundex.
- A permanent delete is a normal delete. It does not wipe the data from the drive.
- The scan is updated after a delete, so the picture stays right. For exact totals, scan again.

## What Volundex refuses

| Refused | Why |
|---|---|
| Windows itself, the root of a drive, the boot and recovery folders, `System Volume Information`, the Recycle Bin, and the page and hibernation files | The computer needs them |
| The folder you scanned, as a whole | Select something in it |
| Anything that changed since the scan or the preview | You would delete something you have not seen. Scan again |
| A folder that was not read completely, or was scanned with a filter | There may be more in it than you see |
| A folder that holds a link to another place | Select its items one by one |
| Network and USB drives, disk images, shadow copies, and drives that are not NTFS | There is no safe way to check and undo there |
| Files whose content is only in the cloud | Delete them in the cloud app |

**Important places need their full path, typed by you,** also for the Recycle Bin: a user profile, folders such as Documents and
Downloads, `Program Files`, `ProgramData`, `Windows.old`, and files marked as system. This is about the place itself. A normal
file or folder in it is confirmed like any other.

**Read-only, hidden and system items stay** until you tick them in the preview.

**Links are never followed.** Deleting a link removes the link, and what it points to stays. A file with several names (hard
links) loses one name. Its space comes free with the last one.

## From the command line

```powershell
volundex delete D:\build\out --dry-run                                      # look first; needs no special rights
volundex delete D:\build\out --admin-mode                                   # to the Recycle Bin, after a question
volundex delete D:\build\out --admin-mode --permanent --confirm DELETE      # permanently
```

- It works on the paths you name, and on nothing else. There are no wildcards, and it cannot delete the result of a search.
- `--admin-mode` counts for one command. The command prompt must run as administrator.
- `--yes` answers the question for the Recycle Bin. It never confirms a permanent delete.
- `--force-readonly`, `--force-hidden` and `--force-system` include such items.
- `--json` prints the preview or the result for a script, and never asks.
- Exit codes: `0` done, `1` something was not deleted, `2` refused and nothing was deleted.

`volundex delete --help` has the whole list.

## From the web API

1. `POST /api/v1/admin/mode` with `{"enable": true}` gives a second token. Send it as `X-Volundex-Admin`, next to the normal token.
2. `POST /api/v1/delete/preview` with `{"scan": "1", "nodes": [42], "mode": "recycle"}` gives the plan and its `planId`.
3. `POST /api/v1/delete` with the `planId`, `scan`, `mode`, the number of `items` you selected, and for a permanent delete
   `"confirm": "DELETE"`, starts it.
4. `GET /api/v1/delete/{id}` shows how far it is, and `POST /api/v1/delete/{id}/cancel` stops after the current item.

A plan works once, for five minutes, and only for the kind of delete it was made for. When something changed, the answer is `409`
and nothing is deleted. The limits are 5,000 selected items and 250,000 items in one folder.

## Switch it off

For the whole company, set the [policy](POLICY.md) `allow-delete` to `false`. Set `allow-permanent-delete` to `false` to keep
only the Recycle Bin. A user cannot change either.

Deleting is also off in restricted mode and with `--read-only`, in the Windows service, in scheduled scans, with `--no-token`, and
when the web API is open to other computers. On Linux the command does not exist.

## What is written down

The [audit log](SECOPS.md) gets a line when Admin mode is turned on or off, and for every preview, start, end and refusal of a delete,
with the account and the counts. It holds no content of files. Tokens are never written.

## What can still go wrong

- **You confirm the wrong thing.** The preview, the typed word and the protected places make that harder, not impossible.
- **The Recycle Bin belongs to an account.** If someone else's administrator password was used to start Volundex, the files go to
  *that* account's bin. The dialog names the account.
- **The last moment before the Recycle Bin.** Volundex checks the item again just before it hands the path to Windows. Between those
  two steps another program could still swap it. A permanent delete has no such gap: it works on the opened item itself.
- **Windows can be slow or stuck.** The Recycle Bin is a part of the Windows shell. When it does not answer, Volundex says so and does not
  try again. A permanent delete does not need the shell.
- **A program is using the file.** It stays, the rest goes on, and the result lists it.

## How it was tested

`volundex selftest delete` runs more than 160 checks in a temporary folder of its own, with a stand-in for the Recycle Bin. The real Recycle
Bin, administrator rights, policy and service are tested by
[Elevated-Delete.ps1](../deployment/Elevated-Delete.ps1), on a virtual disk that it makes itself.
[check_delete_engine.py](../tools/check_delete_engine.py) stops the build when the code uses a call that deletes by name.
