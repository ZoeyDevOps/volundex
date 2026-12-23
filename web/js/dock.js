// Volundex page - the panel at the bottom: types, ages, drives, history

// -------------------------------------------------------------------- dock
function selectDock(tab) {
  S.dockTab = tab;
  $('dock-body').setAttribute('aria-labelledby', 'tab-' + tab);
  var tabs = ['extensions', 'groups', 'owners', 'ages', 'top', 'dupes', 'diff', 'history'];
  tabs.forEach(function (t) {
    var btn = $('tab-' + t), panel = $('panel-' + t);
    var on = t === tab;
    if (btn) { btn.setAttribute('aria-selected', on ? 'true' : 'false'); btn.tabIndex = on ? 0 : -1; }
    if (panel) panel.hidden = !on;
  });
  // Each tab owns its footer figure; restoring it avoids the last tab's
  // number hanging under a panel that has not loaded yet.
  var meta = S.dockMeta[tab];
  var dm = $('dock-meta');
  if (dm) { dm.textContent = meta ? meta.text : ''; dm.title = meta ? meta.title : ''; }
  var selTab = $('tab-' + tab);
  if (selTab && selTab.scrollIntoView) {
    try { selTab.scrollIntoView({ block: 'nearest', inline: 'nearest' }); } catch (e) {}
  }
  loadDock(tab);
}

function setDockMeta(text, title, tab) {
  // Panels render whether or not they are the visible tab, so the footer
  // figure is stored against the tab it describes and only written to the
  // bar when that tab is the current one.
  var key = tab || S.dockTab;
  S.dockMeta[key] = { text: text || '', title: title || text || '' };
  if (key !== S.dockTab) return;
  var m = $('dock-meta');
  if (m) { m.textContent = text || ''; m.title = title || text || ''; }
}

function clearDock() {
  ['ext-body', 'age-body', 'top-body', 'dup-body', 'diff-body', 'grp-body', 'own-body'].forEach(function (id) {
    var n = $(id); if (n) n.textContent = '';
  });
  $('dock-meta').textContent = '';
  $('dock-meta').title = '';
  S.dockMeta = {};
  $('grp-summary').textContent = '';
  $('own-summary').textContent = '';
  $('own-scope').textContent = '—';
  $('dup-summary').textContent = '';
  $('diff-summary').textContent = '';
  setDockIdleStates();
}

// The empty-state sentence each dock panel shows before a scan finishes.
// Factored out so a language switch can repaint them without clearing data.
function setDockIdleStates() {
  $('ext-state').textContent = xlate('dstate-ext', 'Extensions appear after a scan finishes.');
  $('ext-state').hidden = false;
  $('grp-state').textContent = xlate('dstate-grp', 'Available when the scan finishes.');
  $('grp-state').hidden = false;
  $('own-state').textContent = xlate('dstate-own', 'Owner names arrive from the API when it can resolve them; a file with no owner of its own is counted against the folder that holds it.');
  $('own-state').hidden = false;
  $('age-state').textContent = xlate('dstate-age', 'Age buckets appear after a scan finishes.');
  $('age-state').hidden = false;
  $('top-state').textContent = xlate('dstate-top', 'The largest files appear after a scan finishes.');
  $('top-state').hidden = false;
  $('dup-state').textContent = xlate('dstate-dup', 'Hashes same-size candidates on demand; nothing is read until you ask.');
  $('dup-state').hidden = false;
  $('diff-state').textContent = xlate('dstate-diff', 'Snapshots record per-folder totals so two points in time can be compared.');
  $('diff-state').hidden = false;
}

function loadDock(tab) {
  // History / Schedules is global read-only state, so it loads before any
  // scan has finished.
  if (tab === 'history') { loadHistoryPanel(false); return; }
  if (!S.ready) return;
  if (tab === 'extensions') loadExtensions();
  else if (tab === 'groups') loadGroups();
  else if (tab === 'owners') loadOwners(false);
  else if (tab === 'ages') loadAges();
  else if (tab === 'top') loadTop();
  else if (tab === 'diff') loadSnapshots().then(renderDiffState);
}

