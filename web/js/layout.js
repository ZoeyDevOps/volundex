// Volundex page - panes, theme, level of detail, settings

// ------------------------------------------------------------- split/dock
function readPx(name, def) {
  var v = parseInt(storeGet(name, ''), 10);
  return isNaN(v) ? def : v;
}

// The map takes 37% of a wide window, but not the room the table needs for
// all its columns (1050 px with the folder pane, the gaps and the margins),
// and never more than half of a narrow one.
function defaultRightWidth() {
  var w = window.innerWidth || 1280;
  return Math.round(Math.min(w * 0.5, 680, Math.max(390, Math.min(w * 0.37, w - 1050))));
}

// Under 1100 px the folder pane and the analysis pane become optional: there
// is only room for the table plus at most one side pane. The buttons in the
// Contents header stay visible and flip these classes. The CSS owner may
// expose the same buttons at wider sizes too; when they are visible the
// choice is honoured there as well and remembered in localStorage.
function paneTogglesVisible() {
  var b = $('pane-left-toggle') || $('pane-right-toggle');
  if (!b) return false;
  var cs = window.getComputedStyle ? window.getComputedStyle(b) : null;
  return !!cs && cs.display !== 'none' && cs.visibility !== 'hidden';
}

function persistPane(which) {
  var pref = which === 'left' ? paneLeftPref : paneRightPref;
  if (pref === null || pref === undefined) return;
  storeSet('volundex.pane' + (which === 'left' ? 'Left' : 'Right'), pref ? '1' : '0');
}

function setPaneOpen(which, open) {
  var split = $('split');
  if (!split) return;
  var narrow = window.innerWidth < 1100;
  if (narrow && open) {
    var other = which === 'left' ? 'right' : 'left';
    split.classList.add('no-' + other);
    if (other === 'left') { paneLeftOpen = false; paneLeftPref = false; }
    else { paneRightOpen = false; paneRightPref = false; }
    var ob = $('pane-' + other + '-toggle');
    if (ob) {
      ob.setAttribute('aria-expanded', 'false');
      ob.setAttribute('aria-pressed', 'false');
    }
    persistPane(other);
  }
  split.classList.toggle('no-' + which, !open);
  if (which === 'left') { paneLeftOpen = open; paneLeftPref = open; }
  else { paneRightOpen = open; paneRightPref = open; }
  var btn = $('pane-' + which + '-toggle');
  if (btn) {
    btn.setAttribute('aria-expanded', open ? 'true' : 'false');
    btn.setAttribute('aria-pressed', open ? 'true' : 'false');
  }
  persistPane(which);
  applyCols();
  scheduleTreemap();
}

function applyPaneDefaults() {
  var split = $('split');
  if (!split) return;
  var narrow = window.innerWidth < 1100;
  if (!narrow && !paneTogglesVisible()) {
    split.classList.remove('no-left', 'no-right');
    paneLeftOpen = true;
    paneRightOpen = true;
    var lb = $('pane-left-toggle'), rb = $('pane-right-toggle');
    if (lb) { lb.setAttribute('aria-expanded', 'true'); lb.setAttribute('aria-pressed', 'true'); }
    if (rb) { rb.setAttribute('aria-expanded', 'true'); rb.setAttribute('aria-pressed', 'true'); }
    return;
  }
  // Wide defaults to both panes open. Below 1100 px only one side pane fits,
  // and it must be the TREEMAP (right pane): this is a disk-space analyser,
  // and the earlier rule closed both panes below 900 px, so a first-run user
  // at 768 px saw a bare table with no map at all (observed in a browser).
  // The first attempt at this fix opened the LEFT pane, which is the folder
  // list - measured, and wrong. A stored user choice still wins.
  var lo = paneLeftPref === null ? !narrow : paneLeftPref;
  var ro = paneRightPref === null ? true : paneRightPref;
  if (narrow && lo && ro) { lo = false; }            // one side pane at a time: keep the treemap
  if (narrow && !lo && !ro) { ro = true; }           // never hide both: show the map
  paneLeftOpen = lo;
  paneRightOpen = ro;
  split.classList.toggle('no-left', !lo);
  split.classList.toggle('no-right', !ro);
  var lb2 = $('pane-left-toggle'), rb2 = $('pane-right-toggle');
  if (lb2) { lb2.setAttribute('aria-expanded', lo ? 'true' : 'false'); lb2.setAttribute('aria-pressed', lo ? 'true' : 'false'); }
  if (rb2) { rb2.setAttribute('aria-expanded', ro ? 'true' : 'false'); rb2.setAttribute('aria-pressed', ro ? 'true' : 'false'); }
}

