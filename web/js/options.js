// Volundex page - groups, cost, filters, highlighting, size changes

// ======================================================= file-type groups
// Seven buckets are the analyser's vocabulary and the mapping is editable:
// every extension belongs to exactly one bucket, the table is persisted in
// localStorage, and anything unlisted - plus every name with no suffix -
// counts as Other.
function groupLabel(g) {
  var k = 'group-' + (g && g.key ? g.key : 'other');
  return xlate(k, (g && g.label) || '');
}
var GROUP_DEFAULTS = [
  { key: 'images', label: 'Images', swatch: '#3f7fe8', exts: ['.jpg', '.jpeg', '.png', '.gif', '.bmp', '.webp', '.tif', '.tiff', '.svg', '.heic', '.heif', '.avif', '.ico', '.psd', '.raw', '.cr2', '.nef', '.arw', '.dng', '.jxl'] },
  { key: 'video', label: 'Video', swatch: '#a955c4', exts: ['.mp4', '.mkv', '.avi', '.mov', '.wmv', '.webm', '.m4v', '.mpg', '.mpeg', '.flv', '.m2ts', '.ts', '.3gp', '.vob', '.ogv'] },
  { key: 'audio', label: 'Audio', swatch: '#1f9184', exts: ['.mp3', '.wav', '.flac', '.aac', '.ogg', '.opus', '.wma', '.m4a', '.aiff', '.aif', '.mid', '.midi', '.ape', '.dsf'] },
  { key: 'documents', label: 'Documents', swatch: '#9a6b12', exts: ['.pdf', '.doc', '.docx', '.xls', '.xlsx', '.ppt', '.pptx', '.odt', '.ods', '.odp', '.rtf', '.txt', '.md', '.csv', '.epub', '.pages', '.numbers', '.key', '.one', '.vsd', '.vsdx'] },
  { key: 'archives', label: 'Archives', swatch: '#b85a33', exts: ['.zip', '.rar', '.7z', '.tar', '.gz', '.tgz', '.bz2', '.xz', '.zst', '.iso', '.cab', '.msi', '.jar', '.war', '.volundex', '.img', '.vhd', '.vhdx'] },
  { key: 'code', label: 'Code', swatch: '#6b7be0', exts: ['.js', '.mjs', '.cjs', '.ts', '.tsx', '.jsx', '.c', '.h', '.cc', '.cpp', '.cxx', '.hpp', '.hh', '.cs', '.java', '.py', '.rb', '.go', '.rs', '.php', '.swift', '.kt', '.kts', '.scala', '.lua', '.pl', '.sql', '.sh', '.bash', '.zsh', '.ps1', '.bat', '.cmd', '.html', '.htm', '.css', '.scss', '.sass', '.less', '.json', '.xml', '.yaml', '.yml', '.toml', '.ini', '.cfg', '.conf', '.gradle', '.cmake', '.mk', '.patch', '.diff'] },
  { key: 'other', label: 'Other', swatch: '#5f6b78', exts: [] }
];

function normExt(v) {
  var s = String(v === undefined || v === null ? '' : v).trim().toLowerCase();
  if (!s) return '';
  if (s.charAt(0) !== '.') s = '.' + s;
  return s === '.' ? '' : s;
}

// The stored table is untrusted input: it is rebuilt over the seven known
// buckets in a fixed order, so a hand-edited or older value cannot invent a
// bucket or lose one.
function loadGroupTable() {
  var raw = storeGet('volundex.groups.v1', '');
  var stored = null;
  if (raw) {
    try { var v = JSON.parse(raw); if (v && v.length) stored = v; } catch (e) { stored = null; }
  }
  var out = [];
  GROUP_DEFAULTS.forEach(function (d) {
    var src = null;
    if (stored) {
      for (var i = 0; i < stored.length; i++) {
        if (stored[i] && stored[i].key === d.key) { src = stored[i]; break; }
      }
    }
    var exts = [];
    if (src && src.exts && src.exts.length) {
      for (var k = 0; k < src.exts.length; k++) {
        var e = normExt(src.exts[k]);
        if (e && exts.indexOf(e) < 0) exts.push(e);
      }
    } else {
      exts = d.exts.slice();
    }
    out.push({ key: d.key, label: d.label, swatch: d.swatch, exts: exts });
  });
  S.groups = out;
  buildGroupIndex();
}

