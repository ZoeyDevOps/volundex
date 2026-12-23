// Volundex page - expand by rule, groups, owners, several folders, ages

// ----------------------------------------------------- expand by rule
// Both commands expand from the scan root and stop at a fixed budget of
// folders and branch requests, so a deep tree cannot turn one click into
// thousands of fetches. Branches still load on demand and the tree list only
// ever mounts the visible window of rows.
function setXpStatus(text, title) {
  var box = $('xp-status');
  if (!box) return;
  box.textContent = text || '';
  box.title = title || text || '';
}
// Keep the expand-bar status text and its title in the active locale: the
// default note is re-applied at boot, after every scan reset and on a
// language switch, and a running expansion restates its progress.
function xpStatusDefault() {
  var note = xlate('expand-note', 'Loads branches as needed; the DOM stays virtual.');
  setXpStatus(note, note);
}
function refreshXpStatus() {
  var job = S.expandJob;
  if (job && !job.done) {
    setXpStatus(xlatef('xp-progress', [fmtInt(job.added), fmtInt(job.asked)],
        'Expanding · {0} folders, {1} branch requests…'),
      xlate('xp-progress-title', 'The tree keeps rendering only the visible rows.'));
  } else {
    xpStatusDefault();
  }
}

function expandStart(kind, value) {
  if (!S.ready) { toast(xlate('toast-scan-first', 'Scan something first'), 'bad'); return; }
  if (S.expandJob && !S.expandJob.done) finishExpand(true);
  var job = { levels: 0, size: 0, added: 0, asked: 0, capped: false, done: false,
    busy: false, guard: 0, timer: 0, kind: kind };
  if (kind === 'levels') {
    job.levels = clamp(parseInt(value, 10) || 1, 1, EXPAND_MAX_LEVEL);
  } else {
    job.size = Math.max(0, parseInt(value, 10) || 0);
    if (!job.size) { toast(xlate('toast-enter-size', 'Enter a size such as 1G or 250M'), 'bad'); return; }
  }
  S.expandJob = job;
  setXpStatus(kind === 'levels'
      ? xlatef(job.levels === 1 ? 'xp-start-level-one' : 'xp-start-level-many', [job.levels],
        'Expanding {0} level' + (job.levels === 1 ? '' : 's') + '…')
      : xlatef('xp-start-size', [fmtBytes(job.size)], 'Expanding folders ≥ {0}…'),
    xlatef('xp-start-title', [EXPAND_MAX_FOLDERS, EXPAND_FETCH_CAP],
      'Loads branches on demand; capped at {0} folders and {1} requests.'));
  expandRun();
}

function expandRun() {
  var job = S.expandJob;
  if (!job || job.done || job.busy || !S.ready) return;
  job.busy = true;
  job.guard++;
  var added = 0, asked = 0, pending = 0;
  var stack = [{ id: 0, depth: 0 }];
  var seen = {};
  while (stack.length && job.added < EXPAND_MAX_FOLDERS) {
    var cur = stack.pop();
    if (seen[cur.id]) continue;
    seen[cur.id] = true;
    var e = S.children[cur.id];
    if (!e || !e.items.length) continue;
    for (var i = 0; i < e.items.length && job.added < EXPAND_MAX_FOLDERS; i++) {
      var n = e.items[i];
      if (!n.is_dir) continue;
      var level = cur.depth + 1;
      if (job.size > 0) {
        if ((n.size || 0) < job.size) continue;
      } else if (level > job.levels) {
        continue;
      }
      var kid = S.children[n.id];
      if (!S.expanded[n.id]) { S.expanded[n.id] = true; added++; job.added++; }
      if (!kid) {
        if (job.asked + asked < EXPAND_FETCH_CAP) { ensureChildren(n.id); asked++; }
        else job.capped = true;
      } else if (kid.loading) {
        pending++;
      } else if (!kid.complete) {
        if (job.asked + asked < EXPAND_FETCH_CAP) { fetchPage(kid, kid.items.length); asked++; }
        else { pending++; job.capped = true; }
      } else {
        stack.push({ id: n.id, depth: level });
      }
    }
  }
  job.asked += asked;
  job.busy = false;
  rebuildTree();
  if (job.added >= EXPAND_MAX_FOLDERS) job.capped = true;
  if (added || asked) {
    setXpStatus(xlatef('xp-progress', [fmtInt(job.added), fmtInt(job.asked)],
        'Expanding · {0} folders, {1} branch requests…'),
      xlate('xp-progress-title', 'The tree keeps rendering only the visible rows.'));
  }
  if ((!added && !asked && !pending) || job.guard > 80) { finishExpand(false); return; }
  clearTimeout(job.timer);
  job.timer = setTimeout(expandRun, asked || pending ? 200 : 60);
}

