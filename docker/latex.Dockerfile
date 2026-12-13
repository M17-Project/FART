# Build image for the FART LaTeX documents (docs/brand, docs/manual-operator): LuaLaTeX, biber, latexmk.
# The fonts are not part of the image. They are in docs/style/fonts (SIL OFL).
# poppler-utils (pdftocairo) turns the logo pages into the SVG and PNG files.
# Python makes the reference chapters of the operator's manual from the tables of the code
# (docs/manual-operator/gen-reference.py), and with matplotlib the figures of the packet mascot
# (docs/style/packet/packet.py). GCC and CMake build the screen recorder of the LinHT field UI,
# whose frames are the screens of the manual (platform/linht/field-ui/dev/screens.sh).
#
#   make brand         # builds the image when it is missing, then the PDF
#   make manual
FROM debian:trixie-slim@sha256:a72b4433de1cf7d6bae0c4cee74d0547f58601a643b3375f070c51600d63b6b2

RUN apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
        texlive-luatex texlive-latex-recommended texlive-latex-extra texlive-pictures \
        texlive-science texlive-bibtex-extra texlive-lang-english biber latexmk \
        make curl unzip ca-certificates poppler-utils \
    && rm -rf /var/lib/apt/lists/*

RUN apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
        python3-minimal python3-matplotlib gcc libc6-dev cmake \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /workspace
CMD ["latexmk", "-v"]
