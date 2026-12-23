// Volundex page - the contents table and its keys

// ------------------------------------------------------------- table view
function currentRaw() {
  if (S.mode === 'search') return S.search ? S.search.filtered : [];
  if (S.mode === 'grep') return S.grep ? S.grep.filtered : [];
  if (S.mode === 'flat') return S.flat ? S.flat.items : [];
  var e = S.focus ? S.children[S.focus.id] : null;
  if (!e) return [];
  return e.items;
}

function compareRows(a, b) {
  var key = S.sort.key;
  var r = 0;
  if (key === 'name') {
    var an = a._sortName || a._disp || a.name || '';
    var bn = b._sortName || b._disp || b.name || '';
    r = an < bn ? -1 : an > bn ? 1 : 0;
  } else if (key === 'pct') {
    r = (a.size || 0) - (b.size || 0);
  } else if (key === 'mtime') {
    r = (a.mtime || 0) - (b.mtime || 0);
  } else if (key === 'size' && S.delta.on && S.delta.ready && S.delta.kind !== 'none') {
    // The Size column is showing changes, so sorting on it has to sort by the
    // number actually on screen. Rows with no comparable value stay last in
    // both directions instead of masquerading as the smallest change.
    var da = deltaOf(a), db = deltaOf(b);
    if (da === null && db === null) r = 0;
    else if (da === null) return 1;
    else if (db === null) return -1;
    else r = da - db;
  } else if (key === 'size' || key === 'alloc' || key === 'files' || key === 'dirs') {
    r = (a[key] || 0) - (b[key] || 0);
  } else if (key === 'cost') {
    // Cost is a fixed multiple of allocated bytes, so the ordering is the
    // same and no per-comparison arithmetic is needed.
    r = (a.alloc || a.size || 0) - (b.alloc || b.size || 0);
  } else {
    r = (a.size || 0) - (b.size || 0);
  }
  if (r === 0) {
    var an2 = a._sortName || a.name || '';
    var bn2 = b._sortName || b.name || '';
    r = an2 < bn2 ? -1 : an2 > bn2 ? 1 : 0;
  }
  return S.sort.order === 'asc' ? r : -r;
}

function refreshTable() {
  if (S.live) return;
  var raw = currentRaw();
  // The hide-empty, below-threshold and file-type filters are applied here,
  // to the row list itself: the virtual list then measures, renders and
  // scrolls the filtered set, and aria-rowcount is the filtered count.
  var items = [];
  var hidden = 0;
  for (var i = 0; i < raw.length; i++) {
    if (passesViewFilters(raw[i])) items.push(raw[i]); else hidden++;
  }
  items.sort(compareRows);
  S.view.items = items;
  S.view.rawCount = raw.length;
  S.view.hidden = hidden;
  tableList.setItems(items);
  // The treegrid's row count must describe the whole list, not the ~30 rows
  // that happen to be mounted, or a screen reader announces "0 rows" while
  // the table is visibly full.
  $('ct-grid').setAttribute('aria-rowcount', String(items.length + 1));
  updateTableMeta();
  updateSortHeaders();
  updateHeadLabels();
  renderTableState();
  updateFilterSummary();
}

function renderTable() {
  refreshTable();
}

// ------------------------------------------------------- table empty states
// Every "nothing here" is a teaching state: a glyph, a short title, one line
// that explains why, and the single action that gets the user unstuck.
var ESTATE_ICONS = {
  search: '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.6" stroke-linecap="round"><circle cx="10.5" cy="10.5" r="6.3"></circle><path d="m15.4 15.4 4.6 4.6"></path></svg>',
  folder: '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.6" stroke-linejoin="round"><path d="M3 6.5A1.5 1.5 0 0 1 4.5 5h4l2 2.5h9A1.5 1.5 0 0 1 21 9v9a1.5 1.5 0 0 1-1.5 1.5h-15A1.5 1.5 0 0 1 3 18Z"></path></svg>',
  chart: '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.6" stroke-linecap="round"><path d="M4 20V10M10 20V4M16 20v-6M2 20h20"></path></svg>',
  alert: '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.6" stroke-linejoin="round"><path d="M12 3.5 2.6 20h18.8Z"></path><path d="M12 9.5v5"></path><circle cx="12" cy="17.4" r=".9" fill="currentColor" stroke="none"></circle></svg>'
};

