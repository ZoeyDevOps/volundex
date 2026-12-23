// Volundex page - starting, following and opening scans; the scan tabs

// -------------------------------------------------------------- scan open
// ------------------------------------------------- a scan that is running
// The service keeps a running total per folder below the scan root, and the
// three panes show it, so the wait already answers the question. The rows are
// a preview: they have no node behind them yet and nothing can be opened.
function pollLive() {
  if (S.liveBusy || S.ready || !S.scanId) return;
  S.liveBusy = true;
  var gen = S.gen;
  apiFetch(API + '/scans/' + encodeURIComponent(S.scanId) + '/live', { timeout: 8000 }).then(function (r) {
    if (gen !== S.gen) return;
    S.liveBusy = false;
    if (!S.ready && S.scan && S.scan.state === 'running' && r && r.state === 'running') showLive(r);
  }).catch(function () { if (gen === S.gen) S.liveBusy = false; });
}

function showLive(r) {
  var path = S.scan.path || '';
  var kids = (r.children || []).filter(function (n) { return n.size > 0; });
  if (!kids.length) return;
  function adopt(n, base, whole) {
    n.id = -10 - n.key;
    n.path = joinPath(base, n.name);
    n._pct = whole ? n.size / whole * 100 : 0;
    (n.children || []).forEach(function (c) { adopt(c, n.path, n.size); });
  }
  kids.forEach(function (n) { adopt(n, path, r.size); });
  // A folder keeps its colour while the order still changes around it.
  var top = kids.slice(0, 8), used = {}, slot = 0;
  kids.forEach(function (n) { n._hue = 99; });
  top.forEach(function (n) {
    var h = S.liveHue[n.id];
    if (h !== undefined && !used[h]) { used[h] = true; n._hue = h; }
  });
  top.forEach(function (n) {
    if (n._hue !== 99) return;
    while (used[slot]) slot++;
    used[slot] = true;
    n._hue = S.liveHue[n.id] = slot;
  });

  var root = { id: -2, name: path, path: path, is_dir: true, size: r.size, files: r.files, dirs: r.dirs, children: kids };
  S.live = root;
  S.rootSize = r.size;
  document.documentElement.classList.add('is-live');
  var rows = [{ node: root, depth: 0 }];
  kids.forEach(function (n) { if (n.is_dir) rows.push({ node: n, depth: 1 }); });
  treeList.setRowHeight(treeRowHeight());
  treeList.setItems(rows);
  $('tree-empty').hidden = true;
  tableList.setItems(kids);
  renderTableState();
  var n = xlatef('live-count', [fmtInt(r.total || kids.length)], '{0} so far');
  $('tree-count').textContent = '';
  $('ct-count').textContent = n;
  $('ct-count').title = n;
  setFoot($('tree-foot'), xlatef('estate-scanning', [shortText(path, 40)], 'Scanning {0}'));
  setFoot($('ct-foot'), xlate('live-foot', 'Still scanning · sizes keep growing until the scan finishes'));
  S.tm = root;
  S.tmBorn = 0;
  drawTreemap();
}

// The finished tree takes over, or the scan ended without one.
function endLive(empty) {
  S.liveBusy = false;
  if (!S.live) return;
  S.live = null;
  S.tmStill = !empty;          // the rings are there already: no opening fan
  document.documentElement.classList.remove('is-live');
  if (!empty) return;
  S.rootSize = 0;
  S.tm = null;
  S.tmTop = [];
  treeList.setItems([]);
  tableList.setItems([]);
  $('ct-count').textContent = '';
  $('tree-empty').hidden = false;
  updateTreeFooter();
  setFoot($('ct-foot'), xlate('foot-no-scan', 'No scan loaded'));
  drawTreemap();
  updateTmMeta();
}

function resetScanState() {
  S.gen++;
  closeCtx(false);
  $('stale-bar').hidden = true;
  S.live = null;
  S.liveBusy = false;
  S.liveHue = {};
  S.tmStill = false;
  document.documentElement.classList.remove('is-live');
  clearTimeout(S.timer);
  clearTimeout(S.focusTimer);
  clearTimeout(S.findTimer);
  var fq = $('find-q'), fh = $('find-hint');
  if (fq) fq.value = '';
  if (fh) { fh.textContent = ''; fh.title = ''; }
  var fm = $('find-min');
  if (fm) setFieldError(fm, 'find-min-err', '', fm.parentNode);
  S.ready = false;
  S.root = null;
  S.core = null;
  $('core-sample').classList.remove('grow-in');
  if ($('core')) { $('core').hidden = true; $('core-sample').hidden = true; }
  S.rootSize = 0;
  S.focus = null;
  S.treeSel = -1;
  S.rowSel = null;
  S.rowSelId = -1;
  S.expanded = {};
  S.children = {};
  S.byId = {};
  S.parentOf = {};
  S.hasOwner = false;
  S.mode = 'children';
  S.search = null;
  S.flat = null;
  S.grep = null;
  S.tm = null;
  S.tmId = -1;
  S.tmRoot = -1;
  S.tmCache = {};
  S.tmTop = [];
  S.tmHover = null;
  S.tmPick = -1;
  S.dockData = {};
  S.dockMeta = {};
  S.loadPhase = false;
  S.loadVisible = false;
  clearTimeout(S.loadTimer);
  clearTimeout(S.loadGuard);
  S.view.items = [];
  S.view.rawCount = 0;
  S.view.hidden = 0;
  S.expandJob = null;
  S.delta.ready = false;
  S.delta.busy = false;
  S.delta.kind = 'none';
  S.delta.map = null;
  S.delta.label = '';
  S.delta.rootFrom = 0;
  S.delta.rootTo = 0;
  refreshXpStatus();
  syncDelta();
  syncHighlight(false);
  S.sort = { key: 'size', order: 'desc' };
  treeList.reset();
  treeList.setItems([]);
  tableList.reset();
  tableList.setItems([]);
  $('ct-grid').setAttribute('aria-rowcount', '1');
  updateSortHeaders();
  updateExports();
  clearChildrenUi();
  clearDock();
  hideTmLegend();
  updateTmMeta();
  renderTmCrumb();
  renderMultiStrip();
  renderInspector();             // or it keeps describing the previous scan
  $('ct-copy').disabled = true;
  updateDiag();
}

