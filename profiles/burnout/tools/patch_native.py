"""Burnout Legends (ULES00125): hot game functions rewritten as host code
(host/native_funcs.cpp). At each function's first block a call to the host
version returns to the caller when it did the work; otherwise the translated
code runs. The function's last block reports its result (PC check mode).

usage: python patch_native.py GENERATED_DIR   (patches the units in place)

Units missing from GENERATED_DIR are skipped: a directory holding a few
copied units (BURNOUT_GENERATED_OVERRIDES, linked before an already compiled
corpus) gets only its own hooks.
"""
import pathlib
import re
import sys

RETURN = """        jump_target = ctx.gpr[31];
        local_pc = jump_target;
        if (++local_transfers < 2048u) { entry_id = 0u; goto LOCAL_DISPATCH; }
        ctx.pc = jump_target;
        return;
"""

# (unit, entry label, unit of the end label, end label)
FUNCTIONS = [
    ("0142", "08A3FCD4", "0143", "08A401F0"),
]

# Plain calls at a block's start, the translated code going on after them:
# (unit, label). The host function burnout_hook_LABEL(memory, ctx) may do
# part of the block's work and move the guest registers on (the game's own
# audio mixer loops: all blocks but the last done by the host, the last one
# by the game's code so every register ends exactly as before).
HOOKS = [
    ("0018", "0884E4B4"),  # 0x0884DFFC's return block (check of the hand version)
    ("0019", "08850764"),  # 0x0884FEE0's return block (check of the glow quads by hand)
    ("0141", "08A39D5C"),  # 0x08A39C48 name id -> text: its return block (PC check)
    ("0151", "08A60F5C"),  # 0x08A60B38 2D strips: its return block (PC check)
    ("0151", "08A63C88"),  # 0x08A63984 texture words: its return block (PC check)
    ("0019", "08852938"),  # 0x088523E8 effect quads: its return in 0x08852844 (fx_check)
    ("0156", "08A7685C"),  # stereo interleave loop (mix_stereo.cpp, from Dominator)
    ("0156", "08A768B0"),  #   its return (check)
    ("0156", "08A76B1C"),  # mix: dst += src * volume (16 floats a block)
    ("0156", "08A76B88"),  #   its return (PC check)
    ("0156", "08A75DE4"),  # floats -> s16 with clamping (after the fill callback)
    ("0156", "08A75E84"),  #   its return (restores the count, v0)
    ("0156", "08A76F98"),  # s16 -> floats
    ("0156", "08A77028"),  #   its return (PC check)
    ("0140", "08A352E8"),  # passe_piste: list pointer at the start (PC dump)
    ("0140", "08A36260"),  #   its return block (PC dump of the words written)
    ("0140", "08A374CC"),  # rendu_image's return block (render_split_probe.cpp, PC research)
    ("0021", "08859F1C"),  # 0x08859B08's vertex clip-test loop (placed objects, native)
    ("0021", "0885A108"),  #   after the loop (PC check of burnout_jump_08859D80)
    ("0021", "0885A060"),  # returns from the clipper 0x0885A4EC (its check)
    ("0021", "0885A35C"),
    ("0021", "0885A430"),
    ("0140", "08A34818"),  # returns from the sphere test 0x088591B8 (its check)
    ("0140", "08A3591C"),
    ("0140", "08A3660C"),
    ("0021", "0885A120"),  # copy path loop head (check of burnout_jump_0885A110)
    ("0140", "08A346DC"),  # returns from the material state 0x0884CA3C (its check)
    ("0140", "08A35954"),
    ("0140", "08A359F4"),
    ("0140", "08A35C58"),
    ("0140", "08A364C8"),
    ("0143", "08A40264"),  # 0x08A40238 after the box test (its check)
    ("0140", "08A3596C"),  # return of a passe_piste callee (part_time)
    ("0140", "08A35A8C"),  # return of a passe_piste callee (part_time)
    ("0140", "08A35C34"),  # return of a passe_piste callee (part_time)
    ("0140", "08A35E38"),  # return of a passe_piste callee (part_time)
    ("0140", "08A36628"),  # return of a passe_piste callee (part_time)
    ("0140", "08A366E0"),  # return of a passe_piste callee (part_time)
    ("0140", "08A358A8"),  # return of a passe_piste callee (part_time)
    ("0140", "08A35A78"),  # return of a passe_piste callee (part_time)
    ("0140", "08A35C20"),  # return of a passe_piste callee (part_time)
    ("0140", "08A3657C"),  # return of a passe_piste callee (part_time)
    ("0140", "08A358B0"),  # return of a passe_piste callee (part_time)
    ("0140", "08A365F0"),  # return of a passe_piste callee (part_time)
    ("0140", "08A35498"),  # return of a passe_piste callee (part_time)
    ("0140", "08A35618"),  # return of a passe_piste callee (part_time)
    ("0140", "08A356B8"),  # return of a passe_piste callee (part_time)
    ("0140", "08A35E24"),  # return of a passe_piste callee (part_time)
    ("0140", "08A35EDC"),  # return of a passe_piste callee (part_time)
    ("0140", "08A36048"),  # return of a passe_piste callee (part_time)
    ("0140", "08A360E4"),  # return of a passe_piste callee (part_time)
    ("0140", "08A35338"),  # return of a passe_piste callee (part_time)
    ("0140", "08A356C0"),  # return of a passe_piste callee (part_time)
    ("0140", "08A35EE4"),  # return of a passe_piste callee (part_time)
    ("0140", "08A3638C"),  # return of a passe_piste callee (part_time)
    ("0140", "08A3599C"),  # return of a passe_piste callee (part_time)
    ("0020", "08855860"),  # rendu_image pass start marker (a0 = pass; PC pass timing)
    ("0020", "08855868"),  # rendu_image pass end marker
    ("0017", "0884AAD8"),  # after the tyre marks call (check of burnout_jump_0884AB9C)
    ("0017", "088481EC"),  # after the particles calls (check of burnout_jump_088486D8)
    ("0017", "08848224"),
    ("0015", "08842A3C"),  # after the dessin_sous_objet calls (check of burnout_jump_08842A84)
    ("0015", "08843D8C"),
    ("0142", "08A3D2C4"),  # 0x08A3C868 collision query: its epilogue (collide_check)
    ("0142", "08A3EFB4"),  # 0x08A3EEF8 box clip: its return block (collide_check)
]

