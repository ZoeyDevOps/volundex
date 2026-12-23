// Volundex page - the folder tree

// -------------------------------------------------------------- children
// Virtual rows are recycled. Clear the previous accessible name as well.
function renderErrorMark(mark, count) {
  if (!mark) return;
  mark.hidden = !count;
  if (count) {
    mark.setAttribute('role', 'img');
    mark.title = nodeErrText(count);
    mark.setAttribute('aria-label', mark.title);
  } else {
    mark.removeAttribute('title');
    mark.removeAttribute('aria-label');
  }
}

function nodeErrText(n) {
  return (n === 1 ? xlatef('status-errors-one', [fmtInt(1)])
                  : xlatef('status-errors-many', [fmtInt(n || 0)])) +
    ' — ' + xlate('tip-errors', 'Entries that could not be read (access denied or vanished)');
}

// The /children parent object omits is_dir; derive it from the flag word so
// the root row behaves like every other folder.
function normalizeNode(n) {
  if (!n) return n;
  if (n.is_dir === undefined) n.is_dir = (n.flags & NF_DIR) !== 0;
  if (n._pct === undefined && n.pct !== undefined) n._pct = n.pct;
  n._sortName = (n.name || '').toLowerCase();
  return n;
}

// The service rounds its percentage; rounding that again made the table say
// 35.3% where the folder tree said 35.2%.
function exactShares(res) {
  var whole = res.node && res.node.size;
  if (whole) (res.children || []).forEach(function (c) { c._pct = c.size / whole * 100; });
  return res.children || [];
}

function registerNodes(parentId, list) {
  var ownerSeen = false;
  for (var i = 0; i < list.length; i++) {
    var n = normalizeNode(list[i]);
    S.byId[n.id] = n;
    S.parentOf[n.id] = parentId;
    if (n.owner !== undefined && n.owner !== null) ownerSeen = true;
  }
  if (ownerSeen && !S.hasOwner) {
    S.hasOwner = true;
    buildTableHead();
  }
}

function ensureChildren(id) {
  var e = S.children[id];
  if (e) { e.touched = Date.now(); return e; }
  e = S.children[id] = {
    id: id, node: null, items: [], total: 0, offset: 0,
    loading: false, complete: false, error: null, touched: Date.now()
  };
  fetchPage(e, 0);
  return e;
}

function fetchPage(e, offset) {
  if (e.loading) return;
  e.loading = true;
  var gen = S.gen;
  var url = API + '/scans/' + encodeURIComponent(S.scanId) + '/children/' + e.id +
    '?limit=' + PAGE + '&offset=' + offset + '&sort=size&order=desc' +
    (S.wantOwner ? '&owner=1' : '');
  apiFetch(url, { timeout: 30000 }).then(function (res) {
    if (gen !== S.gen) return;
    e.loading = false;
    e.node = e.node || normalizeNode(res.node);
    if (S.rootSize === 0 && res.node && res.node.size) S.rootSize = res.node.size;
    if (!S.byId[res.node.id]) S.byId[res.node.id] = e.node;
    registerNodes(e.id, exactShares(res));
    e.items = e.items.concat(res.children || []);
    e.total = res.total || e.items.length;
    e.offset = e.items.length;
    e.complete = e.items.length >= e.total;
    e.touched = Date.now();
    onChildrenChanged(e);
    if (!e.complete && e.items.length < PAGE * AUTO_PAGES) fetchPage(e, e.items.length);
  }).catch(function (err) {
    if (gen !== S.gen) return;
    e.loading = false;
    e.error = err.message;
    onChildrenChanged(e);
    toast(xlatef('toast-folder-load-failed', [err.message], 'Could not load folder: {0}'), 'bad');
  });
}

function onChildrenChanged(e) {
  if (S.focus && S.focus.id === e.id && S.mode === 'children') renderTable();
  if (S.expanded[e.id] || e.id === 0) rebuildTree();
  if (e.id === 0) renderMultiStrip();   // the merged root's children are the scan roots
  if (S.focus && S.focus.id === e.id) {
    renderCrumb();
    renderInspector();
    updateStatus();
  }
  // A rule-driven expansion walks the frontier again as each branch lands.
  if (S.expandJob && !S.expandJob.done && !S.expandJob.busy) expandRun();
}

