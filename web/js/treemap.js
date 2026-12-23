// Volundex page - the map

// ------------------------------------------------------------ treemap mode
// Rings / Blocks / Iso / Cushion / Pie render the same folder five ways. The choice is
// a per-browser preference like the theme, and a redraw (resize, theme,
// drill) always comes out in the saved mode.
var TM_MODES = ['rings', 'flat', 'iso', 'cushion', 'pie'];
var TM_MODE_TITLE = {
  rings: 'Rings — this folder in the middle, every ring outwards is one level deeper',
  flat: 'Flat squarified blocks',
  iso: 'Isometric blocks — block height follows size',
  cushion: 'Cushion blocks — each tile shaded as a pillow lit from the top-left; nested tiles get a shallower bevel',
  pie: 'Pie of this folder; a bar list when there are more than 12 children'
};
var TM_MODE_TITLE_KEY = { rings: 'tm-rings-title', flat: 'tm-blocks-title', iso: 'tm-iso-title', cushion: 'tm-cushion-title', pie: 'tm-pie-title' };
function applyTmMode(mode, save) {
  if (TM_MODES.indexOf(mode) < 0) mode = 'rings';
  S.tmMode = mode;
  if (save !== false) storeSet(TM_MODE_KEY, mode);
  document.documentElement.setAttribute('data-chart', mode);
  TM_MODES.forEach(function (m) {
    var b = $('tm-mode-' + m);
    if (!b) return;
    b.setAttribute('aria-pressed', m === mode ? 'true' : 'false');
    b.title = xlate(TM_MODE_TITLE_KEY[m] || m, TM_MODE_TITLE[m]);
  });
  // The live region and canvas label are rebuilt by the next draw.
  scheduleTreemap();
  renderTmLegend();
}

// ---------------------------------------------------- treemap colour legend
// The hues are style tokens, so the legend reads the same palette the canvas
// paints with and follows theme changes. The note line is per view mode.
var TM_LEGEND_NOTE = {
  rings: 'colour = the 8 largest · grey = the rest',
  flat: 'colour = the 8 largest · grey = the rest',
  iso: 'colour = the 8 largest · height = size · grey = the rest',
  cushion: 'colour = the 8 largest · lit from the top left · grey = the rest',
  pie: 'colour = the 8 largest · grey = the rest'
};
var TM_LEGEND_KEY = { rings: 'tm-note-rings', flat: 'tm-note-flat', iso: 'tm-note-iso', cushion: 'tm-note-cushion', pie: 'tm-note-pie' };
function renderTmLegend(force) {
  var legend = $('tm-legend');
  if (!legend) return;
  if (force) { var s0 = $('tml-swatches'); if (s0) s0.textContent = ''; }
  var sw = $('tml-swatches');
  if (sw && !sw.childNodes.length) {
    var st = tmStyle();
    for (var i = 0; i < st.hues.length; i++) {
      var s = el('span', 'tml-sw');
      layout(s).background = tilePaint(st, i, 0, 0).fill;
      s.title = xlatef('tip-size-colour', [i + 1], 'Number {0} by size in this folder');
      sw.appendChild(s);
    }
    var other = el('span', 'tml-sw');
    layout(other).background = tilePaint(st, -1, 0, 0).fill;
    other.title = xlate('tip-grey-other', 'Everything smaller than the first eight');
    sw.appendChild(other);
  }
  var note = $('tml-note');
  if (note) note.textContent = xlate(TM_LEGEND_KEY[S.tmMode] || TM_LEGEND_KEY.flat, TM_LEGEND_NOTE[S.tmMode] || TM_LEGEND_NOTE.flat);
  legend.hidden = false;
}
function hideTmLegend() {
  var legend = $('tm-legend');
  if (legend) legend.hidden = true;
}

// --------------------------------------------------------------- treemap
// The treemap has its own root (`S.tmRoot`) so a double-click can zoom into a
// folder without stealing the table's context. The breadcrumb, the Up button
// and the canvas all read from that one id.
function loadTreemap(id, opts) {
  opts = opts || {};
  S.tmId = id;
  S.tmRoot = id;
  S.tmPick = -1;
  S.tmSelected = -1;
  S.tmTop = [];
  renderTmCrumb();
  var cv0 = $('treemap');
  if (cv0) { cv0._tmTiles = 0; cv0._tmGrouped = 0; cv0._rects = []; }
  if (S.tmCache[id]) {
    S.tm = S.tmCache[id];
    S.tmBorn = Date.now();
    drawTreemap();
    updateTmMeta();
    if (opts.zoom) tmZoom(opts.zoom, opts.rect);
    return;
  }
  S.tm = null;
  var empty = $('tm-empty');
  if (empty && !S.tmStill) {
    empty.hidden = false;
    empty.classList.add('busy');
    empty.textContent = xlate('tm-empty-layout', 'Laying out the treemap…');
  }
  var gen = S.gen;
  apiFetch(API + '/scans/' + encodeURIComponent(S.scanId) + '/tree?node=' + id + '&depth=' + TM_DEPTH + '&max_nodes=' + TM_NODES, { timeout: 60000 })
    .then(function (tree) {
      if (gen !== S.gen) return;
      var node = S.byId[id] || (S.focus && S.focus.id === id ? S.focus : null);
      tree.path = (node && (node.path || pathOfNode(node))) || tree.name;
      registerTreeNodes(tree, S.parentOf[id]);
      S.tmCache[id] = tree;
      var keys = Object.keys(S.tmCache);
      if (keys.length > 10) delete S.tmCache[keys[0]];
      if (S.tmId !== id) return;
      S.tm = tree;
      S.tmBorn = S.tmStill ? 0 : Date.now();
      S.tmStill = false;
      // Draw synchronously with the data that just arrived: the chart belongs
      // to the same paint as the tables, with no resize event or later frame
      // needed to produce the first tiles.
      S.tmSizeTries = 0;
      drawTreemap();
      updateTmMeta();
      if (opts.zoom) tmZoom(opts.zoom, opts.rect);
      if (S.loadPhase) bumpLoad();
    }).catch(function () {
      if (gen !== S.gen) return;
      var e2 = $('tm-empty');
      if (e2) {
        e2.classList.remove('busy');
        e2.hidden = false;
        e2.textContent = xlate('tm-empty-unavailable', 'Treemap unavailable for this folder');
      }
      if (S.loadPhase) bumpLoad();
    });
}

