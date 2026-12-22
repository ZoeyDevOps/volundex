"""Exercise concurrent folder-open errors on Windows without modifying ACLs."""
import argparse
import ctypes
from ctypes import wintypes
from pathlib import Path
import os
import re
import subprocess
import tempfile


def check(exe: Path) -> None:
    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    open_dir = kernel.CreateFileW
    open_dir.restype = wintypes.HANDLE
    open_dir.argtypes = [wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD,
                         wintypes.LPVOID, wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE]
    close = kernel.CloseHandle
    close.argtypes = [wintypes.HANDLE]
    invalid = wintypes.HANDLE(-1).value

    with tempfile.TemporaryDirectory(prefix="volundex-contention-") as work:
        root = Path(work) / "tree"
        root.mkdir()
        env = dict(os.environ, LOCALAPPDATA=work, VOLUNDEX_NO_HISTORY="1")

        def run(*args, expected=0):
            proc = subprocess.run([exe, *args, "--engine", "walk", "--no-history"],
                                  capture_output=True, encoding="utf-8", errors="replace",
                                  env=env, timeout=60)
            text = proc.stdout + proc.stderr
            if proc.returncode != expected:
                raise RuntimeError(f"exit {proc.returncode}, expected {expected}: {text[:300]}")
            return text

        def verify(threads, repeats, locked):
            text = run("bench", root, "--threads", str(threads), "--repeat", str(repeats))
            rows = re.findall(r"sample \d+: files=(\d+) folders=(\d+) bytes=(\d+) "
                              r"unreadable=(\d+) depth_stops=(\d+)", text)
            target = (str((256 - locked) * 8), "256", "0", str(locked), "0")
            if rows != [target] * repeats:
                raise RuntimeError(f"{threads} workers: expected {target}, got {rows}")
            print(f"threads={threads}, {repeats} repeats, {target[0]} files, {locked} unreadable")

        handles = []
        try:
            for i in range(256):
                folder = root / f"folder-{i}"
                folder.mkdir()
                for j in range(8):
                    (folder / f"entry-{j}").touch()
                if i % 4 == 0:
                    # FILE_LIST_DIRECTORY, no sharing, OPEN_EXISTING, BACKUP_SEMANTICS
                    handle = open_dir(str(folder), 1, 0, None, 3, 0x02000000, None)
                    if handle == invalid:
                        raise ctypes.WinError(ctypes.get_last_error())
                    handles.append(handle)
            for threads in (1, 8, 32):
                verify(threads, 10, len(handles))
            error = run("scan", root / "folder-0", expected=1)
            if "Windows error 32" not in error or "Done in" in error:
                raise RuntimeError("Locked root must report a sharing violation without a total")
        finally:
            for handle in handles:
                close(handle)
        verify(32, 3, 0)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", type=Path, required=True)
    check(parser.parse_args().exe.resolve(strict=True))
