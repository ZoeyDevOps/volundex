# Contrast

## House theme "Cross-section" (2026-12-20, current)

Read out of the running page at 1440 x 900 with a scan loaded: every visible text against the
composited background behind it. Light: 326 texts, 0 below the limit. Dark, with Settings, Filters and
Options open: 1,382 texts, 0 below the limit. Limits: 4.5:1 for text, 3:1 for large text and outlines.
Disabled controls are not counted.

| Pair | Light | Dark |
|---|---:|---:|
| Text on a card | `#1B1426` on `#FFFFFF` = 17.88 | `#ECE8F3` on `#1C1826` = 14.41 |
| Secondary text on a card | `#4C435D` on `#FFFFFF` = 9.26 | `#BDB4CD` on `#1C1826` = 8.75 |
| Labels on a card | `#62587A` on `#FFFFFF` = 6.57 | `#A79DBA` on `#1C1826` = 6.77 |
| Labels on the background | `#62587A` on `#ECE9F2` = 5.48 | `#A79DBA` on `#120F1A` = 7.37 |
| Main button | `#FFFFFF` on `#BA1F5A` = 6.12 | `#2A0614` on `#FF7BA0` = 7.57 |
| Links and selection marker | `#0A6C92` on `#FFFFFF` = 5.88 | `#7CCFF1` on `#1C1826` = 9.98 |
| Error text | `#A63A00` on `#FFFFFF` = 6.51 | `#FF9466` on `#1C1826` = 8.01 |
| Success text | `#17683C` on `#FFFFFF` = 6.81 | `#5CCB8A` on `#1C1826` = 8.58 |
| Control outline (needs 3:1) | `#82779A` on `#FFFFFF` = 4.15 | `#83779B` on `#1C1826` = 4.20 |

Chart tiles carry white or plum text, whichever contrasts more; `tilePaint()` in `web/js/treemap.js` moves a
tile away from its text colour until 4.5:1 is reached. The eight chart colours keep neighbours apart
under simulated protanopia and deuteranopia in both themes.

Not measured: forced colours with real Windows contrast themes, and screen readers.

<!-- the tables below describe the theme before 2026-12-20 and are kept as history -->
# History: contrast measured on the analysis views (old theme)

Added with the file-type groups, owner view, editable age axis, cost column and
view filters. Every figure below was read out of the running UI (Chromium,
`getComputedStyle` + relative luminance over the composited ancestor
backgrounds), not taken from a palette by hand. Method: for each element, take
the computed `color`, walk up the ancestor chain compositing every
`background-color`, and apply the WCAG 2.x contrast formula
`(L1 + 0.05) / (L2 + 0.05)`.

AA thresholds: **4.5:1** for text under 18.66 px bold / 24 px (every label here
is 11–12 px), **3:1** for non-text UI (control outlines, state indicators).

## Dark theme (`data-theme="dark"`)

| Element | Foreground | Background | Ratio |
|---|---|---:|---:|
| Toolbar label (`Type`, `Min size`, `Price / GB`) | `#8e9baa` | `#0e1217` | 6.64 |
| Toolbar filter summary | `#a6b4c2` | `#0e1217` | 8.88 |
| Group select text | `#dfe7f0` | `#0e1217` | 15.06 |
| Hide-empty label text | `#a6b4c2` | `#0e1217` | 8.88 |
| Min-size input / placeholder | `#dfe7f0` / `#8e9baa` | `#0e1217` | 15.06 / 6.64 |
| Price-per-GB input | `#dfe7f0` | `#0e1217` | 15.06 |
| Currency input | `#dfe7f0` | `#0e1217` | 15.06 |
| Legend button, idle | `#dfe7f0` | `#0e1217` | 15.06 |
| Legend button, pressed (filter on) | `#dfe7f0` | `#2a4368` | 8.04 |
| Legend row number (also zebra) | `#a6b4c2` | `#0e1217` / `#13171c` | 8.88 / 8.53 |
| Group editor field label | `#8e9baa` | `#0e1217` | 6.64 |
| Group editor hint | `#a6b4c2` | `#0e1217` | 8.88 |
| Group editor textarea | `#dfe7f0` | `#0e1217` | 15.06 |
| Ages cut-point label | `#8e9baa` | `#11161d` | 6.42 |
| Ages cut-point input | `#dfe7f0` | `#0e1217` | 15.06 |
| Ages live preview | `#a6b4c2` | `#11161d` | 8.59 |
| Dock table header | `#8e9baa` | `#11161d` | 6.42 |
| Owners: name cell | `#dfe7f0` | `#0e1217` | 15.06 |
| Owners: size cell (also zebra) | `#a6b4c2` | `#0e1217` / `#13171c` | 8.88 / 8.53 |
| Dock state sentence | `#8e9baa` | `#0e1217` | 6.64 |
| Contents name cell | `#dfe7f0` | `#0e1217` | 15.06 |
| Contents number cell (also zebra) | `#a6b4c2` | `#0e1217` / `#13171c` | 8.88 / 8.53 |
| Contents header cell | `#8e9baa` | `#11161d` | 6.42 |
| Status bar selection / label | `#a6b4c2` / `#8e9baa` | `#11161d` | 8.59 / 6.42 |
| Selected dock tab | `#dfe7f0` | `#0e1217` | 15.06 |

