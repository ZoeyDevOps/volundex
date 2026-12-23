#!/usr/bin/env python3
"""Re-pin Volundex docs and SBOM references to the artefacts currently on disk.

The release pipeline rebuilds the binary and both installers, which changes
their SHA-256 digests and byte sizes; the docs pin those values in many
places.  This tool closes that loop:

1. hashes ``build2/volundex.exe`` (and checks it against ``build-cli``),
   ``dist/volundex-1.1.0.msi``, ``dist/volundex-setup-1.1.0.exe`` and
   ``dist/volundex-1.1.0.sbom.json``, plus the launcher, helper and embedded web files;
2. reads the previous pinned set from ``tools/pins.json``;
3. rewrites every stale full hash, 8-char prefix (``xxxxxxxx...``, including
   the ``xxxxxxxx...xxxxxx`` form), comma-formatted size and bare size in the
   active documentation files (the same set and historical-doc skip list as
   ``tools/check_docs_truth.py``);
4. updates ``tools/pins.json`` (``current``, ``previous`` and the last
   ``MAX_HISTORY`` previous pin sets);
5. runs ``tools/check_docs_truth.py`` and exits 0 only when it is clean.

The first run with no ``tools/pins.json`` seeds the file with the artefacts on
disk; after that every release compares against the last pinned set.

Standard library only.  Exit codes: 0 clean, 1 stale docs remain, 2 setup
error (missing artefacts or unreadable pins.json).
"""

from __future__ import annotations

import argparse
import hashlib
import importlib.util
import json
import re
import subprocess
import sys
import tempfile
from types import SimpleNamespace
from datetime import datetime, timezone
from pathlib import Path

from page_script import page_script

ROOT = Path(__file__).resolve().parent.parent
TOOLS = ROOT / "tools"
PINS_PATH = TOOLS / "pins.json"
CHECK_DOCS = TOOLS / "check_docs_truth.py"
MAX_HISTORY = 32

ARTIFACTS = [
    ("exe", "build2/volundex.exe"),
    ("msi", "dist/volundex-1.1.0.msi"),
    ("setup", "dist/volundex-setup-1.1.0.exe"),
    ("sbom", "dist/volundex-1.1.0.sbom.json"),
    ("launcher", "build2/VolundexApp.exe"),
    ("helper", "installer/bin/volundex-path.exe"),
    ("page", "web/index.html"),
    ("script", "web/app.js"),
    ("styles", "web/styles.css"),
    ("favicon", "web/favicon.ico"),
    ("mark", "web/icon.svg"),
]

# Historical words that mean an old-size mention is intentional history and
# must not be re-pinned when it is not accompanied by a current pin hash.
STRICT_HISTORY_RE = re.compile(
    r"\b(previous|prior|earlier|superseded|history|historical|pre-fix|"
    r"old build|old payload|old dist|at that point)\b",
    re.I,
)
HISTORY_WINDOW = 35


def utc_now() -> str:
    return datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def file_bytes(path: Path) -> bytes:
    """The file; for web/app.js the script that the build makes of web/js/."""
    if path.name == "app.js" and not path.is_file():
        return page_script(path.parent).encode("utf-8")
    return path.read_bytes()


def sha256_file(path: Path) -> str:
    return hashlib.sha256(file_bytes(path)).hexdigest()


def load_truth_module():
    spec = importlib.util.spec_from_file_location("volundex_check_docs_truth", CHECK_DOCS)
    if spec is None or spec.loader is None:
        raise RuntimeError(f"cannot load {CHECK_DOCS}")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def measure_pins() -> dict:
    pins = {}
    missing = []
    for key, rel in ARTIFACTS:
        path = ROOT / rel
        try:
            pins[key] = {"sha256": sha256_file(path), "size": len(file_bytes(path))}
        except OSError:
            missing.append(rel)
    if missing:
        raise RuntimeError("missing release artefact(s): " + ", ".join(missing))
    return pins


