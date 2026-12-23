// Volundex page - pie, bars and rings

// ======================================================= pie / bar view
// The pie and its bar-list fallback draw the same one level the treemap
// shows: the measurable children of the treemap root. Legend rows (or bar
// rows) are stored as plain rects, so the treemap's hit-testing, keyboard
// neighbour search, tooltip and text alternative all keep working; the pie
// wedges are tested separately by angle.
function drawPieView(cv, ctx, W, H, st, root, kids, rects) {
  var total = root.size || 0;
  var rootPath = root.path || pathOfNode(root) || root.name || '';
  var bars = kids.length > PIE_MAX_SLICES;

  if (bars) {
    drawBarList(cv, ctx, W, H, st, root, kids, rects, rootPath);
    updateTmMeta();
    updateTmAlt(root, S.tmTop.slice());
    return;
  }

  // ---- layout: pie on the left, legend on the right; a narrow canvas
  // stacks the legend under the pie so the rows always exist for keyboard
  // and screen-reader users.
  var side = W >= 320;
  var pieD = side ? Math.min(H - 16, W * 0.46) : Math.min(W - 20, Math.round(H * 0.5));
  var cx, cy, r;
  var legX, legY, legW;
  if (side) {
    pieD = Math.max(48, Math.min(pieD, H - 16));
    cx = Math.round(10 + pieD / 2);
    cy = Math.round(H / 2);
    r = Math.round(pieD / 2);
    legX = 10 + pieD + 10;
    legY = 8;
    legW = Math.max(200, W - legX - 8);
  } else {
    pieD = Math.max(40, pieD);
    cx = Math.round(W / 2);
    cy = Math.round(6 + pieD / 2);
    r = Math.round(pieD / 2);
    legX = 8;
    legY = Math.round(pieD + 12);
    legW = W - 16;
  }

  // Donut: the hole carries the folder's own total, and the annulus test
  // keeps clicks in the middle from landing on a slice.
  var r0 = Math.round(r * 0.48);
  var a0 = -Math.PI / 2;
  var slices = [];
  ctx.lineWidth = 1;
  for (var i = 0; i < kids.length; i++) {
    var kid = kids[i];
    var frac = total > 0 ? (kid.size || 0) / total : 0;
    var a1 = a0 + frac * Math.PI * 2;
    var fill = tilePaint(st, i, 0, 0).fill;
    ctx.beginPath();
    ctx.moveTo(cx + Math.cos(a0) * r0, cy + Math.sin(a0) * r0);
    ctx.arc(cx, cy, r, a0, a1);
    ctx.arc(cx, cy, r0, a1, a0, true);
    ctx.closePath();
    ctx.fillStyle = fill;
    ctx.fill();
    ctx.strokeStyle = st.panel;
    ctx.lineWidth = 2;
    ctx.stroke();
    slices.push({
      slice: true, row: i, cx: cx, cy: cy, r: r, r0: r0, a0: a0, a1: a1,
      node: kid, value: kid.size || 0, count: 0, other: false, depth: 0,
      path: joinPath(rootPath, kid.name), share: frac * 100,
      x: cx - r, y: cy - r, w: r * 2, h: r * 2, hue: i
    });
    a0 = a1;
  }
  cv._slices = slices;

  // centre label: what the ring describes
  ctx.fillStyle = st.ink;
  ctx.textBaseline = 'middle';
  ctx.textAlign = 'center';
  ctx.font = '600 12px ' + F_UI;
  var leaf = String(root.name || root.path || '').replace(/[\\/]$/, '');
  leaf = leaf.slice(leaf.lastIndexOf('\\') + 1) || xlate('root-label', '(root)');
  ctx.fillText(ellipsize(ctx, leaf, r0 * 1.4), cx, cy - 6);
  ctx.font = '12px ' + F_NUM;
  ctx.fillStyle = st.muted;
  ctx.fillText(ellipsize(ctx, fmtBytes(total), r0 * 1.5), cx, cy + 8);
  ctx.textAlign = 'left';
  ctx.textBaseline = 'top';

  // ---- legend rows: the keyboard and screen-reader surface
  var n = kids.length;
  var rowH = clamp(Math.floor((H - legY - 6) / Math.max(1, n)), 18, 28);
  var legRows = Math.max(1, Math.min(n, Math.floor((H - legY - 4) / rowH)));
  ctx.font = '12px ' + F_UI;
  for (var j = 0; j < legRows; j++) {
    var kid2 = kids[j];
    var y = legY + j * rowH;
    var rec = {
      x: legX, y: y, w: legW, h: rowH, depth: 0,
      hue: j, node: kid2, other: false, count: 0,
      value: kid2.size || 0, top: null, px: legX, py: y, lift: 0, dx: 0,
      path: joinPath(rootPath, kid2.name),
      share: total > 0 ? ((kid2.size || 0) / total) * 100 : 0
    };
    rec.top = rec;
    drawLegendRow(ctx, rec, st);
    rects.push(rec);
    S.tmTop.push(rec);
    cv._tmTiles++;
  }
  if (legRows < n) {
    ctx.fillStyle = st.dim;
    ctx.font = '12px ' + F_NUM;
    ctx.fillText(xlatef('tm-more-view', [n - legRows], '… {0} more in the treemap view'), legX, legY + legRows * rowH);
  }

  // keyboard pick outline on the legend row
  if (S.tmPick >= 0 && S.tmTop[S.tmPick]) {
    var p = S.tmTop[S.tmPick];
    ctx.strokeStyle = st.pick;
    ctx.lineWidth = 2;
    ctx.strokeRect(p.x + 1, p.y + 1, Math.max(0, p.w - 2), Math.max(0, p.h - 2));
  }

  updateTmMeta();
  updateTmAlt(root, S.tmTop.slice());
}

