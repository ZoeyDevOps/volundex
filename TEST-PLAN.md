# Volundex — test plan (run this yourself before handing it to SecOps)

Everything here is performed on your own machine, against your own data. Steps marked
**[E]** need an elevated PowerShell if you want the MFT engine, VSS creation, the optional
service host or the per-machine installer; every other step runs as a normal user. Record
pass/fail and paste the evidence into the review ticket.

**Current artefacts (2026-12-22 release rebuild):** `build-cli/volundex.exe` = `build2/volundex.exe`
= 6,240,256 bytes, SHA-256 `d07a07d5…` (full
`d07a07d5a244a60cdd2d4a6f95198f5558eef22c51090e2a2265639b7d745c5d`);
`dist/volundex-1.0.0.msi` 3,104,768 B `8d7e7001…`; `dist/volundex-setup-1.0.0.exe`
2,237,868 B `da665740…`; `dist/volundex-1.0.0.sbom.json` 22,665 B `774fe3f5…`
(bytes written 2026-12-22).
The `deployment\Release.ps1` run that built the current `dist/`, the status of elevated acceptance for those packages and the remaining open items are recorded in one place: [RELEASE-RUN.md](docs/RELEASE-RUN.md) §0 (current) and §7 (history); transcript release-run.log. The previous 2026-12-15 working-tree build was 5,057,536 B with
SHA-256 `2082c080…`; the previous 2026-12-14 `dist/` packages carried the 4,027,904-byte /
845-check exe (SHA-256 `92776cfc…`) and are superseded.

## A. Integrity and cleanliness (the part SecOps asks about)

| # | Step | Expected |
|---|---|---|
| A1 | `Get-FileHash .\volundex.exe -Algorithm SHA256` | One hash, 64 hex chars: `d07a07d5a244a60cdd2d4a6f95198f5558eef22c51090e2a2265639b7d745c5d` for the 2026-12-22 build. Record it and compare with the release note |
| A2 | `.\volundex.exe doctor` | Prints build, size (6,240,256 bytes), elevation state, data dir, and the network-surface statement |
| A3 | `.\volundex.exe selftest` | `ALL TESTS PASSED` — **1428 PASS / 0 FAIL**, exit 0 (2026-12-22; same count on `build2/volundex.exe` and the dist payload): tree/JSON, snapshot v3-v6 provenance, NTFS parser bounds, query/filters, content/metadata search, policy/audit/log-level, export writers, web UI, VSS/service/restricted-mode checks |
| A4 | `dumpbin /imports .\volundex.exe \| findstr /i "wininet winhttp urlmon dnsapi"` | **No output** — there is no HTTP client in the binary |
| A5 | `.\volundex.exe --version` | `Volundex 1.0.0` |
| A6 | Confirm the installers created no services, tasks or drivers (the optional `volundex service install` / `volundex schedule` are separate explicit opt-ins) | `Get-Service *volundex*`, `Get-ScheduledTask *volundex*` both empty after install |
| A7 | `llvm-readobj --coff-load-config .\volundex.exe` (from the llvm-mingw toolchain) | `GuardFlags 0x10500`, `GuardCFFunctionCount` above 0, non-null `GuardCFCheckFunction` and `GuardCFDispatchFunctionPointer`; the non-MSVC build compiles with `-mguard=cf -fstack-protector-strong` and links `-mguard=cf` |

## B. Install / uninstall

| # | Step | Expected |
|---|---|---|
| B1 | Run `volundex-setup-1.0.0.exe` or the `.msi` | Both are **per-machine and require elevation** (UAC); there is no per-user package. The elevated `Installer-Battery3.ps1` exercises both silent paths (results: [docs/RELEASE-RUN.md](docs/RELEASE-RUN.md) §7) (`msiexec /i volundex-1.0.0.msi /qn /norestart`, `volundex-setup-1.0.0.exe /S`) |
| B2 | Apps & Features shows "Volundex 1.0.0", publisher "The Volundex Authors", ~6.5 MB installed (6,240,256-byte `volundex.exe`, the small `VolundexApp.exe` and the uninstaller) | Yes |
| B3 | Start Menu → Volundex | One window opens, no console window. Choose the light theme, close the window: `volundex.exe` is gone from Task Manager within 10 seconds. Start again: the theme is still light |
| B3a | Double-click `volundex.exe` in Explorer | The same window; a console appears for a moment at most |
| B3b | Two windows open, close one | The other keeps working |
| B4 | Uninstall, then check `%ProgramFiles%\Volundex` and the Apps list | Folder and entry gone; `%LOCALAPPDATA%\Volundex` data (snapshots, history, audit log) is kept; NSIS offers an opt-in snapshot delete |
| B5 | **[E]** `deployment\Install-Volundex.ps1` then `Uninstall-Volundex.ps1` | Program Files install appears and disappears cleanly; machine PATH entry added then removed |

