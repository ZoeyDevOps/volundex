"""Exercise the Windows scan error contract through the CLI and loopback API."""
from pathlib import Path
import argparse
import json
import os
import re
import subprocess
import tempfile
import time
from urllib.request import build_opener, ProxyHandler, Request


def require(ok, label):
    if not ok:
        raise RuntimeError(label)
    print("PASS", label)


def check_api(exe, env, parent, blocked, deep):
    token = os.urandom(24).hex()
    server = subprocess.Popen([exe, "serve", "--port", "0", "--token", token, "--no-open", "--no-history"],
                              env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, encoding="utf-8")
    try:
        for _ in range(20):
            address = re.search(r"serving (http://(?:localhost|127\.0\.0\.1):[0-9]+)", server.stdout.readline())
            if address:
                break
        if not address:
            raise RuntimeError("no loopback server address")
        client = build_opener(ProxyHandler({}))

        def fetch(route, data=None):
            req = Request(address[1] + route, json.dumps(data).encode() if data else None,
                          {"Authorization": "Bearer " + token, "Content-Type": "application/json"})
            with client.open(req, timeout=10) as response:
                return response.read().decode()

        scans = "/api/v1/scans"
        for path, state, denied in [(parent, "done", 1), (blocked, "error", 1), (deep, "done", 0)]:
            job = json.loads(fetch(scans, {"path": str(path), "engine": "walk"}))["id"]
            route = scans + "/" + job
            for _ in range(150):
                result = json.loads(fetch(route))
                if result["state"] != "running":
                    break
                time.sleep(0.05)
            progress = result["progress"]
            require(result["state"] == state and progress["denied_opens"] == progress["errors"] == denied,
                    f"job path length {len(str(path))} state={state} denied_opens={denied}")
            entry = next(s for s in json.loads(fetch(scans))["scans"] if s["id"] == job)
            require(entry["denied_opens"] == denied, "scan list count")
            require(any(line.startswith('volundex_scan_denied_opens{id="' + job + '"') and line.endswith(f" {denied}")
                        for line in fetch("/metrics").splitlines()), "Prometheus gauge")
            if path == parent:
                children = json.loads(fetch(route + "/children/0"))["children"]
                child = next(c for c in children if c["name"] == "blocked")
                node = json.loads(fetch(route + "/children/" + str(child["id"])))["node"]
                require(child["errors"] == node["errors"] == 1, "child and selected node agree")
                totals = json.loads(fetch(route + "/export?format=json"))["totals"]
                require(totals["denied_opens"] == 1 and totals["size"] == 3, "export keeps readable bytes")
    finally:
        server.terminate()
        server.wait(timeout=10)
        server.stdout.close()


def run(exe):
    with tempfile.TemporaryDirectory(prefix="volundex-denied-") as tmp:
        base = Path(tmp)
        parent = base / "parent"
        blocked = parent / "blocked"
        blocked.mkdir(parents=True)
        (parent / "ok").write_bytes(b"abc")
        data = base / "data"
        data.mkdir()
        env = dict(os.environ, LOCALAPPDATA=str(data), VOLUNDEX_DATA_DIR=str(data))
        acl = ["icacls", str(blocked)]
        deep = base / ("x" * 128) / ("y" * 134)
        os.makedirs("\\\\?\\" + str(deep))
        try:
            subprocess.run(acl + ["/deny", "*S-1-1-0:(RD)"], check=True, stdout=subprocess.DEVNULL)
            try:
                def scan(*args):
                    return subprocess.run([exe, "scan", *args, "--quiet", "--engine", "walk", "--no-history"],
                                          capture_output=True, env=env, timeout=30)

                report = base / "scan.json"
                result = scan(parent, "--json", report)
                require(result.returncode == 0 and json.loads(report.read_bytes())["totals"]["denied_opens"] == 1,
                        "JSON report keeps the denial count")
                require(b"error 5): 1" in scan(parent).stderr, "quiet text warns on stderr")
                paths = base / "paths.txt"
                paths.write_text(f"{parent}\n{blocked}\n", encoding="utf-8")
                result = scan("--paths-file", paths, "--json")
                rows = json.loads(result.stdout)["paths"]
                require(result.returncode == 1 and [(r["ok"], r["denied_opens"]) for r in rows] ==
                        [(True, 1), (False, 1)], "paths JSON distinguishes partial and failed roots")
                require(scan(deep).returncode == 0, f"CLI accepts {len(str(deep))} characters")
                check_api(exe, env, parent, blocked, deep)
            finally:
                subprocess.run(acl + ["/remove:d", "*S-1-1-0"], check=True, stdout=subprocess.DEVNULL)
        finally:
            for directory in (deep, deep.parent):
                os.rmdir("\\\\?\\" + str(directory))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", type=Path, default=Path("build-cli/volundex.exe"))
    run(parser.parse_args().exe.resolve())

