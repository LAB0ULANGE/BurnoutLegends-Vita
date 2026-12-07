"""Turn a range of translated code (a generated unit, override or not) into a
host function body for native_funcs.cpp, the way the passe_piste loop natives
were written:

- guest memory through ClipperRam `m` (folds the 0x48 uncached mirror, raw
  pointer, no GuestMemory call);
- each call (invoke_chained_direct) through loop_call: host versions first, no
  runtime dispatch; a callee that cannot be chained hands the rest back
  (`return false`, ctx.pc where the game's code goes on);
- the return (jr ra) leaves ctx.pc = ra and returns true;
- float compares and multiplies on the bits (flt / fle / clip_mul: a float
  compare is vcmpe + vmrs on the Vita).

usage: to_native.py UNIT.cpp FIRST_LABEL END_LABEL NAME [NEXT_UNIT.cpp] > out.cpp
(END_LABEL is the first label not taken. NEXT_UNIT.cpp: a function running
on into the next 16 KiB unit; END_LABEL is then in that unit, and the two
pieces are joined: the first unit's closing `ctx.pc = <next>; return;` and
cross-unit jumps into the range become gotos.)
"""
import re
import sys

src, first, end, name = sys.argv[1:5]
lines = open(src, encoding="utf8").read().splitlines()
s = lines.index(f"L_{first}:")
if len(sys.argv) > 5:
    nxt = open(sys.argv[5], encoding="utf8").read().splitlines()
    close = next(k for k in range(s, len(lines)) if re.fullmatch(r"    ctx\.pc = 0x([0-9A-F]{8})u; return;", lines[k]))
    start = re.fullmatch(r"    ctx\.pc = 0x([0-9A-F]{8})u; return;", lines[close]).group(1)
    ns = nxt.index(f"L_{start}:")
    body = lines[s:close] + [f"    goto L_{start};"] + nxt[ns:nxt.index(f"L_{end}:")]
else:
    e = lines.index(f"L_{end}:")
    body = lines[s:e]

labels = {l[2:-1] for l in body if re.fullmatch(r"L_[0-9A-F]{8}:", l)}
# Jumps to the other unit's part of the range (a branch across the boundary).
body = [re.sub(r"\(void\)rt\.invoke_chained_direct<[^>]*, (0x([0-9A-F]{8}))u>\(ctx, &aot_mem_shared\); return;",
               lambda mm: f"goto L_{mm.group(2)};" if mm.group(2) in labels else mm.group(0), l) for l in body]

