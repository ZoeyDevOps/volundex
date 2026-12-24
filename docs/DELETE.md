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
- Windows gives each drive's Recycle Bin a limit, normally a tenth of a small drive and a twentieth of a large one. What does not fit is refused,
  also when only the older items in the bin are in the way. Windows would throw those away to make room.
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
file or folder in it is confirmed like any other. Some of these places, such as `ProgramData` and a user profile, hold links that Windows made
itself. As a whole they are then refused, like every folder with a link in it.

**Read-only, hidden and system items stay** until you tick them in the preview.

**How a permanent delete works.** Volundex opens the item, checks it once more and marks that open item as deleted. The flag for
this is always `0x01`, a plain delete. There is one exception: `0x10`, which lets Windows delete a read-only item, is added **only**
when the item is read-only **and** you chose to include read-only items (the tick in the preview, `--force-readonly`, or
`includeReadOnly` in the web API). No other flag is ever used: not "delete on close", and not the POSIX way, which takes a file away from a
program that still uses it.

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
- `--yes` answers the question for the Recycle Bin. It never confirms a permanent delete, and never stands for a path.
- `--confirm-path` names an important place, also for the Recycle Bin.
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

A preview leaves out read-only, hidden and system items, unless it gets `includeReadOnly`, `includeHidden` or `includeSystem` with `true`.
Its `needsConfirm` says what has to be typed: `deleteWord`, `count` and `paths`. Send them as `confirm`, `confirmCount` and `confirmPaths`.

Every "no" has a `code` for scripts, next to the text in `error`. The command line uses the same codes with `--json`.

<details>
<summary><b>All codes</b></summary>

`200` stands for a reason that belongs to one item: the delete itself went on, and the item is in the list of what was not deleted.

| Code | HTTP | Text |
|---|---:|---|
| **Who may delete** | | |
| `admin-mode-required` | 403 | Admin mode is off. Turn it on to delete. |
| `admin-mode-expired` | 403 | Admin mode ended after 10 minutes without a delete. Turn it on again. |
| `admin-mode-token-invalid` | 403 | This Admin mode session is not valid any more. Turn on Admin mode again. |
| `admin-mode-requires-elevation` | 403 | Admin mode needs Volundex started as administrator. Close it, choose 'Run as administrator' and try again. |
| `admin-mode-restricted` | 403 | Deleting is off in restricted mode. |
| `admin-mode-read-only` | 403 | Deleting is off in read-only mode. |
| `admin-mode-service` | 403 | The Volundex service never deletes: nobody sits in front of it. |
| `admin-mode-not-interactive` | 403 | Deleting only works in the session of someone who is signed in. |
| `admin-mode-requires-token` | 403 | Deleting needs an access token; this server was started with --no-token. |
| `admin-mode-loopback-only` | 403 | Deleting only works on a server that listens on this computer alone. |
| `admin-mode-unsupported` | 403 | Deleting is only available on Windows. |
| `delete-disabled-by-policy` | 403 | Deleting is turned off by machine policy (allow-delete). |
| `permanent-delete-disabled-by-policy` | 403 | Permanent delete is turned off by machine policy (allow-permanent-delete). The Recycle Bin still works. |
| **The request** | | |
| `bad-request` | 400 | The request is not complete. |
| `empty-selection` | 400 | Nothing is selected. |
| `too-many-items` | 400 | Too many items for one delete. Select fewer. |
| `bad-path` | 400 | This is not a full path to a file or folder on this computer. |
| `plan-required` | 400 | A delete starts with a preview. |
| `plan-not-found` | 404 | This preview does not exist any more. Preview again. |
| `plan-expired` | 409 | This preview is more than 5 minutes old. Preview again. |
| `plan-consumed` | 409 | This preview has been used already. Preview again. |
| `plan-mismatch` | 409 | The request does not match this preview. Preview again. |
| `plan-blocked` | 409 | This selection cannot be deleted; the preview says why. |
| `confirm-required` | 400 | Type DELETE to confirm a permanent delete. |
| `confirm-count-mismatch` | 400 | The number of items does not match the preview. |
| `confirm-path-required` | 400 | This is an important place. Type its full path to confirm. |
| **The scan** | | |
| `scan-not-found` | 404 | This scan does not exist any more. Scan again. |
| `node-not-found` | 404 | This item is not part of the scan. |
| `scan-not-complete` | 409 | The scan has not finished. |
| `snapshot-view` | 409 | This is a saved scan, an archive or a disk image. Scan the folder itself to delete in it. |
| `scan-active` | 409 | A scan is reading this place. Wait until it is done. |
| `delete-busy` | 409 | Another delete is still running. |
| `delete-in-progress` | 409 | A delete is running in this place. Scan again when it is done. |
| `job-not-found` | 404 | No such delete. |
| `job-finished` | 409 | This delete has ended already. |
| `folder-not-fully-scanned` | 409 | The scan did not read all of this folder (a filter, the depth limit, or folders it could not open). Scan it again without filters, or select files. |
| `changed-since-scan` | 409 | This changed since the scan. Scan the folder again. |
| `changed-since-preview` | 409 | This changed after the preview. Preview again. |
| `verify-timeout` | 409 | Checking the selection took too long. Select less. |
| **The place** | | |
| `protected-system-path` | 403 | Windows needs this. Volundex never deletes it. |
| `scan-root` | 403 | The folder that was scanned cannot be deleted itself. Select something in it. |
| `not-local-fixed-disk` | 403 | Deleting only works on the drives in this computer, not on network or removable drives. |
| `not-ntfs` | 403 | Deleting only works on NTFS drives. |
| `recycle-other-account` | 403 | The Recycle Bin belongs to another account than the one that is signed in. |
| `shadow-view` | 403 | This is a shadow copy. It cannot be changed. |
| `path-through-link` | 403 | This path runs through a link. Scan the real folder instead. |
| `contains-link` | 409 | This folder holds a link to another place. Select its items one by one. |
| `special-file` | 409 | Windows keeps this file in a special way (not a normal file or link). Volundex leaves it alone. |
| `cloud-placeholder` | 409 | The content of this file is in the cloud. Delete it in the cloud app. |
| `contains-cloud-placeholder` | 409 | This folder holds files whose content is in the cloud. Delete them in the cloud app. |
| `too-large-to-verify` | 409 | This folder has too many items to check. Select folders in it. |
| **The Recycle Bin** | | |
| `recycle-unavailable` | 409 | The Recycle Bin is off for this drive or account, so this cannot go there. |
| `recycle-capacity` | 409 | This does not fit in the Recycle Bin. |
| `recycle-path-too-long` | 409 | A path in this is too long for the Recycle Bin. |
| `recycle-skipped-inside` | 409 | This folder holds read-only, hidden or system items. Include them, because the Recycle Bin takes the folder as a whole. |
| `recycle-refused-by-shell` | 200 | Windows did not move it to the Recycle Bin. |
| `recycle-not-in-bin` | 200 | Windows removed it, but it is not in the Recycle Bin. |
| `shell-not-responding` | 200 | Windows did not answer. Look in the Recycle Bin before you try again. |
| **One item** | | |
| `skipped-readonly` | 200 | Read-only, left in place. |
| `skipped-hidden` | 200 | Hidden, left in place. |
| `skipped-system` | 200 | A system file, left in place. |
| `nothing-to-delete` | 409 | Everything in this selection is read-only, hidden or a system file, and those are left in place. |
| `access-denied` | 200 | Access denied, or a program is running from it. |
| `file-in-use` | 200 | Another program is using it. |
| `dir-not-empty` | 200 | The folder stays, because something in it could not be deleted. |
| `not-found` | 200 | It no longer exists. |
| `verify-failed` | 200 | It is still there after the delete. |
| `io-error` | 200 | Windows reported an error. |
| `cancelled` | 200 | Cancelled. |