def load_pins() -> dict | None:
    if not PINS_PATH.is_file():
        return None
    try:
        data = json.loads(PINS_PATH.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        raise RuntimeError(f"cannot read {PINS_PATH}: {exc}") from exc
    if not isinstance(data, dict) or not isinstance(data.get("current"), dict):
        raise RuntimeError(f"{PINS_PATH} has no 'current' pin set")
    return data


def pins_equal(a: dict | None, b: dict | None) -> bool:
    if not a or not b:
        return False
    for key, _ in ARTIFACTS:
        pa, pb = a.get(key), b.get(key)
        if not pa or not pb:
            return False
        if pa.get("sha256", "").lower() != pb.get("sha256", "").lower():
            return False
        if pa.get("size") != pb.get("size"):
            return False
    return True


def make_size_patterns(old_size: int, new_size: int):
    """Return (pattern, replacement) pairs for a comma and a bare size."""
    pairs = []
    old_comma = f"{old_size:,}"
    new_comma = f"{new_size:,}"
    pairs.append((
        re.compile(r"(?<![\d,])" + re.escape(old_comma) + r"(?![\d,])"),
        new_comma,
    ))
    if old_comma != str(old_size):
        pairs.append((
            re.compile(r"(?<![\d,])" + re.escape(str(old_size)) + r"(?![\d,])"),
            str(new_size),
        ))
    return pairs


def make_hash_patterns(old_hash: str, new_hash: str):
    """Return (pattern, replacement) pairs, longest form first."""
    pairs = []
    if old_hash == new_hash:
        return pairs
    old_l = old_hash.lower()
    new_l = new_hash.lower()
    pairs.append((
        re.compile(r"(?<![0-9a-fA-F])" + re.escape(old_l) + r"(?![0-9a-fA-F])", re.I),
        new_l,
    ))
    if len(old_l) == 64:
        pairs.append((
            re.compile(
                r"(?<![0-9a-fA-F])" + re.escape(old_l[:8]) + "…" + re.escape(old_l[-6:]) + r"(?![0-9a-fA-F])",
                re.I,
            ),
            new_l[:8] + "…" + new_l[-6:],
        ))
        pairs.append((
            re.compile(r"(?<![0-9a-fA-F])" + re.escape(old_l[:8]) + r"\.\.\." + re.escape(old_l[-6:]) + r"(?![0-9a-fA-F])", re.I),
            new_l[:8] + "..." + new_l[-6:],
        ))
    pairs.append((
        re.compile(r"(?<![0-9a-fA-F])" + re.escape(old_l[:8]) + "…", re.I),
        new_l[:8] + "…",
    ))
    pairs.append((
        re.compile(r"(?<![0-9a-fA-F])" + re.escape(old_l[:8]) + r"\.\.\.", re.I),
        new_l[:8] + "...",
    ))
    return pairs


def build_mappings(old: dict, new: dict):
    hash_reps = []   # (compiled regex, replacement, key)
    size_reps = []   # (compiled regex, replacement, key)
    summary = []
    for key, _ in ARTIFACTS:
        o = old.get(key) or {}
        n = new.get(key) or {}
        if not o or not n:
            continue
        oh, nh = str(o.get("sha256", "")).lower(), str(n.get("sha256", "")).lower()
        if oh and nh and oh != nh:
            for pat, rep in make_hash_patterns(oh, nh):
                hash_reps.append((pat, rep, key))
            summary.append((key, "hash", oh[:8] + "…", nh[:8] + "…"))
        os_, ns_ = o.get("size"), n.get("size")
        if isinstance(os_, int) and isinstance(ns_, int) and os_ != ns_:
            for pat, rep in make_size_patterns(os_, ns_):
                size_reps.append((pat, rep, key))
            summary.append((key, "size", f"{os_:,}", f"{ns_:,}"))
    return hash_reps, size_reps, summary


def line_has_old_hash(line: str, old: dict) -> bool:
    for key, _ in ARTIFACTS:
        oh = str((old.get(key) or {}).get("sha256", "")).lower()
        if not oh:
            continue
        if oh in line.lower():
            return True
        if re.search(r"(?<![0-9a-fA-F])" + re.escape(oh[:8]), line, re.I):
            return True
    return False


def line_has_previous_hash(line: str, truth) -> bool:
    lower = line.lower()
    for h in getattr(truth, "PREVIOUS_HASHES", {}):
        if h.lower() in lower or h[:8].lower() in lower:
            return True
    for p in getattr(truth, "PREVIOUS_SHORT_PREFIXES", set()):
        if re.search(r"(?<![0-9a-fA-F])" + re.escape(p.lower()), lower):
            return True
    return False


def apply_hash_reps(line: str, hash_reps) -> tuple[str, list]:
    hits = []
    for pat, rep, key in hash_reps:
        line, count = pat.subn(lambda _m, r=rep: r, line)
        if count:
            hits.append((key, "hash", count))
    return line, hits


def apply_size_reps(line: str, size_reps, allow_any: bool, truth) -> tuple[str, list]:
    hits = []
    for pat, rep, key in size_reps:
        # Check each match's local context before replacing it.
        pieces = []
        last = 0
        count = 0
        for match in pat.finditer(line):
            before = line[max(0, match.start() - HISTORY_WINDOW):match.start()]
            after = line[match.end():match.end() + HISTORY_WINDOW]
            window = before + " " + after
            if not allow_any and STRICT_HISTORY_RE.search(window):
                continue
            pieces.append(line[last:match.start()])
            pieces.append(rep)
            last = match.end()
            count += 1
        if count:
            pieces.append(line[last:])
            line = "".join(pieces)
            hits.append((key, "size", count))
    return line, hits


def split_ending(raw_line: str) -> tuple[str, str]:
    if raw_line.endswith("\r\n"):
        return raw_line[:-2], "\r\n"
    if raw_line.endswith("\n"):
        return raw_line[:-1], "\n"
    if raw_line.endswith("\r"):
        return raw_line[:-1], "\r"
    return raw_line, ""


def rewrite_docs(old: dict, new: dict, truth, *, dry_run=False, base=ROOT) -> tuple[list, list, int]:
    """Rewrite active docs.  Returns (line changes, file changes, token count)."""
    hash_reps, size_reps, mapping_summary = build_mappings(old, new)
    if not hash_reps and not size_reps:
        return [], [], 0
    changes = []
    total_tokens = 0
    for path in truth.doc_targets():
        raw = path.read_bytes().decode("utf-8")
        raw_lines = raw.splitlines(keepends=True)
        bodies = [split_ending(r)[0] for r in raw_lines]
        endings = [split_ending(r)[1] for r in raw_lines]
        if truth.HISTORICAL_MARKER in "\n".join(bodies[:40]):
            continue
        rel = path.relative_to(base).as_posix()
        new_lines = []
        file_tokens = 0
        file_lines = 0
        kinds = {"hash": 0, "size": 0}
        for idx, line in enumerate(bodies):
            updated = line
            has_old_hash = line_has_old_hash(line, old)
            line_hits = []
            if hash_reps or size_reps:
                if has_old_hash:
                    updated, h_hits = apply_hash_reps(updated, hash_reps)
                    updated, s_hits = apply_size_reps(updated, size_reps, True, truth)
                    line_hits.extend(h_hits)
                    line_hits.extend(s_hits)
                elif size_reps:
                    if not line_has_previous_hash(line, truth):
                        updated, s_hits = apply_size_reps(updated, size_reps, False, truth)
                        line_hits.extend(s_hits)
            if updated != line:
                file_lines += 1
                per_kind = {"hash": 0, "size": 0}
                for key, kind, count in line_hits:
                    per_kind[kind] += count
                    kinds[kind] += count
                    file_tokens += count
                changes.append((rel, idx + 1, line.strip(), updated.strip(), per_kind))
                new_lines.append(updated + endings[idx])
            else:
                new_lines.append(line + endings[idx])
        if file_lines:
            total_tokens += file_tokens
            if not dry_run:
                path.write_bytes("".join(new_lines).encode("utf-8"))
            changes.append(("__FILE__", rel, file_lines, file_tokens, kinds))
    files = [c for c in changes if c[0] == "__FILE__"]
    line_changes = [c for c in changes if c[0] != "__FILE__"]
    return line_changes, files, total_tokens


def write_pins(old_doc: dict | None, old_pins: dict, new_pins: dict, changed: bool):
    now = utc_now()
    if old_doc is None:
        doc = {
            "schema": 1,
            "updated_utc": now,
            "previous": None,
            "current": new_pins,
            "history": [],
        }
    elif pins_equal(old_pins, new_pins) and not changed:
        doc = dict(old_doc)
        doc["updated_utc"] = old_doc.get("updated_utc", now)
        doc["current"] = new_pins
    else:
        history = list(old_doc.get("history") or [])
        if not pins_equal(old_pins, new_pins):
            history.insert(0, {"replaced_utc": now, "pins": old_pins})
            history = history[:MAX_HISTORY]
        doc = {
            "schema": 1,
            "updated_utc": now,
            "previous": old_pins if not pins_equal(old_pins, new_pins) else old_doc.get("previous"),
            "current": new_pins,
            "history": history,
        }
    PINS_PATH.write_text(json.dumps(doc, indent=2) + "\n", encoding="utf-8")


def run_truth_cli() -> int:
    proc = subprocess.run(
        [sys.executable, str(CHECK_DOCS)],
        cwd=str(ROOT),
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        encoding="utf-8",
        errors="replace",
    )
    print(proc.stdout.rstrip())
    return proc.returncode


def selftest() -> int:
    """A preview must compute the same changes as a write and leave bytes alone."""
    old = {"page": {"sha256": "a" * 64, "size": 15387}}
    new = {"page": {"sha256": "b" * 64, "size": 15389}}
    with tempfile.TemporaryDirectory() as desc:
        target = Path(desc) / "README.md"
        source = ("web/index.html | 15,387 B | " + old["page"]["sha256"] + "\r\n").encode()
        target.write_bytes(source)
        stub = SimpleNamespace(doc_targets=lambda: [target], HISTORICAL_MARKER="<!-- doc-truth:historical -->")
        preview = rewrite_docs(old, new, stub, dry_run=True, base=target.parent)
        if target.read_bytes() != source or preview[2] != 2:
            raise RuntimeError("dry run wrote a document or missed a replacement")
        if rewrite_docs(old, new, stub, base=target.parent) != preview:
            raise RuntimeError("write disagrees with preview")
        result = target.read_bytes()
        if result != source.replace(b"15,387", b"15,389").replace(b"a"*64, b"b"*64):
            raise RuntimeError("pin rewrite changed other bytes")
        target.write_bytes(stub.HISTORICAL_MARKER.encode() + b"\n" + source)
        if rewrite_docs(old, new, stub, base=target.parent)[2]:
            raise RuntimeError("historical record changed")
    print("pin_release: selftest OK (preview, write, CRLF, history)")
    return 0


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description="Re-pin Volundex docs to the current artefacts.")
    parser.add_argument("--dry-run", action="store_true",
                        help="compute and report replacements without writing docs or pins.json")
    parser.add_argument("--selftest", action="store_true", help="test pin rewriting on an isolated document")
    args = parser.parse_args(argv)
    if args.selftest:
        return selftest()

    try:
        truth = load_truth_module()
        live = measure_pins()
        pins_doc = load_pins()
    except RuntimeError as exc:
        print(f"pin_release: {exc}", file=sys.stderr)
        return 2

    print("pin_release: current artefacts")
    for key, rel in ARTIFACTS:
        p = live[key]
        print(f"  {key:<5} {rel:<34} {p['size']:>10} bytes  {p['sha256']}")

    # build-cli should be the same working-tree binary; report clearly if not.
    cli = ROOT / "build-cli/volundex.exe"
    if cli.is_file():
        cli_sha = sha256_file(cli)
        cli_size = cli.stat().st_size
        if cli_sha == live["exe"]["sha256"] and cli_size == live["exe"]["size"]:
            print("pin_release: build-cli/volundex.exe matches build2/volundex.exe")
        else:
            print(f"pin_release: WARNING build-cli/volundex.exe differs from build2 "
                  f"({cli_size} bytes {cli_sha[:8]}… vs {live['exe']['size']} bytes "
                  f"{live['exe']['sha256'][:8]}…; docs say they are identical)")
    else:
        print("pin_release: WARNING build-cli/volundex.exe not found")

    if pins_doc is None:
        old = live
        print("pin_release: tools/pins.json not found - seeding with current artefacts")
    else:
        old = dict(pins_doc["current"])
        # Older manifests pinned only the main binary, packages and SBOM.
        # Recover missing old entries from the named rows of the live table.
        record = (ROOT / "docs/RELEASE-RUN.md").read_text(encoding="utf-8")
        for key, rel in ARTIFACTS:
            if key in old:
                continue
            row = re.search(r"^\| `" + re.escape(rel) + r"` \| ([\d,]+) B \| `([0-9a-f]{64})`", record, re.M)
            if row:
                old[key] = {"size": int(row[1].replace(",", "")), "sha256": row[2]}
        if pins_equal(old, live):
            print(f"pin_release: docs already pinned to current artefacts "
                  f"(pins.json updated {pins_doc.get('updated_utc', 'unknown')})")
        else:
            print("pin_release: previous pinned set differs from current artefacts:")
            for key, _ in ARTIFACTS:
                o, n = old.get(key) or {}, live[key]
                if o.get("sha256", "").lower() != n["sha256"] or o.get("size") != n["size"]:
                    print(f"  {key:<5} {o.get('size')} bytes {str(o.get('sha256',''))[:8]}… -> "
                          f"{n['size']} bytes {n['sha256'][:8]}…")

    line_changes, file_changes, total_tokens = rewrite_docs(old, live, truth, dry_run=args.dry_run)
    for c in file_changes:
        _, rel, nlines, ntok, kinds = c
        print(f"  re-pinned {rel}: {nlines} line(s), {ntok} token(s) "
              f"(hash={kinds['hash']}, size={kinds['size']})")
    if line_changes:
        print(f"pin_release: changed {len(file_changes)} file(s), {len(line_changes)} line(s), "
              f"{total_tokens} token(s)")
        for rel, line_no, before, after, per_kind in line_changes[:6]:
            print(f"  {rel}:{line_no} -> hash={per_kind['hash']} size={per_kind['size']}")
        if len(line_changes) > 6:
            print(f"  ... {len(line_changes) - 6} more line(s)")
    else:
        print("pin_release: no doc pins needed changing")

    if args.dry_run:
        print("pin_release: dry run - nothing written; check_docs_truth not run")
        return 0

    # Persist pins.json only when the final truth check is clean, so a failed
    # run does not forget which previous values still need replacing.
    rc = run_truth_cli()
    if rc != 0:
        print("pin_release: check_docs_truth is not clean; tools/pins.json left unchanged",
              file=sys.stderr)
        return 1

    write_pins(pins_doc, old, live, bool(line_changes))
    if pins_doc is None:
        print("pin_release: tools/pins.json seeded with the current pin set")
    elif not pins_equal(old, live):
        print("pin_release: tools/pins.json updated (previous pinned set archived in history)")
    else:
        print("pin_release: tools/pins.json already current")
    print("pin_release: OK - artefacts hashed, docs re-pinned, check_docs_truth clean")
    return 0


if __name__ == "__main__":
    sys.exit(main())
