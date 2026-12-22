# Volundex 1.0.0 — SecOps runbook

**Audience:** SOC / security operations and incident responders who must monitor, contain or
revoke a Volundex deployment. **Scope:** Windows x64 `volundex.exe`, per-machine installers, and
the CLI/loopback API. Everything below is a property of the current tree and the 2026-12-18
`dist/` packages (payload `d07a07d5…`, 6,240,256 bytes, 1428 checks; release run and elevated acceptance: [RELEASE-RUN.md](RELEASE-RUN.md) §0 (current) and §7 (history)). The previous 2026-12-14 21:15
packages carried the 4,027,904-byte / 845-check exe (`92776cfc…`) and are superseded. Still
**UNVERIFIED**: 1.0.1 upgrade.

## 1. No telemetry, no automatic egress — proven

**Imports of the shipped binary** (`llvm-objdump -p build2/volundex.exe | grep 'DLL Name'`):

`ADVAPI32`, `GDI32`, `KERNEL32`, `NETAPI32`, `ole32`, `SHELL32`, `USER32`, `VSSAPI`,
`WINSPOOL`, `WS2_32`, and 13 `api-ms-win-crt-*` UCRT sets. **No** `wininet`, `winhttp`,
`urlmon`, `dnsapi`, `bcrypt`, `mpr` (`grep -iE` returns nothing).

| Capability | What provides it | When |
|---|---|---|
| Local listening socket | `WS2_32` | `volundex serve` only; default `127.0.0.1`. Selftests also open a loopback client to their own test server. |
| Outbound-capable path | `NETAPI32` (`NetShareEnum`) and the walker's SMB client | `volundex shares --remote \\HOST` (SMB enumeration) and CLI scans/search of a plain UNC target `\\host\share[\path]`; both are user-invoked with the current logon. No credential storage, no built-in host list. UNC is refused by the HTTP API. |
| Shadow-copy path | `VSSAPI` | Enumeration/mapping of existing shadow copies and `volundex scan --vss-create [--vss-keep]` creation/deletion; local volumes only, requires elevation. |
| Service registration | `ADVAPI32` SCM APIs (`CreateServiceW`, `DeleteService`, `StartServiceCtrlDispatcherW`) | Only `volundex service install\|uninstall\|status\|run`; install/uninstall/run require elevation. |
| Browser launch | `SHELL32`/`ole32`/`USER32` | `VolundexApp.exe`, `serve --app` and `serve --open` start Edge/Chrome with the loopback URL; the browser's own traffic is the browser's, not Volundex's. |

`volundex doctor` prints the same statement and the import table matches it. There is **no**
HTTP client, telemetry endpoint, install identifier, update check, licence check, crash report
or cloud service. Grep for `winhttp`/`WinHttp`/`InternetOpen`/`URLDownloadToFile`/
`HttpSendRequest` in `src/` returns nothing; `src/shares.cpp` is the only `NetShareEnum` caller.

**Consequence for the SOC:** block/allow `volundex.exe` outbound to the internet; the only
expected network event from the product is the loopback listener. If `shares --remote` or
UNC-target scans are not an approved use, alert on any `volundex.exe` command line containing
`shares` + `--remote` or a `\\host\share` target.

## 2. Listener and token model

