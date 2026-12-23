// Volundex page - the two long lists that only draw what is visible

// ------------------------------------------------------------ virtual list
function VirtualList(opts) {
  this.scroll = opts.scroll;
  this.canvas = opts.canvas;
  this.host = opts.host;
  this.rowH = opts.rowH;
  this.create = opts.create;
  this.fill = opts.fill;
  this.items = [];
  this.els = new Map();
  this.pool = [];
  this.pending = false;
  this.viewH = 0;
  var self = this;
  this.scroll.addEventListener('scroll', function () { self.schedule(); }, { passive: true });
  if (window.ResizeObserver) {
    this._ro = new ResizeObserver(function () {
      self.viewH = self.scroll.clientHeight;
      self.schedule();
    });
    this._ro.observe(this.scroll);
  }
  this.viewH = this.scroll.clientHeight;
}

VirtualList.prototype.setRowHeight = function (h) {
  if (this.rowH === h) return;
  this.rowH = h;
  this.reset();
};

VirtualList.prototype.reset = function () {
  this.host.textContent = '';
  this.els.clear();
  this.pool = [];
  this.schedule();
};

VirtualList.prototype.setItems = function (items) {
  this.items = items || [];
  var h = (this.items.length * this.rowH) + 'px';
  layout(this.canvas).height = h;
  // The rows themselves are absolutely positioned, so give the host a real
  // height as well: it makes the rendered list measurable and keeps any
  // future hit-testing honest about how many rows exist.
  layout(this.host).height = h;
  this.schedule();
};

VirtualList.prototype.schedule = function () {
  if (this.pending) return;
  this.pending = true;
  var self = this;
  requestAnimationFrame(function () {
    self.pending = false;
    self.render();
  });
};

VirtualList.prototype.render = function () {
  var n = this.items.length;
  var rowH = this.rowH;
  var vh = this.viewH || this.scroll.clientHeight || 200;
  var top = this.scroll.scrollTop;
  var first = Math.max(0, Math.floor(top / rowH) - 3);
  var last = Math.min(n, first + Math.ceil(vh / rowH) + 7);
  var self = this;

  this.els.forEach(function (node, idx) {
    if (idx < first || idx >= last) {
      layout(node).display = 'none';
      self.els.delete(idx);
      self.pool.push(node);
    }
  });

  for (var i = first; i < last; i++) {
    var node = this.els.get(i);
    if (!node) {
      node = this.pool.pop() || this.create();
      layout(node).display = '';
      layout(node).top = (i * rowH) + 'px';
      this.host.appendChild(node);
      this.els.set(i, node);
    }
    this.fill(node, this.items[i], i);
  }
};

VirtualList.prototype.scrollToIndex = function (idx) {
  if (idx < 0) return;
  var rowH = this.rowH;
  var top = idx * rowH;
  var st = this.scroll.scrollTop;
  var vh = this.scroll.clientHeight;
  if (top < st) this.scroll.scrollTop = top;
  else if (top + rowH > st + vh - 2) this.scroll.scrollTop = top + rowH - vh + 4;
  this.schedule();
};

var treeList = null;
var tableList = null;
var paneLeftOpen = null;   // effective visibility at the current width
var paneRightOpen = null;
var paneLeftPref = null;   // persisted user choice (null = viewport default)
var paneRightPref = null;
var dockPref = '';         // '', '0' expanded by the user, '1' collapsed

// ------------------------------------------------------------- tree rows
function makeTreeRow() {
  var r = el('div', 'trow');
  r.setAttribute('role', 'row');
  layout(r).position = 'absolute';
  layout(r).left = '0';
  layout(r).right = '0';

  var name = el('div', 'tc tname');
  name.setAttribute('role', 'gridcell');
  name.setAttribute('aria-colindex', '1');
  var indent = el('span', 'indent');
  var twist = el('span', 'twist');
  var label = el('span', 'tlabel');
  var errMark = el('span', 'badge b-e err-mark', '!');
  errMark.hidden = true;
  name.appendChild(indent);
  name.appendChild(twist);
  name.appendChild(label);
  name.appendChild(errMark);

  var size = el('div', 'tc num');
  size.setAttribute('role', 'gridcell');
  size.setAttribute('aria-colindex', '2');

  var share = el('div', 'tc tshare');
  share.setAttribute('role', 'gridcell');
  share.setAttribute('aria-colindex', '3');
  var bar = el('span', 'bar');
  var fill = el('i');
  bar.appendChild(fill);
  var pct = el('span', 'pctv num');
  share.appendChild(bar);
  share.appendChild(pct);

  r.appendChild(name);
  r.appendChild(size);
  r.appendChild(share);
  r._cells = { indent: indent, twist: twist, label: label, size: size, bar: fill, pct: pct, errMark: errMark };
  return r;
}

