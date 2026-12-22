# Volundex 1.0.0 web interface · WCAG 2.2 AA gap assessment

Updated 22 December 2026. This is a gap assessment. No conformance determination has been made.

## 0. Current Windows candidate

`python tools/check_ui.py --exe build2/volundex.exe -v` exercises the embedded application in headless Edge.
The browser suite returned 248 passes with no failures, including the report and keyboard menu. The table shows CSS pixel heights for one completed scan with the default panels.
The same scripted run checked the document width, the contents scrollbar, column alignment, search width,
headings, numeric cells, dates and the target sizes of the visible controls in its sample.

| Viewport | Contents | Map |
|---|---:|---:|
| 2560×1440 | 901 | 750 |
| 1920×1080 | 541 | 390 |
| 1920×1000 | 461 | 310 |
| 1440×900 | 361 | 182 |
| 1366×768 | 271 | 320 |
| 1366×690 | 309 | 358 |
| 1280×800 | 303 | 352 |
| 1280×720 | 223 | 272 |
| 1024×700 | 203 | 252 |
| 960×540 | 280 | 365 |
| 764×429 | 169 | 254 |
| 666×521 | 261 | 346 |
| 640×400 | 282 | 255 |
| 480×800 | 502 | 211 |
| 320×640 | 314 | 223 |

An invalid path has one persistent localized message linked to the input. Narrow screens place notifications in the page flow.
The keyboard checks exercise Shift+F10 on a selected row, chart navigation, tree type-ahead, search, the column chooser, Help scrolling,
Tab wrap and Escape. The page uses a single set of age ranges. Below 861 px in a multi-pane window,
Details swaps the map for the inspector. At 665 px wide and below, the page scrolls vertically.
The column chooser is in the Contents header. Long paths can be abbreviated on screen.
The tests include a synthetic 8,000-character cell and a real one-file scan restored on reload.

**Limits.** Windows screen-reader output, voice control, physical high-contrast themes and a human keyboard-only
workflow remain unverified. Emulated forced colours, contrast preference and reduced motion cover only the browser.
The target scan excludes inline prose, checkboxes and radio inputs. It does not certify every interaction.
Raw service errors, paths and Windows account names may appear in the system or service language.
The checklist and observations in sections 1 onward are historical evidence from earlier builds.
Their earlier dimensions, defect counts and findings do not establish the status of this candidate.

## 1. How this was evaluated

| Method | Done | Notes |
|---|---|---|
| Source inspection | Yes | Every status cites a file and the named id/selector/function (line numbers drift and are not used). |
| Headless Chromium 158, 764×429 | Yes (14–16 Dec passes; post-pass measured in `the earlier UX review`, 18 Dec) | Real scan of a 143 MiB folder (770 files / 184 folders); first-paint, layout, accessibility tree approximations and keyboard controls checked. Post-17-December layout re-measured by the UX re-review at 764×429 (welcome inside its pane, contents viewport 156 px, treemap 442×137). |
| Headless Chromium 158, 1280×800 | Yes (14–16 Dec passes; post-pass measured in `the earlier UX review`, 18 Dec) | Baseline showed treemap sub-tile labels overprinting parent labels; fixed by the title-band change in `drawTreemap`. Post-fix layout inspected at 764×429; the same draw path is shared. Post-17-December layout re-measured at 1280×800 in the UX re-review. |
| Chromium DevTools Protocol `Accessibility.getFullAXTree` | Yes | Final pass: observed the Help dialog (only node exposed while the background is `inert`), scan `tablist`/`tab`/`tabpanel` with names, "Folder contents" `grid`, and polite `status` regions at 764×429; the language selector markup carries `aria-label="Language"` with five `<option lang=…>` entries (a native `<select>`, exposed as a combobox; the translated selector was not re-inspected through CDP in §10); treegrid/gridcell roles and the treemap `img` contract are asserted in source/`web/*` selftests. This is the same DOM accessibility tree Chromium hands to Windows UI Automation. |
| Contrast computation | Yes | Node script over the token palette and composited surfaces (see §3). |
| Screen reader (NVDA / JAWS / Narrator) | **No — UNVERIFIED** | No pass has been run with any assistive technology. The UIA story below documents what Windows UI Automation sees, not what a screen reader announced. |
| Windows UIA client (Inspect.exe / Accessibility Insights) | **No — UNVERIFIED** | `volundex.exe` hosts no native UIA provider; a UIA client inspects the browser window's UIA tree, which mirrors the DOM tree listed in §1.1. |
| Keyboard-only walkthrough in a desktop browser session | Partial | Behaviour exercised in headless Chromium; no human desktop session. |
| Zoom / 200 % text / Windows High Contrast / voice control | **Emulated only — UNVERIFIED for real HC/AT** | `@media (forced-colors: active)`, `@media (prefers-contrast: more)` and `color-scheme` exist in `web/styles.css`/`web/index.html` (added 17 December 2026) with a 24 px target floor (`--target-min`). The round-3 UX review (`the earlier UX review`, 18 Dec) emulated forced-colors and prefers-contrast and measured 200 % zoom as 640×400 at DSF2 — see §12. Real Windows High Contrast, real browser zoom and voice control remain untested. |
| Automated scanner (axe / Lighthouse) | No | No scan recorded for this release. |

### 1.1 UI Automation on Windows — use the accessibility tree via the browser

Volundex's UI is an HTML/CSS/canvas document served by `volundex serve` on loopback and rendered by the user's browser. It is **not** a native Win32/VCL window and `volundex.exe` ships no `UIAutomationCore` provider. On Windows, UI Automation reaches the page through the browser's own accessibility tree: Chromium (Chrome, Edge) maps the DOM/ARIA tree to IAccessible2 and UIA, so a UIA client (Narrator, Inspect.exe, Accessibility Insights for Windows, a screen reader) walking the browser window finds:

| UI | Role / accessible name a UIA client sees | Fallback / state |
|---|---|---|
| Folder tree | `treegrid` "Folder tree" → `row` → `gridcell`s (Name, Size, Share); each row carries `aria-level`, `aria-expanded`, `aria-selected`, `aria-rowindex`; cells carry `aria-colindex`; `aria-rowcount`/`aria-colcount` describe the virtualised set | Arrow/Enter/Space/Home/End/type-ahead in `treeKey`; `aria-activedescendant` tracks the row |
| Contents table | `grid` "Folder contents" → `row` → `gridcell`s with `aria-colindex`; header `row` with `columnheader`s and `aria-sort` | Same keyboard model (`tableKey`), Ctrl+C copies TSV |
| Treemap | Canvas `role="img"` with a dynamic name: mode + "focused on"/"selected" + tile name, size and share, or "Treemap of &lt;path&gt;, N blocks, total …"; `aria-describedby="tm-desc tm-alt"` joins the polite status sentence and the ordered `#tm-alt` text list (top 40 tiles: name — size (share) · path) | The canvas has no per-tile UIA children; `#tm-alt` is the text alternative, and arrows/Enter/Space/Esc drive the same tiles |
| Right-click menu | `menu` "Actions for &lt;name&gt;" → `menuitem`s; opens with Shift+F10 or the menu key on the selected row or chart tile | Arrow keys, Home/End; Escape and Tab close it and return focus |
| Question box | native modal `dialog` with `role="alertdialog"`, named by its question; focus starts on the safe answer | Tab stays inside, Escape means no |
| Help dialog | `dialog` with `aria-modal="true"`, name from `aria-labelledby="help-title"`, description from `aria-describedby="help-intro"`; Close button named; background `inert`; Tab trapped; Escape closes and restores focus | Keyboard-only modal path |
| Dock tabs | `tablist` "Analysis views" → `tab` with `aria-selected`, `aria-controls`, roving `tabindex`; panels `tabpanel` labelled by their tab | Left/Right arrows switch; Home/End not yet implemented |
| Scan tabs | `tablist` "Open scans" → `tab` with `aria-selected`, `aria-controls="scan-panel"`, accessible name "Scan &lt;name&gt; — &lt;path&gt; (state)"; close button "Close scan tab &lt;name&gt;"; workspace `tabpanel` labelled by the active tab | Left/Right/Home/End switch, Delete closes; close button is separately focusable |
| Status / progress | `progressbar` with `aria-valuenow`/`aria-valuetext`; `#scan-status`, `#toasts`, `#find-hint`, `#tm-desc`, filter summaries are polite `status` regions; `#banner` is `alert` | Announced at most 1/s during a scan. The folders and the chart that fill in meanwhile are not read out; the grid is `aria-busy` |

