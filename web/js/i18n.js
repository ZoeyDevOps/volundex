// Volundex page - choosing a language and filling in the texts

// ---------------------------------------------------------------- i18n
// One locale per page. The saved choice wins; otherwise the browser language
// (nl/de/fr/es) picks the starting locale and everything else is English.
var LOCALE_KEY = 'volundex.' + 'lang';
var LOCALES = ['en', 'nl', 'de', 'fr', 'es'];
var locale = 'en';

function detectLocale() {
  var saved = storeGet(LOCALE_KEY, '');
  if (LOCALES.indexOf(saved) >= 0) return saved;
  var nav = '';
  try { nav = String((navigator.languages && navigator.languages[0]) || navigator.language || 'en'); } catch (e) { nav = 'en'; }
  var base = nav.toLowerCase().split(/[-_]/)[0];
  return LOCALES.indexOf(base) >= 0 ? base : 'en';
}

// Look up a chrome string in the active locale. Missing locale values fall
// back to the English source, then to the caller's text, so a partial table
// can never blank a control.
function xlate(key, fallback) {
  var row = I18N[key];
  if (!row) return fallback === undefined ? key : fallback;
  var v = row[locale];
  if (v === undefined || v === null || v === '') v = row.en;
  if (v === undefined || v === null) return fallback === undefined ? key : fallback;
  return v;
}
function xlatef(key, vals, fallback) {
  var s = xlate(key, fallback);
  if (!vals) return s;
  // {0} is the value, {0|file|files} the word that goes with it. French
  // counts none as one.
  return String(s).replace(/\{(\d+)(?:\|([^|}]*)\|([^}]*))?\}/g, function (m, i, one, many) {
    var v = vals[+i];
    if (many !== undefined) {
      var n = String(v === undefined || v === null ? '' : v).replace(/\D/g, '');
      return n === '1' || (n === '0' && locale === 'fr') ? one : many;
    }
    return v === undefined || v === null ? m : String(v);
  });
}

// Dynamic title attributes route through the string table as well; the
// functions that own them re-run on a language switch (refreshChrome), so
// these titles never fall back to English behind the user's back. Static
// markup uses data-i18n-title instead.
function xlateTitle(node, key, fallback) {
  if (node) node.title = xlate(key, fallback);
}
function xlateTitlef(node, key, vals, fallback) {
  if (node) node.title = xlatef(key, vals, fallback);
}

// Translate the static markup once and on every language switch: data-i18n
// sets text, data-i18n-aria sets aria-label, data-i18n-title sets title and
// data-i18n-ph sets placeholder. Scripts that write their own text use
// xlate()/xlatef() at the write site.
function applyI18n() {
  document.documentElement.setAttribute('lang', locale);
  var i, nodes = document.querySelectorAll('[data-i18n]');
  for (i = 0; i < nodes.length; i++) nodes[i].textContent = xlate(nodes[i].getAttribute('data-i18n'), nodes[i].textContent);
  nodes = document.querySelectorAll('[data-i18n-aria]');
  for (i = 0; i < nodes.length; i++) nodes[i].setAttribute('aria-label', xlate(nodes[i].getAttribute('data-i18n-aria'), nodes[i].getAttribute('aria-label') || ''));
  nodes = document.querySelectorAll('[data-i18n-title]');
  for (i = 0; i < nodes.length; i++) nodes[i].setAttribute('title', xlate(nodes[i].getAttribute('data-i18n-title'), nodes[i].getAttribute('title') || ''));
  nodes = document.querySelectorAll('[data-i18n-ph]');
  for (i = 0; i < nodes.length; i++) nodes[i].setAttribute('placeholder', xlate(nodes[i].getAttribute('data-i18n-ph'), nodes[i].getAttribute('placeholder') || ''));
  var sel = $('lang-select');
  if (sel && sel.value !== locale) sel.value = locale;
  renderCore();
  renderDrives();
}
