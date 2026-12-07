// Own GXM renderer, G2b-G5 (2026-11-23): the OpenGL ES subset the GE renderer
// (ge_gl.cpp) calls, written straight on GXM, in place of vitaGL. The
// eboot_gxm build links this file instead of libvitaGL; ge_gl.cpp is the same
// in both builds (vitaGL.h only declares the functions).
//
// What it does, in GL's terms:
// - textures: RGBA8 (and P8 with a palette) linear textures in video memory,
//   mipmaps made on the CPU from the uploaded pixels; sampling state as GL's;
// - framebuffers: a texture as colour, a DF32M_S8 depth/stencil, a GXM render
//   target per size; drawn upside down as GL's (row 0 = GL's bottom), the
//   display the right way up; a scene begins at the first draw after a bind;
// - buffers: GPU memory; vglBufferData points one at the caller's memory;
//   vglAllocFromScratch: per-frame rings, reused once the GPU passed them;
// - programs: our GLSL translated to Cg (gxm_shaders.cpp) and compiled by
//   SceShaccCg; vertex programs patched per attribute layout, fragment
//   programs per blend state; uniforms kept in the programs' default uniform
//   buffers and copied into each draw's;
// - scissor: the GXM mask (a quad per scissor change and scene), as vitaGL;
//   clear: a quad;
// - memory freed while the GPU may still read it waits for the frame's fence.
#include <vitaGL.h>

#include "gxm_backend.hpp"
#include "gxm_mesh_draw.hpp"
#include "gxm_shaders.hpp"

#include <psp2/kernel/clib.h>
#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace burnout::gl {
void trace(const char *message);
}

namespace gxm = burnout::gxm;

