// gxm52: what a native mesh keeps for its direct draws in the own GXM
// renderer (gxm_gl.cpp): the patched vertex program of the program and
// attribute layouts it was last drawn with.
#pragma once

#include <cstdint>

namespace burnout::gxm {
// Two entries (gxm53): a car piece is drawn with its body's program and
// with its reflection's.
struct MeshDraw {
    const void *program[2]{};
    void *vertex_program[2]{};
    std::uint32_t signature[2]{};
    std::uint32_t next{};  // entry replaced next
};
}  // namespace burnout::gxm
