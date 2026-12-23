// Volundex page - breadcrumb, inspector, tooltips

// ------------------------------------------------------------------- crumb
function ancestorChain(node) {
  var chain = [];
  var cur = node;
  var guard = 0;
  chain.push(cur);
  while (guard++ < 128) {
    var p = S.parentOf[cur.id];
    if (p === undefined) break;
    var parent = S.byId[p];
    if (!parent) break;
    chain.push(parent);
    if (p === 0) break;
    cur = parent;
  }
  chain.reverse();
  return chain;
}

function renderCrumb() {
  var box = $('crumb');
  if (!box) return;
  box.textContent = '';
  if (!S.focus) return;
  var chain = ancestorChain(S.focus);
  if (!chain.length || chain[0].id !== 0) chain = [S.focus];
  chain.forEach(function (n, i) {
    if (i) box.appendChild(el('span', 'csep', '\\'));
    var b = el('button', 'cseg' + (i === chain.length - 1 ? ' last' : ''),
      n.id === 0 ? scanTabName(n.name, n.name || xlate('root-label', '(root)')) : n.name);
    b.type = 'button';
    b.title = n.path || pathOfNode(n);
    b.addEventListener('click', function () {
      if (S.focus && n.id === S.focus.id) return;
      selectTreeNode(n.id, { immediate: true });
    });
    box.appendChild(b);
  });
  box.title = S.focus.path || pathOfNode(S.focus);
}

// The treemap breadcrumb follows the drill root, not the table's folder, so
// zooming in the treemap never lies about what the canvas is showing.
function renderTmCrumb() {
  var box = $('tm-crumb'), up = $('tm-up');
  if (!box) return;
  box.textContent = '';
  var focusId = S.focus ? S.focus.id : -1;
  var rootId = S.tmRoot >= 0 ? S.tmRoot : focusId;
  var node = S.byId[rootId] || (S.focus && S.focus.id === rootId ? S.focus : null);
  if (up) up.title = (rootId >= 0 && rootId !== focusId) ? xlate('tm-up-title-zoom', 'Up one level in the treemap') : xlate('tm-up-title-parent', 'Parent folder');
  if (!node) return;
  var chain = ancestorChain(node);
  if (!chain.length || chain[0].id !== 0) chain = [node];
  var shown = chain;
  if (chain.length > 3) shown = [null].concat(chain.slice(-3));
  shown.forEach(function (n, i) {
    if (i) box.appendChild(el('span', 'csep', '/'));
    if (!n) {
      var dots = el('span', 'cseg dots', '…');
      dots.title = chain.slice(0, -3).map(function (m) { return m.name; }).join(' / ');
      box.appendChild(dots);
      return;
    }
    var last = i === shown.length - 1;
    var label = n.name || xlate('root-label', '(root)');
    if (n.id === 0) {
      // The scan root's name is its full path; the crumb needs the leaf.
      var parts = String(n.path || n.name || '').split(/[\\/]/).filter(Boolean);
      if (parts.length) label = parts[parts.length - 1];
    }
    var b = el('button', 'cseg' + (last ? ' last' : ''), label);
    b.type = 'button';
    b.title = xlatef(last ? 'tm-crumb-title-root' : 'tm-crumb-title-zoom', [n.path || pathOfNode(n)],
      (n.path || pathOfNode(n)) + (last ? ' — treemap root' : ' — zoom the treemap to this folder'));
    if (last) b.setAttribute('aria-current', 'location');
    b.addEventListener('click', function () {
      if (n.id === rootId) return;
      drillTreemap(n.id, null);
    });
    box.appendChild(b);
  });
  box.title = xlatef('tm-crumb-title-root', [node.path || pathOfNode(node)],
    (node.path || pathOfNode(node)) + ' — treemap root');
}