## C. Functional accuracy (the part that decides whether it is useful)

| # | Step | Expected |
|---|---|---|
| C1 | Scan `C:\Windows\System32\drivers` | Finishes in under a second; file count matches `(Get-ChildItem -Recurse -File).Count` |
| C2 | Scan your user profile | Sizes match `Get-ChildItem -Recurse \| Measure-Object Length -Sum` |
| C3 | Sort by Size, expand a folder | Children load lazily; `% of parent` sums to ≈100% |
| C4 | Double-click a folder in the tree | Treemap re-roots to that folder; breadcrumb updates |
| C5 | Click the Extensions tab | Top extensions with sizes, sorted descending |
| C6 | Click the Age tab | Six buckets; totals match the scan size |
| C7 | Top Files tab | Largest files, click copies the path |
| C8 | Duplicates, min 1 MiB, Find | Groups with "wasted" bytes; total reclaimable shown |
| C9 | Export CSV from the scan | File downloads; row count = nodes + 1 header |
| C10 | Snapshot, then change a folder, scan again, snapshot again, Diff | Growth per folder with signed deltas |

## D. Scan engine

| # | Step | Expected |
|---|---|---|
| D1 | `.\volundex.exe bench <folder> --repeat 3` | Files/s printed three times plus a best-of |
| D2 | **[E]** `.\volundex.exe serve` from an elevated prompt, scan `C:\` with engine "MFT (admin)" | Engine reported as `mft`; typically several times faster than `walk`. Scripted, with totals compared against the walker: `deployment\Elevated-Measure.ps1`; results in `docs/RELEASE-RUN.md` §7 |
| D3 | `.\volundex.exe scan C:\ --engine mft` **without** elevation | Clean refusal: "MFT engine requires administrator privileges", exit code 1 — no crash |
| D4 | Scan a folder you cannot read (e.g. another user's profile) | Completes with a non-zero error count, does not hang |
| D5 | Scan a junction-heavy tree (e.g. `C:\Users`) | No infinite loop; reparse points are leaves unless `--follow-reparse` |

## E. Network containment

| # | Step | Expected |
|---|---|---|
| E1 | With the UI open: `Get-NetTCPConnection -OwningProcess (Get-Process volundex).Id` | One `LISTEN` on 127.0.0.1 only; **no `Established`** |
| E2 | `.\volundex.exe serve --bind 0.0.0.0 --port 8787` | Refused, exit 2 naming `allow-bind` (machine policy defaults to deny non-loopback binds). On loopback use the default `127.0.0.1` |
| E2b | `.\volundex.exe serve --bind 0.0.0.0 --no-token` | Refused, exit 2; `--no-token` is only allowed on loopback with a warning |
| E3 | On a trusted path only: with machine policy `HKLM\SOFTWARE\Policies\Volundex` value `allow-bind` = `REG_DWORD 1`, run `.\volundex.exe serve --bind 0.0.0.0 --port 8787` (or add `--token <secret>`) | Starts only when policy allows the non-loopback bind; a request without the token returns 401; HTTP is plaintext |
| E4 | Leave the app open for 10 minutes idle | No outbound connections, no new files outside `%LOCALAPPDATA%\Volundex` |
| E5 | Procmon filter `Process Name is volundex.exe`, `Operation is TCP Connect` | Zero remote connects |

## F. Footprint

| # | Step | Expected |
|---|---|---|
| F1 | Task Manager during a scan of a 2 M-file volume | One process; working set roughly 200–400 MB; drops on close |
| F2 | Disk usage of the install folder | ~5.6 MB (single 6,240,256-byte exe plus uninstaller/readme) |
| F3 | Boot time impact | None — nothing is registered to start |

## Sign-off template

```
Build hash:            <sha256, expected d07a07d5…>
doctor output:         <paste>
selftest:              <1428 PASS / 0 FAIL / ALL TESTS PASSED>
A4 import check:       <empty / list>
E1 sockets:            <paste>
C2 size match:         ours=<n> powershell=<n>
D2 MFT scan time:      <s> vs walk <s>
Verdict:               approve / approve with exceptions / reject
```
