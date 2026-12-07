#!/usr/bin/env python3
"""Profile labels on an already generated corpus (as PSPRECOMP_PROFILE_LABELS=1).

Every block stores its guest address to `psprecomp_profile_label`, which the
Vita sampling thread (BURNOUT_VITA_PROFILE) reads. Measuring builds only.

usage: add_profile_labels.py SRC_DIR DST_DIR   (copies every file, labelled)
       add_profile_labels.py --files F...      (rewrites these files in place)
"""
import os
import re
import shutil
import sys

LABEL = re.compile(r'^L_([0-9A-F]{8}):')
DECL = 'extern "C" volatile std::uint32_t psprecomp_profile_label;'


def label(text):
    crlf = '\r\n' in text
    if crlf:
        text = text.replace('\r\n', '\n')
    out, count = [], 0
    for line in text.split('\n'):
        out.append(line)
        m = LABEL.match(line)
        if m:
            out.append('    psprecomp_profile_label = 0x%su;' % m.group(1))
            count += 1
    text = '\n'.join(out)
    if DECL not in text:
        # Before the namespace, as the generator's units header does.
        text = text.replace('namespace psprecomp {', DECL + '\nnamespace psprecomp {', 1)
    return (text.replace('\n', '\r\n') if crlf else text), count


def main():
    total = 0
    if sys.argv[1] == '--files':
        for f in sys.argv[2:]:
            s, n = label(open(f, encoding='utf-8', newline='').read())
            open(f, 'w', encoding='utf-8', newline='').write(s)
            total += n
    else:
        src, dst = sys.argv[1], sys.argv[2]
        os.makedirs(dst, exist_ok=True)
        for name in sorted(os.listdir(src)):
            a, b = os.path.join(src, name), os.path.join(dst, name)
            if name.startswith('generated_unit_') and name.endswith('.cpp'):
                s, n = label(open(a, encoding='utf-8', newline='').read())
                open(b, 'w', encoding='utf-8', newline='').write(s)
                total += n
            elif os.path.isfile(a):
                shutil.copy2(a, b)
    print('blocks labelled:', total)


if __name__ == '__main__':
    main()