// --------------------------------------------------------------- inspector
function renderInspector() {
  var n = S.rowSel || S.focus;
  var kind = $('insp-kind'), path = $('insp-path');
  if (!kind || !path) return;
  if (!n) {
    kind.textContent = xlate('insp-no-selection', 'No selection');
    path.textContent = '—';
    ['insp-size', 'insp-alloc', 'insp-share', 'insp-files', 'insp-dirs', 'insp-mtime'].forEach(function (id) {
      $(id).textContent = '—';
    });
    $('insp-flags').textContent = '';
    $('insp-open').disabled = true;
    $('insp-up').disabled = true;
    syncDeleteButton();
    return;
  }

  var full = n.path || pathOfNode(n);
  kind.textContent = n.is_dir ? (n.id === 0 ? xlate('insp-kind-root', 'Scan root') : xlate('folder', 'Folder')) : xlate('file', 'File');
  path.textContent = full || '—';
  path.title = full || '';
  $('insp-size').textContent = fmtBytes(n.size);
  $('insp-alloc').textContent = fmtBytes(n.alloc);
  // The root is always 100% of the scan even before a child page fills
  // rootSize; files fall back to the scan result when the /children parent
  // payload did not carry them. Both values also carry a full tooltip.
  var rootTotal = S.rootSize || (S.scan && S.scan.result && S.scan.result.size) || 0;
  var share = n.id === 0 ? 100 : (rootTotal ? (n.size / rootTotal) * 100 : 0);
  var files = n.files;
  if (n.is_dir && (files === undefined || files === null) && n.id === 0 && S.scan) {
    if (S.scan.result && S.scan.result.files !== undefined) files = S.scan.result.files;
    else if (S.scan.files !== undefined) files = S.scan.files;
  }
  $('insp-share').textContent = fmtPct(share);
  $('insp-share').title = rootTotal
    ? xlatef('tip-insp-share-bytes', [fmtInt(n.size), fmtInt(rootTotal)], '{0} of {1} bytes in this scan')
    : xlate('tip-insp-share-total', 'Share of the scan total');
  $('insp-files').textContent = n.is_dir ? fmtInt(files === undefined || files === null ? 0 : files) : '—';
  $('insp-files').title = n.is_dir
    ? xlatef('tip-insp-files', [fmtInt(files || 0)], '{0} files in this folder tree') : '';
  $('insp-dirs').textContent = n.is_dir ? fmtInt(n.dirs === undefined || n.dirs === null ? 0 : n.dirs) : '—';
  $('insp-mtime').textContent = fmtDate(n.mtime);
  $('insp-mtime').title = n.mtime ? fmtDateFull(n.mtime) : '';
  $('insp-newest-row').hidden = !(n.is_dir && n.newest);
  $('insp-newest').textContent = n.newest ? fmtDate(n.newest) : '—';
  $('insp-newest').title = n.newest ? fmtDateFull(n.newest) + ' — ' + xlate('tip-newest', 'Date of the most recently changed file in this folder and everything below it') : '';

  var fl = n.flags || 0;
  var flags = flagNames(n);
  var fb = $('insp-flags');
  fb.textContent = '';
  if (!flags.length) {
    fb.appendChild(el('span', 'flag neg', xlate('insp-no-attrs', 'no attributes')));
  } else {
    flags.forEach(function (f) { fb.appendChild(el('span', 'flag', f)); });
  }
  // Expert: the raw word next to the names, so the two can be compared.
  if (S.complexity === 'expert') {
    fb.appendChild(el('span', 'flag neg', flagsHex(fl)));
  }
  // A folder whose entries could not be read must say so here too: "0 B"
  // and "0 files" are not the whole truth.
  if ((n.errors || 0) > 0) {
    var errFlag = el('span', 'flag err-flag', nodeErrText(n.errors));
    errFlag.title = nodeErrText(n.errors);
    fb.appendChild(errFlag);
  }

  var parentId = S.parentOf[n.id];
  var canParent = parentId !== undefined && !!S.byId[parentId];
  $('insp-up').disabled = !canParent;
  $('insp-open').disabled = !(n.is_dir && S.focus && n.id !== S.focus.id);
  syncDeleteButton();
}

