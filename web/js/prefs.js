// Volundex page - saved choices and search history

// ------------------------------------------------------------ saved prefs
// Every new control persists here: the group table, the three view filters
// (with the literal text typed for the threshold, so a reload does not
// round it through fmtBytes), the price and currency, and the age cut
// points. All of it is per-browser, which is the same contract the column
// widths and pane sizes already have.
function loadViewPrefs() {
  loadGroupTable();
  var f = storeGet('volundex.filters.v2', '');
  if (f) {
    try {
      var v = JSON.parse(f);
      if (v) {
        S.filters.group = typeof v.group === 'string' ? v.group : '';
        S.filters.hideEmpty = !!v.hideEmpty;
        S.filters.minSize = Math.max(0, parseInt(v.minSize, 10) || 0);
        S.filters.minText = typeof v.minText === 'string' ? v.minText : '';
        if (S.filters.minSize > 0 && !S.filters.minText) S.filters.minText = fmtBytes(S.filters.minSize);
      }
    } catch (e) {}
  }
  if (S.filters.group && !groupByKey(S.filters.group)) S.filters.group = '';
  var p = parseFloat(storeGet('volundex.price', '0'));
  S.price = isFinite(p) && p > 0 ? p : 0;
  var cur = storeGet('volundex.currency', '$');
  S.currency = cur ? String(cur).slice(0, 3) : '$';
  S.wantOwner = storeGet('volundex.wantOwner', '') === '1';
  var b = storeGet('volundex.ageBounds', '');
  if (b) {
    var parts = String(b).split(',');
    var arr = [];
    var ok = parts.length === 4;
    for (var i = 0; ok && i < 4; i++) {
      var n = parseInt(parts[i], 10);
      if (!(n > 0) || n > 365000 || (i > 0 && n <= arr[i - 1])) ok = false;
      else arr.push(n);
    }
    if (ok) S.ageBounds = arr;
  }
}

function syncViewControls() {
  fillGroupSelect();
  var cb = $('flt-hideempty');
  if (cb) cb.checked = !!S.filters.hideEmpty;
  var ms = $('flt-minsize');
  if (ms) ms.value = S.filters.minText || '';
  var pr = $('cost-rate');
  if (pr) pr.value = S.price > 0 ? String(S.price) : '';
  var cu = $('cost-cur');
  if (cu) cu.value = S.currency;
  syncAgeInputs();
}

function applyGroupFilter(key) {
  key = key || '';
  if (S.filters.group === key) return;
  S.filters.group = key;
  persistFilters();
  refreshTable();
  renderGroups();
}

function setPriceFrom(text) {
  var v = parseFloat(String(text || '').replace(/[^0-9.]/g, ''));
  if (!isFinite(v) || v < 0) v = 0;
  var had = S.price;
  S.price = v > 1e9 ? 0 : v;
  storeSet('volundex.price', String(S.price));
  if ((had > 0) !== (S.price > 0)) {
    // The column appears or disappears with the price, so the head, the
    // column tracks and the pooled rows all have to be rebuilt.
    buildTableHead();
  }
  refreshTable();
  updateStatus();
}

// ====================================================== search history
// The find box remembers the last 20 queries with timestamps, and any query
// can be pinned; pins ride above the history and both survive a reload.
// Everything lives in localStorage under its own versioned key, parsed
// defensively because it is untrusted input.
function parseSearchStore(key, cap) {
  var raw = storeGet(key, '');
  if (!raw) return [];
  var v;
  try { v = JSON.parse(raw); } catch (e) { return []; }
  if (!Array.isArray(v)) return [];
  var out = [];
  for (var i = 0; i < v.length && out.length < cap; i++) {
    var e = v[i];
    if (!e || typeof e.q !== 'string') continue;
    var q = e.q.trim();
    if (!q || q.length > 200) continue;
    out.push({ q: q, ts: Number(e.ts) || 0 });
  }
  return out;
}