**How to inspect it yourself (no screen reader required):** open Chrome/Edge DevTools → **Elements → Accessibility** (or run `Accessibility.getFullAXTree` through CDP/Playwright) and read the computed role, name, description and states for the elements above. On Windows, Accessibility Insights for Windows or `Inspect.exe` attached to the browser window shows the same tree as UIA elements under the `Chrome_WidgetWin`/Edge window — there is no separate Volundex UIA tree. **No real screen reader (NVDA, JAWS, Narrator) has been run against this build; every screen-reader announcement claim is UNVERIFIED.** The ARIA contract itself is covered by the `web/*` selftests and by CDP tree inspection.

## 2. What changed in this pass (history)

- **App shell semantics:** added `role="group"` to the two toolbars/view options, export strip, treemap legend and welcome target list; `role="region"` on the recent-scans popover; `aria-label` on the first toolbar (`Search and view controls`). Added `aria-rowindex` to every virtualised tree and table row.
- **Icon-only / visible-label names:** pane toggles keep visible text labels (`Folders`, `Map`) at narrow widths instead of becoming glyph-only squares; both carry `aria-pressed` (synced with `aria-expanded`) and names that begin with their visible label. Theme and Reset-view accessible names were aligned with their visible text (2.5.3).
- **Skip link:** `Skip to scan results` → `#ct-grid` (already `tabindex="0"`).
- **Scan progress:** new `#scan-status` `role="status" aria-live="polite" aria-atomic="true"` region in `web/index.html`, fed by `announceScanStatus()` in `web/app.js` at most once per second and immediately on completion (`Scan complete: N files in M folders, …`).
- **Dialog:** `#help-modal` already had `role="dialog" aria-modal="true"`; now every other `<body>` child is marked `inert` while open, Tab focus is confirmed inside the dialog and returned to the opener, and Escape still closes (`showHelp()` and the trap in `wireEvents`, `web/app.js`).
- **Treemap canvas:** `aria-label` now names the focused/selected tile plus size and share, or the chart summary with usage instructions; updated on arrow navigation and on Space/click selection (`tmSpeak`, `updateTmAlt`, `tmPickWord`).
- **Treemap first paint:** `loadTreemap` draws synchronously when the `/tree` response arrives; `scheduleTreemap` has a 60 ms timer fallback when `requestAnimationFrame` is paused (hidden tab / headless capture); zero-size layouts retry a bounded six times. Measured at 764×429 with the tab **hidden**: `0 tiles` → `3 tiles` within ~0.7 s with no resize event (previously stayed `0 tiles` until a synthetic resize). When visible the chart draws in the same paint as the table.
- **Treemap labels:** subdivided parent tiles reserve a 15 px/30 px title band so parent and child labels never overprint; labels are drawn only when an 18 px-tall row fits; long names ellipsize with `…`; tiny tiles are unlabelled but keep the hover tooltip and `#tm-alt` text list. The PNG export moved from an overlay on the canvas to the legend row so it cannot cover the top-right tile label (observed covering `build2…` at 764×429).
- **Narrow layout:** at ≤ 900 px the Contents header wraps instead of clipping the breadcrumb/count (measured 316 px client / 316 px scroll after; previously 316 / 354). The topbar padding/gaps were tightened (65 px tall at 764×429; `scrollWidth == clientWidth == 764`, no horizontal overflow). At 764 px the right pane is the default visible pane (`split no-left`), with the visible `Map` toggle one click away.
- **Contrast:** new `--ctl-border` token for interactive control boundaries and a stronger `--tm-other-line`; ratios in §3.
- **Reduced motion:** existing CSS block plus JS `reducedMotion()` guard on treemap zoom; no new animation was added.

**17 December 2026 web pass and 18 December hardening pass (re-measured in the independent UX re-review, `the earlier UX review`):** the 17 December pass added `color-scheme: dark`/`light` plus `<meta name="color-scheme">`, `@media (prefers-contrast: more)` token overrides, `@media (forced-colors: active)` system-colour rules, a 24 px minimum target floor (`--target-min: 24px`) on compact controls, `.input:focus-visible`, the `/` shortcut that focuses find (and a title hint for it on `#find-q`), and `#find-hint` as a polite status region. The 18 December hardening pass made the welcome scrollable, added the 520 px-height layout rescue, 12 px clipped gutter tracks, `--fs-micro: 11px`, `aria-invalid` + `#scan-path-err` (`role="alert"`) error association cleared on input, the History/Schedules dock tab and the 810-key × 5-locale i18n table. The UX re-review measured 764×429 after the pass (welcome headline inside its pane, contents viewport 156 px vs 74, treemap 442×137 vs 76, inspector 68 px with actions visible, `documentElement.scrollWidth == 764`) and 1280×800. None of it has an AT pass; forced-colors/prefers-contrast, 200 % zoom and 320 px reflow were measured by the round-3 review (`the earlier UX review`) and are recorded in §12.

## 3. Contrast — measured before / after

Method: WCAG 2.x relative-luminance formula in Node (`(L1+0.05)/(L2+0.05)`), over the actual token pairs and composited selection/banner backgrounds. AA needs **4.5:1** for normal text (current type scale: 11 px micro floor `--fs-micro`, 13 px body `--fs-body`, 30 px rows `--row-h`; compact density rows 24 px) and **3:1** for non-text UI boundaries (1.4.11). The `prefers-contrast: more` overrides added on 17 December 2026 were measured by the round-3 UX review (`the earlier UX review`, §12): tokens pass, but the intended 3 px focus-ring width does not apply (measured 2 px).

### 3.1 Failures fixed

| Pair | Before | After |
|---|---|---|
| Control border on `--panel`, dark (`#222c38` → `#5d6c7b` on `#0e1217`) | 1.33:1 | **3.49:1** |
| Control border on `--panel-2`, dark | 1.28:1 | **3.37:1** |
| Control border on `--panel-3`, dark | 1.19:1 | **3.12:1** |
| Control border on `--panel`, light (`#d3dbe4` → `#7b8896` on `#ffffff`) | 1.40:1 | **3.62:1** |
| Control border on `--panel-2`, light | 1.32:1 | **3.43:1** |
| Control border on `--panel-3`, light | 1.19:1 | **3.08:1** |
| “Other” tile dashed outline, dark (`#3d4a58` → `#6b7b8a` on `#202a35`) | 1.61:1 | **3.34:1** |
| “Other” tile dashed outline, light (`#b3bfcc` → `#74818f` on `#dbe2ea`) | 1.43:1 | **3.05:1** |

`--ctl-border` is applied to `.input`, `.btn`, checkbox, `.seg`/`.seg-btn`, `.ptag`, `.hist-btn`, `.hl-chip`, `.tm-export`, `#ct-copy`, `.chipbtn`, `.conn`, popovers and hover borders of text buttons; decorative separators keep the lighter `--border`.

### 3.2 Text and semantic colours (unchanged, now audited)

Every text token clears 4.5:1 on all four surfaces (`--bg`, `--panel`, `--panel-2`, `--panel-3`) in both themes. Lowest measured values:

| Token | Dark (worst surface) | Light (worst surface) |
|---|---|---|
| `--text` | 13.46:1 (`panel-3`) | 15.21:1 (`panel-3`) |
| `--muted` | 7.94:1 | 6.88:1 |
| `--dim` | 5.93:1 | 5.46:1 |
| `--accent` (links) | 5.89:1 | 5.63:1 |
| `--ok` | 7.44:1 | 5.97:1 |
| `--warn` (warning orange) | 8.12:1 | 6.17:1 |
| `--err` | 6.75:1 | 5.95:1 |
| `--focus` ring | 9.55:1 | 6.16:1 |
| Diff up/down/flat | 9.01 / 10.52 / 5.93:1 | 7.81 / 7.09 / 5.46:1 |
| Highlight compress/long | 7.57 / 8.22:1 | 6.78 / 7.81:1 |
| Selected-row tints (`--dim` / `--warn` / `--err`) | 4.90 / 6.71 / 5.57:1 | 5.26 / 5.94 / 5.73:1 |
| Error banner (`--text` / `--err` on the 10 % err tint) | 12.66 / 6.35:1 | 14.39 / 5.63:1 |
| Accent button ink on accent | 6.69:1 | 6.61:1 |

**Treemap size heatmap:** the eight hue tokens at the theme lightness give a worst label contrast of 4.68:1 (dark, l=37 %) and 5.95:1 (light, l=67 %) before adjustment; `tileFill()` then shifts lightness until the painted ink clears **4.8:1**, including the cushion highlight composite. Labels use `--tm-label` / `--tm-label-dim` (rgba white 0.98/0.93 dark; rgba near-black 0.98/0.92 light). Verified by computation, not by a pixel sampler.