function saveGroupTable() {
  storeSet('volundex.groups.v1', JSON.stringify(S.groups.map(function (g) {
    return { key: g.key, exts: g.exts };
  })));
}

// Later groups win, so a duplicate extension resolves to the group listed
// furthest down the table - the same rule the editor explains.
function buildGroupIndex() {
  var idx = {};
  S.groups.forEach(function (g) {
    if (g.key === 'other') return;                 // Other is the catch-all
    for (var i = 0; i < g.exts.length; i++) idx[g.exts[i]] = g.key;
  });
  S.extGroup = idx;
}

function groupByKey(key) {
  for (var i = 0; i < S.groups.length; i++) if (S.groups[i].key === key) return S.groups[i];
  return null;
}

function groupOfExt(ext) { return S.extGroup[ext] || 'other'; }

// Same suffix rule as the server's by_extension(): the last dot decides; a
// leading dot, a trailing dot, a separator after the dot or a suffix longer
// than 12 bytes all mean "no extension".
function extOfName(name) {
  var s = String(name === undefined || name === null ? '' : name);
  var dot = s.lastIndexOf('.');
  if (dot <= 0 || dot + 1 >= s.length) return '';
  var e = s.slice(dot);
  if (e.indexOf('\\') >= 0 || e.indexOf('/') >= 0) return '';
  if (e.length > 12) return '';
  return e.toLowerCase();
}

// ------------------------------------------------------------------ cost
// Storage is sold per decimal GB, so the estimate is price x allocated bytes
// / 1e9. It is labelled "Est." everywhere because it ignores RAID overhead,
// snapshots, dedupe, VAT and everything else a bill contains.
function costOf(bytes) {
  if (!(S.price > 0)) return 0;
  return (bytes || 0) / 1e9 * S.price;
}

function fmtMoney(v) {
  var sym = S.currency || '$';
  if (!(v > 0)) return '—';
  var dec = ensureFmt().dec;
  if (v < 0.01) return '<' + sym + dec.format(0.01);
  if (v >= 1000) return sym + ensureFmt().int.format(Math.round(v));
  return sym + dec.format(v);
}

// --------------------------------------------------------------- filters
function filterActive() {
  return !!(S.filters.group || S.filters.hideEmpty || S.filters.minSize > 0);
}

function describeFilters() {
  var bits = [];
  if (S.filters.group) {
    var g = groupByKey(S.filters.group);
    bits.push(xlatef('flt-desc-group', [g ? groupLabel(g) : S.filters.group], 'the {0} filter'));
  }
  if (S.filters.hideEmpty) bits.push(xlate('flt-desc-hideempty', 'hide empty folders'));
  if (S.filters.minSize > 0) bits.push(xlatef('flt-desc-minsize', [fmtBytes(S.filters.minSize)], 'the {0} minimum'));
  return bits.join(xlate('flt-join-and', ' and '));
}

// Applied to the row list before the virtual list sees it: the DOM stays
// bounded, and #ct-grid's aria-rowcount describes the filtered count.
function passesViewFilters(it) {
  if (S.filters.group) {
    if (it.is_dir) return false;                       // folders have no suffix
    if (groupOfExt(extOfName(it.name)) !== S.filters.group) return false;
  }
  if (S.filters.hideEmpty && it.is_dir && !((it.files || 0) > 0)) return false;
  if (S.filters.minSize > 0 && (it.size || 0) < S.filters.minSize) return false;
  return true;
}

function persistFilters() {
  storeSet('volundex.filters.v2', JSON.stringify(S.filters));
}

function updateFilterSummary() {
  var box = $('flt-summary');
  var btn = $('flt-clear');
  if (btn) btn.hidden = !filterActive();
  var sel = $('flt-group');
  if (sel && sel.value !== S.filters.group) sel.value = S.filters.group;
  if (!box) return;
  if (!filterActive()) { box.textContent = ''; box.title = ''; return; }
  var raw = S.view.rawCount || 0;
  var shown = S.view.items.length;
  var hidden = Math.max(0, raw - shown);
  var bits = [xlatef('flt-sum-rows', [fmtInt(shown), fmtInt(raw)], '{0} of {1} rows')];
  if (S.filters.group) {
    var g = groupByKey(S.filters.group);
    bits.push(xlatef('flt-sum-only', [g ? groupLabel(g) : S.filters.group], '{0} only'));
  }
  if (S.filters.hideEmpty) bits.push(xlate('flt-sum-empty', 'empties hidden'));
  if (S.filters.minSize > 0) bits.push('≥ ' + fmtBytes(S.filters.minSize));
  if (hidden > 0) bits.push(xlatef('flt-sum-hidden', [fmtInt(hidden)], '{0} hidden'));
  box.textContent = bits.join(' · ');
  box.title = xlatef('flt-sum-title', [box.textContent],
    bits.join(' · ') + ' — filters act on the rows on screen; the grid reports the filtered count.');
}

