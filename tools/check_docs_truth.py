#!/usr/bin/env python3
"""Check Volundex documentation pins against the artefacts actually on disk.

Scans README.md, TEST-PLAN.md, CHANGELOG.md, docs/*.md, deployment/README.md and
installer/README.md for:

* 64-hex SHA-256 tokens that match no live artefact and are not explicitly
  labelled as a previous/historical build;
* 8-hex prefix pins ending in an ellipsis (``f5ac5a6f…``) that match no live
  artefact and are not labelled history;
* release-artefact byte sizes that do not match a live file and are not
  labelled history;
* optionally (``--selftest``) selftest counts that differ from the count the
  current ``build-cli/volundex.exe selftest`` emits.

Live measurements are computed with hashlib/stat from build-cli/volundex.exe,
build2/volundex.exe, dist/* and sbom/volundex.cdx.json (plus installer/bin/volundex-path.exe
and the three web files). Nothing is guessed and no network access is used.

A page that only describes old builds can carry the marker ``<!-- doc-truth:historical -->``
near the top; it is listed as skipped. Elsewhere an old hash or size is accepted only when
the lines around it say previous/prior/earlier/superseded/history.

Other measurements in the docs (benchmark timings, tree totals, report sizes) cannot be
recomputed here and are outside this checker's scope.

Exit status: 0 clean, 1 offenders, 2 setup error.
"""

from __future__ import annotations

import argparse
import hashlib
import os
import re
import subprocess
import sys
from pathlib import Path

from page_script import page_script

ROOT = Path(__file__).resolve().parent.parent
HISTORICAL_MARKER = "<!-- doc-truth:historical -->"

# Files whose live bytes/hash are authoritative release artefacts.
LIVE_PATHS = [
    "README.md",
    "build-cli/volundex.exe",
    "build2/volundex.exe",
    "build2/VolundexApp.exe",
    "dist/volundex-1.1.0.msi",
    "dist/volundex-setup-1.1.0.exe",
    "dist/volundex-1.1.0.sbom.json",
    "sbom/volundex.cdx.json",
    "installer/bin/volundex-path.exe",
    "web/index.html",
    "web/app.js",
    "web/styles.css",
    "web/favicon.ico",
    "web/icon.svg",
]

# Linux artefacts are measured when they exist (docs/LINUX.md quotes their sizes
# and SHA-256). They are optional: a Windows-only checkout without linux/dist
# must not fail the truth gate for their absence.
OPTIONAL_LIVE_PATHS = [
    "linux/dist/volundex_1.1.0_amd64.deb",
    "linux/dist/volundex-1.1.0-linux-x86_64.tar.gz",
]

# Known previous-build values retained as history in active docs. A match is accepted
# only when the surrounding text labels it as previous.
PREVIOUS_HASHES: dict[str, str] = {}
PREVIOUS_SHORT_PREFIXES = {h[:8] for h in PREVIOUS_HASHES}
PREVIOUS_SIZES: set[int] = set()

HISTORY_CONTEXT_RE = re.compile(
    r"\b(previous|prior|earlier|superseded|history|historical|pre-fix|old build|"
    r"old payload|old dist|at that point|was|were)\b",
    re.I,
)
HEX64_RE = re.compile(r"\b[0-9a-fA-F]{64}\b")
SHORT_HASH_RE = re.compile(r"(?<![0-9a-fA-F])[0-9a-fA-F]{8}…")
SIZE_RE = re.compile(r"(?<![\d,])(\d{1,3}(?:,\d{3})+|\d{4,})(?:\s*(?:bytes?|B)\b)")
ARTIFACT_CONTEXT_RE = re.compile(
    r"volundex\.exe|volundex-1\.\d\.\d|volundex-setup|sbom|\bMSI\b|payload|README|"
    r"build2|build-cli|installer/bin|dist[/\\]",
    re.I,
)
# i18n key-count claims ("786 keys x 5 locales", "774-key table") are
# measured from the web/i18n-table selftest line, not trusted from prose.
I18N_KEY_RE = re.compile(r"\b(\d{1,3}(?:,\d{3})+|\d{3,4})[- ]keys?\b", re.I)
I18N_TABLE_RE = re.compile(r"^PASS\s+web/i18n-table\s+\((\d+)\s+keys", re.M)
# Artefact date/time-window claims ("bytes written 2026-12-18
# 03:12–03:23 CET", "rebuilt 2026-12-18 (03:12–03:46 CET)") must match the
# measured mtime window of the live build artefacts. The leading YYYY-MM-DD is
# optional; when absent only the HH:MM window is compared.
DATE_WINDOW_RE = re.compile(
    r"(?:written|rebuilt|built)[^\n|]{0,60}?\b"
    r"(\d{4}-\d{2}-\d{2})?\s*\(?\s*(\d{2}:\d{2})[\u2013-](\d{2}:\d{2}) CET", re.I)