// One request feeds both the Extensions table and the Groups legend; the
// promise is cached so switching tabs cannot fire a second scan of the tree.
function fetchExtensions() {
  if (S.dockData.ext) return Promise.resolve(S.dockData.ext);
  if (S.dockData.extP) return S.dockData.extP;
  var gen = S.gen;
  var p = apiFetch(API + '/scans/' + encodeURIComponent(S.scanId) + '/extensions?limit=500', { timeout: 45000 })
    .then(function (r) {
      if (gen !== S.gen) return null;
      var total = 0, max = 1;
      var list = r.extensions || [];
      list.forEach(function (e) { total += e.bytes; if (e.bytes > max) max = e.bytes; });
      S.dockData.ext = { list: list, total: total, max: max };
      return S.dockData.ext;
    });
  S.dockData.extP = p;
  p.catch(function () { S.dockData.extP = null; });
  return p;
}

function loadExtensions() {
  if (S.dockData.ext) { renderExtensions(); return; }
  fetchExtensions().then(function (d) {
    if (!d) return;
    renderExtensions();
    if (S.loadPhase) bumpLoad();
  }).catch(function (e) {
    $('ext-state').textContent = e.message;
    $('ext-state').hidden = false;
    if (S.loadPhase) bumpLoad();
  });
}

// Groups share the extension table: the legend is a regrouping of it, so a
// scan is read once no matter which of the two panels is open.
function loadGroups() {
  if (!S.ready) return;
  if (S.dockData.ext) { renderGroups(); return; }
  fetchExtensions().then(function (d) {
    if (!d) return;
    renderExtensions();
    renderGroups();
    if (S.loadPhase) bumpLoad();
  }).catch(function (e) {
    $('grp-state').textContent = xlatef('ext-error', [e.message], 'Could not read the extension table: {0}');
    $('grp-state').hidden = false;
  });
}

function renderExtensions() {
  var d = S.dockData.ext;
  if (!d) return;
  var body = $('ext-body');
  body.textContent = '';
  $('ext-state').hidden = d.list.length > 0;
  var frag = document.createDocumentFragment();
  d.list.forEach(function (e, i) {
    var tr = document.createElement('tr');
    if (i % 2) tr.className = 'alt';
    var extTd = el('td', 'path', e.ext || xlate('ext-none', '(none)'));
    extTd.title = e.ext || xlate('ext-none', '(none)');
    tr.appendChild(extTd);
    tr.appendChild(el('td', 'num', fmtBytes(e.bytes)));
    var bc = el('td', 'barcell');
    bc.appendChild(barEl(d.total ? e.bytes / d.total : 0));
    tr.appendChild(bc);
    tr.appendChild(el('td', 'num', fmtInt(e.files)));
    frag.appendChild(tr);
  });
  body.appendChild(frag);
  setDockMeta(xlatef('ext-meta', [fmtInt(d.list.length), fmtBytes(d.total)],
      fmtInt(d.list.length) + ' extensions · ' + fmtBytes(d.total)),
    xlate('ext-meta-title', 'Extensions by total logical size across the whole scan'), 'extensions');
}