function isPicked(rec) {
  return S.tmPick >= 0 && S.tmTop[S.tmPick] === rec;
}

function drawLegendRow(ctx, rec, st) {
  var mid = rec.y + rec.h / 2 + 0.5;
  var hot = S.tmHover && S.tmHover.path === rec.path;
  if (hot || isPicked(rec)) {
    ctx.fillStyle = hot ? st.hover : st.sel;
    ctx.beginPath();
    if (ctx.roundRect) ctx.roundRect(rec.x, rec.y, rec.w, rec.h, 7); else ctx.rect(rec.x, rec.y, rec.w, rec.h);
    ctx.fill();
  }
  ctx.fillStyle = rec.other ? st.other : tilePaint(st, rec.hue, 0, 0).fill;
  ctx.beginPath();
  if (ctx.roundRect) ctx.roundRect(rec.x + 7, mid - 5.5, 10, 10, 3); else ctx.rect(rec.x + 7, mid - 5.5, 10, 10);
  ctx.fill();
  ctx.textBaseline = 'middle';
  ctx.textAlign = 'right';
  ctx.font = '13px ' + F_NUM;
  ctx.fillStyle = st.muted;
  var txt = fmtBytes(rec.value);
  var right = rec.x + rec.w - 7;
  ctx.fillText(txt, right, mid);
  var tx = rec.x + 25, nameW = right - ctx.measureText(txt).width - 10 - tx;
  ctx.textAlign = 'left';
  ctx.font = '12.5px ' + F_UI;
  ctx.fillStyle = st.ink;
  if (nameW > 16) ctx.fillText(ellipsize(ctx, rec.other ? tmOtherLabel(rec) : (rec.node.name || ''), nameW), tx, mid);
  ctx.textBaseline = 'top';
}

// ============================================================== ring view
// The disk as a trunk section: the folder itself is the pith, each ring
// outwards is one level deeper, and an arc is as wide as its share. It is
// also Volundex's mark, drawn from real data. The list beside it names the top
// level and is what the keyboard and the text alternative work with.
var RING_EDGE = [0.31, 0.56, 0.76, 0.90, 1.0];
var RING_MIN_PX = 2.5;

