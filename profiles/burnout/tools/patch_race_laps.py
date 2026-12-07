"""Burnout Legends (ULES00125): the SELECT OPTIONS screens with REGION, TRACK
and RIVALS rows (count 3 at menu + 38) are built by three functions; the
block right after the RIVALS row (0x088B8754, 0x088D35A4, 0x088D3A1C) ends
by handing the rows to the list widget (menu + 36 / menu + 40). This
post-pass calls the host there (burnout_race_options_built, bonus_menu.cpp)
with the block's address; for Single Event > Race (0x088D35A4) the host adds
a fourth row LAPS (1-9) and sets the count to 4.

The widget's per-row setter (0x08934868: widget, row, state) is then called
for rows 0-2, the last call returning to 0x088D3644; there the LAPS row gets
the same call, with RIVALS' state (3, or 1 when menu + 32 is 3), once
(burnout_race_laps_row_pending). Without it the row shows 0 and ignores
LEFT/RIGHT.

usage: python patch_race_laps.py GENERATED_DIR   (patches the units in place)
"""
import pathlib
import re
import sys

BLOCK = re.compile(r"(    ctx\.gpr\[5\] = \(0u \| 1340u\);\n"
                   r"    if \(rt\.invoke_chained_direct<[^\n]*ctx\.pc == 0x([0-9A-F]+)u\) goto (L_[0-9A-F]+);\n"
                   r"    return;\n\3:\n(?:(?!L_).*\n)*?"
                   r"    aot_mem\.aot_store32(?:_at\(ctx\.gpr\[16\], 100, 0u\)|\(ctx\.gpr\[16\] \+ static_cast<std::uint32_t>\(100\), 0u\));\n)")
DECLARATION = ("void burnout_race_options_built(psprecomp::GuestMemory &memory, std::uint32_t menu, std::uint32_t builder,"
               " std::uint32_t widget);"
               "  // patch_race_laps.py\n")
EXPECTED = {"088B8754", "088D35A4", "088D3A1C"}

SETTER_END = "L_088D3644:\n"
SETTER_CALL = (
    SETTER_END
    + "    if (burnout_race_laps_row_pending(rt.memory())) {  // patch_race_laps.py: the LAPS row's setter\n"
    + "        ctx.gpr[6] = aot_mem.aot_load32(ctx.gpr[16] + static_cast<std::uint32_t>(32)) != 3u ? 3u : 1u;\n"
    + "        ctx.gpr[4] = (ctx.gpr[17] | 0u);\n"
    + "        ctx.gpr[5] = (0u | 3u);\n"
    + "        ctx.gpr[31] = (0x088D3644u);\n"
    + "        if (rt.invoke_chained_direct<&recomp_unit_0076_entry, 76u, 23u, 0x08934868u>(ctx, &aot_mem_shared)"
    + " && ctx.pc == 0x088D3644u) goto L_088D3644;\n"
    + "        return;\n"
    + "    }  // patch_race_laps.py\n"
)
SETTER_SEEN = "0x08934868u>(ctx, &aot_mem_shared) && ctx.pc == 0x088D3644u) goto L_088D3644;"
PENDING = "bool burnout_race_laps_row_pending(psprecomp::GuestMemory &memory);  // patch_race_laps.py\n"


def hooked(match: re.Match) -> str:
    return (match.group(1) + f"    burnout_race_options_built(rt.memory(), ctx.gpr[16], 0x{match.group(2)}u, ctx.gpr[17]);"
            "  // patch_race_laps.py: the LAPS row\n")


def main() -> int:
    found = set()
    for path in sorted(pathlib.Path(sys.argv[1]).glob("generated_unit_*.cpp")):
        text = path.read_text(encoding="utf-8")
        if "1340u" not in text:
            continue
        if "burnout_race_options_built" in text:
            found |= {a for a in EXPECTED if f"0x{a}u, ctx.gpr[17]);  // patch_race_laps.py" in text}
            continue
        here = [m.group(2) for m in BLOCK.finditer(text)]
        if not here:
            continue
        text = BLOCK.sub(hooked, text)
        declarations = DECLARATION
        if "088D35A4" in here:
            if text.count(SETTER_END) != 1 or SETTER_SEEN not in text:
                print("Race options setter end not found in", path)
                return 1
            text = text.replace(SETTER_END, SETTER_CALL)
            declarations += PENDING
        marker = "namespace psprecomp {\n"
        at = text.find(marker)
        if at < 0:
            print("namespace not found in", path)
            return 1
        text = text[:at] + declarations + text[at:]
        path.write_text(text, encoding="utf-8")
        found |= set(here)
        print("patched", path, ", ".join(here))
    if found != EXPECTED:
        print("options builders found:", sorted(found), "expected:", sorted(EXPECTED))
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