// Both views use the same response and cut points. A stale response
// from a previous scan or a previous edit cannot overwrite a newer set.
function loadCore() {
  loadAges(false, true);
}
function renderCore() {
  var box = $('core-sample'), bar = $('cs-bar'), key = $('cs-key');
  if (!box || !S.core) return;
  var labels = ageLabels();
  var total = S.core.reduce(function (s, b) { return s + (b.bytes || 0); }, 0);
  box.hidden = !total;
  bar.textContent = '';
  key.textContent = '';
  for (var i = 4; i >= 0 && total; i--) {
    var b = S.core[i];
    if (!b.bytes) continue;
    var name = labels[i];
    var seg = el('span', 'cs-seg cs-' + (i + 1));
    layout(seg).flexGrow = String(Math.max(b.bytes / total, 0.002) * 1000);
    seg.title = xlatef('core-age-tip', [name, fmtBytes(b.bytes), fmtInt(b.files), fmtPct(b.bytes / total * 100)], '{0}: {1} in {2} files ({3})');
    bar.appendChild(seg);
    // The entry below the strip is the control: big enough to hit however
    // small the share is, and the one the keyboard and a screen reader meet.
    var k = el('button', 'cs-item');
    k.type = 'button';
    k.title = seg.title;
    k.setAttribute('aria-label', seg.title);
    k.addEventListener('click', openAges);
    k.appendChild(el('i', 'cs-' + (i + 1)));
    k.appendChild(document.createTextNode(name + ' '));
    k.appendChild(el('b', null, fmtBytes(b.bytes)));
    key.appendChild(k);
  }
}
function openAges() {
  if (dockIsCollapsed()) $('dock-toggle').click();
  selectDock('ages');
}
function dockIsCollapsed() {
  var d = $('dock');
  return !!d && d.classList.contains('collapsed');
}

// ---- drives: the start page offers them, the status bar shows what is free
function loadDrives() {
  return apiGet('/drives').then(function (r) {
    S.drives = r.drives || [];
    S.home = r.home || '';
    renderDrives();
    syncWelcomeShortcuts();
  }).catch(function () {});
}
function renderDrives() {
  var box = $('drives');
  if (box) {
    box.textContent = '';
    (S.drives || []).forEach(function (d) {
      var b = el('button', 'drive');
      b.type = 'button';
      b.title = xlatef('tip-chip-scan', [d.path], 'One click — scan {0}');
      b.appendChild(el('span', 'drive-name', (d.label || xlate('drive-unnamed', 'Local disk')) + ' (' + d.path.replace(/\\$/, '') + ')'));
      b.appendChild(el('span', 'drive-free', xlatef('drive-free', [fmtBytes(d.free), fmtBytes(d.capacity)], '{0} free of {1}')));
      b.appendChild(barEl(1 - d.free / d.capacity));
      b.addEventListener('click', function () { $('scan-path').value = d.path; startScan(); });
      box.appendChild(b);
    });
// A drive with a card needs no chip as well.
    Array.prototype.forEach.call(document.querySelectorAll('.chipbtn[data-path]:not([id])'), function (b) {
      b.hidden = (S.drives || []).some(function (d) { return d.path === b.dataset.path; });
    });
  }
  var free = $('st-free'), p = String((S.scan && S.scan.path) || '').slice(0, 2).toUpperCase();
  var hit = (S.drives || []).filter(function (d) { return d.path.slice(0, 2).toUpperCase() === p; })[0];
  if (free) free.textContent = hit && S.scan ? fmtBytes(hit.free) : '—';
}

function loadAges(force, summaryOnly) {
  var key = S.ageBounds.join(',');
  if (!force && S.dockData.ages && S.dockData.ages.key === key) { if (!summaryOnly) renderAges(); return; }
  var gen = S.gen;
  // Cut points travel as days; the server re-buckets the tree it already
  // holds, so editing them costs one in-memory pass and never a rescan.
  apiFetch(API + '/scans/' + encodeURIComponent(S.scanId) + '/ages?bounds=' + key, { timeout: 45000 }).then(function (r) {
    if (gen !== S.gen || key !== S.ageBounds.join(',')) return;
    var total = 0, max = 1;
    var list = r.buckets || [];
    list.forEach(function (b) { total += b.bytes; if (b.bytes > max) max = b.bytes; });
    S.dockData.ages = { list: list, total: total, max: max, key: key, echo: r.bounds || '' };
    S.core = list.length === 5 ? list : [];
    renderCore();
    if (summaryOnly) $('core-sample').classList.add('grow-in');
    if (!summaryOnly || S.dockTab === 'ages') renderAges();
  }).catch(function (e) {
    if (gen !== S.gen || key !== S.ageBounds.join(',')) return;
    $('age-state').textContent = e.message; $('age-state').hidden = false; });
}

