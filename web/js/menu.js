// Volundex page - the context menu

// ---------------------------------------------------------- context menu
// Right-click, Shift+F10 or the menu key on anything that stands for a file
// or folder. Every action shows or copies; the last one opens the delete dialog.
var ctxMenu = null;            // { el, back }
function ctxOpen() { return !!ctxMenu; }

function closeCtx(refocus) {
  if (!ctxMenu) return;
  var c = ctxMenu;
  ctxMenu = null;
  c.el.remove();
  if (refocus && c.back && c.back.focus) {
    try { c.back.focus({ preventScroll: true }); } catch (e) { c.back.focus(); }
  }
}

function revealInExplorer(path) {
  apiFetch(API + '/scans/' + encodeURIComponent(S.scanId) + '/reveal', { method: 'POST', body: { path: path } })
    .catch(function (e) {
      toast(e.status === 410 ? xlate('ctx-gone', 'It no longer exists. Scan again to see the current state.')
        : xlatef('ctx-reveal-failed', [e.detail || e.message], 'Could not show it in Explorer: {0}'), 'bad');
    });
}

// `node` is null for a row that only knows its path (top files, duplicates).
function openCtx(node, path, x, y) {
  var back = document.activeElement;
  closeCtx(false);
  hideRichTip();
  if (!path) return;
  var name = (node && node.name) || path.slice(Math.max(path.lastIndexOf('\\'), path.lastIndexOf('/')) + 1) || path;
  var items = [];
  if (node && node.is_dir && (!S.focus || node.id !== S.focus.id || S.mode !== 'children')) {
    items.push([xlate('ctx-open', 'Open folder'), function () { focusNode(node, { expand: true, reveal: true }); }]);
  }
  if (S.meta && S.meta.reveal) {
    items.push([xlate('ctx-reveal', 'Show in Explorer'), function () { revealInExplorer(path); }]);
  }
  items.push([xlate('insp-copy-path', 'Copy path'), function () {
    copyText(path, xlate('copy-path-done', 'Copied path to clipboard'));
  }]);
  if (node && node.is_dir && node.id !== 0) {
    items.push([xlate('ctx-rescan', 'Scan this folder'), function () {
      $('scan-path').value = path;
      startScan();
    }]);
  }
  var gate = deleteGate(node);
  if (gate) items.push([xlate('del-action', 'Delete…'), function () { startDelete(node); }, gate]);

  var m = el('div', 'ctx');
  m.setAttribute('role', 'menu');
  m.setAttribute('aria-label', xlatef('ctx-aria', [name], 'Actions for {0}'));
  var head = el('div', 'ctx-name', name);
  head.setAttribute('aria-hidden', 'true');
  head.title = path;
  m.appendChild(head);
  items.forEach(function (it) {
    var b = el('button', 'ctx-item', it[0]);
    b.type = 'button';
    b.setAttribute('role', 'menuitem');
    b.tabIndex = -1;
    if (it[2]) {
      m.appendChild(el('div', 'ctx-sep')).setAttribute('role', 'separator');
      if (it[2] !== 'ok') {
        b.setAttribute('aria-disabled', 'true');   // it still opens, to say why
        b.title = xlate(it[2] === 'off' ? 'del-action-off' : 'admin-needs-elevation');
      }
    }
    b.addEventListener('click', function () { closeCtx(true); it[1](); });
    b.addEventListener('pointerenter', function () { b.focus({ preventScroll: true }); });
    m.appendChild(b);
  });
  document.body.appendChild(m);
  ctxMenu = { el: m, back: back };
  var w = m.offsetWidth, h = m.offsetHeight;
  layout(m).left = Math.round(clamp(x, 8, Math.max(8, window.innerWidth - w - 8))) + 'px';
  layout(m).top = Math.round(y + h > window.innerHeight - 8 ? Math.max(8, y - h) : y) + 'px';
  var all = m.querySelectorAll('.ctx-item');
  all[0].focus({ preventScroll: true });
  m.addEventListener('keydown', function (ev) {
    var i = Array.prototype.indexOf.call(all, document.activeElement), n = all.length;
    if (ev.key === 'ArrowDown') i = (i + 1) % n;
    else if (ev.key === 'ArrowUp') i = (i + n - 1) % n;
    else if (ev.key === 'Home') i = 0;
    else if (ev.key === 'End') i = n - 1;
    else if (ev.key === 'Escape' || ev.key === 'Tab') { ev.preventDefault(); ev.stopPropagation(); closeCtx(true); return; }
    else return;
    ev.preventDefault();
    ev.stopPropagation();
    all[i].focus({ preventScroll: true });
  });
  m.addEventListener('contextmenu', function (ev) { ev.preventDefault(); ev.stopPropagation(); });
  m.addEventListener('focusout', function (ev) { if (!m.contains(ev.relatedTarget)) closeCtx(false); });
}

