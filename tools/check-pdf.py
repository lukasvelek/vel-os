#!/usr/bin/env python3
"""Checks PDFs the way a reader first looks at them (M43: what make test's printer got): the header, startxref
pointing at the cross-reference table, and every in-use entry of it pointing at its "N 0 obj".
Usage: check-pdf.py FILE... (exit 1 and a reason for the first bad one)"""
import re, sys

for path in sys.argv[1:]:
    d = open(path, 'rb').read()
    def bad(why):
        sys.exit('check-pdf: %s: %s' % (path, why))
    if not d.startswith(b'%PDF-1.') or not d.rstrip().endswith(b'%%EOF'):
        bad('no PDF header or %%EOF')
    m = re.search(rb'startxref\s+(\d+)\s+%%EOF\s*$', d)
    if not m:
        bad('no startxref')
    x = int(m.group(1))
    if d[x:x + 4] != b'xref':
        bad('startxref does not point at the xref table')
    lines = d[x:].split(b'\n')
    first, count = map(int, lines[1].split())
    for k in range(count):
        off, _, kind = lines[2 + k].split()[:3]
        if kind == b'n' and not d[int(off):].startswith(b'%d 0 obj' % (first + k)):
            bad('object %d is not where the xref says' % (first + k))
    for s in re.finditer(rb'/Length (\d+) >>\nstream\n', d):
        end = s.end() + int(s.group(1))
        if not d[end:end + 10].lstrip(b'\r\n').startswith(b'endstream'):
            bad('a stream is not as long as its /Length')
print('check-pdf: %d good' % len(sys.argv[1:]))