function renderAges() {
  var d = S.dockData.ages;
  if (!d) return;
  var body = $('age-body');
  body.textContent = '';
  $('age-state').hidden = d.list.length > 0;
  var frag = document.createDocumentFragment();
  var max = 1;
  d.list.forEach(function (b) { if (b.bytes > max) max = b.bytes; });
  d.list.forEach(function (b, i) {
    var tr = document.createElement('tr');
    if (i % 2) tr.className = 'alt';
    var ageName = d.echo && d.list.length === S.ageBounds.length + 1 ? ageLabels()[i] : b.bucket;
    var ageTd = el('td', null, ageName);
    ageTd.title = ageName;
    tr.appendChild(ageTd);
    tr.appendChild(el('td', 'num', fmtBytes(b.bytes)));
    var bc = el('td', 'barcell');
    bc.appendChild(barEl(d.total ? b.bytes / d.total : 0));
    tr.appendChild(bc);
    tr.appendChild(el('td', 'num', fmtInt(b.files)));
    frag.appendChild(tr);
  });
  body.appendChild(frag);
  var custom = !!d.echo;
  setDockMeta(xlatef('ages-meta', [fmtBytes(d.total), fmtInt(d.list.length)],
      fmtBytes(d.total) + ' across ' + fmtInt(d.list.length) + ' age buckets'),
    custom
      ? xlatef('ages-meta-title-custom', [d.key.replace(/,/g, ' / ')],
        'Files grouped by last-write time on your cut points (' + d.key.replace(/,/g, ' / ') + ' days). Sizes are logical bytes; nothing was rescanned.')
      : xlate('ages-meta-title-fixed', 'Files grouped by last-write time. Sizes are logical bytes; nothing was rescanned.'), 'ages');
  $('age-hint').textContent = agePreview();
  $('age-hint').title = custom
    ? xlate('ages-hint-custom', 'The server re-bucketed the finished scan on these cut points.')
    : xlate('ages-hint-fixed', 'This server ignored the cut points; showing its fixed buckets.');
}

function loadTop() {
  if (S.dockData.top) { renderTop(); return; }
  var gen = S.gen;
  apiFetch(API + '/scans/' + encodeURIComponent(S.scanId) + '/top?limit=200', { timeout: 45000 }).then(function (r) {
    if (gen !== S.gen) return;
    var list = r.files || [];
    var max = 1;
    list.forEach(function (f) { if (f.size > max) max = f.size; });
    S.dockData.top = { list: list, max: max };
    renderTop();
  }).catch(function (e) { $('top-state').textContent = e.message; $('top-state').hidden = false; });
}

function renderTop() {
  var d = S.dockData.top;
  if (!d) return;
  var body = $('top-body');
  body.textContent = '';
  $('top-state').hidden = d.list.length > 0;
  var frag = document.createDocumentFragment();
  d.list.forEach(function (f, i) {
    var tr = document.createElement('tr');
    if (i % 2) tr.className = 'alt';
    tr.appendChild(el('td', 'num', String(i + 1)));
    var td = el('td', 'path clickable', f.path);
    td.title = xlatef('path-copy-title', [f.path], f.path + ' — click to copy');
    td.dataset.path = f.path;
    tr.appendChild(td);
    tr.appendChild(el('td', 'num', fmtBytes(f.size)));
    var bc = el('td', 'barcell');
    bc.appendChild(barEl(d.max ? f.size / d.max : 0));
    tr.appendChild(bc);
    tr.appendChild(el('td', null, fmtDate(f.mtime)));
    frag.appendChild(tr);
  });
  body.appendChild(frag);
  setDockMeta(xlatef('top-meta', [fmtInt(d.list.length)], fmtInt(d.list.length) + ' largest files'),
    xlate('top-meta-title', 'The largest individual files in the scan'), 'top');
}