namespace {

constexpr std::size_t align_up(std::size_t v, std::size_t a) { return (v + a - 1u) & ~(a - 1u); }
std::uint32_t po2(std::uint32_t v) {
    std::uint32_t p = 1u;
    while (p < v) p <<= 1u;
    return p;
}

void note(const char *text) { burnout::gl::trace(text); }

// ---------------------------------------------------------------- frames and fences
//
// The display scene of each frame ends with a fragment notification carrying
// the frame number: memory released in frame F is reused once the GPU wrote F.
// Hitch probe (gxm33): GL thread time in the renderer's waits since the
// frame's replay started (us).
struct Waits {
    std::uint64_t ring{}, collect{}, alloc{}, deferred{}, end_scene{}, begin_scene{}, swap{};
    std::uint32_t allocs{}, ring_spins{};
} g_waits;
std::uint64_t now_us() { return sceKernelGetProcessTimeWide(); }

volatile unsigned int *g_fence{};
std::uint32_t g_frame{1u};  // the frame being recorded
std::uint32_t gpu_done() { return g_fence != nullptr ? *g_fence : 0u; }

struct Released {
    std::uint32_t frame;
    void *memory;
};
std::vector<Released> g_released;
std::vector<std::pair<std::uint32_t, SceGxmRenderTarget *>> g_released_targets;

void release_later(void *memory) {
    if (memory != nullptr) g_released.push_back({g_frame, memory});
}
void collect_released_body();
void collect_released() {
    const std::uint64_t t = now_us();
    collect_released_body();
    g_waits.collect += now_us() - t;
}
void collect_released_body() {
    const std::uint32_t done = gpu_done();
    std::size_t kept = 0;
    for (const Released &r : g_released) {
        if (static_cast<std::int32_t>(done - r.frame) >= 0) gxm::release(r.memory);
        else g_released[kept++] = r;
    }
    g_released.resize(kept);
    kept = 0;
    for (const auto &t : g_released_targets) {
        if (static_cast<std::int32_t>(done - t.first) >= 0) sceGxmDestroyRenderTarget(t.second);
        else g_released_targets[kept++] = t;
    }
    g_released_targets.resize(kept);
}

void *gpu_alloc_body(std::size_t bytes, std::size_t align, bool video_first);
void *gpu_alloc(std::size_t bytes, std::size_t align, bool video_first) {
    const std::uint64_t t = now_us();
    void *p = gpu_alloc_body(bytes, align, video_first);
    g_waits.alloc += now_us() - t;
    ++g_waits.allocs;
    return p;
}
void *gpu_alloc_body(std::size_t bytes, std::size_t align, bool video_first) {
    void *p = gxm::allocate(video_first ? gxm::Memory::Cdram : gxm::Memory::Lpddr, bytes, align);
    if (p == nullptr) p = gxm::allocate(video_first ? gxm::Memory::Lpddr : gxm::Memory::Cdram, bytes, align);
    if (p == nullptr) {
        // Freed memory the GPU has passed may make room.
        collect_released();
        p = gxm::allocate(video_first ? gxm::Memory::Cdram : gxm::Memory::Lpddr, bytes, align);
        if (p == nullptr) p = gxm::allocate(video_first ? gxm::Memory::Lpddr : gxm::Memory::Cdram, bytes, align);
    }
    return p;
}

// Scratch: one ring per frame in flight (main memory, GPU mapped).
constexpr int kScratchRings = 3;
constexpr std::size_t kScratchBytes = 6u << 20u;
struct Scratch {
    std::uint8_t *base{};
    std::size_t used{};
    std::uint32_t frame{};  // frame that last used it
} g_scratch[kScratchRings];
int g_scratch_ring{};
std::uint64_t g_scratch_overflow{};

void *scratch(std::size_t bytes, std::size_t align = 16u) {
    Scratch &s = g_scratch[g_scratch_ring];
    const std::size_t at = align_up(s.used, align);
    if (s.base != nullptr && at + bytes <= kScratchBytes) {
        s.used = at + bytes;
        return s.base + at;
    }
    // Full (or none): memory of its own, freed after this frame.
    ++g_scratch_overflow;
    void *p = gpu_alloc(bytes, align, false);
    release_later(p);
    return p;
}

void next_scratch_ring() {
    g_scratch_ring = (g_scratch_ring + 1) % kScratchRings;
    Scratch &s = g_scratch[g_scratch_ring];
    // The GPU must be past the frame that last wrote this ring.
    const std::uint64_t t = now_us();
    while (s.frame != 0u && static_cast<std::int32_t>(gpu_done() - s.frame) < 0) {
        sceKernelDelayThread(100);
        ++g_waits.ring_spins;
    }
    g_waits.ring += now_us() - t;
    s.used = 0u;
    s.frame = g_frame;
}

// ---------------------------------------------------------------- GL state
GLenum g_error{GL_NO_ERROR};
void set_error(GLenum e) {
    if (g_error == GL_NO_ERROR) g_error = e;
}

struct State {
    bool blend{}, depth_test{}, stencil_test{}, cull{}, scissor_test{};
    GLenum blend_src{GL_ONE}, blend_dst{GL_ZERO}, blend_eq{GL_FUNC_ADD};
    GLenum depth_func{GL_LESS};
    bool depth_mask{true};
    bool color_mask[4]{true, true, true, true};
    GLenum front_face{GL_CCW};
    GLenum stencil_func{GL_ALWAYS};
    GLint stencil_ref{};
    GLuint stencil_value_mask{0xFFu}, stencil_write_mask{0xFFu};
    GLenum stencil_fail{GL_KEEP}, stencil_zfail{GL_KEEP}, stencil_zpass{GL_KEEP};
    GLint scissor[4]{0, 0, 960, 544};
    GLint viewport[4]{0, 0, 960, 544};
    float clear_color[4]{};
    float clear_depth{1.0f};
    GLint clear_stencil{};
} g_state;

// What must be sent to GXM again before the next draw.
enum Dirty : std::uint32_t {
    kDirtyViewport = 1u, kDirtyCull = 2u, kDirtyDepth = 4u, kDirtyStencil = 8u, kDirtyMask = 16u, kDirtyProgram = 32u,
    kDirtyAll = 63u
};
std::uint32_t g_dirty{kDirtyAll};

// ---------------------------------------------------------------- textures
struct Texture {
    void *data{};
    void *palette{};
    std::uint32_t w{}, h{}, stride{};  // stride in pixels
    std::uint32_t levels{};            // mip levels in memory (0: no image)
    bool p8{};
    GLint min{GL_NEAREST_MIPMAP_LINEAR}, mag{GL_LINEAR}, wrap_s{GL_REPEAT}, wrap_t{GL_REPEAT};
    SceGxmTexture gxm{};
    bool render_target{};  // colour of a framebuffer (its memory is the surface)
};
std::vector<std::unique_ptr<Texture>> g_textures{1};  // by name, 0: none
std::vector<GLuint> g_free_texture_names;
GLuint g_bound_textures[4]{};
Texture g_null_texture;  // 1x1 opaque black
int g_active_unit{};

// The pixels of the last upload, for glGenerateMipmap (video memory is too slow to read).
struct LastUpload {
    GLuint name{};
    std::vector<std::uint8_t> rgba;
} g_last_upload;

Texture *texture(GLuint name) { return name < g_textures.size() ? g_textures[name].get() : nullptr; }
Texture *bound_texture() { return texture(g_bound_textures[g_active_unit]); }

SceGxmTextureAddrMode addr_mode(GLint wrap) {
    switch (wrap) {
    case GL_CLAMP_TO_EDGE: return SCE_GXM_TEXTURE_ADDR_CLAMP;
    case GL_MIRRORED_REPEAT: return SCE_GXM_TEXTURE_ADDR_MIRROR;
    default: return SCE_GXM_TEXTURE_ADDR_REPEAT;
    }
}

void apply_sampling(Texture &t) {
    if (t.levels == 0u) return;
    const bool mip_filter = t.min == GL_NEAREST_MIPMAP_LINEAR || t.min == GL_LINEAR_MIPMAP_LINEAR;
    const bool use_mips = t.min != GL_NEAREST && t.min != GL_LINEAR && t.levels > 1u;
    const bool min_linear = t.min == GL_LINEAR || t.min == GL_LINEAR_MIPMAP_NEAREST || t.min == GL_LINEAR_MIPMAP_LINEAR;
    sceGxmTextureSetMinFilter(&t.gxm, min_linear ? SCE_GXM_TEXTURE_FILTER_LINEAR : SCE_GXM_TEXTURE_FILTER_POINT);
    sceGxmTextureSetMagFilter(&t.gxm, t.mag == GL_LINEAR ? SCE_GXM_TEXTURE_FILTER_LINEAR : SCE_GXM_TEXTURE_FILTER_POINT);
    sceGxmTextureSetMipFilter(&t.gxm, use_mips && mip_filter ? SCE_GXM_TEXTURE_MIP_FILTER_ENABLED : SCE_GXM_TEXTURE_MIP_FILTER_DISABLED);
    sceGxmTextureSetMipmapCount(&t.gxm, use_mips ? t.levels : 1u);
    sceGxmTextureSetUAddrMode(&t.gxm, addr_mode(t.wrap_s));
    sceGxmTextureSetVAddrMode(&t.gxm, addr_mode(t.wrap_t));
}

// Bytes of a linear RGBA8 chain of `levels` levels (vitaGL's layout: level k
// spans max(po2(w) >> k, 8) x (po2(h) >> k) texels).
std::size_t chain_bytes(std::uint32_t w, std::uint32_t h, std::uint32_t levels, std::uint32_t bpp) {
    std::uint32_t pw = po2(w), ph = po2(h);
    std::size_t bytes = 0;
    for (std::uint32_t k = 0; k < levels; ++k) {
        bytes += static_cast<std::size_t>(std::max(pw, 8u)) * ph * bpp;
        pw = std::max(pw / 2u, 1u);
        ph = std::max(ph / 2u, 1u);
    }
    return bytes;
}
std::uint32_t full_levels(std::uint32_t w, std::uint32_t h) {
    std::uint32_t levels = 1u;
    while (w > 1u && h > 1u) {
        w /= 2u;
        h /= 2u;
        ++levels;
    }
    return levels;
}

// (Re)allocates `t` for w x h with `levels` levels; the old memory waits for the GPU.
bool texture_storage(Texture &t, std::uint32_t w, std::uint32_t h, std::uint32_t levels, bool p8) {
    const std::uint32_t bpp = p8 ? 1u : 4u;
    const std::size_t bytes = levels > 1u ? chain_bytes(w, h, levels, bpp) : static_cast<std::size_t>(align_up(w, 8u)) * h * bpp;
    void *data = gpu_alloc(std::max<std::size_t>(bytes, 64u), 256u, true);
    if (data == nullptr) {
        note("own GXM: texture memory full");
        set_error(GL_OUT_OF_MEMORY);
        return false;
    }
    release_later(t.data);
    t.data = data;
    t.w = w;
    t.h = h;
    t.stride = align_up(w, 8u);
    t.levels = levels;
    t.p8 = p8;
    const SceGxmTextureFormat format = p8 ? SCE_GXM_TEXTURE_FORMAT_P8_ABGR : SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR;
    // GXM counts the levels themselves (0 would read as 16: count - 1 in 4 bits).
    sceGxmTextureInitLinear(&t.gxm, t.data, format, w, h, std::max(levels, 1u));
    if (p8 && t.palette != nullptr) sceGxmTextureSetPalette(&t.gxm, t.palette);
    apply_sampling(t);
    return true;
}

// Rows of `src` (w x h, tightly packed) into level memory with `stride` texels a row.
void write_rows(std::uint8_t *dst, const std::uint8_t *src, std::uint32_t w, std::uint32_t h, std::uint32_t stride, std::uint32_t bpp) {
    if (stride == w) {
        sceClibMemcpy(dst, src, static_cast<std::size_t>(w) * h * bpp);
        return;
    }
    for (std::uint32_t y = 0; y < h; ++y)
        sceClibMemcpy(dst + static_cast<std::size_t>(y) * stride * bpp, src + static_cast<std::size_t>(y) * w * bpp, static_cast<std::size_t>(w) * bpp);
}

// ---------------------------------------------------------------- buffers
struct Buffer {
    std::uint8_t *data{};
    std::size_t size{};
    bool owned{};
};
std::vector<std::unique_ptr<Buffer>> g_buffers{1};
std::vector<GLuint> g_free_buffer_names;
GLuint g_array_buffer{}, g_element_buffer{};
Buffer *buffer(GLuint name) { return name != 0u && name < g_buffers.size() ? g_buffers[name].get() : nullptr; }

// ---------------------------------------------------------------- framebuffers
struct Renderbuffer {
    std::uint32_t w{}, h{};
};
std::vector<std::unique_ptr<Renderbuffer>> g_renderbuffers{1};
GLuint g_bound_renderbuffer{};

struct Framebuffer {
    GLuint color{};    // texture name
    GLuint depth{};    // renderbuffer name (0: none)
    // GXM objects, made for the colour texture's memory and size at the
    // scene's start (remade when the texture changed).
    void *surface_data{};
    std::uint32_t w{}, h{};
    SceGxmColorSurface surface{};
    SceGxmRenderTarget *target{};
    SceGxmDepthStencilSurface depth_surface{};
    void *depth_data{}, *stencil_data{};
    std::uint32_t depth_w{}, depth_h{};
    std::uint32_t valid_w{}, valid_h{};
    std::uint32_t depth_keep{};  // 1: load, 2: store
};
std::vector<std::unique_ptr<Framebuffer>> g_framebuffers{1};
GLuint g_bound_framebuffer{};
Framebuffer *framebuffer(GLuint name) { return name != 0u && name < g_framebuffers.size() ? g_framebuffers[name].get() : nullptr; }

// The display's depth/stencil (DF32M_S8: the mask bit is the scissor).
SceGxmDepthStencilSurface g_display_depth{};
void *g_display_depth_data{}, *g_display_stencil_data{};
std::uint32_t g_fbo_scenes{8u};

bool make_depth(SceGxmDepthStencilSurface &surface, void *&depth, void *&stencil, std::uint32_t w, std::uint32_t h) {
    const std::uint32_t sw = static_cast<std::uint32_t>(align_up(w, SCE_GXM_TILE_SIZEX));
    const std::uint32_t sh = static_cast<std::uint32_t>(align_up(h, SCE_GXM_TILE_SIZEY));
    release_later(depth);
    release_later(stencil);
    depth = gpu_alloc(4u * sw * sh, SCE_GXM_DEPTHSTENCIL_SURFACE_ALIGNMENT, true);
    stencil = gpu_alloc(sw * sh, SCE_GXM_DEPTHSTENCIL_SURFACE_ALIGNMENT, true);
    if (depth == nullptr || stencil == nullptr) {
        note("own GXM: depth buffer memory full");
        return false;
    }
    sceGxmDepthStencilSurfaceInit(&surface, SCE_GXM_DEPTH_STENCIL_FORMAT_DF32M_S8, SCE_GXM_DEPTH_STENCIL_SURFACE_LINEAR, sw, depth, stencil);
    return true;
}

// ---------------------------------------------------------------- shaders and programs
struct Shader {
    GLenum type{};
    std::string source;
    const SceGxmProgram *gxp{};  // malloc'ed copy
    std::size_t gxp_size{};
    SceGxmShaderPatcherId id{};
    bool ok{};
    std::string log;
};
std::vector<std::unique_ptr<Shader>> g_shaders{1};

struct Uniform {
    std::string name;
    const SceGxmProgramParameter *vertex{}, *fragment{};
    bool sampler{};
    unsigned sampler_index{};
};
struct AttribBinding {
    GLuint index;                         // GL attribute index
    const SceGxmProgramParameter *param;  // vertex program input
};
struct Program {
    GLuint vs{}, fs{};
    bool linked{};
    std::string log;
    std::vector<std::pair<std::string, GLuint>> bound_locations;  // glBindAttribLocation
    std::vector<AttribBinding> attribs;
    std::vector<Uniform> uniforms;
    std::vector<std::uint8_t> vertex_defaults, fragment_defaults;
    std::array<int, 16> sampler_units{};  // fragment sampler resource -> GL texture unit
    unsigned samplers{};                  // fragment sampler resources used (bits)
    std::unordered_map<std::uint64_t, SceGxmVertexProgram *> vertex_programs;
    std::unordered_map<std::uint32_t, SceGxmFragmentProgram *> fragment_programs;
    bool discards{};  // the fragment program can discard (alpha or colour test)
};
std::vector<std::unique_ptr<Program>> g_programs{1};
GLuint g_current_program{};
Program *program(GLuint name) { return name != 0u && name < g_programs.size() ? g_programs[name].get() : nullptr; }

// ---------------------------------------------------------------- vertex attributes
struct Attrib {
    bool enabled{};
    GLint size{4};
    GLenum type{GL_FLOAT};
    bool normalized{};
    GLsizei stride{};
    GLuint buffer{};          // 0: client pointer
    std::uintptr_t pointer{};  // offset into the buffer, or the client pointer
    float value[4]{0.0f, 0.0f, 0.0f, 1.0f};
};
std::array<Attrib, 8> g_attribs;

// ---------------------------------------------------------------- scenes
SceGxmContext *g_context{};
bool g_scene_open{};
GLuint g_scene_framebuffer{};  // what the open scene draws into
std::uint32_t g_target_w{960u}, g_target_h{544u};
bool g_flipped{};  // a framebuffer: drawn upside down (GL's rows)
bool g_display_scene_done{};  // this frame drew on the display

// Our own small programs: clear (a quad of one colour and depth) and scissor (mask update).
SceGxmShaderPatcherId g_quad_vertex_id{}, g_quad_fragment_id{};
const SceGxmProgram *g_quad_vertex_gxp{}, *g_quad_fragment_gxp{};
SceGxmVertexProgram *g_quad_vertex{};
std::unordered_map<std::uint32_t, SceGxmFragmentProgram *> g_quad_fragments;  // by colour mask
SceGxmFragmentProgram *g_mask_fragment{};
const SceGxmProgramParameter *g_quad_rect{}, *g_quad_depth{}, *g_quad_color{};
float *g_quad_vertices{};
std::uint16_t *g_quad_indices{};

void replay_deferred();

void end_scene(const SceGxmNotification *fragment = nullptr) {
    if (!g_scene_open) return;
    std::uint64_t t = now_us();
    replay_deferred();
    g_waits.deferred += now_us() - t;
    t = now_us();
    sceGxmEndScene(g_context, nullptr, fragment);
    g_waits.end_scene += now_us() - t;
    g_scene_open = false;
}

bool framebuffer_ready(Framebuffer &fb) {
    Texture *color = texture(fb.color);
    if (color == nullptr || color->levels == 0u) return false;
    color->render_target = true;
    if (fb.surface_data != color->data || fb.w != color->w || fb.h != color->h) {
        if (fb.target != nullptr && (fb.w != color->w || fb.h != color->h)) {
            g_released_targets.push_back({g_frame, fb.target});
            fb.target = nullptr;
        }
        fb.surface_data = color->data;
        fb.w = color->w;
        fb.h = color->h;
        sceGxmColorSurfaceInit(&fb.surface, SCE_GXM_COLOR_FORMAT_A8B8G8R8, SCE_GXM_COLOR_SURFACE_LINEAR, SCE_GXM_COLOR_SURFACE_SCALE_NONE,
                               SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT, fb.w, fb.h, color->stride, color->data);
    }
    if (fb.target == nullptr) {
        SceGxmRenderTargetParams params{};
        params.width = fb.w;
        params.height = fb.h;
        params.scenesPerFrame = g_fbo_scenes;
        params.multisampleMode = SCE_GXM_MULTISAMPLE_NONE;
        params.driverMemBlock = -1;
        if (sceGxmCreateRenderTarget(&params, &fb.target) < 0) {
            note("own GXM: render target not made");
            fb.target = nullptr;
            return false;
        }
    }
    if (fb.depth != 0u && (fb.depth_w != fb.w || fb.depth_h != fb.h || fb.depth_data == nullptr)) {
        if (!make_depth(fb.depth_surface, fb.depth_data, fb.stencil_data, fb.w, fb.h)) return false;
        fb.depth_w = fb.w;
        fb.depth_h = fb.h;
    }
    return true;
}

// A scene on the bound framebuffer, if none is open on it.
bool ensure_scene() {
    if (g_scene_open && g_scene_framebuffer == g_bound_framebuffer) return true;
    end_scene();
    if (g_bound_framebuffer == 0u) {
        { const std::uint64_t t = now_us();
        sceGxmBeginScene(g_context, 0u, gxm::display_target(), nullptr, nullptr, gxm::display_sync(), &gxm::display_surface(), &g_display_depth);
        g_waits.begin_scene += now_us() - t; }
        g_target_w = gxm::kDisplayWidth;
        g_target_h = gxm::kDisplayHeight;
        g_flipped = false;
        g_display_scene_done = true;
    } else {
        Framebuffer *fb = framebuffer(g_bound_framebuffer);
        if (fb == nullptr || !framebuffer_ready(*fb)) return false;
        SceGxmDepthStencilSurface *depth = fb->depth != 0u ? &fb->depth_surface : nullptr;
        if (depth != nullptr) {
            sceGxmDepthStencilSurfaceSetForceLoadMode(depth, (fb->depth_keep & 1u) != 0u ? SCE_GXM_DEPTH_STENCIL_FORCE_LOAD_ENABLED
                                                                                          : SCE_GXM_DEPTH_STENCIL_FORCE_LOAD_DISABLED);
            sceGxmDepthStencilSurfaceSetForceStoreMode(depth, (fb->depth_keep & 2u) != 0u ? SCE_GXM_DEPTH_STENCIL_FORCE_STORE_ENABLED
                                                                                           : SCE_GXM_DEPTH_STENCIL_FORCE_STORE_DISABLED);
        }
        SceGxmValidRegion region{};
        const SceGxmValidRegion *valid = nullptr;
        if (fb->valid_w > 0u && fb->valid_h > 0u) {
            region.xMax = std::min(fb->valid_w, fb->w) - 1u;
            region.yMax = std::min(fb->valid_h, fb->h) - 1u;
            valid = &region;
        }
        { const std::uint64_t t = now_us();
        sceGxmBeginScene(g_context, 0u, fb->target, valid, nullptr, nullptr, &fb->surface, depth);
        g_waits.begin_scene += now_us() - t; }
        g_target_w = fb->w;
        g_target_h = fb->h;
        g_flipped = true;
    }
    g_scene_open = true;
    g_scene_framebuffer = g_bound_framebuffer;
    g_dirty = kDirtyAll;
    return true;
}

// ---------------------------------------------------------------- GXM state from GL's
SceGxmDepthFunc depth_func(GLenum f) {
    switch (f) {
    case GL_NEVER: return SCE_GXM_DEPTH_FUNC_NEVER;
    case GL_LESS: return SCE_GXM_DEPTH_FUNC_LESS;
    case GL_EQUAL: return SCE_GXM_DEPTH_FUNC_EQUAL;
    case GL_LEQUAL: return SCE_GXM_DEPTH_FUNC_LESS_EQUAL;
    case GL_GREATER: return SCE_GXM_DEPTH_FUNC_GREATER;
    case GL_NOTEQUAL: return SCE_GXM_DEPTH_FUNC_NOT_EQUAL;
    case GL_GEQUAL: return SCE_GXM_DEPTH_FUNC_GREATER_EQUAL;
    default: return SCE_GXM_DEPTH_FUNC_ALWAYS;
    }
}
SceGxmStencilFunc stencil_func(GLenum f) {
    switch (f) {
    case GL_NEVER: return SCE_GXM_STENCIL_FUNC_NEVER;
    case GL_LESS: return SCE_GXM_STENCIL_FUNC_LESS;
    case GL_EQUAL: return SCE_GXM_STENCIL_FUNC_EQUAL;
    case GL_LEQUAL: return SCE_GXM_STENCIL_FUNC_LESS_EQUAL;
    case GL_GREATER: return SCE_GXM_STENCIL_FUNC_GREATER;
    case GL_NOTEQUAL: return SCE_GXM_STENCIL_FUNC_NOT_EQUAL;
    case GL_GEQUAL: return SCE_GXM_STENCIL_FUNC_GREATER_EQUAL;
    default: return SCE_GXM_STENCIL_FUNC_ALWAYS;
    }
}
SceGxmStencilOp stencil_op(GLenum op) {
    switch (op) {
    case GL_ZERO: return SCE_GXM_STENCIL_OP_ZERO;
    case GL_REPLACE: return SCE_GXM_STENCIL_OP_REPLACE;
    case GL_INCR: return SCE_GXM_STENCIL_OP_INCR;
    case GL_DECR: return SCE_GXM_STENCIL_OP_DECR;
    case GL_INVERT: return SCE_GXM_STENCIL_OP_INVERT;
    case GL_INCR_WRAP: return SCE_GXM_STENCIL_OP_INCR_WRAP;
    case GL_DECR_WRAP: return SCE_GXM_STENCIL_OP_DECR_WRAP;
    default: return SCE_GXM_STENCIL_OP_KEEP;
    }
}
SceGxmBlendFactor blend_factor(GLenum f) {
    switch (f) {
    case GL_ZERO: return SCE_GXM_BLEND_FACTOR_ZERO;
    case GL_ONE: return SCE_GXM_BLEND_FACTOR_ONE;
    case GL_SRC_COLOR: return SCE_GXM_BLEND_FACTOR_SRC_COLOR;
    case GL_ONE_MINUS_SRC_COLOR: return SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case GL_SRC_ALPHA: return SCE_GXM_BLEND_FACTOR_SRC_ALPHA;
    case GL_ONE_MINUS_SRC_ALPHA: return SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case GL_DST_COLOR: return SCE_GXM_BLEND_FACTOR_DST_COLOR;
    case GL_ONE_MINUS_DST_COLOR: return SCE_GXM_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case GL_DST_ALPHA: return SCE_GXM_BLEND_FACTOR_DST_ALPHA;
    case GL_ONE_MINUS_DST_ALPHA: return SCE_GXM_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case GL_SRC_ALPHA_SATURATE: return SCE_GXM_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    default: return SCE_GXM_BLEND_FACTOR_ONE;
    }
}
SceGxmBlendFunc blend_func(GLenum eq) {
    switch (eq) {
    case GL_FUNC_SUBTRACT: return SCE_GXM_BLEND_FUNC_SUBTRACT;
    case GL_FUNC_REVERSE_SUBTRACT: return SCE_GXM_BLEND_FUNC_REVERSE_SUBTRACT;
    case GL_MIN: return SCE_GXM_BLEND_FUNC_MIN;
    case GL_MAX: return SCE_GXM_BLEND_FUNC_MAX;
    default: return SCE_GXM_BLEND_FUNC_ADD;
    }
}
std::uint32_t color_mask_bits(const bool m[4]) {
    return (m[0] ? SCE_GXM_COLOR_MASK_R : 0u) | (m[1] ? SCE_GXM_COLOR_MASK_G : 0u) | (m[2] ? SCE_GXM_COLOR_MASK_B : 0u) |
           (m[3] ? SCE_GXM_COLOR_MASK_A : 0u);
}

// A viewport mapping clip space onto the target's pixels x0..x1, rows y0..y1
// of GL's window space (bottom-up), as GL would.
void set_viewport(float x, float y, float w, float h) {
    if (g_flipped) {
        sceGxmSetViewport(g_context, x + w * 0.5f, w * 0.5f, y + h * 0.5f, h * 0.5f, 0.5f, 0.5f);
    } else {
        sceGxmSetViewport(g_context, x + w * 0.5f, w * 0.5f, static_cast<float>(g_target_h) - y - h * 0.5f, -h * 0.5f, 0.5f, 0.5f);
    }
}
void full_viewport() { set_viewport(0.0f, 0.0f, static_cast<float>(g_target_w), static_cast<float>(g_target_h)); }

SceGxmCullMode cull_mode() {
    if (!g_state.cull) return SCE_GXM_CULL_NONE;
    // GL culls its back faces (glCullFace is never changed). On the display
    // GL's windings are GXM's; a framebuffer is drawn mirrored.
    const bool front_ccw = g_state.front_face == GL_CCW;
    const bool cull_cw_on_screen = front_ccw != g_flipped;
    return cull_cw_on_screen ? SCE_GXM_CULL_CW : SCE_GXM_CULL_CCW;
}
void set_cull() { sceGxmSetCullMode(g_context, cull_mode()); }

void set_depth() {
    const SceGxmDepthFunc f = g_state.depth_test ? depth_func(g_state.depth_func) : SCE_GXM_DEPTH_FUNC_ALWAYS;
    const SceGxmDepthWriteMode w = g_state.depth_test && g_state.depth_mask ? SCE_GXM_DEPTH_WRITE_ENABLED : SCE_GXM_DEPTH_WRITE_DISABLED;
    sceGxmSetFrontDepthFunc(g_context, f);
    sceGxmSetBackDepthFunc(g_context, f);
    sceGxmSetFrontDepthWriteEnable(g_context, w);
    sceGxmSetBackDepthWriteEnable(g_context, w);
}

void set_stencil() {
    if (g_state.stencil_test) {
        const SceGxmStencilFunc f = stencil_func(g_state.stencil_func);
        const auto sf = stencil_op(g_state.stencil_fail), zf = stencil_op(g_state.stencil_zfail), zp = stencil_op(g_state.stencil_zpass);
        const std::uint8_t compare = static_cast<std::uint8_t>(g_state.stencil_value_mask), write = static_cast<std::uint8_t>(g_state.stencil_write_mask);
        sceGxmSetFrontStencilFunc(g_context, f, sf, zf, zp, compare, write);
        sceGxmSetBackStencilFunc(g_context, f, sf, zf, zp, compare, write);
        sceGxmSetFrontStencilRef(g_context, static_cast<unsigned>(g_state.stencil_ref) & 0xFFu);
        sceGxmSetBackStencilRef(g_context, static_cast<unsigned>(g_state.stencil_ref) & 0xFFu);
    } else {
        sceGxmSetFrontStencilFunc(g_context, SCE_GXM_STENCIL_FUNC_ALWAYS, SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP,
                                  SCE_GXM_STENCIL_OP_KEEP, 0xFFu, 0xFFu);
        sceGxmSetBackStencilFunc(g_context, SCE_GXM_STENCIL_FUNC_ALWAYS, SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP,
                                 SCE_GXM_STENCIL_OP_KEEP, 0xFFu, 0xFFu);
    }
}

// A quad of our own (clear, mask): rows y0..y1 and columns x0..x1 of the
// target in GL's window space, at depth `z` (window space 0..1).
void quad(SceGxmFragmentProgram *fragment, float x0, float y0, float x1, float y1, float z, const float *color) {
    sceGxmSetVertexProgram(g_context, g_quad_vertex);
    sceGxmSetFragmentProgram(g_context, fragment);
    full_viewport();
    const float w = static_cast<float>(g_target_w), h = static_cast<float>(g_target_h);
    const float rect[4]{x0 / w * 2.0f - 1.0f, y0 / h * 2.0f - 1.0f, x1 / w * 2.0f - 1.0f, y1 / h * 2.0f - 1.0f};
    const float depth = z * 2.0f - 1.0f;
    void *vertex_uniforms = nullptr;
    sceGxmReserveVertexDefaultUniformBuffer(g_context, &vertex_uniforms);
    sceGxmSetUniformDataF(vertex_uniforms, g_quad_rect, 0, 4, rect);
    sceGxmSetUniformDataF(vertex_uniforms, g_quad_depth, 0, 1, &depth);
    if (color != nullptr && g_quad_color != nullptr) {
        void *fragment_uniforms = nullptr;
        sceGxmReserveFragmentDefaultUniformBuffer(g_context, &fragment_uniforms);
        sceGxmSetUniformDataF(fragment_uniforms, g_quad_color, 0, 4, color);
    }
    sceGxmSetVertexStream(g_context, 0, g_quad_vertices);
    sceGxmDraw(g_context, SCE_GXM_PRIMITIVE_TRIANGLE_FAN, SCE_GXM_INDEX_FORMAT_U16, g_quad_indices, 4);
}

SceGxmFragmentProgram *quad_fragment(std::uint32_t mask) {
    auto it = g_quad_fragments.find(mask);
    if (it != g_quad_fragments.end()) return it->second;
    SceGxmBlendInfo blend{};
    blend.colorMask = static_cast<SceGxmColorMask>(mask);
    blend.colorFunc = SCE_GXM_BLEND_FUNC_NONE;
    blend.alphaFunc = SCE_GXM_BLEND_FUNC_NONE;
    blend.colorSrc = SCE_GXM_BLEND_FACTOR_ONE;
    blend.colorDst = SCE_GXM_BLEND_FACTOR_ZERO;
    blend.alphaSrc = SCE_GXM_BLEND_FACTOR_ONE;
    blend.alphaDst = SCE_GXM_BLEND_FACTOR_ZERO;
    SceGxmFragmentProgram *fragment = nullptr;
    sceGxmShaderPatcherCreateFragmentProgram(gxm::patcher(), g_quad_fragment_id, SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4, SCE_GXM_MULTISAMPLE_NONE,
                                             mask == SCE_GXM_COLOR_MASK_ALL ? nullptr : &blend, g_quad_vertex_gxp, &fragment);
    g_quad_fragments[mask] = fragment;
    return fragment;
}

// The scissor as the GXM mask: cleared everywhere, set inside the box.
std::uint64_t g_mask_updates{};  // scissor masks drawn (two quads over the target each)
void set_mask() {
    ++g_mask_updates;
    sceGxmSetCullMode(g_context, SCE_GXM_CULL_NONE);
    sceGxmSetFrontDepthFunc(g_context, SCE_GXM_DEPTH_FUNC_ALWAYS);
    sceGxmSetBackDepthFunc(g_context, SCE_GXM_DEPTH_FUNC_ALWAYS);
    sceGxmSetFrontDepthWriteEnable(g_context, SCE_GXM_DEPTH_WRITE_DISABLED);
    sceGxmSetBackDepthWriteEnable(g_context, SCE_GXM_DEPTH_WRITE_DISABLED);
    const float w = static_cast<float>(g_target_w), h = static_cast<float>(g_target_h);
    const auto stencil_always = [](SceGxmStencilFunc f) {
        sceGxmSetFrontStencilFunc(g_context, f, SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP, 0u, 0u);
        sceGxmSetBackStencilFunc(g_context, f, SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP, 0u, 0u);
    };
    if (g_state.scissor_test) {
        stencil_always(SCE_GXM_STENCIL_FUNC_NEVER);
        quad(g_mask_fragment, 0.0f, 0.0f, w, h, 1.0f, nullptr);
        const float x0 = static_cast<float>(std::max(g_state.scissor[0], 0));
        const float y0 = static_cast<float>(std::max(g_state.scissor[1], 0));
        const float x1 = std::min(static_cast<float>(g_state.scissor[0] + g_state.scissor[2]), w);
        const float y1 = std::min(static_cast<float>(g_state.scissor[1] + g_state.scissor[3]), h);
        stencil_always(SCE_GXM_STENCIL_FUNC_ALWAYS);
        if (x1 > x0 && y1 > y0) quad(g_mask_fragment, x0, y0, x1, y1, 1.0f, nullptr);
        // Tiles outside the box are not processed at all.
        const int rx0 = static_cast<int>(x0), rx1 = std::max(static_cast<int>(x1) - 1, rx0);
        int ry0 = static_cast<int>(y0), ry1 = std::max(static_cast<int>(y1) - 1, ry0);
        if (!g_flipped) {
            const int top = static_cast<int>(g_target_h) - 1 - ry1, bottom = static_cast<int>(g_target_h) - 1 - ry0;
            ry0 = top;
            ry1 = bottom;
        }
        sceGxmSetRegionClip(g_context, SCE_GXM_REGION_CLIP_OUTSIDE, static_cast<unsigned>(rx0), static_cast<unsigned>(std::max(ry0, 0)),
                            static_cast<unsigned>(rx1), static_cast<unsigned>(std::max(ry1, 0)));
    } else {
        stencil_always(SCE_GXM_STENCIL_FUNC_ALWAYS);
        quad(g_mask_fragment, 0.0f, 0.0f, w, h, 1.0f, nullptr);
        sceGxmSetRegionClip(g_context, SCE_GXM_REGION_CLIP_OUTSIDE, 0u, 0u, g_target_w - 1u, g_target_h - 1u);
    }
    g_dirty |= kDirtyViewport | kDirtyCull | kDirtyDepth | kDirtyStencil | kDirtyProgram;
}

void flush_state() {
    if ((g_dirty & kDirtyMask) != 0u) set_mask();
    if ((g_dirty & kDirtyViewport) != 0u)
        set_viewport(static_cast<float>(g_state.viewport[0]), static_cast<float>(g_state.viewport[1]), static_cast<float>(g_state.viewport[2]),
                     static_cast<float>(g_state.viewport[3]));
    if ((g_dirty & kDirtyCull) != 0u) set_cull();
    if ((g_dirty & kDirtyDepth) != 0u) set_depth();
    if ((g_dirty & kDirtyStencil) != 0u) set_stencil();
    g_dirty &= ~(kDirtyMask | kDirtyViewport | kDirtyCull | kDirtyDepth | kDirtyStencil);
}

// ---------------------------------------------------------------- programs at a draw
SceGxmAttributeFormat attribute_format(GLenum type, bool normalized, bool &known) {
    known = true;
    switch (type) {
    case GL_FLOAT: return SCE_GXM_ATTRIBUTE_FORMAT_F32;
    case GL_SHORT: return normalized ? SCE_GXM_ATTRIBUTE_FORMAT_S16N : SCE_GXM_ATTRIBUTE_FORMAT_S16;
    case GL_UNSIGNED_SHORT: return normalized ? SCE_GXM_ATTRIBUTE_FORMAT_U16N : SCE_GXM_ATTRIBUTE_FORMAT_U16;
    case GL_BYTE: return normalized ? SCE_GXM_ATTRIBUTE_FORMAT_S8N : SCE_GXM_ATTRIBUTE_FORMAT_S8;
    case GL_UNSIGNED_BYTE: return normalized ? SCE_GXM_ATTRIBUTE_FORMAT_U8N : SCE_GXM_ATTRIBUTE_FORMAT_U8;
    default: known = false; return SCE_GXM_ATTRIBUTE_FORMAT_F32;
    }
}
std::uint32_t type_bytes(GLenum type) {
    switch (type) {
    case GL_FLOAT: return 4u;
    case GL_SHORT: case GL_UNSIGNED_SHORT: return 2u;
    default: return 1u;
    }
}

SceGxmFragmentProgram *fragment_program(Program &p) {
    const std::uint32_t mask = color_mask_bits(g_state.color_mask);
    const bool blend = g_state.blend;
    std::uint32_t key = mask;
    if (blend)
        key |= 1u << 4u | (static_cast<std::uint32_t>(blend_factor(g_state.blend_src)) & 0xFu) << 5u |
               (static_cast<std::uint32_t>(blend_factor(g_state.blend_dst)) & 0xFu) << 9u |
               (static_cast<std::uint32_t>(blend_func(g_state.blend_eq)) & 0x7u) << 13u;
    auto it = p.fragment_programs.find(key);
    if (it != p.fragment_programs.end()) return it->second;
    SceGxmBlendInfo info{};
    info.colorMask = static_cast<SceGxmColorMask>(mask);
    if (blend) {
        info.colorFunc = info.alphaFunc = blend_func(g_state.blend_eq);
        info.colorSrc = info.alphaSrc = blend_factor(g_state.blend_src);
        info.colorDst = info.alphaDst = blend_factor(g_state.blend_dst);
    } else {
        info.colorFunc = info.alphaFunc = SCE_GXM_BLEND_FUNC_NONE;
        info.colorSrc = info.alphaSrc = SCE_GXM_BLEND_FACTOR_ONE;
        info.colorDst = info.alphaDst = SCE_GXM_BLEND_FACTOR_ZERO;
    }
    Shader *vs = g_shaders[p.vs].get();
    Shader *fs = g_shaders[p.fs].get();
    SceGxmFragmentProgram *out = nullptr;
    const bool plain = !blend && mask == SCE_GXM_COLOR_MASK_ALL;
    if (sceGxmShaderPatcherCreateFragmentProgram(gxm::patcher(), fs->id, SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4, SCE_GXM_MULTISAMPLE_NONE,
                                                 plain ? nullptr : &info, vs->gxp, &out) < 0)
        out = nullptr;
    p.fragment_programs[key] = out;
    return out;
}

// The draw's vertex streams and vertex program; vertex_count: what client
// arrays need copied (indices up to it).
struct VertexBinding {
    SceGxmVertexProgram *program{};
    const void *bases[8]{};
    unsigned streams{};
};
bool bind_vertices(Program &p, std::uint32_t vertex_count, VertexBinding &out) {
    SceGxmVertexAttribute attributes[8];
    SceGxmVertexStream streams[8];
    const void **bases = out.bases;
    unsigned n = 0;
    std::uint64_t key = 0xCBF29CE484222325ull;
    for (const AttribBinding &b : p.attribs) {
        const Attrib &a = g_attribs[b.index];
        SceGxmVertexAttribute &attr = attributes[n];
        SceGxmVertexStream &stream = streams[n];
        attr.streamIndex = static_cast<std::uint16_t>(n);
        attr.offset = 0u;
        attr.regIndex = static_cast<std::uint16_t>(sceGxmProgramParameterGetResourceIndex(b.param));
        stream.indexSource = SCE_GXM_INDEX_SOURCE_INDEX_16BIT;
        if (a.enabled) {
            bool known = false;
            attr.format = attribute_format(a.type, a.normalized, known);
            if (!known) return false;
            attr.componentCount = static_cast<std::uint8_t>(a.size);
            const std::uint32_t stride = a.stride != 0 ? static_cast<std::uint32_t>(a.stride) : type_bytes(a.type) * static_cast<std::uint32_t>(a.size);
            stream.stride = static_cast<std::uint16_t>(stride);
            if (a.buffer != 0u) {
                Buffer *buf = buffer(a.buffer);
                if (buf == nullptr || buf->data == nullptr) return false;
                bases[n] = buf->data + a.pointer;
            } else {
                // A client array: the vertices the draw reaches, copied.
                const std::size_t bytes = static_cast<std::size_t>(stride) * (vertex_count > 0u ? vertex_count - 1u : 0u) +
                                          type_bytes(a.type) * static_cast<std::size_t>(a.size);
                void *copy = scratch(bytes, 4u);
                if (copy == nullptr) return false;
                sceClibMemcpy(copy, reinterpret_cast<const void *>(a.pointer), bytes);
                bases[n] = copy;
            }
        } else {
            attr.format = SCE_GXM_ATTRIBUTE_FORMAT_F32;
            attr.componentCount = 4u;
            stream.stride = 0u;
            float *value = static_cast<float *>(scratch(16u, 4u));
            if (value == nullptr) return false;
            std::memcpy(value, a.value, 16u);
            bases[n] = value;
        }
        key = (key ^ (static_cast<std::uint64_t>(attr.format) | static_cast<std::uint64_t>(attr.componentCount) << 8u |
                      static_cast<std::uint64_t>(stream.stride) << 16u | static_cast<std::uint64_t>(attr.regIndex) << 32u)) *
              0x100000001B3ull;
        ++n;
    }
    auto it = p.vertex_programs.find(key);
    SceGxmVertexProgram *vertex = nullptr;
    if (it != p.vertex_programs.end()) {
        vertex = it->second;
    } else {
        if (sceGxmShaderPatcherCreateVertexProgram(gxm::patcher(), g_shaders[p.vs]->id, attributes, n, streams, n, &vertex) < 0) vertex = nullptr;
        p.vertex_programs[key] = vertex;
    }
    if (vertex == nullptr) return false;
    out.program = vertex;
    out.streams = n;
    return true;
}

// gxm52: a native mesh drawn straight from its GPU buffers (no GL vertex
// arrays): the attributes as ge_gl's AttribSetup (size 0: a constant), the
// vertex program kept by the mesh for its program and layout.
struct MeshAttribView {
    std::int32_t size;
    GLenum type;
    std::uint32_t normalized, offset;
    float constant[4];
};
struct DirectMesh {
    gxm::MeshDraw *cache;
    Buffer *vertices;
    const MeshAttribView *attribs;
    unsigned count, stride;
};
std::uint64_t g_mesh_direct_draws{}, g_mesh_direct_misses{};
bool bind_direct(Program &p, const DirectMesh &m, VertexBinding &out) {
    std::uint32_t signature = m.stride * 0x9E3779B1u ^ m.count;
    for (unsigned i = 0; i < m.count; ++i) {
        const MeshAttribView &a = m.attribs[i];
        signature = (signature ^ (static_cast<std::uint32_t>(a.size) | (a.type & 0xFFFu) << 4u | a.normalized << 16u | a.offset << 17u)) * 0x01000193u;
    }
    gxm::MeshDraw &cache = *m.cache;
    int entry = -1;
    for (int e = 0; e < 2; ++e)
        if (cache.program[e] == &p && cache.signature[e] == signature && cache.vertex_program[e] != nullptr) entry = e;
    const bool known = entry >= 0;
    SceGxmVertexAttribute attributes[8];
    SceGxmVertexStream streams[8];
    std::uint64_t key = 0xCBF29CE484222325ull;
    unsigned n = 0;
    for (const AttribBinding &b : p.attribs) {
        if (b.index >= m.count || n >= 8u) return false;  // (an attribute the mesh does not give: the GL path)
        const MeshAttribView &a = m.attribs[b.index];
        if (a.size != 0) {
            out.bases[n] = m.vertices->data + a.offset;
        } else {
            float *value = static_cast<float *>(scratch(16u, 4u));
            if (value == nullptr) return false;
            std::memcpy(value, a.constant, 16u);
            out.bases[n] = value;
        }
        if (!known) {
            SceGxmVertexAttribute &attr = attributes[n];
            SceGxmVertexStream &stream = streams[n];
            attr.streamIndex = static_cast<std::uint16_t>(n);
            attr.offset = 0u;
            attr.regIndex = static_cast<std::uint16_t>(sceGxmProgramParameterGetResourceIndex(b.param));
            stream.indexSource = SCE_GXM_INDEX_SOURCE_INDEX_16BIT;
            if (a.size != 0) {
                bool ok = false;
                attr.format = attribute_format(a.type, a.normalized != 0u, ok);
                if (!ok) return false;
                attr.componentCount = static_cast<std::uint8_t>(a.size);
                stream.stride = static_cast<std::uint16_t>(m.stride);
            } else {
                attr.format = SCE_GXM_ATTRIBUTE_FORMAT_F32;
                attr.componentCount = 4u;
                stream.stride = 0u;
            }
            key = (key ^ (static_cast<std::uint64_t>(attr.format) | static_cast<std::uint64_t>(attr.componentCount) << 8u |
                          static_cast<std::uint64_t>(stream.stride) << 16u | static_cast<std::uint64_t>(attr.regIndex) << 32u)) *
                  0x100000001B3ull;
        }
        ++n;
    }
    out.streams = n;
    if (known) {
        out.program = static_cast<SceGxmVertexProgram *>(cache.vertex_program[entry]);
        return true;
    }
    ++g_mesh_direct_misses;
    // The same key as bind_vertices: the program's patched vertex programs are shared.
    auto it = p.vertex_programs.find(key);
    SceGxmVertexProgram *vertex = nullptr;
    if (it != p.vertex_programs.end()) {
        vertex = it->second;
    } else {
        if (sceGxmShaderPatcherCreateVertexProgram(gxm::patcher(), g_shaders[p.vs]->id, attributes, n, streams, n, &vertex) < 0) vertex = nullptr;
        p.vertex_programs[key] = vertex;
    }
    if (vertex == nullptr) return false;
    const std::uint32_t e = cache.next & 1u;
    cache.next = e ^ 1u;
    cache.program[e] = &p;
    cache.signature[e] = signature;
    cache.vertex_program[e] = vertex;
    out.program = vertex;
    return true;
}

std::uint64_t g_draws{}, g_draw_failures{};
// gxm51 (measurement): set by ge_gl around a timed draw: microseconds of its
// parts (state, programs, streams, uniforms, textures + draw), else null.
std::uint64_t *g_draw_parts{};

// Punch-through draws after the opaque ones (2026-11-26, own GXM, test
// switch ux0:data/burnout/reorder_gxm.txt): the Vita's PowerVR GPU removes
// hidden surfaces before shading, but a draw that can discard (alpha or
// colour test) makes it shade what came before in the tile. A discarding
// draw that is opaque, depth-tested (LESS / LEQUAL) and depth-writing, with
// no stencil test, is held back; opaque depth-writing draws without discard
// go ahead of it; anything else (blending, no depth write, stencil, a mask or
// scene change, a clear) first sends what is held, in its order. Only the
// winner of exactly equal depths can change.
bool g_reorder{};
bool g_reorder_reverse{};  // test (reorder_gxm.txt holding 2): held draws sent last first
bool g_reorder_drop{};     // measure only (reorder_gxm.txt holding 3): held draws not drawn at all
struct DeferredDraw {
    SceGxmVertexProgram *vertex{};
    SceGxmFragmentProgram *fragment{};
    const void *bases[8]{};
    unsigned streams{};
    std::uint32_t vertex_uniforms{}, vertex_uniform_bytes{}, fragment_uniforms{}, fragment_uniform_bytes{};
    std::uint32_t samplers{};
    SceGxmTexture textures[16]{};
    SceGxmPrimitiveType primitive{};
    const std::uint16_t *indices{};
    std::uint32_t count{};
    SceGxmCullMode cull{};
    SceGxmDepthFunc depth{};
    GLint viewport[4]{};
};
std::vector<DeferredDraw> g_deferred;
std::vector<std::uint8_t> g_deferred_bytes;
std::uint64_t g_deferred_total{}, g_deferred_runs{}, g_passed_ahead{};

// (The PSP's depth goes either way: GREATER / GEQUAL order draws as well.)
bool ordered_depth(GLenum f) { return f == GL_LESS || f == GL_LEQUAL || f == GL_GREATER || f == GL_GEQUAL; }
// The stencil (on the PSP: the frame buffer's alpha, which most 3D draws
// write) may stay on when its test always passes and every draw of the run
// writes the same way: then each pixel ends with the same stencil whatever
// the order (the nearest fragment passes the depth test in either order).
std::uint64_t stencil_signature() {
    if (!g_state.stencil_test) return 0u;
    return 1u | static_cast<std::uint64_t>(g_state.stencil_fail & 0xFFFFu) << 8u | static_cast<std::uint64_t>(g_state.stencil_zfail & 0xFFFFu) << 24u |
           static_cast<std::uint64_t>(g_state.stencil_zpass & 0xFFFFu) << 40u |
           static_cast<std::uint64_t>((static_cast<std::uint32_t>(g_state.stencil_ref) & g_state.stencil_write_mask) & 0xFFu) << 56u;
}
bool opaque_depth_writing() {
    return !g_state.blend && g_state.depth_test && g_state.depth_mask && ordered_depth(g_state.depth_func) &&
           (!g_state.stencil_test || g_state.stencil_func == GL_ALWAYS);
}
std::uint64_t g_run_stencil{};
std::uint32_t g_run_stencil_write{};
// Why discarding draws were not held (log): blend, no depth test, no depth write, depth function, stencil test.
std::uint64_t g_discard_draws{}, g_not_held[5]{}, g_stencil_breaks{};

void replay_deferred() {
    if (g_deferred.empty()) return;
    ++g_deferred_runs;
    sceGxmSetFrontDepthWriteEnable(g_context, SCE_GXM_DEPTH_WRITE_ENABLED);
    sceGxmSetBackDepthWriteEnable(g_context, SCE_GXM_DEPTH_WRITE_ENABLED);
    for (std::size_t k = 0; k < (g_reorder_drop ? 0u : g_deferred.size()); ++k) {
        const DeferredDraw &d = g_deferred[g_reorder_reverse ? g_deferred.size() - 1u - k : k];
        sceGxmSetCullMode(g_context, d.cull);
        set_viewport(static_cast<float>(d.viewport[0]), static_cast<float>(d.viewport[1]), static_cast<float>(d.viewport[2]),
                     static_cast<float>(d.viewport[3]));
        sceGxmSetFrontDepthFunc(g_context, d.depth);
        sceGxmSetBackDepthFunc(g_context, d.depth);
        sceGxmSetVertexProgram(g_context, d.vertex);
        for (unsigned i = 0; i < d.streams; ++i) sceGxmSetVertexStream(g_context, i, d.bases[i]);
        sceGxmSetFragmentProgram(g_context, d.fragment);
        if (d.vertex_uniform_bytes != 0u) {
            void *uniforms = nullptr;
            sceGxmReserveVertexDefaultUniformBuffer(g_context, &uniforms);
            sceClibMemcpy(uniforms, g_deferred_bytes.data() + d.vertex_uniforms, d.vertex_uniform_bytes);
        }
        if (d.fragment_uniform_bytes != 0u) {
            void *uniforms = nullptr;
            sceGxmReserveFragmentDefaultUniformBuffer(g_context, &uniforms);
            sceClibMemcpy(uniforms, g_deferred_bytes.data() + d.fragment_uniforms, d.fragment_uniform_bytes);
        }
        for (unsigned r = 0; r < 16u; ++r)
            if ((d.samplers >> r & 1u) != 0u) sceGxmSetFragmentTexture(g_context, r, &d.textures[r]);
        sceGxmDraw(g_context, d.primitive, SCE_GXM_INDEX_FORMAT_U16, d.indices, d.count);
    }
    g_deferred.clear();
    g_deferred_bytes.clear();
    g_dirty |= kDirtyViewport | kDirtyCull | kDirtyDepth | kDirtyProgram;
}

std::uint32_t keep_bytes(const std::vector<std::uint8_t> &bytes) {
    const auto at = static_cast<std::uint32_t>(g_deferred_bytes.size());
    g_deferred_bytes.insert(g_deferred_bytes.end(), bytes.begin(), bytes.end());
    return at;
}

void draw(SceGxmPrimitiveType primitive, const std::uint16_t *indices, std::uint32_t count, std::uint32_t vertex_count,
          const DirectMesh *direct = nullptr) {
    Program *p = program(g_current_program);
    if (p == nullptr || !p->linked || count == 0u) return;
    std::uint64_t *const parts = g_draw_parts;
    std::uint64_t mark = parts != nullptr ? now_us() : 0u;
    const auto part = [&](int k) {
        if (parts == nullptr) return;
        const std::uint64_t t = now_us();
        parts[k] += t - mark;
        mark = t;
    };
    if (!ensure_scene()) return;
    const bool opaque = g_reorder && opaque_depth_writing();
    const bool hold = opaque && p->discards;
    if (g_reorder && p->discards) {
        ++g_discard_draws;
        if (g_state.blend) ++g_not_held[0];
        else if (!g_state.depth_test) ++g_not_held[1];
        else if (!g_state.depth_mask) ++g_not_held[2];
        else if (!ordered_depth(g_state.depth_func)) ++g_not_held[3];
        else if (g_state.stencil_test && g_state.stencil_func != GL_ALWAYS) ++g_not_held[4];
    }
    if (!g_deferred.empty()) {
        // A mask change draws into the mask: what is held goes first; so
        // does a draw writing the stencil another way.
        const bool same_stencil = stencil_signature() == g_run_stencil && (!g_state.stencil_test || g_state.stencil_write_mask == g_run_stencil_write);
        if (opaque && !same_stencil) ++g_stencil_breaks;
        if (!opaque || !same_stencil || (g_dirty & kDirtyMask) != 0u) replay_deferred();
        else if (!hold) ++g_passed_ahead;
    }
    if (hold && g_deferred.empty()) {
        g_run_stencil = stencil_signature();
        g_run_stencil_write = g_state.stencil_write_mask;
    }
    flush_state();
    part(0);
    SceGxmFragmentProgram *fragment = fragment_program(*p);
    VertexBinding vertices;
    if (fragment == nullptr || !(direct != nullptr ? bind_direct(*p, *direct, vertices) : bind_vertices(*p, vertex_count, vertices))) {
        ++g_draw_failures;
        return;
    }
    if (direct != nullptr) ++g_mesh_direct_draws;
    part(1);
    if (hold) {
        DeferredDraw &d = g_deferred.emplace_back();
        d.vertex = vertices.program;
        d.fragment = fragment;
        std::memcpy(d.bases, vertices.bases, sizeof(d.bases));
        d.streams = vertices.streams;
        if (!p->vertex_defaults.empty()) {
            d.vertex_uniforms = keep_bytes(p->vertex_defaults);
            d.vertex_uniform_bytes = static_cast<std::uint32_t>(p->vertex_defaults.size());
        }
        if (!p->fragment_defaults.empty()) {
            d.fragment_uniforms = keep_bytes(p->fragment_defaults);
            d.fragment_uniform_bytes = static_cast<std::uint32_t>(p->fragment_defaults.size());
        }
        d.samplers = p->samplers;
        for (unsigned r = 0; r < 16u; ++r) {
            if ((p->samplers >> r & 1u) == 0u) continue;
            const int unit = std::clamp(p->sampler_units[r], 0, 3);
            Texture *t = texture(g_bound_textures[unit]);
            d.textures[r] = t != nullptr && t->levels != 0u ? t->gxm : g_null_texture.gxm;
        }
        d.primitive = primitive;
        d.indices = indices;
        d.count = count;
        d.cull = cull_mode();
        d.depth = depth_func(g_state.depth_func);
        std::memcpy(d.viewport, g_state.viewport, sizeof(d.viewport));
        ++g_deferred_total;
        ++g_draws;
        part(3);
        return;
    }
    sceGxmSetVertexProgram(g_context, vertices.program);
    for (unsigned i = 0; i < vertices.streams; ++i) sceGxmSetVertexStream(g_context, i, vertices.bases[i]);
    sceGxmSetFragmentProgram(g_context, fragment);
    g_dirty |= kDirtyProgram;  // (our quads change the programs: set at every draw)
    part(2);
    if (!p->vertex_defaults.empty()) {
        void *uniforms = nullptr;
        sceGxmReserveVertexDefaultUniformBuffer(g_context, &uniforms);
        sceClibMemcpy(uniforms, p->vertex_defaults.data(), p->vertex_defaults.size());
    }
    if (!p->fragment_defaults.empty()) {
        void *uniforms = nullptr;
        sceGxmReserveFragmentDefaultUniformBuffer(g_context, &uniforms);
        sceClibMemcpy(uniforms, p->fragment_defaults.data(), p->fragment_defaults.size());
    }
    part(3);
    for (unsigned r = 0; r < 16u; ++r) {
        if ((p->samplers >> r & 1u) == 0u) continue;
        const int unit = std::clamp(p->sampler_units[r], 0, 3);
        Texture *t = texture(g_bound_textures[unit]);
        // No texture: GL samples black (a texture of ours, never stale memory).
        sceGxmSetFragmentTexture(g_context, r, t != nullptr && t->levels != 0u ? &t->gxm : &g_null_texture.gxm);
    }
    sceGxmDraw(g_context, primitive, SCE_GXM_INDEX_FORMAT_U16, indices, count);
    part(4);
    ++g_draws;
}

// ---------------------------------------------------------------- set-up
const char *kQuadVertex = R"(void main(float2 a_corner, uniform float4 u_rect, uniform float u_depth, out float4 o_position : POSITION) {
    o_position = float4(lerp(u_rect.xy, u_rect.zw, a_corner), u_depth, 1.0f);
})";
const char *kQuadFragment = R"(float4 main(uniform float4 u_color) : COLOR { return u_color; })";

