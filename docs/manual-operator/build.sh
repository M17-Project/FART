#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Build the operator's manual (runs inside the LaTeX image, from the repository root).
#   build.sh <out dir> [version] [date]   e.g. build/manual 20261124-abc1234 2026-11-24
# Output: <out>/fart-operator-manual.pdf and the man pages in <out>/man/. The reference chapters
# are made first, from the tables of the code, into <out>/ref/, and the screens of the LinHT field
# UI, recorded from the UI code by platform/linht/field-ui/dev/screens.sh, into <out>/screens/.
set -euo pipefail
OUT=$(realpath -m "$1")
VERSION=${2:-}
DATE=${3:-}
mkdir -p "$OUT"
python3 docs/manual-operator/gen-reference.py tex "$OUT/ref"
python3 docs/manual-operator/gen-reference.py man "$OUT/man" "$VERSION"
# the figures of the packet mascot (docs/style/packet/packet.py)
MPLCONFIGDIR="$OUT/work/mpl" python3 docs/style/packet/packet.py --batch docs/manual-operator/mascots.json \
  --outdir "$OUT/figures" >/dev/null
# the screens of the field UI: the UI built with the screen recorder instead of raylib
rm -rf "$OUT/work/screens" "$OUT/screens"
cmake -S platform/linht/field-ui -B "$OUT/work/field-ui" >/dev/null
cmake --build "$OUT/work/field-ui" --target fart-field-ui-rec -j "$(nproc)" >/dev/null
platform/linht/field-ui/dev/screens.sh "$OUT/work/field-ui/fart-field-ui-rec" "$OUT/work/screens" >/dev/null
python3 docs/manual-operator/gen-screens.py "$OUT/work/screens" "$OUT/screens"
REF=$(realpath -m --relative-to=docs/manual-operator "$OUT/ref")
FIG=$(realpath -m --relative-to=docs/manual-operator "$OUT/figures")
SCR=$(realpath -m --relative-to=docs/manual-operator "$OUT/screens")
(
  cd docs/manual-operator
  TEXINPUTS=../style/: BIBINPUTS=$(realpath ../manual-operator): latexmk -lualatex -interaction=nonstopmode -halt-on-error -file-line-error -silent \
    -outdir="$OUT/work" \
    -usepretex="\\providecommand\\refdir{$REF/}\\providecommand\\figdir{$FIG/}\\providecommand\\screendir{$SCR/}\\providecommand\\manualversion{$VERSION}\\providecommand\\manualdate{$DATE}" \
    fart-operator-manual.tex
) || {
  # -silent hides the error, so show it from the log
  grep -E -A4 '^(!|.*\.(tex|sty|bib):[0-9]+:)' "$OUT/work/fart-operator-manual.log" >&2 || true
  grep -E -A2 '^ERROR|^WARN' "$OUT/work/fart-operator-manual.blg" >&2 || true
  exit 1
}
# a \cite of a work that fart-references.bib does not have
if grep -E "Citation .* undefined" "$OUT/work/fart-operator-manual.log"; then
  echo "manual: undefined citations, see the lines above" >&2
  exit 1
fi
cp "$OUT/work/fart-operator-manual.pdf" "$OUT/fart-operator-manual.pdf.tmp"
mv -f "$OUT/fart-operator-manual.pdf.tmp" "$OUT/fart-operator-manual.pdf"
echo "manual: $1/fart-operator-manual.pdf ($(pdfinfo "$OUT/fart-operator-manual.pdf" | awk '/^Pages:/ {print $2}') pages), man pages in $1/man/"