function fillGroupSelect() {
  var sel = $('flt-group');
  if (!sel) return;
  var cur = S.filters.group;
  sel.textContent = '';
  var opt = document.createElement('option');
  opt.value = '';
  opt.textContent = xlate('flt-all-types', 'all types');
  sel.appendChild(opt);
  S.groups.forEach(function (g) {
    var o = document.createElement('option');
    o.value = g.key;
    o.textContent = groupLabel(g);
    sel.appendChild(o);
  });
  sel.value = cur;
}

function setGroupFilter(key) {
  S.filters.group = (S.filters.group === key) ? '' : key;
  persistFilters();
  refreshTable();
  renderGroups();
}

function clearFilters() {
  S.filters = { group: '', hideEmpty: false, minSize: 0 };
  persistFilters();
  var cb = $('flt-hideempty');
  if (cb) cb.checked = false;
  var ms = $('flt-minsize');
  if (ms) {
    ms.value = '';
    setFieldError(ms, 'flt-minsize-err', '', ms.parentNode);
  }
  refreshTable();
  renderGroups();
}

// ======================================================= display options
// Three independent, persisted display rules live here plus the expand-by-rule
// commands for the tree. All of it paints or reshapes what is already
// rendered: no rule adds or removes a row, so aria-rowcount stays honest and
// the two virtual lists keep the DOM bounded.

// ------------------------------------------------------- highlight rules
//   bold — rows at or above a size threshold the user types
//   blue — compressed or sparse files
//   red  — a full path longer than 260 characters (MAX_PATH)
// The API's flag word is authoritative for compression. Some responses carry
// `alloc` and `size` but no NF_COMPRESSED/NF_SPARSE bit (the walker sets them
// only when the file system reports the attribute), so a file whose
// allocation is smaller than its logical size is treated as compressed too:
// it demonstrably occupies fewer bytes on disk than it reads. The legend says
// so, because that half of the rule is an inference rather than a flag.
function isCompressedItem(it) {
  var f = it.flags || 0;
  if (f & (NF_COMPRESSED | NF_SPARSE)) return true;
  if (it.is_dir) return false;                 // a folder total is a sum, not a file
  var a = it.alloc, s = it.size;
  return a !== undefined && a !== null && s !== undefined && s !== null && a > 0 && a < s;
}

function rowPathOf(it) {
  if (!it) return '';
  return it._path || it.path || pathOfNode(it) || '';
}

function hlClassFor(it, path) {
  var out = '';
  if (S.hl.big && S.hl.threshold > 0 && (it.size || 0) >= S.hl.threshold) out += ' hl-big';
  if (S.hl.compress && isCompressedItem(it)) out += ' hl-compress';
  if (S.hl.longPath && path && path.length > LONG_PATH_MAX) out += ' hl-long';
  return out;
}

function loadHighlightPrefs() {
  var raw = storeGet(HL_KEY, '');
  if (!raw) return;
  var v = null;
  try { v = JSON.parse(raw); } catch (e) { v = null; }
  if (!v || typeof v !== 'object') return;
  if (typeof v.big === 'boolean') S.hl.big = v.big;
  if (typeof v.compress === 'boolean') S.hl.compress = v.compress;
  if (typeof v.longPath === 'boolean') S.hl.longPath = v.longPath;
  var n = parseInt(v.threshold, 10);
  if (n > 0 && n <= 1e15) S.hl.threshold = n;
  if (typeof v.text === 'string' && v.text) S.hl.text = v.text;
  else S.hl.text = fmtBytes(S.hl.threshold);
}

function saveHighlightPrefs() {
  storeSet(HL_KEY, JSON.stringify({
    big: S.hl.big, compress: S.hl.compress, longPath: S.hl.longPath,
    threshold: S.hl.threshold, text: S.hl.text
  }));
}

