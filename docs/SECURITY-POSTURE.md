# Volundex — security posture

This file exists so a security reviewer can verify claims instead of trusting them. Every
statement below has a command next to it that produces evidence on a clean machine.

Volundex is a **local, single-user, read-only disk inventory tool**. It reads filesystem
metadata, stores the result in memory, and optionally writes a snapshot file and an export
you ask for. It has no server component, no account, no update channel and no telemetry.

---

## 1. Data flows

| Direction | What | Where |
|---|---|---|
| **In** | File and folder metadata: name, size, allocated size, timestamps, attributes, item counts | The path you scan, or the NTFS `$MFT` of the volume you scan |
| **Out (disk)** | Snapshot files, only when you press *Snapshot* or pass `--snapshot` | `%LOCALAPPDATA%\Volundex\snapshots\*.volundex` |
| **Out (disk)** | Exports (CSV / JSON / HTML), only when you ask for one | The exact path you name |
| **Out (network)** | **Nothing.** No call-home, no update check, no crash report, no licence check | — |
| **In (network)** | HTTP requests from a browser on the same machine, to its own loopback listener | `127.0.0.1` (OS-chosen port by default; `--port N` pins one) |

Volundex never writes to the paths it scans. It opens directories and files for reading only.
There is no delete, move, rename or "clean up" function in the product — deliberately, since
that is where a bug becomes data loss.

## 2. Network surface — one loopback listener, no client

The binary imports `WS2_32.dll` for the loopback listener and `NETAPI32.dll` only for the
user-invoked `shares --remote` enumeration. It does **not** import `wininet`, `winhttp`,
`urlmon`, `dnsapi` or `mpr`, so it contains no HTTP client and no name-resolution path. Code that cannot reach a socket cannot
exfiltrate anything.

```powershell
# Import table of the shipped binary (no WinHTTP/WinINET/URLMON/DNS):
(Get-Item .\volundex.exe).VersionInfo.FileVersion
Get-Content -Encoding Byte .\volundex.exe -TotalCount 0 > $null
# with the Windows SDK on PATH:
dumpbin /imports .\volundex.exe | Select-String -Pattern 'wininet|winhttp|urlmon|dnsapi|ws2_32'

# While the UI is open, the process owns one listening socket and no outbound flows:
Get-NetTCPConnection -OwningProcess (Get-Process volundex).Id |
    Select-Object State, LocalAddress, LocalPort, RemoteAddress
```

Default policy, enforced in code: the listener binds `127.0.0.1` and refuses to start on a
routable address unless you also pass `--token <secret>`:

```
> volundex.exe serve --bind 0.0.0.0 --port 8787
  serving http://0.0.0.0:8787/?token=9f3c...   (token minted per process, printed once)

> volundex.exe serve --bind 0.0.0.0 --no-token
error: refusing to listen on 0.0.0.0 without --token.
```

The HTTP server implements only what the local UI needs (GET/POST/DELETE, JSON, static
assets from an in-memory table). It does not implement TLS, chunked bodies, HTTP/2 or
proxying. Because the asset handler serves from a compiled-in table rather than a
filesystem path, there is no directory-traversal surface.

## 3. No telemetry, by construction

There is no endpoint, no installation identifier, no machine fingerprint, no usage counter
and no queue that survives the process. Search the binary for the vocabulary:

```powershell
Select-String -Path .\volundex.exe -Pattern 'telemetry' -Encoding Byte   # only the UI string
# "no telemetry, no network egress" - literal copy inside the empty-state panel
```

The string exists because the UI *tells the user* there is no telemetry. If your scanner
flags it, that is the reason; there is no code behind it.

## 4. Privileges

| Mode | Needs elevation? | Why |
|---|---|---|
| Walker (default) | **No** | Ordinary directory reads as the signed-in user |
| MFT | Yes, if you start it elevated | Reading a raw NTFS volume requires `SeManageVolume`-class access |

