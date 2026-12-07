# vitaGL patches (Burnout)

`burnout-vitagl.patch`: our changes to vitaGL (tools/src/vitaGL, upstream
commit 2bdbe89), built into the vitasdk's `libvitaGL.a`:

- scene valid region and depth keep per framebuffer (render scale, 2026-11-07);
- `vglEnableDrawProfile` / `vglGetDrawProfile`: time of each part of
  `glDrawElements` with custom shaders (PERF builds, 2026-11-13);
- GXM state cache (`vglEnableStateCache`, on by default, 2026-11-13): the
  custom-shader draw does not re-patch the vertex program for the same
  program and attribute layout, nor set again the vertex/fragment program or a
  fragment texture equal to the previous draw's; every new scene and every
  other vitaGL path that sets them forgets the cache. Library before it:
  `libvitaGL.a.before_statecache`.

Rebuild: compile the changed sources with the flags of `obj/cmds.sh` and
`arm-vita-eabi-ar r` them into `libvitaGL.a` (the 2026-11-07 library is kept
as `libvitaGL.a.orig_2026-11-07`); copy `source/vitaGL.h` to the vitasdk's
include folder.
- `vglDrawDirect` (2026-11-19, own GXM path, first brick, tex100): a draw of
  16-bit indices from GPU buffers with the current program, textures,
  uniforms and state, without the GL vertex arrays; the caller gives the
  attribute layout and keeps the patched vertex program (`vglDirectCache`).
  Additive: no existing function changed. Library before it:
  `libvitaGL.a.before_direct` (header `vitaGL.h.before_direct`).
- tex102 (2026-11-19, second brick): `vglDrawDirect` takes the caller's
  default uniform buffers (NULL: vitaGL's, as before), and
  `vglGetProgramDirect` gives a program's GXM programs and vitaGL's copies of
  its default uniform buffers, so direct draws skip `glUniform*`.
