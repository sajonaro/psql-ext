#!/usr/bin/env python3
"""
Check that every committed .svg still reflects its .d2 source.

Why this is a semantic check and not a byte comparison:

The obvious approach -- re-render each .d2 and diff the bytes against the
committed .svg -- does not work across machines. d2 embeds its fonts as
base64 (about 40% of a typical file here) under a generated family name like
`d2-1714666408-font-regular`. That identifier is stable for repeated renders
on one machine but differs on another, so a byte diff reports every diagram
as stale even with the d2 version pinned. Two CI runs were burned proving it.

So instead: extract every label from the .d2 source and assert it appears in
the rendered .svg's text. That is robust across d2 versions, machines and font
setups, and it still catches the mistake that actually happens -- adding or
renaming a node and forgetting to re-render. What it deliberately does NOT
catch is a pure layout or styling change, which is a fair trade for a check
that never false-alarms.
"""
import html
import pathlib
import re
import sys


def labels_of(src):
    out = set()
    for q in re.findall(r'"((?:[^"\\]|\\.)*)"', src):
        if q.startswith('#'):            # style.fill: "#1b2a4a" -- an attribute, not text
            continue
        for part in q.split('\\n'):
            part = part.replace('\\$', '$').strip()
            if len(part) >= 4 and re.search(r'[A-Za-z]{2}', part):
                out.add(re.sub(r'\s+', ' ', part))
    return out

fail = 0
for d2 in sorted(pathlib.Path('.').rglob('*.d2')):
    if '.git' in d2.parts:
        continue
    svg = d2.with_suffix('.svg')
    if not svg.exists():
        print(f"MISSING: {svg} -- source committed without a render"); fail = 1; continue
    text = html.unescape(re.sub(r'<[^>]+>', ' ', svg.read_text(encoding='utf-8')))
    text = re.sub(r'\s+', ' ', text)
    missing = sorted(l for l in labels_of(d2.read_text(encoding='utf-8')) if l not in text)
    if missing:
        print(f"STALE: {d2}")
        print(f"    {len(missing)} label(s) in the source do not appear in {svg.name}:")
        for m in missing[:5]:
            print(f"      {m!r}")
        fail = 1
if not fail:
    print("every diagram contains every label from its source")
sys.exit(fail)