function ringPath(ctx, cx, cy, r0, r1, a0, a1) {
  ctx.beginPath();
  ctx.arc(cx, cy, r1, a0, a1);
  ctx.arc(cx, cy, r0, a1, a0, true);
  ctx.closePath();
}

function drawRings(cv, ctx, W, H, st, root, kids, rects) {
  var total = root.size || 0;
  var rootPath = root.path || pathOfNode(root) || root.name || '';
  var ROW = 27;

  // ---- layout: list on the right, or below on a narrow canvas
  var side = W >= 380 && H <= W * 1.1;
  var D, cx, cy, legX, legY, legW, legH;
  if (side) {
    D = Math.max(90, Math.min(H - 16, W * 0.60, W - 170));
    cx = 10 + D / 2; cy = H / 2;
    legX = 10 + D + 12; legW = W - legX - 8;
  } else {
    D = Math.max(90, Math.min(W - 20, H > 260 ? H - 16 - ROW * 3 : H - 12));
    cx = W / 2; cy = 8 + D / 2;
    legX = 8; legW = W - 16;
  }
  var R = D / 2;

  // A new folder opens like a fan, once. Export and reduced motion skip it.
  var k = 1;
  if (!TM_TARGET && !reducedMotion() && S.tmBorn) {
    k = clamp((Date.now() - S.tmBorn) / 460, 0, 1);
    if (k < 1) setTimeout(scheduleTreemap, 0);
    k = 1 - Math.pow(1 - k, 3);
  }

  var slices = [];
  cv._slices = slices;
  function arc(node, level, a0, a1, hue, topIdx, path, other, count, value) {
    var r0 = R * RING_EDGE[level] + 1, r1 = R * RING_EDGE[level + 1] - 0.5;
    // Equal gaps at every radius: the angle that 1 px takes at mid-ring.
    var half = Math.min((a1 - a0) / 3, 0.9 / ((r0 + r1) / 2));
    var s = {
      slice: true, row: topIdx, cx: cx, cy: cy, r: r1, r0: r0, a0: a0, a1: a1,
      node: node, other: !!other, count: count || 0, value: value, depth: level,
      path: path, share: total > 0 ? value / total * 100 : 0, hue: hue, top: null,
      x: cx - r1, y: cy - r1, w: r1 * 2, h: r1 * 2
    };
    ringPath(ctx, cx, cy, r0, r1, a0 + half, a1 - half);
    ctx.fillStyle = other ? st.other : tilePaint(st, hue, level, 0).fill;
    ctx.fill();
    var h = S.tmHover;
    if (h && h.slice && h.path === path && h.value === value && h.depth === level) {
      ctx.fillStyle = 'rgba(255, 255, 255, 0.22)';
      ctx.fill();
    }
    slices.push(s);
    return s;
  }
  function grow(parent, level, a0, a1, hue, topIdx, parentPath) {
    var list = level ? tmChildren(parent) : kids;
    var base = parent.size || 0;
    if (!base || level >= RING_EDGE.length - 1) return;
    var rOut = R * RING_EDGE[level + 1];
    var at = a0, rest = 0, restN = 0;
    for (var i = 0; i < list.length; i++) {
      var n = list[i];
      var span = (a1 - a0) * Math.min(1, n.size / base);
      // Sorted by size: once one arc is too thin to see, all that follow are.
      if (restN || span * rOut < RING_MIN_PX || at + span > a1 + 1e-6) { rest += n.size; restN++; continue; }
      var h = level ? hue : n._hue === undefined ? i : n._hue;
      var idx = level ? topIdx : S.tmTop.length;
      var path = joinPath(parentPath, n.name);
      var s = arc(n, level, at, at + span, h, idx, path, false, 0, n.size);
      if (!level) {
        var rec = {
          x: 0, y: 0, w: 0, h: 0, px: 0, py: 0, lift: 0, dx: 0, depth: 0, hue: h,
          node: n, other: false, count: 0, value: n.size, top: null, path: path, share: s.share, arc: s
        };
        rec.top = rec;
        S.tmTop.push(rec);
        cv._tmTiles++;
      } else cv._tmSub++;
      s.top = S.tmTop[idx] || null;
      if (n.is_dir && n.children) grow(n, level + 1, at, at + span, h, idx, path);
      at += span;
    }
    var out = tmLeftOut(parent, list);
    rest += out.size;
    restN += out.count;
    if (rest > 0) {
      var w = Math.min(a1 - at, (a1 - a0) * rest / base);
      if (!level) cv._tmGrouped += restN; else cv._tmSubGrouped += restN;
      if (w * rOut >= 1) arc(null, level, at, at + w, -1, topIdx, parentPath, true, restN, rest).top = S.tmTop[topIdx] || null;
    }
  }
  grow(root, 0, -Math.PI / 2, -Math.PI / 2 + Math.PI * 2 * k, -1, -1, rootPath);

  // ---- the pith: what the rings describe. Clicking it goes one folder up.
  var rHub = R * RING_EDGE[0] - 3;
  cv._hub = { cx: cx, cy: cy, r: rHub };
  var num = Math.min(30, rHub * 0.5), sizeTxt = fmtBytes(total);
  ctx.font = '600 ' + num + 'px ' + F_NUM;
  num = Math.max(9, num * Math.min(1, rHub * 1.72 / ctx.measureText(sizeTxt).width));
  ctx.textAlign = 'center';
  ctx.textBaseline = 'alphabetic';
  ctx.fillStyle = st.ink;
  ctx.font = '600 ' + num.toFixed(1) + 'px ' + F_NUM;
  ctx.fillText(sizeTxt, cx, cy + num * (rHub > 34 ? 0.16 : 0.36));
  ctx.font = '12px ' + F_UI;
  ctx.fillStyle = st.muted;
  var leaf = String(root.name || root.path || '').replace(/[\\/]+$/, '');
  leaf = leaf.slice(Math.max(leaf.lastIndexOf('\\'), leaf.lastIndexOf('/')) + 1) || xlate('root-label', '(root)');
  if (rHub > 34) ctx.fillText(ellipsize(ctx, leaf, rHub * 1.55), cx, cy + num * 0.16 + 17);
  ctx.textAlign = 'left';
  ctx.textBaseline = 'top';

  // ---- the list
  var n = S.tmTop.length, j, t;
  legH = side ? H - 12 : H - (cy + R) - 12;
  var room = Math.max(0, Math.floor(legH / ROW));
  var shown = Math.min(n, room);
  if (shown < n && shown > 0 && side) shown--;                 // room for the "more" line
  legY = side ? Math.max(6, Math.round((H - Math.min(room, n) * ROW) / 2)) : cy + R + 8;
  for (j = 0; j < n; j++) {
    t = S.tmTop[j];
    if (j < shown && legW >= 90) {
      t.x = legX; t.y = legY + j * ROW; t.w = legW; t.h = ROW; t.px = t.x; t.py = t.y;
      drawLegendRow(ctx, t, st);
      rects.push(t);
    } else {
      // No row: the keyboard still finds it, at the middle of its arc.
      var mid = (t.arc.a0 + t.arc.a1) / 2, rm = (t.arc.r + t.arc.r0) / 2;
      t.w = t.h = 12;
      t.x = t.px = cx + Math.cos(mid) * rm - 6;
      t.y = t.py = cy + Math.sin(mid) * rm - 6;
    }
  }
  var left = n - shown + cv._tmGrouped;
  if (side && left > 0 && legW >= 90) {
    ctx.font = '12px ' + F_UI;
    ctx.fillStyle = st.dim;
    ctx.textBaseline = 'middle';
    ctx.fillText(ellipsize(ctx, xlatef(left === 1 ? 'tm-smaller-one' : 'tm-smaller-many', [fmtInt(left)], '{0} smaller items'), legW - 32),
      legX + 25, legY + shown * ROW + ROW / 2);
    ctx.textBaseline = 'top';
  }

  if (S.tmPick >= 0 && S.tmTop[S.tmPick]) {
    var p = S.tmTop[S.tmPick].arc;
    ringPath(ctx, cx, cy, p.r0 - 1, R, p.a0, p.a1);
    ctx.strokeStyle = st.pick;
    ctx.lineWidth = 2;
    ctx.stroke();
  }
  updateTmMeta();
  updateTmAlt(root, S.tmTop.slice());
  syncTmExport();
}

