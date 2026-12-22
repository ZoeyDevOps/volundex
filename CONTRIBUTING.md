# Contributing to Volundex

Thanks for taking the time. This document is deliberately short and specific; if something here is wrong or missing, a pull request against it is a valid contribution.

## Prerequisites

| Tool | Minimum | Notes |
|---|---|---|
| Windows | 10 1809 / Server 2019 | x64 only. ARM64 is not supported in 1.x. |
| CMake | 3.25 | 3.28+ recommended. |
| Ninja | 1.10 | The only supported generator for development builds. |
| clang | 18 | llvm-mingw, `x86_64-w64-windows-gnu` target. This is the reference toolchain. |
| MSVC | 19.4x (VS 2022 17.10+) | Supported as an alternative; CI builds both. |
| Windows SDK | 10.0.22621 | Newer is fine. |

No third-party libraries are used or accepted — see [Dependencies](#dependencies). `scripts\build.ps1` locates the toolchain on `PATH` or in the bundled directory and configures everything for you; the manual commands are in the [guide](docs/GUIDE.md#quickstart).

## Build and test

```powershell
.\scripts\build.ps1                 # Release build into build\
.\build\volundex.exe selftest         # parser unit tests, non-zero exit on failure
```

Before opening a pull request, at minimum:

```powershell
.\build\volundex.exe selftest
.\build\volundex.exe scan . --engine walk --json out\self.json
.\build\volundex.exe scan . --engine walk --snapshot out\self.volundex
.\build\volundex.exe diff out\self.volundex out\self.volundex
```

That exercises the walker, the node arena, aggregation, the JSON writer, the snapshot codec and the diff path against a real directory. The last command must report no changes: a snapshot diffed against itself is the cheapest invariant test the project has.

If you touch the MFT reader, also run a scan of a real NTFS volume as administrator and compare the file count and total bytes against `--engine walk` on the same path. Small differences (files created or deleted between the two runs) are expected; a systematic gap of thousands of files is a bug worth reporting before it is worth fixing.

`volundex bench <path> --repeat 3` prints measured throughput. If you claim a performance improvement in a pull request, include that output before and after, with the machine and the path described.

## Continuous integration

Every push to the default branch (`main`) and every pull request runs [`.github/workflows/ci.yml`](.github/workflows/ci.yml) on GitHub-hosted Windows runners. Two legs — MSVC x64 and clang-cl x64 — each configure with CMake + Ninja, build Release, and then:

| Check | What it proves |
|---|---|
| `volundex.exe selftest` | The suite passes. The job fails on any `FAIL`, on a non-zero exit, or if the suite stops reporting `ALL TESTS PASSED`. |
| Version resource | `ProductVersion` and `--version` agree with `src/volundex_version.h`, so the installers and Intune detect the version the compiler was given. |
| Walk scan | A real scan of the checkout produces parseable JSON with a non-zero file count. |

Each leg uploads `volundex.exe` with a `SHA256` file and the full test log as a build artefact, so a reviewer can reproduce a result without rebuilding.

The matrix needs no secrets, which is why a pull request from a fork runs exactly the same checks as a branch in this repository. CMake and Ninja are downloaded at pinned versions and verified against their SHA-256 (`.github/actions/build-tools`), so a green run is attributable to your change rather than to a runner image update. If your change alters the workflow itself, push to a branch first: a broken `ci.yml` blocks every pull request.

## Coding style

The project is C++20, compiled by clang and MSVC, and reads like C++ written by people who expect to debug it at 2 a.m.

- **Warnings are errors in review.** The build is compiled with `-Wall -Wextra` under clang and `/W4 /permissive-` under MSVC (`CMakeLists.txt:112-121`). A patch that adds a warning is not merged, and a warning that fires on one compiler but not the other is still a warning. Do not silence one to make the other quiet — fix it.
- **Formatting.** 4 spaces, no tabs. Opening brace on the same line. One statement per line. 100 columns is the informal limit; go past it only for a string literal or a table. There is no `.clang-format` in the repository — match the file you are editing rather than reformatting it.
- **No exceptions in hot paths.** The scan loops, the NTFS parser and the JSON writer return `bool` plus an error string (see the `scan_*` signatures in `src/common.h`) or an error code. Allocation failure inside a scan is a scan failure, not a stack unwind through three thousand frames.
- **RAII for every handle.** `CreateFileW`, `FindFirstFileW`, `VirtualAlloc` and friends are wrapped in a small `unique_handle`-style owner. No bare `CloseHandle` on an error path.
- **`std::wstring` for paths.** Windows paths are UTF-16 and the Win32 API takes UTF-16. Convert to UTF-8 only at the boundary — JSON, CSV, HTTP, log lines — using `wide_to_utf8`. Never round-trip a path through `std::string` in the middle of a scan.
- **No `using namespace`.** Not in headers, not in `.cpp` files. Qualify, or alias narrowly inside a function.
- **Fixed-width types for anything on disk.** `uint32_t`, `uint64_t`, `int64_t` from `<cstdint>` for structures that map to bytes, with `static_assert` on size and offset where it matters.
- **No recursion over the tree.** The arena is designed for iterative post-order work (`Tree::aggregate`); a recursive walk will overflow the stack on a legal NTFS tree and is rejected in review.
- **Headers** use `#pragma once`, include what they use, and carry the two-line SPDX header:
  ```cpp
  // Volundex - open-source disk space intelligence
  // SPDX-License-Identifier: Apache-2.0
  ```
- **Comments explain why.** What the code does is the code's job. A comment that restates the next line will be removed.
- **Naming.** `lower_snake_case` for functions and variables, `CamelCase` for types, `NF_*` / `k*` for constants, members without a prefix or trailing underscore — whichever the file already uses.

## Dependencies

All source in this repository is our own; only the standard libraries of the compiler are linked in ([NOTICE](NOTICE)). Pull requests that add a library, a header-only dependency, a vendored submodule or a generated blob from another project will be declined, however good the library is. The single static binary with no dependencies is a product feature, not an accident.

If a dependency seems unavoidable, open an issue describing what it buys and what it costs before writing code. A pull request that adds one without that note — what it buys, what it costs, what happens when it is unmaintained and what it does to the SBOM — is closed unread.

## Original work only

Volundex is an independent implementation. TreeSize, WizTree, WinDirStat and every other disk-usage tool are **reference products for behaviour only** — never for code or assets.

- **No code.** Do not copy, transcribe, port or "adapt" code from a reference product. If a patch started life as someone else's code, it does not belong here.
- **No resources.** Icons, images, string tables, translations, dialog layouts, installer scripts, colour palettes and product text must be original. `installer/volundex.ico`, `installer/License.rtf` and everything in `web/` are Volundex's own work.
- **No internal knowledge.** Do not contribute anything learned under an NDA, from a leaked source tree, from a former employer's codebase, or from a beta you were not allowed to describe.
- **Behaviour is fair game.** "Their treemap is easier to read at 10,000 directories" is a legitimate observation from using the product, and a reason to file an issue. "Here is their layout algorithm, transcribed" is not.
- **Say where it came from.** If a patch was informed by a published paper, an RFC, a Microsoft document or another permissively licensed project, cite it in the pull request. Third-party material that does end up in the tree is recorded in [`NOTICE`](NOTICE).

If you are unsure whether something crosses the line, ask in the issue before writing the patch. A rejected pull request costs an hour; a contaminated tree costs the project the right to exist.

## Tests

- **`volundex selftest`** is the suite. It is a set of groups compiled into the binary — `core`, `ntfs`, `report`, `owner`, `snapshot`, `volumes`, `shares`, `watch`, `zip`, `content`, `metadata`, `usn` — covering glob matching, size parsing, tree aggregation, snapshot round-trip, JSON escaping, runlist decoding, USA fixup, attribute walking and timestamp conversion. Because the tests are compiled in, what ships is what was tested.
- Add a case for every parser bug you fix. A bug that is fixed without a test comes back.
- There is no test framework and no separate test binary. A case is a name, a boolean expression and an optional detail string, added to the `check(...)` list in the relevant table.
- If you add a CLI command or an HTTP endpoint, extend the smoke commands above so CI covers it.

## Commits and DCO

Write commit subjects as `area: imperative summary` — `walk: skip reparse points by default`, `api: cap search results`. The body explains *why*, not *what*.

Every commit must be signed off under the [Developer Certificate of Origin 1.1](https://developercertificate.org/):

```
git commit -s -m "walk: skip reparse points by default"
```

This adds `Signed-off-by: Your Name <you@example.com>` and certifies that you wrote the patch or otherwise have the right to submit it under Apache-2.0. Pull requests with unsigned commits will be asked to amend before review. There is no CLA.

## Pull request checklist

- [ ] The change is discussed in an issue first, if it is larger than a bug fix.
- [ ] `.\scripts\build.ps1` succeeds with no new warnings on clang **and** MSVC.
- [ ] `.\build\volundex.exe selftest` passes.
- [ ] The smoke commands above pass, and `diff` of a snapshot against itself reports no changes.
- [ ] Snapshot and JSON output for an existing scan are unchanged, or the format version was bumped deliberately.
- [ ] New flags appear in `--help`, in the README CLI table, and in `CHANGELOG.md`.
- [ ] New endpoints appear in the README API table.
- [ ] No new dependency, no new binary blob, no vendored code.
- [ ] Commits are signed off (`git commit -s`).
- [ ] Docs updated if behaviour changed. A behaviour change without a doc change is an incomplete patch.

## Releases

A release is made in three steps. Nothing becomes public until a maintainer presses Publish.

1. **Build.** On GitHub, open Actions > Release > Run workflow. [`release.yml`](.github/workflows/release.yml) builds the program, runs its tests, checks that the setup replaces an older version, builds both packages and opens them again to compare what is inside. The files stay with that run for 14 days.
2. **Draft.** Run `python tools/draft_release.py` in a clean copy of main. It downloads the files of that run and checks them. With `--create` it also makes a draft release that only maintainers can see. It stops when a program differs from the tested one in `tools/pins.json`, or when a release, draft or tag for this version exists.
3. **Test and publish.** Test the files of the draft, then publish it by hand. A published file is never replaced: a fix gets a new version number.

The runner uses these tools. Downloads are checked against a SHA-256 before use.

| Tool | Version | Used for |
|---|---|---|
| clang++ (llvm-mingw, UCRT) | `LLVM_MINGW_RELEASE` | The program, and `installer/path-helper.cpp` |
| CMake + Ninja | `.github/actions/build-tools` | Configure and build |
| WiX v3 (`candle`, `light`, `dark`) | `WIX_RELEASE` | The MSI, and reading it back |
| NSIS (`makensis`) | `NSIS_VERSION`, from Chocolatey | The setup program |
| Python 3 | runner image | The checks and the parts list |

The draft holds a portable zip, the MSI, the setup, the parts list (SBOM) and `SHA256SUMS`. The files are not code-signed yet; see [`docs/SIGNING.md`](docs/SIGNING.md) and [`docs/PROVENANCE.md`](docs/PROVENANCE.md). See [`installer/README.md`](installer/README.md) for building the packages on your own computer.

## Review

One maintainer approval plus green CI is the merge bar. Reviews focus on correctness against real volumes, memory behaviour, and whether the change keeps the binary dependency-free. Style nits are not a reason to block a correct patch, but a recursive tree walk is.

Be civil in issues and reviews. Disagreement about technical decisions is welcome; being unpleasant to a contributor is not.
