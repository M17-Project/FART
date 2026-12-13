#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Make the base graph table ldpc_bg2.inc from 3GPP TS 38.212.

The source is Table 5.3.2-3 of 3GPP TS 38.212 (clause 5.3.2, "LDPC base
graph 2 and its parity check matrices"). The build gives this script the
archive of the specification from the 3GPP archive (38212-f20.zip,
version 15.2.0, src/phy/CMakeLists.txt), a zip file with the Word file
of the specification in it; a Word file (.docx) works as well. The table
gives, for each non-zero element of the base graph (row, column), the
shift value V for each of the eight sets of lifting sizes. Only the
Python standard library is used, because a Word file is a zip file of XML.

Usage: ldpc_bg2_gen.py 38212-f20.zip OUT
"""
import io
import os
import sys
import zipfile
import xml.etree.ElementTree as ET

W = '{http://schemas.openxmlformats.org/wordprocessingml/2006/main}'
ROWS, COLS, SETS, EDGES = 42, 52, 8, 197


def text(e):
    return ''.join(t.text or '' for t in e.iter(W + 't')).strip()


def document(path):
    """The XML of the Word file, from the archive or the Word file."""
    z = zipfile.ZipFile(path)
    if 'word/document.xml' not in z.namelist():
        docx = [n for n in z.namelist() if n.lower().endswith('.docx')]
        if len(docx) != 1:
            sys.exit('%s: no single Word file in the archive' % path)
        z = zipfile.ZipFile(io.BytesIO(z.read(docx[0])))
    return ET.fromstring(z.read('word/document.xml'))


def table(root, caption):
    last = ''
    for ch in root.find(W + 'body'):
        if ch.tag == W + 'p':
            last = text(ch) or last
        elif ch.tag == W + 'tbl' and caption in last:
            return [[text(tc) for tc in tr.findall(W + 'tc')]
                    for tr in ch.iter(W + 'tr')]
    sys.exit('table not found: ' + caption)


def edges_of(rows):
    edges = {}
    # two groups of 10 cells side by side: row, column, 8 shift values
    for g in (0, 10):
        row = None
        for r in rows:
            cells = r[g:g + 10]
            if len(cells) < 10 or not cells[1].isdigit() \
                    or not cells[2].isdigit():
                continue
            if cells[0].isdigit():
                row = int(cells[0])
            key = (row, int(cells[1]))
            if key in edges:
                sys.exit('element %s twice in the table' % (key,))
            edges[key] = [int(v) for v in cells[2:10]]
    if len(edges) != EDGES or max(k[0] for k in edges) != ROWS - 1 \
            or max(k[1] for k in edges) != COLS - 1:
        sys.exit('the table is not base graph 2: %d elements' % len(edges))
    return edges


def main():
    if len(sys.argv) != 3:
        sys.exit('usage: ldpc_bg2_gen.py 38212-f20.zip OUT')
    edges = edges_of(table(document(sys.argv[1]), 'Table 5.3.2-3'))
    lines = [
        '/*',
        ' * Base graph 2 of the 5G NR LDPC code: 3GPP TS 38.212, clause',
        ' * 5.3.2, Table 5.3.2-3. Made by scripts/phy/ldpc_bg2_gen.py from',
        ' * the specification; do not edit. One line per non-zero element:',
        ' * row, column, shift value V for the lifting size sets 0 to 7.',
        ' * The elements are in the order of the rows.',
        ' */',
    ]
    for (r, c) in sorted(edges):
        v = edges[(r, c)]
        lines.append('{ %2d, %2d, { %s } },'
                     % (r, c, ', '.join('%3d' % x for x in v)))
    out = sys.argv[2]
    with open(out + '.tmp', 'w') as f:
        f.write('\n'.join(lines) + '\n')
    os.replace(out + '.tmp', out)


if __name__ == '__main__':
    main()
