# Contributing to FART

FART is a hobby project of three radio amateurs, Vlastimil OK5VAS, Andreas OE3ANC and Wojciech
SP5WWP, and we work on it in our free time. We are glad for every kind of help, be it an issue, a
pull request, a report from your station or a donation to the
[M17 Foundation](https://m17foundation.org/). The first part of this file says what helps us most
at the moment and what you can expect from us, and the second part describes how we develop FART,
for anyone who prepares a change of the code.

## Issues first

What helps us most now is a well described issue. We prefer to collect issues, set the priorities
and write the code ourselves, because a pull request is code that somebody else wrote: we have to
read it, understand it, comment on it and wait for the fixes, and that often takes longer than the
change itself. A good issue looks like this:

- For a problem, say what you did, what you expected and what happened instead, and how we can repeat
  it. Add the version (`fartd --version`), the hardware, the profile and the part of the log or of
  the `fartctl` output that shows the problem.
- For a legal or regulatory question about FART in your country, give a link to the law, the licence
  conditions or the band plan and quote the paragraph that applies, so that we can read it
  ourselves.
- For an improvement, say why you need it and what it will be good for, ideally with the situation in
  which you missed it. The reason matters more to us than a proposed implementation.
- For other hardware: if you think FART could run on another radio or SDR, say why you think so: the
  transceiver chip, its interface to the host computer, the sample rates and the RF path. If we
  agree in the discussion under the issue that it can work, we need the hardware to develop and
  test on, either as a donation to the M17 Foundation for buying it, or sent to the development
  team after we agree on the details.

Pull requests are possible too, but please start with an issue. If we agree in the discussion
under the issue that you write the change, send the pull request and follow the rules in the
second part of this file. A pull request without such an agreement may wait a long time or be
closed.

## What to expect

FART is a free time project of three people, so please do not expect that we develop everything,
for free and at once. We keep the right to decline an issue, to leave something undone or to give
it a low priority, because our time is limited and we are only human. A short and clear issue has
the best chance of being solved soon.

## AI tools

Use AI tools and LLMs with FART as much as you like, to understand the code, to read the
documentation or to prepare a change. We use them too, and in our opinion it is the only
reasonable way to get things done in the limited time we all have for our hobbies. We only ask you
to keep these rules:

- An LLM never signs anything for you. No co-author line of a tool and no "generated with" in
  commits, pull requests, issues or comments, because the text is yours and you are responsible
  for what you post.
- Keep issues, comments and proposals short and written as one person writes to another. An LLM
  may help you write them, but nobody will read the long default answer of a chat, so give us the
  facts, the logs and your own conclusion.
- [Don't be a meat proxy](https://dontbeameatproxy.com/). Do not pass our answers to an LLM and
  its output back to us. If a tool helped you understand something, tell us in your own words what
  you found and what is still unclear to you.

## How we develop FART

This part describes how the three of us work on FART, and it applies in the same way to anyone who
prepares a change after we agreed on it in an issue. Most of it is ordinary practice, but some rules
come from mistakes we made, so they are written down.

A contribution is under the licence of the part of the repository that it changes, which is
GPL-3.0-or-later for code (see `LICENSE`) and CC BY 4.0 for documentation and logos (see
`LICENSES/CC-BY-4.0.txt`). By sending a change you agree to that. The table in the section
"Licence" of `README.md` says which licence covers which part.

### Branches and pull requests

`master` is the only long-lived branch, and it holds only finished and tested work. Nobody commits
to it directly, not even the three of us, so every change goes this way:

1. Make a branch from the newest `master` and do the work there.
2. Open a pull request against `master`. It holds one thing, a fix or a feature or a cleanup, and
   its description says in a few sentences why the change is made, what it does and how it was
   tested.
3. Wait for green CI, which is the check `ci` of the pull request. CI builds and tests with gcc and
   clang, with the sanitizers, cross builds the front end for the Cortex-M33 and runs the network
   simulation and the Wireshark test. A pull request runs each of these jobs only when it changes
   the files that the job reads, while a push to `master` runs all of them, because `master` must
   never be red.
4. One of the maintainers reviews and merges it.

Several small pull requests are better than one large one, because each can be read in one sitting
and a problem found later points to a small change. When a change builds on another one that is
not merged yet, open a stack: the second pull request has the branch of the first one as its base,
and GitHub moves it to `master` once the first is merged. We keep the history linear, so update a
branch by rebasing it on `master`, not by merging `master` into it. A force push
(`git push --force-with-lease`) is fine on your own branch of an open pull request and never on
`master`.

### Commits

A commit message follows these rules:

- Write the subject in the imperative or as a short noun phrase, with the area as a prefix, keep it
  to about 70 characters and leave out the final full stop, for example `mac: retry the ACK after a
  busy channel` and not `fixed stuff`.
- The body explains *why*, that is what was wrong or missing and why this solution was chosen,
  because the diff already shows *what*.
- Each commit holds one logical change, builds and passes the tests on its own, and the tests go in
  the same commit as the code they test.
- There are no AI attribution lines, no `Co-Authored-By` of a tool, no "Generated with" and no
  signature of an LLM. You are the author of the code and you are responsible for it, whatever
  tool helped you write it.

### Code

The code is C11 (GNU11), built with CMake and Ninja, and follows these rules:

- The build must be clean with `-Wall -Wextra` (CI adds `-Werror`) on gcc and clang.
- Keep the layers apart: the MAC knows nothing about the PHY, the radio or IP. The contract headers
  in `include/fart/` are the interface between the layers.
- Time inside a station is a sample index, not wall-clock time.
- The front end library in `src/phy/fe` (receiver and transmitter between the coded bits and the
  samples of the converter) also runs on the Cortex-M33 of the LinHT, so its code calls no
  `malloc()`, has no `double` and reads no clock. Every object takes its memory in one block from
  its caller, and `scripts/fe-m33/build.sh` checks the cross build as CI does.
- Every random process takes a seed, so a test with the same seed gives the same result.
- New code comes with a test in `tests/<area>/`, registered with `add_test`. A test that fails only
  sometimes is a bug until proven otherwise: find the race and fix its cause, and do not hide it
  with a retry or a longer sleep.
- Code that nothing uses any more is deleted, because git keeps the history. A renamed function,
  configuration key or command is renamed everywhere at once, without an alias for the old name,
  and the release notes say so.
- When you add a control command, output field, configuration key or command line option of
  `fartd` or `fartctl`, document it in the same commit in its row of the `.def` table
  (`src/daemon/*.def`, `tools/fartctl/*.def`). The compiler and the test `doc_reference` check that
  the rows exist, and the help texts, the man pages and the operator's manual are made from them
  ([`docs/README.md`](docs/README.md)).
- Files that a script makes from files in the tree are not committed. The build makes them
  (`add_custom_command` with the script and its inputs in `DEPENDS`, output in the build
  directory), so they never go stale against their source. Examples are the rate table
  `ratetab.c`, made from the receiver calibration in `src/phy/ratecal/`, and the base graph of the
  LDPC code `ldpc_bg2.inc`, which `scripts/phy/ldpc_bg2_gen.py` reads from the archive of
  3GPP TS 38.212 that the build downloads and checks against its SHA-256 hash. Reference vectors of
  other implementations (`tests/phy/data/`) stay in git, because no script in the tree can make
  them, and so do the logo files and the sticker image in `docs/images/`, so that the README shows
  them.
- Builds and scripts write only to `build/`, never into a source folder.
- Each source file starts with `/* SPDX-License-Identifier: GPL-3.0-or-later */` (`#` or `--`
  comments in scripts). Code under `third_party/` keeps its own licence. A file that cannot carry a
  comment, such as an image, a font or a JSON file, gets its licence and copyright from an entry in
  `REUSE.toml`, and the CI job `reuse` fails when `reuse lint` finds a file without them.
- Numbers in the documentation (README files, documents in `docs/` and `platform/`, comments) come
  from a tool or a test in this repository, or are marked as estimates with their formula. Before
  you describe how FART behaves on the air, check it in the code.

### Tests

The build and the tests that every change must pass are in the section "Build and test" of
[`README.md`](README.md), together with the network simulation in Docker. CI also builds the same
code with AddressSanitizer and UndefinedBehaviorSanitizer, which finds most memory errors before a
review does:

    cmake -S . -B build-asan -G Ninja -DCMAKE_BUILD_TYPE=Debug \
        -DCMAKE_C_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer" \
        -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address,undefined"
    ninja -C build-asan && ctest --test-dir build-asan

A change of the Wireshark dissector runs `scripts/test-wireshark.sh` as well, which needs the
image `fart-sim:dev` of the README.

### Releases

A release is a tag on `master`, so it is always a commit that passed the full CI. Releases are
tagged by date and never by a version number: the tag is `vYYYY.MM.DD`, the day of the release, and
a second release of the same day is `vYYYY.MM.DD-1`, then `-2` and so on. The first public release
is `v2026.12.13`. The short hash of the commit is not part of the tag, because the installer name
and the release notes carry it: the installer of the tag `v2026.12.13` at commit `1a2b3c4` is
`fart-linht-revC-v2026.12.13-1a2b3c4-aarch64.run`, and both `fartd --version` and the installer's
`--version` print `v2026.12.13-1a2b3c4`.

The push of the tag runs the workflow `ci` with all its jobs. The job `release-tag` checks the form
of the tag and that its commit is on `master`, and the job `release` then publishes the GitHub
release with the files of the list `ASSETS` in [`scripts/release.py`](scripts/release.py) and
their `SHA256SUMS`: the LinHT installer, the Raspberry Pi installer, the getting started guide, the
operator's manual and the brand guide. A tag on a commit outside `master` fails and publishes nothing.

The release notes are the file `docs/releases/TAG.md` when it exists, written by hand in the style
of the documentation. Without it the script lists the commit subjects since the previous release,
grouped by the prefix before the colon, so a short file is worth writing when the list would not
tell an operator what changed. The script adds the commit and the list of files at the end in both
cases.

To make a release:

1. Check that the commit to release is on `master` and that its CI run is green.
2. Write `docs/releases/TAG.md` if the release needs more than the commit list, and land it on
   `master` first.
3. Try the release without publishing it: start the workflow `ci` by hand on the branch with
   `release_tag` set to the tag (`gh workflow run ci --ref BRANCH -f release_tag=TAG`). The job
   `release` then keeps the files and the notes as the artifact `release-dry-run`, and you can
   install that file on a station.
4. Tag and push: `git tag -a TAG -m "FART TAG" COMMIT && git push origin TAG`.
5. Watch the run (`gh run list --branch TAG`) and check the release page.

A wrong release is deleted together with its tag and made again under the next free tag, so that a
published name never changes its content.

### Language

Everything in the repository is in English, which includes code, comments, commit messages and
documentation. Plain technical English with the proper terms of the field is what we aim for, and
a sentence should carry a fact together with its reason.

### Radio

FART drives real transmitters. Transmit with this code only when you hold a licence for the band,
and never without an antenna, a dummy load or a cable with attenuators on the output. The PA stays
locked until you open its lock, and the operator's manual describes the safety
defaults in the chapter "Transmit power, PA and safety", section "PA lock and drive limit". Two
rules of the code protect the people around a station, so a change must keep them: a station does not transmit
while the channel is busy, and on each platform only one program drives the transceiver, the PA and
the RF switch.

73 and thank you,

Vlastimil OK5VAS, Andreas OE3ANC and Wojciech SP5WWP