function finishExpand(cancelled) {
  var job = S.expandJob;
  if (!job || job.done) return;
  job.done = true;
  clearTimeout(job.timer);
  S.expandJob = null;
  var rows = (S.treeRows || []).length;
  var msg;
  if (!job.added) {
    msg = cancelled ? xlate('xp-stopped', 'Expansion stopped') :
      (job.size ? xlatef('xp-none-at-size', [fmtBytes(job.size)], 'No folder is at least {0}')
        : xlate('xp-nothing', 'Nothing left to expand'));
  } else {
    msg = xlatef(job.added === 1 ? 'xp-expanded-one' : 'xp-expanded-many', [fmtInt(job.added)],
        job.added === 1 ? 'Expanded {0} folder' : 'Expanded {0} folders') +
      (job.capped ? xlatef('xp-capped', [fmtInt(EXPAND_MAX_FOLDERS), fmtInt(EXPAND_FETCH_CAP)],
        ' (stopped at the ' + fmtInt(EXPAND_MAX_FOLDERS) + '-folder / ' +
        fmtInt(EXPAND_FETCH_CAP) + '-request cap)') : '') +
      ' · ' + xlatef('tree-count-rows', [fmtInt(rows)], '{0} rows');
  }
  setXpStatus(msg, xlatef('xp-status-title-suffix', [msg], msg + ' — the tree mounts only the rows on screen.'));
  if (!cancelled && job.added) toast(msg);
}

// ---------------------------------------------------------- group view
function groupRows() {
  var d = S.dockData.ext;
  if (!d) return null;
  var rows = [];
  var byKey = {};
  S.groups.forEach(function (g) {
    var r = { key: g.key, label: groupLabel(g), swatch: g.swatch, bytes: 0, files: 0, exts: 0 };
    rows.push(r);
    byKey[g.key] = r;
  });
  var total = 0, exts = 0;
  d.list.forEach(function (e) {
    var r = byKey[groupOfExt(e.ext)] || byKey.other;
    if (!r) return;
    r.bytes += e.bytes || 0;
    r.files += e.files || 0;
    r.exts += 1;
    total += e.bytes || 0;
    exts += 1;
  });
  var max = 0;
  rows.forEach(function (r) { if (r.bytes > max) max = r.bytes; });
  return { rows: rows, total: total, max: max, exts: exts, capped: d.list.length >= 500 };
}