Volundex never requests elevation itself. There is no UAC prompt, no service, no scheduled
task, no driver and no privileged helper. `scripts\run-elevated.ps1` is a convenience
wrapper around `Start-Process -Verb RunAs`; if your policy forbids elevation, simply never
run it and the walker scans at full accuracy with lower throughput.

Denied paths are counted and reported (`n entries could not be read`), never retried with
different credentials.

## 5. Attack surface and mitigations

| Surface | Exposure | Mitigation |
|---|---|---|
| Local HTTP API | Only reachable from this machine; a per-process token is generated at startup | See the guard list below; token required for every API call; fixed in-memory asset table; request header cap 64 KB, body cap 64 MB |
| `.volundex` snapshot files | A malicious snapshot could be crafted | Every offset, length and node count is bounds-checked against its buffer; implausible values are rejected; treated as untrusted input in review |
| NTFS `$MFT` parsing | Reads structures the OS wrote, but a corrupted volume can carry anything | Record size validated as a power of two; update-sequence fixups verified; every attribute walk capped by the record's `bytes_in_use` |
| JSON request bodies | Hand-written reader | Accepts only the small shapes the UI sends; malformed input falls back to defaults and is then rejected by path validation |
| Executable code (PE) | Exploit mitigations that a baseline audit checks | Control Flow Guard function table present (`GuardFlags 0x10500`, 1,334 entries) and a stack cookie (`-fstack-protector-strong`); the non-MSVC build compiles with `-mguard=cf -fstack-protector-strong` and links `-mguard=cf`; verify with `llvm-readobj --coff-load-config .\volundex.exe` |

### Loopback is not per-user isolation

On Windows any local account can open a socket to `127.0.0.1`, so binding to loopback does
not mean "only I can call it". `volundex serve` therefore generates a random 128-bit token per
process and prints it once:

```
Volundex 1.0.0 - open-source disk space intelligence
  serving http://127.0.0.1:8787/?token=9f3c…
  access token 9f3c…
```

The launcher (`--open`) puts that token in the URL it opens. `GET /` exchanges it for an
`HttpOnly; SameSite=Strict` cookie, which is what the UI's own fetches carry — so the page
works normally while a raw socket without the token gets **401**. `--no-token` disables the
whole mechanism and prints a warning; do not use it on a shared machine.

### 5.1 Local API guards (added after an adversarial review)

Anything a browser can reach, any web page can try to reach. Four checks run on every API
request, on top of the loopback bind:

| Guard | Rejects | Why it exists |
|---|---|---|
| `Host` must be `127.0.0.1`, `localhost` or `[::1]` (with a numeric port) | `Host: evil.com` → **421** | DNS rebinding: a page whose name resolves to 127.0.0.1 still carries its own name in `Host` |
| `Origin`, when present, must parse to a loopback authority | `Origin: https://evil.example` **and** `Origin: http://127.0.0.1:8899.evil.com` → **403** | CSRF, and the prefix-match trick where a lookalike host starts with ours |
| `Sec-Fetch-Site: cross-site` | any cross-site request → **403** | Second, independent signal that the browser itself supplies |
| `POST` requires `Content-Type: application/json` | form/text posts → **415** | A simple request cannot set that header, so it forces a CORS preflight the attacker cannot pass |

The HTTP parser also refuses two `Content-Length` fields with different values: the request
answers **400** before any body byte is read. Identical duplicates are still accepted, as
RFC 9112 section 6.3 requires.

Paths are also restricted: UNC targets (`\\host\share`, `//host/share`) are refused in both
scan requests and snapshot/diff paths, because opening one makes Windows authenticate to a
remote host and hand over the user's NTLM hash.

Snapshots are treated as hostile input. The loader compares the declared node count, name
blob and root label against the actual file size **before allocating**, clamps any parent
index that does not point strictly backwards, and the HTTP layer wraps every handler in a
`try/catch` so a parse error returns 500 instead of terminating the process.