function barEl(frac) {
  var b = el('span', 'bar');
  var i = el('i');
  layout(i).width = clamp(frac * 100, 0, 100).toFixed(2) + '%';
  layout(i).setProperty('--s', clamp(frac * 100, 0, 100).toFixed(0));
  b.appendChild(i);
  return b;
}

function findDuplicates() {
  if (!S.ready) { toast(xlate('toast-scan-first', 'Scan something first'), 'bad'); return; }
  var mib = parseFloat($('dup-min').value) || 1;
  var min = Math.max(1, Math.floor(mib * 1024 * 1024));
  $('dup-state').hidden = false;
  $('dup-state').textContent = xlate('dup-hashing', 'Hashing candidate files…');
  $('dup-body').textContent = '';
  $('dup-summary').textContent = '';
  var gen = S.gen;
  apiFetch(API + '/scans/' + encodeURIComponent(S.scanId) + '/dupes?min_size=' + min + '&limit=100', { timeout: 300000 })
    .then(function (r) {
      if (gen !== S.gen) return;
      var groups = r.groups || [];
      $('dup-state').hidden = groups.length > 0;
      if (!groups.length) $('dup-state').textContent = xlate('dup-no-groups', 'No duplicate groups at this threshold.');
      $('dup-summary').textContent = groups.length
        ? xlatef('dup-summary', [fmtInt(groups.length), fmtBytes(r.total_wasted)],
          fmtInt(groups.length) + ' groups · ' + fmtBytes(r.total_wasted) + ' reclaimable')
        : '';
      var maxWaste = 1;
      groups.forEach(function (g) { if (g.wasted > maxWaste) maxWaste = g.wasted; });
      var body = $('dup-body');
      body.textContent = '';
      var frag = document.createDocumentFragment();
      groups.forEach(function (g) {
        var tr = document.createElement('tr');
        tr.className = 'grp';
        tr.appendChild(el('td', 'name', fmtBytes(g.size) + ' × ' + g.count));
        tr.appendChild(el('td', 'num', fmtBytes(g.size * g.count)));
        var bc = el('td', 'barcell');
        bc.appendChild(barEl(g.wasted / maxWaste));
        tr.appendChild(bc);
        tr.appendChild(el('td', 'num', xlatef('dup-wasted', [fmtBytes(g.wasted)], fmtBytes(g.wasted) + ' wasted')));
        frag.appendChild(tr);
        var files = g.files || [];
        files.slice(0, 5).forEach(function (f) {
          var cr = document.createElement('tr');
          cr.className = 'child';
          var td = el('td', 'path clickable', f.path);
          td.title = xlatef('path-copy-title', [f.path], f.path + ' — click to copy');
          td.dataset.path = f.path;
          cr.appendChild(td);
          cr.appendChild(el('td', 'num', fmtBytes(f.size)));
          cr.appendChild(el('td', 'barcell', ''));
          cr.appendChild(el('td', 'num', fmtDate(f.mtime)));
          frag.appendChild(cr);
        });
        if (files.length > 5) {
          var more = document.createElement('tr');
          more.className = 'child';
          more.appendChild(el('td', 'path', xlatef('dup-more-copies', [fmtInt(files.length - 5)],
            '… ' + fmtInt(files.length - 5) + ' more copies')));
          more.appendChild(el('td', 'num', ''));
          more.appendChild(el('td', 'barcell', ''));
          more.appendChild(el('td', 'num', ''));
          frag.appendChild(more);
        }
      });
      body.appendChild(frag);
      setDockMeta(groups.length ? xlatef('dup-meta', [fmtBytes(r.total_wasted)], fmtBytes(r.total_wasted) + ' reclaimable') : '',
        groups.length ? xlate('dup-meta-title', 'Space reclaimable by keeping one copy of each duplicate group')
          : xlate('dup-meta-none', 'No duplicate groups at this threshold'));
    }).catch(function (e) {
      if (gen !== S.gen) return;
      $('dup-state').hidden = false;
      $('dup-state').textContent = e.message;
    });
}

