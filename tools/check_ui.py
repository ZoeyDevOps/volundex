#!/usr/bin/env python3
"""Measure the Volundex page in a real browser.

    python tools/check_ui.py                      # build-cli/volundex.exe, Microsoft Edge
    python tools/check_ui.py --exe build2/volundex.exe --shots out/

Starts the program on a small folder made for the test, opens its page in a
headless Edge or Chrome and looks at what a person would run into: a pane too
low to read, a column behind a scrollbar, a header cut short, a button too
small to hit, a word nobody translated, "1 files". It talks to the browser
over its DevTools socket with the standard library only.

Exit 0 when everything holds, 1 when something does not, 2 when it could not
run (no browser, no program).
"""
import argparse
import base64
import json
import os
import re
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path
from urllib.request import urlopen

ROOT = Path(__file__).resolve().parent.parent
BROWSERS = [
    r"C:\Program Files (x86)\Microsoft\Edge\Application\msedge.exe",
    r"C:\Program Files\Microsoft\Edge\Application\msedge.exe",
    r"C:\Program Files\Google\Chrome\Application\chrome.exe",
    "/usr/bin/microsoft-edge", "/usr/bin/google-chrome", "/usr/bin/chromium",
]
# (width, height): a desktop, two laptops with their taskbars, half a laptop
# screen (or 200% zoom), a phone and the narrowest width WCAG 1.4.10 names.
MIN_CHECKS = 287
SIZES = [(2560, 1440), (1920, 1080), (1920, 1000), (1440, 900), (1366, 768),
         (1366, 690), (1280, 800), (1280, 720), (1024, 700), (960, 540),
         (764, 429), (666, 521), (640, 400), (480, 800), (320, 640)]



class Page:
    """The few DevTools calls this needs, over one WebSocket."""

    def __init__(self, ws_url: str):
        host, port, path = re.match(r"ws://([^:/]+):(\d+)(/.*)", ws_url).groups()
        self.s = socket.create_connection((host, int(port)), timeout=60)
        key = base64.b64encode(os.urandom(16)).decode()
        self.s.sendall((f"GET {path} HTTP/1.1\r\nHost: {host}:{port}\r\nUpgrade: websocket\r\n"
                        f"Connection: Upgrade\r\nSec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\n\r\n").encode())
        head = b""
        while b"\r\n\r\n" not in head:
            head += self.s.recv(1)
        if b" 101 " not in head.split(b"\r\n")[0]:
            raise RuntimeError("the browser refused the DevTools connection")
        self.n = 0
        self.errors = []

    def _read(self, n):
        out = b""
        while len(out) < n:
            part = self.s.recv(n - len(out))
            if not part:
                raise RuntimeError("the browser closed the connection")
            out += part
        return out

    def _message(self):
        data = b""
        while True:
            a, b = self._read(2)
            size = b & 127
            if size == 126:
                size = struct.unpack(">H", self._read(2))[0]
            elif size == 127:
                size = struct.unpack(">Q", self._read(8))[0]
            data += self._read(size)
            if a & 0x80:
                return json.loads(data) if a & 15 in (0, 1) else {}

    def call(self, method, **params):
        self.n += 1
        body = json.dumps({"id": self.n, "method": method, "params": params}).encode()
        mask = os.urandom(4)
        size = len(body)
        head = b"\x81" + (bytes([0x80 | size]) if size < 126 else
                          b"\xfe" + struct.pack(">H", size) if size < 65536 else b"\xff" + struct.pack(">Q", size))
        self.s.sendall(head + mask + bytes(c ^ mask[i & 3] for i, c in enumerate(body)))
        while True:
            m = self._message()
            if m.get("method") == "Runtime.exceptionThrown":
                d = m["params"]["exceptionDetails"]
                self.errors.append(d.get("exception", {}).get("description", d.get("text", ""))[:200])
            if m.get("id") == self.n:
                if "error" in m:
                    raise RuntimeError(f"{method}: {m['error']}")
                return m.get("result", {})

    def js(self, code):
        r = self.call("Runtime.evaluate", expression=code, awaitPromise=True, returnByValue=True)
        if "exceptionDetails" in r:
            raise RuntimeError(r["exceptionDetails"].get("exception", {}).get("description", "error in the test script"))
        return r["result"].get("value")

    def size(self, w, h):
        self.call("Emulation.setDeviceMetricsOverride", width=w, height=h, deviceScaleFactor=1, mobile=False)
        self.settle()

    def settle(self):
        self.js("new Promise(r=>{let n=0;(function f(){++n<6?requestAnimationFrame(f):setTimeout(r,120)})()})")

    def key(self, key, code=0):
        for kind in ("rawKeyDown", "keyUp"):
            self.call("Input.dispatchKeyEvent", type=kind, key=key, code="Space" if key == " " else key, windowsVirtualKeyCode=code)
        self.settle()


HELPERS = r"""
window.T = {
  box: s => { const e = document.querySelector(s); if (!e) return null; const r = e.getBoundingClientRect();
              return { w: Math.round(r.width), h: Math.round(r.height) }; },
  seen: e => { const r = e.getBoundingClientRect(), c = getComputedStyle(e);
               return r.width > 0 && r.height > 0 && c.visibility !== 'hidden' && !e.closest('.sr-only,[hidden]'); },
  // Controls and headings whose text is cut off, sideways or at the bottom.
  cut: () => [...document.querySelectorAll('button,summary,label,h1,h2,h3,[role=tab],.lbl,option:checked')]
    .filter(e => T.seen(e) && e.textContent.trim() && !e.closest('table,[role=row],[role=treegrid]') && getComputedStyle(e).overflow !== 'visible'
      && (e.scrollWidth > e.clientWidth + 1 || e.scrollHeight > e.clientHeight + 1))
    .map(e => `${T.name(e)} "${e.textContent.trim().slice(0, 24)}" ${e.scrollWidth}x${e.scrollHeight} in ${e.clientWidth}x${e.clientHeight}`),
  // null: the focus left the page. '': some of the focused element can be seen. Else its name.
  focus: () => { const e = document.activeElement; if (!e || e === document.body) return null;
    const r = e.getBoundingClientRect(), xs = [.1, .5, .9].map(f => r.left + r.width * f), ys = [.1, .5, .9].map(f => r.top + r.height * f);
    for (const x of xs) for (const y of ys) { const hit = document.elementFromPoint(x, y); if (hit && (hit === e || e.contains(hit) || hit.contains(e) && getComputedStyle(e).opacity === '0')) return ''; }
    return `${T.name(e)} ${Math.round(r.left)},${Math.round(r.top)} ${Math.round(r.width)}x${Math.round(r.height)}`; },
  name: e => e.id || (e.className && String(e.className).split(' ')[0]) || e.tagName.toLowerCase(),
  // Pointer targets under 24 x 24 px (WCAG 2.5.8). Dividers move by 12 px
  // tracks along their whole length and by keyboard.
  small: () => [...document.querySelectorAll('button,summary,select,input,a[href],[role=tab],[role=button]')]
    .filter(e => T.seen(e) && !e.closest('p,li') && e.type !== 'checkbox' && e.type !== 'radio')
    .filter(e => { const r = e.getBoundingClientRect(); return r.width < 23.5 || r.height < 23.5; })
    .map(e => { const r = e.getBoundingClientRect(); return T.name(e) + ' ' + Math.round(r.width) + 'x' + Math.round(r.height); }),
  // Words a reader sees or hears, with where they are.
  words: () => { const out = {}; const w = document.createTreeWalker(document.body, NodeFilter.SHOW_TEXT);
    const put = (e, kind, s) => { s = s.trim(); if (s) out[[...path(e)].join('>') + '|' + kind] = s; };
    function* path(e) { for (; e && e !== document.body; e = e.parentElement) yield T.name(e) + [...(e.parentElement || e).children].indexOf(e); }
    for (let n; (n = w.nextNode());) if (n.parentElement && T.seen(n.parentElement) && !n.parentElement.closest('script,style,code,canvas')) put(n.parentElement, 'text', n.data);
    document.querySelectorAll('[title],[aria-label],[placeholder]').forEach(e => { if (T.seen(e)) for (const a of ['title', 'aria-label', 'placeholder']) put(e, a, e.getAttribute(a) || ''); });
    return out; },
};
"""