// Make every node in a /tree response addressable so the breadcrumb can walk
// from a drilled folder back to the scan root without another request.
function registerTreeNodes(node, parentId) {
  if (!node) return;
  S.byId[node.id] = node;
  if (parentId !== undefined && parentId !== null) S.parentOf[node.id] = parentId;
  var kids = node.children || [];
  for (var i = 0; i < kids.length; i++) registerTreeNodes(kids[i], node.id);
}

function drillTreemap(id, rect) {
  if (id === undefined || id === null || id === S.tmRoot) return;
  var node = S.byId[id];
  if (!node || !node.is_dir) return;
  var out = S.tmRoot >= 0 && isAncestor(id, S.tmRoot);
  loadTreemap(id, { zoom: out ? 'out' : 'in', rect: rect });
}

function isAncestor(maybeAncestor, id) {
  var guard = 0, cur = id;
  while (guard++ < 128) {
    var p = S.parentOf[cur];
    if (p === undefined || p === null) return false;
    if (p === maybeAncestor) return true;
    cur = p;
  }
  return false;
}

function tmZoom(dir, rect) {
  var cv = $('treemap');
  if (!cv || !cv.animate || reducedMotion()) return;
  var W = cv.clientWidth || 1, H = cv.clientHeight || 1;
  var scale = 0.55, ox = '50%', oy = '50%';
  if (dir === 'in' && rect && rect.w > 0 && rect.h > 0) {
    ox = Math.round(rect.x + rect.w / 2) + 'px';
    oy = Math.round(rect.y + rect.h / 2) + 'px';
    scale = clamp(Math.min(rect.w / W, rect.h / H), 0.12, 0.92);
  } else if (dir === 'out') {
    scale = 1.22;
  }
  layout(cv).transformOrigin = ox + ' ' + oy;
  var frames = dir === 'out'
    ? [{ transform: 'scale(' + scale + ')', opacity: 0.6 }, { transform: 'scale(1)', opacity: 1 }]
    : [{ transform: 'scale(' + scale.toFixed(3) + ')', opacity: 0.5 }, { transform: 'scale(1)', opacity: 1 }];
  try {
    cv.animate(frames, { duration: 240, easing: 'cubic-bezier(.2,.75,.2,1)' });
  } catch (e) { /* older engines simply redraw without motion */ }
}

function tmUp() {
  if (S.tmRoot >= 0 && (!S.focus || S.tmRoot !== S.focus.id)) {
    var p = S.parentOf[S.tmRoot];
    if (p !== undefined && p !== null) { drillTreemap(p, null); return; }
  }
  goUp();
}

function updateTmMeta() {
  var meta = $('tm-meta');
  if (!meta) return;
  if (!S.tm) { meta.textContent = ''; meta.title = ''; return; }
  var cv = $('treemap');
  var drawn = (cv && cv._tmTiles) || S.tmTop.length || 0;
  var grouped = (cv && cv._tmGrouped) || 0;
  var sub = (cv && cv._tmSub) || 0;
  var subGrouped = (cv && cv._tmSubGrouped) || 0;
  var kids = (S.tm.children || []).length;
  meta.textContent = fmtInt(drawn) + ' ' + tmUnitWord(drawn) +
    (grouped ? ' · ' + fmtInt(grouped) + ' ' + xlate('tm-grouped', 'grouped') : '') +
    ' · ' + fmtBytes(S.tm.size);
  meta.title = xlatef('tm-meta-title', [(S.tm.path || (S.byId[S.tmRoot] && S.byId[S.tmRoot].name) || ''),
    fmtInt(kids), fmtInt(drawn),
    grouped ? xlatef('tm-meta-grouped', [fmtInt(grouped)], ' · {0} small items folded into a "smaller items" tile') : '',
    sub ? xlatef('tm-meta-sub', [fmtInt(sub)], ' · {0} detail tiles') : '',
    subGrouped ? xlatef('tm-meta-subgrouped', [fmtInt(subGrouped)], ' · {0} detail items grouped') : '',
    fmtBytes(S.tm.size)],
    'Treemap root: {0} · {1} measurable children · {2} top-level tiles{3}{4}{5} · total {6}');
}

function squarify(items, x, y, w, h, out) {
  if (!items.length || w <= 1 || h <= 1) return;
  var total = 0;
  for (var i = 0; i < items.length; i++) total += items[i].value;
  if (total <= 0) return;
  var scale = (w * h) / total;
  var areas = items.map(function (d) { return Math.max(0.0001, d.value * scale); });
  var idx = 0;
  while (idx < areas.length && w > 1 && h > 1) {
    var side = Math.min(w, h);
    var row = [areas[idx]];
    var sum = areas[idx];
    var best = worst(row, sum, side);
    var j = idx + 1;
    while (j < areas.length) {
      var sum2 = sum + areas[j];
      var cand = row.concat([areas[j]]);
      var w2 = worst(cand, sum2, side);
      if (w2 > best) break;
      row = cand;
      sum = sum2;
      best = w2;
      j++;
    }
    var thick = sum / side;
    var offset = 0;
    var horizontal = w >= h;
    for (var k = 0; k < row.length; k++) {
      var len = thick > 0 ? row[k] / thick : 0;
      if (horizontal) {
        out.push({ d: items[idx + k], x: x, y: y + offset, w: thick, h: len });
      } else {
        out.push({ d: items[idx + k], x: x + offset, y: y, w: len, h: thick });
      }
      offset += len;
    }
    if (horizontal) { x += thick; w -= thick; }
    else { y += thick; h -= thick; }
    idx = j;
  }
}

