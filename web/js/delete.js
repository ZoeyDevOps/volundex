// Volundex page - Admin mode and delete

// The server decides everything here: whether deleting is possible at all, what
// a selection holds, what has to be typed and what was deleted in the end. The
// page asks, shows the answer and sends the confirmation back. The key of an
// Admin mode session is kept in this variable only, so a reload ends the session.
var admin = { info: null, token: '', until: 0, timer: 0, warned: false };
var del = null;                // what the dialog shows; null when it is closed

// The words for every "no" the server has. A self-test compares this list with
// the one in src/delete_rules.cpp.
/* delete-codes:start */
var DEL_TEXT = {
  'admin-mode-required': 'del-err-admin-off',
  'admin-mode-expired': 'admin-ended-inline',
  'admin-mode-token-invalid': 'admin-ended-inline',
  'admin-mode-requires-elevation': 'admin-err-elevation',
  'admin-mode-restricted': 'admin-err-restricted',
  'admin-mode-read-only': 'admin-err-readonly',
  'admin-mode-service': 'admin-err-service',
  'admin-mode-not-interactive': 'admin-err-session',
  'admin-mode-requires-token': 'admin-err-token',
  'admin-mode-loopback-only': 'admin-err-network',
  'admin-mode-unsupported': 'admin-err-windows',
  'delete-disabled-by-policy': 'admin-reason-policy',
  'permanent-delete-disabled-by-policy': 'admin-reason-permanent',
  'bad-request': 'del-err-request',
  'empty-selection': 'del-err-request',
  'too-many-items': 'del-blocked-too-large',
  'bad-path': 'del-err-request',
  'plan-required': 'del-err-request',
  'plan-not-found': 'del-err-plan-expired',
  'plan-expired': 'del-err-plan-expired',
  'plan-consumed': 'del-err-plan-expired',
  'plan-mismatch': 'del-err-request',
  'plan-blocked': 'del-err-request',
  'confirm-required': 'del-err-confirm',
  'confirm-count-mismatch': 'del-err-confirm',
  'confirm-path-required': 'del-err-confirm',
  'scan-not-found': 'del-err-no-scan',
  'node-not-found': 'del-blocked-outside',
  'scan-not-complete': 'del-err-no-scan',
  'snapshot-view': 'del-blocked-snapshot',
  'scan-active': 'del-blocked-scan-running',
  'delete-busy': 'del-err-busy',
  'delete-in-progress': 'del-err-busy',
  'job-not-found': 'del-err-request',
  'job-finished': 'del-err-request',
  'folder-not-fully-scanned': 'del-blocked-incomplete',
  'changed-since-scan': 'del-blocked-changed',
  'changed-since-preview': 'del-err-conflict',
  'verify-timeout': 'del-blocked-too-large',
  'protected-system-path': 'del-blocked-tier0',
  'scan-root': 'del-blocked-root',
  'not-local-fixed-disk': 'del-blocked-drive',
  'not-ntfs': 'del-blocked-drive',
  'recycle-other-account': 'del-warn-account',
  'shadow-view': 'del-blocked-snapshot',
  'path-through-link': 'del-blocked-through-link',
  'contains-link': 'del-blocked-link-in-folder',
  'special-file': 'del-blocked-special',
  'cloud-placeholder': 'del-blocked-cloud',
  'contains-cloud-placeholder': 'del-blocked-cloud',
  'too-large-to-verify': 'del-blocked-too-large',
  'recycle-unavailable': 'del-blocked-cannot-recycle',
  'recycle-capacity': 'del-blocked-bin-full',
  'recycle-path-too-long': 'del-blocked-bin-path',
  'recycle-skipped-inside': 'del-blocked-bin-skipped',
  'recycle-refused-by-shell': 'del-fail-shell',
  'recycle-not-in-bin': 'del-fail-not-in-bin',
  'shell-not-responding': 'del-fail-no-answer',
  'skipped-readonly': 'del-fail-readonly',
  'skipped-hidden': 'del-fail-hidden',
  'skipped-system': 'del-fail-system',
  'nothing-to-delete': 'del-blocked-nothing',
  'access-denied': 'del-fail-denied',
  'file-in-use': 'del-fail-in-use',
  'dir-not-empty': 'del-fail-dir',
  'not-found': 'del-fail-notfound',
  'verify-failed': 'del-fail-still',
  'io-error': 'del-fail-error',
  'cancelled': 'del-partial-stopped'
};
// The number in front decides: a warning says how many, not which.
var DEL_WARN = {
  'readonly': 'del-warn-readonly',
  'hidden': 'del-warn-hidden',
  'system': 'del-warn-system',
  'hardlink': 'del-warn-hardlink',
  'link': 'del-warn-link',
  'file-in-use': 'del-warn-in-use',
  'access-denied': 'del-warn-denied',
  'recycle-size-unknown': 'del-warn-bin-size',
  'recycle-other-account': 'del-warn-account'
};
/* delete-codes:end */
// These two can be told and changed; every other reason leaves nothing to show.
var ADMIN_EXPLAINED = { 'admin-mode-requires-elevation': 1, 'delete-disabled-by-policy': 1 };