| Property | Behaviour (current source) |
|---|---|
| Default bind | `127.0.0.1`, port **0** (OS-chosen; printed). `--port N` pins 1-65535. |
| Non-loopback bind | Refused with exit 2 unless machine policy sets `allow-bind=true` **and** a token is supplied (`policy key 'allow-bind' denies binding to …`). Verified on both `build-cli/volundex.exe` and the 2026-12-22 `dist/` payload (`build2/volundex.exe`). `--no-token` is only allowed on loopback, with a console warning. |
| Token | 32 hex chars (128-bit) from `std::random_device`, generated per `serve` process when `--token` is absent. Not written to disk by `serve`; lives in process memory and the printed launcher URL. `volundex service install` creates the service key with a restrictive `SECURITY_ATTRIBUTES` from `kServiceKeySddl` (`D:P(A;;GA;;;SY)(A;;GA;;;BA)`) and verifies `RegSetKeySecurity` **before** storing the token and port in the service `Environment` value (`VOLUNDEX_SERVICE_TOKEN`, `VOLUNDEX_SERVICE_PORT`); any failure deletes the service again (exit 2). The `%ProgramData%\Volundex\service-token.txt` fallback is created via `CreateFileW` with `SECURITY_ATTRIBUTES` SDDL `D:P(A;;FA;;;SY)(A;;FA;;;BA)`, so it never exists under the inherited Users-read ACL; an existing token file is re-secured with `SetFileSecurityW` before any token byte is rewritten; when `service run` reuses a valid existing token file it re-applies the same DACL with `service_secure_token_file()` right after `service_token_from_file()` succeeds, and if that fails it mints a fresh token and rewrites the file (enforcing the DACL, or clearing the token and taking the fresh-token path); and `volundex service uninstall` deletes the token file after removing the service. Install, key ACL and uninstall are verified elevated ([RELEASE-RUN.md](RELEASE-RUN.md) §7); unelevated selftests pin both constants, the fresh and pre-existing file DACL, the call order, the reuse re-secure and the uninstall delete (`service/key-sddl`, `service/token-file-sddl`, `service/token-file-dacl`, `service/token-file-dacl-existing`, `service/token-file-dacl-resecured-existing`, `service/token-file-acl-order-static`, `service/token-file-resecure-order-static`, `service/uninstall-token-file-static`); the source-reading static checks skip with `skipped: src/main.cpp not beside the binary` when only the binary is shipped. |
| Presentation | `Authorization: Bearer <token>` (scheme case-insensitive) or a cookie: `GET /?token=` sets `volundex_token_<port>` (browsers share cookies between ports, so two windows need two names), and the plain name `volundex_token` is accepted from scripts. The Cookie header is parsed into `;`-separated, trimmed `name=value` pairs; only a cookie with exactly one of those two names authenticates (`xvolundex_token=` or `other=volundex_token=` does not). `?token=` is not a credential on API routes. A token is 1 to 1024 printable characters without spaces, quotes, commas, semicolons or backslashes. With `--bind` (and `allow-bind`), requests may name the server by any IP address or by the computer's own names; every other name gets 421. The port-specific cookie's value is the per-process API token itself (the port only separates the names); `GET /?token=` sets it `HttpOnly; SameSite=Strict` and no `Secure`, because the loopback listener speaks plain HTTP — treat a cookie for `127.0.0.1:<port>` as the token. |
| Window-closed key | `serve --app` only: a second random 128-bit key that can do one thing, `POST /api/v1/window/closed`. The browser drops its cookies when the last window closes, so that message cannot carry the token. `Host`, `Origin` and `Content-Type` checks still apply. |
| Show in Explorer | `serve --app` only: `POST /api/v1/scans/{id}/reveal` selects an item of the scan in Windows Explorer. It starts nothing and refuses paths outside the scan. |
| Display settings | `serve --app`/`--open` on loopback keep theme, layout, last path and searches in `%LOCALAPPDATA%\Volundex\ui.json` (64 KB at most). The page contains them only for a caller with the token; `--no-history` keeps paths and searches out. |
| Entry points without token | `/`, `/app.js`, `/styles.css`, `/favicon.ico`, `/icon.svg`, `/healthz`. `/healthz` returns `{"ok":true}`; the others are static assets. Everything under `/api/v1/…` and `/metrics` requires the token. |
| Browser guards | `Host` must be loopback+port (421); `Origin` must be loopback+exact port (403); `Sec-Fetch-Site: cross-site` 403; POST `Content-Type: application/json` (415). Responses carry CSP `default-src 'none'; … frame-ancestors 'none'` and `Cache-Control: no-store`. |
| Constant-time compare | Yes (`token_equal`). |
| TLS | None. Never bind routably unless the network path is trusted (token is cleartext). |
| Accounts/MFA | None. One shared per-process secret; loopback is not per-user isolation on Windows. |

**Token handling rules for operators**

- Treat the address in the console banner as a secret: it contains `?token=…`. (The browser Volundex
  opens itself gets a key that works once, so its command line and history hold nothing.) Do not redirect
  `serve` stdout to a shared/persistent log. If it was captured, terminate the process (the
  token dies with it) and start a new `serve`.
- Do not pass `--token` on a command line visible to other users (Windows command lines are
  readable by local users); let Volundex generate it, or launch from a protected context.
- If you use `volundex service install`, remember the token is persisted in plaintext under
  `HKLM\SYSTEM\CurrentControlSet\Services\Volundex\Environment`. Install creates that key with a
  restrictive `SECURITY_ATTRIBUTES` and verifies its protected SYSTEM + Administrators DACL
  (`D:P(A;;GA;;;SY)(A;;GA;;;BA)`) **before** writing `Environment`, so Builtin Users can no
  longer read it, but any administrator can; protect/audit admin access to the key, review
  the DACL after install, and remove the service (`volundex service uninstall`) when it is no
  longer needed. The ProgramData fallback token file, if ever written, is created with the
  protected full-control SYSTEM + Administrators DACL `D:P(A;;FA;;;SY)(A;;FA;;;BA)`; an
  existing token file from an older build has the same DACL enforced with `SetFileSecurityW`
  before any token byte is rewritten; when `service run` reuses a valid token from an existing
  file it re-applies that DACL with `service_secure_token_file()` right after reading it, and if
  that fails it mints a fresh token and rewrites the file (enforcing the DACL, or clearing the
  token and taking the fresh-token path); and `volundex service uninstall` deletes the token file
  after removing the service. The elevated install/ACL and fallback-file success paths are
  **UNVERIFIED**.
- Never use `--no-token` except on a single-user, fully trusted host; it allows any local
  process to call the API.

**Revoke / rotate (per run).** There is no in-process rotate endpoint and no persisted token:

1. Revoke: `Stop-Process -Name volundex -Force` (or `taskkill /IM volundex.exe /F`); confirm no
   `volundex.exe` remains (`Get-Process volundex`).
2. Rotate (if you supplied `--token`): restart `serve` without `--token` (auto-generated) or
   with a new value. If you did not, restart `serve`; a new token is minted.
3. Re-open the UI only through the new launcher URL.

## 3. Where logs go

The product has a **leveled diagnostic stream on stderr** (`log-level` now has a consumer)
and a persistent **API audit log**. Defaults stay quiet: the level defaults to `warn`, so
normal scans/requests add no diagnostic lines, and `serve` stays loopback-only.