function worst(row, sum, side) {
  if (sum <= 0 || side <= 0) return Infinity;
  var rowLen = sum / side;
  var mx = 0, mn = Infinity;
  for (var i = 0; i < row.length; i++) {
    if (row[i] > mx) mx = row[i];
    if (row[i] < mn) mn = row[i];
  }
  if (mn <= 0 || rowLen <= 0) return Infinity;
  return Math.max((rowLen * rowLen) / mx, mx / (rowLen * rowLen));
}

// A tile smaller than this is noise, not information. Anything that would
// land below it is folded into one "N smaller items" tile per parent.
var TM_MIN_W = 46, TM_MIN_H = 22;
var TM_MAX_RECTS = 2000;

function tmChildren(node) {
  return (node.children || []).filter(function (n) { return (n.size || 0) > 0; })
    .sort(function (a, b) { return b.size - a.size; });
}

// Squarify, then repeatedly fold the smallest offending tile into a single
// aggregate until every drawn node tile clears the minimum size. The loop is
// bounded: each pass moves one node out of the drawn set.
// The part of a folder that is not in `shown`: the service sends the 64
// largest entries and the number of the others (`more`), and the preview of a
// running scan has no row for small loose files. Leaving it out would draw a
// hole in the rings and make every block look larger than it is.
function tmLeftOut(node, shown) {
  if (!shown.length) return { count: 0, size: 0 };
  var sum = 0;
  for (var i = 0; i < shown.length; i++) sum += shown[i].size || 0;
  return { count: tmChildren(node).length - shown.length + (node.more || 0), size: Math.max(0, (node.size || 0) - sum) };
}

function aggregateLayout(nodes, x, y, w, h, minW, minH, out) {
  var keep = nodes.slice().sort(function (a, b) { return (b.size || 0) - (a.size || 0); });
  var rest = [];
  var laid = [];
  var guard = 0;
  while (guard++ < nodes.length + 3) {
    var items = keep.map(function (n) { return { node: n, value: n.size || 0.0001 }; });
    var restSize = out.size;
    for (var i = 0; i < rest.length; i++) restSize += rest[i].size || 0;
    if (restSize > 0) items.push({ node: null, other: true, count: rest.length + out.count, value: restSize });
    items.sort(function (a, b) { return b.value - a.value; });
    laid = [];
    squarify(items, x, y, w, h, laid);
    var bad = null;
    for (var k = 0; k < laid.length; k++) {
      if (laid[k].d.other) continue;
      if (laid[k].w < minW || laid[k].h < minH) { bad = laid[k].d.node; break; }
    }
    if (!bad) break;
    // Fold from the small end, several at a time while the list is long. A
    // large folder that came out thin gets room when the small ones go;
    // folding the thin one itself hid a 449 MiB folder in "smaller items".
    if (!keep.length) break;
    rest = keep.splice(-Math.max(1, Math.floor(keep.length / 24))).concat(rest);
  }
  return { rects: laid, rest: rest };
}

var F_UI = '"Segoe UI Variable Text", "Segoe UI", system-ui, sans-serif';
var F_NUM = 'Bahnschrift, "DIN Alternate", "Segoe UI", system-ui, sans-serif';

function tmStyle() {
  var cs = getComputedStyle(document.documentElement);
  function v(name, def) { return cs.getPropertyValue(name).trim() || def; }
  var hues = [];
  for (var i = 1; i <= 8; i++) hues.push(parseCssColor(v('--tm-' + i, '#62577A')));
  return {
    hues: hues,
    rest: parseCssColor(v('--tm-rest', '#62577A')),
    panel: v('--panel', '#1C1826'),
    panelRgb: parseCssColor(v('--panel', '#1C1826')),
    pick: v('--focus', '#7CCFF1'),
    other: v('--tm-other', '#2E273D'),
    otherLine: v('--tm-other-line', '#83779B'),
    otherInk: v('--tm-other-ink', '#ECE8F3'),
    // Cushion shading strengths, per theme (see the tokens in styles.css).
    cushionHi: parseFloat(v('--tm-cushion-hi', '')) || 0.12,
    cushionLo: parseFloat(v('--tm-cushion-lo', '')) || 0.38,
    // Plain ink tokens for text drawn on the panel itself: the same pairs
    // the DOM uses, so both themes inherit the contrast measured in
    // docs/UI-CONTRAST.md.
    ink: v('--text', '#ECE8F3'),
    muted: v('--muted', '#BDB4CD'),
    dim: v('--dim', '#A79DBA'),
    sel: v('--sel', 'rgba(69,183,226,.2)'),
    hover: v('--hover', 'rgba(236,232,243,.055)'),
    track: v('--track', 'rgba(236,232,243,.1)')
  };
}

// The paint of one tile: fill and ink. `hue` is the size rank inside the
// folder (0 = largest); anything past the eighth, or -1, stays unstained, so
// a colour always means one folder and is never handed out twice. Deeper
// levels fade towards the panel. The ink is white or plum, whichever reads
// better on what the tile really shows (cushion highlight `hiA` included);
// should neither reach 4.5:1, the fill moves away from the ink until it does.
var INK_LIGHT = { r: 255, g: 255, b: 255, a: 1 }, INK_DARK = { r: 27, g: 20, b: 38, a: 1 };
var TM_DEPTH_MIX = [0, 0.22, 0.40, 0.55];
var tilePaintCache = {};
function mixRgb(a, b, t) {
  return { r: a.r + (b.r - a.r) * t, g: a.g + (b.g - a.g) * t, b: a.b + (b.b - a.b) * t, a: 1 };
}
function rgbCss(c) { return 'rgb(' + Math.round(c.r) + ', ' + Math.round(c.g) + ', ' + Math.round(c.b) + ')'; }
function tilePaint(st, hue, depth, hiA) {
  var base = hue >= 0 && hue < st.hues.length ? st.hues[hue] : st.rest;
  var hi = hiA > 0 ? Math.min(1, hiA) : 0;
  var key = rgbCss(base) + rgbCss(st.panelRgb) + depth + '|' + hi;
  if (tilePaintCache[key]) return tilePaintCache[key];
  var c = mixRgb(base, st.panelRgb, TM_DEPTH_MIX[clamp(depth, 0, TM_DEPTH_MIX.length - 1)]);
  var light = true;
  for (var i = 0; i < 60; i++) {
    var onLight = contrastOf(INK_LIGHT, mixRgb(c, INK_LIGHT, hi)), onDark = contrastOf(INK_DARK, c);
    light = onLight >= onDark;
    if (Math.max(onLight, onDark) >= 4.5) break;
    c = mixRgb(c, light ? INK_DARK : INK_LIGHT, 0.04);
  }
  var out = { fill: rgbCss(c), ink: light ? '#FFFFFF' : '#1B1426' };
  tilePaintCache[key] = out;
  return out;
}

