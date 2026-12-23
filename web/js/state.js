// Volundex page - what the page knows

// ------------------------------------------------------------------ state
var S = {
  meta: null,
  shortcuts: true,
  conn: null,
  scanId: null,
  scan: null,
  gen: 0,
  ready: false,
  root: null,
  rootSize: 0,
  focus: null,
  treeSel: -1,
  rowSel: null,
  rowSelId: -1,
  expanded: {},
  children: {},
  byId: {},
  parentOf: {},
  hasOwner: false,
  wantOwner: false,    // the Owners view (or the Owner column) asked for owners
  mode: 'children',
  sort: { key: 'size', order: 'desc' },
  view: { items: [], rawCount: 0 },
  // Client-side view filters. They are applied to the rendered rows, so the
  // virtual list and aria-rowcount keep describing exactly what is on screen.
  filters: { group: '', hideEmpty: false, minSize: 0 },
  price: 0,            // currency per GB for the cost estimate, 0 = off
  currency: '$',
  groups: [],          // file-type buckets: [{key,label,swatch,exts:[]}]
  extGroup: {},        // '.jpg' -> 'images'
  ageBounds: [30, 365, 1095, 1825],   // days, ascending
  search: null,
  flat: null,
  grep: null,
  tm: null,
  tmId: -1,
  tmRoot: -1,          // folder the treemap is currently rooted at (drill state)
  tmMode: 'rings',     // 'rings' | 'flat' | 'iso' | 'cushion' | 'pie' — persisted
  searchHist: [],      // [{q, ts}] — newest first, capped at SEARCH_HIST_MAX
  searchPins: [],      // [{q, ts}] — pinned favourites, survive reload
  fhOpen: false,
  fhItems: [],
  multiSort: { key: 'size', order: 'desc' },
  tmCache: {},
  tmTop: [],
  tmHover: null,
  tmPick: -1,
  tmSelected: -1,
  tmPending: false,
  tmSizeTries: 0,
  loadPhase: false,    // determinate "building the view" bar after a scan
  loadVisible: false,
  loadStep: 0,
  loadTotal: 3,
  loadTimer: 0,
  loadGuard: 0,
  dockMeta: {},        // footer text per dock tab, so switching tabs is honest
  dockTab: 'extensions',
  dockData: {},
  // Read-only History / Schedules panel (UX review P1-6): independent of the
  // active scan, with its own loading/loaded/error state per list.
  hs: {
    sched: { list: [], error: '', loading: false, loaded: false },
    hist: { list: [], error: '', loading: false, loaded: false }
  },
  recent: [],
  tabs: [],           // open scan tabs: [{id, path, name, state}] — ids/names only
  scanNotified: {},   // scan id -> last terminal state already toasted
  colW: {},
  colDrop: {},   // columns that do not fit right now, see fitCols()
  colFit: {},
  colSig: '',
  // Display-only options. None of them filters the row set, so the virtual
  // list and aria-rowcount keep describing exactly what is on screen.
  hl: { big: true, compress: true, longPath: true, threshold: 1073741824, text: '1 GiB' },
  colVis: {},          // column key -> false when hidden; absent means shown
  // Interface complexity (persisted) and the options the running scan was
  // started with, so Expert can report engine/threads honestly.
  complexity: 'normal',
  reqEngine: '',
  reqThreads: 0,
  delta: { on: false, busy: false, ready: false, kind: 'none', map: null, label: '', ts: 0, rootFrom: 0, rootTo: 0 },
  expandJob: null,
  timer: 0,
  pollToken: 0,
  focusTimer: 0,
  findTimer: 0
};