function shortText(s, n) {
  s = String(s || '');
  return s.length > n ? s.slice(0, n - 1) + '…' : s;
}

function showTableState(spec) {
  var box = $('ct-empty');
  if (!box) return;
  var key = [spec.kind || '', spec.title || '', spec.body || '',
    spec.action ? spec.action.label : '', spec.icon || ''].join('\u0001');
  if (box._stateKey !== key) {
    box._stateKey = key;
    box.textContent = '';
    var wrap = el('div', 'estate' + (spec.kind ? ' estate-' + spec.kind : ''));
    if (spec.icon && ESTATE_ICONS[spec.icon]) {
      var ic = el('div', 'estate-icon');
      ic.innerHTML = ESTATE_ICONS[spec.icon];   // constant markup, never data
      wrap.appendChild(ic);
    }
    wrap.appendChild(el('div', 'estate-title', spec.title || ''));
    if (spec.body) wrap.appendChild(el('div', 'estate-body', spec.body));
    if (spec.action) {
      var b = el('button', 'btn small estate-act', spec.action.label);
      b.type = 'button';
      b.addEventListener('click', spec.action.run);
      wrap.appendChild(b);
    }
    box.appendChild(wrap);
    box.title = spec.body || spec.title || '';
  }
  box.hidden = false;
}

function showSkeleton() {
  var box = $('ct-empty');
  if (!box) return;
  if (box._stateKey !== 'skel') {
    box._stateKey = 'skel';
    box.textContent = '';
    var sk = el('div', 'skel');
    sk.setAttribute('aria-hidden', 'true');
    for (var i = 0; i < 7; i++) {
      var row = el('div', 'skel-row');
      for (var c = 0; c < 4; c++) row.appendChild(el('span'));
      sk.appendChild(row);
    }
    box.appendChild(sk);
    box.appendChild(el('span', 'sr-only', xlate('loading-tree', 'Loading the folder tree…')));
    box.title = xlate('loading-tree', 'Loading the folder tree…');
  }
  box.hidden = false;
}

function hideTableState() {
  var box = $('ct-empty');
  if (!box) return;
  box.hidden = true;
  box._stateKey = '';
  box.title = '';
}