function loadSnapshots() {
  return apiGet('/snapshots').then(function (r) {
    var snaps = r.snapshots || [];
    S.dockData.snaps = snaps;
    S.dockData.snapsError = '';
    S.dockData.snapsLoaded = true;
    ['diff-a', 'diff-b'].forEach(function (id) {
      var sel = $(id);
      if (!sel) return;
      var keep = sel.value;
      sel.textContent = '';
      if (!snaps.length) {
        var o = document.createElement('option');
        o.value = '';
        o.textContent = xlate('diff-no-snapshot-option', 'no snapshots yet');
        sel.appendChild(o);
        return;
      }
      snaps.forEach(function (s) {
        var o = document.createElement('option');
        o.value = s.path;
        o.textContent = s.name + ' · ' + fmtDate(s.mtime) + ' · ' + fmtBytes(s.size);
        sel.appendChild(o);
      });
      if (keep) sel.value = keep;
    });
    if (snaps.length >= 2) {
      $('diff-a').value = snaps[snaps.length - 2].path;
      $('diff-b').value = snaps[snaps.length - 1].path;
    }
    return snaps;
  }).catch(function (e) {
    // A failed request is not the same thing as an empty snapshot list: keep
    // the error so the pane can show it (with Retry) and never the
    // "No snapshots yet" copy.
    S.dockData.snaps = [];
    S.dockData.snapsLoaded = false;
    S.dockData.snapsError = friendlyError(e);
    ['diff-a', 'diff-b'].forEach(function (id) {
      var sel = $(id);
      if (sel) sel.textContent = '';
    });
    return [];
  });
}

function renderDiffState() {
  var state = $('diff-state');
  if (!state) return;
  var old = $('diff-retry');
  if (old && old.parentNode) old.parentNode.removeChild(old);
  if (S.dockData.snapsError) {
    state.hidden = false;
    state.textContent = xlatef('diff-load-failed', [S.dockData.snapsError], 'Could not load snapshots — {0}');
    var retry = el('button', 'btn ghost small', xlate('diff-retry', 'Retry'));
    retry.type = 'button';
    retry.id = 'diff-retry';
    layout(retry).marginLeft = 'var(--space-2)';
    retry.addEventListener('click', function () { loadSnapshots().then(renderDiffState); });
    state.appendChild(document.createTextNode(' '));
    state.appendChild(retry);
    return;
  }
  var snaps = S.dockData.snaps || [];
  if (!snaps.length) {
    if (!S.dockData.snapsLoaded) { state.hidden = true; state.textContent = ''; return; }
    state.hidden = false;
    state.textContent = xlate('diff-no-snapshots', 'No snapshots yet. Use “Snapshot now” to record this scan, then scan again later and compare.');
  } else {
    state.hidden = true;
    state.textContent = '';
  }
}

// ------------------------------------------------- history / schedules panel
// Read-only views over GET /api/v1/schedules and GET /api/v1/history (UX
// review P1-6). Each list keeps its own loading / empty / error state; a
// failed fetch shows the error copy and a Retry button, never the empty text.
function hsCadenceText(plan) {
  var every = plan ? Number(plan.every !== undefined ? plan.every : plan.every_minutes) : 0;
  if (every > 0) return xlatef('hs-cadence-every', [fmtInt(every)], 'every {0} min');
  if (plan && plan.weekly) {
    return xlatef('hs-cadence-weekly', [plan.day || 'SUN', plan.time || ''],
      'weekly on {0} at {1}');
  }
  return xlatef('hs-cadence-daily', [plan && plan.time ? plan.time : ''], 'daily at {0}');
}