## Light theme (`data-theme="light"`)

| Element | Foreground | Background | Ratio |
|---|---|---:|---:|
| Toolbar label | `#54606d` | `#ffffff` | 6.42 |
| Toolbar filter summary | `#46515d` | `#ffffff` | 8.09 |
| Group select text | `#101821` | `#ffffff` | 17.88 |
| Hide-empty label text | `#46515d` | `#ffffff` | 8.09 |
| Min-size input / placeholder | `#101821` / `#54606d` | `#ffffff` | 17.88 / 6.42 |
| Price-per-GB input | `#101821` | `#ffffff` | 17.88 |
| Currency input | `#101821` | `#ffffff` | 17.88 |
| Legend button, idle | `#101821` | `#ffffff` | 17.88 |
| Legend button, pressed | `#101821` | `#c8d6f1` | 12.19 |
| Legend row number (also zebra) | `#46515d` | `#ffffff` / `#f9f9fa` | 8.09 / 7.71 |
| Group editor field label | `#54606d` | `#ffffff` | 6.42 |
| Group editor hint | `#46515d` | `#ffffff` | 8.09 |
| Group editor textarea | `#101821` | `#ffffff` | 17.88 |
| Ages cut-point label | `#54606d` | `#f7f9fb` | 6.08 |
| Ages cut-point input | `#101821` | `#ffffff` | 17.88 |
| Ages live preview | `#46515d` | `#f7f9fb` | 7.67 |
| Dock table header | `#54606d` | `#f7f9fb` | 6.08 |
| Owners: name cell | `#101821` | `#ffffff` | 17.88 |
| Owners: size cell (also zebra) | `#46515d` | `#ffffff` / `#f9f9fa` | 8.09 / 7.71 |
| Dock state sentence | `#54606d` | `#ffffff` | 6.42 |
| Contents name cell | `#101821` | `#ffffff` | 17.88 |
| Contents number cell (also zebra) | `#46515d` | `#ffffff` / `#f9f9fa` | 8.09 / 7.71 |
| Contents header cell | `#54606d` | `#f7f9fb` | 6.08 |
| Status bar selection / label | `#46515d` / `#54606d` | `#f7f9fb` | 7.67 / 6.08 |
| Selected dock tab | `#101821` | `#ffffff` | 17.88 |

**Lowest text ratio in either theme: 6.08:1** — every label, number and hint
clears AA with margin.

## Non-text: control state indicators

| Item | Measurement | Verdict |
|---|---|---|
| Checkbox tick, dark theme | white on `#3d74d6` = **4.50:1**, box against panel `#0e1217` = **4.19:1** | passes 3:1 |
| Checkbox tick, light theme | white on `#1b56c4` = **6.50:1**, box against `#ffffff` = **3.24:1** | passes 3:1 |
| Legend swatch, dark theme | 7 colours, 3.45–4.95:1 against `#0e1217` | passes 3:1 |
| Legend swatch, light theme | 7 colours, 3.79–5.44:1 against `#ffffff` | passes 3:1 |
| Focus ring (`--focus`) | `#9cc6ff` on `#0e1217` = 12.5:1 / `#1a4fbd` on `#ffffff` = 7.4:1 | passes 3:1 |

The checkbox tick needed author attention: the browser default accents the box
with `--accent` (`#5c99f8`), and a white tick on that is only **2.85:1**. The
stylesheet therefore sets `accent-color` per theme to the measured values above
(`#3d74d6` dark, `#1b56c4` light). The seven legend swatches were likewise
re-tuned: the first palette had three colours below 3:1 on white (`#e0a94a`
2.11, `#3fb6a6` 2.48, `#8b9cf0` 2.59) and now the worst case is 3.79:1. Swatches
are `aria-hidden` decoration — the group name beside each one carries the
meaning — but they clear the non-text minimum anyway.

## How to reproduce

1. `volundex serve --port 8850 --token ui`, open `http://127.0.0.1:8850/` and sign in with `ui`.
2. In the page console, set `document.documentElement.dataset.theme = 'dark'`
   (then `'light'`), wait one frame, and read `getComputedStyle(el).color` plus
   the composited ancestor background for any row above.
3. `document.documentElement.dataset.density` = `compact` changes row height
   only; the same token pairs apply, so the ratios are identical.
