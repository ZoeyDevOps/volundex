// Volundex page - the start

// -------------------------------------------------------------------- boot
function boot() {
  locale = detectLocale();
  applyI18n();
  xpStatusDefault();
  S.shortcuts = storeGet(SHORTCUTS_KEY, '1') !== '0';
  applyShortcuts(S.shortcuts, false);
  var theme = storeGet('volundex.theme', 'auto');
  var density = storeGet('volundex.density', 'comfortable');
  applyTheme(theme);
  applyDensity(density);
  applyComplexity(storeGet(COMPLEXITY_KEY, 'normal'), false);

  try { S.colW = JSON.parse(storeGet('volundex.cols', '{}')) || {}; } catch (e) { S.colW = {}; }
  loadViewPrefs();
  loadHighlightPrefs();
  loadColVis();
  S.delta.on = storeGet(DELTA_KEY, '') === '1';
  loadSearchStore();
  applyTmMode(storeGet(TM_MODE_KEY, 'rings'), false);
  // Last scan path: pre-fill the field so reload-and-rescan is one Enter
  // away. It wins over the markup default (C:\) but never over user typing.
  var lastPath = storeGet('volundex.lastPath', '');
  var pathInput = $('scan-path');
  if (lastPath && pathInput && pathInput.value.trim() === 'C:\\') pathInput.value = lastPath;
  syncPathTitle(pathInput);

  layout(document.documentElement).setProperty('--insp-h', readPx('volundex.insp', 216) + 'px');
  layout(document.documentElement).setProperty('--dock-h', readPx('volundex.dock', 150) + 'px');
  layout($('split')).setProperty('--w-left', readPx('volundex.left', 302) + 'px');
  layout($('split')).setProperty('--w-right', readPx('volundex.right', defaultRightWidth()) + 'px');

  treeList = new VirtualList({
    scroll: $('tree-scroll'),
    canvas: $('tree-canvas'),
    host: $('tree-rows'),
    rowH: treeRowHeight(),
    create: makeTreeRow,
    fill: fillTreeRow
  });

  tableList = new VirtualList({
    scroll: $('ct-scroll'),
    canvas: $('ct-canvas'),
    host: $('ct-rows'),
    rowH: tableRowHeight(),
    create: makeTableRow,
    fill: fillTableRow
  });

  buildTableHead();
  buildColList();
  syncHighlight(false);
  syncDelta();
  updateEmptyTips();
  wireEvents();
  syncViewControls();
  renderScanTabs();
  dockPref = storeGet('volundex.dockCollapsed', '');
  // Side-pane choice is persisted too; empty means "follow the viewport".
  var plp = storeGet('volundex.paneLeft', '');
  var prp = storeGet('volundex.paneRight', '');
  paneLeftPref = plp === '1' ? true : (plp === '0' ? false : null);
  paneRightPref = prp === '1' ? true : (prp === '0' ? false : null);
  applyPaneDefaults();
  applyDockDefault();
  scheduleTreemap();
  showWelcome(true);
  setConn('busy', 'connecting');
  // A spent sign-in key has no business staying in the address bar.
  if (/[?&](key|token)=/.test(location.search)) history.replaceState(null, '', location.pathname);
  loadMeta();
  loadDrives();
  loadRecent();
  loadSnapshots().then(renderDiffState);
  updateExports();

  // Fallback for environments without ResizeObserver
  window.addEventListener('resize', function () {
    // Until somebody drags the divider, the map follows the window.
    if (!storeGet('volundex.right', '')) layout($('split')).setProperty('--w-right', defaultRightWidth() + 'px');
    applyPaneDefaults();
    applyDockDefault();
    applyCols();
    syncPathTitle($('scan-path'));
    scheduleTreemap();
    if (window.innerWidth >= 1100) {
      setLeft(getLeft(), true);
      setRight(getRight(), true);
    }
  });
}

if (document.readyState === 'loading') document.addEventListener('DOMContentLoaded', boot);
else boot();
