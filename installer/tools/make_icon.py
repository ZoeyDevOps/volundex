"""Draws the logo and every icon from one set of numbers. argv[1] = project folder

writes installer/volundex.ico, installer/volundex-preview.png, web/favicon.ico, web/icon.svg, brand/mark-*.svg,
brand/logo-*.svg and the logo on the page (web/index.html: top bar and start page)"""
import json, math, re, struct, sys, zlib
from pathlib import Path
root = Path(sys.argv[1]) if len(sys.argv) > 1 else Path(__file__).resolve().parents[2]
NAME = json.loads((root / 'brand/brand.json').read_text(encoding='utf-8'))['name']
SAF, PITH = (0xE0, 0x35, 0x70), (0x1E, 0x9C, 0xCB)         # read on white and on black taskbars
# The mark is a V of rings around a core, in a field of 64 x 64. A drawing is (top, half width, parts); a part is
# (colour, outer edge, inner edge or None, round tip outside, round tip inside), edges measured in from the outline.
SIN, COS = math.sin(math.radians(28)), math.cos(math.radians(28))
MARK  = (8.5, 28.0, [(SAF, 0, 7.4, 5, 2.2), (SAF, 11, 15.7, 2.6, 1), (PITH, 18.8, None, 1.2, 0)])
FULL  = (6.0, 30.5, [(SAF, 0, 8.1, 5, 2.2), (SAF, 11.8, 17, 2.6, 1), (PITH, 20.4, None, 1.2, 0)])
SMALL = (5.0, 31.0, [(SAF, 0, 10, 5, 1.5), (PITH, 15, None, 1, 0)])          # up to 24 px: one ring
def wedge(top, out, d, r):
    """half width at the top, height of the tip's centre, and where the round tip meets the straight sides"""
    w = out - d / COS; tip = top + w * COS / SIN
    return w, tip - r / SIN, r * COS, tip - r / SIN + r * SIN
def inside(x, y, top, out, d, r):
    w, cy, _, _ = wedge(top, out, d, r)
    if y < top: return False
    dx, dy = abs(x - 32), y - cy
    return dx * COS + dy * SIN <= r if dx * SIN >= dy * COS else dx * dx + dy * dy <= r * r
