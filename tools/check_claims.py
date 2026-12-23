#!/usr/bin/env python3
"""Checks what the pages, the app and the pictures say about deleting.

Version 1.0 could not delete anything, and said so in many places. Since 1.1 an administrator can. This check
fails when an old promise comes back, when a page that has to mention deleting does not, and when a limit
in docs/DELETE.md is not the one in the code.

    python tools/check_claims.py
"""
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

# Promises that are not true any more. "A scan only reads" is still true and does not match.
OLD = re.compile(r"""
      \b(volundex|it|program|app)\s+(only\s+reads|is\s+read[- ]only)\b
    | \b(volundex|it)\s+(never|cannot|can\ never|does\ not|will\ not)\s+(ever\s+)?(deletes?|removes?|moves?\ or|changes?)\s+(anything|(your|a|any|the|scanned)\s+files?|or)\b
    | \bcannot\s+delete,?\s+(move|rename)
    | \bcan\s+never\s+delete\b
    | \bread-only\ by\ construction\b
    | \b(has|there\ is)\s+no\s+(delete|such\ button|function\ to\ delete|clean-?up)\b
    | \bnobody\s+can\s+delete\b
    | \bdeleting\s+is\s+up\s+to\s+you\b
    | \bnothing\s+in\s+it\s+changes\s+the\s+disk\b
    | \b12\s+settings\b
""", re.I | re.X)
# The same promises in the other languages of the app, unless "by itself" follows.
OLD_TRANSLATED = re.compile(r"verwijdert nooit|löscht nie(?! von selbst)|ne supprime jamais|nunca (borra|elimina)(?! por su cuenta)", re.I)
# "Until then Volundex only reads", in the question that turns Admin mode on.
STILL_TRUE = re.compile(r"until then $", re.I)

TEXT = ["README.md", "SECURITY.md", "CONTRIBUTING.md", "CHANGELOG.md", ".github/release-notes.md", "deployment/README.md",
        "installer/README.md", "web/index.html", "brand/make_media.py"]
GLOBS = ["docs/*.md", "docs/media/*.svg", "web/js/*.js", "src/*.cpp", "installer/*.wxs", "installer/*.nsi", "deployment/**/*.md",
         "deployment/**/*.adml", "linux/packaging/*"]
# These pages describe what the program can do to a file, so they have to say that it can delete.
MUST_LINK = ["README.md", "SECURITY.md", "CHANGELOG.md", ".github/release-notes.md", "docs/README.md", "docs/GUIDE.md", "docs/COMPARISON.md",
             "docs/COMPLIANCE.md", "docs/ENTERPRISE-DEPLOYMENT.md", "docs/POLICY.md", "docs/SECURITY-POSTURE.md", "docs/THREAT-MODEL.md",
             "docs/WHY-VOLUNDEX.md", "docs/ARCHITECTURE.md"]


def main():
    bad = []
    files = [ROOT / f for f in TEXT if (ROOT / f).is_file()] + [p for g in GLOBS for p in sorted(ROOT.glob(g)) if p.is_file()]
    for path in dict.fromkeys(files):
        text = path.read_text(encoding="utf-8", errors="replace")
        name = path.relative_to(ROOT).as_posix()
        if name == "CHANGELOG.md":
            text = text.split("\n## [1.0.0]")[0]      # what 1.0.0 was stays as it was
        for m in list(OLD.finditer(text)) + list(OLD_TRANSLATED.finditer(text)):
            start = text.rfind("\n", 0, m.start()) + 1
            if STILL_TRUE.search(text[start:m.start()]) or (path.suffix == ".cpp" and text[start:m.start()].lstrip().startswith("//")):
                continue
            line = text.count("\n", 0, m.start()) + 1
            bad.append(f"{name}:{line}: \"{' '.join(m[0].split())}\" was true for 1.0 only")
    for name in MUST_LINK:
        if "DELETE.md" not in (ROOT / name).read_text(encoding="utf-8"):
            bad.append(f"{name}: does not point to docs/DELETE.md")

    code = "".join((ROOT / f).read_text(encoding="utf-8") for f in ("src/delete.h", "src/delete_rules.cpp", "src/api_delete.cpp"))
    page = " ".join((ROOT / "docs/DELETE.md").read_text(encoding="utf-8").split())
    words = {5: "five", 10: "ten"}

    def limit(what, pattern, say):
        m = re.search(pattern, code)
        if not m:
            bad.append(f"src: the limit for {what} was not found; change the pattern in this check")
            return
        n = 1
        for part in re.findall(r"\d+", m[1]):
            n *= int(part)
        for text in say(n):
            if text not in page:
                bad.append(f"docs/DELETE.md: {what} is {n} in the code, but the page does not say \"{text}\"")
    limit("selected items", r"max_items = (\d+)", lambda n: [f"{n:,} selected items"])
    limit("items below one folder", r"max_below = (\d+)", lambda n: [f"{n:,} items in one folder"])
    limit("typing the number", r"totals\.items > (\d+)", lambda n: [f"more than {n} items"])
    limit("Admin mode, in ms", r"kIdleMs = ([\d ull*]+)", lambda n: [f"for {words.get(n // 60000, n // 60000)} minutes"])
    limit("the life of a plan, in ms", r"kGoodForMs = ([\d ull*]+)", lambda n: [f"for {words.get(n // 60000, n // 60000)} minutes"])

    for b in bad:
        print("FAIL ", b)
    print(f"{'FAILED' if bad else 'OK'}: {len(files)} files read, {len(bad)} wrong")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
