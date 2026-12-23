# Accessibility

Everybody should be able to see what fills their disk. This page says how far we are, measured against the
[Web Content Accessibility Guidelines](https://www.w3.org/TR/WCAG22/) 2.2, level AA. **We do not claim to conform.** The largest gap is that no person
has used Volundex with a screen reader yet.

It covers the app window. The command line prints plain text.

## What works

- **Keyboard only.** Every pane, chart, list, menu and dialog can be used without a mouse. You can always see where you are.
- **A text for every picture.** The chart has a description, the selected part is read out, and the same data is in the list next to it.
- **Names and roles.** Folders are a tree, contents are a grid, and every button and field has a name.
- **Contrast.** Text has at least 5.4 to 1 in both themes; the guideline asks 4.5. All measured values are in [UI-CONTRAST.md](UI-CONTRAST.md).
- **Careful with deleting.** The question starts on **Cancel**, Tab stays inside it, Escape closes it, and afterwards you are back in the list.
- **Never colour alone.** A state has a word, a difference has a plus or minus, and a chart has labels.
- **Zoom and small windows.** The page works from 320 pixels wide, without sideways scrolling, and with wider text spacing.
- **Your Windows settings.** Volundex follows dark mode, high contrast and "reduce motion".
- **Five languages,** with the right language set for screen readers.

## Keys

| Key | What it does |
|---|---|
| Tab, Shift+Tab | To the next or previous part of the window |
| Arrows, Home, End | Move inside a tree, list, chart or row of tabs |
| Enter | Open the folder |
| Space | Select it |
| Backspace | One folder up |
| Shift+F10 | The menu of the selected item, with **Delete…** in Admin mode. No key deletes by itself |
| / | Go to search (can be switched off under Help) |
| Escape | Close a menu or dialog; go up on the chart |

## How it is tested

`python tools/check_ui.py --exe volundex.exe -v` opens the real app in a browser on every change. Among other things it checks 15 window sizes from
2560 × 1440 to 320 × 640, all five languages, the size of buttons, cut-off text, wider text spacing, the keyboard, and that the focused item is never
hidden. The [test report](RELEASE-RUN.md) has the result for the current build.

This runs in a browser without a person. It cannot tell how something sounds, or whether it is pleasant to use.

## What is not good enough yet

| Guideline | Level | State | What is missing |
|---|---|---|---|
| 1.1.1, 4.1.2, 4.1.3 Text, names and messages for screen readers | A, AA | Built, not tested | A test by a person with NVDA and Narrator |
| 1.4.4 Resize text | AA | Partly | Tested at 200% zoom. Changing only the text size is not tested. |
| 1.4.13 Content on hover or focus | AA | Partly | Escape closes the tooltip of the chart, but it can cover the block next to it |
| 2.2.2 Pause, stop, hide | A | Partly | You can stop a scan, but you cannot pause the running counters |
| 2.5.8 Target size | AA | Partly | Buttons are at least 24 pixels in every tested view; not every view is tested |
| 3.3.1, 3.3.3 Errors and how to fix them | A, AA | Partly | The scan field explains the error next to the field. Some other messages only appear as a notice. |
| Windows contrast themes, voice control | | Not tested | Tested in a browser that imitates a contrast theme, not in Windows itself |
| Messages from the server and the command line | | English only | |

## The other guidelines

Built and checked in the browser: 1.3.1, 1.3.2, 1.3.3, 1.4.1, 1.4.3, 1.4.5, 1.4.10, 1.4.11, 1.4.12, 2.1.1, 2.1.2, 2.1.4, 2.3.1, 2.4.1, 2.4.2, 2.4.3, 2.4.4, 2.4.6, 2.4.7, 2.4.11, 2.5.2, 2.5.3,
2.5.7, 3.1.1, 3.2.1, 3.2.2, 3.2.3, 3.2.4, 3.2.6, 3.3.2, 3.3.7 and 3.3.8. You can paste the access token in the sign-in box, so nobody has to remember or retype it.

Not relevant, because Volundex has nothing like it: sound and video (1.2.1 to 1.2.5), screen rotation (1.3.4), personal data fields (1.3.5), time limits (2.2.1),
several pages (2.4.5), finger gestures (2.5.1), movement of the device (2.5.4), text in mixed languages (3.1.2) and legal or financial forms (3.3.4).

## Tell us

Does something not work for you? [Open an issue](https://github.com/ZoeyDevOps/volundex/issues/new/choose) and say which aids you use. That helps more than any automatic test.