// --------------------------------------------------------- cushion shading
// A cushioned tile is the same rectangle as a flat tile: no projection, no
// geometry to distort. Only the fill changes. Each tile is a shallow dome,
//   h(u,v) = (1 - a^2)(1 - b^2),  a = 2u-1, b = 2v-1
// lit from the upper left, so its left and top flanks turn towards the light
// (a white highlight) and its right and bottom flanks turn away from it (a
// black shadow). Lambert of that normal is baked into a 65x65 alpha table
// once per theme; a single downsampled pass then paints every dome at once.
// The bevel is per-tile and tied to hierarchy depth: top-level tiles get the
// full dome, nested depth-1 tiles a shallower one (0.64x), so a child reads
// as sitting inside its parent instead of fighting it. The per-pixel work
// is bounded by the canvas, never by the tile count, which is what keeps a
// 5,000-tile tree inside one frame.
var CUSH_SAMPLES = 65;            // profile samples per axis (u and v)
var CUSH_DEPTH_MUL = [1, 0.64];   // bevel strength by rect depth
var cushionTbl = { key: '', tbl: null };

function cushionTable(hiA, loA) {
  var key = hiA.toFixed(3) + ':' + loA.toFixed(3);
  if (cushionTbl.key === key) return cushionTbl.tbl;
  var n = CUSH_SAMPLES, n1 = n - 1, count = n * n;
  var offs = new Float32Array(count);
  // Light from the upper left, a little above the surface.
  var lx = -0.46, ly = -0.60, lz = 0.66;
  var ll = Math.sqrt(lx * lx + ly * ly + lz * lz);
  lx /= ll; ly /= ll; lz /= ll;
  var amp = 1.15, maxUp = 1e-6, maxDn = 1e-6;
  for (var j = 0; j < n; j++) {
    var b = (j / n1) * 2 - 1;
    for (var i = 0; i < n; i++) {
      var a = (i / n1) * 2 - 1;
      // Surface normal (x, y, 1) with dh/du = -4*amp*a*(1-b^2).
      var nx = 4 * amp * a * (1 - b * b);
      var ny = 4 * amp * b * (1 - a * a);
      var cos = (nx * lx + ny * ly + lz) / Math.sqrt(nx * nx + ny * ny + 1);
      // A flat tile's normal is (0,0,1), so its cosine is lz: measuring
      // against that puts "no change" at the middle of the gradient instead
      // of at a grey level that would wash the whole treemap out.
      var off = cos - lz;
      offs[j * n + i] = off;
      if (off > maxUp) maxUp = off;
      if (-off > maxDn) maxDn = -off;
    }
  }
  var tbl = new Int8Array(count);
  for (var k = 0; k < count; k++) {
    var o = offs[k];
    var alpha = o > 0 ? (o / maxUp) * hiA : (o / maxDn) * loA;
    // Signed alpha byte: positive paints white, negative paints black.
    tbl[k] = Math.min(127, Math.round(alpha * 255));
  }
  cushionTbl.key = key;
  cushionTbl.tbl = tbl;
  return tbl;
}

var cushBuf = { cvs: null, img: null, u32: null };

function drawCushion(ctx, W, H, rects, st) {
  if (!rects.length) return;
  // One third to a quarter of the canvas holds the whole gradient; the
  // upscale is what makes it read as a soft dome rather than banded steps.
  // A 46 px tile still gets ~15 samples, and the shading cost is ~1/9 of a
  // full-resolution per-pixel pass.
  var div = clamp(Math.round(W / 320), 2, 4);
  var sw = Math.max(2, Math.ceil(W / div)), sh = Math.max(2, Math.ceil(H / div));
  if (!cushBuf.cvs) cushBuf.cvs = document.createElement('canvas');
  var cvs = cushBuf.cvs;
  if (cvs.width !== sw || cvs.height !== sh) {
    cvs.width = sw; cvs.height = sh;
    cushBuf.img = null; cushBuf.u32 = null;
  }
  var ictx = cvs.getContext('2d');
  if (!cushBuf.img) {
    cushBuf.img = ictx.createImageData(sw, sh);
    cushBuf.u32 = new Uint32Array(cushBuf.img.data.buffer);
  }
  var img = cushBuf.img, buf = cushBuf.u32;
  if (!img || !buf) return;
  // A transparent pixel is "no change", so the whole buffer starts neutral.
  buf.fill(0);

  var tbl = cushionTable(st.cushionHi, st.cushionLo);
  var sx = sw / W, sy = sh / H, n1 = CUSH_SAMPLES - 1;
  for (var k = 0; k < rects.length; k++) {
    var r = rects[k];
    if (r.w < 2 || r.h < 2) continue;
    var depthMul = r.depth ? CUSH_DEPTH_MUL[Math.min(r.depth, CUSH_DEPTH_MUL.length - 1)] : 1;
    // The 1 px inset leaves the gap stroke that separates tiles untouched, so
    // two neighbouring domes never blend into one smeared edge.
    var x0 = (r.x + 1) * sx, y0 = (r.y + 1) * sy;
    var x1 = (r.x + r.w - 1) * sx, y1 = (r.y + r.h - 1) * sy;
    var ix0 = Math.floor(x0), iy0 = Math.floor(y0);
    var ix1 = Math.ceil(x1), iy1 = Math.ceil(y1);
    if (ix0 < 0) ix0 = 0;
    if (iy0 < 0) iy0 = 0;
    if (ix1 > sw - 1) ix1 = sw - 1;
    if (iy1 > sh - 1) iy1 = sh - 1;
    if (ix1 < ix0 || iy1 < iy0) continue;
    var du = 1 / (x1 - x0 || 1), dv = 1 / (y1 - y0 || 1);
    for (var y = iy0; y <= iy1; y++) {
      var vv = (y - y0) * dv;
      if (vv < 0) vv = 0; else if (vv > 1) vv = 1;
      var row = ((vv * n1) | 0) * CUSH_SAMPLES;
      var p = y * sw;
      for (var x = ix0; x <= ix1; x++) {
        var uu = (x - x0) * du;
        if (uu < 0) uu = 0; else if (uu > 1) uu = 1;
        var t = tbl[row + ((uu * n1) | 0)];
        if (depthMul !== 1) t = Math.round(t * depthMul);
        // Little-endian RGBA: white keeps RGB, black clears it, alpha is |t|.
        buf[p + x] = t > 0 ? (((t << 24) | 0x00ffffff) >>> 0)
          : (((-t) << 24) >>> 0);
      }
    }
  }
  ictx.putImageData(img, 0, 0);
  ctx.save();
  ctx.imageSmoothingEnabled = true;
  ctx.drawImage(cvs, 0, 0, sw, sh, 0, 0, W, H);
  ctx.restore();
}

