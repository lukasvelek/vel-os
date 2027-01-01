#!/usr/bin/env python3
"""Checks the translations (M63): every text marked _(), N_() or vui_trn() in user/ against each
root/usr/share/locale/*/vel.po. Reports what a language lacks or no longer needs; fails when a
translation's %-directives differ from the text's, which would make printf read the wrong arguments.
po-check.py --list prints the texts."""
import glob, os, re, sys

STR = r'"(?:[^"\\]|\\.)*"'
ESC = {'n': '\n', 't': '\t'}

def text(quoted):  # the C or .po string(s) as one text
    s = ''.join(q[1:-1] for q in re.findall(STR, quoted))
    s = re.sub(r'\\u([0-9a-fA-F]{4})', lambda m: chr(int(m[1], 16)), s)
    return re.sub(r'\\(.)', lambda m: ESC.get(m[1], m[1]), s)

def directives(s):
    return re.findall(r'%[-+ #0]*(?:\*|\d+)?(?:\.(?:\*|\d+))?(?:hh|h|ll|l|z)?[a-zA-Z%]', s)

os.chdir(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
texts = {}
for path in sorted(glob.glob('user/*.c') + glob.glob('user/*.h') + glob.glob('user/vui/*.c')):
    src = open(path, encoding='utf-8').read()
    for m in re.finditer(r'\b(?:_|N_|vui_trn)\(\s*(%s(?:\s*%s)*)' % (STR, STR), src):
        texts.setdefault(text(m[1]), path)
for path in sorted(glob.glob('root/usr/share/apps/*')): # the launcher's names
    for line in open(path, encoding='utf-8'):
        if line.startswith('Name='):
            texts.setdefault(line[5:].strip(), path)
if '--list' in sys.argv:
    print('\n'.join(t.replace('\n', '\\n') for t in texts))
    sys.exit()

bad = 0
for path in sorted(glob.glob('root/usr/share/locale/*/vel.po')):
    lang, po = path.split('/')[4], open(path, encoding='utf-8').read()
    seen = set()
    for entry in re.split(r'\n\s*\n', po):
        m = re.search(r'^msgid\s+((?:%s\s*)+)' % STR, entry, re.M)
        if not m or not text(m[1]):
            continue
        id = text(m[1])
        if id in seen:
            print(f'{path}: twice: {id!r}'); bad = 1
        seen.add(id)
        for s in re.findall(r'^msgstr(?:\[\d\])?\s+((?:%s\s*)+)' % STR, entry, re.M):
            if text(s) and directives(text(s)) != directives(id):
                print(f'{path}: other %-directives than the text: {id!r}'); bad = 1
    lacks = [t for t in texts if t not in seen]
    print(f'po-check: {lang}: {len(seen)} texts, lacks {len(lacks)}, unused {len(seen - texts.keys())}')
    for t in lacks:
        print(f'  lacks {t!r} ({texts[t]})')
    for t in sorted(seen - texts.keys()):
        print(f'  unused {t!r}')
sys.exit(bad)
