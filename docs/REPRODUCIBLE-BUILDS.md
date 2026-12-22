# Reproducible builds

How to verify that two clean builds of the same source tree produce a
byte-identical `volundex.exe`, and what the build does to make that true.

Scope: the portable CLI executable built by CMake + Ninja + llvm-mingw
(`clang++` + `ld.lld`, UCRT target), the payload that goes into `build-cli/`
and the installers. The MSI and NSIS installers are **not** covered here: their
own headers/product codes are generated at package time (see
`docs/PROVENANCE.md` §5). This document is about the exe.

## What makes it deterministic

1. **COFF/PE timestamp.** `ld.lld` writes the link time into the PE COFF
   header (`TimeDateStamp`) unless told not to. `CMakeLists.txt` now links the
   release executable with:

   ```cmake
   -Wl,--no-insert-timestamp
   ```

   which writes timestamp `0`. On the MSVC path the equivalent is `/Brepro`
   (also passed by `CMakeLists.txt`). Without the flag, three builds of the
   same source had three different SHA-256 digests even though every byte of
   code was identical.
2. **No build-clock macros.** `src/` does not use `__DATE__`, `__TIME__` or
   `__TIMESTAMP__`:

   ```bash
   grep -rn '__DATE__\|__TIME__\|__TIMESTAMP__' src/ CMakeLists.txt   # no matches
   ```

3. **Deterministic inputs.** Web assets are embedded by
   `cmake/embed_assets.cmake` from the file bytes in `web/` (no timestamps in
   the generated table); the VERSIONINFO resource is generated from
   `src/volundex_version.h`; `-s` strips the symbol table, so no build-directory
   path or symbol ordering leaks into the image; the C/C++ runtime is linked
   statically (`-static -static-libgcc -static-libstdc++`) so the result does
   not depend on installed runtime DLLs.

## Verification: build twice, compare hashes

Use the toolchain that produced the release (`scripts/build.ps1` finds it, or
put its `bin` directories on `PATH`; the paths below match
`installer/build-installers.ps1`). From the repository root in Git Bash:

```bash
export PATH="/c/work/tools/re/toolchain/llvm-mingw-20261104-ucrt-x86_64/bin:\
/c/work/tools/re/toolchain/cmake-4.4.5-windows-x86_64/bin:\
/c/work/tools/re/toolchain/ninja:$PATH"

CC=C:/work/tools/re/toolchain/llvm-mingw-20261104-ucrt-x86_64/bin/clang++.exe

rm -rf build-repro-a build-repro-b
cmake -S . -B build-repro-a -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER="$CC"
cmake --build build-repro-a
cmake -S . -B build-repro-b -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER="$CC"
cmake --build build-repro-b

sha256sum build-repro-a/volundex.exe build-repro-b/volundex.exe
```

The two lines printed by `sha256sum` must be identical. A one-command
equivalent (stdlib Python only) is:

```bash
python tools/repro_build.py
```

It configures and builds two clean directories (`build-repro-a` and
`build-repro-b` by default), prints both SHA-256 digests and the PE
`TimeDateStamp`, and exits non-zero if they differ. Use `--work-root DIR` to
put the build directories somewhere else (for example a scratch directory).

### Verified result

Previous build result (2026-12-14; superseded). Two clean builds of that tree with the command above gave:

```text
2a7c64a1a4aed0647a720ebacd8ba164d63a16185a57c3029cadbb8b8eb5147c  build-repro-a/volundex.exe
2a7c64a1a4aed0647a720ebacd8ba164d63a16185a57c3029cadbb8b8eb5147c  build-repro-b/volundex.exe
PE TimeDateStamp: 0x0
```

The digest changes when the source changes (as it must); what must stay true
is that both lines are equal for the same tree. The current 2026-12-22 release build is
`d07a07d5a244a60cdd2d4a6f95198f5558eef22c51090e2a2265639b7d745c5d` (6,240,256 B), byte-identical
in `build-cli/`, `build2/` and the packaged payload; re-run `tools/repro_build.py` on the current
tree to record its two-build pair.

`deployment\Release.ps1` closes the release loop after packaging: it regenerates and verifies
both SBOM copies (`dist/volundex-1.0.0.sbom.json` and `sbom/volundex.cdx.json`), runs
`tools/pin_release.py` to re-pin the hashes/sizes in `README.md`, `installer/README.md` and
the active `docs/*.md` from `tools/pins.json`, and re-runs `tools/check_docs_truth.py` as a
release gate. Its runs are recorded in [RELEASE-RUN.md](RELEASE-RUN.md) §0 (current) and §7 (history); transcript release-run.log.

## If a rebuild still differs

Check, in this order:

1. **Did the source change between the two builds?** Compare modification
   times, or build from a frozen copy of the tree. A concurrent edit is the
   most common false alarm.
2. **PE timestamp:** inspect the COFF header. The `TimeDateStamp` field is at
   offset `e_lfanew + 8` (little endian) and must be `0x00000000` when built
   with `-Wl,--no-insert-timestamp`. `tools/repro_build.py` prints it.
3. **Toolchain version:** use the same clang/llvm-mingw release recorded in
   the SBOM (`sbom/volundex.cdx.json`, `volundex:compiler.path`). A different
   compiler version legitimately changes the code bytes.
4. **Different flags/configuration:** both builds must use the same
   `CMAKE_BUILD_TYPE`, compiler and generator; `scripts/build.ps1` and
   `tools/repro_build.py` both pass `-G Ninja -DCMAKE_BUILD_TYPE=Release` and
   the llvm-mingw `clang++`.

## What this does not claim

- The MSI/NSIS installers are not bit-reproducible yet (ProductCode `*` and
  `makensis` timestamps are generated per package build).
- Bit-reproducibility proves the bytes come from this source with this
  toolchain; it does not prove the binary is safe to run. The self-test
  (`volundex.exe selftest`) and the SBOM remain the behaviour and inventory
  checks, and code signing remains a separate gap (`docs/PROVENANCE.md` §4).
