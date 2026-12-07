#!/usr/bin/env python3
"""Return hints on an already generated corpus (same rule as tools/codegen_main.cpp).

`jr $ra` first compares the return address with the return points of the
same-unit `jal` calls to the function it belongs to (the nearest same-unit
call target at or below it), each with its own direct branch, before the
table dispatch. A hint is only `if (jump_target == X) goto L_X;`, the label of
that very address, so a wrong or missing hint changes speed, never behaviour.

The corpora are generated with PSPRECOMP_NO_RETURN_HINTS=1 and then patched
(patch_native.py, to_native.py), so this applies the hints after the fact.

usage: add_return_hints.py SRC_DIR DST_DIR   (copies every file, hinted)
       add_return_hints.py --files F...      (rewrites these files in place)
"""
import bisect
import os
import re
import shutil
import sys

MAX_HINTS = 8  # kMaximumReturnHints
LABEL = re.compile(r'^L_([0-9A-F]{8}):')
RA_SET = re.compile(r'^\s*ctx\.gpr\[31\] = \(0x([0-9A-F]{8})u\);$')
GOTO = re.compile(r'^\s*goto L_([0-9A-F]{8});$')
PLAIN = '    if (++local_transfers < 2048u) { entry_id = 0u; goto LOCAL_DISPATCH; }'


def hint(text):
    crlf = '\r\n' in text  # files rewritten by the patch tools on Windows
    if crlf:
        text = text.replace('\r\n', '\n')
    lines = text.split('\n')
    labels = {m.group(1) for m in (LABEL.match(l) for l in lines) if m}
    # Same-unit JAL: $ra set, the delay slot (plain statements), then a goto
    # to a label; the return point must be a label too.
    returns = {}
    for i, line in enumerate(lines):
        m = RA_SET.match(line)
        if not m:
            continue
        ret = m.group(1)
        for j in range(i + 1, min(i + 6, len(lines))):
            g = GOTO.match(lines[j])
            if g:
                target = g.group(1)
                if target in labels and ret in labels:
                    lst = returns.setdefault(int(target, 16), [])
                    if len(lst) < MAX_HINTS and ret not in [r for r in lst]:
                        lst.append(ret)
                break
            s = lines[j].strip()
            if (s.startswith('if') or s.startswith('{') or s.startswith('}') or 'goto' in s
                    or 'return' in s or LABEL.match(lines[j]) or 'invoke' in s):
                break
    callees = sorted(returns)
    count = 0
    block = None
    for i, line in enumerate(lines):
        m = LABEL.match(line)
        if m:
            block = int(m.group(1), 16)
            continue
        if line != '    jump_target = ctx.gpr[31];' or block is None:
            continue
        k = bisect.bisect_right(callees, block)
        if k == 0:
            continue
        # This site's dispatch line, after the delay slot.
        for j in range(i + 1, min(i + 8, len(lines))):
            if LABEL.match(lines[j]):
                break
            if lines[j] == PLAIN and lines[j - 1] == '    local_pc = jump_target;':
                hs = returns[callees[k - 1]]
                lines[j] = '\n'.join(['    if (++local_transfers < 2048u) {']
                                     + ['        if (jump_target == 0x%su) goto L_%s;' % (h, h) for h in hs]
                                     + ['        entry_id = 0u; goto LOCAL_DISPATCH;', '    }'])
                count += 1
                break
    text = '\n'.join(lines)
    return (text.replace('\n', '\r\n') if crlf else text), count


def main():
    total = 0
    if sys.argv[1] == '--files':
        for f in sys.argv[2:]:
            s, n = hint(open(f, encoding='utf-8', newline='').read())
            open(f, 'w', encoding='utf-8', newline='').write(s)
            total += n
    else:
        src, dst = sys.argv[1], sys.argv[2]
        os.makedirs(dst, exist_ok=True)
        for name in sorted(os.listdir(src)):
            a, b = os.path.join(src, name), os.path.join(dst, name)
            if name.startswith('generated_unit_') and name.endswith('.cpp'):
                s, n = hint(open(a, encoding='utf-8', newline='').read())
                open(b, 'w', encoding='utf-8', newline='').write(s)
                total += n
            elif os.path.isfile(a):
                shutil.copy2(a, b)
    print('returns hinted:', total)


if __name__ == '__main__':
    main()