// ------------------------------------------------------------------- tree
function rebuildTree() {
  if (S.live) return;            // the preview owns the rows until the tree is in
  var rows = [];
  var seen = {};

  function walk(id, depth) {
    if (seen[id] || depth > 64) return;
    seen[id] = true;
    var e = S.children[id];
    if (!e) return;
    for (var i = 0; i < e.items.length; i++) {
      var n = e.items[i];
      if (!n.is_dir) continue;
      rows.push({ node: n, depth: depth });
      if (S.expanded[n.id]) {
        if (S.children[n.id]) walk(n.id, depth + 1);
        else ensureChildren(n.id);
      }
    }
  }

  if (S.root) {
    rows.push({ node: S.root, depth: 0, root: true });
    if (S.expanded[0]) walk(0, 1);
  }

  S.treeRows = rows;
  treeList.setRowHeight(treeRowHeight());
  treeList.setItems(rows);

  $('tree-grid').setAttribute('aria-rowcount', String(rows.length + 1));
  $('tree-count').textContent = rows.length ? xlatef('tree-count-rows', [fmtInt(rows.length)], '{0} rows') : '';
  $('tree-count').title = rows.length
    ? xlatef('tree-count-title', [fmtInt(rows.length)], '{0} visible folder rows; branches load as you expand them') : '';
  var te = $('tree-empty');
  if (te) {
    te.hidden = rows.length > 0 || !S.ready;
    te.textContent = S.ready ? xlate('empty-no-folders', 'No folders') : xlate('empty-no-scan', 'No scan yet');
  }
  markTreeSelection();
  updateTreeFooter();
}

function markTreeSelection() {
  if (!treeList) return;
  treeList.els.forEach(function (node, idx) {
    var row = treeList.items[idx];
    var on = !!(row && row.node && row.node.id === S.treeSel);
    node.classList.toggle('sel', on);
    node.setAttribute('aria-selected', on ? 'true' : 'false');
  });
  var grid = $('tree-grid');
  var idx = indexOfNode(S.treeRows || [], S.treeSel);
  grid.setAttribute('aria-activedescendant', idx >= 0 ? 'tr-' + S.treeSel : '');
}

function treeRowHeight() {
  var v = getComputedStyle(document.documentElement).getPropertyValue('--row-h');
  return parseInt(v, 10) || 26;
}
function tableRowHeight() { return treeRowHeight(); }

function indexOfNode(rows, id) {
  for (var i = 0; i < rows.length; i++) if (rows[i].node.id === id) return i;
  return -1;
}

function updateTreeFooter() {
  var foot = $('tree-foot');
  if (!foot) return;
  if (!S.ready) { setFoot(foot, xlate('foot-select-folder', 'Select a folder to inspect it')); return; }
  var e = S.focus ? S.children[S.focus.id] : null;
  var bits = [];
  if (e) {
    bits.push(xlatef('foot-folders-shown', [fmtInt(e.items.filter(function (n) { return n.is_dir; }).length)]));
    bits.push(e.items.length < e.total ? xlatef('foot-loaded', [fmtInt(e.items.length), fmtInt(e.total)]) : xlate('foot-all-loaded', 'all loaded'));
  }
  setFoot(foot, bits.join(' · '));
  foot.title = xlatef('tree-foot-keys', [bits.join(' · ')],
    '{0} — keyboard: ↑↓ move · → expand · ← collapse · Enter open');
}

function toggleExpand(id) {
  if (S.expanded[id]) {
    delete S.expanded[id];
  } else {
    S.expanded[id] = true;
    ensureChildren(id);
  }
  rebuildTree();
}

function collapseAll() {
  if (S.expandJob) finishExpand(true);
  var keep = {};
  if (S.focus) keep[S.focus.id] = true;
  keep[0] = true;
  S.expanded = keep;
  rebuildTree();
}

