"""Burnout Legends (ULES00125), measuring builds only: a host mark at every
label of the game's frame function and of the functions it calls in its unit (RANGES, unit 0002), so
the host can time what runs between two of them (burnout_loop_mark,
loop_probe.txt). Never for a build that is kept.

usage: python patch_loop_marks.py SOURCE_UNIT PATCHED_COPY [LO-HI ...]
"""
import pathlib
import re
import sys

# Unit 0002: the frame function and the four it calls in its own unit. Other units: ranges given as LO-HI arguments.
RANGES = [(0x0880D000, 0x0880D300), (0x0880EE00, 0x0880F6E8)]
DECLARATION = ("void burnout_loop_mark(std::uint32_t address);  // patch_loop_marks.py\n"
               "void burnout_loop_target(std::uint32_t site, std::uint32_t target);  // patch_loop_marks.py\n")


def main() -> int:
    if len(sys.argv) > 3:
        RANGES[:] = [tuple(int(x, 16) for x in r.split("-")) for r in sys.argv[3:]]
    text = pathlib.Path(sys.argv[1]).read_text(encoding="utf-8")
    count = 0

    def mark(match):
        nonlocal count
        address = int(match.group(1), 16)
        if not any(lo <= address <= hi for lo, hi in RANGES):
            return match.group(0)
        count += 1
        return f"{match.group(0)}    burnout_loop_mark(0x{address:08X}u);  // patch_loop_marks.py\n"

    text = re.sub(r"^L_([0-9A-F]{8}):\n", mark, text, flags=re.M)
    # Indirect calls under a marked label: the host is told where they go (burnout_loop_target).
    lines = text.split("\n")
    label = None
    for i, line in enumerate(lines):
        m = re.match(r"L_([0-9A-F]{8}):$", line)
        if m:
            address = int(m.group(1), 16)
            label = address if any(lo <= address <= hi for lo, hi in RANGES) else None
        elif label is not None and line == "    ctx.pc = jump_target;":
            lines[i] = f"    burnout_loop_target(0x{label:08X}u, jump_target);  // patch_loop_marks.py\n" + line
    text = "\n".join(lines)
    marker = "namespace psprecomp {\n"
    at = text.find(marker)
    if at < 0 or count == 0:
        print("nothing patched")
        return 1
    text = text[:at] + DECLARATION + text[at:]
    out = pathlib.Path(sys.argv[2])
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_bytes(text.encode("utf-8"))
    print("marks:", count, "->", out)
    return 0


if __name__ == "__main__":
    sys.exit(main())