function scheduleTreemap() {
  if (S.tmPending) return;
  S.tmPending = true;
  var fired = false;
  function run() {
    if (fired) return;
    fired = true;
    S.tmPending = false;
    drawTreemap();
  }
  if (window.requestAnimationFrame) requestAnimationFrame(run);
  // requestAnimationFrame is paused while a tab is hidden (and in some
  // headless captures), which used to leave the chart at "0 tiles" until a
  // resize event woke it up. The timer draws within 60 ms regardless; the
  // `fired` guard makes the pair idempotent.
  setTimeout(run, 60);
}

// Chart export renders through the same draw path as the screen, into an
// offscreen canvas at 2x. TM_TARGET is set only for the duration of that
// synchronous draw, so every mode (blocks, iso, cushion, pie) exports itself
// without a second renderer to keep in sync.
var TM_TARGET = null;
var TM_EXPORT_SCALE = 2;

function drawTreemap() {
  var cv = TM_TARGET ? TM_TARGET.cv : $('treemap'), wrap = $('tm-wrap');
  if (!cv || !wrap) return;
  var W = TM_TARGET ? TM_TARGET.w : Math.floor(wrap.clientWidth);
  var H = TM_TARGET ? TM_TARGET.h : Math.floor(wrap.clientHeight);
  if (W < 8 || H < 8) {
    // The pane may still be collapsed at first lay-out. Retry a few times
    // instead of waiting for a resize; setPaneOpen() and the ResizeObserver
    // also call back in, so a hidden pane does not spin forever.
    if (!TM_TARGET && S.tmSizeTries < 6) {
      S.tmSizeTries++;
      setTimeout(scheduleTreemap, 120);
    }
    return;
  }
  S.tmSizeTries = 0;
  var dpr = TM_TARGET ? TM_TARGET.scale : Math.min(window.devicePixelRatio || 1, 2);
  if (cv.width !== Math.floor(W * dpr) || cv.height !== Math.floor(H * dpr)) {
    cv.width = Math.floor(W * dpr);
    cv.height = Math.floor(H * dpr);
  }
  var ctx = cv.getContext('2d');
  ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
  ctx.clearRect(0, 0, W, H);

  var empty = $('tm-empty');
  var rects = [];
  S.tmTop = [];
  cv._rects = rects;
  cv._hit = null;
  cv._slices = null;
  cv._hub = null;
  cv._tmTiles = 0;
  cv._tmGrouped = 0;
  cv._tmSub = 0;
  cv._tmSubGrouped = 0;
  cv._labels = 0;
  syncTmExport();

  if (!S.tm) {
    if (empty) {
      empty.classList.remove('busy');
      empty.hidden = false;
      if (!S.ready) {
        var over = S.scan && (S.scan.state === 'cancelled' || S.scan.state === 'error');
        empty.textContent = over ? xlate('empty-no-scan', 'No scan yet')
          : xlate('tm-empty-wait', 'The map appears as soon as folder sizes are known');
      }
    }
    return;
  }

  var st = tmStyle();
  var root = S.tm;
  var allKids = tmChildren(root);

  if (!allKids.length) {
    if (empty) {
      empty.classList.remove('busy');
      empty.hidden = false;
      empty.textContent = S.focus && S.focus.errors
        ? xlate('estate-cant-read', 'Could not read this folder')
        : xlate('tm-empty-nochildren', 'This folder has no measurable children');
    }
    updateTmAlt(root, []);
    return;
  }
  if (empty) { empty.classList.remove('busy'); empty.hidden = true; }

  // The pie view is a different rendering of the same folder: one level, a
  // legend, and the same drill/keyboard model. It computes its own geometry
  // and returns before the squarified pass below.
  if (S.tmMode === 'rings') {
    drawRings(cv, ctx, W, H, st, root, allKids, rects);
    return;
  }
  if (S.tmMode === 'pie') {
    drawPieView(cv, ctx, W, H, st, root, allKids, rects);
    return;
  }

  var iso = S.tmMode === 'iso';
  var cushion = S.tmMode === 'cushion';
  var rootPath = root.path || pathOfNode(root) || root.name || '';
  // A 200 px canvas cannot afford 46 px tiles - it would fold the whole
  // folder into one aggregate. Scale the minimum to the canvas, while never
  // dipping below a size that can render a two-character label.
  var minW = W >= 380 ? TM_MIN_W : 30;
  var minH = H >= 300 ? TM_MIN_H : 18;

  // In the isometric view the squarified floor is the lower part of the
  // canvas and every block rises into a reserved headroom band, so a
  // full-height face never leaves the canvas and block heights stay exactly
  // proportional to size. The flat view lays out the whole canvas as before.
  var isoMax = iso ? clamp(Math.round(H * 0.42), 22, 110) : 0;
  var lay = aggregateLayout(allKids, 0, isoMax, W, H - isoMax, minW, minH, tmLeftOut(root, allKids));
  if (iso) {
    // Heights are linear in size and scaled to the largest block, so the
    // tallest child uses the whole reserved headroom and the rest scale
    // against it; a folder whose biggest child is only a fifth of the total
    // would otherwise waste 80% of the 3D budget.
    var isoMaxV = 0;
    for (var li = 0; li < lay.rects.length; li++) {
      var lv0 = lay.rects[li].d.node ? (lay.rects[li].d.node.size || 0) : (lay.rects[li].d.value || 0);
      if (lv0 > isoMaxV) isoMaxV = lv0;
    }
    for (var li2 = 0; li2 < lay.rects.length; li2++) {
      var lr = lay.rects[li2];
      var lv = lr.d.node ? (lr.d.node.size || 0) : (lr.d.value || 0);
      var lh = isoMaxV > 0 ? Math.round(isoMax * (lv / isoMaxV)) : 0;
      lr.lift = lv > 0 ? Math.max(2, clamp(lh, 0, isoMax)) : 0;
      lr.dx = lr.lift > 0 ? Math.max(1, Math.round(lr.lift * 0.45)) : 0;
    }
  }

  function tileRect(r, hue, depth, top) {
    // Drawn coordinates are the block's raised top face; px/py keep the
    // plan position on the floor for the wall geometry and hit bands.
    var fx = r.x + (r.dx || 0);
    var fy = r.y - (r.lift || 0);
    return {
      x: fx, y: fy, w: r.w, h: r.h, px: r.x, py: r.y,
      lift: r.lift || 0, dx: r.dx || 0,
      depth: depth, hue: hue,
      node: r.d.node, other: !!r.d.other, count: r.d.count || 0, value: r.d.value || 0,
      top: top || null,
      path: r.d.node ? joinPath(top ? top.path : rootPath, r.d.node.name) : (top ? top.path : rootPath),
      share: root.size ? ((r.d.node ? r.d.node.size : r.d.value) / root.size) * 100 : 0
    };
  }

  // Tiles are separated by the panel showing through, not by drawn lines.
  // Iso and Cushion keep square corners: walls and shading follow the edge.
  function drawTile(rec, paint) {
    rec.paint = paint;
    ctx.fillStyle = paint.fill;
    var gap = rec.w > 6 && rec.h > 6 ? 1 : 0.5;
    var w = Math.max(0, rec.w - gap * 2), hh = Math.max(0, rec.h - gap * 2);
    if (ctx.roundRect && !iso && !cushion) {
      ctx.beginPath();
      ctx.roundRect(rec.x + gap, rec.y + gap, w, hh, Math.min(rec.depth ? 3 : 6, w / 2, hh / 2));
      ctx.fill();
    } else {
      ctx.fillRect(rec.x + gap, rec.y + gap, w, hh);
    }
  }

  function drawOtherTile(rec) {
    ctx.fillStyle = st.other;
    ctx.fillRect(rec.x, rec.y, rec.w, rec.h);
    ctx.strokeStyle = st.otherLine;
    ctx.lineWidth = 1;
    ctx.setLineDash([3, 3]);
    ctx.strokeRect(rec.x + 0.5, rec.y + 0.5, Math.max(0, rec.w - 1), Math.max(0, rec.h - 1));
    ctx.setLineDash([]);
  }

  // Isometric side walls: the right wall runs from the floor edge up to the
  // top face, the front wall fills the band between the face's bottom edge
  // and the floor. Walls carry no text, so they use darkened shades of the
  // tile hue (or of the aggregate grey) rather than the label-safe fill.
  function drawWalls(rec) {
    if (!rec.lift) return;
    var x = rec.px, y = rec.py, w = rec.w, h = rec.h, L = rec.lift, dx = rec.dx;
    var front, side;
    if (rec.other) {
      side = shadeCss(st.other, 0.55);
      front = shadeCss(st.other, 0.78);
    } else {
      var top = tilePaint(st, rec.hue, 0, 0).fill;
      front = shadeCss(top, 0.72);
      side = shadeCss(top, 0.54);
    }
    ctx.fillStyle = side;
    ctx.beginPath();
    ctx.moveTo(x + w, y);
    ctx.lineTo(x + w + dx, y - L);
    ctx.lineTo(x + w + dx, y - L + h);
    ctx.lineTo(x + w, y + h);
    ctx.closePath();
    ctx.fill();
    ctx.fillStyle = front;
    ctx.beginPath();
    ctx.moveTo(x, y + h);
    ctx.lineTo(x + w, y + h);
    ctx.lineTo(x + w + dx, y - L + h);
    ctx.lineTo(x + dx, y - L + h);
    ctx.closePath();
    ctx.fill();
  }

  // Painter order for the raised blocks: upper rows first and right-to-left
  // within a row, so a face always paints over the blocks behind it.
  var drawOrder = [];
  for (var di = 0; di < lay.rects.length; di++) drawOrder.push({ r: lay.rects[di], i: di });
  if (iso) drawOrder.sort(function (a, b) { return (a.r.y - b.r.y) || (b.r.x - a.r.x); });

  // Colour follows the folder's rank, and the "smaller items" tile has none.
  var rankAt = {}, rank = 0;
  for (var ri = 0; ri < lay.rects.length; ri++) rankAt[ri] = lay.rects[ri].d.other ? -1 : rank++;

  var bands = [];
  for (var oi = 0; oi < drawOrder.length; oi++) {
    var pair = drawOrder[oi];
    var i = pair.i;
    var r = pair.r;
    if (r.w < 0.8 || r.h < 0.8) continue;
    var hue = rankAt[i];
    var rec = tileRect(r, hue, 0, null);
    rec.top = rec;
    if (iso) drawWalls(rec);
    if (rec.other) {
      drawOtherTile(rec);
      cv._tmGrouped += rec.count;
      cv._tmTiles++;
    } else {
      drawTile(rec, tilePaint(st, hue, 0, cushion ? st.cushionHi : 0));
      S.tmTop.push(rec);
      cv._tmTiles++;
    }
    rects.push(rec);

    // The walls belong to the same block: clicking a raised block's front or
    // right face must select it, so they join the hit list as thin bands
    // that resolve back to the block record.
    if (iso && rec.lift > 0) {
      bands.push({ x: rec.px, y: rec.py + rec.h - rec.lift, w: rec.w, h: rec.lift, hit: rec });
      bands.push({ x: rec.px + rec.w, y: rec.py - rec.lift, w: rec.dx, h: rec.h + rec.lift, hit: rec });
    }

    // ---- level 1: subdivide only tiles that can carry two readable rows.
    // In the isometric view the subdivision happens on the raised top face,
    // so the sub-tiles are flat and their coordinates already match what is
    // drawn and what hit-testing sees.
    if (!rec.other && rec.w >= TM_MIN_W * 2 && rec.h >= TM_MIN_H * 2 && rec.node.children) {
      var kids2 = tmChildren(rec.node).slice(0, 48);
      if (kids2.length) {
        var pad = rec.w > 140 && rec.h > 90 ? 3 : 2;
        // Reserve a title band above the child layout so the parent's name
        // never paints underneath its children's labels. 15 px carries the
        // name row; 30 px carries name plus size when the tile is tall.
        var headH = rec.h >= 64 ? 30 : 15;
        var innerH = rec.h - pad * 2 - headH;
        if (innerH >= minH) {
          rec.headerH = headH;
          var inner = aggregateLayout(kids2, rec.x + pad, rec.y + pad + headH,
            Math.max(0, rec.w - pad * 2), innerH, Math.max(28, minW - 8), minH, tmLeftOut(rec.node, kids2));
          for (var k = 0; k < inner.rects.length; k++) {
            var r2 = inner.rects[k];
            if (rects.length >= TM_MAX_RECTS) break;
            if (r2.w < 0.8 || r2.h < 0.8) continue;
            var rec2 = tileRect(r2, hue, 1, rec);
            if (rec2.other) drawOtherTile(rec2);
            else drawTile(rec2, tilePaint(st, hue, 1, cushion ? st.cushionHi : 0));
            rects.push(rec2);
            if (rec2.other) cv._tmSubGrouped += rec2.count;
            else cv._tmSub++;
          }
        }
      }
    }
  }
  cv._hit = bands.length ? rects.concat(bands) : null;

  // ---- cushion: one shaded pass over every tile, painted under the labels
  // so names stay crisp and keep the ink they were contrast-checked against.
  if (cushion) drawCushion(ctx, W, H, rects, st);

  // ---- labels: every tile that clears the minimum gets a readable name.
  // Drawing smallest-first keeps the biggest names on top if canvases clip.
  var ordered = rects.slice().sort(function (a, b) {
    return (a.w * a.h) - (b.w * b.h);
  });
  for (var q = 0; q < ordered.length; q++) {
    if (drawTileLabel(ctx, ordered[q], st)) cv._labels++;
  }

  // keyboard pick outline
  if (S.tmPick >= 0 && S.tmTop[S.tmPick]) {
    var p = S.tmTop[S.tmPick];
    ctx.strokeStyle = st.pick;
    ctx.lineWidth = 2;
    ctx.strokeRect(p.x + 1, p.y + 1, Math.max(0, p.w - 2), Math.max(0, p.h - 2));
  }

  updateTmMeta();
  updateTmAlt(root, rects.filter(function (r) { return r.depth === 0; }));
  syncTmExport();
}

