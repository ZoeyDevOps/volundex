#!/usr/bin/env python3
"""Check how `volundex serve` lets a browser in, against the built program.

In a terminal it prints a link that signs a browser in once, plus the access
token. Anywhere else (a log file, a service journal) it prints neither. This
starts the program both ways, uses the link twice and signs in with the token.
Standard library only; Windows and Linux.

    python tools/check_sign_in.py build/volundex.exe
"""
import http.client
import os
import re
import subprocess
import sys
import tempfile
import time
from pathlib import Path

failed = 0


def check(name, ok, detail=""):
    global failed
    failed += not ok
    print("PASS" if ok else "FAIL", name, "" if ok else detail)


def ask(port, method, path, **headers):
    con = http.client.HTTPConnection("127.0.0.1", port, timeout=10)
    try:
        con.request(method, path, "{}" if method == "POST" else None,
                    {"Content-Type": "application/json", **headers})
        res = con.getresponse()
        res.read()
        return res.status, res.getheader("Set-Cookie") or "", res.getheader("Location") or ""
    finally:
        con.close()


def wait_for(read, pattern):
    text = ""
    for _ in range(200):
        text = read()
        found = re.search(pattern, text, re.S)
        if found:
            return found, text
        time.sleep(0.05)
    raise SystemExit(f"FAIL the program did not print {pattern!r}\n{text}")


def console_text(pid):
    """What the console window of process `pid` shows (Windows)."""
    import ctypes
    from ctypes import wintypes
    k = ctypes.WinDLL("kernel32", use_last_error=True)
    k.CreateFileW.restype = wintypes.HANDLE
    k.FreeConsole()
    if not k.AttachConsole(pid):
        return ""
    out = k.CreateFileW("CONOUT$", 0xC0000000, 3, None, 3, 0, None)
    size = 120 * 60
    buf = ctypes.create_unicode_buffer(size + 1)
    got = wintypes.DWORD()
    k.ReadConsoleOutputCharacterW(wintypes.HANDLE(out), buf, size, wintypes.DWORD(0), ctypes.byref(got))
    return buf.value


def in_terminal(exe, env):
    """Start `serve` in a terminal of its own; return (process, reader)."""
    cmd = [exe, "serve", "--port", "0", "--no-history"]
    if os.name == "nt":
        info = subprocess.STARTUPINFO()
        info.dwFlags, info.wShowWindow = subprocess.STARTF_USESHOWWINDOW, 0
        p = subprocess.Popen(cmd, env=env, startupinfo=info, creationflags=subprocess.CREATE_NEW_CONSOLE)
        return p, lambda: subprocess.run([sys.executable, __file__, "--console", str(p.pid)],
                                         capture_output=True, text=True, encoding="utf-8").stdout
    import pty
    main, side = pty.openpty()
    p = subprocess.Popen(cmd, env=env, stdin=side, stdout=side, stderr=side)
    os.close(side)
    os.set_blocking(main, False)
    seen = []

    def read():
        try:
            seen.append(os.read(main, 65536).decode())
        except BlockingIOError:
            pass
        return "".join(seen)
    return p, read


def main():
    if len(sys.argv) == 3 and sys.argv[1] == "--console":
        sys.stdout.reconfigure(encoding="utf-8")
        print(console_text(int(sys.argv[2])))
        return 0
    exe = str(Path(sys.argv[1]).resolve())
    with tempfile.TemporaryDirectory(prefix="volundex-signin-", ignore_cleanup_errors=True) as base:
        env = dict(os.environ, LOCALAPPDATA=base, VOLUNDEX_DATA_DIR=base)

        p, read = in_terminal(exe, env)
        try:
            m, text = wait_for(read, r"sign-in link http://127\.0\.0\.1:(\d+)(/\?key=[0-9a-f]{32}).*?access token ([0-9a-f]{32})")
            port, link, token = int(m[1]), m[2], m[3]
            check("terminal: the link does not hold the token", token not in link and "token=" not in text)
            status, cookie, where = ask(port, "GET", link)
            check("the link signs a browser in", status == 303 and where == "/" and token in cookie, (status, where))
            check("the cookie is closed to scripts and other sites", "HttpOnly" in cookie and "SameSite=Strict" in cookie)
            status, again, _ = ask(port, "GET", link)
            check("the link does nothing the second time", status == 200 and not again, (status, again))
            check("the token in an address does nothing", not ask(port, "GET", "/?token=" + token)[1])
            check("the API refuses a visitor without the cookie", ask(port, "GET", "/api/v1/meta")[0] == 401)
            name = cookie.split(";")[0]
            check("the API accepts the cookie", ask(port, "GET", "/api/v1/meta", Cookie=name)[0] == 200)
            check("a wrong token is refused", ask(port, "POST", "/api/v1/session", Authorization="Bearer nope")[:2] == (401, ""))
            status, back, _ = ask(port, "POST", "/api/v1/session", Authorization="Bearer " + token)
            check("the token itself signs in again", status == 204 and back == cookie, (status, back))
        finally:
            p.kill()
            p.wait()

        log, secret = Path(base, "serve.log"), Path(base, "token.txt")
        secret.write_text("a-token-of-my-own\n")
        secret.chmod(0o600)
        with log.open("w") as out:
            p = subprocess.Popen([exe, "serve", "--port", "0", "--no-history", "--token-file", str(secret)],
                                 env=env, stdout=out, stderr=out)
        try:
            m, text = wait_for(lambda: log.read_text(encoding="utf-8"), r"serving http://127\.0\.0\.1:(\d+)/\n.*Ctrl\+C")
            check("a log file gets no link and no token", "key=" not in text and "a-token" not in text, text)
            check("the token from the file is the one that works",
                  ask(int(m[1]), "GET", "/api/v1/meta", Authorization="Bearer a-token-of-my-own")[0] == 200)
        finally:
            p.kill()
            p.wait()
        trail = "".join(f.read_text(encoding="utf-8", errors="replace") for f in Path(base).rglob("audit*.log"))
        check("the audit log has the sign-ins and no secrets",
              trail.count("session.start") == 2 and token not in trail and link[2:] not in trail, trail)
    print("OK" if not failed else f"{failed} failed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