function renderGroups() {
  var d = groupRows();
  if (!d) return;
  var body = $('grp-body');
  if (!body) return;
  body.textContent = '';
  var active = S.filters.group;
  var frag = document.createDocumentFragment();
  d.rows.forEach(function (r, idx) {
    var tr = document.createElement('tr');
    if (idx % 2) tr.className = 'alt';
    if (r.key === active) tr.className = (tr.className ? tr.className + ' ' : '') + 'gsel';
    var td = el('td');
    var b = el('button', 'gbtn');
    b.type = 'button';
    b.dataset.group = r.key;
    b.setAttribute('aria-pressed', r.key === active ? 'true' : 'false');
    b.title = xlatef('grp-btn-title', [r.label, fmtBytes(r.bytes), fmtInt(r.files),
      r.key === active ? xlate('grp-btn-clear', 'Click to clear this filter.')
        : xlate('grp-btn-filter', 'Click to show only these files in the contents table.')],
      r.label + ' — ' + fmtBytes(r.bytes) + ' in ' + fmtInt(r.files) + ' files.');
    var sw = el('span', 'gsw');
    layout(sw).setProperty('--sw', r.swatch);
    sw.setAttribute('aria-hidden', 'true');
    b.appendChild(sw);
    b.appendChild(el('span', 'gname', r.label));
    td.appendChild(b);
    tr.appendChild(td);
    tr.appendChild(el('td', 'num', fmtBytes(r.bytes)));
    tr.appendChild(el('td', 'num', d.total ? fmtPct(100 * r.bytes / d.total) : '—'));
    var bc = el('td', 'barcell');
    bc.appendChild(barEl(d.max ? r.bytes / d.max : 0));
    tr.appendChild(bc);
    tr.appendChild(el('td', 'num', fmtInt(r.files)));
    tr.appendChild(el('td', 'num', fmtInt(r.exts)));
    frag.appendChild(tr);
  });
  body.appendChild(frag);
  var st = $('grp-state');
  st.hidden = d.exts > 0;
  if (!d.exts) st.textContent = xlate('grp-no-exts', 'No extensions in this scan.');
  $('grp-summary').textContent = xlatef('grp-summary', [fmtBytes(d.total), fmtInt(d.exts),
    d.capped ? xlate('grp-summary-capped', ' (first 500 — API cap)') : ''],
    fmtBytes(d.total) + ' · ' + fmtInt(d.exts) + ' extensions');
  setDockMeta(xlatef('grp-meta', [fmtBytes(d.total)], fmtBytes(d.total) + ' in 7 groups'),
    xlate('grp-meta-title', 'File-type groups over the whole scan. Logical bytes; the extension list is capped at 500 entries by the API.'),
    'groups');
  updateFilterSummary();
}

function renderGroupEditor() {
  var box = $('grp-fields');
  if (!box) return;
  box.textContent = '';
  S.groups.forEach(function (g) {
    if (g.key === 'other') return;
    var f = el('label', 'gfield');
    f.appendChild(el('span', null, groupLabel(g)));
    var ta = document.createElement('textarea');
    ta.className = 'input';
    ta.spellcheck = false;
    ta.value = g.exts.join(', ');
    ta.dataset.group = g.key;
    ta.setAttribute('aria-label', xlatef('grp-exts-aria', [groupLabel(g)], groupLabel(g) + ' extensions'));
    f.appendChild(ta);
    box.appendChild(f);
  });
}

function applyGroupEditor() {
  var tas = $('grp-fields').querySelectorAll('textarea[data-group]');
  var lists = {};
  var i, k;
  for (i = 0; i < tas.length; i++) {
    var key = tas[i].dataset.group;
    var raw = String(tas[i].value || '').split(/[\s,;]+/);
    var arr = [];
    for (k = 0; k < raw.length; k++) {
      var e = normExt(raw[k]);
      if (e && arr.indexOf(e) < 0) arr.push(e);
    }
    lists[key] = arr;
  }
  var win = {};
  S.groups.forEach(function (g) {
    if (lists[g.key]) lists[g.key].forEach(function (e) { win[e] = g.key; });
  });
  S.groups.forEach(function (g) {
    if (g.key === 'other') { g.exts = []; return; }
    var src = lists[g.key] || [];
    g.exts = src.filter(function (e) { return win[e] === g.key; });
  });
  buildGroupIndex();
  saveGroupTable();
  renderGroupEditor();
  renderGroups();
  refreshTable();
  $('grp-edit-state').textContent = xlatef('grp-saved', [fmtInt(Object.keys(S.extGroup).length)],
    'Saved — ' + fmtInt(Object.keys(S.extGroup).length) + ' extensions mapped.');
  toast(xlate('toast-groups-saved', 'File-type groups saved'));
}