function hsSetState(section, text, retryId, retryFn) {
  var state = $(section === 'sched' ? 'hs-sched-state' : 'hs-hist-state');
  if (!state) return;
  state.textContent = '';
  if (!text) { state.hidden = true; return; }
  state.hidden = false;
  state.appendChild(document.createTextNode(text));
  if (retryId && retryFn) {
    var btn = el('button', 'btn ghost small hs-retry', xlate('retry', 'Retry'));
    btn.type = 'button';
    btn.id = retryId;
    btn.addEventListener('click', retryFn);
    state.appendChild(document.createTextNode(' '));
    state.appendChild(btn);
  }
}

function renderSchedules() {
  var body = $('hs-sched-body');
  if (!body) return;
  body.textContent = '';
  var st = S.hs.sched;
  if (st.error) {
    hsSetState('sched',
      xlatef('hs-schedules-error', [st.error], 'Could not load schedules — {0}'),
      'hs-sched-retry', function () { loadHistoryPanel(true); });
    return;
  }
  if (!st.loaded) {
    hsSetState('sched', xlate('hs-loading', 'Loading…'));
    return;
  }
  var list = st.list || [];
  if (!list.length) {
    hsSetState('sched', xlate('hs-schedules-empty',
      'No schedules yet — create one with `volundex schedule`'));
    return;
  }
  hsSetState('sched', '');
  var frag = document.createDocumentFragment();
  list.forEach(function (p) {
    var tr = document.createElement('tr');
    var name = el('td', 'hs-name', p.name || '—');
    name.title = p.plan_file || p.name || '';
    tr.appendChild(name);
    var path = el('td', 'path', p.path || '—');
    path.title = p.path || '';
    tr.appendChild(path);
    tr.appendChild(el('td', 'hs-cadence', hsCadenceText(p)));
    frag.appendChild(tr);
  });
  body.appendChild(frag);
}

function renderHistoryLog() {
  var body = $('hs-hist-body');
  var meta = $('hs-hist-meta');
  if (!body) return;
  body.textContent = '';
  if (meta) meta.textContent = '';
  var st = S.hs.hist;
  if (st.error) {
    hsSetState('hist',
      xlatef('hs-history-error', [st.error], 'Could not load history — {0}'),
      'hs-hist-retry', function () { loadHistoryPanel(true); });
    return;
  }
  if (!st.loaded) {
    hsSetState('hist', xlate('hs-loading', 'Loading…'));
    return;
  }
  var list = st.list || [];
  if (!list.length) {
    hsSetState('hist', xlate('hs-history-empty', 'No history yet — run a scan'));
    return;
  }
  hsSetState('hist', '');
  if (meta) meta.textContent = fmtInt(list.length);
  var frag = document.createDocumentFragment();
  list.forEach(function (e) {
    var tr = document.createElement('tr');
    var ts = e.ts !== undefined ? e.ts : (e.time ? Math.floor(Date.parse(e.time) / 1000) : 0);
    var t = el('td', 'num hs-time', fmtDate(ts));
    t.title = fmtDateFull(ts);
    tr.appendChild(t);
    var p = el('td', 'path', e.path || '—');
    p.title = e.path || '';
    tr.appendChild(p);
    var sz = el('td', 'num', fmtBytes(e.bytes));
    if (e.bytes !== undefined)
      sz.title = xlatef('tip-size-bytes', [fmtInt(e.bytes)], '{0} bytes');
    tr.appendChild(sz);
    tr.appendChild(el('td', 'num', fmtInt(e.files)));
    frag.appendChild(tr);
  });
  body.appendChild(frag);
}

function loadSchedules(force) {
  var st = S.hs.sched;
  if (st.loading || (st.loaded && !force)) return Promise.resolve();
  st.loading = true;
  if (!st.loaded) st.error = '';
  renderSchedules();
  return apiGet('/schedules', { timeout: 10000 }).then(function (r) {
    st.list = (r && r.schedules) || [];
    st.error = '';
    st.loaded = true;
    st.loading = false;
    renderSchedules();
  }).catch(function (e) {
    st.loading = false;
    st.list = [];
    st.loaded = false;
    st.error = friendlyError(e);
    renderSchedules();
  });
}