function tmHubHit(ev) {
  var cv = $('treemap'), hub = cv && cv._hub;
  if (!hub) return false;
  var r = cv.getBoundingClientRect();
  return Math.hypot(ev.clientX - r.left - hub.cx, ev.clientY - r.top - hub.cy) <= hub.r;
}

// More than 12 slices: a ring of 13+ wedges cannot be labelled, so the same
// information degrades to a bounded bar list — every row a drill target.
function drawBarList(cv, ctx, W, H, st, root, kids, rects, rootPath) {
  var total = root.size || 0;
  var rowH = 28;
  var maxRows = Math.max(1, Math.min(kids.length, Math.floor((H - 20) / rowH)));
  var max = kids.length ? kids[0].size || 1 : 1;
  var noteH = kids.length > maxRows ? 13 : 0;
  var listY = 4;

  for (var i = 0; i < maxRows; i++) {
    var kid = kids[i];
    var y = listY + i * rowH;
    var rec = {
      x: 2, y: y, w: W - 4, h: rowH, depth: 0,
      hue: i, node: kid, other: false, count: 0,
      value: kid.size || 0, top: null, px: 2, py: y, lift: 0, dx: 0,
      path: joinPath(rootPath, kid.name),
      share: total > 0 ? ((kid.size || 0) / total) * 100 : 0
    };
    rec.top = rec;
    drawBarRow(ctx, rec, st, max);
    rects.push(rec);
    S.tmTop.push(rec);
    cv._tmTiles++;
  }
  if (noteH) {
    ctx.fillStyle = st.dim;
    ctx.font = '12px ' + F_NUM;
    ctx.textBaseline = 'top';
    ctx.fillText(xlatef('tm-more-pie', [kids.length - maxRows],
        '… {0} more below the pie limit — drill into a folder to see them'), 6, listY + maxRows * rowH + 1);
  }

  if (S.tmPick >= 0 && S.tmTop[S.tmPick]) {
    var p = S.tmTop[S.tmPick];
    ctx.strokeStyle = st.pick;
    ctx.lineWidth = 2;
    ctx.strokeRect(p.x + 1, p.y + 1, Math.max(0, p.w - 2), Math.max(0, p.h - 2));
  }
}