function hlOnCount() {
  return (S.hl.big ? 1 : 0) + (S.hl.compress ? 1 : 0) + (S.hl.longPath ? 1 : 0);
}

function syncHighlight(full) {
  var b = $('hl-big'), c = $('hl-compress'), l = $('hl-long');
  if (b) b.setAttribute('aria-pressed', S.hl.big ? 'true' : 'false');
  if (c) c.setAttribute('aria-pressed', S.hl.compress ? 'true' : 'false');
  if (l) l.setAttribute('aria-pressed', S.hl.longPath ? 'true' : 'false');
  var val = $('hl-thresh-val');
  if (val) val.textContent = S.hl.text || fmtBytes(S.hl.threshold);
  var inp = $('hl-threshold');
  if (inp && document.activeElement !== inp) inp.value = S.hl.text || '';
  if (inp) inp.disabled = !S.hl.big;
  var note = $('hl-note');
  if (note) {
    var n = hlOnCount();
    note.textContent = n ? xlatef('hl-note-on', [n]) : xlate('hl-note-off', 'all rules off — nothing is painted');
    note.title = xlatef('tip-hl-note', [S.hl.text || fmtBytes(S.hl.threshold),
      S.hl.compress ? xlate('word-on', 'on') : xlate('word-off', 'off'),
      S.hl.longPath ? xlate('word-on', 'on') : xlate('word-off', 'off'),
      LONG_PATH_MAX],
      'Bold: rows ≥ {0}. Compressed/sparse: {1} — the flag word, or allocated < logical for a file. Long path: {2} — over {3} characters. The legend is the switch, and the choice survives a reload.');
  }
  var btn = $('hl-btn');
  if (btn) {
    btn.setAttribute('aria-expanded', $('hl-bar') && !$('hl-bar').hidden ? 'true' : 'false');
    btn.title = xlatef('tip-hl-btn', [hlOnCount()], 'Highlight rules and their legend — {0} of 3 on');
  }
  if (full) {
    refreshTable();
    if (S.ready) rebuildTree();
  }
}

function setHighlightRule(key) {
  if (key !== 'big' && key !== 'compress' && key !== 'longPath') return;
  S.hl[key] = !S.hl[key];
  saveHighlightPrefs();
  syncHighlight(true);
}

function setHighlightThreshold(text) {
  var n = parseSize(text);
  if (!(n > 0)) {
    toast(xlate('toast-bad-threshold', 'Threshold must be a size such as 500M, 1G or 1.5T'), 'bad');
    syncHighlight(false);
    return;
  }
  S.hl.threshold = n;
  S.hl.text = String(text || '').trim() || fmtBytes(n);
  saveHighlightPrefs();
  syncHighlight(true);
}

// --------------------------------------------------------- column chooser
// The choice is a set of hidden keys, so a column the API starts exposing
// later (owner, cost) still defaults to visible and the grid's aria-colcount
// follows visibleCols() on every rebuild.
function loadColVis() {
  var raw = storeGet(COL_KEY, '');
  if (!raw) return;
  var v = null;
  try { v = JSON.parse(raw); } catch (e) { v = null; }
  if (!v || typeof v !== 'object') return;
  var out = {};
  COLS.forEach(function (c) {
    if (c.key !== 'name' && v[c.key] === false) out[c.key] = false;
  });
  S.colVis = out;
}

function saveColVis() { storeSet(COL_KEY, JSON.stringify(S.colVis)); }

function buildColList() {
  var box = $('col-list');
  if (!box) return;
  box.textContent = '';
  COLS.forEach(function (col) {
    if (!colAtLevel(col)) return;
    var lab = el('label', 'chk tight');
    lab.title = colTitle(col.key) +
      (col.key === 'name' ? xlatef('col-always-shown', [''], '{0} — always shown') : '');
    var cb = document.createElement('input');
    cb.type = 'checkbox';
    cb.id = 'cv-' + col.key;
    cb.dataset.col = col.key;
    cb.checked = colChosen(col);
    cb.disabled = col.key === 'name';
    cb.addEventListener('change', function () { setColVisible(col.key, cb.checked); });
    lab.appendChild(cb);
    lab.appendChild(document.createTextNode(' ' + xlate(COL_I18N[col.key] || col.key, col.label)));
    box.appendChild(lab);
  });
  syncColList();
}