## 4. WCAG 2.2 A / AA checklist

Status: **Met** = implementation present and exercised/measured as noted; **Partial** = present with a named gap; **N/A** = no such content. Where assistive technology behaviour matters the entry is additionally marked **UNVERIFIED (AT)**.

| # | Criterion | Level | Status | Evidence |
|---|---|---|---|---|
| 1.1.1 | Non-text content | A | Met (AT UNVERIFIED) | Treemap canvas (`#treemap`) `role="img"` + dynamic `aria-label` describing focused/selected tile or summary (`tmSpeak`/`updateTmAlt` in `web/app.js`); `aria-describedby="tm-desc tm-alt"` live description and `#tm-alt` text list of top tiles; decorative SVGs/dots `aria-hidden`. |
| 1.2.1–1.2.5 | Audio / video | A/AA | N/A | No `<audio>`, `<video>` or `<track>` in the bundle. |
| 1.3.1 | Info and relationships | A | Met | Landmarks (`header`, labelled `main`/sections/`nav`/`aside`), labelled groups on every toolbar/legend/export strip; treegrid columns/rows/gridcells/level/expanded/selected (`makeTreeRow`/`fillTreeRow`); real `<table>` with `<th scope="col">` in the dock; `role="dialog"` labelled by `#help-title`. |
| 1.3.2 | Meaningful sequence | A | Met | DOM order = visual order; no positive `tabindex` anywhere (audited live: `posTab: []`). |
| 1.3.3 | Sensory characteristics | A | Met | Instructions name controls by label (“Options”, “Scans”, “Map”), not by position/colour only. |
| 1.3.4 | Orientation | AA | N/A | Desktop loopback UI; no orientation lock. |
| 1.3.5 | Identify input purpose | AA | N/A | No personal-data autofill fields. |
| 1.4.1 | Use of colour | A | Met | Scan state = dot + word (`#conn-text`, recent list prints `done`/`running`/`error`); diff cells carry `+`/`-` and words; highlight rules also use weight/underline; treemap hues backed by labels, legend, tooltip and text alt. |
| 1.4.3 | Contrast (minimum) | AA | Met | All text tokens ≥ 5.46:1 on every surface; `--warn` 8.12:1 dark / 6.17:1 light; treemap label fill enforced ≥ 4.8:1 (§3.2). |
| 1.4.4 | Resize text | AA | Partial | Viewport has no `user-scalable=no`, but the layout is fixed-pixel. The round-3 review measured 200 % zoom as 640×400 at DSF2 (`the earlier UX review`, §12): the workspace holds (no non-table overflow) but the welcome clips (220 px pane vs 368 px content). |
| 1.4.5 | Images of text | AA | Met | Text is HTML/canvas text drawn from font tokens; no raster text. |
| 1.4.10 | Reflow | AA | Partial | At 764×429 the layout reflows without horizontal scroll (`scrollWidth 764 == clientWidth 764`); full 320 CSS px reflow is not provided by this desktop console. Narrow-height usability was poor before the 17 December pass (clipped welcome, ~74 px table viewport, ~76 px treemap — `the earlier UX review` P1-1); after the 17–18 December passes the independent UX re-review measured 764×429: welcome inside its pane, contents viewport 156 px, treemap 442×137, inspector 68 px with actions visible, no horizontal scroll (`the earlier UX review`). Full 320 px reflow fails in the round-3 measurement: at 320×640 a 721 px layout is clipped inside `.app { overflow:hidden }` (topbar 626–712 px scroll, treemap 88×4 px, inspector 88 px wide) — `the earlier UX review`, §12. |
| 1.4.11 | Non-text contrast | AA | Met | Control boundaries 3.08–3.62:1 after `--ctl-border`; `--tm-other-line` 3.34/3.05:1; focus ring 9.55/6.16:1; checkbox tick uses `--accent-ink` on accent (6.69/6.61:1). |
| 1.4.12 | Text spacing | AA | **UNVERIFIED** | No text-spacing override test was run; fixed heights on 20–26 px controls may clip if users force line-height/letter-spacing. |
| 1.4.13 | Content on hover/focus | AA | Partial | Rich tooltip is hover/focus-triggered, hides on scroll/leave and on Escape (global key handler in `wireEvents`, `web/app.js`); it follows the pointer/focus and is clamped to the viewport, but it has no close button and can cover neighbouring blocks until the pointer moves or Escape is pressed. Error banner is dismissible. |
| 2.1.1 | Keyboard | A | Met | Tree grid arrows/Enter/Space/Home/End/type-ahead (`treeKey`); table grid arrows/Enter/Space/Ctrl+C (`tableKey`); treemap arrows/Enter/Space/Esc (`tmKey`); tabs arrow keys; sortable headers Enter/Space; separators arrows/Home/End (`wireGutter`); dialog Esc. |
| 2.1.2 | No keyboard trap | A | Met | No traps; the modal intentionally traps Tab inside the dialog and Escape closes it, returning focus to Help. |
| 2.1.4 | Character key shortcuts | A | Met | Single-letter type-ahead exists only while the tree grid is focused (2.1.4 exception); the global `/` shortcut has an off switch in Help (`#opt-shortcuts`, persisted `volundex.shortcuts`) that also removes `aria-keyshortcuts`. |
| 2.2.1 | Timing adjustable | A | N/A | No time-limited content. |
| 2.2.2 | Pause, stop, hide | A | Partial | Stop cancels the scan; progress announcements are throttled to 1/s; no separate pause control for live counters. |
| 2.3.1 | Three flashes | A | Met | No flashing content; pulse/spin/shimmer animations are slow; reduced-motion block collapses them. |
| 2.4.1 | Bypass blocks | A | Met | `a.skip-link` → `#ct-grid` is the first focusable element in `web/index.html`; the `a.skip-link` rule in `web/styles.css` makes it visible on focus. |
| 2.4.2 | Page titled | A | Met | `<title>Volundex — disk space intelligence</title>` in the head of `web/index.html`. |
| 2.4.3 | Focus order | A | Met | Skip link → topbar → pane headers/toolbars → tree grid → table → dock tabs/panels → status; no positive tabindex. |
| 2.4.4 | Link purpose | A | Met | Export links have visible text plus `aria-label="Export the whole scan as CSV"` etc.; breadcrumb buttons carry folder names. |
| 2.4.5 | Multiple ways | AA | N/A | Single-page application for one scan at a time. |
| 2.4.6 | Headings and labels | A | Met | Visible pane headings, `label`/`aria-label` on every input and select (live audit: no unlabelled inputs). |
| 2.4.7 | Focus visible | AA | Met | Global `:focus-visible` rule (2 px `--focus` outline) in `web/styles.css`; containers/tabs/gutters/treemap have their own inset rings; measured focus/target ≥ 6.16:1. |
| 2.4.10 | Section headings | AA | Met | `h1` welcome, `h2` per pane, `h3` in the dialog; landmark regions labelled. |
| 2.4.11 | Focus not obscured (2.2) | AA | **UNVERIFIED** | Sticky table header and dock could obscure a focused row when scrolled; not measured. |
| 2.5.1 | Pointer gestures | A | N/A | No path/multipoint gestures. |
| 2.5.2 | Pointer cancellation | A | Met | Activation is on `click`; pane/gutter dragging has keyboard arrows/Home/End alternatives. |
| 2.5.3 | Label in name | A | Met | Accessible names include visible labels: `Folders: …`, `Map: …`, `Reset view layout…`, `Colour theme: Auto (follow system)` / `Dark` / `Light`, `Row density: compact`, `Export the whole scan as CSV`, `Export the treemap as a PNG image`. |
| 2.5.4 | Motion actuation | A | N/A | No device-motion response. |
| 2.5.7 | Dragging movements (2.2) | AA | Met | Splitter/dock gutters are keyboard operable (`wireGutter`: arrows, Home, End) and persist values. |
| 2.5.8 | Target size minimum (2.2) | AA | Partial | Tabs 24 px, primary buttons 26 px; a 24 px minimum target floor (`--target-min: 24px`) was added to compact controls on 17 December 2026, and the independent review sampled 0 buttons/links under 24 px in its sampled views, but a full re-measure across all views and zoom is pending. |
| 3.1.1 | Language of page | A | Met | `<html lang="en">`. |
| 3.1.2 | Language of parts | AA | N/A | No mixed-language passages. |
| 3.2.1 | On focus | A | Met | Focus never opens panels or submits; tabs switch on activation. |
| 3.2.2 | On input | A | Met | Inputs act on change/Enter; no unexpected context change. |
| 3.2.3 | Consistent navigation | AA | Met | Topbar, toolbar, dock tabs keep the same relative order in every view. |
| 3.2.4 | Consistent identification | AA | Met | Same labels/roles across views (pane toggles, export strip, dock tabs). |
| 3.2.6 | Consistent help (2.2) | A | Met | Help button is always in the topbar, same position, `aria-haspopup="dialog"`. |
| 3.3.1 | Error identification | A | Partial | Implemented for the scan path and filter inputs: `setFieldError()` sets `aria-invalid` + `aria-describedby` to an inline persistent `role="alert"` field error (`#scan-path-err`; e.g. “Enter a folder or volume path”), cleared on input (`web/app.js`; live-verified in `the earlier UX review` P1-5). Toast/server errors remain in the `role="alert"` banner and are not tied to a field, and no AT pass has been run — stays Partial. |
| 3.3.2 | Labels or instructions | A | Met | Visible labels or `aria-label` on every control; placeholders/titles explain formats. |
| 3.3.3 | Error suggestion | AA | Partial | Messages state cause and remedy in prose (“Enter a folder or volume path”, “Start a new scan, or pick another one…”); the scan-path message is now tied to the field via `#scan-path-err` (`role="alert"` + `aria-describedby`/`aria-invalid`), but toast/server errors remain outside the field, not every field has an inline remedy, and no AT pass has been run — stays Partial. |
| 3.3.7 | Redundant entry (2.2) | A | Met | Last scan path and view preferences persist in `localStorage`; fields are pre-filled. |
| 3.3.8 | Accessible authentication (2.2) | AA | N/A | No login/authentication form; the loopback token is carried by the URL/cookie. |
| 4.1.2 | Name, role, value | A | Met (AT UNVERIFIED) | Buttons/inputs/tabs/treegrid/table/dialog carry names, roles and states; `aria-sort` updated in `updateSortHeaders`; `aria-expanded` on tree rows and disclosure buttons; `aria-pressed` on toggles and pane buttons; separators expose `aria-valuenow/min/max`. |
| 4.1.3 | Status messages | AA | Met (AT UNVERIFIED) | `#scan-status` polite live region for scan progress/completion; `#toasts` role=status; `#banner` role=alert; `#flt-summary`/`#delta-note`/`#xp-status` polite status; `#tm-desc` polite status announces treemap focus; `#find-hint` is a polite status region (added 17 December 2026). |