out = []
i = 0
calls = []
while i < len(body):
    l = body[i]
    m = re.search(r"if \(rt\.invoke_chained_direct<[^>]*, (0x[0-9A-F]{8})u>\(ctx, &aot_mem_shared\) && ctx\.pc == (0x[0-9A-F]{8})u\) goto L_([0-9A-F]{8});", l)
    if m:
        target, ret, lab = m.groups()
        assert body[i + 1].strip() == "return;", body[i + 1]
        indent = l[: len(l) - len(l.lstrip())]
        out.append(f"{indent}if (!loop_call(rt, ctx, {target}u, {ret}u)) return false;")
        out.append(f"{indent}goto L_{lab};")
        calls.append(target)
        i += 2
        continue
    if l.strip().startswith("jump_target = ctx.gpr[31];"):
        indent = l[: len(l) - len(l.lstrip())]
        out.append(f"{indent}{{ const std::uint32_t ra_out = ctx.gpr[31];")
        i += 1
        while body[i].strip() != "local_pc = jump_target;":
            out.append(body[i])
            i += 1
        assert body[i + 1].strip().startswith("if (++local_transfers")
        assert body[i + 2].strip() == "ctx.pc = jump_target;"
        assert body[i + 3].strip() == "return;"
        out.append(f"{indent}ctx.pc = ra_out; return true; }}")
        i += 4
        continue
    if "jump_target" in l or "LOCAL_DISPATCH" in l or "invoke_" in l:
        raise SystemExit(f"unhandled: {l}")
    l = l.replace("aot_mem.aot_load32(", "m.l32(").replace("aot_mem.aot_store32(", "m.s32(")
    l = l.replace("aot_mem.aot_load16(", "m.lu16(").replace("aot_mem.aot_store16(", "m.s16(")
    l = l.replace("aot_mem.aot_load8(", "m.lu8(").replace("aot_mem.aot_store8(", "m.s8(")
    l = l.replace("(rt.memory(), ctx)", "(memory, ctx)")
    l = re.sub(r"ctx\.set_fpu_condition\(\((ctx\.fpr\[\d+\]) < (ctx\.fpr\[\d+\])\)\)", r"ctx.set_fpu_condition(flt(\1, \2))", l)
    l = re.sub(r"ctx\.set_fpu_condition\(\((ctx\.fpr\[\d+\]) <= (ctx\.fpr\[\d+\])\)\)", r"ctx.set_fpu_condition(fle(\1, \2))", l)
    l = re.sub(r"ctx\.set_fpu_condition\(\(!\(std::isnan\((ctx\.fpr\[\d+\])\) \|\| std::isnan\((ctx\.fpr\[\d+\])\)\) && \1 == \2\)\)",
               r"ctx.set_fpu_condition(feq(\1, \2))", l)
    # Other NaN tests (VFPU conversions) on the bits (a float test is vcmp + vmrs on the Vita).
    l = re.sub(r"std::isnan\(([A-Za-z_][A-Za-z0-9_\[\]\.]*)\)", r"float_nan(std::bit_cast<std::uint32_t>(\1))", l)
    l = re.sub(
        r"\{ const float fs = (ctx\.fpr\[\d+\]); const float ft = (ctx\.fpr\[\d+\]); if \(\(std::isinf\(fs\) && ft == 0\.0f\) \|\| \(std::isinf\(ft\) && fs == 0\.0f\)\) (ctx\.fpr\[\d+\]) = std::bit_cast<float>\(0x7FC00000u\); else \3 = fs \* ft; \}",
        r"\3 = clip_mul(\1, \2);",
        l,
    )
    if "aot_mem" in l or "isinf" in l or "isnan" in l or "set_fpu_condition((" in l:
        raise SystemExit(f"unconverted: {l}")
    # Call to a function of the same unit: ra set a few lines before, a plain
    # goto to the callee, its return label right after -> loop_call.
    mg = re.fullmatch(r"(\s*)goto L_([0-9A-F]{8});", l)
    if mg and mg.group(2) not in labels and i + 1 < len(body):
        nxt = re.fullmatch(r"L_([0-9A-F]{8}):", body[i + 1])
        ra_line = next((k for k in range(len(out) - 1, max(len(out) - 4, -1), -1)
                        if re.fullmatch(r"\s*ctx\.gpr\[31\] = \(0x[0-9A-F]{8}u\);", out[k])), None)
        if nxt and ra_line is not None and f"0x{nxt.group(1)}u" in out[ra_line]:
            indent, target = mg.groups()
            out.append(f"{indent}if (!loop_call(rt, ctx, 0x{target}u, 0x{nxt.group(1)}u)) return false;")
            out.append(f"{indent}goto L_{nxt.group(1)};")
            calls.append(f"0x{target}")
            i += 1
            continue
    for g in re.findall(r"goto L_([0-9A-F]{8});", l):
        if g not in labels:
            raise SystemExit(f"jump out of the range: {l}")
    out.append(l)
    i += 1

print(f"// {first}..{end} from {src.split('/')[-1]} (tools/to_native.py); calls: {', '.join(sorted(set(calls)))}")
print(f"bool {name}(psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {{")
print("    psprecomp::GuestMemory &memory = rt.memory();")
print("    const auto [ram, size] = guest_ram(memory);")
print("    const ClipperRam m{memory, ram, size};")
print("    (void)memory;")
print(f"    goto L_{first};")
for l in out:
    print(l)
print("}")