WINDOW_PATH_NAMES = (
    "build-cli/volundex.exe", "build2/volundex.exe",
    "dist/volundex-1.1.0.msi", "dist/volundex-setup-1.1.0.exe", "dist/volundex-1.1.0.sbom.json",
)
COUNT_RE = re.compile(
    r"\b(?:(?P<n1>(?:\d{1,3}(?:,\d{3})+|\d{3,4}))[\s-]+"
    r"(?:passing\s+checks?|selftest\s+checks?|checks?|PASS)\b"
    r"|checks?\s*[:=]\s*(?P<n2>(?:\d{1,3}(?:,\d{3})+|\d{3,4}))\b)", re.I)

MORE_THAN_RE = re.compile(r"\b(?:more than|over|at least)\s+$", re.I)
# The count in the test report is the one of a complete run with ordinary rights:
# running the groups one by one leaves out the check that comes after all of them.
REPORT_ROW_RE = re.compile(r"\|\s*Self-test, Windows, ordinary rights\s*\|.*\|\s*([\d,]+)\s*\|\s*0\s*\|\s*$")


def file_bytes(path: Path) -> bytes:
    """The file; for web/app.js the script that the build makes of web/js/."""
    if path.name == "app.js" and not path.is_file():
        return page_script(path.parent).encode("utf-8")
    return path.read_bytes()


def sha256_file(path: Path) -> str:
    return hashlib.sha256(file_bytes(path)).hexdigest()


def collect_live():
    live_hashes = {}
    live_sizes = {}
    missing = []
    for rel in LIVE_PATHS:
        path = ROOT / rel
        try:
            size = len(file_bytes(path))
        except OSError:
            missing.append(rel)
            continue
        live_hashes[sha256_file(path)] = rel
        live_sizes.setdefault(size, []).append(rel)
    for rel in OPTIONAL_LIVE_PATHS:
        path = ROOT / rel
        if path.is_file():
            live_hashes[sha256_file(path)] = rel
            live_sizes.setdefault(path.stat().st_size, []).append(rel)
    return live_hashes, live_sizes, missing


def doc_targets():
    targets = []
    for name in ("README.md", "TEST-PLAN.md", "CHANGELOG.md"):
        p = ROOT / name
        if p.is_file():
            targets.append(p)
    docs = ROOT / "docs"
    if docs.is_dir():
        targets.extend(sorted(p for p in docs.glob("*.md") if p.is_file()))
    for name in ("deployment/README.md", "installer/README.md"):
        p = ROOT / name
        if p.is_file():
            targets.append(p)
    return targets


def context_has_history(lines, idx):
    window = lines[max(0, idx - 4):idx + 5]
    return bool(HISTORY_CONTEXT_RE.search("\n".join(window)))


def live_window():
    import time as _time
    stamps = []
    for rel in WINDOW_PATH_NAMES:
        p = ROOT / rel
        if p.is_file():
            stamps.append(p.stat().st_mtime)
    if not stamps:
        return None
    lo_local = _time.localtime(min(stamps))
    hi_local = _time.localtime(max(stamps))
    return (
        _time.strftime("%Y-%m-%d", lo_local), _time.strftime("%H:%M", lo_local),
        _time.strftime("%Y-%m-%d", hi_local), _time.strftime("%H:%M", hi_local),
    )