function drawBarRow(ctx, rec, st, max) {
  drawLegendRow(ctx, rec, st);
  var y = rec.y + rec.h - 4, w = rec.w - 32;
  ctx.fillStyle = st.track;
  ctx.fillRect(rec.x + 25, y, w, 3);
  ctx.fillStyle = tilePaint(st, rec.hue, 0, 0).fill;
  ctx.fillRect(rec.x + 25, y, Math.max(1, Math.round(w * clamp(rec.value / (max || 1), 0, 1))), 3);
}

function pieSliceHit(s, x, y) {
  if (!s || !s.slice) return false;
  var dx = x - s.cx, dy = y - s.cy;
  var d = Math.sqrt(dx * dx + dy * dy);
  if (d > s.r || d < s.r0) return false;
  var ang = Math.atan2(dy, dx);
  while (ang < s.a0) ang += Math.PI * 2;
  return ang <= s.a1;
}

function updateTmAlt(root, drawn) {
  var alt = $('tm-alt'), desc = $('tm-desc'), cv = $('treemap'), wrap = $('tm-wrap');
  // A preview that changes twice a second must not be read out each time.
  if (!alt || S.live) return;
  var total = root.size || 1;
  var list = drawn.slice().sort(function (a, b) { return b.w * b.h - a.w * a.h; });
  var pick = S.tmPick >= 0 ? S.tmTop[S.tmPick] : null;
  var focusLine = pick ? tmFocusLine(pick) : '';
  var viewDesc = xlatef('tm-aria-main', [tmKindWord(), (root.path || root.name), fmtInt(S.tmTop.length), tmUnitWord(S.tmTop.length), fmtBytes(root.size)]) +
    (cv && cv._tmGrouped ? xlatef('tm-aria-grouped', [fmtInt(cv._tmGrouped)]) : '');
  // The tile list is the stable per-view text alternative. Rebuilding
  // it only when the view changes keeps it out of the arrow-key announcement
  // path; #tm-desc carries the per-focus messages.
  var altKey = [root.id, root.path || root.name || '', S.tmMode, S.tmTop.length,
    drawn.length, (cv && cv._tmGrouped) || 0, total, locale].join('|');
  if (alt._key !== altKey) {
    alt._key = altKey;
    alt.textContent = '';
    list.slice(0, 40).forEach(function (r) {
      var name = r.other ? tmOtherLabel(r) : (r.node.name || '') + (r.node.is_dir ? '\\' : '');
      var size = r.other ? r.value : r.node.size;
      var li = el('li', null, name + ' — ' + fmtBytes(size) + ' (' +
        fmtPct((size / total) * 100) + ')' + (r.path ? ' · ' + r.path : ''));
      alt.appendChild(li);
    });
  }
  if (desc) {
    var top = S.tmTop.slice().sort(function (a, b) { return b.w * b.h - a.w * a.h; })[0] ||
      list.filter(function (r) { return !r.other; })[0];
    var nextDesc;
    if (!top && S.focus && S.focus.errors) {
      nextDesc = xlate('estate-cant-read', 'Could not read this folder') + '. ' + nodeErrText(S.focus.errors);
    } else if (focusLine) {
      nextDesc = focusLine + '.' + (pick.path ? ' ' + pick.path : '');
    } else {
      nextDesc = viewDesc +
        (top ? xlatef('tm-desc-largest', [top.node.name, fmtPct(top.share)]) : xlate('tm-desc-largest-none', '. No block large enough to rank yet')) +
        xlate('tm-aria-hint-out', '. Use Tab to reach the chart, arrow keys to move, Enter to zoom into a folder, Space to select it and Escape to zoom out.');
    }
    // A redraw must not re-announce an unchanged live region.
    if (desc.textContent !== nextDesc) desc.textContent = nextDesc;
  }
  // The focusable wrapper carries the interactive label and hints; the
  // canvas inside keeps a stable view-level alternative for role="img".
  if (cv) cv.setAttribute('aria-label', viewDesc);
  var host = wrap || cv;
  if (host) {
    host.setAttribute('aria-label', focusLine
      ? xlatef('tm-aria-focus', [tmKindWord(), tmPickWord(), focusLine])
      : viewDesc + xlate('tm-aria-hint', '. Use Tab to reach the chart, arrow keys to move, Enter to zoom into a folder, Space to select it.'));
  }
}