function loadSearchStore() {
  S.searchHist = parseSearchStore(SEARCH_HIST_KEY, SEARCH_HIST_MAX);
  S.searchPins = parseSearchStore(SEARCH_PIN_KEY, 24);
}

function saveSearchStore() {
  storeSet(SEARCH_HIST_KEY, JSON.stringify(S.searchHist));
  storeSet(SEARCH_PIN_KEY, JSON.stringify(S.searchPins));
}

// Called when a query actually ran and returned: re-running a query moves it
// to the front with a fresh timestamp, so the list stays a history.
function rememberSearch(q) {
  q = String(q || '').trim();
  if (!q) return;
  var ts = Date.now();
  S.searchHist = S.searchHist.filter(function (h) { return h.q !== q; });
  S.searchHist.unshift({ q: q, ts: ts });
  S.searchHist = S.searchHist.slice(0, SEARCH_HIST_MAX);
  saveSearchStore();
}

function isPinnedSearch(q) {
  for (var i = 0; i < S.searchPins.length; i++) if (S.searchPins[i].q === q) return true;
  return false;
}

function togglePinSearch(q) {
  q = String(q || '').trim();
  if (!q) return;
  if (isPinnedSearch(q)) {
    S.searchPins = S.searchPins.filter(function (p) { return p.q !== q; });
  } else {
    S.searchPins = S.searchPins.filter(function (p) { return p.q !== q; });
    S.searchPins.unshift({ q: q, ts: Date.now() });
    S.searchPins = S.searchPins.slice(0, 24);
    if (S.searchHist.length > SEARCH_HIST_MAX) S.searchHist = S.searchHist.slice(0, SEARCH_HIST_MAX);
  }
  saveSearchStore();
  if (S.fhOpen) renderSearchPop();
}

function clearSearchHistory() {
  S.searchHist = [];
  saveSearchStore();
  toast(xlate('toast-history-cleared', 'Search history cleared — pinned searches stay'));
  if (S.fhOpen) renderSearchPop();
}

function relTime(ts) {
  if (!ts) return '';
  var d = Date.now() - ts;
  if (d < 45 * 1000) return xlate('rel-just-now', 'just now');
  if (d < 60 * 60 * 1000) return xlatef('rel-m', [Math.round(d / 60000)], '{0} m ago');
  if (d < 24 * 60 * 60 * 1000) return xlatef('rel-h', [Math.round(d / 3600000)], '{0} h ago');
  if (d < 7 * 24 * 60 * 60 * 1000) return xlatef('rel-d', [Math.round(d / 86400000)], '{0} d ago');
  var dt = new Date(ts);
  return dt.getFullYear() + '-' + pad2(dt.getMonth() + 1) + '-' + pad2(dt.getDate());
}

function renderSearchPop() {
  var pop = $('find-hist');
  if (!pop) return;
  pop.textContent = '';
  var hd = el('div', 'fh-hd');
  hd.appendChild(el('span', 'fh-title', xlate('fh-title', 'Search history')));
  var clear = el('button', 'ibtn fh-clear', xlate('fh-clear', 'Clear history'));
  clear.type = 'button';
  clear.disabled = S.searchHist.length === 0;
  clear.title = xlate('tip-search-clear', 'Remove every remembered query — pinned searches stay');
  clear.addEventListener('click', function (ev) {
    ev.stopPropagation();
    clearSearchHistory();
  });
  hd.appendChild(clear);
  pop.appendChild(hd);

  S.fhItems = [];
  var rows = [];
  if (S.searchPins.length) {
    var pk = el('div', 'fh-group-k', xlate('fh-pinned', 'Pinned'));
    pop.appendChild(pk);
    S.searchPins.forEach(function (p) { rows.push({ h: p, pinned: true }); });
  }
  if (S.searchHist.length) {
    var rk = el('div', 'fh-group-k', xlate('fh-recent', 'Recent'));
    pop.appendChild(rk);
    S.searchHist.forEach(function (h) {
      if (!isPinnedSearch(h.q)) rows.push({ h: h, pinned: false });
    });
  }
  rows.forEach(function (row) { addSearchPopRow(pop, row.h, row.pinned); });
  if (!rows.length) {
    pop.appendChild(el('div', 'fh-empty',
      xlate('fh-empty', 'No searches yet. Run one and it is remembered here with its time.')));
  }
}