function delReason(e) {
  var who = admin.info && admin.info.account || '';
  if (e && DEL_TEXT[e.code]) return xlatef(DEL_TEXT[e.code], [who]);
  if (e && e.status === 0) return friendlyError(e);
  return xlatef('del-err-generic', [e && (e.error || e.detail || e.message) || '']);
}

// ------------------------------------------------------------- Admin mode
function adminSend(method, path, body, timeout) {
  return apiFetch(API + path, {
    method: method, body: body, timeout: timeout,
    headers: admin.token ? { 'X-Volundex-Admin': admin.token } : {}
  }).then(function (r) {
    if (admin.token && r && r.leftMs) admin.until = Date.now() + r.leftMs;
    return r;
  }, function (e) {
    if (/^admin-mode-(required|expired|token-invalid)$/.test(e.code || '')) endAdmin(false);
    throw e;
  });
}

function setAdminInfo(info) {
  admin.info = info || null;
  syncAdmin();
}

function adminLeft() { return Math.max(0, Math.ceil((admin.until - Date.now()) / 1000)); }

function syncAdmin() {
  var i = admin.info || {}, on = !!admin.token;
  var btn = $('admin-btn'), chip = $('admin-chip');
  var told = !i.available && ADMIN_EXPLAINED[i.reason] === 1;
  btn.hidden = on || !(i.available || told);
  btn.setAttribute('aria-disabled', told ? 'true' : 'false');
  chip.hidden = !on;
  if (on) {
    var s = adminLeft(), min = Math.floor(s / 60), sec = s % 60;
    chip.dataset.state = s <= 60 ? 'expiring' : 'on';
    $('admin-count').textContent = min + ':' + (sec < 10 ? '0' : '') + sec;
    $('admin-count-text').textContent = xlatef('admin-count-aria', [fmtInt(min), fmtInt(sec)]);
  }
  syncDeleteButton();
}

function adminTick() {
  // A delete that is running keeps the session alive.
  if (del && del.step === 'run') admin.until = Date.now() + admin.info.idleMs;
  if (admin.until <= Date.now()) {
    postQuiet('/admin/mode', '{"enable":false}');
    endAdmin(true);
    return;
  }
  if (adminLeft() > 60) admin.warned = false;
  else if (!admin.warned) {
    admin.warned = true;
    $('admin-live').textContent = xlate('admin-expiring-live');
  }
  syncAdmin();
}

function startAdmin(r) {
  admin.token = r.token;
  admin.info = r;
  delete r.token;
  admin.until = Date.now() + r.leftMs;
  admin.warned = false;
  clearInterval(admin.timer);
  admin.timer = setInterval(adminTick, 1000);
  $('admin-live').textContent = xlate('admin-live-on');
  syncAdmin();
}

function endAdmin(ranOut) {
  if (!admin.token) return;
  var here = $('admin-chip').contains(document.activeElement);
  admin.token = '';
  admin.until = 0;
  clearInterval(admin.timer);
  syncAdmin();
  if (here) $('admin-btn').focus();
  $('admin-live').textContent = xlate('admin-ended-toast');
  if (ranOut) toast(xlate('admin-ended-toast'), 'bad');
  if (del && (del.step === 'plan' || del.step === 'check')) {
    del.ended = true;
    drawDelete('del-on');
  }
}