function togglePane(which) {
  var split = $('split');
  var open = !split.classList.contains('no-' + which);
  setPaneOpen(which, !open);
}

// The dock is an analysis extra, not the main table: below 700 px of height
// it starts collapsed, and in every case CSS caps the open dock at 30vh.
function setDockCollapsed(collapsed, user) {
  var dock = $('dock'), btn = $('dock-toggle');
  if (!dock) return;
  dock.classList.toggle('collapsed', collapsed);
  if (btn) {
    btn.textContent = collapsed ? xlate('dock-show', 'Show') : xlate('dock-hide', 'Hide');
    btn.setAttribute('aria-expanded', collapsed ? 'false' : 'true');
    btn.title = collapsed ? xlate('dock-show-title', 'Show the analysis dock') : xlate('dock-hide-title', 'Collapse the dock');
  }
  if (user) {
    dockPref = collapsed ? '1' : '0';
    storeSet('volundex.dockCollapsed', dockPref);
  }
  scheduleTreemap();
}

function applyDockDefault() {
  if (dockPref !== '') { setDockCollapsed(dockPref === '1', false); return; }
  setDockCollapsed(window.innerHeight < 700, false);
}

function paneShown(which) {
  var split = $('split');
  return !!split && !split.classList.contains('no-' + which);
}

// `quiet`: fitting the window, which is nobody's choice and is not remembered.
function setLeft(px, quiet) {
  var split = $('split');
  if (!split) return;
  var max = split.clientWidth - (paneShown('right') ? getRight() : 0) - 250;
  px = clamp(px, 180, Math.max(180, Math.min(760, max)));
  layout(split).setProperty('--w-left', Math.round(px) + 'px');
  var g = $('gutter-l');
  if (g) g.setAttribute('aria-valuenow', String(Math.round(px)));
  if (!quiet) storeLater('volundex.left', Math.round(px));
  applyCols();
}

function setRight(px, quiet) {
  var split = $('split');
  if (!split) return;
  var max = split.clientWidth - (paneShown('left') ? getLeft() : 0) - 250;
  px = clamp(px, 300, Math.max(300, Math.min(820, max)));
  layout(split).setProperty('--w-right', Math.round(px) + 'px');
  var g = $('gutter-r');
  if (g) g.setAttribute('aria-valuenow', String(Math.round(px)));
  if (!quiet) storeLater('volundex.right', Math.round(px));
  scheduleTreemap();
}

function getLeft() {
  return parseInt(getComputedStyle($('split')).getPropertyValue('--w-left'), 10) || 302;
}
function getRight() {
  return parseInt(getComputedStyle($('split')).getPropertyValue('--w-right'), 10) || 442;
}
function getInspH() {
  return parseInt(getComputedStyle(document.documentElement).getPropertyValue('--insp-h'), 10) || 216;
}
function setInspH(px) {
  var pane = document.querySelector('.pane-right');
  var total = pane ? pane.clientHeight : 600;
  px = clamp(px, 140, Math.max(160, total - 150));
  layout(document.documentElement).setProperty('--insp-h', Math.round(px) + 'px');
  var g = $('gutter-rv');
  if (g) g.setAttribute('aria-valuenow', String(Math.round(px)));
  storeLater('volundex.insp', Math.round(px));
  scheduleTreemap();
}
function getDockH() {
  var v = parseInt(storeGet('volundex.dock', ''), 10);
  return isNaN(v) ? 150 : v;
}
function setDockH(px) {
  px = clamp(px, 90, Math.min(520, window.innerHeight - 220));
  layout(document.documentElement).setProperty('--dock-h', Math.round(px) + 'px');
  var g = $('dock-gutter');
  if (g) g.setAttribute('aria-valuenow', String(Math.round(px)));
  storeLater('volundex.dock', Math.round(px));
}

