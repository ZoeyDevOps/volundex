#!/usr/bin/env python3
"""Volundex - gives every reader damaged input and looks for crashes.

    python tools/fuzz.py --bin build-fuzz/fuzz_readers.exe --exe build/volundex.exe
    python tools/fuzz.py --bin build-linux-fuzz/fuzz_readers --exe build-linux/volundex --seconds 600

First build the test program with Clang:

    cmake -S . -B build-fuzz -G Ninja -DVOLUNDEX_FUZZ=ON      (Linux: -S linux)
    ninja -C build-fuzz fuzz_readers

This script makes a good starting file for each reader and then runs all of them at the
same time. libFuzzer changes those files millions of times and keeps every change that
reaches new code. AddressSanitizer and UndefinedBehaviorSanitizer watch every step.

The exit code is 0 when no reader crashed, read outside its memory, hung or used too much
memory. Otherwise the input that did it is kept in the work folder. tests/fuzz/found holds
the inputs of defects that are fixed; they run first, every time.
"""
from __future__ import annotations

import argparse
import gzip
import io
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import zipfile
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
FOUND = ROOT / "tests" / "fuzz" / "found"
IMAGES = ROOT / "tests" / "fuzz" / "images"
# Longest input, and the words that mean something to the reader.
TARGETS = {
    "snapshot": (4096, []),
    "zip": (8192, ["PK\\x01\\x02", "PK\\x03\\x04", "PK\\x05\\x06", "PK\\x06\\x06", "PK\\x06\\x07"]),
    "inflate": (4096, []),
    "metadata": (16384, ["Exif\\x00\\x00", "/Info", "/Author", "/Title", "trailer", "startxref", "ID3",
                         "TPE1", "TIT2", "docProps/core.xml", "dc:creator", "II*\\x00", "MM\\x00*"]),
    "content": (16384, ["BT", "ET", "Tj", "TJ", "stream", "endstream", "/FlateDecode", "word/document.xml",
                        "<w:t>", "{\\\\rtf1", "\\\\u8364?", "&#x20AC;"]),
    "xml": (4096, ["<folder", "<file", "</folder>", "<meta", "size=\\\"", "attrs=\\\"", "&amp;", "&#x41;"]),
    "config": (2048, ["\\\"path\\\"", "\\\"excludes\\\"", "\\\"engine\\\"", "\\\"schedule\\\"", "\\\"exports\\\"",
                      "\\\"version\\\"", "//", "\\\\u0000", "true", "null", "1e999"]),
    "query": (512, ["name:", "size:", "ext:", "age:", "group:", "regex:", "glob:", "path:", "attrs:", " and ",
                    " or ", " not ", ">=", "!=", "Video files"]),
    "pattern": (512, ["(?:", "[^", "[[:alpha:]]", "\\\\b", "\\\\W", "{2,3}", "{4,}", "*?", "|", "\\\\u00e9", "\\x0a"]),
    "http": (4096, ["GET ", "HTTP/1.1", "Content-Length:", "Transfer-Encoding: chunked", "Cookie:",
                    "%00", "%2e%2e%2f", "\\x0d\\x0a"]),
    "usn": (4096, []),
    "image": (2048, []),
}