function addSearchPopRow(pop, h, pinned) {
  var row = el('div', 'fh-item' + (pinned ? ' pinned' : ''));
  row.setAttribute('role', 'option');
  row.setAttribute('aria-selected', 'false');
  row.tabIndex = -1;
  row.dataset.q = h.q;
  var star = el('span', 'fh-star', pinned ? '★' : '');
  star.setAttribute('aria-hidden', 'true');
  row.appendChild(star);
  row.appendChild(el('span', 'fh-q', h.q));
  if (!pinned) {
    var ts = el('span', 'fh-ts', relTime(h.ts));
    ts.title = h.ts ? fmtDateFull(h.ts / 1000) : '';
    row.appendChild(ts);
  }
  var pinWord = pinned ? xlate('word-unpin', 'Unpin') : xlate('word-pin', 'Pin');
  var pin = el('button', 'fh-pin', pinWord);
  pin.type = 'button';
  pin.setAttribute('aria-label', xlatef('fh-pin-aria', [pinWord, h.q],
    (pinned ? 'Unpin search ' : 'Pin search ') + h.q));
  pin.setAttribute('aria-pressed', pinned ? 'true' : 'false');
  pin.title = xlatef('tip-search-pin', [pinned ? xlate('word-unpin', 'Unpin') : xlate('word-pin', 'Pin')],
    '{0} this search (P when the row is focused)');
  pin.addEventListener('click', function (ev) {
    ev.stopPropagation();
    togglePinSearch(h.q);
  });
  row.appendChild(pin);
  row.title = xlatef('tip-search-row', [h.q], '{0} — Enter runs this search, P pins or unpins it');
  row.addEventListener('click', function (ev) {
    if (ev.target.closest('.fh-pin')) return;
    runHistoryQuery(h.q);
  });
  row.addEventListener('keydown', function (ev) { searchPopRowKey(ev, row); });
  pop.appendChild(row);
  S.fhItems.push(row);
  return row;
}

function runHistoryQuery(q) {
  setSearchPop(false);
  var input = $('find-q');
  if (!input) return;
  input.value = q;
  if (S.mode === 'grep') S.mode = 'search';
  runFind();
}

function searchPopRowKey(ev, row) {
  var items = S.fhItems;
  var i = items.indexOf(row);
  switch (ev.key) {
    case 'ArrowDown': {
      ev.preventDefault();
      var nx = items[(i + 1) % items.length] || row;
      if (nx) nx.focus();
      break;
    }
    case 'ArrowUp': {
      ev.preventDefault();
      var pv = items[(i - 1 + items.length) % items.length] || row;
      if (pv) pv.focus();
      break;
    }
    case 'Home': ev.preventDefault(); if (items[0]) items[0].focus(); break;
    case 'End': ev.preventDefault(); if (items.length) items[items.length - 1].focus(); break;
    case 'Enter':
    case ' ':
      ev.preventDefault();
      runHistoryQuery(row.dataset.q);
      break;
    case 'p':
    case 'P':
      ev.preventDefault();
      togglePinSearch(row.dataset.q);
      break;
    case 'Tab':
      setSearchPop(false);
      break;
    case 'Escape':
      ev.preventDefault();
      setSearchPop(false);
      var q = $('find-q');
      if (q) q.focus();
      break;
    default: break;
  }
}

function setSearchPop(on) {
  var pop = $('find-hist'), btn = $('find-hist-btn');
  if (!pop) return;
  if (on) renderSearchPop();
  pop.hidden = !on;
  S.fhOpen = !!on;
  if (btn) btn.setAttribute('aria-expanded', on ? 'true' : 'false');
  if (on) {
    var first = pop.querySelector('.fh-item');
    if (first) first.focus();
    else { pop.tabIndex = -1; pop.focus(); }
  }
}