### Summary

Recounted by script from the 50 checklist rows on 2026-12-18 (2.1.4 moved to Met on 2026-12-18 after the `/` off switch): 32 Met-marked (29 `Met` + 3 `Met (AT UNVERIFIED)`) / 7 Partial / 9 N/A / 2 UNVERIFIED.

| Status | Count |
|---|---|
| Met | 29 |
| Met (AT UNVERIFIED) | 3 |
| Met-marked (total) | 32 |
| Partial | 7 (1.4.4, 1.4.10, 1.4.13, 2.2.2, 2.5.8, 3.3.1, 3.3.3) |
| N/A | 9 |
| UNVERIFIED (measurement, not AT) | 2 (1.4.12, 2.4.11) |
| **Total rows** | **50** |

**Verdict: Not conformant: 7 AA criteria are Partial; no assistive-technology pass has been run.** The seven are 1.4.4, 1.4.10, 1.4.13, 2.2.2, 2.5.8, 3.3.1 and 3.3.3 — 2.2.2 and 3.3.1 are Level A, which AA also requires — and 1.4.12 and 2.4.11 are additionally UNVERIFIED. Three Met-marked rows (1.1.1, 4.1.2, 4.1.3) are marked AT UNVERIFIED.

## 5. Treemap first paint — measurement (history)

- **Before:** at 764×429 in a tab whose `requestAnimationFrame` was paused, `#treemap._tmTiles` stayed `0`, `#tm-meta` read `0 tiles · 138 MiB`, and `#tm-empty` stayed `Laying out the treemap…`. A synthetic `resize` was needed to draw. Baseline at 1280×800 also showed sub-tile labels overprinting the parent label.
- **After:** the same hidden-tab run showed `tiles: 3` and `meta: 3 tiles · 15 grouped · 143 MiB` about 0.7 s after the scan finished, with no resize event; once visible, the treemap and table rendered together (`5 tiles`, `11 rows`; `#tm-empty` hidden). Cause fixed by synchronous draw in `loadTreemap` plus the timer fallback in `scheduleTreemap`.
- **Label clipping:** labels now ellipsize to the tile width; only tiles ≥ 46×18 px get a label; subdivided tiles reserve a title band; the PNG overlay moved to the legend row. In the 764×429 crop after the change no label overlap or garbling remained; the PNG relocation itself was not re-captured in the browser after the final build (code change only).

*(Measured before the 17 December 2026 web pass; the post-pass layout was re-measured in `the earlier UX review`, but this hidden-tab first-paint test was not re-run.)*

## 6. Known gaps (ordered)

1. **Screen-reader pass** — nothing in 4.1.2/4.1.3/1.1.1 is confirmed by NVDA/JAWS/Narrator or Inspect.exe. The treegrid uses `aria-activedescendant`; this needs real AT verification. The DOM accessibility tree and the browser UIA story are documented in §1.1 and covered by the `web/*` selftests, not by AT.
2. **Target size** — a 24 px minimum target floor (`--target-min`) landed on 17 December 2026 and the review sampled 0 controls under 24 px, but a full re-measure across views and zoom is pending (2.5.8 stays Partial).
3. **Error association** — implemented for the scan path and filter fields: `setFieldError()` sets `aria-invalid`/`aria-describedby` with inline `#scan-path-err` (`role="alert"`, cleared on input) and `#find-hint` is `role="status" aria-live="polite"` (live-verified in `the earlier UX review` P1-5). Remaining gap: toast/server errors are still not field-associated, not every field has an inline remedy, and no AT pass has been run (3.3.1/3.3.3 stay Partial).
4. **Reflow / zoom** — 320 px and 200 % text fail in the round-3 measurement (1.4.4/1.4.10; see §12). At 320×640 the app clips a 721 px layout (controls off-canvas, treemap 88×4 px, inspector 88 px wide); at 200 % zoom (emulated 640×400 at DSF2) the workspace holds but the welcome clips. At 764×429 the document still reflows without horizontal scroll: the pre-17-December layout clipped the welcome headline and left a very short treemap/inspector (`the earlier UX review` P1-1), and after the 17–18 December passes the UX re-review measured the welcome inside its pane, contents viewport 156 px, treemap 442×137 and inspector 68 px (`the earlier UX review`).
5. **Forced colors / contrast modes** — `@media (forced-colors: active)` and `@media (prefers-contrast: more)` exist in `web/styles.css` (added 17 December 2026), alongside `color-scheme`. The round-3 review emulated both (`the earlier UX review`, §12): forced-colors mostly passes except the active scan tab is invisible (R3-2), and prefers-contrast tokens pass but the 3 px focus ring does not apply (2 px measured, R3-5). Real Windows High Contrast remains UNVERIFIED.
6. **Post-pass re-measure** — the 17–18 December changes were re-measured at 764×429 and 1280×800 in `the earlier UX review` (layout, welcome scroll, 156 px contents, 442×137 treemap, 68 px inspector, 810-key i18n). The round-3 review (`the earlier UX review`, §12) measured emulated forced-colors/prefers-contrast, emulated 200 % zoom and 320×640 reflow; real Windows High Contrast and a real browser zoom/AT pass remain unverified.

## 7. Reporting a barrier

Open an issue with the browser and version, assistive technology and version if any, the view, and what you expected. Accessibility reports are ordinary defects; if you believe the barrier is also a security problem, use the private route in [SECURITY.md](../SECURITY.md).

## 8. Demo-polish follow-up — measured 14 December 2026 (history)

A visual QA pass on screenshots of the built binary found five layout defects at 1280×800 and 764×429. Fixes were CSS/JS only (`web/styles.css`, `web/app.js`); roles, names, `:focus-visible`, reduced-motion and the contrast tokens from §3 are unchanged.