function wireGutter(node, axis, getter, setter, step, min, max) {
  if (!node) return;
  var dragging = false, start = 0, startVal = 0, sign = 1;

  node.addEventListener('pointerdown', function (ev) {
    dragging = true;
    start = axis === 'x' ? ev.clientX : ev.clientY;
    startVal = getter();
    sign = node.classList.contains('h') ? -1 : (node.id === 'gutter-r' ? -1 : 1);
    node.classList.add('dragging');
    try { node.setPointerCapture(ev.pointerId); } catch (e) {}
    layout(document.body).cursor = axis === 'x' ? 'col-resize' : 'row-resize';
    ev.preventDefault();
  });
  node.addEventListener('pointermove', function (ev) {
    if (!dragging) return;
    var d = (axis === 'x' ? ev.clientX : ev.clientY) - start;
    setter(startVal + sign * d);
  });
  function end() {
    if (!dragging) return;
    dragging = false;
    node.classList.remove('dragging');
    layout(document.body).cursor = '';
  }
  node.addEventListener('pointerup', end);
  node.addEventListener('pointercancel', end);
  node.addEventListener('lostpointercapture', end);

  node.addEventListener('keydown', function (ev) {
    var cur = getter();
    if (ev.key === 'ArrowLeft' || ev.key === 'ArrowUp') { ev.preventDefault(); setter(cur - step); }
    else if (ev.key === 'ArrowRight' || ev.key === 'ArrowDown') { ev.preventDefault(); setter(cur + step); }
    else if (ev.key === 'Home') { ev.preventDefault(); setter(min); }
    else if (ev.key === 'End') { ev.preventDefault(); setter(max); }
  });
}

// ------------------------------------------------------------------- theme
function applyTheme(t) {
  document.documentElement.setAttribute('data-theme', t);
  storeSet('volundex.theme', t);
  var btn = $('theme-btn');
  if (btn) {
    btn.dataset.mode = t;
    xlateTitle(btn, t === 'auto' ? 'theme-tip-auto' : t === 'dark' ? 'theme-tip-dark' : 'theme-tip-light',
      'Theme: ' + (t === 'auto' ? 'follow the system' : t) + ' — click for ' +
      (t === 'auto' ? 'dark' : t === 'dark' ? 'light' : 'auto'));
    btn.setAttribute('aria-label', xlate(t === 'auto' ? 'theme-aria-auto' : t === 'dark' ? 'theme-aria-dark' : 'theme-aria-light', 'Colour theme'));
  }
  Array.prototype.forEach.call(document.querySelectorAll('[data-theme-set]'), function (b) {
    b.setAttribute('aria-pressed', b.dataset.themeSet === t ? 'true' : 'false');
  });
  var meta = document.querySelector('meta[name="theme-color"]');
  var light = t === 'light' || (t === 'auto' && window.matchMedia && window.matchMedia('(prefers-color-scheme: light)').matches);
  if (meta) meta.setAttribute('content', light ? '#ECE9F2' : '#120F1A');
  scheduleTreemap();
  // The legend swatches are painted from the theme tokens; repaint them.
  if (!$('tm-legend') || !$('tm-legend').hidden) renderTmLegend(true);
}

function applyDensity(d) {
  document.documentElement.setAttribute('data-density', d);
  storeSet('volundex.density', d);
  var btn = $('density-btn');
  var h = treeRowHeight();
  if (btn) {
    var dname = d === 'compact' ? xlate('density-compact', 'Compact') : xlate('density-comfortable', 'Comfortable');
    btn.textContent = dname;
    xlateTitlef(btn, d === 'compact' ? 'density-tip-compact' : 'density-tip-comfortable', [h],
      'Row density: ' + (d === 'compact' ? 'compact' : 'comfortable') + ' (' + h + ' px rows) — switch to ' +
      (d === 'compact' ? 'comfortable' : 'compact'));
    btn.setAttribute('aria-label', xlatef('density-aria', [dname]));
    btn.setAttribute('aria-pressed', d === 'compact' ? 'true' : 'false');
  }
  if (treeList) { treeList.setRowHeight(h); treeList.setItems(treeList.items); }
  if (tableList) { tableList.setRowHeight(h); tableList.setItems(tableList.items); }
  applyCols();
  scheduleTreemap();
}

