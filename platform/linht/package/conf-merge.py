#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""conf-merge: bring the keys of a new template into an existing
configuration file, without changing the values that the user set.

    conf-merge.py [--owned GLOB]... [--tag TEXT] [--profiles-from INI]
                  [--keys-from KEYS] [--dry-run] FILE [TEMPLATE]

The files are "key = value  # comment" lines, optionally in [sections]
(fartd.ini, field-test.conf, link.conf, pa-test.conf).

- A key of the template that FILE does not have is added at the end of
  its section (the section is added when it is missing), with the line
  of the template.
- A key that FILE has keeps its value, except a key whose name matches
  an --owned pattern (for example "level_*", the calibrated TX levels of
  field-test.conf): it takes the line of the template, and the old line
  stays above it as a comment.
- Keys that only FILE has stay. Comments and the order stay.
- "include" lines are never added or changed (the installer checks the
  include line of fartd.ini itself).

With --profiles-from FILE the PHY profiles of the new version are the
[profile N] sections of FILE (the fartd.ini template), and FILE may
name a profile only from that list, so that fartd starts after an
upgrade that removed or renumbered profiles:

- A [profile N] section of a profile that does not exist is commented
  out, with a line above that says why. An include line in or after it
  stays.
- A key "profile", "*_profile" or "*_profiles" whose value names such a
  profile takes the line of the template, and without the key in the
  template it is commented out, so that the default of the program
  applies. Its old line stays as a comment. 0 (the default profile) is
  always allowed.

With --keys-from KEYS the keys of the new program are the lines of KEYS,
each under its [section] line, the keys of all [profile N] sections under
[profile N] (gen-reference.py keys writes this list for fartd). A key
line of FILE whose key is not in the list is commented out, with a line
above that says why, so that a program that refuses unknown keys starts
after an upgrade that removed a key. Lines before the first section and
include lines are not touched.

Without TEMPLATE only these rules run (radio.ini, which has no template).

