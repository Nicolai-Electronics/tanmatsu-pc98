#!/usr/bin/env python3
"""cov.py <fastexec.c> <fuzz report files...>: verified opcode coverage of the fast path against its dispatch tables.

Sums the COV*/SUB* lines of fuzz reports (single tests whose code bytes were checked at CS:IP before the step) and
lists (a) handlers of fastexec.c that were never executed, (b) opcodes executed although the tables say unsupported."""
import re, sys

src = open(sys.argv[1]).read()
tabs = {}
for name, key in (('fx_lab1', 'COV1'), ('fx_lab0f', 'COV0F'), ('fx_lab66', 'COV66'), ('fx_lab660f', 'COV660F')):
    m = re.search(r'static const void \*const ' + name + r'\[256\] = \{(.*?)\};', src, re.S)
    labs = re.findall(r'&&(\w+)', m.group(1))
    assert len(labs) == 256
    tabs[key] = labs
PFX = {0x26, 0x2e, 0x36, 0x3e, 0x64, 0x65, 0x66, 0x0f}
cov = {k: [[0, 0, 0, 0] for _ in range(256)] for k in tabs}
sub = {'SUB1': {}, 'SUB66': {}}
tests = verified = 0
files = 0
for fn in sys.argv[2:]:
    try:
        txt = open(fn).read()
    except OSError:
        continue
    files += 1
    for line in txt.splitlines():
        line = line.strip()
        m = re.match(r'(COV1|COV0F|COV66|COV660F) \(.*?\):(.*)', line)
        if m:
            for it in m.group(2).split():
                op, v = it.split(':')
                a = [int(x) for x in v.split('/')]
                for i in range(4):
                    cov[m.group(1)][int(op, 16)][i] += a[i]
            continue
        m = re.match(r'(SUB1|SUB66) \(.*?\):(.*)', line)
        if m:
            for it in m.group(2).split():
                k, v = it.split(':')
                a = [int(x) for x in v.split('/')]
                d = sub[m.group(1)].setdefault(k, [0, 0])
                d[0] += a[0]; d[1] += a[1]
            continue
        m = re.match(r'verified single tests (\d+)', line)
        if m:
            verified += int(m.group(1))
print('files %d, verified single tests %d' % (files, verified))
for key in ('COV1', 'COV0F', 'COV66', 'COV660F'):
    labs = tabs[key]
    sup = [i for i in range(256) if labs[i] != 'L_UNSUP' and not (key in ('COV1', 'COV66') and i in PFX)]
    ex = [i for i in sup if cov[key][i][0]]
    never = [i for i in sup if not cov[key][i][0]]
    stray = [i for i in range(256) if labs[i] == 'L_UNSUP' and cov[key][i][0]]
    counts = sorted(cov[key][i][0] for i in sup)
    print('%s: %d supported opcodes, %d executed (min %d, median %d executions); with a device access: %d opcodes; through fx_slow: %d'
          % (key, len(sup), len(ex), counts[0] if counts else 0, counts[len(counts) // 2] if counts else 0,
             sum(1 for i in sup if cov[key][i][2]), sum(1 for i in sup if cov[key][i][3])))
    if never:
        print('   never executed: ' + ' '.join('%02x(%s)' % (i, labs[i]) for i in never))
    if stray:
        print('   executed but L_UNSUP in the table: ' + ' '.join('%02x:%d' % (i, cov[key][i][0]) for i in stray))
    low = [i for i in sup if 0 < cov[key][i][0] < 500]
    if low:
        print('   fewer than 500 executions: ' + ' '.join('%02x:%d' % (i, cov[key][i][0]) for i in low))
    nodev = [i for i in sup if cov[key][i][0] and not cov[key][i][3]]
for key in ('SUB1', 'SUB66'):
    grp = {}
    for k, v in sub[key].items():
        op, s = k.split('.')
        grp.setdefault(op, {})[s] = v
    for op in ('80', '81', '82', '83', '8c', '8e', '8f', 'c0', 'c1', 'c6', 'c7', 'd0', 'd1', 'd2', 'd3', 'f6', 'f7', 'fe', 'ff'):
        if op in grp:
            print('   %s %s: ' % (key, op) + ' '.join('/%s:%d(dev %d)' % (s, grp[op][s][0], grp[op][s][1]) for s in sorted(grp[op])))
