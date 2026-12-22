#!/usr/bin/env python3
"""Tests for draft_release.py: when it must stop, and what it sends when it may go on. Nothing leaves this computer."""
import contextlib
import io
import json
import sys
import tempfile
import unittest
import zipfile
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
import draft_release as d  # noqa: E402

NAMES = ("volundex-1.0.0-win-x64.zip", "volundex-1.0.0.msi", "volundex-setup-1.0.0.exe", "volundex-1.0.0.cdx.json")


class DraftRelease(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        root = Path(self.tmp.name)
        for folder in ("src", "tools", ".github"):
            (root / folder).mkdir()
        (root / "src/volundex_version.h").write_text("".join(
            f"#define VOLUNDEX_VERSION_{p} {n}\n" for p, n in (("MAJOR", 1), ("MINOR", 0), ("PATCH", 0))))
        (root / "tools/pins.json").write_text(json.dumps({"current": {
            "exe": {"sha256": d.sha(b"program")}, "launcher": {"sha256": d.sha(b"launcher")}}}))
        (root / ".github/release-notes.md").write_text("volundex-VERSION.msi")
        patch = mock.patch.object(d, "ROOT", root)
        patch.start()
        self.addCleanup(patch.stop)
        self.program, self.spoil, self.created = b"program", lambda folder: None, None
        self.gh = {"status": "", "main": "c" * 40, "releases": "", "tags": "", "runs": "7"}

    def download(self, folder: Path):
        folder.mkdir()
        with zipfile.ZipFile(folder / NAMES[0], "w") as z:
            z.writestr("volundex.exe", self.program)
            z.writestr("VolundexApp.exe", b"launcher")
        for name in NAMES[1:]:
            (folder / name).write_bytes(name.encode())
        (folder / "SHA256SUMS").write_text("".join(f"{d.sha((folder / n).read_bytes())}  {n}\n" for n in NAMES))
        self.spoil(folder)

    def fake(self, *args):
        line = " ".join(args)
        for part, answer in (("repo view", "owner/volundex"), ("rev-parse", "c" * 40), ("status --porcelain", self.gh["status"]),
                             ("/commits/main", self.gh["main"]), ("/releases", self.gh["releases"]),
                             ("matching-refs", self.gh["tags"]), ("run list", self.gh["runs"])):
            if part in line:
                if isinstance(answer, Exception):
                    raise answer
                return answer
        if "run download" in line:
            self.download(Path(args[-1]))
            return ""
        self.assertEqual(args[:3], ("gh", "release", "create"))
        self.created = args
        self.notes = Path(args[-1]).read_text()
        return "https://example.invalid/draft"

    def go(self, *argv):
        out = io.StringIO()
        with mock.patch.object(d, "run", self.fake), mock.patch.object(sys, "argv", ["x", *argv]), contextlib.redirect_stdout(out):
            return d.main(), out.getvalue()

    def stops(self, reason):
        code, text = self.go("--create")
        self.assertEqual((code, self.created), (1, None), text)
        self.assertIn(reason, text)

    def test_looking_makes_nothing(self):
        self.assertEqual((self.go()[0], self.created), (0, None))

    def test_create_makes_a_draft_of_this_commit(self):
        self.assertEqual(self.go("--create")[0], 0)
        self.assertIn("--draft", self.created)
        self.assertEqual(self.created[self.created.index("--target") + 1], "c" * 40)
        self.assertEqual({Path(a).name for a in self.created[4:9]}, {*NAMES, "SHA256SUMS"})
        self.assertEqual(self.notes, "volundex-1.0.0.msi")

    def test_other_versions_do_not_matter(self):
        self.gh.update(releases="v0.9.0\nv11.0.0", tags="refs/tags/v1.0.0-rc1")
        self.assertEqual(self.go("--create")[0], 0)

    def test_stops(self):
        for key, value, reason in (("status", " M README.md", "not exactly what is on main"), ("main", "d" * 40, "not exactly what is on main"),
                                   ("releases", "v0.9.0\nv1.0.0", "exists already"), ("tags", "refs/tags/v1.0.0", "exists already"),
                                   ("runs", "", "has not passed"), ("releases", d.Stop("no network"), "no network"),
                                   ("tags", d.Stop("no network"), "no network")):
            with self.subTest(key=key, value=str(value)), mock.patch.dict(self.gh, {key: value}):
                self.stops(reason)

    def test_stops_on_bad_files(self):
        def change(name, data):
            return lambda folder: (folder / name).write_bytes(data)
        for name, spoil, reason in (("changed", change(NAMES[1], b"other"), "does not match its checksum"),
                                    ("extra", change("extra.txt", b""), "expected"),
                                    ("missing", lambda f: (f / NAMES[2]).unlink(), "expected"),
                                    ("short list", change("SHA256SUMS", b"0  volundex-1.0.0.msi\n"), "does not list exactly")):
            with self.subTest(name):
                self.spoil = spoil
                self.stops(reason)

    def test_stops_on_an_untested_program(self):
        self.program = b"another program"
        self.stops("is not the tested program")


if __name__ == "__main__":
    unittest.main()
