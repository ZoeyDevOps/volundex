#!/usr/bin/env python3
"""Check or set Volundex's public repository URL (review O55-01).

Until the project has a public home, its publisher-facing files carry the
placeholder ``https://github.com/<owner>/volundex``. Signing a release with that
placeholder would put the publisher's name on dead Help/About links in
Settings > Apps and on a security policy with no working intake, so:

  python tools/publisher_url.py --check
      exit 0 when no live file carries the placeholder, 1 (listing every
      file:line) when one does. deployment/Release.ps1 -Sign runs this as a
      gate; unsigned builds only print it as a note.

  python tools/publisher_url.py --set https://github.com/OWNER/volundex
      writes the URL into installer/publisher.json (which build-installers.ps1
      passes to both installers) and replaces the placeholder prefix in
      README.md, CHANGELOG.md and SECURITY.md, then runs --check.

Historical review documents under docs/ quote the placeholder as evidence and
are deliberately not touched.
"""
from __future__ import annotations

import argparse
import json
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SETTING = ROOT / "installer" / "publisher.json"
PLACEHOLDER = "https://github.com/<owner>/volundex"
# Files whose text is published with the release or shown to its users.
LIVE_FILES = ("README.md", "docs/GUIDE.md", "CHANGELOG.md", "SECURITY.md", "installer/publisher.json")
MARKERS = ("<owner>", "&lt;owner&gt;")
URL_RE = re.compile(r"^https://[A-Za-z0-9.-]+(/[A-Za-z0-9._~%!$&'()*+,;=:@-]+)*$")


def read_setting() -> dict:
    return json.loads(SETTING.read_text(encoding="utf-8"))


def check() -> int:
    hits = []
    for rel in LIVE_FILES:
        path = ROOT / rel
        if not path.is_file():
            hits.append(f"{rel}: missing")
            continue
        for n, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
            if any(m in line for m in MARKERS):
                hits.append(f"{rel}:{n}: {line.strip()[:120]}")
    url = read_setting().get("repository_url", "")
    if hits:
        print("publisher_url: the <owner> placeholder is still present "
              f"({len(hits)} line(s)); set the real URL with --set before signing:")
        for h in hits:
            print("  " + h)
        return 1
    if not URL_RE.match(url):
        print(f"publisher_url: installer/publisher.json repository_url {url!r} is not an https URL")
        return 1
    print(f"publisher_url: OK - repository_url {url}; no placeholder in {', '.join(LIVE_FILES)}")
    return 0


def set_url(url: str) -> int:
    url = url.rstrip("/")
    if not URL_RE.match(url) or any(m in url for m in MARKERS):
        print(f"publisher_url: {url!r} is not a plain https URL", file=sys.stderr)
        return 2
    setting = read_setting()
    setting["repository_url"] = url
    SETTING.write_text(json.dumps(setting, indent=2, ensure_ascii=True) + "\n", encoding="utf-8")
    for rel in LIVE_FILES:
        if rel == "installer/publisher.json":
            continue
        path = ROOT / rel
        raw = path.read_bytes()
        text = raw.decode("utf-8")
        new = text.replace(PLACEHOLDER, url)
        if new != text:
            # Keep the file's own line endings: replace in the decoded text only.
            path.write_bytes(new.encode("utf-8"))
            print(f"publisher_url: {rel}: {text.count(PLACEHOLDER)} placeholder(s) replaced")
    return check()


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    g = ap.add_mutually_exclusive_group(required=True)
    g.add_argument("--check", action="store_true", help="fail while the <owner> placeholder remains")
    g.add_argument("--set", metavar="URL", help="write the real repository URL everywhere")
    g.add_argument("--print", action="store_true", help="print the configured repository_url")
    args = ap.parse_args(argv)
    if args.print:
        print(read_setting().get("repository_url", ""))
        return 0
    if args.set:
        return set_url(args.set)
    return check()


if __name__ == "__main__":
    sys.exit(main())
