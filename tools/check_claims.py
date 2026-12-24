#!/usr/bin/env python3
"""Checks what the pages, the app and the pictures say about deleting.

Version 1.0 could not delete anything, and said so in many places. Since 1.1 an administrator can. This check
fails when an old promise comes back, when a page that has to mention deleting does not, and when a limit
or a code in docs/DELETE.md is not the one in the program. It also checks the table of texts in docs/ARCHITECTURE.md.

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


def codes_in_program(source):
    """code -> (HTTP status, text), from the one table in src/delete_rules.cpp."""
    table = source[source.index("const CodeInfo kCodes[] = {"):source.index("const CodeInfo kUnknown")]
    rows = re.findall(r'\{"([a-z0-9-]+)", (\d+),\s*((?:"(?:\\.|[^"\\])*"\s*)+)\}', table)
    return {code: (status, "".join(re.findall(r'"((?:\\.|[^"\\])*)"', text))) for code, status, text in rows}


def check_codes(page, source):
    """Every code of a delete is in docs/DELETE.md, with the status and the text it has in the program."""
    real = codes_in_program(source)
    said = {code: (status, text) for code, status, text in re.findall(r"^\| `([a-z0-9-]+)` \| (\d+) \| (.*) \|$", page, re.M)}
    bad = [] if len(real) > 50 else [f"src/delete_rules.cpp: only {len(real)} codes were found; change the pattern in this check"]
    bad += [f"docs/DELETE.md: the code {c} is missing" for c in real if c not in said]
    bad += [f"docs/DELETE.md: the program has no code {c}" for c in said if c not in real]
    bad += [f"docs/DELETE.md: {c} is {real[c]} in the program, not {said[c]}" for c in said if c in real and said[c] != real[c]]
    return bad


def check_texts(page, script):
    """The numbers and the table of replaced texts in docs/ARCHITECTURE.md."""
    rows = {k: set(re.findall(r"\b(en|nl|de|fr|es): '(?:\\.|[^'\\])+'", v)) for k, v in re.findall(r"^  '([a-z0-9-]+)': \{(.*)\},?$", script, re.M)}
    bad = [f"web/js/strings.js: {k} is not in all five languages" for k, v in rows.items() if len(v) != 5]
    if f"holds the {len(rows):,} texts of the page" not in page:
        bad.append(f"docs/ARCHITECTURE.md: the page has {len(rows):,} texts, and it says another number")
    part = page[page.index("| Planned ID |"):page.index("`tools/check_claims.py` checks this table")]
    gone, used = set(), set()
    for left, right in re.findall(r"^\| (`.*?) \| (.*) \|$", part, re.M):
        gone.update(re.findall(r"`([a-z0-9-]+)`", left))
        used.update(re.findall(r"`([a-z0-9-]+)`", right))
    if len(gone) != 12 or "The other 12 have" not in page:
        bad.append(f"docs/ARCHITECTURE.md: the table has {len(gone)} replaced texts, not 12")
    bad += [f"docs/ARCHITECTURE.md: {k} is in the page, so it is not replaced" for k in sorted(gone & set(rows))]
    bad += [f"docs/ARCHITECTURE.md: {k} is not a text of the page" for k in sorted(used - set(rows))]
    return bad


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

    source, raw = ((ROOT / f).read_text(encoding="utf-8") for f in ("src/delete_rules.cpp", "docs/DELETE.md"))
    design, script = ((ROOT / f).read_text(encoding="utf-8") for f in ("docs/ARCHITECTURE.md", "web/js/strings.js"))
    bad += check_codes(raw, source) + check_texts(design, script)
    # The checks have to see what they are for.
    for what, found in (
        ("a renamed code", check_codes(raw.replace("`scan-active`", "`scan-running`", 1), source)),
        ("another status", check_codes(raw.replace("| `file-in-use` | 200 |", "| `file-in-use` | 409 |", 1), source)),
        ("a text that is not there", check_texts(design.replace("`del-done-rescan`", "`del-rescan-now`", 1), script)),
        ("a replaced text that came back", check_texts(design, script.replace("  'del-again':", "  'del-rescan':", 1))),
    ):
        if not found:
            bad.append(f"this check does not notice {what}")

    for b in bad:
        print("FAIL ", b)
    print(f"{'FAILED' if bad else 'OK'}: {len(files)} files read, {len(bad)} wrong")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