function renderTableState() {
  var box = $('ct-empty');
  if (!box) return;
  var grid = $('ct-grid');

  if (!S.ready) {
    if (S.live) {
      if (grid) grid.setAttribute('aria-busy', 'true');
      hideTableState();
      return;
    }
    if (S.scanId && S.scan && S.scan.state === 'running') {
      if (grid) grid.setAttribute('aria-busy', 'true');
      showTableState({
        kind: 'working',
        icon: 'chart',
        title: xlatef('estate-scanning', [shortText(S.scan.path || xlate('the-target', 'the target'), 48)]),
        body: xlate('estate-scanning-body', 'The counters above are live. Folders appear here as soon as their size is known.')
      });
      return;
    }
    if (S.scanId && S.scan && (S.scan.state === 'error' || S.scan.state === 'cancelled')) {
      if (grid) grid.setAttribute('aria-busy', 'false');
      if (S.scan.state === 'error' && S.scan.error) {
        showTableState({ kind: 'error', icon: 'alert',
          title: xlate('scan-failed', 'Scan failed.'), body: scanFailureText(S.scan) });
      } else {
        setTableEmpty(scanFailureText(S.scan), true);
      }
      return;
    }
    if (S.scanId) {
      if (grid) grid.setAttribute('aria-busy', 'true');
      showSkeleton();
      return;
    }
    hideTableState();
    return;
  }
  if (grid) grid.setAttribute('aria-busy', 'false');

  if (tableList.items.length !== 0) { hideTableState(); return; }

  // A filter that hides every row is not an empty folder: say which filter
  // did it and offer the one action that brings the rows back.
  if (filterActive() && (S.view.rawCount || 0) > 0) {
    showTableState({
      kind: 'search',
      icon: 'search',
      title: xlate('estate-nothing-filters', 'Nothing here matches the filters'),
      body: xlatef('estate-filters-body', [fmtInt(S.view.rawCount), describeFilters()]),
      action: { label: xlate('flt-clear', 'Clear filters'), run: clearFilters }
    });
    return;
  }

  if (S.mode === 'search') {
    var q = (S.search && S.search.q) || '';
    showTableState({
      kind: 'search',
      icon: 'search',
      title: xlate('estate-no-names', 'No names match') + (q ? ' \u201c' + shortText(q, 32) + '\u201d' : ''),
      body: xlate('estate-names-body', 'Wildcards * and ? work here, and the minimum-size and age filters also apply to results.'),
      action: { label: xlate('estate-clear-search', 'Clear search'), run: exitFind }
    });
    return;
  }
  if (S.mode === 'grep') {
    showTableState({
      kind: 'search',
      icon: 'search',
      title: xlate('estate-no-contents', 'No file contents match'),
      body: xlate('estate-contents-body', 'Content search reads at most 512 MiB per query and needs two or more characters.'),
      action: { label: xlate('estate-clear-search', 'Clear search'), run: exitFind }
    });
    return;
  }
  if (S.mode === 'flat') {
    showTableState({
      kind: 'folder',
      icon: 'folder',
      title: xlate('estate-no-descendants', 'Nothing below this folder'),
      body: xlate('estate-descendants-body', 'The descendant view keeps the largest 64 folders per level, 12 levels deep.'),
      action: {
        label: xlate('estate-back-folder', 'Back to folder'),
        run: function () {
          S.mode = 'children';
          setSeg('children');
          if (S.focus) focusNode(S.focus, { keepMode: true });
          else renderTable();
        }
      }
    });
    return;
  }

  var ent = S.focus ? S.children[S.focus.id] : null;
  if (ent && ent.error) {
    showTableState({
      kind: 'error',
      icon: 'alert',
      title: xlate('estate-cant-read', 'Could not read this folder'),
      body: ent.error,
      action: { label: xlate('retry', 'Retry'), run: function () { ent.error = null; fetchPage(ent, ent.items.length); } }
    });
    return;
  }
  if (ent && ent.loading) {
    showSkeleton();
    return;
  }
  var canUp = S.focus && S.parentOf[S.focus.id] !== undefined;
  // An unreadable folder must not look empty, even during navigation.
  var entErrs = Math.max((ent && ent.node && ent.node.errors) || 0, (S.focus && S.focus.errors) || 0);
  if (entErrs > 0) {
    showTableState({
      kind: 'error',
      icon: 'alert',
      title: xlate('estate-cant-read', 'Could not read this folder'),
      body: nodeErrText(entErrs),
      action: canUp ? { label: xlate('estate-up-level', 'Up one level'), run: goUp } : null
    });
    return;
  }
  showTableState({
    kind: 'folder',
    icon: 'folder',
    title: xlate('estate-empty-folder', 'This folder is empty'),
    body: xlate('estate-empty-body', 'No files or subfolders were found at this level.'),
    action: canUp ? { label: xlate('estate-up-level', 'Up one level'), run: goUp } : null
  });
}

function setEmptyMessage(box, msg) {
  if (!box) return;
  box.textContent = '';
  if (msg) box.appendChild(el('div', 'msg', msg));
}

// Legacy shorthand still used by a few call sites: a plain sentence or hide.
function setTableEmpty(msg, show) {
  if (!show) { hideTableState(); return; }
  showTableState({ kind: 'info', title: msg });
}

function clearChildrenUi() {
  $('ct-count').textContent = '';
  $('ct-count').title = '';
  setFoot($('ct-foot'), xlate('foot-no-scan', 'No scan loaded'));
  $('tree-count').textContent = '';
  $('crumb').textContent = '';
  $('tm-crumb').textContent = '';
  setEmptyMessage($('ct-empty'), '');
  $('ct-empty').hidden = true;
}