# Jumps (2026-11-16): at a block's start, the host function
# burnout_jump_LABEL(memory, ctx) does the work of the blocks that follow and
# returns the guest address where the translated code goes on (a label of the
# same unit, or any registered address), or 0 to run the block as usual.
JUMPS = [
    ("0021", "08859B08"),  # 0x08859B08 head (frame, list header, strip globals, planes) -> 0x08859D80
    ("0021", "08859D80"),  # 0x08859B08: one strip's whole clip test (preload, loop) -> 0x0885A108
    ("0021", "0885A110"),  # 0x08859B08's copy path loop (all iterations but the last) -> 0x0885A120
]

# Jumps given the runtime (2026-11-17): burnout_jump_LABEL(rt, ctx) may call
# game functions itself (Runtime::invoke_chained_call); same return contract.
JUMPS_RT = [
    ("0018", "0884FBF4"),  # free effect slots cleared by hand -> its ra
    ("0018", "0884DFFC"),  # spinning meshes by hand (whole function) -> its ra
    ("0019", "0885022C"),  # 0x0884FEE0's quad loop by hand (glow quads) -> 0x08850764
    ("0151", "08A60B38"),  # 2D strip batcher (HUD, text): calls without a flush by hand -> its ra
    ("0151", "08A620F8"),  # 2D strip buffer flush (states without calls) into the frame packet -> its ra
    ("0151", "08A63984"),  # texture words (hand-written) -> its ra
    ("0140", "08A352E8"),  # passe_piste whole (entry to return, loop and callees) -> its ra
    ("0140", "08A356CC"),  # passe_piste's instance loop (17 lanes, cells, instances, calls) -> 0x08A35D20
    ("0017", "0884AB9C"),  # tyre marks: one mark system's vertices and PRIMs (native) -> its ra
    ("0017", "088486D8"),  # particles: one particle system's draw (native) -> its ra
    ("0015", "08842A84"),  # dessin_sous_objet: one sub-object (car marker/probes, then native) -> its ra
    ("0015", "088439BC"),  # dessin_objet (native) -> its ra
    ("0015", "08842718"),  # bone batches of a sub-object (native) -> its ra
    ("0015", "08841CE0"),  # reflection pass (native) -> its ra
    ("0015", "088408A8"),  # dessin_voiture (probe, then native) -> its ra
    ("0136", "08A27D0C"),  # rendu_image pass 0x08A3717C (native tree) -> its ra
    ("0018", "0884FEE0"),  # effect system x3 (probe, then native) -> its ra
    ("0017", "0884A62C"),  # effects 0x0884A62C (probe, then native) -> its ra
    ("0019", "08852844"),  # effect system x4 (probe, then native) -> its ra
    ("0019", "088523E8"),  # effect quads (hand-written, frame packet) -> its ra
    ("0142", "08A3C88C"),  # 0x08A3C868 collision query after its call of 0x08A3B7E8 (hand-written) -> its epilogue 0x08A3D2C4
    ("0142", "08A3EEF8"),  # triangle against a box, three slab passes (hand-written) -> its ra
]

