#!/usr/bin/env python3
"""Check that the setup program replaces an older Volundex cleanly.

An upgrade must leave one entry in Settings > Apps, for the new version, and must not touch an entry that is not ours.
This takes the registration code from installer/volundex.nsi as it is, points it at a test key of the current user
instead of the machine, builds two tiny setups with it (1.0.0 and 1.0.1) and runs them. It needs no administrator
rights, installs nothing, and removes the test key when it is done.

    python tools/check_setup_upgrade.py

Exit 0: all cases pass. 1: a case failed. 2: makensis was not found. Set MAKENSIS to the program or NSIS_HOME to its folder.
"""
import os
import re
import shutil
import subprocess
import sys
import tempfile
import winreg
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
KEY = r"Software\VolundexSetupCheck"
APPS, PRODUCT = KEY + r"\Uninstall", KEY + r"\Product"
OLD, NEW = "{7F37B45B-BE11-58D8-BC78-A21C1AE2E6F3}", "{33EAA486-33B4-51E5-B4BB-61EECBF7D665}"
HKCU = winreg.HKEY_CURRENT_USER


def find_makensis():
    tools = Path(os.environ.get("VOLUNDEX_TOOLS") or ROOT.parents[1] / "tools")
    for place in (os.environ.get("MAKENSIS"), os.environ.get("NSIS_HOME"), tools / "nsis",
                  r"C:\Program Files (x86)\NSIS", r"C:\Program Files\NSIS"):
        if place:
            p = Path(place)
            for q in (p, p / "makensis.exe"):
                if q.is_file():
                    return q
    return shutil.which("makensis")


def build(makensis, folder, version, code):
    """A setup with only the registration part of the real one."""
    src = (ROOT / "installer/volundex.nsi").read_text(encoding="utf-8-sig").replace("\r\n", "\n")
    check = re.search(r"^Function CheckPreviousSetup\n.*?^FunctionEnd", src, re.S | re.M).group(0)
    register = re.search(r'^  ClearErrors\n  WriteRegStr   HKLM "\$\{ARP_KEY\}".*?^registrationOk:\n', src, re.S | re.M).group(0)
    legacy = re.search(r'^!define LEGACY_ARP_ID\s+"([^"]+)"', src, re.M)
    text = f'''Unicode true
!include LogicLib.nsh
!define APP_NAME "Volundex"
!define APP_PUBLISHER "The Volundex Authors"
!define APP_URL "https://example.invalid"
!define APP_EXE "volundex.exe"
!define APP_VERSION "{version}"
!define APP_ARP_ID "{code}"
!define LEGACY_ARP_ID "{legacy.group(1) if legacy else OLD}"
!define ARP_ROOT "{APPS}"
!define ARP_KEY "${{ARP_ROOT}}\\${{APP_ARP_ID}}"
!define PRODUCT_KEY "{PRODUCT}"
!define LogWrite "!insertmacro Ignore"
!macro Ignore text
!macroend
Var previousArpId
Name "Volundex setup check"
OutFile "{folder / (version + '.exe')}"
RequestExecutionLevel user
SilentInstall silent
InstallDir "{folder / 'app'}"
{check}
Section
  Call CheckPreviousSetup
  StrCpy $0 1
{register}SectionEnd
'''.replace("HKLM", "HKCU")
    script = folder / (version + ".nsi")
    script.write_text(text, encoding="utf-8-sig")
    subprocess.run([str(makensis), "/V1", str(script)], check=True)
    return folder / (version + ".exe")


def wipe(path=KEY):
    try:
        with winreg.OpenKey(HKCU, path) as k:
            below = [winreg.EnumKey(k, i) for i in range(winreg.QueryInfoKey(k)[0])]
    except FileNotFoundError:
        return
    for name in below:
        wipe(path + "\\" + name)
    winreg.DeleteKey(HKCU, path)


def state():
    """The entries as {code: version}, and the version the setup remembers."""
    out, kept = {}, None
    try:
        with winreg.OpenKey(HKCU, APPS) as k:
            for i in range(winreg.QueryInfoKey(k)[0]):
                name = winreg.EnumKey(k, i)
                with winreg.OpenKey(k, name) as e:
                    out[name] = winreg.QueryValueEx(e, "DisplayVersion")[0]
        with winreg.OpenKey(HKCU, PRODUCT) as k:
            kept = winreg.QueryValueEx(k, "Version")[0]
    except FileNotFoundError:
        pass
    return out, kept


def main() -> int:
    makensis = find_makensis()
    if not makensis:
        print("check_setup_upgrade: makensis.exe not found; set MAKENSIS or NSIS_HOME")
        return 2
    folder = Path(tempfile.mkdtemp(prefix="volundex-setup-"))
    failed = 0

    def run(setup, *args):
        return subprocess.run([str(setup), *args]).returncode

    def case(name, got, want):
        nonlocal failed
        failed += got != want
        print(f"{'PASS' if got == want else 'FAIL'}  {name}" + ("" if got == want else f"\n      expected {want}\n      got      {got}"))

    try:
        old, new = build(makensis, folder, "1.0.0", OLD), build(makensis, folder, "1.0.1", NEW)
        wipe()
        case("a first install makes one entry", (run(old), *state()), (0, {OLD: "1.0.0"}, "1.0.0"))
        case("the same version again keeps one entry", (run(old), *state()), (0, {OLD: "1.0.0"}, "1.0.0"))
        case("an upgrade replaces the old entry", (run(new), *state()), (0, {NEW: "1.0.1"}, "1.0.1"))

        wipe(), run(old)
        case("another folder is refused, nothing changes", (run(new, f"/D={folder / 'other'}"), *state()), (1638, {OLD: "1.0.0"}, "1.0.0"))

        with winreg.OpenKey(HKCU, APPS + "\\" + OLD, 0, winreg.KEY_WRITE) as k:
            winreg.SetValueEx(k, "WindowsInstaller", 0, winreg.REG_DWORD, 1)
        case("an entry of the MSI is refused, nothing changes", (run(new), *state()), (1638, {OLD: "1.0.0"}, "1.0.0"))

        wipe(), run(old)
        winreg.CloseKey(winreg.CreateKey(HKCU, APPS + "\\" + OLD + r"\Someone else"))
        rc, (entries, _) = run(new), state()
        case("an old entry with foreign data is never deleted", (rc, OLD in entries), (1603, True))
    finally:
        wipe()
        shutil.rmtree(folder, ignore_errors=True)
    print(f"check_setup_upgrade: {6 - failed} passed, {failed} failed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