| Defect | Change | Measured result (headless Chromium 158, real scan of `src/`) |
|---|---|---|
| Top KPI cluster ran together (`2.10 MiB1331`) | `.live` / `.live-item` no longer shrink (`flex: 0 0 auto`, `min-width: 44px`); labels stay visible at every width; less-critical cells drop earlier (`≤1500` engine/elapsed, `≤1320` Files/s, `≤980` Folders) and the topbar wraps below 1220 px so the scan bar gets its own row. | 1280×800: visible cells `connected`, `Files 77`, `Folders 0`, `Size 2.16 MiB`, then view options; every cell `scrollWidth == clientWidth`, 10–12 px gaps. 764×429: `connected`, `Files 77`, `Size 2.16 MiB`, view options, 8 px gaps, no clipping. |
| Top path field hard-clipped | `.path-input { overflow:hidden; text-overflow:ellipsis; white-space:nowrap }`; `syncPathTitle()` mirrors the full value into `title` on boot, typing, chips and scan start. | 1280×800: field 194 px client / 286 px scroll, `text-overflow: ellipsis`, title `C:\work\volundex\src — folder or volume to scan`. 764×429: full path fits (481/481). |
| Treemap only 442×204 and labels truncated (`report.c…`) | Default right pane grows at ≥1100 px (`defaultRightWidth()` = 44vw, cap 580 px) with the same default in `resetView()`; inspector capped at 38% of the pane and dock default 196 → 176 px; tile labels use 3 px padding under 72 px wide and `fitTileName()` falls back to the filename stem without extension before ellipsizing (rich tooltip and `#tm-alt` keep the full name). | 1280×800: right pane 563 px, `#tm-wrap`/`#treemap` 563×251 (was 442×204); `#tm-meta` `14 tiles · 51 grouped · 2.16 MiB` (was `5 tiles · 60 grouped`), meta 206/206 px not truncated. 764×429: right pane 442 px, canvas 442×114 (was 101), meta ellipsizes with its full `title`. |
| Toasts covered the Inspector's action row at 764×429 | `.toasts` moved to `left: 12px; bottom: 32px`, `max-width: min(380px, 38vw)`, long text wraps (`overflow-wrap:anywhere`). | 764×429: toast box x 12–302, y 346–397; `#insp-open` x 332–423, y 338–361 — intersection `false`. 1280×800: toast x 12–383, clear of the pane at x 717. |
| Status bar crushed its items | `.sb` is a block flex item (`text-overflow` now applies); counters are fixed-width, only `#st-scope` (≤42%) and `.sb.sel` (≤38%) shrink with ellipsis; gap 6 px at ≤980. | 764×429: every cell except `#status-sel` is full width (`scrollWidth == clientWidth`); `#status-sel` 283/329 px with ellipsis; no overlap. 1280×800: all cells full width. |
| Left tree path / `TREEMAP C:\User…` header truncated | `.mini-crumb .cseg` gained `min-width:0` so its existing `text-overflow:ellipsis` applies; tree row `.tlabel` already ellipsized and carries the full path in `title`. On ≥1100 the treemap meta keeps its full width and the crumb ellipsizes (full path in `title`). | 1280×800: crumb 51/262 px with ellipsis and title `C:\work\volundex\src — treemap root`; tree row 114/228 px with title = full path. 764×429: crumb 56/262 px ellipsized, header `scrollWidth == clientWidth`. |

**764×429 reflow after the 17–18 December passes:** the document still reflows without horizontal scroll (`documentElement.scrollWidth == clientWidth`), and the independent UX re-review measured the updated layout at 764×429: welcome headline inside its pane (`.welcome` scrollable), contents viewport 156 px (was 74), treemap 442×137 (was 76), inspector 68 px with actions visible, dock 29 px collapsed (`the earlier UX review` P1-1). Before the pass, 764×429 clipped the welcome headline above the pane and left the contents viewport about 74 px tall and the treemap about 76 px (see `the earlier UX review` P1-1). Still no AT pass.

**Not re-verified in this follow-up:** screen-reader behaviour (still UNVERIFIED as in §1), zoom/forced-colors, and a visual-model read of the new screenshots (the image-analysis service timed out; the numbers above are DOM geometry from the real browser session). `volundex selftest` after the rebuild: 960 PASS / 0 FAIL at that point (later passes brought the suite to 1087; see §10).

## 9. Web-side parity pass — 14 December 2026 (history)

Three parity rows closed on the web side and four layout defects fixed; measured in the rebuilt binary served by `volundex serve --port 8866 --no-token`, real scan of `C:\work\volundex\src`.

**Parity rows**

- **Treemap, 3D (Partial → Implemented).** `#tm-mode-cushion` is a real mode button (`aria-pressed`) beside Iso; Cushion paints every tile as a dome lit from the top-left in one downsampled canvas pass, with a per-tile bevel scaled by hierarchy depth (`CUSH_DEPTH_MUL = [1, 0.64]` for depth 0/1), and `tileFill()` checks label contrast against the highlight composite. Iso is unchanged. Verified in Chromium: mode persisted, `aria-pressed` exclusive, `#tm-meta`/legend/aria-label switch to "Cushioned treemap", nested tiles (depth 1) present in the rect list on `installer/`, no dependencies.
- **Several scans open at once (Partial → Implemented).** New `#scan-tabs-bar` / `#scan-tabs` (`role="tablist"`) above the workspace; each open scan is a `role="tab"` with `aria-controls="scan-panel"`, `aria-selected` and roving `tabindex`; the workspace is `role="tabpanel"` labelled by the active tab. Starting a second scan keeps the first tab; ArrowLeft/Right/Home/End switch, Delete or the × close button closes; closing the active tab switches to a neighbour, closing the last returns to the welcome screen. The page stores only ids/names/paths/states (16-tab cap), reloading the active scan from `/api/v1/scans/{id}`; the service keeps the scan after a tab closes. Measured: 2 tabs after scanning `src` + `web`, ArrowLeft switched back to `src` (77 files), closing active left 1 tab on `web`.
- **Accessibility (UI Automation) (Partial → Implemented).** Added §1.1 (what Windows UI Automation sees via the browser), `aria-describedby="tm-desc tm-alt"` on the canvas with a labelled `#tm-alt` list, scan-tab roles/names, Help dialog `aria-describedby="help-intro"`, and `aria-colindex` on tree/table gridcells. Real screen-reader testing remains UNVERIFIED.

**Defects — measured before / after**

| Defect | Before (Chromium, rebuilt parent build) | After |
|---|---|---|
| Top path hard-clips | `#scan-path` 194 px client / 286 px scroll, no ellipsis or fade; title carried the path | `.path-mirror` overlays the field when `.pathwrap.clipped` and blurred, showing real ellipsis (`mirror` 210 px client / 297 px scroll, `text-overflow: ellipsis`); on focus the mirror hides so the value is editable; title + aria-label carry the full path. At 764 the path fits (481/481, no mirror). |
| Treemap header overflows | 1280×800 (pane 442): `#tm-mode-pie` right 1298.3 vs pane right 1280 → **18.3 px overflow**, `Up` right 1335.8; 764×429 fresh (pane 442): same 18.3 px overflow | `.tm-seg` padding 7→5 px, header gap 8→6, crumb shrinks first, meta ellipsizes (`flex: 0 1 auto`), container-query wrap below 330 px. 1280×800: pane 563, `hd` 563/563, pie right 1237.5, Up right 1273.0 → **no overflow**; 764×429: pane 442, `hd` 442/442, pie right 721.5, Up right 757.0 → **no overflow**; document `scrollWidth == clientWidth == 764`. |
| Colour legend note truncates | 1280×800 pane 563: note 310 px client / 321 px scroll with `text-overflow: ellipsis`, visible `… gr…`; 764: 189/321 | `.tml-note` wraps (`white-space: normal; overflow-wrap: anywhere`), notes shortened; 1280: 310/310, one line, full text; 764: 189/189, full text (default flat note now one line after shortening: "hue = size rank · grey = too small"; other modes wrap as needed). |
| Inspector SHARE OF SCAN / FILES look empty | 1280×800 pane 563: Inspector 186.6 px, scroll viewport 115 px; values existed (`100.0%`, `77`) but the second kv row was clipped at the pane fold (labels half-visible, values invisible) | Inspector cap 38%→44%, compact padding, `.kv` auto-fit `minmax(150px, 1fr)` (3 columns × 2 rows at 1280). 1280×800: share cell bottom 472.9, files cell bottom 516.2, scroll viewport 386.4–519 → both **visible** (also added title tooltips and root fallbacks). At 764×429 the inspector is 120 px (48 px scroll) and still scrolls; values are populated but below the fold. |