// ------------------------------------------------------------- scan tabs
// The service owns the scans. The page keeps only ids, display names, paths
// and states for the open tabs; switching reloads the active scan from the
// API, so a 50k-node tree is never stored twice in the browser.
var MAX_SCAN_TABS = 16;
// Session storage is scoped to this tab and origin. Restore only opaque
// ids the live service still knows, never paths, credentials or scan data.
var tabsKey = 'volundex.openTabs', pendingTabs;
try { pendingTabs = JSON.parse(sessionStorage.getItem(tabsKey)); } catch (e) {}
function rememberTabs() {
  try {
    sessionStorage.setItem(tabsKey, JSON.stringify({
      ids: S.tabs.map(function (t) { return t.id; }), active: S.scanId
    }));
  } catch (e) {}
}
function restoreTabs() {
  var saved = pendingTabs;
  pendingTabs = null;
  if (!saved || !Array.isArray(saved.ids) || S.tabs.length || S.scanId || S.startedFromPath) return;
  saved.ids.slice(-MAX_SCAN_TABS).forEach(function (id) {
    var scan = S.recent.find(function (s) { return s.id === id; });
    if (scan) upsertScanTab(scan);
  });
  if (findScanTab(saved.active)) openScan(saved.active);
  else renderScanTabs();
}
function scanTabName(path, fallback) {
  var s = String(path || '').replace(/[\\/]+$/, '');
  if (!s) return fallback || 'scan';
  if (/^[A-Za-z]:$/.test(s)) return s + '\\';
  var leaf = s.slice(Math.max(s.lastIndexOf('\\'), s.lastIndexOf('/')) + 1) || s;
  return leaf || fallback || 'scan';
}
function findScanTab(id) {
  for (var i = 0; i < S.tabs.length; i++) if (S.tabs[i].id === id) return S.tabs[i];
  return null;
}
function scanTabDomId(id) {
  return 'scan-tab-' + String(id).replace(/[^A-Za-z0-9_-]/g, '_');
}
function upsertScanTab(scan) {
  if (!scan || !scan.id) return null;
  var t = findScanTab(scan.id);
  if (!t) {
    t = { id: scan.id, path: '', name: '', state: '' };
    S.tabs.push(t);
    while (S.tabs.length > MAX_SCAN_TABS) {
      var drop = -1;
      for (var i = 0; i < S.tabs.length; i++) {
        if (S.tabs[i].id !== S.scanId && S.tabs[i].id !== scan.id) { drop = i; break; }
      }
      if (drop < 0) break;
      S.tabs.splice(drop, 1);
    }
  }
  if (scan.path) { t.path = String(scan.path); t.name = scanTabName(t.path, scan.id); }
  else if (!t.name) { t.name = scanTabName('', scan.id); }
  if (scan.state) t.state = String(scan.state);
  if (scan.modified) t.stale = true;
  return t;
}
function updateTabFromScan(scan) {
  if (!scan || !scan.id) return;
  var t = findScanTab(scan.id);
  var before = t ? (t.path + '\u0001' + t.name + '\u0001' + t.state) : '';
  t = upsertScanTab(scan);
  if (!t) return;
  if (t.path + '\u0001' + t.name + '\u0001' + t.state !== before) renderScanTabs();
}
function scanStateText(state) {
  if (!state) return '';
  if (state === 'done') return xlate('scan-state-done', 'done');
  if (state === 'running') return xlate('scan-state-running', 'running');
  if (state === 'cancelled') return xlate('scan-state-cancelled', 'cancelled');
  if (state === 'error') return xlate('scan-state-error', 'error');
  if (state === 'gone') return xlate('conn-gone', 'gone');
  return state;
}
// The Scans list and the welcome resume label use the general error word
// where the tab label uses the short state chip word.
function scanListStateText(state) {
  if (!state) return '';
  return state === 'error' ? xlate('error-label', 'Error') : scanStateText(state);
}
function renderScanTabs() {
  if (!pendingTabs || S.tabs.length) {
    pendingTabs = null;
    rememberTabs();
  }
  var bar = $('scan-tabs-bar'), list = $('scan-tabs'), panel = $('scan-panel');
  if (!list) return;
  // One open scan needs no tab; on the start page every open scan shows.
  if (bar) bar.hidden = S.tabs.length < (S.scanId ? 2 : 1);
  list.textContent = '';
  S.tabs.forEach(function (t, i) {
    var state = t.state || '';
    var stateTxt = t.stale ? xlate('scan-stale-tab') : scanStateText(state);
    var wrap = el('div', 'scan-tab-wrap');
    wrap.setAttribute('role', 'presentation');
    wrap.dataset.active = t.id === S.scanId ? 'true' : 'false';
    var tab = el('button', 'scan-tab');
    tab.type = 'button';
    tab.id = scanTabDomId(t.id);
    tab.dataset.scanId = t.id;
    tab.setAttribute('role', 'tab');
    tab.setAttribute('aria-selected', t.id === S.scanId ? 'true' : 'false');
    tab.setAttribute('aria-controls', 'scan-panel');
    tab.tabIndex = t.id === S.scanId || (!S.scanId && i === 0) ? 0 : -1;
    tab.setAttribute('aria-label', xlatef('tab-aria', [t.name || t.id]) +
      (t.path ? ' — ' + t.path : '') + (stateTxt ? ' (' + stateTxt + ')' : ''));
    tab.title = (t.path || t.name || t.id) + (stateTxt ? ' — ' + stateTxt : '');
    var dot = el('span', 'scan-tab-dot' + (t.stale ? ' stale' : state ? ' ' + state : ''));
    dot.setAttribute('aria-hidden', 'true');
    tab.appendChild(dot);
    tab.appendChild(el('span', 'scan-tab-name', t.name || t.id));
    if (state) tab.appendChild(el('span', 'scan-tab-state', stateTxt));
    tab.addEventListener('click', function () {
      if (S.scanId === t.id) return;
      openScan(t.id, t);
    });
    tab.addEventListener('keydown', function (ev) {
      var key = ev.key;
      if (key === 'ArrowRight' || key === 'ArrowLeft' || key === 'Home' || key === 'End') {
        ev.preventDefault();
        var n = S.tabs.length;
        if (!n) return;
        var j = key === 'Home' ? 0 : key === 'End' ? n - 1 :
          (i + (key === 'ArrowRight' ? 1 : -1) + n) % n;
        var nt = S.tabs[j];
        if (!nt) return;
        if (S.scanId !== nt.id) openScan(nt.id, nt);
        var nb = $(scanTabDomId(nt.id));
        if (nb) nb.focus();
      } else if (key === 'Delete') {
        ev.preventDefault();
        closeScanTab(t.id);
      }
    });
    var x = el('button', 'scan-tab-close', '×');
    x.type = 'button';
    x.dataset.closeScan = t.id;
    x.setAttribute('aria-label', xlatef('tab-close-aria', [t.name || t.id]));
    x.title = xlate('tab-close-title', 'Close this tab — the scan stays in the Scans list');
    x.addEventListener('click', function (ev) {
      ev.stopPropagation();
      closeScanTab(t.id);
    });
    wrap.appendChild(tab);
    wrap.appendChild(x);
    wrap.addEventListener('focusin', function () { showInStrip(list, wrap); });
    list.appendChild(wrap);
  });
  // Drawing the strip again scrolls it back to the start.
  showInStrip(list, list.querySelector('[data-active="true"]'));
  if (panel) {
    if (S.scanId && findScanTab(S.scanId)) {
      panel.setAttribute('aria-labelledby', scanTabDomId(S.scanId));
      panel.removeAttribute('aria-label');
    } else {
      panel.removeAttribute('aria-labelledby');
      panel.setAttribute('aria-label', xlate('scan-workspace', 'Scan workspace'));
    }
  }
}
// Scrolls a sideways strip just far enough to show all of one item in it.
function showInStrip(strip, item) {
  if (!item) return;
  var s = strip.getBoundingClientRect(), r = item.getBoundingClientRect();
  if (r.right > s.right) strip.scrollLeft += Math.min(r.right - s.right, r.left - s.left);
  else if (r.left < s.left) strip.scrollLeft -= s.left - r.left;
}
// The start page: no scan on screen. Open scans keep running and stay one
// click away in the tab strip.
function goStart() {
  S.scanId = null;
  resetScanState();
  S.scan = null;
  S.focus = null;
  renderScanTabs();
  showWelcome(true);
  // The welcome's Reopen button was last evaluated while a scan
  // was open (so it hid itself). Re-run the same welcome/resume sync the
  // initial load uses, then refresh the list from the service.
  syncWelcomeShortcuts();
  loadRecent();
  hideBanner();
  hideProgress();
  setScanning(false);
  setConn('ok', 'connected');
  ['st-files', 'st-dirs', 'st-size', 'st-rate', 'st-engine', 'st-elapsed'].forEach(function (sid) {
    var n = $(sid); if (n) { n.textContent = '—'; n.title = ''; }
  });
  var scope = $('st-scope'); if (scope) { scope.textContent = xlate('status-no-scan', 'No scan'); scope.title = ''; }
  var total = $('st-total'); if (total) total.textContent = '—';
  var eng = $('status-engine'); if (eng) eng.textContent = xlate('status-engine-idle', 'engine —');
  var elapsed = $('status-elapsed'); if (elapsed) elapsed.textContent = '—';
  var errs = $('status-errors'); if (errs) { errs.textContent = xlate('status-errors-zero', '0 errors'); }
  var sel = $('status-sel'); if (sel) sel.textContent = xlate('status-nothing-selected', 'Nothing selected');
  scheduleTreemap();
}

