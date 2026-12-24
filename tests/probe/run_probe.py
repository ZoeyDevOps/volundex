"""Moves files of many sizes to the Recycle Bin of the virtual disk, with a few sets of flags."""
import os, subprocess as sp, sys, winreg
from pathlib import Path
exe, vhd, drive = sys.argv[1:4]
assert Path(vhd + ".disposable").read_text() == "DISPOSABLE-VOLUNDEX-TEST-VM"
root = drive + ":\\"
assert "VOLUNDEX-TEST" in sp.run(["cmd", "/c", "vol", drive + ":"], capture_output=True, text=True).stdout
MB = 1 << 20
NOW = 0x40 | 0x80000 | 0x100000 | 0x10 | 0x4 | 0x400 | 0x2000   # what the program uses
SETS = {"as in 1.1.0": NOW, "+ WANTNUKEWARNING": NOW | 0x4000, "- NOCONFIRMATION": NOW & ~0x10,
        "- NOCONFIRMATION + WANTNUKEWARNING": (NOW & ~0x10) | 0x4000}
def run(*a, t=20):
    try:
        r = sp.run([exe, *a], capture_output=True, text=True, timeout=t)
        return (r.stdout + r.stderr).strip()
    except sp.TimeoutExpired as e:
        return "TIMEOUT (a window is open?) " + ((e.stdout or b"").decode(errors="replace")).strip()
def info(): print("  ", run("info", root), flush=True)
def make(name, size, folder=False):
    p = Path(root) / "probe" / name
    p.parent.mkdir(exist_ok=True)
    if folder:
        p.mkdir(); f = p / "big.bin"
    else: f = p
    f.touch()
    sp.run(["fsutil", "sparse", "setflag", str(f)], check=True, capture_output=True)
    if size: sp.run(["fsutil", "file", "seteof", str(f), str(size)], check=True, capture_output=True)
    return p
def empty(): sp.run(["powershell", "-NoProfile", "-Command", f"Clear-RecycleBin -DriveLetter {drive} -Force -ErrorAction SilentlyContinue"])
total = int(run("info", root).split("total=")[1].split()[0])
print("the disk has", total, "MB. Before anything else:"); info()
for label, flags in SETS.items():
    print(f"\n=== {label} (0x{flags:X})", flush=True)
    for pct in (1, 4, 6, 9, 11, 30, 60, 99, 120):
        p = make(f"f{pct}", total * MB * pct // 100)
        print(f"{pct:4}% {total*pct//100:6} MB", run("move", hex(flags), str(p)), flush=True)
        if pct in (1, 120): info()
        if p.exists(): p.unlink()
        empty()
print("\n=== a folder with one file in it, as in 1.1.0", flush=True)
for pct in (4, 11, 60, 120):
    p = make(f"d{pct}", total * MB * pct // 100, True)
    print(f"{pct:4}%", run("move", hex(NOW), str(p)), "| left:", [str(x.relative_to(root)) for x in p.rglob("*")] if p.exists() else None, flush=True)
    sp.run(["cmd", "/c", "rd", "/s", "/q", str(p)], capture_output=True)
    empty()
print("\n=== the bin already holds 6%, then 6% more", flush=True)
for k in (1, 2):
    p = make(f"g{k}", total * MB * 6 // 100)
    print(k, run("move", hex(NOW), str(p)), flush=True); info()
empty()
base = r"Software\Microsoft\Windows\CurrentVersion\Explorer\BitBucket\Volume"
try:
    with winreg.OpenKey(winreg.HKEY_CURRENT_USER, base) as k:
        i = 0
        while True:
            try: sub = winreg.EnumKey(k, i)
            except OSError: break
            i += 1
            with winreg.OpenKey(k, sub) as s:
                vals = []
                j = 0
                while True:
                    try: n, v, _ = winreg.EnumValue(s, j)
                    except OSError: break
                    vals.append((n, v)); j += 1
            print("registry", sub, vals)
except FileNotFoundError: print("registry: no", base)
print("\n=== with a size of 100 MB set by hand, as in the bin's properties", flush=True)
vol = sp.run(["mountvol", root, "/L"], capture_output=True, text=True).stdout.strip()
guid = vol[vol.index("{"):vol.index("}") + 1]
with winreg.CreateKey(winreg.HKEY_CURRENT_USER, base + "\\" + guid) as k:
    winreg.SetValueEx(k, "MaxCapacity", 0, winreg.REG_DWORD, 100); winreg.SetValueEx(k, "NukeOnDelete", 0, winreg.REG_DWORD, 0)
info()
for mb in (90, 99, 101, 200):
    p = make(f"h{mb}", mb * MB)
    print(mb, "MB", run("move", hex(NOW), str(p)), flush=True)
    if p.exists(): p.unlink()
    empty()
for k in (1, 2):
    p = make(f"i{k}", 60 * MB)
    print("60 MB, number", k, run("move", hex(NOW), str(p)), flush=True); info()
with winreg.CreateKey(winreg.HKEY_CURRENT_USER, base) as k: winreg.DeleteKey(k, guid)
