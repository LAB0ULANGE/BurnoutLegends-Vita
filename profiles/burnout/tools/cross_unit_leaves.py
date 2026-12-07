"""Small leaf functions called across units, ranked by Vita samples.

On the Vita, a call into another unit (invoke_chained_direct, then the
dispatch of ra) costs far more than a short leaf's body: __ashldi3 and
0x088E55F4 (lg1, k1) were near the top of the profile for that alone. This
lists, for each target of a cross-unit call whose code from its label to its
first "jr ra" has no call and few statements, its call sites and the samples
of its labels in a Vita profile (vita_profile_windows.py output).

usage: python cross_unit_leaves.py GENERATED_DIR PROFILE.txt [MAX_STATEMENTS]
"""
import collections
import pathlib
import re
import sys

CALL = re.compile(r"invoke_chained_direct<&recomp_unit_(\d+)_entry, \d+u, \d+u, 0x([0-9A-F]{8})u>")


def main() -> int:
    folder = pathlib.Path(sys.argv[1])
    profile = sys.argv[2]
    limit = int(sys.argv[3]) if len(sys.argv) > 3 else 40
    samples = collections.Counter()
    total = 0
    for line in open(profile, encoding="utf-8"):
        a = line.split()
        if a[0] == "samples":
            total = int(a[1])
        elif len(a) == 2:
            samples[a[0].upper()] = int(a[1])
    texts = {}
    sites = collections.Counter()
    for path in sorted(folder.glob("generated_unit_*.cpp")):
        text = path.read_text(encoding="utf-8")
        texts[path.stem.rsplit("_", 1)[1]] = text
        for unit, address in CALL.findall(text):
            sites[(unit, address)] += 1
    rows = []
    for (unit, address), count in sites.items():
        text = texts.get(unit)
        if text is None:
            continue
        at = text.find(f"\nL_{address}:\n")
        if at < 0:
            continue
        end = text.find("jump_target = ctx.gpr[31];", at)
        if end < 0:
            continue
        body = text[at:end]
        if "invoke" in body or "gpr[31] = (0x" in body or "burnout_" in body:
            continue
        statements = sum(1 for l in body.splitlines() if l.strip().endswith(";") and not l.strip().startswith("goto"))
        if statements > limit:
            continue
        labels = re.findall(r"\nL_([0-9A-F]{8}):", text[at:end + 400])
        hits = sum(samples[l] for l in labels)
        rows.append((hits, address, unit, count, statements))
    rows.sort(reverse=True)
    for hits, address, unit, count, statements in rows[:30]:
        print(f"{address} unit {unit} sites {count:3} statements {statements:3} samples {hits:6} {100.0 * hits / max(total, 1):5.2f}%")
    return 0


if __name__ == "__main__":
    sys.exit(main())