function closeScanTab(id) {
  var idx = -1;
  for (var i = 0; i < S.tabs.length; i++) if (S.tabs[i].id === id) { idx = i; break; }
  if (idx < 0) return;
  var wasActive = S.scanId === id;
  var name = S.tabs[idx].name || id;
  S.tabs.splice(idx, 1);
  if (!wasActive) {
    renderScanTabs();
    toast(xlatef('toast-tab-closed', [name], 'Closed tab {0}'));
    return;
  }
  if (S.tabs.length) {
    var next = S.tabs[Math.min(idx, S.tabs.length - 1)];
    openScan(next.id, next);
    var nb = $(scanTabDomId(next.id));
    if (nb) nb.focus();
  } else {
    goStart();
  }
  toast(wasActive && !S.tabs.length
    ? xlatef('toast-tab-closed', [name], 'Closed tab {0}')
    : xlatef('toast-tab-closed-kept', [name], 'Closed tab {0} — scan kept in memory'));
}

function openScan(id, meta) {
  resetScanState();
  S.scanId = id;
  if (!meta) {
    for (var ri = 0; ri < (S.recent || []).length; ri++) {
      if (S.recent[ri] && S.recent[ri].id === id) { meta = S.recent[ri]; break; }
    }
  }
  var initial = meta || { id: id };
  upsertScanTab({ id: id, path: initial.path || '', state: initial.state || '' });
  renderScanTabs();
  setConn('busy', 'loading');
  setScanning(true);
  var gen = S.gen;
  apiGet('/scans/' + encodeURIComponent(id)).then(function (scan) {
    if (gen !== S.gen) return;
    S.scan = scan;
    updateTabFromScan(scan);
    scanPath_set(scan.path);
    updateTelemetry(scan);
    updateStatus();
    renderProgress(scan);
    if (scan.state === 'done') {
      notifyScanTerminal(scan);
      loadDone();
    } else if (scan.state === 'running') {
      showWelcome(false);
      renderTableState();
      poll();
    } else {
      var msgFn = function () {
        return scanFailureText(scan);
      };
      var msg = msgFn();
      showWelcome(false);
      showBanner(msgFn, true);
      setTableEmpty(msg, true);
      setConn('bad', 'error');
      setScanning(false);
      notifyScanTerminal(scan);
    }
  }).catch(function (e) {
    if (gen !== S.gen) return;
    var tb = findScanTab(id);
    if (tb) { tb.state = 'error'; renderScanTabs(); }
    setConstatusError(e);
    showBanner(function () { return friendlyError(e); }, true);
    setScanning(false);
    setConn('bad', 'offline');
    showWelcome(false);
    setTableEmpty(e.message, true);
  });
}

