#!/usr/bin/env python3
"""Draws the README pictures: the banner and the speed chart, each for light and dark, and the picture for shared links.

Change a number or a word here and run it again, so the pictures never drift from the facts:

    python brand/make_media.py

The times are the middle runs from docs/BENCHMARK-TREESIZE.md (all of C:, as administrator, 21 December 2026).
"""
import math
import re
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
OUT = ROOT / "docs" / "media"
SPEED = [("Volundex", 2.77), ("WizTree", 4.72), ("WinDirStat", 5.81), ("TreeSize", 44.35)]
TAGLINE = "See what fills your disk."
SUBLINE = "Fast, free and open source. For your PC and for a whole company."
FONT = "'Segoe UI Variable Display','Segoe UI',system-ui,-apple-system,'Helvetica Neue',Arial,sans-serif"
THEMES = {
    "light": dict(bg="#ECE9F2", card="#FFFFFF", line="#D8D2E2", text="#1B1426", muted="#4C435D", heavy="#BA1F5A", quiet="#8A8199",
                  chart=["#BA1F5A", "#0179A3", "#EE5D2B", "#009085", "#C5820F", "#911E8C", "#0A9B2B", "#7F57DE"]),
    "dark": dict(bg="#120F1A", card="#1C1826", line="#393049", text="#ECE8F3", muted="#BDB4CD", heavy="#FF7BA0", quiet="#83779B",
                 chart=["#E64F7E", "#0E95C8", "#E4531F", "#0DB1A6", "#8F5D04", "#C655BF", "#039B2C", "#825CDE"]),
}
# Share of the circle, and how each slice splits one folder deeper.
RINGS = [(35, (.42, .33, .25)), (24, (.5, .3, .2)), (17, (.6, .4)), (11, (.55, .45)), (6, (1,)), (4, (1,)), (3, (1,))]


def arc(cx, cy, r0, r1, a0, a1):
    pad = 1.6 / r1
    a0, a1 = a0 + pad, a1 - pad
    big = int(a1 - a0 > math.pi)
    p = lambda r, a: f"{cx + r * math.sin(a):.1f} {cy - r * math.cos(a):.1f}"
    return f"M{p(r0, a0)}L{p(r1, a0)}A{r1} {r1} 0 {big} 1 {p(r1, a1)}L{p(r0, a1)}A{r0} {r0} 0 {big} 0 {p(r0, a0)}Z"


def ring_chart(t, cx, cy):
    out, start = [], 0.0
    for i, (share, parts) in enumerate(RINGS):
        end = start + share / 100 * 2 * math.pi
        out.append(f'<path fill="{t["chart"][i]}" d="{arc(cx, cy, 62, 104, start, end)}"/>')
        a = start
        for k, part in enumerate(parts):
            b = a + (end - start) * part
            out.append(f'<path fill="{t["chart"][i]}" opacity=".72" d="{arc(cx, cy, 108, 146, a, b)}"/>')
            n = max(1, round((b - a) / .17))
            for j in range(n):
                if (i + k + j) % 4 != 3:
                    out.append(f'<path fill="{t["chart"][i]}" opacity=".42" d="{arc(cx, cy, 150, 180, a + (b - a) * j / n, a + (b - a) * (j + 1) / n)}"/>')
            a = b
        start = end
    return "".join(out)


def banner(name, t):
    logo = re.search(r"<svg[^>]*>(.*)</svg>", (ROOT / f"brand/logo-{name}.svg").read_text(encoding="utf-8"), re.S).group(1)
    return (f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 1280 400" role="img" aria-label="Volundex. {TAGLINE}">'
            f'<rect width="1280" height="400" rx="24" fill="{t["bg"]}"/>'
            f'<g transform="translate(76 92) scale(1.72)">{logo}</g>'
            f'<text x="88" y="268" font-family="{FONT}" font-size="40" font-weight="600" fill="{t["text"]}">{TAGLINE}</text>'
            f'<text x="88" y="312" font-family="{FONT}" font-size="22" fill="{t["muted"]}">{SUBLINE}</text>'
            f'{ring_chart(t, 1040, 200)}</svg>\n')


def speed(name, t):
    x0, full, top, step, h = 176, 860, 128, 52, 22
    scale = full / max(v for _, v in SPEED)
    rows = []
    for i, (who, sec) in enumerate(SPEED):
        y, w, own = top + i * step, sec * scale, i == 0
        rows.append(f'<text x="{x0 - 16}" y="{y + 17}" text-anchor="end" font-size="19" font-weight="{700 if own else 400}" fill="{t["text"]}">{who}</text>'
                    f'<path fill="{t["heavy"] if own else t["quiet"]}" d="M{x0} {y}h{w - 4:.1f}a4 4 0 0 1 4 4v{h - 8}a4 4 0 0 1 -4 4h-{w - 4:.1f}z"/>'
                    f'<text x="{x0 + w + 12:.1f}" y="{y + 17}" font-size="19" font-weight="{700 if own else 400}" fill="{t["text"]}">{sec:.1f} s</text>')
    alt = ", ".join(f"{w} {s:.1f} seconds" for w, s in SPEED)
    bottom = top + len(SPEED) * step - 18
    return (f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 1160 {bottom + 62}" role="img" aria-label="Time to scan a full C: drive as administrator: {alt}" font-family="{FONT}">'
            f'<rect x=".5" y=".5" width="1159" height="{bottom + 61}" rx="16" fill="{t["card"]}" stroke="{t["line"]}"/>'
            f'<text x="40" y="52" font-size="26" font-weight="600" fill="{t["text"]}">Time to scan a full C: drive</text>'
            f'<text x="40" y="84" font-size="17" fill="{t["muted"]}">2.9 million file names, 1.3 TiB, as administrator. Shorter is better.</text>'
            f'<path d="M{x0} {top - 12}V{bottom}" stroke="{t["line"]}"/>{"".join(rows)}'
            f'<text x="40" y="{bottom + 36}" font-size="15" fill="{t["muted"]}">Middle of three runs on one PC (Ryzen 9 9950X3D, Samsung 990 PRO), 21 December 2026.</text></svg>\n')



def social(t):
    """1280 x 640, for Settings > Social preview on GitHub and for the website. GitHub wants a PNG of it."""
    inner = re.search(r"<rect[^>]*/>(.*)</svg>", banner("dark", t), re.S).group(1)
    return (f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 1280 640"><rect width="1280" height="640" fill="{t["bg"]}"/>'
            f'<g transform="translate(0 92)">{inner}</g>'
            f'<text x="88" y="540" font-family="{FONT}" font-size="26" font-weight="600" fill="{t["heavy"]}">A full C: drive in {SPEED[0][1]:.1f} seconds</text>'
            f'<text x="88" y="574" font-family="{FONT}" font-size="18" fill="{t["muted"]}">Measured on one fast PC, as administrator</text></svg>\n')


if __name__ == "__main__":
    for name, theme in THEMES.items():
        (OUT / f"banner-{name}.svg").write_text(banner(name, theme), encoding="utf-8", newline="\n")
        (OUT / f"speed-{name}.svg").write_text(speed(name, theme), encoding="utf-8", newline="\n")
        print("wrote", f"banner-{name}.svg", f"speed-{name}.svg")
    (OUT / "social-preview.svg").write_text(social(THEMES["dark"]), encoding="utf-8", newline="\n")
