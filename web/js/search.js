// Volundex page - find, and the flat list

// -------------------------------------------------------------------- find
function exitFind() {
  var q = $('find-q');
  if (q) q.value = '';
  var h = $('find-hint');
  if (h) h.textContent = '';
  S.mode = 'children';
  S.search = null;
  S.grep = null;
  setSeg('children');
  if (S.focus) focusNode(S.focus, { keepMode: true });
  else renderTable();
}

function findFilters() {
  return {
    min: parseSize($('find-min').value),
    age: parseInt($('find-age').value, 10) || 0,
    kind: $('find-kind').value,
    content: $('find-content').checked
  };
}

function passesFilters(n, f) {
  if (f.kind === 'files' && n.is_dir) return false;
  if (f.kind === 'dirs' && !n.is_dir) return false;
  if (f.min && (n.size || 0) < f.min) return false;
  if (f.age) {
    var cutoff = Date.now() / 1000 - f.age * 86400;
    // A folder is as fresh as the newest file in it.
    var at = n.is_dir && n.newest ? n.newest : n.mtime;
    if (!at || at > cutoff) return false;
  }
  return true;
}

function decorateResult(n, baseSize) {
  n._pct = baseSize ? (n.size / baseSize) * 100 : 0;
  n._rel = closeTo(S.root ? S.root.path : '', n.path || '');
  n._disp = n._rel || n.name;
  n._sortName = (n._disp || '').toLowerCase();
  n._path = n.path;
}

function findHintText(text, title) {
  var hint = $('find-hint');
  if (!hint) return;
  hint.textContent = text || '';
  if (title !== undefined) hint.title = title || '';
}
function findMinValid() {
  var inp = $('find-min');
  if (!inp) return true;
  var raw = String(inp.value || '').trim();
  var ok = !raw || parseSize(raw) > 0;
  setFieldError(inp, 'find-min-err', ok ? '' : function () {
    return xlate('err-size-format', 'Enter a size such as 500M, 1,5G or 1.5T');
  }, inp.parentNode);
  return ok;
}

function runFind() {
  var q = $('find-q').value.trim();
  if (!S.ready) { findHintText(''); return; }
  if (!findMinValid()) { findHintText(''); return; }
  if (!q) { exitFind(); return; }
  var f = findFilters();
  if (f.content && q.length < 2) {
    findHintText(xlate('find-need-chars', '2+ chars'),
      xlate('find-need-chars-title', 'Content search needs at least two characters'));
    return;
  }

  var gen = S.gen;
  S.mode = f.content ? 'grep' : 'search';
  findHintText('…');
  setTableEmpty(f.content ? xlate('searching-contents', 'Searching file contents…')
    : xlate('searching-names', 'Searching names…'), true);

  var url;
  if (f.content) {
    url = API + '/scans/' + encodeURIComponent(S.scanId) + '/grep?q=' + encodeURIComponent(q) +
      '&limit=500&max_bytes=4194304&budget=536870912&min_size=1';
  } else {
    url = API + '/scans/' + encodeURIComponent(S.scanId) + '/search?q=' + encodeURIComponent(q) +
      '&limit=' + SEARCH_LIMIT;
  }

  apiFetch(url, { timeout: f.content ? 180000 : 60000 }).then(function (res) {
    if (gen !== S.gen) return;
    if (f.content) {
      var matches = res.matches || [];
      S.grep = { all: matches, filtered: [], files_scanned: res.files_scanned, bytes_scanned: res.bytes_scanned, budget_exhausted: res.budget_exhausted };
      for (var i = 0; i < matches.length; i++) {
        decorateResult(matches[i], S.rootSize);
        if (passesFilters(matches[i], f)) S.grep.filtered.push(matches[i]);
      }
      if (S.grep.filtered.length === 1) {
        findHintText(xlatef('find-hits-one', [fmtInt(S.grep.filtered.length)], '{0} hit'));
      } else {
        findHintText(xlatef('find-hits-many', [fmtInt(S.grep.filtered.length)], '{0} hits'));
      }
    } else {
      var hits = res.results || [];
      S.search = { all: hits, filtered: [], q: q, truncated: !!res.truncated };
      for (var j = 0; j < hits.length; j++) {
        decorateResult(hits[j], S.rootSize);
        if (passesFilters(hits[j], f)) S.search.filtered.push(hits[j]);
      }
      findHintText(fmtInt(S.search.filtered.length) + (res.truncated ? '+' : ''));
    }
    // Only a query that actually ran and returned is history.
    rememberSearch(q);
    $('ct-empty').hidden = true;
    refreshTable();
  }).catch(function (e) {
    if (gen !== S.gen) return;
    findHintText('');
    setTableEmpty(xlatef('find-failed', [e.message], 'Search failed: {0}'), true);
    toast(e.message, 'bad');
  });
}

