// Volundex page - recent scans, start page, help

// ------------------------------------------------------------------ recent
function loadRecent() {
  return apiFetch(API + '/scans', { timeout: 10000 }).then(function (r) {
    S.recent = (r.scans || []).slice().sort(function (a, b) {
      return (b.started_unix || 0) - (a.started_unix || 0);
    });
    restoreTabs();
    // Keep open tabs' state/path in step with the service without opening
    // new tabs: only the ones the user already has open are updated.
    var tabChanged = false;
    S.recent.forEach(function (s) {
      var t = s && findScanTab(s.id);
      if (!t) return;
      var before = t.path + '\u0001' + t.name + '\u0001' + t.state;
      upsertScanTab(s);
      // The list refresh can be the first place a fast scan is seen
      // as done/error/cancelled; only scans with an open tab announce.
      notifyScanTerminal(s);
      if (t.path + '\u0001' + t.name + '\u0001' + t.state !== before) tabChanged = true;
    });
    renderRecent();
    if (tabChanged) renderScanTabs();
    syncWelcomeShortcuts();
  }).catch(function () {});
}

function renderRecent() {
  var list = $('recent-list');
  if (!list) return;
  list.textContent = '';
  if (!S.recent.length) {
    list.appendChild(el('li', 'recent-item', xlate('recent-empty', 'No scans in memory yet.')));
    return;
  }
  S.recent.forEach(function (s) {
    var li = el('li', 'recent-item');
    li.setAttribute('role', 'button');
    li.tabIndex = 0;
    li.title = xlatef('recent-open-title', [s.path], s.path + ' — open this scan');
    if (s.id === S.scanId) li.setAttribute('aria-current', 'true');
    var dot = el('span', 'recent-dot ' + (s.state === 'done' ? 'done' : s.state === 'running' ? 'running' : s.state === 'error' ? 'error' : ''));
    var body = el('div');
    var rp = el('div', 'recent-path', s.path);
    rp.title = s.path;
    body.appendChild(rp);
    body.appendChild(el('div', 'recent-meta', xlatef('recent-meta', [fmtBytes(s.bytes), fmtInt(s.files), engineName(s.engine_used || s.engine_requested)],
      fmtBytes(s.bytes) + ' · ' + fmtInt(s.files) + ' files · ' + engineName(s.engine_used || s.engine_requested))));
    li.appendChild(dot);
    li.appendChild(body);
    var stateTxt = scanListStateText(s.state);
    li.appendChild(el('span', 'recent-meta', (stateTxt || s.state || '') + (s.elapsed_s ? ' · ' + fmtDur(s.elapsed_s) : '')));
    li.addEventListener('click', function () { showRecent(false); openScan(s.id, s); });
    li.addEventListener('keydown', function (ev) {
      if (ev.key === 'Enter' || ev.key === ' ') { ev.preventDefault(); showRecent(false); openScan(s.id, s); }
    });
    list.appendChild(li);
  });
}

function showRecent(on) {
  var pop = $('recent-pop'), btn = $('recent-btn');
  if (!pop) return;
  pop.hidden = !on;
  if (btn) btn.setAttribute('aria-expanded', on ? 'true' : 'false');
  if (on) loadRecent().then(function () { var f = pop.querySelector('.recent-item'); if (f) f.focus(); });
}

// ---------------------------------------------------------------- welcome
function showWelcome(on) {
  var w = $('empty');
  if (!w) return;
  w.hidden = !on;
  // Before there is a scan the other panes have nothing to say.
  document.querySelector('.app').classList.toggle('is-start', !!on && !S.scanId);
  if (on && !S.scanId) {
    $('empty-title').textContent = xlate('welcome-title', 'See what fills your disk.');
    $('empty-body').textContent = xlate('welcome-body', 'Choose a drive, or type a folder above. Scanning only reads. Volundex sends nothing, and deletes nothing unless you turn on admin mode and confirm it.');
  }
}

function updateEmptyTips() {
  var ul = $('empty-tips');
  if (!ul) return;
  ul.textContent = '';
  (S.signIn ? [
    xlate('tip-token-copy', 'The terminal where you started `volundex serve` shows the access token.'),
    xlate('tip-token-fresh', 'Every start makes a new token, unless you chose your own.')
  ] : [
    xlate('tip-mft', 'Run Volundex as administrator to read a whole drive in seconds, protected folders included.')
  ]).forEach(function (t) { ul.appendChild(el('li', null, t)); });
}

