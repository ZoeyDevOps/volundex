# Machine policy

Volundex reads an administrator-controlled **machine policy** at the start of
every `scan` and `serve`. Policy is a floor: user settings and `--settings`
can choose anything the policy leaves alone, but they cannot weaken or
override a key the policy sets. A malformed policy is a hard error, not a
silently ignored file.

Nothing here adds a service, a driver or a watcher. The policy is read once
per process, so a change lands on the next launch.

## Sources and precedence

Highest precedence first:

| # | Source | Location | Written by |
|---|---|---|---|
| 1 | Registry policy | `HKLM\SOFTWARE\Policies\Volundex` values (`REG_SZ` or `REG_DWORD`) | GPO / Intune / `reg add` as Administrator |
| 2 | Policy file | `%ProgramFiles%\Volundex\policy.json` (next to the running `volundex.exe`) | Administrator (Program Files ACL) |
| 3 | User settings | `%LOCALAPPDATA%\Volundex\settings.json`, or `--settings FILE` on one run | The signed-in user |
| 4 | Built-in defaults | compiled into `volundex.exe` | — |

Resolution is per key: the highest source that sets a key wins. Registry
values win over the same key in `policy.json`; `policy.json` keys that the
registry does not set remain in force. `--settings FILE` replaces the user
store for that run (it may override user settings), but it is still below
policy.

`allow-bind` is a policy-only key and defaults to **false** (deny) when no
source sets it. Its alias `allow-remote` is accepted in both sources and means
the same key.

`allow-delete` and `allow-permanent-delete` are policy-only as well. They
default to **true**, and matter only for an administrator who turns on Admin
mode (new in 1.1.0, see [Deleting files](DELETE.md)). Set `allow-delete` to false to take deleting away from
everyone.

### Registry values

Value names are the policy keys in the table below, case-insensitive. Types:

- string keys (`engine`, `priority`, `only-ext`, `only-newer`, `only-owner`):
  `REG_SZ`
- `exclude`: `REG_SZ` with entries separated by `;` or newline
  (`REG_MULTI_SZ` is also accepted)
- integer keys (`threads`, `max-depth`, `schedule-minutes`): `REG_DWORD`
  (a decimal `REG_SZ` is also accepted)
- boolean keys (`eventlog`, `only-archive-bit`, `allow-bind`/`allow-remote`,
  `allow-delete`, `allow-permanent-delete`):
  `REG_DWORD` `0` or `1` (a `REG_SZ` `true`/`false`/`1`/`0` is also accepted)

Unknown value names and wrong types are refused, like an unknown JSON key.

### Policy file

`%ProgramFiles%\Volundex\policy.json` uses the **same parser as settings**: strict
JSON plus `//` comments, unknown keys refused, wrong types refused, diagnostics
with the key name and byte offset. The file is data; nothing in it is executed
or included.

```json
{
  "version": 1,
  "engine": "walk",
  "threads": 4,
  "priority": "idle",
  "exclude": ["*\\node_modules\\*", "*\\temp\\*"],
  "max-depth": 32,
  "eventlog": true,
  "schedule-minutes": 1440,
  "allow-bind": false,
  "allow-delete": false
}
```

`version` is optional and must be `1` when present.

## Policy keys

These are the only keys policy understands; every other key is refused.

| Key | JSON type | Registry type | Allowed values / default | Effect |
|---|---|---|---|---|
| `engine` | string | `REG_SZ` | `auto`, `mft`, `walk`; default `auto` | Scan engine |
| `threads` | integer | `REG_DWORD` | `0`–`4096`; `0` = all cores | Worker threads (the walker clamps the effective count to 1–64; the `scan` header reports the effective count) |
| `priority` | string | `REG_SZ` | `idle`, `lowest`, `normal`, `above`, `highest` | Scan thread priority |
| `exclude` | string[] | `REG_SZ` (`;`/newline list) or `REG_MULTI_SZ` | globs, non-empty entries | Subtrees the walker/MFT engine never counts |
| `only-ext` | string | `REG_SZ` | CSV extensions, e.g. `jpg,png` | Include-only extension filter |
| `only-newer` | string | `REG_SZ` | age such as `30d`, `6w`, `1y` | Include-only modified-within filter |
| `only-owner` | string | `REG_SZ` | owner glob, e.g. `DOMAIN\user` | Include-only owner filter |
| `only-archive-bit` | boolean | `REG_DWORD` or string | `true`/`false` | Keep only files with the archive bit |
| `max-depth` | integer | `REG_DWORD` | `0`–`4096`; `0` = unlimited | Maximum scan depth below the root |
| `eventlog` | boolean | `REG_DWORD` or string | `true`/`false`; default `false` | Errors also go to the Windows Application log |
| `schedule-minutes` | integer | `REG_DWORD` | `0`–`1000000`; `0` = not scheduled | Schedule interval carried with settings |
| `allow-bind` (alias `allow-remote`) | boolean | `REG_DWORD` or string | `true`/`false`; **default `false`** | Whether `serve` may bind a non-loopback address |
| `allow-delete` | boolean | `REG_DWORD` or string | `true`/`false`; default `true` | Whether an administrator can turn on Admin mode and delete. `false` closes the page, the web interface and `volundex delete` |
| `allow-permanent-delete` | boolean | `REG_DWORD` or string | `true`/`false`; default `true` | Whether Admin mode offers a permanent delete next to the Recycle Bin. `allow-delete` = `false` switches this off too |