function setConstatusError(e) {
  setTableEmpty(xlatef('scan-open-failed', [e.message], 'Could not open that scan: {0}'), true);
}

function syncPathTitle(input) {
  if (!input) return;
  var v = String(input.value || '').trim();
  input.title = v ? v + ' — ' + xlate('scan-path-label', 'Folder or volume to scan') : xlate('scan-path-title', 'Folder or volume root to scan');
  // The full path travels in title and the accessible name even when the
  // field is visibly ellipsized; the input value itself stays editable.
  input.setAttribute('aria-label', v ? xlate('scan-path-label', 'Folder or volume to scan') + ': ' + v : xlate('scan-path-label', 'Folder or volume to scan'));
  var wrap = input.parentElement;
  var mirror = $('scan-path-mirror');
  if (mirror) mirror.textContent = input.value || '';
  if (wrap && wrap.classList) {
    // Inputs cannot paint text-overflow:ellipsis. Mark the wrapper when the
    // value is wider than the field so CSS can show the ellipsis mirror.
    wrap.classList.toggle('clipped', input.scrollWidth > input.clientWidth + 1);
  }
}

function scanPath_set(p) {
  var input = $('scan-path');
  if (input && p) {
    input.value = p;
    syncPathTitle(input);
  }
}

function loadDone() {
  var gen = S.gen;
  S.mode = 'children';
  showWelcome(false);
  setScanning(false);
  setConn('ok', 'connected');
  startLoadProgress();
  renderTableState();
  ensureChildren(0);
  loadDock(S.dockTab);
  loadCore();
  loadDrives();
  loadSnapshots();
  updateExports();
  // The root node arrives with the first page; focus it once it exists.
  var tries = 0;
  (function waitRoot() {
    if (gen !== S.gen) return;
    var e = S.children[0];
    if (e && e.node) {
      endLive(false);
      S.root = e.node;
      S.rootSize = e.node.size || 0;
      S.focus = e.node;
      S.treeSel = 0;
      S.expanded[0] = true;
      S.ready = true;
      bumpLoad();
      rebuildTree();
      renderTable();
      renderCrumb();
      renderTmCrumb();
      renderInspector();
      updateStatus();
      updateExports();
      updateTelemetry(S.scan);
      renderMultiStrip();
      loadTreemap(0);
      renderTmLegend();
      loadRecent().then(function () {
        if (gen !== S.gen) return;
        if (S.delta.on) loadDeltaRef(); else syncDelta();
      });
      loadDock(S.dockTab);
      return;
    }
    if (tries++ < 600) setTimeout(waitRoot, 50);
    else {
      finishLoadProgress();
      endLive(true);
      showTableState({
        kind: 'error',
        icon: 'alert',
        title: xlate('load-root-failed-title', 'The scan finished, but its root folder could not be read'),
        body: xlate('load-root-failed-body', 'The job is in memory; reloading the page retries the read.'),
        action: { label: xlate('retry', 'Retry'), run: function () { loadDone(); } }
      });
    }
  })();
}

