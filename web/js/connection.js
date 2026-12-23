// Volundex page - connection state, sign-in, banner

// ------------------------------------------------------------- connection
var CONN_LABEL_KEY = {
  connected: 'conn-connected', offline: 'conn-offline', connecting: 'conn-connecting',
  loading: 'conn-loading', error: 'conn-error', gone: 'conn-gone'
};
function setConn(state, label) {
  var node = $('status-conn');
  if (!node) return;
  S.conn = { state: state, label: label || '' };
  node.setAttribute('data-state', state);
  var t = $('conn-text');
  var word = label || (state === 'ok' ? 'connected' : state === 'bad' ? 'offline' : 'connecting');
  if (t) t.textContent = xlate(CONN_LABEL_KEY[word] || word, word);
}

// The banner keeps its semantic source (string or a render function that
// composes the message from the active locale) so a language switch
// re-renders the visible text instead of leaving the old locale behind.
// hideBanner drops the stored source along with the banner.
var bannerSpec = null;
function renderBanner() {
  var b = $('banner');
  if (!b || !bannerSpec) return;
  var node = $('banner-msg');
  if (node) {
    var v = typeof bannerSpec.render === 'function' ? bannerSpec.render() : bannerSpec.render;
    node.textContent = v === undefined || v === null ? '' : String(v);
  }
  var rb = $('banner-retry');
  if (rb) rb.hidden = !bannerSpec.retry;
  b.hidden = false;
}
function showBanner(msg, retry) {
  var b = $('banner');
  if (!b) return;
  bannerSpec = { render: msg, retry: !!retry };
  renderBanner();
}
function hideBanner() {
  var b = $('banner');
  if (b) b.hidden = true;
  bannerSpec = null;
}

// The welcome token note only applies when the service actually requires a
// token. The element is hidden by default and the token handshake
// happens before this page loads, so in practice only the probe below keeps
// it hidden. web/ux-token-note pins these helpers and the hidden markup, so
// the code path stays intact rather than being deleted. /meta may report that explicitly; when it does not, a credentialed-
// free probe of /meta (succeeds only under --no-token) settles it.
function metaSaysNoToken(m) {
  if (!m || typeof m !== 'object') return false;
  if (m.no_token === true || m.noToken === true) return true;
  if (m.token_required === false || m.tokenRequired === false || m.token_required === 0) return true;
  if (m.token === false || m.token === '' || m.token_enforced === false || m.tokenEnforced === false) return true;
  if (m.auth === false || m.auth_required === false) return true;
  return false;
}
function hideTokenNote() {
  var note = $('empty-token');
  if (!note) return;
  note.hidden = true;
  note.setAttribute('hidden', '');
}
function syncTokenNote(m) {
  var note = $('empty-token');
  if (!note) return;
  if (metaSaysNoToken(m)) { hideTokenNote(); return; }
  if (m && (m.token_required !== undefined || m.tokenRequired !== undefined ||
            m.token !== undefined || m.no_token !== undefined || m.noToken !== undefined ||
            m.auth !== undefined || m.auth_required !== undefined)) return;
  try {
    fetch(API + '/meta', { credentials: 'omit', cache: 'no-store' }).then(function (res) {
      if (res && res.ok) hideTokenNote();
    }, function () {});
  } catch (e) {}
}

// The brand line and window title carry the server-reported host; both are
// script-written, so re-apply them after applyI18n resets the static markup
// (brand-ver also has a data-i18n fallback tagline).
function syncBrandMeta(m) {
  if (!m) return;
  var ver = $('brand-ver');
  if (ver) ver.textContent = 'Volundex ' + (m.version || '') + ' · ' + (m.host || xlate('local-host', 'local'));
}

// A sign-in link works once. After that the token itself opens the door: it
// goes in a header, never in an address, and comes back as a cookie that no
// script can read.
function showSignIn() {
  S.signIn = true;
  updateEmptyTips();
  document.querySelectorAll('.welcome-paths, #drives, #empty-body').forEach(function (n) { n.hidden = true; });
  $('signin').hidden = false;
  $('signin-token').focus();
}
function signIn(ev) {
  ev.preventDefault();
  var token = $('signin-token').value.trim();
  var say = function (text) { $('signin-wrong').textContent = text; };
  var wrong = function () {
    say(xlate('signin-wrong', 'That token is not right. Check it and try again.'));
    $('signin-token').select();
  };
  say('');
  if (!/^[\x21-\x7e]+$/.test(token)) { wrong(); return; }
  fetch(API + '/session', {
    method: 'POST', cache: 'no-store', credentials: 'same-origin', body: '{}',
    headers: { 'Authorization': 'Bearer ' + token, 'Content-Type': 'application/json' }
  }).then(function (res) {
    if (res.ok) location.replace(location.pathname);
    else if (res.status === 401) wrong();
    else say('HTTP ' + res.status);
  }, function () {
    say(xlate('err-unreachable', 'cannot reach the local service — start it with `volundex serve`'));
  });
}

function loadMeta() {
  apiGet('/meta').then(function (m) {
    S.meta = m;
    setConn('ok', 'connected');
    setAdminInfo(m.admin);
    syncBrandMeta(m);
    fillHelpMeta(m);
    syncWelcomeShortcuts();
    syncTokenNote(m);
    if (m.app) startWindowBeat(m.close_key);
    // "Analyse with Volundex" in Explorer: scan the folder that was clicked.
    // Only once - after a reload the scan is there already.
    if (m.start_path && !m.scans && !S.startedFromPath) {
      S.startedFromPath = true;
      $('scan-path').value = m.start_path;
      startScan();
    }
  }).catch(function (e) {
    setConn('bad', 'offline');
    var tips = $('empty-tips');
    if (tips) tips.textContent = '';
    if (e.status === 401) {
      // Not signed in: say so plainly, with the remedy.
      showBanner(function () {
        return xlate('banner-token-401',
          'You are not signed in. A sign-in link works once and only for ten minutes. ' +
          'Enter the access token below, or start Volundex again.');
      }, true);
      showSignIn();
      return;
    } else {
      showBanner(function () {
        return xlatef('banner-unreachable', [friendlyError(e)], 'Cannot reach the Volundex service: {0}');
      }, true);
      if (tips) {
        tips.appendChild(el('li', null, xlate('tip-start-serve', 'Start the service with `volundex serve` from a terminal.')));
        tips.appendChild(el('li', null, xlate('tip-loopback-only', 'The UI talks only to 127.0.0.1 on the origin that served it.')));
      }
    }
    var retry = $('empty-retry');
    if (retry) retry.hidden = false;
  });
}