function turnOffAdmin() {
  adminSend('POST', '/admin/mode', { enable: false }).catch(function () {});
  endAdmin(false);
}

function turnOnAdmin() {
  var d = del;
  d.busy = true;
  d.err = null;
  drawDelete();
  adminSend('POST', '/admin/mode', { enable: true }).then(function (r) {
    startAdmin(r);
    if (del !== d) return;
    d.busy = d.ended = false;
    if (d.node) askPreview();
    else closeDelete();
  }, function (e) {
    d.busy = false;
    d.err = e;
    apiGet('/meta').then(function (m) { setAdminInfo(m.admin); }, function () {});
    if (del === d) drawDelete();
  });
}

// ------------------------------------------------------ what can be deleted
// 'ok', 'off' (Admin mode is off), 'explain' (why it cannot be turned on), or
// null: nothing to delete here, so nothing is shown.
function deleteGate(n) {
  var i = admin.info, s = S.scan;
  if (!i || !n || !(n.id > 0) || S.live || !S.ready || !s || s.state !== 'done') return null;
  if (s.engine_used !== 'walk' && s.engine_used !== 'mft') return null;
  if (!i.available) return ADMIN_EXPLAINED[i.reason] === 1 ? 'explain' : null;
  return admin.token ? 'ok' : 'off';
}

function syncDeleteButton() {
  var b = $('insp-delete'), gate = deleteGate(S.rowSel || S.focus);
  b.hidden = !gate;
  b.setAttribute('aria-disabled', gate === 'ok' ? 'false' : 'true');
  b.title = gate === 'ok' ? xlate('del-action-title') : xlate(gate === 'off' ? 'del-action-off' : 'admin-needs-elevation');
}

function startDelete(n) {
  var gate = deleteGate(n);
  if (!gate) return;
  if (gate === 'explain') { openDelete({ step: 'explain' }); return; }
  var back = [], up = n;
  while ((up = S.byId[S.parentOf[up.id]]) && up.id !== 0) back.unshift(up.name);
  openDelete({ step: 'enable', mode: 'recycle', scan: S.scanId, node: n, path: pathOfNode(n), back: back, inc: {}, typed: {} });
  if (gate === 'ok') askPreview();
}

// ---------------------------------------------------------------- the dialog
function openDelete(d) {
  var box = $('del-dialog');
  closeCtx(false);
  hideRichTip();
  d.from = document.activeElement;
  del = d;
  drawDelete('del-no');
  box.showModal();
  $('del-no').focus();
}

function closeDelete() {
  var d = del, box = $('del-dialog');
  if (!d || d.busy || d.step === 'run') return;
  del = null;
  box.close();
  if (d.step === 'done' && d.job.result.done.items) {
    toast(xlatef(d.mode === 'recycle' ? 'toast-deleted-recycle' : 'toast-deleted-perm', [fmtInt(d.job.result.done.items)]), 'ok');
  }
  // Back to where it began, or to the list when that row is gone.
  var to = d.from;
  if (!to || !to.isConnected || !to.getClientRects().length || to === document.body)
    to = !$('admin-chip').hidden && !d.node ? $('admin-off') : $('ct-grid');
  if (to.getClientRects().length) to.focus();
}

function askPreview() {
  var d = del, turn = d.turn = (d.turn || 0) + 1;
  d.step = 'check';
  d.plan = d.err = null;
  d.ended = false;
  d.typed = {};
  drawDelete('del-no');
  adminSend('POST', '/delete/preview', {
    scan: d.scan, nodes: [d.node.id], mode: d.mode,
    includeReadOnly: !!d.inc.includeReadOnly, includeHidden: !!d.inc.includeHidden, includeSystem: !!d.inc.includeSystem
  }, 120000).then(function (r) { got(r, null); }, function (e) {
    // A "no" comes with the whole plan when there is one.
    if (e.data && e.data.blockers) got(e.data, null);
    else got(null, e);
  });
  function got(plan, err) {
    if (del !== d || d.turn !== turn) return;
    d.step = 'plan';
    d.plan = plan;
    d.err = err;
    drawDelete(d.focusNext || 'del-no');
    d.focusNext = '';
  }
}

