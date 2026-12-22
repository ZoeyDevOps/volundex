#!/usr/bin/env python3
"""Check Control Flow Guard metadata in 64-bit Windows PE executables.

Reads IMAGE_LOAD_CONFIG_DIRECTORY64 from each PE file (PE32+, magic 0x20B),
prints the GuardFlags / GuardCFFunctionCount and reports PASS when the CFG
function table is present: (GuardFlags & 0x400) != 0 and count > 0.

Stdlib only, Python 3.8+.

Usage:
    python3 tools/check_pe_hardening.py
    python3 tools/check_pe_hardening.py build-cli/volundex.exe build2/volundex.exe
    python3 tools/check_pe_hardening.py --exe build2/volundex.exe

With no paths, build-cli/volundex.exe under the repository root is checked.
Exit status is 0 only if every file passes.

Layouts used (PE/COFF spec, IMAGE_LOAD_CONFIG_DIRECTORY64):
    Size                               +0x00   (DWORD)
    SecurityCookie                     +0x58   (QWORD)
    GuardCFCheckFunctionPointer        +0x70   (QWORD)
    GuardCFDispatchFunctionPointer     +0x78   (QWORD)
    GuardCFFunctionTable               +0x80   (QWORD)
    GuardCFFunctionCount               +0x88   (QWORD)
    GuardFlags                         +0x90   (DWORD)
The data directory for the load config is index 10; its entry holds an RVA
and a size, so the RVA is translated through the section table to a file
offset before reading.  SecurityCookie sits at 0x58 because EditList at
+0x54 is a DWORD in the 64-bit structure (it would otherwise be misaligned).
"""

import argparse
import hashlib
import struct
import sys
from pathlib import Path

CF_FUNCTION_TABLE_PRESENT = 0x400

# IMAGE_LOAD_CONFIG_DIRECTORY64 field offsets that this script reads.
OFF_SIZE = 0x00
OFF_SECURITY_COOKIE = 0x58
OFF_GUARD_CF_CHECK = 0x70
OFF_GUARD_CF_DISPATCH = 0x78
OFF_GUARD_CF_TABLE = 0x80
OFF_GUARD_CF_COUNT = 0x88
OFF_GUARD_FLAGS = 0x90
LOAD_CONFIG_MIN_SIZE = OFF_GUARD_FLAGS + 4  # 0x94

# IMAGE_OPTIONAL_HEADER64 offsets.
OPT_MAGIC_OFF = 0x00
OPT_NUMBER_OF_RVA_AND_SIZES_OFF = 0x6C
OPT_DATA_DIRECTORIES_OFF = 0x70
PE32_PLUS_MAGIC = 0x20B
LOAD_CONFIG_DIR_INDEX = 10
# Fields needed from the optional header before the data directories.
OPT_HEADER_MIN_SIZE = 0x70 + (LOAD_CONFIG_DIR_INDEX + 1) * 8


class PeError(Exception):
    """Raised when a file cannot be parsed as a PE32+ image with a load config."""


def _u16(data, off):
    return struct.unpack_from("<H", data, off)[0]


def _u32(data, off):
    return struct.unpack_from("<I", data, off)[0]


def _u64(data, off):
    return struct.unpack_from("<Q", data, off)[0]


def _need(data, off, size, what):
    if off < 0 or size < 0 or off + size > len(data):
        raise PeError("%s at 0x%X..0x%X lies outside the file" % (what, off, off + size))


def _sections(data, pe_off, n_sections, opt_size):
    """Return (name, virtual_address, virtual_size, raw_size, raw_pointer) tuples."""
    sec_off = pe_off + 24 + opt_size
    _need(data, sec_off, n_sections * 40, "section table")
    sections = []
    for i in range(n_sections):
        base = sec_off + i * 40
        raw = data[base:base + 8].split(b"\0", 1)[0].decode("ascii", "replace")
        v_size = _u32(data, base + 8)
        v_addr = _u32(data, base + 12)
        raw_size = _u32(data, base + 16)
        raw_ptr = _u32(data, base + 20)
        sections.append((raw, v_addr, v_size, raw_size, raw_ptr))
    return sections


def _rva_to_offset(rva, sections):
    for name, v_addr, v_size, raw_size, raw_ptr in sections:
        span = max(v_size, raw_size)
        if v_addr <= rva < v_addr + span:
            delta = rva - v_addr
            if delta >= raw_size:
                raise PeError(
                    "RVA 0x%X maps to %s+0x%X but that section has no file data "
                    "(raw size 0x%X)" % (rva, name, delta, raw_size)
                )
            return raw_ptr + delta
    raise PeError("RVA 0x%X is not inside any section" % rva)