// ------------------------------------------------- welcome shortcuts + reset
// The chips are one click to a running scan. The server does not expose the
// user's home folder, so the Home chip only appears when a finished scan of
// a C:\Users\<name> path makes it known; the Last scan chip uses the path
// persisted from this browser's previous scan. The Reopen button opens the
// most recent scan still held in the service's memory.
function syncWelcomeShortcuts() {
  var last = $('chip-last');
  var lastPath = storeGet('volundex.lastPath', '');
  if (last && lastPath && !S.scanId) {
    last.dataset.path = lastPath;
    last.textContent = lastPath.length > 26 ? '…' + lastPath.slice(-25) : lastPath;
    last.title = xlatef('tip-chip-scan', [lastPath], 'One click — scan {0}');
    last.hidden = false;
  }
  var home = $('chip-home');
  if (home) {
    var found = S.home || '';
    for (var i = 0; !found && i < (S.recent || []).length; i++) {
      var p = String((S.recent[i] || {}).path || '');
      if (/^[A-Za-z]:\\Users\\[^\\]+$/.test(p)) { found = p; break; }
    }
    if (found && !S.scanId) {
      home.dataset.path = found;
      home.textContent = xlate('chip-home', 'Home') + ' — ' + found.split('\\').pop();
      home.title = xlatef('tip-chip-scan', [found], 'One click — scan {0}');
      home.hidden = false;
    }
  }
  var resume = $('empty-resume');
  if (resume) {
    var s0 = (S.recent || []).find(function (s) { return s && s.id; });
    if (s0 && !S.scanId) {
      var labelTxt = xlate('reopen-last', 'Reopen last scan');
      var pathTxt = s0.path || s0.id;
      var resumeState = s0.state && s0.state !== 'done'
        ? ' (' + scanListStateText(s0.state) + ')' : '';
      var rLabel = resume.querySelector('.resume-label');
      var rPath = resume.querySelector('.resume-path');
      var rState = resume.querySelector('.resume-state');
      if (rLabel && rPath && rState) {
        rLabel.textContent = labelTxt;
        rPath.textContent = '';
        // Long paths offer a line break after every separator (the CSS
        // sibling lets .resume-path ellipsize or wrap) so the button never
        // forces the welcome pane wider than its viewport.
        var parts = String(pathTxt).split(/([\\/])/);
        for (var pi = 0; pi < parts.length; pi++) {
          if (!parts[pi]) continue;
          rPath.appendChild(document.createTextNode(parts[pi]));
          if (parts[pi] === '\\' || parts[pi] === '/') rPath.appendChild(document.createElement('wbr'));
        }
        rState.textContent = resumeState;
        resume.title = labelTxt + ' — ' + pathTxt + resumeState;
      } else {
        resume.textContent = labelTxt + ' — ' + pathTxt + resumeState;
      }
      resume.hidden = false;
      resume.dataset.scanId = s0.id;
    } else {
      resume.hidden = true;
    }
  }
}

// Put the user-owned layout back to the defaults the CSS and scripts ship
// with: pane widths, inspector/dock heights, column widths and visibility.
// Preferences about data (theme, complexity, search history, filters) stay.
function resetView() {
  askConfirm(xlate('confirm-reset-view', 'Reset the panes, dock and table columns to their default layout?'),
    xlate('confirm-reset-yes', 'Reset'), xlate('confirm-cancel', 'Cancel'), resetViewNow);
}

function resetViewNow() {
  ['volundex.cols', 'volundex.left', 'volundex.right', 'volundex.insp', 'volundex.dock',
   'volundex.dockCollapsed', 'volundex.paneLeft', 'volundex.paneRight', COL_KEY
  ].forEach(function (k) {
    try { localStorage.removeItem(k); } catch (e) {}
  });
  savePrefsLater();
  S.colW = {};
  S.colVis = {};
  paneLeftPref = null;
  paneRightPref = null;
  dockPref = '';
  applyCols();
  buildTableHead();
  buildColList();
  layout(document.documentElement).setProperty('--insp-h', '216px');
  layout(document.documentElement).setProperty('--dock-h', '150px');
  layout($('split')).setProperty('--w-left', '302px');
  layout($('split')).setProperty('--w-right', defaultRightWidth() + 'px');
  setDockCollapsed(false, false);
  applyPaneDefaults();
  applyDockDefault();
  scheduleTreemap();
  toast(xlate('toast-view-reset', 'View reset — panes, columns and dock back to defaults'), 'ok');
}

// ------------------------------------------------------------ help / about
var helpReturnFocus = null;
function showHelp(on) {
  var back = $('help-modal');
  if (!back) return;
  back.hidden = !on;
  // Everything except the dialog is inert while it is open: mouse, Tab and
  // the screen reader's virtual cursor stay inside the modal.
  var bodyKids = document.body.children;
  for (var bi = 0; bi < bodyKids.length; bi++) {
    var kid = bodyKids[bi];
    if (kid !== back && kid.tagName !== 'SCRIPT' && kid.tagName !== 'NOSCRIPT') kid.inert = !!on;
  }
  var btn = $('help-btn');
  if (on) {
    helpReturnFocus = document.activeElement;
    var close = $('help-close');
    if (close) close.focus();
    fillHelpMeta(S.meta);
  } else if (helpReturnFocus && helpReturnFocus !== document.body && helpReturnFocus.focus) {
    try { helpReturnFocus.focus(); } catch (e) { if (btn) btn.focus(); }
    helpReturnFocus = null;
  } else if (btn) {
    btn.focus();
  }
}
function fillHelpMeta(m) {
  var ver = $('help-ver'), meta = $('help-meta');
  if (!ver || !meta) return;
  if (!m) { meta.textContent = xlate('help-reading', ' — reading the local service…'); return; }
  ver.textContent = 'Volundex v' + (m.version || '?');
  var scansN = fmtInt(m.scans || 0);
  meta.textContent = xlatef('help-meta', [m.host || xlate('this-machine', 'this machine'), m.os || 'windows',
    xlatef((m.scans || 0) === 1 ? 'help-scans-one' : 'help-scans-many', [scansN],
      scansN + ((m.scans || 0) === 1 ? ' scan' : ' scans'))],
    ' — on ' + (m.host || 'this machine') + ' (' + (m.os || 'windows') + '), ' +
    scansN + ((m.scans || 0) === 1 ? ' scan' : ' scans') + ' in memory');
}
