#!/usr/bin/env python3
"""Copies of generated units for the game's SND thread on its own host thread.

Each SOURCE unit (generated_unit_NNNN.cpp, as generated or already patched by
patch_native.py) is written again as OUTDIR/snd_unit_NNNN.cpp: the same code,
its entry renamed snd_unit_NNNN_entry and taking burnout::SndRuntime
(host/snd_runtime.hpp) instead of psprecomp::Runtime; the dispatch wrapper and
the registration are left out. OUTDIR/snd_units.hpp declares the entries the
copies name, OUTDIR/snd_units_table.cpp defines the table by unit index and a
trap for each named unit that is not copied.

usage: python make_snd_units.py OUTDIR SOURCE_UNIT...
"""
import pathlib
import re
import sys


def main() -> int:
    out = pathlib.Path(sys.argv[1])
    out.mkdir(parents=True, exist_ok=True)
    copied, named = [], set()
    for source in sys.argv[2:]:
        text = pathlib.Path(source).read_text(encoding="utf-8")
        number = re.search(r"generated_unit_(\d{4})\.cpp$", source.replace("\\", "/")).group(1)
        signature = f"void recomp_unit_{number}_entry(Runtime &rt, AllegrexContext &ctx,"
        if text.count(signature) != 1:
            print(f"{source}: entry signature not found once")
            return 1
        end = text.find(f"\nvoid recomp_unit_{number}(Runtime &rt, AllegrexContext &ctx) {{")
        if end < 0:
            print(f"{source}: dispatch wrapper not found")
            return 1
        text = text[:end] + "\n} // namespace psprecomp\n"
        text = text.replace(signature, f"void recomp_unit_{number}_entry(burnout::SndRuntime &rt, AllegrexContext &ctx,")
        if text.count('#include "generated_units.hpp"\n') != 1:
            print(f"{source}: generated_units.hpp include not found once")
            return 1
        text = text.replace('#include "generated_units.hpp"\n', '#include "snd_runtime.hpp"\n#include "snd_units.hpp"\n')
        named.update(re.findall(r"recomp_unit_(\d{4})_entry", text))
        text = re.sub(r"recomp_unit_(\d{4})", r"snd_unit_\1", text)
        (out / f"snd_unit_{number}.cpp").write_text(text, encoding="utf-8", newline="\n")
        copied.append(number)
    named.update(copied)
    args = "(burnout::SndRuntime &rt, AllegrexContext &ctx, std::uint16_t direct_entry_id, GuestMemory::AotFastView &aot_mem_shared)"
    header = ["#pragma once", "// make_snd_units.py", '#include "snd_runtime.hpp"', "namespace psprecomp {"]
    header += [f"void snd_unit_{n}_entry{args};" for n in sorted(named)]
    header += ["} // namespace psprecomp", ""]
    (out / "snd_units.hpp").write_text("\n".join(header), encoding="utf-8", newline="\n")
    table = ["// make_snd_units.py", '#include "snd_units.hpp"', "namespace psprecomp {"]
    for n in sorted(named - set(copied)):
        table.append(f"void snd_unit_{n}_entry(burnout::SndRuntime &rt, AllegrexContext &ctx, std::uint16_t, GuestMemory::AotFastView &) "
                     f"{{ rt.outside({int(n)}u, ctx); }}")
    table += ["} // namespace psprecomp", "namespace burnout {", "const SndRuntime::Entry SndRuntime::entries[SndRuntime::kUnits] = {"]
    numbers = {int(n) for n in copied}
    for i in range(256):
        table.append(f"    &psprecomp::snd_unit_{i:04d}_entry," if i in numbers else "    nullptr,")
    table += ["};", "} // namespace burnout", ""]
    (out / "snd_units_table.cpp").write_text("\n".join(table), encoding="utf-8", newline="\n")
    print(f"{len(copied)} units copied, {len(named) - len(copied)} trapped -> {out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