// One honest name per view, reused by the live region, the canvas label and
// the meta line: pie charts say so, isometric and cushioned blocks say so.
function tmKindWord() {
  if (S.tmMode === 'rings') return xlate('tm-kind-rings', 'Ring chart');
  if (S.tmMode === 'pie') return (S.tm && cvHasSlices()) ? xlate('tm-kind-pie', 'Pie chart') : xlate('tm-kind-bar', 'Bar list');
  if (S.tmMode === 'iso') return xlate('tm-kind-iso', 'Isometric treemap');
  if (S.tmMode === 'cushion') return xlate('tm-kind-cushion', 'Cushioned treemap');
  return xlate('pane-treemap', 'Treemap');
}
function tmUnitWord(n) {
  if (S.tmMode === 'pie' || S.tmMode === 'rings')
    return cvHasSlices() ? xlatef('tm-unit-slices', [n], '{0|slice|slices}') : xlatef('tm-unit-rows', [n], '{0|row|rows}');
  if (S.tmMode === 'iso') return xlatef('tm-unit-blocks', [n], '{0|block|blocks}');
  return xlatef('tm-unit-tiles', [n], '{0|tile|tiles}');
}
function cvHasSlices() {
  var cv = $('treemap');
  return !!(cv && cv._slices && cv._slices.length);
}

