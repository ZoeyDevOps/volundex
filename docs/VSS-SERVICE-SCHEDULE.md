# Shadow copies, the service and schedules

How the Windows features work that need more than an ordinary scan: shadow copies (VSS), the optional Windows service, scheduled exports and
the list of saved network shares. `volundex selftest` covers the helpers and the refusals without administrator rights;
`deployment\Elevated-Checks.ps1` (service) and `deployment\Elevated-Measure.ps1` (shadow copies) cover the rest. The results are in the
[test report](RELEASE-RUN.md).

## 1. VSS snapshot creation — `volundex scan PATH --vss-create [--vss-keep]`

- Uses `IVssBackupComponents` through the hand-laid COM vtable in `src/vss.cpp`:
  `InitializeForBackup`, `SetContext`, `SetBackupState` (copy), `StartSnapshotSet`,
  `AddToSnapshotSet`, `DoSnapshotSet` + `IVssAsync::Wait/QueryStatus`, `GetSnapshotProperties`.
- **No writers.** The contexts are `VSS_CTX_FILE_SHARE_BACKUP`, and `VSS_CTX_NAS_ROLLBACK` for
  `--vss-keep`. A size scan needs a consistent file system, not a restorable application, so
  `PrepareForBackup` and `BackupComplete` do not apply (VSS refuses them without writers). The view is
  crash-consistent; do not use it as a backup.
- **The VSS service may be idle.** It is demand-started, so `Stopped` is its normal state and Windows
  starts it for the call. Only a disabled or missing service is refused.
- **Paths.** The scan keeps the normal path (`C:\Data\...`), so exclusions, policy and comparisons with
  earlier scans work as usual. Every file is opened on the shadow device
  (`\\?\GLOBALROOT\Device\HarddiskVolumeShadowCopyN\...`) instead, also by what runs after the scan:
  hashes, duplicates, owner and detail columns. JSON reports name the snapshot in `source`.
- A target that is a junction, a mounted folder or a `subst` drive is resolved first, so that the volume
  it leads to is the one that is copied. History is not appended.
- **Lifetime.** Windows deletes an ordinary snapshot as soon as the VSS session that made it ends, so
  Volundex holds the session open until the whole command is done and then deletes the snapshot explicitly.
  If the process is killed, Windows cleans it up. If Windows deletes the snapshot early, for example because
  its storage is full, the command says so and exits 1: the result would be incomplete.
- **`--vss-keep`** makes a persistent snapshot and prints its id and the command that deletes it.
  `vssadmin delete shadows` cannot: it only handles its own snapshot type. From an elevated prompt:

  ```bat
  powershell "Get-CimInstance Win32_ShadowCopy | Where-Object ID -eq '{...}' | Remove-CimInstance"
  ```

- Creating a snapshot uses the volume's shadow storage. When that is nearly full, Windows may delete the
  oldest existing snapshots to make room.
- Refusals (exit 2, message names the cause): unelevated process
  (*"creating a VSS snapshot requires administrator privileges ..."*),
  `--vss-keep` without `--vss-create`, UNC/network targets, non-drive targets,
  multiple targets, `--engine mft`/`--engine vhd`, `--follow-reparse`, `--paths-file` or `--print-only`
  with `--vss-create`, and commands other than `scan`, `du`, `top`, `find`, `dupes`, `unique` and
  `snapshot`.

## 2. Windows service host — `volundex service install|uninstall|status|run`

- `volundex service install [--token FILE] [--port N]` opens the SCM with
  `SC_MANAGER_CREATE_SERVICE`, calls `CreateServiceW` for the service `Volundex`
  with the binary path `"<current exe>" service run`, and stores the API token
  and port in the service's `Environment` value
  (`HKLM\SYSTEM\CurrentControlSet\Services\Volundex\Environment`, `REG_MULTI_SZ`:
  `VOLUNDEX_SERVICE_TOKEN=...`, `VOLUNDEX_SERVICE_PORT=...`). Without `--token FILE`
  a random 32-hex token is generated and printed once. It does **not** start
  the service.
- `volundex service run` calls `StartServiceCtrlDispatcherW`. Outside the SCM
  that fails with `ERROR_FAILED_SERVICE_CONTROLLER_CONNECT` and the command
  exits 2 with a refusal naming the SCM entry point. Under the SCM,
  `ServiceMain` registers `RegisterServiceCtrlHandlerExW`, reports
  `SERVICE_RUNNING`, and calls the existing `serve` path with
  `--bind 127.0.0.1 --port <port> --token <token>`. The token is the
  `Environment` one whenever it is valid; `%ProgramData%\Volundex\service-token.txt` is only a
  fallback. `STOP`/`SHUTDOWN` controls report `SERVICE_STOP_PENDING`, signal the serve loop and
  return; the server gets 3 s to finish requests in flight, then `ServiceMain` reports
  `SERVICE_STOPPED` and the process exits.
