#!/usr/bin/env python3
"""Generate installer/License.rtf from the repository LICENSE file.

Wraps the Apache-2.0 text in a minimal but valid RTF document (Arial 9 pt,
scrolling-friendly) for the WiX WixUILicenseRtf variable and for reference.
The text is escaped programmatically; nothing is typed by hand.

Usage: python3 installer/tools/make_license_rtf.py
"""
from __future__ import annotations

import sys
from pathlib import Path


def rtf_escape(text: str) -> str:
    out: list[str] = []
    for ch in text:
        if ch in "\\{}":
            out.append("\\" + ch)
        elif ch == "\t":
            out.append("\\tab ")
        elif ch == "\n":
            out.append("\\par\n")
        elif ch == "\r":
            continue
        elif ord(ch) < 128:
            out.append(ch)
        else:
            # RTF unicode escape; signed 16-bit code unit + fallback char.
            code = ord(ch)
            if code > 0xFFFF:
                code -= 0x10000
                hi = 0xD800 + (code >> 10)
                lo = 0xDC00 + (code & 0x3FF)
                out.append(f"\\u{hi if hi < 32768 else hi - 65536}?\\u{lo if lo < 32768 else lo - 65536}?")
            else:
                out.append(f"\\u{code if code < 32768 else code - 65536}?")
    return "".join(out)


def main() -> int:
    root = Path(__file__).resolve().parents[2]  # repo root
    license_path = root / "LICENSE"
    if not license_path.is_file():
        print(f"error: {license_path} not found", file=sys.stderr)
        return 1

    body = license_path.read_text(encoding="utf-8")
    header = "Apache License 2.0\n\n"
    text = rtf_escape(header + body)

    rtf = (
        r"{\rtf1\ansi\ansicpg1252\deff0"
        r"{\fonttbl{\f0\fswiss\fcharset0 Arial;}}"
        r"\viewkind4\uc1\pard\f0\fs18 "
        + text
        + "}\n"
    )

    out = root / "installer" / "License.rtf"
    out.write_text(rtf, encoding="ascii", newline="\n")
    print(f"wrote {out} ({out.stat().st_size} bytes from {license_path.stat().st_size} bytes of licence text)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