function setDeleteMode(mode) {
  del.mode = mode;
  askPreview();
}

// What must be typed: [{id, label, wrong, ok(text)}]
function deleteFields(d) {
  var need = d.plan && d.plan.planId && d.plan.needsConfirm, out = [];
  if (!need) return out;
  if (need.deleteWord) out.push({ id: 'del-word', label: xlate('del-perm-type-word'), wrong: xlate('del-perm-mismatch-word'),
    ok: function (s) { return s.trim() === 'DELETE'; } });
  if (need.count) out.push({ id: 'del-count', label: xlate('del-perm-type-count'), wrong: xlate('del-perm-mismatch-count'),
    ok: function (s) { return typedCount(s) === need.count; } });
  need.paths.forEach(function (p, i) {
    out.push({ id: 'del-path-' + i, label: xlatef('del-perm-type-path', [p]), wrong: xlate('del-perm-mismatch-path'),
      ok: function (s) { return s.trim().toLowerCase() === p.toLowerCase(); } });
  });
  return out;
}
// "12,482", "12.482" and "12 482" are all the same number.
function typedCount(s) {
  s = s.replace(/[\s.,'’]/g, '');
  return /^\d{1,15}$/.test(s) ? +s : 0;
}

function runDelete() {
  var d = del, p = d.plan, need = p.needsConfirm;
  var body = { planId: p.planId, scan: d.scan, mode: d.mode, items: p.selected };
  if (need.deleteWord) body.confirm = (d.typed['del-word'] || '').trim();
  if (need.count) body.confirmCount = typedCount(d.typed['del-count'] || '');
  if (need.paths.length) body.confirmPaths = need.paths.map(function (_, i) { return (d.typed['del-path-' + i] || '').trim(); });
  d.busy = true;
  d.err = null;
  drawDelete('del-title');
  // Sent once. Whatever goes wrong, a delete is never sent again by itself.
  adminSend('POST', '/delete', body).then(function (r) {
    d.busy = false;
    d.step = 'run';
    d.job = r;
    d.count = -1;
    drawDelete('del-stop');
    pollDelete(d);
  }, function (e) {
    d.busy = false;
    if (/^confirm-/.test(e.code || '')) {          // the plan is still good
      d.err = e;
      drawDelete();
      return;
    }
    stopHere(d, e.data && e.data.code ? e.data : e);
  });
}
// It did not start. The plan is used up, so there is nothing left to confirm.
function stopHere(d, why) {
  d.step = 'plan';
  if (d.plan && why.code) d.plan.blockers = [why];
  else { d.plan = null; d.err = why; }
  if (d.plan) d.plan.planId = '';
  drawDelete('del-no');
}

function pollDelete(d) {
  apiGet('/delete/' + d.job.id, { timeout: 8000 }).then(function (r) {
    d.job = r;
    if (!r.result) {
      syncProgress(d);
      setTimeout(function () { pollDelete(d); }, 400);
      return;
    }
    if (r.newScan || r.scanLost) swapScan(d, r);
    if (r.state === 'refused') { stopHere(d, r); return; }
    d.step = 'done';
    drawDelete('del-title');
  }, function (e) {
    if (e.status) { d.step = 'plan'; d.plan = null; d.err = e; drawDelete('del-no'); return; }
    // The program goes on deleting without the page, so keep asking.
    $('del-live').textContent = friendlyError(e);
    setTimeout(function () { pollDelete(d); }, 2000);
  });
}

function syncProgress(d) {
  var r = d.job, bar = $('del-bar');
  if (!bar) return;
  bar.max = r.total || 1;
  bar.value = r.count || 0;
  if (r.count !== d.count) {
    d.count = r.count;
    $('del-live').textContent = xlatef('del-prog-items', [fmtInt(r.count || 0), fmtInt(r.total || 0)]);
  }
}

// The program made a new scan that leaves out what is gone. Show that one, at
// the folder the deleted item was in.
function swapScan(d, r) {
  var t = findScanTab(d.scan);
  if (S.scanId !== d.scan) return;
  if (!r.newScan) {
    S.tabs = S.tabs.filter(function (x) { return x !== t; });
    goStart();
    return;
  }
  if (t) t.id = r.newScan;
  S.scanNotified[r.newScan] = 'done';              // no scan has finished
  openScan(r.newScan, t);
  loadRecent();
  goToFolder(d.back);
}
function goToFolder(names) {
  var gen = S.gen, id = 0, i = 0, tries = 0;
  (function step() {
    if (gen !== S.gen || tries++ > 200) return;
    if (S.ready) {
      for (;;) {
        var e = ensureChildren(id), next = null;
        if (i < names.length) next = e.items.filter(function (n) { return n.is_dir && n.name === names[i]; })[0];
        if (!next) break;
        id = next.id;
        i++;
      }
      if (i === names.length || e.complete || e.error) {
        if (id) focusNode(S.byId[id], { expand: true, reveal: true });
        return;
      }
    }
    setTimeout(step, 50);
  })();
}

function rescanThis() {
  closeDelete();
  $('scan-path').value = S.scan.path;
  startScan();
}

// ------------------------------------------------------------ what it shows
function drawDelete(focus) {
  var d = del, box = $('del-dialog'), body = $('del-body'), foot = $('del-foot');
  if (!d) return;
  if (!focus) focus = box.contains(document.activeElement) ? document.activeElement.id : 'del-no';
  body.replaceChildren();
  foot.replaceChildren();
  box.dataset.mode = d.mode === 'permanent' ? 'permanent' : 'recycle';
  box.setAttribute('aria-busy', d.busy || d.step === 'check' || d.step === 'run' ? 'true' : 'false');
  $('del-live').textContent = '';

  function add(cls, text, tag) { return body.appendChild(el(tag || 'p', cls, text)); }
  function title(key) { $('del-title').textContent = xlate(key); }
  function button(id, cls, text, run) {
    var b = el('button', 'btn ' + cls, text);
    b.type = 'button';
    b.id = id;
    b.disabled = !!d.busy;
    b.addEventListener('click', run);
    return b;
  }
  function footer(id, cls, text, run) { return foot.appendChild(button(id, cls, text, run)); }
  function notice(text) { var p = add('del-alert', text); p.setAttribute('role', 'alert'); return p; }
  function rescan() {
    body.appendChild(button('del-rescan', 'small', xlatef('del-done-rescan', [scanTabName(S.scan.path)]), rescanThis));
  }
  function fact(list, key, text) {
    list.appendChild(el('dt', null, xlate(key)));
    list.appendChild(el('dd', null, text));
  }

  function enable() {
    title('admin-on-title');
    add('del-sum', xlate('admin-on-lead')).id = 'del-sum';
    add('del-h', xlate('admin-on-h-can'), 'h3');
    var can = add('help-list', null, 'ul');
    can.appendChild(el('li', null, xlate('admin-on-can1')));
    if (admin.info.canPermanent) can.appendChild(el('li', null, xlate('admin-on-can2')));
    add('del-h', xlate('admin-on-h-same'), 'h3');
    var same = add('help-list', null, 'ul');
    ['admin-on-same1', 'admin-on-same2', 'admin-on-same3', 'admin-on-same4'].forEach(function (k) {
      same.appendChild(el('li', null, xlate(k)));
    });
    add('', xlate('admin-on-timer'));
    if (admin.info.account) add('del-note', xlatef('admin-on-account', [admin.info.account]));
    if (d.err) notice(DEL_TEXT[d.err.code] ? delReason(d.err) : xlatef('admin-err-generic', [friendlyError(d.err)]));
    footer('del-no', 'ghost', xlate('confirm-cancel'), closeDelete);
    footer('del-on', 'primary', d.busy ? xlate('admin-on-busy') : xlate('admin-on-submit'), turnOnAdmin);
  }
  function explain() {
    var policy = admin.info.reason === 'delete-disabled-by-policy';
    title(policy ? 'admin-btn' : 'admin-needs-elevation');
    add('del-sum', xlate(policy ? 'admin-reason-policy' : 'admin-elevation-how')).id = 'del-sum';
    if (!policy) add('del-note', xlate('admin-elevation-why'));
    footer('del-no', '', xlate('close'), closeDelete);
  }
  function what(p) {
    add('del-path', d.path);
    if (!p) return;
    var t = p.totals, parts = [];
    if (t.files) parts.push(xlatef('del-c-files', [fmtInt(t.files)]));
    if (t.dirs) parts.push(xlatef('del-c-folders', [fmtInt(t.dirs)]));
    add('del-sum', xlatef('del-c-total', [fmtInt(t.items)]) + (parts.length ? ' (' + parts.join(', ') + ')' : '') +
      ' · ' + fmtBytes(t.bytes) + ' · ' + xlatef('del-alloc', [fmtBytes(t.alloc)])).id = 'del-sum';
    if (d.node.is_dir) add('del-note', xlate('del-includes'));
  }
  function warnings(p) {
    var list = p.warnings.filter(function (w) { return DEL_WARN[w.code]; });
    if (!list.length) return;
    add('del-h', xlate('del-h-warnings'), 'h3');
    var ul = add('del-warn', null, 'ul');
    list.forEach(function (w) {
      var li = ul.appendChild(el('li'));
      if (!w.included) li.appendChild(el('span', null,
        xlatef(DEL_WARN[w.code], [w.code === 'recycle-other-account' ? admin.info.account : fmtInt(w.count)])));
      if (!w.param) return;
      var label = li.appendChild(el('label', 'chk')), box1 = label.appendChild(el('input'));
      box1.type = 'checkbox';
      box1.id = 'del-' + w.code;
      box1.checked = !!w.included;
      box1.disabled = !!d.busy || !!d.ended;
      label.appendChild(el('span', null, xlatef(DEL_WARN[w.code] + '-opt', [fmtInt(w.count)])));
      box1.addEventListener('change', function () {
        d.inc[w.param] = box1.checked;
        d.focusNext = box1.id;                      // another set of files, so another plan
        askPreview();
      });
    });
  }
  function blocked(p) {
    p.blockers.forEach(function (b) {
      var a = notice(delReason(b)), x = b.details;
      if (x && x.sample) {
        a.appendChild(el('span', 'del-sub', xlatef('del-changes', [fmtInt(x.changed), fmtInt(x.added), fmtInt(x.removed)])));
        x.sample.slice(0, 3).forEach(function (s) { a.appendChild(el('span', 'del-sub mono', s)); });
      } else if (x && x.path && x.path !== d.path) {
        a.appendChild(el('span', 'del-sub mono', x.path));
      }
    });
    if (p.blockers.some(function (b) { return /^(changed-since-scan|folder-not-fully-scanned)$/.test(b.code); })) rescan();
    if (p.blockers.some(function (b) { return b.code === 'changed-since-preview'; }))
      body.appendChild(button('del-again', 'small', xlate('del-again'), askPreview));
  }
  function field(f, sync) {
    var row = add('del-field', null, 'div'), label = row.appendChild(el('label', null, f.label));
    var input = row.appendChild(el('input', 'input')), wrong = row.appendChild(el('p', 'del-wrong', f.wrong));
    input.type = 'text';
    input.id = label.htmlFor = f.id;
    input.autocomplete = 'off';
    input.spellcheck = false;
    input.value = d.typed[f.id] || '';
    input.disabled = !!d.busy || !!d.ended;
    wrong.id = f.id + '-wrong';
    wrong.hidden = !input.value || f.ok(input.value);
    input.setAttribute('aria-describedby', wrong.id);
    input.addEventListener('input', function () {
      d.typed[f.id] = input.value;
      if (f.ok(input.value)) wrong.hidden = true;
      sync();
    });
    // Not at every letter: only once the field is left.
    input.addEventListener('change', function () { wrong.hidden = !input.value || f.ok(input.value); });
  }
  function plan() {
    var p = d.plan, ok = p && p.planId, forever = d.mode === 'permanent';
    title(p && !ok ? 'del-blocked-title' : forever ? 'del-perm-title' : 'del-recycle-title');
    what(p);
    if (d.step === 'check') add('del-note', xlate('del-checking')).setAttribute('role', 'status');
    if (d.err) {
      notice(delReason(d.err));
      if (!p && !d.ended) body.appendChild(button('del-again', 'small', xlate('del-again'), askPreview));
    }
    if (p && !ok) blocked(p);
    if (ok && forever) add('del-lead', xlate('del-perm-lead'));
    if (p) warnings(p);
    if (ok) {
      var facts = add('del-facts', null, 'dl'), bin = p.recycleBin;
      if (bin) {
        fact(facts, 'del-k-bin', bin.account);
        fact(facts, 'del-k-binused', fmtBytes(bin.used));
        fact(facts, 'del-k-adds', fmtBytes(p.totals.alloc));
      } else fact(facts, 'del-k-frees', fmtBytes(p.freed));
      if (p.volumeFree !== undefined) fact(facts, 'del-k-free', fmtBytes(p.volumeFree) + ' (' + p.volume + ')');
      if (!forever) add('del-note', xlate('del-bin-note'));
    }
    if (d.ended) {
      notice(xlate('admin-ended-inline'));
      footer('del-no', 'ghost', xlate('confirm-cancel'), closeDelete);
      footer('del-on', 'primary', xlate('admin-on-submit'), turnOnAdmin);
      return;
    }
    var fields = deleteFields(d), go;
    function sync() { go.disabled = !!d.busy || !fields.every(function (f) { return f.ok(d.typed[f.id] || ''); }); }
    if (ok && p.needsConfirm.paths.length) add('del-note', xlate('del-warn-important'));
    fields.forEach(function (f) { field(f, sync); });
    if (p && !forever && admin.info.canPermanent && canSwitch(p)) {
      var sw = button('del-forever', 'del-link', xlate('del-perm-switch'), function () { setDeleteMode('permanent'); });
      sw.title = xlate('del-perm-switch-title');
      body.appendChild(sw);
    }
    footer('del-no', 'ghost', xlate(p && !ok ? 'close' : 'confirm-cancel'), closeDelete);
    if (ok) {
      go = footer('del-go', forever ? 'danger-solid' : 'primary', xlate(forever ? 'del-perm-submit' : 'del-recycle-submit'), runDelete);
      sync();
    }
  }
  // "No" because of the Recycle Bin is the one "no" that the other way can solve.
  // It stays a choice: nothing changes over to it by itself.
  function canSwitch(p) {
    return p.blockers.every(function (b) { return /^recycle-/.test(b.code); });
  }
  function run() {
    title(d.mode === 'permanent' ? 'del-prog-title-perm' : 'del-prog-title-recycle');
    add('del-path', d.path);
    var bar = add('del-bar', null, 'progress');
    bar.id = 'del-bar';
    bar.setAttribute('aria-labelledby', 'del-title');
    add('del-sum', xlate(d.mode === 'permanent' ? 'del-prog-stop-note' : 'del-prog-nostop')).id = 'del-sum';
    var stop = footer('del-stop', '', xlate('del-prog-stop'), function () {
      stop.disabled = true;
      $('del-title').focus();
      apiSend('POST', '/delete/' + d.job.id + '/cancel').catch(function () {});
    });
    stop.disabled = !!d.job.cancelling;
    d.count = -1;
    syncProgress(d);
  }
  function done() {
    var j = d.job, r = j.result, forever = d.mode === 'permanent', n = r.done.items;
    var total = fmtInt(j.total), bytes = fmtBytes(r.done.bytes), left = j.total - n, all = left <= 0 && !r.failed;
    title(!n ? 'del-partial-none' : !all ? 'del-partial-title' : forever ? 'del-done-title-perm' : 'del-done-title-recycle');
    add('del-path', d.path);
    var sum = !n ? xlatef('del-partial-summary-none', [total, fmtBytes(d.plan.totals.bytes)])
      : all && forever ? xlatef('del-done-summary-perm', [fmtInt(n), bytes])
      : all ? xlatef('del-done-summary-recycle', [fmtInt(n), bytes, r.account])
      : xlatef(forever ? 'del-partial-summary-perm' : 'del-partial-summary-recycle', [fmtInt(left), total, fmtInt(n), bytes, r.account]);
    add('del-sum', sum).id = 'del-sum';
    $('del-live').textContent = sum;
    if (j.state === 'cancelled') add('', xlate('del-partial-stopped'));
    if (n) add('del-note', forever ? xlatef('del-done-freed', [fmtBytes(r.freed)]) : xlate('del-done-restore'));
    if (r.failures.length) {
      var rows = add('del-list', null, 'ul');
      var more = null;
      r.failures.forEach(function (f, i) {
        if (i === 10) {
          more = add('del-more', null, 'details');
          more.appendChild(el('summary', null, xlatef('del-result-more', [fmtInt(r.failures.length - 10)])));
          rows = more.appendChild(el('ul', 'del-list'));
        }
        var li = rows.appendChild(el('li'));
        li.title = f.code + ': ' + f.error;
        li.appendChild(el('span', 'mono', f.path));
        li.appendChild(el('span', 'del-why', DEL_TEXT[f.code] ? delReason(f) : f.error));
      });
      body.appendChild(button('del-copy', 'small', xlate('del-result-copy'), function () {
        copyText(r.failures.map(function (f) { return f.path + '\t' + f.code + '\t' + f.error; }).join('\r\n'));
      }));
    }
    if (j.scanLost) notice(xlate('del-scan-lost'));
    else if (n) {
      add('del-note', xlate('del-done-stale'));
      if (S.scan) rescan();
    }
    if (n && !forever && r.sameAccount) footer('del-bin', 'ghost', xlate('del-done-open-bin'), function () {
      adminSend('POST', '/admin/recycle-bin', {}).catch(function (e) {
        toast(xlatef('del-done-open-bin-failed', [delReason(e)]), 'bad');
      });
    });
    footer('del-no', '', xlate('close'), closeDelete);
  }

  ({ enable: enable, explain: explain, check: plan, plan: plan, run: run, done: done })[d.step]();
  var closer = $('del-close');
  closer.disabled = !!d.busy || d.step === 'run';
  if (!box.open) return;
  var to = $(focus);
  if (!to || to.disabled || !box.contains(to)) to = $('del-title');
  to.focus();
}

// --------------------------------------------- a scan that lost some items
function syncStale() {
  var bar = $('stale-bar'), m = S.scan && S.scan.modified;
  bar.hidden = !m || S.staleRead === S.scanId;
  if (m) $('stale-msg').textContent = xlatef('scan-stale-bar', [fmtInt(m.items)]);
}

function wireDelete() {
  var box = $('del-dialog'), down = null;
  $('admin-btn').addEventListener('click', function () {
    openDelete({ step: admin.info.available ? 'enable' : 'explain' });
  });
  $('admin-off').addEventListener('click', turnOffAdmin);
  $('insp-delete').addEventListener('click', function () { startDelete(S.rowSel || S.focus); });
  $('del-close').addEventListener('click', closeDelete);
  $('stale-rescan').addEventListener('click', function () { $('scan-path').value = S.scan.path; startScan(); });
  $('stale-dismiss').addEventListener('click', function () { S.staleRead = S.scanId; syncStale(); });
  // Beside the box means no. A text that is selected with the mouse and let go
  // outside does not.
  box.addEventListener('pointerdown', function (ev) { down = ev.target; });
  box.addEventListener('click', function (ev) { if (ev.target === box && down === box) closeDelete(); });
  box.addEventListener('cancel', function (ev) { ev.preventDefault(); closeDelete(); });
  box.addEventListener('keydown', function (ev) {
    ev.stopPropagation();                            // no key means something else behind the dialog
    if (ev.key === 'Escape') { ev.preventDefault(); closeDelete(); return; }
    if (ev.key !== 'Tab') return;
    var all = [].filter.call(box.querySelectorAll('button, input, summary, [tabindex="0"]'), function (e) {
      return !e.disabled && e.getClientRects().length;
    });
    var first = all[0], last = all[all.length - 1], at = document.activeElement;
    if (!first) { ev.preventDefault(); return; }
    if (ev.shiftKey && (at === first || all.indexOf(at) < 0)) { ev.preventDefault(); last.focus(); }
    else if (!ev.shiftKey && at === last) { ev.preventDefault(); first.focus(); }
  });
  window.addEventListener('pagehide', function () {
    if (!admin.token) return;
    postQuiet('/admin/mode', '{"enable":false}', true);
    endAdmin(false);
  });
}
