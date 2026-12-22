#!/usr/bin/env python3
"""Build volundex.exe twice from clean directories and compare SHA-256.

Proves the release binary is bit-reproducible from the documented toolchain:
two fresh CMake/Ninja build directories from the same source tree produce the
same bytes. No third-party packages; stdlib only.

Usage:
    python tools/repro_build.py
    python tools/repro_build.py --work-root C:/some/dir
    python tools/repro_build.py --dir-a build-repro-a --dir-b build-repro-b

Exit status is 0 only when both builds succeed and the two SHA-256 digests
match. Toolchain discovery follows scripts/build.ps1: PATH first, then
$VOLUNDEX_TOOLCHAIN (default: re/toolchain in $VOLUNDEX_TOOLS, or in a folder "tools" two levels above the project).
"""

import argparse
import hashlib
import os
import shutil
import struct
import subprocess
import sys
from pathlib import Path

# $VOLUNDEX_TOOLS, else the folder "tools" two levels above the project.
TOOLS = Path(os.environ.get("VOLUNDEX_TOOLS") or Path(__file__).resolve().parents[3] / "tools")
DEFAULT_TOOLCHAIN_ROOT = TOOLS / "re" / "toolchain"


def find_tool(name: str, globs: list[str], roots: list[Path]) -> str:
    hit = shutil.which(name)
    if hit:
        return hit
    for root in roots:
        for pattern in globs:
            matches = sorted(root.glob(pattern), key=lambda p: str(p), reverse=True)
            for m in matches:
                if m.is_file():
                    return str(m)
    raise SystemExit(f"repro_build: cannot find {name}; put it on PATH or set VOLUNDEX_TOOLCHAIN")


def pe_timestamp(path: Path) -> int:
    with open(path, "rb") as f:
        head = f.read(4096)
    if len(head) < 0x40 or head[:2] != b"MZ":
        return -1
    e_lfanew = struct.unpack_from("<I", head, 0x3C)[0]
    if e_lfanew + 12 > len(head) or head[e_lfanew:e_lfanew + 4] != b"PE\0\0":
        return -1
    return struct.unpack_from("<I", head, e_lfanew + 8)[0]


def sha256(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def source_fingerprint(src: Path) -> str:
    """Hash every input that goes into the exe, so a concurrent edit between
    the two builds is reported as changed source rather than non-determinism."""
    h = hashlib.sha256()
    roots = [src / "CMakeLists.txt", src / "installer" / "volundex.rc.in",
             src / "installer" / "volundex.ico", src / "installer" / "event-messages.bin"]
    for sub in ("src", "web", "cmake"):
        base = src / sub
        if base.is_dir():
            roots.extend(p for p in base.rglob("*") if p.is_file())
    for p in sorted(roots, key=lambda x: str(x).replace("\\", "/")):
        if not p.is_file():
            continue
        h.update(str(p.relative_to(src)).replace("\\", "/").encode("utf-8"))
        h.update(b"\0")
        h.update(sha256(p).encode("ascii"))
        h.update(b"\n")
    return h.hexdigest()


def build_one(src: Path, build_dir: Path, cmake: str, ninja: str, clang: str,
              env: dict[str, str]) -> Path:
    if build_dir.exists():
        shutil.rmtree(build_dir)
    configure = [
        cmake, "-S", str(src), "-B", str(build_dir), "-G", "Ninja",
        "-DCMAKE_BUILD_TYPE=Release",
        f"-DCMAKE_CXX_COMPILER={clang}",
        f"-DCMAKE_MAKE_PROGRAM={ninja}",
    ]
    subprocess.run(configure, check=True, env=env)
    subprocess.run([cmake, "--build", str(build_dir)], check=True, env=env)
    exe = build_dir / "volundex.exe"
    if not exe.is_file():
        raise SystemExit(f"repro_build: build succeeded but {exe} is missing")
    return exe


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--src", default=str(Path(__file__).resolve().parent.parent),
                    help="repository root (default: parent of tools/)")
    ap.add_argument("--work-root", default=None,
                    help="directory holding the two build dirs (default: repository root)")
    ap.add_argument("--dir-a", default="build-repro-a")
    ap.add_argument("--dir-b", default="build-repro-b")
    args = ap.parse_args()

    src = Path(args.src).resolve()
    if not (src / "CMakeLists.txt").is_file():
        raise SystemExit(f"repro_build: {src} has no CMakeLists.txt")

    roots: list[Path] = []
    if os.environ.get("VOLUNDEX_TOOLCHAIN"):
        roots.append(Path(os.environ["VOLUNDEX_TOOLCHAIN"]))
    roots.append(DEFAULT_TOOLCHAIN_ROOT)

    cmake = find_tool("cmake", ["cmake-*/bin/cmake.exe"], roots)
    ninja = find_tool("ninja", ["ninja/ninja.exe", "ninja-*/ninja.exe"], roots)
    clang = find_tool("clang++", ["llvm-mingw-*/bin/clang++.exe"], roots)

    # The compiler drives windres and ld.lld from its own bin directory, so the
    # bin dir must be on PATH too (same rule as scripts/build.ps1).
    env = os.environ.copy()
    clang_bin = str(Path(clang).parent)
    env["PATH"] = clang_bin + os.pathsep + env.get("PATH", "")

    work_root = Path(args.work_root).resolve() if args.work_root else src
    work_root.mkdir(parents=True, exist_ok=True)
    dir_a = work_root / args.dir_a
    dir_b = work_root / args.dir_b

    print(f"source:   {src}")
    print(f"cmake:    {cmake}")
    print(f"ninja:    {ninja}")
    print(f"compiler: {clang}")
    print(f"build A:  {dir_a}")
    print(f"build B:  {dir_b}")

    fp0 = source_fingerprint(src)
    exe_a = build_one(src, dir_a, cmake, ninja, clang, env)
    fp_a = source_fingerprint(src)
    exe_b = build_one(src, dir_b, cmake, ninja, clang, env)
    fp_b = source_fingerprint(src)

    hash_a = sha256(exe_a)
    hash_b = sha256(exe_b)
    print(f"A {exe_a.stat().st_size} bytes  sha256 {hash_a}")
    print(f"B {exe_b.stat().st_size} bytes  sha256 {hash_b}")
    ts_a, ts_b = pe_timestamp(exe_a), pe_timestamp(exe_b)
    print(f"PE TimeDateStamp: A={ts_a:#x} B={ts_b:#x}")

    if not (fp0 == fp_a == fp_b):
        print("INCONCLUSIVE: source files changed during verification; "
              "rebuild from a quiet tree")
        return 2
    app_a, app_b = (sha256(e.with_name("VolundexApp.exe")) for e in (exe_a, exe_b))
    print(f"A VolundexApp.exe sha256 {app_a}")
    print(f"B VolundexApp.exe sha256 {app_b}")
    if hash_a == hash_b and exe_a.stat().st_size == exe_b.stat().st_size and app_a == app_b:
        print("REPRODUCIBLE: byte-identical volundex.exe and VolundexApp.exe")
        return 0
    print("NOT REPRODUCIBLE: the two builds differ")
    return 1


if __name__ == "__main__":
    try:
        sys.exit(main())
    except subprocess.CalledProcessError as e:
        sys.exit(f"repro_build: command failed with exit code {e.returncode}: {' '.join(map(str, e.cmd))}")