Keys that are **not** in policy and are refused there: `targets`, `export`,
`include-meta`, `follow-reparse`, `no-dedupe`, `log-level`, and any unknown
key. They can redirect reads/writes or expand the scan surface rather than
restrict it.

## What enforcement looks like

- `volundex scan` (and the other scan-backed commands), `volundex serve`,
  `volundex settings show` load and validate policy at start. A malformed policy
  file exits **2** and names the file, key and byte offset, e.g.
  `error: policy file C:\Program Files\Volundex\policy.json: threads: expected an
  integer (got a string) (at byte 12)`.
- `--settings FILE` that sets a policy-controlled key to a different value is
  refused with exit **2**, naming the policy key:
  `policy key 'threads' is enforced by machine policy (4) and cannot be
  overridden by --settings (8)`.
- An unparsable numeric CLI option value (for example `--threads abc`) exits
  **2** naming the option before dispatch, rather than silently using the
  default; this is the same fail-closed validation applied to the other
  numeric and closed-set flags.
- An explicit conflicting command-line flag (`--threads`, `--exclude`,
  `--engine`, `--priority`, `--only-ext`, ...) is refused the same way, exit
  **2**, naming the policy key. A flag that agrees with policy is harmless.
- The saved user store (`%LOCALAPPDATA%\Volundex\settings.json`) is overridden by
  policy per key without failing the run — it is not an explicit override
  attempt. User keys the policy does not control survive.
- `volundex serve` binds loopback by default. A non-loopback `--bind` is refused
  with exit **2** naming `allow-bind` unless machine policy sets
  `allow-bind=true`; even then the existing token requirement still applies.
- With `allow-delete=false`, Admin mode cannot be turned on and
  `volundex delete` exits **2** with the code `delete-disabled-by-policy`. With
  `allow-permanent-delete=false` only the Recycle Bin is left; a permanent
  delete is refused with `permanent-delete-disabled-by-policy`.
- `volundex settings show` prints every effective key with its source
  (`policy`, `user` or `default`):

```
  engine             = mft                      (source: policy)
  threads            = 4                        (source: policy)
  priority           = idle                     (source: user)
  max-depth          = 5                        (source: policy)
  allow-bind         = false                    (source: policy)
  allow-delete       = true                     (source: default)
```

  `volundex settings show --json` emits the same rows as objects
  (`key`, `value`, `source`) for scripts; `--settings FILE` previews a user
  file against machine policy without touching the active store.

## Deploying it

### Intune proactive remediation (registry, recommended)