# No result checked (entry hook only): (unit, entry label).
FUNCTIONS_VOID = [
    ("0141", "08A39C48"),  # name id (u64) -> 12 characters, base 40 (hand-written; v0:v1 set by the host)
    ("0140", "08A352E8"),  # passe_piste (probe: the track's cost)
    ("0140", "08A36D78"),  # rendu_image (probe: the whole frame's drawing)
    ("0143", "08A40238"),  # visibilite_instance (passe_piste: corners + box test; native)
    ("0021", "08859B08"),  # dessin_objet_decoupe (placed object drawn with its triangles clip-tested; probe)
    ("0021", "0885A4EC"),  # decoupe_triangles (the clipped triangles; probe)
    ("0021", "088591B8"),  # sphere_vue (placed object's bounding sphere against the view; native)
    ("0021", "088586C4"),  # passe_piste callee (call count, PSPRECOMP_BURNOUT_CALL_COUNT)
    ("0020", "08855C58"),  # passe_piste callee (call count, PSPRECOMP_BURNOUT_CALL_COUNT)
    ("0021", "088596C4"),  # passe_piste callee (call count, PSPRECOMP_BURNOUT_CALL_COUNT)
    ("0020", "08855BA0"),  # passe_piste callee (call count, PSPRECOMP_BURNOUT_CALL_COUNT)
    ("0018", "0884C8C8"),  # passe_piste callee (call count, PSPRECOMP_BURNOUT_CALL_COUNT)
    ("0021", "088596D0"),  # passe_piste callee (call count, PSPRECOMP_BURNOUT_CALL_COUNT)
    ("0020", "08855E5C"),  # passe_piste callee (call count, PSPRECOMP_BURNOUT_CALL_COUNT)
    ("0018", "0884C9C0"),  # passe_piste callee (call count, PSPRECOMP_BURNOUT_CALL_COUNT)
    ("0015", "08840494"),  # passe_piste callee (call count, PSPRECOMP_BURNOUT_CALL_COUNT)
    ("0021", "0885AD44"),  # passe_piste callee (call count, PSPRECOMP_BURNOUT_CALL_COUNT)
    ("0021", "0885ACA4"),  # passe_piste callee (call count, PSPRECOMP_BURNOUT_CALL_COUNT)
    ("0021", "088596DC"),  # passe_piste callee (call count, PSPRECOMP_BURNOUT_CALL_COUNT)
    ("0020", "088574F0"),  # passe_piste callee (call count, PSPRECOMP_BURNOUT_CALL_COUNT)
    ("0020", "08855870"),  # passe_piste callee (call count, PSPRECOMP_BURNOUT_CALL_COUNT)
    ("0020", "088551C4"),  # passe_piste callee (call count, PSPRECOMP_BURNOUT_CALL_COUNT)
    ("0020", "088549EC"),  # passe_piste callee (call count, PSPRECOMP_BURNOUT_CALL_COUNT)
    ("0015", "08842254"),  # passe_piste callee (call count, PSPRECOMP_BURNOUT_CALL_COUNT)
    ("0015", "088421EC"),  # passe_piste callee (call count, PSPRECOMP_BURNOUT_CALL_COUNT)
    ("0015", "088420BC"),  # passe_piste callee (call count, PSPRECOMP_BURNOUT_CALL_COUNT)
    ("0018", "0884CA3C"),  # etat_materiau (material and texture state of an instance; native)
    ("0019", "08851150"),  # ombre_vehicule? (0x08A17798, fades with height; probe)
    ("0124", "089F5BF8"),  # effects pass part 1 (0x08A371DC pass) (probe, PSPRECOMP_BURNOUT_PROBE_SKIP)
    ("0016", "08847928"),  # effect system x24 (0x089F5CE0) (probe, PSPRECOMP_BURNOUT_PROBE_SKIP)
    ("0017", "08848174"),  # effect system x24, second call (probe, PSPRECOMP_BURNOUT_PROBE_SKIP)
    ("0017", "0884AAC8"),  # effect system x6 (probe, PSPRECOMP_BURNOUT_PROBE_SKIP)
    ("0017", "0884806C"),  # effects setup (probe, PSPRECOMP_BURNOUT_PROBE_SKIP)
    ("0018", "0884FC44"),  # effects (probe, PSPRECOMP_BURNOUT_PROBE_SKIP)
    ("0124", "089F4E70"),  # effects end (probe, PSPRECOMP_BURNOUT_PROBE_SKIP)
    ("0127", "08A03C24"),  # effect (conditional) (probe, PSPRECOMP_BURNOUT_PROBE_SKIP)
]

