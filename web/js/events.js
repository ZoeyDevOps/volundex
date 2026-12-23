// Volundex page - connecting buttons and keys

// ------------------------------------------------------------------- wire
function wireEvents() {
  setupTopbarMore();
  $('scan-form').addEventListener('submit', startScan);
  var langSel = $('lang-select');
  if (langSel) langSel.addEventListener('change', function () { setLocale(langSel.value); });
  var optSc = $('opt-shortcuts');
  if (optSc) optSc.addEventListener('change', function () { applyShortcuts(optSc.checked); });
  var pathInput = $('scan-path');
  if (pathInput) pathInput.addEventListener('input', function () {
    syncPathTitle(pathInput);
    setFieldError(pathInput, 'scan-path-err', '');
  });
  // Defensive live-region attributes: index.html may add them in parallel,
  // but the search count and the empty/filter state must always be
  // announced by assistive tech.
  ['find-hint', 'ct-empty'].forEach(function (liveId) {
    var liveNode = $(liveId);
    if (!liveNode) return;
    if (!liveNode.getAttribute('role')) liveNode.setAttribute('role', 'status');
    if (!liveNode.getAttribute('aria-live')) liveNode.setAttribute('aria-live', 'polite');
    if (!liveNode.getAttribute('aria-atomic')) liveNode.setAttribute('aria-atomic', 'true');
  });
  // Only reserve room for the find status while it actually has text; the
  // empty search field uses that width for its placeholder and query.
  var findHint = $('find-hint');
  if (findHint) {
    var findWrap = findHint.closest ? findHint.closest('.findwrap') : null;
    var syncFindHint = function () {
      if (findWrap) findWrap.classList.toggle('has-hint', !!findHint.textContent.trim());
    };
    syncFindHint();
    if (window.MutationObserver) {
      new MutationObserver(syncFindHint).observe(findHint, { childList: true, characterData: true, subtree: true });
    }
  }
  $('stop-btn').addEventListener('click', stopScan);
  $('adv-toggle').addEventListener('click', function () {
    var a = $('advanced');
    var open = a.hidden;
    a.hidden = !open;
    this.setAttribute('aria-expanded', open ? 'true' : 'false');
  });

  $('theme-btn').addEventListener('click', function () {
    var cur = document.documentElement.getAttribute('data-theme') || 'auto';
    applyTheme(cur === 'auto' ? 'dark' : cur === 'dark' ? 'light' : 'auto');
  });
  Array.prototype.forEach.call(document.querySelectorAll('[data-theme-set]'), function (b) {
    b.addEventListener('click', function () { applyTheme(b.dataset.themeSet); });
  });
  $('density-btn').addEventListener('click', function () {
    var cur = document.documentElement.getAttribute('data-density') || 'comfortable';
    applyDensity(cur === 'compact' ? 'comfortable' : 'compact');
  });

  // Complexity: Simple / Normal / Expert. Persisted, and every level keeps
  // the scan form and the treemap, so a scan can be started and read in any
  // of them.
  var cplx = $('cplx-seg');
  if (cplx) {
    Array.prototype.forEach.call(cplx.querySelectorAll('.seg-btn'), function (b) {
      b.addEventListener('click', function () { applyComplexity(b.dataset.level); });
    });
  }

  // treemap view mode: Blocks / Iso / Cushion / Pie
  TM_MODES.forEach(function (m) {
    var b = $('tm-mode-' + m);
    if (b) b.addEventListener('click', function () { applyTmMode(m); });
  });

  $('recent-btn').addEventListener('click', function (ev) {
    ev.stopPropagation();
    showRecent($('recent-pop').hidden);
  });
  $('recent-refresh').addEventListener('click', function (ev) { ev.stopPropagation(); loadRecent(); });
  document.addEventListener('click', function (ev) {
    var pop = $('recent-pop');
    if (pop && !pop.hidden &&
        !ev.target.closest('#recent-pop') && !ev.target.closest('#recent-btn')) {
      showRecent(false);
    }
    var fh = $('find-hist');
    if (fh && !fh.hidden &&
        !ev.target.closest('#find-hist') && !ev.target.closest('#find-hist-btn') &&
        !ev.target.closest('#find-q')) {
      setSearchPop(false);
    }
    // The highlight legend and the column chooser are reference panels: they
    // stay open while rows are clicked or scrolled, and close on Escape, on
    // their own button, or when the other one opens.
  });

  $('banner-dismiss').addEventListener('click', hideBanner);
  $('banner-retry').addEventListener('click', function () {
    hideBanner();
    if (S.scanId) openScan(S.scanId); else loadMeta();
  });
  $('signin').addEventListener('submit', signIn);
  $('empty-retry').addEventListener('click', function () { loadMeta(); loadRecent(); });

  Array.prototype.forEach.call(document.querySelectorAll('.chipbtn[data-path]'), function (b) {
    b.addEventListener('click', function () {
      $('scan-path').value = b.dataset.path;
      // One click starts the scan; the chip is a suggestion, not a draft.
      startScan();
    });
  });
  var resumeBtn = $('empty-resume');
  if (resumeBtn) resumeBtn.addEventListener('click', function () {
    if (resumeBtn.dataset.scanId) openScan(resumeBtn.dataset.scanId);
  });

  $('reset-view-btn').addEventListener('click', resetView);
  $('help-btn').addEventListener('click', function () { showHelp(true); });
  $('help-close').addEventListener('click', function () { showHelp(false); });
  // A modal is a modal: Tab stays inside the dialog, click-away closes it.
  var helpBack = $('help-modal');
  helpBack.addEventListener('click', function (ev) {
    if (ev.target === helpBack) showHelp(false);
  });
  helpBack.addEventListener('keydown', function (ev) {
    if (ev.key !== 'Tab') return;
    var focusables = helpBack.querySelectorAll('button, a[href], input, select, textarea, [tabindex]:not([tabindex="-1"])');
    if (!focusables.length) return;
    var first = focusables[0], last = focusables[focusables.length - 1];
    if (!helpBack.contains(document.activeElement)) { ev.preventDefault(); first.focus(); return; }
    if (ev.shiftKey && ev.target === first) { ev.preventDefault(); last.focus(); }
    else if (!ev.shiftKey && ev.target === last) { ev.preventDefault(); first.focus(); }
  });

  $('tree-collapse').addEventListener('click', collapseAll);
  $('tm-up').addEventListener('click', tmUp);
  $('insp-up').addEventListener('click', goUp);
  $('insp-open').addEventListener('click', function () {
    var n = S.rowSel || S.focus;
    if (n && n.is_dir) focusNode(n, { expand: true, reveal: true });
  });
  $('copy-path').addEventListener('click', function () {
    var n = S.rowSel || S.focus;
    if (n) copyText(n.path || pathOfNode(n), xlate('copy-path-done', 'Copied path to clipboard'));
  });

  // clipboard: the button copies the view, Ctrl+C copies the selection
  var copyBtn = $('ct-copy');
  if (copyBtn) copyBtn.addEventListener('click', copyView);

  // tree
  var tree = $('tree-grid');
  tree.addEventListener('keydown', treeKey);
  tree.addEventListener('click', function (ev) {
    var row = ev.target.closest('.trow');
    if (!row) return;
    var id = parseInt(row.dataset.id, 10);
    var node = S.byId[id];
    if (!node) return;
    if (ev.target.closest('.twist')) {
      if (node.is_dir) toggleExpand(id);
      tree.focus({ preventScroll: true });
      ev.stopPropagation();
      return;
    }
    if (ev.detail === 2) {
      selectTreeNode(id, { immediate: true });
      focusNode(node, { expand: true, reveal: true });
      return;
    }
    selectTreeNode(id, { immediate: false });
    try { tree.focus({ preventScroll: true }); } catch (e) { tree.focus(); }
  });

  // table
  var grid = $('ct-grid');
  grid.addEventListener('keydown', tableKey);
  var rowsHost = $('ct-rows');
  rowsHost.addEventListener('click', function (ev) {
    var row = ev.target.closest('.dt-row');
    if (!row || S.live) return;
    var idx = parseInt(row.dataset.idx, 10);
    var item = tableList.items[idx];
    if (!item) return;
    selectRow(item, { focusGrid: true });
    if (ev.detail === 2 && item.is_dir) focusNode(item, { expand: true, reveal: true });
  });
  rowsHost.addEventListener('dblclick', function (ev) {
    var row = ev.target.closest('.dt-row');
    if (!row) return;
    var idx = parseInt(row.dataset.idx, 10);
    var item = tableList.items[idx];
    if (item && item.is_dir && !S.live) focusNode(item, { expand: true, reveal: true });
  });

  // Rich tooltips: delegated over the recycled rows, plus the tree and the
  // chart. A scroll or a leave hides the tip so nothing floats over a list
  // that has moved underneath it.
  rowsHost.addEventListener('pointerover', function (ev) { hoverRichTip(ev, 'table'); });
  rowsHost.addEventListener('pointerleave', hideRichTip);
  var tRows = $('tree-rows');
  if (tRows) {
    tRows.addEventListener('pointerover', function (ev) { hoverRichTip(ev, 'tree'); });
    tRows.addEventListener('pointerleave', hideRichTip);
  }
  var ctScroll = $('ct-scroll');
  if (ctScroll) ctScroll.addEventListener('scroll', hideRichTip, { passive: true });
  var treeScroll = $('tree-scroll');
  if (treeScroll) treeScroll.addEventListener('scroll', hideRichTip, { passive: true });
  window.addEventListener('resize', hideRichTip, { passive: true });
  document.addEventListener('pointerdown', function () { lastInput = 'pointer'; }, true);
  document.addEventListener('keydown', function (ev) {
    if (ev.key !== 'Control' && ev.key !== 'Shift' && ev.key !== 'Alt' && ev.key !== 'Meta') lastInput = 'keyboard';
  }, true);
  document.addEventListener('focusin', function (ev) {
    var t = ev.target;
    if (t === $('ct-grid') || t === $('tree-grid') || t === $('tm-wrap') || t === $('treemap')) focusRichTip();
  });
  document.addEventListener('focusout', function (ev) {
    var t = ev.target;
    if (t === $('ct-grid') || t === $('tree-grid') || t === $('tm-wrap') || t === $('treemap')) hideRichTip();
  });

  // header sorting/resizing
  var head = $('ct-head');
  head.addEventListener('click', function (ev) {
    if (ev.target.closest('.grip')) return;
    var th = ev.target.closest('.th');
    if (!th || !th.dataset.col || !th.classList.contains('sortable')) return;
    setSort(th.dataset.col);
  });
  head.addEventListener('keydown', function (ev) {
    var th = ev.target.closest('.th');
    if (!th) return;
    if ((ev.key === 'Enter' || ev.key === ' ') && th.dataset.col && th.classList.contains('sortable')) {
      ev.preventDefault();
      setSort(th.dataset.col);
      return;
    }
    if (ev.key === 'ArrowRight' || ev.key === 'ArrowLeft') {
      ev.preventDefault();
      var cells = Array.prototype.slice.call(head.querySelectorAll('.th'));
      var i = cells.indexOf(th);
      var j = ev.key === 'ArrowRight' ? Math.min(cells.length - 1, i + 1) : Math.max(0, i - 1);
      if (cells[j]) cells[j].focus();
    }
  });
  head.addEventListener('pointerdown', function (ev) {
    var grip = ev.target.closest('.grip');
    if (!grip) return;
    ev.preventDefault();
    ev.stopPropagation();
    var key = grip.dataset.grip;
    var th = grip.closest('.th');
    var col = null;
    for (var ci = 0; ci < COLS.length; ci++) if (COLS[ci].key === key) { col = COLS[ci]; break; }
    var minW = col ? (col.min || 40) : 40;
    var startX = ev.clientX;
    var startW = th.getBoundingClientRect().width;
    var dt = $('ct-grid');
    dt.classList.add('resizing');
    function move(e) {
      var w = Math.max(minW, startW + (e.clientX - startX));
      S.colW[key] = Math.round(w);
      applyCols();
    }
    function up() {
      document.removeEventListener('pointermove', move);
      document.removeEventListener('pointerup', up);
      dt.classList.remove('resizing');
      // Persist immediately: a reload must reproduce exactly what was dragged.
      storeSet('volundex.cols', JSON.stringify(S.colW));
    }
    document.addEventListener('pointermove', move);
    document.addEventListener('pointerup', up);
  });
  head.addEventListener('dblclick', function (ev) {
    var grip = ev.target.closest('.grip');
    if (!grip) return;
    delete S.colW[grip.dataset.grip];
    storeSet('volundex.cols', JSON.stringify(S.colW));
    applyCols();
  });

  // scroll: virtual rows + header sync
  $('ct-scroll').addEventListener('scroll', syncHeadScroll, { passive: true });
  $('ct-scroll').addEventListener('scroll', function () {
    var g = $('ct-grid'), sc = $('ct-scroll');
    var on = sc.scrollTop > 1;
    if (g && g.classList.contains('scrolled') !== on) g.classList.toggle('scrolled', on);
  }, { passive: true });
  if (window.ResizeObserver) {
    var ro = new ResizeObserver(function () { applyCols(); });
    ro.observe($('ct-scroll'));
  } else {
    window.addEventListener('resize', applyCols);
  }

  // find
  var findQ = $('find-q');
  findQ.addEventListener('input', debounce(runFind, 220));
  findQ.addEventListener('keydown', function (ev) {
    if (ev.key === 'Escape') { ev.preventDefault(); exitFind(); }
    if (ev.key === 'Enter') { ev.preventDefault(); runFind(); }
    if (ev.key === 'ArrowDown') {
      ev.preventDefault();
      setSearchPop(true);
    }
  });
  var histBtn = $('find-hist-btn');
  if (histBtn) histBtn.addEventListener('click', function (ev) {
    ev.stopPropagation();
    setSearchPop($('find-hist').hidden);
  });
  ['find-min', 'find-age', 'find-kind', 'find-content'].forEach(function (id) {
    var n = $(id);
    if (!n) return;
    n.addEventListener('change', refilterFind);
    n.addEventListener('input', debounce(refilterFind, 250));
  });

  $('view-children').addEventListener('click', function () {
    if (S.mode === 'children') return;
    S.mode = 'children';
    setSeg('children');
    if (S.focus) focusNode(S.focus, { keepMode: true });
    else renderTable();
  });
  $('view-flat').addEventListener('click', enterFlat);

  $('home-btn').addEventListener('click', function () { if (S.scanId) goStart(); });

  // filters: one button opens the row, and says so when something is set
  var fBtn = $('flt-btn'), fBar = $('flt-bar');
  function syncFilters(open) {
    fBar.hidden = !open;
    fBtn.setAttribute('aria-expanded', open ? 'true' : 'false');
    storeSet('volundex.filters', open ? '1' : '0');
  }
  function markFilters() {
    var on = $('find-age').value !== '0' || $('find-kind').value !== 'all' || $('flt-group').value !== '' ||
      $('flt-hideempty').checked || $('find-content').checked || !!$('flt-minsize').value.trim();
    fBtn.classList.toggle('is-on', on);
  }
  fBtn.addEventListener('click', function () { syncFilters(fBar.hidden); });
  if (storeGet('volundex.filters', '0') === '1') syncFilters(true);
  ['input', 'change', 'click'].forEach(function (t) { fBar.addEventListener(t, function () { setTimeout(markFilters, 0); }); });
  // One size field for both jobs: the rows on screen and the next search.
  $('flt-minsize').addEventListener('input', function () {
    $('find-min').value = this.value;
    if ($('find-q').value.trim()) ['input', 'change'].forEach(function (t) { $('find-min').dispatchEvent(new Event(t, { bubbles: true })); });
  });

  // exports
  var expMenu = $('exports');
  if (expMenu) {
    document.addEventListener('click', function (ev) {
      if (expMenu.open && (!expMenu.contains(ev.target) || ev.target.closest('.xbtn'))) expMenu.open = false;
    });
    expMenu.addEventListener('keydown', function (ev) {
      if (ev.key !== 'Escape' || !expMenu.open) return;
      expMenu.open = false;
      expMenu.querySelector('summary').focus();
      ev.stopPropagation();
    });
  }
  EXPORT_FORMATS.forEach(function (f) {
    var a = $('exp-' + f);
    if (!a) return;
    a.addEventListener('click', function (ev) {
      if (a.getAttribute('aria-disabled') === 'true') { ev.preventDefault(); toast(xlate('toast-scan-first', 'Scan something first'), 'bad'); }
    });
  });

  wireCtx();
  wireDelete();

  // treemap
  var cv = $('treemap');
  cv.addEventListener('mousemove', tmHover);
  cv.addEventListener('mouseleave', function () {
    hideRichTip();
    if (S.tmHover && S.tmMode === 'rings') scheduleTreemap();
    S.tmHover = null;
    layout(cv).cursor = 'default';
  });
  $('tm-export').addEventListener('click', exportTreemapPng);
  cv.addEventListener('click', function (ev) {
    if (S.live) return;
    if (tmHubHit(ev)) { tmUp(); return; }
    var r = cv.getBoundingClientRect();
    var hit = tmHit(ev.clientX - r.left, ev.clientY - r.top);
    if (hit) selectFromTreemap(hit);
  });
  cv.addEventListener('dblclick', function (ev) {
    if (S.live) return;
    var r = cv.getBoundingClientRect();
    var hit = tmHit(ev.clientX - r.left, ev.clientY - r.top);
    if (!hit) return;
    if (hit.other) { toast(xlatef('toast-tile-groups', [tmOtherLabel(hit)], 'That tile groups {0}. Zoom into the folder to see them.')); return; }
    if (hit.node.is_dir) drillTreemap(hit.node.id, hit);
  });
  // The focusable group wrapper owns the keyboard and the accessible
  // name; the canvas inside stays the role="img" drawing surface.
  var tmWrap = $('tm-wrap');
  if (tmWrap) {
    tmWrap.addEventListener('keydown', tmKey);
    tmWrap.addEventListener('keydown', function () { if (richTipVisible()) focusRichTip(); });
    tmWrap.addEventListener('focus', function () {
      if (S.tmPick < 0 && S.tmTop.length) {
        S.tmPick = 0;
        tmSpeak(S.tmTop[0]);
        scheduleTreemap();
      }
    });
  }
  if (window.ResizeObserver) new ResizeObserver(scheduleTreemap).observe($('tm-wrap'));
  // Low windows have room for the map or the inspector, not for both.
  $('insp-show').addEventListener('click', function () {
    $('pane-right').classList.add('show-insp');
    $('insp-hide').focus();
  });
  $('insp-hide').addEventListener('click', function () {
    $('pane-right').classList.remove('show-insp');
    $('insp-show').focus();
    scheduleTreemap();
  });

  // narrow-screen pane buttons
  var pl = $('pane-left-toggle'), pr = $('pane-right-toggle');
  if (pl) pl.addEventListener('click', function () { togglePane('left'); });
  if (pr) pr.addEventListener('click', function () { togglePane('right'); });

  // dock
  var DOCK_ORDER = ['extensions', 'groups', 'owners', 'ages', 'top', 'dupes', 'diff', 'history'];
  var DOCK_TITLES = {
    extensions: 'dock-title-extensions',
    groups: 'dock-title-groups',
    owners: 'dock-title-owners',
    ages: 'dock-title-ages',
    top: 'dock-title-top',
    dupes: 'dock-title-dupes',
    diff: 'dock-title-diff',
    history: 'dock-title-history'
  };
  DOCK_ORDER.forEach(function (t) {
    var btn = $('tab-' + t);
    if (!btn) return;
    btn.title = xlate(DOCK_TITLES[t] || t);
    btn.addEventListener('click', function () { selectDock(t); });
    // Keep the focused tab inside the scrollable strip at narrow widths
    // (also covers programmatic focus and tabbing into the selected tab).
    btn.addEventListener('focus', function () {
      try { if (btn.scrollIntoView) btn.scrollIntoView({ block: 'nearest', inline: 'nearest' }); } catch (e) {}
    });
    btn.addEventListener('keydown', function (ev) {
      if (ev.key !== 'ArrowRight' && ev.key !== 'ArrowLeft' && ev.key !== 'Home' && ev.key !== 'End') return;
      ev.preventDefault();
      var i = DOCK_ORDER.indexOf(t);
      var j = ev.key === 'Home' ? 0
        : ev.key === 'End' ? DOCK_ORDER.length - 1
        : ev.key === 'ArrowRight' ? (i + 1) % DOCK_ORDER.length
        : (i - 1 + DOCK_ORDER.length) % DOCK_ORDER.length;
      selectDock(DOCK_ORDER[j]);
      var nb = $('tab-' + DOCK_ORDER[j]);
      if (nb) {
        nb.focus();
        try { if (nb.scrollIntoView) nb.scrollIntoView({ block: 'nearest', inline: 'nearest' }); } catch (e) {}
      }
    });
  });

  // ---- view filters, cost, groups editor and the age axis
  var fltGroup = $('flt-group');
  if (fltGroup) fltGroup.addEventListener('change', function () { applyGroupFilter(this.value); });

  var fltEmpty = $('flt-hideempty');
  if (fltEmpty) fltEmpty.addEventListener('change', function () {
    S.filters.hideEmpty = this.checked;
    persistFilters();
    refreshTable();
  });

  var fltMin = $('flt-minsize');
  if (fltMin) {
    var applyMin = function () {
      S.filters.minText = fltMin.value;
      var raw = String(fltMin.value || '').trim();
      var parsed = parseSize(fltMin.value);
      var ok = !raw || parsed > 0;
      setFieldError(fltMin, 'flt-minsize-err', ok ? '' : function () {
        return xlate('err-size-format', 'Enter a size such as 500M, 1,5G or 1.5T');
      }, fltMin.parentNode);
      S.filters.minSize = ok ? parsed : 0;
      persistFilters();
      refreshTable();
    };
    fltMin.addEventListener('input', debounce(applyMin, 220));
    fltMin.addEventListener('change', applyMin);
    fltMin.addEventListener('keydown', function (ev) {
      if (ev.key === 'Enter') { ev.preventDefault(); applyMin(); }
    });
  }

  var fltClear = $('flt-clear');
  if (fltClear) fltClear.addEventListener('click', clearFilters);

  var costRate = $('cost-rate');
  if (costRate) {
    var applyRate = function () { setPriceFrom(costRate.value); };
    costRate.addEventListener('input', debounce(applyRate, 220));
    costRate.addEventListener('change', applyRate);
    costRate.addEventListener('keydown', function (ev) {
      if (ev.key === 'Enter') { ev.preventDefault(); applyRate(); }
    });
  }
  var costCur = $('cost-cur');
  if (costCur) costCur.addEventListener('input', debounce(function () {
    S.currency = String(costCur.value || '').slice(0, 3) || '$';
    storeSet('volundex.currency', S.currency);
    refreshTable();
    updateStatus();
  }, 200));

  // ---- display options: highlight legend, column chooser, Δ Size
  var hlBtn = $('hl-btn');
  if (hlBtn) hlBtn.addEventListener('click', function (ev) {
    ev.stopPropagation();
    setViewBar('hl-bar', $('hl-bar').hidden);
  });
  var colBtn = $('col-btn');
  if (colBtn) colBtn.addEventListener('click', function (ev) {
    ev.stopPropagation();
    setViewBar('col-bar', $('col-bar').hidden);
  });
  [['hl-big', 'big'], ['hl-compress', 'compress'], ['hl-long', 'longPath']].forEach(function (pair) {
    var b = $(pair[0]);
    if (b) b.addEventListener('click', function () { setHighlightRule(pair[1]); });
  });
  var hlThr = $('hl-threshold');
  if (hlThr) {
    var applyThr = function () { setHighlightThreshold(hlThr.value); };
    hlThr.addEventListener('change', applyThr);
    hlThr.addEventListener('keydown', function (ev) {
      if (ev.key === 'Enter') { ev.preventDefault(); applyThr(); }
    });
  }
  var colReset = $('col-reset');
  if (colReset) colReset.addEventListener('click', showAllCols);
  var deltaBtn = $('delta-btn');
  if (deltaBtn) deltaBtn.addEventListener('click', function () { setDelta(!S.delta.on); });

  // ---- expand the tree by level or by size
  var exBtn = $('tree-expand');
  if (exBtn) exBtn.addEventListener('click', function () {
    var bar = $('expand-bar');
    var open = bar.hidden;
    bar.hidden = !open;
    exBtn.setAttribute('aria-expanded', open ? 'true' : 'false');
    if (open) {
      var inp = $('xp-levels');
      if (inp) { inp.focus(); if (inp.select) inp.select(); }
    }
  });
  var xpLevels = $('xp-levels-go');
  if (xpLevels) xpLevels.addEventListener('click', function () {
    expandStart('levels', $('xp-levels').value);
  });
  var xpSize = $('xp-size-go');
  if (xpSize) xpSize.addEventListener('click', function () {
    expandStart('size', parseSize($('xp-minsize').value));
  });
  ['xp-levels', 'xp-minsize'].forEach(function (id) {
    var n = $(id);
    if (!n) return;
    n.addEventListener('keydown', function (ev) {
      if (ev.key !== 'Enter') return;
      ev.preventDefault();
      if (id === 'xp-levels') expandStart('levels', n.value);
      else expandStart('size', parseSize(n.value));
    });
  });

  var grpBody = $('grp-body');
  if (grpBody) grpBody.addEventListener('click', function (ev) {
    var hit = ev.target.closest('[data-group]');
    if (hit) setGroupFilter(hit.dataset.group);
  });

  var grpEdit = $('grp-edit');
  if (grpEdit) grpEdit.addEventListener('click', function () {
    var box = $('grp-editor');
    var open = box.hidden;
    box.hidden = !open;
    grpEdit.setAttribute('aria-expanded', open ? 'true' : 'false');
    this.textContent = open ? xlate('grp-done', 'Done editing') : xlate('grp-edit', 'Edit groups');
    if (open) {
      renderGroupEditor();
      var first = box.querySelector('textarea');
      if (first) first.focus();
    }
  });
  var grpApply = $('grp-apply');
  if (grpApply) grpApply.addEventListener('click', applyGroupEditor);
  var grpReset = $('grp-reset');
  if (grpReset) grpReset.addEventListener('click', resetGroupTable);

  var ownRefresh = $('own-refresh');
  if (ownRefresh) ownRefresh.addEventListener('click', function () { loadOwners(true); });

  var ageApply = function () {
    if (!readAgeInputs()) { toast(xlate('toast-age-cuts', 'Cut points must be whole days, in ascending order'), 'bad'); return; }
    loadAges(true);
  };
  ['age-b1', 'age-b2', 'age-b3', 'age-b4'].forEach(function (id) {
    var n = $(id);
    if (!n) return;
    n.addEventListener('input', clearAgeErrors);
    n.addEventListener('change', ageApply);
    n.addEventListener('keydown', function (ev) {
      if (ev.key === 'Enter') { ev.preventDefault(); ageApply(); }
    });
  });
  var ageReset = $('age-reset');
  if (ageReset) ageReset.addEventListener('click', function () {
    S.ageBounds = [30, 365, 1095, 1825];
    storeSet('volundex.ageBounds', S.ageBounds.join(','));
    syncAgeInputs();
    loadAges(true);
  });

  $('dup-find').addEventListener('click', findDuplicates);
  $('diff-compare').addEventListener('click', runDiff);
  $('diff-snapshot').addEventListener('click', takeSnapshot);
  $('diff-refresh').addEventListener('click', function () { loadSnapshots().then(renderDiffState); });
  var hsRefresh = $('hs-refresh');
  if (hsRefresh) hsRefresh.addEventListener('click', function () { loadHistoryPanel(true); });
  $('dup-body').addEventListener('click', function (ev) {
    var cell = ev.target.closest('[data-path]');
    if (cell) copyText(cell.dataset.path);
  });
  $('top-body').addEventListener('click', function (ev) {
    var cell = ev.target.closest('[data-path]');
    if (cell) copyText(cell.dataset.path);
  });

  $('dock-toggle').addEventListener('click', function () {
    var dock = $('dock');
    setDockCollapsed(!dock.classList.contains('collapsed'), true);
  });

  // multi-root comparison strip: sortable headers, row click jumps to root
  var msHead = $('multi-strip-head');
  if (msHead) msHead.addEventListener('click', function (ev) {
    var b = ev.target.closest('[data-msort]');
    if (!b) return;
    var k = b.dataset.msort;
    if (S.multiSort.key === k) S.multiSort.order = S.multiSort.order === 'asc' ? 'desc' : 'asc';
    else { S.multiSort.key = k; S.multiSort.order = k === 'name' ? 'asc' : 'desc'; }
    renderMultiStrip();
  });
  var msRows = $('multi-strip-rows');
  if (msRows) msRows.addEventListener('click', function (ev) {
    var row = ev.target.closest('.ms-row');
    if (!row) return;
    var id = parseInt(row.dataset.id, 10);
    if (!S.byId[id]) return;
    selectTreeNode(id, { immediate: true, expand: true, reveal: true });
  });

  wireGutter($('gutter-l'), 'x', getLeft, setLeft, 16, 180, 760);
  wireGutter($('gutter-r'), 'x', getRight, setRight, 16, 300, 820);
  wireGutter($('gutter-rv'), 'y', getInspH, setInspH, 16, 140, 620);
  wireGutter($('dock-gutter'), 'y', getDockH, setDockH, 16, 90, 520);

  window.addEventListener('pagehide', function () { flushStore(); savePrefs(true); });

  document.addEventListener('keydown', function (ev) {
    // Ctrl+C on the contents table copies the selected row as TSV. A real
    // text selection, a form field or a modifier we do not own falls through
    // to the browser's own copy.
    if ((ev.ctrlKey || ev.metaKey) && !ev.altKey && !ev.shiftKey &&
        (ev.key === 'c' || ev.key === 'C')) {
      var tgt = ev.target;
      var tag = tgt && tgt.tagName ? tgt.tagName : '';
      if (tag === 'INPUT' || tag === 'TEXTAREA' || tag === 'SELECT' || (tgt && tgt.isContentEditable)) return;
      var selTxt = '';
      try { selTxt = window.getSelection ? String(window.getSelection()) : ''; } catch (e) { selTxt = ''; }
      if (selTxt) return;
      var grid = $('ct-grid');
      if (!grid || !tgt || !(tgt === grid || grid.contains(tgt))) return;
      if (!S.rowSel) return;
      ev.preventDefault();
      copySelection();
      return;
    }
    // "/" focuses the search field unless the user is already typing, a
    // modal is open, or a modifier is held. The input carries
    // aria-keyshortcuts="/". Wired in boot(), so the shortcut only exists
    // once the app is ready.
    if (shortcutsOn() && ev.key === '/' && !ev.ctrlKey && !ev.metaKey && !ev.altKey && !ev.shiftKey &&
        !ev.isComposing && !ev.defaultPrevented) {
      var st = ev.target;
      var stag = st && st.tagName ? st.tagName : '';
      var openModal = $('help-modal');
      if (openModal && !openModal.hidden) return;
      var openDlg = null;
      try { openDlg = document.querySelector('dialog[open]'); } catch (e) { openDlg = null; }
      if (openDlg) return;
      if (stag === 'INPUT' || stag === 'TEXTAREA' || stag === 'SELECT' || (st && st.isContentEditable)) return;
      var fq = $('find-q');
      if (fq) { ev.preventDefault(); fq.focus(); if (fq.select) fq.select(); }
      return;
    }
    if (ev.key === 'Escape') {
      // Topmost layer first: the modal covers everything else.
      var hm = $('help-modal');
      if (hm && !hm.hidden) { showHelp(false); return; }
      if (richTipVisible()) { hideRichTip(); return; }
      var pop = $('recent-pop');
      if (pop && !pop.hidden) { showRecent(false); return; }
      if (S.fhOpen) { setSearchPop(false); return; }
      var hb = $('hl-bar');
      if (hb && !hb.hidden) { setViewBar('hl-bar', false); var hbb = $('hl-btn'); if (hbb) hbb.focus(); return; }
      var cb = $('col-bar');
      if (cb && !cb.hidden) { setViewBar('col-bar', false); var cbb = $('col-btn'); if (cbb) cbb.focus(); return; }
      var xb = $('expand-bar');
      if (xb && !xb.hidden) {
        xb.hidden = true;
        var xbb = $('tree-expand');
        if (xbb) { xbb.setAttribute('aria-expanded', 'false'); xbb.focus(); }
        return;
      }
      hideBanner();
    }
  });

  if (window.matchMedia) {
    var mq = window.matchMedia('(prefers-color-scheme: light)');
    var onChange = function () {
      if ((document.documentElement.getAttribute('data-theme') || 'auto') === 'auto') {
        applyTheme('auto');
      }
    };
    if (mq.addEventListener) mq.addEventListener('change', onChange);
  }
}

