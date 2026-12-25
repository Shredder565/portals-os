# DirectWrite (dwrite.dll)

> [!WARNING]
> Early development. Test it in a virtual machine only.

| File | What it is |
| --- | --- |
| `dwrite.cpp` | collections, fonts, faces, glyph pictures, GDI interop, fallback, the factory |
| `sfnt.h` | the TrueType reader and rasteriser |
| `text.h`, `linebreak.h` | text analysis: scripts, levels, line breaks (UAX #14, Unicode 15.1), glyphs and their places |
| `layout.h` | `IDWriteTextFormat2`, `IDWriteTextLayout3`, the trimming ellipsis |
| `shaping.c`, `shaping.h` | the bidirectional algorithm and the OpenType shaper of `../gui/font`, which GDI and Uniscribe use, built in |
| `dwtab.h`, `mktab.py` | line breaking classes and scripts from the Unicode Character Database |

* **Fonts**: the system collection (what GDI has), a program's own files and
  loaders, matching, simulated bold and oblique, metrics, outlines, coverage
  (grey and ClearType), `IDWriteFontFallback`, `IDWriteGdiInterop`.
* **Layout**: wrapping (all five modes), alignment, justified text, trimming,
  line spacing, tabs, newlines; ranges of font, size, weight, style, underline,
  strikethrough, drawing effects, inline objects, typography, kerning, character
  spacing, language; metrics of text, lines and clusters, overhangs, hit testing;
  right-to-left paragraphs and mixed directions; other fonts for characters that
  a font lacks; `Draw` through a program's `IDWriteTextRenderer`.
* **Analyzer**: `IDWriteTextAnalyzer1` without justification.

Not there: vertical text (it comes out horizontal), CFF outlines, variable fonts,
colour glyphs, font sets, hinting; typographic features except turning ligatures
and kerning off (both together); the trimming delimiter; number substitution;
scripts that need reordering (Indic, Khmer...); breaks inside Thai or Lao text,
which would need a dictionary.

Tests: `tests/d2d/run.sh`, `tests/gui/font/dwritetest.py`.