bool make_quad_programs(std::string &error) {
    std::string log;
    g_quad_vertex_gxp = gxm::compile(kQuadVertex, false, log);
    if (g_quad_vertex_gxp == nullptr) {
        error = "quad vertex shader: " + log;
        return false;
    }
    g_quad_fragment_gxp = gxm::compile(kQuadFragment, true, log);
    if (g_quad_fragment_gxp == nullptr) {
        error = "quad fragment shader: " + log;
        return false;
    }
    sceGxmShaderPatcherRegisterProgram(gxm::patcher(), g_quad_vertex_gxp, &g_quad_vertex_id);
    sceGxmShaderPatcherRegisterProgram(gxm::patcher(), g_quad_fragment_gxp, &g_quad_fragment_id);
    g_quad_rect = sceGxmProgramFindParameterByName(g_quad_vertex_gxp, "u_rect");
    g_quad_depth = sceGxmProgramFindParameterByName(g_quad_vertex_gxp, "u_depth");
    g_quad_color = sceGxmProgramFindParameterByName(g_quad_fragment_gxp, "u_color");
    const SceGxmProgramParameter *corner = sceGxmProgramFindParameterByName(g_quad_vertex_gxp, "a_corner");
    if (g_quad_rect == nullptr || g_quad_depth == nullptr || corner == nullptr) {
        error = "quad shader parameters not found";
        return false;
    }
    SceGxmVertexAttribute attribute{};
    attribute.streamIndex = 0;
    attribute.offset = 0;
    attribute.format = SCE_GXM_ATTRIBUTE_FORMAT_F32;
    attribute.componentCount = 2;
    attribute.regIndex = static_cast<std::uint16_t>(sceGxmProgramParameterGetResourceIndex(corner));
    SceGxmVertexStream stream{};
    stream.stride = 8;
    stream.indexSource = SCE_GXM_INDEX_SOURCE_INDEX_16BIT;
    if (sceGxmShaderPatcherCreateVertexProgram(gxm::patcher(), g_quad_vertex_id, &attribute, 1, &stream, 1, &g_quad_vertex) < 0) {
        error = "quad vertex program not patched";
        return false;
    }
    if (sceGxmShaderPatcherCreateMaskUpdateFragmentProgram(gxm::patcher(), &g_mask_fragment) < 0) {
        error = "mask update program not made";
        return false;
    }
    g_quad_vertices = static_cast<float *>(gxm::allocate(gxm::Memory::Lpddr, 32u, 16u));
    g_quad_indices = static_cast<std::uint16_t *>(gxm::allocate(gxm::Memory::Lpddr, 8u, 16u));
    if (g_quad_vertices == nullptr || g_quad_indices == nullptr) {
        error = "quad buffers: out of memory";
        return false;
    }
    const float corners[8]{0.0f, 0.0f, 1.0f, 0.0f, 1.0f, 1.0f, 0.0f, 1.0f};
    std::memcpy(g_quad_vertices, corners, sizeof(corners));
    const std::uint16_t order[4]{0, 1, 2, 3};
    std::memcpy(g_quad_indices, order, sizeof(order));
    return true;
}