def seeds(target: str, exe: Path | None, tmp: Path) -> list[bytes]:
    z = io.BytesIO()
    with zipfile.ZipFile(z, "w", zipfile.ZIP_DEFLATED) as a:
        a.writestr("[Content_Types].xml", "<Types/>")
        a.writestr("docProps/core.xml", "<cp:coreProperties><dc:creator>Ann</dc:creator>"
                                        "<dc:title>Plan</dc:title></cp:coreProperties>")
        a.writestr("word/document.xml", "<w:document><w:p><w:t>an invoice for you</w:t></w:p></w:document>")
        a.writestr("folder/b.bin", bytes(range(256)) * 4, zipfile.ZIP_STORED)
    office = z.getvalue()
    pdf = (b"%PDF-1.4\n1 0 obj<</Title(Plan)/Author(Ann)/CreationDate(D:20260102)>>endobj\n"
           b"2 0 obj<</Length 30>>stream\nBT (an invoice for you) Tj ET\nendstream endobj\n"
           b"trailer<</Info 1 0 R>>\nstartxref\n9\n%%EOF")
    jpg = (b"\xff\xd8\xff\xe1\x00\x4eExif\0\0II*\0\x08\0\0\0\x02\0"
           b"\x0f\x01\x02\0\x06\0\0\0\x26\0\0\0\x10\x01\x02\0\x08\0\0\0\x2c\0\0\0\0\0\0\0"
           b"Canon\0EOS R5\0\0" + bytes(26) + b"\xff\xd9")
    mp3 = b"ID3\x03\0\0\0\0\0\x20TPE1\0\0\0\x04\0\0\0AnnTIT2\0\0\0\x05\0\0\0Plan" + bytes(8)
    if target == "zip":
        return [office]
    if target == "inflate":
        out = []
        for level in (0, 6, 9):
            c = zlib.compressobj(level, zlib.DEFLATED, -15)
            out.append(c.compress(b"the same words, the same words, and a few more " * 9) + c.flush())
        return out
    if target == "metadata":
        return [bytes([k]) + v for k, v in ((0, office), (2, pdf), (3, jpg), (4, mp3))]
    if target == "content":
        rtf = b"{\\rtf1\\ansi an \\b invoice\\b0  for \\u8364?you}"
        return [bytes([k]) + v for k, v in ((0, b"an invoice for you"), (1, office), (2, pdf),
                                            (3, b"<p>an &amp; invoice&#x21;</p>"), (4, rtf))]
    if target == "query":
        return [b'name:glob:*.txt and size:>=1K', b'group:Video files or not ext:=jpg', b'age:>30d attrs:h',
                b'(path:regex:"a+b" or name:contains:x) and depth:<4', b'mtime:<2024-01-01']
    if target == "pattern":
        return [b"^(IMG|DSC)_[0-9]{4}\\.jpe?g$\nIMG_2026.jpg", b"(a*)*(b|[^c-e])+?\\b\naaaab c", "é.?\\w\ncafés".encode()]
    if target == "http":
        return [b"GET /api/v1/scans/1/tree?node=0&depth=2&q=%C3%A9 HTTP/1.1\r\nHost: 127.0.0.1:8080\r\n"
                b"Cookie: a=b\r\nAccept-Encoding: gzip;q=0.5\r\n\r\n",
                b"POST /api/v1/scans HTTP/1.1\r\nHost: localhost\r\nContent-Length: 12\r\n\r\n{\"path\":\"C\"}"]
    if target == "config":
        return [b'{"version":1,"path":"C:\\\\Data","engine":"auto","excludes":["*.tmp"],"threads":4}',
                b'{"version":1,"targets":["C:\\\\A"],"exports":[{"format":"csv","out":"C:\\\\o.csv"}]}',
                b'# list\r\n"C:\\Data"\r\nD:\\\r\n', b'{"read-only":true,"eventlog":false} // note']
    if target == "usn":
        name = "file.txt".encode("utf-16le")
        length = (60 + len(name) + 7) & ~7
        rec = struct.pack("<IHHQQqqIIIIHH", length, 2, 0, 40, 5, 0, 132000000000000000, 0x100, 0, 0, 32,
                          len(name), 60) + name
        return [struct.pack("<q", 4096) + rec.ljust(length, b"\0") * 3]
    if target == "image":
        return [bytes([k, 1]) for k in range(3)] + [bytes([k, 1, 0, 8 * j, 0, 3, 1, 2, 3, 4]) for k in range(3)
                                                    for j in range(8)]
    # A real index and a real report, written by the program itself.
    if exe is None:
        return []
    data = tmp / "data"
    (data / "a folder" / "deep").mkdir(parents=True, exist_ok=True)
    (data / "a.txt").write_text("hello")
    (data / "a folder" / "deep" / "b.bin").write_bytes(bytes(9000))
    index, report = tmp / "s.volundex", tmp / "s.xml"
    steps = [["scan", data, "--snapshot", index], ["export", index, "--format", "xml", "--out", report]]
    for step in steps[:1] if target == "snapshot" else steps:
        r = subprocess.run([str(exe), *map(str, step)], capture_output=True,
                           env={**os.environ, "VOLUNDEX_DATA_DIR": str(tmp / "own")})
        if not Path(step[-1]).exists():
            sys.exit(f"fuzz: could not make a starting file for {target}: "
                     + (r.stderr or r.stdout).decode("utf-8", "replace")[-300:])
    return [Path(steps[0 if target == "snapshot" else 1][-1]).read_bytes()]


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--bin", required=True, type=Path, help="fuzz_readers, built with -DVOLUNDEX_FUZZ=ON")
    ap.add_argument("--exe", type=Path, help="volundex, to write a good index and a good report")
    ap.add_argument("--seconds", type=int, default=60, help="time for each reader (default 60)")
    ap.add_argument("--targets", default="", help="comma-separated; default: every reader of this system")
    ap.add_argument("--jobs", type=int, default=max(1, (os.cpu_count() or 2) // 2),
                    help="readers at the same time (default: half the processors, so the computer stays usable)")
    ap.add_argument("--work", type=Path, help="keep the inputs here and go on from them next time")
    a = ap.parse_args()
    fuzz = a.bin.resolve()
    known = subprocess.run([str(fuzz)], capture_output=True, text=True,
                           env={**os.environ, "VOLUNDEX_FUZZ_TARGET": ""}).stderr.split(":")[-1].split()
    if not known:
        sys.exit(f"fuzz: {fuzz} does not start")
    want = [t for t in a.targets.split(",") if t] or [t for t in TARGETS if t in known]
    work = (a.work or Path(tempfile.mkdtemp(prefix="volundex-fuzz-"))).resolve()
    images = work / "images"
    images.mkdir(parents=True, exist_ok=True)
    for f in sorted(IMAGES.glob("*.gz")) if "image" in want else []:
        (images / f.stem).write_bytes(gzip.decompress(f.read_bytes()))
    limit = max(1, a.jobs)
    waiting, running, bad = list(want), {}, 0
    start = {t: seeds(t, a.exe.resolve() if a.exe else None, made(work / "scratch" / t)) for t in want}
    print(f"{len(want)} readers, {a.seconds} s each, {min(limit, len(want))} at a time; work folder {work}")
    while waiting or running:
        while waiting and len(running) < limit:
            t = waiting.pop(0)
            size, words = TARGETS[t]
            corpus, crash, scratch = (work / d / t for d in ("corpus", "crash", "scratch"))
            for d in (corpus, crash, scratch):
                d.mkdir(parents=True, exist_ok=True)
            for i, s in enumerate(start[t]):
                (corpus / f"seed-{i}").write_bytes(s)
            for f in sorted((FOUND / t).glob("*")) if (FOUND / t).is_dir() else []:
                shutil.copy(f, corpus / f"found-{f.name}")
            words_file = scratch / "words"
            words_file.write_text("".join(f'"{w}"\n' for w in words))
            env = {**os.environ, "VOLUNDEX_FUZZ_TARGET": t, "VOLUNDEX_FUZZ_SCRATCH": str(scratch),
                   "VOLUNDEX_FUZZ_IMAGES": str(images), "VOLUNDEX_DATA_DIR": str(scratch / "own"),
                   "ASAN_OPTIONS": "allocator_may_return_null=1:detect_leaks=0",
                   "UBSAN_OPTIONS": "print_stacktrace=1"}
            log = open(work / f"{t}.log", "wb")
            running[t] = (subprocess.Popen(
                [str(fuzz), str(corpus), *([f"-dict={words_file}"] if words else []), f"-max_len={size}",
                 f"-max_total_time={a.seconds}", "-timeout=20", "-rss_limit_mb=2048", "-print_final_stats=1",
                 f"-artifact_prefix={crash}{os.sep}"],
                stdout=log, stderr=subprocess.STDOUT, env=env, cwd=scratch), log)
        time.sleep(0.5)
        for t, (p, log) in list(running.items()):
            if p.poll() is None:
                continue
            log.close()
            del running[t]
            text = (work / f"{t}.log").read_text("utf-8", "replace")
            runs = re.search(r"number_of_executed_units: *(\d+)", text)
            cov = re.findall(r"cov: (\d+)", text)
            ok = p.returncode == 0 and runs is not None
            bad += not ok
            print(f"  {'PASS' if ok else 'FAIL'}  {t:9} {int(runs.group(1)) if runs else 0:>12,} inputs, "
                  f"{cov[-1] if cov else '?'} places in the code reached")
            if not ok:
                hit = re.search(r"(ERROR: |runtime error: |SUMMARY: ).*", text)
                print(f"        {hit.group(0)[:200] if hit else f'exit code {p.returncode}'}\n"
                      f"        input: {crash_of(work, t)}   log: {work / (t + '.log')}")
    print(f"fuzz: {len(want) - bad} of {len(want)} readers passed")
    if not bad and not a.work:
        shutil.rmtree(work, ignore_errors=True)
    return 1 if bad else 0


def made(folder: Path) -> Path:
    folder.mkdir(parents=True, exist_ok=True)
    return folder


def crash_of(work: Path, target: str) -> str:
    files = sorted((work / "crash" / target).glob("*"), key=lambda f: f.stat().st_mtime)
    return str(files[-1]) if files else "none saved"


if __name__ == "__main__":
    sys.exit(main())
