#!/usr/bin/env python3
"""Verify what the built installers actually carry (R6-06).

The release gate used to hash the staged payload README (build/installer-payload)
rather than the copy inside the shipped MSI / NSIS setup. This tool opens both
artefacts and compares the README and volundex.exe they embed with the repo
files:

  * MSI  -> dark.exe -x (WiX) extracts File/ReadmeFile and File/VolundexExe
  * NSIS -> 7z x extracts README.md and volundex.exe

Exit 0 when both match, 1 on a mismatch, 2 when a tool needed to open an
artefact cannot be found. Read-only apart from a temporary directory.
"""
from __future__ import annotations

import hashlib
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
TOOLS = Path(os.environ.get("VOLUNDEX_TOOLS") or ROOT.parents[1] / "tools")
MSI = ROOT / "dist" / "volundex-1.0.0.msi"
SETUP = ROOT / "dist" / "volundex-setup-1.0.0.exe"
README = ROOT / "README.md"
EXE = ROOT / "build2" / "volundex.exe"
if not EXE.is_file():
    EXE = ROOT / "build-cli" / "volundex.exe"
if not EXE.is_file():
    EXE = ROOT / "build" / "volundex.exe"
APP = EXE.with_name("VolundexApp.exe")


def sha(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def find_tool(names, candidates):
    for c in candidates:
        if not c:
            continue
        p = Path(c)
        if p.is_file():
            return p
        if p.is_dir():
            for n in names:
                q = p / n
                if q.is_file():
                    return q
    for n in names:
        p = shutil.which(n)
        if p:
            return Path(p)
    return None


def main() -> int:
    for p in (MSI, SETUP, README, EXE, APP):
        if not p.is_file():
            print(f"verify_packaged: missing {p}")
            return 2
    want_readme = sha(README)
    want_exe = sha(EXE)
    want_app = sha(APP)

    dark = find_tool(["dark.exe"], [
        os.environ.get("WIX", ""), os.environ.get("WIX_HOME", ""),
        str(TOOLS / "wix314" / "dark.exe"),
        str(ROOT / "tools" / "wix314")])
    seven = find_tool(["7z.exe", "7z"], [
        os.environ.get("SEVENZIP", ""), str(TOOLS / "7z" / "7z.exe"),
        r"C:\Program Files\7-Zip\7z.exe"])
    if not dark or not seven:
        print(f"verify_packaged: tool missing (dark.exe={dark}, 7z={seven})")
        return 2

    ok = True
    tmp = Path(tempfile.mkdtemp(prefix="volundex-pkgcheck-"))
    try:
        mdir = tmp / "msi"
        mdir.mkdir()
        subprocess.run([str(dark), "-x", str(mdir), "-o", str(tmp / "m.wxs"), str(MSI)],
                       capture_output=True, timeout=600)
        fdir = mdir / "File"
        readme_in_msi = fdir / "ReadmeFile"
        exe_in_msi = fdir / "VolundexExe"
        for label, got, want in (("MSI README", readme_in_msi, want_readme),
                                 ("MSI volundex.exe", exe_in_msi, want_exe),
                                 ("MSI VolundexApp.exe", fdir / "VolundexAppExe", want_app)):
            good = got.is_file() and sha(got) == want
            ok = ok and good
            print(f"{'OK  ' if good else 'FAIL'} {label}: {want[:16] if good else 'mismatch'}")
        sdir = tmp / "setup"
        sdir.mkdir()
        subprocess.run([str(seven), "x", "-y", "-o" + str(sdir), str(SETUP)],
                       capture_output=True, timeout=600)
        for label, got, want in (("NSIS README", sdir / "README.md", want_readme),
                                 ("NSIS volundex.exe", sdir / "volundex.exe", want_exe),
                                 ("NSIS VolundexApp.exe", sdir / "VolundexApp.exe", want_app)):
            good = got.is_file() and sha(got) == want
            ok = ok and good
            print(f"{'OK  ' if good else 'FAIL'} {label}: {want[:16] if good else 'mismatch'}")
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
    print("verify_packaged: " + ("packaged README/volundex.exe match the repo" if ok else "MISMATCH"))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