def scan(selftest_count=None, i18n_keys=None):
    live_hashes, live_sizes, missing = collect_live()
    live_prefixes = {h[:8] for h in live_hashes}
    live_size_set = set(live_sizes)
    window = live_window()
    offenders = []
    skipped_historical = []
    checked_files = 0
    checked_hashes = 0
    checked_sizes = 0
    checked_counts = 0
    report_rows = 0

    for path in doc_targets():
        text = path.read_text(encoding="utf-8", errors="replace")
        lines = text.splitlines()
        rel = path.relative_to(ROOT).as_posix()
        if HISTORICAL_MARKER in "\n".join(lines[:40]):
            skipped_historical.append(rel)
            continue
        checked_files += 1
        for i, line in enumerate(lines):
            hist = context_has_history(lines, i)
            for match in HEX64_RE.finditer(line):
                tok = match.group(0).lower()
                checked_hashes += 1
                if tok in live_hashes:
                    continue
                if tok in PREVIOUS_HASHES and hist:
                    continue
                reason = "unknown SHA-256" if tok not in PREVIOUS_HASHES else "stale SHA-256 not labelled as previous build"
                offenders.append((rel, i + 1, reason, tok, line.strip()))
            for match in SHORT_HASH_RE.finditer(line):
                tok = match.group(0)[:8].lower()
                checked_hashes += 1
                if tok in live_prefixes:
                    continue
                if tok in PREVIOUS_SHORT_PREFIXES and hist:
                    continue
                reason = "unknown short SHA-256 prefix" if tok not in PREVIOUS_SHORT_PREFIXES else "stale short SHA-256 not labelled as previous build"
                offenders.append((rel, i + 1, reason, match.group(0), line.strip()))
            for match in SIZE_RE.finditer(line):
                raw = match.group(1)
                value = int(raw.replace(",", ""))
                checked_sizes += 1
                if value in live_size_set:
                    continue
                if value in PREVIOUS_SIZES:
                    if hist:
                        continue
                    offenders.append((rel, i + 1, "stale byte size not labelled as previous build", match.group(0), line.strip()))
                elif ARTIFACT_CONTEXT_RE.search(line) and not hist:
                    offenders.append((rel, i + 1, "byte size does not match any live artefact", match.group(0), line.strip()))
                # Other byte sizes are measurement/report data this checker cannot recompute.
            if selftest_count is not None:
                row = REPORT_ROW_RE.match(line) if rel == "docs/RELEASE-RUN.md" else None
                if row:
                    report_rows += 1
                    if int(row.group(1).replace(",", "")) != selftest_count:
                        offenders.append((rel, i + 1, f"selftest count {row.group(1)} != measured {selftest_count}", row.group(1), line.strip()))
                for match in COUNT_RE.finditer(line):
                    value = int((match.group("n1") or match.group("n2") or "0").replace(",", ""))
                    checked_counts += 1
                    if value == selftest_count or hist:
                        continue
                    if value < selftest_count and MORE_THAN_RE.search(line[:match.start()]):
                        continue                 # "more than 1,600 checks" is true as long as there are more
                    offenders.append((rel, i + 1, f"selftest count {value} != measured {selftest_count}", match.group(0), line.strip()))
            if i18n_keys is not None:
                for match in I18N_KEY_RE.finditer(line):
                    value = int(match.group(1).replace(",", ""))
                    checked_counts += 1
                    if value == i18n_keys or hist:
                        continue
                    offenders.append((rel, i + 1, f"i18n key count {value} != measured {i18n_keys}", match.group(0), line.strip()))
            if window is not None:
                want_lo_date, want_lo, want_hi_date, want_hi = window
                for match in DATE_WINDOW_RE.finditer(line):
                    checked_counts += 1
                    got_date, got_lo, got_hi = match.group(1), match.group(2), match.group(3)
                    problems = []
                    if (got_lo, got_hi) != (want_lo, want_hi):
                        problems.append(
                            f"artefact time window {got_lo}-{got_hi} CET != measured {want_lo}-{want_hi} CET")
                    if got_date is not None and got_date not in (want_lo_date, want_hi_date):
                        measured_date = want_lo_date if want_lo_date == want_hi_date else f"{want_lo_date}..{want_hi_date}"
                        problems.append(f"artefact date {got_date} != measured {measured_date}")
                    if problems and not hist:
                        offenders.append((rel, i + 1, "; ".join(problems), match.group(0), line.strip()))
    if selftest_count is not None and report_rows != 1:
        offenders.append(("docs/RELEASE-RUN.md", 1, "no row with the self-test count of an ordinary user", "", ""))
    return {
        "offenders": offenders,
        "skipped": skipped_historical,
        "missing": missing,
        "checked_files": checked_files,
        "checked_hashes": checked_hashes,
        "checked_sizes": checked_sizes,
        "checked_counts": checked_counts,
        "live_hashes": live_hashes,
        "live_sizes": live_sizes,
    }