// The export button exists exactly while there is a chart to export.
function syncTmExport() {
  var b = $('tm-export');
  if (!b) return;
  var has = !!(S.tm && !S.live && tmChildren(S.tm).length);
  b.hidden = !has;
  b.disabled = !has;
  b.title = has
    ? xlatef('tip-tm-export-on', [TM_EXPORT_SCALE,
        Math.floor($('tm-wrap').clientWidth * TM_EXPORT_SCALE),
        Math.floor($('tm-wrap').clientHeight * TM_EXPORT_SCALE)],
        'Download this chart as a PNG at {0}× ({1}×{2} px)')
    : xlate('tip-tm-export-off', 'Nothing to export yet');
}

// A filename a person can recognise in a downloads folder: the scanned
// folder's own name plus the chart mode, never the drive prefix or a path
// separator.
function tmExportName() {
  var raw = (S.scan && S.scan.path) || (S.root && (S.root.path || pathOfNode(S.root))) || 'scan';
  var s = String(raw).replace(/[\\/]+$/, '');

  var leaf = s.slice(Math.max(s.lastIndexOf('\\'), s.lastIndexOf('/')) + 1) || s;
  leaf = leaf.replace(/[^A-Za-z0-9._-]+/g, '-').replace(/^-+|-+$/g, '');
  if (!leaf) leaf = 'scan';
  return 'volundex-' + leaf.toLowerCase() + '-treemap-' + (S.tmMode || 'flat') + '.png';
}