// Completion/terminal toasts must not depend on a poll observing the
// transition — short scans finish before the first poll tick (or before the
// POST follow-up GET returns). Every path that learns a scan's terminal
// state (openScan GET, list refresh, fast poll, resume/reopen) calls this;
// the scan id+state pair is toasted exactly once for the page session.
function notifyScanTerminal(scan) {
  if (!scan || !scan.id) return false;
  var st = scan.state;
  if (st !== 'done' && st !== 'cancelled' && st !== 'error') return false;
  if (S.scanNotified[scan.id] === st) return false;
  S.scanNotified[scan.id] = st;
  if (st === 'done') {
    var p = scan.progress || {};
    var r = scan.result || {};
    var files = r.files !== undefined ? r.files : (p.files !== undefined ? p.files : scan.files);
    var size = r.size !== undefined ? r.size : (p.bytes !== undefined ? p.bytes : scan.bytes);
    var elapsed = scan.elapsed_s !== undefined && scan.elapsed_s !== null ? scan.elapsed_s
      : (p.elapsed_s !== undefined && p.elapsed_s !== null ? p.elapsed_s : 0);
    toast(xlatef('toast-scan-finished', [
      fmtInt(files),
      fmtBytes(size),
      fmtDur(elapsed)
    ], 'Scan finished — {0} files, {1} in {2}'), 'ok');
  } else if (st === 'cancelled') {
    toast(xlate('toast-scan-cancelled', 'Scan cancelled'), 'bad');
  } else {
    toast(scanFailureText(scan), 'bad');
  }
  return true;
}

// ---------------------------------------------------------------- polling
function poll() {
  clearTimeout(S.timer);
  if (!S.scanId) return;
  var gen = S.gen;
  apiFetch(API + '/scans/' + encodeURIComponent(S.scanId), { timeout: 8000 }).then(function (scan) {
    if (gen !== S.gen) return;
    S.scan = scan;
    updateTabFromScan(scan);
    updateTelemetry(scan);
    updateStatus();
    renderProgress(scan);
    if (scan.state === 'running') {
      pollLive();
      S.timer = setTimeout(poll, 420);
    } else if (scan.state === 'done') {
      setScanning(false);
      setConn('ok', 'connected');
      notifyScanTerminal(scan);
      if (!S.ready) loadDone();
    } else {
      setScanning(false);
      var msgFn = function () {
        return scanFailureText(scan);
      };
      var msg = msgFn();
      endLive(true);
      showBanner(msgFn, true);
      setTableEmpty(msg, true);
      setConn('bad', scan.state === 'cancelled' ? 'cancelled' : 'error');
      renderProgress(scan);
      loadRecent();
      notifyScanTerminal(scan);
    }
  }).catch(function (e) {
    if (gen !== S.gen) return;
    // A cancelled scan can vanish from the service's registry while the UI
    // is still polling it. Retry forever and the page looks alive but dead;
    // say what happened and stop instead.
    if (e && e.status === 404) {
      var goneTab = findScanTab(S.scanId);
      if (goneTab) { goneTab.state = 'gone'; renderScanTabs(); }
      setScanning(false);
      if (S.scan) S.scan.state = 'cancelled';
      endLive(true);
      hideProgress();
      if (S.stopped === S.scanId) {
        // Stopped on purpose: nothing went wrong, so nothing turns red.
        if (goneTab) { goneTab.state = 'cancelled'; renderScanTabs(); }
        setConn('ok', 'connected');
        setTableEmpty(xlate('scan-cancelled', 'Scan cancelled.'), true);
        return;
      }
      setConn('bad', 'gone');
      showBanner(function () {
        return xlate('scan-gone-banner',
          'That scan is no longer in memory — it was cancelled or the service restarted. ' +
          'Start a new scan, or pick another one from the Scans list.');
      }, true);
      setTableEmpty(xlate('scan-gone-empty', 'Scan no longer in memory'), true);
      return;
    }
    S.timer = setTimeout(poll, 1400);
  });
}

// Polite scan-progress live region. The progressbar's aria-valuenow is read
// on demand, so phase/count changes are mirrored into #scan-status at most
// once a second (and immediately for the final state).
var scanStatusState = { at: 0, text: '' };
function announceScanStatus(text, force) {
  var box = $('scan-status');
  if (!box || !text) return;
  var now = Date.now();
  if (text === scanStatusState.text) return;
  if (!force && now - scanStatusState.at < 1000) return;
  scanStatusState.at = now;
  scanStatusState.text = text;
  box.textContent = text;
}

