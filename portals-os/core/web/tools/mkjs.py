#!/usr/bin/env python3
"""mkjs.py - prelude.js -> prelude.h (a C string; without comment lines and indentation)."""
import os, sys
here = os.path.dirname(os.path.abspath(__file__))
src = open(os.path.join(here, '..', 'prelude.js'), encoding='utf-8').read()
out = ['/* prelude.h - made by tools/mkjs.py from prelude.js, do not change it here */', 'static const char web_prelude[] =']
for line in src.split('\n'):
    line = line.strip()
    if not line or line.startswith('//'):
        out.append('"\\n"')                       # line numbers stay right
        continue
    data = ''.join('\\\\' if c == '\\' else '\\"' if c == '"' else c for c in line).replace('??', '?\\?')
    assert all(ord(c) < 128 for c in data), line
    out += ['"' + data + '\\n"']
out[-1] += ';'
open(os.path.join(here, '..', 'prelude.h'), 'w').write('\n'.join(out) + '\n')