function loadHistoryLog(force) {
  var st = S.hs.hist;
  if (st.loading || (st.loaded && !force)) return Promise.resolve();
  st.loading = true;
  if (!st.loaded) st.error = '';
  renderHistoryLog();
  return apiGet('/history?limit=500', { timeout: 10000 }).then(function (r) {
    st.list = (r && r.entries) || [];
    st.error = '';
    st.loaded = true;
    st.loading = false;
    renderHistoryLog();
  }).catch(function (e) {
    st.loading = false;
    st.list = [];
    st.loaded = false;
    st.error = friendlyError(e);
    renderHistoryLog();
  });
}

function loadHistoryPanel(force) {
  loadSchedules(!!force);
  loadHistoryLog(!!force);
}

function takeSnapshot() {
  if (!S.ready) { toast(xlate('toast-scan-first', 'Scan something first'), 'bad'); return; }
  apiSend('POST', '/scans/' + encodeURIComponent(S.scanId) + '/snapshot', {}).then(function (r) {
    toast(xlatef('toast-snapshot-saved', [r.path], 'Snapshot saved: {0}'), 'ok');
    loadSnapshots().then(renderDiffState);
  }).catch(function (e) { toast(e.message, 'bad'); });
}

function runDiff() {
  var a = $('diff-a').value, b = $('diff-b').value;
  if (!a || !b) { toast(xlate('toast-pick-two-snapshots', 'Pick two snapshots'), 'bad'); return; }
  $('diff-state').hidden = false;
  $('diff-state').textContent = xlate('diff-comparing', 'Comparing…');
  $('diff-body').textContent = '';
  var gen = S.gen;
  apiSend('POST', '/diff', { a_path: a, b_path: b }).then(function (r) {
    if (gen !== S.gen) return;
    $('diff-state').hidden = true;
    $('diff-summary').textContent = xlatef('diff-total', [(r.total_delta >= 0 ? '+' : '−') + fmtBytes(Math.abs(r.total_delta)),
      fmtBytes(r.from.total), fmtBytes(r.to.total)],
      'total ' + (r.total_delta >= 0 ? '+' : '−') + fmtBytes(Math.abs(r.total_delta)) +
      ' (' + fmtBytes(r.from.total) + ' → ' + fmtBytes(r.to.total) + ')');
    var groups = r.groups || [];
    var maxAbs = 1;
    groups.forEach(function (g) { maxAbs = Math.max(maxAbs, Math.abs(g.delta)); });
    var body = $('diff-body');
    var frag = document.createDocumentFragment();
    groups.forEach(function (g) {
      var tr = document.createElement('tr');
      if (g.kind === 'gone') tr.className = 'child';
      var dpath = el('td', 'path', g.path);
      var kind = xlate(['diff', g.kind].join('-'), g.kind);
      dpath.title = kind + ' · ' + g.path;
      tr.appendChild(dpath);
      tr.appendChild(el('td', 'num', fmtBytes(g.from)));
      tr.appendChild(el('td', 'num', fmtBytes(g.to)));
      var td = el('td', 'num delta ' + (g.delta === 0 ? 'flat' : g.delta > 0 ? 'up' : 'down'),
        g.delta === 0 ? kind : (g.delta > 0 ? '+' : '−') + fmtBytes(Math.abs(g.delta)));
      td.title = kind;
      tr.appendChild(td);
      frag.appendChild(tr);
    });
    body.appendChild(frag);
    setDockMeta(xlatef('diff-changed', [fmtInt(groups.length)], fmtInt(groups.length) + ' changed folders'),
      xlate('diff-changed-title', 'Folders whose size differs between the two snapshots'));
  }).catch(function (e) {
    if (gen !== S.gen) return;
    $('diff-state').hidden = false;
    $('diff-state').textContent = e.message;
  });
}
