# Volundex brand

**The idea.** *Volundex* is an invented word: *volume*, what a disk is called, and *index*, the list that tells you where
everything is. A trunk, a disk and a ring chart are the same picture: a cross-section that shows how something grew.
Everything below follows from that.

**The promise.** See what fills your disk.

## Mark and name

- The mark is a letter V cut from a ring chart: two rings around a core, flat at the top where the cut was made, all
  pointing at one place. Files: `brand/mark-*.svg`, `brand/logo-*.svg`; all together in `brand/overview.png`.
- `light` goes on light backgrounds, `dark` on dark ones, `ink` and `white` where only one colour prints.
- Keep one ring width of space around it. Do not rotate, outline, recolour or put a shadow under it.
- Below 24 px the icon uses a simpler drawing with one ring. `python installer/tools/make_icon.py`
  draws the mark, the word and every icon size from one set of numbers; never scale a large one down.
- In text the product is **Volundex**. Only the drawn word is lower case.

## Colour

Laboratories stain wood sections with two dyes so that the structure becomes visible. So do we.

| Role | Light | Dark | Use it for |
|---|---|---|---|
| Safranin | `#BA1F5A` | `#FF7BA0` | What is heavy, and the one button to press |
| Astra blue | `#0A6C92` | `#7CCFF1` | Where you are: selection, focus, links |
| Ink | `#1B1426` | `#ECE8F3` | Text |
| Slide | `#ECE9F2` | `#120F1A` | Background; cards lie on it in `#FFFFFF` / `#1C1826` |

- One main button per screen. If a second thing is safranin, it must be heavy.
- Errors are orange (`#A63A00` / `#FF9466`) and always say what happened; safranin never means danger.
- Share bars take up more stain as the share grows. The text beside them carries the number.
- Charts: eight colours for the eight largest items, the unstained tone for the rest. The order keeps
  neighbours apart for colour-blind readers in both themes, so never reorder or reuse it.
- File age runs from pale (old) to deep (most recent interval), oldest on the left, like a forester's core sample.

Both themes are chosen by hand; neither is an inversion of the other.

## Type

- **Bahnschrift** for the total, headings and figures in the summary. It is the DIN of scales and road
  signs and ships with Windows 10 and 11.
- **Segoe UI Variable** for everything else, with tabular figures. The smallest size is 11 px.
- Nothing is downloaded and no font is embedded. Labels are words, not spaced capitals.

## Motion

Rings open once when a folder is shown and the age strip fills once after a scan. Nothing loops, and
with reduced motion switched on nothing moves.

## Banners

`python brand/make_media.py` draws the banner, the speed chart and the safety panel, each for light and dark. Change the
number or the words there and run it again; never edit the pictures by hand. The rings in the banner turn into place once.

## Words

- Say what the person sees: "folder", "drive", "Settings". Not "node", "volume root", "config".
- A button says what it does, and the message afterwards uses the same word.
- Errors say what went wrong and what to do next. Use English, Dutch, German, French and Spanish for interface text. Paths, Windows messages and service diagnostics can retain their original language.
- No emojis, in the program or in the documents. Our own line drawings do that work.
- A claim comes with a number, a date or a way to check it.