std::uint32_t max_index(const std::uint16_t *indices, std::uint32_t count) {
    std::uint32_t m = 0;
    for (std::uint32_t i = 0; i < count; ++i) m = std::max<std::uint32_t>(m, indices[i]);
    return m;
}

}  // namespace

// ================================================================ our own entry points
namespace burnout::gxm {
std::string waits_text() {
    const auto &w = g_waits;
    char line[220];
    std::snprintf(line, sizeof(line), "GXM waits (ms): scratch ring %.1f (%u spins), collect %.1f, alloc %.1f (%u), deferred %.1f, end scene %.1f, begin scene %.1f, swap %.1f",
                  w.ring / 1000.0, w.ring_spins, w.collect / 1000.0, w.alloc / 1000.0, w.allocs, w.deferred / 1000.0, w.end_scene / 1000.0,
                  w.begin_scene / 1000.0, w.swap / 1000.0);
    std::string out = line;
    out += "; waiting frees " + std::to_string(g_released.size()) + ", GPU frame " + std::to_string(gpu_done()) + "/" + std::to_string(g_frame);
    return out;
}
// gxm50 (measurement): the waits summed over the frames, for the 300-frame report.
Waits g_waits_sum;
void waits_reset() {
    g_waits_sum.ring += g_waits.ring, g_waits_sum.collect += g_waits.collect, g_waits_sum.alloc += g_waits.alloc;
    g_waits_sum.deferred += g_waits.deferred, g_waits_sum.end_scene += g_waits.end_scene;
    g_waits_sum.begin_scene += g_waits.begin_scene, g_waits_sum.swap += g_waits.swap;
    g_waits = {};
}
void set_draw_parts(std::uint64_t *parts) { g_draw_parts = parts; }
bool draw_mesh(MeshDraw &cache, GLuint vbo, GLuint ibo, const void *attribs, unsigned count, unsigned stride, unsigned index_count) {
    Program *p = program(g_current_program);
    Buffer *v = buffer(vbo), *i = buffer(ibo);
    if (p == nullptr || !p->linked || v == nullptr || v->data == nullptr || i == nullptr || i->data == nullptr || index_count == 0u) return false;
    for (const AttribBinding &b : p->attribs)
        if (b.index >= count) return false;  // checked before anything is drawn
    const DirectMesh direct{&cache, v, static_cast<const MeshAttribView *>(attribs), count, stride};
    draw(SCE_GXM_PRIMITIVE_TRIANGLES, reinterpret_cast<const std::uint16_t *>(i->data), index_count, 0u, &direct);
    return true;
}
std::string mesh_direct_text() {
    char line[96];
    std::snprintf(line, sizeof(line), "direct mesh draws %llu (patched anew %llu)", static_cast<unsigned long long>(g_mesh_direct_draws),
                  static_cast<unsigned long long>(g_mesh_direct_misses));
    g_mesh_direct_draws = g_mesh_direct_misses = 0u;
    return line;
}
std::string waits_sum_text(double frames) {
    const Waits w = g_waits_sum;
    g_waits_sum = {};
    const double k = 1000.0 * (frames > 0.0 ? frames : 1.0);
    char line[200];
    std::snprintf(line, sizeof(line), "GXM waits (ms/frame): scratch ring %.2f, collect %.2f, alloc %.2f, deferred %.2f, end scene %.2f, begin scene %.2f, swap %.2f",
                  w.ring / k, w.collect / k, w.alloc / k, w.deferred / k, w.end_scene / k, w.begin_scene / k, w.swap / k);
    return line;
}

bool gl_initialize(const Sizes &sizes, unsigned fbo_scenes, std::string &error) {
    if (!initialize(sizes, error)) return false;
    g_context = context();
    g_fbo_scenes = fbo_scenes;
    // On by default since gxm8 (Silver Lake, GPU-bound view: -0.5 ms, same
    // picture); no_reorder_gxm.txt off; reorder_gxm.txt holding 2 or 3: tests.
    g_reorder = true;
    if (std::FILE *f = std::fopen("ux0:data/burnout/no_reorder_gxm.txt", "rb")) {
        std::fclose(f);
        g_reorder = false;
    }
    if (std::FILE *f = std::fopen("ux0:data/burnout/reorder_gxm.txt", "rb")) {
        const int mode = std::fgetc(f);
        g_reorder_reverse = mode == '2';
        g_reorder_drop = mode == '3';
        std::fclose(f);
        g_reorder = true;
    }
    note(!g_reorder ? "own GXM: draws in the game's order (no_reorder_gxm.txt)"
         : g_reorder_drop ? "own GXM: punch-through draws NOT DRAWN (reorder_gxm.txt: 3, measure only)"
         : g_reorder_reverse ? "own GXM: punch-through draws after the opaque ones, last first (reorder_gxm.txt: 2)"
                             : "own GXM: punch-through draws after the opaque ones");
    g_fence = sceGxmGetNotificationRegion();
    if (g_fence == nullptr) {
        error = "GXM notification region missing";
        return false;
    }
    *g_fence = 0u;
    // Test (2026-11-24, memory shared between the cores): the rings the
    // GPU reads each frame's vertices and uniforms from in video memory
    // (CDRAM, its own bus) instead of main memory, which the game's core
    // shares: ux0:data/burnout/scratch_cdram.txt.
    bool scratch_video = false;
    if (std::FILE *f = std::fopen("ux0:data/burnout/scratch_cdram.txt", "rb")) {
        std::fclose(f);
        scratch_video = true;
    }
    std::fprintf(stderr, "[gxm] scratch rings in %s\n", scratch_video ? "video memory (scratch_cdram.txt)" : "main memory");
    for (Scratch &s : g_scratch) {
        // Main memory first, video memory when the main heap is short.
        s.base = static_cast<std::uint8_t *>(gpu_alloc(kScratchBytes, 4096u, scratch_video));
        if (s.base == nullptr) {
            error = "scratch rings: out of memory";
            return false;
        }
    }
    g_scratch[0].frame = g_frame;
    if (!make_depth(g_display_depth, g_display_depth_data, g_display_stencil_data, kDisplayWidth, kDisplayHeight)) {
        error = "display depth buffer: out of memory";
        return false;
    }
    if (!texture_storage(g_null_texture, 1u, 1u, 1u, false)) {
        error = "null texture: out of memory";
        return false;
    }
    std::memset(g_null_texture.data, 0, 8u * 4u);
    static_cast<std::uint8_t *>(g_null_texture.data)[3] = 0xFFu;
    return make_quad_programs(error);
}

// The frame's end: the display scene closed with the frame's fence, then shown.
void gl_swap(bool dialog) {
    if (!(g_scene_open && g_scene_framebuffer == 0u)) {
        // The frame's fence goes with a display scene: one is opened when the
        // display was not drawn, another target was last or the scene was
        // closed (glReadPixels), so the fence is always written.
        const GLuint bound = g_bound_framebuffer;
        g_bound_framebuffer = 0u;
        ensure_scene();
        g_bound_framebuffer = bound;
    }
    SceGxmNotification fence{};
    fence.address = g_fence;
    fence.value = g_frame;
    ::end_scene(&fence);
    { const std::uint64_t t = now_us();
    swap(false, dialog, g_display_depth_data);
    g_waits.swap += now_us() - t; }
    if (g_reorder && g_frame % 300u == 0u) {
        static std::uint64_t held = 0, runs = 0, ahead = 0;
        char line[400];
        std::snprintf(line, sizeof(line),
                      "own GXM reorder (per frame): punch-through held %.1f in %.1f runs, %.1f opaque draws passed ahead; "
                      "discarding draws %.1f, not held: blend %.1f, no depth test %.1f, no depth write %.1f, depth function %.1f, stencil test %.1f; stencil changes %.1f; scissor masks %.1f",
                      static_cast<double>(g_deferred_total - held) / 300.0, static_cast<double>(g_deferred_runs - runs) / 300.0,
                      static_cast<double>(g_passed_ahead - ahead) / 300.0, static_cast<double>(g_discard_draws) / 300.0,
                      static_cast<double>(g_not_held[0]) / 300.0, static_cast<double>(g_not_held[1]) / 300.0,
                      static_cast<double>(g_not_held[2]) / 300.0, static_cast<double>(g_not_held[3]) / 300.0,
                      static_cast<double>(g_not_held[4]) / 300.0, static_cast<double>(g_stencil_breaks) / 300.0,
                      static_cast<double>(g_mask_updates) / 300.0);
        g_mask_updates = 0;
        g_discard_draws = 0;
        g_stencil_breaks = 0;
        for (std::uint64_t &n : g_not_held) n = 0;
        note(line);
        held = g_deferred_total;
        runs = g_deferred_runs;
        ahead = g_passed_ahead;
    }
    ++g_frame;
    g_display_scene_done = false;
    collect_released();
    next_scratch_ring();
}

std::string gl_report() {
    char line[300];
    std::snprintf(line, sizeof(line), "own GXM: %llu draws, %llu not drawn, %llu scratch overflows, %u waiting frees; punch-through held %llu in %llu runs, %llu passed ahead",
                  static_cast<unsigned long long>(g_draws), static_cast<unsigned long long>(g_draw_failures),
                  static_cast<unsigned long long>(g_scratch_overflow), static_cast<unsigned>(g_released.size()),
                  static_cast<unsigned long long>(g_deferred_total), static_cast<unsigned long long>(g_deferred_runs),
                  static_cast<unsigned long long>(g_passed_ahead));
    return line;
}

}  // namespace burnout::gxm