function onContextMenu(ev) {
  var t = ev.target;
  // Typing and copying keep the menu of the browser.
  if (t.closest('input, textarea, select') || String(window.getSelection ? window.getSelection() : '')) return;
  var at = { x: ev.clientX, y: ev.clientY };
  function under(node) {       // the keyboard names no point: use the row itself
    var r = rowElRect(node);
    if (r) at = { x: r.left + 24, y: r.bottom };
  }
  var hit = null, row;
  if (!S.live && S.ready) {
    if ((row = t.closest('.dt-row'))) {
      var item = tableList.items[parseInt(row.dataset.idx, 10)];
      if (item) { selectRow(item, { focusGrid: true }); hit = [item, rowPathOf(item)]; }
    } else if ((row = t.closest('.trow'))) {
      var n = S.byId[parseInt(row.dataset.id, 10)];
      if (n) { try { $('tree-grid').focus({ preventScroll: true }); } catch (e) { /* focus is a courtesy */ } hit = [n, pathOfNode(n)]; }
    } else if ((row = t.closest('[data-path]')) && t.closest('#top-body, #dup-body')) {
      hit = [null, row.dataset.path];
    } else if (t.closest('#tm-wrap')) {
      var cv = $('treemap'), box = cv.getBoundingClientRect(), keyed = lastInput === 'keyboard';
      var rec = keyed ? S.tmTop[S.tmPick] : tmHit(ev.clientX - box.left, ev.clientY - box.top);
      if (keyed && rec) at = { x: box.left + rec.x + 12, y: box.top + rec.y + rec.h };
      if (rec && !rec.other) hit = [S.byId[rec.node.id] || rec.node, rec.path];
      else if (!rec && S.tm && tmHubHit(ev)) hit = [S.byId[S.tmRoot] || S.tm, S.tm.path];
    } else if (t.closest('#ct-grid') && S.rowSel) {
      under($('ctr-' + S.rowSelId));
      hit = [S.rowSel, rowPathOf(S.rowSel)];
    } else if (t.closest('#tree-grid') && S.byId[S.treeSel]) {
      under($('tr-' + S.treeSel));
      hit = [S.byId[S.treeSel], pathOfNode(S.byId[S.treeSel])];
    }
  }
  if (hit && hit[1]) {
    ev.preventDefault();
    openCtx(hit[0], hit[1], at.x, at.y);
  } else {
    closeCtx(false);
    // "Back" and "Save as" belong to a browser, not to an app window.
    if (S.meta && S.meta.app) ev.preventDefault();
  }
}

function wireCtx() {
  document.addEventListener('contextmenu', onContextMenu);
  // Asked for by key as well, so it does not depend on the browser turning
  // the key into an event of its own.
  document.addEventListener('keydown', function (ev) {
    if (ev.key !== 'ContextMenu' && !(ev.key === 'F10' && ev.shiftKey)) return;
    if (!ev.target.closest || !ev.target.closest('#ct-grid, #tree-grid, #tm-wrap')) return;
    lastInput = 'keyboard';
    onContextMenu({ target: ev.target, clientX: 0, clientY: 0, preventDefault: function () { ev.preventDefault(); } });
  });
  document.addEventListener('pointerdown', function (ev) { if (ctxMenu && !ctxMenu.el.contains(ev.target)) closeCtx(false); }, true);
  document.addEventListener('scroll', function () { closeCtx(false); }, true);
  window.addEventListener('resize', function () { closeCtx(false); });
  window.addEventListener('blur', function () { closeCtx(false); });
}

function rowElRect(node) {
  if (!node || !node.getBoundingClientRect) return null;
  return node.getBoundingClientRect();
}

// Hover: delegated, so recycled virtual rows need no per-row wiring.
function hoverRichTip(ev, kind) {
  if (S.live || ctxOpen()) return;
  var row = ev.target && ev.target.closest ? ev.target.closest(kind === 'table' ? '.dt-row' : '.trow') : null;
  if (!row) { hideRichTip(); return; }
  var rect = rowElRect(row);
  if (kind === 'table') {
    var idx = parseInt(row.dataset.idx, 10);
    var item = tableList && tableList.items[idx];
    if (!item) { hideRichTip(); return; }
    showRichTip(tipSpecForNode(item, rowPathOf(item)), rect);
  } else {
    var n = S.byId[parseInt(row.dataset.id, 10)];
    if (!n) { hideRichTip(); return; }
    showRichTip(tipSpecForNode(n, pathOfNode(n)), rect);
  }
}

// Keyboard: the grid keeps focus (roving aria-activedescendant), so "the
// focused row" is the selected one. Pointer-driven focus stays quiet: a
// click that lands on a row already shows the hover tip.
var lastInput = 'keyboard';

function focusRichTip() {
  if (lastInput !== 'keyboard') return;
  var ae = document.activeElement;
  var grid = $('ct-grid'), tree = $('tree-grid'), cv = $('treemap');
  if (ae === grid && S.rowSel) {
    var el2 = $('ctr-' + S.rowSelId) || grid;
    showRichTip(tipSpecForNode(S.rowSel, rowPathOf(S.rowSel)), rowElRect(el2));
  } else if (ae === tree && S.treeSel >= 0 && S.byId[S.treeSel]) {
    var node = $('tr-' + S.treeSel) || tree;
    showRichTip(tipSpecForNode(S.byId[S.treeSel], pathOfNode(S.byId[S.treeSel])), rowElRect(node));
  } else if (ae === cv) {
    var rec = S.tmHover || S.tmTop[S.tmPick];
    if (!rec) return;
    showRichTip(rec.other ? tipSpecForOther(rec) : tipSpecForNode(rec.node, rec.path), tmRecRect(rec));
  }
}

function tmRecRect(rec) {
  var cv = $('treemap');
  if (!cv || !rec) return null;
  var r = cv.getBoundingClientRect();
  return {
    left: r.left + rec.x, top: r.top + rec.y,
    right: r.left + rec.x + rec.w, bottom: r.top + rec.y + rec.h
  };
}
