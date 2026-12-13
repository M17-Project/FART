# FART brand guide

This folder holds the wordmark and the logo of FART (Fast Amateur Radio Transport) and its mascot
Mr. Nibble. The wordmark is a heavy sans serif whose T is a centre-fed dipole, and the logo adds two
amber waves to it. Some of the files are in other folders of `docs/`, and the table below lists the
guide, the artwork and their sources:

| Item | Files | What |
|---|---|---|
| Brand guide | [`fart-brand.tex`](fart-brand.tex) | construction, clear space, minimum sizes, colours, fonts, variants, correct and incorrect use, Mr. Nibble |
| Logo, light backgrounds | [`fart-logo.svg`](../images/fart-logo.svg), [`.png`](../images/fart-logo.png) | the logo |
| Logo, dark backgrounds | [`fart-logo-dark.svg`](../images/fart-logo-dark.svg), [`.png`](../images/fart-logo-dark.png) | the logo |
| Stacked logo, light backgrounds | [`fart-logo-stacked.svg`](../images/fart-logo-stacked.svg), [`.png`](../images/fart-logo-stacked.png) | the logo with the subtitle |
| Stacked logo, dark backgrounds | [`fart-logo-stacked-dark.svg`](../images/fart-logo-stacked-dark.svg), [`.png`](../images/fart-logo-stacked-dark.png) | the logo with the subtitle |
| Source of the mark | [`../style/ham-wordmark.tex`](../style/ham-wordmark.tex) | the macros `\FART` (inline mark) and `\FARTlogo`, part of the LaTeX style ([`../style/README.md`](../style/README.md)) |
| Mr. Nibble | [`../style/packet/packet.py`](../style/packet/packet.py), [`nibble.json`](nibble.json) | the drawing program and the list of figures in the guide |
| Sticker | [`fart-sticker-export.tex`](fart-sticker-export.tex), [`fart-sticker.svg`](../images/fart-sticker.svg), [`.png`](../images/fart-sticker.png) | the FART logo with Mr. Nibble standing on it, light and dark, with print files for die cutting |

The logo files have a transparent background and contain outlines only, so they need no fonts. The
PNG files are 720 px wide, which is twice the width of a logo shown 360 px wide. The guide shows
the poses of Mr. Nibble, his speech bubbles and the rules for his use.

`make brand` builds the guide as `build/brand/fart-brand.pdf`, the logo files and the sticker with
its print files in `build/brand/`. `make brand-images` does the same and also refreshes the
committed logo and sticker files in `docs/images/`, which the README shows.

To draw a figure of Mr. Nibble for your own document, run `packet.py` with Python 3 and matplotlib
(or inside the LaTeX image). The first command lists the poses, the second draws one figure with a
speech bubble into a PDF at its real size:

    python3 docs/style/packet/packet.py --list
    python3 docs/style/packet/packet.py --pose wave --say "Hello." -o build/nibble.pdf

`packet.py --help` describes every option. The script writes only into `build/` and `outputs/` of
the repository or outside it, so a generated figure never ends up next to the sources.

In Markdown, write the name as plain text (FART) in running text, without bold, italics or the logo.

The brand guide, the logo and sticker files in `docs/images/` and Mr. Nibble are under the
Creative Commons Attribution 4.0 International licence
([`LICENSES/CC-BY-4.0.txt`](../../LICENSES/CC-BY-4.0.txt)). The build scripts and `packet.py` are
code, under GPL-3.0-or-later. The font of the speech bubbles keeps its own licence, the SIL Open Font
License 1.1 ([`../style/fonts/terminus/OFL.txt`](../style/fonts/terminus/OFL.txt)).
