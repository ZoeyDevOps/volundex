#!/usr/bin/env python3
"""Make a draft release from the files that GitHub built and tested.

    python tools/draft_release.py            check everything and show what would happen
    python tools/draft_release.py --create   check everything, then make the draft

First run the Release workflow on main (Actions > Release > Run workflow). This takes the files of that run, checks
them, and makes a draft with your own GitHub account through the GitHub CLI (gh). Only maintainers can see a draft.
Test its files, then publish it by hand.

The MSI and the setup hold the time they were made, so a new build of them has another checksum. That is why this takes
the very files that were tested, also when the test report was added after that build.

It stops, and changes nothing, when:
  - this folder is not exactly what is on main;
  - the Release workflow has not passed for this commit, or for an earlier one that differs only in documents;
  - a file is missing, unexpected or does not match its checksum;
  - a file is not the tested one in tools/pins.json;
  - a release, draft or tag for this version exists. A published file is never replaced.
"""
import hashlib
import json
import re
import subprocess
import sys
import tempfile
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
# What may change between the build and the release: nothing in here ends up in a package.
DOCUMENTS = ("tools/pins.json", "CHANGELOG.md", "TEST-PLAN.md", "SECURITY.md", ".github/release-notes.md")   # and docs/, sbom/


class Stop(Exception):
    """A reason not to make the draft."""


def run(*args) -> str:
    done = subprocess.run(args, cwd=ROOT, capture_output=True, text=True, encoding="utf-8")
    if done.returncode:
        raise Stop(f"'{' '.join(args[:3])}' failed: {done.stderr.strip() or done.returncode}")
    return done.stdout.strip()


def sha(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def version() -> str:
    header = (ROOT / "src/volundex_version.h").read_text(encoding="utf-8")
    return ".".join(re.search(rf"#define\s+VOLUNDEX_VERSION_{p}\s+(\d+)", header).group(1) for p in ("MAJOR", "MINOR", "PATCH"))


def check_files(folder: Path, ver: str) -> list:
    """The files of the release, after checking names, checksums and programs."""
    portable = f"volundex-{ver}-win-x64.zip"
    want = {portable, f"volundex-{ver}.msi", f"volundex-setup-{ver}.exe", f"volundex-{ver}.cdx.json"}
    found = {p.name for p in folder.iterdir()}
    if found != want | {"SHA256SUMS"}:
        raise Stop(f"the run holds {sorted(found)}, expected {sorted(want)} and SHA256SUMS")
    sums = dict(reversed(line.split("  ", 1)) for line in (folder / "SHA256SUMS").read_text(encoding="utf-8").splitlines())
    if set(sums) != want:
        raise Stop("SHA256SUMS does not list exactly the files of the release")
    for name in sorted(want):
        if sha((folder / name).read_bytes()) != sums[name]:
            raise Stop(f"{name} does not match its checksum")
    pins = json.loads((ROOT / "tools/pins.json").read_text(encoding="utf-8"))["current"]
    with zipfile.ZipFile(folder / portable) as z:
        got = {"exe": sha(z.read("volundex.exe")), "launcher": sha(z.read("VolundexApp.exe")), "msi": sums[f"volundex-{ver}.msi"],
               "setup": sums[f"volundex-setup-{ver}.exe"], "sbom": sums[f"volundex-{ver}.cdx.json"]}
    for name, value in got.items():
        if value != pins[name]["sha256"]:
            raise Stop(f"the {name} is not the tested one in tools/pins.json; test it and update the pins first")
    return [folder / name for name in sorted(want | {"SHA256SUMS"})]


def tested_run(commit: str) -> str:
    """The newest passed run of the Release workflow that built what is in this commit."""
    runs = json.loads(run("gh", "run", "list", "--workflow", "release.yml", "--branch", "main", "--status", "success",
                          "--limit", "20", "--json", "databaseId,headSha"))
    known = set(run("git", "rev-list", commit).splitlines())
    for r in runs:
        if r["headSha"] in known:
            changed = run("git", "diff", "--name-only", "--no-renames", r["headSha"], commit).splitlines()
            if all(name in DOCUMENTS or name.startswith(("docs/", "sbom/")) for name in changed):
                return str(r["databaseId"])
    raise Stop("the Release workflow has not passed for this program; run it on main first")


def main() -> int:
    create = sys.argv[1:] == ["--create"]
    if sys.argv[1:] and not create:
        print(__doc__)
        return 2
    ver = version()
    tag = f"v{ver}"
    try:
        repo = run("gh", "repo", "view", "--json", "nameWithOwner", "-q", ".nameWithOwner")
        commit = run("git", "rev-parse", "HEAD")
        if run("git", "status", "--porcelain") or commit != run("gh", "api", f"repos/{repo}/commits/main", "-q", ".sha"):
            raise Stop("this folder is not exactly what is on main; commit, push or pull first")

        # Both lists come back empty when there is nothing, so an error here always stops the script.
        releases = run("gh", "api", "--paginate", f"repos/{repo}/releases", "-q", ".[].tag_name").splitlines()
        tags = run("gh", "api", f"repos/{repo}/git/matching-refs/tags/{tag}", "-q", ".[].ref").splitlines()
        if tag in releases:
            raise Stop(f"a release or draft for {tag} exists already")
        if f"refs/tags/{tag}" in tags:
            raise Stop(f"the tag {tag} exists already")

        source = tested_run(commit)
        with tempfile.TemporaryDirectory(prefix="volundex-release-") as tmp:
            folder = Path(tmp) / "files"
            run("gh", "run", "download", source, "--name", "volundex-release", "--dir", str(folder))
            files = check_files(folder, ver)
            print(f"{tag} of {repo}, commit {commit[:12]}, run {source}")
            for f in files:
                print(f"  {f.stat().st_size:>10,}  {f.name}")
            if not create:
                print("All checks passed. Nothing was made; add --create to make the draft.")
                return 0
            notes = Path(tmp) / "notes.md"
            notes.write_text((ROOT / ".github/release-notes.md").read_text(encoding="utf-8").replace("VERSION", ver), encoding="utf-8")
            print(run("gh", "release", "create", tag, *map(str, files), "--draft", "--target", commit,
                      "--title", f"Volundex {ver}", "--notes-file", str(notes)))
            print("Draft made. Test these files, then publish it by hand.")
    except Stop as why:
        print(f"Stopped, nothing was made: {why}")
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