# Answers for the delete dialogs where the program does not run as administrator
# and says no to Admin mode. With rights the same checks talk to the program
# itself, and its preview must have the fields that this one has.
PLAN = {
    "planId": "p1", "planMs": 300000, "scan": "", "mode": "", "allowed": True,
    "totals": {"items": 5, "files": 3, "dirs": 2, "bytes": 1200, "alloc": 4096}, "freed": 4096,
    "items": [{"path": "", "name": "", "isDir": True, "isLink": False, "skipped": False, "links": 1, "important": False,
               "totals": {"items": 5, "files": 3, "dirs": 2, "bytes": 1200, "alloc": 4096}, "warnings": []}],
    "listed": 1, "selected": 1, "warnings": [{"code": "readonly", "count": 1, "param": "includeReadOnly", "included": False}],
    "blockers": [], "needsConfirm": {"deleteWord": False, "count": 0, "paths": []},
    "recycleBin": {"account": "DESK\\tester", "sameAccount": True, "used": 1048576, "capacity": 1073741824},
    "volume": "C:", "volumeFree": 50000000000, "leftMs": 600000,
}
STAND_IN = r"""
(() => {
  const real = window.fetch, plan = PLAN_HERE;
  const admin = { available: true, reason: '', canRecycle: true, canPermanent: true, idleMs: 600000, account: 'DESK\\tester', sameAccount: true };
  const say = (status, o) => new Response(JSON.stringify(o), { status, headers: { 'Content-Type': 'application/json' } });
  const no = (status, code, details) => ({ status, o: { error: code, code, details } });
  window.D = { sent: [], answers: ALL_HERE, blocker: null, refuse: null, result: null };
  window.fetch = async (url, init) => {
    const path = new URL(url, location.href).pathname.replace('/api/v1', ''), body = init && init.body ? JSON.parse(init.body) : {};
    if (path === '/delete' && init.method === 'POST') {
      D.sent.push(body);
      if (D.result) return say(202, { id: 'job', state: 'deleting', total: 5, leftMs: 600000 });
      if (D.answers) return say(D.refuse.status, D.refuse.o);
      if (!D.real) throw new Error('this check must not delete');
    }
    if (path === '/delete/job') return say(200, { id: 'job', scan: body.scan, mode: 'recycle', total: 5, count: 5, bytes: 1200, cancelling: false,
      newScan: '', scanLost: false, ...D.result });
    if (path === '/delete/preview' && (D.answers || D.blocker)) {
      const p = structuredClone(plan), forever = body.mode === 'permanent';
      Object.assign(p, { scan: body.scan, mode: body.mode, needsConfirm: { deleteWord: forever, count: 0, paths: [] } });
      if (forever) delete p.recycleBin;
      p.warnings.forEach(w => { w.included = !!body[w.param]; });
      const stop = D.blocker || (!forever && !body.includeReadOnly ? no(409, 'recycle-skipped-inside') : null);
      if (!stop) return say(200, D.plan = p);
      delete p.planId;
      return say(stop.status, { ...p, allowed: false, blockers: [stop.o], ...stop.o });
    }
    if (D.answers && path === '/admin/mode') return say(200, body.enable ? { enabled: true, token: 't', leftMs: 600000, ...admin } : { enabled: false });
    const r = await real(url, init);
    if (path === '/delete/preview') D.plan = await r.clone().json();
    if (!D.answers || path !== '/meta' || !r.ok) return r;
    return say(200, { ...await r.json(), admin });
  };
  D.no = no;
})();
"""


def fields(v, at=""):
    """Every field of an answer, as "items.path"."""
    if isinstance(v, dict):
        return {f for k, x in v.items() for f in {at + k} | fields(x, at + k + ".")}
    return {f for x in v for f in fields(x, at)} if isinstance(v, list) else set()


def make_folder(base: Path) -> Path:
    """Folders with one file, with none and with many, of several ages. Two are over 1 GiB, which the lists print in
    bold: that space is reserved, not written."""
    root = base / "Holiday photos and other things"
    now = time.time()
    plan = [("one file", 1, 40), ("many", 30, 6), ("many/deeper", 3, 300), ("old", 4, 90), ("older still", 2, 500)]
    for i, (name, count, kb) in enumerate(plan):
        d = root / name
        d.mkdir(parents=True, exist_ok=True)
        for k in range(count):
            f = d / f"picture {k}.jpg"
            with open(f, "wb") as h:
                h.truncate(kb * 1024 * 1100)
            age = [2, 60, 450, 1250, 2100][i] * 86400
            os.utime(f, (now - age, now - age))
    (root / "empty").mkdir()
    (root / "single.txt").write_text("one file at the top")
    return root