// -------------------------------------------------------------- complexity
// Simple hides every c-norm panel and the detail columns; Expert adds the
// diagnostics block and the raw flag column. The level is one attribute on
// <html>, so the panels are hidden by the stylesheet rather than by
// rewriting their markup, and the table is rebuilt from visibleCols().
function applyComplexity(level, save) {
  if (COMPLEXITY_ORDER.indexOf(level) < 0) level = 'normal';
  var changed = S.complexity !== level;
  S.complexity = level;
  document.documentElement.setAttribute('data-complexity', level);
  if (save !== false) storeSet(COMPLEXITY_KEY, level);

  var seg = $('cplx-seg');
  if (seg) {
    var btns = seg.querySelectorAll('.seg-btn');
    for (var i = 0; i < btns.length; i++) {
      var lv = btns[i].dataset.level;
      btns[i].setAttribute('aria-pressed', lv === level ? 'true' : 'false');
      btns[i].title = xlate(COMPLEXITY_NOTE_KEY[lv] || lv, COMPLEXITY_NOTE[lv] || lv);
    }
  }

  // Simple has no advanced panel, expand-by-rule bar or legend to leave open.
  if (level === 'simple') {
    var adv = $('advanced'), advBtn = $('adv-toggle');
    if (adv) adv.hidden = true;
    if (advBtn) advBtn.setAttribute('aria-expanded', 'false');
    var xb = $('expand-bar');
    if (xb) {
      xb.hidden = true;
      var xbb = $('tree-expand');
      if (xbb) xbb.setAttribute('aria-expanded', 'false');
    }
    setViewBar(null, false);
  }

  // Rebuild the table with the columns this level allows: applyCols() sees
  // the new signature, rebuilds the header and resets the row pool.
  S.colSig = '';
  if (tableList) {
    applyCols();
    renderTable();
  }
  renderInspector();
  updateDiag();
  scheduleTreemap();
  if (changed && save !== false) toast(xlatef('toast-interface', [xlate(COMPLEXITY_NOTE_KEY[level] || level, COMPLEXITY_NOTE[level] || level)]), 'ok');
}

// --------------------------------------------------- expert diagnostics
// The API reports both the requested and the used engine, but not the
// thread count or the process priority. Threads therefore show what this
// page asked for (0 = every core, which the server then picks) and the
// priority names the server's documented default instead of inventing a
// number. Raw flags are the scan's own flag word for the selected item.
function updateDiag() {
  var e = $('diag-engine');
  if (!e) return;
  var scan = S.scan || {};
  var cores = (typeof navigator !== 'undefined' && navigator.hardwareConcurrency) || 0;
  var req = scan.engine_requested || S.reqEngine || '';
  var used = scan.engine_used || '';
  if (!req && !used) setTxt(e, '—');
  else if (used && req && used !== req) setTxt(e, engineName(req) + ' → ' + engineName(used));
  else setTxt(e, engineName(used || req));
  xlateTitlef(e, 'diag-engine-title', [req || '?', used || '?'], 'engine_requested=' + (req || '?') + ' · engine_used=' + (used || '?'));

  var th = $('diag-threads');
  if (S.reqThreads > 0) setTxt(th, xlatef('diag-threads-req', [S.reqThreads, cores || '?'], '{0} of {1} cores'));
  else setTxt(th, cores ? xlatef('diag-threads-all', [cores], 'all {0} cores') : xlate('diag-threads-cores', 'all cores'));
  xlateTitlef(th, 'diag-threads-title', [cores || xlate('diag-threads-unknown', 'an unknown number of')],
    'Threads this page asked the server for (0 means every available core). ' +
    'navigator.hardwareConcurrency reports ' + (cores || 'an unknown number of') + ' logical processors.');

  var pr = $('diag-prio');
  setTxt(pr, xlate('diag-prio-normal', 'normal'));
  xlateTitle(pr, 'diag-prio-title',
    'volundex serve runs its scan threads at THREAD_PRIORITY_NORMAL unless the ' +
    'server was started with --priority. The HTTP API does not expose the live priority.');

  var f = $('diag-flags');
  var sel = S.rowSel || S.focus;
  if (!sel) { setTxt(f, '—'); f.title = xlate('status-nothing-selected', 'Nothing selected'); return; }
  setTxt(f, flagsHex(sel.flags || 0));
  var names = flagNames(sel);
  xlateTitlef(f, 'diag-flags-title', [flagsHex(sel.flags || 0), names.length ? names.join(', ') : xlate('insp-no-attrs', 'no attributes')],
    flagsHex(sel.flags || 0) + ' — ' + (names.length ? names.join(', ') : 'no attributes'));
}