function updateTableMeta() {
  var count = $('ct-count'), foot = $('ct-foot');
  var items = S.view.items;
  var total = items.length;
  var copyBtn = $('ct-copy');
  if (copyBtn) {
    copyBtn.disabled = !total;
    copyBtn.title = total
      ? xlatef('copy-tip-rows', [fmtInt(total)],
          'Copy these {0} rows as TSV (path, size, allocated, files, folders, modified) — Ctrl+C copies the selected row')
      : xlate('copy-tip-nothing', 'Nothing to copy yet');
  }

  if (S.mode === 'children' && S.focus) {
    var e = S.children[S.focus.id];
    var loaded = e ? e.items.length : 0;
    var all = e ? e.total : 0;
    var hid = S.view.hidden || 0;
    count.textContent = hid > 0
      ? xlatef('ct-count-filtered', [fmtInt(total), fmtInt(all || loaded)], '{0} of {1} shown')
      : (all > loaded ? xlatef('ct-count-partial', [fmtInt(loaded), fmtInt(all)], '{0} / {1}')
          : xlatef('ct-count-items', [fmtInt(total)], '{0} items'));
    count.title = xlatef('ct-count-title-folder',
      [count.textContent, (S.focus.path || S.focus.name || xlate('this-folder', 'this folder'))], '{0} in {1}') +
      (hid > 0 ? xlatef('ct-count-title-hidden', ['', fmtInt(hid)], '{0} — {1} rows hidden by the view filters') : '');
    var dirs = 0, files = 0, bytes = 0, allocSum = 0;
    for (var i = 0; i < items.length; i++) {
      if (items[i].is_dir) dirs++; else files++;
      bytes += items[i].size || 0;
      allocSum += (items[i].alloc !== undefined && items[i].alloc !== null)
        ? items[i].alloc : (items[i].size || 0);
    }
    var line = xlatef(dirs === 1 ? 'ct-foot-folder-one' : 'ct-foot-folder-many', [fmtInt(dirs)],
        dirs === 1 ? '{0} folder' : '{0} folders') +
      ' · ' + xlatef(files === 1 ? 'ct-foot-file-one' : 'ct-foot-file-many', [fmtInt(files)],
        files === 1 ? '{0} file' : '{0} files') + ' · ' + fmtBytes(bytes);
    if (S.price > 0 && allocSum > 0) {
      line += ' · ' + xlatef('ct-foot-est', [fmtMoney(costOf(allocSum)), fmtMoney(S.price)], 'est. {0} at {1}/GB');
    }
    if (hid > 0) line += ' · ' + xlatef('ct-foot-hidden', [fmtInt(hid)], '{0} hidden by filters');
    line += ' · ' + xlate('ct-foot-dblclick', 'double-click a folder to open it');
    var ft = setFoot(foot, line);
    if (e && e.loading) {
      ft.textContent += ' · ' + xlate('ct-foot-loading', 'loading…');
      foot.title = ft.textContent;
    } else if (e && e.total > e.items.length) {
      var more = el('button', 'ibtn', xlatef('ct-foot-more',
        [fmtInt(Math.min(PAGE, e.total - e.items.length))], 'Load {0} more'));
      more.type = 'button';
      more.title = xlate('tip-load-more', 'Load the next page of direct children');
      more.addEventListener('click', function () { fetchPage(e, e.items.length); });
      foot.appendChild(more);
      foot.title = line + ' · ' + xlatef('ct-foot-more-not-loaded',
        [fmtInt(e.total - e.items.length)], '{0} more not loaded');
    }
  } else if (S.mode === 'search') {
    count.textContent = xlatef(total === 1 ? 'ct-match-one' : 'ct-match-many', [fmtInt(total)],
      total === 1 ? '{0} match' : '{0} matches') + (S.search && S.search.truncated ? '+' : '');
    count.title = xlatef('ct-count-title-scan', [count.textContent], '{0} across the whole scan');
    setFoot(foot, xlatef('ct-foot-search', [fmtInt(SEARCH_LIMIT)],
        'Name search across the whole scan (API limit {0})') +
      (S.search && S.search.truncated ? ' · ' + xlate('ct-foot-truncated', 'truncated') : '') +
      ' · ' + xlate('ct-foot-dblclick', 'double-click a folder to open it'));
  } else if (S.mode === 'grep') {
    var g = S.grep || {};
    count.textContent = xlatef(total === 1 ? 'ct-file-one' : 'ct-file-many', [fmtInt(total)],
      total === 1 ? '{0} file' : '{0} files');
    count.title = xlatef('ct-count-title-contents', [count.textContent], '{0} with matching contents');
    setFoot(foot, xlatef('ct-foot-grep', [fmtInt(g.files_scanned || 0), fmtBytes(g.bytes_scanned || 0),
      g.budget_exhausted ? xlate('ct-foot-budget', ' · read budget exhausted') : ''],
      'Content search · {0} files scanned · {1}{2}'));
  } else if (S.mode === 'flat') {
    count.textContent = xlatef('ct-nodes', [fmtInt(total)], '{0} nodes');
    count.title = xlatef('ct-count-title-below', [count.textContent,
      (S.focus ? (S.focus.path || S.focus.name) : xlate('the-folder', 'the folder'))], '{0} below {1}');
    setFoot(foot, xlatef('ct-foot-flat', [(S.focus ? S.focus.name : ''), FLAT_DEPTH, fmtInt(FLAT_LIMIT)],
      'Descendants of {0} · largest 64 per folder · depth {1} · capped at {2} (API /tree limits)'));
  } else {
    count.title = count.textContent;
    setFoot(foot, '');
  }
  // Any mode can be filtered now, so every footer says how many rows the
  // filters removed. The children branch already appended it inline.
  if (S.view.hidden > 0) {
    var ftx = foot.querySelector('.ft-text');
    var hidTxt = xlatef('ct-foot-hidden', [fmtInt(S.view.hidden)], '{0} hidden by filters');
    if (ftx && ftx.textContent.indexOf(hidTxt) < 0) {
      ftx.textContent += ' · ' + hidTxt;
      foot.title = ftx.textContent;
    }
  }
  // Δ Size changes what the Size column means, so the footer says what it is
  // comparing against even though the totals stay absolute.
  if (S.delta.on && S.delta.ready && S.delta.kind === 'scan') {
    var ftd = foot.querySelector('.ft-text');
    var src = deltaSourceLabel();
    if (ftd && src && ftd.textContent.indexOf('Δ ') < 0) {
      ftd.textContent += ' · Δ ' + src;
      foot.title = ftd.textContent;
    }
  }
  syncColNote();
}