function fillTreeRow(r, row, idx) {
  var n = row.node;
  r.id = 'tr-' + n.id;
  r.dataset.id = n.id;
  r.dataset.idx = idx;
  var full = pathOfNode(n);
  var nerr = n.errors || 0;
  r.className = 'trow' + (idx % 2 ? ' alt' : '') + (n.id === S.treeSel ? ' sel' : '') +
    (nerr > 0 ? ' has-err' : '') + hlClassFor(n, full);
  r.setAttribute('aria-level', String(row.depth + 1));
  r.setAttribute('aria-rowindex', String(idx + 2));
  r.setAttribute('aria-selected', n.id === S.treeSel ? 'true' : 'false');
  if (n.is_dir) r.setAttribute('aria-expanded', S.expanded[n.id] ? 'true' : 'false');
  else r.removeAttribute('aria-expanded');

  var c = r._cells;
  layout(c.indent).width = (Math.min(row.depth, 16) * 11) + 'px';
  c.twist.className = 'twist' + (S.expanded[n.id] ? ' open' : '');
  setTxt(c.label, n.name || xlate('root-label', '(root)'));
  r.title = nerr > 0 ? full + ' — ' + nodeErrText(nerr) : full;
  c.label.title = r.title;
  renderErrorMark(c.errMark, nerr);
  c.size.title = fmtBytes(n.size);
  c.pct.title = xlate('tip-share-scan', 'Share of the whole scan');

  var total = S.rootSize || 1;
  var pct = total ? (n.size / total) * 100 : 0;
  setTxt(c.size, fmtBytes(n.size));
  setTxt(c.pct, pct > 0 && pct < 0.1 ? '<0.1%' : pct.toFixed(1) + '%');
  var w = Math.max(0, Math.min(100, pct));
  layout(c.bar).width = w.toFixed(2) + '%';
  layout(c.bar).setProperty('--s', w.toFixed(0));
}

// ------------------------------------------------------------ table rows
// Every column is always rendered. A narrow pane scrolls the table
// horizontally inside #ct-scroll (with the Name column pinned by CSS)
// instead of silently dropping data columns, because seeing every field is
// the point of a disk analyser. Two stay conditional: Owner appears only
// once the API has resolved owners and Est. cost only once a price is set.
function colReady(c) {
  if (c.need === 'owner') return !!S.hasOwner;
  if (c.need === 'cost') return S.price > 0;
  return true;
}

// The user's column choice sits on top of the "worth a slot" test: Name is
// never offered in the chooser, so it cannot be hidden.
function colChosen(c) {
  return c.key === 'name' || S.colVis[c.key] !== false;
}

function complexRank() {
  var r = COMPLEXITY_RANK[S.complexity];
  return r === undefined ? 1 : r;
}

// A column exists only at or above its complexity level. This is the one
// place the level touches the table: column count, header, row cells and
// aria-colcount all come from this list.
function colAtLevel(c) {
  return (c.level === undefined ? 0 : c.level) <= complexRank();
}

function wantedCols() {
  return COLS.filter(function (c) { return colAtLevel(c) && colReady(c) && colChosen(c); });
}
function visibleCols() {
  return wantedCols().filter(function (c) { return !S.colDrop[c.key]; });
}

// Makes the columns fit the pane: first they give up spare width, then the
// least needed ones go, so that nothing hides behind a scrollbar nobody sees.
// Someone who set a width by hand is in charge: then the table scrolls.
var NAME_MIN = 150;
// The room a heading needs in the language on screen, with its padding and
// the sort arrow: a column is never narrower than its own name. The date
// column has to hold a long date in the bold of a large folder as well.
var headPen = null, headW = {};
function headWidth(c) {
  var k = locale + '|' + c.key;
  if (headW[k] === undefined) {
    if (!headPen) headPen = document.createElement('canvas').getContext('2d');
    headPen.font = '600 ' + getComputedStyle($('ct-head')).fontSize + ' ' + getComputedStyle($('ct-head')).fontFamily;
    headW[k] = Math.ceil(headPen.measureText(xlate(COL_I18N[c.key] || c.key, c.label)).width) + 30;
    if (c.key === 'mtime') {
      headPen.font = '650 ' + getComputedStyle(document.documentElement).getPropertyValue('--fs-label') + ' ' + getComputedStyle($('ct-head')).fontFamily;
      headW[k] = Math.max(headW[k], Math.ceil(headPen.measureText(fmtDate(new Date(2028, 11, 28, 22, 58).getTime() / 1000)).width) + 24);
    }
  }
  return Math.max(c.min, headW[k]);
}
var DROP_ORDER = ['flags', 'attrs', 'cost', 'owner', 'dirs', 'alloc', 'files', 'pct', 'mtime'];
function fitCols(avail) {
  S.colDrop = {};
  S.colFit = {};
  if (Object.keys(S.colW).length) return;
  var cols = wantedCols().filter(function (c) { return c.key !== 'name'; });
  var room = avail - NAME_MIN;
  var least = cols.reduce(function (s, c) { return s + headWidth(c); }, 0);
  DROP_ORDER.forEach(function (key) {
    var c = cols.filter(function (x) { return x.key === key; })[0];
    if (!c || least <= room) return;
    S.colDrop[key] = true;
    least -= headWidth(c);
    cols.splice(cols.indexOf(c), 1);
  });
  var full = cols.reduce(function (s, c) { return s + Math.max(c.width, headWidth(c)); }, 0);
  var share = full > least ? Math.max(0, Math.min(1, (room - least) / (full - least))) : 1;
  cols.forEach(function (c) { S.colFit[c.key] = Math.floor(headWidth(c) + Math.max(0, c.width - headWidth(c)) * share); });
}