// Render the chart offscreen at 2x and hand the PNG to the browser's
// downloader. Nothing on the canvas comes from another origin, so toBlob()
// is never blocked by tainting.
function exportTreemapPng() {
  var wrap = $('tm-wrap'), cv = $('treemap');
  if (!S.tm || !wrap || !cv || !tmChildren(S.tm).length) {
    toast(xlate('toast-export-nothing', 'Nothing to export yet — finish a scan first'), 'bad');
    return;
  }
  var W = Math.floor(wrap.clientWidth), H = Math.floor(wrap.clientHeight);
  if (W < 8 || H < 8) { toast(xlate('toast-chart-too-small', 'The chart is too small to export'), 'bad'); return; }
  var off = document.createElement('canvas');
  TM_TARGET = { cv: off, w: W, h: H, scale: TM_EXPORT_SCALE };
  try {
    drawTreemap();
  } catch (e) {
    TM_TARGET = null;
    toast(xlatef('toast-chart-render-failed', [(e && e.message ? e.message : xlate('tip-unknown', 'unknown'))], 'Could not render the chart: {0}'), 'bad');
    return;
  }
  TM_TARGET = null;
  // The export draw rebuilt the hit-test arrays; repaint the visible canvas
  // so its rectangles and the keyboard pick outline are current again.
  scheduleTreemap();
  var name = tmExportName();
  function save(blob) {
    if (!blob) { toast(xlate('toast-chart-encode-failed', 'Could not encode the chart as PNG'), 'bad'); return; }
    var url = null;
    try { url = URL.createObjectURL(blob); } catch (e) { url = null; }
    if (!url) { toast(xlate('toast-download-prep-failed', 'Could not prepare the download'), 'bad'); return; }
    var a = document.createElement('a');
    a.href = url;
    a.download = name;
    a.rel = 'noopener';
    layout(a).display = 'none';
    document.body.appendChild(a);
    a.click();
    document.body.removeChild(a);
    setTimeout(function () { try { URL.revokeObjectURL(url); } catch (e) {} }, 8000);
    toast(xlatef('toast-png-saved', [name, off.width, off.height], 'Saved {0} · {1}×{2} px'), 'ok');
  }
  if (off.toBlob) off.toBlob(save, 'image/png');
  else {
    var durl = off.toDataURL('image/png');
    var bin = atob(durl.split(',')[1] || '');
    var bytes = new Uint8Array(bin.length);
    for (var i = 0; i < bin.length; i++) bytes[i] = bin.charCodeAt(i);
    save(new Blob([bytes], { type: 'image/png' }));
  }
}

