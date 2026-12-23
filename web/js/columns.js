// Volundex page - table head and columns

// ---------------------------------------------------------------- table DOM
// Human explanations for the header tooltips: every truncated label gets a
// full sentence on hover, and the number columns say what they count.
var COL_TITLES = {
  name: 'Name — click to sort',
  size: 'Logical size of the file or subtree',
  pct: 'Share of the current folder',
  alloc: 'Allocated size on disk (clusters actually used)',
  cost: 'Estimate: allocated bytes × price per GB (10⁹ bytes). Not a bill',
  files: 'Files in this subtree',
  dirs: 'Folders in this subtree',
  mtime: 'Last write time',
  owner: 'Owner, when the scan recorded one',
  attrs: 'Special attributes: compressed, sparse, hidden',
  flags: 'Raw attribute flag word, exactly as the API sent it'
};
function colTitle(key) {
  var k = 'col-title-' + key;
  return xlate(k, COL_TITLES[key] || key);
}

function buildTableHead() {
  var head = $('ct-head');
  if (!head) return;
  head.textContent = '';
  var cols = visibleCols();
  cols.forEach(function (col) {
    var th = el('div', 'th ' + col.cls + (col.num ? ' num' : ''));
    th.setAttribute('role', 'columnheader');
    th.dataset.col = col.key;
    if (col.key === 'name') th.classList.add('pinned');
    if (col.sort) th.classList.add('sortable');
    var deltaCol = col.key === 'size' && S.delta.on;
    th.appendChild(el('span', 'lbl', deltaCol ? xlate('delta-btn', '\u0394 Size') : xlate(COL_I18N[col.key] || col.key, col.label)));
    th.title = (deltaCol ? xlate('col-title-size-delta', 'Size change since the previous scan of this folder — click to sort by it')
      : colTitle(col.key)) + ' · ' + xlate('tip-col-drag', 'Drag to resize · double-click to reset');
    var sort = el('span', 'sort');
    sort.setAttribute('aria-hidden', 'true');
    th.appendChild(sort);
    if (col.sort) {
      th.tabIndex = 0;
      th.setAttribute('aria-sort', 'none');
    }
    var grip = el('span', 'grip');
    grip.dataset.grip = col.key;
    grip.title = xlate('tip-col-drag', 'Drag to resize · double-click to reset');
    th.appendChild(grip);
    head.appendChild(th);
  });
  $('ct-grid').setAttribute('aria-colcount', String(cols.length));
  $('ct-grid').setAttribute('aria-rowcount', String((tableList ? tableList.items.length : 0) + 1));
  applyCols();
  updateSortHeaders();
  if (tableList) tableList.reset();
}

function colWidth(col) {
  var w = S.colW[col.key];
  if (w === undefined) w = S.colFit[col.key];
  if (w === undefined) w = col.width;
  return Math.max(col.min || 40, w || 0);
}

function applyCols() {
  var scroll = $('ct-scroll');
  var avail = Math.max(96, (scroll ? scroll.clientWidth : 800) - 1);
  NAME_MIN = clamp(avail - 100, 48, 150);
  fitCols(avail);
  var cols = visibleCols();
  var sig = cols.map(function (c) { return c.key; }).join(',');
  if (sig !== S.colSig) {
    S.colSig = sig;
    buildTableHead();
    syncColNote();
    return;
  }
  var others = 0;
  cols.forEach(function (c) { if (c.key !== 'name') others += colWidth(c); });
  // The Name column keeps its persisted width when the user has set one;
  // otherwise it takes the leftover space, with a floor so a narrow pane
  // overflows (and scrolls) instead of squeezing the data columns away.
  var nameW = S.colW.name !== undefined ? Math.max(NAME_MIN, S.colW.name) : Math.max(NAME_MIN, avail - others);
  var total = nameW + others;
  if (total < avail) { nameW += (avail - total); total = avail; }

  if (S.colW.name === undefined && nameW > 560) { nameW = 560; total = nameW + others; }
  var parts = cols.map(function (c) {
    if (c.key === 'name') return Math.round(nameW) + 'px';
    return Math.round(colWidth(c)) + 'px';
  });
  var root = $('ct-grid');
  layout(root).setProperty('--cols', parts.join(' '));
  layout(root).setProperty('--tw', Math.round(total) + 'px');
  // Tell CSS (and anyone reading the DOM) that the table is wider than its
  // viewport: the Name column should pin and the pane scrolls sideways.
  root.classList.toggle('is-narrow', total > avail + 1);
  syncHeadScroll();
}

// Says which columns had to go; the reader can then make room for them.
function syncColNote() {
  var foot = $('ct-foot'), note = $('ct-cols-note');
  var gone = Object.keys(S.colDrop);
  if (note) note.remove();
  if (!foot || !gone.length || !S.ready) return;
  note = el('span', 'cols-note', xlatef('ct-cols-hidden', [gone.length], '{0} columns do not fit'));
  note.id = 'ct-cols-note';
  note.title = xlatef('ct-cols-hidden-title', [COLS.filter(function (c) { return S.colDrop[c.key]; }).map(function (c) {
    return xlate(COL_I18N[c.key] || c.key, c.label);
  }).join(', ')], 'No room for: {0}. Make this pane wider or hide the map to see more columns.');
  foot.appendChild(note);
}

function syncHeadScroll() {
  var sc = $('ct-scroll'), wrap = $('ct-headwrap'), head = $('ct-head');
  if (!sc || !wrap) return;
  // Keep the header's scrollport exactly as wide as the body's. Without
  // this the header spans the vertical scrollbar, its scrollLeft clamps
  // ~10 px early and the last headers drift out of line at full pan.
  if (sc.clientWidth > 0 && wrap.clientWidth !== sc.clientWidth) {
    layout(wrap).width = sc.clientWidth + 'px';
  }
  // Scroll the header strip itself instead of translating it: a pinned
  // (position: sticky) Name header then stays put while the other headers
  // slide underneath, and the two strips stay pixel-locked.
  if (head) layout(head).transform = '';
  wrap.scrollLeft = sc.scrollLeft;
}