- `volundex service uninstall` stops (best effort) and calls `DeleteService`;
  `volundex service status` queries the SCM read-only and prints
  `not installed` (exit 0) or the state and, when readable, the binary path.
- Credentials: the service runs as `LocalSystem` (the same default NSSM uses),
  so the existing README warning about SYSTEM + HTTP API applies. The listener
  is loopback only and requires the token; machine policy still applies.
- **Unverified without elevation:** the `CreateService`/`Environment` write
  success path, SCM start/stop control handling, service HTTP serving, and
  `DeleteService` success path. Verified unelevated: install and uninstall
  refuse with exit 2 and *"requires administrator privileges"*; `service
  status` prints `service Volundex: not installed`; `service run` refuses with
  exit 2; selftests `PASS service/binary-path`, `service/verb`,
  `service/token-valid`, `service/env-block`.

## 3. Scheduled export — `volundex schedule --export FORMAT --out FILE ...`

- `volundex schedule --path DIR --export csv --out C:\Reports\daily.csv
  [--every 60] [--name "..."] [--apply]` writes the task plan
  (`%LOCALAPPDATA%\Volundex\tasks\<slug>.json`) with `"exports":["csv"]`,
  `"out":"C:\Reports\daily.csv"` and optional `"every-minutes":60`. The
  generated action is still `run --plan <plan>`; `volundex run --plan` passes the
  exact `--out` path to the CSV/HTML/JSON/PDF/XLSX/XML/text writer and creates
  the parent directory. `--out` is refused together with `--export-dir`,
  `--keep`, zero or multiple formats (exit 2).
- `--every MINUTES` switches the Task Scheduler trigger from
  `CalendarTrigger` (daily/weekly) to a repeating `TimeTrigger` with
  `<Repetition><Interval>PT<N>M</Interval>`; range 1–10080.
- `--run-now [--name NAME]` executes the saved task's plan immediately in
  process (same code as `run --plan`), without registering or modifying a task.
  `--list`, `--remove`, `--enable`, `--disable`, `--run`, `--export-task` and
  `--import-task` were already present.
- Not implemented by design: the file-ops and scheduled search post-action tabs
  (move/delete/recycle/zip/execute). A schedule never deletes: that takes a person who
  looks at the preview, see [Deleting files](DELETE.md). Everything else in the scheduler tabs row (options, export, advanced,
  command line, schedule, all tasks) is covered by the existing flags plus the
  export destination and interval above.
- Selftests: `schedule/plan-out-roundtrip`, `schedule/plan-out-with-dir-refused`,
  `schedule/plan-out-two-formats-refused`, `schedule/plan-out-keep-refused`,
  `schedule/plan-every-bounds`, `schedule/task-xml-every`, `schedule/xml-daily`,
  `schedule/xml-weekly`.

## 4. UNC targets and the saved share list

- CLI targets now accept a plain UNC path `\\host\share[\path]` through
  `normalise_cli_target()` in `src/main.cpp`: forward slashes folded, trailing
  separators trimmed, `\\?\UNC\` folded to `\\`, existence and folder-ness
  checked. Device forms (`\\?\`, `\\.\`, `\??\`), wildcards, control
  characters and `..` components are refused (exit 2 / scan failure with the
  reason). This applies to `scan`, `snapshot`, `find`, `dupes`, `history`,
  `schedule --path` and `--paths-file`.
- Verified on a loopback admin share: `volundex scan
  \\127.0.0.1\C$\...\uncfx` completed with the walker, and `volundex snapshot
  \\127.0.0.1\C$\...\uncfx --out u.volundex` wrote a snapshot.
- **Deliberately still refused:** the HTTP API's target normaliser
  (`normalise_target` in `src/api.cpp`) refuses UNC targets because an
  unauthenticated HTTP verb must not make Windows authenticate to a remote host
  (NTLM hash leak). The CLI-side allowance does not change that. VSS snapshot
  creation remains local-volume only (`--vss-create` on UNC is refused).
- Saved share list: `volundex shares --saved` (or `--list`) prints
  `%LOCALAPPDATA%\Volundex\shares.json`; `volundex shares --add \\host\share
  [--name LABEL]` and `volundex shares --remove N|UNC` edit it. Adding/removing
  never touches the network (syntax validation only), duplicates are refused
  case-insensitively, malformed JSON is a refusal with a byte offset, and
  `--read-only` blocks edits (exit 2). `--json [FILE]` produces
  `{"path":...,"shares":[{"unc":...,"name":...}]}`.
- Selftests: `shares/saved-normalise`, `shares/saved-long-unc`,
  `shares/saved-refuse-local|shareless|device|wildcard|dotdot|control`,
  `shares/saved-add`, `shares/saved-add-case-dup`, `shares/saved-add-second`,
  `shares/saved-remove-index`, `shares/saved-remove-by-unc`,
  `shares/saved-remove-missing`, `shares/saved-json-save`,
  `shares/saved-json-roundtrip`, `shares/saved-json-malformed`,
  `shares/saved-missing-is-empty`.