Prints one line per change. Exit status 0, also without changes.
"""
import argparse
import fnmatch
import os
import re
import sys

KEY_RE = re.compile(r'^\s*([A-Za-z0-9_.-]+)\s*=\s*(.*)$')
SEC_RE = re.compile(r'^\s*\[([^\]]+)\]\s*(#.*)?$')


def value_of(rest):
    """The value without the trailing comment."""
    return re.sub(r'\s+#.*$', '', rest).strip()


def parse(lines):
    """[(section, key, value, index)] of the key lines, and the sections
    in order with the index of the last key line of each one."""
    keys = []
    sections = {'': {'header': -1, 'last': -1}}
    order = ['']
    sec = ''
    for i, line in enumerate(lines):
        if line.lstrip().startswith('#'):
            continue
        m = SEC_RE.match(line)
        if m:
            sec = m.group(1).strip()
            if sec not in sections:
                sections[sec] = {'header': i, 'last': i}
                order.append(sec)
            continue
        m = KEY_RE.match(line)
        if m:
            keys.append((sec, m.group(1), value_of(m.group(2)), i))
            if m.group(1) != 'include':
                sections[sec]['last'] = i
    return keys, sections, order


PROFILE_SEC_RE = re.compile(r'^profile\s+(\d+)$')


def profile_numbers(lines):
    """The numbers of the [profile N] sections."""
    nums = set()
    for line in lines:
        m = SEC_RE.match(line)
        p = m and PROFILE_SEC_RE.match(m.group(1).strip())
        if p:
            nums.add(int(p.group(1)))
    return nums


def is_profile_key(key):
    return key == 'profile' or key.endswith(('_profile', '_profiles'))


def drop_profiles(lines, tlines, valid, tag='the installer'):
    """Comment out what names a profile outside valid (see the module
    text). Returns (new lines, list of change messages)."""
    out = list(lines)
    changes = []
    tkeys = {(s, k): (v, i) for s, k, v, i in parse(tlines)[0]}
    sec = ''
    dropping = False
    for i, line in enumerate(lines):
        if line.lstrip().startswith('#'):
            continue
        m = SEC_RE.match(line)
        if m:
            sec = m.group(1).strip()
            p = PROFILE_SEC_RE.match(sec)
            dropping = bool(p) and int(p.group(1)) not in valid
            if dropping:
                out[i] = ('# profile %s does not exist since %s, so its section is'
                          ' commented out:\n# %s' % (p.group(1), tag, line.lstrip()))
                changes.append('[%s]: commented out, profile %s does not exist'
                               % (sec, p.group(1)))
            continue
        if dropping:
            # An include line after the section is not a key of the
            # section: fartd reads it wherever it stands (the include of
            # radio.ini is the last line of fartd.ini), so it stays.
            m = KEY_RE.match(line)
            if line.strip() and not (m and m.group(1) == 'include'):
                out[i] = '# ' + line.lstrip()
            continue
        m = KEY_RE.match(line)
        if not m or not is_profile_key(m.group(1)):
            continue
        key, val = m.group(1), value_of(m.group(2))
        nums = [n for n in re.split(r'[\s,]+', val) if n]
        if not all(n.isdigit() for n in nums):
            continue
        gone = [n for n in nums if int(n) not in valid]
        if not gone:
            continue
        name = (sec + '.' if sec else '') + key
        why = ('profile %s does' % gone[0] if len(gone) == 1 else
               'profiles %s do' % ', '.join(gone))
        note = '# %s not exist since %s: %s\n' % (why, tag, line.strip())
        if (sec, key) in tkeys:
            tval, ti = tkeys[(sec, key)]
            out[i] = note + re.sub(r'\s+#.*$', '', tlines[ti].rstrip('\n')) + '\n'
            changes.append('%s: %s -> %s, %s not exist' % (name, val, tval, why))
        else:
            out[i] = note
            changes.append('%s = %s: commented out, %s not exist' % (name, val, why))
    return ''.join(out).splitlines(True), changes


def read_keys(lines):
    """{section: set of keys} of a key list (see the module text)."""
    known = {}
    sec = None
    for line in lines:
        line = line.split('#', 1)[0].strip()
        if not line:
            continue
        m = SEC_RE.match(line)
        if m:
            sec = m.group(1).strip()
            known.setdefault(sec, set())
        elif sec is not None:
            known[sec].add(line)
    return known


def drop_unknown(lines, known, tag='the installer'):
    """Comment out the keys that are not in known (see the module text).
    Returns (new lines, list of change messages)."""
    out = list(lines)
    changes = []
    sec = ''
    for i, line in enumerate(lines):
        if line.lstrip().startswith('#'):
            continue
        m = SEC_RE.match(line)
        if m:
            sec = m.group(1).strip()
            continue
        m = KEY_RE.match(line)
        if not m or not sec or m.group(1) == 'include':
            continue
        key = m.group(1)
        ksec = 'profile N' if PROFILE_SEC_RE.match(sec) else sec
        if key in known.get(ksec, ()):
            continue
        out[i] = ('# [%s] %s is not a key since %s, so the line is commented'
                  ' out:\n# %s' % (sec, key, tag, line.lstrip()))
        changes.append('%s.%s = %s: commented out, not a key of this version'
                       % (sec, key, value_of(m.group(2))))
    return out, changes


def merge(lines, tlines, owned=(), tag='the installer'):
    """Returns (new lines, list of change messages)."""
    ukeys, usecs, _ = parse(lines)
    tkeys, _, torder = parse(tlines)
    have = {(s, k): (v, i) for s, k, v, i in ukeys}
    out = list(lines)
    changes = []
    inserts = {}       # index after which lines go -> [lines]
    new_sections = {}  # section -> [lines]
    for sec, key, val, ti in tkeys:
        if key == 'include':
            continue
        tline = tlines[ti].rstrip('\n')
        nxt = tlines[ti + 1] if ti + 1 < len(tlines) else ''
        if re.match(r'^\s+#', nxt):
            # the comment goes on in the next lines: the key alone
            tline = re.sub(r'\s+#.*$', '', tline)
        name = (sec + '.' if sec else '') + key
        if (sec, key) in have:
            uval, ui = have[(sec, key)]
            if uval != val and any(fnmatch.fnmatch(key, p) for p in owned):
                old = out[ui].rstrip('\n')
                out[ui] = '# before %s: %s\n%s\n' % (tag, old.strip(), tline)
                changes.append('%s: %s -> %s' % (name, uval, val))
            continue
        changes.append('%s = %s (new)' % (name, val))
        if sec in usecs:
            last = usecs[sec]['last']
            if sec == '' and last < 0:
                # no key at the top: after the leading comments
                last = next((i for i, l in enumerate(lines)
                             if SEC_RE.match(l)), len(lines)) - 1
            inserts.setdefault(last, []).append(tline)
        else:
            new_sections.setdefault(sec, []).append(tline)
    for idx in sorted(inserts, reverse=True):
        add = ''.join(l + '\n' for l in inserts[idx])
        if idx < 0:
            out.insert(0, add)
        else:
            if not out[idx].endswith('\n'):
                out[idx] += '\n'
            out[idx] = out[idx] + add
    if new_sections:
        # Before the final include lines and their comments, so that the
        # includes stay the last lines.
        tail = []
        while out and (not out[-1].strip() or out[-1].lstrip().startswith('#') or
                       re.match(r'^\s*include\s*=', out[-1])):
            tail.insert(0, out.pop())
        if not any(re.match(r'^\s*include\s*=', l) for l in tail):
            out.extend(tail)
            tail = []
        if out and not out[-1].endswith('\n'):
            out[-1] += '\n'
        for sec in torder:
            if sec in new_sections:
                out.append('\n[%s]\n' % sec)
                out.extend(l + '\n' for l in new_sections[sec])
        if tail and tail[0].strip():
            out.append('\n')
        out.extend(tail)
    return ''.join(out).splitlines(True), changes


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--owned', action='append', default=[],
                    help='keys (glob) that take the value of the template')
    ap.add_argument('--tag', default='the installer',
                    help='text of the comment above a replaced line')
    ap.add_argument('--profiles-from', metavar='INI',
                    help='the [profile N] sections of INI are the profiles that exist')
    ap.add_argument('--keys-from', metavar='KEYS',
                    help='the keys of the new program, one per line under its [section]')
    ap.add_argument('--dry-run', action='store_true')
    ap.add_argument('file')
    ap.add_argument('template', nargs='?')
    a = ap.parse_args(argv)
    if not a.template and not a.profiles_from and not a.keys_from:
        ap.error('TEMPLATE, --profiles-from or --keys-from is needed')
    with open(a.file) as f:
        lines = f.readlines()
    tlines = []
    if a.template:
        with open(a.template) as f:
            tlines = f.readlines()
    changes = []
    out = lines
    if a.profiles_from:
        with open(a.profiles_from) as f:
            valid = profile_numbers(f.readlines())
        if not valid:
            ap.error('%s has no [profile N] section' % a.profiles_from)
        out, changes = drop_profiles(out, tlines, valid | {0}, a.tag)
    if a.keys_from:
        with open(a.keys_from) as f:
            known = read_keys(f.readlines())
        if not known:
            ap.error('%s has no [section] with keys' % a.keys_from)
        out, more = drop_unknown(out, known, a.tag)
        changes += more
    if a.template:
        out, more = merge(out, tlines, a.owned, a.tag)
        changes += more
    for c in changes:
        print('%s: %s' % (a.file, c))
    if changes and not a.dry_run:
        tmp = a.file + '.merge-tmp'
        with open(tmp, 'w') as f:
            f.writelines(out)
        st = os.stat(a.file)
        os.chmod(tmp, st.st_mode & 0o7777)
        os.replace(tmp, a.file)
    return 0


if __name__ == '__main__':
    sys.exit(main())