function updateStatus() {
  var sel = S.rowSel || S.focus;
  var box = $('status-sel');
  if (!box) return;
  if (!sel) { box.textContent = xlate('status-nothing-selected', 'Nothing selected'); return; }
  var name = sel.name || '';
  var size = fmtBytes(sel.size);
  var bits = [name + ' · ' + size];
  box.title = (sel.path || pathOfNode(sel)) + ' · ' + size;
  if (S.price > 0) {
    // The selected row's share of the estimate, so "what would this cost to
    // keep" is answerable without leaving the table.
    var alloc = sel.alloc !== undefined && sel.alloc !== null ? sel.alloc : sel.size;
    bits.push(xlatef('insp-est', [fmtMoney(costOf(alloc))], 'est. {0}'));
    box.title += xlatef('insp-title-cost', [(sel.path || pathOfNode(sel)), fmtInt(alloc), fmtMoney(costOf(alloc)), fmtMoney(S.price)],
      ' · allocated ' + fmtInt(alloc) + ' bytes → est. ' + fmtMoney(costOf(alloc)) +
      ' at ' + fmtMoney(S.price) + '/GB (estimate, not a bill)');
  }
  box.textContent = bits.join(' · ');
  updateDiag();
}

// ---------------------------------------------------------- rich tooltips
// A row is 28 px tall and a tile can be 46 px wide; neither fits a path, an
// allocated size and an attribute list. One fixed-position tooltip carries
// them for the tree, the contents table and the treemap, follows the pointer
// or the keyboard focus, and is clamped to the viewport so it can never hang
// off an edge. Escape closes it; it never takes the pointer, so sliding
// along a row cannot make it flicker.
var TIP_GAP = 10;

function tipSpecForNode(n, path) {
  return {
    key: 'n' + n.id + ':' + (n.flags || 0) + ':' + (n.size || 0) + ':' +
      (n.alloc === undefined || n.alloc === null ? '' : n.alloc) + ':' + (path || ''),
    name: n.name || xlate('root-label', '(root)'),
    kind: n.is_dir ? (n.id === 0 ? xlate('kind-scan-root', 'scan root') : xlate('folder', 'folder')) : xlate('file', 'file'),
    path: path || '',
    size: n.size,
    alloc: n.alloc,
    pct: n._pct,
    files: n.is_dir ? n.files : null,
    dirs: n.is_dir ? n.dirs : null,
    mtime: n.mtime,
    flags: n.flags === undefined ? null : (n.flags || 0),
    note: n.is_dir ? xlate('tip-note-folder', 'Click selects · double-click opens · right-click for more') : ''
  };
}

function tipSpecForOther(rec) {
  return {
    key: 'o' + rec.count + ':' + Math.round(rec.value) + ':' + (rec.path || ''),
    name: tmOtherLabel(rec),
    kind: xlate('kind-grouped', 'grouped'),
    path: rec.path || '',
    size: rec.value,
    alloc: null,
    files: null,
    dirs: null,
    mtime: null,
    flags: null,
    note: xlatef('tip-note-other', [TM_MIN_W, TM_MIN_H],
      'Each is under {0}×{1} px. Double-click a folder to zoom in closer.')
  };
}

function tipRow(grid, k, v, title) {
  if (v === undefined || v === null || v === '') return;
  grid.appendChild(el('dt', '', k));
  var dd = el('dd', '', v);
  if (title) dd.title = title;
  grid.appendChild(dd);
}