function resetGroupTable() {
  askConfirm(xlate('confirm-groups-reset', 'Reset the file-type groups to the built-in defaults? Custom mappings will be lost.'),
    xlate('confirm-reset-yes', 'Reset'), xlate('confirm-cancel', 'Cancel'), resetGroupTableNow);
}

function resetGroupTableNow() {
  S.groups = GROUP_DEFAULTS.map(function (g) {
    return { key: g.key, label: g.label, swatch: g.swatch, exts: g.exts.slice() };
  });
  buildGroupIndex();
  saveGroupTable();
  renderGroupEditor();
  renderGroups();
  refreshTable();
  $('grp-edit-state').textContent = xlate('grp-defaults-restored', 'Defaults restored.');
  toast(xlate('toast-groups-reset', 'File-type groups reset to defaults'));
}

// ---------------------------------------------------------------- owners
// The API annotates rows with their owner when asked (owner=1). A file row
// already carries the owner of the folder that holds it, which is the same
// rule report.cpp's owner column uses; when even that lookup failed the row
// has an empty owner and is counted as Unresolved rather than guessed.
function ownerOfItem(it) {
  if (it && it.owner) return it.owner;
  var e = S.focus ? S.children[S.focus.id] : null;
  var fo = e && e.node ? e.node.owner : '';
  return fo || '';
}

function currentFolderEntry() {
  if (!S.focus) return null;
  return S.children[S.focus.id] || null;
}

// One request fills the entry with owner-annotated rows. The page size is
// what was already loaded, so paging does not regress.
function refetchWithOwner(e) {
  var gen = S.gen;
  var n = Math.max(1, Math.min(PAGE, e.items.length || PAGE));
  var url = API + '/scans/' + encodeURIComponent(S.scanId) + '/children/' + e.id +
    '?limit=' + n + '&offset=0&sort=size&order=desc&owner=1';
  return apiFetch(url, { timeout: 60000 }).then(function (res) {
    if (gen !== S.gen) return;
    if (res.node) {
      e.node = normalizeNode(res.node);
      S.byId[e.node.id] = e.node;
      if (S.focus && S.focus.id === e.node.id) S.focus = e.node;
      if (e.node.id === 0) S.root = e.node;
    }
    registerNodes(e.id, exactShares(res));
    e.items = res.children || [];
    e.total = res.total || e.items.length;
    e.offset = e.items.length;
    e.complete = e.items.length >= e.total;
    e.ownerLoaded = true;
    renderTable();
    renderInspector();
  });
}

function loadOwners(force) {
  if (!S.ready) return;
  var e = currentFolderEntry();
  var st = $('own-state');
  if (!e) {
    st.textContent = xlate('own-open-folder', 'Open a folder to see who owns its contents.');
    st.hidden = false;
    return;
  }
  $('own-scope').textContent = S.focus.path || S.focus.name || '—';
  $('own-scope').title = xlate('tip-own-scope', 'Space in this folder, grouped by owner');
  if (!force && S.dockData.owners && S.dockData.owners.for === S.focus.id) { renderOwners(); return; }
  if (!S.wantOwner) {
    // Ask every later page for owners too, and remember the choice: the
    // Owner column is worth its ~50 us per row once the user has asked for
    // the Owners view, and a reload should not silently lose it.
    S.wantOwner = true;
    storeSet('volundex.wantOwner', '1');
  }
  if (e.items.length && e.items[0].owner !== undefined) { renderOwners(); return; }
  st.textContent = xlate('own-resolving', 'Resolving owners from the file system…');
  st.hidden = false;
  $('own-body').textContent = '';
  refetchWithOwner(e).then(function () {
    if (S.dockTab === 'owners') renderOwners();
    if (S.loadPhase) bumpLoad();
  }).catch(function (err) {
    st.textContent = xlatef('own-failed', [err.message], 'Could not resolve owners: {0}');
    st.hidden = false;
  });
}