def native_cases(output):
    """Validate test identities. Only the VSS round trip has a per-snapshot input."""
    names = []
    identities = set()
    shadows = set()
    listed = None
    for line in output.splitlines():
        if not line.startswith("PASS "):
            continue
        parts = line.split(maxsplit=2)
        if len(parts) < 2:
            raise RuntimeError("empty native test ID")
        name = parts[1]
        detail = parts[2] if len(parts) == 3 else ""
        if name == "vss/list-all":
            m = re.fullmatch(r"\((\d+) shadow copy\(ies\) on the system\)", detail)
            if not m:
                raise RuntimeError("missing VSS enumeration count")
            listed = int(m[1])
        parameter = None
        if name == "vss/list-id-parses-back":
            m = re.fullmatch(r"\(\{([0-9a-f]{8}-(?:[0-9a-f]{4}-){3}[0-9a-f]{12})\}\)", detail, re.I)
            if not m:
                raise RuntimeError("invalid VSS round-trip ID")
            parameter = m[1].lower()
            shadows.add(parameter)
        key = (name, parameter)
        if key in identities:
            raise RuntimeError(f"duplicate native test ID: {name}")
        identities.add(key)
        names.append(name)
    if not names:
        raise RuntimeError("no passing native checks")
    if len(shadows) != min(4, listed or 0):
        raise RuntimeError("VSS round-trip coverage does not match the enumeration")
    return names


def documented_suite_size(names, output):
    """Compare docs for a standard user even when CI runs with an admin token.

    The elevated branch skips three refusals and can replace the enumeration
    refusal with a variable number of checks. Always report the real run size.
    """
    if not re.search(r"^NOTE process is elevated: the unelevated create-attempt case", output, re.M):
        return len(names)
    optional = {"vss/list-id-parses-back", "vss/live-scan-mapped-shadow", "vss/list-no-volume-refuses"}
    if ("vss/list-all" in names) == ("vss/list-refusal-names-error" in names):
        raise RuntimeError("expected one VSS enumeration outcome")
    # list-all and list-refusal-names-error each contribute one common check.
    return len(names) - sum(n in optional for n in names) + 3