function showRichTip(spec, rect) {
  var tip = $('rich-tip');
  if (!tip || !spec || !rect) return;
  if (tip._key !== spec.key) {
    tip._key = spec.key;
    tip.textContent = '';
    var head = el('div', 'rt-name');
    head.appendChild(document.createTextNode(spec.name));
    if (spec.kind) head.appendChild(el('span', 'rt-kind', spec.kind));
    tip.appendChild(head);
    if (spec.path) {
      var p = el('div', 'rt-path', spec.path);
      p.title = spec.path;
      tip.appendChild(p);
    }
    var grid = el('dl', 'rt-grid');
    tipRow(grid, xlate('th-size', 'Size'), fmtBytes(spec.size),
      spec.size === undefined || spec.size === null ? '' : xlatef('tip-bytes', [fmtInt(spec.size)], '{0} bytes'));
    tipRow(grid, xlate('insp-alloc', 'Allocated'),
      spec.alloc === undefined || spec.alloc === null ? '—' : fmtBytes(spec.alloc),
      spec.alloc === undefined || spec.alloc === null ? xlate('tip-alloc-unknown', 'Allocated size unknown')
        : xlatef('tip-bytes-disk', [fmtInt(spec.alloc)], '{0} bytes on disk'));
    tipRow(grid, xlate('col-pct', '% of parent'), fmtPct(spec.pct),
      spec.pct === undefined || spec.pct === null
        ? xlate('tip-pct-unknown', 'Share of the containing folder is unknown here')
        : xlate('tip-pct-folder-long', 'Share of the containing folder'));
    if (spec.files !== null) tipRow(grid, xlate('k-files', 'Files'), fmtInt(spec.files),
      xlate('tip-files-tree', 'Files in this folder tree'));
    if (spec.dirs !== null) tipRow(grid, xlate('pane-folders', 'Folders'), fmtInt(spec.dirs),
      xlate('tip-folders-tree', 'Folders in this folder tree'));
    if (spec.flags !== null) {
      var names = flagNames({ flags: spec.flags });
      tipRow(grid, xlate('tip-attributes', 'Attributes'), names.length ? names.join(' · ') : xlate('tip-none', 'none'),
        spec.flags ? flagsHex(spec.flags) + ' · ' + names.join(', ') : xlate('tip-no-flags-set', 'No attribute flags set'));
    }
    tipRow(grid, xlate('insp-modified', 'Modified'), fmtDate(spec.mtime),
      spec.mtime ? fmtDateFull(spec.mtime) : xlate('tip-modified-unknown', 'Modified time unknown'));
    if (grid.childNodes.length) tip.appendChild(grid);
    if (spec.note && S.complexity !== 'simple') tip.appendChild(el('div', 'rt-note', spec.note));
  }
  tip.hidden = false;
  placeRichTip(rect);
}

function placeRichTip(rect) {
  var tip = $('rich-tip');
  if (!tip || tip.hidden) return;
  var vw = window.innerWidth || document.documentElement.clientWidth || 0;
  var vh = window.innerHeight || document.documentElement.clientHeight || 0;
  var w = tip.offsetWidth, h = tip.offsetHeight;
  var x = rect.left + TIP_GAP;
  var y = (rect.bottom !== undefined ? rect.bottom : rect.top) + TIP_GAP;
  // Flip above the anchor when there is no room below; then clamp both axes
  // so the box always sits inside the viewport with an 8 px margin.
  if (y + h > vh - 8) {
    var above = rect.top - h - TIP_GAP;
    y = above >= 8 ? above : Math.max(8, vh - 8 - h);
  }
  if (x + w > vw - 8) x = vw - 8 - w;
  if (x < 8) x = 8;
  if (y < 8) y = 8;
  layout(tip).left = Math.round(x) + 'px';
  layout(tip).top = Math.round(y) + 'px';
}

function hideRichTip() {
  var tip = $('rich-tip');
  if (!tip || tip.hidden) return;
  tip.hidden = true;
  tip._key = '';
  tip.textContent = '';
}

function richTipVisible() {
  var tip = $('rich-tip');
  return !!(tip && !tip.hidden);
}