**Monitoring is unaffected by the round-4 follow-up hardening**: rejecting an unknown API
`engine` or a non-plain snapshot path component with 400 (including a trailing separator,
reserved device names after superscript/space stem normalisation such as `COM¹.volundex` and
`NUL .volundex`, `CONIN$`/`CONOUT$`/`CLOCK$` and a missing parent subdirectory), the service
key/token-file DACL ordering (including re-securing an existing token file before rewrite and
on service-start reuse, with a fresh token minted if re-securing fails) and token-file removal
on service uninstall, and the exit-code classes change no log destination, audit action, Event ID,
history column or rotation rule described below. **The sweep 5 input-hardening fixes likewise
change only status codes/refusals, not the audit trail**: `POST /api/v1/scans` type-checks
`excludes`/`only_ext` (arrays of strings), `exclude_query`/`engine`/`only_newer`/`only_owner`/
`snapshot` (strings; `snapshot` checked before use), `threads` (number) and `follow_reparse`/
`include_meta`/`dedupe_hardlinks`/`only_archive_bit` (booleans; `engine` closed
set) and answers 400 on a wrong type; `DELETE /api/v1/scans/{id}` answers 404 `no such scan`
for an unknown id and drops a running scan from the registry on cancel; embedded NUL in
path-like values is 400; snapshot names with control/Windows-illegal characters or over 222
UTF-8 bytes are 400 with no resolved directory in the body; node ids must be base-10
integers in `0..4294967295`; non-numeric query numbers use each route's default; `/ages?bounds=`
falls back to default buckets on an empty token and 400s above 50 cuts; cookie auth matches
the exact name `volundex_token_<port>` or the legacy `volundex_token`. CLI option validation (`--min-size`/`--min_size`,
numeric/enum flags, plus a missing option value or an integer beyond 32-bit range refused
with exit 2 before dispatch: `--<flag> needs a value`, `--keep needs a value (newest, oldest
or none)`, `--<flag> is out of range (got "...")`), `shares --json` banner suppression and the `VOLUNDEX_NO_HISTORY` message
suppression are client-side and add no log destination or audit action.

### 3.1 `log-level` (stderr diagnostics)

Levels, lowest to highest (a line prints when its level is at or below the configured one):

| Level | What the diagnostic stream carries |
|---|---|
| `quiet` | Nothing on the diagnostic stream. Fatal user-facing `error:` lines still print on stderr (not swallowed). |
| `error` | Operational errors (e.g. serve bind refusal/failure as a structured line) |
| `warn` (default) | Above + warnings (audit log unavailable, history write failure) |
| `info` | Above + `scan: starting/done ...`, `serve: listening on ...`, one line per audited API action (`scan.start ... -> 201`) |
| `debug` | Above + resolved log-level/eventlog settings, every API request and status, failed-request detail |

Line format is `YYYY-MM-DDTHH:MM:SSZ [level] message` on **stderr**. Sources, highest
precedence first: `--log-level LEVEL` on `scan`/`serve` > settings file `"log-level"` >
default `warn`. `"log-level": ""` also means `warn`. Accepted spellings: `quiet`, `error`,
`warn`/`warning`, `info`, `debug` (case-insensitive). An unknown value exits 2 and names the
allowed levels. `log-level` does not redirect stdout and does not suppress the `error:`
lines the CLI prints for the user; it controls the supplemental diagnostic stream.

### 3.2 API audit log