function updateHeadLabels() {
  var pctLabel = S.mode === 'children' ? xlate('col-pct', '% of parent')
    : (S.mode === 'flat' ? xlate('col-pct-folder', '% of folder') : xlate('col-pct-scan', '% of scan'));
  var ths = $('ct-head').querySelectorAll('.th');
  for (var i = 0; i < ths.length; i++) {
    var key = ths[i].dataset.col;
    var lbl = ths[i].querySelector('.lbl');
    if (lbl && key === 'pct') lbl.textContent = pctLabel;
    if (lbl && key === 'alloc' && (S.mode === 'search' || S.mode === 'grep')) lbl.textContent = xlate('insp-alloc', 'Allocated');
  }
}

function updateSortHeaders() {
  var ths = $('ct-head').querySelectorAll('.th');
  for (var i = 0; i < ths.length; i++) {
    if (!ths[i].classList.contains('sortable')) continue;
    var key = ths[i].dataset.col;
    if (!key) continue;
    var on = key === S.sort.key;
    ths[i].setAttribute('aria-sort', on ? (S.sort.order === 'asc' ? 'ascending' : 'descending') : 'none');
  }
}

function setSort(key) {
  if (!key || S.live) return;
  if (S.sort.key === key) S.sort.order = S.sort.order === 'asc' ? 'desc' : 'asc';
  else {
    S.sort.key = key;
    S.sort.order = key === 'name' || key === 'mtime' ? 'asc' : 'desc';
  }
  refreshTable();
}

function selectRow(item, opts) {
  if (!item) return;
  S.rowSel = item;
  S.rowSelId = item.id;
  markTableSelection();
  renderInspector();
  updateStatus();
  if (richTipVisible() && lastInput === 'keyboard') focusRichTip();
  var grid = $('ct-grid');
  grid.setAttribute('aria-activedescendant', 'ctr-' + item.id);
  if (opts && opts.focusGrid) {
    try { grid.focus({ preventScroll: true }); } catch (e) { grid.focus(); }
  }
}

function markTableSelection() {
  tableList.els.forEach(function (node, idx) {
    var item = tableList.items[idx];
    var on = item && item.id === S.rowSelId;
    node.classList.toggle('sel', !!on);
    node.setAttribute('aria-selected', on ? 'true' : 'false');
  });
  $('ct-grid').setAttribute('aria-activedescendant', S.rowSelId >= 0 ? 'ctr-' + S.rowSelId : '');
}

