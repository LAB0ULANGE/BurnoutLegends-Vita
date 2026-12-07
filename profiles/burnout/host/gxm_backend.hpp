// Own GXM renderer (step 4, 2026-11-23): the PS Vita's GPU driven without
// vitaGL. G1 (this file's first brick): GXM initialised, GPU memory, the three
// 960x544 display buffers and their depth/stencil surface, scenes, the display
// queue, and shaders compiled at run time by SceShaccCg (vitashark).
#pragma once

#include <psp2/gxm.h>

#include <cstddef>
#include <cstdint>
#include <string>

namespace burnout::gxm {

constexpr int kDisplayWidth = 960;
constexpr int kDisplayHeight = 544;
constexpr int kDisplayBuffers = 3;

enum class Memory {
    Cdram,     // video memory (render targets, textures): GPU fast, CPU write-combined
    Lpddr,     // main memory, uncached, GPU mapped (vertex/index data written by the CPU)
};

struct Sizes {
    std::size_t cdram{};   // heap sizes (0: what is free, minus a margin)
    std::size_t lpddr{};
    std::size_t parameter_buffer{16u << 20u};
    std::size_t vdm_ring{512u << 10u}, vertex_ring{8u << 20u}, fragment_ring{2u << 20u};
    bool display_depth{true};  // a depth/stencil of its own for begin_display_scene (the test app)
    unsigned display_scenes{8u};
};

// GXM, the context, the display buffers and the shader patcher; false with a
// reason in `error`.
bool initialize(const Sizes &sizes, std::string &error);
void finish();  // waits for the GPU
bool ready();

// GPU memory from the heaps (mapped once for the GPU). nullptr when full.
void *allocate(Memory kind, std::size_t size, std::size_t align);
void release(void *pointer);
std::size_t free_bytes(Memory kind);

SceGxmContext *context();
SceGxmShaderPatcher *patcher();

// The display: a scene on the back buffer, then the swap (vsync: wait for
// the vertical blank in the display queue; dialog: the system common dialog
// draws itself over the swapped buffer).
void begin_display_scene();
void end_scene();
void swap(bool vsync, bool dialog, void *dialog_depth = nullptr);
const SceGxmColorSurface &display_surface();
void *display_address();
SceGxmRenderTarget *display_target();
SceGxmSyncObject *display_sync();

// A shader compiled by SceShaccCg (Cg source); nullptr with the compiler's
// messages in `log`. The program is malloc'ed: kept for the program's life.
const SceGxmProgram *compile(const char *source, bool fragment, std::string &log);

std::string memory_report();

// The GL subset on GXM (gxm_gl.cpp, the game's eboot_gxm): initialize() plus
// what the GL functions need; the swap closes the frame (fence, scratch).
bool gl_initialize(const Sizes &sizes, unsigned fbo_scenes, std::string &error);
void gl_swap(bool dialog);
std::string gl_report();

}  // namespace burnout::gxm