**Selftests added at the time (replaced by `tools/check_ui.py`):** `web/cushion-mode`, `web/scan-tabs`, `web/scan-tabs-aria`, `web/uia-story`, `web/path-mirror`, `web/tm-header-fit`, `web/legend-wrap`, `web/inspector-values`, `web/treegrid-colindex`. Final build at that pass: `volundex selftest` **1077 PASS / 0 FAIL** (the 9 web checks were new in that pass; later i18n checks brought the total to 1087, see §10).

**Not verified at that pass:** real screen reader (UNVERIFIED), Windows UIA client (Inspect.exe) session (UNVERIFIED), 764×429 Inspector rows without scrolling (not fit; scrolls by design).

## 10. Language selector and localisation — 15 December 2026 (history)

The web chrome now ships with **5 interface locales** (en, nl, de, fr, es) via a single string table in `web/app.js` (855 translation entries × 5 locales as of 22 December 2026; every key holds all five locales and the `web/i18n-table` selftest enforces key parity and no duplicates) plus a topbar language selector:

- **Control:** `<select id="lang-select" aria-label="Language" data-i18n-aria="language" data-i18n-title="language-title" title="Interface language">` with five `<option value="…" lang="…">` entries. It sits in the header beside the density/theme controls.
- **Behaviour:** choice persists in `localStorage['volundex.lang']`; initial default is `navigator.language` for nl/de/fr/es (English otherwise); changing it updates `<html lang>` and re-applies strings live through `[data-i18n]`, `[data-i18n-aria]`, `[data-i18n-title]`, `[data-i18n-ph]`, and script-written strings through `xlate()`/`xlatef()`. Reachable aria-labels/titles/placeholders are translated (including the treemap canvas aria-label and scan-tab labels).
- **What is translated:** topbar, scan options, pane headers, buttons, table/dock column headings, status-bar words, empty states, inspector labels, treemap view names/legend/canvas aria-labels, and — since the 18 December hardening pass — tooltips, toasts, dynamic titles, counts/footer prose and all 8 dock panels (855 translation entries × 5 locales as of 22 December 2026; static bindings `[data-i18n]`/`[data-i18n-aria|-title|-ph]` plus script-written strings through `xlate()`/`xlatef()`).
- **What is not translated (honest scope):** server-generated messages and the CLI remain English (the Help pages are translated since 21 December). The round-3 review found a small tail still in English (scan-tab state `done`/`running`/`cancelled`/`error` in the visible label/title/aria, the hidden `#xp-status` default title, and one owner plural — R3-6; see §12). TreeSize's other 19 locales are not shipped. The row remains **Partial** in the capability matrix.
- **Selftests (`web/i18n-*`, 3 checks):** `web/i18n-selector` (selector + persisted locale + `<html lang>` + navigator default), `web/i18n-table` (key parity across the five locales, no duplicates), `web/i18n-bindings` (every `data-i18n*` reference in markup and `xlate`/`xlatef` call resolves; observed 305 markup refs, 126 script refs, missing 0). Web group is now **12 checks**; full suite at that point 1,087 passing checks (0 failures) (2026-12-15, `build-cli/volundex.exe`).
- **Accessibility status:** the selector has an explicit `aria-label`, a translated label/title, native `<select>` keyboard behaviour and `lang` attributes on options (from source/markup inspection; CDP tree not re-run this pass). **No screen-reader pass has been run with the translated UI (UNVERIFIED)**; the ARIA contract is covered by selftests and source checks, not by AT.

## 11. Final UX truncation polish — 16 December 2026 (history)

Real Chromium pass against `build-cli/volundex.exe serve --port 8874 --no-token` (fresh `localStorage`, scan of `C:\work\volundex\src`, typed into `#scan-path` and submitted with Enter), measured at **1280×800** and **764×429** with CDP device metrics.

| Residual defect | Before (measured) | After (measured) |
|---|---|---|
| Top path field hard-clipped after Enter | Enter left focus in `#scan-path` (`:focus-within`), so the `.path-mirror` was `display: none` and the focused input hard-clipped (1280: input 122 client / 286 scroll, mirror none, active scan-path). | `startScan()` blurs `#scan-path` on submit. 1280: active `BODY`, wrapper `pathwrap clipped`, input 122/286, mirror 138 px client / 297 scroll, `display: block`, `text-overflow: ellipsis`, opacity 1, title `C:\work\volundex\src — Folder or volume to scan`. Focus to edit: mirror `none`, input colour `rgb(223,231,240)`, `setSelectionRange(0,5)` returns `[0,5]`; blur restores mirror. 764: path fits (481/481, mirror none). |
| Topbar scanbar overflowed into the connection pill at 1280 | scanbar 365 client / 389 scroll (`Scans` overlapped live cluster by ~10 px). | KPI gap 6 px at 1100–1320 px: scanbar **389/389**, no overlap; all KPI labels kept. |
| Treemap subtitle squeezed/truncated | 1280 fresh pane 563: meta 200 px with sw≈200 and visible `2.45 M…`; 1280 after narrow state / 764 pane 442: meta 167/200 (`9 tiles · 56 grouped · 2.45 M…`), crumb 0 px. | `#tm-meta` takes its own row (`flex: 0 0 100%; order: 10`). 1280: header 563/563, meta 548/548 full text, crumb 140 px, no overlap with `.tm-seg`/`Up`. 764: header 442/442, meta 427/427 full text, crumb 140 px, no overlap. |
| Contents header path/count crushed at 1280 | 403 px centre pane: header 403 client / 425 scroll; `#crumb` 2 px, `#ct-count` 0 px; exports overflowed by ~12 px. | `.pane-centre` is an inline-size container; `@container (max-width: 620px)` wraps the header. 1280: 403/403, crumb 140 px, count 52/52 (`77 items`, full), header 48 px tall. 764: 316/316, crumb 83 px, count 52/52, header 50 px tall. Both crumbs retain the full path in `title`. |
| Find placeholder / crushed search controls | Find input content 52 px with 58 px always-reserved hint padding; placeholder 184 px clipped to `Find by n`; 1280 toolbar 403 client / 447 scroll with `#find-min` 14 px, selects 26 px. | Hint padding only while hint has text (`.findwrap.has-hint`); placeholder shortened to `Find by name` (71.6 px, 5 locales); `@container` wraps the toolbar and stops controls shrinking. 1280: toolbar 403/403, find content 159 px (195 px has-hint), all filters full width. 764: toolbar 316/316, one row 32 px tall, find content 94 px. Typing `main` sets `has-hint`, `padding-right: 58px`; clearing removes it. |
| Left tree row tooltip only showed the name | `.tlabel` title = item name while the row held the full path. | `.tlabel` title now carries the full path (both widths: `C:\work\volundex\src`). |

No document horizontal overflow at either size (`documentElement.scrollWidth == clientWidth == innerWidth`: 1280/1280 and 764/764). Screenshots inspected: path field visibly `C:\Users\Anna\He…` with ellipsis at 1280 and full at 764; treemap subtitle `9 tiles · 56 grouped · 2.46 MiB` / `2 tiles · 62 grouped · 2.46 MiB` fully readable; contents header count visible; `Find by name` placeholder fully readable; no overlap regressions.

**764×429 after the 17–18 December passes:** the measurements above are from 16 December 2026, before those passes. The document still reflows without horizontal scroll, and the independent UX re-review re-measured the post-pass layout at 764×429: welcome headline inside its pane, contents viewport 156 px (was 74), treemap 442×137 (was 76), inspector 68 px with actions visible (`the earlier UX review` P1-1). The pre-pass review had measured a clipped welcome headline, a ~74 px contents viewport and a ~76 px treemap (`the earlier UX review` P1-1). No AT pass has been run.

**Selftests extended at the time (replaced by `tools/check_ui.py`):** `web/path-mirror` also asserts the submit blur, `.findwrap.has-hint`, full-path tree label title and shortened placeholder; `web/tm-header-fit` asserts the `#tm-meta` own-row rule, `.pane-centre` container and the `@container (max-width: 620px)` block. Final build at that point: `volundex selftest` 1,087 passing checks (0 failures), 0 compiler warnings.

## 12. UX review round 3 — measured 18 December 2026 (history)

Independent measured pass (`the earlier UX review`, 18 December 2026, 01:31–01:52 CET) against the same build: headless Chromium at 764×429 / 1280×800 / 320×640, 640×400 at DSF2 (the 200 %-zoom equivalent), and `forced-colors: active` / `prefers-contrast: more` emulated. This pass measured the gate items that were previously unmeasured and **found failures**; the checklist statuses, the **32 Met-marked / 7 Partial / 9 N/A / 2 UNVERIFIED** recount (2.1.4 Met) and the **not conformant** verdict are unchanged. Fix status is recorded per item; no fix is claimed as verified until re-measured.