function updateTelemetry(scan) {
  if (!scan) return;
  syncStale();
  var p = scan.progress || {};
  var r = scan.result;
  var files = r ? r.files : p.files;
  var dirs = r ? r.dirs : p.dirs;
  var size = r ? r.size : p.bytes;
  if (scan.state === 'done' && r) {
    announceScanStatus(xlatef('status-scan-complete', [fmtInt(files || 0), fmtInt(dirs || 0), fmtBytes(size || 0),
      p.errors ? xlatef('status-errors-suffix', [fmtInt(p.errors)], ', {0} errors') : ''],
      'Scan complete: {0} files in {1} folders, {2}{3}.'), true);
  } else if (scan.state === 'running') {
    announceScanStatus(xlatef('status-scanning', [(scan.path || ''), fmtInt(files || 0),
      fmtInt(dirs || 0), fmtBytes(size || 0)], 'Scanning {0}: {1} files, {2} folders, {3}.'));
  }
  $('core').hidden = false;
  $('st-files').textContent = files === undefined ? '—' : fmtInt(files);
  $('st-dirs').textContent = dirs === undefined ? '—' : fmtInt(dirs);
  $('st-size').textContent = size === undefined ? '—' : fmtBytes(size);
  $('st-rate').textContent = p.rate_files_s ? fmtInt(p.rate_files_s) : '—';
  $('st-engine').textContent = engineName(scan.engine_used || scan.engine_requested);
  var elapsed = scan.elapsed_s !== undefined && scan.elapsed_s !== null ? scan.elapsed_s : (p.elapsed_s || 0);
  $('st-elapsed').textContent = fmtDur(elapsed);
  // Once the scan is over the live rate stops; report the whole-run average
  // so the throughput column stays meaningful after "done".
  var avgRate = 0;
  if (scan.state === 'done' && elapsed > 0 && files) avgRate = files / elapsed;
  if (!p.rate_files_s && avgRate >= 1) {
    $('st-rate').textContent = xlatef('st-rate-avg', [fmtInt(avgRate)], '{0} avg');
    $('st-rate').title = xlatef('tip-rate-avg', [fmtInt(avgRate)], 'Average over the whole scan: {0} files/s');
  } else {
    $('st-rate').title = xlatef('tip-rate-live', [p.rate_files_s ? fmtInt(p.rate_files_s) : xlate('tip-not-running', 'not running')], 'Files per second: {0}');
  }
  var unknownTxt = xlate('tip-unknown', 'unknown');
  $('st-files').title = xlatef('tip-files-scanned', [files === undefined ? unknownTxt : fmtInt(files)], 'Files scanned: {0}');
  $('st-dirs').title = xlatef('tip-dirs-scanned', [dirs === undefined ? unknownTxt : fmtInt(dirs)], 'Folders scanned: {0}');
  $('st-size').title = xlatef('tip-total-size', [size === undefined ? unknownTxt
    : xlatef('tip-size-bytes', [fmtInt(size)], '{0} bytes')], 'Total size: {0}');
  $('st-engine').title = xlatef('tip-scan-engine', [engineName(scan.engine_used || scan.engine_requested)], 'Scan engine: {0}');
  $('st-elapsed').title = xlatef('tip-elapsed', [fmtDur(elapsed)], 'Elapsed: {0}');

  $('status-engine').textContent = xlatef('status-engine-fmt', [engineName(scan.engine_used || scan.engine_requested)]);
  $('status-engine').title = xlatef('tip-scan-engine', [engineName(scan.engine_used || scan.engine_requested)], 'Scan engine: {0}');
  $('status-elapsed').textContent = xlatef('status-elapsed-fmt', [fmtDur(elapsed)]);
  $('status-errors').textContent = (p.errors || 0) === 1
    ? xlatef('status-errors-one', [fmtInt(1)])
    : xlatef('status-errors-many', [fmtInt(p.errors || 0)]);
  $('status-errors').title = xlate('tip-errors', 'Entries that could not be read (access denied or vanished)');
  $('st-scope').textContent = scan.path || xlate('status-no-scan', 'No scan');
  $('st-scope').title = scan.path || '';
  $('st-total').textContent = size === undefined ? '—' : fmtBytes(size);
  renderDrives();
  var shared = scan.engine_used === 'snapshot' ? undefined : p.links_saved;   // a saved scan does not record it
  $('st-links').textContent = fmtBytes(shared);
  $('st-links').title = shared === undefined ? '' : xlatef('status-hardlinks-names', [fmtInt(p.links || 0)], '{0} extra names for files that are counted already');
}

