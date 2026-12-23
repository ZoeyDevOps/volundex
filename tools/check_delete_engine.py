#!/usr/bin/env python3
"""Check how the delete engine deletes, by reading its source.

A permanent delete has to work on the open handle of the file that was checked.
A call that takes a path could remove another file by then, so none may appear
in the files that make up the engine. The same goes for the two flags that are
wrong here: "delete on close" fails on such a handle (error 50), and POSIX
semantics take a file away from under a program that uses it. And the Recycle
Bin part must never reach the permanent part.

Exit 0 when the source follows the rules, 1 with a list of what does not.
"""
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
ENGINE = ["src/delete.cpp", "src/delete.h", "src/delete_rules.cpp", "src/api_delete.cpp", "src/api_delete.h", "src/cli_delete.cpp"]

BANNED = {
    r"\bDeleteFile(A|W|Transacted\w*)?\s*\(": "deletes by path",
    r"\bRemoveDirectory(A|W|Transacted\w*)?\s*\(": "deletes by path",
    r"\b(Nt|Zw)DeleteFile\b": "deletes by path",
    r"\bSHFileOperation(A|W)?\b": "deletes by path",
    r"\bfilesystem\s*::\s*remove|\bfs\s*::\s*remove|\bremove_all\s*\(": "deletes by path",
    r"\b_?w?(unlink|rmdir)\s*\(|\b_wremove\s*\(|\bstd::remove\s*\(\s*\w+\.c_str": "deletes by path",
    r"\bMoveFile(Ex|WithProgress)?(A|W)?\s*\(|\bCopyFile\w*\s*\(|\bReplaceFile\w*\s*\(": "moves or copies",
    r"FILE_FLAG_DELETE_ON_CLOSE|FILE_DELETE_ON_CLOSE|DISPOSITION_FLAG_ON_CLOSE|DISPOSITION_ON_CLOSE": "delete on close",
    r"POSIX_SEMANTICS": "POSIX semantics",
    r"\bMoveItem\b|\bCopyItem\b|\bRenameItem\b": "moves or copies",
    r"\bShellExecute\w*\s*\([^;]*runas|\"runas\"": "asks for administrator rights",
}


def code_only(text):
    """The source without comments and without the content of strings."""
    out = re.sub(r"/\*.*?\*/", " ", text, flags=re.S)
    lines = []
    for line in out.splitlines():
        # A string stays when it may name something that is banned ("runas").
        line = re.sub(r'(?<!:)//.*$', "", line)
        lines.append(line)
    return "\n".join(lines)


def body_of(text, head):
    """The braces that follow the first match of `head`."""
    m = re.search(head, text)
    if not m:
        return None
    depth, i = 0, text.index("{", m.end() - 1)
    for j in range(i, len(text)):
        depth += {"{": 1, "}": -1}.get(text[j], 0)
        if depth == 0:
            return text[i:j + 1]
    return None


def problems(files):
    bad = []
    for name, text in files.items():
        code = code_only(text)
        for n, line in enumerate(code.splitlines(), 1):
            for pattern, why in BANNED.items():
                if re.search(pattern, line):
                    bad.append(f"{name}:{n}: {why}: {line.strip()[:90]}")
    engine = code_only(files["src/delete.cpp"])
    calls = re.findall(r"SetFileInformationByHandle\s*\(", engine)
    if len(calls) != 1:
        bad.append(f"src/delete.cpp: {len(calls)} calls of SetFileInformationByHandle, there must be one (dispose)")
    dispose = body_of(engine, r"DWORD dispose\(HANDLE h, const Entry& e\) const \{")
    if not dispose:
        bad.append("src/delete.cpp: dispose() is not there")
    else:
        if "info{0x00000001u}" not in dispose:
            bad.append("src/delete.cpp: dispose() does not start with the plain DELETE flag (0x1)")
        more = re.findall(r"info\.Flags\s*(\|?=)\s*(\w+)", dispose)
        if more != [("|=", "0x00000010u")]:
            bad.append(f"src/delete.cpp: dispose() changes the flags in another way than read-only: {more}")
        if "plan->readonly" not in dispose:
            bad.append("src/delete.cpp: read-only files are not tied to the choice of the person")
    if len(re.findall(r"\bDeleteItem\s*\(", engine)) != 1:
        bad.append("src/delete.cpp: the shell's DeleteItem must be called in one place")
    for flag in ("FOFX_RECYCLEONDELETE", "FOFX_EARLYFAILURE", "kRecycleIfPossible = 0x80", r"refused = !\(flags & kRecycleIfPossible\)", "in_bin = now != nullptr"):
        if not re.search(flag, engine):
            bad.append(f"src/delete.cpp: {flag} is gone from the Recycle Bin part")
    # In Run::go the Recycle Bin branch ends with `continue`, before anything
    # that disposes.
    go = body_of(engine, r"Result Run::go\([^)]*\) \{")
    branch = body_of(go, r"if \(p\.mode == Mode::recycle\) \{") if go else None
    if not branch:
        bad.append("src/delete.cpp: Run::go has no Recycle Bin branch")
    else:
        if re.search(r"dispose|empty_folder", branch):
            bad.append("src/delete.cpp: the Recycle Bin branch reaches the permanent delete")
        if not re.search(r"continue;\s*\}$", branch):
            bad.append("src/delete.cpp: the Recycle Bin branch does not end with continue")
    return bad


def main():
    files = {n: (ROOT / n).read_text(encoding="utf-8") for n in ENGINE}
    bad = problems(files)
    # The check has to see what it is for.
    d = files["src/delete.cpp"]
    for what, old, new in (
        ("a delete by path", "std::vector<Listed> l;", "DeleteFileW(path.c_str());"),
        ("delete on close", "info{0x00000001u}", "info{0x00000009u}"),
        ("POSIX semantics", "info.Flags |= 0x00000010u", "info.Flags |= 0x00000012u"),
        ("a second dispose", "Result Run::go(", "void x(HANDLE h) { SetFileInformationByHandle(h, 4, 0, 0); }\nResult Run::go("),
    ):
        if old not in d or not problems({**files, "src/delete.cpp": d.replace(old, new, 1)}):
            bad.append(f"this check does not notice {what}")
    for b in bad:
        print(b)
    print("delete engine: " + (f"{len(bad)} problem(s)" if bad else "OK, by handle only, no banned call or flag"))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