| Area | Measured result (round 3) | Fix status |
|---|---|---|
| 320×640 reflow (1.4.10) | **Fails.** `documentElement.scrollWidth == 320` only because `.app { overflow:hidden }` clips a 721 px layout: topbar 320 client / 626 scroll (welcome 712); Expert, Theme, Language, Reset view and Help run off-canvas; treemap 88×4 px; inspector 88 px wide; table 220 px wide scrolls internally (806). | Planned/next (single-column stack or topbar overflow or in-product minimum width) |
| 200 % zoom (640×400 at DSF2, 1.4.4) | **Workspace holds, welcome fails.** `docSW == 640`; topbar fits (Help right 632); no non-table overflow; table 220×53 scrolls internally, treemap 408×59–84, inspector 68, dock collapsed. Welcome pane 220 vs content 368 (sw 400) clips. | Planned/next (same cause as the 764 welcome clip) |
| Forced-colors emulation | **Mostly passes, one invisible control.** 45 visible controls scanned; focus rings 3 px `Highlight`, buttons/inputs/primary/selected rows resolve to system colours. Active scan tab (`#scan-tab-s2`) paints `HighlightText` on transparent over `Canvas` black → invisible. Topbar scrollWidth 1282 vs 1280 (1 px forced borders clip Help by 2 px); selected dock tab keeps token `#0e1217` (legible). | Planned/next (active tab `background-color: Highlight`) |
| prefers-contrast: more | **Tokens pass, focus-ring width fails.** Contrast on `--panel`: `--muted` 8.88→12.51, `--dim` 6.64→11.16, `--ctl-border` 3.49→7.36, `--focus` 10.68→14.87. Focused `#tm-mode-flat` ring stays **2 px**, not 3 px: the `@media (prefers-contrast: more) :focus-visible { outline-width: 3px }` rule loses on specificity to component 2 px rings. | Planned/next |
| Dock-open at 764×429 | **Squeeze unchanged.** Collapsed: `#ct-scroll` 310×156 (client 146), treemap 442×137, inspector 68. Dock open: 126 px (30 vh cap) → `#ct-scroll` client **74** and treemap **64** (FR 121→49 / 112→39); `documentElement.scrollWidth` stays 764. | Planned/next (overlay drawer or auto-collapsed inspector) |
| i18n coverage | earlier 774 keys × 5 locales at review time (now 786), 0 raw toasts, 81 `data-i18n-title`, 211 `data-i18n`, 64 `data-i18n-aria`, 4 `data-i18n-ph` resolve; live fr/nl/de toast, counts, legend and all 8 dock panels translated. Tail: scan-tab state raw English (`done`/`running`/`cancelled`/`error`, title and aria), hidden `#xp-status` default title, "1 propriétaires" plural. Help corpus and server strings remain English. | Planned/next |

**Still holding:** fresh English 764×429 layout unchanged (contents client 146, treemap 137, inspector 68, `docSW 764`); `/` off switch (2.1.4) verified; treemap `role="group"` + stable `#tm-alt`; ETag/304 on embedded assets; base tokens clear 4.5:1. **Still not verified:** real Windows High Contrast, real browser zoom, a screen-reader (AT) pass, light-theme forced-colors, Firefox/Safari and RTL.

### 12.1 Resolution — UX round 3 fixes (landed and verified live, 18 December 2026)

The round-3 findings were fixed in `web/styles.css`, `web/app.js` and `web/index.html` (i18n table 853 translation entries x 5 locales at that point; 855 since 22 December 2026) and re-measured live on the rebuilt binary (`selftest` 1213 PASS / 0 FAIL at that point):

| Area | Round-3 failure | After fix (live measurement) |
|---|---|---|
| 320x640 reflow | clipped 721 px layout | `.app { overflow: visible }`; `docSW == 310 <= 320`; topbar client 310 / scroll 310 (wraps to 129 px tall), extra controls in the "more" dialog; treemap 310x170; welcome 310 wide, no horizontal overflow |
| 200 % zoom welcome | clipped at 220 pane / 368 content | `#empty` 310 wide with `scrollWidth == clientWidth` at 764x429 paused-resume state; `#empty-resume` 278 wide (sw 276) inside the pane; h1 278/278 |
| Forced-colors active scan tab | HighlightText on transparent (invisible) | active `.scan-tab` computes `background-color: rgb(26, 235, 255)` (Highlight) with black text; active dock tab likewise Highlight/HighlightText |
| Dock-open at 764x429 | table 146 -> 74, treemap 137 -> 64 | dock is an absolute overlay (`position: absolute; z-index: 15`) when open; table client 175, treemap 442x166, inspector 68 preserved |
| Scan-tab state i18n / plurals / `#xp-status` title | raw `done`/`error`, "1 proprietaires" | 12 new keys in all 5 locales; scan-tab state, title, aria-label, Scans list error, `#xp-status` title and owner singular/plural localised; table parity 786 x 5, 0 unresolved references |
| prefers-contrast focus ring | 2 px | 3 px `!important` ring rules on components (independently re-measured by UX round 4: 3 px on all 26 Tab stops; UX round 5: 3 px on all 30 Tab stops) |
| DE/FR short-height squeezes | find toolbar 32 -> 57 px, right pane-hd 46 -> 71 px | one-line find toolbar with ellipsis; treemap header grid; CSS-level fix (headless check reported FR header 46 h, DE toolbar 32 h) |

### 12.2 Resolution — UX round 4 (landed and verified live, 18 December 2026)

The second independent re-review (`the earlier UX review`) scored the round-3 fixed build **7.8/10** (round 3: 7.2) and re-measured every round-3 failure as Fixed (320 px reflow, 200 %/welcome resume, dock overlay, forced-colors active tabs, 3 px rings on all 26 Tab stops, DE/FR squeezes, 810-key i18n tail). Its new findings were fixed in `web/styles.css`, `web/app.js`, `web/index.html` and the server (`src/http.cpp`) and verified live on the rebuilt binary (suite 1226 PASS / 0 FAIL):

| Finding | Before | After (live measurement) |
|---|---|---|
| R4-1 Medium: topbar clipped 561–599 px | more-menu only ≤560 px; topbar needs 603 px | narrow breakpoint raised 560→640 px in CSS and `TOPBAR_NARROW_MQ`; at 580 and 599 px topbar client 570/589 = scroll, wraps to 129 px, `more-btn` visible, zero spills; at 641 px the full bar fits horizontally (Help right 633) but the topbar wraps 3 rows at 641–656 px (contents 46 px with a scan open); fixed in round 5 and re-measured in round 6 by raising the narrow breakpoint to 665 px in CSS (`@media (max-width: 665px)`) and `TOPBAR_NARROW_MQ` (at 641–665 px the narrow layout + ⋯ sheet take over: topbar 128.6 px, contents 349 px at 641×700, 0 spills, Reset view + Help in the dialog, Esc → `#more-btn`; from 666 px the full bar fits two rows at 70.6 px); 320 and 764 unchanged |
| R4-2 Low: more-menu Tab can drop to body | last control → BODY → more-close | `moreFocusables` filter (visible/enabled/`tabindex != -1`/non-zero size) + Tab/Shift+Tab wrap inside the dialog; Esc closes and returns focus |
| R4-3 Low: error banner stale after locale switch | FR banner text persisted in EN | banner re-renders from stored error state on language change: FR banner then EN switch → "Could not start the scan: target does not exist … and try again" |
| R4-4 Low: success toast before failure toast on bad path | "Scan started" then failure | start toast moved inside the accepted-scan `.then`; bad path shows only the failure toast/banner |
| R4-5 Cosmetic: resume button hidden after closing last tab | hidden until reload | closing the last tab re-runs `syncWelcomeShortcuts()` + `loadRecent()`; welcome visible with "Reopen last scan — …" |
| P2-10 asset delivery | no `Content-Encoding`; `Connection: close` | gzip for the three static assets (app.js 543,516→189,679 B; `Content-Encoding: gzip`, `Vary: Accept-Encoding`, ETag `-gz`, gzip 304); keep-alive with `Connection: keep-alive` (two requests reuse one connection), client `Connection: close` still closes |

Still open after round 4: a real AT pass (NVDA/Narrator + Windows High Contrast) and re-scoring of the 7 Partial AA criteria; P2-7 treemap hue encodes size rank only; P2-11 the `web/app.js` monolith has no module split/lint/unit harness.

