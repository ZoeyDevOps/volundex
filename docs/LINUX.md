# Volundex on Linux (Ubuntu 24.04)

A Linux build of the portable Volundex core plus a POSIX shim: the walk engine,
duplicate and unique finders, snapshots and diff/compare, the report writers,
the loopback HTTP API and the embedded web UI in one binary. Windows-only
engines and integrations are compiled out (see [What works](#what-works)).

## Install the .deb

```sh
sudo apt install ./volundex_1.0.0_amd64.deb
```

`apt install ./file.deb` (with the `./`) resolves the package's dependency on
`libc6 (>= 2.38)` and works on Ubuntu 24.04, whose glibc is 2.39. `dpkg -i` works
too if the base system is already up to date.

The package installs:

| Path | What |
| --- | --- |
| `/usr/bin/volundex` | statically linked executable (no runtime libraries beyond the kernel) |
| `/usr/lib/systemd/system/volundex.service` | optional systemd unit; installed, **not enabled** |
| `/usr/share/man/man1/volundex.1` | `man volundex` |
| `/usr/share/doc/volundex/copyright` | Apache-2.0 |
| `/usr/share/doc/volundex/changelog.gz` | package changelog |

Remove it with `sudo apt remove volundex`, or `sudo apt purge volundex` to also
delete the unit. Per-user data lives under `~/.config/volundex` and
`~/.local/share/volundex` and is not touched by the package.

Check the install:

```sh
volundex --version          # Volundex 1.0.0
volundex selftest           # PASS lines ... ALL TESTS PASSED (about 20 s)
volundex scan /etc --json /tmp/etc.json
volundex serve --port 8742 --no-token &
curl -s http://127.0.0.1:8742/healthz
```

`/healthz` answers without a token, which is why the service binds loopback and
`--no-token` is only for a local test.

## Build from source

Everything is built and packaged in `ubuntu:24.04` by one script. It needs Docker
on the host; on this Windows machine Git Bash + Docker Desktop is enough.

```sh
bash linux/build-in-docker.sh
```

The script mounts the repository at `/work` in `ubuntu:24.04`, installs
`g++ cmake ninja-build dpkg-dev`, configures `linux/CMakeLists.txt` into
`build-linux` (Ninja, Release), builds `volundex`, runs `volundex --version` and
`volundex selftest` (failing the run on a non-zero exit, any `FAIL` line or a
missing `ALL TESTS PASSED`), and packages:

- `linux/dist/volundex_1.0.0_amd64.deb` (`dpkg-deb --root-owner-group -Zxz`)
- `linux/dist/volundex-1.0.0-linux-x86_64.tar.gz`

The same steps run in a prepared Ubuntu 24.04 environment without Docker:

```sh
sudo bash linux/build-in-docker.sh --in-container --install-deps
# or, once g++ cmake ninja-build dpkg-dev are installed:
bash linux/build-in-docker.sh --in-container
```

Useful flags: `--skip-tests` (build and package only), `--package-only`
(repack an existing `build-linux/volundex`), `--help`.

To configure by hand:

```sh
cmake -S linux -B build-linux -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build-linux --parallel
./build-linux/volundex selftest
```

### How the Linux build differs from the Windows CMakeLists.txt

- `linux/CMakeLists.txt` is a separate project. It parses the same
  `src/volundex_version.h` (1.0.0) and reuses `cmake/embed_assets.cmake`
  unchanged to compile the web UI into the binary; the static handler never
  reads a path from disk. `linux/adapt_web.cmake` first makes a copy of `web/`
  with `/` paths, Linux folders and no MFT option. It stops the build when
  `web/` no longer contains a passage it has to change.
- It builds the portable `src/` files (`api`, `audit`, `compare`, `content`,
  `dispatch`, `dupfolders`, `hash`, `history`, `json`, `metadata`, `profile`,
  `query`, `report`, `rtf`, `snapshot`, `sqlite_out`, `textreport`, `tree`, `xls`,
  `xmlio`, `zip`, `ziptree`, `zipwrite`, `mft_none`, `http`) against
  `linux/shim` (a `windows.h` replacement and thin Win32 headers over POSIX),
  plus `linux/src/{walk,stubs,platform,selftest,main}_linux.cpp` and
  `linux/src/selftest_regress.cpp`.
- Shared sources take their path rules from `src/common.h` (`VOLUNDEX_SEP` and
  friends). On Linux only `/` separates components, names are case-sensitive, and
  a name that is not valid UTF-8 is kept so that it converts back to the same
  bytes (`linux/shim/native_path.h`).
- The Windows-only translation units are not compiled: `src/main.cpp`,
  `src/walk.cpp`, `src/mft.cpp`, `src/vss.cpp`, `src/usn.cpp`,
  `src/eventlog.cpp`, `src/print.cpp`, `src/shares.cpp`, `src/watch.cpp`,
  `src/runsettings.cpp`, `src/targets.cpp`, `src/volumes.cpp`, `src/vhd.cpp`.
- Flags: `-Wall -Wextra -Wno-unused-parameter -O2`, C++20, linked with pthread,
  and `-static -static-libgcc -static-libstdc++ -s -Wl,--build-id=sha1` so the
  result is one stripped, statically linked ELF.
- No `.rc` resource, MSI, NSIS, WiX, signing or SBOM steps: the Linux artefacts
  are the `.deb` and the `.tar.gz` only.

## What works

- `scan` with the `walk` engine (the default): `--exclude`, `--only-ext`,
  `--only-newer`, `--only-created`, `--threads`, `--follow`, `--fail-over`, the reports
  `--json`, `--csv`, `--html`, `--pdf`, `--xlsx`, `--xml` and `--text`, `--snapshot`,
  `--profile`, `--settings` and `--priority idle|lowest|normal`.
- `du`, `top`, `find` (name, search, query, document metadata), `dupes`, `unique`, `history`.
- `snapshot`, `diff`, `compare`, `export` (csv, json, html, pdf, xlsx, xls, xml,
  sqlite, text, rtf).
- `serve`: the HTTP API and the embedded web UI on loopback, with `--port`,
  `--token`, `--no-token`, `--data-dir`, `--open` and `--no-history`.
- `selftest`, `doctor`, `profile`, `settings`, `--version`, `--help`.
- The machine policy file `/etc/volundex/policy.json` (there is no registry layer).
- The systemd unit (optional; see below).

An option that a command does not use is an error (status 2), never ignored.

### Good to know

- **`/proc`, `/sys` and other kernel file systems are not entered** when they are mounted
  below the folder you scan, and the scan says so. Their files are not on any disk:
  `/proc/kcore` alone claims 128 TiB. `volundex scan /proc` still works. Other mounted
  disks and network shares below the folder are included, as in `du`.
- **Named pipes, sockets and devices** are listed but never opened.
- **Case matters** for `--exclude`, `diff`, `compare` and duplicate names. `find` ignores
  case in names, as on Windows.
- **Names that are not valid UTF-8** work everywhere. On the command line they are printed
  as they are; in reports and the web UI each such byte appears as one private-use character.
- **Paths longer than 4,096 bytes** cannot be opened by Linux. Volundex reports the folder where
  it had to stop as unreadable, and what lies below it is missing from the totals.
- **With `--follow`**, a link to a file counts as that file, also when the file itself is in the scan.
- Volundex keeps its own files in `~/.local/share/volundex`, readable by you only.
  `VOLUNDEX_DATA_DIR` or `XDG_DATA_HOME` moves them.

## What works only on Windows

These features depend on Windows APIs and are not available in the Linux build.
Commands that need them exit with an error (status 2) that says the feature is
not available on this platform, rather than silently doing something else.

| Feature | Commands / flags |
| --- | --- |
| NTFS MFT reader | `--engine mft`, NTFS metafiles (`--include-meta`), owner/ACL detail |
| VSS shadow copies | `--vss-create`, `--vss-keep` |
| USN change journal | `scan --usn`, `refresh <snapshot>` |
| Windows service | `volundex service install\|uninstall\|status` |
| Event Log | `--eventlog`, Event Log diagnostics |
| Registry | registry policy, context-menu integration (`--register-context-menu`) |
| Windows Task Scheduler | `schedule` |
| Printing | `volundex print`, print queues, `--printer` |
| SMB shares | `volundex shares` |
| VHD/VHDX images | `--vhd` |
| Drives / S.M.A.R.T. | `volundex drives`, `volundex drives --health` |
| NTFS owner/ACL/ADS details | `--only-owner`, owner/ACL columns, alternate data streams |
| Change watching | `volundex watch` |
| Not ported yet | `zip`, `chart`, `open`, `bench`, `excludes`, `find --content` (the web UI has content search), `--read-only` |
| Windows installers | MSI, NSIS setup, `volundex-path.exe` |

The Windows documentation under `docs/` remains the reference for the full
Windows feature set; none of it is changed by the Linux build.

## systemd unit

`volundex.service` is installed to `/usr/lib/systemd/system/volundex.service` but is
not enabled. It runs `volundex serve --port 8742 --token-file /var/lib/volundex/token` with `DynamicUser=yes`,
`NoNewPrivileges=yes`, `ProtectSystem=strict`, a `StateDirectory=volundex`
(`/var/lib/volundex`, the only writable path) and `Restart=on-failure`. It is
meant for a machine that should always have the UI available; a desktop user can
just run `volundex serve` in a terminal.

```sh
sudo systemctl enable --now volundex
systemctl status volundex
sudo cat /var/lib/volundex/token       # the access token
```

The service listens on `127.0.0.1:8742` only. To reach it from another machine,
use an SSH tunnel (`ssh -L 8742:127.0.0.1:8742 host`). A reverse proxy must add TLS
and pass `Host: 127.0.0.1:8742`, because the API refuses any other name. `--bind` with
another address is refused unless `/etc/volundex/policy.json` sets `"allow-bind": true`,
and still needs a token. The first start makes the token file, readable by
the service only, and later starts keep it. Open `http://127.0.0.1:8742/` and enter the
token there. The journal holds the address and never the token.

## Self-test

`volundex selftest` is compiled into the binary and is the same suite the Linux
CI job runs. It prints one `PASS`, `FAIL` or `SKIP` line per check and ends with
`ALL TESTS PASSED`; the process exits non-zero if any check fails. It runs the suites
of the shared sources (parsers, reports, snapshots, duplicates, the live API) and the
Linux checks, which start the program itself with a time limit. `SKIP` marks five
report-column checks that need NTFS or Windows, and `linux/policy-applies` when not
run as root (the policy checks run as root, as in the Docker build; as a non-root
user the suite reports 977 passed, 0 failed, 6 skipped). On Linux the binary runs
979 tests as root (979 passed, 0 failed, 5 skipped): the shared suites, the Linux
checks and the cases in `selftest_linux.cpp`. Run 27 removed a second invocation of the spreadsheet suite, distinguished the six Windows path inputs and added 28 filename checks covering the walk and the snapshot round trip. All passing IDs are distinct. The CLI/web/HTTP suites in
`src/cli_selftest.cpp` and the Windows-only suites are not compiled, so the Windows
count (1428) is not reachable here. Everything happens in one folder under `/tmp`
that is removed afterwards.

In `.github/workflows/ci.yml`, the `linux` job (`ubuntu-24.04`) installs
`g++ cmake ninja-build dpkg-dev`, configures and builds `linux/`, runs
`./build-linux/volundex --version` and `./build-linux/volundex selftest`, scans the
checkout and validates the JSON, and builds the `.deb` and the `.tar.gz`.

## Verified artefacts

`bash linux/build-in-docker.sh` writes the two artefacts to `linux/dist/` and
prints their sizes and SHA-256. The tarball holds `volundex`, `LICENSE`, `NOTICE`
and `README.md`; the `.deb` holds `/usr/bin/volundex`, the systemd unit, the man
page, copyright and changelog. Both packages stamp every member with
`SOURCE_DATE_EPOCH` (the mtime of `src/volundex_version.h`), so two consecutive
builds produce byte-identical files.

The build verified on 2026-12-22 (Ubuntu 24.04 container, g++ 13.3, CMake
3.28.3, Ninja 1.11.1) reported `979 passed, 0 failed, 5 skipped` and `ALL TESTS
PASSED`, exit 0. Two separate clean builds from the current tree wrote the same
bytes (the binary is about 6.13 MB). The packages in `linux/dist/` are these
2026-12-22 bytes:

| File | Size (bytes) | SHA-256 |
| --- | ---: | --- |
| `volundex_1.0.0_amd64.deb` | 1,989,740 | `9bd8e99211eb69b6af442bd51e10f63b503f8b6b094f3a2a99c920d91765f3c5` |
| `volundex-1.0.0-linux-x86_64.tar.gz` | 2,606,555 | `3359626f15920b8580c619d6e410aef0025377d45ded64926ae6203e7f28854e` |

Checked in a fresh `ubuntu:24.04` container without network, on those exact bytes:

- `dpkg -i` installs it, `volundex --version` prints `Volundex 1.0.0`, `dpkg -r` removes it;
- `volundex selftest` -> `979 passed, 0 failed, 5 skipped` (exit 0);
- the program in the tarball is the same file as `/usr/bin/volundex`;
- `volundex serve` answers `/healthz` (HTTP 200); the page, icon and `/api/v1/drives` are covered by the `linux/serve-*` selftests.

## Troubleshooting

- **`volundex: cannot execute: required file not found`** — the binary is
  statically linked, so this means a damaged copy or a non-x86_64 host; reinstall
  the `.deb`.
- **`volundex: command not found`** after `dpkg -i` — the package installs
  `/usr/bin/volundex`; check `dpkg -L volundex` and that `/usr/bin` is on `PATH`.
- **`volundex serve` prints a token on every start** — expected: the token is
  per-run. Reuse the URL printed in that terminal, or pass `--no-token` for a
  trusted single-user session.
- **`volundex scan /` shows different totals than `du -s`** — compare the "on disk"
  figure with `du`. `du` also counts the blocks of the folders themselves, which
  Volundex leaves out.
- **Build inside Docker fails at apt-get** — the container needs network access
  for `apt-get update` and the Ubuntu archive.
