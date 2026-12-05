#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Check the relative links in the repository's Markdown files.

usage: check_doc_links.py [repo root]

Reports links to files that do not exist and #anchors that match no
heading (GitHub's heading-to-anchor rule), and exits 1 if there are any.
"""
import re,sys,os,glob
root=sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
def anchors(path):
    a=set()
    for l in open(path,encoding='utf-8'):
        m=re.match(r'^#+\s+(.*)',l)
        if m:
            h=m.group(1).strip().lower()
            h=re.sub(r'[^\w\- ]','',h).replace(' ','-')
            a.add(h)
    return a
bad=0
files=[f for f in glob.glob(root+'/**/*.md',recursive=True) if '/build' not in f]
for f in files:
    txt=open(f,encoding='utf-8').read()
    txt=re.sub(r'```.*?```','',txt,flags=re.S)
    for m in re.finditer(r'!?\[[^\]]*\]\(([^)\s]+)\)',txt):
        u=m.group(1)
        if re.match(r'[a-z]+:',u): continue
        p,_,frag=u.partition('#')
        tgt=os.path.normpath(os.path.join(os.path.dirname(f),p)) if p else f
        if not os.path.exists(tgt): print(f"{f}: missing {u}"); bad+=1; continue
        if frag and tgt.endswith('.md') and frag not in anchors(tgt):
            print(f"{f}: bad anchor {u}"); bad+=1
print(f"{bad} broken link(s)" if bad else "all links resolve")
sys.exit(1 if bad else 0)