def render(n):
    top, out, parts = SMALL if n <= 24 else FULL
    ss = 4 if n > 64 else 8; k = 64 / (n * ss); px = bytearray()
    for y in range(n):
        for x in range(n):
            r = g = b = a = 0
            for j in range(ss):
                for i in range(ss):
                    u, v = (x * ss + i + .5) * k, (y * ss + j + .5) * k
                    for c, o, i2, r1, r2 in parts:
                        if inside(u, v, top, out, o, r1) and not (i2 is not None and inside(u, v, top, out, i2, r2)):
                            r += c[0]; g += c[1]; b += c[2]; a += 1; break
            px += bytes((r // a, g // a, b // a, a * 255 // (ss * ss))) if a else b'\0\0\0\0'
    return bytes(px)
def png(n, px):
    raw = b''.join(b'\0' + px[i * n * 4:(i + 1) * n * 4] for i in range(n))
    ch = lambda t, d: struct.pack('>I', len(d)) + t + d + struct.pack('>I', zlib.crc32(t + d))
    return b'\x89PNG\r\n\x1a\n' + ch(b'IHDR', struct.pack('>IIBBBBB', n, n, 8, 6, 0, 0, 0)) + ch(b'IDAT', zlib.compress(raw, 9)) + ch(b'IEND', b'')
def dib(n, px):
    rows = [b''.join(bytes((px[p + 2], px[p + 1], px[p], px[p + 3])) for p in range(y * n * 4, (y + 1) * n * 4, 4)) for y in range(n - 1, -1, -1)]
    stride = (n + 31) // 32 * 4; mask = bytearray()
    for y in range(n - 1, -1, -1):
        row = bytearray(stride)
        for x in range(n):
            if px[(y * n + x) * 4 + 3] < 128: row[x // 8] |= 0x80 >> (x % 8)
        mask += row
    return struct.pack('<IiiHHIIiiII', 40, n, n * 2, 1, 32, 0, 0, 0, 0, 0, 0) + b''.join(rows) + bytes(mask)
def ico(sizes, img):
    out = struct.pack('<HHH', 0, 1, len(sizes)); off = 6 + 16 * len(sizes); body = b''
    for n in sizes:
        d = png(n, img[n]) if n >= 64 else dib(n, img[n])
        out += struct.pack('<BBBBHHII', n % 256, n % 256, 0, 0, 1, 32, len(d), off + len(body)); body += d
    return out + body
img = {n: render(n) for n in (256, 128, 64, 48, 40, 32, 24, 20, 16)}
(root / 'installer/volundex.ico').write_bytes(ico(list(img), img))
(root / 'web/favicon.ico').write_bytes(ico([48, 32, 24, 16], img))
(root / 'installer/volundex-preview.png').write_bytes(png(256, img[256]))

num = lambda x: ('%.2f' % x).rstrip('0').rstrip('.')
def path(top, out, part):
    _, o, i, r, q = part
    w, _, a, b = wedge(top, out, o, r)
    d = f'M{num(32 - w)} {num(top)}L{num(32 - a)} {num(b)}A{num(r)} {num(r)} 0 0 0 {num(32 + a)} {num(b)}L{num(32 + w)} {num(top)}'
    if i is None: return d + 'Z'
    w, _, a, b = wedge(top, out, i, q)
    return d + f'H{num(32 + w)}L{num(32 + a)} {num(b)}A{num(q)} {num(q)} 0 0 1 {num(32 - a)} {num(b)}L{num(32 - w)} {num(top)}Z'
def drawing(spec, attr): return ''.join(f'<path {attr(p[0])} d="{path(spec[0], spec[1], p)}"/>' for p in spec[2])
hx = lambda c: '#%02X%02X%02X' % c

def word(ink):
    """the name in the letters of the house: stroke 5.2, round letters 27.2 wide, x-height 20.4 to 47.6, ascender from 8"""
    line = f'fill="none" stroke="{ink}" stroke-width="5.2" stroke-linecap="butt"'
    x, out = 1.0, []
    stroke = lambda d: out.append(f'<path d="{d}" {line}/>')
    solid = lambda d: out.append(f'<path d="{d}" fill="{ink}"/>')
    ring = lambda cx: out.append(f'<circle cx="{num(cx)}" cy="34" r="11" {line}/>')
    def v():
        solid(f'M{num(x)} 20.4H{num(x + 5.7)}L{num(x + 12.2)} 39.4L{num(x + 18.7)} 20.4H{num(x + 24.4)}L{num(x + 15)} 47.6H{num(x + 9.4)}Z'); return 24.4
    def o(): ring(x + 13.6); return 27.2
    def l(): stroke(f'M{num(x + 2.6)} 8V47.6'); return 5.2
    def u():
        stroke(f'M{num(x + 2.6)} 20.4V35.8A9.2 9.2 0 0 0 {num(x + 21)} 35.8'); stroke(f'M{num(x + 21)} 20.4V47.6'); return 23.6
    def n():
        stroke(f'M{num(x + 2.6)} 20.4V47.6'); stroke(f'M{num(x + 2.6)} 32.2A9.2 9.2 0 0 1 {num(x + 21)} 32.2V47.6'); return 23.6
    def d(): ring(x + 13.6); stroke(f'M{num(x + 24.6)} 8V47.6'); return 27.2
    def e(): stroke(f'M{num(x + 2.6)} 34H{num(x + 24.6)}A11 11 0 1 0 {num(x + 21.4)} 41.8'); return 27.2
    def xx():
        solid(f'M{num(x)} 20.4H{num(x + 6.4)}L{num(x + 12.2)} 29.3L{num(x + 18)} 20.4H{num(x + 24.4)}L{num(x + 15.4)} 33.9'
              f'L{num(x + 24.6)} 47.6H{num(x + 18.2)}L{num(x + 12.2)} 38.5L{num(x + 6.2)} 47.6H{num(x - .2)}L{num(x + 9)} 33.9Z'); return 24.6
    for space, letter in ((0, v), (1, o), (4.4, l), (5.6, u), (5.6, n), (4.2, d), (4.2, e), (1.6, xx)):
        x += space; x += letter()
    return ''.join(out), num(x + 1)

(root / 'web/icon.svg').write_text('<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 64 64">'
    + drawing(FULL, lambda c: f'fill="{hx(c)}"') + '</svg>\n', encoding='utf-8', newline='\n')
for kind, a, p, ink in (('light', '#BA1F5A', '#0179A3', '#1B1426'), ('dark', '#FF7BA0', '#45B7E2', '#ECE8F3'),
                        ('ink', '#1B1426', '#1B1426', '#1B1426'), ('white', '#FFFFFF', '#FFFFFF', '#FFFFFF')):
    mark = drawing(MARK, lambda c: f'fill="{a if c == SAF else p}"'); text, wide = word(ink)
    svg = lambda w, body: f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {w} 64" role="img" aria-label="{NAME}">{body}</svg>\n'
    (root / f'brand/mark-{kind}.svg').write_text(svg(64, mark), encoding='utf-8', newline='\n')
    (root / f'brand/logo-{kind}.svg').write_text(svg(num(72 + float(wide)), f'{mark}<g transform="translate(72 10)">{text}</g>'), encoding='utf-8', newline='\n')
page = root / 'web/index.html'; html = page.read_bytes().decode('utf-8'); text, wide = word('currentColor')
mark = drawing(MARK, lambda c: f'class="{"mk-a" if c == SAF else "mk-p"}"')
for cls, box, body in (('brand-mark', '0 0 64 64', mark), ('welcome-mark', '0 0 64 64', mark), ('brand-word', f'0 0 {wide} 54', text)):
    html, hits = re.subn(rf'(class="{cls}"><svg viewBox=")[^"]*(" aria-hidden="true">).*?(</svg>)', lambda m: m[1] + box + m[2] + body + m[3], html, flags=re.S)
    if hits != 1: sys.exit(f'web/index.html: {cls} found {hits} times')
page.write_bytes(html.encode('utf-8'))
print({k: (root / k).stat().st_size for k in ('installer/volundex.ico', 'web/favicon.ico', 'web/icon.svg', 'installer/volundex-preview.png')})