function renderOwners() {
  var e = currentFolderEntry();
  if (!e || !S.focus) return;
  var map = {}, order = [];
  var total = 0, unresolved = 0;
  for (var i = 0; i < e.items.length; i++) {
    var it = e.items[i];
    var o = ownerOfItem(it);
    if (!o) unresolved++;
    var key = o || '\u0000';
    var g = map[key];
    if (!g) {
      g = map[key] = { owner: o, size: 0, alloc: 0, files: 0, dirs: 0, rows: 0 };
      order.push(key);
    }
    g.size += it.size || 0;
    g.alloc += it.alloc || 0;
    g.rows += 1;
    if (it.is_dir) { g.dirs += 1; g.files += it.files || 0; }
    else { g.files += 1; }
    total += it.size || 0;
  }
  var list = [];
  for (var k = 0; k < order.length; k++) list.push(map[order[k]]);
  list.sort(function (a, b) { return b.size - a.size; });
  var max = list.length ? list[0].size : 0;

  var body = $('own-body');
  body.textContent = '';
  var frag = document.createDocumentFragment();
  list.forEach(function (g, idx) {
    var tr = document.createElement('tr');
    if (idx % 2) tr.className = 'alt';
    var unres = xlate('own-unresolved-label', 'Unresolved');
    var nm = el('td', 'path', g.owner || unres);
    nm.title = g.owner || xlate('tip-own-unresolved', 'Owner could not be resolved: an unmapped SID, a denied ACL, or a volume without security data');
    tr.appendChild(nm);
    tr.appendChild(el('td', 'num', fmtBytes(g.size)));
    var share = total ? 100 * g.size / total : 0;
    tr.appendChild(el('td', 'num', total ? fmtPct(share) : '—'));
    var bc = el('td', 'barcell');
    bc.appendChild(barEl(max ? g.size / max : 0));
    tr.appendChild(bc);
    tr.appendChild(el('td', 'num', fmtInt(g.files)));
    tr.appendChild(el('td', 'num', fmtInt(g.dirs)));
    tr.title = xlatef('own-row-title', [g.owner || unres, fmtInt(g.rows), fmtBytes(g.size),
      S.price > 0 ? xlatef('own-row-est', [fmtMoney(costOf(g.alloc))], ' · est. {0}') : ''],
      (g.owner || unres) + ' · ' + fmtInt(g.rows) + ' items · ' + fmtBytes(g.size));
    frag.appendChild(tr);
  });
  body.appendChild(frag);

  var st = $('own-state');
  st.hidden = list.length > 0;
  if (!list.length) st.textContent = xlate('own-no-rows', 'No rows loaded in this folder yet.');
  var partial = e.items.length < e.total
    ? xlatef('own-partial', [fmtInt(e.items.length), fmtInt(e.total)], ' · {0} of {1} rows loaded')
    : '';
  $('own-summary').textContent = xlatef(list.length === 1 ? 'own-summary-one' : 'own-summary',
    [fmtInt(list.length), fmtBytes(total), partial,
      unresolved ? xlatef('own-summary-unresolved', [fmtInt(unresolved)], ' · {0} unresolved') : ''],
    fmtInt(list.length) + (list.length === 1 ? ' owner · ' : ' owners · ') + fmtBytes(total));
  S.dockData.owners = { for: S.focus.id, list: list, total: total, unresolved: unresolved };
  setDockMeta(xlatef(list.length === 1 ? 'own-meta-one' : 'own-meta',
      [fmtInt(list.length), fmtBytes(total)],
      fmtInt(list.length) + (list.length === 1 ? ' owner · ' : ' owners · ') + fmtBytes(total)),
    xlate('own-meta-title', 'Space in this folder grouped by owner. The percentage column is of the folder, not of the volume; ' +
      'owners have no quota column because the API exposes no quota data.'), 'owners');
}