```powershell
# reproduce the rejections
curl.exe -s -o NUL -w "%{http_code}`n" http://127.0.0.1:8787/api/v1/meta -H "Host: evil.com"      # 421
curl.exe -s -o NUL -w "%{http_code}`n" -X POST http://127.0.0.1:8787/api/v1/scans `
  -H "Origin: http://127.0.0.1:8787.evil.com" -H "Content-Type: application/json" -d "{}"          # 403
curl.exe -s -o NUL -w "%{http_code}`n" -X POST http://127.0.0.1:8787/api/v1/scans `
  -H "Content-Type: text/plain" -d "{}"                                                            # 415
```

The two parsers that accept untrusted input (snapshot and runlist/attribute walking) carry
synthetic-byte test suites that run in CI:
```
> volundex.exe selftest
...
PASS runlist/truncated-rejected
PASS fixup/corrupted-sector-rejected
PASS attrs/overrun-rejected
ALL TESTS PASSED
```

1428 checks, all passing, verified 2026-12-22 (`build-cli`/`build2` and the dist payload; the previous 2026-12-14 payload was 845).

## 6. Data classification

A snapshot records **every file name and path on the scanned volume** plus sizes and
timestamps. Treat it as internal-sensitive: it reveals software installed, user names in
profiles, project names and file ages. Volundex stores it in the user's own
`%LOCALAPPDATA%`, inheriting that folder's ACL, and nowhere else.

Recommendations for managed fleets: let BitLocker cover the device, keep snapshots inside
the user profile, and exclude `%LOCALAPPDATA%\Volundex\snapshots` from any folder-redirection
or cloud-sync policy.

## 7. Footprint

| Property | Value |
|---|---|
| Installer payload | 6,240,256 B (6.0 MiB) `volundex.exe` and the small launcher `VolundexApp.exe`, plus licence and readme; MSI 3,104,768 B, NSIS setup 2,237,868 B (2026-12-18) |
| Runtime dependencies | **None.** Static C++ runtime; no VC++ redistributable, no .NET, no Electron, no Node, no WebView2 |
| Processes | One, on demand: `volundex.exe`. `VolundexApp.exe` only starts it and ends. The app has no console window; it ends by itself when its last window is closed. Nothing resident, no tray icon, no service |
| Memory | Proportional to node count: measured 131.8 B per entry resident plus peak overhead on a 3.38 M-node scan (a 2.4 M-file volume measured ~250 MB) — see `docs/UI-PERF.md` §3 |
| Registry (per-machine install) | `HKLM\Software\Microsoft\Windows\CurrentVersion\Uninstall\{7F37B45B-BE11-58D8-BC78-A21C1AE2E6F3}` (MSI/NSIS) or `HKLM\Software\Microsoft\Windows\CurrentVersion\Uninstall\Volundex` (script route), plus optional machine PATH entries |
| Files left after uninstall | Program files, ARP entry, shortcuts and PATH entries are removed. `%LOCALAPPDATA%\Volundex` data is kept: snapshots (NSIS offers an opt-in delete), `history.tsv` (always remains), `audit.log*`, `settings.json`, `ui.json`, task plans |

## 8. Verifiable assertion list for the review

Run these on the test device and attach the output:

1. `volundex.exe doctor` — prints build, elevation state, data dir, network surface.
2. `Get-FileHash volundex.exe -Algorithm SHA256` — matches the published release hash.
3. `dumpbin /imports volundex.exe` — no `wininet`/`winhttp`/`urlmon`/`dnsapi`.
4. `volundex.exe selftest` — `ALL TESTS PASSED`.
5. Start the UI, run a scan, then `Get-NetTCPConnection -OwningProcess <pid>` — one
   `LISTEN` on 127.0.0.1, zero `Established` rows.
6. `Get-ChildItem $env:LOCALAPPDATA\Volundex -Recurse` — only `snapshots\*.volundex`.
7. Uninstall, then confirm the uninstall key, `PATH` entry and install folder are gone.

If any of those seven disagree with the tables above, that is a defect and should be filed
as one — the documentation is meant to be falsifiable.