// ------------------------------------------------------------ shortcuts
// The "/" accelerator focuses the find field from anywhere; it is optional
// (WCAG 2.1.4) and the off switch lives in the Help/About panel.
function shortcutsOn() { return S.shortcuts !== false; }
function applyShortcuts(on, save) {
  S.shortcuts = on !== false;
  if (save !== false) storeSet(SHORTCUTS_KEY, S.shortcuts ? '1' : '0');
  var cb = $('opt-shortcuts');
  if (cb) cb.checked = S.shortcuts;
  var fq = $('find-q');
  if (fq) {
    if (S.shortcuts) fq.setAttribute('aria-keyshortcuts', '/');
    else fq.removeAttribute('aria-keyshortcuts');
  }
}

// ------------------------------------------------------------ language switch
function setLocale(loc) {
  if (LOCALES.indexOf(loc) < 0) loc = 'en';
  locale = loc;
  fmtCache.loc = null;       // rebuild the Intl number/date formatters
  storeSet(LOCALE_KEY, loc);
  applyI18n();
  refreshChrome();
  if (S.ready) refreshTable();
}

// Repaint every string the scripts write themselves; data-i18n already
// handled the static markup. Runs only on a language switch, never on the
// render path.
function refreshChrome() {
  applyComplexity(S.complexity, false);
  if (S.conn) setConn(S.conn.state, S.conn.label);
  applyTheme(document.documentElement.getAttribute('data-theme') || 'auto');
  applyDensity(document.documentElement.getAttribute('data-density') || 'comfortable');
  applyTmMode(S.tmMode, false);
  var dock = $('dock');
  setDockCollapsed(!!(dock && dock.classList.contains('collapsed')), false);
  renderScanTabs();
  syncPathTitle($('scan-path'));
  refreshXpStatus();
  if (S.scan) updateTelemetry(S.scan);
  updateStatus();
  fillGroupSelect();
  renderInspector();
  updateTreeFooter();
  updateEmptyTips();
  syncWelcomeShortcuts();
  // Short-lived messages describe a past action in the previous language.
  $('toasts').replaceChildren();
  renderBanner();
  refreshFieldErrors();
  syncBrandMeta(S.meta);
  updateExports();
  renderRecent();
  updateTmMeta();
  renderTmCrumb();
  if (!S.ready) setDockIdleStates();
  var geBox = $('grp-editor'), geBtn = $('grp-edit');
  if (geBox && geBtn) geBtn.textContent = geBox.hidden ? xlate('grp-edit', 'Edit groups') : xlate('grp-done', 'Done editing');
  renderTableState();
  renderDiffState();
  renderSchedules();
  renderHistoryLog();
  applyShortcuts(S.shortcuts, false);
  syncHighlight(false);
  buildColList();
  syncDelta();
  syncAdmin();
  drawDelete();
  updateFilterSummary();
  if (S.ready) rebuildTree();
  if ($('tm-legend') && !$('tm-legend').hidden) renderTmLegend(true);
  if (S.dockData.ext) { renderExtensions(); renderGroups(); }
  if (S.dockData.owners) renderOwners();
  if (S.dockData.ages && S.dockTab === 'ages') renderAges();
  if (S.dockData.top) renderTop();
  if (S.fhOpen) renderSearchPop();
  fillHelpMeta(S.meta);
  scheduleTreemap();
}
