// Volundex page - formatting, colours, settings store, messages, clipboard

// ---------------------------------------------------------------- helpers
function $(id) { return document.getElementById(id); }

function el(tag, cls, text) {
  var n = document.createElement(tag);
  if (cls) n.className = cls;
  if (text !== undefined && text !== null) n.textContent = String(text);
  return n;
}

function setTxt(node, value) {
  if (!node) return;
  var v = value === undefined || value === null ? '' : String(value);
  if (node._v !== v) { node._v = v; node.textContent = v; }
}

// Pane footers are flex rows (they may carry a "load more" button), so the
// text lives in its own span: only then does ellipsis work and the title can
// hold the full sentence.
function setFoot(foot, text) {
  if (!foot) return null;
  foot.textContent = '';
  var t = el('span', 'ft-text', text);
  foot.appendChild(t);
  foot.title = text || '';
  return t;
}

function esc(s) {
  return String(s === undefined || s === null ? '' : s)
    .replace(/&/g, '&amp;').replace(/</g, '&lt;').replace(/>/g, '&gt;')
    .replace(/"/g, '&quot;').replace(/'/g, '&#39;');
}

function fmtBytes(n) {
  if (n === undefined || n === null || isNaN(n)) return '—';
  if (n < 0) n = 0;
  if (n < 1024) return Math.round(n) + ' B';
  var units = ['KiB', 'MiB', 'GiB', 'TiB', 'PiB'], i = -1, v = n;
  do { v /= 1024; i++; } while (v >= 1024 && i < units.length - 1);
  var d = v >= 100 ? 0 : v >= 10 ? 1 : 2;
  return v.toFixed(d) + ' ' + units[i];
}

// Locale-aware number and date formatting. The formatters are cached per
// locale and rebuilt when the language switch changes `locale`; a browser
// without Intl falls back to a plain en-US grouping instead of throwing.
var fmtCache = { loc: null, int: null, dec: null, date: null, full: null };
function ensureFmt() {
  if (fmtCache.loc === locale && fmtCache.int) return fmtCache;
  var tag = LOCALES.indexOf(locale) >= 0 ? locale : 'en-US';
  try { fmtCache.int = new Intl.NumberFormat(tag); } catch (e) { fmtCache.int = null; }
  try { fmtCache.dec = new Intl.NumberFormat(tag, { minimumFractionDigits: 2, maximumFractionDigits: 2 }); } catch (e) { fmtCache.dec = null; }
  try { fmtCache.date = new Intl.DateTimeFormat(tag, { dateStyle: 'short', timeStyle: 'short' }); } catch (e) { fmtCache.date = null; }
  try { fmtCache.full = new Intl.DateTimeFormat(tag, { dateStyle: 'full', timeStyle: 'medium' }); } catch (e) { fmtCache.full = null; }
  if (!fmtCache.int) fmtCache.int = { format: function (n) { return String(n).replace(/\B(?=(\d{3})+(?!\d))/g, ','); } };
  if (!fmtCache.dec) fmtCache.dec = { format: function (n) { return Number(n).toFixed(2); } };
  fmtCache.loc = locale;
  return fmtCache;
}
function decimalSep() {
  return (locale === 'nl' || locale === 'de' || locale === 'fr' || locale === 'es') ? ',' : '.';
}

function fmtInt(n) {
  if (n === undefined || n === null || isNaN(n)) return '—';
  return ensureFmt().int.format(Math.round(n));
}

function fmtPct(v) {
  if (v === undefined || v === null || isNaN(v)) return '—';
  if (v > 0 && v < 0.01) return '<0.01%';
  if (v >= 10) return v.toFixed(1) + '%';
  return v.toFixed(2) + '%';
}

function pad2(n) { return n < 10 ? '0' + n : String(n); }

function fmtDate(unix) {
  if (!unix) return '—';
  var d = new Date(unix * 1000);
  if (isNaN(d.getTime())) return '—';
  var f = ensureFmt();
  if (f.date) { try { return f.date.format(d); } catch (e) {} }
  return d.getFullYear() + '-' + pad2(d.getMonth() + 1) + '-' + pad2(d.getDate()) +
    ' ' + pad2(d.getHours()) + ':' + pad2(d.getMinutes());
}

// Richer locale-aware timestamp for cell/row tooltips (replaces the English
// Date#toString() that used to sit in the titles).
function fmtDateFull(unix) {
  if (!unix) return '—';
  var d = new Date(unix * 1000);
  if (isNaN(d.getTime())) return '—';
  var f = ensureFmt();
  if (f.full) { try { return f.full.format(d); } catch (e) {} }
  return fmtDate(unix);
}

function fmtDur(s) {
  if (s === undefined || s === null || isNaN(s)) return '—';
  if (s > 0 && s < 0.005) return '< 0.01 s';
  if (s < 60) return s.toFixed(2) + ' s';
  s = Math.round(s);   // first, or 119.7 becomes "1m 60s"
  if (s < 3600) return Math.floor(s / 60) + 'm ' + pad2(s % 60) + 's';
  return Math.floor(s / 3600) + 'h ' + pad2(Math.floor((s % 3600) / 60)) + 'm';
}

function engineName(v) {
  if (!v) return '—';
  if (v === 'mft') return 'MFT';
  if (v === 'walk') return 'Walk';
  if (v === 'auto') return 'Auto';
  return v;
}

// Accepts both '.' and ',' as the decimal separator and strips grouping
// spaces (incl. NNBSP/thin/NBSP) and thousands separators, so '1,5 G',
// '1.5 G' and '1.234,5 M' all parse. When both separators occur the last
// one is the decimal mark; a single separator is decimal unless the locale
// says otherwise and it looks like a 3-digit grouping.
function parseSize(str) {
  var s = String(str === undefined || str === null ? '' : str).trim().toLowerCase();
  if (!s) return 0;
  s = s.replace(/[\s\u00a0\u202f\u2009\u2007\u2008]/g, '');
  var m = s.match(/^(\d[\d.,]*)([kmgtp]?)i?b?$/);
  if (!m) return 0;
  var mult = { '': 1, k: 1024, m: 1048576, g: 1073741824, t: 1099511627776, p: 1125899906842624 }[m[2] || ''];
  var num = m[1];
  var lastC = num.lastIndexOf(','), lastD = num.lastIndexOf('.');
  var decPos = -1;
  if (lastC >= 0 && lastD >= 0) {
    decPos = Math.max(lastC, lastD);
  } else if (lastC >= 0 || lastD >= 0) {
    var sep = lastC >= 0 ? ',' : '.';
    var pos = lastC >= 0 ? lastC : lastD;
    var count = num.split(sep).length - 1;
    if (count === 1) {
      var before = num.slice(0, pos), after = num.slice(pos + 1);
      if (sep === decimalSep() || after.length !== 3 || before.length > 3) decPos = pos;
    }
  }
  if (decPos >= 0) num = num.slice(0, decPos).replace(/[.,]/g, '') + '.' + num.slice(decPos + 1);
  else num = num.replace(/[.,]/g, '');
  return Math.floor((parseFloat(num) || 0) * (mult || 1));
}

function clamp(v, lo, hi) { return v < lo ? lo : v > hi ? hi : v; }

// ------------------------------------------------------- colour + motion
// The treemap labels are painted on generated tile colours, so "muted text
// meets AA" has to hold for the canvas too, not just the CSS. These helpers
// convert the tokens the stylesheet exposes into relative luminance and let
// the renderer nudge a tile darker (dark theme) or lighter (light theme)
// until its ink clears 4.8:1.
function parseCssColor(str) {
  var s = String(str || '').trim();
  var m = s.match(/^#([0-9a-f]{3}|[0-9a-f]{6})$/i);
  if (m) {
    var h = m[1];
    if (h.length === 3) h = h.charAt(0) + h.charAt(0) + h.charAt(1) + h.charAt(1) + h.charAt(2) + h.charAt(2);
    return { r: parseInt(h.slice(0, 2), 16), g: parseInt(h.slice(2, 4), 16), b: parseInt(h.slice(4, 6), 16), a: 1 };
  }
  m = s.match(/^rgba?\(([^)]+)\)$/i);
  if (m) {
    var p = m[1].split(',').map(function (x) { return parseFloat(x); });
    return { r: p[0], g: p[1], b: p[2], a: p.length > 3 ? p[3] : 1 };
  }
  return { r: 0, g: 0, b: 0, a: 1 };
}

function hslToRgb(h, s, l) {
  h = ((h % 360) + 360) % 360 / 360;
  var q = l < 0.5 ? l * (1 + s) : l + s - l * s;
  var p = 2 * l - q;
  function f(t) {
    t = (t + 1) % 1;
    if (t < 1 / 6) return p + (q - p) * 6 * t;
    if (t < 1 / 2) return q;
    if (t < 2 / 3) return p + (q - p) * (2 / 3 - t) * 6;
    return p;
  }
  return { r: f(h + 1 / 3) * 255, g: f(h) * 255, b: f(h - 1 / 3) * 255 };
}

function srgbChannel(v) {
  v /= 255;
  return v <= 0.04045 ? v / 12.92 : Math.pow((v + 0.055) / 1.055, 2.4);
}

function relLum(c) {
  return 0.2126 * srgbChannel(c.r) + 0.7152 * srgbChannel(c.g) + 0.0722 * srgbChannel(c.b);
}

function contrastOf(a, b) {
  var l1 = relLum(a), l2 = relLum(b);
  return (Math.max(l1, l2) + 0.05) / (Math.min(l1, l2) + 0.05);
}

function reducedMotion() {
  return !!(window.matchMedia && window.matchMedia('(prefers-reduced-motion: reduce)').matches);
}


function debounce(fn, ms) {
  var t = 0;
  return function () {
    var args = arguments;
    clearTimeout(t);
    t = setTimeout(function () { fn.apply(null, args); }, ms);
  };
}

function storeGet(k, def) {
  try { var v = localStorage.getItem(k); return v === null ? def : v; } catch (e) { return def; }
}
function storeSet(k, v) {
  try { localStorage.setItem(k, String(v)); } catch (e) {}
  savePrefsLater();
}

// localStorage belongs to one port and the app gets a new one on every start,
// so the server keeps a copy. An empty slot in the page means it does not
// (a plain `volundex serve`), and then nothing is sent.
var prefsMeta = document.querySelector('meta[name="volundex-ui"]');
var prefsOn = !!(prefsMeta && prefsMeta.content);
var prefsTimer = 0, prefsSent = prefsOn ? prefsMeta.content : '';
function prefsBody() {
  var all = {};
  try {
    Object.keys(localStorage).sort().forEach(function (k) {
      if (k.indexOf('volundex.') === 0) all[k] = localStorage.getItem(k);
    });
  } catch (e) {}
  return JSON.stringify(all);
}
function savePrefsLater() {
  if (!prefsOn) return;
  clearTimeout(prefsTimer);
  prefsTimer = setTimeout(function () { savePrefs(false); }, 400);
}
function savePrefs(leaving) {
  clearTimeout(prefsTimer);
  if (!prefsOn) return;
  var body = prefsBody();
  if (body === prefsSent) return;
  prefsSent = body;
  postQuiet('/ui', body, leaving);
}

// Fire-and-forget POST. A closing window cannot wait for an answer; a beacon
// is handed to the browser and leaves even when the page is already gone.
function postQuiet(path, body, leaving) {
  if (leaving && navigator.sendBeacon) {
    try {
      if (navigator.sendBeacon(API + path, new Blob([body], { type: 'application/json' }))) return;
    } catch (e) {}
  }
  try {
    fetch(API + path, {
      method: 'POST', body: body, keepalive: !!leaving, credentials: 'same-origin',
      headers: { 'Content-Type': 'application/json' }
    }).catch(function () {});
  } catch (e) {}
}

// The app has no console to close: it ends when its last window has gone, so
// every window says when it opens, is suspended and closes.
var windowId = '';
function tellWindow(state, leaving) {
  if (!windowId) return;
  // The session cookie may be gone by the time the last window closes, so the
  // goodbye carries a key that is good for nothing else.
  if (state === 'closed') postQuiet('/window/closed?id=' + windowId + '&key=' + encodeURIComponent(windowKey), '{}', leaving);
  else postQuiet('/window', JSON.stringify({ id: windowId, state: state }), leaving);
}
var windowKey = '';
function startWindowBeat(key) {
  if (windowId) return;
  windowKey = key || '';
  var r = new Uint8Array(12);
  (window.crypto || window.msCrypto).getRandomValues(r);
  windowId = Array.prototype.map.call(r, function (b) { return ('0' + b.toString(16)).slice(-2); }).join('');
  tellWindow('open');
  setInterval(function () { tellWindow('open'); }, 30000);
  window.addEventListener('pagehide', function () { tellWindow('closed', true); });
  window.addEventListener('pageshow', function (e) { if (e.persisted) tellWindow('open'); });
  document.addEventListener('freeze', function () { tellWindow('frozen', true); });
  document.addEventListener('resume', function () { tellWindow('open'); });
  document.addEventListener('visibilitychange', function () { if (!document.hidden) tellWindow('open'); });
}

// Layout drags fire at pointer rate; coalesce the localStorage writes.
var storeQueue = {}, storeTimer = 0;
function storeLater(k, v) {
  storeQueue[k] = String(v);
  clearTimeout(storeTimer);
  storeTimer = setTimeout(flushStore, 250);
}
function flushStore() {
  Object.keys(storeQueue).forEach(function (k) { storeSet(k, storeQueue[k]); });
  storeQueue = {};
  storeTimer = 0;
}

function toast(msg, kind) {
  var box = $('toasts');
  if (!box) return;
  var t = el('div', 'toast' + (kind ? ' ' + kind : ''), msg);
  if (window.matchMedia('(max-width: 665px)').matches) box.replaceChildren(t);
  else box.appendChild(t);
  setTimeout(function () {
    if (!t.isConnected) return;
    t.classList.add('leaving');
    setTimeout(function () { if (t.parentNode) t.parentNode.removeChild(t); }, 200);
  }, 3600);
}

// A question in the app's own style. The pop-up of the browser would carry the
// address of the local service as its title. Escape and a click beside the box
// mean no, and no is what has the focus.
function askConfirm(msg, yes, no, run) {
  var d = el('dialog', 'ask'), text = el('p', 'ask-text', msg), bar = el('div', 'ask-bar');
  text.id = 'ask-text';
  d.setAttribute('role', 'alertdialog');
  d.setAttribute('aria-labelledby', 'ask-text');
  var n = el('button', 'btn', no), y = el('button', 'btn primary', yes);
  n.type = y.type = 'button';
  n.addEventListener('click', function () { d.close(); });
  y.addEventListener('click', function () { d.close(); run(); });
  d.addEventListener('click', function (ev) { if (ev.target === d) d.close(); });
  d.addEventListener('close', function () { d.remove(); });
  bar.appendChild(n);
  bar.appendChild(y);
  d.appendChild(text);
  d.appendChild(bar);
  document.body.appendChild(d);
  d.showModal();
  n.focus();
}

// Persistent inline validation message for a field (never only a 3.6 s
// toast): sets aria-invalid + aria-describedby on the input and renders a
// role=alert element with the message. Call with msg '' to clear both.
function setFieldError(input, errId, msg, anchor, tag) {
  if (!input) return null;
  var box = $(errId);
  if (!box) {
    box = el('span', 'field-err');
    box.id = errId;
    box.setAttribute('role', 'alert');
    layout(box).color = 'var(--err, #c0392b)';
    layout(box).fontSize = '11px';
    layout(box).marginLeft = 'var(--space-2)';
    box.hidden = true;
    var host = anchor && anchor.parentNode ? anchor.parentNode
      : (input.parentNode && input.parentNode.parentNode ? input.parentNode.parentNode : input.parentNode);
    if (host && anchor && anchor.nextSibling) host.insertBefore(box, anchor.nextSibling);
    else if (host) host.appendChild(box);
  }
  if (msg) {
    // A render function keeps a locale-dependent message re-translatable
    // when the language switch runs refreshFieldErrors.
    var render = typeof msg === 'function' ? msg : function () { return msg; };
    var shown = render();
    box._render = render;
    box.textContent = shown === undefined || shown === null ? '' : shown;
    box.hidden = false;
    input.setAttribute('aria-invalid', 'true');
    input.setAttribute('aria-describedby', errId);
    if (tag) input.classList.add('bad');
  } else {
    box._render = null;
    box.textContent = '';
    box.hidden = true;
    input.removeAttribute('aria-invalid');
    input.removeAttribute('aria-describedby');
    if (tag) input.classList.remove('bad');
  }
  return box;
}

// Re-run every visible inline validation message through its stored render
// function after a language switch.
function refreshFieldErrors() {
  var boxes = document.querySelectorAll('.field-err');
  for (var i = 0; i < boxes.length; i++) {
    var b = boxes[i];
    if (!b._render || b.hidden) continue;
    var v = b._render();
    b.textContent = v === undefined || v === null ? '' : String(v);
  }
}

function copyText(text, okMsg, badMsg) {
  if (!text) return;
  function done() { toast(okMsg || xlate('toast-copied', 'Copied to clipboard'), 'ok'); }
  function fallback() {
    var ta = document.createElement('textarea');
    ta.value = text;
    ta.setAttribute('readonly', 'readonly');
    layout(ta).position = 'fixed';
    layout(ta).left = '-9999px';
    document.body.appendChild(ta);
    ta.select();
    var ok = false;
    try { ok = document.execCommand('copy'); } catch (e) { ok = false; }
    document.body.removeChild(ta);
    if (ok) done(); else toast(badMsg || xlate('toast-copy-manual', 'Could not copy — select the path manually'), 'bad');
  }
  if (navigator.clipboard && navigator.clipboard.writeText) {
    navigator.clipboard.writeText(text).then(done, fallback);
  } else {
    fallback();
  }
}

// ------------------------------------------------------------- clipboard
// The contents table copies as TSV: one column per field,
// raw byte counts (not "11.8 GiB") so a spreadsheet can sum
// them, and a local "YYYY-MM-DD HH:MM" timestamp. Ctrl+C copies the
// selection; the Copy button copies every row the view is showing.
var TSV_HEADER = ['Path', 'Size', 'Allocated', 'Files', 'Folders', 'Modified'];

function tsvCell(v) {
  if (v === undefined || v === null) return '';
  var s = String(v);
  // Tabs and newlines would shift a column; a quote keeps the cell intact
  // for the spreadsheet that reads it back.
  if (/[\t\r\n"]/.test(s)) s = '"' + s.replace(/"/g, '""') + '"';
  return s;
}

function tsvForRows(items) {
  var lines = [TSV_HEADER.join('\t')];
  for (var i = 0; i < items.length; i++) {
    var it = items[i];
    if (!it) continue;
    var alloc = (it.alloc === undefined || it.alloc === null) ? '' : it.alloc;
    lines.push([
      tsvCell(rowPathOf(it)),
      tsvCell(it.size),
      tsvCell(alloc),
      tsvCell(it.is_dir ? it.files : ''),
      tsvCell(it.is_dir ? it.dirs : ''),
      tsvCell(fmtDate(it.mtime))
    ].join('\t'));
  }
  return lines.join('\r\n');
}

function copyRows(items, what) {
  var rows = (items || []).filter(Boolean);
  if (!rows.length) { toast(xlate('toast-nothing-copy', 'Nothing to copy — the view has no rows'), 'bad'); return 0; }
  var whatTxt = what === 'the selection' ? xlate('what-selection', 'the selection')
    : what === 'this view' ? xlate('what-view', 'this view') : (what || '');
  var countTxt = fmtInt(rows.length) + (rows.length === 1 ? ' ' + xlate('row-one', 'row') : ' ' + xlate('row-many', 'rows'));
  copyText(tsvForRows(rows),
    whatTxt ? xlatef('toast-copied-rows-from', [countTxt, whatTxt], '{0} copied as TSV from {1}')
            : xlatef('toast-copied-rows', [countTxt], '{0} copied as TSV'),
    xlate('toast-copy-unavailable', 'Could not copy — the clipboard is unavailable'));
  return rows.length;
}

function copySelection() {
  var row = S.rowSel;
  if (!row) return 0;
  var n = copyRows([row], 'the selection');
  if (n) flashCopyBtn();
  return n;
}

function copyView() {
  var n = copyRows(S.view.items, 'this view');
  if (n) flashCopyBtn();
  return n;
}

var copyFlash = 0;
function flashCopyBtn() {
  var b = $('ct-copy');
  if (!b) return;
  b.classList.add('flash');
  b.textContent = xlate('copied-btn', 'Copied');
  clearTimeout(copyFlash);
  copyFlash = setTimeout(function () {
    b.classList.remove('flash');
    b.textContent = xlate('copy-btn', 'Copy');
  }, 1400);
}

function joinPath(base, name) {
  if (!base) return name || '';
  if (!name) return base;
  var last = base.charAt(base.length - 1);
  return last === '\\' || last === '/' ? base + name : base + '\\' + name;
}

function closeTo(root, p) {
  if (!p || !root) return p;
  if (p === root) return '';
  if (p.indexOf(root) === 0) {
    var rest = p.slice(root.length);
    if (rest.charAt(0) === '\\' || rest.charAt(0) === '/') rest = rest.slice(1);
    return rest;
  }
  return p;
}