// ================================================== multi-root comparison
// A scan over several targets is served as one tree under a virtual root
// literally named "(multi)"; its direct children are the scanned roots, each
// named with its full path. The strip compares them side by side: size,
// files and share of the whole scan, sortable, each row a jump into that
// root. A defensive secondary test accepts a merged tree whose root was
// renamed, so the strip never depends on one magic string alone.
function isMultiRoot() {
  if (!S.root || !S.ready) return false;
  if (S.root.name === '(multi)') return true;
  var e = S.children[0];
  if (!e) return false;
  var roots = 0;
  for (var i = 0; i < e.items.length; i++) {
    var n = e.items[i];
    if (n.is_dir && /^[A-Za-z]:[\\/]/.test(n.name || '')) roots++;
  }
  return roots > 1;
}

function multiRootRows() {
  var e = S.children[0];
  if (!e) return [];
  return e.items.filter(function (n) { return n.is_dir; });
}

function renderMultiStrip() {
  var strip = $('multi-strip');
  if (!strip) return;
  if (!isMultiRoot()) { strip.hidden = true; return; }
  var roots = multiRootRows();
  if (roots.length < 2) { strip.hidden = true; return; }

  var total = 0;
  for (var i = 0; i < roots.length; i++) total += roots[i].size || 0;
  if (!total) total = S.rootSize || 1;
  var key = S.multiSort.key;
  var dir = S.multiSort.order === 'asc' ? 1 : -1;
  var ordered = roots.slice().sort(function (a, b) {
    var r;
    if (key === 'name') {
      var an = (a.name || '').toLowerCase();
      var bn = (b.name || '').toLowerCase();
      r = an < bn ? -1 : an > bn ? 1 : 0;
    } else if (key === 'files') {
      r = (a.files || 0) - (b.files || 0);
    } else {
      r = (a.size || 0) - (b.size || 0);   // size and pct order the same way
    }
    if (!r) r = (a.name || '') < (b.name || '') ? -1 : 1;
    return r * dir;
  });

  var max = 0;
  for (var j = 0; j < ordered.length; j++) max = Math.max(max, ordered[j].size || 0);
  var body = $('multi-strip-rows');
  body.textContent = '';
  var frag = document.createDocumentFragment();
  var focusId = S.focus ? S.focus.id : -1;
  ordered.forEach(function (n, idx) {
    var row = el('div', 'ms-row' + (idx % 2 ? ' alt' : ''));
    row.dataset.id = n.id;
    // The row the current folder belongs to (or IS) gets the location tint.
    if (focusId >= 0 && (focusId === n.id || isAncestor(n.id, focusId))) row.classList.add('here');
    var open = el('button', 'ms-name', n.name || xlate('root-label', '(root)'));
    open.type = 'button';
    open.title = xlatef('root-open-title', [n.name || xlate('root-label', '(root)')],
      (n.name || '(root)') + ' — open this root in the tree');
    row.appendChild(open);
    row.appendChild(el('span', 'ms-cell num', fmtBytes(n.size)));
    row.appendChild(el('span', 'ms-cell num', fmtInt(n.files)));
    row.appendChild(el('span', 'ms-cell num',
      fmtPct(total ? (100 * (n.size || 0) / total) : 0)));
    var bc = el('span', 'ms-bar');
    var b = el('span', 'bar');
    var f = el('i');
    layout(f).width = (max ? clamp((n.size || 0) / max * 100, 0, 100) : 0).toFixed(2) + '%';
    b.appendChild(f);
    bc.appendChild(b);
    row.appendChild(bc);
    frag.appendChild(row);
  });
  body.appendChild(frag);

  // Sort buttons state
  var head = $('multi-strip-head');
  if (head) {
    var btns = head.querySelectorAll('.ms-sort');
    for (var bi = 0; bi < btns.length; bi++) {
      var bk = btns[bi].dataset.msort;
      var on = bk === key;
      btns[bi].setAttribute('aria-sort', on ? (dir === 1 ? 'ascending' : 'descending') : 'none');
      btns[bi].classList.toggle('on', on);
    }
  }
  var count = $('multi-strip-count');
  if (count) {
    count.textContent = xlatef(roots.length === 1 ? 'roots-one' : 'roots-many', [fmtInt(roots.length)],
      roots.length === 1 ? '{0} root' : '{0} roots');
    count.title = xlate('tip-roots-row', 'Each row is one scanned root; click a row to open it');
  }
  strip.hidden = false;
}

