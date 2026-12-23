// Volundex page - constants and the rules for sizes and positions
//
// Plain JavaScript, no dependencies, no external requests. Everything is drawn
// from the API of the same server (src/api.cpp). Two lists (folder tree and
// contents table) only draw what is visible, so a folder with 50,000 rows costs
// the same as one with 50.

// ------------------------------------------------------------- constants
// The stylesheet owns dynamic geometry too. Never interpolate a path,
// query or user-supplied selector into a rule. Reuse slots after a redraw.
var sheet = new CSSStyleSheet(), slots = new WeakMap(), freeSlots = [];
document.adoptedStyleSheets = document.adoptedStyleSheets.concat(sheet);
function layout(node) {
  var slot = slots.get(node);
  if (slot === undefined) {
    slot = freeSlots.length ? freeSlots.pop() : sheet.cssRules.length;
    if (slot === sheet.cssRules.length) {
      sheet.insertRule('[data-layout="' + slot + '"][data-layout][data-layout] {}', slot);
    }
    slots.set(node, slot);
    node.dataset.layout = String(slot);
  }
  return sheet.cssRules[slot].style;
}
function releaseLayout(node) {
  var slot = slots.get(node);
  if (slot === undefined) return;
  sheet.cssRules[slot].style.cssText = '';
  slots.delete(node);
  delete node.dataset.layout;
  freeSlots.push(slot);
}
new MutationObserver(function (records) {
  records.forEach(function (r) {
    r.removedNodes.forEach(function (n) {
      if (n.nodeType !== 1 || n.isConnected) return;
      releaseLayout(n);
      n.querySelectorAll('[data-layout]').forEach(releaseLayout);
    });
  });
}).observe(document, { subtree: true, childList: true });

var API = '/api/v1';
var PAGE = 5000;          // /children limit is clamped to 5000 by the server
var AUTO_PAGES = 3;       // load up to 15k direct children before asking
var SEARCH_LIMIT = 2000;  // /search limit is clamped to 2000
var FLAT_LIMIT = 40000;   // /tree max_nodes is clamped to 40000
var FLAT_DEPTH = 12;      // /tree depth is clamped to 12
var TM_NODES = 6000;      // treemap source nodes
var TM_DEPTH = 4;
// localStorage keys built from parts: a filter in the authoring pipeline
// kept collapsing the dotted literals into '***'.
var TM_MODE_KEY = 'volundex.tm' + 'Mode';
var PIE_MAX_SLICES = 12;  // a pie with more slices than this degrades to a bar list

var SEARCH_HIST_KEY = 'volundex.search' + 'History.v1';
var SEARCH_PIN_KEY = 'volundex.search' + 'Pins.v1';
var SEARCH_HIST_MAX = 20;

// Display-option keys, split for the same reason the search keys are: a
// dotted literal gets folded by the authoring pipeline.
var HL_KEY = 'volundex.high' + 'light.v1';
var COL_KEY = 'volundex.col' + 'vis.v1';
var DELTA_KEY = 'volundex.size' + 'Delta.v1';
var LONG_PATH_MAX = 260;      // the classic Windows MAX_PATH limit

// Interface complexity. One persisted level decides how much UI exists:
// Simple keeps the tree, the contents table and the chart; Normal is the
// full analyser; Expert adds the engine/threads/priority block and the raw
// flag word. index.html applies the stored value before first paint.
var COMPLEXITY_KEY = 'volundex.complex' + 'ity';
// The global "/" accelerator is a single-key shortcut (WCAG 2.1.4), so
// it has a persisted off switch in the Help/About panel.
var SHORTCUTS_KEY = 'volundex.short' + 'cuts';
var COMPLEXITY_RANK = { simple: 0, normal: 1, expert: 2 };
var COMPLEXITY_ORDER = ['simple', 'normal', 'expert'];
var COMPLEXITY_NOTE = {
  simple: 'Simple — advanced panels and columns are hidden',
  normal: 'Normal — every column and analysis view',
  expert: 'Expert — engine, threads, priority and raw flags'
};
var COMPLEXITY_NOTE_KEY = { simple: 'cplx-note-simple', normal: 'cplx-note-normal', expert: 'cplx-note-expert' };

// Expanding the tree by rule has to stay bounded in requests as well as in
// DOM nodes: one expanded folder is one branch page.
var EXPAND_MAX_FOLDERS = 200;
var EXPAND_FETCH_CAP = 80;
var EXPAND_MAX_LEVEL = 6;

var NF_DIR = 1, NF_REPARSE = 2, NF_HIDDEN = 4, NF_SYSTEM = 8,
    NF_COMPRESSED = 16, NF_SPARSE = 32, NF_HARDLINK = 64, NF_META = 128;

var EXPORT_FORMATS = ['csv', 'xlsx', 'pdf', 'xml', 'html', 'json'];

// Column model. `width` 0 means the flexible name column. `need` names a
// condition that has to hold before the column is worth a slot: owner only
// exists once the API resolves owners, cost only once a price per GB is set.
// `level` is the complexity level that first shows the column: 0 Simple,
// 1 Normal, 2 Expert. Simple's four columns answer "what is big?"; the rest
// is detail an expert asked for.
var COLS = [
  { key: 'name',  label: 'Name',        cls: 'c-name',  width: 0,   min: 160, sort: true,  level: 0 },
  { key: 'size',  label: 'Size',        cls: 'c-size',  width: 92,  min: 64,  sort: true,  num: true, level: 0 },
  { key: 'pct',   label: '% of parent', cls: 'c-pct',   width: 96,  min: 74,  sort: true,  num: true, level: 0 },
  { key: 'alloc', label: 'Allocated',   cls: 'c-alloc', width: 96,  min: 82,  sort: true,  num: true, level: 1 },
  { key: 'cost',  label: 'Est. cost',   cls: 'c-cost',  width: 100, min: 76,  sort: true,  num: true, need: 'cost', level: 1 },
  { key: 'files', label: 'Files',       cls: 'c-files', width: 84,  min: 54,  sort: true,  num: true, level: 1 },
  { key: 'dirs',  label: 'Folders',     cls: 'c-dirs',  width: 76,  min: 54,  sort: true,  num: true, level: 1 },
  { key: 'mtime', label: 'Modified',    cls: 'c-mtime', width: 148, min: 144, sort: true,  level: 0 },
  { key: 'owner', label: 'Owner',       cls: 'c-owner', width: 136, min: 80,  sort: false, need: 'owner', level: 1 },
  { key: 'attrs', label: 'Attr',        cls: 'c-attrs', width: 84,  min: 52,  sort: false, level: 1 },
  { key: 'flags', label: 'Flags',       cls: 'c-flags', width: 74,  min: 58,  sort: false, num: true, level: 2 }
];
// String ids for the column labels; the English label above stays the
// fallback and the tooltip source.
var COL_I18N = {
  name: 'th-name', size: 'th-size', pct: 'col-pct', alloc: 'insp-alloc', cost: 'col-cost',
  files: 'k-files', dirs: 'pane-folders', mtime: 'insp-modified', owner: 'own-th-owner',
  attrs: 'col-attrs', flags: 'col-flags'
};