function renderProgress(scan) {
  var box = $('progress'), fill = $('progress-fill'), txt = $('progress-text');
  if (!box) return;
  if (!scan || scan.state !== 'running') {
    if (!S.loadPhase) hideProgress();
    return;
  }
  box.hidden = false;
  var p = scan.progress || {};
  // The API reports live counters but no expected total. Draw a determinate
  // bar only when a real denominator exists: a server total if the payload
  // ever carries one, or the entry count of the last finished scan of the
  // same path. The latter is an estimate and is labelled "est."; without a
  // denominator the bar stays indeterminate and the text carries the counts.
  var total = p.total || p.entries_total || 0;
  var estimated = false;
  if (!total) { total = scanEstimate(scan); estimated = total > 0; }
  var done = p.entries || ((p.files || 0) + (p.dirs || 0)) || 0;
  var bytes = p.bytes || 0, rate = p.rate_files_s || 0, el = p.elapsed_s || 0;
  var text;
  if (total > 0) {
    var pct = clamp((done / total) * 100, 0, estimated ? 99 : 100);
    box.classList.remove('indet');
    layout(fill).width = pct.toFixed(1) + '%';
    box.setAttribute('aria-valuenow', String(Math.round(pct)));
    box.setAttribute('aria-valuetext', estimated
      ? xlatef('progress-valuetext-est', [Math.round(pct), fmtInt(done), fmtInt(total)], '{0} percent, {1} of about {2} entries')
      : xlatef('progress-valuetext', [Math.round(pct), fmtInt(done), fmtInt(total)], '{0} percent, {1} of {2} entries'));
    text = xlatef('progress-scanning-est', [(scan.path || '…'), Math.round(pct), fmtInt(done),
      fmtInt(total), fmtBytes(bytes), fmtInt(rate), fmtDur(el)],
      'Scanning {0} · {1}% (est.) · {2} / {3} entries · {4} · {5} files/s · {6}');
  } else {
    box.classList.add('indet');
    box.removeAttribute('aria-valuenow');
    box.removeAttribute('aria-valuetext');
    text = xlatef('progress-scanning', [(scan.path || '…'), fmtInt(p.entries || done), fmtBytes(bytes),
      fmtInt(rate), fmtDur(el), p.errors ? xlatef('progress-errors', [fmtInt(p.errors)], ' · {0} errors') : ''],
      'Scanning {0} · {1} entries · {2} · {3} files/s · {4}{5}');
  }
  txt.textContent = text;
  txt.title = text;
  announceScanStatus(xlatef('announce-scanning', [(scan.path || '…'), fmtInt(done),
    total > 0 ? (estimated ? xlatef('announce-percent-est', [Math.round((done / total) * 100)], ', {0} percent estimated')
      : xlatef('announce-percent', [Math.round((done / total) * 100)], ', {0} percent')) : '',
    fmtBytes(bytes)], 'Scanning {0}: {1} entries{2}, {3}.'));
  $('progress').title = estimated
    ? xlate('progress-est-title', 'The percentage is estimated from the last finished scan of this folder; the entry count is live.')
    : '';
}

// A finished scan still has work to show: the folder tree, the treemap and
// the analysis tables are three known steps, so the bar can be determinate
// and honest. It appears only if the load takes longer than a blink.
function startLoadProgress() {
  S.loadPhase = true;
  S.loadVisible = false;
  S.loadStep = 0;
  // Only these tabs read the analysis with the scan; waiting for a third step on
  // the others left the bar on screen until the guard below.
  S.loadTotal = /^(extensions|groups|owners)$/.test(S.dockTab) ? 3 : 2;
  clearTimeout(S.loadTimer);
  S.loadTimer = setTimeout(function () {
    if (!S.loadPhase) return;
    // If every step finished inside the delay, the bar never needs to appear.
    if (S.loadStep >= S.loadTotal) { finishLoadProgress(); return; }
    S.loadVisible = true;
    renderLoadProgress();
  }, 260);
  // Never let a stuck request leave the bar on screen forever.
  clearTimeout(S.loadGuard);
  S.loadGuard = setTimeout(function () { if (S.loadPhase) finishLoadProgress(); }, 12000);
}

function bumpLoad() {
  if (!S.loadPhase) return;
  S.loadStep = Math.min(S.loadTotal, S.loadStep + 1);
  if (S.loadStep >= S.loadTotal) {
    if (!S.loadVisible) { finishLoadProgress(); return; }
    renderLoadProgress();
    clearTimeout(S.loadTimer);
    S.loadTimer = setTimeout(finishLoadProgress, 250);
    return;
  }
  if (!S.loadVisible) return;
  renderLoadProgress();
}

function renderLoadProgress() {
  var box = $('progress'), fill = $('progress-fill'), txt = $('progress-text');
  if (!box || !S.loadPhase) return;
  var pct = Math.round((S.loadStep / S.loadTotal) * 100);
  box.hidden = false;
  box.classList.remove('indet');
  layout(fill).width = pct + '%';
  box.setAttribute('aria-valuenow', String(pct));
  box.setAttribute('aria-valuetext', xlatef('load-valuetext', [S.loadStep, S.loadTotal],
    'Building the view: step {0} of {1}'));
  var label = S.loadStep === 0 ? xlate('load-step-tree', 'reading the folder tree')
    : S.loadStep === 1 ? xlate('load-step-map', 'laying out the treemap') : xlate('load-step-analysis', 'reading the analysis');
  txt.textContent = xlatef('load-progress', [S.loadStep, S.loadTotal, label],
    'Building the view · {0} of {1} · {2}');
  txt.title = txt.textContent;
  box.title = '';
}

function finishLoadProgress() {
  S.loadPhase = false;
  S.loadVisible = false;
  clearTimeout(S.loadTimer);
  clearTimeout(S.loadGuard);
  hideProgress();
}

