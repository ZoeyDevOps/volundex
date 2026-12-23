#!/usr/bin/env python3
"""Put the files of web/js/ together the way the build does (cmake/page_script.cmake).

As a module: page_script() returns the text that is served as /app.js.
As a program: writes it to standard output, or checks a file with --same FILE.
"""
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


def parts(web=ROOT / "web"):
    order = (web / "js" / "order.txt").read_text(encoding="utf-8").splitlines()
    return [line for line in order if re.fullmatch(r"[a-z0-9-]+\.js", line)]


def page_script(web=ROOT / "web"):
    names = parts(web)
    text = [(web / "js" / n).read_bytes().decode("utf-8") for n in names]
    return text[0] + "\n(function () {\n'use strict';\n" + "".join("\n" + t for t in text[1:]) + "})();\n"


if __name__ == "__main__":
    data = page_script().encode("utf-8")
    if sys.argv[1:2] == ["--same"]:
        same = Path(sys.argv[2]).read_bytes() == data
        print("the same" if same else "different")
        sys.exit(0 if same else 1)
    sys.stdout.buffer.write(data)
