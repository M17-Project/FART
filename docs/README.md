# Documents

This folder holds the documents of FART that are built as PDFs, and the style they share. The
PDFs are made by `make` in the top folder inside the LaTeX container
([`docker/latex.Dockerfile`](../docker/latex.Dockerfile)) and are never stored in the repository.
CI builds them in the workflow `ci` and keeps them as artifacts of the run.

| Folder | Document | Build | Result |
|---|---|---|---|
| [`getting-started/`](getting-started) | the guide for newcomers: a first link with a Raspberry Pi and the SX1255 HAT, and how FART works | `make getting-started` | `build/getting-started/fart-getting-started.pdf` |
| [`manual-operator/`](manual-operator) | the operator's manual: install, the LinHT, a reference for every program, command, output field and setting | `make manual` | `build/manual/fart-operator-manual.pdf`, man pages in `build/manual/man/` |
| [`brand/`](brand) | the brand guide and the logo files | `make brand` | `build/brand/fart-brand.pdf` |
| [`style/`](style) | the LaTeX style of the three documents, with the fonts ([`style/README.md`](style/README.md)) | | |
| [`readme/`](readme) | the drawings of the top-level README, as LaTeX and TikZ sources | `make readme-figures` | `docs/images/readme-*.png`, SVG copies in `build/readme/` |
| [`images/`](images) | the logo files and the drawings that the README shows | `make brand-images`, `make readme-figures` | |

A specification of FART (the PHY, the MAC and the profiles as they are on the air, for people who
write another implementation) is planned as another document in `spec/`, with the same style and
its own `make` target. It is to describe the on-air protocol, while the operator's manual covers
installation, operation and the program reference, so that the two documents do not repeat each
other.

## When CI builds a PDF

Every document has its own job in the workflow `ci`: `manual` builds the operator's manual and then
the getting started guide, and `brand` builds the brand guide. A LaTeX build costs minutes, so the
rule is the same for all of them:

- On `master` and on a release tag every PDF job runs on every push, so the PDFs of a `master`
  commit always exist and belong to the installer of the same run.
- On any other branch and in a pull request a PDF job runs only when the sources of its document
  changed. These are the folder of the document, the shared [`style/`](style), the LaTeX image
  ([`docker/latex.Dockerfile`](../docker/latex.Dockerfile)) and, for the manual, the tables its
  reference is made from (`src/daemon/*.def`, `tools/fartctl/*.def`) and the LinHT field UI, whose
  screens it draws from the code.
- The `Makefile`, the workflow file and the scripts in `.github/` are in the filter of every PDF
  job, so a change to them builds every document. Start the workflow by hand to run every job on
  the branch.

A new document gets its own filter in the job `changes`, the same condition on its job and its job
in the `needs` of the job `ci`, which is the one required check of a pull request. When it
belongs to a release, it also gets one line in the list `ASSETS` of
[`scripts/release.py`](../scripts/release.py) and its job in the `needs` of the job `release`
(CONTRIBUTING.md, section "Releases").

## The getting started guide and the manual

The guide in [`getting-started/`](getting-started) is short and written by hand, and it points to
the manual for every detail with real cross references: `\details{LABEL}` prints "Details are in
section N of the operator's manual." with a link into `fart-operator-manual.pdf`. The other forms
are `\mref`, `\mchap` and `\detailsch`. The package `xr-hyper` reads the labels from the
`.aux` file of the manual, so `make getting-started` builds the manual first when `build/manual`
has none, and CI builds the guide in the job `manual` right after the manual.

[`getting-started/build.sh`](getting-started/build.sh) fails when a reference names a label that
the manual or the guide does not have, so a renamed section of the manual shows up in the next
build, and the test `doc_reference` checks the `\cmd`, `\key` and `\field` of the guide as it does
for the manual. The guide shows the screens of the LinHT field UI that the manual build draws.

The screenshots of the web UI in [`getting-started/images/`](getting-started/images) are stored,
because the LaTeX image has no browser (the next section says which other built files are stored).
[`getting-started/web-screens.py`](getting-started/web-screens.py) makes them again from `fart-web`
running against `tools/web/mock-fartd.py`, with a headless Chromium of Playwright:

    uv run --with playwright python3 docs/getting-started/web-screens.py

Run it after a visible change of the web UI and commit the new PNG files with the change.

## Images stored in the repository

Two kinds of built files are stored in the repository, although everything else that a build makes
is not: the screenshots of the web UI above, and the files in [`images/`](images), because GitHub
shows the images of a README from the repository. The logo files come from the brand
guide (`make brand-images`). The drawings of the top-level README are the pages of
[`readme/readme-figures.tex`](readme/readme-figures.tex). They use the same style, the same LinHT
drawing and the same packet mascot as the manual. The addresses in them are the ones that `fartd`
assigns, and the comment at the top of the file says where each one comes from.