function hideProgress() {
  var box = $('progress'), fill = $('progress-fill');
  if (!box) return;
  box.hidden = true;
  box.classList.remove('indet');
  if (fill) layout(fill).width = '0%';
  box.removeAttribute('aria-valuenow');
  box.removeAttribute('aria-valuetext');
  box.title = '';
}

function scanEstimate(scan) {
  var want = String((scan && scan.path) || '').replace(/[\\/]+$/, '').toLowerCase();
  if (!want) return 0;
  var list = S.recent || [];
  for (var i = 0; i < list.length; i++) {
    var s = list[i];
    if (!s || s.id === scan.id || s.state !== 'done') continue;
    if (String(s.path || '').replace(/[\\/]+$/, '').toLowerCase() !== want) continue;
    var n = (s.files || 0) + (s.dirs || 0);
    if (n > 0) return n;
  }
  return 0;
}

function updateExports() {
  EXPORT_FORMATS.forEach(function (f) {
    var a = $('exp-' + f);
    if (!a) return;
    if (S.scanId && S.ready) {
      a.href = API + '/scans/' + encodeURIComponent(S.scanId) + '/export?format=' + f;
      a.removeAttribute('aria-disabled');
      a.title = xlatef('export-title', [f.toUpperCase()]);
      a.setAttribute('aria-label', xlatef('export-aria', [f.toUpperCase()]));
    } else {
      a.removeAttribute('href');
      a.setAttribute('aria-disabled', 'true');
      a.title = xlate('export-first', 'Scan something first');
      a.setAttribute('aria-label', xlatef('export-aria-first', [f.toUpperCase()]));
    }
  });
}

function setScanning(on) {
  $('scan-submit').disabled = !!on;
  $('stop-btn').hidden = !on;
  var adv = $('adv-toggle');
  if (adv) adv.disabled = false;
}

function startScan(ev) {
  if (ev) ev.preventDefault();
  var pathInput = $('scan-path');
  setFieldError(pathInput, 'scan-path-err', '');
  var path = pathInput.value.trim();
  if (!path) {
    setFieldError(pathInput, 'scan-path-err', function () {
      return xlate('toast-enter-path', 'Enter a folder or volume path');
    }, pathInput.parentNode);
    pathInput.focus();
    return;
  }
  syncPathTitle($('scan-path'));
  // Pressing Enter keeps focus in the field, where the editable input has
  // no ellipsis and hard-clips its right edge; blur so the mirror shows the
  // real ellipsis once the scan starts. Clicking the field edits as usual.
  if (document.activeElement === $('scan-path')) $('scan-path').blur();
  var excludes = $('scan-excludes').value.split('\n').map(function (s) { return s.trim(); }).filter(Boolean);
  var body = {
    path: path,
    engine: $('scan-engine').value,
    threads: parseInt($('scan-threads').value, 10) || 0,
    follow_reparse: !!$('scan-reparse').checked,
    include_meta: !!$('scan-meta').checked,
    dedupe_hardlinks: true,
    excludes: excludes
  };
  S.reqEngine = body.engine;
  S.reqThreads = body.threads;
  // The next visit opens with this path pre-filled (and a one-click chip).
  storeSet('volundex.lastPath', path);
  setScanning(true);
  setConn('busy', 'starting');
  hideBanner();
  // Announce the start only after POST /scans accepts it (2xx), so a
  // bad path shows the failure alone instead of a success toast followed
  // by the error. Accepted scans still toast as soon as the response lands.
  apiSend('POST', '/scans', body).then(function (r) {
    setConn('ok', 'connected');
    toast(xlatef('toast-scan-started', [path, engineName(body.engine)], 'Scan started — {0} ({1})'));
    scanPath_set(r.path);
    loadRecent();
    openScan(r.id, { id: r.id, path: r.path, state: 'running' });
  }).catch(function (e) {
    setScanning(false);
    setConn('ok', 'connected');
    if (e && (e.status === 400 || e.status === 404)) {
      setFieldError(pathInput, 'scan-path-err', function () { return friendlyError(e); });
    } else {
      showBanner(function () {
        return xlatef('scan-start-failed', [friendlyError(e)], 'Could not start the scan: {0}');
      }, false);
    }
    $('scan-submit').disabled = false;
  });
}

function stopScan() {
  if (!S.scanId) return;
  var sc = S.scan || {};
  var pr = sc.progress || {};
  var elapsed = sc.elapsed_s !== undefined && sc.elapsed_s !== null ? sc.elapsed_s : (pr.elapsed_s || 0);
  var files = sc.result ? (sc.result.files || 0) : (pr.files || 0);
  var id = S.scanId;
  function stop() {
    // It may have finished while the question was open.
    if (S.scanId !== id || !S.scan || S.scan.state !== 'running') return;
    S.stopped = id;
    apiSend('DELETE', '/scans/' + encodeURIComponent(id)).then(function () {
      toast(xlate('toast-scan-cancelling', 'Cancelling scan…'));
      poll();
    }).catch(function (e) { toast(e.message, 'bad'); });
  }
  if (elapsed > 60 || files > 100000) {
    askConfirm(xlate('confirm-stop-scan', 'Stop this scan? What it has found so far is not kept.'),
      xlate('confirm-stop-yes', 'Stop scan'), xlate('confirm-stop-no', 'Keep scanning'), stop);
  } else stop();
}
