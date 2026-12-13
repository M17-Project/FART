#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Build the reference of the operator's manual and the man pages.

Both are made from the X-macro tables that fartd and fartctl compile
(src/daemon/*.def, tools/fartctl/fartctl_opts.def). Those tables describe
the commands of the control socket, the fields of their responses, the
keys of fartd.ini and the command line options. This script reads the same
files and

  check             tests them and the hand-written chapters (ctest doc_reference)
  tex OUTDIR        writes the LaTeX reference chapters
  man OUTDIR VERSION [PROGRAM...]
                    writes the man pages: one per program of docs/manual-operator/tools/,
                    and fartd.ini(5). With programs named, only theirs (an installer
                    passes the content of its bin folder) and fartd.ini(5) with fartd
  keys FILE         writes the keys of fartd.ini, one per line under its
                    [section], for the configuration merge of the LinHT and
                    Raspberry Pi installers (platform/linht/package/conf-merge.py
                    --keys-from)

The programs that a station installs are described in docs/manual-operator/tools/,
one file NAME.def per program, from which the same script writes the section of
the manual (tool-NAME.tex) and the man page. docs/README.md has the rules and the
form of these files. Nothing the script writes is stored in the repository.
"""
import glob
import os
import re
import subprocess
import sys

ROOT = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", ".."))
DAEMON = os.path.join(ROOT, "src", "daemon")
CHAPTERS = os.path.join(ROOT, "docs", "manual-operator", "chapters")
TOOLS = os.path.join(ROOT, "docs", "manual-operator", "tools")
# the getting started guide uses the same \cmd, \key and \field, checked in the same way
GUIDE = os.path.join(ROOT, "docs", "getting-started")

# Unit that a key must have when its name ends like this.
SUFFIX_UNIT = [("_dbfs", ("dBFS",)), ("_dbm", ("dBm",)), ("_db", ("dB", "dBFS")), ("_hz", ("Hz",)),
               ("_ms", ("ms",)), ("_us", ("us",)), ("_s", ("s",)), ("_c", ("degC",))]
KEY_TYPES = {"K_STR": "text", "K_U8": "integer", "K_U16": "integer", "K_U32": "integer",
             "K_U64": "integer", "K_BOOL": "yes or no", "K_DBL": "number"}


class Problem(Exception):
    pass


# ------------------------------------------------------------ the .def files

def strip_comments(text):
    return re.sub(r"/\*.*?\*/", lambda m: re.sub(r"[^\n]", " ", m.group(0)), text, flags=re.S)


def parse_def(path):
    """Rows of an X-macro file: [(MACRO, [argument, ...], line)]. An argument
    is an identifier or number (str) or a string (adjacent literals joined)."""
    text = strip_comments(open(path, encoding="utf-8").read())
    rows, i, n = [], 0, len(text)
    name = os.path.relpath(path, ROOT)

    def line(pos):
        return text.count("\n", 0, pos) + 1

    while True:
        m = re.compile(r"\s*").match(text, i)
        i = m.end()
        if i >= n:
            return rows
        m = re.compile(r"([A-Z_]+)\s*\(").match(text, i)
        if not m:
            raise Problem("%s:%d: expected MACRO(...)" % (name, line(i)))
        start, macro, args, i = i, m.group(1), [], m.end()
        while True:
            i = re.compile(r"\s*").match(text, i).end()
            if text[i] == '"':
                val = ""
                while text[i] == '"':
                    m = re.compile(r'"((?:[^"\\\n]|\\.)*)"\s*').match(text, i)
                    if not m:
                        raise Problem("%s:%d: bad string" % (name, line(i)))
                    val += m.group(1)
                    i = m.end()
                if "\\" in val:
                    raise Problem("%s:%d: no backslash in a documentation string" % (name, line(start)))
                args.append(val)
            else:
                m = re.compile(r"[A-Za-z0-9_]+\s*").match(text, i)
                if not m:
                    raise Problem("%s:%d: bad argument of %s" % (name, line(i), macro))
                args.append(m.group(0).strip())
                i = m.end()
            if text[i] == ",":
                i += 1
            elif text[i] == ")":
                i += 1
                break
            else:
                raise Problem("%s:%d: expected , or ) in %s" % (name, line(i), macro))
        rows.append((macro, args, line(start)))


class Tables:
    def __init__(self):
        self.cmds = []          # dict(word, args, output, summary, doc)
        self.sections = {}      # name -> dict(doc, fields=[(key, unit, doc)])
        self.tables = {}        # name -> dict(doc, fields=[(column, unit, doc)])
        self.order = []         # ("section" | "table", name) in file order
        self.keys = []          # dict(section, name, type, default, values, unit, doc)
        self.key_sections = []  # (name, doc) in file order
        self.directives = []    # (name, values, doc)
        self.pkeys = []         # dict(name, default, values, unit, doc)
        self.psection = ""
        self.opts = {}          # program -> [dict(short, long, arg, key, doc)]
        self.problems = []

    def bad(self, text):
        self.problems.append(text)

    def load(self):
        need = {"CTL_CMD": 5, "CTL_SECTION": 2, "CTL_TABLE": 2, "CTL_F": 4, "CTL_C": 4, "KEY": 8,
                "KEYS": 6, "SECTION": 2, "DIRECTIVE": 3, "PKEY": 5, "PSECTION": 1, "OPT": 5}

        def rows(path, allowed):
            for macro, a, ln in parse_def(path):
                if macro not in allowed or len(a) != need[macro]:
                    raise Problem("%s:%d: %s with %d arguments" %
                                  (os.path.relpath(path, ROOT), ln, macro, len(a)))
                yield macro, a

        for _, a in rows(os.path.join(DAEMON, "ctl_cmds.def"), ("CTL_CMD",)):
            self.cmds.append(dict(word=a[0], args=a[1], output=a[2].split(), summary=a[3], doc=a[4]))
        for macro, a in rows(os.path.join(DAEMON, "ctl_fields.def"),
                             ("CTL_SECTION", "CTL_TABLE", "CTL_F", "CTL_C")):
            kind = "section" if macro in ("CTL_SECTION", "CTL_F") else "table"
            group = self.sections if kind == "section" else self.tables
            if macro in ("CTL_SECTION", "CTL_TABLE"):
                if a[0] in group:
                    self.bad("ctl_fields.def: %s %s twice" % (kind, a[0]))
                group[a[0]] = dict(doc=a[1], fields=[])
                self.order.append((kind, a[0]))
            elif a[0] not in group:
                self.bad("ctl_fields.def: %s.%s comes before its %s row" % (a[0], a[1], kind))
            else:
                group[a[0]]["fields"].append((a[1], a[2], a[3]))
        for macro, a in rows(os.path.join(DAEMON, "config_keys.def"),
                             ("KEY", "KEYS", "SECTION", "DIRECTIVE")):
            if macro == "SECTION":
                self.key_sections.append((a[0], a[1]))
            elif macro == "DIRECTIVE":
                self.directives.append((a[0], a[1], a[2]))
            elif macro == "KEY":
                self.keys.append(dict(section=a[0], name=a[1], type=KEY_TYPES[a[2]], default=a[4],
                                      values=a[5], unit=a[6], doc=a[7]))
            else:
                self.keys.append(dict(section=a[0], name=a[1], type="", default=a[2], values=a[3],
                                      unit=a[4], doc=a[5]))
        for macro, a in rows(os.path.join(DAEMON, "profile_keys.def"), ("PKEY", "PSECTION")):
            if macro == "PSECTION":
                self.psection = a[0]
            else:
                self.pkeys.append(dict(name=a[0], default=a[1], values=a[2], unit=a[3], doc=a[4]))
        for prog, path in (("fartd", os.path.join(DAEMON, "fartd_opts.def")),
                           ("fartctl", os.path.join(ROOT, "tools", "fartctl", "fartctl_opts.def"))):
            self.opts[prog] = [dict(short=a[0], long=a[1], arg=a[2], key=a[3], doc=a[4])
                               for _, a in rows(path, ("OPT",))]
        return self


# ------------------------------------------------------------ tool pages

# The programs whose page is a chapter of the manual: their SEC rows are
# sections of that chapter, and the chapter has the heading.
CHAPTER_TOOLS = ("fartd", "fartctl")
# Installed programs that the manual describes by hand, because their own
# man page comes from their authors: man is mandoc.
HAND_TOOLS = ("man",)
# Man pages that are made from the tables, not from a tool page, and the
# chapters of the manual that they hold.
TABLE_PAGES = {"ch:fartd-ini": ("fartd.ini(5)", ""), "ini:profile": ("fartd.ini(5)", ""),
               "ch:fartctl": ("fartctl(1)", ""), "sec:fartctl-commands": ("fartctl(1)", "COMMANDS"),
               "ch:fields": ("fartctl(1)", "OUTPUT")}
TOOL_ROWS = {"TOOL": 3, "SYNOPSIS": 1, "P": 1, "CODE": 1, "TABLE": 3, "ROW": 2, "WARNING": 1,
             "OPTIONS": 1, "SEC": 3, "SUB": 2}
TEXT_ARGS = {"SYNOPSIS": (0,), "P": (0,), "CODE": (0,), "TABLE": (0, 1), "ROW": (0, 1),
             "WARNING": (0,), "SEC": (0,), "SUB": (0,)}
MARKUP = re.compile(r"@(opt|prog|file|key|cmd|field|kbd|val|see|q)\{([^{}]*)\}|'([^' ][^']*)'")
CODE_MARKUP = re.compile(r"@(q)\{([^{}]*)\}")
UNIT_AFTER_NUMBER = re.compile(r"(\d) (?=(?:s|ms|us|min|h|dB|dBm|dBFS|Hz|kHz|MHz|GHz|mW|W|V|mA|mAh"
                               r"|km|m|cm|A|kS/s|KiB|MiB|\\%)(?![\w-]))")


class Tool:
    """One program, from docs/manual-operator/tools/NAME.def:

    TOOL("name", SECTION, "summary")  first row: the man section (1 or 8) and
                                      the line of the NAME section of the page
    SYNOPSIS("line")                  a line of the synopsis
    P("text")                         a paragraph
    CODE("line")                      a line of a code block
    TABLE("head", "head", "width")    a table of two columns, the first WIDTH wide
    ROW("term", "text")               a row of the table above
    WARNING("text")                   a warning box
    OPTIONS(prog)                     the options of fartd_opts.def or fartctl_opts.def
    SEC("title", "label", "MAN")      a section, MAN is its heading in the man page
    SUB("title", "label")             a subsection

    Label may be empty. The text is plain ASCII, as in the other tables, with
    'word' for a name in the code font and @opt{..}, @prog{..}, @file{..},
    @key{..}, @cmd{..}, @field{..}, @kbd{..}, @val{..} for the macros of the
    same names, @q{..} for text in double quotes and @see{label} for a
    reference to the manual."""

    def __init__(self, path):
        self.path = os.path.relpath(path, ROOT)
        self.rows = []
        for macro, a, ln in parse_def(path):
            if TOOL_ROWS.get(macro) != len(a):
                raise Problem("%s:%d: %s with %d arguments" % (self.path, ln, macro, len(a)))
            self.rows.append((macro, a))
        if not self.rows or self.rows[0][0] != "TOOL":
            raise Problem("%s: the first row must be TOOL" % self.path)
        self.name, self.section, self.summary = self.rows[0][1]
        self.labels = {"tool:" + self.name: self.name}
        for macro, a in self.rows:
            if macro in ("SEC", "SUB") and a[1]:
                self.labels[a[1]] = a[0]

    def page(self):
        return "%s(%s)" % (self.name, self.section)

    def texts(self):
        """(macro, text) of every argument that is text of the page."""
        for macro, a in self.rows[1:]:
            for i in TEXT_ARGS.get(macro, ()):
                yield macro, a[i]


def load_tools():
    tools = {}
    for path in sorted(glob.glob(os.path.join(TOOLS, "*.def"))):
        tool = Tool(path)
        tools[tool.name] = tool
    return tools


def tex_plain(s):
    s = re.sub(r"([&%$#_{}])", r"\\\1", s)
    s = s.replace("~", r"\textasciitilde{}").replace("^", r"\textasciicircum{}")
    s = s.replace("<", r"\textless{}").replace(">", r"\textgreater{}").replace("|", r"\textbar{}")
    s = re.sub(r"(\d) degC\b", r"\1\\,\\textdegree C", s)
    s = re.sub(r"\bFART\b", r"\\FART{}", s)
    s = re.sub(r"(?<![\w$-])-(?=\d)", r"$-$", s)
    return UNIT_AFTER_NUMBER.sub(r"\1\\,", s)


def tex_see(label):
    return "%s~\\ref{%s}" % ("chapter" if label.startswith("ch:") else "section", label)


def tex_text(s):
    out, pos = [], 0
    for m in MARKUP.finditer(s):
        out.append(tex_plain(s[pos:m.start()]))
        mac, arg = m.group(1), m.group(2)
        if mac is None:
            out.append(r"\val{%s}" % code(m.group(3)))
        elif mac == "see":
            out.append(tex_see(arg))
        elif mac == "q":
            out.append("``%s''" % tex_text(arg))
        elif mac == "kbd":
            out.append(r"\kbd{%s}" % tex_plain(arg))
        else:
            out.append("\\%s{%s}" % (mac, code(arg)))
        pos = m.end()
    return "".join(out) + tex_plain(s[pos:])


def code_text(s):
    return CODE_MARKUP.sub(lambda m: '"%s"' % m.group(2), s)


def tool_tex(t, tool, expand_options=False):
    """The LaTeX of a tool page. With expand_options the OPTIONS rows give
    the names of the options, for the checks, and not the \\input."""
    chapter = tool.name in CHAPTER_TOOLS
    out = [] if chapter else [r"\section{%s}\label{tool:%s}" % (tex_plain(tool.name), tool.name), ""]
    rows = tool.rows[1:] + [("END", [])]
    i = 0
    while i < len(rows):
        macro, a = rows[i]
        if macro in ("SYNOPSIS", "CODE"):
            lines = []
            while rows[i][0] == macro:
                lines.append(code_text(rows[i][1][0]))
                i += 1
            out += [r"\begin{code}"] + lines + [r"\end{code}", ""]
            continue
        if macro == "TABLE":
            out += [r"\begin{tabularx}{\linewidth}{@{}P{%s}L@{}}" % a[2], r"\toprule",
                    r"\hd{%s} & \hd{%s} \\" % (tex_text(a[0]), tex_text(a[1])), r"\midrule"]
            i += 1
            while rows[i][0] == "ROW":
                out.append(r"%s & %s \\" % (tex_text(rows[i][1][0]), tex_text(rows[i][1][1])))
                i += 1
            out += [r"\bottomrule", r"\end{tabularx}", ""]
            continue
        if macro == "P":
            out += [tex_text(a[0]), ""]
        elif macro == "WARNING":
            out += [r"\begin{warning}", tex_text(a[0]), r"\end{warning}", ""]
        elif macro == "OPTIONS":
            if expand_options:
                out += [r"\opt{--%s}" % o["long"] for o in t.opts[a[0]]]
            else:
                out += [r"\input{\refdir ref-%s-options}" % a[0], ""]
        elif macro in ("SEC", "SUB"):
            level = ("section", "subsection", "subsubsection")[(macro == "SUB") + (not chapter)]
            out.append("\\%s{%s}%s" % (level, tex_text(a[0]), r"\label{%s}" % a[1] if a[1] else ""))
            out.append("")
        elif macro == "ROW":
            raise Problem("%s: ROW without TABLE" % tool.path)
        i += 1
    return out


def man_text(s, tool, tools):
    def page(label):
        if label in tool.labels:
            return 'section "%s"' % tool.labels[label] if label != "tool:" + tool.name else tool.name
        for other in tools.values():
            if label in other.labels:
                return "\\fB%s\\fR(%s)" % (roff(other.name), other.section)
        if label in TABLE_PAGES:
            other, heading = TABLE_PAGES[label]
            if other == tool.page():
                return 'section "%s"' % heading
            n, sec = other[:-1].split("(")
            return "\\fB%s\\fR(%s)" % (roff(n), sec)
        return "the operator's manual"

    out, pos = [], 0
    for m in MARKUP.finditer(s):
        out.append(roff(s[pos:m.start()]))
        mac, arg = m.group(1), m.group(2)
        if mac is None:
            out.append("\\fB%s\\fR" % roff(m.group(3)))
        elif mac == "see":
            out.append(page(arg))
        elif mac == "q":
            out.append("\\(lq%s\\(rq" % man_text(arg, tool, tools))
        elif mac == "file":
            out.append("\\fI%s\\fR" % roff(arg))
        else:
            out.append("\\fB%s\\fR" % roff(arg))
        pos = m.end()
    out.append(roff(s[pos:]))
    out = [re.sub(r"(\d) degC\b", r"\1 \\(deC", x) for x in out]
    return re.sub(r"^([.'])", r"\\&\1", "".join(out))


def tool_man(t, tool, tools):
    """The body of the man page of a tool, after its NAME section, and the
    pages it refers to."""
    out = []
    syn = [code_text(a[0]) for m, a in tool.rows if m == "SYNOPSIS"]
    if syn:
        out += [".SH SYNOPSIS", ".nf"] + [roff(l) for l in syn] + [".fi"]
    headed, heading = False, ""
    rows = tool.rows[1:] + [("END", [])]
    i = 0
    while i < len(rows):
        macro, a = rows[i]
        if macro == "END":
            break
        if not headed and macro not in ("SEC", "SYNOPSIS"):
            out.append(".SH DESCRIPTION")
            heading = "DESCRIPTION"
        headed = headed or macro != "SYNOPSIS"
        if macro == "SYNOPSIS":
            pass
        elif macro == "CODE":
            out += [".PP", ".RS 4", ".nf"]
            while rows[i][0] == "CODE":
                out.append(roff(code_text(rows[i][1][0])))
                i += 1
            out += [".fi", ".RE"]
            continue
        elif macro == "P":
            out += [".PP", man_text(a[0], tool, tools)]
        elif macro == "TABLE":
            out += [".PP", "\\fI%s: %s\\fR" % (man_text(a[0], tool, tools), man_text(a[1], tool, tools))]
        elif macro == "ROW":
            out += [".TP", man_text(a[0], tool, tools), man_text(a[1], tool, tools)]
        elif macro == "WARNING":
            out += [".PP", "\\fBWarning:\\fR " + man_text(a[0], tool, tools)]
        elif macro == "OPTIONS":
            if heading != "OPTIONS":
                out.append(".SH OPTIONS")
            out += optlist(t, a[0])
        elif macro == "SEC":
            heading = (a[2] or a[0]).upper()
            out.append('.SH "%s"' % heading)
        elif macro == "SUB":
            out.append('.SS "%s"' % a[0])
        i += 1
    refs = []
    for _, s in tool.texts():
        for m in re.finditer(r"@see\{([^{}]*)\}|@prog\{([^{}]*)\}", s):
            label = m.group(1) or "tool:" + m.group(2)
            for other in tools.values():
                if other is not tool and label in other.labels and other.page() not in refs:
                    refs.append(other.page())
            page = TABLE_PAGES.get(m.group(1), ("",))[0]
            if page and page != tool.page() and page not in refs:
                refs.append(page)
    return out, refs


def optlist(t, prog):
    out = []
    for o in t.opts[prog]:
        names = ", ".join(x for x in ("\\-" + o["short"] if o["short"] != "0" else "",
                                      "\\-\\-" + roff(o["long"])) if x)
        out += [".TP", "\\fB%s\\fR%s" % (names, " \\fI%s\\fR" % roff(o["arg"]) if o["arg"] else ""),
                roff(o["doc"])]
    return out


def labels_of_chapters():
    labels = set()
    for path in glob.glob(os.path.join(CHAPTERS, "*.tex")):
        labels |= set(re.findall(r"\\label\{([^{}]+)\}", open(path, encoding="utf-8").read()))
    return labels


def check_tools(t, tools):
    labels = labels_of_chapters()
    for tool in tools.values():
        labels |= set(tool.labels)
    inputs = "".join(open(p, encoding="utf-8").read() for p in glob.glob(os.path.join(CHAPTERS, "*.tex")))
    for name, tool in tools.items():
        where = tool.path
        if os.path.basename(tool.path) != name + ".def":
            t.bad("%s: the file must be named after the program, %s.def" % (where, name))
        if tool.section not in ("1", "8"):
            t.bad("%s: man section %s, it must be 1 (for everybody) or 8 (for root)" %
                  (where, tool.section))
        check_text(t, where + ": TOOL summary", tool.summary + ".")
        if r"\refdir tool-%s}" % name not in inputs:
            t.bad("%s: no chapter has \\input{\\refdir tool-%s}" % (where, name))
        if name in CHAPTER_TOOLS and "tool:" + name not in [a[1] for m, a in tool.rows if m == "SEC"]:
            t.bad("%s: the page is a chapter, so one SEC needs the label tool:%s" % (where, name))
        for macro, s in tool.texts():
            if not re.fullmatch(r"[\x20-\x7e]*", s):
                t.bad("%s: %s: plain ASCII only" % (where, macro))
            rest = MARKUP.sub("", s)
            for m in re.finditer(r"@\w+\{", rest):
                t.bad("%s: %s: unknown markup %s" % (where, macro, m.group(0)))
            for m in re.finditer(r"@see\{([^{}]*)\}", s):
                if m.group(1) not in labels:
                    t.bad("%s: @see{%s}: no such label in the manual" % (where, m.group(1)))
        for macro, a in tool.rows:
            if macro == "OPTIONS" and a[0] not in t.opts:
                t.bad("%s: OPTIONS(%s): no option table of that program" % (where, a[0]))
    for prog in installed_programs():
        if prog not in tools and prog not in HAND_TOOLS:
            t.bad("the installer puts %s on the unit, but docs/manual-operator/tools has no %s.def"
                  % (prog, prog))


# ------------------------------------------------------- what ctl.c emits

def emitted_fields():
    """The fields and columns that ctl.c prints: the calls of F, FK and COL,
    and of the local helper macros that wrap F ("#define S(f) F(mac, f, ...").
    The radio backends (backend_*.c of the daemon and of the platforms)
    print the counters of the section radio with FD_RADIO_F(b, key, ...)."""
    files = [os.path.join(DAEMON, "ctl.c")]
    files += sorted(glob.glob(os.path.join(DAEMON, "backend_*.c")))
    files += sorted(glob.glob(os.path.join(ROOT, "platform", "**", "backend_*.c"), recursive=True))
    text = "\n".join(strip_comments(open(f, encoding="utf-8").read()) for f in files)
    text = re.sub(r"\bFD_RADIO_F\(\s*b\s*,", "F(radio,", text)
    fields, cols = set(), set()
    helper = re.compile(r"^#define (\w+)\((\w+)\) F\((\w+), (\w+)(##(\w+))?,.*$", re.M)
    for m in helper.finditer(text):
        name, par, sec, first, suffix = m.group(1), m.group(2), m.group(3), m.group(4), m.group(6)
        if first != par:
            raise Problem("ctl.c: helper macro %s must pass its parameter as the key" % name)
        end = text.find("#undef " + name, m.end())
        if end < 0:
            raise Problem("ctl.c: helper macro %s has no #undef" % name)
        for use in re.finditer(r"\b%s\((\w+)\)" % name, text[m.end():end]):
            fields.add((sec, use.group(1) + (suffix or "")))
    body = "\n".join(l for l in text.split("\n") if not l.startswith("#define"))
    for m in re.finditer(r"\bFK?\(\s*(\w+)\s*,\s*(\w+)\s*,", body):
        fields.add((m.group(1), m.group(2)))
    for m in re.finditer(r"\bCOL\(\s*(\w+)\s*,\s*(\w+)\s*,", body):
        cols.add((m.group(1), m.group(2)))
    if re.search(r"\b(out|fd_ctl_out)\(b, \"[a-z_0-9]+[. ][a-z_0-9]+=", body):
        raise Problem("ctl.c: a value is printed with out() and not with F() or COL()")
    return fields, cols


# ------------------------------------------------------------------ check

def check_text(t, where, doc):
    if not doc.strip():
        t.bad("%s: no documentation" % where)
    elif not re.fullmatch(r"[\x20-\x7e]+", doc):
        t.bad("%s: plain ASCII only" % where)
    elif doc[-1] not in ".)":
        t.bad("%s: the text is not a full sentence" % where)


def check_unit(t, where, key, unit):
    for suffix, want in SUFFIX_UNIT:
        if key.endswith(suffix):
            if unit not in want:
                t.bad("%s: the name ends in %s, so the unit must be %s (it is '%s')" %
                      (where, suffix, " or ".join(want), unit))
            return


def chapter_refs(t, tools):
    """(file, line, cmd|key|field, argument) of the hand-written chapters of
    the manual and of the guide, and of the tool pages."""
    refs = []
    for tool in tools.values():
        for m in re.finditer(r"\\(cmd|key|field)\{([^{}]*)\}", "\n".join(tool_tex(t, tool, True))):
            refs.append((os.path.relpath(os.path.join(ROOT, tool.path), os.path.join(ROOT, "docs")),
                         0, m.group(1), m.group(2)))
    for path in sorted(glob.glob(os.path.join(CHAPTERS, "*.tex")) +
                       glob.glob(os.path.join(GUIDE, "**", "*.tex"), recursive=True)):
        text = open(path, encoding="utf-8").read()
        text = re.sub(r"(?<!\\)%.*", "", text)
        name = os.path.relpath(path, os.path.join(ROOT, "docs"))
        for m in re.finditer(r"\\(cmd|key|field)\{([^{}]*)\}", text):
            refs.append((name, text.count("\n", 0, m.start()) + 1, m.group(1), m.group(2)))
    return refs


def tool_sections(t, tools):
    """The text of each tool section of the manual: {program: text}."""
    out = {name: "\n".join(tool_tex(t, tool, True)) for name, tool in tools.items()}
    for name in sorted(os.listdir(CHAPTERS)):
        if not name.endswith(".tex"):
            continue
        text = open(os.path.join(CHAPTERS, name), encoding="utf-8").read()
        parts = re.split(r"(?=\\(?:section|chapter)\{)", text)
        for part in parts:
            for m in re.finditer(r"\\label\{tool:([^{}]+)\}", part):
                out[m.group(1)] = part
    return out


def readme_sections():
    """The sections of the programs for development in tools/README.md,
    which are not installed and so are not in the manual: {program: text}."""
    text = open(os.path.join(ROOT, "tools", "README.md"), encoding="utf-8").read()
    return {m.group(1): m.group(2) for m in
            re.finditer(r"^## (\S+)\n(.*?)(?=^## |\Z)", text, re.M | re.S)}


def installed_programs():
    """Programs that the LinHT installer puts into /opt/fart/bin, from the
    payload step of platform/linht/package/build.sh."""
    linht = os.path.join(ROOT, "platform", "linht")
    text = open(os.path.join(linht, "package", "build.sh"), encoding="utf-8").read()
    m = re.search(r"^for f in (src/daemon/fartd .*?); do$", text, re.M | re.S)
    if not m:
        raise Problem("platform/linht/package/build.sh: the list of the built programs is not "
                      "where gen-reference.py looks for it")
    progs = [os.path.basename(f) for f in m.group(1).replace("\\\n", " ").split()]
    progs += re.findall(r'^install -m 0755 \S+ "\$B/([^"]+)"$', text, re.M)
    if re.search(r"^for f in \$L/field-log/\*\.py; do install", text, re.M):
        progs += sorted(f for f in os.listdir(os.path.join(linht, "field-log")) if f.endswith(".py"))
    if len(progs) < 10:
        raise Problem("platform/linht/package/build.sh: found only %d programs" % len(progs))
    return progs


def check(t, help_programs):
    tools = load_tools()
    check_tools(t, tools)
    for c in t.cmds:
        where = "ctl_cmds.def: %s %s" % (c["word"], c["args"])
        check_text(t, where, c["doc"])
        if not c["summary"].strip() or len(c["summary"]) > 55:
            t.bad("%s: the summary must have 1 to 55 characters, for a line of 80" % where)
        for o in c["output"]:
            group = t.tables if o.startswith("+") else t.sections
            if o.lstrip("+") not in group:
                t.bad("%s: output %s is not in ctl_fields.def" % (where, o))
    used = {o for c in t.cmds for o in c["output"]}
    fields, cols = emitted_fields()
    for kind, group, emitted, mark in (("section", t.sections, fields, ""), ("table", t.tables, cols, "+")):
        for name, g in group.items():
            check_text(t, "ctl_fields.def: %s %s" % (kind, name), g["doc"])
            if mark + name not in used:
                t.bad("ctl_fields.def: no command of ctl_cmds.def answers with the %s %s" % (kind, name))
            seen = set()
            for key, unit, doc in g["fields"]:
                where = "ctl_fields.def: %s.%s" % (name, key)
                check_text(t, where, doc)
                check_unit(t, where, key, unit)
                if key in seen:
                    t.bad("%s: twice" % where)
                seen.add(key)
                if (name, key) not in emitted:
                    t.bad("%s: ctl.c does not print this field, remove the row" % where)
        documented = {(n, f[0]) for n, g in group.items() for f in g["fields"]}
        for name, key in sorted(emitted - documented):
            t.bad("ctl.c prints %s.%s, which has no row in ctl_fields.def" % (name, key))
    secs = [s for s, _ in t.key_sections]
    seen = set()
    for s, doc in t.key_sections:
        check_text(t, "config_keys.def: section %s" % s, doc)
    for name, _, doc in t.directives:
        check_text(t, "config_keys.def: %s" % name, doc)
    for k in t.keys:
        where = "config_keys.def: [%s] %s" % (k["section"], k["name"])
        check_text(t, where, k["doc"])
        check_unit(t, where, k["name"], k["unit"])
        if k["section"] not in secs:
            t.bad("%s: the section has no SECTION row" % where)
        if (k["section"], k["name"]) in seen:
            t.bad("%s: twice" % where)
        seen.add((k["section"], k["name"]))
        if not k["values"].strip():
            t.bad("%s: no values" % where)
    check_text(t, "profile_keys.def: PSECTION", t.psection)
    for k in t.pkeys:
        where = "profile_keys.def: %s" % k["name"]
        check_text(t, where, k["doc"])
        check_unit(t, where, k["name"], k["unit"])
    for prog, opts in t.opts.items():
        for o in opts:
            check_text(t, "%s option --%s" % (prog, o["long"]), o["doc"])
            if o["key"] and tuple(o["key"].split(".", 1)) not in seen:
                t.bad("%s option --%s: no key %s" % (prog, o["long"], o["key"]))

    # the hand-written chapters name only what exists
    words = {c["word"] for c in t.cmds}
    allf = {"%s.%s" % (n, f[0]) for g in (t.sections, t.tables) for n, x in g.items() for f in x["fields"]}
    allk = {"%s.%s" % k for k in seen} | {"profile.%s" % k["name"] for k in t.pkeys}
    for name, ln, kind, arg in chapter_refs(t, tools):
        ok = (arg.split()[0] in words if arg.split() else False) if kind == "cmd" else \
             arg in (allk if kind == "key" else allf)
        if not ok:
            what = {"cmd": "control command", "key": "key of fartd.ini", "field": "output field"}[kind]
            t.bad("docs/%s:%d: \\%s{%s}: no such %s" % (name, ln, kind, arg, what))

    # every installed program has its section, and the section names every
    # long option that the program prints in its help
    tools = tool_sections(t, tools)
    for prog in installed_programs():
        if prog not in tools:
            t.bad("the installer puts %s on the unit, but the manual has no section with "
                  "\\label{tool:%s}" % (prog, prog))
    readme = readme_sections()
    for path in help_programs:
        prog = os.path.basename(path)
        if prog in tools:
            text, names, where = tools[prog], ("\\opt{%s}", "\\opt{%s "), "the section tool:" + prog
        elif prog in readme:
            text, names, where = readme[prog], ("`%s`", "`%s "), "its section of tools/README.md"
        else:
            t.bad("%s: the manual has no section with \\label{tool:%s} and tools/README.md no "
                  "section ## %s" % (prog, prog, prog))
            continue
        r = subprocess.run([path, "--help"], stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                           universal_newlines=True, timeout=30)
        for opt in sorted(set(re.findall(r"(?<![\w-])--[a-z][a-z0-9-]+", r.stdout))):
            if not any(n % opt in text for n in names) and not re.search(
                    r"`-\w, %s[ `]" % re.escape(opt), text):
                t.bad("%s --help has the option %s, which %s does not name" % (prog, opt, where))


# ------------------------------------------------------------------ LaTeX

def tex(s):
    """Plain text of a table to LaTeX. 'word' in single quotes and names
    such as [section] key are set in the code font."""
    s = re.sub(r"([&%$#_{}])", r"\\\1", s)
    s = s.replace("~", r"\textasciitilde{}").replace("^", r"\textasciicircum{}")
    s = s.replace("<", r"\textless{}").replace(">", r"\textgreater{}").replace("|", r"\textbar{}")
    s = re.sub(r"'([^' ][^']*)'", r"\\val{\1}", s)
    return s


def code(s):
    """Text for the argument of a verbatim-like macro (\\detokenize)."""
    if re.search(r"[%#{}\\]", s):
        raise Problem("'%s': the characters %% # { } and backslash cannot be set as code" % s)
    return s


def key_takes(k):
    """What a key takes: 'yes or no', 'integer: 0..255', or the values alone."""
    if k["values"] == "yes | no":
        return k["type"]
    if k["type"] in ("", "text"):
        return k["values"]
    return "%s: %s" % (k["type"], k["values"])


def unit_tex(u):
    return {"degC": r"\textdegree C", "us": r"\textmu s", "0/1": "0 or 1", "%": r"\%"}.get(u, u)


def write_tex(t, outdir):
    os.makedirs(outdir, exist_ok=True)

    def put(name, lines):
        with open(os.path.join(outdir, name), "w", encoding="utf-8") as f:
            f.write("% made by docs/manual-operator/gen-reference.py, do not edit\n")
            f.write("\n".join(lines) + "\n")

    # commands
    out, done = [], set()
    for c in t.cmds:
        if c["word"] in done:
            continue
        done.add(c["word"])
        forms = [x for x in t.cmds if x["word"] == c["word"]]
        out.append(r"\refcmd{%s}" % c["word"])
        for x in forms:
            out.append(r"\refform{%s}{%s}{%s}" % (x["word"], code(x["args"]), tex(x["summary"])))
        out.append("")
        out.append(" ".join(tex(x["doc"]) for x in forms))
        outs = []
        for x in forms:
            for o in x["output"]:
                if o not in outs:
                    outs.append(o)
        if outs:
            names = [r"\refoutput{%s}{%s}" % ("tab" if o.startswith("+") else "sec", o.lstrip("+"))
                     for o in outs]
            out.append("")
            out.append(r"\refanswer{%s}" % ", ".join(names))
        out.append("")
    put("ref-commands.tex", out)

    out = []
    for kind, name in t.order:
        g = (t.sections if kind == "section" else t.tables)[name]
        cmds = []
        for c in t.cmds:
            if ("+" if kind == "table" else "") + name in c["output"] and c["word"] not in cmds:
                cmds.append(c["word"])
        out.append(r"\reffields{%s}{%s}{%s}" % ("sec" if kind == "section" else "tab", name,
                                               ", ".join(r"\cmd{%s}" % w for w in cmds)))
        out.append(tex(g["doc"]))
        out.append(r"\begin{reflist}")
        for key, unit, doc in g["fields"]:
            out.append(r"\reffield{%s}{%s}{%s}" % (key, unit_tex(unit), tex(doc)))
        out.append(r"\end{reflist}")
        out.append("")
    put("ref-fields.tex", out)

    out = []
    for name, values, doc in t.directives:
        out.append(r"\begin{reflist}")
        out.append(r"\refkey{%s}{%s}{}{}{%s}" % (name, tex(values), tex(doc)))
        out.append(r"\end{reflist}")
    for sec, doc in t.key_sections:
        out.append(r"\refinisection{%s}" % sec)
        out.append(tex(doc))
        out.append(r"\begin{reflist}")
        for k in t.keys:
            if k["section"] != sec:
                continue
            typ = key_takes(k)
            out.append(r"\refkey{%s}{%s}{%s}{%s}{%s}" % (k["name"], tex(typ), tex(k["default"]) or
                                                         "empty", unit_tex(k["unit"]), tex(k["doc"])))
        out.append(r"\end{reflist}")
        out.append("")
    put("ref-config.tex", out)

    out = [tex(t.psection), r"\begin{reflist}"]
    for k in t.pkeys:
        out.append(r"\refkey{%s}{%s}{%s}{%s}{%s}" % (k["name"], tex(k["values"]), tex(k["default"]),
                                                     unit_tex(k["unit"]), tex(k["doc"])))
    out.append(r"\end{reflist}")
    put("ref-profile.tex", out)

    for prog, opts in t.opts.items():
        out = [r"\begin{reflist}"]
        for o in opts:
            names = ", ".join(x for x in ("-" + o["short"] if o["short"] != "0" else "",
                                          "--" + o["long"]) if x)
            out.append(r"\refopt{%s}{%s}{%s}{%s}" % (names, code(o["arg"]), o["key"], tex(o["doc"])))
        out.append(r"\end{reflist}")
        put("ref-%s-options.tex" % prog, out)

    for name, tool in load_tools().items():
        put("tool-%s.tex" % name, tool_tex(t, tool))


# --------------------------------------------------------------- man pages

def roff(s):
    s = s.replace("\\", "\\e").replace("-", "\\-")
    return re.sub(r"^([.'])", r"\\&\1", s, flags=re.M)


def write_man(t, outdir, version, programs=None):
    tools = load_tools()
    if programs:
        programs = {os.path.basename(p) for p in programs}

    def put(name, section, title, lines, refs):
        head = ['.\\" made by docs/manual-operator/gen-reference.py, do not edit',
                '.TH %s %s "" "FART %s" "FART"' % (name.upper(), section, version),
                ".SH NAME", "%s \\- %s" % (roff(name), roff(title))]
        see = [".SH SEE ALSO"]
        for i, r in enumerate(refs):
            n, sec = r[:-1].split("(")
            see.append(".BR %s (%s)%s" % (roff(n), sec, "," if i < len(refs) - 1 else ""))
        see += [".PP", "The operator's manual of FART (fart\\-operator\\-manual.pdf)."]
        d = os.path.join(outdir, "man" + section)
        os.makedirs(d, exist_ok=True)
        with open(os.path.join(d, "%s.%s" % (name, section)), "w", encoding="utf-8") as f:
            f.write("\n".join(head + lines + see) + "\n")

    trio = ["fartctl(1)", "fartd(8)", "fartd.ini(5)"]
    for name, tool in tools.items():
        if programs and name not in programs:
            continue
        out, refs = tool_man(t, tool, tools)
        if name == "fartctl":
            out += commands_man(t)
        if name in CHAPTER_TOOLS:
            refs = [r for r in trio if r != tool.page()] + [r for r in refs if r not in trio]
        put(name, tool.section, tool.summary, out, refs)
    if not programs or "fartd" in programs:
        put("fartd.ini", "5", "configuration of the FART station daemon", ini_man(t),
            ["fartd(8)", "fartctl(1)"])


def commands_man(t):
    """The sections COMMANDS and OUTPUT of fartctl(1), from the tables."""
    out = [".SH COMMANDS"]
    for c in t.cmds:
        out += [".TP", "\\fB%s\\fR%s" % (c["word"], " " + roff(c["args"]) if c["args"] else ""),
                roff(c["doc"])]
    out += [".SH OUTPUT", roff("A value is printed as KEY VALUE under the name of its section, a table "
                               "as rows under the name of the table. With --raw a value is the line "
                               "SECTION.KEY=VALUE and a table row is TABLE KEY=VALUE KEY=VALUE.")]
    for kind, name in t.order:
        g = (t.sections if kind == "section" else t.tables)[name]
        out += [".SS %s %s" % ("Section" if kind == "section" else "Table", name), roff(g["doc"])]
        for key, unit, doc in g["fields"]:
            out += [".TP", "\\fB%s\\fR%s" % (roff(key), " (%s)" % roff(unit) if unit else ""), roff(doc)]
    return out


def ini_man(t):
    """The body of fartd.ini(5), from the tables."""
    out = [".SH DESCRIPTION",
           roff("The configuration of fartd is a text file with sections in square brackets and "
                "lines of the form KEY = VALUE. A comment starts with # or ; at the start of a line "
                "or after white space. Every key has a default, so a file holds only what differs.")]
    for name, values, doc in t.directives:
        out += [".TP", "\\fB%s\\fR = %s" % (roff(name), roff(values)), roff(doc)]
    for sec, doc in t.key_sections:
        out += [".SH \"[%s]\"" % sec.upper(), roff(doc)]
        for k in t.keys:
            if k["section"] != sec:
                continue
            what = "; ".join(x for x in (key_takes(k), "unit " + k["unit"] if k["unit"] else "",
                                         "default " + (k["default"] or "empty")) if x)
            out += [".TP", "\\fB%s\\fR (%s)" % (roff(k["name"]), roff(what)), roff(k["doc"])]
    out += [".SH \"[PROFILE N]\"", roff(t.psection)]
    for k in t.pkeys:
        what = "; ".join(x for x in (k["values"], "unit " + k["unit"] if k["unit"] else "",
                                     "default " + k["default"]) if x)
        out += [".TP", "\\fB%s\\fR (%s)" % (roff(k["name"]), roff(what)), roff(k["doc"])]
    return out


# ------------------------------------------------------------------- main

def write_keys(t, path):
    """The keys that fartd accepts in fartd.ini and in the files that it
    includes, one per line after the [section] line, the profile keys
    under [profile N]. The include directive is not a key."""
    lines = ["# The keys of fartd.ini of this version (gen-reference.py keys).\n"]
    for sec, _ in t.key_sections:
        lines.append("[%s]\n" % sec)
        lines.extend("%s\n" % k["name"] for k in t.keys if k["section"] == sec)
    lines.append("[profile N]\n")
    lines.extend("%s\n" % k["name"] for k in t.pkeys)
    os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
    with open(path, "w") as f:
        f.writelines(lines)


def main(argv):
    if len(argv) < 2 or argv[1] not in ("check", "tex", "man", "keys"):
        sys.stderr.write(__doc__)
        return 2
    try:
        t = Tables().load()
        if argv[1] == "check":
            check(t, argv[2:])
            for p in t.problems:
                sys.stderr.write("doc_reference: %s\n" % p)
            if t.problems:
                sys.stderr.write("doc_reference: %d problems. The rules are in docs/README.md.\n" %
                                 len(t.problems))
                return 1
            print("doc_reference: %d commands, %d fields, %d keys, all documented" %
                  (len({c["word"] for c in t.cmds}),
                   sum(len(g["fields"]) for x in (t.sections, t.tables) for g in x.values()),
                   len(t.keys) + len(t.pkeys)))
        elif argv[1] == "tex":
            write_tex(t, argv[2])
        elif argv[1] == "keys":
            write_keys(t, argv[2])
        else:
            write_man(t, argv[2], argv[3] if len(argv) > 3 else "", argv[4:])
    except Problem as e:
        sys.stderr.write("doc_reference: %s\n" % e)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
