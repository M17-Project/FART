# The style of the FART documents

This folder holds the LaTeX style that the brand guide ([`../brand`](../brand)), the operator's
manual ([`../manual-operator`](../manual-operator)) and the getting started guide
([`../getting-started`](../getting-started)) share, so that they have the same fonts, colours,
wordmark and drawings. The authors use the same style in their other documents. The file
[`SHA256SUMS`](SHA256SUMS) lists every file of it, and `sha256sum -c SHA256SUMS` in this folder
shows which files a change touched. A change of the style is welcome as a pull request here,
and it should update `SHA256SUMS` in the same commit.

| File | What |
|---|---|
| `ham-base.sty` | the base: fonts, palette, wordmark, tables, boxes and the title band |
| `ham-report.sty` | reports and manuals on A4 or A5: headings, running head and footer |
| `ham-palette.tex` | the colours ("radio dial" palette, all names start with `fm`) |
| `ham-wordmark.tex` | the macros `\FART` and `\FARTlogo` (the brand guide explains the mark) |
| `ham.lua` | a helper of `ham-base.sty` that writes a date in words |
| `ham-linht.sty` | a TikZ drawing of the LinHT handheld with callouts (`\linht`, `\linhtfront`, `\linhtlabel`) |
| `ham-packet.sty` | `\packet`, which puts a figure of Mr. Nibble, the packet mascot, at a place on the page |
| `packet/packet.py` | draws Mr. Nibble in his poses, with a speech bubble (Python 3 with matplotlib) |
| `packet/sticker.tex` | `\nibblesticker`, the FART sticker: the logo with Mr. Nibble and the cut line for a print shop |
| `fonts/` | Libertinus Serif and Math, Source Sans 3, Source Code Pro, the Terminus 12x6 console fonts and the 6x12 font of the LinHT field UI made from Terminus |

A document uses the style by putting this folder on `TEXINPUTS`, as the two build scripts do:

    TEXINPUTS=../style/: latexmk -lualatex document.tex

`ham-base.sty` finds the fonts next to itself, so nothing has to be installed, but the style needs
LuaLaTeX. The LaTeX container of [`docker/latex.Dockerfile`](../../docker/latex.Dockerfile) has
LuaLaTeX and the packages that `make brand`, `make manual` and `make getting-started` in the top
folder need, and all three targets use it.

## Licences

The style files, the drawing of the LinHT, the sticker and the packet mascot are under the Creative
Commons Attribution 4.0 International licence ([`LICENSES/CC-BY-4.0.txt`](../../LICENSES/CC-BY-4.0.txt)).
`packet/packet.py` is code, under GPL-3.0-or-later. The fonts are under the SIL Open Font License
1.1, and each family has its licence text next to it:

| Fonts | Licence text |
|---|---|
| `fonts/LibertinusSerif-*.otf`, `fonts/LibertinusMath-Regular.otf` | `fonts/Libertinus-OFL.txt` |
| `fonts/SourceSans3-*.otf` | `fonts/SourceSans3-OFL.txt` |
| `fonts/SourceCodePro-*.otf` | `fonts/SourceCodePro-OFL.txt` |
| `fonts/terminus/*.psf.gz` | `fonts/terminus/OFL.txt` |
| `fonts/linht/LinHTField6x12.ttf` | `fonts/linht/font6x12-OFL.txt` |