function syncColList() {
  var box = $('col-list');
  if (box) {
    var boxes = box.querySelectorAll('input[data-col]');
    for (var i = 0; i < boxes.length; i++) {
      var key = boxes[i].dataset.col;
      boxes[i].checked = colChosen({ key: key });
    }
  }
  var note = $('col-note');
  if (note) {
    var shown = visibleCols().length;
    var possible = COLS.filter(function (c) { return colAtLevel(c) && colReady(c); }).length;
    note.textContent = xlatef('col-note-count', [shown, possible], '{0} of {1} shown');
    note.title = xlatef('col-note-title', [shown],
      'The grid reports aria-colcount=' + shown +
      '. Name is always shown; a column the API has no data for (Owner, ' +
      'Est. cost) is only offered once that data exists.');
  }
  var btn = $('col-btn');
  if (btn) btn.title = xlatef('tip-col-btn', [visibleCols().length], 'Show or hide table columns — {0} shown');
}

function setColVisible(key, on) {
  if (!key || key === 'name') return;
  if (on) delete S.colVis[key];
  else S.colVis[key] = false;
  saveColVis();
  // A sort arrow on a hidden column cannot be seen, so a hidden sort key
  // falls back to the column the table already leans on.
  if (!on && S.sort.key === key) S.sort = { key: 'size', order: 'desc' };
  buildTableHead();
  refreshTable();
  syncColList();
}

function showAllCols() {
  S.colVis = {};
  saveColVis();
  buildTableHead();
  refreshTable();
  syncColList();
}

// One bar at a time: the two inline panels are both under the toolbar, and
// opening the second while the first is open would push the table down twice.
function setViewBar(id, open) {
  ['hl-bar', 'col-bar'].forEach(function (other) {
    var box = $(other);
    if (!box) return;
    var on = other === id ? !!open : false;
    box.hidden = !on;
    var btn = $(other === 'hl-bar' ? 'hl-btn' : 'col-btn');
    if (btn) btn.setAttribute('aria-expanded', on ? 'true' : 'false');
    if (on) {
      var first = box.querySelector('input:not([disabled]), button');
      if (first) first.focus();
    }
  });
  if (id === 'col-bar' && open) syncColList();
}

