// Own GXM renderer, G2 (2026-11-23): the renderer's GLSL shaders
// (gl_shaders.hpp, filters.cpp) translated to Cg for SceShaccCg.
//
// The GLSL is ours and simple, so the translation is too: the defines that
// select a variant are resolved first (a small preprocessor: #define,
// #if/#elif/#else/#endif over integer expressions), then GLSL types and
// functions become Cg ones through macros, matrix products become mul()
// (matrices are uploaded in GL's column order, so GLSL's M * v is mul(v, M)),
// attributes and varyings become static globals that a generated main()
// fills from its parameters and copies to its outputs (varyings by name on
// TEXCOORD0..), gl_Position and gl_FragColor too.
#pragma once

#include <string>

namespace burnout::gxm {

// `defines` (lines of #define, as the GL path prefixes them) then `glsl`.
std::string glsl_to_cg(const std::string &defines, const std::string &glsl, bool fragment);

}  // namespace burnout::gxm