### 12.3 Resolution — UX round 5 (18 December 2026)

The third independent pass (`the earlier UX review`, 18 December 2026, re-measurement plus rescore on the same six-area rubric) scored the round-4 fixed build **8.2/10** (round 4: 7.8; Visual 8.0, Interaction 8.5, Accessibility 8.0, Responsive & i18n 9.0, Future-proofing 7.0, Docs truth 8.5). Every round-4 fix was re-measured **Fixed** live on the round-4 fixed build (the previous 5,581,824 B binary; suite 1226 PASS / 0 FAIL at that point): the 561/580/599/640 px band (topbar client 551/570/589/630 = scroll, wraps to 128.6 px with the ⋯ menu, 0 spills), the ⋯ dialog focus trap (24 Tabs + 20 Shift+Tabs, 0 body hits), banner re-render on FR→EN (0 FR tokens left), a bad path showing only the single failure toast (a valid scan shows `Scan started` at t=6 ms then `Scan finished` at t=16 ms), the resume button after closing the last tab, gzip 189,679 / identity 543,516 (`app.js`), keep-alive (2 s idle reuse, closes at 12 s idle, `Connection: close` / HTTP/1.0 close), API `no-store`, and browser load 85 ms with 0 console errors. The regression sweep held: 320 px reflow, dock overlay (contents 175 / treemap 165.7 / inspector 68 at 764×429), forced-colors `Highlight`, prefers-contrast 3 px ring on 30/30 Tab stops, 853 translation entries x 5 locales at that point (855 since 22 December 2026), the 1280 baseline and the `/` toggle.

| Finding | Before (round-5 measurement) | After |
|---|---|---|
| R5-1 Low: 641–656 px topbar wraps 3 rows (contents 46 px) | above the 640 px breakpoint the full bar returns and `brand` + the 610 px `.live` cluster wrap onto 3 rows: topbar 100.6 px at 641–656 px, contents viewport 46 px and treemap 77.4 px with a scan open at 641×700; nothing clips or spills (Help right 633, `more-btn` hidden, `cw == sw`) | fixed and re-measured live in round 6: narrow breakpoint raised 640→665 px in CSS (`@media (max-width: 665px)` single block) and `TOPBAR_NARROW_MQ`; at 641/650/656/660/661/665 px (700 tall) the narrow layout + ⋯ sheet take over (topbar 128.6 px, contents 349 px full width, 0 spills, `#more-btn` visible, Reset view + Help in the dialog, Esc → `#more-btn`); from 666 px the full bar fits two rows (70.6 px, Help right 658), 764×429 unchanged (58.6 / 146 / 136.7) and 1280 one row (46 px) |
| R5-2 Low: short-scan "Scan finished" toast missed | the toast is emitted only from `poll()` when a poll observes `state === 'done'`; 3-file `web` and 77-file `src` scans showed only `Scan started` over 4 s (the 938-file scan received both) | fixed and re-measured live in round 6: `notifyScanTerminal()` toasts each scan id+state once per page session and is called from every path that learns a terminal state (openScan GET, list refresh, fast poll, resume/reopen); 3-file `web` scan → `Scan started` then `Scan finished — 3 files, 708 KiB in 0.00 s` once each; reload + reopen toasts the terminal state exactly once and repeated open adds no duplicate |
| R5-3 Info: §12.2's 641 px line omitted the wrap height | "at 641 px full bar fits (Help right 633) and the menu is hidden" was horizontally true (633 ≤ 641, `more-btn` hidden, 0 spills) but hid the 100.6 px / 3-row topbar at 641–656 px | wording corrected in §12.2 above: at 641 px the full bar fits horizontally (Help right 633) but the topbar wraps 3 rows at 641–656 px (contents 46 px with a scan open). The checklist recount is unchanged: 32 Met-marked / 7 Partial / 9 N/A / 2 UNVERIFIED (7 Partial = 1.4.4, 1.4.10, 1.4.13, 2.2.2, 2.5.8, 3.3.1, 3.3.3) |

Still open after round 5: a real AT pass (NVDA/Narrator + Windows High Contrast) and re-scoring of the 7 Partial AA criteria; P2-7 treemap hue encodes size rank only; P2-11 the `web/app.js` monolith (9,517 lines / 543,516 B at the round-5 review) has no module split/lint/unit harness. P2-10 asset delivery moved to Fixed in round 5 (gzip + keep-alive). **Not yet 9+:** the round-5 mean is 8.2/10, below the 9+ bar for the 2027 enterprise rollout until the AT pass and the 7 Partial criteria are done and P2-7 and P2-11 are closed.

### 12.4 Resolution — UX round 6 (18 December 2026)

The fourth independent pass (`the earlier UX review`, 18 December 2026, re-measurement plus rescore on the same six-area rubric) scored the round-5 fixed build **8.3/10** (round 5: 8.2; round 4: 7.8; Visual 8.3, Interaction 8.7, Accessibility 8.0, Responsive & i18n 9.2, Future-proofing 7.0, Docs truth 8.4) on the then-frozen release-candidate binary (SHA-256 prefix f54f3c5c, superseded by a later rebuild; suite **1228 PASS / 0 FAIL** at that point, assets `index.html` 68,961 B / `app.js` 545,117 B / `styles.css` 111,035 B hash-identical to the repo, 9,550 lines). Both round-5 fixes were re-measured **Fixed** live: the 641–665 px band uses the narrow layout + ⋯ sheet with an exact 665/666 boundary (641 / 650 / 656 / 660 / 661 / 665 → topbar 128.6 px, `#more-btn` visible, `docSW == docCW`, 0 spills; 666 / 700 / 764 / 1219 → two rows 70.6 px; 1280 → one row 46 px; ⋯ sheet 320×207 with 8 controls, 8-control Tab cycle with 0 body hits, Esc → `#more-btn`), and a short 3-file `web` scan receives both `Scan started` and `Scan finished — 3 files, 708 KiB in 0.00 s` once each (fresh reload + reopen toasts the terminal state exactly once). The regression sweep held: 320×640 reflow, 640×400 @ DSF2 (200 %), 764×429 baseline 58.6 / 146 / 136.7, dock overlay 171.6 absolute z15 (contents 175 / treemap 165.7), 1280×800, forced-colors Highlight/HighlightText on the active scan and dock tabs, 3 px ring on 40/40 Tab stops, i18n 786 x 5 + live de/nl/fr/es, gzip 190,304 / ETag / 304 / Vary / keep-alive / API no-store, `/` off switch, bad-path single failure toast + banner re-render, resume after the last tab.

New findings: **R6-1** (Low, docs truth) — §12.2/§12.3 named 660 px while the shipped breakpoint is 665 px; fixed in this document (both rows now read 665 px with the round-6 live numbers). **R6-2** (Info, responsive) — at 764×429 with Folders opened, the 220 px CONTENTS `.pane-hd` wraps to 79 px (6-link export strip), leaving `#ct-scroll` 121 px vs 146 px default; open. **R6-3** (Info) — R5-2 added 33 lines / 1,601 B to `web/app.js` (9,550 lines / 545,117 B) and is manual-observation-only; open.

Checklist recount unchanged: 50 rows, 32 Met-marked / 7 Partial / 9 N/A / 2 UNVERIFIED (7 Partial = 1.4.4, 1.4.10, 1.4.13, 2.2.2, 2.5.8, 3.3.1, 3.3.3). Still open after round 6: a real AT pass (NVDA/Narrator + Windows High Contrast) and re-scoring of the 7 Partial AA criteria; P2-7 treemap hue encodes size rank only; P2-11 the `web/app.js` monolith; R6-2. **Not yet 9+:** the round-6 mean is 8.3/10, below the 9+ bar for the 2027 enterprise rollout until the AT pass, the 7 Partial criteria, P2-7, P2-11 and R6-2 are closed. `docs/ACCESSIBILITY.md` remains a gap assessment, not a conformance statement.

## Run 27 · 22 December 2026

The embedded UI has 855 keys in five languages, 419 markup refs and 547 script refs with zero missing bindings. On the rebuilt Windows app, `tools/check_ui.py -v` returned 248/0. On the archived build the same suite reported 235 passes and 13 failures. At 320×640 the Help body now measures 250 px across in all five languages, with no horizontal overflow. Both folder views show the 15 px warning, the failed root stays translated after a language change, and the dock scroll area takes its name from the selected tab. Actual screen-reader use and a physical high-contrast theme remain unverified.
