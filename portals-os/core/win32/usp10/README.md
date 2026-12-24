# Uniscribe (usp10.dll)

> [!WARNING]
> Early development. Test it in a virtual machine only.

`user/usp10.c`, inside `portals.dll`: the classic Uniscribe functions on the
kernel's text layout (`win32/gui/kernel/textlay.h`, system call
`NR_TextLayout`; bidirectional algorithm and OpenType shaping in
`win32/gui/font/`).

* Items and lines: `ScriptItemize` (levels and script changes; digits are
  their own items), `ScriptLayout`, `ScriptIsComplex`, `ScriptGetProperties`,
  `ScriptBreak` (spaces and CJK characters).
* Glyphs: `ScriptShape`, `ScriptPlace`, `ScriptTextOut`, `ScriptJustify` (blanks),
  `ScriptGetCMap`, `ScriptGetGlyphABCWidth`, `ScriptGetFontProperties`,
  `ScriptCacheGetHeight`. Only the selected font counts: a character it lacks
  gives `USP_E_SCRIPT_NOT_IN_FONT`, and the program tries another font, as on
  Windows. "Arabic Typesetting", "Traditional Arabic", "David"... are
  substituted by the shipped Arabic and Hebrew font.
* Positions: `ScriptCPtoX`, `ScriptXtoCP`, `ScriptGetLogicalWidths`,
  `ScriptApplyLogicalWidth`.
* Whole strings: `ScriptStringAnalyse`, `ScriptStringOut` (with a selection),
  `ScriptStringCPtoX`, `ScriptStringXtoCP`, `ScriptStringGetOrder`... These fall
  back to other fonts like `TextOut`.

`ScriptPlace` is not given the text, so the positions found by `ScriptShape`
are kept in the `SCRIPT_CACHE` (the last 32 runs).

Not there: the `Script*OpenType` and `ScriptGetFont*Tags` functions, tab
stops in `ScriptStringAnalyse`, digit substitution, kashida justification,
and Indic, Khmer and other scripts that need reordering.

Tests: `tests/gui/gbidi.c` (in `tests/gui/run.sh`), which also compares
`ScriptShape` and `ScriptPlace` with HarfBuzz when `python3-uharfbuzz` is
installed.