</details>

## Switch it off

For the whole company, set the [policy](POLICY.md) `allow-delete` to `false`. Set `allow-permanent-delete` to `false` to keep
only the Recycle Bin. A user cannot change either.

Deleting is also off in restricted mode and with `--read-only`, in the Windows service, in scheduled scans, with `--no-token`, and
when the web API is open to other computers. On Linux the command does not exist.

## What is written down

The [audit log](SECOPS.md) gets a line when Admin mode is turned on or off, and for every preview, start, end and refusal of a delete,
with the account and the counts. It holds no content of files. Tokens are never written.

**How an item goes to the Recycle Bin.** Only Windows can do that, so Volundex checks three times. Before: is the bin on, and does the item
fit? Windows looks at the length of the files, so Volundex does too. During: if Windows wants to delete an item for good because it is too large
after all, it has to ask, and Volundex answers no. After: Volundex looks where the item is now. The result says what the disk says, and not
what Windows answered.

## What can still go wrong

- **You confirm the wrong thing.** The preview, the typed word and the protected places make that harder, not impossible.
- **A file is swapped before the preview.** Volundex compares the name, the size, the dates and the marks with the scan. A scan keeps dates in whole
  seconds. So a file that was replaced within the same second, by one of the same size, looks the same. After the preview every
  swap is noticed, because the preview knows which file it was.
- **The Recycle Bin belongs to an account.** If someone else's administrator password was used to start Volundex, the files go to
  *that* account's bin. The dialog names the account.
- **The last moment before the Recycle Bin.** Volundex checks the item again just before it hands the path to Windows. Between those
  two steps another program could still swap it. A permanent delete has no such gap: it works on the opened item itself.
- **Another program fills the bin** between the preview and the delete. Windows then removes the oldest items in it, as it always does.
- **Windows can be slow or stuck.** The Recycle Bin is a part of the Windows shell. When it does not answer, Volundex says so and does not
  try again. A permanent delete does not need the shell.
- **A program is using the file.** It stays, the rest goes on, and the result lists it.

## How it was tested

`volundex selftest delete` runs more than 160 checks in a temporary folder of its own, with a stand-in for the Recycle Bin. The real Recycle
Bin, administrator rights, policy and service are tested by
[Elevated-Delete.ps1](../deployment/Elevated-Delete.ps1), on a virtual disk that it makes itself.
[check_delete_engine.py](../tools/check_delete_engine.py) stops the build when the code uses a call that deletes by name, or another flag
than the ones above. [check_claims.py](../tools/check_claims.py) compares the limits and the codes on this page with the program.