function selectTreeNode(id, opts) {
  opts = opts || {};
  var node = S.byId[id] || (S.focus && S.focus.id === id ? S.focus : null);
  if (!node) return;
  S.treeSel = id;
  if (S.rowSelId !== -1) { S.rowSel = null; S.rowSelId = -1; markTableSelection(); }
  markTreeSelection();
  var idx = indexOfNode(S.treeRows || [], id);
  if (idx >= 0) treeList.scrollToIndex(idx);
  renderInspector();
  updateStatus();
  if (richTipVisible() && lastInput === 'keyboard') focusRichTip();
  clearTimeout(S.focusTimer);
  var gen = S.gen;
  if (opts.immediate) {
    focusNode(node, opts);
  } else {
    S.focusTimer = setTimeout(function () {
      if (gen !== S.gen) return;
      focusNode(node, opts);
    }, 90);
  }
}

function focusNode(node, opts) {
  if (!node) return;
  opts = opts || {};
  if (!node.is_dir && !opts.force) return;
  S.focus = node;
  S.rowSel = null;
  S.rowSelId = -1;
  if (!opts.keepMode) S.mode = 'children';
  if (S.mode !== 'search' && S.mode !== 'grep') {
    var q = $('find-q');
    if (q && q.value) { q.value = ''; $('find-hint').textContent = ''; }
  }
  setSeg('children');
  renderCrumb();
  renderTmCrumb();
  renderInspector();
  updateStatus();
  renderMultiStrip();
  ensureChildren(node.id);
  var sc = $('ct-scroll');
  if (sc) sc.scrollTop = 0;
  renderTable();
  loadTreemap(node.id);
  // The Owners panel describes one folder, so it follows the current one.
  if (S.dockTab === 'owners') loadOwners(false);
  if (opts.expand) {
    S.expanded[node.id] = true;
    rebuildTree();
  }
  if (opts.reveal) revealInTree(node.id);
}

function revealInTree(id) {
  var chain = [];
  var cur = id;
  var guard = 0;
  while (guard++ < 128) {
    var p = S.parentOf[cur];
    if (p === undefined || p === null) break;
    chain.push(p);
    if (p === 0) break;
    cur = p;
  }
  chain.reverse();
  for (var i = 0; i < chain.length; i++) {
    S.expanded[chain[i]] = true;
    ensureChildren(chain[i]);
  }
  S.expanded[id] = true;
  S.treeSel = id;
  rebuildTree();
  var idx = indexOfNode(S.treeRows || [], id);
  if (idx >= 0) treeList.scrollToIndex(idx);
}

function goUp() {
  if (!S.focus) return;
  var p = S.parentOf[S.focus.id];
  if (p === undefined) return;
  var node = S.byId[p];
  if (node) { selectTreeNode(p, { immediate: true }); }
}

function pathOfNode(n) {
  if (!n) return '';
  if (n._path) return n._path;
  if (n.path) { n._path = n.path; return n.path; }
  var guard = 0;
  var cur = n;
  var parts = [n.name || ''];
  while (guard++ < 128) {
    var pid = S.parentOf[cur.id];
    if (pid === undefined) break;
    var parent = S.byId[pid];
    if (!parent) break;
    if (parent.path) {
      parts.unshift(parent.path);
      break;
    }
    parts.unshift(parent.name || '');
    cur = parent;
    if (pid === 0) break;
  }
  var s = parts.join('\\').replace(/\\\\+/g, '\\');
  n._path = s;
  return s;
}

// ------------------------------------------------------------ node facts
// One vocabulary for attribute names, shared by the inspector, the expert
// column and the rich tooltip, so the three can never disagree.
function flagNames(n) {
  var f = (n && n.flags) || 0;
  var out = [];
  if (f & NF_DIR) out.push(xlate('flag-directory', 'Directory'));
  if (f & NF_REPARSE) out.push(xlate('flag-reparse', 'Reparse point'));
  if (f & NF_HIDDEN) out.push(xlate('flag-hidden', 'Hidden'));
  if (f & NF_SYSTEM) out.push(xlate('flag-system', 'System'));
  if (f & NF_COMPRESSED) out.push(xlate('flag-compressed', 'Compressed'));
  if (f & NF_SPARSE) out.push(xlate('flag-sparse', 'Sparse'));
  if (f & NF_HARDLINK) out.push(xlate('flag-hardlink', 'Hardlink'));
  if (f & NF_META) out.push(xlate('flag-ntfs', 'NTFS metafile'));
  return out;
}

function flagsHex(f) {
  var v = (f || 0) >>> 0;
  var h = v.toString(16).toUpperCase();
  while (h.length < 2) h = '0' + h;
  return '0x' + h;
}