def inspect_pe(path):
    """Parse a PE32+ file and return a dict of load-config hardening values."""
    try:
        data = Path(path).read_bytes()
    except OSError as exc:
        raise PeError("cannot read file: %s" % exc)

    size = len(data)
    if size < 0x40 or data[:2] != b"MZ":
        raise PeError("not an executable: missing MZ header")
    pe_off = _u32(data, 0x3C)
    _need(data, pe_off, 24, "PE header")
    if data[pe_off:pe_off + 4] != b"PE\0\0":
        raise PeError("missing PE signature at e_lfanew=0x%X" % pe_off)

    n_sections = _u16(data, pe_off + 6)
    opt_size = _u16(data, pe_off + 20)
    opt_off = pe_off + 24
    _need(data, opt_off, 2, "optional header")
    magic = _u16(data, opt_off)
    if magic != PE32_PLUS_MAGIC:
        raise PeError(
            "unsupported optional header magic 0x%X (expected 0x20B, PE32+)" % magic
        )
    if opt_size < OPT_HEADER_MIN_SIZE:
        raise PeError("optional header too small (%d bytes)" % opt_size)
    _need(data, opt_off, OPT_HEADER_MIN_SIZE, "optional header")

    n_rva = _u32(data, opt_off + OPT_NUMBER_OF_RVA_AND_SIZES_OFF)
    if n_rva <= LOAD_CONFIG_DIR_INDEX:
        raise PeError("optional header has only %d data directories" % n_rva)
    dd_off = opt_off + OPT_DATA_DIRECTORIES_OFF + LOAD_CONFIG_DIR_INDEX * 8
    lc_rva = _u32(data, dd_off)
    lc_size = _u32(data, dd_off + 4)
    if lc_rva == 0 or lc_size == 0:
        raise PeError("no load config directory (data directory 10 is empty)")

    sections = _sections(data, pe_off, n_sections, opt_size)
    lc_off = _rva_to_offset(lc_rva, sections)
    _need(data, lc_off, max(lc_size, LOAD_CONFIG_MIN_SIZE), "load config directory")
    if lc_size < LOAD_CONFIG_MIN_SIZE:
        raise PeError(
            "load config size 0x%X is too small for GuardFlags at +0x90"
            % lc_size
        )

    struct_size = _u32(data, lc_off + OFF_SIZE)
    flags = _u32(data, lc_off + OFF_GUARD_FLAGS)
    count = _u64(data, lc_off + OFF_GUARD_CF_COUNT)
    cookie = _u64(data, lc_off + OFF_SECURITY_COOKIE)
    check_fn = _u64(data, lc_off + OFF_GUARD_CF_CHECK)
    dispatch_fn = _u64(data, lc_off + OFF_GUARD_CF_DISPATCH)
    table = _u64(data, lc_off + OFF_GUARD_CF_TABLE)

    cfg_table = (flags & CF_FUNCTION_TABLE_PRESENT) != 0 and count > 0
    return {
        "path": str(path),
        "size": size,
        "sha256": hashlib.sha256(data).hexdigest(),
        "load_config_rva": lc_rva,
        "load_config_size": lc_size,
        "struct_size": struct_size,
        "guard_flags": flags,
        "guard_cf_function_count": count,
        "guard_cf_check_function_pointer": check_fn,
        "guard_cf_dispatch_function_pointer": dispatch_fn,
        "guard_cf_function_table": table,
        "security_cookie": cookie,
        "pass": cfg_table,
    }


def _print_result(r):
    print(r["path"])
    print("  size: %d bytes" % r["size"])
    print("  sha256: %s" % r["sha256"])
    print(
        "  load config: rva 0x%X, directory size 0x%X, struct Size 0x%X"
        % (r["load_config_rva"], r["load_config_size"], r["struct_size"])
    )
    print("  GuardFlags: 0x%X" % r["guard_flags"])
    print("  GuardCFFunctionCount: %d" % r["guard_cf_function_count"])
    print("  GuardCFCheckFunctionPointer: 0x%X" % r["guard_cf_check_function_pointer"])
    print(
        "  GuardCFDispatchFunctionPointer: 0x%X"
        % r["guard_cf_dispatch_function_pointer"]
    )
    print("  GuardCFFunctionTable: 0x%X" % r["guard_cf_function_table"])
    print("  SecurityCookie: 0x%X" % r["security_cookie"])
    print(
        "  CFG function table present (GuardFlags & 0x400 and count > 0): %s"
        % ("PASS" if r["pass"] else "FAIL")
    )


def main(argv=None):
    repo_root = Path(__file__).resolve().parent.parent
    default_exe = repo_root / "build-cli" / "volundex.exe"

    parser = argparse.ArgumentParser(
        description="Check Control Flow Guard metadata in PE32+ executables."
    )
    parser.add_argument(
        "paths",
        nargs="*",
        metavar="PATH",
        help="PE files to check (default: build-cli/volundex.exe in the repo root)",
    )
    parser.add_argument(
        "--exe",
        action="append",
        dest="exe",
        metavar="PATH",
        help="PE file to check; may be given more than once",
    )
    args = parser.parse_args(argv)

    paths = [Path(p) for p in (args.exe or [])] + [Path(p) for p in args.paths]
    if not paths:
        paths = [default_exe]

    ok = True
    for i, path in enumerate(paths):
        if i:
            print()
        try:
            result = inspect_pe(path)
        except PeError as exc:
            print("%s" % path)
            print("  ERROR: %s" % exc)
            print("  CFG function table present (GuardFlags & 0x400 and count > 0): FAIL")
            ok = False
            continue
        _print_result(result)
        ok = ok and result["pass"]
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