function tmOtherLabel(rec) {
  if (!rec.count) return '…';            // loose files of a running scan
  return xlatef(rec.count === 1 ? 'tm-smaller-one' : 'tm-smaller-many', [fmtInt(rec.count)],
    rec.count === 1 ? '{0} smaller item' : '{0} smaller items');
}

function drawTileLabel(ctx, rec, st) {
  // An 11 px text row is ~13 px tall and starts at pad - 1: anything shorter
  // than 18 px cannot hold it without clipping the glyphs. Small tiles keep
  // their tooltip (tmHover) and the text alternative (#tm-alt) instead.
  if (rec.w < TM_MIN_W || rec.h < 18) return false;
  var pad = rec.depth ? 5 : 7;
  if (rec.w < 72) pad = 3;                 // narrow tiles spend the pixels on glyphs
  var maxW = rec.w - pad * 2;
  if (maxW < 12) return false;
  var isOther = rec.other;
  var name = isOther ? tmOtherLabel(rec) : (rec.node.name || '') + (rec.node.is_dir ? '\\' : '');
  ctx.save();
  ctx.beginPath();
  ctx.rect(rec.x + 1, rec.y + 1, Math.max(0, rec.w - 2), Math.max(0, rec.h - 2));
  ctx.clip();
  ctx.textBaseline = 'top';
  ctx.font = (rec.depth ? '11.5px ' : '600 12px ') + F_UI;
  ctx.fillStyle = isOther ? st.otherInk : rec.paint.ink;
  var label = fitTileName(ctx, name, maxW, !isOther && rec.node && !rec.node.is_dir);
  // A lone ellipsis is noise: a tile too narrow for two characters is drawn
  // unlabelled and still has its tooltip and text alternative.
  if (label.length < 2) { ctx.restore(); return false; }
  ctx.fillText(label, rec.x + pad, rec.y + pad - 1);
  // The size line needs a second 13 px row inside the tile. A subdivided
  // parent only offers it when it reserved the 30 px title band; otherwise
  // the name alone keeps clear of the child tiles.
  var roomForSize = rec.h >= 34 && (rec.headerH === undefined || rec.headerH >= 30);
  if (!rec.depth && roomForSize && maxW >= 40) {
    ctx.font = '12px ' + F_NUM;
    var size = isOther ? fmtBytes(rec.value) : fmtBytes(rec.node.size);
    ctx.fillText(ellipsize(ctx, size, maxW), rec.x + pad, rec.y + pad + 14);
  }
  ctx.restore();
  return true;
}

// Fit a label inside a tile: the full name first, then the stem without its
// extension ("report.csv" -> "report") for files, and only then an ellipsis.
// The rich tooltip and the #tm-alt text list always carry the full name.
function fitTileName(ctx, name, maxW, allowStem) {
  name = String(name || '');
  if (ctx.measureText(name).width <= maxW) return name;
  if (allowStem) {
    var dot = name.lastIndexOf('.');
    if (dot > 0 && dot < name.length - 1) {
      var stem = name.slice(0, dot);
      if (stem.length >= 2 && ctx.measureText(stem).width <= maxW) return stem;
    }
  }
  return ellipsize(ctx, name, maxW);
}

function ellipsize(ctx, text, maxW) {
  if (maxW < 8) return '';
  text = String(text || '');
  if (ctx.measureText(text).width <= maxW) return text;
  var lo = 1, hi = text.length;
  while (lo < hi) {
    var mid = (lo + hi) >> 1;
    if (ctx.measureText(text.slice(0, mid) + '…').width <= maxW) lo = mid + 1;
    else hi = mid;
  }
  return text.slice(0, Math.max(1, lo - 1)) + '…';
}

// Darken a parsed CSS colour to a flat rgb() string, for isometric walls
// and other textless geometry that sits behind the label-safe fill.
function shadeCss(cstr, f) {
  var c = parseCssColor(cstr);
  return 'rgb(' + Math.round(c.r * f) + ', ' + Math.round(c.g * f) + ', ' + Math.round(c.b * f) + ')';
}
