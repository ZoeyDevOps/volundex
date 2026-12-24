"""Moves files of many sizes to the Recycle Bin of the virtual disk, with a few sets of flags."""
import re, subprocess as sp, sys, winreg
from pathlib import Path
exe, vhd, drive = sys.argv[1:4]
assert Path(vhd + ".disposable").read_text() == "DISPOSABLE-VOLUNDEX-TEST-VM"
root = drive + ":\\"
assert "VOLUNDEX-TEST" in sp.run(["cmd", "/c", "vol", drive + ":"], capture_output=True, text=True).stdout
MB = 1 << 20
NOW = 0x182454                       # what the program uses
WARN = NOW | 0x4000
n = 0
def text(b): return b.decode(errors="replace") if isinstance(b, bytes) else (b or "")
def run(*a, t=16):
    try:
        r = sp.run([exe, *a], capture_output=True, timeout=t)
        s = text(r.stdout) + text(r.stderr)
    except sp.TimeoutExpired as e: s = "TIMEOUT " + text(e.stdout)
    return re.sub(r"\\\$RECYCLE\.BIN\\S-[-\d]+", r"\\BIN", s.strip().replace("set=0x00000000  ", ""))
def info(): print("    ", run("info", root), flush=True)
def file_of(p, size):
    p.touch()
    sp.run(["fsutil", "sparse", "setflag", str(p)], check=True, capture_output=True)
    if size: sp.run(["fsutil", "file", "seteof", str(p), str(size)], check=True, capture_output=True)
def make(size, folder=0):
    global n
    n += 1
    p = Path(root) / "probe" / f"t{n}"
    p.parent.mkdir(exist_ok=True)
    if folder:
        p.mkdir()
        for i in range(folder): file_of(p / f"f{i}", size // folder)
    else: file_of(p, size)
    return p
def empty(): sp.run(["powershell", "-NoProfile", "-Command", f"Clear-RecycleBin -DriveLetter {drive} -Force -ErrorAction SilentlyContinue"], capture_output=True)
def go(what, how, flags, p, clean=True):
    print(f"{what:34}", run(how, hex(flags), str(p)), "| left:", p.exists(), flush=True)
    if p.exists(): sp.run(["cmd", "/c", "rd /s /q" if p.is_dir() else "del /q", str(p)], capture_output=True)
    if clean: empty()
print("=== a new disk, before and after the first question to Windows")
print(run("registry", root)); info(); print(run("registry", root))
cap = int(re.search(r"MaxCapacity=(\d+)", run("registry", root))[1])
print(f"\n=== exactly at the limit of {cap} MB", flush=True)
for d in (-MB, -1, 0, 1, MB): go(f"limit {d:+}", "move", NOW, make(cap * MB + d))
print("\n=== with WANTNUKEWARNING, windows are closed", flush=True)
for mb in (10, cap + 40, cap * 3): go(f"file {mb} MB", "close", WARN, make(mb * MB))
go(f"folder {cap + 40} MB in 3 files", "close", WARN, make((cap + 40) * MB, 3))
print("\n=== without the flag: a folder", flush=True)
go(f"folder {cap - 40} MB in 3 files", "move", NOW, make((cap - 40) * MB, 3))
go(f"folder {cap + 40} MB in 3 files", "move", NOW, make((cap + 40) * MB, 3))
print("\n=== the bin is filled up", flush=True)
for k in range(3):
    go(f"{cap * 6 // 10} MB, number {k + 1}", "close", WARN, make(cap * MB * 6 // 10), False); info()
empty()
print("\n=== a limit of 100 MB set by hand", flush=True)
vol = sp.run(["mountvol", root, "/L"], capture_output=True, text=True).stdout
key = r"Software\Microsoft\Windows\CurrentVersion\Explorer\BitBucket\Volume" + "\\" + vol[vol.index("{"):vol.index("}") + 1]
def put(name, v):
    with winreg.CreateKey(winreg.HKEY_CURRENT_USER, key) as k: winreg.SetValueEx(k, name, 0, winreg.REG_DWORD, v)
put("MaxCapacity", 100); info()
for mb in (99, 101): go(f"{mb} MB", "close", WARN, make(mb * MB))
print("\n=== the bin turned off", flush=True)
put("NukeOnDelete", 1); info()
go("1 MB, flags of 1.1.0", "move", NOW, make(MB))
go("1 MB, with the warning", "close", WARN, make(MB))
print("\n=== a limit of 0, and no limit at all", flush=True)
put("NukeOnDelete", 0); put("MaxCapacity", 0); info()
go("1 MB", "close", WARN, make(MB))
with winreg.OpenKey(winreg.HKEY_CURRENT_USER, key, 0, winreg.KEY_SET_VALUE) as k: winreg.DeleteValue(k, "MaxCapacity")
print(run("registry", root)); info(); print(run("registry", root))