// ================================================================ the GL subset
extern "C" {

GLenum glGetError(void) {
    const GLenum e = g_error;
    g_error = GL_NO_ERROR;
    return e;
}

// ---------------------------------------------------------------- state
static bool *capability(GLenum cap) {
    switch (cap) {
    case GL_BLEND: return &g_state.blend;
    case GL_DEPTH_TEST: return &g_state.depth_test;
    case GL_STENCIL_TEST: return &g_state.stencil_test;
    case GL_CULL_FACE: return &g_state.cull;
    case GL_SCISSOR_TEST: return &g_state.scissor_test;
    default: return nullptr;
    }
}
static void set_capability(GLenum cap, bool on) {
    bool *flag = capability(cap);
    if (flag == nullptr || *flag == on) return;
    *flag = on;
    switch (cap) {
    case GL_DEPTH_TEST: g_dirty |= kDirtyDepth; break;
    case GL_STENCIL_TEST: g_dirty |= kDirtyStencil; break;
    case GL_CULL_FACE: g_dirty |= kDirtyCull; break;
    case GL_SCISSOR_TEST: g_dirty |= kDirtyMask; break;
    default: break;
    }
}
void glEnable(GLenum cap) { set_capability(cap, true); }
void glDisable(GLenum cap) { set_capability(cap, false); }
GLboolean glIsEnabled(GLenum cap) {
    const bool *flag = capability(cap);
    return flag != nullptr && *flag ? GL_TRUE : GL_FALSE;
}
void glBlendFunc(GLenum src, GLenum dst) {
    g_state.blend_src = src;
    g_state.blend_dst = dst;
}
void glBlendEquation(GLenum mode) { g_state.blend_eq = mode; }
void glDepthFunc(GLenum func) {
    if (g_state.depth_func != func) g_dirty |= kDirtyDepth;
    g_state.depth_func = func;
}
void glDepthMask(GLboolean flag) {
    if (g_state.depth_mask != (flag != GL_FALSE)) g_dirty |= kDirtyDepth;
    g_state.depth_mask = flag != GL_FALSE;
}
void glColorMask(GLboolean r, GLboolean g, GLboolean b, GLboolean a) {
    g_state.color_mask[0] = r != GL_FALSE;
    g_state.color_mask[1] = g != GL_FALSE;
    g_state.color_mask[2] = b != GL_FALSE;
    g_state.color_mask[3] = a != GL_FALSE;
}
void glFrontFace(GLenum mode) {
    if (g_state.front_face != mode) g_dirty |= kDirtyCull;
    g_state.front_face = mode;
}
void glCullFace(GLenum) {}  // only GL_BACK is used
void glStencilFunc(GLenum func, GLint ref, GLuint mask) {
    g_state.stencil_func = func;
    g_state.stencil_ref = ref;
    g_state.stencil_value_mask = mask;
    g_dirty |= kDirtyStencil;
}
void glStencilOp(GLenum sfail, GLenum dpfail, GLenum dppass) {
    g_state.stencil_fail = sfail;
    g_state.stencil_zfail = dpfail;
    g_state.stencil_zpass = dppass;
    g_dirty |= kDirtyStencil;
}
void glStencilMask(GLuint mask) {
    g_state.stencil_write_mask = mask;
    g_dirty |= kDirtyStencil;
}
void glScissor(GLint x, GLint y, GLsizei width, GLsizei height) {
    const GLint box[4]{x, y, width, height};
    if (std::memcmp(box, g_state.scissor, sizeof(box)) == 0) return;
    std::memcpy(g_state.scissor, box, sizeof(box));
    if (g_state.scissor_test) g_dirty |= kDirtyMask;
}
void glViewport(GLint x, GLint y, GLsizei width, GLsizei height) {
    g_state.viewport[0] = x;
    g_state.viewport[1] = y;
    g_state.viewport[2] = width;
    g_state.viewport[3] = height;
    g_dirty |= kDirtyViewport;
}
void glGetIntegerv(GLenum name, GLint *data) {
    switch (name) {
    case GL_FRONT_FACE: *data = static_cast<GLint>(g_state.front_face); break;
    case GL_DEPTH_FUNC: *data = static_cast<GLint>(g_state.depth_func); break;
    case GL_VIEWPORT: std::memcpy(data, g_state.viewport, sizeof(g_state.viewport)); break;
    default: *data = 0; break;
    }
}
void glGetBooleanv(GLenum name, GLboolean *data) {
    switch (name) {
    case GL_DEPTH_WRITEMASK: *data = g_state.depth_mask ? GL_TRUE : GL_FALSE; break;
    case GL_COLOR_WRITEMASK:
        for (int i = 0; i < 4; ++i) data[i] = g_state.color_mask[i] ? GL_TRUE : GL_FALSE;
        break;
    default: *data = GL_FALSE; break;
    }
}
void glClearColor(GLclampf r, GLclampf g, GLclampf b, GLclampf a) {
    g_state.clear_color[0] = r;
    g_state.clear_color[1] = g;
    g_state.clear_color[2] = b;
    g_state.clear_color[3] = a;
}
void glClearDepth(GLdouble depth) { g_state.clear_depth = static_cast<float>(depth); }
void glClearStencil(GLint s) { g_state.clear_stencil = s; }

void glClear(GLbitfield mask) {
    if (!ensure_scene()) return;
    replay_deferred();
    flush_state();  // the scissor mask
    sceGxmSetCullMode(g_context, SCE_GXM_CULL_NONE);
    const bool depth = (mask & GL_DEPTH_BUFFER_BIT) != 0u && g_state.depth_mask;
    sceGxmSetFrontDepthFunc(g_context, SCE_GXM_DEPTH_FUNC_ALWAYS);
    sceGxmSetBackDepthFunc(g_context, SCE_GXM_DEPTH_FUNC_ALWAYS);
    const SceGxmDepthWriteMode write = depth ? SCE_GXM_DEPTH_WRITE_ENABLED : SCE_GXM_DEPTH_WRITE_DISABLED;
    sceGxmSetFrontDepthWriteEnable(g_context, write);
    sceGxmSetBackDepthWriteEnable(g_context, write);
    if ((mask & GL_STENCIL_BUFFER_BIT) != 0u) {
        const std::uint8_t w = static_cast<std::uint8_t>(g_state.stencil_write_mask);
        sceGxmSetFrontStencilFunc(g_context, SCE_GXM_STENCIL_FUNC_ALWAYS, SCE_GXM_STENCIL_OP_REPLACE, SCE_GXM_STENCIL_OP_REPLACE,
                                  SCE_GXM_STENCIL_OP_REPLACE, 0xFFu, w);
        sceGxmSetBackStencilFunc(g_context, SCE_GXM_STENCIL_FUNC_ALWAYS, SCE_GXM_STENCIL_OP_REPLACE, SCE_GXM_STENCIL_OP_REPLACE,
                                 SCE_GXM_STENCIL_OP_REPLACE, 0xFFu, w);
        sceGxmSetFrontStencilRef(g_context, static_cast<unsigned>(g_state.clear_stencil) & 0xFFu);
        sceGxmSetBackStencilRef(g_context, static_cast<unsigned>(g_state.clear_stencil) & 0xFFu);
    } else {
        sceGxmSetFrontStencilFunc(g_context, SCE_GXM_STENCIL_FUNC_ALWAYS, SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP,
                                  SCE_GXM_STENCIL_OP_KEEP, 0xFFu, 0xFFu);
        sceGxmSetBackStencilFunc(g_context, SCE_GXM_STENCIL_FUNC_ALWAYS, SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP,
                                 SCE_GXM_STENCIL_OP_KEEP, 0xFFu, 0xFFu);
    }
    const bool color = (mask & GL_COLOR_BUFFER_BIT) != 0u;
    const std::uint32_t color_mask = color ? color_mask_bits(g_state.color_mask) : 0u;
    SceGxmFragmentProgram *fragment = quad_fragment(color_mask == 0u ? SCE_GXM_COLOR_MASK_ALL : color_mask);
    if (color_mask == 0u) {
        sceGxmSetFrontFragmentProgramEnable(g_context, SCE_GXM_FRAGMENT_PROGRAM_DISABLED);
        sceGxmSetBackFragmentProgramEnable(g_context, SCE_GXM_FRAGMENT_PROGRAM_DISABLED);
    }
    quad(fragment, 0.0f, 0.0f, static_cast<float>(g_target_w), static_cast<float>(g_target_h), std::clamp(g_state.clear_depth, 0.0f, 1.0f),
         g_state.clear_color);
    if (color_mask == 0u) {
        sceGxmSetFrontFragmentProgramEnable(g_context, SCE_GXM_FRAGMENT_PROGRAM_ENABLED);
        sceGxmSetBackFragmentProgramEnable(g_context, SCE_GXM_FRAGMENT_PROGRAM_ENABLED);
    }
    g_dirty |= kDirtyViewport | kDirtyCull | kDirtyDepth | kDirtyStencil | kDirtyProgram;
}

void glFinish(void) {
    end_scene();
    gxm::finish();
}
void glFlush(void) {}

// ---------------------------------------------------------------- textures
void glGenTextures(GLsizei n, GLuint *names) {
    for (GLsizei i = 0; i < n; ++i) {
        GLuint name;
        if (!g_free_texture_names.empty()) {
            name = g_free_texture_names.back();
            g_free_texture_names.pop_back();
        } else {
            name = static_cast<GLuint>(g_textures.size());
            g_textures.emplace_back();
        }
        g_textures[name] = std::make_unique<Texture>();
        names[i] = name;
    }
}
void glDeleteTextures(GLsizei n, const GLuint *names) {
    for (GLsizei i = 0; i < n; ++i) {
        const GLuint name = names[i];
        Texture *t = texture(name);
        if (t == nullptr) continue;
        release_later(t->data);
        release_later(t->palette);
        g_textures[name].reset();
        g_free_texture_names.push_back(name);
        for (GLuint &b : g_bound_textures)
            if (b == name) b = 0u;
        if (g_last_upload.name == name) g_last_upload.name = 0u;
    }
}
void glActiveTexture(GLenum unit) { g_active_unit = std::clamp(static_cast<int>(unit) - static_cast<int>(GL_TEXTURE0), 0, 3); }
void glBindTexture(GLenum, GLuint name) {
    if (name != 0u && texture(name) == nullptr) {
        // A name never generated: GL makes it on bind.
        if (name >= g_textures.size()) g_textures.resize(name + 1u);
        g_textures[name] = std::make_unique<Texture>();
    }
    g_bound_textures[g_active_unit] = name;
}
void glTexParameteri(GLenum, GLenum name, GLint value) {
    Texture *t = bound_texture();
    if (t == nullptr) return;
    switch (name) {
    case GL_TEXTURE_MIN_FILTER: t->min = value; break;
    case GL_TEXTURE_MAG_FILTER: t->mag = value; break;
    case GL_TEXTURE_WRAP_S: t->wrap_s = value; break;
    case GL_TEXTURE_WRAP_T: t->wrap_t = value; break;
    default: return;
    }
    apply_sampling(*t);
}
void glTexImage2D(GLenum, GLint level, GLint, GLsizei width, GLsizei height, GLint, GLenum format, GLenum, const GLvoid *data) {
    Texture *t = bound_texture();
    if (t == nullptr || level != 0 || width <= 0 || height <= 0) return;
    const bool p8 = format == GL_COLOR_INDEX;
    const auto w = static_cast<std::uint32_t>(width), h = static_cast<std::uint32_t>(height);
    if (!texture_storage(*t, w, h, 1u, p8)) return;
    const std::uint32_t bpp = p8 ? 1u : 4u;
    if (data != nullptr) {
        write_rows(static_cast<std::uint8_t *>(t->data), static_cast<const std::uint8_t *>(data), w, h, t->stride, bpp);
        if (!p8) {
            g_last_upload.name = g_bound_textures[g_active_unit];
            g_last_upload.rgba.assign(static_cast<const std::uint8_t *>(data), static_cast<const std::uint8_t *>(data) + static_cast<std::size_t>(w) * h * 4u);
        }
    } else {
        // A render target: cleared (GL leaves it undefined; black is what vitaGL showed).
        std::memset(t->data, 0, static_cast<std::size_t>(t->stride) * h * bpp);
    }
}
void glTexSubImage2D(GLenum, GLint level, GLint x, GLint y, GLsizei width, GLsizei height, GLenum, GLenum, const GLvoid *data) {
    Texture *t = bound_texture();
    if (t == nullptr || level != 0 || t->levels == 0u || data == nullptr) return;
    const std::uint32_t bpp = t->p8 ? 1u : 4u;
    if (x < 0 || y < 0 || static_cast<std::uint32_t>(x + width) > t->w || static_cast<std::uint32_t>(y + height) > t->h) return;
    auto *dst = static_cast<std::uint8_t *>(t->data) + (static_cast<std::size_t>(y) * t->stride + static_cast<std::size_t>(x)) * bpp;
    const auto *src = static_cast<const std::uint8_t *>(data);
    for (GLsizei row = 0; row < height; ++row)
        sceClibMemcpy(dst + static_cast<std::size_t>(row) * t->stride * bpp, src + static_cast<std::size_t>(row) * width * bpp,
                      static_cast<std::size_t>(width) * bpp);
    if (!t->p8 && x == 0 && y == 0 && static_cast<std::uint32_t>(width) == t->w && static_cast<std::uint32_t>(height) == t->h) {
        g_last_upload.name = g_bound_textures[g_active_unit];
        g_last_upload.rgba.assign(src, src + static_cast<std::size_t>(width) * height * 4u);
    }
}
// gxm116: one mip level from the one above, a 2x2 box with rounding
// ((a + b + c + d + 2) / 4 a channel). The loop a channel at a time cost
// ~0.8 ms for a 64x64 texture on the Vita: an upload with levels took 1-3 ms
// on the GL thread, and they come in bursts (up to 16 in a frame in the
// player's race, frames of 21-34 ms). With NEON: 4 texels out at a time, the
// same sums (widened to 16 bits, rounding shift). Levels narrower than 8 or
// one row high keep the plain loop. Vita no_mip_neon.txt: plain loop only;
// mip_check.txt: both, compared.
static void mip_half_plain(const std::uint8_t *level, std::uint32_t lw, std::uint32_t lh, std::uint8_t *next, std::uint32_t nw, std::uint32_t nh) {
    for (std::uint32_t y = 0; y < nh; ++y)
        for (std::uint32_t x = 0; x < nw; ++x)
            for (std::uint32_t c = 0; c < 4u; ++c) {
                const std::uint32_t x0 = std::min(x * 2u, lw - 1u), x1 = std::min(x * 2u + 1u, lw - 1u);
                const std::uint32_t y0 = std::min(y * 2u, lh - 1u), y1 = std::min(y * 2u + 1u, lh - 1u);
                const auto at = [&](std::uint32_t xx, std::uint32_t yy) { return level[(static_cast<std::size_t>(yy) * lw + xx) * 4u + c]; };
                next[(static_cast<std::size_t>(y) * nw + x) * 4u + c] =
                    static_cast<std::uint8_t>((at(x0, y0) + at(x1, y0) + at(x0, y1) + at(x1, y1) + 2u) / 4u);
            }
}
static bool file_there(const char *path) {
    std::FILE *f = std::fopen(path, "rb");
    if (f != nullptr) std::fclose(f);
    return f != nullptr;
}
const bool g_mip_neon = !file_there("ux0:data/burnout/no_mip_neon.txt");
const bool g_mip_check = file_there("ux0:data/burnout/mip_check.txt");
static struct MipStats {
    std::uint64_t textures{}, levels{}, neon_levels{}, checked{}, mismatches{}, us{};
} g_mip_stats;
static void mip_half(const std::uint8_t *level, std::uint32_t lw, std::uint32_t lh, std::uint8_t *next, std::uint32_t nw, std::uint32_t nh) {
    ++g_mip_stats.levels;
#if defined(__ARM_NEON)
    if (g_mip_neon && lw >= 8u && lh >= 2u) {
        // lw and lh are powers of two: nw is a multiple of 4, no edge to clamp.
        for (std::uint32_t y = 0; y < nh; ++y) {
            const std::uint8_t *r0 = level + static_cast<std::size_t>(y) * 2u * lw * 4u, *r1 = r0 + static_cast<std::size_t>(lw) * 4u;
            std::uint8_t *o = next + static_cast<std::size_t>(y) * nw * 4u;
            for (std::uint32_t x = 0; x < nw; x += 4u, r0 += 32, r1 += 32, o += 16) {
                // Even and odd texels of each row apart, then summed a channel.
                const uint32x4x2_t a = vuzpq_u32(vreinterpretq_u32_u8(vld1q_u8(r0)), vreinterpretq_u32_u8(vld1q_u8(r0 + 16)));
                const uint32x4x2_t b = vuzpq_u32(vreinterpretq_u32_u8(vld1q_u8(r1)), vreinterpretq_u32_u8(vld1q_u8(r1 + 16)));
                const uint8x16_t a0 = vreinterpretq_u8_u32(a.val[0]), a1 = vreinterpretq_u8_u32(a.val[1]);
                const uint8x16_t b0 = vreinterpretq_u8_u32(b.val[0]), b1 = vreinterpretq_u8_u32(b.val[1]);
                const uint16x8_t lo = vaddq_u16(vaddl_u8(vget_low_u8(a0), vget_low_u8(a1)), vaddl_u8(vget_low_u8(b0), vget_low_u8(b1)));
                const uint16x8_t hi = vaddq_u16(vaddl_u8(vget_high_u8(a0), vget_high_u8(a1)), vaddl_u8(vget_high_u8(b0), vget_high_u8(b1)));
                vst1q_u8(o, vcombine_u8(vrshrn_n_u16(lo, 2), vrshrn_n_u16(hi, 2)));
            }
        }
        ++g_mip_stats.neon_levels;
        if (g_mip_check) {
            static std::vector<std::uint8_t> plain;
            plain.resize(static_cast<std::size_t>(nw) * nh * 4u);
            mip_half_plain(level, lw, lh, plain.data(), nw, nh);
            ++g_mip_stats.checked;
            if (std::memcmp(plain.data(), next, plain.size()) != 0) {
                if (g_mip_stats.mismatches++ < 8u) {
                    char line[96];
                    std::snprintf(line, sizeof(line), "own GXM: gxm116 mip level %ux%u differs from the plain loop", static_cast<unsigned>(nw), static_cast<unsigned>(nh));
                    note(line);
                }
                std::memcpy(next, plain.data(), plain.size());
            }
        }
        return;
    }
#endif
    mip_half_plain(level, lw, lh, next, nw, nh);
}

void glGenerateMipmap(GLenum) {
    Texture *t = bound_texture();
    if (t == nullptr || t->levels == 0u || t->p8) return;
    const std::uint64_t mip_started = now_us();
    const GLuint name = g_bound_textures[g_active_unit];
    // Power-of-two sizes only (GXM's linear mip chains); others keep one level.
    if (po2(t->w) != t->w || po2(t->h) != t->h || t->w < 2u || t->h < 2u) return;
    std::vector<std::uint8_t> level;
    if (g_last_upload.name == name && g_last_upload.rgba.size() == static_cast<std::size_t>(t->w) * t->h * 4u) {
        level.swap(g_last_upload.rgba);  // gxm116: taken, not copied (they serve once)
        g_last_upload.name = 0u;
    } else {
        // Read back (slow: video memory): only when the pixels are not at hand.
        level.resize(static_cast<std::size_t>(t->w) * t->h * 4u);
        for (std::uint32_t y = 0; y < t->h; ++y)
            std::memcpy(level.data() + static_cast<std::size_t>(y) * t->w * 4u,
                        static_cast<const std::uint8_t *>(t->data) + static_cast<std::size_t>(y) * t->stride * 4u, t->w * 4u);
    }
    const std::uint32_t w = t->w, h = t->h, levels = full_levels(w, h);
    if (!texture_storage(*t, w, h, levels, false)) return;
    auto *out = static_cast<std::uint8_t *>(t->data);
    std::uint32_t lw = w, lh = h;
    std::vector<std::uint8_t> next;
    for (std::uint32_t k = 0; k < levels; ++k) {
        write_rows(out, level.data(), lw, lh, static_cast<std::uint32_t>(align_up(lw, 8u)), 4u);
        out += static_cast<std::size_t>(std::max(po2(lw), 8u)) * po2(lh) * 4u;
        if (k + 1u == levels) break;
        const std::uint32_t nw = std::max(lw / 2u, 1u), nh = std::max(lh / 2u, 1u);
        next.resize(static_cast<std::size_t>(nw) * nh * 4u);
        mip_half(level.data(), lw, lh, next.data(), nw, nh);
        level.swap(next);
        lw = nw;
        lh = nh;
    }
    g_mip_stats.us += now_us() - mip_started;
    if ((++g_mip_stats.textures & 63u) == 0u) {
        char line[200];
        std::snprintf(line, sizeof(line), "own GXM: gxm116 mip chains %llu, %.0f us each, levels %llu (%llu NEON), checked %llu, mismatches %llu",
                      static_cast<unsigned long long>(g_mip_stats.textures), static_cast<double>(g_mip_stats.us) / 64.0,
                      static_cast<unsigned long long>(g_mip_stats.levels), static_cast<unsigned long long>(g_mip_stats.neon_levels),
                      static_cast<unsigned long long>(g_mip_stats.checked), static_cast<unsigned long long>(g_mip_stats.mismatches));
        note(line);
        g_mip_stats.us = 0u;
    }
}
void glColorTable(GLenum, GLenum, GLsizei width, GLenum, GLenum, const GLvoid *data) {
    Texture *t = bound_texture();
    if (t == nullptr || data == nullptr) return;
    if (t->palette == nullptr) {
        t->palette = gpu_alloc(256u * 4u, SCE_GXM_PALETTE_ALIGNMENT, true);
        if (t->palette == nullptr) return;
    }
    std::memset(t->palette, 0, 256u * 4u);
    std::memcpy(t->palette, data, static_cast<std::size_t>(std::clamp(width, 0, 256)) * 4u);
    if (t->levels != 0u && t->p8) sceGxmTextureSetPalette(&t->gxm, t->palette);
}

// ---------------------------------------------------------------- buffers
void glGenBuffers(GLsizei n, GLuint *names) {
    for (GLsizei i = 0; i < n; ++i) {
        GLuint name;
        if (!g_free_buffer_names.empty()) {
            name = g_free_buffer_names.back();
            g_free_buffer_names.pop_back();
        } else {
            name = static_cast<GLuint>(g_buffers.size());
            g_buffers.emplace_back();
        }
        g_buffers[name] = std::make_unique<Buffer>();
        names[i] = name;
    }
}
void glDeleteBuffers(GLsizei n, const GLuint *names) {
    for (GLsizei i = 0; i < n; ++i) {
        Buffer *b = buffer(names[i]);
        if (b == nullptr) continue;
        if (b->owned) release_later(b->data);
        g_buffers[names[i]].reset();
        g_free_buffer_names.push_back(names[i]);
        if (g_array_buffer == names[i]) g_array_buffer = 0u;
        if (g_element_buffer == names[i]) g_element_buffer = 0u;
        for (Attrib &a : g_attribs)
            if (a.buffer == names[i]) a.buffer = 0u;
    }
}
void glBindBuffer(GLenum target, GLuint name) {
    if (name != 0u && buffer(name) == nullptr) {
        if (name >= g_buffers.size()) g_buffers.resize(name + 1u);
        g_buffers[name] = std::make_unique<Buffer>();
    }
    if (target == GL_ARRAY_BUFFER) g_array_buffer = name;
    else if (target == GL_ELEMENT_ARRAY_BUFFER) g_element_buffer = name;
}
static Buffer *target_buffer(GLenum target) { return buffer(target == GL_ARRAY_BUFFER ? g_array_buffer : g_element_buffer); }
void glBufferData(GLenum target, GLsizei size, const GLvoid *data, GLenum) {
    Buffer *b = target_buffer(target);
    if (b == nullptr) return;
    if (b->owned) release_later(b->data);
    b->data = nullptr;
    b->size = 0u;
    b->owned = false;
    if (size <= 0) return;
    b->data = static_cast<std::uint8_t *>(gpu_alloc(static_cast<std::size_t>(size), 16u, true));
    if (b->data == nullptr) {
        set_error(GL_OUT_OF_MEMORY);
        return;
    }
    b->size = static_cast<std::size_t>(size);
    b->owned = true;
    if (data != nullptr) sceClibMemcpy(b->data, data, b->size);
}
void glBufferSubData(GLenum target, GLintptr offset, GLsizeiptr size, const void *data) {
    Buffer *b = target_buffer(target);
    if (b == nullptr || b->data == nullptr || offset < 0 || size <= 0) return;
    if (static_cast<std::size_t>(offset + size) > b->size) {
        set_error(GL_INVALID_VALUE);
        return;
    }
    sceClibMemcpy(b->data + offset, data, static_cast<std::size_t>(size));
}
void vglBufferData(GLenum target, const GLvoid *data) {
    Buffer *b = target_buffer(target);
    if (b == nullptr) return;
    if (b->owned) release_later(b->data);
    b->data = static_cast<std::uint8_t *>(const_cast<GLvoid *>(data));
    b->size = SIZE_MAX;
    b->owned = false;
}
void *vglAllocFromScratch(size_t size) { return scratch(size, 16u); }
void *vglAlloc(uint32_t size, vglMemType type) { return gxm::allocate(type == VGL_MEM_VRAM ? gxm::Memory::Cdram : gxm::Memory::Lpddr, size, 16u); }
void *vglForceAlloc(uint32_t size) { return gpu_alloc(size, 16u, false); }
void *vglMalloc(uint32_t size) { return gpu_alloc(size, 16u, false); }
void vglFree(void *addr) { release_later(addr); }
size_t vglMemFree(vglMemType type) { return gxm::free_bytes(type == VGL_MEM_VRAM ? gxm::Memory::Cdram : gxm::Memory::Lpddr); }

// ---------------------------------------------------------------- framebuffers
void glGenFramebuffers(GLsizei n, GLuint *names) {
    for (GLsizei i = 0; i < n; ++i) {
        names[i] = static_cast<GLuint>(g_framebuffers.size());
        g_framebuffers.push_back(std::make_unique<Framebuffer>());
    }
}
void glDeleteFramebuffers(GLsizei n, const GLuint *names) {
    for (GLsizei i = 0; i < n; ++i) {
        Framebuffer *fb = framebuffer(names[i]);
        if (fb == nullptr) continue;
        if (g_scene_open && g_scene_framebuffer == names[i]) end_scene();
        if (fb->target != nullptr) g_released_targets.push_back({g_frame, fb->target});
        release_later(fb->depth_data);
        release_later(fb->stencil_data);
        g_framebuffers[names[i]].reset();
        if (g_bound_framebuffer == names[i]) g_bound_framebuffer = 0u;
    }
}
void glBindFramebuffer(GLenum, GLuint name) { g_bound_framebuffer = name; }
void glFramebufferTexture2D(GLenum, GLenum, GLenum, GLuint texture_name, GLint) {
    Framebuffer *fb = framebuffer(g_bound_framebuffer);
    if (fb == nullptr) return;
    fb->color = texture_name;
    fb->surface_data = nullptr;  // surface made again at the next scene
}
void glGenRenderbuffers(GLsizei n, GLuint *names) {
    for (GLsizei i = 0; i < n; ++i) {
        names[i] = static_cast<GLuint>(g_renderbuffers.size());
        g_renderbuffers.push_back(std::make_unique<Renderbuffer>());
    }
}
void glDeleteRenderbuffers(GLsizei n, const GLuint *names) {
    for (GLsizei i = 0; i < n; ++i)
        if (names[i] != 0u && names[i] < g_renderbuffers.size()) g_renderbuffers[names[i]].reset();
}
void glBindRenderbuffer(GLenum, GLuint name) { g_bound_renderbuffer = name; }
void glRenderbufferStorage(GLenum, GLenum, GLsizei width, GLsizei height) {
    if (g_bound_renderbuffer == 0u || g_bound_renderbuffer >= g_renderbuffers.size() || !g_renderbuffers[g_bound_renderbuffer]) return;
    g_renderbuffers[g_bound_renderbuffer]->w = static_cast<std::uint32_t>(width);
    g_renderbuffers[g_bound_renderbuffer]->h = static_cast<std::uint32_t>(height);
}
void glFramebufferRenderbuffer(GLenum, GLenum, GLenum, GLuint name) {
    Framebuffer *fb = framebuffer(g_bound_framebuffer);
    if (fb == nullptr) return;
    fb->depth = name;
    fb->depth_w = fb->depth_h = 0u;  // made at the next scene, at the colour's size
}
GLenum glCheckFramebufferStatus(GLenum) { return GL_FRAMEBUFFER_COMPLETE; }
void vglSetFramebufferValidRegion(GLsizei w, GLsizei h) {
    Framebuffer *fb = framebuffer(g_bound_framebuffer);
    if (fb == nullptr) return;
    fb->valid_w = static_cast<std::uint32_t>(std::max(w, 0));
    fb->valid_h = static_cast<std::uint32_t>(std::max(h, 0));
}
void vglSetFramebufferDepthKeep(GLboolean load, GLboolean store) {
    Framebuffer *fb = framebuffer(g_bound_framebuffer);
    if (fb == nullptr) return;
    fb->depth_keep = (load != GL_FALSE ? 1u : 0u) | (store != GL_FALSE ? 2u : 0u);
}

void glReadPixels(GLint x, GLint y, GLsizei width, GLsizei height, GLenum, GLenum, GLvoid *data) {
    // What was drawn must be finished first.
    end_scene();
    gxm::finish();
    const std::uint8_t *base = nullptr;
    std::uint32_t stride = 0u, target_h = 0u;
    bool flipped = true;
    if (g_bound_framebuffer == 0u) {
        base = static_cast<const std::uint8_t *>(gxm::display_address());
        stride = gxm::kDisplayWidth;
        target_h = gxm::kDisplayHeight;
        flipped = false;
    } else {
        Framebuffer *fb = framebuffer(g_bound_framebuffer);
        Texture *color = fb != nullptr ? texture(fb->color) : nullptr;
        if (color == nullptr || color->data == nullptr) return;
        base = static_cast<const std::uint8_t *>(color->data);
        stride = color->stride;
        target_h = color->h;
    }
    auto *out = static_cast<std::uint8_t *>(data);
    for (GLsizei row = 0; row < height; ++row) {
        const std::int32_t gl_row = y + row;
        const std::int32_t memory_row = flipped ? gl_row : static_cast<std::int32_t>(target_h) - 1 - gl_row;
        if (memory_row < 0 || memory_row >= static_cast<std::int32_t>(target_h)) continue;
        std::memcpy(out + static_cast<std::size_t>(row) * width * 4u, base + (static_cast<std::size_t>(memory_row) * stride + x) * 4u,
                    static_cast<std::size_t>(width) * 4u);
    }
}

// ---------------------------------------------------------------- shaders
GLuint glCreateShader(GLenum type) {
    const GLuint name = static_cast<GLuint>(g_shaders.size());
    g_shaders.push_back(std::make_unique<Shader>());
    g_shaders.back()->type = type;
    return name;
}
void glDeleteShader(GLuint) {}  // kept: the programs reference them
void glShaderSource(GLuint name, GLsizei count, const GLchar *const *strings, const GLint *lengths) {
    if (name == 0u || name >= g_shaders.size()) return;
    std::string &source = g_shaders[name]->source;
    source.clear();
    for (GLsizei i = 0; i < count; ++i) {
        if (lengths != nullptr && lengths[i] >= 0) source.append(strings[i], static_cast<std::size_t>(lengths[i]));
        else source += strings[i];
    }
}
static bool register_shader(Shader &s) {
    if (sceGxmShaderPatcherRegisterProgram(gxm::patcher(), s.gxp, &s.id) < 0) {
        s.log = "sceGxmShaderPatcherRegisterProgram failed";
        return false;
    }
    return true;
}
void glCompileShader(GLuint name) {
    if (name == 0u || name >= g_shaders.size()) return;
    Shader &s = *g_shaders[name];
    const bool fragment = s.type == GL_FRAGMENT_SHADER;
    const std::string cg = gxm::glsl_to_cg(std::string(), s.source, fragment);
    s.gxp = gxm::compile(cg.c_str(), fragment, s.log);
    s.ok = s.gxp != nullptr && register_shader(s);
    if (s.gxp != nullptr) s.gxp_size = sceGxmProgramGetSize(s.gxp);
}
void glShaderBinary(GLsizei count, const GLuint *handles, GLenum, const void *binary, GLsizei length) {
    // Our kept GXP (vglGetShaderBinary's): the program itself.
    if (count != 1 || handles[0] == 0u || handles[0] >= g_shaders.size() || length <= 0) return;
    Shader &s = *g_shaders[handles[0]];
    void *copy = std::malloc(static_cast<std::size_t>(length));
    std::memcpy(copy, binary, static_cast<std::size_t>(length));
    s.gxp = static_cast<const SceGxmProgram *>(copy);
    s.gxp_size = static_cast<std::size_t>(length);
    s.ok = sceGxmProgramCheck(s.gxp) >= 0 && register_shader(s);
    if (!s.ok && s.log.empty()) s.log = "kept GXP unusable";
}
void vglGetShaderBinary(GLuint name, GLsizei size, GLsizei *length, void *binary) {
    *length = 0;
    if (name == 0u || name >= g_shaders.size()) return;
    const Shader &s = *g_shaders[name];
    if (!s.ok || s.gxp_size == 0u || s.gxp_size > static_cast<std::size_t>(size)) return;
    std::memcpy(binary, s.gxp, s.gxp_size);
    *length = static_cast<GLsizei>(s.gxp_size);
}
void glGetShaderiv(GLuint name, GLenum what, GLint *value) {
    *value = 0;
    if (name == 0u || name >= g_shaders.size()) return;
    if (what == GL_COMPILE_STATUS) *value = g_shaders[name]->ok ? GL_TRUE : GL_FALSE;
    else if (what == GL_INFO_LOG_LENGTH) *value = static_cast<GLint>(g_shaders[name]->log.size() + 1u);
}
void glGetShaderInfoLog(GLuint name, GLsizei size, GLsizei *length, GLchar *log) {
    if (size <= 0) return;
    const std::string text = name != 0u && name < g_shaders.size() ? g_shaders[name]->log : std::string();
    const std::size_t n = std::min(text.size(), static_cast<std::size_t>(size - 1));
    std::memcpy(log, text.data(), n);
    log[n] = 0;
    if (length != nullptr) *length = static_cast<GLsizei>(n);
}

GLuint glCreateProgram(void) {
    const GLuint name = static_cast<GLuint>(g_programs.size());
    g_programs.push_back(std::make_unique<Program>());
    return name;
}
void glDeleteProgram(GLuint name) {
    Program *p = program(name);
    if (p == nullptr) return;
    // The patched programs stay with the patcher (a deleted program's draws may still be in flight).
    g_programs[name].reset();
    if (g_current_program == name) g_current_program = 0u;
}
void glAttachShader(GLuint program_name, GLuint shader) {
    Program *p = program(program_name);
    if (p == nullptr || shader == 0u || shader >= g_shaders.size()) return;
    if (g_shaders[shader]->type == GL_VERTEX_SHADER) p->vs = shader;
    else p->fs = shader;
}
void glBindAttribLocation(GLuint program_name, GLuint index, const GLchar *name) {
    Program *p = program(program_name);
    if (p != nullptr) p->bound_locations.emplace_back(name, index);
}
void glLinkProgram(GLuint program_name) {
    Program *p = program(program_name);
    if (p == nullptr) return;
    p->linked = false;
    p->attribs.clear();
    p->uniforms.clear();
    p->samplers = 0u;
    if (p->vs == 0u || p->fs == 0u || !g_shaders[p->vs]->ok || !g_shaders[p->fs]->ok) {
        p->log = "shaders not compiled";
        return;
    }
    const SceGxmProgram *vgxp = g_shaders[p->vs]->gxp, *fgxp = g_shaders[p->fs]->gxp;
    // Attributes: our translator names them <name>_in.
    for (const auto &[name, index] : p->bound_locations) {
        if (index >= g_attribs.size()) continue;
        const SceGxmProgramParameter *param = sceGxmProgramFindParameterByName(vgxp, (name + "_in").c_str());
        if (param == nullptr || sceGxmProgramParameterGetCategory(param) != SCE_GXM_PARAMETER_CATEGORY_ATTRIBUTE) continue;
        p->attribs.push_back({index, param});
    }
    // Uniforms of both programs, by name.
    const auto collect = [&](const SceGxmProgram *gxp, bool fragment) {
        const unsigned count = sceGxmProgramGetParameterCount(gxp);
        for (unsigned i = 0; i < count; ++i) {
            const SceGxmProgramParameter *param = sceGxmProgramGetParameter(gxp, i);
            const SceGxmParameterCategory category = sceGxmProgramParameterGetCategory(param);
            if (category != SCE_GXM_PARAMETER_CATEGORY_UNIFORM && category != SCE_GXM_PARAMETER_CATEGORY_SAMPLER) continue;
            const char *name = sceGxmProgramParameterGetName(param);
            if (name == nullptr) continue;
            auto it = std::find_if(p->uniforms.begin(), p->uniforms.end(), [&](const Uniform &u) { return u.name == name; });
            if (it == p->uniforms.end()) {
                p->uniforms.push_back({name});
                it = std::prev(p->uniforms.end());
            }
            if (category == SCE_GXM_PARAMETER_CATEGORY_SAMPLER) {
                if (fragment) {
                    it->sampler = true;
                    it->sampler_index = sceGxmProgramParameterGetResourceIndex(param);
                    if (it->sampler_index < 16u) {
                        p->samplers |= 1u << it->sampler_index;
                        p->sampler_units[it->sampler_index] = 0;
                    }
                }
                continue;
            }
            (fragment ? it->fragment : it->vertex) = param;
        }
    };
    collect(vgxp, false);
    collect(fgxp, true);
    p->vertex_defaults.assign(sceGxmProgramGetDefaultUniformBufferSize(vgxp), 0u);
    p->fragment_defaults.assign(sceGxmProgramGetDefaultUniformBufferSize(fgxp), 0u);
    p->vertex_programs.clear();
    p->fragment_programs.clear();
    p->discards = sceGxmProgramIsDiscardUsed(fgxp) != SCE_FALSE;
    p->linked = true;
    p->log.clear();
}
void glGetProgramiv(GLuint name, GLenum what, GLint *value) {
    Program *p = program(name);
    *value = 0;
    if (p == nullptr) return;
    if (what == GL_LINK_STATUS) *value = p->linked ? GL_TRUE : GL_FALSE;
    else if (what == GL_INFO_LOG_LENGTH) *value = static_cast<GLint>(p->log.size() + 1u);
}
void glGetProgramInfoLog(GLuint name, GLsizei size, GLsizei *length, GLchar *log) {
    if (size <= 0) return;
    Program *p = program(name);
    const std::string text = p != nullptr ? p->log : std::string();
    const std::size_t n = std::min(text.size(), static_cast<std::size_t>(size - 1));
    std::memcpy(log, text.data(), n);
    log[n] = 0;
    if (length != nullptr) *length = static_cast<GLsizei>(n);
}
// Whole linked programs are not kept (the shader pair is, see ge_gl.cpp's GXP cache).
void glGetProgramBinary(GLuint, GLsizei, GLsizei *length, GLenum *, void *) { *length = 0; }
void glProgramBinary(GLuint name, GLenum, const void *, GLsizei) {
    Program *p = program(name);
    if (p != nullptr) {
        p->linked = false;
        p->log = "program binaries are not kept by the own GXM renderer";
    }
}
void glUseProgram(GLuint name) { g_current_program = name; }
GLint glGetUniformLocation(GLuint program_name, const GLchar *name) {
    Program *p = program(program_name);
    if (p == nullptr) return -1;
    for (std::size_t i = 0; i < p->uniforms.size(); ++i)
        if (p->uniforms[i].name == name) return static_cast<GLint>(i);
    return -1;
}
static void uniform_floats(GLint location, const float *values, unsigned count) {
    Program *p = program(g_current_program);
    if (p == nullptr || location < 0 || static_cast<std::size_t>(location) >= p->uniforms.size()) return;
    const Uniform &u = p->uniforms[static_cast<std::size_t>(location)];
    const auto write = [&](std::vector<std::uint8_t> &buffer, const SceGxmProgramParameter *param) {
        if (param == nullptr || buffer.empty()) return;
        // The count as given (vitaGL writes a mat4 as 16 components of its parameter).
        sceGxmSetUniformDataF(buffer.data(), param, 0, count, values);
    };
    write(p->vertex_defaults, u.vertex);
    write(p->fragment_defaults, u.fragment);
}
void glUniform1i(GLint location, GLint v0) {
    Program *p = program(g_current_program);
    if (p == nullptr || location < 0 || static_cast<std::size_t>(location) >= p->uniforms.size()) return;
    const Uniform &u = p->uniforms[static_cast<std::size_t>(location)];
    if (u.sampler) {
        if (u.sampler_index < 16u) p->sampler_units[u.sampler_index] = v0;
        return;
    }
    const float f = static_cast<float>(v0);
    uniform_floats(location, &f, 1u);
}
void glUniform1f(GLint location, GLfloat v0) { uniform_floats(location, &v0, 1u); }
void glUniform2f(GLint location, GLfloat v0, GLfloat v1) {
    const float v[2]{v0, v1};
    uniform_floats(location, v, 2u);
}
void glUniform4f(GLint location, GLfloat v0, GLfloat v1, GLfloat v2, GLfloat v3) {
    const float v[4]{v0, v1, v2, v3};
    uniform_floats(location, v, 4u);
}
void glUniform4fv(GLint location, GLsizei count, const GLfloat *v) { uniform_floats(location, v, static_cast<unsigned>(count) * 4u); }
void glUniformMatrix4fv(GLint location, GLsizei count, GLboolean, const GLfloat *v) {
    // GL's column order as is: our Cg multiplies mul(v, M) (gxm_shaders.cpp).
    uniform_floats(location, v, static_cast<unsigned>(count) * 16u);
}

// ---------------------------------------------------------------- vertex arrays and draws
void glEnableVertexAttribArray(GLuint index) {
    if (index < g_attribs.size()) g_attribs[index].enabled = true;
}
void glDisableVertexAttribArray(GLuint index) {
    if (index < g_attribs.size()) g_attribs[index].enabled = false;
}
void glVertexAttrib4f(GLuint index, GLfloat x, GLfloat y, GLfloat z, GLfloat w) {
    if (index >= g_attribs.size()) return;
    float *v = g_attribs[index].value;
    v[0] = x;
    v[1] = y;
    v[2] = z;
    v[3] = w;
}
void glVertexAttribPointer(GLuint index, GLint size, GLenum type, GLboolean normalized, GLsizei stride, const void *pointer) {
    if (index >= g_attribs.size()) return;
    Attrib &a = g_attribs[index];
    a.size = size;
    a.type = type;
    a.normalized = normalized != GL_FALSE;
    a.stride = stride;
    a.buffer = g_array_buffer;
    a.pointer = reinterpret_cast<std::uintptr_t>(pointer);
}

static SceGxmPrimitiveType primitive(GLenum mode) {
    switch (mode) {
    case GL_TRIANGLE_STRIP: return SCE_GXM_PRIMITIVE_TRIANGLE_STRIP;
    case GL_TRIANGLE_FAN: return SCE_GXM_PRIMITIVE_TRIANGLE_FAN;
    case GL_LINES: return SCE_GXM_PRIMITIVE_LINES;
    case GL_POINTS: return SCE_GXM_PRIMITIVE_POINTS;
    default: return SCE_GXM_PRIMITIVE_TRIANGLES;
    }
}
void glDrawElements(GLenum mode, GLsizei count, GLenum type, const GLvoid *indices) {
    if (count <= 0 || type != GL_UNSIGNED_SHORT) return;
    const auto n = static_cast<std::uint32_t>(count);
    const std::uint16_t *gpu_indices = nullptr;
    const std::uint16_t *cpu_indices = nullptr;
    if (Buffer *b = buffer(g_element_buffer); b != nullptr && b->data != nullptr) {
        gpu_indices = reinterpret_cast<const std::uint16_t *>(b->data + reinterpret_cast<std::uintptr_t>(indices));
    } else {
        cpu_indices = static_cast<const std::uint16_t *>(indices);
        auto *copy = static_cast<std::uint16_t *>(scratch(n * 2u, 16u));
        if (copy == nullptr) return;
        sceClibMemcpy(copy, cpu_indices, n * 2u);
        gpu_indices = copy;
    }
    // Client arrays need the vertex count: the largest index (only read when one is used).
    std::uint32_t vertex_count = 0u;
    for (const Attrib &a : g_attribs)
        if (a.enabled && a.buffer == 0u) {
            // Indices in a GPU buffer are read back from main memory (vglBufferData scratch).
            vertex_count = max_index(cpu_indices != nullptr ? cpu_indices : gpu_indices, n) + 1u;
            break;
        }
    draw(primitive(mode), gpu_indices, n, vertex_count);
}
void glDrawArrays(GLenum mode, GLint first, GLsizei count) {
    if (count <= 0 || first < 0) return;
    const auto n = static_cast<std::uint32_t>(count);
    auto *indices = static_cast<std::uint16_t *>(scratch(n * 2u, 16u));
    if (indices == nullptr) return;
    for (std::uint32_t i = 0; i < n; ++i) indices[i] = static_cast<std::uint16_t>(static_cast<std::uint32_t>(first) + i);
    draw(primitive(mode), indices, n, static_cast<std::uint32_t>(first) + n);
}

// ---------------------------------------------------------------- vitaGL-only paths of ge_gl.cpp, off here
GLboolean vglDrawDirect(vglDirectCache *, uint32_t, GLuint, GLuint, const SceGxmVertexAttribute *, uint16_t, GLsizei, const void *, const void *) {
    return GL_FALSE;
}
GLboolean vglGetProgramDirect(GLuint, const SceGxmProgram **, const SceGxmProgram **, const void **, uint32_t *, const void **, uint32_t *) {
    return GL_FALSE;
}
void vglEnableDrawProfile(GLboolean) {}
void vglGetDrawProfile(uint32_t *us) { std::memset(us, 0, 8u * sizeof(uint32_t)); }
int vglGetSceneStats(char *buf, int size) {
    if (size > 0) buf[0] = 0;
    return 0;
}

}  // extern "C"
