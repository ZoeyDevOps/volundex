// Volundex page - talking to the server

// ------------------------------------------------------------------- http
// Every failure carries a one-line fix hint, so a bare "HTTP 401" never
// reaches the screen without its remedy next to it.
function httpHint(status) {
  switch (status) {
    case 400: return xlate('http-400', 'check the value you entered (path, size or query) and try again');
    case 401: return xlate('http-401', 'not signed in — enter the access token or start Volundex again');
    case 403: return xlate('http-403', 'the page origin was refused — open the UI through the http://127.0.0.1 link from `volundex serve`, not localhost or a different port');
    case 404: return xlate('http-404', 'that scan or view is gone — start a new scan or pick another one from the Scans list');
    case 409: return xlate('http-409', 'the service refused that because of a conflict — stop the running scan first');
    case 500: return xlate('http-500', 'the service hit an internal error — check the terminal running `volundex serve`');
    case 503: return xlate('http-503', 'the service is busy — wait a moment and retry');
    default: return '';
  }
}
// Compose a failure sentence from the live locale. apiFetch records the raw
// server detail and the status so the fix hint (and, for network failures,
// the timeout/unreachable sentence) can be re-translated after a language
// switch instead of staying in the locale that saw the error.
function scanFailureText(scan) {
  if (scan.state === 'cancelled') return xlate('scan-cancelled', 'Scan cancelled.');
  return scan.error ? friendlyError({ detail: scan.error, status: 400 })
    : xlate('scan-failed', 'Scan failed.');
}

function friendlyError(e) {
  if (!e) return xlate('err-unknown', 'Unknown error');
  if (e.detail !== undefined && e.detail !== null && e.status) {
    if (/^target does not exist(?:$|:)/i.test(e.detail))
      return xlate('err-missing-target', 'Folder or file not found. Check the path and try again.');
    // Run 26: a protected scan root fails with the walker's own sentence
    // ("cannot read scan root: access denied (Windows error 5): <path>");
    // the raw diagnostic stays in the server log, the page says it in the
    // reader's language.
    if (/^cannot read scan root:\s*access denied/i.test(e.detail))
      return xlate('err-access-denied', 'Access denied reading this folder. Run Volundex as administrator or choose a folder you can read.');
    var hint = httpHint(e.status);
    return e.detail + (hint ? ' — ' + hint : '');
  }
  if (e.status === 0 && e.net === 'timeout') {
    return xlate('err-timeout', 'request timed out — is `volundex serve` still running?');
  }
  if (e.status === 0 && e.net === 'unreachable') {
    return xlate('err-unreachable', 'cannot reach the local service — start it with `volundex serve`');
  }
  // apiFetch already folds the fix hint into the message.
  return e.message || xlate('err-request-failed', 'Request failed');
}

function apiFetch(path, opts) {
  opts = opts || {};
  var ctrl = null, timer = 0;
  var init = { method: opts.method || 'GET', cache: 'no-store', credentials: 'same-origin' };
  if (opts.body !== undefined) {
    init.headers = { 'Content-Type': 'application/json' };
    init.body = JSON.stringify(opts.body);
  }
  if (opts.headers) init.headers = Object.assign(init.headers || {}, opts.headers);
  if (window.AbortController && opts.timeout !== 0) {
    ctrl = new AbortController();
    init.signal = ctrl.signal;
    timer = setTimeout(function () { try { ctrl.abort(); } catch (e) {} }, opts.timeout || 20000);
  }
  return fetch(path, init).then(function (res) {
    if (timer) clearTimeout(timer);
    return res.text().then(function (txt) {
      var data = null;
      if (txt) { try { data = JSON.parse(txt); } catch (e) { data = null; } }
      if (!res.ok) {
        var hint = httpHint(res.status);
        var msg = (data && data.error) ? data.error : ('HTTP ' + res.status);
        var err = new Error(hint ? msg + ' — ' + hint : msg);
        err.detail = msg;
        err.code = data && data.code;
        err.data = data;
        err.status = res.status;
        err.hint = hint;
        // The very first failure is usually the token: make that banner
        // unmistakable instead of a generic offline note.
        if (res.status === 401 && !S.token401Shown) {
          S.token401Shown = true;
          err.token = true;
        }
        throw err;
      }
      return data;
    });
  }, function (err) {
    if (timer) clearTimeout(timer);
    setConn('bad', 'offline');
    var timedOut = !!(err && err.name === 'AbortError');
    var e2 = new Error(timedOut
      ? xlate('err-timeout', 'request timed out — is `volundex serve` still running?')
      : xlate('err-unreachable', 'cannot reach the local service — start it with `volundex serve`'));
    e2.status = 0;
    e2.net = timedOut ? 'timeout' : 'unreachable';
    throw e2;
  });
}

function apiGet(path, opts) { return apiFetch(API + path, opts); }
function apiSend(method, path, body) {
  return apiFetch(API + path, { method: method, body: body === undefined ? {} : body });
}
