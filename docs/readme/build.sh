#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Build the drawings of the top-level README.md (runs inside the LaTeX image, from the repository
# root).
#   build.sh <out dir> [images dir]   e.g. build/readme docs/images
# Output: <out>/readme-<name>.png and .svg for each page of readme-figures.tex. Pass an images
# directory to copy the PNG files there as well, as the committed README assets.
set -euo pipefail
OUT=$(realpath -m "$1")
mkdir -p "$OUT"
# the figure of the packet mascot (docs/style/packet/packet.py)
MPLCONFIGDIR="$OUT/work/mpl" python3 docs/style/packet/packet.py --batch docs/readme/mascots.json \
  --outdir "$OUT/figures" >/dev/null
FIG=$(realpath -m --relative-to=docs/readme "$OUT/figures")
(
  cd docs/readme
  TEXINPUTS=../style/: latexmk -lualatex -interaction=nonstopmode -halt-on-error -file-line-error \
    -silent -outdir="$OUT/work" -usepretex="\\providecommand\\figdir{$FIG/}" readme-figures.tex
)
# pages of readme-figures.pdf, in order, with the width of the PNG on white. The drawings are 1760 px
# wide, 2x for an 880 px wide README image, readable in the light and in the dark theme of GitHub. The
# banner is 1680 px, 2x the width of the README column of github.com (about 840 px), and README.md
# shows it at width="100%".
page=0
for fig in readme-link:1760 readme-hotspot:1760 readme-banner:1680; do
  page=$((page + 1))
  name=${fig%%:*}
  pdftocairo -svg -f $page -l $page "$OUT/work/readme-figures.pdf" "$OUT/$name.svg"
  pdftocairo -png -singlefile -scale-to-x "${fig##*:}" -scale-to-y -1 -f $page -l $page \
    "$OUT/work/readme-figures.pdf" "$OUT/$name"
done
if [[ $# -ge 2 ]]; then
  mkdir -p "$2"
  cp "$OUT"/readme-*.png "$2"/
  echo "readme-figures: PNG files copied to $2"
fi
echo "readme-figures: $1/readme-*.png, .svg"