def run(a) -> int:
    exe = Path(a.exe).resolve() if a.exe else ROOT / "build-cli" / ("volundex.exe" if os.name == "nt" else "volundex")
    browser = a.browser or next((b for b in BROWSERS if Path(b).exists()), None)
    if not exe.exists() or not browser:
        print(f"check_ui: cannot run: {'no program at ' + str(exe) if not exe.exists() else 'no Edge or Chrome found'}")
        return 2
    results = []

    def check(name, ok, detail=""):
        results.append(ok)
        if not ok or a.verbose:
            print(f"{'PASS' if ok else 'FAIL'}  {name}  {detail}")

    base = Path(tempfile.mkdtemp(prefix="volundex-ui-"))
    server = view = page = None
    try:
        folder = make_folder(base)
        env = dict(os.environ, LOCALAPPDATA=str(base / "data"), VOLUNDEX_DATA_DIR=str(base / "data"))
        (base / "data").mkdir()
        token = os.urandom(24).hex()
        server = subprocess.Popen([str(exe), "serve", "--port", "0", "--token", token, "--no-open", "--no-history"], env=env,
                                  stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, encoding="utf-8")
        url = None
        for _ in range(20):
            m = re.search(r"serving (http://\S+)", server.stdout.readline())
            if m:
                url = m.group(1)
                break
        if not url:
            print("check_ui: the program did not say where it listens")
            return 2
        profile = base / "browser"
        view = subprocess.Popen([browser, "--headless=new", "--remote-debugging-port=0", f"--user-data-dir={profile}",
                                 "--no-first-run", "--no-default-browser-check", "--disable-extensions", "--disable-background-networking", "--lang=en-US",
                                 "--window-size=1440,900", "about:blank"],
                                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        port_file = profile / "DevToolsActivePort"
        port = ""
        for _ in range(600):    # a busy computer can need half a minute to start a browser
            try:
                port = port_file.read_text().split()[0]
                break
            except (OSError, IndexError):    # not there yet, or still being written
                time.sleep(0.1)
        if not port:
            sys.exit(f"check_ui: the browser did not start within a minute (exit code {view.poll()})")
        address = None
        until = time.monotonic() + 60    # the port can be open long before the browser answers
        while not address:
            try:
                tabs = json.load(urlopen(f"http://127.0.0.1:{port}/json", timeout=10))
                address = next((t["webSocketDebuggerUrl"] for t in tabs if t["type"] == "page"), None)
            except (OSError, ValueError):
                pass
            if not address and time.monotonic() > until:
                sys.exit("check_ui: the browser started and did not answer within a minute")
            if not address:
                time.sleep(0.2)
        page = Page(address)
        page.call("Runtime.enable")
        page.call("Page.enable")
        page.call("Emulation.setFocusEmulationEnabled", enabled=True)

        def load():
            page.call("Page.navigate", url=url)
            for _ in range(100):
                if page.js("document.readyState === 'complete' && !!document.getElementById('scan-path')"):
                    break
                time.sleep(0.05)
            page.js(HELPERS + "0")

        def shot(name):
            if a.shots:
                Path(a.shots).mkdir(parents=True, exist_ok=True)
                data = page.call("Page.captureScreenshot", format="png")["data"]
                (Path(a.shots) / f"{name}.png").write_bytes(base64.b64decode(data))

        def sign_in(text):
            page.js(f"document.querySelector('#signin-token').value={json.dumps(text)};document.querySelector('#signin button').click()")

        # Without a sign-in link the page asks for the token, and says so when it is wrong.
        page.size(320, 640)
        url = url.split("?")[0]
        load()
        page.js("localStorage.clear()")
        url += "?key=spent"
        load()
        for _ in range(100):
            if page.js("!document.querySelector('#signin').hidden"):
                break
            time.sleep(0.05)
        check("sign-in box shown and focused", page.js("T.seen(document.querySelector('#signin-token')) && document.activeElement.id === 'signin-token'"))
        check("sign-in box fits a narrow window", page.js("document.documentElement.scrollWidth<=innerWidth && "
              "document.querySelector('#signin button').getBoundingClientRect().right<=innerWidth"))
        check("spent key leaves the address", page.js("location.search === ''"))
        sign_in("wrong")
        for _ in range(100):
            if page.js("document.querySelector('#signin-wrong').textContent"):
                break
            time.sleep(0.05)
        check("wrong token is explained", page.js("document.querySelector('#signin-wrong').textContent.length > 10 && !document.querySelector('#signin').hidden"))
        sign_in(token)
        for _ in range(100):
            if page.js("document.readyState === 'complete' && !!document.getElementById('signin') && document.getElementById('signin').hidden && !!document.querySelector('.conn[data-state=ok]')"):
                break
            time.sleep(0.05)
        check("token signs in", page.js("document.getElementById('signin').hidden && !!document.querySelector('.conn[data-state=ok]')"))
        check("token stays out of page storage", page.js(f"!JSON.stringify([document.cookie, localStorage, sessionStorage, location.href]).includes({json.dumps(token)})"))
        url = url.split("?")[0]
        page.size(1440, 900)
        load()
        page.js(f"(()=>{{const p=document.getElementById('scan-path');p.value={json.dumps(str(folder))};"
                "p.dispatchEvent(new Event('input',{bubbles:true}));p.closest('form').requestSubmit()})()")
        for _ in range(100):
            if page.js("document.querySelectorAll('#ct-scroll .dt-row').length > 3 && !document.getElementById('core-sample').hidden"):
                break
            time.sleep(0.1)
        page.settle()
        check("scan shown", page.js("document.querySelectorAll('#ct-scroll .dt-row').length") >= 5)

        check("login leaves a clean address", page.js("location.search === '' && location.hash === ''"))
        check("same-origin script, no inline code or style attributes",
              page.js("document.querySelectorAll('script:not([src]),[style],style,[onclick]').length===0 && "
                      "[...document.scripts].every(e=>new URL(e.src).origin===location.origin)"))
        check("column chooser visible with filters closed", page.js("T.seen(document.querySelector('#col-btn')) && document.querySelector('#flt-bar').hidden"))
        page.js("document.querySelector('#col-btn').click()")
        check("chooser opens and takes focus", page.js("document.querySelector('#col-bar').contains(document.activeElement)"))
        page.key("Escape", 27)
        check("chooser returns focus", page.js("document.activeElement.id === 'col-btn'"))
        for name, value in [("prefers-reduced-motion", "reduce"), ("prefers-contrast", "more"),
                            ("prefers-color-scheme", "light"), ("prefers-color-scheme", "dark")]:
            page.call("Emulation.setEmulatedMedia", features=[{"name": name, "value": value}])
            page.settle()
            check(name + " " + value, page.js(f"matchMedia('({name}: {value})').matches"))
            if name == "prefers-reduced-motion":
                check("no moving rings or strip in reduced motion",
                      page.js("document.getAnimations().every(a=>a.playState!=='running')"))
            if name == "prefers-color-scheme":
                check("automatic theme follows " + value,
                      page.js("getComputedStyle(document.documentElement).colorScheme") == value)
        page.call("Emulation.setEmulatedMedia", features=[])
        # The logo is drawn in the page as well as in brand/: after a new design they all have to be the new one.
        shapes = re.findall(r' d="([^"]+)"', (ROOT / "brand/mark-light.svg").read_text(encoding="utf-8"))
        for spot in ("brand-mark", "welcome-mark"):
            there = page.js(f"[...document.querySelectorAll('.{spot} path')].map(p=>p.getAttribute('d'))")
            check(f"logo in {spot} is the one in brand/", there == shapes, f"{len(there)} shapes")

        for w, h in SIZES:
            page.size(w, h)
            at = f"{w}x{h}"
            m = page.js("""(()=>{const s=document.querySelector('#ct-scroll');return {
              page: document.documentElement.scrollWidth - innerWidth, list: T.box('#ct-scroll'), map: T.box('#tm-wrap'),
              find: T.box('#find-q'), over: s.scrollWidth - s.clientWidth, insp: T.box('#insp'), show: T.box('#insp-show'),
              cols: [...document.querySelectorAll('#ct-head .th')].map(e=>e.dataset.col),
              cut: [...document.querySelectorAll('#ct-head .lbl, .pane-hd h2, .topbar button, .tm-seg .seg-btn')].filter(e=>T.seen(e)&&e.textContent.trim()&&e.scrollWidth>e.clientWidth+1&&e.clientWidth>0).map(e=>T.name(e)+': '+e.textContent.trim()),
              cells: [...document.querySelectorAll('#ct-scroll .td:not(.td-name)')].filter(e=>T.seen(e)&&e.textContent.trim()&&e.scrollWidth>e.clientWidth).map(e=>e.textContent.trim()),
              small: T.small() }})()""")
            check(f"{at} page does not scroll sideways", m["page"] <= 0, f"{m['page']} px too wide")
            check(f"{at} list is high enough", m["list"]["h"] >= 140, f"{m['list']['h']} px")
            check(f"{at} map is high enough", m["map"]["h"] >= 140, f"{m['map']['h']} px")
            check(f"{at} no column behind a scrollbar", m["over"] <= 1, f"{m['over']} px hidden, {' '.join(m['cols'])}")
            check(f"{at} search box is usable", m["find"]["w"] >= 90, f"{m['find']['w']} px")
            check(f"{at} no heading cut short", not m["cut"], "; ".join(m["cut"][:5]))
            check(f"{at} no number or date cut short", not m["cells"], "; ".join(m["cells"][:5]))
            check(f"{at} targets are 24 px", not m["small"], "; ".join(m["small"][:6]))
            check(f"{at} aligned column edges", page.js("""(()=>{
              const head=[...document.querySelectorAll('#ct-head .th')], row=document.querySelector('#ct-scroll .dt-row');
              if(!row||!head.length)return false;
              return head.every((e,i)=>{const a=e.getBoundingClientRect(),b=row.children[i].getBoundingClientRect();
                 return Math.abs(a.x-b.x)<=1&&Math.abs(a.right-b.right)<=1});
            })()"""))
            if w >= 1024:
                check(f"{at} date column is there", "mtime" in m["cols"], " ".join(m["cols"]))
            if m["insp"]["h"] == 0:
                page.js("document.getElementById('insp-show').click()")
                page.settle()
                d = page.js("({i:T.box('#insp'),b:T.box('#insp-scroll'),m:T.box('#tm-wrap'),f:document.activeElement.id})")
                check(f"{at} Details shows the inspector", m["show"]["w"] > 0 and d["b"]["h"] >= 80 and d["m"]["h"] == 0
                      and d["f"] == "insp-hide", str(d))
                page.js("document.getElementById('insp-hide').click()")
                page.settle()
                check(f"{at} and back to the map", page.js("T.box('#tm-wrap').h") >= 140)
            shot(at)

        page.size(320,640)
        page.js("const label=document.querySelector('#ct-scroll .td-name .lbl');label.dataset.original=label.textContent;label.textContent='W'.repeat(8000)")
        check("synthetic 8000-character name stays within grid", page.js("document.documentElement.scrollWidth<=innerWidth && "
              "document.querySelector('#ct-scroll').scrollWidth<=document.querySelector('#ct-scroll').clientWidth+1"))
        page.js("label.textContent=label.dataset.original")
        # The age strip: entries for keyboard and pointer, colours in high contrast.
        page.size(1440, 900)
        ages = page.js("[...document.querySelectorAll('.cs-item')].map(e=>e.getAttribute('aria-label'))")
        check("age strip has an entry per age", len(ages) == 5, str(ages))
        page.call("Emulation.setEmulatedMedia", features=[{"name": "forced-colors", "value": "active"}])
        page.settle()
        shown = page.js("[...document.querySelectorAll('.cs-seg')].map(e=>getComputedStyle(e).backgroundColor)")
        check("age strip keeps its colours in high contrast", len(set(shown)) >= 4, str(shown))
        page.call("Emulation.setEmulatedMedia", features=[])
        page.js("document.querySelector('.cs-item').focus()")
        page.key(" ", 32)

        page.settle()
        check("age strip opens the Ages view", page.js("!!document.querySelector('[role=tab][aria-selected=true][data-dock=ages],#tab-ages[aria-selected=true]')"),
              str(page.js("[...document.querySelectorAll('[role=tab][aria-selected=true]')].map(e=>e.id+' '+e.textContent)")))

        def same_ages():
            return page.js("""(()=>{
              const rows=[...document.querySelectorAll('#age-body tr')].reverse()
                .map(r=>r.cells[0].textContent+' '+r.cells[1].textContent);
              const keys=[...document.querySelectorAll('.cs-item')].map(e=>e.textContent);
              return rows.length===5 && keys.length===5 && rows.every((r,i)=>r===keys[i]);
            })()""")
        check("summary and Ages match, oldest first", same_ages())
        page.js("const cut=document.querySelector('#age-b1');cut.value=15;cut.dispatchEvent(new Event('change'))")
        page.settle()
        check("editing cut points updates both views", same_ages() and page.js("document.querySelector('#cs-key').innerText.includes('15')"))
        page.js("document.querySelector('#age-reset').click()")
        page.settle()
        check("age reset updates both views", same_ages() and page.js("document.querySelector('#cs-key').innerText.includes('30')"))
        # Every way to draw the map, by its button, and moving in it by keyboard.
        for mode in ("rings", "flat", "iso", "cushion", "pie"):
            page.js(f"document.getElementById('tm-mode-{mode}').click()")
            page.settle()
            inked = page.js("(()=>{const c=document.getElementById('treemap'),d=c.getContext('2d').getImageData(0,0,c.width,c.height).data;"
                            "const s=new Set();for(let i=0;i<d.length;i+=64)s.add(d[i]+','+d[i+1]+','+d[i+2]+','+d[i+3]);return s.size})()")
            check(f"map draws as {mode}", inked >= 4 and page.js(f"document.getElementById('tm-mode-{mode}').getAttribute('aria-pressed')") == "true",
                  f"{inked} colours")
        page.js("document.getElementById('tm-mode-rings').click();document.getElementById('tm-wrap').focus()")
        before = page.js("document.getElementById('tm-desc').textContent")
        page.key("ArrowRight", 39)
        check("map tells where the keyboard is", page.js("document.getElementById('tm-desc').textContent") != before)
        check("focus is visible", page.js("(()=>{const c=getComputedStyle(document.getElementById('tm-wrap')),k=getComputedStyle(document.getElementById('treemap'));"
                                          "return [c,k].some(s=>s.outlineStyle!=='none'&&parseFloat(s.outlineWidth)>=2)||document.activeElement.id==='tm-wrap'&&c.boxShadow!=='none'})()"))
        page.js("document.getElementById('tree-grid').focus()")
        page.key("o", 79)
        first = page.js("(document.querySelector('.trow[aria-selected=true]')||{}).textContent||''")
        page.key("l", 76)
        both = page.js("(document.querySelector('.trow[aria-selected=true]')||{}).textContent||''")
        check("typing jumps to a folder in the tree", first.strip().startswith("o") and both.strip().startswith("ol"), f"{first} / {both}")
        page.js("document.activeElement.blur()")
        page.key("/", 191)
        check("/ goes to the search box", page.js("document.activeElement.id") == "find-q")
        page.js("document.getElementById('ct-grid').focus()")
        page.key("ArrowDown", 40)
        for event in ("rawKeyDown", "keyUp"):
            page.call("Input.dispatchKeyEvent", type=event, key="F10", code="F10", windowsVirtualKeyCode=121, modifiers=8)
        page.settle()
        check("Shift+F10 focuses a row action", page.js("document.activeElement.getAttribute('role')==='menuitem'"))
        page.key("Escape", 27)
        check("Escape returns to the grid", page.js("document.activeElement.id==='ct-grid'"))
        check("table cells carry their column", page.js("(()=>{const r=document.querySelector('#ct-scroll .dt-row');return [...r.querySelectorAll('[role=gridcell],[role=rowheader]')].every((c,i)=>c.getAttribute('aria-colindex')==String(i+1))})()"))
        # Help is longer than a low window: the keyboard has to reach its end.
        page.size(764, 429)
        page.js("document.getElementById('help-btn').click()")
        page.settle()
        check("Help starts on Close", page.js("document.activeElement.id==='help-close'"))
        page.key("Tab", 9)
        check("Tab reaches Help text", page.js("document.activeElement.matches('#help-modal .modal-body')"))
        page.key("PageDown", 34)
        time.sleep(0.4)
        check("Help scrolls by keyboard", page.js("document.querySelector('#help-modal .modal-body').scrollTop") > 0)
        page.key("Tab", 9)
        check("Help reaches shortcut preference", page.js("document.activeElement.id==='opt-shortcuts'"))
        page.key("Tab", 9)
        check("Help wraps Tab", page.js("document.activeElement.id==='help-close'"))
        page.key("Escape", 27)
        check("Escape closes Help", page.js("document.querySelector('#help-modal').hidden"))

        # Five languages: no gap, no left-over English, one file is one file.
        page.size(1920, 1000)
        page.js("document.getElementById('help-btn').click()")      # the help text is part of the page
        page.settle()
        english = page.js("T.words()")
        plural = re.compile(r"(?<![\d.,\u00a0\u202f])1 (files|folders|items|rows|slices|extensions|errors|bestanden|mappen|rijen|extensies|fouten|"
                            r"schijven|Dateien|Zeilen|Einträge|Erweiterungen|Segmente|fichiers|dossiers|éléments|lignes|secteurs|erreurs|"
                            r"archivos|carpetas|elementos|filas|porciones|extensiones|errores)\b")
        # "Engine" is the word in Dutch and German too, and Walk is the engine's name.
        same_on_purpose = {"Engine Walk", "Home / End", *a.same}
        for lang in ("en", "nl", "de", "fr", "es"):
            page.js(f"(()=>{{const s=document.getElementById('lang-select');s.value='{lang}';s.dispatchEvent(new Event('change',{{bubbles:true}}))}})()")
            page.settle()
            words = page.js("T.words()")
            holes = [s for s in words.values() if re.search(r"\{\d", s)]
            check(f"{lang} no unfilled placeholder", not holes, "; ".join(holes[:3]))
            wrong = sorted({s for s in words.values() if plural.search(s)})
            check(f"{lang} one of something is singular", not wrong, "; ".join(wrong[:4]))
            cut = page.js("[...document.querySelectorAll('#ct-head .lbl, .pane-hd h2, .topbar button, .tab, .seg-btn')].filter(e=>T.seen(e)&&e.textContent.trim()&&e.scrollWidth>e.clientWidth+1&&e.clientWidth>0).map(e=>e.textContent.trim())")
            check(f"{lang} no label cut short", not cut, "; ".join(cut[:6]))
            if lang != "en":
                left = sorted({s for k, s in words.items() if english.get(k) == s and len(re.findall(r"[A-Za-z]{3,}", s)) >= 2
                               and str(folder) not in s and "picture" not in s and s not in same_on_purpose
                               and not any(n in s for n in ("Volundex", "one file", "older still", "Holiday", "single.txt", "many"))})
                check(f"{lang} nothing left in English", not left, "; ".join(left[:12]))
        page.js("document.getElementById('help-close').click()")
        page.js("const langBox=document.querySelector('#lang-select');langBox.value='en';langBox.dispatchEvent(new Event('change'))")
        page.size(1440, 900)
        page.js(f"(()=>{{const n=document.querySelector('#scan-path');n.value={json.dumps(str(folder / 'one file'))};"
                "n.dispatchEvent(new Event('input',{bubbles:true}));n.closest('form').requestSubmit()})()")
        for _ in range(80):
            if page.js("document.querySelectorAll('#scan-tabs .scan-tab').length===2 && document.querySelectorAll('#ct-scroll .dt-row').length===1"):
                break
            time.sleep(.1)
        tab_ids = "[...document.querySelectorAll('#scan-tabs .scan-tab')].map(t=>[t.dataset.scanId,t.getAttribute('aria-selected')])"
        saved = page.js(tab_ids)
        check("second scan opens another tab", len(saved) == 2)
        page.call('Page.reload', ignoreCache=True)
        time.sleep(.4)
        for _ in range(80):
            if page.js("document.readyState==='complete' && document.querySelectorAll('#ct-scroll .dt-row').length===1"):
                break
            time.sleep(.1)
        check("reload restores open tabs and active scan", len(saved)==2 and page.js(tab_ids)==saved)
        check("no path saved with tab ids", page.js("!sessionStorage.getItem('volundex.openTabs').includes('one file')"))
        check("the map names the scanned folder, not its whole path", page.js("document.querySelector('.cseg.last').textContent") == "one file")
        page.js("document.querySelector('#recent-btn').click()")
        check("recent scan singular", page.js("!document.querySelector('#recent-list').textContent.includes(' 1 files')"))
        page.key("Escape",27)
        page.js(HELPERS)   # the reload above took them away
        # WCAG 1.4.12: wider text must not cut a word off or hide a control.
        page.js("(()=>{const s=document.createElement('style');s.id='wide-text';s.textContent="
                "'*{line-height:1.5!important;letter-spacing:.12em!important;word-spacing:.16em!important}p{margin-bottom:2em!important}';"
                "document.head.append(s)})()")
        for w, h in ((1440, 900), (1024, 700), (320, 640)):
            page.size(w, h)
            check(f"{w}x{h} wider text spacing cuts nothing off", not (cut := page.js("T.cut()")), "; ".join(cut[:8]))
        page.js("document.getElementById('wide-text').remove()")
        # WCAG 2.4.11: whatever has the keyboard focus can be seen, on every stop of Tab.
        for w, h in ((1440, 900), (640, 400), (320, 640)):
            page.size(w, h)
            page.js("scrollTo(0,0);document.querySelector('.skip-link').focus()")
            stops, hidden = 0, []
            for _ in range(150):
                page.call("Input.dispatchKeyEvent", type="rawKeyDown", key="Tab", code="Tab", windowsVirtualKeyCode=9)
                page.call("Input.dispatchKeyEvent", type="keyUp", key="Tab", code="Tab", windowsVirtualKeyCode=9)
                at = page.js("T.focus()")
                if at is None:
                    break
                stops += 1
                if at:
                    hidden.append(at)
            check(f"{w}x{h} the focus is never hidden ({stops} stops)", stops > 20 and not hidden, "; ".join(hidden[:8]))
        page.size(1440, 900)
        # Last, because the message stays on the page.
        page.js("(()=>{const p=document.getElementById('scan-path');p.value='Q:\\\\no such folder';p.dispatchEvent(new Event('input',{bubbles:true}));p.closest('form').requestSubmit()})()")
        time.sleep(0.6)
        check("a wrong path is explained at the field", page.js("(()=>{const p=document.getElementById('scan-path'),m=document.getElementById(p.getAttribute('aria-describedby')||'-');"
                                                                "return p.getAttribute('aria-invalid')==='true'&&!!m&&m.textContent.trim().length>8})()"))
        page.size(320, 640)
        check("narrow notices stay in the document flow", page.js("getComputedStyle(document.getElementById('toasts')).position==='static'"))
        for lang, word in (("en", "not found"), ("nl", "niet gevonden"), ("de", "nicht gefunden"),
                           ("fr", "introuvable"), ("es", "No se encontró")):
            page.js("(()=>{const s=document.querySelector('#lang-select');s.value='"+lang+"';s.dispatchEvent(new Event('change',{bubbles:true}))})()")
            page.settle()
            check(lang + " one localized path error fits", page.js(
                "(()=>{const m=document.getElementById('scan-path-err');return !m.hidden && m.textContent.includes(" + json.dumps(word) + ")"
                " && document.getElementById('banner').hidden && !document.querySelector('.toast.bad')"
                " && m.scrollWidth<=m.clientWidth && document.documentElement.scrollWidth<=innerWidth})()"))
        def locale(code):
            page.js("(()=>{const s=document.querySelector('#lang-select');s.value='" + code +
                    "';s.dispatchEvent(new Event('change',{bubbles:true}))})()")
            page.settle()

        page.size(320, 640)
        for lang in ("en", "nl", "de", "fr", "es"):
            locale(lang)
            page.js("document.getElementById('help-btn').click()")
            page.settle()
            widths = page.js("(()=>{const b=document.querySelector('#help-modal .modal-body');"
                             "return [b.clientWidth,b.scrollWidth]})()")
            check(lang + " Help fits 320x640", 0 < widths[0] == widths[1], str(widths))
            page.key("Escape", 27)

        page.size(1440, 900)
        locale("en")
        check("dock names its active scroll area", page.js(
            "(()=>{const b=document.getElementById('dock-body'),t=document.querySelector('#dock [aria-selected=true]');"
            "return !!t && b.getAttribute('role')==='group' && b.getAttribute('aria-labelledby')===t.id})()"))

        if os.name == "nt":
            # Use a private, empty test folder. Deny only FILE_LIST_DIRECTORY.
            # Do not depend on the language or protection of system folders.
            parent = base / "access"
            locked = parent / "blocked"
            locked.mkdir(parents=True)
            (parent / "readable.txt").write_text("ok")
            acl = ["icacls", str(locked)]
            def submit(path, ready):
                page.js("(()=>{const p=document.querySelector('#scan-path');p.value=" + json.dumps(str(path)) +
                        ";p.dispatchEvent(new Event('input',{bubbles:true}));p.closest('form').requestSubmit()})()")
                for _ in range(100):
                    if page.js(ready):
                        break
                    time.sleep(0.1)
                page.settle()

            subprocess.run(acl + ["/deny", "*S-1-1-0:(RD)"], check=True, stdout=subprocess.DEVNULL)
            try:
                submit(parent, "[...document.querySelectorAll('#ct-scroll .dt-row')].some(r=>r.innerText.includes('blocked'))")
                for kind in (".trow", ".dt-row"):
                    badge = page.js("(()=>{const r=[...document.querySelectorAll('" + kind +
                        "')].find(r=>r.innerText.includes('blocked')),b=r?.querySelector('.err-mark');"
                        "return b && [r.classList.contains('has-err'),b.textContent,b.getBoundingClientRect().width,"
                        "b.title===b.getAttribute('aria-label') && r.title.includes(b.title) && !!b.title]})()")
                    check(kind + " marks an unreadable child", bool(badge and badge[0] and badge[1] == "!" and
                          badge[2] >= 15 and badge[3]), str(badge))
                page.js("[...document.querySelectorAll('#ct-scroll .dt-row')].find(r=>r.innerText.includes('blocked'))"
                        "?.dispatchEvent(new MouseEvent('dblclick',{bubbles:true}))")
                page.settle()
                state = page.js("document.getElementById('ct-empty').innerText")
                check("unreadable child differs from empty", "Could not read this folder" in state and
                      "This folder is empty" not in state, state[:70])
                locale("nl")
                submit(locked, "!document.getElementById('banner').hidden && "
                       "(/access denied|Geen toegang/i).test(document.getElementById('banner').innerText)")
                for lang, word in (("nl", "Geen toegang"), ("de", "Zugriff auf diesen Ordner verweigert"),
                                   ("fr", "Accès refusé"), ("es", "Acceso denegado")):
                    locale(lang)
                    text = page.js("['banner','ct-empty'].map(id=>document.getElementById(id).innerText)")
                    check(lang + " protected root stays localized", all(word in t for t in text), str([t[:54] for t in text]))
            finally:
                subprocess.run(acl + ["/remove:d", "*S-1-1-0"], check=True, stdout=subprocess.DEVNULL)

        # Admin mode and the delete dialogs. Nothing is deleted here: the only delete that is sent to the program
        # is one it has to refuse, because the folder changed. Everything it is sent stays in D.sent.
        page.size(1440, 900)
        locale("en")
        goner = base / "deletable"
        (goner / "old stuff" / "inside").mkdir(parents=True)
        for name in ("a.log", "b.log", "inside/c.log"):
            (goner / "old stuff" / name).write_text("test")
        os.chmod(goner / "old stuff" / "b.log", 0o444)
        (goner / "keep.txt").write_text("test")
        shown = "[...document.querySelectorAll('.dt-row')].some(r=>r.innerText.includes('old stuff'))"

        def until(code, seconds=10):
            for _ in range(int(seconds * 20)):
                if page.js(code):
                    page.settle()
                    return True
                time.sleep(0.05)
            return False
        ended = "fetch('/api/v1/scans').then(r=>r.json()).then(r=>r.scans.filter(s=>s.state==='done').length)"
        def scan_goner():
            before = page.js(ended)
            page.js(f"(()=>{{const p=document.querySelector('#scan-path');p.value={json.dumps(str(goner))};"
                    "p.dispatchEvent(new Event('input',{bubbles:true}));p.closest('form').requestSubmit()})()")
            until(f"{ended}.then(n=>n>{before})")
            until("!document.querySelector('#insp-delete').hidden || document.querySelector('.dt-row')")
            until(shown)
            time.sleep(0.3)
        def act(what):
            page.js(f"document.querySelector('{what}').click()")
            page.settle()
        def says(what="#del-dialog"):
            return page.js(f"document.querySelector('{what}').innerText")
        def typed(what, value):
            page.js(f"(()=>{{const i=document.querySelector('{what}');i.value={json.dumps(value)};"
                    "i.dispatchEvent(new Event('input',{bubbles:true}));i.dispatchEvent(new Event('change',{bubbles:true}))})()")
        is_open, at = "document.querySelector('#del-dialog').open", "document.activeElement.id"
        plan_there = "!!document.querySelector('#del-go')"
        def open_row():
            """Delete… by keyboard, from the row of the folder in the list."""
            page.js("[...document.querySelectorAll('.dt-row')].find(r=>r.innerText.includes('old stuff')).dispatchEvent("
                    "new MouseEvent('contextmenu',{bubbles:true,cancelable:true,clientX:600,clientY:400}))")
            page.settle()
            item = page.js("(()=>{const b=[...document.querySelectorAll('.ctx-item')].pop();return [b.innerText,b.getAttribute('aria-disabled'),b.title]})()")
            page.js("[...document.querySelectorAll('.ctx-item')].pop().click()")
            page.settle()
            return item
        def include():
            """One file in the folder is read-only, and the Recycle Bin takes a folder whole or not at all."""
            box = "document.querySelector('#del-body input[type=checkbox]')"
            until(f"!!{box}")
            before = says(), page.js("!!document.querySelector('#del-go')"), page.js(at)
            page.js(f"{box}.focus();{box}.click()")
            until(plan_there)
            return before

        can = page.js("fetch('/api/v1/meta').then(r=>r.json()).then(m=>m.admin)")
        check("admin mode control is present and named", page.js("T.seen(document.querySelector('#admin-btn')) && "
              "document.querySelector('#admin-btn').getAttribute('aria-label') === 'Admin mode'"), str(can))
        if not can["available"]:
            act("#admin-btn")
            why = says()
            shot("delete-explain")
            act("#del-no")
        page.call("Page.addScriptToEvaluateOnNewDocument", source=STAND_IN.replace("PLAN_HERE", json.dumps(PLAN))
                  .replace("ALL_HERE", "false" if can["available"] else "true"))
        load()
        scan_goner()
        needed = open_row()                       # Admin mode is off: the answer is the way to turn it on
        asks = page.js(is_open) and "Turn on admin mode?" in says()
        shot("delete-enable")
        if can["available"]:
            act("#del-on")
            until("!!document.querySelector('#del-body input[type=checkbox]')")
            why = says("#admin-count")
        check("admin mode turns on, or explains why it cannot", re.search(r"^\d+:\d\d$|as administrator", why.strip()) is not None, why[:80])
        check("delete actions need admin mode", asks and needed[1] == "true" and len(needed[2]) > 10, str(needed))
        if not can["available"]:
            act("#del-on")
        text, offered, focus = include()
        kept = page.js("document.activeElement.type || document.activeElement.id")
        check("a read-only file has to be included first", "1 item is read-only" in text and not offered and kept == "checkbox", f"{kept}: {text[:300]}")
        check("delete opens a question, with the focus on Cancel", page.js(is_open) and focus == "del-no" and page.js("D.sent.length") == 0)
        text = says()
        shot("delete-recycle")
        check("the question names counts, size and account", all(re.search(w, text) for w in
              (r"5 items", r"3 files", r"2 folders", r"old stuff", *((r"\d (B|bytes)\b", r"\\") if can["available"] else (r"1\.17 KiB", r"DESK\\tester")))) and "Recycle Bin is emptied" in text, text[:300])
        check("Recycle Bin is the default action", page.js("document.querySelector('#del-go').textContent") == "Move to the Recycle Bin"
              and "Include the 1 read-only item" in text, text[:400])
        seen = set()
        for _ in range(12):
            page.key("Tab", 9)
            seen.add(page.js("document.querySelector('#del-dialog').contains(document.activeElement) ? document.activeElement.id : 'out'"))
        check("Tab stays inside the delete dialog", "out" not in seen and {"del-no", "del-go", "del-close"} <= seen, str(seen))
        page.key("Escape", 27)
        check("Escape closes the delete dialog", not page.js(is_open) and page.js("D.sent.length") == 0)
        check("cancel returns to the list", page.js("document.activeElement.id==='ct-grid'"), page.js(at))
        for key, code in (("Delete", 46), ("Backspace", 8), ("Enter", 13)):
            page.js("document.getElementById('ct-grid').focus()")
            page.key(key, code)
        check("no single key deletes", not page.js(is_open) and page.js("D.sent.length") == 0)
        scan_goner()                              # Backspace may have left the folder
        open_row()
        include()
        red = "getComputedStyle(document.querySelector('#del-go')).backgroundColor"
        calm = page.js(red)
        act("#del-forever")
        until("!!document.querySelector('#del-word')")
        check("permanent delete is a separate red step", page.js("document.querySelector('#del-go').textContent") == "Delete permanently"
              and page.js("document.querySelector('#del-dialog').dataset.mode") == "permanent" and "no undo" in says())
        off = "document.querySelector('#del-go').disabled"
        states = [page.js(off)]
        for word in ("delete", "DELET", "DELETE"):
            typed("#del-word", word)
            states.append(page.js(off))
        check("permanent delete needs DELETE typed", states == [True, True, True, False] and page.js("D.sent.length") == 0, str(states))
        page.settle()
        shot("delete-permanent")
        loud = page.js(red)
        page.call("Emulation.setEmulatedMedia", features=[{"name": "forced-colors", "value": "active"}])
        page.settle()
        edge = page.js("['#del-go','#del-no'].map(q=>{const c=getComputedStyle(document.querySelector(q));return c.borderStyle+c.borderWidth})")
        page.call("Emulation.setEmulatedMedia", features=[])
        check("the red action differs, also in forced colours", calm != loud and edge[0] != edge[1], f"{calm} {loud} {edge}")
        page.size(320, 640)
        shot("delete-320")
        check("the delete dialog fits 320x640", page.js("(()=>{const d=document.querySelector('#del-dialog'),b=document.querySelector('#del-body'),r=d.getBoundingClientRect(),"
              "g=document.querySelector('#del-go').getBoundingClientRect();return document.documentElement.scrollWidth<=innerWidth && b.scrollWidth<=b.clientWidth && "
              "r.left>=0 && r.right<=innerWidth && r.top>=0 && r.bottom<=innerHeight && g.bottom<=innerHeight && !T.small().length && !T.cut().length})()"),
              str(page.js("[T.small(),T.cut()]")))
        for lang in ("en", "nl", "de", "fr", "es"):
            locale(lang)
            words = says()
            check(f"{lang} delete dialog is whole", not re.search(r"\{\d", words) and (lang == "en") == ("Type DELETE to confirm" in words)
                  and page.js("document.querySelector('#del-word').value") == "DELETE", words[:200])
        locale("en")
        page.size(1440, 900)
        # A new file after the preview: the program has to say no, and everything has to stay.
        act("#del-no")
        scan_goner()
        open_row()
        include()
        got = fields(page.js("D.plan"))
        check("the preview has the fields the page reads", fields(PLAN) <= got, str(fields(PLAN) - got))
        page.js("D.real = true")
        if not can["available"]:
            page.js("D.refuse = D.no(409,'changed-since-preview',{path:'',added:1,removed:0,changed:0,sample:['new.log']})")
        (goner / "old stuff" / "new.log").write_text("test")
        act("#del-go")
        until("!!document.querySelector('.del-alert')")
        text = says()
        shot("delete-changed")
        check("a changed folder is refused, not deleted", "changed" in text and page.js("D.sent.length") == 1 and
              len([f for f in goner.rglob("*") if f.is_file()]) == 5 and page.js("!document.querySelector('#del-go')"), text[:300])
        page.js("D.real = false; D.blocker = D.no(409,'folder-not-fully-scanned')")
        act("#del-no")
        open_row()
        until("!!document.querySelector('.del-alert')")
        text = says()
        check("a blocked item names its reason", "not fully scanned" in text and page.js("!document.querySelector('#del-go') && !!document.querySelector('#del-rescan')"), text[:200])
        act("#del-no")
        page.js("D.blocker = null")
        scan_goner()
        # How an end is shown. The answer is made up here, so nothing is gone.
        page.js("D.result = {state:'partial',result:{mode:'recycle',done:{items:3,files:3,dirs:0,bytes:1200,alloc:4096},freed:0,failed:2,"
                "failures:[{path:'C:\\\\x\\\\open.log',code:'file-in-use',error:'x'},{path:'C:\\\\x',code:'dir-not-empty',error:'x'}],skipped:0,account:'DESK\\\\tester',sameAccount:true}}")
        open_row()
        include()
        act("#del-go")
        until("!!document.querySelector('.del-list')")
        text = says()
        shot("delete-result")
        check("the result is announced", page.js("(()=>{const l=document.querySelector('#del-live');return l.getAttribute('aria-live')==='polite'&&l.textContent.includes('Not deleted: 2 of 5')})()")
              and page.js(at) == "del-title" and "in use by another program" in text, text[:300])
        act("#del-no")
        check("a recycled item is not shown as space that is free", "No space is freed until" in text and "Open Recycle Bin" in text)
        act("#admin-off")
        needed = open_row()
        act("#del-no")
        check("admin mode can be turned off", page.js("T.seen(document.querySelector('#admin-btn')) && document.querySelector('#admin-chip').hidden") and needed[1] == "true")
        os.chmod(goner / "old stuff" / "b.log", 0o666)

        # Standalone output has its own mark and print layout. Exercise both in the browser.
        reports = base / "reports"
        reports.mkdir()
        (reports / ("Report-" + "d"*112 + ".log")).write_bytes(b"report")
        report = base / "scan.html"
        subprocess.run([str(exe), "scan", str(reports), "--engine", "walk", "--no-history",
                        "--quiet", "--html", str(report)], check=True, env=env, timeout=30)
        page.call("Page.navigate", url=report.as_uri())
        page.size(1440, 900)
        check("report uses the Volundex mark", len(shapes)==3 and page.js("[...document.querySelectorAll('.mark path')].map(p=>p.getAttribute('d'))")==shapes)
        check("report has no style attributes", page.js("document.querySelectorAll('[style]').length===0"))
        page.js("document.querySelector('[data-chart=bar]').click()")
        check("bar chart is visible", page.js("!document.getElementById('chart-bar').hidden && document.getElementById('chart-tm').hidden"))
        page.js("document.querySelector('[data-chart=tm]').click()")
        page.call("Emulation.setEmulatedMedia", media="print")
        page.size(720, 1000)
        check("print wraps long names", page.js("document.documentElement.scrollWidth<=innerWidth && !document.querySelector('.chartswitch').offsetWidth && document.getElementById('tbl').offsetWidth<=innerWidth && [...document.querySelectorAll('td.n,th.n')].every(e=>getComputedStyle(e).whiteSpace==='nowrap')"))
        check("no script errors", not page.errors, "; ".join(page.errors[:3]))
    finally:
        if page:
            try:
                page.call("Browser.close")
            except (RuntimeError, OSError):
                pass
        for p in (view, server):
            if p and p.poll() is None:
                p.terminate()
                try:
                    p.wait(10)
                except subprocess.TimeoutExpired:
                    p.kill()
        for _ in range(20):
            shutil.rmtree(base, ignore_errors=True)
            if not base.exists():
                break
            time.sleep(0.2)
    if os.name == "nt" and len(results) < MIN_CHECKS:      # a part that did not run is not a pass
        check(f"at least {MIN_CHECKS} checks ran", False, str(len(results)))
    bad = results.count(False)
    print(f"check_ui: {len(results) - bad} passed, {bad} failed")
    return 1 if bad else 0


def main() -> int:
    # Labels hold signs such as "≥", which the default Windows code page cannot print.
    sys.stdout.reconfigure(encoding="utf-8")
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--exe", help="the program to test (default build-cli)")
    ap.add_argument("--browser", help="the browser to use (default: Edge, else Chrome)")
    ap.add_argument("--shots", help="also save a picture per window size here")
    ap.add_argument("--same", action="append", default=[], help="a text that is the same in every language on purpose")
    ap.add_argument("-v", "--verbose", action="store_true", help="also print what holds")
    return run(ap.parse_args())


if __name__ == "__main__":
    sys.exit(main())