function makeTableRow() {
  var r = el('div', 'dt-row');
  r.setAttribute('role', 'row');
  layout(r).position = 'absolute';
  layout(r).left = '0';
  // Width follows the total column width (--tw), not the pane: when the
  // grid is wider than #ct-scroll the row must span every column so the
  // zebra/selection background and hit area stay whole while scrolling.
  layout(r).width = 'var(--tw, 100%)';
  var cells = {};

  visibleCols().forEach(function (col, ci) {
    var td = el('div', 'td ' + col.cls + (col.num ? ' num' : ''));
    td.setAttribute('role', 'gridcell');
    td.setAttribute('aria-colindex', String(ci + 1));
    td.dataset.col = col.key;
    if (col.key === 'name') {
      td.classList.add('td-name', 'pinned');
      var lbl = el('span', 'lbl');
      td.appendChild(lbl);
      // Shown only when the node could not be read; 0 B alone would lie.
      var nameErr = el('span', 'badge b-e err-mark', '!');
      nameErr.hidden = true;
      td.appendChild(nameErr);
      cells.name = lbl;
      cells.nameTd = td;
      cells.errMark = nameErr;
    } else if (col.key === 'pct') {
      td.classList.add('pct');
      var track = el('span', 'pcttrack');
      var fill = el('i');
      track.appendChild(fill);
      var pv = el('span', 'pctv');
      td.appendChild(track);
      td.appendChild(pv);
      cells.pct = pv;
      cells.pctFill = fill;
    } else if (col.key === 'attrs') {
      td.classList.add('attrs');
      var dirTag = el('span', 'attrs-dir', 'dir');
      dirTag.title = xlate('tip-folder', 'Folder');
      dirTag.hidden = true;
      td.appendChild(dirTag);
      var badges = {};
      [['c', NF_COMPRESSED, 'flag-compressed', 'Compressed'], ['s', NF_SPARSE, 'flag-sparse', 'Sparse'], ['h', NF_HIDDEN, 'flag-hidden', 'Hidden']].forEach(function (b) {
        var bd = el('span', 'badge b-' + b[0], b[0].toUpperCase());
        bd.title = xlate(b[2], b[3]);
        bd.hidden = true;
        td.appendChild(bd);
        badges[b[0]] = bd;
      });
      var none = el('span', 'attrs-none', '—');
      none.title = xlate('tip-no-attrs', 'No compressed, sparse or hidden attribute');
      td.appendChild(none);
      cells.badges = badges;
      cells.attrsNone = none;
      cells.attrsDir = dirTag;
      cells.attrsTd = td;
    } else {
      td.textContent = '';
      cells[col.key] = td;
    }
    r.appendChild(td);
  });

  r._cells = cells;
  return r;
}