# 64-bit results (v0, v1): (unit, entry label, label of the block that
# returns; the end hook goes just before its jump to ra, after v0/v1 are set).
FUNCTIONS64 = [
    ("0165", "08A99388", "08A994F0"),  # __udivdi3 (2026-11-13, ~2.7 % of the game code)
    ("0165", "08A998FC", "08A99A78"),  # __umoddi3 (~2.8 %)
]


def label_re(address: str) -> re.Pattern:
    # A profiling corpus has a label store after the label.
    return re.compile(r"(L_%s:\n(?:    psprecomp_profile_label = 0x%su;\n)?)" % (address, address))


def declare(text: str, line: str) -> str:
    if line in text:
        return text
    marker = "namespace psprecomp {\n"
    at = text.find(marker)
    if at < 0:
        raise SystemExit("namespace not found")
    return text[:at] + line + text[at:]


def main() -> int:
    root = pathlib.Path(sys.argv[1])
    for unit, label in HOOKS:
        name = f"burnout_hook_{label}"
        path = root / f"generated_unit_{unit}.cpp"
        if not path.exists():
            continue
        text = path.read_text(encoding="utf-8")
        if f"{name}(rt.memory(), ctx);" in text:
            continue
        text, found = label_re(label).subn(r"\1    %s(rt.memory(), ctx);  // patch_native.py\n" % name, text)
        if found != 1:
            raise SystemExit(f"L_{label} not found once in {path}")
        text = declare(text, f"void {name}(psprecomp::GuestMemory &memory, psprecomp::AllegrexContext &ctx);  // patch_native.py\n")
        path.write_text(text, encoding="utf-8")
        print("patched", path, label)
    for unit, label in JUMPS:
        name = f"burnout_jump_{label}"
        path = root / f"generated_unit_{unit}.cpp"
        if not path.exists():
            continue
        text = path.read_text(encoding="utf-8")
        if f"{name}(rt.memory(), ctx)" in text:
            continue
        hook = (r"\1    if (const std::uint32_t jump_to = %s(rt.memory(), ctx)) {  // patch_native.py\n" % name +
                "        local_pc = jump_to;\n"
                "        if (++local_transfers < 2048u) { entry_id = 0u; goto LOCAL_DISPATCH; }\n"
                "        ctx.pc = jump_to;\n"
                "        return;\n"
                "    }\n")
        text, found = label_re(label).subn(hook, text)
        if found != 1:
            raise SystemExit(f"L_{label} not found once in {path}")
        text = declare(text, f"std::uint32_t {name}(psprecomp::GuestMemory &memory, psprecomp::AllegrexContext &ctx);  // patch_native.py\n")
        path.write_text(text, encoding="utf-8")
        print("patched", path, label, "(jump)")
    for unit, label in JUMPS_RT:
        name = f"burnout_jump_{label}"
        path = root / f"generated_unit_{unit}.cpp"
        if not path.exists():
            continue
        text = path.read_text(encoding="utf-8")
        if f"{name}(rt, ctx)" in text:
            continue
        hook = (r"\1    if (const std::uint32_t jump_to = %s(rt, ctx)) {  // patch_native.py\n" % name +
                "        local_pc = jump_to;\n"
                "        if (++local_transfers < 2048u) { entry_id = 0u; goto LOCAL_DISPATCH; }\n"
                "        ctx.pc = jump_to;\n"
                "        return;\n"
                "    }\n")
        text, found = label_re(label).subn(hook, text)
        if found != 1:
            raise SystemExit(f"L_{label} not found once in {path}")
        text = declare(text, f"std::uint32_t {name}(psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx);  // patch_native.py\n")
        path.write_text(text, encoding="utf-8")
        print("patched", path, label, "(jump, runtime)")
    for unit, entry in FUNCTIONS_VOID:
        name = f"burnout_native_{entry}"
        path = root / f"generated_unit_{unit}.cpp"
        if not path.exists():
            continue
        text = path.read_text(encoding="utf-8")
        if f"{name}(rt.memory(), ctx)" in text:
            continue
        hook = (r"\1    if (%s(rt.memory(), ctx)) {  // patch_native.py\n" % name) + RETURN.replace("\\", "\\\\") + "    }\n"
        text, found = label_re(entry).subn(hook, text)
        if found != 1:
            raise SystemExit(f"L_{entry} not found once in {path}")
        text = declare(text, f"bool {name}(psprecomp::GuestMemory &memory, psprecomp::AllegrexContext &ctx);  // patch_native.py\n")
        path.write_text(text, encoding="utf-8")
        print("patched", path, entry)
    for unit, entry, end_unit, end in FUNCTIONS:
        name = f"burnout_native_{entry}"
        path = root / f"generated_unit_{unit}.cpp"
        if not path.exists() or not (root / f"generated_unit_{end_unit}.cpp").exists():
            continue
        text = path.read_text(encoding="utf-8")
        if f"{name}(rt.memory(), ctx)" not in text:
            hook = (r"\1    if (%s(rt.memory(), ctx)) {  // patch_native.py\n" % name) + RETURN.replace("\\", "\\\\") + "    }\n"
            text, found = label_re(entry).subn(hook, text)
            if found != 1:
                raise SystemExit(f"L_{entry} not found once in {path}")
            text = declare(text, f"bool {name}(psprecomp::GuestMemory &memory, psprecomp::AllegrexContext &ctx);  // patch_native.py\n")
            path.write_text(text, encoding="utf-8")
            print("patched", path, entry)
        path = root / f"generated_unit_{end_unit}.cpp"
        text = path.read_text(encoding="utf-8")
        if f"{name}_end(ctx.gpr[2])" not in text:
            text, found = label_re(end).subn(r"\1    %s_end(ctx.gpr[2]);  // patch_native.py\n" % name, text)
            if found != 1:
                raise SystemExit(f"L_{end} not found once in {path}")
            text = declare(text, f"void {name}_end(std::uint32_t v0);  // patch_native.py\n")
            path.write_text(text, encoding="utf-8")
            print("patched", path, end)
    for unit, entry, end in FUNCTIONS64:
        name = f"burnout_native_{entry}"
        path = root / f"generated_unit_{unit}.cpp"
        if not path.exists():
            continue
        text = path.read_text(encoding="utf-8")
        if f"{name}(rt.memory(), ctx)" in text:
            continue
        hook = (r"\1    if (%s(rt.memory(), ctx)) {  // patch_native.py\n" % name) + RETURN.replace("\\", "\\\\") + "    }\n"
        text, found = label_re(entry).subn(hook, text)
        if found != 1:
            raise SystemExit(f"L_{entry} not found once in {path}")
        m = label_re(end).search(text)
        if m is None:
            raise SystemExit(f"L_{end} not found in {path}")
        jump = text.find("    jump_target = ctx.gpr[31];\n", m.end())
        if jump < 0 or text.find("\nL_", m.end()) < jump:
            raise SystemExit(f"no return in the block L_{end}")
        text = text[:jump] + f"    {name}_end(ctx.gpr[2], ctx.gpr[3]);  // patch_native.py\n" + text[jump:]
        text = declare(text, f"bool {name}(psprecomp::GuestMemory &memory, psprecomp::AllegrexContext &ctx);  // patch_native.py\n")
        text = declare(text, f"void {name}_end(std::uint32_t v0, std::uint32_t v1);  // patch_native.py\n")
        path.write_text(text, encoding="utf-8")
        print("patched", path, entry, end)
    return 0


if __name__ == "__main__":
    sys.exit(main())