Registry policy has the highest precedence and is not affected by the
`VOLUNDEX_POLICY_FILE` test hook (the environment hooks are inert for an
unprivileged process; see [Test hooks](#test-hooks-tests-and-diagnostics-only)).
A detection script could check the expected values; remediation writes them:

```powershell
$key = 'HKLM:\SOFTWARE\Policies\Volundex'
New-Item -Path $key -Force | Out-Null
New-ItemProperty -Path $key -Name 'engine'       -PropertyType String -Value 'walk' -Force | Out-Null
New-ItemProperty -Path $key -Name 'threads'      -PropertyType DWord  -Value 4      -Force | Out-Null
New-ItemProperty -Path $key -Name 'priority'     -PropertyType String -Value 'idle' -Force | Out-Null
New-ItemProperty -Path $key -Name 'exclude'      -PropertyType String -Value '*\node_modules\*;*\temp\*' -Force | Out-Null
New-ItemProperty -Path $key -Name 'max-depth'    -PropertyType DWord  -Value 32     -Force | Out-Null
New-ItemProperty -Path $key -Name 'allow-bind'   -PropertyType DWord  -Value 0      -Force | Out-Null
New-ItemProperty -Path $key -Name 'allow-delete' -PropertyType DWord  -Value 0      -Force | Out-Null
```

Run remediation in the **System** context (64-bit PowerShell). No reboot or
service restart is needed; new launches pick it up.

### Group Policy template (ADMX)

`deployment/policy/Volundex.admx` with `en-US/Volundex.adml` adds all 14 settings to the Group Policy editor, under
**Computer Configuration → Policies → Administrative Templates → Volundex**.

1. Copy `Volundex.admx` to `\\<domain>\SYSVOL\<domain>\Policies\PolicyDefinitions`, and `Volundex.adml` to its `en-US`
   folder. Without a central store, use `C:\Windows\PolicyDefinitions` on the computer where you edit policies.
2. Edit a Group Policy object that applies to the computers, not the users.
3. Check one computer with `gpupdate` and `volundex settings show`: each setting reports `source: policy`.

Intune imports the same two files through **Devices → Configuration profiles → Create profile → Templates →
Administrative Templates → Import ADMX** (platform Windows 10 and later). Not exercised in the 1.1.0 evidence: the
template has been checked by `tools/check_admx.py`, not in a tenant. The texts are in English; the editor
falls back to them in every language. Setting a policy back to *Not configured* removes the value again.

`tools/check_admx.py` runs in every release. It compares the template with the keys and limits in the source code.
Whether the editor shows the template correctly has not been tested on a domain yet.

### GPO registry preference

Computer Configuration → Preferences → Windows Settings → Registry:
create `HKLM\SOFTWARE\Policies\Volundex` values with the names/types above.
Leave the preference re-applying (do not tick "Apply once and do not
reapply").

### GPO file preference or script

Copy `policy.json` from `\\<domain>\NETLOGON\Volundex\policy.json` to
`%ProgramFiles%\Volundex\policy.json` with action **Replace**, and lock the ACL
so users can read but not modify:

```powershell
$p = Join-Path $env:ProgramFiles 'Volundex\policy.json'
icacls $p /inheritance:r /grant:r 'SYSTEM:(F)' 'Administrators:(F)' 'Users:(R)'
```

Program Files already denies standard users write access to the directory;
the explicit ACL makes the intent auditable. If `policy.json` is absent, the
file layer simply contributes nothing (registry policy still applies).

## Security rationale

- **Admin-only sources.** `HKLM\SOFTWARE\Policies\Volundex` can only be written
  by Administrators (or SYSTEM); `%ProgramFiles%\Volundex\policy.json` sits in an
  admin-writable directory. A standard user cannot change either source, so
  they cannot remove an admin exclusion, raise a thread/depth cap, or flip
  `allow-bind` to true.
- **Impossible to weaken from the user path.** User settings and `--settings`
  are below policy; an explicit attempt to set a policy-controlled key to a
  different value is refused (exit 2, policy key named), not merely ignored.
  Command-line flags that conflict are refused the same way. Whole fields are
  replaced by the policy value, so a user cannot append an exception to the
  admin's `exclude` list or replace `only-ext` with something broader. The
  `VOLUNDEX_POLICY_FILE` / `VOLUNDEX_POLICY_REGISTRY` environment hooks are
  ignored unless the process is elevated or the in-process selftest has armed
  them, so setting them in a normal user environment cannot disable policy.
- **Fail closed.** A truncated or malformed `policy.json` refuses the scan or
  serve (exit 2) with file, key and byte offset instead of falling back to
  permissive defaults. Unknown keys are refused rather than ignored.
- **Network default deny.** `allow-bind` defaults to false, so exposing the
  HTTP API on a routable interface is an explicit administrator decision; a
  token is still required on top of that.
- **Deleting can be closed off.** Admin mode is allowed by default because it
  asks for administrator rights, and an administrator can delete files anyway.
  Where Volundex should only ever read, set `allow-delete` to false.
- **What this is and is not.** Policy is a guardrail for the normal installed
  path, not a security boundary. A local administrator can change HKLM or
  Program Files; a user who copies `volundex.exe` to a writable directory and
  runs that copy is not governed by the installed policy. Use AppLocker/WDAC
  and least privilege for hard enforcement.

## Test hooks (tests and diagnostics only)

- `VOLUNDEX_POLICY_FILE` overrides the policy file path (`none` disables the file
  layer).
- `VOLUNDEX_POLICY_REGISTRY` overrides the registry key (`none` disables the
  registry layer; `HKLM\...` / `HKCU\...` selects a key).

These hooks are **not** a user-facing switch. They are honoured only when:

- the in-process `volundex selftest` harness has armed them (a process-global
  flag set in code, not readable from the environment or any command line), or
- the current process is elevated (an Administrator token), as a support and
  diagnostics escape hatch for an administrator.

For an ordinary, unprivileged process the environment variables are ignored
entirely: machine policy is always read from
`HKLM\SOFTWARE\Policies\Volundex` and `%ProgramFiles%\Volundex\policy.json` and is
always enforced. Setting `VOLUNDEX_POLICY_FILE=none` or
`VOLUNDEX_POLICY_REGISTRY=none` in a user's own environment cannot disable the
policy floor. The hooks exist so `volundex selftest` can exercise file
precedence, registry-over-file precedence (using a scratch HKCU key),
unknown/wrong-type refusal and fail-closed diagnostics without elevation or
touching the real machine policy; the `policy/*` selftest cases pin those rules
and the gate that denies the hooks to an unarmed, unprivileged process.