function tmHit(x, y) {
  var cv = $('treemap');
  var rects = (cv._hit || cv._rects || []);
  var best = null, bestArea = Infinity;
  for (var i = 0; i < rects.length; i++) {
    var r = rects[i];
    if (x >= r.x && x <= r.x + r.w && y >= r.y && y <= r.y + r.h) {
      var area = r.w * r.h;
      if (area < bestArea) { bestArea = area; best = r; }
    }
  }
  // Wedges sit on top of the legend's empty half, so test them first and
  // resolve wall bands back to the block they belong to.
  var slices = cv._slices || [];
  for (var j = 0; j < slices.length; j++) {
    if (pieSliceHit(slices[j], x, y)) return slices[j];
  }
  if (best && best.hit) return best.hit;
  return best;
}

function tmHover(ev) {
  var cv = $('treemap');
  if (!cv || S.live || ctxOpen()) return;
  var r = cv.getBoundingClientRect();
  var x = ev.clientX - r.left, y = ev.clientY - r.top;
  var hit = tmHit(x, y);
  var was = S.tmHover;
  if (!hit) {
    hideRichTip();
    S.tmHover = null;
    layout(cv).cursor = tmHubHit(ev) && S.tmRoot > 0 ? 'zoom-out' : 'default';
    if (was && S.tmMode === 'rings') scheduleTreemap();
    return;
  }
  if (S.tmMode === 'rings' && (!was || was.path !== hit.path || was.value !== hit.value)) scheduleTreemap();
  layout(cv).cursor = hit.other ? 'help' : (hit.node.is_dir ? 'zoom-in' : 'pointer');
  S.tmHover = hit;
  // The tooltip hangs off the pointer, not the tile: a full-width tile would
  // otherwise push its own description off the bottom of the chart.
  var at = { left: ev.clientX, top: ev.clientY, bottom: ev.clientY, right: ev.clientX };
  var spec = hit.other ? tipSpecForOther(hit) : tipSpecForNode(hit.node, hit.path);
  if (hit.share !== undefined && hit.share !== null) spec.pct = hit.share;
  showRichTip(spec, at);
}

// One sentence for both #tm-desc (role=status, announces focus changes) and
// the canvas aria-label (re-read when a screen reader revisits the image).
// Returns '' for a node with no label so nothing meaningless is announced.
function tmFocusLine(rec) {
  if (!rec) return '';
  var name = rec.other ? tmOtherLabel(rec) : (rec.node && rec.node.name ? rec.node.name : '');
  if (!name) return '';
  var size = rec.other ? rec.value : rec.node.size;
  return xlatef('tm-focus-line', [name, fmtBytes(size), fmtPct(rec.share)]);
}

function tmPickWord() {
  return (S.tmPick >= 0 && S.tmSelected === S.tmPick) ? xlate('tm-pick-selected', 'selected') : xlate('tm-pick-focused', 'focused on');
}

function tmSpeak(rec) {
  var line = tmFocusLine(rec);
  if (!line) return;
  var desc = $('tm-desc');
  if (desc) {
    var msg = line + '.' + (rec.path ? ' ' + rec.path : '');
    if (desc.textContent !== msg) desc.textContent = msg;
  }
  var host = $('tm-wrap') || $('treemap');
  if (host) host.setAttribute('aria-label', xlatef('tm-aria-focus', [tmKindWord(), tmPickWord(), line]));
}

function tableIndexOf(id) {
  var items = tableList.items || [];
  for (var i = 0; i < items.length; i++) if (items[i].id === id) return i;
  return -1;
}