function fillTableRow(r, item, idx) {
  r.id = 'ctr-' + item.id;
  r.dataset.id = item.id;
  r.dataset.idx = idx;
  var rowPath = rowPathOf(item);
  var rowErrs = item.errors || 0;
  r.className = 'dt-row' + (idx % 2 ? ' alt' : '') +
    (item.id === S.rowSelId ? ' sel' : '') +
    (item.is_dir ? ' is-dir' : '') +
    (rowErrs > 0 ? ' has-err' : '') +
    hlClassFor(item, rowPath);
  r.setAttribute('aria-rowindex', String(idx + 2));
  r.setAttribute('aria-selected', item.id === S.rowSelId ? 'true' : 'false');
  r.title = rowErrs > 0 ? rowPath + ' — ' + nodeErrText(rowErrs) : rowPath;

  var c = r._cells;
  var label = item._disp || item.name || '';
  setTxt(c.name, label);
  c.nameTd.classList.toggle('dir', !!item.is_dir);
  renderErrorMark(c.errMark, rowErrs);

  // Size is either the absolute value or the change since the reference
  // scan. Everything else in the row keeps describing the current scan.
  paintSizeCell(c.size, item);
  setTxt(c.alloc, item.alloc === undefined ? '—' : fmtBytes(item.alloc));
  if (c.cost) {
    var cbytes = item.alloc !== undefined && item.alloc !== null ? item.alloc : item.size;
    if (S.price > 0 && cbytes !== undefined && cbytes !== null) {
      var cv = costOf(cbytes);
      setTxt(c.cost, fmtMoney(cv));
      c.cost.title = xlatef('tip-cost-estimate', [fmtInt(cbytes), fmtMoney(S.price), fmtMoney(cv)],
        'Estimate — {0} allocated bytes × {1}/GB (1 GB = 10⁹ bytes) = {2}. Not a bill.');
    } else {
      setTxt(c.cost, '—');
      c.cost.title = xlate('tip-cost-set-price', 'Set a price per GB in the toolbar to estimate cost');
    }
  }
  setTxt(c.files, item.is_dir ? fmtInt(item.files) : '—');
  setTxt(c.dirs, item.is_dir ? fmtInt(item.dirs) : '—');
  setTxt(c.mtime, fmtDate(item.mtime));
  setTxt(c.owner, item.owner ? item.owner : '—');

  // Every cell can truncate; each one carries its full value as a title so
  // nothing is lost. The name cell prefers the absolute path.
  c.nameTd.title = r.title;
  if (c.alloc) c.alloc.title = item.alloc === undefined
    ? xlate('tip-alloc-unknown', 'Allocated size unknown')
    : xlatef('tip-alloc-bytes', [fmtInt(item.alloc)], '{0} bytes allocated');
  if (c.files) c.files.title = item.is_dir
    ? xlatef('tip-files-count', [fmtInt(item.files)], '{0} files')
    : xlate('tip-files-dirs-only', 'Files are only counted for folders');
  if (c.dirs) c.dirs.title = item.is_dir
    ? xlatef('tip-folders-count', [fmtInt(item.dirs)], '{0} folders')
    : xlate('tip-folders-dirs-only', 'Folders are only counted for folders');
  if (c.mtime) c.mtime.title = item.mtime ? fmtDateFull(item.mtime) : xlate('tip-modified-unknown', 'Modified time unknown');
  if (c.owner) c.owner.title = item.owner || xlate('tip-owner-unknown', 'Owner unknown');

  var pct = item._pct;
  if (pct === undefined || pct === null) pct = 0;
  // Both cells belong to the optional % of parent column, which the column
  // chooser can hide; a hidden column has no cell object at all.
  if (c.pct) {
    setTxt(c.pct, fmtPct(pct));
    c.pct.title = xlatef('tip-pct-folder', [fmtPct(pct)], '{0} of the current folder');
  }
  if (c.pctFill) {
    layout(c.pctFill).width = clamp(pct, 0, 100).toFixed(2) + '%';
    layout(c.pctFill).setProperty('--s', clamp(pct, 0, 100).toFixed(0));
  }

  if (c.badges) {
    var f = item.flags || 0;
    var on = !!(f & NF_COMPRESSED), sp = !!(f & NF_SPARSE), hi = !!(f & NF_HIDDEN);
    var isDir = !!item.is_dir;
    c.badges.c.hidden = !on;
    c.badges.s.hidden = !sp;
    c.badges.h.hidden = !hi;
    if (c.attrsDir) c.attrsDir.hidden = !isDir;
    var names = [];
    if (on) names.push(xlate('flag-compressed', 'Compressed'));
    if (sp) names.push(xlate('flag-sparse', 'Sparse'));
    if (hi) names.push(xlate('flag-hidden', 'Hidden'));
    // A folder with no special flags now reads "dir" instead of a bare dash:
    // the dash is reserved for files, where "none" is the actual answer.
    c.attrsNone.hidden = isDir || names.length > 0;
    c.attrsNone.title = isDir ? '' : xlate('tip-no-attrs', 'No compressed, sparse or hidden attribute');
    c.attrsTd.title = names.length
      ? names.join(' · ')
      : (isDir ? xlate('tip-folder-attrs', 'Folder — no compressed, sparse or hidden attribute')
               : xlate('tip-no-attrs', 'No compressed, sparse or hidden attribute'));
  }

  // Expert column: the raw flag word, so a bug report can quote the number
  // the API actually sent instead of the badges it was translated into.
  if (c.flags) {
    var rf = item.flags || 0;
    setTxt(c.flags, flagsHex(rf));
    c.flags.title = flagsHex(rf) + ' — ' + (flagNames(item).join(', ') || xlate('tip-no-flags', 'no attributes'));
  }
}