`%LOCALAPPDATA%\Volundex\audit.log` (same directory as `history.tsv`; under a System-context
scan this resolves through that account's `LOCALAPPDATA`). One JSON line per event:

```json
{"ts":"2026-12-14T20:35:32Z","action":"scan.start","method":"POST","path":"/api/v1/scans","status":201,"remote":"127.0.0.1:50537","bytes":80,"token":"redacted"}
```

| Field | Meaning |
|---|---|
| `ts` | UTC ISO-8601 (`...Z`) |
| `action` | `scan.start`, `snapshot.write`, `scan.delete`, `auth.failure` (401/403), `request.rejected` (415/421), `bind.listen`, `bind.refused`, `bind.failed`, `settings.change` |
| `method` / `path` | HTTP method and request path (**query string stripped**) or `SERVE`/CLI context |
| `status` | HTTP status for API events; process exit code for bind refusals (`2`/`1`), `0` for listen/settings success |
| `remote` | Peer `ip:port` for HTTP, `local` for CLI, `-` for process events |
| `bytes` | Response body bytes (0 for non-HTTP events) |
| `token` | Literal `"redacted"`; the token value is never written |
| `detail` | Optional bounded detail (bind reason, settings action) |

**What is audited:** `POST /api/v1/scans`, `POST /api/v1/scans/{id}/snapshot`,
`DELETE /api/v1/scans/{id}`, every 401/403 (and 415/421 gate rejection), `serve`
startup/bind refusal/failure/listen, and CLI `settings import --apply` / `settings reset`
(the HTTP API has **no settings-mutation endpoint**; CLI settings writes are
`settings.change`, method `CLI`). Bodies and headers are never logged; the token is
redacted from every field and the final line. `VOLUNDEX_AUDIT_LOG` overrides the path (tests
and redirection); `VOLUNDEX_AUDIT_MAX_BYTES` can lower the rotation cap for tests.

**Rotation:** 8 MiB per file. On the next write at the cap, `audit.log` -> `audit.log.1`
-> `audit.log.2`; the oldest generation is deleted, so at most three files exist
(~24 MiB total). **Failure behaviour:** if the audit log cannot be opened/written, the
request still completes; the first failure is logged once on stderr
(`audit log unavailable: ...`) and later failures are silent.

**Event log mirror:** when `eventlog: true` (settings, policy, or `--eventlog` where policy
does not set it), each audit event emitted by `serve` (and the bind events at startup) also
writes a Windows Application event, source `Volundex`, **Event ID 1002** (Warning for
auth/request rejections, Error for bind refusals/failures, Information otherwise). CLI
`settings.change` lines are written to `audit.log` only.

| Signal | Where | When written |
|---|---|---|
| Console stdout/stderr | Terminal / redirected by the launcher | Every CLI/serve run; user output and optional `log-level` diagnostics |
| API audit log | `%LOCALAPPDATA%\Volundex\audit.log` (+ `.1`, `.2`) | Every audited API action, auth failure, bind event, CLI settings change; rotation at 8 MiB |
| Windows Event Log | Application log, source **`Volundex`**, Event ID **1001**, type Error | Only when `eventlog` is true **and** a CLI scan fails. Needs the source registered (below). |
| Windows Event Log | Application log, source **`Volundex`**, Event ID **1002**, type Error/Warning/Information | When `eventlog` is true: audit events (mutating API actions, 401/403/415/421, bind listen/refused/failed) and non-audited failed serve requests (status >= 400 for a parsed request) |
| Scan history | `%LOCALAPPDATA%\Volundex\history.tsv` (System context: `C:\Windows\System32\config\systemprofile\AppData\Local\Volundex\history.tsv`) | After each completed CLI **or API** scan unless `--no-history` on the command (`serve --no-history` covers API scans) or `VOLUNDEX_NO_HISTORY=1/true/yes/on`. Columns: `root, unix_time, size, allocated, files, folders`; cap 5,000 lines. |
| Settings | `%LOCALAPPDATA%\Volundex\settings.json` | Only `volundex settings import --apply` (or `settings export --out`). |
| Snapshots | `%LOCALAPPDATA%\Volundex\snapshots\*.volundex` (or the CLI `--out` path) | On snapshot/API snapshot request. v6 since 2026-12-21, v5 before; v4 also reads. |
| Scheduled task XML | `%LOCALAPPDATA%\Volundex\scheduled-task.xml` | `volundex schedule` (per-user, InteractiveToken, LeastPrivilege). |
| Exports | The exact path named by the user (`--out`) or by configured `export.out` | On export/scan with export configured. |
| Doctor probe | `%LOCALAPPDATA%\Volundex\.volundex-write-probe` | Created and deleted immediately by `volundex doctor` writability check. |

**Event source registration (manual, elevated):**

```
volundex.exe --register-source
```

Creates `HKLM\SYSTEM\CurrentControlSet\Services\EventLog\Application\Volundex` with
`EventMessageFile=<full path to volundex.exe>` and `TypesSupported=7`. Unelevated attempt is
refused with `Win32 5`. The installers do **not** register or remove it; after an uninstall,
remove it by hand if it was registered:

```
reg delete "HKLM\SYSTEM\CurrentControlSet\Services\EventLog\Application\Volundex" /f
```

Query the last three entries:

```
wevtutil qe Application /q:"*[System[Provider[@Name='Volundex']]]" /c:3 /rd:true /f:text
```

Live entries are measured elevated ([RELEASE-RUN.md](RELEASE-RUN.md) §7). Register the source once with `volundex --register-source`
(elevated; neither installer does it): Event Viewer then shows the text from the message table in
`volundex.exe`. There is no unregister command; delete the registry key to undo it.

## 4. What the process writes on disk

| Path | Created by | Removed by uninstall? |
|---|---|---|
| `%ProgramFiles%\Volundex\` (`volundex.exe`, `LICENSE`, `NOTICE`, `README.md`; NSIS also `uninstall.exe`) | Installer | Yes |
| `HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\{7F37B45B-BE11-58D8-BC78-A21C1AE2E6F3}` | MSI and NSIS (same key) | Yes |
| `HKLM\SOFTWARE\TheVolundexAuthors\Volundex` (NSIS `InstallDir`/`Version`; MSI `PathEntry`/`StartMenu` markers) | Installer | NSIS yes; MSI markers removed with components |
| `HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\Volundex` | **Script route only** (`Install-Volundex.ps1`), not the MSI/NSIS | Script uninstaller |
| All-users Start Menu `Volundex` folder | Installer | Yes |
| Machine `PATH` entry (`HKLM\...\Session Manager\Environment\Path`) | Opt-in only (`ADDLOCAL=PathFeature` / `/ADD_PATH`) | Yes (MSI `=-`; NSIS helper) |
| `%LOCALAPPDATA%\Volundex\snapshots`, `audit.log`, `audit.log.1`, `audit.log.2`, `history.tsv`, `settings.json`, `scheduled-task.xml`, `shares.json`, `search-templates.json`, `tasks\*.json` | Product, per user | **No** (NSIS uninstaller offers opt-in snapshot deletion; MSI keeps all; `history.tsv` and `audit.log*` always remain) |
| `HKLM\SYSTEM\CurrentControlSet\Services\Volundex` (service key + `Environment` with token/port) | `volundex service install` only (elevated); key created with restrictive `SECURITY_ATTRIBUTES`; `RegSetKeySecurity` verified before `Environment` is written, failure deletes the service (verified elevated, [RELEASE-RUN.md](RELEASE-RUN.md) §7) | **No** — `volundex service uninstall` deletes the service, not the data directory |
| `%ProgramData%\Volundex\service-token.txt` (fallback token) | `volundex service run` only when the service `Environment` token is absent/invalid; created via `CreateFileW` with protected `D:P(A;;FA;;;SY)(A;;FA;;;BA)`, and an existing file gets that DACL enforced with `SetFileSecurityW` before any token byte is rewritten (elevated/LocalSystem path **UNVERIFIED**) | **Yes** — `volundex service uninstall` deletes it after `DeleteService` succeeds |
| `HKLM\SYSTEM\CurrentControlSet\Services\EventLog\Application\Volundex` | `--register-source` only | **No** |
| `HKCU\Software\Classes\Directory\shell\Volundex*` (context menu) | Opt-in `--register-context-menu` | Only `--unregister-context-menu` / uninstaller? verify; treat as manual |
| `HKLM\SOFTWARE\Policies\Volundex` / `%ProgramFiles%\Volundex\policy.json` | Admin (policy) | No (admin-managed) |

No service, driver, shell extension, Run key or scheduled task is created by either installer.
`volundex service install` creates the Windows service `Volundex` only when an administrator runs it explicitly; `volundex schedule` creates a per-user task only when a user runs it (default name
`Volundex nightly scan`). Snapshots and exports are **plaintext** and contain every path; exclude
the snapshot directory from cloud sync/folder redirection and apply ACLs/BitLocker. Saved share
entries, search templates and task plans are also plaintext local JSON files.

## 5. Machine policy (current source; rebuild required)

Policy is a machine floor read at start from `HKLM\SOFTWARE\Policies\Volundex` (REG_SZ or
REG_DWORD values; registry wins on the same key) and `%ProgramFiles%\Volundex\policy.json`
(admin-writable). Unknown keys, wrong types or malformed JSON are a **hard error** (exit 2).
Precedence: policy > CLI/user settings > defaults; a conflicting CLI/`--settings` value is
refused. Keys: `engine`, `threads`, `priority`, `exclude`, `only-ext`, `only-newer`,
`only-owner`, `only-archive-bit`, `max-depth`, `eventlog`, `schedule-minutes`, `allow-bind`.
`allow-bind` defaults to false (loopback only).

Example JSON (`%ProgramFiles%\Volundex\policy.json`):

```json
{
  "version": 1,
  "eventlog": true,
  "threads": 4,
  "max-depth": 64,
  "allow-bind": false,
  "exclude": ["*\\node_modules\\*", "*\\Windows\\WinSxS\\*"]
}
```

Equivalent registry values: `reg add "HKLM\SOFTWARE\Policies\Volundex" /v eventlog /t REG_DWORD /d 1 /f`,
`... /v allow-bind /t REG_DWORD /d 0 /f`, `... /v threads /t REG_DWORD /d 4 /f`.

**State:** the policy engine is in the current source build and the 2026-12-22 `dist/` payload
(`volundex settings show --json` reports per-key `source`; 22 `policy/*` checks on both
`build-cli/volundex.exe` and `build2/volundex.exe`; the previous 2026-12-14 21:15 payload had 15);
the audit log, `--log-level` consumer, VSS create, service host and all newer closures ship in
both. `docs\POLICY.md`
is the contract; `docs\ENTERPRISE-DEPLOYMENT.md` §4 and `deployment\intune\policy.example.json` now
match it. `--restricted-mode` / `VOLUNDEX_RESTRICTED=1` is a separate CLI/env surface (not a policy
key) that refuses admin edits for non-admins. Verify on the rebuilt binary: `volundex settings show --json` shows `source: "policy"`, and
`volundex serve --bind 0.0.0.0` exits 2 naming `allow-bind`.

## 6. Incident containment

Ordered, least destructive first:

1. **Stop the listener/scan:** `Stop-Process -Name volundex -Force` (or `taskkill /IM volundex.exe /F`).
   This revokes the token and stops any API activity; it does not remove files.
2. **Remove scheduled scans** (if `volundex schedule` was used): `schtasks /query /fo LIST /tn "Volundex nightly scan"`,
   then `schtasks /delete /f /tn "Volundex nightly scan"` or `volundex schedule --remove`.
   Check for other names (`Get-ScheduledTask | Where-Object TaskName -like '*Volundex*'`).
2b. **Remove the Windows service** if `volundex service install` was used: `sc stop Volundex`,
   `volundex service uninstall` (elevated), and check
   `HKLM\SYSTEM\CurrentControlSet\Services\Volundex` is gone (its Environment value held the token)
   and `%ProgramData%\Volundex\service-token.txt` was deleted; remove a leftover file by hand
   (elevated path UNVERIFIED).
3. **Remove the Event Log source key** if registered (above). It is not removed by uninstall.
4. **Remove the context menu** if registered: `volundex --unregister-context-menu` (add `--machine`
   for the HKLM form).
5. **Uninstall** the package: `msiexec /x "{7F37B45B-BE11-58D8-BC78-A21C1AE2E6F3}" /qn /norestart`
   (or `"C:\Program Files\Volundex\uninstall.exe" /S` for NSIS).
6. **Purge user data** if the incident requires it: delete `%LOCALAPPDATA%\Volundex` for each
   user **and** `C:\Windows\System32\config\systemprofile\AppData\Local\Volundex` (System-context
   scans). Deletion is ordinary file deletion — recoverable until overwritten; no secure erase.
7. **Verify:** no `volundex.exe` process, no ARP row, no `Program Files\Volundex`, no listener
   (`Get-NetTCPConnection -State Listen | Where-Object OwningProcess ...`), no task, no data dir.

> The 2026-12-21 installers are unsigned; after containment, preserve the hashes of any suspect
> `volundex.exe`/MSI/setup and compare them to the published SHA-256 before trusting them.

## 7. What to monitor

| Signal | Why | How |
|---|---|---|
| `volundex.exe serve` process and its command line | Spot `--bind` other than loopback, `--no-token`, or `--token` in argv | EDR process telemetry / Sysmon Event 1 |
| Listening socket on a non-loopback address | Routable exposure would put a disk inventory on the network | `Get-NetTCPConnection -State Listen` filtered to `volundex` PID; alert on `LocalAddress` not `127.0.0.1` |
| Elevated `volundex.exe scan --engine mft` | Raw volume access; expected only where approved | EDR/Sysmon elevation + command line; correlate with change tickets |
| `volundex.exe shares --remote …` and CLI UNC-target scans | Outbound-capable product paths | Process command line; network/SMB telemetry |
| `volundex service install` / `service run` or the service `Volundex` | SCM service hosting (LocalSystem by default) | Service inventory; `Get-Service Volundex`; `HKLM\SYSTEM\CurrentControlSet\Services\Volundex` + its `Environment` value (token) |
| `volundex scan --vss-create` | Creates/deletes shadow copies; elevated | EDR/Sysmon elevation + command line; VSS admin events |
| `%LOCALAPPDATA%\Volundex\shares.json`, `search-templates.json`, `tasks\*.json` | User-curated share list, saved searches and task plans (plaintext) | FIM; review for unexpected shares/tasks/templates |
| `%LOCALAPPDATA%\Volundex\audit.log` (+ `.1`, `.2`) | Who started scans, wrote snapshots, deleted scans, failed auth, bound/refused serve, changed settings; UTC ISO-8601 JSON lines | FIM + SIEM file forwarder; alert on `"action":"auth.failure"`, `bind.refused`, `bind.failed`, unexpected `snapshot.write`/`scan.delete`; watch rotation (8 MiB x 3 files) and unexpected deletion |
| Event Log Application, source `Volundex`, ID 1001 | Failed CLI scans when `eventlog` is enabled | `wevtutil`/SIEM subscription |
| Event Log Application, source `Volundex`, ID 1002 | Audit events from `serve` (API mutations, 401/403/415/421, bind listen/refused/failed) and non-audited failed serve requests (status >= 400) when `eventlog` is enabled | `wevtutil qe Application /q:"*[System[Provider[@Name='Volundex'] and (EventID=1001 or EventID=1002)]]" /rd:true /f:text`; SIEM subscription |
| stderr diagnostics at `--log-level info` or `debug` | Operator-side trace of scan start/done, serve listen, audited API actions, every request in debug | Launcher/console capture (do not persist the banner URL; it contains the token) |
| `history.tsv` growth / new root paths | Shows what a user scanned and when (now CLI **and** API scans) | File integrity monitoring + content review (it is plaintext TSV) |
| New files in `%LOCALAPPDATA%\Volundex\snapshots` or export destinations | Snapshots/exports are plaintext inventories | FIM; DLP/egress rules on `.volundex` and report files |
| New scheduled tasks matching `*Volundex*` | Persistence via `volundex schedule` | Task Scheduler inventory |
| Changes to `%ProgramFiles%\Volundex` or `HKLM\...\Uninstall\{7F37B45B-…}` outside a deployment window | Tampering or unexpected install | FIM / Intune app inventory diff |
| Unsigned `volundex.exe` on an endpoint | Integrity not established by signature | Hash allowlist (SHA-256 `d07a07d5…` for the 2026-12-22 build/packages; previous 2026-12-14 payload was `92776cfc…` and previous 2026-12-15 working tree `2082c080…`; re-pin after any rebuild) |
| WDAC/AppLocker/Defender events | Blocked or quarantined Volundex | Windows event forwarding; unsigned binary may be blocked by publisher rules |

**Residual gaps to accept or compensate:**

- `audit.log` is a plain local file in the user's profile; it is not append-only or
  tamper-evident. Anyone with the user's rights (or SYSTEM) can edit or delete it, and
  rotation drops the oldest generation by design. Forward it off-host promptly and/or apply
  NTFS ACLs/WORM storage; do not treat local presence as proof of no tampering.
- There is no remote syslog/HTTP shipping and no built-in audit viewer/verifier; forwarding
  is the operator's job.
- An audit-write failure is reported once on stderr and then silent; the request still
  succeeds, so the audit trail can have a gap while the product keeps working. Monitor
  stderr/Event Log 1002 absence and the audit file's mtime/size.
- Event Log 1001/1002 require `eventlog: true` and a registered source to show readable
  descriptions. The source registration is manual (`volundex --register-source`, elevated);
  without it Windows still stores the entry but Event Viewer shows a placeholder.
- Failed-request Event Log 1002 covers parsed HTTP requests (status >= 400). A `503` emitted
  by the connection-cap accept loop before a request is parsed is not observed; audit
  events that never reached the observer (socket closed mid-headers) are likewise absent.
- Loopback traffic is usually invisible to network monitoring, and the token is still
  printed to stdout/URL by design (console capture can expose it; do not persist it).
- The HTTP API has no settings-mutation endpoint; `settings.change` audit lines cover the
  CLI `settings import --apply` / `settings reset` path only.
- Audit lines record action metadata, not request bodies or scanned root paths; use
  `history.tsv` and EDR/file telemetry for scan targets.

Compensate with EDR process/socket telemetry, file integrity monitoring and off-host log
forwarding; the product's own audit trail is local and best-effort by design.

## 8. Hardening checklist

- Run `serve` as a standard user, default loopback bind, automatic token; never `--no-token`.
- If `serve` must run elevated for MFT-through-API, treat that host as higher risk and restrict
  who can reach the loopback port / read the token; otherwise keep it unelevated.
- Install per-machine (MSI or NSIS) to `%ProgramFiles%` as SYSTEM; leave PATH opt-in off unless
  required; verify the published SHA-256; sign and use a publisher rule when available.
- Set machine policy `allow-bind=false`, `eventlog=true`, `max-depth`, `threads` and `exclude`
  as appropriate; register the Event Log source once if the Event Log sink is wanted.
- Add `--no-history` to scheduled/automated scans; exclude `%LOCALAPPDATA%\Volundex` (and the
  SYSTEM profile data dir) from cloud sync/roaming; apply BitLocker/ACL to data directories.
- Allowlist Volundex by hash (or publisher once signed) in WDAC/AppLocker; test Defender/ASR
  behaviour on the unsigned package before fleet deployment.
- Verify the PE load config on the deployed binary (`llvm-readobj --coff-load-config .\volundex.exe`):
  `GuardFlags 0x10500`, `GuardCFFunctionCount: 1334`, non-null `GuardCFCheckFunction` and
  `GuardCFDispatchFunctionPointer`. The non-MSVC build compiles with `-mguard=cf
  -fstack-protector-strong` and links `-mguard=cf`.
- Never bind beyond loopback; if policy ever enables it, put it behind a trusted local path and
  accept that the token is plaintext HTTP.

## 9. Evidence

| Claim | Command | Observed |
|---|---|---|
| No telemetry / no auto egress | `llvm-objdump -p build2/volundex.exe \| grep 'DLL Name'`; `grep -rnE 'winhttp\|WinHttp\|InternetOpen\|URLDownloadToFile\|HttpSendRequest' src/` | imports listed; no hits |
| Only outbound-capable path | `grep -rn 'NetShareEnum' src/`; `normalise_cli_target` in `src/main.cpp` | `NetShareEnum` only in `src/shares.cpp`; CLI accepts plain UNC targets for `scan`/`snapshot`/`find`/`dupes`/`history`/`schedule`/`--paths-file`, API refuses |
| Doctor statement | `./build-cli/volundex.exe doctor` | `outbound none… no HTTP client (no wininet, winhttp, urlmon, dnsapi)`; `telemetry none, by construction` |
| Auth gate behaviour | `serve --port 8931 --token testtoken123` + curl matrix | `/healthz` 200; `/api/v1/meta` 401 / 200 (Bearer) / 401 (`?token=`); Origin evil 403; Host evil 421; cross-site 403; POST non-JSON 415 |
| Routable bind refusal | `./build-cli/volundex.exe serve --bind 0.0.0.0 --no-token --port 8999` | exit 2, `error: policy key 'allow-bind' denies binding to 0.0.0.0.` |
| Event source refusal | `./build-cli/volundex.exe --register-source` | exit 1, `… (Win32 5); an elevated shell is required …` |
| Event Log write on failure | `grep -rn 'eventlog_write(' src/*.cpp` | `main.cpp` (`1001`, scan failed), `audit.cpp` (`1002`, audit event), `api.cpp` (`1002`, failed serve request) |
| History path/columns/cap | `sed -n '1,30p' src/history.cpp`; `grep -n 'kMaxLines' src/history.cpp` | path, columns, cap 5000 |
| History CLI + API scans | `grep -rn 'history_append' src/*.cpp`; `volundex selftest` → `audit/api-history-row`, `audit/api-history-no-history` | `src/main.cpp` CLI, `src/api.cpp` `run_job()`; `serve --no-history` / `VOLUNDEX_NO_HISTORY` skip the API write |
| `log-level` is real | `grep -rn 'log_set_level' src/*.cpp`; `grep -rn 'log_level_from_string' src/*.cpp`; `scan --log-level info/debug/quiet`; `volundex selftest` → `loglevel/*` | stderr lines `YYYY-MM-DDTHH:MM:SSZ [info] scan: ...`; default (warn) emits 0 bytes; invalid exits 2; settings `"log-level"` consumed |
| API audit line format + token redaction | `volundex selftest` → `audit/line-*`, `audit/redact-*`, `audit/api-token-not-in-file`; loopback `serve --port 0 --token <hex>`, POST scan/snapshot, DELETE, unauthenticated GET, then inspect `%LOCALAPPDATA%\Volundex\audit.log` | JSON Lines with ts/action/method/path/status/remote/bytes/token=`redacted`; `grep -c <token> audit.log` = 0 |
| Audit actions (real server) | `volundex selftest` → `audit/api-scan-logged`, `audit/api-snapshot-logged`, `audit/api-delete-logged`, `audit/api-401-logged`; plus curl matrix described above | `scan.start` 201, `snapshot.write` 201, `scan.delete` 200, `auth.failure` 401/403, `bind.listen` 0, `bind.refused` 2 |
| Audit rotation cap | `volundex selftest` → `audit/rotate-*` (700-byte cap in scratch) | `audit.log`/`.1`/`.2` each 598 bytes, newest in `audit.log`, oldest dropped, no `.3` |
| Audit open failure non-fatal | `volundex selftest` → `audit/open-failure-reported` | `audit_append_to_file()` returns false with Win32 reason; request path does not throw/crash; `audit_append()` reports once on stderr |
| Event Log 1002 live | `serve --bind 0.0.0.0 --no-token --eventlog`; `wevtutil qe Application /q:"*[System[Provider[@Name='Volundex']]]" /c:2 /rd:true /f:text` | 1002 entries are measured elevated by `deployment\Elevated-Measure.ps1` ([RELEASE-RUN.md](RELEASE-RUN.md) §7) |
| Policy sources | `sed -n '105,200p' src/runsettings.h`; `grep -n 'HKLM.\\\\\\\\SOFTWARE.\\\\\\\\Policies' src/runsettings.cpp` | HKLM\SOFTWARE\Policies\Volundex + `%ProgramFiles%\Volundex\policy.json` |
| Token generation | `grep -n 'random_device\|volundex_token\|SameSite' src/main.cpp src/api.cpp` | 32 hex chars per process; HttpOnly; SameSite=Strict |
| Server bounds | `grep -n 'kMaxWorkers\|kMaxConns\|kHeaderDeadlineMs\|kRequestDeadlineMs' src/http.cpp` | 64, 128, 5000 ms, 30000 ms |
| PE load config / CFG table | `llvm-readobj --coff-load-config build-cli/volundex.exe` | `GuardFlags 0x10500`; `GuardCFFunctionCount: 1334`; non-null `GuardCFCheckFunction` and `GuardCFDispatchFunctionPointer`; non-MSVC build compiles `-mguard=cf -fstack-protector-strong` and links `-mguard=cf` |
| Conflicting Content-Length | `volundex selftest` → `http/conflicting-content-length`; POST with two different `Content-Length` fields | 400 before the body is read; identical duplicates accepted (RFC 9112 section 6.3) |
| Service/driver/task in packages | `grep -rn 'ServiceInstall\|ServiceControl\|Driver\|schtasks' installer/Product.wxs installer/volundex.nsi` | no service/driver/task; only start-menu shortcuts |
| Event source not in installer | `grep -rn 'EventLog\|EventMessageFile\|register-source' installer/ deployment/` | no hits |

The `deployment\Release.ps1` run that built the current `dist/`, the status of elevated acceptance for those packages and the remaining open items are recorded in one place: [RELEASE-RUN.md](RELEASE-RUN.md) §0 (current) and §7 (history); transcript release-run.log.
Both elevated scripts (`Installer-Battery3.ps1`, `Elevated-Checks.ps1`) log a `PACKAGE-HEADER` block
(UTC time plus full SHA-256 and byte size) and a `PACKAGE sha256` line before `RESULT`, so a pass
count is always tied to package bytes.

**Still UNVERIFIED:** 1.0.1 upgrade; Intune tenant deployment; EDR/AppLocker/Defender behaviour with
the unsigned package.

| Claim | Command | Observed |
|---|---|---|
| VSS/service unelevated refusals | `./build-cli/volundex.exe scan src --vss-create`; `./build-cli/volundex.exe service install`; `./build-cli/volundex.exe service run`; `./build-cli/volundex.exe service status` | VSS create exit 2 (requires administrator privileges); service install exit 2; service run exit 2 (outside SCM); `service Volundex: not installed` |
| Follow-up 2 snapshot/token checks | `./build-cli/volundex.exe selftest \| grep -E 'snapshot/confined-(raw-trailing-separator\|parent-missing\|reserved-extended)\|service/(token-file-dacl-existing\|token-file-acl-order-static\|uninstall-token-file-static)'` | 6 checks PASS: trailing separator, missing parent dir, `CONIN$`/`CONOUT$`/`CLOCK$` refused; existing token-file DACL re-enforced; `SetFileSecurityW` before `WriteFile`; uninstall deletes the token file |
| Follow-up 3 snapshot/token checks | `./build-cli/volundex.exe selftest \| grep -E 'snapshot/confined-(reserved-normalized\|double-dot-accepted)\|service/(token-file-dacl-resecured-existing\|token-file-resecure-order-static)'` | 4 checks PASS: superscript/space reserved-name normalization (`COM¹.volundex`, `LPT².x`, `COM³`, `NUL .volundex` refused; `a..b.volundex` accepted); existing permissive token-file DACL re-secured by `service_secure_token_file()`; startup calls it after `service_token_from_file(tfile)`; standalone binary skips the static source checks (`1125 PASS / 0 FAIL` at that point; current suite 1428) |
| New local state / restricted mode | `./build-cli/volundex.exe shares --saved`; `./build-cli/volundex.exe find . --list-templates`; `VOLUNDEX_RESTRICTED=1 ./build-cli/volundex.exe schedule --path src --restricted-mode` | reads empty `shares.json`/`search-templates.json`; restricted schedule refused exit 2 |
| Sweep 5 API/CLI validation (source) | `grep -n 'must be an array of strings\|node id must be\|bounds accepts at most\|no such scan\|volundex_token' src/api.cpp`; `grep -n 'must be an integer\|--keep must be one of\|unknown command\|the json export needs an output path' src/main.cpp` | refusal paths and selftest cases for S5-01..S5-16 present in source (`api/*`, `cli/*`); not re-run for this documentation edit — see `docs/SWEEP5-FINDINGS.md` and `CHANGELOG.md` |