function selectFromTreemap(hit) {
  if (!hit || hit.other) return;
  var item = S.byId[hit.node.id] || hit.node;
  // Depth-one tiles may not be direct children of the shown folder. In that
  // case select the top-level block they belong to so the table highlight is
  // always meaningful.
  var sel = item;
  var idx = tableIndexOf(item.id);
  if (idx < 0 && hit.top) { sel = hit.top.node; idx = tableIndexOf(sel.id); }
  selectRow(sel);
  if (idx >= 0) tableList.scrollToIndex(idx);
  // A wedge maps to its legend row; a block or row maps to itself.
  var pick = hit.slice ? hit.row : S.tmTop.indexOf(hit.top || hit);
  S.tmPick = pick >= 0 ? pick : 0;
  S.tmSelected = S.tmPick;
  tmSpeak(hit);
  scheduleTreemap();
}

function tmNeighbour(i, key) {
  var cur = S.tmTop[i];
  if (!cur) return 0;
  var cx = cur.x + cur.w / 2, cy = cur.y + cur.h / 2;
  var best = -1, bestScore = Infinity;
  for (var j = 0; j < S.tmTop.length; j++) {
    if (j === i) continue;
    var r = S.tmTop[j];
    var dx = (r.x + r.w / 2) - cx;
    var dy = (r.y + r.h / 2) - cy;
    var primary, perp;
    if (key === 'ArrowRight') { if (dx <= 0.5) continue; primary = dx; perp = Math.abs(dy); }
    else if (key === 'ArrowLeft') { if (dx >= -0.5) continue; primary = -dx; perp = Math.abs(dy); }
    else if (key === 'ArrowDown') { if (dy <= 0.5) continue; primary = dy; perp = Math.abs(dx); }
    else { if (dy >= -0.5) continue; primary = -dy; perp = Math.abs(dx); }
    var score = primary + perp * 1.7;
    if (score < bestScore) { bestScore = score; best = j; }
  }
  return best >= 0 ? best : i;
}

function tmKey(ev) {
  if (S.live) return;
  if (!S.tmTop.length) {
    if (ev.key === 'Escape') { tmUp(); ev.preventDefault(); }
    return;
  }
  var i = S.tmPick;
  var next = i;
  switch (ev.key) {
    case 'ArrowRight': case 'ArrowLeft': case 'ArrowDown': case 'ArrowUp':
      // Round charts have a next and a previous piece; blocks have sides.
      if (i < 0) next = 0;
      else if (S.tmMode === 'rings' || S.tmMode === 'pie') {
        var n = S.tmTop.length;
        next = (i + (ev.key === 'ArrowRight' || ev.key === 'ArrowDown' ? 1 : n - 1)) % n;
      } else next = tmNeighbour(i, ev.key);
      break;
    case 'Home': next = 0; break;
    case 'End': next = S.tmTop.length - 1; break;
    case 'Enter':
      if (i >= 0) {
        var pick = S.tmTop[i];
        if (pick.node.is_dir) {
          var name = pick.node.name || xlate('this-folder', 'this folder');
          drillTreemap(pick.node.id, pick);
          var desc = $('tm-desc');
          if (desc) desc.textContent = xlatef('tm-zoomed', [name], 'Zoomed into {0}. Escape or the Up button returns.');
        } else {
          selectFromTreemap(pick);
        }
        ev.preventDefault();
      }
      return;
    case ' ':
      if (i >= 0) { selectFromTreemap(S.tmTop[i]); ev.preventDefault(); }
      return;
    case 'Escape': tmUp(); ev.preventDefault(); return;
    default: return;
  }
  ev.preventDefault();
  S.tmPick = clamp(next, 0, S.tmTop.length - 1);
  S.tmSelected = -1;
  var hit = S.tmTop[S.tmPick];
  if (hit) {
    var idx = tableIndexOf(hit.node.id);
    selectRow(S.byId[hit.node.id] || hit.node);
    if (idx >= 0) tableList.scrollToIndex(idx);
    tmSpeak(hit);
  }
  scheduleTreemap();
}