When you change a drawing, run `make readme-figures` and commit the new PNG files together with the
source. The job `readme-figures` of CI runs `make readme-figures-check`, which builds the pages
again and fails when a stored PNG differs from the fresh one, so a drawing cannot drift from its
source. On a branch the job runs when `readme/`, the stored drawings, the style or the LaTeX image
changed.

## How the manual stays current

The manual has two kinds of chapters. The hand-written chapters in
[`manual-operator/chapters/`](manual-operator/chapters) explain concepts and procedures. The
reference chapters are not written in this folder at all, because they are generated from tables
that the programs themselves compile:

| Table | What it documents | Who else uses it |
|---|---|---|
| [`src/daemon/ctl_cmds.def`](../src/daemon/ctl_cmds.def) | the commands of the control socket | `fartd` refuses a command without a row, `fartctl help` |
| [`src/daemon/ctl_fields.def`](../src/daemon/ctl_fields.def) | every field of the responses, with its unit | `ctl.c` compiles only when each field it prints has a row, `fartctl help COMMAND` |
| [`src/daemon/config_keys.def`](../src/daemon/config_keys.def), [`profile_keys.def`](../src/daemon/profile_keys.def) | the keys of `fartd.ini` with default and values | the parser of `fartd`, `fartd --help-config` |
| [`src/daemon/fartd_opts.def`](../src/daemon/fartd_opts.def), [`tools/fartctl/fartctl_opts.def`](../tools/fartctl/fartctl_opts.def) | the command line options | the option parser and `--help` of the two programs |

The programs that the installers put on a station are described in
[`manual-operator/tools/`](manual-operator/tools), one file `NAME.def` per program in the same
X-macro form. Such a file gives the synopsis, the paragraphs, the tables of options or commands,
the exit status and the files of its program. The comment at `class Tool` in the generator lists
the rows and the markup of the text. `fartd.def` and `fartctl.def` hold the first sections of the
chapters on these two programs, and their options come from the tables above. `man` and the two
daemons of LinHT-utils come from other authors, so chapter `34-tools.tex` describes them by hand.

[`manual-operator/gen-reference.py`](manual-operator/gen-reference.py) turns all these files into
the reference chapters, the sections of the programs and the man pages at build time. Each program
gets a page in section 1 or 8 with the same text as its section of the manual, and the tables of
the configuration give `fartd.ini(5)`. An installer names the programs of its payload, so it ships
only their pages.

When you add a command, a field, a key or an option, you add its row with the text in the same
commit, and the build tells you when you forget. The test `doc_reference` (part of `ctest`, so it
runs in every build job of CI) fails in these cases:

- A row has no text, the text is not a sentence, or a key that ends in a unit (`_ms`, `_hz`) has
  another unit.
- A field has a row but `ctl.c` no longer prints it, or a section belongs to no command.
- A hand-written chapter names a command (`\cmd{}`), a key (`\key{}`) or a field (`\field{}`) that
  does not exist, for example after a rename.
- A program that the LinHT installer puts on the unit has no file in `manual-operator/tools/`, or
  no chapter has the `\input{\refdir tool-NAME}` of such a file.
- The text of a program has markup that the generator does not know, or an `@see{}` names a label
  that the manual does not have.
- The `--help` of a program has an option that its section does not name. A program for
  development, such as `fart-channeld`, has its section in `tools/README.md` instead.

The test `config` checks in addition that every default in `config_keys.def` is the default that
`fartd` really starts with.

## Writing a chapter

A chapter is plain LaTeX with a few macros, which are defined and explained in
[`manual-operator/fart-manual.sty`](manual-operator/fart-manual.sty), shared by the manual and the
getting started guide: `\prog`,
`\file`, `\opt`, `\cmd`, `\key`, `\field`, `\val` and `\kbd` for names, `\screen` for a screen
of the LinHT field UI, and the boxes `note`, `warning` and `notyet`. A text that uses an outside work, such as
a standard, an RFC, a paper or a data sheet, cites it with `\cite{KEY}`. The entry goes into
[`manual-operator/fart-references.bib`](manual-operator/fart-references.bib), which both documents
share, with the data checked against the publisher, and a field that cannot be checked is left out. The packet mascot appears
only once, in the introduction, where three figures greet the reader in the languages of the three
authors. They are drawn from [`manual-operator/mascots.json`](manual-operator/mascots.json), and the
manual has no other mascot.

The documents are under the Creative Commons Attribution 4.0 International licence
([`LICENSES/CC-BY-4.0.txt`](../LICENSES/CC-BY-4.0.txt)), and the scripts are code under
GPL-3.0-or-later.
