# SPDX-License-Identifier: GPL-3.0-or-later
#
# package-notices.sh: the file THIRD-PARTY of an installer and the licence
# texts next to it, in opt/fart/share/doc of the payload. The build.sh of
# each installer sources this file after it has set doc (that folder) and
# die, and calls:
#
#   notices_begin VERSION COMMIT
#   notice NAME VERSION LICENCE PART SOURCE [FILE...]
#   notice_text TEXT...
#
# notices_begin writes the head of THIRD-PARTY with the licences of FART
# itself and copies their texts from LICENSES/ of the tree. notice appends
# one entry and copies each FILE to licences/NAME-BASENAME. A FILE that
# does not exist stops the build, so that a package never names a licence
# text that it does not carry. notice_text adds a paragraph to the last
# entry. Plain POSIX sh: the builds run it with the sh of the container.

notices_wrap() { # TEXT: a paragraph in lines of 72 columns, indented by two
    # spaces; a word is never split, so that a URL stays whole
    printf '%s\n' "$*" | awk '{
        l = ""
        for (i = 1; i <= NF; i++) {
            if (l != "" && length(l) + 1 + length($i) > 72) { print "  " l; l = "" }
            l = (l == "") ? $i : l " " $i
        }
        if (l != "") print "  " l
    }'
}

notices_begin() { # VERSION COMMIT
    mkdir -p "$doc/licences"
    nt_url=$(sed -n 's/^SPDX-PackageDownloadLocation = "\(.*\)"$/\1/p' REUSE.toml)
    [ -n "$nt_url" ] || die "notices: no SPDX-PackageDownloadLocation in REUSE.toml"
    for nt_l in GPL-3.0-or-later CC-BY-4.0 OFL-1.1; do
        cp "LICENSES/$nt_l.txt" "$doc/licences/$nt_l.txt" || die "notices: LICENSES/$nt_l.txt"
    done
    {
        echo "Third-party parts of FART $1"
        echo
        notices_wrap "FART is licensed under GPL-3.0-or-later, its documentation and" \
            "the files of the web page under CC-BY-4.0, and the fonts under OFL-1.1." \
            "The texts of these licences are in licences/. The source of this" \
            "package is the commit $2 of $nt_url."
        echo
        notices_wrap "The programs of this package contain the parts below, which other" \
            "people wrote. Each entry gives the licence of the part, the files of" \
            "the package that hold it, where its exact source is, and the licence" \
            "texts and copyright notices in licences/ that come with it. SOURCES" \
            "lists the same pinned sources in a form for scripts."
    } > "$doc/THIRD-PARTY"
}

notice() { # NAME VERSION LICENCE PART SOURCE [FILE...]
    nt_name=$1 nt_ver=$2 nt_lic=$3 nt_part=$4 nt_src=$5
    shift 5
    nt_texts=
    for nt_f in "$@"; do
        [ -f "$nt_f" ] || die "notices: $nt_name: no file $nt_f"
        nt_t=licences/$nt_name-$(basename "$nt_f")
        cp "$nt_f" "$doc/$nt_t"
        nt_texts="$nt_texts $nt_t"
    done
    {
        echo
        echo "$nt_name $nt_ver"
        echo "  Licence: $nt_lic"
        notices_wrap "In: $nt_part" | sed '2,$s/^/    /'
        notices_wrap "Source: $nt_src" | sed '2,$s/^/    /'
        [ -z "$nt_texts" ] || notices_wrap "Texts:$nt_texts" | sed '2,$s/^/    /'
    } >> "$doc/THIRD-PARTY"
}

notice_text() { # TEXT...
    { echo; notices_wrap "$*"; } >> "$doc/THIRD-PARTY"
}

# The copyright lines of the source files under DIR..., without the comment
# marks around them, one of each: the notices that BSD-3-Clause asks to
# reproduce with a binary, for parts whose licence file has none.
notices_copyrights() { # OUTFILE DIR...
    nt_out=$1
    shift
    grep -rhiE '^[[:space:]/*#;!-]*copyright' "$@" |
        sed -e 's/^[[:space:]/*#;!-]*//' -e 's/[[:space:]*/]*$//' | LC_ALL=C sort -u > "$nt_out"
    [ -s "$nt_out" ] || die "notices: no copyright lines in $*"
}
