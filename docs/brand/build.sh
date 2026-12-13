#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Build the brand guide, the logo files and the sticker files (runs inside the LaTeX image, from the
# repository root).
#   build.sh <out dir> [images dir]   e.g. build/brand docs/images
#   build.sh --sticker <out dir>      the sticker files only (make sticker)
# Output: <out>/fart-brand.pdf, <out>/fart-logo[-stacked][-dark].{svg,png},
# <out>/fart-sticker[-dark].{pdf,svg,png} and <out>/fart-sticker[-dark]-print.pdf. Pass an images
# directory to copy the logo files and the light sticker there as well, as the committed README assets.
set -euo pipefail
DOCS="fart-brand fart-logo-export fart-sticker-export"
if [[ ${1:-} == --sticker ]]; then
  DOCS=fart-sticker-export
  shift
fi
OUT=$(realpath -m "$1")
mkdir -p "$OUT"
# the figures of Mr. Nibble for the guide and the sticker (docs/style/packet/packet.py)
MPLCONFIGDIR="$OUT/work/mpl" python3 docs/style/packet/packet.py --batch docs/brand/nibble.json \
  --outdir "$OUT/nibble" >/dev/null
FIG=$(realpath -m --relative-to=docs/brand "$OUT/nibble")
(
  cd docs/brand
  for doc in $DOCS; do
    TEXINPUTS=../style/: latexmk -lualatex -interaction=nonstopmode -halt-on-error -file-line-error \
      -silent -outdir="$OUT/work" -usepretex="\\providecommand\\figdir{$FIG/}" "$doc.tex"
  done
)
# copy the results only after all documents have built, so a failed run keeps the last good files
if [[ $DOCS == *fart-brand* ]]; then
  cp "$OUT/work/fart-brand.pdf" "$OUT/fart-brand.pdf.tmp" && mv -f "$OUT/fart-brand.pdf.tmp" "$OUT/fart-brand.pdf"
  # pages of fart-logo-export.pdf, in order; PNG 720 px wide (2x for a 360 px README logo)
  page=0
  for name in fart-logo fart-logo-dark fart-logo-stacked fart-logo-stacked-dark; do
    page=$((page + 1))
    pdftocairo -svg -f $page -l $page "$OUT/work/fart-logo-export.pdf" "$OUT/$name.svg"
    pdftocairo -png -transp -singlefile -scale-to-x 720 -scale-to-y -1 -f $page -l $page \
      "$OUT/work/fart-logo-export.pdf" "$OUT/$name"
  done
fi
# pages of fart-sticker-export.pdf, in order: the stickers as they look after cutting (PDF, SVG and a
# PNG 720 px wide), then the print files with bleed and the cut line (PDF only)
page=0
for name in fart-sticker fart-sticker-dark fart-sticker-print fart-sticker-dark-print fart-sticker-badge \
    fart-sticker-badge-print fart-sticker-badge-dark fart-sticker-badge-dark-print \
    fart-sticker-nibble-wave fart-sticker-nibble-wave-print fart-sticker-nibble-run fart-sticker-nibble-run-print \
    fart-sticker-nibble-puffed fart-sticker-nibble-puffed-print fart-sticker-nibble-crc fart-sticker-nibble-crc-print; do
  page=$((page + 1))
  pdfseparate -f $page -l $page "$OUT/work/fart-sticker-export.pdf" "$OUT/$name.pdf"
done
for name in fart-sticker fart-sticker-dark fart-sticker-badge fart-sticker-badge-dark fart-sticker-nibble-wave \
    fart-sticker-nibble-run fart-sticker-nibble-puffed fart-sticker-nibble-crc; do
  pdftocairo -svg "$OUT/$name.pdf" "$OUT/$name.svg"
  pdftocairo -png -transp -singlefile -scale-to-x 720 -scale-to-y -1 "$OUT/$name.pdf" "$OUT/$name"
done
if [[ $# -ge 2 ]]; then
  mkdir -p "$2"
  cp "$OUT"/fart-logo*.svg "$OUT"/fart-logo*.png "$OUT"/fart-sticker.svg "$OUT"/fart-sticker.png "$2"/
  echo "brand: logo and sticker files copied to $2"
fi
[[ $DOCS == *fart-brand* ]] || { echo "sticker: $1/fart-sticker*.pdf, .svg, .png"; exit 0; }
echo "brand: $1/fart-brand.pdf, $1/fart-logo*.svg, .png and $1/fart-sticker*.pdf, .svg, .png"