function refilterFind() {
  if (!findMinValid()) { findHintText(''); return; }
  if (S.mode === 'search' && S.search) {
    var f = findFilters();
    S.search.filtered = S.search.all.filter(function (n) { return passesFilters(n, f); });
    findHintText(fmtInt(S.search.filtered.length) + (S.search.truncated ? '+' : ''));
    refreshTable();
  } else if (S.mode === 'grep' && S.grep) {
    var f2 = findFilters();
    S.grep.filtered = S.grep.all.filter(function (n) { return passesFilters(n, f2); });
    if (S.grep.filtered.length === 1) {
      findHintText(xlatef('find-hits-one', [fmtInt(S.grep.filtered.length)], '{0} hit'));
    } else {
      findHintText(xlatef('find-hits-many', [fmtInt(S.grep.filtered.length)], '{0} hits'));
    }
    refreshTable();
  }
}

// -------------------------------------------------------------------- flat
function enterFlat() {
  if (!S.ready || !S.focus) return;
  S.mode = 'flat';
  setSeg('flat');
  if (S.flat && S.flat.key === S.focus.id) { refreshTable(); return; }
  setTableEmpty(xlate('collecting-descendants', 'Collecting descendants…'), true);
  var gen = S.gen;
  var focusId = S.focus.id;
  var focusSize = S.focus.size || S.rootSize || 0;
  apiFetch(API + '/scans/' + encodeURIComponent(S.scanId) + '/tree?node=' + focusId + '&depth=' + FLAT_DEPTH + '&max_nodes=' + FLAT_LIMIT, { timeout: 90000 })
    .then(function (tree) {
      if (gen !== S.gen) return;
      var out = [];
      flattenInto(tree, '', 0, out, focusSize);
      S.flat = { key: focusId, items: out, count: out.length };
      if (S.mode !== 'flat') return;
      $('ct-empty').hidden = true;
      refreshTable();
    }).catch(function (e) {
      if (gen !== S.gen) return;
      setTableEmpty(xlatef('descendants-failed', [e.message], 'Could not build the descendant view: {0}'), true);
    });
}

function flattenInto(node, prefix, depth, out, baseSize) {
  var kids = node.children || [];
  for (var i = 0; i < kids.length; i++) {
    var c = kids[i];
    if (!c.is_dir && c.flags !== undefined) c.is_dir = (c.flags & NF_DIR) !== 0;
    S.byId[c.id] = c;
    S.parentOf[c.id] = node.id;
    var rel = prefix ? prefix + '\\' + c.name : c.name;
    c._disp = rel;
    c._rel = rel;
    c._pct = baseSize ? (c.size / baseSize) * 100 : 0;
    c._sortName = rel.toLowerCase();
    c._depth = depth + 1;
    out.push(c);
    if (c.children && c.children.length) flattenInto(c, rel, depth + 1, out, baseSize);
  }
}

function setSeg(which) {
  var a = $('view-children'), b = $('view-flat');
  if (!a || !b) return;
  a.setAttribute('aria-pressed', which === 'children' ? 'true' : 'false');
  b.setAttribute('aria-pressed', which === 'flat' ? 'true' : 'false');
}