// ---------------------------------------------------------- settings sheet
function moreParts() {
  return {
    btn: $('more-btn'),
    menu: $('more-menu'),
    slot: $('more-slot'),
    close: $('more-close'),
    bar: document.querySelector('.topbar')
  };
}
function moreIsOpen() {
  var m = $('more-menu');
  if (!m) return false;
  return !!m.open || m.hasAttribute('open');
}
function syncMoreState(open) {
  var p = moreParts();
  if (p.btn) p.btn.setAttribute('aria-expanded', open ? 'true' : 'false');
  if (p.bar) p.bar.classList.toggle('more-open', !!open);
}
// Visible, enabled tab stops inside the open More dialog, in DOM order.
function moreFocusables() {
  var p = moreParts();
  if (!p.menu) return [];
  var sel = 'button:not([disabled]), a[href], input:not([disabled]), ' +
    'select:not([disabled]), textarea:not([disabled]), [tabindex]:not([tabindex="-1"])';
  var nodes = p.menu.querySelectorAll(sel);
  var out = [];
  for (var i = 0; i < nodes.length; i++) {
    var n = nodes[i];
    if (n.hidden || n.disabled) continue;
    if (n.tabIndex !== undefined && n.tabIndex < 0) continue;
    if (n.closest && n.closest('[hidden]')) continue;
    if (n.getClientRects) { if (!n.getClientRects().length) continue; }
    else if (!(n.offsetWidth || n.offsetHeight)) continue;
    out.push(n);
  }
  return out;
}
function openMore() {
  var p = moreParts();
  if (!p.menu) return;
  if (typeof p.menu.showModal === 'function') {
    try { p.menu.showModal(); } catch (e) { p.menu.setAttribute('open', ''); }
  } else {
    p.menu.setAttribute('open', '');
  }
  syncMoreState(true);
  // Open on the first moved control rather than the close button, so the
  // first Tab through the sheet walks the controls in reading order.
  var first = p.slot.querySelector('button, select, input, a[href], [tabindex]:not([tabindex="-1"])') ||
    p.menu.querySelector('button, select, input, a[href], [tabindex]:not([tabindex="-1"])');
  if (first) { try { first.focus(); } catch (e2) {} }
}
function closeMore() {
  var p = moreParts();
  if (!p.menu) return;
  var had = moreIsOpen();
  if (typeof p.menu.close === 'function' && p.menu.open) {
    try { p.menu.close(); } catch (e) { p.menu.removeAttribute('open'); }
  } else {
    p.menu.removeAttribute('open');
  }
  syncMoreState(false);
  if (had && p.btn && !p.btn.hidden && document.activeElement !== p.btn) {
    try { p.btn.focus(); } catch (e3) {}
  }
}
function setupTopbarMore() {
  var p = moreParts();
  if (!p.btn || !p.menu || !p.slot) return;
  p.btn.addEventListener('click', function () {
    if (moreIsOpen()) closeMore(); else openMore();
  });
  if (p.close) p.close.addEventListener('click', function () { closeMore(); });
  p.menu.addEventListener('click', function (ev) {
    if (ev.target === p.menu) closeMore();   // backdrop click outside the panel
  });
  p.menu.addEventListener('cancel', function () { syncMoreState(false); });
  p.menu.addEventListener('close', function () { syncMoreState(false); });
  // Keep Tab / Shift+Tab cycling only through the dialog's visible
  // focusable controls. Native modal dialogs usually contain focus, but a
  // browser can drop one step to <body> from the last control, so the wrap
  // is done explicitly here instead of relying on the browser.
  p.menu.addEventListener('keydown', function (ev) {
    if (ev.key === 'Escape') { ev.preventDefault(); closeMore(); return; }
    if (ev.key !== 'Tab') return;
    var f = moreFocusables();
    if (!f.length) { ev.preventDefault(); return; }
    var first = f[0], last = f[f.length - 1];
    var active = document.activeElement;
    if (!p.menu.contains(active)) {
      ev.preventDefault();
      try { (ev.shiftKey ? last : first).focus(); } catch (eT) {}
      return;
    }
    if (ev.shiftKey) {
      if (active === first || active === p.menu) { ev.preventDefault(); try { last.focus(); } catch (eT2) {} }
    } else if (active === last) {
      ev.preventDefault();
      try { first.focus(); } catch (eT3) {}
    }
  });
  // Reset view opens its own prompt: close first so focus
  // returns to the bar, then let the control's own handler run.
  p.menu.addEventListener('click', function (ev) {
    var t = ev.target;
    if (t && t.closest && t.closest('#reset-view-btn')) closeMore();
  }, true);
  document.addEventListener('click', function (ev) {
    if (!moreIsOpen()) return;
    if (p.menu.contains(ev.target) || p.btn.contains(ev.target)) return;
    closeMore();
  });
}