// ------------------------------------------------------------ age cut points
function ageWord(d) {
  d = Math.max(1, Math.round(d));
  if (d > 60 && d % 365 === 0) {
    var y = d / 365;
    return xlatef(y === 1 ? 'age-year' : 'age-years', [y], y === 1 ? '{0} year' : '{0} years');
  }
  if (d > 60 && d % 30 === 0) {
    var m = d / 30;
    return xlatef(m === 1 ? 'age-month' : 'age-months', [m], m === 1 ? '{0} month' : '{0} months');
  }
  return xlatef(d === 1 ? 'age-day' : 'age-days', [d], d === 1 ? '{0} day' : '{0} days');
}

// The groups in the reader's language; the server names them in English.
function ageLabels() {
  var b = S.ageBounds, out = [];
  out.push('< ' + ageWord(b[0]));
  for (var i = 1; i < b.length; i++) out.push(ageWord(b[i - 1]) + ' – ' + ageWord(b[i]));
  out.push('≥ ' + ageWord(b[b.length - 1]));
  return out;
}
function agePreview() {
  return ageLabels().join(' · ');
}

function renderAgeHint() {
  var h = $('age-hint');
  if (h) h.textContent = agePreview();
}

function ageCutsMessage(msg) {
  var box = $('age-cuts-err');
  if (!box) {
    if (!msg) return;
    box = el('span', 'field-err');
    box.id = 'age-cuts-err';
    box.setAttribute('role', 'alert');
    layout(box).color = 'var(--err, #c0392b)';
    layout(box).fontSize = '11px';
    layout(box).marginLeft = 'var(--space-2)';
    var anchor = $('age-hint');
    var host = anchor && anchor.parentNode ? anchor.parentNode
      : ($('age-b4') && $('age-b4').parentNode ? $('age-b4').parentNode.parentNode : null);
    if (host && anchor) host.insertBefore(box, anchor.nextSibling);
    else if (host) host.appendChild(box);
  }
  if (msg) { box.textContent = msg; box.hidden = false; }
  else { box.textContent = ''; box.hidden = true; }
}

function clearAgeErrors() {
  ['age-b1', 'age-b2', 'age-b3', 'age-b4'].forEach(function (id) {
    var an = $(id);
    if (!an) return;
    an.classList.remove('bad');
    an.removeAttribute('aria-invalid');
    an.removeAttribute('aria-describedby');
  });
  ageCutsMessage('');
}

function syncAgeInputs() {
  for (var i = 0; i < 4; i++) {
    var n = $('age-b' + (i + 1));
    if (!n) continue;
    n.value = String(S.ageBounds[i]);
  }
  clearAgeErrors();
  renderAgeHint();
}

function readAgeInputs() {
  var b = [];
  var bad = false;
  for (var i = 0; i < 4; i++) {
    var n = $('age-b' + (i + 1));
    var v = n ? parseInt(n.value, 10) : NaN;
    var ok = v > 0 && v <= 365000 && (i === 0 || (!bad && v > b[i - 1]));
    if (n) {
      n.classList.toggle('bad', !ok);
      if (ok) {
        n.removeAttribute('aria-invalid');
        n.removeAttribute('aria-describedby');
      } else {
        n.setAttribute('aria-invalid', 'true');
        n.setAttribute('aria-describedby', 'age-cuts-err');
      }
    }
    if (!ok) { bad = true; continue; }
    b.push(v);
  }
  if (bad || b.length !== 4) {
    ageCutsMessage(xlate('toast-age-cuts', 'Cut points must be whole days, in ascending order'));
    return null;
  }
  ageCutsMessage('');
  S.ageBounds = b;
  storeSet('volundex.ageBounds', b.join(','));
  renderAgeHint();
  return b;
}
