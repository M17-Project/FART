#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Build the getting started guide (runs inside the LaTeX image, from the repository root).
#   build.sh <out dir> <manual dir> [version] [date]   e.g. build/getting-started build/manual
# The guide names sections of the operator's manual with real cross references (xr-hyper reads
# <manual dir>/work/fart-operator-manual.aux) and shows the screens of the LinHT field UI that the
# manual build drew into <manual dir>/screens/, so docs/manual-operator/build.sh must have run
# first. A reference to a label that the manual or the guide does not have fails the build.
# Output: <out>/fart-getting-started.pdf.
set -euo pipefail
OUT=$(realpath -m "$1")
MAN=$(realpath -m "$2")
VERSION=${3:-}
DATE=${4:-}
AUX=$MAN/work/fart-operator-manual.aux
[ -f "$AUX" ] || { echo "getting-started: $AUX is missing, build the manual first" >&2; exit 1; }
[ -d "$MAN/screens" ] || { echo "getting-started: $MAN/screens is missing" >&2; exit 1; }
mkdir -p "$OUT/work"
REL=$(realpath -m --relative-to=docs/getting-started "$MAN")
(
  cd docs/getting-started
  TEXINPUTS=./:../manual-operator/:../style/: BIBINPUTS=$(realpath ../manual-operator): latexmk -lualatex -interaction=nonstopmode -halt-on-error \
    -file-line-error -silent -outdir="$OUT/work" \
    -usepretex="\\providecommand\\manualaux{$REL/work/fart-operator-manual}\\providecommand\\screendir{$REL/screens/}\\providecommand\\manualversion{$VERSION}\\providecommand\\manualdate{$DATE}" \
    fart-getting-started.tex
) || {
  # -silent hides the error, so show it from the log
  grep -E -A4 '^(!|.*\.(tex|sty):[0-9]+:)' "$OUT/work/fart-getting-started.log" >&2 || true
  exit 1
}
LOG=$OUT/work/fart-getting-started.log
if grep -E "Reference .* undefined|There were undefined references|Label .* multiply defined" "$LOG"; then
  echo "getting-started: undefined or duplicate references, see the lines above ($LOG)" >&2
  exit 1
fi
cp "$OUT/work/fart-getting-started.pdf" "$OUT/fart-getting-started.pdf.tmp"
mv -f "$OUT/fart-getting-started.pdf.tmp" "$OUT/fart-getting-started.pdf"
echo "getting started: $1/fart-getting-started.pdf ($(pdfinfo "$OUT/fart-getting-started.pdf" | awk '/^Pages:/ {print $2}') pages)"
