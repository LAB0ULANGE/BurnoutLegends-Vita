"""Calls to short leaves in other units go straight to a host copy (Dominator ic1-ic2).

On the Vita a call into another unit (invoke_chained_direct, then the
dispatch of ra) costs more than a short leaf's body. For each leaf below,
host/inline/inline_ADDR.cpp (make_inline_copy.py, from the Vita corpus
PSPRecomp/out/gen_opt16) holds its translated body unchanged; this rewrites
the call sites of the given override units to call it, then goes on at the
return label as the runtime would have.

The copies come from gen_opt16: run this on Vita override units only.

usage: python inline_leaves.py OVERRIDE_DIR
"""
import pathlib
import re
import sys

# Leaves picked with cross_unit_leaves.py on user_profall (2026-12-02); those
# that jump out of themselves (0x08A7F60C, 0x08A7E398, 0x08A6C130) are left.
LEAVES = [
    "08847D8C", "089B5884", "089B58A0", "089B6B2C", "089E5CF8", "08A0E798",
    "08A1C234", "08A34C24", "08A3F3AC", "08A7F6C4", "08A7F798",
]
PARAMS = "psprecomp::AllegrexContext &ctx, const psprecomp::GuestMemory::AotFastView &aot_mem"


def main() -> int:
    folder = pathlib.Path(sys.argv[1])
    total = 0
    for address in LEAVES:
        name = f"burnout_inline_{address}"
        call = re.compile(r"    if \(rt\.invoke_chained_direct<&recomp_unit_\d+_entry, \d+u, \d+u, 0x%su>\(ctx, &aot_mem_shared\) "
                          r"&& ctx\.pc == 0x([0-9A-F]{8})u\) goto L_\1;\n    return;\n" % address)
        for path in sorted(folder.glob("generated_unit_*.cpp")):
            text = path.read_text(encoding="utf-8")
            text, found = call.subn(lambda m: f"    {name}(ctx, aot_mem);  // inline_leaves.py\n    goto L_{m.group(1)};\n", text)
            if found == 0:
                continue
            line = f"void {name}({PARAMS});  // inline_leaves.py\n"
            if line not in text:
                at = text.find("namespace psprecomp {\n")
                if at < 0:
                    raise SystemExit(f"namespace not found in {path}")
                text = text[:at] + line + text[at:]
            path.write_text(text, encoding="utf-8")
            total += found
            print("inlined", path.name, address, found)
    print("sites", total)
    return 0


if __name__ == "__main__":
    sys.exit(main())