// ------------------------------------------------------------ Δ Size view
// "Show size changes instead of absolute values". The reference is the most
// recent *previous finished scan of the same folder still held in memory*:
// its /tree gives a path→size map (bounded to 40 000 nodes and 12 levels by
// the API), and the Size column subtracts it.
//
// /scans/{id}/history is consulted as well. It stores one record per CLI
// scan of a root, so when no second scan is in memory it can still prove a
// previous scan exists and give the folder total — but it holds no per-path
// values. That case is labelled instead of guessed: rows show — and the note
// reports the folder-level change.
function scanKey(p) {
  return String(p || '').replace(/[\\/]+$/, '').replace(/\//g, '\\').toLowerCase();
}

function findPrevScan() {
  var cur = S.scan || {};
  var key = scanKey(cur.path);
  if (!key) return null;
  var best = null;
  (S.recent || []).forEach(function (s) {
    if (!s || s.id === S.scanId || s.state !== 'done') return;
    if (scanKey(s.path) !== key) return;
    if (cur.started_unix && s.started_unix && s.started_unix > cur.started_unix) return;
    if (!best || (s.started_unix || 0) > (best.started_unix || 0)) best = s;
  });
  return best;
}

function deltaOf(it) {
  var d = S.delta;
  if (!S.delta.on || !d.ready || d.kind !== 'scan' || !d.map) return null;
  var p = scanKey(rowPathOf(it));
  if (!p) return null;
  if (Object.prototype.hasOwnProperty.call(d.map, p)) return (it.size || 0) - d.map[p];
  // Absent from the reference tree is not proof of "new": /tree caps each
  // folder at 64 children, so a row can simply be outside the sample.
  return null;
}

function fmtDelta(v) {
  if (v === null || v === undefined) return '—';
  if (v === 0) return '0 B';
  return (v > 0 ? '+' : '\u2212') + fmtBytes(Math.abs(v));
}

function paintSizeCell(td, item) {
  if (!td) return;
  td.classList.remove('d-up', 'd-down', 'd-flat', 'd-unknown');
  if (!S.delta.on) {
    setTxt(td, item.size === undefined ? '—' : fmtBytes(item.size));
    td.title = item.size === undefined
      ? xlate('tip-size-unknown', 'Size unknown')
      : xlatef('tip-size-bytes', [fmtInt(item.size)], '{0} bytes');
    return;
  }
  if (!S.delta.ready || S.delta.kind === 'loading') {
    setTxt(td, '…');
    td.classList.add('d-unknown');
    td.title = xlate('tip-delta-reading', 'Reading the previous scan…');
    return;
  }
  if (S.delta.kind === 'none') {
    setTxt(td, '—');
    td.classList.add('d-unknown');
    td.title = xlate('toast-no-prev-scan', 'No previous scan of this folder to compare against');
    return;
  }
  var dv = deltaOf(item);
  if (dv === null) {
    setTxt(td, '—');
    td.classList.add('d-unknown');
    td.title = S.delta.kind === 'history'
      ? xlate('delta-title-history-unknown', 'History stores the folder total per scan, not per-folder sizes — no row value to compare')
      : xlate('delta-title-sample', 'Not in the compared sample of the previous scan (64 children per folder, 40 000 nodes)');
    return;
  }
  setTxt(td, fmtDelta(dv));
  td.classList.add(dv > 0 ? 'd-up' : dv < 0 ? 'd-down' : 'd-flat');
  var was = (item.size || 0) - dv;
  td.title = (dv > 0 ? xlate('delta-grew', 'Grew by ') : dv < 0 ? xlate('delta-shrank', 'Shrank by ')
      : xlate('delta-unchanged', 'Unchanged — ')) +
    (dv === 0 ? '' : fmtBytes(Math.abs(dv)) + ': ') +
    fmtBytes(was) + ' → ' + fmtBytes(item.size || 0) +
    (S.delta.label ? xlatef('delta-since', [S.delta.label], ' since {0}') : '');
}

function deltaSourceLabel() {
  var d = S.delta;
  if (!d.ready) return '';
  if (d.kind === 'scan') return xlatef('delta-src-scan', [d.label], 'scan of {0}');
  if (d.kind === 'history') return xlatef('delta-src-history', [d.label], 'history point {0}');
  return '';
}

function syncDelta() {
  var btn = $('delta-btn');
  if (btn) {
    btn.setAttribute('aria-pressed', S.delta.on ? 'true' : 'false');
    btn.title = S.delta.on
      ? xlate('delta-btn-on', 'Showing size changes — click for absolute sizes')
      : xlate('delta-btn-off', 'Show size changes since the previous scan of this folder instead of absolute sizes');
  }
  var note = $('delta-note');
  if (!note) return;
  note.dataset.state = '';
  if (!S.delta.on) { note.textContent = ''; note.title = ''; return; }
  if (!S.ready) {
    note.textContent = xlate('delta-waiting', 'Δ waiting for a scan');
    note.title = xlate('tip-delta-needs-scan', 'The size-change view needs a finished scan before it can look for an earlier one');
    return;
  }
  if (S.delta.busy || S.delta.kind === 'loading') {
    note.textContent = xlate('delta-reading', 'Δ reading the previous scan…');
    note.title = xlate('tip-delta-asking', 'Asking /history and the scan list for a reference point');
    return;
  }
  if (S.delta.kind === 'scan') {
    note.textContent = xlatef('delta-vs', [S.delta.label], 'Δ vs {0}');
    note.title = xlatef('tip-delta-scan', [S.delta.label],
      'Size column shows the change since the previous scan of this folder ({0}), which is still in memory. Green = shrank, red = grew, a dash = outside the compared sample.');
    note.dataset.state = 'on';
    return;
  }
  if (S.delta.kind === 'history') {
    var d = (S.delta.rootTo || 0) - (S.delta.rootFrom || 0);
    note.textContent = xlatef('delta-folder', [fmtDelta(d)], 'Δ folder {0} · no per-row data');
    note.title = xlatef('tip-delta-history', [S.delta.label, fmtBytes(S.delta.rootFrom), fmtBytes(S.delta.rootTo)],
      'History has a previous record for this folder ({0}): {1} → {2}. History stores folder totals only, so the Size column cannot show a value per row. Scan this folder again to get per-row changes.');
    note.dataset.state = 'on';
    return;
  }
  note.textContent = xlate('delta-none', 'no previous scan');
  note.title = xlate('tip-delta-none', 'No earlier finished scan of this folder in memory, and no history record for it. Scan the folder again (or run `volundex scan` on it) and switch Δ Size back on to see growth and shrinkage.');
  note.dataset.state = 'none';
}

function setDelta(on, save) {
  S.delta.on = !!on;
  if (save !== false) storeSet(DELTA_KEY, S.delta.on ? '1' : '0');
  if (S.delta.on && S.ready && !S.delta.ready && !S.delta.busy) loadDeltaRef();
  // The Size header, its width and every pooled row change with the mode.
  buildTableHead();
  refreshTable();
  syncDelta();
  if (S.delta.on && S.delta.ready && S.delta.kind === 'none') {
    toast(xlate('toast-no-prev-scan', 'No previous scan of this folder to compare against'), 'bad');
  }
}

function loadDeltaRef() {
  if (!S.ready || !S.scanId) return;
  var gen = S.gen;
  S.delta.busy = true;
  S.delta.ready = false;
  S.delta.kind = 'loading';
  S.delta.map = null;
  syncDelta();
  apiGet('/scans/' + encodeURIComponent(S.scanId) + '/history?limit=50')
    .catch(function () { return []; })
    .then(function (hist) {
      if (gen !== S.gen) return;
      var pts = Array.isArray(hist) ? hist : [];
      var started = (S.scan && S.scan.started_unix) || 0;
      var prevPt = null;
      for (var i = pts.length - 1; i >= 0; i--) {
        var ts = (pts[i] && pts[i].ts) || 0;
        if (ts > 0 && (!started || ts <= started)) { prevPt = pts[i]; break; }
      }
      var ref = findPrevScan();
      if (ref) { loadPrevTree(ref, gen, prevPt); return; }
      S.delta.busy = false;
      S.delta.ready = true;
      if (prevPt) {
        S.delta.kind = 'history';
        S.delta.label = fmtDate(prevPt.ts);
        S.delta.ts = prevPt.ts || 0;
        S.delta.rootFrom = prevPt.size || 0;
        S.delta.rootTo = S.rootSize || 0;
      } else {
        S.delta.kind = 'none';
        S.delta.label = '';
        S.delta.ts = 0;
        S.delta.rootFrom = 0;
        S.delta.rootTo = 0;
      }
      syncDelta();
      if (S.delta.on) refreshTable();
    });
}

function loadPrevTree(ref, gen, prevPt) {
  apiFetch(API + '/scans/' + encodeURIComponent(ref.id) +
    '/tree?node=0&depth=' + FLAT_DEPTH + '&max_nodes=' + FLAT_LIMIT, { timeout: 60000 })
    .then(function (tree) {
      if (gen !== S.gen || !tree) return;
      var base = String(ref.path || '').replace(/[\\/]+$/, '');
      var map = {};
      var count = 0;
      (function walk(n, prefix, isRoot) {
        if (!n) return;
        // The response carries names, not paths. The reference scan's root
        // path is the one absolute prefix we have, so it seeds the walk and
        // every child is joined onto its parent's path.
        var path = isRoot ? (n.path || base || n.name || '') : joinPath(prefix, n.name || '');
        map[scanKey(path)] = n.size || 0;
        count++;
        var kids = n.children || [];
        for (var i = 0; i < kids.length; i++) walk(kids[i], path, false);
      })(tree, base, true);
      S.delta.busy = false;
      S.delta.ready = true;
      S.delta.kind = 'scan';
      S.delta.map = map;
      S.delta.label = ref.started_unix ? fmtDate(ref.started_unix) : xlate('previous-scan', 'previous scan');
      S.delta.ts = ref.started_unix || 0;
      S.delta.rootFrom = tree.size || 0;
      S.delta.rootTo = S.rootSize || 0;
      S.delta.nodes = count;
      syncDelta();
      if (S.delta.on) refreshTable();
    })
    .catch(function () {
      if (gen !== S.gen) return;
      S.delta.busy = false;
      S.delta.ready = true;
      if (prevPt && prevPt.ts) {
        S.delta.kind = 'history';
        S.delta.label = fmtDate(prevPt.ts);
        S.delta.ts = prevPt.ts || 0;
        S.delta.rootFrom = prevPt.size || 0;
        S.delta.rootTo = S.rootSize || 0;
      } else {
        S.delta.kind = 'none';
        S.delta.label = '';
      }
      syncDelta();
      if (S.delta.on) refreshTable();
      toast(xlate('toast-prev-scan-failed', 'Could not read the previous scan for comparison'), 'bad');
    });
}