function tableKey(ev) {
  if (S.live) return;
  if (ev.target.closest && ev.target.closest('.dt-head')) return;
  var items = tableList.items || [];
  if (!items.length) return;
  var idx = -1;
  if (S.rowSelId >= 0) {
    for (var i = 0; i < items.length; i++) if (items[i].id === S.rowSelId) { idx = i; break; }
  }
  var page = Math.max(1, Math.floor($('ct-scroll').clientHeight / tableRowHeight()) - 1);
  var next = idx;
  switch (ev.key) {
    case 'ArrowDown': next = idx < 0 ? 0 : Math.min(items.length - 1, idx + 1); break;
    case 'ArrowUp': next = idx < 0 ? 0 : Math.max(0, idx - 1); break;
    case 'PageDown': next = idx < 0 ? 0 : Math.min(items.length - 1, idx + page); break;
    case 'PageUp': next = idx < 0 ? 0 : Math.max(0, idx - page); break;
    case 'Home': next = 0; break;
    case 'End': next = items.length - 1; break;
    case 'Enter': {
      if (idx >= 0 && items[idx].is_dir) {
        selectRow(items[idx], { focusGrid: true });
        focusNode(items[idx], { expand: true, reveal: true });
      }
      ev.preventDefault();
      return;
    }
    case 'Backspace': {
      ev.preventDefault();
      goUp();
      return;
    }
    case 'Escape': {
      if (S.mode === 'search' || S.mode === 'grep') { exitFind(); ev.preventDefault(); }
      return;
    }
    default: return;
  }
  ev.preventDefault();
  if (next < 0) next = 0;
  selectRow(items[next], { focusGrid: true });
  tableList.scrollToIndex(next);
}

// ------------------------------------------------------------------ tree key
function treeKey(ev) {
  if (S.live) return;
  var rows = S.treeRows || [];
  if (!rows.length) return;
  var idx = indexOfNode(rows, S.treeSel);
  var page = Math.max(1, Math.floor($('tree-scroll').clientHeight / treeRowHeight()) - 1);
  var next = idx;

  if (ev.key.length === 1 && !ev.ctrlKey && !ev.metaKey && !ev.altKey && ev.key !== ' ') {
    typeAhead(ev.key);
    ev.preventDefault();
    return;
  }

  switch (ev.key) {
    case 'ArrowDown': next = idx < 0 ? 0 : Math.min(rows.length - 1, idx + 1); break;
    case 'ArrowUp': next = idx < 0 ? 0 : Math.max(0, idx - 1); break;
    case 'ArrowRight':
      if (idx >= 0) {
        var n = rows[idx].node;
        if (n.is_dir && !S.expanded[n.id]) { toggleExpand(n.id); }
        else if (n.is_dir && rows[idx + 1] && rows[idx + 1].depth > rows[idx].depth) { next = idx + 1; }
      }
      break;
    case 'ArrowLeft':
      if (idx >= 0) {
        var n2 = rows[idx].node;
        if (n2.is_dir && S.expanded[n2.id]) { toggleExpand(n2.id); }
        else {
          for (var p = idx - 1; p >= 0; p--) {
            if (rows[p].depth < rows[idx].depth) { next = p; break; }
          }
        }
      }
      break;
    case 'Home': next = 0; break;
    case 'End': next = rows.length - 1; break;
    case 'PageDown': next = idx < 0 ? 0 : Math.min(rows.length - 1, idx + page); break;
    case 'PageUp': next = idx < 0 ? 0 : Math.max(0, idx - page); break;
    case 'Enter': {
      if (idx >= 0) {
        var node = rows[idx].node;
        selectTreeNode(node.id, { immediate: true, expand: true, reveal: false });
      }
      ev.preventDefault();
      return;
    }
    case ' ':
      if (idx >= 0) { toggleExpand(rows[idx].node.id); }
      ev.preventDefault();
      return;
    case 'Backspace': ev.preventDefault(); goUp(); return;
    case 'Escape': if (S.mode === 'search') { exitFind(); ev.preventDefault(); } return;
    default: return;
  }
  ev.preventDefault();
  if (next < 0) next = 0;
  if (next !== idx && rows[next]) {
    selectTreeNode(rows[next].node.id, { immediate: false });
    treeList.scrollToIndex(next);
  }
}

var typeBuf = '', typeAt = 0;
function typeAhead(ch) {
  var now = Date.now();
  if (now - typeAt > 700) typeBuf = '';
  typeAt = now;
  typeBuf += ch.toLowerCase();
  var rows = S.treeRows || [];
  var start = Math.max(0, indexOfNode(rows, S.treeSel));
  // A second letter may still fit the folder the first one found.
  for (var k = typeBuf.length > 1 ? 0 : 1; k <= rows.length; k++) {
    var i = (start + k) % rows.length;
    var name = (rows[i].node.name || '').toLowerCase();
    if (name.indexOf(typeBuf) === 0) {
      selectTreeNode(rows[i].node.id, { immediate: false });
      treeList.scrollToIndex(i);
      return;
    }
  }
}
