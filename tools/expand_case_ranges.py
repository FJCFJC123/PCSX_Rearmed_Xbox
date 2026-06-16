#!/usr/bin/env python3
"""Expand GCC `case A ... B:` range labels into explicit MSVC-legal cases.

MSVC (v143) does not support the GNU case-range extension used throughout the
pcsx_rearmed GPU plugins. This rewrites each `case A ... B:` in-place to
`case A: case A+1: ... case B:` preserving leading indentation and whatever
trailing statement followed the colon on the same line.

Idempotent: a line with no `...` range is left untouched, so re-running is safe.
Operates on a copy-aware basis: writes only if the file changed.

Usage: python expand_case_ranges.py <file> [<file> ...]
"""
import re
import sys

# case <lo> ... <hi>:   (lo/hi decimal or 0x-hex), capture indent + trailing.
RANGE = re.compile(
    r'^(?P<indent>\s*)case\s+(?P<lo>0[xX][0-9a-fA-F]+|\d+)\s*\.\.\.\s*'
    r'(?P<hi>0[xX][0-9a-fA-F]+|\d+)\s*:(?P<trail>.*)$'
)


def parse_int(tok):
    return int(tok, 16) if tok.lower().startswith('0x') else int(tok)


def fmt(val, like):
    # Match the literal style (hex vs decimal, and hex digit width) of `like`.
    if like.lower().startswith('0x'):
        width = len(like) - 2
        return '0x%0*X' % (width, val)
    return str(val)


def expand_line(line):
    m = RANGE.match(line)
    if not m:
        return line
    lo = parse_int(m.group('lo'))
    hi = parse_int(m.group('hi'))
    if hi < lo:
        return line
    style = m.group('hi')  # mimic the hi token's style for all emitted labels
    labels = ' '.join('case %s:' % fmt(v, style) for v in range(lo, hi + 1))
    eol = '\r\n' if line.endswith('\r\n') else '\n'
    body = line.rstrip('\r\n')
    trail = m.group('trail')
    return m.group('indent') + labels + trail + eol


def process(path):
    with open(path, 'r', encoding='utf-8', newline='') as f:
        src = f.readlines()
    out = [expand_line(l) for l in src]
    if out != src:
        with open(path, 'w', encoding='utf-8', newline='') as f:
            f.writelines(out)
        changed = sum(1 for a, b in zip(src, out) if a != b)
        print('%s: expanded %d case-range line(s)' % (path, changed))
    else:
        print('%s: no change' % path)


if __name__ == '__main__':
    if len(sys.argv) < 2:
        sys.exit('usage: expand_case_ranges.py <file> ...')
    for p in sys.argv[1:]:
        process(p)