def run_selftest():
    override = os.environ.get("VOLUNDEX_SELFTEST_EXE", "")
    candidates = [Path(override)] if override else []
    candidates += [ROOT / "build-cli/volundex.exe", ROOT / "build2/volundex.exe",
                   ROOT / "build/volundex.exe"]
    exe = next((p for p in candidates if p.is_file()), None)
    if exe is None:
        raise RuntimeError("no volundex.exe found (build-cli, build2 or build)")
    proc = subprocess.run(
        [str(exe), "selftest"],
        cwd=str(ROOT),
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        encoding="utf-8",
        errors="replace",
        # The NTFS depth test builds and removes 4,196 nested directories.
        timeout=900,
    )
    names = native_cases(proc.stdout)
    passes = len(names)
    if (proc.returncode != 0 or re.search(r"^FAIL\b", proc.stdout, re.M)
            or not proc.stdout.rstrip().endswith("ALL TESTS PASSED")):
        raise RuntimeError(f"selftest incomplete or failed (exit {proc.returncode}, {passes} PASS)")
    m = I18N_TABLE_RE.search(proc.stdout)
    return passes, (int(m.group(1)) if m else None), documented_suite_size(names, proc.stdout)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--selftest", action="store_true",
                        help="run build-cli/volundex.exe selftest and verify documented PASS/check counts against it")
    parser.add_argument("--native-ids", action="store_true",
                        help="validate distinct native cases from stdin and print their actual count")
    args = parser.parse_args(argv)
    if args.native_ids:
        if args.selftest:
            parser.error("--native-ids cannot replace --selftest")
        try:
            print(len(native_cases(sys.stdin.buffer.read().decode("utf-8-sig", errors="replace"))))
            return 0
        except RuntimeError as exc:
            print(f"check_docs_truth: {exc}", file=sys.stderr)
            return 2

    selftest_count = None
    i18n_keys = None
    if args.selftest:
        # Pin the count regex so "1,125 passing checks" or "1087-check"
        # wordings cannot slip past it (they used to be invisible).
        fixtures = {
            "1125 PASS": "1125", "1,125 passing checks": "1,125",
            "1087-check suite": "1087", "1184 checks": "1184",
            "1,184 PASS": "1,184",
        }
        fixtures = {
            "1125 PASS": "1125", "1,125 passing checks": "1,125",
            "1087-check suite": "1087", "1184 checks": "1184",
            "1,184 PASS": "1,184", "1184 selftest checks": "1184",
            "checks: 1184": "1184",
        }
        for text, want in fixtures.items():
            m = COUNT_RE.search(text)
            got = (m.group("n1") or m.group("n2")) if m else None
            if not m or got != want:
                print(f"check_docs_truth: COUNT_RE selftest failed on {text!r}", file=sys.stderr)
                return 2
        try:
            measured_count, i18n_keys, selftest_count = run_selftest()
        except (OSError, subprocess.TimeoutExpired, RuntimeError) as exc:
            print(f"check_docs_truth: cannot measure selftest count: {exc}", file=sys.stderr)
            return 2
        # R11-05: pin the i18n key-count regex too.
        for text, want in {"786 keys": "786", "774-key table": "774", "1,234 keys": "1,234"}.items():
            m = I18N_KEY_RE.search(text)
            got = m.group(1) if m else None
            if not m or got != want:
                print(f"check_docs_truth: I18N_KEY_RE selftest failed on {text!r}", file=sys.stderr)
                return 2
        # R12-02/R13-02: pin the date-window regex too (group 1 = optional date).
        for text, want in {
            "bytes written 2026-12-18 03:12\u201303:23 CET": ("2026-12-18", "03:12", "03:23"),
            "rebuilt 2026-12-18 (02:19\u201302:27 CET)": ("2026-12-18", "02:19", "02:27"),
            "written 2026-12-17 03:12\u201303:46 CET": ("2026-12-17", "03:12", "03:46"),
            "rebuilt (03:12\u201303:46 CET)": (None, "03:12", "03:46"),
        }.items():
            m = DATE_WINDOW_RE.search(text)
            got = (m.group(1), m.group(2), m.group(3)) if m else None
            if got != want:
                print(f"check_docs_truth: DATE_WINDOW_RE selftest failed on {text!r}", file=sys.stderr)
                return 2

    result = scan(selftest_count, i18n_keys)
    if result["missing"]:
        print("check_docs_truth: live artefacts missing: " + ", ".join(result["missing"]), file=sys.stderr)
        return 2

    print(f"check_docs_truth: {len(result['live_hashes'])} live artefact hashes, "
          f"{len(result['live_sizes'])} live sizes; scanned {result['checked_files']} active docs, "
          f"{result['checked_hashes']} hash tokens, {result['checked_sizes']} byte-size tokens"
          + (f", {result['checked_counts']} selftest counts" if selftest_count is not None else ""))
    if selftest_count is not None:
        print(f"check_docs_truth: measured selftest count = {measured_count}")
        if measured_count != selftest_count:
            print(f"check_docs_truth: standard-user equivalent for documentation = {selftest_count} "
                  "(host-dependent elevated VSS coverage)")
    if result["skipped"]:
        print(f"check_docs_truth: skipped {len(result['skipped'])} historical doc(s): "
              + ", ".join(result["skipped"]))
    if result["offenders"]:
        print(f"check_docs_truth: {len(result['offenders'])} offender(s):", file=sys.stderr)
        for rel, line_no, reason, token, text in result["offenders"]:
            print(f"  {rel}:{line_no}: {reason}: {token}\n    {text[:220]}", file=sys.stderr)
        return 1
    print("check_docs_truth: OK - all checked pins match live measurements")
    return 0


if __name__ == "__main__":
    sys.exit(main())
