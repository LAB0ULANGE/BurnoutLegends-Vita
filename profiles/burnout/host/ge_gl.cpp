#include "core_load.hpp"
#include "ge_gl.hpp"
#include "ge_render.hpp"
#if defined(__vita__)
#include "alloc_stats.hpp"
#endif

#include "gl_api.hpp"

#include "burnout_bench.hpp"
#include "thread_sync.hpp"
#include "detached_thread.hpp"
#include "filters.hpp"
#include "texture_pack.hpp"
#include "car_records.hpp"
#include "gxm_mesh_draw.hpp"
#include "gl_shaders.hpp"
#include "perf_counters.hpp"
#include "overlay.hpp"
#include "third_party/stb_image.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#if defined(_MSC_VER)
#include <xmmintrin.h>
#endif
#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

#if defined(__vita__)
#include <psp2/kernel/clib.h>
#include <psp2/kernel/threadmgr.h>
#include <pthread.h>
#endif
#include <cstdio>

// File removal: on the Vita straight to sceIoRemove (newlib's remove() made
// the linker add a Thumb veneer to the import that vita-elf-create crashed
// on, 2026-11-15).
#if defined(__vita__)
#include <psp2/io/fcntl.h>
static inline int burnout_remove_file(const char *path) { return sceIoRemove(path); }
#else
static inline int burnout_remove_file(const char *path) { return std::remove(path); }
#endif

#if defined(BURNOUT_OWN_GXM)
namespace burnout::gxm {
// GL thread waits inside the own GXM renderer (gxm_gl.cpp), for the hitch lines.
std::string waits_text();
void waits_reset();
std::string waits_sum_text(double frames);
void set_draw_parts(std::uint64_t *parts);
// gxm52: a native mesh from its GPU buffers with the bound program (false:
// not drawn, the GL path draws it); attribs: `count` AttribSetup.
bool draw_mesh(MeshDraw &cache, GLuint vbo, GLuint ibo, const void *attribs, unsigned count, unsigned stride, unsigned index_count);
std::string mesh_direct_text();
}  // namespace burnout::gxm
#endif

namespace burnout::gl {

volatile std::uint32_t phase{};
volatile std::uint32_t phase_car{};
volatile std::uint32_t emulation_phase{};
// gxm71 (measurement): where the GL thread is, sampled like `phase`: 0 other
// ops and waits, 1 draw entry and cache lookup, 2 geometry probe, 3 bind or
// upload, 4 program and uniforms, 5 the GXM draw, 6 track section replay
// outside its draws, 7 native mesh draw, 8 GL path draw (attributes,
// uniforms, draw call), 9 copy into scratch memory (dynamic vertices).
volatile std::uint32_t gl_phase{};
double io_read_ms{}, io_read_max_ms{};
std::atomic<bool> hitch_armed{false};
std::atomic<bool> race_opened{false};

namespace {

// ---------------------------------------------------------------- shaders

using namespace burnout::gl::shaders;  // gl_shaders.hpp
// ---------------------------------------------------------------- state

struct RenderTarget {
    GLuint framebuffer{}, texture{}, depth{};
    int width{}, height{};
    bool dynamic{};  // screen-sized, drawn at the dynamic resolution
    int draw_q{};    // eighths it was last drawn at
    // Dynamic: one framebuffer and texture per level (g_scale, g_scale - 2, ...),
    // all created with the target and never recreated (a recreated target is
    // as slow as a full-size one on the Vita).
    GLuint level_framebuffer[4]{}, level_texture[4]{};
    GLint sampling[4]{-1, -1, -1, -1};
    // gl-97 tight regions: widest x (PSP pixels) the target's draws reach,
    // -1 none yet; the GPU processes only those columns (valid region).
    int region_x{-1};
};

struct Texture {
    GLuint name{};
    std::uint64_t hash{}, probe{};
    std::uint64_t checked_frame{UINT64_MAX};
    std::uint32_t address{}, bytes{};
    bool stale{true};  // VRAM texture: a block transfer may have rewritten it
    bool mipmapped{};  // uploaded with a generated mip chain
    std::uint8_t min_alpha{255u};  // lowest texel alpha of the upload
    std::uint32_t upload_mode{};   // g_probe_mode it was uploaded in
    bool foliage{};                // cut-out and mostly green (trees, bushes)
    float clear{};                 // fraction of texels with alpha <= 16
    GLint sampling[4]{-1, -1, -1, -1};
    std::uint32_t uploaded_w{}, uploaded_h{};  // size of the GL texture's level 0 (0: none yet)
    std::uint32_t rewrites{};      // uploads after a CPU or transfer write (a movie: every frame)
    std::uint64_t last_frame{};    // last frame it was bound in (unused ones are deleted)
    bool ever_changed{};           // T2b: its texels were seen changing once (then probed every frame)
    // Texture pack: the PNG matching the current contents and its decode.
    const std::string *pack_path{};
    std::shared_ptr<texture_pack::Pending> pack_pending;
};

// Uniforms are recorded by slot; the GL thread keeps the latest value of each
// and uploads to whichever program variant draws whatever it has not seen.
enum Slot : GLint {
    kWorld, kWorldView, kProjection, kViewport, kDepth, kTarget, kFog, kFormat, kTexgen, kUvScale, kTexMatrix,
    kShade, kLighting, kTexMap, kTexEnv, kEnvColor, kAlpha, kFogColor, kBlendFix, kAlphaOut, kColorTest, kColorMask,
    kBones, kSlotCount
};
constexpr const char *kSlotNames[kSlotCount]{
    "u_world", "u_world_view", "u_projection", "u_viewport", "u_depth", "u_target", "u_fog",
    "u_format", "u_texgen", "u_uvscale", "u_texmatrix", "u_shade", "u_lighting", "u_texmap",
    "u_texenv", "u_envcolor", "u_alpha", "u_fogcolor", "u_blendfix", "u_alphaout", "u_colortest", "u_colormask", "u_bones"};

struct Program {
    GLuint id{};
    GLint texture{};
    std::array<GLint, kSlotCount> slots{};             // locations, -1 when the variant does not use it
    std::array<std::uint32_t, kSlotCount> versions{};  // slot value versions last uploaded (GL thread)
#if defined(__vita__)
    // tex102 (own GXM path): the program's default uniform buffers as GXM
    // reads them, kept here and written straight into the draw's buffers
    // (no glUniform calls for direct draws). Offsets in bytes, -1: unused.
    struct Direct {
        bool tried{}, ok{};
        std::vector<std::uint8_t> vertex, fragment;
        std::array<std::int32_t, kSlotCount> vertex_at{}, fragment_at{};
        std::array<std::uint8_t, kSlotCount> vertex_half{}, fragment_half{};
        std::array<std::uint32_t, kSlotCount> versions{};
    };
    std::shared_ptr<Direct> direct;
#endif
};

std::array<std::uint32_t, 256> g_commands{};
std::array<float, 12> g_world{}, g_view{}, g_texgen{};
bool g_batch_world{};  // the pending batch's positions are in world space
std::array<float, 16> g_projection{};
std::uint32_t g_world_cursor{}, g_view_cursor{}, g_projection_cursor{}, g_texgen_cursor{};
std::uint32_t g_vertex_address{}, g_index_address{};
std::array<std::uint8_t, 1024> g_clut{};   // palette cached by LOAD_CLUT, as on the GE
std::uint64_t g_clut_hash{};
// Texture packs hash the palette as PPSSPP does: the last load's bytes plus
// the start offset, at most the largest load seen.
std::uint32_t g_clut_loaded{}, g_clut_max{};
// T1 (piste 2a0, 2026-11-14): a race frame has ~370 LOAD_CLUTs of ~1 KiB for
// ~100 palette addresses, each copied and hashed (~2.5 ms a frame on the
// Vita's decode core). A palette of the track or the cars (static memory,
// read in place like the static vertices) is copied and hashed once per
// frame and address; its other loads in the frame reuse that copy and hash.
// A palette the game rewrites is seen again from the next frame (the decode
// thread already reads that memory while the game runs on). g_clut is then
// filled only when something reads it (clut_now).
struct ClutEntry {
    std::uint32_t address{~0u}, bytes{};
    std::uint64_t hash{};
    std::uint64_t frame{~std::uint64_t{0}};
    std::array<std::uint8_t, 1024> data;
};
// 512 direct-mapped entries (an unordered_map lookup cost ~4 us a load on
// the Vita: 0.0.83-tex3); a collision simply reloads. 256 entries indexed by
// the address bits reused ~203 loads of ~370 (tex4) for ~100 palettes:
// 512, multiplicative (Fibonacci) index.
std::array<ClutEntry, 512> g_clut_cache;
const ClutEntry *g_clut_pending{};  // its bytes are g_clut's first ones, not copied yet
std::uint64_t g_tpl_clut_loads{};  // LOAD_CLUTs decoded (templates: did a run load one)
// ux0:data/burnout/clut_cache_ab.txt (PC: PSPRECOMP_BURNOUT_CLUT_CACHE_AB):
// off and on alternately, one 300-frame report each, to measure it.
// PSPRECOMP_BURNOUT_NO_CLUT_CACHE / ux0:data/burnout/no_clut_cache.txt: off.
int clut_cache_setting() {
#if defined(__vita__)
    if (std::FILE *f = std::fopen("ux0:data/burnout/clut_cache_ab.txt", "rb")) { std::fclose(f); return 2; }
    if (std::FILE *f = std::fopen("ux0:data/burnout/no_clut_cache.txt", "rb")) { std::fclose(f); return 0; }
#else
    if (std::getenv("PSPRECOMP_BURNOUT_CLUT_CACHE_AB") != nullptr) return 2;
    if (std::getenv("PSPRECOMP_BURNOUT_NO_CLUT_CACHE") != nullptr) return 0;
#endif
    return 1;
}
const int g_clut_cache_setting = clut_cache_setting();
// g_clut as the GE has it: the pending palette's bytes copied in.
void clut_now() {
    if (g_clut_pending == nullptr) return;
    std::memcpy(g_clut.data(), g_clut_pending->data.data(), g_clut_pending->bytes);
    g_clut_pending = nullptr;
}
// Pending batch: vertices in the PSP component formats (see BatchLayout),
// all of one vertex type.
// Scratch buffers that are always written after they grow: no zero fill.
template <typename T> struct UninitAllocator : std::allocator<T> {
    template <typename U> struct rebind { using other = UninitAllocator<U>; };
    UninitAllocator() = default;
    template <typename U> UninitAllocator(const UninitAllocator<U> &) noexcept {}
    template <typename U> void construct(U *p) noexcept { ::new (static_cast<void *>(p)) U; }
    template <typename U, typename... A> void construct(U *p, A &&...args) { ::new (static_cast<void *>(p)) U(std::forward<A>(args)...); }
};
template <typename T> using ScratchVector = std::vector<T, UninitAllocator<T>>;

ScratchVector<std::uint8_t> g_batch;
std::uint32_t g_batch_count{}, g_batch_vtype{};
// Lowest alpha the batch's vertices (or the material) can give, 0-255: with
// the bound texture's lowest alpha it tells when the alpha test cannot fail,
// and the shader then needs no discard (which on the Vita's PowerVR GPU
// turns off hidden surface removal: ~38 ms of GPU time a frame in a race).
std::uint32_t g_batch_min_alpha{255u};
std::uint32_t g_texture_min_alpha{255u};  // the texture bind_texture last bound
bool g_keep_discard{std::getenv("PSPRECOMP_BURNOUT_KEEP_DISCARD") != nullptr};
// Non-null: the batch vertices are read in place from the snapshot instead of
// g_batch (PSP layout already fits, see BatchLayout).
const std::uint8_t *g_batch_in_place{};
// Native meshes (2026-11-16, rendu natif : pièces de voitures et objets
// posés): a model's list of PRIMs (static, unindexed vertices) converted once
// into its own vertices and triangles, drawn from GPU buffers made once by the
// GL thread. No vertex copy, no PRIM decode, no vertex hash each frame.
struct NativeMesh {
    std::vector<std::uint8_t> vertices;  // the batch layout (padded)
    std::vector<std::uint16_t> indices;  // triangles
    GLuint vertex_buffer{}, index_buffer{};  // GL thread
#if defined(__vita__)
    vglDirectCache direct{};  // tex100: patched vertex program of the direct draw
#endif
    burnout::gxm::MeshDraw gxm_draw{};  // gxm52: own GXM direct draws (GL thread)
};
NativeMesh *g_mesh_play{};  // decode thread: the batch flush() is drawing is this mesh
// tex137 (native cars): the mesh drawn holds the PSP weights (8 bytes in
// front of its fields), skinned by the GPU with these bone columns (u_bones).
bool g_batch_skin{};
std::array<float, 18 * 4 * kCarGroupMax> g_skin_columns{};  // gxm7: up to kCarGroupMax batches' bones
std::uint32_t g_skin_vec4s{18u};  // the columns' length (vec4s)
ScratchVector<std::uint16_t> g_batch_indices;  // explicit indices (indexed, flat and sprite PRIMs)
// The batch's triangles as runs of two words: first vertex (or, kind 7, first
// explicit index) and count | kind << 24, kind being the PRIM type for lists,
// strips and fans of consecutive vertices. The GL thread expands them.
std::vector<std::uint32_t> g_batch_runs;
std::uint32_t g_batch_index_total{};
bool g_lighting_dirty{true};  // a lighting or material command changed since the last upload
bool g_lighting_has_color{};  // upload_vertex_state: the lighting uniforms were made for vertex colours
bool g_drawing{true};         // false while a frame is skipped
std::unordered_map<std::uint32_t, RenderTarget> g_targets;
std::unordered_map<std::uint64_t, Texture> g_textures;
// The last textures looked up (direct-mapped by key): most draws reuse one of
// a handful, and the map's hashing showed in the worker's profile. Elements
// of an unordered_map keep their address until erased (evict_textures
// clears this).
struct TextureSlot {
    std::uint64_t key{~std::uint64_t{0}};
    Texture *texture{};
};
// (T3, 2026-11-14: 256 slots cut the misses from ~161 to ~41 a frame but
// the lookup only from ~1.2 to ~1.1 ms a frame, below the 0.3 ms rule:
// kept at 32.)
std::array<TextureSlot, 32> g_texture_slots{};
std::uint64_t g_textures_evicted{};  // textures deleted so far (templates: their pointers stay valid until it moves)
// Texture audit (piste 2a0, 2026-11-14), PERF builds only: where the decode
// thread's texture binding time goes. Counts are exact; times are taken on
// the flush's 1-in-16 timed draws (g_tex_timed) and count 16 times.
#if defined(PERF_COUNTERS)
#define TEX_AUDIT(...) __VA_ARGS__
#else
#define TEX_AUDIT(...)
#endif
struct TextureAudit {
    std::uint64_t binds{}, target_binds{}, first_binds{}, slot_misses{};
    std::uint64_t probes{}, probe_bytes{}, full{}, full_bytes{};
    std::uint64_t full_unchanged_probe{}, full_unchanged_periodic{}, full_unchanged_rewritten{};
    std::uint64_t vram_rewrites{}, uploads{}, clut_loads{}, clut_bytes{};
    std::uint64_t invalidate_calls{}, invalidate_scanned{}, invalidate_marked{};
    std::uint64_t shared_addresses{}, max_keys_per_address{};
    std::uint64_t clut_same{}, clut_addresses{}, clut_reused{}, probes_static{}, probe_bytes_static{};
    double lookup_ms{}, check_ms{}, probe_ms{}, tail_ms{}, clut_ms{};
};
TextureAudit g_tex_audit;
bool g_tex_timed{};
std::unordered_map<std::uint32_t, std::uint32_t> g_tex_audit_keys;  // this frame: keys bound per address
std::unordered_map<std::uint32_t, std::uint32_t> g_tex_audit_cluts;  // this frame: LOAD_CLUTs per palette address
Texture &find_texture(std::uint64_t key) {
    TextureSlot &slot = g_texture_slots[(key ^ (key >> 29u) ^ (key >> 43u)) & 31u];
    if (slot.texture != nullptr && slot.key == key) return *slot.texture;
    TEX_AUDIT(++g_tex_audit.slot_misses;)
    Texture &texture = g_textures[key];
    slot = {key, &texture};
    return texture;
}
// Static sub-list templates (see StaticTemplate): set while one is recorded.
struct TemplateRecording;
TemplateRecording *g_tpl_recording{};
void tpl_note_matrix(GLint location, std::uint32_t data_offset);
void tpl_note_texture(std::uint64_t key, const GLint *sampling, bool target);
void tpl_note_bbox(std::uint32_t count, bool visible);
void tpl_note_use(int what);  // 0 lighting, 1 texgen, 2 inherited world
void tpl_note_world_write(bool start);  // 0x3A (start) / 0x3B
// Native track sections (see NativeChunk): set while one is converted.
bool g_native_recording{};
void native_piece_start();                                                       // at each BBOX
void native_note_palette(std::uint32_t clut, std::uint32_t bytes, bool cached);  // at each LOAD_CLUT
Program g_uber, g_present, g_present_sharp;  // GL thread (sharp: enlarged pictures)
Program g_photo_program;                    // set_photo: its alpha kept
Program g_present_fxaa;                      // anti-aliasing (Bonus menu), races only
bool g_antialias_lite{true};                 // its 5-tap light version (the default; FXAA proper cost the Vita 20-26 ms)
Program g_overlay;                           // our overlay (Bonus menu)
GLuint g_overlay_texture{};                  // its font atlas
std::atomic<bool> g_antialias{false};
bool g_trilinear{true};                      // every mip-mapped texture filtered trilinear
std::atomic<bool> g_frame_flat{true};        // the last frame drew no 3D (menus)
// Bonus filters (filters.hpp): while some are on, their generated program
// replaces g_present in the present pass (no other target or pass). The
// request comes from any thread; the GL thread builds it at the next present.
struct FilterProgram {
    Program program;
    GLint extent{-1}, pixels{-1}, time{-1}, speed{-1};
};
FilterProgram g_filter;
std::atomic<bool> g_hide_3d{false};  // set_hide_3d
std::atomic<bool> g_filters_suspended{false};  // a menu is up: the picture without the filters
std::atomic<float> g_car_speed{0.0f};  // mph, from the emulation thread
SyncMutex g_filter_mutex{"gl_filters"};
std::vector<int> g_filter_request;
std::atomic<std::uint32_t> g_filter_version{0};
std::uint32_t g_filter_built{0};  // GL thread
// The Bonus menu's postcard: the picture through other filters, drawn small
// in a box of the 960x544 screen (none when the request is empty).
FilterProgram g_card;
std::vector<int> g_card_request;
// The presented picture's size: the Vita's screen; the PC build may make it
// larger (set_present_size), its window then shows it scaled.
int g_screen_w = 960, g_screen_h = 544;
float g_card_box[5]{};  // centre x, y (from the top), width, height, angle (radians)
// The postcard's photo: the race beside the menu, taken once when asked (a
// still picture, kept for the main menu's Bonus rows too).
std::atomic<bool> g_snapshot_request{false};
// Ready-made postcards (one picture per filter, <dir>/<filter id>.jpg, made
// on the PC by make_postcards): shown as they are, no program to build.
std::string g_postcard_dir;  // empty: none
// A picture over the screen (set_photo): the Signature Takedown photo on the
// awards screen. Path empty: none. Box as g_card_box, then alpha.
std::string g_photo_path, g_photo_loaded_path;
float g_photo_box[5]{};
GLuint g_photo_texture{};
// The title logo over the title movie (set_title_logo): x centre, y top, width.
std::string g_logo_path, g_logo_loaded_path;
float g_logo_box[5]{};
GLuint g_logo_texture{};
float g_logo_aspect{0.25f};
// Pictures over the screen (set_picture, the Bonus 2.0 pages): a few slots,
// each a PNG or JPG in a box (centre x, y, width, height in PSP pixels,
// angle), loaded when its path changes; path empty: none.
struct Picture {
    std::string path, loaded;
    float box[5]{};
    GLuint texture{};
};
constexpr int kPictures = 4;
Picture g_pictures[kPictures];
GLuint g_card_image{};       // the postcard shown, 0: none (the photo through g_card)
std::vector<std::pair<std::string, GLuint>> g_card_images;  // loaded, most recent first
// PC: make the postcards from this picture at the next capture.
std::string g_make_postcards_from, g_make_postcards_to;
GLuint g_snapshot_texture{}, g_snapshot_fbo{};
constexpr int kSnapshotW = 512, kSnapshotH = 256;
std::uint32_t g_card_built{0};  // GL thread
std::vector<GLuint> g_framebuffer_texture;   // GL thread: colour texture id of each framebuffer id
std::vector<std::uint32_t> g_framebuffer_psp_width;  // GL thread: its width in PSP pixels
#if defined(__vita__)
GLuint g_vertex_buffer{}, g_index_buffer{};  // wrap per-draw scratch memory (vglBufferData)
#endif
Stats g_stats;
// gxm64 (measurement, quality not kept): what core 1's reads of the game's
// memory cost the game on core 0. ux0:data/burnout/read_cut_ab.txt holding
// 1: no texture probes, 2: palettes not copied again (kept from an earlier
// frame), every other 300-frame window (PC: PSPRECOMP_BURNOUT_READ_CUT_AB=N).
const int g_read_cut = [] {
#if defined(__vita__)
    if (std::FILE *f = std::fopen("ux0:data/burnout/read_cut_ab.txt", "rb")) {
        int v = 0;
        if (std::fscanf(f, "%d", &v) != 1) v = 0;
        std::fclose(f);
        return v;
    }
    return 0;
#else
    const char *v = std::getenv("PSPRECOMP_BURNOUT_READ_CUT_AB");
    return v != nullptr ? std::atoi(v) : 0;
#endif
}();
bool read_cut_now(int what) { return g_read_cut == what && ((g_stats.frames / 300u) & 1u) != 0u; }
psprecomp::GuestMemory *g_memory{};

// What the GPU is asked to do, for the "gpu:" trace line every 300 frames
// (decode thread). Each framebuffer switch ends a GXM scene, which on the
// tiled SGX stores the target and later reloads it.
struct TargetUse {
    std::uint64_t draws{}, binds{}, sampled{}, blended{}, through{};
    int width{};
};
struct GpuCounters {
    std::uint64_t switches{}, draws{}, blended{}, discards{}, discards_dropped{}, alpha_blended{}, through{}, samples{}, textured{}, mipmapped{}, minmip{}, skinned{}, weights{}, copied{}, skin_calls{}, skin_hits{};
    double skin_ms{};
    std::unordered_map<std::uint32_t, TargetUse> targets;  // by target key
} g_gpu;
std::uint64_t g_gpu_generation{};  // g_gpu reset (its targets map anew)
// Scale of each render target as created (decode thread): the screen-sized
// ones at the render scale, narrower ones optionally at 1x (offscreen_1x).
bool g_offscreen_1x{};
// Dynamic resolution (decode thread): the screen-sized targets are allocated
// at the render scale and drawn at g_dynamic_q eighths, lowered while the GPU
// makes the GL thread wait at present, raised again once it no longer does.
bool g_dynamic_resolution{std::getenv("PSPRECOMP_BURNOUT_DYNAMIC_RES") != nullptr};
int g_dynamic_min{12};
int g_dynamic_q{0};  // 0 until the first frame: the render scale
std::uint32_t g_frame_3d_draws{};  // draws not in through mode in the frame being recorded
bool g_lazy_levels{false};
bool g_effect_1x{false};  // gl-95 test: effect buffer 110000 at 1x
// gl-97: scenes on a target only process the columns its draws reach (the
// bloom buffer 110000 is 512 wide and drawn in its 128x128 corner; each full
// 1024x544 scene cost the Vita's GPU ~13 ms at 960x544). Patched vitaGL.
bool g_tight_regions{std::getenv("PSPRECOMP_BURNOUT_TIGHT_REGIONS") != nullptr};
// gl-89: one target per screen buffer at the render scale; a lower level is
// drawn in its lower-left part and the Vita's GPU told to process only the
// tiles there (patched vitaGL: vglSetFramebufferValidRegion).
bool g_valid_region{std::getenv("PSPRECOMP_BURNOUT_VALID_REGION") != nullptr};
bool g_only_current_level{std::getenv("PSPRECOMP_BURNOUT_ONLY_LEVEL") != nullptr};  // dynamic levels not cleared at creation
int g_dynamic_pin{0};  // test: this level always (no recreation), 0: by GPU load
bool g_stencil_ab{};
// GPU probe (diagnostic): every 600 frames the alpha-tested textured draws
// change, so one log tells what their GPU time depends on: 0 normal, 1 the
// original alpha test (normal is the fast one), 2 nearest filtering, 3 each drawn as two draws, 4 no
// depth writes, 5 cut-outs merged (world applied as decoded). (gl-64 probed scissor 1/16, no discard, untextured; gl-66
// texture formats; gl-67 alpha test as blending.)
bool g_gpu_probe{};
// gl-90 GPU probe on every draw, 600 frames per mode: 0 normal, 1 scissored to
// a 32x32 corner (pixel work gone, geometry and scenes kept), 2 a 1x1 white
// texture (no texture fetch cost), 3 blending off.
bool g_all_probe{std::getenv("PSPRECOMP_BURNOUT_ALL_PROBE") != nullptr};
std::atomic<std::uint32_t> g_all_probe_mode{0u};
GLint g_probe_scissor[4]{0, 0, 4096, 4096};
GLuint g_probe_white{};
// Second set (g_probe_set 2), gl-92: modes alternate 0 normal / 1 no draws
// at all. (gl-91 also had 2 no effect-buffer draws: as normal; 3 present
// without its quad: crashed the Vita.)
int g_probe_set{1};
GLuint g_probe_fb{};                 // framebuffer id bound on the GL thread
std::vector<std::uint8_t> g_probe_effect;  // by framebuffer id: an effect buffer
// Third set (g_probe_set 3), gl-93: 0 normal, 1 first triangle of each draw
// only (state and draw calls kept, geometry gone), 2 viewport 1x1 (every
// vertex shaded, the triangles binned into one tile), 3 normal.
GLint g_probe_viewport[2]{960, 544};
// Test F: deferred cut-outs (drawn after the opaque scenery) blend with a 0/1 alpha instead of discarding.
bool g_blend_deferred_cutouts{std::getenv("PSPRECOMP_BURNOUT_BLEND_DEFERRED") != nullptr};
// Test: cut-out draws (alpha-tested, not blended: trees, hedges, fences) are not drawn.
bool g_no_cutouts{std::getenv("PSPRECOMP_BURNOUT_NO_CUTOUTS") != nullptr};
bool g_draw_is_cutout{};
bool g_texture_foliage{};
// Transparency probe (2026-11-17, foliage_probe.txt / PSPRECOMP_BURNOUT_FOLIAGE_PROBE):
// windows of 300 frames cycle 0 normal, 1 no foliage cut-outs, 2 no cut-outs at
// all (alpha-tested, not blended), 3 no blended 3D draws (HUD kept). Native
// track, meshes and templates are off so every draw goes through the batch.
bool g_foliage_probe{std::getenv("PSPRECOMP_BURNOUT_FOLIAGE_PROBE") != nullptr};
std::atomic<std::uint32_t> g_foliage_probe_mode{0u};
// Far foliage thinning (gl-77): foliage PRIMs (cut-out, green textures in
// VRAM) farther than g_thin_near from the camera are partly left out, more
// of them past g_thin_far, chosen by vertex address so the same trees stay.
bool g_thin_foliage{std::getenv("PSPRECOMP_BURNOUT_THIN_FOLIAGE") != nullptr};
float g_thin_near{std::getenv("PSPRECOMP_BURNOUT_THIN_NEAR") != nullptr ? static_cast<float>(std::atof(std::getenv("PSPRECOMP_BURNOUT_THIN_NEAR"))) : 120.0f};
float g_thin_far{std::getenv("PSPRECOMP_BURNOUT_THIN_FAR") != nullptr ? static_cast<float>(std::atof(std::getenv("PSPRECOMP_BURNOUT_THIN_FAR"))) : 240.0f};
std::unordered_set<std::uint32_t> g_foliage_addresses;  // decode thread
std::uint64_t g_thinned_prims{}, g_thinned_vertices{};
float g_texture_clear{};  // the texture bind_texture last bound is foliage
// Cut-out textures not drawn (trees): guest addresses; PC: PSPRECOMP_BURNOUT_SKIP_TEX=a,b,...
std::vector<std::uint32_t> g_skipped_cutouts = [] {
    std::vector<std::uint32_t> list;
    if (const char *v = std::getenv("PSPRECOMP_BURNOUT_SKIP_TEX")) {
        for (const char *at = v; *at != 0;) {
            char *end = nullptr;
            list.push_back(static_cast<std::uint32_t>(std::strtoul(at, &end, 16)) & 0x0FFFFFFFu);
            if (end == at) break;
            at = *end == ',' ? end + 1 : end;
        }
    }
    return list;
}();
// Opaque alpha-tested draws as 0/1-alpha blending (no discard).
bool g_alpha_blend_test{std::getenv("PSPRECOMP_BURNOUT_ALPHA_BLEND_TEST") != nullptr};
std::atomic<std::uint32_t> g_probe_mode{0u};
// The alpha test as one compare of the unrounded alpha, before fog (exact
// for GREATER / GEQUAL; PC captures identical but 2 pixels off by one in green).
bool g_fast_alpha_test{std::getenv("PSPRECOMP_BURNOUT_SLOW_ALPHA_TEST") == nullptr};
std::uint32_t probe_key(std::uint32_t key) noexcept {
    // Probe mode 1: the original alpha test.
    const std::uint32_t func = key >> 18u & 7u;
    const bool fast = g_fast_alpha_test != (g_probe_mode.load(std::memory_order_relaxed) == 1u);
    if (fast && (key >> 17u & 1u) != 0u && (key >> 26u & 1u) == 0u && (func == 6u || func == 7u)) key |= 1u << 27u;
    return key;
}
bool g_mipmaps{std::getenv("PSPRECOMP_BURNOUT_NO_MIPMAPS") == nullptr};
// Stencil A/B diagnostic: 0 full, 1 minimal, 2 off, rotating every 600 frames.
std::uint32_t stencil_mode() noexcept { return g_stencil_ab ? static_cast<std::uint32_t>((g_stats.frames / 600u) % 3u) : 0u; }

std::uint32_t cmd(std::uint32_t index) noexcept { return g_commands[index] & 0x00FFFFFFu; }
float float24(std::uint32_t data) noexcept { return std::bit_cast<float>(data << 8u); }

// Test: variant fragment shaders at medium precision (half floats on the SGX).
bool g_fragment_mediump{};

// Compiled shaders kept on the memory card (2026-11-11, from the THUG Vita
// port, Code/Gfx/Vita/p_shader_decor.cpp:95-170, COMPARAISON_THUG.md #5):
// each variant cost the Vita's shader compiler 0.5-2.5 s, 62 of them at every
// launch (0.0.74's log). The program is still linked at each launch (whole
// linked programs loaded with glProgramBinary crashed the Vita in
// 0.0.10-0.0.16). vitaGL's default mode (VGL_MODE_POSTPONED) compiles the two
// shaders only in glLinkProgram, translating them as a pair (their varyings
// matched): 0.0.80b/c read a shader back right after glCompileShader, before
// it existed, and crashed at launch. Now the pair is read back after the link
// and kept in one file (vertex size, vertex, fragment) under a hash of both
// sources and of the vitaGL build; both shaders load together or not at all.
// Empty: none.
std::string g_gxp_cache;

#if defined(__vita__)
std::string gxp_pair_path(const std::string &defines, const char *vertex, const char *fragment) {
    std::uint64_t hash = 0xCBF29CE484222325ull;
    const auto mix = [&hash](const std::string &text) {
        for (const char c : text) hash = (hash ^ static_cast<std::uint8_t>(c)) * 0x100000001B3ull;
        hash = (hash ^ 0xFFu) * 0x100000001B3ull;
    };
#if defined(BURNOUT_OWN_GXM)
    mix("own-gxm pair-1");  // our GXP (gxm_gl.cpp), never vitaGL's
#else
    mix("vitagl-2bdbe89 pair-2");
#endif
    mix(g_fragment_mediump ? "mediump" : "highp");
    mix(defines);
    mix(vertex);
    mix(fragment);
    char name[40];
    std::snprintf(name, sizeof(name), "/%016llx.gxp", static_cast<unsigned long long>(hash));
    return g_gxp_cache + name;
}
std::vector<std::uint8_t> &gxp_buffer() {
    static std::vector<std::uint8_t> buffer(512u * 1024u);
    return buffer;
}
bool gxp_load_pair(const std::string &path, GLuint &vs, GLuint &fs) {
    std::FILE *file = std::fopen(path.c_str(), "rb");
    bool shipped = false;
#if defined(BURNOUT_OWN_GXM)
    // Not compiled on this console yet: the pair shipped in the VPK
    // (app0:shd, the shader_variants list compiled once and copied there),
    // so a fresh install neither waits at launch nor freezes mid-race.
    if (file == nullptr) {
        const std::size_t slash = path.find_last_of('/');
        file = std::fopen(("app0:shd" + path.substr(slash == std::string::npos ? 0u : slash)).c_str(), "rb");
        shipped = file != nullptr;
    }
#endif
    if (file == nullptr) return false;
    std::vector<std::uint8_t> &buffer = gxp_buffer();
    const std::size_t n = std::fread(buffer.data(), 1, buffer.size(), file);
    std::fclose(file);
    std::uint32_t first = 0u;
    if (n >= 4u) std::memcpy(&first, buffer.data(), 4u);
    // Each part: at least a matrix count and a GXP header.
    if (n >= buffer.size() || n < 4u + 128u || first < 64u || first > n - 4u - 64u) {
        if (!shipped) burnout_remove_file(path.c_str());
        return false;
    }
    vs = glCreateShader(GL_VERTEX_SHADER);
    glShaderBinary(1, &vs, 0, buffer.data() + 4u, static_cast<GLsizei>(first));
    fs = glCreateShader(GL_FRAGMENT_SHADER);
    glShaderBinary(1, &fs, 0, buffer.data() + 4u + first, static_cast<GLsizei>(n - 4u - first));
    return true;
}
void gxp_store_pair(const std::string &path, GLuint vs, GLuint fs) {
    std::vector<std::uint8_t> &buffer = gxp_buffer();
    const std::size_t half = (buffer.size() - 4u) / 2u;
    GLsizei a = 0, b = 0;
    // vitaGL writes the whole shader whatever the size given: each half
    // (256 KiB) is far above a GXP shader's few KiB.
    vglGetShaderBinary(vs, static_cast<GLsizei>(half), &a, buffer.data() + 4u);
    if (a <= 0 || static_cast<std::size_t>(a) > half) return;
    vglGetShaderBinary(fs, static_cast<GLsizei>(half), &b, buffer.data() + 4u + a);
    if (b <= 0 || static_cast<std::size_t>(b) > half) return;
    const std::uint32_t first = static_cast<std::uint32_t>(a);
    std::memcpy(buffer.data(), &first, 4u);
    const std::size_t total = 4u + static_cast<std::size_t>(a) + static_cast<std::size_t>(b);
    const std::string partial = path + ".part";
    if (std::FILE *file = std::fopen(partial.c_str(), "wb")) {
        const bool written = std::fwrite(buffer.data(), 1, total, file) == total;
        if (std::fclose(file) == 0 && written) std::rename(partial.c_str(), path.c_str());
        else burnout_remove_file(partial.c_str());
    }
}
#endif

GLuint compile(GLenum type, const std::string &defines, const char *source, std::string &error) {
#if defined(__vita__)
    const bool mediump = g_fragment_mediump && type == GL_FRAGMENT_SHADER && !defines.empty();
    const std::string text = (mediump ? std::string("precision mediump float;\n") : std::string()) + defines + source;
#else
    const std::string text = "#version 120\n" + defines + source;
#endif
    const char *sources[1]{text.c_str()};
    const GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, sources, nullptr);
    glCompileShader(shader);
    GLint ok = 0;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[2048]{};
        glGetShaderInfoLog(shader, sizeof(log), nullptr, log);
        error = std::string("shader compile failed: ") + log;
        return 0u;
    }
    return shader;
}

std::string g_shader_cache;  // directory, empty: no cache
// The Bonus filters' programs, always cached (0.0.9: 0.4-1.1 s to build one
// on the Vita, each time a filter is first shown). Their key does not hold
// the build date: they are built once, whatever the build (a binary that does
// not load is built again).
std::string g_filter_shader_cache;
bool g_cached_memory{};

void bind_attributes(GLuint id, bool present) {
    glBindAttribLocation(id, 0, "a_position");
    glBindAttribLocation(id, 1, "a_texcoord");
    if (!present) {
        glBindAttribLocation(id, 2, "a_color");
        glBindAttribLocation(id, 3, "a_normal");
        glBindAttribLocation(id, 4, "a_weights0");  // SKIN variants (native car bone batches)
        glBindAttribLocation(id, 5, "a_weights1");
    }
}

bool find_uniforms(Program &program, bool present, std::string &error) {
    GLint ok = 0;
    glGetProgramiv(program.id, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[2048]{};
        glGetProgramInfoLog(program.id, sizeof(log), nullptr, log);
        error = std::string("program link failed: ") + log;
        return false;
    }
    const auto u = [&](const char *name) { return glGetUniformLocation(program.id, name); };
    program.texture = u("u_texture");
    if (present) return true;
    for (int i = 0; i < kSlotCount; ++i) program.slots[i] = u(kSlotNames[i]);
    return true;
}

#if defined(__vita__)
// Program binaries (vitaGL's glGetProgramBinary format) named by a hash of
// the sources and defines, so a changed shader never loads a stale one.
// vitaGL does not bound the copy, hence the large buffer.
constexpr std::size_t kProgramBinaryMax = 1u << 20u;

std::string cache_path(const std::string &directory, const char *vertex, const char *fragment, const std::string &defines, const char *stamp) {
    std::uint64_t hash = 0xCBF29CE484222325ull;
    for (const std::string &part : {std::string(vertex), std::string(fragment), defines, std::string(stamp)})
        for (const char c : part) hash = (hash ^ static_cast<std::uint8_t>(c)) * 0x100000001B3ull;
    char name[32];
    std::snprintf(name, sizeof(name), "/%016llx.bin", static_cast<unsigned long long>(hash));
    return directory + name;
}

bool load_cached(Program &program, const std::string &path, bool present) {
    std::FILE *file = std::fopen(path.c_str(), "rb");
    if (file == nullptr) return false;
    std::vector<std::uint8_t> binary;
    std::uint8_t chunk[16384];
    for (std::size_t n; (n = std::fread(chunk, 1, sizeof(chunk), file)) > 0u;) binary.insert(binary.end(), chunk, chunk + n);
    std::fclose(file);
    if (binary.size() < 64u) return false;
    program.id = glCreateProgram();
    bind_attributes(program.id, present);
    glProgramBinary(program.id, 0, binary.data(), static_cast<GLsizei>(binary.size()));
    std::string error;
    if (find_uniforms(program, present, error)) return true;
    trace(("cached program unusable, compiling it again: " + error).c_str());
    glDeleteProgram(program.id);
    program = {};
    burnout_remove_file(path.c_str());
    return false;
}

void store_cached(const Program &program, const std::string &path) {
    static std::vector<std::uint8_t> binary(kProgramBinaryMax);
    GLsizei length = 0;
    GLenum format = 0;
    glGetProgramBinary(program.id, static_cast<GLsizei>(binary.size()), &length, &format, binary.data());
    if (length <= 0 || static_cast<std::size_t>(length) > binary.size()) return;
    const std::string partial = path + ".part";
    std::FILE *file = std::fopen(partial.c_str(), "wb");
    if (file == nullptr) return;
    const bool written = std::fwrite(binary.data(), 1, static_cast<std::size_t>(length), file) == static_cast<std::size_t>(length);
    if (std::fclose(file) == 0 && written) std::rename(partial.c_str(), path.c_str());
    else burnout_remove_file(partial.c_str());
}
#endif

bool link(Program &program, const char *vertex, const char *fragment, bool present, std::string &error,
          const std::string &defines = {}, bool filter = false) {
#if defined(__vita__)
    // The build date stands for the vitaGL and shader compiler it was linked
    // with: a newer build never loads an older binary (filters: see above).
#if defined(BURNOUT_OWN_GXM)
    // Whole programs are not kept by the own GXM renderer (vitaGL's files
    // there are not ours): the GXP pair cache below only.
    const std::string directory;
#else
    const std::string &directory = filter ? g_filter_shader_cache : g_shader_cache;
#endif
    const std::string cached = directory.empty() ? std::string()
                                                 : cache_path(directory, vertex, fragment, defines, filter ? "filters-1" : __DATE__ __TIME__);
    if (!cached.empty() && load_cached(program, cached, present)) return true;
#endif
    GLuint vs = 0u, fs = 0u;
#if defined(__vita__)
    const std::string pair = g_gxp_cache.empty() ? std::string() : gxp_pair_path(defines, vertex, fragment);
    const bool kept = !pair.empty() && gxp_load_pair(pair, vs, fs);
#else
    const bool kept = false;
#endif
    if (!kept) {
        vs = compile(GL_VERTEX_SHADER, defines, vertex, error);
        if (vs == 0u) return false;
        fs = compile(GL_FRAGMENT_SHADER, defines, fragment, error);
        if (fs == 0u) return false;
    }
    program.id = glCreateProgram();
    glAttachShader(program.id, vs);
    glAttachShader(program.id, fs);
    bind_attributes(program.id, present);
    glLinkProgram(program.id);
    if (!find_uniforms(program, present, error)) {
#if defined(__vita__)
        if (!kept) return false;
        // Kept shaders that do not link: deleted, compiled from source.
        trace(("kept shaders unusable, compiled again: " + error).c_str());
        burnout_remove_file(pair.c_str());
        glDeleteProgram(program.id);
        program = {};
        const std::string saved = g_gxp_cache;
        g_gxp_cache.clear();
        const bool ok = link(program, vertex, fragment, present, error, defines, filter);
        g_gxp_cache = saved;
        return ok;
#else
        return false;
#endif
    }
#if defined(__vita__)
    if (!pair.empty() && !kept) gxp_store_pair(pair, vs, fs);
#endif
#if defined(__vita__)
    if (!cached.empty()) store_cached(program, cached);
#endif
    return true;
}

// ---------------------------------------------------------------- GL thread
//
// The draw path runs on the decode thread and only records GL work into a
// Frame; the GL thread, which owns the context, replays it. Translating the
// GE commands and submitting to vitaGL then run on two cores at once.
// Textures and render targets are named by ids the decode thread assigns;
// the GL thread creates the objects on first use.

enum class Op : std::uint32_t {
    Enable, Disable, BlendFunc, BlendEquation, DepthFunc, DepthMask, ColorMask, FrontFace, Scissor, Viewport,
    UseProgram, BindFramebuffer, BindTexture, TexParameter, TexImage, TexImageP8, Uniform4, UniformMatrix, Draw, CreateTarget,
    Present, Capture, StencilFunc, StencilOp, StencilMask, Prepass, ValidRegion, DeleteTexture, TexImageIndexed,
    RotateTexture, PlayNative, FreeMesh
};

// tex103 (own engine, third brick): the GL state the replay last set, so an
// op asking for the value already there makes no GL call (the native
// sections send each piece's whole state: ~1,000 of ~1,500 state ops a frame
// repeated the last value). Forgotten (gl_state_forget) where anything else
// sets GL state: a new frame, a framebuffer bind, targets, overlays, captures.
// On by default; Vita no_state_filter.txt off, state_filter_ab.txt
// alternating per 300 frames; PC PSPRECOMP_BURNOUT_STATE_FILTER=0 off.
enum ShadowSlot : unsigned {
    kShadowBlend = 0, kShadowBlendEq = 2, kShadowDepthFunc = 3, kShadowDepthMask = 4, kShadowColor = 5, kShadowFront = 7,
    kShadowScissor = 8, kShadowStencilFunc = 12, kShadowStencilOp = 15, kShadowStencilMask = 18, kShadowCaps = 19, kShadowWords = 27
};
struct GlShadow {
    std::uint32_t known{};  // bit per slot start
    std::uint32_t v[kShadowWords]{};
};
GlShadow g_shadow;
std::uint64_t g_state_skipped{};  // GL thread, for the log
extern std::uint64_t g_geometry_frame;
const int g_state_filter = [] {
#if defined(__vita__)
    if (std::FILE *f = std::fopen("ux0:data/burnout/state_filter_ab.txt", "rb")) { std::fclose(f); return 2; }
    if (std::FILE *f = std::fopen("ux0:data/burnout/no_state_filter.txt", "rb")) { std::fclose(f); return 0; }
    return 1;
#else
    const char *e = std::getenv("PSPRECOMP_BURNOUT_STATE_FILTER");
    return e != nullptr && e[0] == '0' ? 0 : e != nullptr && e[0] == '2' ? 2 : 1;
#endif
}();
inline void gl_state_forget() { g_shadow.known = 0u; }
// True: the values are already set (skip the GL call). The shadow is kept
// even when the filter is off (A/B), so turning it on finds it current.
inline bool gl_state_same(unsigned slot, const std::uint32_t *values, unsigned n) {
    bool same = (g_shadow.known >> slot & 1u) != 0u;
    for (unsigned i = 0; i < n; ++i) {
        if (g_shadow.v[slot + i] != values[i]) same = false;
        g_shadow.v[slot + i] = values[i];
    }
    g_shadow.known |= 1u << slot;
    if (!same || g_state_filter == 0 || (g_state_filter == 2 && ((g_geometry_frame / 300u) & 1u) == 0u)) return false;
    ++g_state_skipped;
    return true;
}
// Enable/Disable: the capabilities the replay sets (others always called).
inline bool gl_cap_same(GLenum cap, bool on) {
    unsigned i;
    switch (cap) {
    case GL_BLEND: i = 0; break;
    case GL_DEPTH_TEST: i = 1; break;
    case GL_STENCIL_TEST: i = 2; break;
    case GL_CULL_FACE: i = 3; break;
    case GL_SCISSOR_TEST: i = 4; break;
    default: return false;
    }
    const std::uint32_t value = on ? 1u : 0u;
    return gl_state_same(kShadowCaps + i, &value, 1u);
}

// Cut-out depth prepass (gl-72): an opaque alpha-tested textured draw that
// writes depth is drawn twice: first depth only, with the alpha test's
// discard, then in colour without discard where the depth is EQUAL. On the
// Vita's PowerVR the costly punch-through pass then writes no colour, and the
// colour pass gets hidden surface removal back.
bool g_cutout_prepass{std::getenv("PSPRECOMP_BURNOUT_PREPASS") != nullptr};
bool g_prepass_eligible{};  // decode thread: the draw being recorded qualifies
std::uint64_t g_prepassed{};  // decode thread: such draws, for the gpu line

// One vertex attribute of a Draw: an array in the batch, or a constant.
struct AttribSetup {
    std::int32_t size{};  // 0: constant
    GLenum type{};
    std::uint32_t normalized{}, offset{};
    float constant[4]{};
};

struct Frame {
    std::vector<std::uint32_t> ops;
    std::vector<std::uint8_t> data;                 // payloads, 8-byte aligned
    std::vector<std::vector<std::uint8_t>> blobs;   // texture images
    std::vector<Snapshot> snapshots;                // in-place vertices point into these
    std::vector<std::function<void(std::vector<std::uint8_t> &)>> captures;
};

Frame g_frame;  // being recorded by the decode thread
// tex107 (native cars, first brick): the game's dessin_sous_objet, native on
// core 0, puts a NOP carrying kCarMarker before each car sub-object. Until
// its model is played, its texture and the model's vertices are model data:
// not hashed again within kCarTrustFrames of their last check (core 1 reads
// less of the game's memory, so core 0 runs faster).
constexpr std::uint32_t kCarMarker = 0xCA7001u;
constexpr std::uint64_t kCarTrustFrames = 30u;
bool g_car_trust{};  // decode thread
std::uint64_t g_car_markers{}, g_car_tex_trusted{}, g_car_mesh_trusted{};  // decode thread, for the log
std::uint64_t g_rec_bytes[6]{}, g_rec_frames{};  // decode thread: recorded frame sizes (submit_frame)

// Cut-outs after the opaque scenery (reorder test): an alpha-tested opaque
// draw is recorded, with all its state, into g_deferred_ops, which joins the
// frame at the next draw that cannot move ahead of it (blending, no depth
// test, stencil, another target...). The opaque draws in between then reach
// the GPU first, so the punch-through ones behind them are rejected early.
bool g_reorder_cutouts{std::getenv("PSPRECOMP_BURNOUT_REORDER") != nullptr};
bool g_recording_deferred{};
std::vector<std::uint32_t> g_deferred_ops;
std::vector<GLint *> g_deferred_sampling;  // sampler caches the deferred ops set
GLuint g_deferred_target{};
std::uint64_t g_deferred_draws{}, g_deferred_splices{};

void record(Op op, std::initializer_list<std::uint32_t> args = {}) {
    std::vector<std::uint32_t> &ops = g_recording_deferred ? g_deferred_ops : g_frame.ops;
    ops.push_back(static_cast<std::uint32_t>(op));
    ops.insert(ops.end(), args.begin(), args.end());
}

std::uint32_t record_data(const void *bytes, std::size_t size) {
    // Appended rather than resized: no zero fill before the copy.
    std::vector<std::uint8_t> &data = g_frame.data;
    static constexpr std::uint8_t kPadding[8]{};
    data.insert(data.end(), kPadding, kPadding + ((8u - (data.size() & 7u)) & 7u));
    const std::size_t at = data.size();
    const auto *first = static_cast<const std::uint8_t *>(bytes);
    data.insert(data.end(), first, first + size);
    return static_cast<std::uint32_t>(at);
}

std::uint32_t float_bits(float value) { return std::bit_cast<std::uint32_t>(value); }

GLuint g_next_texture_id{1u}, g_next_framebuffer_id{1u};

// GL state of the draw path, so unchanged state is not sent again (vitaGL
// does work on every call). present(), capture() and render target
// creation change state behind it and call forget_state().
struct GlState {
    GLuint framebuffer{~0u}, program{~0u}, texture{~0u};
    int viewport_w{-1}, viewport_h{-1};
    int scissor[4]{-1, -1, -1, -1};
    int blend{-1}, depth_test{-1}, cull{-1}, scissor_test{-1};
    GLenum blend_src{}, blend_dst{}, blend_equation{}, depth_func{}, front_face{};
    int depth_mask{-1}, color_mask{-1};
    int stencil_test{-1};
    std::uint32_t stencil_func[3]{~0u, ~0u, ~0u}, stencil_op[3]{~0u, ~0u, ~0u}, stencil_mask{~0u};
} g_state;

void forget_state() { g_state = GlState{}; }

void set_capability(GLenum cap, int &cached, bool on) {
    if (cached == static_cast<int>(on)) return;
    cached = on ? 1 : 0;
    record(on ? Op::Enable : Op::Disable, {cap});
}

void set_blend_func(GLenum src, GLenum dst) {
    if (g_state.blend_src == src && g_state.blend_dst == dst) return;
    g_state.blend_src = src;
    g_state.blend_dst = dst;
    record(Op::BlendFunc, {src, dst});
}

void set_blend_equation(GLenum equation) {
    if (g_state.blend_equation == equation) return;
    g_state.blend_equation = equation;
    record(Op::BlendEquation, {equation});
}

void set_depth(GLenum func, bool write) {
    if (g_state.depth_func != func) {
        g_state.depth_func = func;
        record(Op::DepthFunc, {func});
    }
    if (g_state.depth_mask != static_cast<int>(write)) {
        g_state.depth_mask = write ? 1 : 0;
        record(Op::DepthMask, {write ? 1u : 0u});
    }
}

void set_stencil(GLenum func, std::uint32_t ref, std::uint32_t mask, GLenum fail, GLenum depth_fail, GLenum pass,
                 std::uint32_t write_mask) {
    const std::uint32_t f[3]{func, ref, mask}, o[3]{fail, depth_fail, pass};
    if (std::memcmp(f, g_state.stencil_func, sizeof(f)) != 0) {
        std::memcpy(g_state.stencil_func, f, sizeof(f));
        record(Op::StencilFunc, {func, ref, mask});
    }
    if (std::memcmp(o, g_state.stencil_op, sizeof(o)) != 0) {
        std::memcpy(g_state.stencil_op, o, sizeof(o));
        record(Op::StencilOp, {fail, depth_fail, pass});
    }
    if (g_state.stencil_mask != write_mask) {
        g_state.stencil_mask = write_mask;
        record(Op::StencilMask, {write_mask});
    }
}

GLenum stencil_op(std::uint32_t op) noexcept {
    static constexpr GLenum table[8]{GL_KEEP, GL_ZERO, GL_REPLACE, GL_INVERT, GL_INCR, GL_DECR, GL_KEEP, GL_KEEP};
    return table[op & 7u];
}

void set_color_mask(bool rgb, bool alpha) {
    const int mask = (rgb ? 1 : 0) | (alpha ? 2 : 0);
    if (g_state.color_mask == mask) return;
    g_state.color_mask = mask;
    record(Op::ColorMask, {rgb ? 1u : 0u, alpha ? 1u : 0u});
}

void bind_texture_object(GLuint name) {
    if (g_state.texture == name) return;
    g_state.texture = name;
    record(Op::BindTexture, {name});
}

bool g_smooth_2d{std::getenv("PSPRECOMP_BURNOUT_SMOOTH_2D") != nullptr};
std::atomic<long> g_trace_request{0};
long g_trace_pad_frame{-1};  // decode thread

// Sampler parameters live in the texture object: only set when they change.
void set_sampling(GLint (&current)[4], bool linear, bool clamp_u, bool clamp_v, GLint min_filter = 0) {
    const GLint wanted[4]{min_filter != 0 ? min_filter : linear ? GL_LINEAR : GL_NEAREST, linear ? GL_LINEAR : GL_NEAREST,
                          clamp_u ? GL_CLAMP_TO_EDGE : GL_REPEAT, clamp_v ? GL_CLAMP_TO_EDGE : GL_REPEAT};
    static constexpr GLenum names[4]{GL_TEXTURE_MIN_FILTER, GL_TEXTURE_MAG_FILTER, GL_TEXTURE_WRAP_S, GL_TEXTURE_WRAP_T};
    if (g_recording_deferred) {
        // Replayed after draws recorded later: set every parameter, and the
        // cache is forgotten when the deferred ops join the frame.
        for (int i = 0; i < 4; ++i) current[i] = -1;
        g_deferred_sampling.push_back(current);
    }
    for (int i = 0; i < 4; ++i)
        if (current[i] != wanted[i]) {
            current[i] = wanted[i];
            record(Op::TexParameter, {names[i], static_cast<std::uint32_t>(wanted[i])});
        }
}

// ---------------------------------------------------------------- render targets

std::uint32_t target_key(std::uint32_t address) noexcept { return address & 0x001FFFF0u; }
extern int g_scale;

void end_scene();  // gl-98 per-scene regions, below

RenderTarget &render_target(std::uint32_t key, std::uint32_t stride) {
    // The same target draw after draw: no map lookup (targets are never
    // erased, and map elements keep their address).
    static std::uint32_t last_key = UINT32_MAX;
    static RenderTarget *last = nullptr;
    if (last != nullptr && key == last_key) return *last;
    auto [it, inserted] = g_targets.try_emplace(key);
    last_key = key;
    last = &it->second;
    RenderTarget &target = it->second;
    if (!inserted) return target;
    end_scene();  // its creation clears it: a GPU scene of its own
    target.width = static_cast<int>(std::max<std::uint32_t>(stride, 64u));
    target.height = 272;
    target.texture = g_next_texture_id++;
    target.framebuffer = g_next_framebuffer_id++;
    // Screen-sized targets (the frame buffers) at the render scale; narrower
    // ones are the game's effect buffers, which offscreen_1x keeps at 1x.
    target.dynamic = g_dynamic_resolution && target.width >= 480;
    int scale = g_offscreen_1x && target.width < 480 ? 8 : g_scale;
    // gl-95 test: the full-width effect buffer (110000: 4 draws, sampled 3 times a frame) at 1x.
    static const bool effect_1x = g_effect_1x || std::getenv("PSPRECOMP_BURNOUT_EFFECT_1X") != nullptr;
    if (effect_1x && key == 0x110000u) {
        target.dynamic = false;
        scale = 8;
    }
    if (target.dynamic && g_valid_region) {
        // Allocated at the render scale, drawn at draw_q (see flush).
        record(Op::CreateTarget, {target.framebuffer, target.texture, static_cast<std::uint32_t>(target.width),
                                  static_cast<std::uint32_t>(target.height), static_cast<std::uint32_t>(g_scale) | 0x200u});
        scale = g_dynamic_q != 0 ? g_dynamic_q : g_scale;
    } else if (target.dynamic) {
        const int current = g_dynamic_q != 0 ? g_dynamic_q : g_scale;
        for (int i = 0; i < 4 && g_scale - 2 * i >= g_dynamic_min; ++i) {
            const int q = g_scale - 2 * i;
            if (g_only_current_level && q != current) continue;  // test: the current level alone
            target.level_framebuffer[i] = i == 0 ? target.framebuffer : g_next_framebuffer_id++;
            target.level_texture[i] = i == 0 ? target.texture : g_next_texture_id++;
            // Levels other than the current one are not cleared (see create_target).
            const std::uint32_t lazy = g_lazy_levels && q != current ? 0x100u : 0u;
            record(Op::CreateTarget, {target.level_framebuffer[i], target.level_texture[i], static_cast<std::uint32_t>(target.width),
                                      static_cast<std::uint32_t>(target.height), static_cast<std::uint32_t>(q) | lazy});
            if (q == current) {
                target.framebuffer = target.level_framebuffer[i];
                target.texture = target.level_texture[i];
                scale = q;
            }
        }
    } else {
        record(Op::CreateTarget, {target.framebuffer, target.texture, static_cast<std::uint32_t>(target.width),
                                  static_cast<std::uint32_t>(target.height), static_cast<std::uint32_t>(scale)});
    }
    target.draw_q = scale;
    char line[96];
    std::snprintf(line, sizeof(line), "render target %06X: %dx%d at x%g", key, target.width, target.height, scale / 8.0);
    trace(line);
    // The GL thread binds and clears it, and sets its sampling.
    forget_state();
    for (GLint &value : target.sampling) value = -1;
    target.sampling[0] = target.sampling[1] = GL_LINEAR;
    target.sampling[2] = target.sampling[3] = GL_CLAMP_TO_EDGE;
    ++g_stats.render_targets;
    return target;
}

// ---------------------------------------------------------------- textures

std::uint32_t texture_bits(std::uint32_t format) noexcept {
    switch (format) {
    case 3u: case 7u: return 32u;
    case 4u: return 4u;
    case 5u: return 8u;
    case 8u: return 4u;
    case 9u: case 10u: return 8u;
    default: return 16u;
    }
}

std::array<std::uint8_t, 4> color16(std::uint16_t p, std::uint32_t format) noexcept {
    const auto e5 = [](std::uint32_t v) { return static_cast<std::uint8_t>((v << 3u) | (v >> 2u)); };
    const auto e6 = [](std::uint32_t v) { return static_cast<std::uint8_t>((v << 2u) | (v >> 4u)); };
    const auto e4 = [](std::uint32_t v) { return static_cast<std::uint8_t>(v * 17u); };
    switch (format) {
    case 0u: return {e5(p & 31u), e6((p >> 5u) & 63u), e5((p >> 11u) & 31u), 255u};
    case 1u: return {e5(p & 31u), e5((p >> 5u) & 31u), e5((p >> 10u) & 31u), static_cast<std::uint8_t>((p >> 15u) ? 255u : 0u)};
    default: return {e4(p & 15u), e4((p >> 4u) & 15u), e4((p >> 8u) & 15u), e4((p >> 12u) & 15u)};
    }
}

std::array<std::uint8_t, 4> clut_color(std::uint32_t index) noexcept {
    const std::uint32_t clut_format = cmd(0xC5u);
    const std::uint32_t shift = (clut_format >> 2u) & 31u;
    const std::uint32_t mask = (clut_format >> 8u) & 0xFFu;
    const std::uint32_t start = ((clut_format >> 16u) & 31u) << 4u;
    const std::uint32_t entry = (((index >> shift) & mask) | start) & 0xFFu;
    if ((clut_format & 3u) == 3u) {
        const std::uint8_t *p = &g_clut[(entry * 4u) & 1023u];
        return {p[0], p[1], p[2], p[3]};
    }
    const std::uint8_t *p = &g_clut[(entry * 2u) & 1023u];
    return color16(static_cast<std::uint16_t>(p[0] | (p[1] << 8u)), clut_format & 3u);
}

// Hash of one 16-byte block in every 128 (a quarter of the cache lines): the
// per-frame check of a texture in RAM, the full hash only following a change.
// T2a (2026-11-14): ~33 textures in RAM probed a frame, ~300 KiB apart in
// 128-byte steps: the decode thread waited on memory block after block. The
// next blocks are asked for 1 KiB ahead (perfy tried a prefetch without an
// A/B measurement and called its -0.5 ms noise). probe_prefetch_ab.txt (PC:
// PSPRECOMP_BURNOUT_PROBE_PREFETCH_AB) alternates off/on per 300-frame report.
int probe_prefetch_setting() {
#if defined(__vita__)
    if (std::FILE *f = std::fopen("ux0:data/burnout/probe_prefetch_ab.txt", "rb")) { std::fclose(f); return 2; }
    if (std::FILE *f = std::fopen("ux0:data/burnout/no_probe_prefetch.txt", "rb")) { std::fclose(f); return 0; }
#else
    if (std::getenv("PSPRECOMP_BURNOUT_PROBE_PREFETCH_AB") != nullptr) return 2;
    if (std::getenv("PSPRECOMP_BURNOUT_NO_PROBE_PREFETCH") != nullptr) return 0;
#endif
    return 1;
}
const int g_probe_prefetch_setting = probe_prefetch_setting();
bool static_vertices(std::uint32_t address) noexcept;  // below, with the snapshot
bool in_guest_memory(std::uintptr_t pointer);  // below, with the templates
const bool g_volatile_in_place = [] {
#if defined(__vita__)
    std::FILE *f = std::fopen("ux0:data/burnout/no_volatile_in_place.txt", "rb");
    if (f != nullptr) std::fclose(f);
    return f == nullptr;
#else
    const char *e = std::getenv("PSPRECOMP_BURNOUT_VOLATILE_IN_PLACE");
    return e == nullptr || e[0] != '0';
#endif
}();
bool g_probe_prefetch{true};  // this frame (set in bind_texture)
// T2b (2026-11-15): the ~33 textures probed a race frame are all in static
// memory (track, cars: ~220 KiB) and none changed in the measured races. One
// that never changed is probed one frame in 4 (staggered by texture); seen
// changing once, every frame from then on (the static geometry's lesson).
// probe_every_ab.txt (PC: PSPRECOMP_BURNOUT_PROBE_EVERY_AB) alternates
// every frame / 1 in 4 per 300-frame report; probe_every_frame.txt (PC:
// PSPRECOMP_BURNOUT_PROBE_EVERY_FRAME) keeps every frame.
// 2026-11-15: OFF by default. Sampling can show a stale texture for up to 3
// frames if the game rewrites one (a hidden quality loss, against the brief);
// kept only behind probe_every_ab.txt for measurements.
int probe_sparse_setting() {
#if defined(__vita__)
    if (std::FILE *f = std::fopen("ux0:data/burnout/probe_every_ab.txt", "rb")) { std::fclose(f); return 2; }
    if (std::FILE *f = std::fopen("ux0:data/burnout/probe_every_frame.txt", "rb")) { std::fclose(f); return 0; }
#else
    if (std::getenv("PSPRECOMP_BURNOUT_PROBE_EVERY_AB") != nullptr) return 2;
    if (std::getenv("PSPRECOMP_BURNOUT_PROBE_EVERY_FRAME") != nullptr) return 0;
#endif
    return 0;
}
const int g_probe_sparse_setting = probe_sparse_setting();
std::uint64_t probe_hash(const std::uint8_t *data, std::size_t size) noexcept {
    std::uint32_t a = 0x811C9DC5u, b = 0x01000193u;
    if (g_probe_prefetch)
        for (std::size_t i = 0; i < size && i < 1024u; i += 128u) {
#if defined(_MSC_VER)
            _mm_prefetch(reinterpret_cast<const char *>(data + i), _MM_HINT_T0);
#else
            __builtin_prefetch(data + i);
#endif
        }
    for (std::size_t i = 0; i + 16u <= size; i += 128u) {
        if (g_probe_prefetch && i + 1024u < size) {
#if defined(_MSC_VER)
            _mm_prefetch(reinterpret_cast<const char *>(data + i + 1024u), _MM_HINT_T0);
#else
            __builtin_prefetch(data + i + 1024u);
#endif
        }
        std::uint32_t w[4];
        std::memcpy(w, data + i, 16u);
        a = (a ^ w[0] ^ w[2]) * 0x01000193u;
        b = (b ^ w[1] ^ w[3]) * 0x85EBCA6Bu;
    }
    return (static_cast<std::uint64_t>(a) << 32u) | b;
}

// 64-bit hash of a palette or a texture (cache keys and change checks):
// four independent 32-bit lanes, as a 32-bit CPU multiplies them (one chain
// of 64-bit multiplies cost ~1.5 ms a frame on the Vita for the palettes).
std::uint64_t fnv(const std::uint8_t *data, std::size_t size, std::uint64_t seed = 0xCBF29CE484222325ull) noexcept {
    std::uint32_t a = static_cast<std::uint32_t>(seed), b = static_cast<std::uint32_t>(seed >> 32u);
    std::uint32_t c = 0x9E3779B9u ^ static_cast<std::uint32_t>(size), d = 0x7F4A7C15u;
    std::size_t i = 0;
    for (; i + 16u <= size; i += 16u) {
        // 2026-11-13: on the Vita the static geometry's hash ran at ~70 MB/s
        // (7-8 ms a race frame for ~550 KiB on the GL thread), waiting on
        // memory line by line: ask for the lines 256 bytes ahead.
#if defined(_MSC_VER)
        _mm_prefetch(reinterpret_cast<const char *>(data + i + 256u), _MM_HINT_T0);
#else
        __builtin_prefetch(data + i + 256u);
#endif
        std::uint32_t w[4];
        std::memcpy(w, data + i, 16u);
        a = (a ^ w[0]) * 0x01000193u;
        b = (b ^ w[1]) * 0x85EBCA6Bu;
        c = (c ^ w[2]) * 0xC2B2AE35u;
        d = (d ^ w[3]) * 0x27D4EB2Fu;
    }
    for (; i < size; ++i) a = (a ^ data[i]) * 0x01000193u;
    // Mix the lanes into both halves.
    a ^= (c << 13u) | (c >> 19u);
    b ^= (d << 17u) | (d >> 15u);
    a = (a ^ (b >> 15u)) * 0x2C1B3C6Du;
    b = (b ^ (a >> 13u)) * 0x297A2D39u;
    return (static_cast<std::uint64_t>(a) << 32u) | b;
}

// PSPRECOMP_BURNOUT_NO_CLAMP_2D / ux0:data/burnout/no_clamp_2d.txt: off.
bool g_clamp_2d = [] {
    if (std::getenv("PSPRECOMP_BURNOUT_NO_CLAMP_2D") != nullptr) return false;
    if (std::FILE *f = std::fopen("ux0:data/burnout/no_clamp_2d.txt", "rb")) { std::fclose(f); return false; }
    return true;
}();
bool batch_uv_inside(std::uint32_t width, std::uint32_t height);  // defined after the batch layout

// Binds the texture for the current state and returns the texcoord transform
// (scale u, v, offset u, v) that maps PSP normalized coordinates to it.
std::array<float, 4> bind_texture(psprecomp::GuestMemory &memory) {
    TEX_AUDIT(++g_tex_audit.binds; const double audit_started = g_tex_timed ? host_now_ms() : 0.0;)
    const std::uint32_t address = (cmd(0xA0u) & 0xFFFFF0u) | ((cmd(0xA8u) << 8u) & 0x0F000000u);
    const std::uint32_t buffer_width = cmd(0xA8u) & 0x7FFu;
    const std::uint32_t width = 1u << std::min<std::uint32_t>(cmd(0xB8u) & 0xFu, 10u);
    const std::uint32_t height = 1u << std::min<std::uint32_t>((cmd(0xB8u) >> 8u) & 0xFu, 10u);
    const std::uint32_t format = cmd(0xC3u) & 0xFu;
    const bool swizzled = (cmd(0xC2u) & 1u) != 0u;
    bool clamp_u = (cmd(0xC7u) & 1u) != 0u, clamp_v = (cmd(0xC7u) & 0x100u) != 0u;
    bool linear = (cmd(0xC6u) & 0x100u) != 0u;
    // 2D (through mode: menus, text, HUD) drawn texel for pixel on the PSP:
    // upscaled, nearest sampling shows each texel as a block.
    if (g_smooth_2d && !linear && (cmd(0x12u) & 0x800000u) != 0u) linear = true;

    // Render to texture: sample the framebuffer object, flipped vertically.
    if ((address & 0x0F000000u) == 0x04000000u) {
        const auto it = g_targets.find(target_key(address));
        if (it != g_targets.end()) {
            if (g_tpl_recording != nullptr) tpl_note_texture(0u, nullptr, true);
            TEX_AUDIT(++g_tex_audit.target_binds;)
            ++g_gpu.samples;
            ++g_gpu.targets[target_key(address)].sampled;
            bind_texture_object(it->second.texture);
            set_sampling(it->second.sampling, linear, true, true);
            // Valid-region targets drawn below the render scale fill the lower-left part.
            const float f = it->second.dynamic && g_valid_region ? static_cast<float>(it->second.draw_q) / static_cast<float>(g_scale) : 1.0f;
            return {static_cast<float>(width) / static_cast<float>(it->second.width) * f,
                    -static_cast<float>(height) / static_cast<float>(it->second.height) * f, 0.0f, f};
        }
    }

    // A 2D sprite covering its texture edge to edge (the HUD and menu bands,
    // 512x64): above 1x, linear sampling with wrapping blends the last row with
    // the first and draws a thin line at the sprite's edge. Clamped instead.
    if (g_clamp_2d && linear && (!clamp_u || !clamp_v) && batch_uv_inside(width, height)) clamp_u = clamp_v = true;

    ++g_gpu.textured;
    const std::uint32_t levels = (cmd(0xC2u) >> 16u) & 7u;
    if (levels != 0u) ++g_gpu.mipmapped;
    if ((cmd(0xC6u) & 7u) >= 4u) ++g_gpu.minmip;
    const std::uint32_t bits = texture_bits(format);
    const std::uint32_t row_bytes = std::max<std::uint32_t>(buffer_width, width) * bits / 8u;
    const std::uint32_t bytes = row_bytes * height;
    const std::uint8_t *source = memory.raw_pointer(address, bytes);
    if (source == nullptr && (address & 0x0F000000u) == 0x04000000u) {
        // A texture declared past the end of VRAM (the 512x512 movie frame
        // at 0x04176000 uses 272 rows): the rows that exist, the rest zero.
        static std::vector<std::uint8_t> padded;
        const std::uint32_t available = 0x04200000u - (address & 0x0FFFFFFFu);
        if (available < bytes) {
            if (const std::uint8_t *part = memory.raw_pointer(address, available)) {
                padded.assign(bytes, 0u);
                std::memcpy(padded.data(), part, available);
                source = padded.data();
            }
        }
    }
    const bool paletted = format >= 4u && format <= 7u;
    std::uint64_t key = (static_cast<std::uint64_t>(address) << 32u) ^ (static_cast<std::uint64_t>(format) << 28u) ^
                        (static_cast<std::uint64_t>(width) << 16u) ^ (static_cast<std::uint64_t>(height) << 4u) ^
                        (swizzled ? 1u : 0u) ^ (static_cast<std::uint64_t>(buffer_width) << 40u);
    if (paletted) key ^= (g_clut_hash ^ cmd(0xC5u)) * 31u;
    Texture &texture = find_texture(key);
#if defined(PERF_COUNTERS)
    const double audit_looked_up = g_tex_timed ? host_now_ms() : 0.0;
    if (g_tex_timed) g_tex_audit.lookup_ms += (audit_looked_up - audit_started) * 16.0;
    if (texture.last_frame != g_stats.frames || texture.name == 0u) {
        ++g_tex_audit.first_binds;
        const std::uint32_t keys = ++g_tex_audit_keys[address];
        if (keys == 2u) ++g_tex_audit.shared_addresses;
        g_tex_audit.max_keys_per_address = std::max<std::uint64_t>(g_tex_audit.max_keys_per_address, keys);
    }
    const double audit_check_started = g_tex_timed ? host_now_ms() : 0.0;
#endif
    texture.last_frame = g_stats.frames;
    const bool fresh = texture.name == 0u;
    if (fresh) {
        texture.name = g_next_texture_id++;
        texture.address = address;
        texture.bytes = bytes;
    }
    bind_texture_object(texture.name);
    // Only block transfers write VRAM (see invalidate_textures); textures in
    // RAM are re-hashed once per frame.
    static const bool recheck_vram = std::getenv("PSPRECOMP_BURNOUT_VRAM_RECHECK") != nullptr;
    const bool in_vram = (address & 0x0F000000u) == 0x04000000u && !recheck_vram;
    const std::uint32_t upload_mode = 0u;  // gl-66 probe: 1 P8 paletted, 2 no mips (no GPU difference)
    const bool reformat = !fresh && texture.upload_mode != upload_mode;
    // (A RAM texture is stale when the host rewrote it: a car livery.)
    const bool sparse = g_probe_sparse_setting == 1 || (g_probe_sparse_setting == 2 && ((g_stats.frames / 300u) & 1u) != 0u);
    bool due = !sparse || fresh || texture.ever_changed || !static_vertices(address) || ((g_stats.frames + texture.name) & 3u) == 0u;
    if (due && g_car_trust && !fresh && !texture.ever_changed && texture.checked_frame != 0u &&
        g_stats.frames - texture.checked_frame < kCarTrustFrames) {
        due = false;  // tex107: a car's texture, checked lately
        ++g_car_tex_trusted;
    }
    if (!fresh && read_cut_now(1)) due = false;  // gxm64 measurement
    if ((reformat || (in_vram ? texture.stale : ((texture.checked_frame != g_stats.frames && due) || texture.stale))) && source != nullptr) {
        const bool rewritten = !in_vram && texture.stale;
        texture.checked_frame = g_stats.frames;
        texture.stale = false;
        // Every 64 frames (staggered) the whole texture is hashed anyway.
        TEX_AUDIT(const double audit_probe_started = g_tex_timed ? host_now_ms() : 0.0;)
        g_probe_prefetch = g_probe_prefetch_setting == 1 || (g_probe_prefetch_setting == 2 && ((g_stats.frames / 300u) & 1u) != 0u);
        const std::uint64_t probe = probe_hash(source, bytes);
        TEX_AUDIT(if (static_vertices(address)) { ++g_tex_audit.probes_static; g_tex_audit.probe_bytes_static += bytes; })
        TEX_AUDIT(if (g_tex_timed) g_tex_audit.probe_ms += (host_now_ms() - audit_probe_started) * 16.0;
                  ++g_tex_audit.probes; g_tex_audit.probe_bytes += bytes;)
        // A VRAM texture is only stale after a write into it: re-uploaded
        // without hashing it whole (a movie frame: 1 MiB every frame).
        const bool written = in_vram && !fresh && !reformat;
        const bool full = !written && (fresh || reformat || rewritten || probe != texture.probe || ((g_stats.frames + texture.name) & 63u) == 0u);
        TEX_AUDIT(const bool audit_probe_changed = probe != texture.probe;)
        texture.probe = probe;
        if (full) g_stats.texture_bytes_hashed += bytes;
        const std::uint64_t hash = full ? fnv(source, bytes) : texture.hash;
        bool changed = written || fresh || reformat || hash != texture.hash;
        if (!fresh && !reformat && hash != texture.hash) texture.ever_changed = true;
#if defined(PERF_COUNTERS)
        if (full) {
            ++g_tex_audit.full;
            g_tex_audit.full_bytes += bytes;
            // Hashed whole for nothing: the texels had not changed.
            if (!changed) {
                if (rewritten) ++g_tex_audit.full_unchanged_rewritten;
                else if (audit_probe_changed) ++g_tex_audit.full_unchanged_probe;
                else ++g_tex_audit.full_unchanged_periodic;
            }
        }
        if (written) ++g_tex_audit.vram_rewrites;
#endif
        if (changed) clut_now();
        if (changed && texture_pack::active() && texture.rewrites < 2u) {
            texture_pack::TextureInfo info;
            info.address = address;
            info.format = format;
            info.buffer_width = buffer_width;
            info.width = width;
            info.height = height;
            info.dim = cmd(0xB8u) & 0xF0Fu;
            info.clut_format = 0xC5000000u | cmd(0xC5u);
            info.bytes = source;
            if (paletted) {
                const std::uint32_t entry = (cmd(0xC5u) & 3u) == 3u ? 4u : 2u;
                const std::uint32_t start = ((cmd(0xC5u) >> 16u) & 0x1Fu) << 4u;
                info.clut = g_clut.data();
                info.clut_bytes = std::min<std::uint32_t>({g_clut_loaded + start * entry, g_clut_max, 1024u});
            }
            const std::string *pack = texture_pack::match(info);
            if (pack != nullptr && pack == texture.pack_path) {
                // Its replacement is already drawn (or decoding): the game's
                // texture is not uploaded again.
                texture.hash = hash;
                changed = false;
            } else {
                texture.pack_path = pack;
                texture.pack_pending = pack != nullptr ? texture_pack::request(*pack) : nullptr;
            }
        }
        if (changed) {
            texture.hash = hash;
            texture.upload_mode = upload_mode;
            std::vector<std::uint8_t> linear_bytes;
            const std::uint8_t *data = source;
            if (swizzled) {
                // 16-byte x 8-row blocks, row-major.
                linear_bytes.resize(bytes);
                const std::uint32_t blocks_per_row = std::max<std::uint32_t>(row_bytes / 16u, 1u);
                for (std::uint32_t y = 0; y < height; ++y)
                    for (std::uint32_t x = 0; x + 16u <= row_bytes; x += 16u) {
                        const std::uint32_t block = (y / 8u) * blocks_per_row + x / 16u;
                        std::memcpy(&linear_bytes[y * row_bytes + x], source + block * 128u + (y % 8u) * 16u, 16u);
                    }
                data = linear_bytes.data();
            }
            // Paletted 4/8-bit textures (the scenery's, the cars'): the GL
            // thread looks the palette up (Op::TexImageIndexed); here only
            // their stats, from the indices' histogram. PC:
            // PSPRECOMP_BURNOUT_RGBA_UPLOAD converts here as before.
            static const char *const dump = std::getenv("PSPRECOMP_BURNOUT_TEX_DUMP");
            static const bool rgba_upload = std::getenv("PSPRECOMP_BURNOUT_RGBA_UPLOAD") != nullptr;
            const bool indexed = !rgba_upload && (format == 4u || format == 5u) && upload_mode == 0u && dump == nullptr;
            std::uint32_t counts[256];
            std::vector<std::uint8_t> palette_rgba;
            if (indexed) {
                std::fill(std::begin(counts), std::end(counts), 0u);
                for (std::uint32_t y = 0; y < height; ++y) {
                    const std::uint8_t *row = data + y * row_bytes;
                    if (format == 5u)
                        for (std::uint32_t x = 0; x < width; ++x) ++counts[row[x]];
                    else
                        for (std::uint32_t x = 0; x < width; ++x) ++counts[(row[x / 2u] >> ((x & 1u) * 4u)) & 15u];
                }
                palette_rgba.resize(1024u);
                const std::uint32_t entries = format == 5u ? 256u : 16u;
                for (std::uint32_t i = 0; i < entries; ++i) {
                    const auto c = clut_color(i);
                    std::memcpy(&palette_rgba[i * 4u], c.data(), 4u);
                }
            }
            std::vector<std::uint8_t> rgba(indexed ? 0u : static_cast<std::size_t>(width) * height * 4u);
            for (std::uint32_t y = 0; y < height && !indexed; ++y) {
                const std::uint8_t *row = data + y * row_bytes;
                std::uint8_t *out = &rgba[static_cast<std::size_t>(y) * width * 4u];
                if (format == 3u) {
                    std::memcpy(out, row, static_cast<std::size_t>(width) * 4u);
                    continue;
                }
                for (std::uint32_t x = 0; x < width; ++x, out += 4) {
                    std::array<std::uint8_t, 4> c{255u, 0u, 255u, 255u};
                    switch (format) {
                    case 0u: case 1u: case 2u: c = color16(static_cast<std::uint16_t>(row[x * 2u] | (row[x * 2u + 1u] << 8u)), format); break;
                    case 3u: c = {row[x * 4u], row[x * 4u + 1u], row[x * 4u + 2u], row[x * 4u + 3u]}; break;
                    case 4u: c = clut_color((row[x / 2u] >> ((x & 1u) * 4u)) & 15u); break;
                    case 5u: c = clut_color(row[x]); break;
                    case 6u: c = clut_color(row[x * 2u] | (row[x * 2u + 1u] << 8u)); break;
                    case 7u: c = clut_color(row[x * 4u]); break;
                    default: break;  // DXT: not used by this game so far
                    }
                    std::memcpy(out, c.data(), 4u);
                }
            }
            if (dump != nullptr && (address & 0x0FFFFFFFu) == std::strtoul(dump, nullptr, 16)) {
                char name[96];
                std::snprintf(name, sizeof(name), "tex_%08X_f%llu_%ux%u.rgba", address, static_cast<unsigned long long>(g_stats.frames),
                              width, height);
                if (std::FILE *file = std::fopen(name, "wb")) {
                    std::fwrite(rgba.data(), 1u, rgba.size(), file);
                    std::fclose(file);
                }
            }
            // The game's textures carry mip levels (most of the scenery's):
            // the GPU builds the chain from level 0 instead. Without one a
            // distant road samples a 256-texel texture sparsely, which on the
            // SGX misses the texture cache on nearly every fetch.
            // A texture rewritten again and again (the menu movie's frame,
            // every frame) gets no mip chain and is updated in place: a new
            // 1 MiB texture plus its mips each frame cost the GL thread
            // 40-75 ms on the Vita.
            texture.rewrites = written ? texture.rewrites + 1u : 0u;
            const bool streaming = texture.rewrites >= 2u;
            texture.mipmapped = g_mipmaps && !streaming && upload_mode == 0u && levels != 0u && width >= 8u && height >= 8u;
            const bool in_place = streaming && texture.uploaded_w == width && texture.uploaded_h == height;
            texture.uploaded_w = width;
            texture.uploaded_h = height;
            std::uint8_t min_alpha = 255u;
            {
                // Foliage (trees, bushes): a cut-out texture whose visible
                // texels are mostly green. The "no trees" option skips those.
                std::size_t clear = 0u;
                std::uint64_t sum[3]{};
                if (indexed) {
                    for (std::uint32_t i = 0; i < 256u; ++i) {
                        if (counts[i] == 0u) continue;
                        const std::uint8_t *c = &palette_rgba[i * 4u];
                        min_alpha = std::min(min_alpha, c[3]);
                        if (c[3] <= 16u) { clear += counts[i]; continue; }
                        sum[0] += static_cast<std::uint64_t>(c[0]) * counts[i];
                        sum[1] += static_cast<std::uint64_t>(c[1]) * counts[i];
                        sum[2] += static_cast<std::uint64_t>(c[2]) * counts[i];
                    }
                }
                for (std::size_t i = 0u; i < rgba.size(); i += 4u) {
                    min_alpha = std::min(min_alpha, rgba[i + 3u]);
                    if (rgba[i + 3u] <= 16u) { ++clear; continue; }
                    sum[0] += rgba[i]; sum[1] += rgba[i + 1u]; sum[2] += rgba[i + 2u];
                }
                const std::size_t texels = static_cast<std::size_t>(width) * height;
                const double clear_fraction = static_cast<double>(clear) / static_cast<double>(texels);
                const double opaque = static_cast<double>(std::max<std::size_t>(texels - clear, 1u));
                const double r = static_cast<double>(sum[0]) / opaque, g = static_cast<double>(sum[1]) / opaque,
                             b = static_cast<double>(sum[2]) / opaque;
                texture.clear = static_cast<float>(clear_fraction);
                texture.min_alpha = min_alpha;
                texture.foliage = (address & 0x0F000000u) == 0x04000000u && clear_fraction >= 0.05 && g >= b * 1.4 && r <= g * 1.25 && g < 200.0;
                if (texture.foliage) g_foliage_addresses.insert(address);
                else g_foliage_addresses.erase(address);
                static const bool atest_stats = std::getenv("PSPRECOMP_BURNOUT_ATEST_STATS") != nullptr;
                if (atest_stats)
                    std::fprintf(stderr, "[texfmt] fmt %u clutfmt %u %ux%u levels %u swz %d minA %u clear %.3f rgb %.0f %.0f %.0f foliage %d addr %08X\n",
                                 format, cmd(0xC5u) & 3u, width, height, levels, swizzled ? 1 : 0, min_alpha, clear_fraction, r, g, b,
                                 texture.foliage ? 1 : 0, address);
            }
            if (upload_mode == 1u && (format == 4u || format == 5u)) {
                // Indices as stored (one byte each) and the 256-entry palette.
                std::vector<std::uint8_t> indices(static_cast<std::size_t>(width) * height);
                for (std::uint32_t y = 0; y < height; ++y) {
                    const std::uint8_t *row = data + y * row_bytes;
                    for (std::uint32_t x = 0; x < width; ++x)
                        indices[static_cast<std::size_t>(y) * width + x] =
                            format == 5u ? row[x] : static_cast<std::uint8_t>((row[x / 2u] >> ((x & 1u) * 4u)) & 15u);
                }
                std::vector<std::uint8_t> palette(1024u);
                for (std::uint32_t i = 0; i < 256u; ++i) {
                    const auto c = clut_color(i);
                    std::memcpy(&palette[i * 4u], c.data(), 4u);
                }
                record(Op::TexImageP8, {width, height, static_cast<std::uint32_t>(g_frame.blobs.size())});
                g_frame.blobs.push_back(std::move(indices));
                g_frame.blobs.push_back(std::move(palette));
            } else {
                // Uploads stay in frame order (draws recorded later may use
                // the texture before a deferred draw is replayed).
                const bool deferred = g_recording_deferred;
                g_recording_deferred = false;
                if (deferred) record(Op::BindTexture, {texture.name});
                const std::uint32_t flags = (texture.mipmapped ? 1u : 0u) | (in_place ? 2u : 0u);
                if (in_place) {
                    // Another GL texture of the texture's ring (see RotateTexture),
                    // bound; its sampling is recorded again below.
                    record(Op::RotateTexture, {texture.name});
                    for (GLint &value : texture.sampling) value = -1;
                    if (!deferred) g_state.texture = texture.name;
                }
                if (indexed) {
                    record(Op::TexImageIndexed, {width, height, static_cast<std::uint32_t>(g_frame.blobs.size()),
                                                 flags | (format == 4u ? 4u : 0u), row_bytes});
                    if (swizzled) g_frame.blobs.push_back(std::move(linear_bytes));
                    else g_frame.blobs.emplace_back(source, source + static_cast<std::size_t>(row_bytes) * height);
                    g_frame.blobs.push_back(std::move(palette_rgba));
                } else {
                    record(Op::TexImage, {width, height, static_cast<std::uint32_t>(g_frame.blobs.size()), flags});
                    g_frame.blobs.push_back(std::move(rgba));
                }
                g_recording_deferred = deferred;
                if (deferred) g_state.texture = ~0u;
            }
            ++g_stats.texture_uploads;
            TEX_AUDIT(++g_tex_audit.uploads;)
        }
    }
    TEX_AUDIT(const double audit_tail_started = g_tex_timed ? host_now_ms() : 0.0;
              if (g_tex_timed) g_tex_audit.check_ms += (audit_tail_started - audit_check_started) * 16.0;)
    if (texture.pack_pending != nullptr) {
        // The pack's picture once decoded, in place of the game's texture.
        if (auto image = texture_pack::take(*texture.pack_pending)) {
            texture.pack_pending.reset();
            texture.mipmapped = g_mipmaps && levels != 0u && image->width >= 8u && image->height >= 8u;
            texture.uploaded_w = image->width;
            texture.uploaded_h = image->height;
            const bool deferred = g_recording_deferred;
            g_recording_deferred = false;
            if (deferred) record(Op::BindTexture, {texture.name});
            record(Op::TexImage, {image->width, image->height, static_cast<std::uint32_t>(g_frame.blobs.size()), texture.mipmapped ? 1u : 0u});
            g_recording_deferred = deferred;
            if (deferred) g_state.texture = ~0u;
            g_frame.blobs.push_back(std::move(image->rgba));
            texture.sampling[0] = texture.sampling[1] = texture.sampling[2] = texture.sampling[3] = -1;
        } else if (texture_pack::failed(*texture.pack_pending)) {
            texture.pack_pending.reset();
        }
    }
    // PSP minification modes 4-7: nearest/linear texel, nearest/linear level.
    GLint min_filter = 0;
    const std::uint32_t min_mode = cmd(0xC6u) & 7u;
    if (texture.mipmapped && levels != 0u && min_mode >= 4u) {
        // Always trilinear: the PSP's nearest-level modes show bands where the
        // road changes mip level (the Vita's GPU has no anisotropic filter).
        min_filter = g_trilinear ? GL_LINEAR_MIPMAP_LINEAR : std::array<GLint, 4>{GL_NEAREST_MIPMAP_NEAREST, GL_LINEAR_MIPMAP_NEAREST,
                                                                                    GL_NEAREST_MIPMAP_LINEAR, GL_LINEAR_MIPMAP_LINEAR}[min_mode - 4u];
    }
    set_sampling(texture.sampling, linear, clamp_u, clamp_v, min_filter);
    g_texture_min_alpha = texture.min_alpha;
    g_texture_foliage = texture.foliage;
    g_texture_clear = texture.clear;
    TEX_AUDIT(if (g_tex_timed) g_tex_audit.tail_ms += (host_now_ms() - audit_tail_started) * 16.0;)
    if (g_tpl_recording != nullptr) tpl_note_texture(key, texture.sampling, false);
    return {1.0f, 1.0f, 0.0f, 0.0f};
}

// ---------------------------------------------------------------- GL state

GLenum compare(std::uint32_t function) noexcept {
    static constexpr GLenum table[8]{GL_NEVER, GL_ALWAYS, GL_EQUAL, GL_NOTEQUAL, GL_LESS, GL_LEQUAL, GL_GREATER, GL_GEQUAL};
    return table[function & 7u];
}

// GXM has no constant blend colour, so FIXA/FIXB are emulated the way PPSSPP
// does: a fixed source factor scales the shader output (blend factor ONE), and
// a fixed destination factor becomes ONE_MINUS_SRC_ALPHA with the shader
// writing alpha = 1 - FIXB (grey FIXB only).
struct BlendShader {
    float scale[3]{1.0f, 1.0f, 1.0f};
    bool scaled{};
    float alpha{-1.0f};  // >= 0: written as the output alpha
};

bool is_sun_box_draw(bool textured);  // below, with the batch layout

BlendShader set_blend() {
    BlendShader shader;
    if ((cmd(0x21u) & 1u) == 0u || (cmd(0xD3u) & 1u) != 0u) {
        set_capability(GL_BLEND, g_state.blend, false);
        return shader;
    }
    set_capability(GL_BLEND, g_state.blend, true);
    const std::uint32_t blend = cmd(0xDFu);
    const std::uint32_t fix_a = cmd(0xE0u), fix_b = cmd(0xE1u);
    static constexpr GLenum source_table[10]{GL_DST_COLOR, GL_ONE_MINUS_DST_COLOR, GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA,
                                             GL_DST_ALPHA, GL_ONE_MINUS_DST_ALPHA, GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA,
                                             GL_DST_ALPHA, GL_ONE_MINUS_DST_ALPHA};
    static constexpr GLenum destination_table[10]{GL_SRC_COLOR, GL_ONE_MINUS_SRC_COLOR, GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA,
                                                  GL_DST_ALPHA, GL_ONE_MINUS_DST_ALPHA, GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA,
                                                  GL_DST_ALPHA, GL_ONE_MINUS_DST_ALPHA};
    const std::uint32_t s = blend & 0xFu, d = (blend >> 4u) & 0xFu;
    GLenum source = s < 10u ? source_table[s] : GL_ONE;
    if (s >= 10u) {
        if (fix_a == 0u) source = GL_ZERO;
        else if (fix_a != 0xFFFFFFu) {
            shader.scaled = true;
            for (int i = 0; i < 3; ++i) shader.scale[i] = static_cast<float>((fix_a >> (i * 8)) & 0xFFu) / 255.0f;
        }
    }
    GLenum destination = d < 10u ? destination_table[d] : GL_ONE;
    if (d >= 10u) {
        if (fix_b == 0u) destination = GL_ZERO;
        else if (fix_b != 0xFFFFFFu && source != GL_SRC_ALPHA && source != GL_ONE_MINUS_SRC_ALPHA) {
            const float grey = static_cast<float>((fix_b & 0xFFu) + ((fix_b >> 8u) & 0xFFu) + ((fix_b >> 16u) & 0xFFu)) / 765.0f;
            destination = GL_ONE_MINUS_SRC_ALPHA;
            shader.alpha = 1.0f - grey;
        }
    }
    set_blend_func(source, destination);
    static constexpr GLenum equations[6]{GL_FUNC_ADD, GL_FUNC_SUBTRACT, GL_FUNC_REVERSE_SUBTRACT, GL_MIN, GL_MAX, GL_FUNC_ADD};
    set_blend_equation(equations[std::min<std::uint32_t>((blend >> 8u) & 7u, 5u)]);
    return shader;
}

// Every glUniform makes vitaGL rebuild the program's uniform buffer, so values
// that did not change since the previous draw are not sent again. A short
// flat table: the draw program has about twenty uniforms.
// Last value recorded for each uniform slot (locations are slots, see Slot).
struct CachedUniform {
    std::uint32_t count{};  // 0: never recorded
    std::uint64_t hash{};   // of count and values (static sub-list templates' fingerprint)
    std::array<float, 18 * 4 * kCarGroupMax> values{};  // (gxm7: the bones of merged car batches are the longest)
};
std::array<CachedUniform, kSlotCount> g_uniforms;
// Their hashes, packed (the templates' fingerprint reads these, not the 22
// ~500-byte entries).
std::array<std::uint64_t, kSlotCount> g_uniform_hashes{};

std::uint32_t g_matrix_writes{};  // changes recorded to the three matrix slots (upload_matrices)
std::uint64_t uniform_hash(const float *values, std::size_t count) {
    return fnv(reinterpret_cast<const std::uint8_t *>(values), count * sizeof(float), 0x9E3779B97F4A7C15ull ^ count);
}

// known_hash: the values' uniform_hash, already computed (0: compute it).
bool uniform_changed(GLint slot, const float *values, std::size_t count, std::uint64_t known_hash = 0u) {
    if (slot < 0 || slot >= kSlotCount) return false;
    CachedUniform &cached = g_uniforms[static_cast<std::size_t>(slot)];
    if (cached.count == count && std::memcmp(cached.values.data(), values, count * sizeof(float)) == 0) return false;
    if (slot == kWorld || slot == kWorldView || slot == kProjection) ++g_matrix_writes;
    cached.count = static_cast<std::uint32_t>(std::min(count, cached.values.size()));
    std::memcpy(cached.values.data(), values, cached.count * sizeof(float));
    cached.hash = known_hash != 0u && cached.count == count ? known_hash : uniform_hash(values, cached.count);
    g_uniform_hashes[static_cast<std::size_t>(slot)] = cached.hash;
    return true;
}

void uniform4(GLint location, float x, float y, float z, float w) {
    const float values[4]{x, y, z, w};
    if (uniform_changed(location, values, 4u))
        record(Op::Uniform4, {static_cast<std::uint32_t>(location), 1u, record_data(values, sizeof(values))});
}

void uniform4v(GLint location, const float *values, int count) {
    if (uniform_changed(location, values, static_cast<std::size_t>(count) * 4u))
        record(Op::Uniform4, {static_cast<std::uint32_t>(location), static_cast<std::uint32_t>(count),
                              record_data(values, static_cast<std::size_t>(count) * 4u * sizeof(float))});
}

void uniform4v_hashed(GLint location, const float *values, int count, std::uint64_t hash) {
    if (uniform_changed(location, values, static_cast<std::size_t>(count) * 4u, hash))
        record(Op::Uniform4, {static_cast<std::uint32_t>(location), static_cast<std::uint32_t>(count),
                              record_data(values, static_cast<std::size_t>(count) * 4u * sizeof(float))});
}

// gxm54: lighting sets remembered by their registers (upload_vertex_state).
// Vita ux0:data/burnout/light_memo_ab.txt alternates per 300 frames,
// no_light_memo.txt off (PC: PSPRECOMP_BURNOUT_LIGHT_MEMO_AB / _NO_LIGHT_MEMO).
const int g_light_memo = [] {
#if defined(__vita__)
    if (std::FILE *f = std::fopen("ux0:data/burnout/light_memo_ab.txt", "rb")) { std::fclose(f); return 2; }
    if (std::FILE *f = std::fopen("ux0:data/burnout/no_light_memo.txt", "rb")) { std::fclose(f); return 0; }
#else
    if (std::getenv("PSPRECOMP_BURNOUT_LIGHT_MEMO_AB") != nullptr) return 2;
    if (std::getenv("PSPRECOMP_BURNOUT_NO_LIGHT_MEMO") != nullptr) return 0;
#endif
    return 1;
}();
std::uint64_t g_light_memo_made{}, g_light_memo_hits{};  // decode thread, for the log
bool light_memo_now() { return g_light_memo == 1 || (g_light_memo == 2 && ((g_stats.frames / 300u) & 1u) != 0u); }

void uniform_matrix(GLint location, const float *values) {
    if (uniform_changed(location, values, 16u)) {
        const std::uint32_t at = record_data(values, 16u * sizeof(float));
        if (g_tpl_recording != nullptr) tpl_note_matrix(location, at);
        record(Op::UniformMatrix, {static_cast<std::uint32_t>(location), at});
    }
}

// PSP 4x3 row-vector matrix (v * M) as a GL matrix: stored row-major, it is
// exactly the column-major M^T.
void psp_matrix(const float *m, float *out) {
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 3; ++c) out[r * 4 + c] = m[r * 3 + c];
    out[3] = out[7] = out[11] = 0.0f;
    out[15] = 1.0f;
}

bool g_car_flush{};  // gxm50: set around a car record's draw flush (see flush)
// upload_matrices' memory (globals since the static sub-list templates,
// 2026-11-15: a replay sets them as the decode would have).
struct MatrixMemo {
    float last_world[12]{}, last_view[12]{}, last_projection[16]{};
    bool last_batch_world{}, have_last{};
    std::uint32_t last_writes{};
};
MatrixMemo g_matrix_memo;
void upload_matrices() {
    // (2026-11-14) Same world, view and projection as the last call, and the
    // three uniforms still recorded: nothing to compute or compare (the
    // decode thread spent ~2.4 ms a frame here, ~440 calls).
    if (g_tpl_recording != nullptr) tpl_note_use(2);
    float (&last_world)[12] = g_matrix_memo.last_world;
    float (&last_view)[12] = g_matrix_memo.last_view;
    float (&last_projection)[16] = g_matrix_memo.last_projection;
    bool &last_batch_world = g_matrix_memo.last_batch_world, &have_last = g_matrix_memo.have_last;
    std::uint32_t &last_writes = g_matrix_memo.last_writes;
    const bool same = have_last && last_batch_world == g_batch_world && last_writes == g_matrix_writes &&
                      std::memcmp(last_world, g_world.data(), sizeof(last_world)) == 0 &&
                      std::memcmp(last_view, g_view.data(), sizeof(last_view)) == 0 &&
                      std::memcmp(last_projection, g_projection.data(), sizeof(last_projection)) == 0 &&
                      g_uniforms[kWorld].count == 16u && g_uniforms[kWorldView].count == 16u && g_uniforms[kProjection].count == 16u;
#if !defined(__vita__)
    {
        // Research (PSPRECOMP_BURNOUT_CAR_SAME): car flushes' matrix memo hits, and why it misses.
        static const bool research = std::getenv("PSPRECOMP_BURNOUT_CAR_SAME") != nullptr;
        static std::uint64_t n = 0u, hit = 0u, writes = 0u, world = 0u, view = 0u, last = 0u;
        if (research && g_car_flush) {
            ++n;
            if (same) ++hit;
            else if (last_writes != g_matrix_writes) ++writes;
            else if (std::memcmp(last_world, g_world.data(), sizeof(last_world)) != 0) ++world;
            else ++view;
            if (g_stats.frames / 300u != last / 300u) {
                std::fprintf(stderr, "[carmat] %.1f car flushes/frame: same %.1f, other matrix writes %.1f, world %.1f, view/other %.1f\n", n / 300.0, hit / 300.0,
                             writes / 300.0, world / 300.0, view / 300.0);
                n = hit = writes = world = view = 0u;
            }
            last = g_stats.frames;
        }
    }
#endif
    if (same) return;
    have_last = true;
    last_batch_world = g_batch_world;
    std::memcpy(last_world, g_world.data(), sizeof(last_world));
    std::memcpy(last_view, g_view.data(), sizeof(last_view));
    std::memcpy(last_projection, g_projection.data(), sizeof(last_projection));
    // PSP 4x3 matrices are row-vector (v * M); GL wants column-major M^T.
    float world[16]{}, view[16]{}, world_view[16]{};
    static constexpr float kIdentity[12]{1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f};
    const float *world_rows = g_batch_world ? kIdentity : g_world.data();
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 3; ++c) {
            world[r * 4 + c] = world_rows[r * 3 + c];
            view[r * 4 + c] = g_view[r * 3 + c];
        }
    world[15] = view[15] = 1.0f;
    // Row-vector convention: v * world * view.
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c) {
            float sum = 0.0f;
            for (int k = 0; k < 4; ++k) sum += world[r * 4 + k] * view[k * 4 + c];
            world_view[r * 4 + c] = sum;
        }
    // A row-vector matrix stored row-major is exactly a column-major GL matrix.
    uniform_matrix(kWorld, world);
    uniform_matrix(kWorldView, world_view);
    uniform_matrix(kProjection, g_projection.data());
    last_writes = g_matrix_writes;  // ours: no one else has changed them since
}

std::uint32_t upload_vertex_state(bool through);
void bind_vertices();

// After the GL state changed behind the caches' back (deferred ops).
void invalidate_record_caches() {
    // The render target stays: deferred ops only join the frame while their
    // target is still bound, and rebinding it would start a new GPU scene.
    const GLuint framebuffer = g_state.framebuffer;
    const int viewport_w = g_state.viewport_w, viewport_h = g_state.viewport_h;
    forget_state();
    g_state.framebuffer = framebuffer;
    g_state.viewport_w = viewport_w;
    g_state.viewport_h = viewport_h;
    for (auto &uniform : g_uniforms) {
        uniform.count = 0u;
        uniform.hash = 0u;
    }
    g_uniform_hashes.fill(0u);
    g_lighting_dirty = true;
}

void splice_deferred() {
    if (g_deferred_ops.empty()) return;
    g_frame.ops.insert(g_frame.ops.end(), g_deferred_ops.begin(), g_deferred_ops.end());
    g_deferred_ops.clear();
    for (GLint *sampling : g_deferred_sampling) sampling[0] = sampling[1] = sampling[2] = sampling[3] = -1;
    g_deferred_sampling.clear();
    invalidate_record_caches();
    ++g_deferred_splices;
}

std::string trace_batch_box();  // diagnostic, defined after the batch layout
// 2D draws held to group them by target (see HeldDraw).
bool hold_2d_draw(std::uint32_t key);  // (see HeldDraw)
void emit_held_draws();
void soften_sun_glare(std::uint32_t key);  // (see g_sun_glare)
// Through-mode batch: rightmost x and top y (PSP pixels); false for 3D.
bool batch_extent(int &x1, int &y0);

// gl-98 per-scene regions (decode thread): the scene being recorded.
struct SceneRegion {
    std::size_t op_index{SIZE_MAX};  // its ValidRegion op in g_frame.ops
    GLuint framebuffer{~0u};
    int width{}, height{}, scale{8};
    int x1{}, y0{};                  // PSP pixels reached
    bool full{};
};
SceneRegion g_scene;
std::uint64_t g_scene_count{}, g_scene_area{}, g_scene_full_area{};  // stats
// Depth and stencil across a target's scenes in a frame. vitaGL neither
// stores nor reloads them between scenes, so a target left for another one
// and drawn again starts with no depth: the car showroom draws its backdrop
// (depth cleared), the paint's reflection into a small target, then the car,
// depth-tested against nothing it could pass. A scene that tests depth or
// stencil after an earlier scene of its target wrote them reloads them, and
// that earlier scene stores them (third word of the ValidRegion op).
struct DepthCarry {
    std::uint64_t frame{~0ull};
    std::size_t last_op{SIZE_MAX};  // ValidRegion op of the target's latest scene
    std::size_t prev_op{SIZE_MAX};  // ... of the scene before it, if it left depth
    bool written{};                 // the latest scene wrote depth or stencil (or loaded them)
    bool loading{};                 // the latest scene reloads them
};
std::unordered_map<GLuint, DepthCarry> g_depth_carry;
std::uint64_t g_depth_reloads{};  // stats: scenes that reload depth

// Writes the ended scene's region into its placeholder. The GPU processes
// columns [0, x1] and, as PSP rows sit upside down in the FBO, GXM rows
// [0, height - y0]: the PSP rows from y0 down.
void close_scene() {
    if (g_scene.op_index != SIZE_MAX && g_scene.op_index + 2u < g_frame.ops.size()) {
        const int full_w = g_scene.width * g_scene.scale / 8, full_h = g_scene.height * g_scene.scale / 8;
        int w = full_w, h = full_h;
        if (!g_scene.full) {
            w = std::clamp((g_scene.x1 + 1) * g_scene.scale / 8 + 2, 1, full_w);
            h = std::clamp((g_scene.height - g_scene.y0 + 1) * g_scene.scale / 8 + 2, 1, full_h);
        }
        g_frame.ops[g_scene.op_index + 1u] = static_cast<std::uint32_t>(w);
        g_frame.ops[g_scene.op_index + 2u] = static_cast<std::uint32_t>(h);
        static const long region_trace = [] {
            const char *v = std::getenv("PSPRECOMP_BURNOUT_REGION_TRACE");
            return v != nullptr ? std::atol(v) : -1L;
        }();
        if (region_trace >= 0 && g_stats.frames == static_cast<std::uint64_t>(region_trace))
            std::fprintf(stderr, "[region] fb %u: %dx%d of %dx%d%s\n", g_scene.framebuffer, w, h, full_w, full_h, g_scene.full ? " (3D)" : "");
        ++g_scene_count;
        g_scene_area += static_cast<std::uint64_t>(w) * static_cast<std::uint64_t>(h);
        g_scene_full_area += static_cast<std::uint64_t>(full_w) * static_cast<std::uint64_t>(full_h);
    }
    g_scene.op_index = SIZE_MAX;
}

// The GPU scene ends whatever is drawn next (swap, read back, new target).
void end_scene() {
    close_scene();
    g_scene.framebuffer = ~0u;
}

#if defined(PERF_COUNTERS)
constexpr bool kFlushDetail = true;
#else
constexpr bool kFlushDetail = false;  // no extra clock reads in the players' builds
#endif
double g_flush_texture_ms{}, g_flush_state_ms{}, g_flush_tail_ms{}, g_flush_matrices_ms{}, g_flush_vertex_state_ms{}, g_flush_target_ms{};
// gxm50 (measurement): a car record's draw flush (set around it), timed with
// the record (one in 4); the car parts of flush: target, matrices, vertex
// state and bones, texture, state, tail, then before the flush and whole.
bool g_car_timed{};  // (car_record_draw below)
// gxm56: the car path's part timers (state values, before the flush, the
// flush's parts) read the clock ~13 times a timed record, ~13 us counted as
// its work: only with ux0:data/burnout/car_detail.txt (PC:
// PSPRECOMP_BURNOUT_CAR_DETAIL). The whole record stays timed (1 in 4);
// so do the GL thread's mesh draws, their GXM parts only with it.
const bool g_car_detail = [] {
#if defined(__vita__)
    if (std::FILE *f = std::fopen("ux0:data/burnout/car_detail.txt", "rb")) { std::fclose(f); return true; }
    return false;
#else
    return std::getenv("PSPRECOMP_BURNOUT_CAR_DETAIL") != nullptr;
#endif
}();

double g_car_flush_ms[8]{};
double g_car_pre_started{};
// Fixed table (the log reads and clears it from another thread: a race only
// miscounts). Key 0: free.
struct FlushKind {
    std::uint32_t key{};
    std::uint64_t batches{}, vertices{};
};
std::array<FlushKind, 64> g_flush_kinds{};
void count_flush_kind(std::uint32_t key, std::uint32_t vertices) {
    key |= 0x20000000u;  // never 0
    for (std::uint32_t i = 0u, h = (key * 2654435761u) >> 26u; i < 64u; ++i, h = (h + 1u) & 63u) {
        FlushKind &k = g_flush_kinds[h];
        if (k.key == 0u) k.key = key;
        if (k.key == key) {
            ++k.batches;
            k.vertices += vertices;
            return;
        }
    }
}
double g_snapshot_probe_ms{};
std::uint64_t g_snapshot_probe_bytes{};  // decode thread, sampled 1 in 16 (2026-11-13)
void flush() {
    if (g_batch_runs.empty() || !g_drawing) {
        g_batch_indices.clear();
        g_batch_runs.clear();
        g_batch_index_total = 0u;
        g_batch.clear();
        g_batch_count = 0u;
        g_batch_in_place = nullptr;
        return;
    }
    const std::uint32_t outer_phase = phase;
    phase = 6u;
    {
        // 2026-11-19 (native producers): batches the decode flushes, by
        // vertex type and whether in place (static) or copied, for the log.
        const std::uint32_t key = (g_batch_vtype & 0x00FFFFFFu) | (g_batch_in_place != nullptr ? 0x80000000u : 0u) | (g_mesh_play != nullptr ? 0x40000000u : 0u);
        count_flush_kind(key, g_batch_count);
    }
#if !defined(__vita__)
    {
        // Research (PSPRECOMP_BURNOUT_CAR_STATE, 2026-11-19, native cars):
        // for the car/sub-object vertex formats, how many distinct values
        // each group of inherited GE state takes within a frame.
        static const bool research = std::getenv("PSPRECOMP_BURNOUT_CAR_STATE") != nullptr;
        const std::uint32_t vt = g_batch_vtype & 0x00FFFFFFu;
        if (research && (vt == 0x122u || vt == 0x14322u)) {
            static std::uint64_t draws = 0u, last = 0u;
            static std::map<int, std::map<std::uint64_t, std::uint64_t>> groups;
            const auto group = [&](int id, std::initializer_list<std::pair<std::uint32_t, std::uint32_t>> ranges) {
                std::uint64_t h = 0xCBF29CE484222325ull;
                for (const auto &[lo, hi] : ranges)
                    for (std::uint32_t r = lo; r <= hi; ++r) h = (h ^ g_commands[r]) * 0x100000001B3ull;
                ++groups[id][h];
            };
            group(0, {{0x17u, 0x1Bu}, {0x50u, 0x54u}, {0x56u, 0x57u}, {0x5Bu, 0x5Eu}, {0x60u, 0x92u}});  // lights (not 0x55/0x58/0x5F)
            group(1, {{0x1Fu, 0x1Fu}, {0xCDu, 0xCFu}});                  // fog
            group(2, {{0x21u, 0x22u}, {0xDBu, 0xE7u}, {0x5Fu, 0x5Fu}});  // blend, alpha, masks
            group(3, {{0xC0u, 0xC9u}});                                  // texture mapping and env
            group(5, {{0x55u, 0x55u}, {0x58u, 0x58u}, {0x5Fu, 0x5Fu}});  // material ambient, alpha, 0x5F
            {
                std::uint64_t h = 0xCBF29CE484222325ull;
                const auto add = [&](const float *f, int n) { for (int i = 0; i < n; ++i) { std::uint32_t u; std::memcpy(&u, &f[i], 4u); h = (h ^ u) * 0x100000001B3ull; } };
                add(g_projection.data(), 16);
                ++groups[4][h];
            }
            {
                // Which light registers differ from the previous car draw.
                static std::array<std::uint32_t, 256> previous{};
                static std::array<std::uint64_t, 256> changed{};
                for (std::uint32_t r : {0x17u, 0x18u, 0x19u, 0x1Au, 0x1Bu, 0x50u, 0x51u, 0x53u, 0x54u, 0x56u, 0x57u, 0x5Bu, 0x5Cu, 0x5Du, 0x5Eu})
                    if (g_commands[r] != previous[r]) ++changed[r], previous[r] = g_commands[r];
                for (std::uint32_t r = 0x60u; r <= 0x92u; ++r)
                    if (g_commands[r] != previous[r]) ++changed[r], previous[r] = g_commands[r];
                if (g_stats.frames / 300u != last / 300u) {
                    std::fprintf(stderr, "[carlights] changes over 300 frames by register:");
                    for (std::uint32_t r = 0u; r < 256u; ++r)
                        if (changed[r] != 0u) std::fprintf(stderr, " %02X:%llu", r, static_cast<unsigned long long>(changed[r]));
                    std::fputc(10, stderr);
                    changed.fill(0u);
                }
            }
            ++draws;
            if (g_stats.frames / 300u != last / 300u) {
                std::fprintf(stderr, "[carstate] %.1f draws/frame; distinct values over 300 frames: lighting %zu, fog %zu, blend/alpha %zu, texture env %zu, projection %zu, material 55/58/5F %zu; lights top:",
                             draws / 300.0, groups[0].size(), groups[1].size(), groups[2].size(), groups[3].size(), groups[4].size(), groups[5].size());
                std::vector<std::uint64_t> counts;
                for (const auto &[h, n] : groups[0]) counts.push_back(n);
                std::sort(counts.rbegin(), counts.rend());
                for (std::size_t i = 0; i < counts.size() && i < 6u; ++i) std::fprintf(stderr, " %.1f", counts[i] / 300.0);
                std::fputc(10, stderr);
                groups.clear();
                draws = 0u;
            }
            last = g_stats.frames;
        }
    }
#endif
#if defined(PERF_COUNTERS)
    {
        // Measurement (2026-11-15, flush on another core?): the cost of
        // copying what a flush reads (the command registers, the matrices,
        // the batch's runs and indices) into a ring, as a decode thread
        // handing flushes to another thread would. Nothing reads the copy.
        static const bool probe = [] {
            std::FILE *f = std::fopen("ux0:data/burnout/snapshot_probe.txt", "rb");
            if (f != nullptr) std::fclose(f);
            return f != nullptr;
        }();
        if (probe) {
            static std::vector<std::uint8_t> ring(1u << 20u);
            static std::size_t at = 0u;
            static std::uint32_t n = 0u;
            const bool timed_copy = (n++ & 15u) == 0u;
            const double copy_started = timed_copy ? host_now_ms() : 0.0;
            const std::size_t need = sizeof(g_commands) + 48u * 3u + 64u + g_batch_runs.size() * 4u + g_batch_indices.size() * 2u + 64u;
            if (at + need > ring.size()) at = 0u;
            std::uint8_t *out = ring.data() + at;
            std::memcpy(out, g_commands.data(), sizeof(g_commands));
            out += sizeof(g_commands);
            std::memcpy(out, g_world.data(), 48u);
            std::memcpy(out + 48u, g_view.data(), 48u);
            std::memcpy(out + 96u, g_texgen.data(), 48u);
            std::memcpy(out + 144u, g_projection.data(), 64u);
            out += 208u;
            std::memcpy(out, g_batch_runs.data(), g_batch_runs.size() * 4u);
            out += g_batch_runs.size() * 4u;
            std::memcpy(out, g_batch_indices.data(), g_batch_indices.size() * 2u);
            at += need;
            if (timed_copy) g_snapshot_probe_ms += (host_now_ms() - copy_started) * 16.0;
            g_snapshot_probe_bytes += need;
        }
    }
#endif
#if !defined(__vita__)
    {
        // Research (PSPRECOMP_BURNOUT_CAR_SAME, step 2): car draws whose GE
        // state equals the previous car draw's (but for the vertex address,
        // type, primitive, world and bones), with no other draw in between.
        static const bool research = std::getenv("PSPRECOMP_BURNOUT_CAR_SAME") != nullptr;
        static std::array<std::uint32_t, 256> previous{};
        static std::uint64_t prev_clut = 0u, flushes = 0u, prev_flush = ~0ull, draws = 0u, same = 0u, same_any = 0u, last = 0u;
        static std::array<std::uint64_t, 256> differs{};
        ++flushes;
        if (research && g_car_flush) {
            ++draws;
            bool equal = g_clut_hash == prev_clut;
            for (std::uint32_t r = 0u; r < 256u; ++r) {
                if (r == 0x01u || r == 0x02u || r == 0x04u || r == 0x10u || r == 0x12u || r == 0x2Au || r == 0x2Bu || r == 0x3Au || r == 0x3Bu) continue;
                if (g_commands[r] != previous[r]) equal = false, ++differs[r];
            }
            if (equal) ++same_any;
            if (equal && prev_flush + 1u == flushes) ++same;
            previous = g_commands;
            prev_clut = g_clut_hash;
            prev_flush = flushes;
            if (g_stats.frames / 300u != last / 300u) {
                std::fprintf(stderr, "[carsame] %.1f car draws/frame, same state as the previous car draw %.1f (%.1f with no draw between); differing registers:",
                             draws / 300.0, same_any / 300.0, same / 300.0);
                for (std::uint32_t r = 0u; r < 256u; ++r)
                    if (differs[r] >= 300u) std::fprintf(stderr, " %02X:%.1f", r, differs[r] / 300.0);
                std::fputc(10, stderr);
                differs.fill(0u);
                draws = same = same_any = 0u;
            }
            last = g_stats.frames;
        }
    }
#endif
    // A clock read costs about 1 us on the Vita and there are ~450 draws a
    // frame: one in 16 is timed and counts for 16.
    static std::uint32_t timed_draws = 0u;
    const bool car_timed = g_car_flush && g_car_timed;
    const bool timed = car_timed || (!g_car_flush && (timed_draws++ & 15u) == 0u);
    const double w = car_timed ? 4.0 : 16.0;
    const double started = timed ? host_now_ms() : 0.0;
    const std::uint32_t address = cmd(0x9Cu);
    const std::uint32_t stride = cmd(0x9Du) & 0x7FCu;
    if (hold_2d_draw(target_key(address))) {
        g_batch_indices.clear();
        g_batch_runs.clear();
        g_batch_index_total = 0u;
        g_batch.clear();
        g_batch_count = 0u;
        g_batch_in_place = nullptr;
        phase = outer_phase;
        return;
    }
    phase = 16u;
    soften_sun_glare(target_key(address));
    RenderTarget &target = render_target(target_key(address), stride);
    // (Its counters: the last target's kept until the counters are reset.)
    static std::uint32_t use_key = UINT32_MAX;
    static std::uint64_t use_generation = ~0ull;
    static TargetUse *use_last = nullptr;
    if (use_last == nullptr || use_key != target_key(address) || use_generation != g_gpu_generation) {
        use_key = target_key(address);
        use_generation = g_gpu_generation;
        use_last = &g_gpu.targets[use_key];
    }
    TargetUse &use = *use_last;
    use.width = target.width;
    ++use.draws;
    ++g_gpu.draws;
    bool deferred_draw = false;
    if (g_reorder_cutouts) {
        // Depth-tested, depth-writing, unblended and unmasked: such draws
        // commute (but for exact depth ties). Alpha-tested textured ones
        // wait; anything else first lets the waiting ones through.
        const bool clear = (cmd(0xD3u) & 1u) != 0u;
        const std::uint32_t depth_func = cmd(0xDEu) & 7u;
        // A stencil that always passes and is only replaced where the depth
        // test passes ends up as the nearest draw's, in any order (the
        // scenery's: always, keep on depth fail, replace).
        const std::uint32_t stencil_ops = cmd(0xDDu);
        const bool stencil_by_depth = (cmd(0xDCu) & 7u) == 1u && ((stencil_ops >> 8u) & 7u) == 0u &&
                                      (((stencil_ops >> 16u) & 7u) == 0u || ((stencil_ops >> 16u) & 7u) == 2u);
        const bool plain = !clear && (g_batch_vtype & 0x800000u) == 0u && (cmd(0x21u) & 1u) == 0u &&
                           (cmd(0x23u) & 1u) != 0u && (cmd(0xE7u) & 1u) == 0u && depth_func >= 4u &&
                           ((cmd(0x24u) & 1u) == 0u || stencil_by_depth) && (cmd(0x28u) & 1u) == 0u && (cmd(0xE8u) & 0xFFFFFFu) == 0u &&
                           !((cmd(0x27u) & 1u) != 0u && (cmd(0xD8u) & 3u) != 1u);
        const bool cutout = plain && (cmd(0x1Eu) & 1u) != 0u && (cmd(0x22u) & 1u) != 0u && (cmd(0xDBu) & 7u) != 1u;
        static int debug_left = std::getenv("PSPRECOMP_BURNOUT_REORDER_DEBUG") != nullptr ? 40 : 0;
        static unsigned debug_seen = 0u;
        if (debug_left > 0 && (cmd(0x22u) & 1u) != 0u && (cmd(0xDBu) & 7u) != 1u && (cmd(0x1Eu) & 1u) != 0u && (++debug_seen % 997u) == 0u) {
            --debug_left;
            std::fprintf(stderr, "[reorder] clear %d through %d blend %u ztest %u zmask %06X zfunc %u stencil %u logic %u pmask %06X ctest %u/%u atest %06X sfunc %06X sop %06X\n",
                         clear ? 1 : 0, (g_batch_vtype & 0x800000u) != 0u ? 1 : 0, cmd(0x21u) & 1u, cmd(0x23u) & 1u, cmd(0xE7u) & 0xFFFFFFu,
                         depth_func, cmd(0x24u) & 1u, cmd(0x28u) & 1u, cmd(0xE8u) & 0xFFFFFFu, cmd(0x27u) & 1u, cmd(0xD8u) & 3u,
                         cmd(0xDBu) & 0xFFFFFFu, cmd(0xDCu) & 0xFFFFFFu, cmd(0xDDu) & 0xFFFFFFu);
        }
        if (!plain || (!g_deferred_ops.empty() && g_deferred_target != target.framebuffer)) splice_deferred();
        if (cutout) {
            invalidate_record_caches();
            g_recording_deferred = true;
            g_deferred_target = target.framebuffer;
            deferred_draw = true;
            ++g_deferred_draws;
        }
    }
    // A deferred draw's ops end here, whichever way flush returns.
    struct DeferredScope {
        bool active;
        ~DeferredScope() {
            if (!active) return;
            g_recording_deferred = false;
            invalidate_record_caches();
        }
    } deferred_scope{deferred_draw};
    const int frame_q = g_dynamic_q != 0 ? g_dynamic_q : g_scale;
    if (target.dynamic && target.draw_q != frame_q) {
        // Drawn into this level's framebuffer from now on (sampled before
        // that, the previous level's texture is still the one used), bound
        // with its viewport and scissor.
        if (!g_valid_region) {
            const int level = std::clamp((g_scale - frame_q) / 2, 0, 3);
            target.framebuffer = target.level_framebuffer[level];
            target.texture = target.level_texture[level];
        }
        target.draw_q = frame_q;
        for (GLint &value : target.sampling) value = -1;
        g_state.framebuffer = ~0u;
        g_state.viewport_w = g_state.viewport_h = -1;
        g_state.scissor[0] = -1;
    }
    if (g_state.framebuffer != target.framebuffer) {
        g_state.framebuffer = target.framebuffer;
        record(Op::BindFramebuffer, {target.framebuffer, target.dynamic ? static_cast<std::uint32_t>(target.draw_q) : 0u});
        // Viewport and scissor are scaled by the bound target's scale: set
        // again (two targets of the same PSP size can have other scales).
        g_state.viewport_w = g_state.viewport_h = -1;
        g_state.scissor[0] = -1;
        ++use.binds;
        ++g_gpu.switches;
    }
    if (g_tight_regions) {  // dynamic valid-region targets too: their scenes at draw_q
        // vitaGL begins a GPU scene at the first draw into another framebuffer
        // than the scene's; the region it is given there must hold every draw
        // until the next one. A placeholder op is patched when the scene ends.
        if (g_scene.framebuffer != target.framebuffer) {
            close_scene();
            g_scene.op_index = g_frame.ops.size();
            record(Op::ValidRegion, {0u, 0u, 0u});
            DepthCarry &carry = g_depth_carry[target.framebuffer];
            const bool same_frame = carry.frame == g_stats.frames;
            carry.prev_op = same_frame && carry.written ? carry.last_op : SIZE_MAX;
            carry.frame = g_stats.frames;
            carry.last_op = g_scene.op_index;
            carry.written = false;
            carry.loading = false;
            g_scene.framebuffer = target.framebuffer;
            g_scene.width = target.width;
            g_scene.height = target.height;
            g_scene.scale = target.dynamic ? target.draw_q : target.draw_q != 0 ? target.draw_q : g_scale;
            g_scene.x1 = 0;
            g_scene.y0 = target.height;
            g_scene.full = false;
        }
        if (!g_scene.full) {
            int x1 = 0, y0 = 0;
            if (g_recording_deferred || !batch_extent(x1, y0)) {
                g_scene.full = true;
            } else {
                g_scene.x1 = std::max(g_scene.x1, x1);
                g_scene.y0 = std::min(g_scene.y0, y0);
            }
        }
    }
    if (g_state.viewport_w != target.width || g_state.viewport_h != target.height) {
        g_state.viewport_w = target.width;
        g_state.viewport_h = target.height;
        record(Op::Viewport, {static_cast<std::uint32_t>(target.width), static_cast<std::uint32_t>(target.height)});
    }
    const bool clear_mode = (cmd(0xD3u) & 1u) != 0u;
    const bool through = (g_batch_vtype & 0x800000u) != 0u;
    const double matrices_started = kFlushDetail && timed ? host_now_ms() : 0.0;
    phase = 17u;  // gxm5: finer flush phases (16 target, 17 matrices, 18 lighting, 19 uniforms, 20 states, 21 program)
    if (!through) upload_matrices();
    const double vertex_state_started = kFlushDetail && timed ? host_now_ms() : 0.0;
    phase = 18u;
    std::uint32_t vertex_variant = upload_vertex_state(through);
    phase = 19u;
    if (g_batch_skin) {
        // gxm60: the bones change draw after draw; their slot's hash (read only
        // by the static templates' fingerprint) is a write count, not the
        // values hashed (up to 864 bytes a merged car draw).
        static std::uint64_t bone_writes = 0u;
        uniform4v_hashed(kBones, g_skin_columns.data(), static_cast<int>(g_skin_vec4s), 0xB0E5000000000000ull | ++bone_writes);
        vertex_variant |= 1u << 28u;
    }
    if (kFlushDetail && timed) {
        const double now = host_now_ms();
        g_flush_matrices_ms += (vertex_state_started - matrices_started) * w;
        g_flush_vertex_state_ms += (now - vertex_state_started) * w;
        g_flush_target_ms += (matrices_started - started) * w;
        if (car_timed) {
            g_car_flush_ms[0] += (matrices_started - started) * w;
            g_car_flush_ms[1] += (vertex_state_started - matrices_started) * w;
            g_car_flush_ms[2] += (now - vertex_state_started) * w;
            g_car_flush_ms[4] -= (now - started) * w;  // (state: the rest)
        }
    }
    uniform4(kViewport, float24(cmd(0x42u)), float24(cmd(0x43u)),
             float24(cmd(0x45u)) - static_cast<float>(cmd(0x4Cu) & 0xFFFFu) / 16.0f,
             float24(cmd(0x46u)) - static_cast<float>(cmd(0x4Du) & 0xFFFFu) / 16.0f);
    const bool fog = !through && !clear_mode && (cmd(0x1Fu) & 1u) != 0u;
    uniform4(kDepth, float24(cmd(0x44u)), float24(cmd(0x47u)), through ? 1.0f : 0.0f, fog ? 1.0f : 0.0f);
    uniform4(kTarget, static_cast<float>(target.width), static_cast<float>(target.height), 0.0f, 0.0f);
    uniform4(kFog, float24(cmd(0xCDu)), float24(cmd(0xCEu)), 0.0f, 0.0f);
    const std::uint32_t fog_color = cmd(0xCFu);
    uniform4(kFogColor, static_cast<float>(fog_color & 0xFFu) / 255.0f,
                static_cast<float>((fog_color >> 8u) & 0xFFu) / 255.0f, static_cast<float>((fog_color >> 16u) & 0xFFu) / 255.0f, 1.0f);

    const bool textured = !clear_mode && (cmd(0x1Eu) & 1u) != 0u;
    if (textured) {
        phase = 7u;
        const double tex_started = kFlushDetail && timed ? host_now_ms() : 0.0;
        TEX_AUDIT(g_tex_timed = timed;)
        const auto texmap = bind_texture(*g_memory);
        if (kFlushDetail && timed) {
            const double tex_ms = (host_now_ms() - tex_started) * w;
            g_flush_texture_ms += tex_ms;
            if (car_timed) g_car_flush_ms[3] += tex_ms, g_car_flush_ms[4] -= tex_ms;
        }
        phase = 8u;
        uniform4(kTexMap, texmap[0], texmap[1], texmap[2], texmap[3]);
    }
    phase = 20u;
    const std::uint32_t texfunc = cmd(0xC9u);
    uniform4(kTexEnv, textured ? 1.0f : 0.0f, static_cast<float>(std::min<std::uint32_t>(texfunc & 7u, 4u)),
                (texfunc & 0x100u) != 0u ? 1.0f : 0.0f, (texfunc & 0x10000u) != 0u ? 1.0f : 0.0f);
    const std::uint32_t env = cmd(0xCAu);
    uniform4(kEnvColor, static_cast<float>(env & 0xFFu) / 255.0f, static_cast<float>((env >> 8u) & 0xFFu) / 255.0f,
                static_cast<float>((env >> 16u) & 0xFFu) / 255.0f, 1.0f);
    const std::uint32_t alpha_test = cmd(0xDBu);
    const bool alpha_enabled = !clear_mode && (cmd(0x22u) & 1u) != 0u;
    // w: the bound of the fast alpha test (ATFAST), alpha * 255 against it.
    const float alpha_ref = static_cast<float>((alpha_test >> 8u) & 0xFFu);
    uniform4(kAlpha, static_cast<float>(alpha_test & 7u), alpha_ref, alpha_enabled ? 1.0f : 0.0f,
             (alpha_test & 7u) == 7u ? alpha_ref - 0.5f : alpha_ref + 0.5f);
    // Colour test: the sun flare's black quad (alpha only) is drawn with
    // "not equal to black", so on the PSP none of it lands.
    const std::uint32_t color_function = !clear_mode && (cmd(0x27u) & 1u) != 0u ? cmd(0xD8u) & 3u : 1u;
    if (color_function != 1u) {
        const std::uint32_t ref = cmd(0xD9u), mask = cmd(0xDAu);
        const auto channel = [](std::uint32_t value, int i) { return static_cast<float>((value >> (i * 8)) & 0xFFu); };
        uniform4(kColorTest, channel(ref, 0), channel(ref, 1), channel(ref, 2), static_cast<float>(color_function));
        uniform4(kColorMask, channel(mask, 0) != 0.0f ? 1.0f : 0.0f, channel(mask, 1) != 0.0f ? 1.0f : 0.0f,
                 channel(mask, 2) != 0.0f ? 1.0f : 0.0f, 0.0f);
    } else {
        uniform4(kColorTest, 0.0f, 0.0f, 0.0f, 1.0f);
    }

    // Scissor (inclusive PSP rectangle, y down) in GL window coordinates.
    const std::uint32_t s1 = cmd(0xD4u), s2 = cmd(0xD5u);
    const int x1 = static_cast<int>(s1 & 0x3FFu), y1 = static_cast<int>((s1 >> 10u) & 0x3FFu);
    const int x2 = static_cast<int>(s2 & 0x3FFu), y2 = static_cast<int>((s2 >> 10u) & 0x3FFu);
    set_capability(GL_SCISSOR_TEST, g_state.scissor_test, true);
    const int scissor[4]{x1, target.height - (y2 + 1), std::max(0, x2 - x1 + 1), std::max(0, y2 - y1 + 1)};
    if (std::memcmp(scissor, g_state.scissor, sizeof(scissor)) != 0) {
        std::memcpy(g_state.scissor, scissor, sizeof(scissor));
        record(Op::Scissor, {static_cast<std::uint32_t>(scissor[0]), static_cast<std::uint32_t>(scissor[1]),
                             static_cast<std::uint32_t>(scissor[2]), static_cast<std::uint32_t>(scissor[3])});
    }

    bool blend_scaled = false, alpha_out = false;
    if (clear_mode) {
        const std::uint32_t clear = cmd(0xD3u);
        set_capability(GL_BLEND, g_state.blend, false);
        set_capability(GL_DEPTH_TEST, g_state.depth_test, true);
        set_depth(GL_ALWAYS, (clear & 0x400u) != 0u);
        set_color_mask((clear & 0x100u) != 0u, (clear & 0x200u) != 0u);
        // The alpha update clears the stencil too. To 0: the clear colour's
        // alpha is in the vertices, and the game only clears it to 0 so far.
        const bool stencil = (clear & 0x200u) != 0u && stencil_mode() == 0u;
        set_capability(GL_STENCIL_TEST, g_state.stencil_test, stencil);
        if (stencil) set_stencil(GL_ALWAYS, 0u, 0xFFu, GL_REPLACE, GL_REPLACE, GL_REPLACE, 0xFFu);
        // A clear writes depth and stencil: a later scene may test them.
        if (g_tight_regions && g_scene.op_index != SIZE_MAX) g_depth_carry[g_scene.framebuffer].written = true;
        set_capability(GL_CULL_FACE, g_state.cull, false);
        uniform4(kBlendFix, 1.0f, 1.0f, 1.0f, 0.0f);
        uniform4(kAlphaOut, 0.0f, 0.0f, 0.0f, 0.0f);
    } else {
        const BlendShader blend = set_blend();
        uniform4(kBlendFix, blend.scale[0], blend.scale[1], blend.scale[2], blend.scaled ? 1.0f : 0.0f);
        uniform4(kAlphaOut, blend.alpha >= 0.0f ? 1.0f : 0.0f, std::max(blend.alpha, 0.0f), 0.0f, 0.0f);
        blend_scaled = blend.scaled;
        alpha_out = blend.alpha >= 0.0f;
        // Depth writes still happen with the test off.
        set_capability(GL_DEPTH_TEST, g_state.depth_test, true);
        set_depth((cmd(0x23u) & 1u) != 0u ? compare(cmd(0xDEu)) : GL_ALWAYS, (cmd(0xE7u) & 1u) == 0u);
        set_color_mask(true, true);
        if (is_sun_box_draw(textured)) set_color_mask(false, false);
        // Stencil test: on the PSP the stencil is the frame buffer's alpha,
        // written through the alpha write mask. Lakeside marks the lake's
        // pixels 2 and draws the sky's reflection where it equals 2; without
        // the test the reflection covered the lower half of the screen.
        const std::uint32_t func = cmd(0xDCu), op = cmd(0xDDu);
        bool stencil = (cmd(0x24u) & 1u) != 0u && stencil_mode() != 2u;
        if (stencil && stencil_mode() == 1u) {
            // Minimal (diagnostic): only draws that test the stencil or
            // write a non-zero value to it.
            const std::uint32_t ref = (func >> 8u) & (~cmd(0xE9u) & 0xFFu);
            const auto marks = [ref](std::uint32_t o) { return (o == 2u && ref != 0u) || o == 3u || o == 4u; };
            stencil = (func & 7u) != 1u || marks((op >> 8u) & 7u) || marks((op >> 16u) & 7u);
        }
        set_capability(GL_STENCIL_TEST, g_state.stencil_test, stencil);
        if (g_tight_regions && g_scene.op_index != SIZE_MAX) {
            DepthCarry &carry = g_depth_carry[g_scene.framebuffer];
            const bool depth_test = (cmd(0x23u) & 1u) != 0u && (cmd(0xDEu) & 7u) != 1u;
            const bool stencil_test = stencil && (func & 7u) != 1u;
            // 3D draws only: the 2D glows drawn over a race test depth after the
            // effect targets, and reloading it there cost ~1 ms a frame for
            // no visible change.
            if ((depth_test || stencil_test) && !through && !carry.loading && carry.prev_op != SIZE_MAX &&
                carry.prev_op + 3u < g_frame.ops.size() && carry.last_op + 3u < g_frame.ops.size()) {
                g_frame.ops[carry.prev_op + 3u] |= 2u;  // the earlier scene stores
                g_frame.ops[carry.last_op + 3u] |= 1u;  // this one reloads
                carry.loading = true;
                carry.written = true;
                ++g_depth_reloads;
                static const bool why = std::getenv("PSPRECOMP_BURNOUT_DEPTH_TRACE") != nullptr;
                if (why)
                    std::fprintf(stderr, "[depth] frame %llu fb %u: reload for depth %d (func %u, mask %u) stencil %d (func %06X op %06X) through %d blend %d\n",
                                 static_cast<unsigned long long>(g_stats.frames), g_scene.framebuffer, depth_test ? 1 : 0, cmd(0xDEu) & 7u,
                                 cmd(0xE7u) & 1u, stencil_test ? 1 : 0, func & 0xFFFFFFu, op & 0xFFFFFFu, through ? 1 : 0, g_state.blend == 1 ? 1 : 0);
            }
            if ((cmd(0xE7u) & 1u) == 0u || stencil) carry.written = true;
        }
        if (stencil) {
            set_stencil(compare(func), (func >> 8u) & 0xFFu, (func >> 16u) & 0xFFu, stencil_op(op), stencil_op(op >> 8u),
                        stencil_op(op >> 16u), ~cmd(0xE9u) & 0xFFu);
        }
        static const bool no_cull = std::getenv("PSPRECOMP_BURNOUT_NOCULL") != nullptr;
        const bool cull = !no_cull && !through && (cmd(0x1Du) & 1u) != 0u;
        set_capability(GL_CULL_FACE, g_state.cull, cull);
        if (cull) {
            const GLenum front = (cmd(0x9Bu) & 1u) != 0u ? GL_CW : GL_CCW;  // y is flipped on the way to GL
            if (g_state.front_face != front) {
                g_state.front_face = front;
                record(Op::FrontFace, {front});
            }
        }
    }

    // Fragment half of the program variant; texture coordinate modes only
    // matter when textured, alpha test 1 (always) is no test.
    phase = 21u;
    std::uint32_t variant = vertex_variant;
    if (textured) {
        variant |= 1u << 10u | std::min<std::uint32_t>(texfunc & 7u, 4u) << 11u | ((texfunc & 0x100u) != 0u ? 1u : 0u) << 14u |
                   ((texfunc & 0x10000u) != 0u ? 1u : 0u) << 15u | (((variant >> 2u) & 3u) == 1u ? 1u : 0u) << 16u;
    } else {
        variant &= ~0x3Cu;
    }
    if (fog) variant |= 1u << 9u;
    bool alpha_testing = alpha_enabled && (alpha_test & 7u) != 1u;
    if (alpha_testing && !g_keep_discard) {
        // The lowest alpha a fragment can have (filtering and mip levels stay
        // within the texels' range), less one for rounding.
        const std::uint32_t tex_alpha = textured && (texfunc & 0x100u) != 0u ? g_texture_min_alpha : 255u;
        const std::uint32_t func = texfunc & 7u;
        std::uint32_t lowest = g_batch_min_alpha;
        if (textured) lowest = func == 1u ? g_batch_min_alpha : func == 3u && (texfunc & 0x100u) != 0u ? tex_alpha
                                                                                                     : g_batch_min_alpha * tex_alpha / 255u;
        lowest = lowest == 0u ? 0u : lowest - 1u;
        const std::uint32_t ref = (alpha_test >> 8u) & 0xFFu;
        const std::uint32_t mask = (alpha_test >> 16u) & 0xFFu;
        // GREATER / GEQUAL / NOTEQUAL pass for every value above the reference
        // (only with a full mask: a partial one compares masked bits).
        const std::uint32_t test = alpha_test & 7u;
        if (mask == 0xFFu && ((test == 6u && lowest > ref) || (test == 7u && lowest >= ref) || (test == 3u && lowest > ref))) {
            alpha_testing = false;
            ++g_gpu.discards_dropped;
        }
    }
    if (alpha_testing) variant |= 1u << 17u | (alpha_test & 7u) << 18u;
    g_draw_is_cutout = alpha_testing && textured && !clear_mode && g_state.blend == 0;
    g_prepass_eligible = false;
    if (g_cutout_prepass && g_draw_is_cutout && !through) {
        // Depth tested and written, full colour mask, no logic op or colour
        // test, and a stencil that a second pass leaves as it is (always,
        // replaced or kept where the depth test passes).
        const std::uint32_t stencil_ops = cmd(0xDDu);
        const bool stencil_ok = (cmd(0x24u) & 1u) == 0u ||
                                ((cmd(0xDCu) & 7u) == 1u && ((stencil_ops >> 8u) & 7u) == 0u &&
                                 (((stencil_ops >> 16u) & 7u) == 0u || ((stencil_ops >> 16u) & 7u) == 2u));
        g_prepass_eligible = (cmd(0x23u) & 1u) != 0u && (cmd(0xE7u) & 1u) == 0u && (cmd(0xE8u) & 0xFFFFFFu) == 0u &&
                             (cmd(0x28u) & 1u) == 0u && color_function == 1u && stencil_ok && g_state.color_mask != 0;
    }
    if (alpha_testing && !clear_mode && g_state.blend == 0 && color_function == 1u &&
        (g_alpha_blend_test ||
         (g_blend_deferred_cutouts && g_recording_deferred))) {
        variant |= 1u << 26u;
        g_prepass_eligible = false;
        set_capability(GL_BLEND, g_state.blend, true);
        set_blend_func(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        set_blend_equation(GL_FUNC_ADD);
        ++g_gpu.alpha_blended;
    }
    static const bool atest_stats = std::getenv("PSPRECOMP_BURNOUT_ATEST_STATS") != nullptr;
    if (atest_stats && alpha_testing) {
        static std::unordered_map<std::string, int> seen;
        static std::uint64_t calls = 0u;
        char key[160];
        std::snprintf(key, sizeof(key), "func %u ref %u mask %02X tex %d tcc %d texfunc %u texmin %u vmin %u blend %d zwrite %u vtype %06X tex %08X",
                      alpha_test & 7u, (alpha_test >> 8u) & 0xFFu, (alpha_test >> 16u) & 0xFFu, textured ? 1 : 0,
                      (texfunc & 0x100u) != 0u ? 1 : 0, texfunc & 7u, g_texture_min_alpha, g_batch_min_alpha, g_state.blend,
                      (cmd(0xE7u) & 0xFFFFu) == 0u ? 1u : 0u, g_batch_vtype,
                      (cmd(0xA0u) & 0xFFFFF0u) | ((cmd(0xA8u) << 8u) & 0x0F000000u));
        ++seen[key];
        if (++calls % 60000u == 0u) {
            std::vector<std::pair<int, std::string>> top;
            for (const auto &[k, v] : seen) top.push_back({v, k});
            std::sort(top.rbegin(), top.rend());
            for (std::size_t i = 0; i < top.size() && i < 40u; ++i) std::fprintf(stderr, "[atest] %6d %s\n", top[i].first, top[i].second.c_str());
            seen.clear();
        }
    }
    if (g_state.blend == 1) { ++g_gpu.blended; ++use.blended; }
    if (through) { ++g_gpu.through; ++use.through; }
    else ++g_frame_3d_draws;
    if (alpha_testing || color_function != 1u) ++g_gpu.discards;
    if (color_function != 1u) variant |= 1u << 23u | color_function << 24u;
    if (blend_scaled) variant |= 1u << 21u;
    if (alpha_out) variant |= 1u << 22u;
    if (g_state.program != variant) {
        g_state.program = variant;
        record(Op::UseProgram, {variant});
    }

    {
        // Bring-up: PSPRECOMP_BURNOUT_TARGET_TRACE=N lists frame N's draws by target.
        static const long env_frame = [] {
            const char *v = std::getenv("PSPRECOMP_BURNOUT_TARGET_TRACE");
            return v != nullptr ? std::atol(v) : -1L;
        }();
        // Or the frame after a pad screenshot (trace_next_frame).
        const long requested = g_trace_request.exchange(0);
        if (requested != 0) g_trace_pad_frame = static_cast<long>(g_stats.frames) + 1;
        const long trace_frame = g_trace_pad_frame >= 0 && g_stats.frames == static_cast<std::uint64_t>(g_trace_pad_frame) ? g_trace_pad_frame : env_frame;
        // PSPRECOMP_BURNOUT_TARGET_SKIP=A-B leaves out that frame's draws A to B.
        static std::uint64_t index_frame = ~0ull;
        static std::uint32_t draw_index = 0u;
        if (index_frame != g_stats.frames) {
            index_frame = g_stats.frames;
            draw_index = 0u;
        }
        const std::uint32_t index = draw_index++;
        if (trace_frame >= 0 && g_stats.frames == static_cast<std::uint64_t>(trace_frame)) {
            const std::uint32_t texture = (cmd(0xA0u) & 0xFFFFF0u) | ((cmd(0xA8u) << 8u) & 0x0F000000u);
            const bool samples_target = textured && (texture & 0x0F000000u) == 0x04000000u && g_targets.count(target_key(texture)) != 0u;
            std::fprintf(stderr,
                         "[tt] %u target %06X n=%u through=%d masked=%d blend=%d(%06X) sample=%s%06X tex=%08X clear=%d ztest=%d zf=%u zw=%d "
                         "zscale=%g zoff=%g fog=%d(%g,%g,%06X) tfunc=%05X alpha=%d/%06X cull=%d\n",
                         index, target_key(address), g_batch_count, through ? 1 : 0, g_state.color_mask == 0 ? 1 : 0,
                         g_state.blend == 1 ? 1 : 0, cmd(0xDFu) & 0xFFFFFFu, samples_target ? "T" : "-",
                         samples_target ? target_key(texture) : 0u, textured ? texture : 0u, clear_mode ? 1 : 0,
                         (cmd(0x23u) & 1u) != 0u ? 1 : 0, cmd(0xDEu) & 7u, (cmd(0xE7u) & 1u) == 0u ? 1 : 0, float24(cmd(0x44u)),
                         float24(cmd(0x47u)), fog ? 1 : 0, float24(cmd(0xCDu)), float24(cmd(0xCEu)), cmd(0xCFu) & 0xFFFFFFu, texfunc & 0x1FFFFu, alpha_enabled ? 1 : 0, alpha_test & 0xFFFFFFu,
                         (cmd(0x1Du) & 1u) != 0u ? 1 : 0);
            std::fprintf(stderr, "[tt]    scissor %u,%u-%u,%u region %u,%u-%u,%u offset %u,%u\n", (std::fprintf(stderr, "%s", trace_batch_box().c_str()), cmd(0xD4u)) & 0x3FFu, (cmd(0xD4u) >> 10u) & 0x3FFu,
                         cmd(0xD5u) & 0x3FFu, (cmd(0xD5u) >> 10u) & 0x3FFu, cmd(0x15u) & 0x3FFu, (cmd(0x15u) >> 10u) & 0x3FFu,
                         cmd(0x16u) & 0x3FFu, (cmd(0x16u) >> 10u) & 0x3FFu, (cmd(0x4Cu) & 0xFFFFu) >> 4u, (cmd(0x4Du) & 0xFFFFu) >> 4u);
            std::fprintf(stderr, "[tt]    stencil test %u func %06X op %06X; alpha blend fix %06X/%06X; mask %06X/%06X; logic %u\n",
                         cmd(0x24u) & 1u, cmd(0xDCu) & 0xFFFFFFu, cmd(0xDDu) & 0xFFFFFFu, cmd(0xE0u) & 0xFFFFFFu,
                         cmd(0xE1u) & 0xFFFFFFu, cmd(0xE8u) & 0xFFFFFFu, cmd(0xE9u) & 0xFFFFFFu, cmd(0x28u) & 1u);
            if (textured)
                std::fprintf(stderr, "[tt]    texture bufw=%u size=%ux%u format=%u fb format=%u clut=%08X/%06X\n", cmd(0xA8u) & 0x7FFu,
                             1u << (cmd(0xB8u) & 0xFu), 1u << ((cmd(0xB8u) >> 8u) & 0xFu), cmd(0xC3u) & 0xFu, cmd(0xD2u) & 3u,
                             (cmd(0xB0u) & 0xFFFFF0u) | ((cmd(0xB1u) << 8u) & 0x0F000000u), cmd(0xC5u) & 0xFFFFFFu);
            static const std::pair<long, long> skip = [] {
                const char *v = std::getenv("PSPRECOMP_BURNOUT_TARGET_SKIP");
                long a = -1, b = -1;
                if (v != nullptr && std::sscanf(v, "%ld-%ld", &a, &b) != 2) b = a;
                return std::pair<long, long>{a, b};
            }();
            if (static_cast<long>(index) >= skip.first && static_cast<long>(index) <= skip.second) {
                g_batch.clear();
                g_batch_count = 0u;
                g_batch_in_place = nullptr;
                g_batch_indices.clear();
                g_batch_runs.clear();
                g_batch_index_total = 0u;
                phase = outer_phase;
                return;
            }
        }
    }
    const auto skipped_cutout = [&] {
        if (!g_draw_is_cutout || g_skipped_cutouts.empty()) return false;
        const std::uint32_t texture = (cmd(0xA0u) & 0xFFFFF0u) | ((cmd(0xA8u) << 8u) & 0x0F000000u);
        return std::find(g_skipped_cutouts.begin(), g_skipped_cutouts.end(), texture) != g_skipped_cutouts.end();
    };
    const std::uint32_t transparency_probe = g_foliage_probe ? g_foliage_probe_mode.load(std::memory_order_relaxed) : 0u;
    const bool probe_skip = (transparency_probe == 1u && g_draw_is_cutout && g_texture_foliage) ||
                            (transparency_probe == 2u && g_draw_is_cutout) || (transparency_probe == 3u && g_state.blend == 1 && !through);
    if ((g_no_cutouts && g_draw_is_cutout && g_texture_foliage) || skipped_cutout() || probe_skip ||
        (g_hide_3d.load(std::memory_order_relaxed) && (g_batch_vtype & 0x800000u) == 0u)) {
        g_batch.clear();
        g_batch_count = 0u;
        g_batch_in_place = nullptr;
        g_batch_indices.clear();
        g_batch_runs.clear();
        g_batch_index_total = 0u;
        phase = outer_phase;
        return;
    }
    phase = 9u;
    const double tail_started = kFlushDetail && timed ? host_now_ms() : 0.0;
    if (kFlushDetail && timed) g_flush_state_ms += (tail_started - started) * w;
    if (kFlushDetail && car_timed) g_car_flush_ms[4] += (tail_started - started) * w;
    bind_vertices();
    ++g_stats.batches;
    g_stats.vertices += g_batch_count;
    g_batch.clear();
    g_batch_count = 0u;
    g_batch_in_place = nullptr;
    g_batch_indices.clear();
    g_batch_runs.clear();
    g_batch_index_total = 0u;
    if (timed) {
        const double now = host_now_ms();
        g_stats.draw_ms += (now - started) * w;
        if (kFlushDetail) g_flush_tail_ms += (now - tail_started) * w;
        if (kFlushDetail && car_timed) g_car_flush_ms[5] += (now - tail_started) * w, g_car_flush_ms[7] += (now - started) * w;
    }
    phase = outer_phase;
}

// ---------------------------------------------------------------- vertices

std::array<float, 3> normalized(std::array<float, 3> v) {
    const float length = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (!(length > 0.0f)) return {0.0f, 0.0f, 1.0f};
    return {v[0] / length, v[1] / length, v[2] / length};
}

std::array<float, 4> rgb_command(std::uint32_t index, float alpha) {
    const std::uint32_t v = cmd(index);
    return {static_cast<float>(v & 0xFFu) / 255.0f, static_cast<float>((v >> 8u) & 0xFFu) / 255.0f,
            static_cast<float>((v >> 16u) & 0xFFu) / 255.0f, alpha};
}

// PSP vertex lighting state for the vertex shader (layout in kVertexShader).
std::array<float, 30 * 4> lighting_uniforms(bool has_color) {
    std::array<float, 30 * 4> u{};
    const auto put = [&](int slot, std::array<float, 4> v) { std::copy(v.begin(), v.end(), u.begin() + slot * 4); };
    const std::uint32_t update = cmd(0x53u) & (has_color ? 7u : 0u);
    float exponent = float24(cmd(0x5Bu));
    if (!std::isfinite(exponent) || exponent < 0.0f) exponent = 0.0f;
    put(0, {(update & 1u) ? 1.0f : 0.0f, (update & 2u) ? 1.0f : 0.0f, (update & 4u) ? 1.0f : 0.0f, exponent});
    put(1, rgb_command(0x54u, 0.0f));
    put(2, rgb_command(0x5Cu, static_cast<float>(cmd(0x5Du) & 0xFFu) / 255.0f));
    const float material_alpha = static_cast<float>(cmd(0x58u) & 0xFFu) / 255.0f;
    put(3, rgb_command(0x55u, material_alpha));
    put(4, rgb_command(0x56u, material_alpha));
    put(5, rgb_command(0x57u, material_alpha));
    for (std::uint32_t l = 0; l < 4u; ++l) {
        const int base = 6 + static_cast<int>(l) * 6;
        if ((cmd(0x18u + l) & 1u) == 0u) {
            put(base, {0.0f, 0.0f, 0.0f, -1.0f});
            continue;
        }
        const std::uint32_t type_data = cmd(0x5Fu + l);
        const std::uint32_t type = (type_data >> 8u) & 3u;
        std::array<float, 3> vector{float24(cmd(0x63u + l * 3u)), float24(cmd(0x64u + l * 3u)), float24(cmd(0x65u + l * 3u))};
        if (type == 0u) vector = normalized(vector);
        put(base, {vector[0], vector[1], vector[2], static_cast<float>(type)});
        put(base + 1, {float24(cmd(0x7Bu + l * 3u)), float24(cmd(0x7Cu + l * 3u)), float24(cmd(0x7Du + l * 3u)),
                       static_cast<float>(type_data & 3u)});
        const auto direction =
            normalized({float24(cmd(0x6Fu + l * 3u)), float24(cmd(0x70u + l * 3u)), float24(cmd(0x71u + l * 3u))});
        put(base + 2, {direction[0], direction[1], direction[2], float24(cmd(0x8Bu + l))});
        auto ambient = rgb_command(0x8Fu + l * 3u, 1.0f);
        ambient[3] = float24(cmd(0x87u + l));
        put(base + 3, ambient);
        put(base + 4, rgb_command(0x90u + l * 3u, 1.0f));
        put(base + 5, rgb_command(0x91u + l * 3u, 1.0f));
    }
    return u;
}

// Vertex layout: weights, texcoord, colour, normal, position; each aligned to its size.
constexpr std::uint32_t sizes_tc[4]{0, 1, 2, 4}, sizes_col[8]{0, 0, 0, 0, 2, 2, 2, 4};
constexpr std::uint32_t sizes_nrm[4]{0, 1, 2, 4}, sizes_pos[4]{0, 1, 2, 4}, sizes_w[4]{0, 1, 2, 4};

struct VertexLayout {
    std::uint32_t tc{}, col{}, nrm{}, pos{}, stride{};
};

VertexLayout vertex_layout(std::uint32_t vtype) {
    const std::uint32_t tc = vtype & 3u, col = (vtype >> 2u) & 7u, nrm = (vtype >> 5u) & 3u, pos = (vtype >> 7u) & 3u;
    const std::uint32_t weight = (vtype >> 9u) & 3u;
    const std::uint32_t weights = weight != 0u ? ((vtype >> 14u) & 7u) + 1u : 0u;
    std::uint32_t offset = 0u, alignment = 1u;
    const auto place = [&](std::uint32_t size, std::uint32_t n) {
        offset = (offset + size - 1u) & ~(size - 1u);
        const std::uint32_t at = offset;
        offset += size * n;
        alignment = std::max(alignment, size);
        return at;
    };
    VertexLayout layout;
    if (weights != 0u) place(sizes_w[weight], weights);
    layout.tc = tc ? place(sizes_tc[tc], 2u) : 0u;
    layout.col = col >= 4u ? place(sizes_col[col], 1u) : 0u;
    layout.nrm = nrm ? place(sizes_nrm[nrm], 3u) : 0u;
    layout.pos = place(std::max<std::uint32_t>(sizes_pos[pos], 1u), 3u);
    layout.stride = (offset + alignment - 1u) & ~(alignment - 1u);
    return layout;
}

// Batch vertices keep the PSP component formats, which the vertex shader
// scales and converts; each field sits in a 4-byte aligned slot, as GXM
// vertex streams want. Common types already have this layout and are copied
// as one block.
struct BatchLayout {
    std::uint32_t tc{}, col{}, nrm{}, pos{}, stride{};
    std::uint32_t tc_size{}, col_size{}, nrm_size{}, pos_size{};  // bytes per component (colour: whole value)
    bool same_as_psp{};
    bool same_offsets{};  // only the stride differs (padding after the position)
};

BatchLayout batch_layout(std::uint32_t vtype) {
    const std::uint32_t tc = vtype & 3u, col = (vtype >> 2u) & 7u, nrm = (vtype >> 5u) & 3u, pos = (vtype >> 7u) & 3u;
    const auto align4 = [](std::uint32_t v) { return (v + 3u) & ~3u; };
    BatchLayout layout;
    layout.tc_size = sizes_tc[tc];
    layout.col_size = sizes_col[col];
    layout.nrm_size = sizes_nrm[nrm];
    layout.pos_size = std::max<std::uint32_t>(sizes_pos[pos], 1u);
    std::uint32_t offset = 0u;
    layout.tc = offset;
    offset += align4(layout.tc_size * 2u);
    layout.col = offset;
    offset += align4(layout.col_size);
    layout.nrm = offset;
    offset += align4(layout.nrm_size * 3u);
    layout.pos = offset;
    offset += align4(layout.pos_size * 3u);
    layout.stride = offset;
    const VertexLayout psp = vertex_layout(vtype);
    if (psp.stride % 4u == 0u) {
        // The PSP aligns each field to its component size; with a 4-byte
        // multiple stride that layout is used as it is.
        layout.tc = psp.tc;
        layout.col = psp.col;
        layout.nrm = psp.nrm;
        layout.pos = psp.pos;
        layout.stride = psp.stride;
    }
    layout.same_offsets = (tc == 0u || psp.tc == layout.tc) && (layout.col_size == 0u || psp.col == layout.col) &&
                          (nrm == 0u || psp.nrm == layout.nrm) && psp.pos == layout.pos && psp.stride <= layout.stride &&
                          (vtype & 0x600u) == 0u;  // no weights in front
    layout.same_as_psp = layout.same_offsets && psp.stride == layout.stride;
    return layout;
}

void copy_vertex(std::uint8_t *out, const std::uint8_t *in, const BatchLayout &to, const VertexLayout &from) {
    std::memcpy(out + to.tc, in + from.tc, to.tc_size * 2u);
    std::memcpy(out + to.col, in + from.col, to.col_size);
    std::memcpy(out + to.nrm, in + from.nrm, to.nrm_size * 3u);
    std::memcpy(out + to.pos, in + from.pos, to.pos_size * 3u);
}

BatchLayout g_layout;
// Padded in-place vertices (2026-11-15): ux0:data/burnout/pad_in_place_ab.txt
// alternates per 300-frame report, no_pad_in_place.txt off (PC:
// PSPRECOMP_BURNOUT_PAD_IN_PLACE_AB / _NO_PAD_IN_PLACE).
int pad_in_place_setting() {
#if defined(__vita__)
    if (std::FILE *f = std::fopen("ux0:data/burnout/pad_in_place_ab.txt", "rb")) { std::fclose(f); return 2; }
    if (std::FILE *f = std::fopen("ux0:data/burnout/no_pad_in_place.txt", "rb")) { std::fclose(f); return 0; }
#else
    if (std::getenv("PSPRECOMP_BURNOUT_PAD_IN_PLACE_AB") != nullptr) return 2;
    if (std::getenv("PSPRECOMP_BURNOUT_NO_PAD_IN_PLACE") != nullptr) return 0;
#endif
    // Off by default: tex30 A/B on the Vita, 25.9 -> 25.8 ms (no gain).
    return 0;
}
const int g_pad_in_place_setting = pad_in_place_setting();
// The PSP stride of an in-place batch whose stride differs from its layout's
// (the GL thread pads its vertices), else 0.
std::uint32_t batch_source_stride() {
    if (g_batch_in_place == nullptr) return 0u;
    const std::uint32_t psp = vertex_layout(g_batch_vtype).stride;
    return psp != g_layout.stride ? psp : 0u;
}
void copy_vertices(std::uint8_t *out, const std::uint8_t *in, std::uint32_t count, const BatchLayout &to, const VertexLayout &from);

// Fewer GPU scenes on the screen (gl-109). After the 3D, the game makes
// small copies of the screen (the car's 64x64 reflection map 154000, the sun's
// occlusion sample 174000, the bloom 110000) between its 2D draws (sun glare,
// bloom composite, HUD). Each switch away from the screen and back is a new
// GPU scene of the whole 1024x544 target (~7 ms on the Vita). So every 2D draw
// after the first one into another target is held, and they are drawn at the
// next 3D draw or at the frame's end, grouped: the other targets' draws then
// the screen's, or the screen's first when they are all light (small or
// see-through: HUD, haze) and none samples the others' targets (a plain race
// frame then has one screen scene: its reflection map gets the HUD, in a
// 64x64 blur). Each group keeps its order; a copy then may lack (or show) the
// light 2D draws it had (or not) in the game's order, nothing else moves.
// PSPRECOMP_BURNOUT_NO_HOLD=1 turns it off, PSPRECOMP_BURNOUT_HOLD_DEBUG
// logs the order chosen.
struct HeldDraw {
    std::array<std::uint32_t, 256> commands{};
    std::vector<std::uint8_t> batch;
    std::vector<std::uint16_t> indices;
    std::vector<std::uint32_t> runs;
    std::uint32_t count{}, vtype{}, min_alpha{}, index_total{};
    std::uint32_t target{};             // its target's key
    std::uint32_t sampled{UINT32_MAX};  // the target it samples, if any
    bool light{};                       // small or see-through
    BatchLayout layout;
    std::array<std::uint8_t, 1024> clut{};  // the palette loaded then (the HUD's textures are paletted)
    std::uint64_t clut_hash{};
    std::uint32_t clut_loaded{}, clut_max{};
};
std::vector<HeldDraw> g_held;
bool g_replaying{};
std::uint32_t g_screen_key{UINT32_MAX};  // the target of this frame's 3D
std::uint64_t g_held_draws{}, g_held_screen_first{}, g_held_others_first{};  // stats

bool small_2d_batch() {
    if ((g_batch_vtype & 0x800000u) == 0u || g_batch_count == 0u) return false;
    const std::uint8_t *vertices = g_batch_in_place != nullptr ? g_batch_in_place : g_batch.data();
    const std::uint32_t format = (g_batch_vtype >> 7u) & 3u;
    float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
    for (std::uint32_t i = 0; i < g_batch_count; ++i) {
        const std::uint8_t *p = vertices + i * g_layout.stride + g_layout.pos;
        float x = 0.0f, y = 0.0f;
        if (format == 3u) {
            std::memcpy(&x, p, 4);
            std::memcpy(&y, p + 4, 4);
        } else if (format == 2u) {
            std::int16_t v[2];
            std::memcpy(v, p, 4);
            x = v[0];
            y = v[1];
        } else {
            return false;
        }
        x0 = std::min(x0, x);
        y0 = std::min(y0, y);
        x1 = std::max(x1, x);
        y1 = std::max(y1, y);
    }
    if ((x1 - x0) * (y1 - y0) <= 480.0f * 272.0f / 4.0f) return true;
    // Larger: only a see-through one (Lakeside's sun haze, alpha 0x4B, on the
    // whole screen); the showroom's opaque tint is not.
    if (g_layout.col_size != 4u || (cmd(0x21u) & 1u) == 0u) return false;
    for (std::uint32_t i = 0; i < g_batch_count; ++i)
        if (vertices[i * g_layout.stride + g_layout.col + 3u] >= 0x80u) return false;
    return true;
}

// The held draws, in the order chosen (decode thread: at a 3D draw or the
// frame's end; the batch being recorded is kept).
void emit_held_draws() {
    if (g_held.empty() || g_replaying) return;
    bool screen_first = true;
    for (const HeldDraw &held : g_held) {
        if (held.target != g_screen_key) continue;
        bool needs_other = !held.light;
        for (const HeldDraw &other : g_held)
            if (other.target != g_screen_key && other.target == held.sampled) needs_other = true;
        if (needs_other) screen_first = false;
    }
    ++(screen_first ? g_held_screen_first : g_held_others_first);
    static const bool debug = std::getenv("PSPRECOMP_BURNOUT_HOLD_DEBUG") != nullptr;
    if (debug)
        std::fprintf(stderr, "[hold] frame %llu: %zu draws, %s first\n", static_cast<unsigned long long>(g_stats.frames), g_held.size(),
                     screen_first ? "screen" : "others");
    const std::array<std::uint32_t, 256> commands = g_commands;
    clut_now();
    const std::array<std::uint8_t, 1024> clut = g_clut;
    const std::uint64_t clut_hash = g_clut_hash;
    const std::uint32_t clut_loaded = g_clut_loaded, clut_max = g_clut_max;
    const BatchLayout layout = g_layout;
    const std::uint32_t vtype = g_batch_vtype, count = g_batch_count, min_alpha = g_batch_min_alpha, index_total = g_batch_index_total;
    const std::uint8_t *in_place = g_batch_in_place;
    // The batch being recorded, set aside (swapped, not copied: it can be
    // large, and this runs at the frame's first 3D draw).
    decltype(g_batch) batch;
    batch.swap(g_batch);
    decltype(g_batch_indices) indices;
    indices.swap(g_batch_indices);
    std::vector<std::uint32_t> runs;
    runs.swap(g_batch_runs);
    g_replaying = true;
    for (int pass = 0; pass < 2; ++pass)
        for (HeldDraw &held : g_held) {
            const bool on_screen = held.target == g_screen_key;
            if (on_screen != (screen_first == (pass == 0))) continue;
            g_commands = held.commands;
            g_clut = held.clut;
            g_clut_hash = held.clut_hash;
            g_clut_loaded = held.clut_loaded;
            g_clut_max = held.clut_max;
            g_layout = held.layout;
            g_batch.assign(held.batch.begin(), held.batch.end());
            g_batch_in_place = nullptr;
            g_batch_indices.assign(held.indices.begin(), held.indices.end());
            g_batch_runs = held.runs;
            g_batch_count = held.count;
            g_batch_vtype = held.vtype;
            g_batch_min_alpha = held.min_alpha;
            g_batch_index_total = held.index_total;
            flush();
        }
    g_replaying = false;
    g_held.clear();
    g_commands = commands;
    g_clut = clut;
    g_clut_hash = clut_hash;
    g_clut_loaded = clut_loaded;
    g_clut_max = clut_max;
    g_layout = layout;
    g_batch.swap(batch);
    g_batch_in_place = in_place;
    g_batch_indices.swap(indices);
    g_batch_runs.swap(runs);
    g_batch_count = count;
    g_batch_vtype = vtype;
    g_batch_min_alpha = min_alpha;
    g_batch_index_total = index_total;
    forget_state();
}

// The sun's glare (Lakeside's flares and bloom haze): the game adds them to
// the screen after the 3D, 2D draws blended source alpha + fixed (additive).
// Their vertex alpha is scaled by this (1: as the game; the Vita: 0.5, the
// player found it too dazzling). PC: PSPRECOMP_BURNOUT_SUN_GLARE=0.5.
float g_sun_glare = [] {
    const char *value = std::getenv("PSPRECOMP_BURNOUT_SUN_GLARE");
    return value != nullptr ? static_cast<float>(std::atof(value)) : 1.0f;
}();

void soften_sun_glare(std::uint32_t key) {
    if (g_sun_glare >= 1.0f || key != g_screen_key || g_screen_key == UINT32_MAX || (g_batch_vtype & 0x800000u) == 0u ||
        g_batch_count == 0u || (cmd(0x21u) & 1u) == 0u || (cmd(0xDFu) & 0xFu) != 2u || ((cmd(0xDFu) >> 4u) & 0xFu) != 0xAu ||
        g_layout.col_size != 4u)
        return;
    if (g_batch_in_place != nullptr) {  // read in place from the snapshot: copied first
        const std::size_t bytes = static_cast<std::size_t>(g_batch_count) * g_layout.stride;
        g_batch.resize(bytes);
        std::memcpy(g_batch.data(), g_batch_in_place, bytes);
        g_batch_in_place = nullptr;
    }
    for (std::uint32_t i = 0; i < g_batch_count; ++i) {
        std::uint8_t &alpha = g_batch[i * g_layout.stride + g_layout.col + 3u];
        alpha = static_cast<std::uint8_t>(static_cast<float>(alpha) * g_sun_glare + 0.5f);
    }
    g_batch_min_alpha = static_cast<std::uint32_t>(static_cast<float>(g_batch_min_alpha) * g_sun_glare);
}

// In flush, before anything is recorded for the batch: true when it is held.
bool hold_2d_draw(std::uint32_t key) {
    static const bool off = std::getenv("PSPRECOMP_BURNOUT_NO_HOLD") != nullptr;
    if (off || g_replaying) return false;
    if ((g_batch_vtype & 0x800000u) == 0u) {  // 3D: what is held goes first
        emit_held_draws();
        g_screen_key = key;
        return false;
    }
    if (g_screen_key == UINT32_MAX || g_batch_count == 0u || (g_held.empty() && key == g_screen_key)) return false;
    if (g_held.size() >= 96u) {
        emit_held_draws();
        return false;
    }
    HeldDraw held;
    held.commands = g_commands;
    clut_now();
    held.clut = g_clut;
    held.clut_hash = g_clut_hash;
    held.clut_loaded = g_clut_loaded;
    held.clut_max = g_clut_max;
    const std::uint8_t *vertices = g_batch_in_place != nullptr ? g_batch_in_place : g_batch.data();
    if (const std::uint32_t source_stride = batch_source_stride(); source_stride != 0u) {
        held.batch.resize(static_cast<std::size_t>(g_batch_count) * g_layout.stride);
        copy_vertices(held.batch.data(), vertices, g_batch_count, g_layout, vertex_layout(g_batch_vtype));
    } else {
        held.batch.assign(vertices, vertices + static_cast<std::size_t>(g_batch_count) * g_layout.stride);
    }
    held.indices.assign(g_batch_indices.begin(), g_batch_indices.end());
    held.runs = g_batch_runs;
    held.count = g_batch_count;
    held.vtype = g_batch_vtype;
    held.min_alpha = g_batch_min_alpha;
    held.index_total = g_batch_index_total;
    held.layout = g_layout;
    held.target = key;
    const std::uint32_t texture = (cmd(0xA0u) & 0xFFFFF0u) | ((cmd(0xA8u) << 8u) & 0x0F000000u);
    if ((cmd(0x1Eu) & 1u) != 0u && (texture & 0x0F000000u) == 0x04000000u) held.sampled = target_key(texture);
    held.light = small_2d_batch();
    g_held.push_back(std::move(held));
    ++g_held_draws;
    return true;
}

bool batch_extent(int &x1, int &y0) {
    if ((g_batch_vtype & 0x800000u) == 0u || g_batch_count == 0u) return false;
    const std::uint8_t *vertices = g_batch_in_place != nullptr ? g_batch_in_place : g_batch.data();
    const std::uint32_t format = (g_batch_vtype >> 7u) & 3u;
    float right = 0.0f, top = 1e9f;
    for (std::uint32_t i = 0; i < g_batch_count; ++i) {
        const std::uint8_t *p = vertices + i * g_layout.stride + g_layout.pos;
        float x = 0.0f, y = 0.0f;
        if (format == 3u) {
            std::memcpy(&x, p, 4);
            std::memcpy(&y, p + 4, 4);
        } else if (format == 2u) {
            std::int16_t v[2];
            std::memcpy(v, p, 4);
            x = v[0];
            y = v[1];
        } else {
            x = static_cast<std::int8_t>(p[0]);
            y = static_cast<std::int8_t>(p[1]);
        }
        right = std::max(right, x);
        top = std::min(top, y);
    }
    x1 = static_cast<int>(std::ceil(right));
    y0 = std::max(0, static_cast<int>(std::floor(top)));
    return true;
}

// Whether the batch is a small through-mode draw whose texture coordinates
// (texels) all lie inside the texture: wrapping then never shows on the PSP.
bool batch_uv_inside(std::uint32_t width, std::uint32_t height) {
    const std::uint32_t tc = g_batch_vtype & 3u;
    if ((g_batch_vtype & 0x800000u) == 0u || g_batch_count == 0u || g_batch_count > 16u || tc < 2u) return false;
    const std::uint8_t *vertices = g_batch_in_place != nullptr ? g_batch_in_place : g_batch.data();
    const VertexLayout layout = vertex_layout(g_batch_vtype);
    const float w = static_cast<float>(width), h = static_cast<float>(height);
    for (std::uint32_t i = 0; i < g_batch_count; ++i) {
        const std::uint8_t *p = vertices + i * layout.stride + layout.tc;
        float u = 0.0f, v = 0.0f;
        if (tc == 3u) { std::memcpy(&u, p, 4); std::memcpy(&v, p + 4, 4); }
        else { std::uint16_t t[2]; std::memcpy(t, p, 4); u = t[0]; v = t[1]; }
        if (!(u >= 0.0f && u <= w && v >= 0.0f && v <= h)) return false;
    }
    return true;
}

std::string trace_batch_box() {
                // Through-mode position box of the batch (any position format).
                if ((g_batch_vtype & 0x800000u) == 0u || g_batch_count == 0u) return std::string("[tt]    box: 3D\n");
                const std::uint8_t *vertices = g_batch_in_place != nullptr ? g_batch_in_place : g_batch.data();
                const std::uint32_t format = (g_batch_vtype >> 7u) & 3u;
                float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
                for (std::uint32_t i = 0; i < g_batch_count; ++i) {
                    const std::uint8_t *p = vertices + i * g_layout.stride + g_layout.pos;
                    float x = 0.0f, y = 0.0f;
                    if (format == 3u) { std::memcpy(&x, p, 4); std::memcpy(&y, p + 4, 4); }
                    else if (format == 2u) {
                        std::int16_t v[3];
                        std::memcpy(v, p, 6);
                        x = v[0];
                        y = v[1];
                        if (i == 0u) std::fprintf(stderr, "[tt]    first z %u\n", static_cast<unsigned>(static_cast<std::uint16_t>(v[2])));
                    }
                    else { x = static_cast<std::int8_t>(p[0]); y = static_cast<std::int8_t>(p[1]); }
                    x0 = std::min(x0, x); y0 = std::min(y0, y); x1 = std::max(x1, x); y1 = std::max(y1, y);
                }
                std::uint32_t colour = 0xFFFFFFFFu;  // first vertex colour (none: material)
                if (g_layout.col_size != 0u) {
                    colour = 0u;
                    std::memcpy(&colour, vertices + g_layout.col, std::min<std::uint32_t>(g_layout.col_size, 4u));
                }
                char text[192];
                std::snprintf(text, sizeof(text), "[tt]    box %.0f,%.0f-%.0f,%.0f (format %u) colour %08X size %u vtype %06X\n", x0, y0, x1, y1,
                              format, colour, g_layout.col_size, g_batch_vtype & 0xFFFFFFu);
                std::string out = text;
                if ((g_batch_vtype & 3u) == 3u || (g_batch_vtype & 3u) == 2u) {  // float or 16-bit texture coordinates: their box
                    const VertexLayout layout = vertex_layout(g_batch_vtype);
                    float u0 = 1e9f, v0 = 1e9f, u1 = -1e9f, v1 = -1e9f;
                    for (std::uint32_t i = 0; i < g_batch_count; ++i) {
                        const std::uint8_t *p = vertices + i * layout.stride + layout.tc;
                        float u = 0.0f, v = 0.0f;
                        if ((g_batch_vtype & 3u) == 3u) { std::memcpy(&u, p, 4); std::memcpy(&v, p + 4, 4); }
                        else { std::uint16_t t[2]; std::memcpy(t, p, 4); u = t[0]; v = t[1]; }
                        u0 = std::min(u0, u); v0 = std::min(v0, v); u1 = std::max(u1, u); v1 = std::max(v1, v);
                    }
                    std::snprintf(text, sizeof(text), "[tt]    uv %.1f,%.1f-%.1f,%.1f\n", u0, v0, u1, v1);
                    out += text;
                }
                return out;
            }

// Vertices whose fields already sit at the batch offsets: one fixed-size copy
// each (the common odd strides get a constant size the compiler inlines).
template <std::uint32_t N>
void copy_strided(std::uint8_t *out, std::uint32_t out_stride, const std::uint8_t *in, std::uint32_t count) {
    for (std::uint32_t i = 0; i < count; ++i, out += out_stride, in += N) std::memcpy(out, in, N);
}

void copy_vertices(std::uint8_t *out, const std::uint8_t *in, std::uint32_t count, const BatchLayout &to,
                   const VertexLayout &from) {
    if (!to.same_offsets) {
        for (std::uint32_t i = 0; i < count; ++i) copy_vertex(out + i * to.stride, in + i * from.stride, to, from);
        return;
    }
    switch (from.stride) {
    case 6u: copy_strided<6u>(out, to.stride, in, count); return;
    case 10u: copy_strided<10u>(out, to.stride, in, count); return;
    case 14u: copy_strided<14u>(out, to.stride, in, count); return;
    case 18u: copy_strided<18u>(out, to.stride, in, count); return;
    case 22u: copy_strided<22u>(out, to.stride, in, count); return;
    default:
        for (std::uint32_t i = 0; i < count; ++i) std::memcpy(out + i * to.stride, in + i * from.stride, from.stride);
    }
}

// The sun flare's measuring box: the game draws a black quad at the top of the
// screen (blending off, stencil test on), the sun sprite into it, and reads
// the result back from VRAM, which the GL renderer never writes. Left as is it
// shows as a black square around a second sun; the quad, every through draw
// covering exactly the same rectangle and every draw sampling the small target
// the box is copied into are left out (the sky sun stays).
struct ScreenBox {
    float x0{}, y0{}, x1{}, y1{};
    bool valid{};
};
ScreenBox g_sun_box;
std::uint32_t g_sun_copy{UINT32_MAX};  // target key of the box's copy
std::uint32_t g_sun_small_copy{UINT32_MAX};  // the last small (<= 256) target seen as the copy

// Bounding box of a through-mode batch's float texture coordinates.
bool batch_uv_box(ScreenBox &box) {
    if ((g_batch_vtype & 0x800000u) == 0u || (g_batch_vtype & 3u) != 3u || g_batch_count == 0u) return false;
    const std::uint8_t *vertices = g_batch_in_place != nullptr ? g_batch_in_place : g_batch.data();
    box = {1e9f, 1e9f, -1e9f, -1e9f, true};
    for (std::uint32_t i = 0; i < g_batch_count; ++i) {
        float uv[2];
        std::memcpy(uv, vertices + i * g_layout.stride + g_layout.tc, sizeof(uv));
        box.x0 = std::min(box.x0, uv[0]);
        box.y0 = std::min(box.y0, uv[1]);
        box.x1 = std::max(box.x1, uv[0]);
        box.y1 = std::max(box.y1, uv[1]);
    }
    return true;
}

// Bounding box of a through-mode batch with float positions.
bool batch_box(ScreenBox &box) {
    if ((g_batch_vtype & 0x800000u) == 0u || ((g_batch_vtype >> 7u) & 3u) != 3u || g_batch_count == 0u) return false;
    const std::uint8_t *vertices = g_batch_in_place != nullptr ? g_batch_in_place : g_batch.data();
    box = {1e9f, 1e9f, -1e9f, -1e9f, true};
    for (std::uint32_t i = 0; i < g_batch_count; ++i) {
        float xy[2];
        std::memcpy(xy, vertices + i * g_layout.stride + g_layout.pos, sizeof(xy));
        box.x0 = std::min(box.x0, xy[0]);
        box.y0 = std::min(box.y0, xy[1]);
        box.x1 = std::max(box.x1, xy[0]);
        box.y1 = std::max(box.y1, xy[1]);
    }
    return true;
}

bool is_sun_box_draw(bool textured) {
    // A draw sampling the box's copy (the glare) in a frame whose box was seen.
    const bool samples_copy = textured && g_sun_copy != UINT32_MAX &&
                              target_key((cmd(0xA0u) & 0xFFFFF0u) | ((cmd(0xA8u) << 8u) & 0x0F000000u)) == g_sun_copy;
    if (samples_copy && g_sun_box.valid) return true;
    // And in a frame whose box was not seen (2026-11-14: the sun partly off
    // screen, at the Airport's sunset, left the glare drawn from the black
    // copy: a black square), when the copy is the small target (g_sun_copy
    // is at times the bloom buffer, whose draws stay as they were).
    const std::uint32_t sampled_key = target_key((cmd(0xA0u) & 0xFFFFF0u) | ((cmd(0xA8u) << 8u) & 0x0F000000u));
    if (textured && !g_sun_box.valid && g_sun_small_copy != UINT32_MAX && sampled_key == g_sun_small_copy &&
        target_key(cmd(0x9Cu)) != g_sun_small_copy) {
        const auto copy = g_targets.find(g_sun_small_copy);
        if (copy != g_targets.end() && copy->second.width <= 256 && copy->second.height <= 256) {
            static const bool trace = std::getenv("PSPRECOMP_BURNOUT_SUN_TRACE") != nullptr;
            if (trace)
                std::fprintf(stderr, "[sun] frame %llu: copy %06X sampled onto %06X without a box (vtype %06X, %u vertices)\n",
                             static_cast<unsigned long long>(g_stats.frames), g_sun_small_copy, target_key(cmd(0x9Cu)), g_batch_vtype, g_batch_count);
            return true;
        }
    }
    ScreenBox box;
    // The glare drawn from the box's copy (2026-11-14): a draw sampling a
    // small render target, centred across on the box measured this frame.
    // Recognised by itself: the copy is a 2D draw held to the end of the
    // frame, so on a race's first frames g_sun_copy was not known yet (the
    // bright rectangle in the sky at the start of a race).
    if (textured && g_sun_box.valid && batch_box(box)) {
        const std::uint32_t sampled = target_key((cmd(0xA0u) & 0xFFFFF0u) | ((cmd(0xA8u) << 8u) & 0x0F000000u));
        const auto target = g_targets.find(sampled);
        const float centre = (box.x0 + box.x1) * 0.5f, sun_centre = (g_sun_box.x0 + g_sun_box.x1) * 0.5f;
        if (target != g_targets.end() && sampled != target_key(cmd(0x9Cu)) && target->second.width <= 256 &&
            target->second.height <= 256 && std::abs(centre - sun_centre) <= 3.0f && box.y0 <= g_sun_box.y1) {
            g_sun_copy = sampled;
            g_sun_small_copy = sampled;  // (width and height <= 256, checked above)
            return true;
        }
    }
    if (g_batch_count > 8u || !batch_box(box)) return false;
    if (!textured && (cmd(0x21u) & 1u) == 0u && (cmd(0x24u) & 1u) != 0u && box.x1 - box.x0 <= 64.0f &&
        box.y1 - box.y0 <= 64.0f && g_layout.col_size == 4u) {
        const std::uint8_t *vertices = g_batch_in_place != nullptr ? g_batch_in_place : g_batch.data();
        for (std::uint32_t i = 0; i < g_batch_count; ++i) {
            std::uint32_t color;
            std::memcpy(&color, vertices + i * g_layout.stride + g_layout.col, sizeof(color));
            if (color != 0u) return false;
        }
        g_sun_box = box;
        return true;
    }
    if (!g_sun_box.valid) return false;
    if (textured) {
        const std::uint32_t texture = (cmd(0xA0u) & 0xFFFFF0u) | ((cmd(0xA8u) << 8u) & 0x0F000000u);
        if (target_key(texture) == g_sun_copy) return true;
        ScreenBox uv;
        const auto close_to = [](float a, float b) { return std::abs(a - b) <= 2.0f; };
        if (target_key(cmd(0x9Cu)) != target_key(texture) && g_targets.count(target_key(texture)) != 0u && batch_uv_box(uv) &&
            close_to(uv.x0, g_sun_box.x0) && close_to(uv.y0, g_sun_box.y0) && close_to(uv.x1, g_sun_box.x1) && close_to(uv.y1, g_sun_box.y1)) {
            g_sun_copy = target_key(cmd(0x9Cu));  // the copy itself is harmless
            if (const auto copy = g_targets.find(g_sun_copy);
                copy != g_targets.end() && copy->second.width <= 256 && copy->second.height <= 256)
                g_sun_small_copy = g_sun_copy;
            return false;
        }
    }
    return g_sun_box.valid && box.x0 == g_sun_box.x0 && box.y0 == g_sun_box.y0 && box.x1 == g_sun_box.x1 &&
           box.y1 == g_sun_box.y1;
}


std::uint8_t *append_vertices(std::uint32_t count) {
    const std::size_t at = g_batch.size();
    g_batch.resize(at + static_cast<std::size_t>(count) * g_layout.stride);
    g_batch_count += count;
    return g_batch.data() + at;
}

GLenum component_type(std::uint32_t format, bool is_signed) {
    switch (format) {
    case 1u: return is_signed ? GL_BYTE : GL_UNSIGNED_BYTE;
    case 2u: return is_signed ? GL_SHORT : GL_UNSIGNED_SHORT;
    default: return GL_FLOAT;
    }
}

// Vertex format, texture-coordinate generation and lighting uniforms of the
// pending batch.
std::uint32_t upload_vertex_state(bool through) {
    const std::uint32_t vtype = g_batch_vtype;
    const std::uint32_t tc = vtype & 3u, col = (vtype >> 2u) & 7u, nrm = (vtype >> 5u) & 3u, pos = (vtype >> 7u) & 3u;
    const float tc_scale = through ? 1.0f : (tc == 1u ? 1.0f / 128.0f : tc == 2u ? 1.0f / 32768.0f : 1.0f);
    const float pos_scale = through ? 1.0f : (pos == 1u ? 1.0f / 128.0f : pos == 2u ? 1.0f / 32768.0f : 1.0f);
    const float nrm_scale = nrm == 1u ? 1.0f / 127.0f : nrm == 2u ? 1.0f / 32767.0f : 1.0f;
    uniform4(kFormat, pos_scale, tc_scale, nrm_scale, static_cast<float>(col >= 4u ? col : 0u));
    const bool lit = !through && (cmd(0x17u) & 1u) != 0u;
    if ((vtype & 0x00FFFFFFu) == 0x101u || (vtype & 0x00FFFFFFu) == 0x11Du) {
        // gxm111 (measure): are the draws of the effect quads and the tyre
        // marks (type 0x101, or 0x11D once batched with a vertex colour)
        // ever lit? The gxm90 counter sat on a path these draws do not take.
        static std::uint64_t flushes = 0u, lit_flushes = 0u;
        if (lit) ++lit_flushes;
        if ((++flushes & 4095u) == 0u) {
            char line[120];
            std::snprintf(line, sizeof(line), "gxm111: %llu draws of type 0x101/0x11D, %llu lit", static_cast<unsigned long long>(flushes),
                          static_cast<unsigned long long>(lit_flushes));
            trace(line);
        }
        // gxm113 (measure): the state these draws are made in (the GPU is what
        // limits the frame while sparks fill the screen): a few of them, by batch size.
        static int shown = 0;
        if (shown < 24 && (g_batch_count >= 64u || shown < 4) && (flushes & 63u) == 1u) {
            ++shown;
            char line[260];
            std::snprintf(line, sizeof(line),
                          "gxm113: 0x%03X draw of %u vertices: ABE %X blend %06X fix %06X/%06X, ATE %X ATST %06X, ZTE %X ZTST %X zmask %X, TME %X TFUNC %06X TPSM %X "
                          "TSIZE %06X TFLT %06X, FGE %X, cull %X, min alpha %u",
                          vtype & 0xFFFu, g_batch_count, cmd(0x21u) & 1u, cmd(0xDFu) & 0xFFFFFFu, cmd(0xE0u) & 0xFFFFFFu, cmd(0xE1u) & 0xFFFFFFu,
                          cmd(0x22u) & 1u, cmd(0xDBu) & 0xFFFFFFu, cmd(0x23u) & 1u, cmd(0xDEu) & 7u, cmd(0xE7u) & 1u, cmd(0x1Eu) & 1u,
                          cmd(0xC9u) & 0xFFFFFFu, cmd(0xC3u) & 0xFu, cmd(0xB8u) & 0xFFFFFFu, cmd(0xC6u) & 0xFFFFFFu, cmd(0x1Fu) & 1u, cmd(0x1Du) & 1u,
                          g_texture_min_alpha);
            trace(line);
        }
    }
    const std::uint32_t map_mode = cmd(0xC0u) & 3u, map_source = (cmd(0xC0u) >> 8u) & 3u;
    const float mode = through ? 3.0f : (map_mode == 1u || map_mode == 2u) ? static_cast<float>(map_mode) : 0.0f;
    if (g_tpl_recording != nullptr && mode == 1.0f) tpl_note_use(1);
    if (g_tpl_recording != nullptr && mode == 2.0f) tpl_note_use(0);  // shade mapping reads the light directions
    uniform4(kTexgen, mode, static_cast<float>(map_source), through && pos == 2u ? 1.0f : 0.0f, lit ? 1.0f : 0.0f);
    if (through) {
        const float width = static_cast<float>(1u << std::min<std::uint32_t>(cmd(0xB8u) & 0xFu, 10u));
        const float height = static_cast<float>(1u << std::min<std::uint32_t>((cmd(0xB8u) >> 8u) & 0xFu, 10u));
        uniform4(kUvScale, 1.0f / width, 1.0f / height, 0.0f, 0.0f);
    } else if (mode == 0.0f) {
        uniform4(kUvScale, float24(cmd(0x48u)), float24(cmd(0x49u)), float24(cmd(0x4Au)), float24(cmd(0x4Bu)));
    } else if (mode == 1.0f) {
        float texmatrix[16];
        psp_matrix(g_texgen.data(), texmatrix);
        uniform_matrix(kTexMatrix, texmatrix);
    } else {
        const std::uint32_t ls = cmd(0xC1u);
        const auto direction = [&](std::uint32_t l) {
            return normalized({float24(cmd(0x63u + l * 3u)), float24(cmd(0x64u + l * 3u)), float24(cmd(0x65u + l * 3u))});
        };
        const auto lu = direction(ls & 3u), lv = direction((ls >> 8u) & 3u);
        const float shade[8]{lu[0], lu[1], lu[2], 0.0f, lv[0], lv[1], lv[2], 0.0f};
        uniform4v(kShade, shade, 2);
    }
    bool &lighting_has_color = g_lighting_has_color;
    if (g_tpl_recording != nullptr && lit) tpl_note_use(0);
    if (lit && (g_lighting_dirty || lighting_has_color != (col >= 4u))) {
        g_lighting_dirty = false;
        lighting_has_color = col >= 4u;
        if (light_memo_now()) {
            // gxm54: the cars switch light 0's type part by part (~37 times a
            // frame) between two sets: the last sets, by their registers.
            struct LightMemo {
                std::array<std::uint32_t, 4u + (0x93u - 0x53u)> regs{};
                bool has_color{}, valid{};
                std::array<float, 30 * 4> values{};
                std::uint64_t hash{};
            };
            static std::array<LightMemo, 4> memo{};
            static std::uint32_t next = 0u;
            std::array<std::uint32_t, 4u + (0x93u - 0x53u)> regs;
            std::memcpy(regs.data(), g_commands.data() + 0x18u, 16u);
            std::memcpy(regs.data() + 4u, g_commands.data() + 0x53u, (0x93u - 0x53u) * 4u);
            LightMemo *hit = nullptr;
            for (LightMemo &m : memo)
                if (m.valid && m.has_color == lighting_has_color && m.regs == regs) { hit = &m; break; }
            if (hit == nullptr) {
                hit = &memo[next++ & 3u];
                hit->regs = regs;
                hit->has_color = lighting_has_color;
                hit->values = lighting_uniforms(lighting_has_color);
                hit->hash = uniform_hash(hit->values.data(), hit->values.size());
                hit->valid = true;
                ++g_light_memo_made;
            } else {
                ++g_light_memo_hits;
            }
            uniform4v_hashed(kLighting, hit->values.data(), 30, hit->hash);
        } else {
            const auto lighting = lighting_uniforms(lighting_has_color);
            uniform4v(kLighting, lighting.data(), 30);
        }
    }
    // Vertex half of the program variant (bit layout in variant_defines).
    const std::uint32_t mode_bits = static_cast<std::uint32_t>(mode);
    return (through ? 1u : 0u) | (lit ? 2u : 0u) | mode_bits << 2u | (mode_bits == 1u ? map_source << 4u : 0u) |
           (col >= 4u && col <= 6u ? col : 0u) << 6u;
}

// Records the batch as one Draw: vertex source, attribute layout, indices.
void bind_vertices() {
    const std::uint32_t vtype = g_batch_vtype;
    const std::uint32_t tc = vtype & 3u, col = (vtype >> 2u) & 7u, nrm = (vtype >> 5u) & 3u, pos = (vtype >> 7u) & 3u;
    std::array<AttribSetup, 4> attribs{};
    attribs[0] = {3, component_type(pos, true), 0u, g_layout.pos, {}};
    if (tc != 0u) attribs[1] = {2, component_type(tc, false), 0u, g_layout.tc, {}};
    else attribs[1] = {0, 0u, 0u, 0u, {0.0f, 0.0f, 0.0f, 1.0f}};
    if (col == 7u) {
        attribs[2] = {4, GL_UNSIGNED_BYTE, 1u, g_layout.col, {}};
    } else if (col >= 4u) {
        attribs[2] = {1, GL_UNSIGNED_SHORT, 0u, g_layout.col, {}};
    } else {
        // No vertex colour: the material ambient colour.
        const auto ambient = rgb_command(0x55u, static_cast<float>(cmd(0x58u) & 0xFFu) / 255.0f);
        attribs[2] = {0, 0u, 0u, 0u, {ambient[0], ambient[1], ambient[2], ambient[3]}};
    }
    if (nrm != 0u) attribs[3] = {3, component_type(nrm, true), 0u, g_layout.nrm, {}};
    else attribs[3] = {0, 0u, 0u, 0u, {0.0f, 0.0f, 1.0f, 1.0f}};

    // In-place vertices stay where they are (the frame keeps their snapshot;
    // static ones are guest memory); a copied batch goes into the frame.
    // In place with a shorter PSP stride: its bytes, the GL thread pads them.
    if (g_mesh_play != nullptr) {
        // A native mesh: its own GPU buffers (in_frame 2), no runs.
        const auto pointer = reinterpret_cast<std::uintptr_t>(g_mesh_play);
        const std::uint32_t at = record_data(&pointer, sizeof(pointer));
        if (g_prepass_eligible) {
            record(Op::Prepass, {1u});
            ++g_prepassed;
        }
        if (g_batch_skin) {
            // tex137: and its weights (in_frame 3: six attributes).
            std::array<AttribSetup, 6> skinned{};
            std::copy(attribs.begin(), attribs.end(), skinned.begin());
            skinned[4] = {4, GL_UNSIGNED_BYTE, 0u, 0u, {}};
            skinned[5] = {4, GL_UNSIGNED_BYTE, 0u, 4u, {}};  // weights 4-5, gxm7: the batch's first bone column, 0
            record(Op::Draw, {3u, at, static_cast<std::uint32_t>(g_mesh_play->vertices.size()), g_layout.stride,
                              record_data(skinned.data(), sizeof(skinned)), 0u, 0u, 0u, g_batch_index_total});
            return;
        }
        record(Op::Draw, {2u, at, static_cast<std::uint32_t>(g_mesh_play->vertices.size()), g_layout.stride,
                          record_data(attribs.data(), sizeof(attribs)), 0u, 0u, 0u, g_batch_index_total});
        return;
    }
    const std::uint32_t source_stride = batch_source_stride();
    const std::size_t bytes = static_cast<std::size_t>(g_batch_count) * (source_stride != 0u ? source_stride : g_layout.stride);
    std::uint32_t in_frame = 1u;
    std::uint32_t source = 0u;
    if (g_batch_in_place != nullptr) {
        in_frame = 0u;
        const auto pointer = reinterpret_cast<std::uintptr_t>(g_batch_in_place);
        // gxm108: in place in a list's copy (the vertices of the frame packet's
        // entries, of the lists' own blocks), not in the game's static memory:
        // another address every frame. The GL thread took any in-place draw of
        // 256 bytes or more for static geometry and made it a GPU buffer, never
        // found again: 10-24 new buffers a frame in a fast race, 3,000-9,000
        // waiting to be dropped (up to 15 MiB), 1-6 ms a frame in the GPU
        // allocator. In-frame kind 4: read in place, drawn as other moving
        // vertices. Vita no_volatile_in_place.txt, PC
        // PSPRECOMP_BURNOUT_VOLATILE_IN_PLACE=0: as before.
        if (g_volatile_in_place && g_memory != nullptr && !in_guest_memory(pointer)) in_frame = 4u;
        source = record_data(&pointer, sizeof(pointer));
    } else {
        source = record_data(g_batch.data(), bytes);
    }
    static const bool merge_stats = std::getenv("PSPRECOMP_BURNOUT_MERGE_STATS") != nullptr;
    if (merge_stats) {
        // Diagnostic: how many cut-out draws directly follow a cut-out draw
        // with the same program, texture and vertex type (mergeable but for
        // the uniforms, i.e. the world matrix), and how many ops lie between.
        static bool last_cutout = false;
        static std::uint32_t last_program = 0, last_texture = 0, last_vtype = 0;
        static std::size_t last_end = 0;
        static double cutouts = 0, same = 0, same_tex = 0, between = 0, frames_at = 0, vertices = 0;
        static double hist[5]{};
        if (g_draw_is_cutout) {
            const float c = g_texture_clear;
            ++hist[c == 0.0f ? 0 : c < 0.01f ? 1 : c < 0.05f ? 2 : c < 0.2f ? 3 : 4];
            ++cutouts;
            vertices += g_batch_count;
            if (last_cutout && last_texture == g_state.texture) {
                ++same_tex;
                if (last_program == g_state.program && last_vtype == g_batch_vtype) {
                    ++same;
                    between += static_cast<double>(g_frame.ops.size() - last_end);
                }
            }
        }
        last_cutout = g_draw_is_cutout;
        last_program = g_state.program;
        last_texture = g_state.texture;
        last_vtype = g_batch_vtype;
        last_end = g_frame.ops.size();
        static std::uint64_t last_frame = 0;
        if (g_stats.frames != last_frame && g_stats.frames % 300u == 0u) {
            last_frame = g_stats.frames;
            std::fprintf(stderr, "[merge] per frame: %.0f cut-out draws (%.0f vertices), %.0f follow one with the same texture, %.0f also same program and vtype (%.1f op words between)\n",
                         cutouts / 300.0, vertices / 300.0, same_tex / 300.0, same / 300.0, same > 0 ? between / same : 0.0);
            std::fprintf(stderr, "[merge] cut-out textures by clear texels: none %.0f, <1%% %.0f, <5%% %.0f, <20%% %.0f, more %.0f\n",
                         hist[0] / 300.0, hist[1] / 300.0, hist[2] / 300.0, hist[3] / 300.0, hist[4] / 300.0);
            for (double &h : hist) h = 0;
            cutouts = same = same_tex = between = vertices = 0;
            (void)frames_at;
        }
    }
    if (g_prepass_eligible) {
        record(Op::Prepass, {1u});
        ++g_prepassed;
    }
    record(Op::Draw, {in_frame, source, static_cast<std::uint32_t>(bytes), g_layout.stride | (source_stride << 16u),
                      record_data(attribs.data(), sizeof(attribs)),
                      record_data(g_batch_runs.data(), g_batch_runs.size() * sizeof(std::uint32_t)),
                      static_cast<std::uint32_t>(g_batch_runs.size()),
                      record_data(g_batch_indices.data(), g_batch_indices.size() * sizeof(std::uint16_t)),
                      g_batch_index_total});
}

// Snapshot record: header, then the index bytes (a LOAD_CLUT record keeps the
// palette there); the vertex bytes are in Snapshot::vertices. UINT32_MAX marks
// a part the emulation thread could not read.
struct SnapshotHeader {
    std::uint32_t index_bytes{UINT32_MAX}, vertex_bytes{UINT32_MAX}, vertex_offset{};
    std::uint32_t index_in_guest{};  // the index part (palette) is read from guest memory
    // What the record was made for (the command, and the vertex or palette
    // address then): the worker checks it is the command it is drawing.
    std::uint32_t tag_word{}, tag_address{};
};

const std::uint8_t *g_snapshot{};
const std::uint8_t *g_snapshot_vertices{};

// Burnout keeps its track and car geometry where it was loaded; only the
// display-list buffers and a small heap (0x09C00000-0x09DFFFFF) hold vertices
// rebuilt every frame (measured: about 3% of the bytes drawn change between
// frames). Static vertices are not copied: the worker reads guest memory.
constexpr std::uint32_t kInGuestMemory = UINT32_MAX;

bool static_vertices(std::uint32_t address) noexcept { return address >= 0x08800000u && address < 0x09C00000u; }

// `bytes` of guest memory at `address`, from the current snapshot record when
// there is one (`vertices` picks its part).
const std::uint8_t *guest_bytes(psprecomp::GuestMemory &memory, std::uint32_t address, std::uint32_t bytes, bool vertices) {
    if (g_snapshot == nullptr) return memory.raw_pointer(address, bytes);
    SnapshotHeader header;
    std::memcpy(&header, g_snapshot, sizeof(header));
    const std::uint32_t have = vertices ? header.vertex_bytes : header.index_bytes;
    if (have == UINT32_MAX || have < bytes) return nullptr;
    if (!vertices) return header.index_in_guest != 0u ? memory.raw_pointer(address, bytes) : g_snapshot + sizeof(header);
    if (header.vertex_offset == kInGuestMemory) return memory.raw_pointer(address, bytes);
    return g_snapshot_vertices + header.vertex_offset;
}

// PSP skinning: the weighted sum of the vertex transformed by each bone
// matrix (4x3, row vector), done on the CPU. The result is a vertex type with
// float position and normal and no weights; the world matrix follows as usual.
std::array<float, 8 * 12> g_bones{};
// Cut-out merging (test): unlit alpha-tested textured PRIMs get the world
// matrix applied as they are decoded (float positions, world = identity in the
// shader), so world matrix changes no longer end their batch and the trees,
// fences and bushes go down in a few draws instead of ~150. On the Vita's GPU
// every alpha-tested draw is a punch-through pass over the tiles it covers.
bool g_merge_cutouts{std::getenv("PSPRECOMP_BURNOUT_MERGE_CUTOUTS") != nullptr};
bool g_merge_all{std::getenv("PSPRECOMP_BURNOUT_MERGE_ALL") != nullptr};
std::vector<std::uint8_t> g_world_vertices;
std::uint64_t g_world_prims{};
std::uint32_t g_bone_cursor{};
ScratchVector<std::uint8_t> g_skinned;

std::uint32_t skinned_vtype(std::uint32_t vtype) {
    const std::uint32_t nrm = (vtype >> 5u) & 3u;
    return (vtype & 0x1Fu) | (nrm != 0u ? 3u << 5u : 0u) | 3u << 7u | (vtype & 0x1800u);
}

float component(const std::uint8_t *at, std::uint32_t format, std::uint32_t k, bool is_signed) {
    switch (format) {
    case 1u: return is_signed ? static_cast<float>(static_cast<std::int8_t>(at[k])) : static_cast<float>(at[k]);
    case 2u: {
        std::uint16_t v;
        std::memcpy(&v, at + k * 2u, 2u);
        return is_signed ? static_cast<float>(static_cast<std::int16_t>(v)) : static_cast<float>(v);
    }
    default: {
        float v;
        std::memcpy(&v, at + k * 4u, 4u);
        return v;
    }
    }
}

const std::uint8_t *skin(const std::uint8_t *raw, std::uint32_t count, std::uint32_t vtype, const VertexLayout &from,
                         const VertexLayout &to) {
    const std::uint32_t tc = vtype & 3u, col = (vtype >> 2u) & 7u, nrm = (vtype >> 5u) & 3u, pos = (vtype >> 7u) & 3u;
    const std::uint32_t weight = (vtype >> 9u) & 3u, weights = ((vtype >> 14u) & 7u) + 1u;
    const float weight_scale = weight == 1u ? 1.0f / 128.0f : weight == 2u ? 1.0f / 32768.0f : 1.0f;
    const float pos_scale = pos == 1u ? 1.0f / 128.0f : pos == 2u ? 1.0f / 32768.0f : 1.0f;
    const float nrm_scale = nrm == 1u ? 1.0f / 127.0f : nrm == 2u ? 1.0f / 32767.0f : 1.0f;
    const std::uint32_t pos_format = std::max<std::uint32_t>(pos, 1u);
    g_skinned.resize(static_cast<std::size_t>(count) * to.stride);
#if defined(__ARM_NEON)
    // The Vita's VFP runs the scalar sums below as long chains of dependent
    // multiply-adds (~1.7 us a vertex, 10 ms a race frame). NEON: blend the
    // bone matrices by weight first (four rows of four lanes), then transform
    // the position and normal once.
    float32x4_t rows[8][4];
    for (std::uint32_t b = 0; b < weights && b < 8u; ++b) {
        const float *m = g_bones.data() + b * 12u;
        for (std::uint32_t r = 0; r < 4u; ++r) {
            const float row[4]{m[r * 3u], m[r * 3u + 1u], m[r * 3u + 2u], 0.0f};
            rows[b][r] = vld1q_f32(row);
        }
    }
    for (std::uint32_t i = 0; i < count; ++i) {
        const std::uint8_t *in = raw + static_cast<std::size_t>(i) * from.stride;
        std::uint8_t *out = g_skinned.data() + static_cast<std::size_t>(i) * to.stride;
        std::memcpy(out + to.tc, in + from.tc, sizes_tc[tc] * 2u);
        std::memcpy(out + to.col, in + from.col, sizes_col[col]);
        float32x4_t b0 = vdupq_n_f32(0.0f), b1 = b0, b2 = b0, b3 = b0;
        for (std::uint32_t b = 0; b < weights && b < 8u; ++b) {
            const float w = component(in, weight, b, false) * weight_scale;
            if (w == 0.0f) continue;
            b0 = vmlaq_n_f32(b0, rows[b][0], w);
            b1 = vmlaq_n_f32(b1, rows[b][1], w);
            b2 = vmlaq_n_f32(b2, rows[b][2], w);
            b3 = vmlaq_n_f32(b3, rows[b][3], w);
        }
        const float px = component(in + from.pos, pos_format, 0u, true) * pos_scale;
        const float py = component(in + from.pos, pos_format, 1u, true) * pos_scale;
        const float pz = component(in + from.pos, pos_format, 2u, true) * pos_scale;
        float32x4_t sp = vmlaq_n_f32(vmlaq_n_f32(vmlaq_n_f32(b3, b0, px), b1, py), b2, pz);
        float result[4];
        vst1q_f32(result, sp);
        std::memcpy(out + to.pos, result, 12u);
        if (nrm != 0u) {
            const float nx = component(in + from.nrm, nrm, 0u, true) * nrm_scale;
            const float ny = component(in + from.nrm, nrm, 1u, true) * nrm_scale;
            const float nz = component(in + from.nrm, nrm, 2u, true) * nrm_scale;
            const float32x4_t sn = vmlaq_n_f32(vmlaq_n_f32(vmulq_n_f32(b0, nx), b1, ny), b2, nz);
            vst1q_f32(result, sn);
            std::memcpy(out + to.nrm, result, 12u);
        }
    }
    return g_skinned.data();
#endif
    for (std::uint32_t i = 0; i < count; ++i) {
        const std::uint8_t *in = raw + static_cast<std::size_t>(i) * from.stride;
        std::uint8_t *out = g_skinned.data() + static_cast<std::size_t>(i) * to.stride;
        std::memcpy(out + to.tc, in + from.tc, sizes_tc[tc] * 2u);
        std::memcpy(out + to.col, in + from.col, sizes_col[col]);
        float p[3], n[3], sp[3]{}, sn[3]{};
        for (std::uint32_t k = 0; k < 3u; ++k) {
            p[k] = component(in + from.pos, pos_format, k, true) * pos_scale;
            n[k] = nrm != 0u ? component(in + from.nrm, nrm, k, true) * nrm_scale : 0.0f;
        }
        for (std::uint32_t b = 0; b < weights; ++b) {
            const float w = component(in, weight, b, false) * weight_scale;
            if (w == 0.0f) continue;
            const float *m = g_bones.data() + b * 12u;
            for (std::uint32_t c = 0; c < 3u; ++c) {
                sp[c] += w * (p[0] * m[c] + p[1] * m[3u + c] + p[2] * m[6u + c] + m[9u + c]);
                sn[c] += w * (n[0] * m[c] + n[1] * m[3u + c] + n[2] * m[6u + c]);
            }
        }
        std::memcpy(out + to.pos, sp, sizeof(sp));
        if (nrm != 0u) std::memcpy(out + to.nrm, sn, sizeof(sn));
    }
    return g_skinned.data();
}

const std::uint8_t *world_transform(const std::uint8_t *raw, std::uint32_t count, std::uint32_t vtype,
                                    const VertexLayout &from, const VertexLayout &to) {
    const std::uint32_t tc = vtype & 3u, col = (vtype >> 2u) & 7u, nrm = (vtype >> 5u) & 3u, pos = (vtype >> 7u) & 3u;
    const float pos_scale = pos == 1u ? 1.0f / 128.0f : pos == 2u ? 1.0f / 32768.0f : 1.0f;
    const float nrm_scale = nrm == 1u ? 1.0f / 127.0f : nrm == 2u ? 1.0f / 32767.0f : 1.0f;
    const std::uint32_t pos_format = std::max<std::uint32_t>(pos, 1u);
    const float *m = g_world.data();
    g_world_vertices.resize(static_cast<std::size_t>(count) * to.stride);
#if defined(__ARM_NEON)
    // NEON: the rows as vectors, one multiply-add per row (the scalar chain
    // below runs as dependent VFP multiply-adds on the Vita).
    const float row0[4]{m[0], m[1], m[2], 0.0f}, row1[4]{m[3], m[4], m[5], 0.0f}, row2[4]{m[6], m[7], m[8], 0.0f},
        row3[4]{m[9], m[10], m[11], 0.0f};
    const float32x4_t r0 = vld1q_f32(row0), r1 = vld1q_f32(row1), r2 = vld1q_f32(row2), r3 = vld1q_f32(row3);
    const std::size_t tc_bytes = sizes_tc[tc] * 2u, col_bytes = sizes_col[col];
    for (std::uint32_t i = 0; i < count; ++i) {
        const std::uint8_t *in = raw + static_cast<std::size_t>(i) * from.stride;
        std::uint8_t *out = g_world_vertices.data() + static_cast<std::size_t>(i) * to.stride;
        std::memcpy(out + to.tc, in + from.tc, tc_bytes);
        std::memcpy(out + to.col, in + from.col, col_bytes);
        float px, py, pz;
        if (pos_format == 2u) {
            std::int16_t v[3];
            std::memcpy(v, in + from.pos, sizeof(v));
            px = static_cast<float>(v[0]) * pos_scale;
            py = static_cast<float>(v[1]) * pos_scale;
            pz = static_cast<float>(v[2]) * pos_scale;
        } else {
            px = component(in + from.pos, pos_format, 0u, true) * pos_scale;
            py = component(in + from.pos, pos_format, 1u, true) * pos_scale;
            pz = component(in + from.pos, pos_format, 2u, true) * pos_scale;
        }
        float result[4];
        vst1q_f32(result, vmlaq_n_f32(vmlaq_n_f32(vmlaq_n_f32(r3, r0, px), r1, py), r2, pz));
        std::memcpy(out + to.pos, result, 12u);
        if (nrm != 0u) {
            const float nx = component(in + from.nrm, nrm, 0u, true) * nrm_scale;
            const float ny = component(in + from.nrm, nrm, 1u, true) * nrm_scale;
            const float nz = component(in + from.nrm, nrm, 2u, true) * nrm_scale;
            vst1q_f32(result, vmlaq_n_f32(vmlaq_n_f32(vmulq_n_f32(r0, nx), r1, ny), r2, nz));
            std::memcpy(out + to.nrm, result, 12u);
        }
    }
    return g_world_vertices.data();
#endif
    for (std::uint32_t i = 0; i < count; ++i) {
        const std::uint8_t *in = raw + static_cast<std::size_t>(i) * from.stride;
        std::uint8_t *out = g_world_vertices.data() + static_cast<std::size_t>(i) * to.stride;
        std::memcpy(out + to.tc, in + from.tc, sizes_tc[tc] * 2u);
        std::memcpy(out + to.col, in + from.col, sizes_col[col]);
        const float px = component(in + from.pos, pos_format, 0u, true) * pos_scale;
        const float py = component(in + from.pos, pos_format, 1u, true) * pos_scale;
        const float pz = component(in + from.pos, pos_format, 2u, true) * pos_scale;
        float sp[3];
        for (std::uint32_t c = 0; c < 3u; ++c) sp[c] = px * m[c] + py * m[3u + c] + pz * m[6u + c] + m[9u + c];
        std::memcpy(out + to.pos, sp, sizeof(sp));
        if (nrm != 0u) {
            const float nx = component(in + from.nrm, nrm, 0u, true) * nrm_scale;
            const float ny = component(in + from.nrm, nrm, 1u, true) * nrm_scale;
            const float nz = component(in + from.nrm, nrm, 2u, true) * nrm_scale;
            float sn[3];
            for (std::uint32_t c = 0; c < 3u; ++c) sn[c] = nx * m[c] + ny * m[3u + c] + nz * m[6u + c];
            std::memcpy(out + to.nrm, sn, sizeof(sn));
        }
    }
    return g_world_vertices.data();
}

// Skinned results by guest vertex address: the cars' bones (body damage)
// rarely change, so a PRIM whose source vertices and bones are unchanged since
// it was last skinned reuses the result. On the Vita the skinning itself ran
// ~1.5 us a vertex (~10 ms a race frame on the worker).
struct SkinEntry {
    std::uint32_t vtype{}, count{};
    std::uint64_t used_frame{};
    std::vector<std::uint8_t> source;
    std::array<float, 8 * 12> bones{};
    std::vector<std::uint8_t> result;
};
std::unordered_map<std::uint64_t, SkinEntry> g_skin_cache;

// memcmp(a, b, n) == 0 for the skin cache: both sides are usually cold (the
// snapshot was just copied on the other core, the entry was last read a
// frame ago), so lines ahead are fetched while these compare.
inline void skin_prefetch(const void *address) noexcept {
#if defined(_MSC_VER)
    _mm_prefetch(static_cast<const char *>(address), _MM_HINT_T0);
#else
    __builtin_prefetch(address);
#endif
}

bool same_bytes(const std::uint8_t *a, const std::uint8_t *b, std::size_t n) noexcept {
    std::size_t i = 0u;
    for (std::size_t at = 0u; at < n && at < 128u; at += 32u) {
        skin_prefetch(a + at);
        skin_prefetch(b + at);
    }
    for (; i + 32u <= n; i += 32u) {
        skin_prefetch(a + i + 128u);
        skin_prefetch(b + i + 128u);
        std::uint32_t diff = 0u;
        for (std::size_t j = 0u; j < 32u; j += 4u) {
            std::uint32_t x, y;
            std::memcpy(&x, a + i + j, 4u);
            std::memcpy(&y, b + i + j, 4u);
            diff |= x ^ y;
        }
        if (diff != 0u) return false;
    }
    return std::memcmp(a + i, b + i, n - i) == 0;
}

const std::uint8_t *skin_cached(const std::uint8_t *raw, std::uint32_t count, std::uint32_t vtype, const VertexLayout &from,
                                const VertexLayout &to) {
    const std::size_t source_bytes = static_cast<std::size_t>(count) * from.stride;
    const std::uint32_t bone_floats = (((vtype >> 14u) & 7u) + 1u) * 12u;
    const std::uint64_t key = (static_cast<std::uint64_t>(g_vertex_address) << 32u) ^ (static_cast<std::uint64_t>(count) << 8u) ^
                              (static_cast<std::uint64_t>(g_bone_cursor) << 1u);
    SkinEntry &entry = g_skin_cache[key];
    const bool hit = entry.vtype == vtype && entry.count == count && entry.source.size() == source_bytes &&
                     std::memcmp(entry.bones.data(), g_bones.data(), bone_floats * sizeof(float)) == 0 &&
                     same_bytes(entry.source.data(), raw, source_bytes);
    entry.used_frame = g_stats.frames;
    if (hit) {
        ++g_gpu.skin_hits;
        return entry.result.data();
    }
    const std::uint8_t *skinned = skin(raw, count, vtype, from, to);
    entry.vtype = vtype;
    entry.count = count;
    entry.source.assign(raw, raw + source_bytes);
    std::memcpy(entry.bones.data(), g_bones.data(), sizeof(entry.bones));
    entry.result.assign(skinned, skinned + static_cast<std::size_t>(count) * to.stride);
    // Forget what has not been drawn for a while.
    if (g_skin_cache.size() > 512u)
        for (auto it = g_skin_cache.begin(); it != g_skin_cache.end();)
            it = g_stats.frames - it->second.used_frame > 120u ? g_skin_cache.erase(it) : std::next(it);
    return entry.result.data();
}

// PC tool (tools/make_liveries.py): the triangles drawn with a car livery
// texture (256x256, 8-bit CLUT), in the model's space with their texture
// coordinates, appended to $PSPRECOMP_BURNOUT_DUMP_CAR_UV as text:
//   T <texture address> <quick hash of its texels>, then "x y z u v" per corner.
void dump_car_triangles(psprecomp::GuestMemory &memory, const std::uint8_t *raw, const VertexLayout &layout, std::uint32_t vtype,
                        std::uint32_t primitive, std::uint32_t count, const std::uint32_t *indices) {
    static std::FILE *out = [] {
        const char *path = std::getenv("PSPRECOMP_BURNOUT_DUMP_CAR_UV");
        return path != nullptr ? std::fopen(path, "w") : nullptr;
    }();
    if (out == nullptr || count < 3u || (cmd(0xC3u) & 0xFu) != 5u || (cmd(0xB8u) & 0xF0Fu) != 0x808u) return;
    const std::uint32_t tc = vtype & 3u, pos = (vtype >> 7u) & 3u;
    if (tc == 0u || ((vtype >> 9u) & 3u) != 0u || (vtype & 0x800000u) != 0u) return;  // untextured, skinned or 2D
    const std::uint32_t address = (cmd(0xA0u) & 0xFFFFF0u) | ((cmd(0xA8u) << 8u) & 0x0F000000u);
    const std::uint8_t *texels = memory.raw_pointer(address, 65536u);
    if (texels == nullptr) return;
    const std::uint32_t hash = texture_pack::quick_hash(texels, 65536u, (address & 15u) == 0u);
    const float pos_scale = pos == 1u ? 1.0f / 128.0f : pos == 2u ? 1.0f / 32768.0f : 1.0f;
    const float tc_scale = tc == 1u ? 1.0f / 128.0f : tc == 2u ? 1.0f / 32768.0f : 1.0f;
    const float su = float24(cmd(0x48u)), sv = float24(cmd(0x49u)), ou = float24(cmd(0x4Au)), ov = float24(cmd(0x4Bu));
    const auto corner = [&](std::uint32_t i) {
        const std::uint32_t v = indices != nullptr ? indices[i] : i;
        const std::uint8_t *at = raw + static_cast<std::size_t>(v) * layout.stride;
        std::fprintf(out, "%g %g %g %g %g\n", component(at + layout.pos, pos, 0u, true) * pos_scale,
                     component(at + layout.pos, pos, 1u, true) * pos_scale, component(at + layout.pos, pos, 2u, true) * pos_scale,
                     component(at + layout.tc, tc, 0u, false) * tc_scale * su + ou, component(at + layout.tc, tc, 1u, false) * tc_scale * sv + ov);
    };
    std::fprintf(out, "T %08x %08x\n", address, hash);
    for (std::uint32_t i = 2; i < count; ++i) {
        if (primitive == 3u && i % 3u != 2u) continue;  // list: every third
        const std::uint32_t a = primitive == 5u ? 0u : i - 2u, b = i - 1u;
        corner(a);
        corner(b);
        corner(i);
    }
}

bool decode_prim(psprecomp::GuestMemory &memory, std::uint32_t data) {
    phase = 1u;
    const std::uint32_t primitive = (data >> 16u) & 7u;
    const std::uint32_t count = data & 0xFFFFu;
    const std::uint32_t psp_vtype = cmd(0x12u);
    const std::uint32_t weight = (psp_vtype >> 9u) & 3u, index = (psp_vtype >> 11u) & 3u;
    const std::uint32_t weights = weight != 0u ? ((psp_vtype >> 14u) & 7u) + 1u : 0u;
    const std::uint32_t morphs = ((psp_vtype >> 18u) & 7u) + 1u;
    const bool through = (psp_vtype & 0x800000u) != 0u;

    // The vertex type rarely changes between PRIMs.
    static std::uint32_t layout_vtype = UINT32_MAX;
    static VertexLayout psp_layout;
    if (psp_vtype != layout_vtype) {
        layout_vtype = psp_vtype;
        psp_layout = vertex_layout(psp_vtype);
    }
    const std::uint32_t stride = psp_layout.stride;

    // A skipped frame (frame skip) only follows the vertex and index pointers.
    if (!g_drawing) {
        if (index != 0u) g_index_address += count * (index == 1u ? 1u : 2u);
        else g_vertex_address += count * stride;
        phase = 0u;
        return false;
    }
    if (morphs > 1u || primitive < 3u || (weights != 0u && through)) {  // morphing/points/lines: not yet
        ++g_stats.skipped_primitives;
        static std::unordered_map<std::uint64_t, int> seen;
        if (seen[(std::uint64_t{psp_vtype} << 8u) | primitive]++ == 0) {
            char line[96];
            std::snprintf(line, sizeof(line), "skipped PRIM %u, vtype %06X, %u vertices", primitive, psp_vtype, count);
            trace(line);
        }
        if (index != 0u) g_index_address += count * (index == 1u ? 1u : 2u);
        else g_vertex_address += count * stride;
        return false;
    }

    const bool lit = !through && (cmd(0x17u) & 1u) != 0u;

    phase = 1u;
    std::uint32_t max_vertex = 0u;
    static ScratchVector<std::uint32_t> indices;
    indices.resize(count);
    // Flat shading needs per-triangle colours, so it copies vertices.
    const bool flat = (cmd(0x50u) & 1u) == 0u && (cmd(0xD3u) & 1u) == 0u;
    if (index == 0u) {
        // Consecutive lists, strips and fans never look at the indices.
        if (flat || primitive == 6u)
            for (std::uint32_t i = 0; i < count; ++i) indices[i] = i;
        max_vertex = count == 0u ? 0u : count - 1u;
    } else {
        const std::uint8_t *index_data = guest_bytes(memory, g_index_address, count * (index == 1u ? 1u : 2u), false);
        if (index_data == nullptr) { ++g_stats.skipped_primitives; return false; }
        for (std::uint32_t i = 0; i < count; ++i) {
            indices[i] = index == 1u ? index_data[i]
                                     : static_cast<std::uint32_t>(index_data[i * 2u] | (index_data[i * 2u + 1u] << 8u));
            max_vertex = std::max(max_vertex, indices[i]);
        }
    }
    phase = 1u;
    const std::uint32_t vertex_count = count == 0u ? 0u : max_vertex + 1u;
    const std::uint8_t *raw = guest_bytes(memory, g_vertex_address, vertex_count * stride, true);
    if (raw == nullptr) { ++g_stats.skipped_primitives; return false; }
    dump_car_triangles(memory, raw, psp_layout, psp_vtype, primitive, count, index != 0u ? indices.data() : nullptr);
    static const bool foliage_stats =std::getenv("PSPRECOMP_BURNOUT_FOLIAGE_STATS") != nullptr || g_thin_foliage;
    if ((g_thin_foliage || foliage_stats) && weights == 0u && !through && (cmd(0x1Eu) & 1u) != 0u && (cmd(0x22u) & 1u) != 0u &&
        (cmd(0xDBu) & 7u) != 1u && (cmd(0x21u) & 1u) == 0u && vertex_count != 0u &&
        g_foliage_addresses.count((cmd(0xA0u) & 0xFFFFF0u) | ((cmd(0xA8u) << 8u) & 0x0F000000u)) != 0u) {
        // Distance from the camera of the PRIM's first and last vertices (nearest).
        const std::uint32_t pos = (psp_vtype >> 7u) & 3u;
        const float pos_scale = pos == 1u ? 1.0f / 128.0f : pos == 2u ? 1.0f / 32768.0f : 1.0f;
        const std::uint32_t pos_format = std::max<std::uint32_t>(pos, 1u);
        float nearest = 1e30f;
        for (const std::uint32_t v : {0u, vertex_count - 1u}) {
            const std::uint8_t *at = raw + static_cast<std::size_t>(v) * stride + psp_layout.pos;
            const float p[3]{component(at, pos_format, 0u, true) * pos_scale, component(at, pos_format, 1u, true) * pos_scale,
                             component(at, pos_format, 2u, true) * pos_scale};
            float w[3], e[3];
            for (int c = 0; c < 3; ++c) w[c] = p[0] * g_world[c] + p[1] * g_world[3 + c] + p[2] * g_world[6 + c] + g_world[9 + c];
            for (int c = 0; c < 3; ++c) e[c] = w[0] * g_view[c] + w[1] * g_view[3 + c] + w[2] * g_view[6 + c] + g_view[9 + c];
            nearest = std::min(nearest, std::sqrt(e[0] * e[0] + e[1] * e[1] + e[2] * e[2]));
        }
        if (foliage_stats) {
            static double bins[10]{}, vbins[10]{};
            static std::uint64_t last_frame = 0;
            int bin = 0;
            for (float edge = 16.0f; bin < 9 && nearest >= edge; edge *= 2.0f) ++bin;
            bins[bin] += 1.0;
            vbins[bin] += vertex_count;
            if (g_stats.frames != last_frame && g_stats.frames % 300u == 0u) {
                last_frame = g_stats.frames;
                std::fprintf(stderr, "[foliage] PRIMs (vertices) per frame by distance <16 <32 <64 <128 <256 <512 <1k <2k <4k more:");
                for (int i = 0; i < 10; ++i) std::fprintf(stderr, " %.0f(%.0f)", bins[i] / 300.0, vbins[i] / 300.0);
                std::fprintf(stderr, "; thinned %.0f PRIMs (%.0f vertices)\n", g_thinned_prims / 300.0, g_thinned_vertices / 300.0);
                for (int i = 0; i < 10; ++i) bins[i] = vbins[i] = 0.0;
                g_thinned_prims = g_thinned_vertices = 0u;
            }
        }
        if (g_thin_foliage && nearest > g_thin_near) {
            // Kept: 2 in 3 between near and far, 1 in 3 beyond.
            const std::uint32_t h = (g_vertex_address * 2654435761u) >> 28u;  // 0..15, the same for the same object
            const bool keep = nearest > g_thin_far ? h < 6u : h < 11u;
            if (!keep) {
                ++g_thinned_prims;
                g_thinned_vertices += vertex_count;
                if (index != 0u) g_index_address += count * (index == 1u ? 1u : 2u);
                else g_vertex_address += count * stride;
                phase = 0u;
                return false;
            }
        }
    }
    // Skinned vertices are blended here and drawn as plain float ones.
    std::uint32_t vtype = psp_vtype;
    const VertexLayout *source_layout = &psp_layout;
    static std::uint32_t skinned_from = UINT32_MAX;
    static VertexLayout skinned_layout;
    if (weights != 0u) {
        vtype = skinned_vtype(psp_vtype);
        if (skinned_from != psp_vtype) {
            skinned_from = psp_vtype;
            skinned_layout = vertex_layout(vtype);
        }
        g_gpu.skinned += vertex_count;
        g_gpu.weights += static_cast<std::uint64_t>(vertex_count) * (((psp_vtype >> 14u) & 7u) + 1u);
        const double skin_started = host_now_ms();
        raw = skin_cached(raw, vertex_count, psp_vtype, psp_layout, skinned_layout);
        g_gpu.skin_ms += host_now_ms() - skin_started;
        ++g_gpu.skin_calls;
        source_layout = &skinned_layout;
    }
    const bool merging = g_merge_cutouts || (g_gpu_probe && g_probe_mode.load(std::memory_order_relaxed) == 5u);
    // (merge_all: every unlit unblended PRIM, alpha-tested or not: fewer draws.)
    const bool world_applied = merging && weights == 0u && !through && !lit &&
                               (g_merge_all || ((cmd(0x1Eu) & 1u) != 0u && (cmd(0x22u) & 1u) != 0u && (cmd(0xDBu) & 7u) != 1u)) &&
                               (cmd(0x21u) & 1u) == 0u && (cmd(0xD3u) & 1u) == 0u && (cmd(0xC0u) & 3u) == 0u;
    static std::uint32_t world_from = UINT32_MAX;
    static VertexLayout world_layout;
    if (world_applied) {
        vtype = skinned_vtype(psp_vtype);
        if (world_from != psp_vtype) {
            world_from = psp_vtype;
            world_layout = vertex_layout(vtype);
        }
        raw = world_transform(raw, vertex_count, psp_vtype, psp_layout, world_layout);
        source_layout = &world_layout;
        ++g_world_prims;
    }
    const VertexLayout &layout = *source_layout;
    const std::uint32_t vertex_stride = layout.stride;

    if (!g_batch_runs.empty() && (g_batch_vtype != vtype || g_batch_world != world_applied)) flush();
    if (g_batch_count == 0u) {
        g_batch_vtype = vtype;
        g_layout = batch_layout(vtype);
        g_batch_min_alpha = 255u;
        g_batch_world = world_applied;
    }
    if (lit) g_stats.lit_vertices += vertex_count;
    // Indexed batch: the PRIM's vertices are appended once and triangles index
    // them.
    // (Flat: the PRIM's vertices once, plus three per triangle whose
    // vertices differ in colour or normal.)
    const std::size_t worst = flat ? static_cast<std::size_t>(vertex_count) + static_cast<std::size_t>(count) * 3u
        : primitive == 6u ? static_cast<std::size_t>(count) * 2u : vertex_count;
    if (g_batch_count + worst > 65535u) {
        flush();
        g_batch_vtype = vtype;
        g_layout = batch_layout(vtype);
        g_batch_min_alpha = 255u;
        g_batch_world = world_applied;
    }
    // (Only read by flush when the alpha test is on, which a batch keeps:
    // turning it on or off ends the batch.)
    if (!g_keep_discard && (cmd(0x22u) & 1u) != 0u) {
        // A lower bound of what the PSP takes as the colour's alpha: the
        // vertex colours when there are any, and the material ambient alpha
        // (unlit without colours, or lit) either way.
        std::uint32_t lowest = cmd(0x58u) & 0xFFu;
        const std::uint32_t col = (vtype >> 2u) & 7u;
        if (col >= 5u && vertex_count != 0u) {
            const std::uint8_t *at = raw + layout.col;
            for (std::uint32_t i = 0; i < vertex_count && lowest != 0u; ++i, at += vertex_stride) {
                std::uint32_t a;
                if (col == 7u) a = at[3];
                else if (col == 6u) a = (at[1] >> 4u) * 17u;
                else a = (at[1] & 0x80u) != 0u ? 255u : 0u;
                lowest = std::min(lowest, a);
            }
        }
        g_batch_min_alpha = std::min(g_batch_min_alpha, lowest);
    }
    const BatchLayout &out = g_layout;
    const auto vertex = [&](std::uint32_t i) { return raw + static_cast<std::size_t>(i) * vertex_stride; };
    // Vertices already in the batch layout, in a snapshot or in static guest
    // memory, are drawn where they are as long as they follow the batch's
    // previous ones. A batch that stops following goes on as a copy.
    // (2026-11-15) Also a 3D type whose fields sit where the batch wants them
    // but whose PSP stride is shorter (0x122: 14 bytes for 16): drawn from
    // guest memory too, the GL thread padding it into its static buffer.
    const bool padded = g_pad_in_place_setting == 1 || (g_pad_in_place_setting == 2 && ((g_stats.frames / 300u) & 1u) != 0u);
    const bool placeable = weights == 0u && !world_applied && (out.same_as_psp || (padded && out.same_offsets && (vtype & 0x800000u) == 0u)) &&
                           !flat && primitive != 6u &&
                           (g_snapshot != nullptr || static_vertices(g_vertex_address));
    const bool follows = g_batch_in_place != nullptr && raw == g_batch_in_place + static_cast<std::size_t>(g_batch_count) * vertex_stride;
    const bool in_place = placeable && (g_batch_count == 0u || follows);

    if (g_batch_in_place != nullptr && !in_place) {
        const std::uint8_t *placed = g_batch_in_place;
        const std::uint32_t placed_count = g_batch_count;
        g_batch_in_place = nullptr;
        g_batch_count = 0u;
        g_batch.clear();
        g_gpu.copied += static_cast<std::size_t>(placed_count) * vertex_stride;
        if (vertex_stride == out.stride) std::memcpy(append_vertices(placed_count), placed, static_cast<std::size_t>(placed_count) * vertex_stride);
        else copy_vertices(append_vertices(placed_count), placed, placed_count, out, layout);
    }
    if (in_place && g_batch_count == 0u) g_batch_in_place = raw;
    const auto base = g_batch_count;
    // Lists, strips and fans of consecutive vertices only go down as a run.
    const bool generated = index == 0u && !flat && primitive >= 3u && primitive <= 5u;
    std::size_t index_start = g_batch_indices.size();
    if (!generated) g_batch_indices.resize(index_start + static_cast<std::size_t>(count) * 3u);
    std::uint16_t *next = g_batch_indices.data() + index_start;
    const auto put = [&](std::uint32_t a, std::uint32_t b, std::uint32_t c) {
        next[0] = static_cast<std::uint16_t>(a);
        next[1] = static_cast<std::uint16_t>(b);
        next[2] = static_cast<std::uint16_t>(c);
        next += 3;
    };
    phase = 1u;
    if (in_place) {
        g_batch_count += vertex_count;
    } else if (primitive != 6u) {
        std::uint8_t *dst = append_vertices(vertex_count);
        if (out.same_as_psp) std::memcpy(dst, raw, static_cast<std::size_t>(vertex_count) * vertex_stride);
        else copy_vertices(dst, raw, vertex_count, out, layout);
    }
    // Flat shading: a triangle whose three vertices have the same colour and
    // normal looks the same smooth, so it indexes the PRIM's vertices (copied
    // above) like a smooth one (2026-11-13: ~96 % of Burnout's flat
    // triangles, ~900 a frame in races, were copied vertex by vertex).
    const std::uint32_t flat_col = (vtype >> 2u) & 7u, flat_nrm = (vtype >> 5u) & 3u;
    const std::size_t flat_col_size = flat_col == 7u ? 4u : flat_col >= 4u ? 2u : 0u;
    const std::size_t flat_nrm_size = flat_nrm == 0u ? 0u : flat_nrm == 1u ? 3u : flat_nrm == 2u ? 6u : 12u;
    const auto same_look = [&](std::uint32_t a, std::uint32_t c) {
        const std::uint8_t *va = vertex(a), *vc = vertex(c);
        return std::memcmp(va + layout.col, vc + layout.col, flat_col_size) == 0 &&
               std::memcmp(va + layout.nrm, vc + layout.nrm, flat_nrm_size) == 0;
    };
    const auto emit = [&](std::uint32_t a, std::uint32_t b, std::uint32_t c) {
        if (flat && !(same_look(indices[a], indices[c]) && same_look(indices[b], indices[c]))) {
            // The last vertex gives the colour (and the normal it is lit with).
            const auto first = static_cast<std::uint16_t>(g_batch_count);
            std::uint8_t *dst = append_vertices(3u);
            copy_vertex(dst, vertex(indices[a]), out, layout);
            copy_vertex(dst + out.stride, vertex(indices[b]), out, layout);
            copy_vertex(dst + out.stride * 2u, vertex(indices[c]), out, layout);
            for (int k = 0; k < 2; ++k) {
                std::memcpy(dst + out.stride * k + out.col, dst + out.stride * 2u + out.col, out.col_size);
                std::memcpy(dst + out.stride * k + out.nrm, dst + out.stride * 2u + out.nrm, out.nrm_size * 3u);
            }
            put(first, first + 1u, first + 2u);
            return;
        }
        put(base + indices[a], base + indices[b], base + indices[c]);
    };
    phase = 5u;
    if (generated) {
        const std::uint32_t triangles = primitive == 3u ? count / 3u : count >= 3u ? count - 2u : 0u;
        g_batch_runs.push_back(base);
        g_batch_runs.push_back(count | primitive << 24u);
        g_batch_index_total += triangles * 3u;
        if (index != 0u) g_index_address += count * (index == 1u ? 1u : 2u);
        else g_vertex_address += count * stride;
        phase = 0u;
        return true;
    }
    // Sampled: 13 flat-shaded copies, 4 sprites, 2 indexed (5 above: runs).
    phase = flat ? 13u : primitive == 6u ? 4u : 2u;
    switch (primitive) {
    case 3u:
        for (std::uint32_t i = 0; i + 2u < count; i += 3u) emit(i, i + 1u, i + 2u);
        break;
    case 4u:
        for (std::uint32_t i = 0; i + 2u < count; ++i) {
            if (i & 1u) emit(i + 1u, i, i + 2u);
            else emit(i, i + 1u, i + 2u);
        }
        break;
    case 5u:
        for (std::uint32_t i = 1; i + 1u < count; ++i) emit(0u, i, i + 1u);
        break;
    case 6u:
        for (std::uint32_t i = 0; i + 1u < count; i += 2u) {
            // Sprite: corners from the two vertices, colour and depth of the
            // second. Corners in order: (a.x, a.y), (b.x, a.y), b, (a.x, b.y).
            const std::uint8_t *a = vertex(indices[i]);
            const auto first = static_cast<std::uint16_t>(g_batch_count);
            std::uint8_t *dst = append_vertices(4u);
            for (std::uint32_t k = 0; k < 4u; ++k) copy_vertex(dst + k * out.stride, vertex(indices[i + 1u]), out, layout);
            const auto take = [&](std::uint32_t corner, bool x, bool y) {
                std::uint8_t *c = dst + corner * out.stride;
                if (x) std::memcpy(c + out.pos, a + layout.pos, out.pos_size);
                if (y) std::memcpy(c + out.pos + out.pos_size, a + layout.pos + out.pos_size, out.pos_size);
                if (x) std::memcpy(c + out.tc, a + layout.tc, out.tc_size);
                if (y) std::memcpy(c + out.tc + out.tc_size, a + layout.tc + out.tc_size, out.tc_size);
            };
            take(0u, true, true);
            take(1u, false, true);
            take(3u, true, false);
            put(first, first + 1u, first + 2u);
            put(first, first + 2u, first + 3u);
        }
        break;
    default: break;
    }
    const auto written = static_cast<std::uint32_t>(next - (g_batch_indices.data() + index_start));
    g_batch_indices.resize(index_start + written);
    g_batch_runs.push_back(static_cast<std::uint32_t>(index_start));
    g_batch_runs.push_back(written | 7u << 24u);
    g_batch_index_total += written;
    if (index != 0u) g_index_address += count * (index == 1u ? 1u : 2u);
    else g_vertex_address += count * stride;
    phase = 0u;
    return true;
}

// Commands that do not change how the pending batch is drawn.
bool batch_neutral(std::uint32_t op) noexcept {
    switch (op) {
    case 0x00u: case 0x01u: case 0x02u: case 0x03u: case 0x04u: case 0x08u: case 0x0Au: case 0x0Bu: case 0x0Cu:
    case 0x07u: case 0x09u:  // BBOX, BJUMP
    case 0x0Eu: case 0x0Fu: case 0x10u: case 0x13u: case 0x14u:
    case 0x2Au: case 0x2Bu:  // bones: skinning is applied as vertices are decoded
        return true;
    default:
        return false;
    }
}

// ---------------------------------------------------------------- GL thread side

double g_decode_waited_gl_ms{};  // decode thread, in submit_frame
struct GlThread {
    SyncMutex mutex{"ge_gl"};  // finish() may run on the SCE main thread
    SyncCondition cv{"ge_gl", mutex};
    std::deque<Frame> frames;
    // Op and data buffers of replayed frames, emptied, for the next frames.
    std::vector<std::pair<std::vector<std::uint32_t>, std::vector<std::uint8_t>>> spares;
    bool busy{}, ready{}, ok{};
    std::string error;
} g_gl;

std::vector<GLuint> g_gl_textures, g_gl_framebuffers;  // GL names by id (GL thread)
// Render targets are drawn at this multiple of the PSP resolution, in
// eighths (8 = 1x, 12 = 1.5x, 14 = 1.75x, 16 = 2x). Only the GL thread applies it: targets,
// viewports and scissors are recorded in PSP pixels and the shader works in
// normalized coordinates.
int g_scale{8};
int scaled(int value, int scale) noexcept { return value * scale / 8; }
// Present: sharpen the picture as it is enlarged to the screen (below 2x).
bool g_present_sharpen{std::getenv("PSPRECOMP_BURNOUT_SHARPEN") != nullptr};
std::atomic<double> g_gl_busy_ms{0.0}, g_gl_present_ms{0.0};

// Once per frame, as its present is recorded: the next frame's resolution.
void update_dynamic_resolution() {
    // A picture without 3D (menus): the filters left out. Counted whether or
    // not the resolution is dynamic (2026-11-14: the test builds, fixed
    // resolution, never left "menus" and never showed a filter).
    static int flat_frames = 0;
    flat_frames = g_frame_3d_draws == 0u ? flat_frames + 1 : 0;
    g_frame_flat.store(flat_frames >= 2, std::memory_order_relaxed);
    g_frame_3d_draws = 0u;
    if (!g_dynamic_resolution) return;
    static double last_present = 0.0, smooth = 0.0;
    static int calm = 0, hold = 0, ceiling = 0, ceiling_frames = 0;
    static std::uint64_t at_level[33]{};
    static std::uint64_t frames = 0;
    if (g_dynamic_q == 0) g_dynamic_q = ceiling = g_dynamic_pin != 0 ? g_dynamic_pin : g_scale;
    const double total = g_gl_present_ms.load();
    const double wait = total - last_present;
    last_present = total;
    smooth = smooth * 0.75 + wait * 0.25;
    // gl-98d: the frame's wall time decides too. The GPU may make present wait
    // while the game still holds its 30 fps (a frame every 33.4 ms): only a
    // frame late beyond 35 ms lowers the resolution.
    static double last_wall = 0.0, wall_smooth = 33.4;
    const double now_wall = host_now_ms();
    if (last_wall != 0.0) wall_smooth = wall_smooth * 0.9 + std::min(now_wall - last_wall, 100.0) * 0.1;
    last_wall = now_wall;
    ++at_level[g_dynamic_q];
    ++frames;
    if (ceiling_frames > 0 && --ceiling_frames == 0) ceiling = g_scale;
    static const bool test = std::getenv("PSPRECOMP_BURNOUT_DYNAMIC_TEST") != nullptr;
    if (g_dynamic_pin != 0) {
        g_dynamic_q = g_dynamic_pin;
    } else if (test) {
        // PC check: every level in turn, 60 frames each.
        g_dynamic_q = g_scale - 2 * static_cast<int>((frames / 60u) % static_cast<std::uint64_t>((g_scale - g_dynamic_min) / 2 + 1));
    } else if (flat_frames >= 2) {
        // Menus (2D only: text, pictures, movies) cost the GPU next to
        // nothing: a slow menu frame is the CPU's, and a lower resolution
        // would only blur the text. Full resolution.
        g_dynamic_q = ceiling = g_scale;
        ceiling_frames = 0;
        hold = 0;
        calm = 0;
    } else if (hold > 0) {
        --hold;
    } else if (smooth > 2.0 && wall_smooth > 35.0 && g_dynamic_q - 2 >= g_dynamic_min) {
        // The GPU is late: one step down, and that level stays out of reach
        // for ~10 s so the picture does not pump between two sizes.
        ceiling = g_dynamic_q - 2;
        ceiling_frames = 300;
        g_dynamic_q -= 2;
        hold = 6;
        calm = 0;
    } else if (smooth < 0.6 || wall_smooth < 34.0) {
        if (++calm >= 45 && g_dynamic_q + 2 <= ceiling) {
            g_dynamic_q += 2;
            calm = 0;
            hold = 6;
        }
    } else {
        calm = 0;
    }
    if (frames % 300u == 0u) {
        std::string line = "dynamic resolution: now " + std::to_string(480 * g_dynamic_q / 8) + "x" + std::to_string(272 * g_dynamic_q / 8) +
                           ", frames by width:";
        for (int q = g_scale; q >= 8; --q)
            if (at_level[q] != 0u) line += " " + std::to_string(480 * q / 8) + ":" + std::to_string(at_level[q]);
        trace(line.c_str());
        for (auto &n : at_level) n = 0u;
    }
}
// GL thread breakdown (gl-74): draws issued, the vertex/index preparation
// (index expansion and copies to GPU memory) and the draws past the budget.
std::atomic<double> g_gl_upload_ms{0.0}, g_gl_draw_ms{0.0};
// gxm70 (measurement): GL thread time by draw kind (a[0]: 0 vertices in the
// game's memory, 1 vertices copied into the frame, 2 native mesh, 3 skinned
// native mesh), one draw in 16 timed as the totals above.
std::atomic<double> g_gl_kind_ms[4]{}, g_gl_kind_upload_ms[4]{};
std::atomic<std::uint64_t> g_gl_kind_draws[4]{};
double g_gl_mesh_draw_ms[2]{};          // gxm50: GL thread, native mesh draws (plain, skinned)
// gxm51: their timed draws' parts (us): GXM draw state, programs, streams,
// uniforms copy, textures + draw; then here: buffers, attributes, uniform sync.
std::uint64_t g_gl_mesh_parts[8]{};
bool g_gl_mesh_timed{};
double g_gl_mesh_started{};
std::uint64_t g_gl_mesh_draws[2]{};
// PERF builds: the GL thread's draw path split (ms, bytes), for the vitaGL
// fast path work (PERF_LOG 2026-11-13). GL thread only.
double g_pf_hash_ms{}, g_pf_expand_ms{}, g_pf_scratch_ms{}, g_pf_uniform_ms{};
double g_pf_entry_ms{}, g_pf_runs_hash_ms{}, g_pf_lookup_ms{}, g_pf_bind_ms{};  // more of the upload part (2026-11-13)
// These detail timers, the per-op times, the GL state census and vitaGL's
// draw profile cost the GL thread several ms a frame themselves: only with
// ux0:data/burnout/gl_detail.txt (PC: PSPRECOMP_BURNOUT_GL_DETAIL).
const bool g_gl_detail = [] {
#if defined(__vita__)
    std::FILE *f = std::fopen("ux0:data/burnout/gl_detail.txt", "rb");
    if (f != nullptr) std::fclose(f);
    return f != nullptr;
#else
    return std::getenv("PSPRECOMP_BURNOUT_GL_DETAIL") != nullptr;
#endif
}();
// Every draw timed (as before 2026-11-13): with the detail, or
// ux0:data/burnout/time_every_draw.txt to compare.
const bool g_gl_time_every_draw = [] {
#if defined(__vita__)
    std::FILE *f = std::fopen("ux0:data/burnout/time_every_draw.txt", "rb");
    if (f != nullptr) std::fclose(f);
    return g_gl_detail || f != nullptr;
#else
    return g_gl_detail;
#endif
}();
std::uint64_t g_pf_hash_bytes{}, g_pf_scratch_bytes{}, g_pf_dynamic_draws{};
std::atomic<std::uint64_t> g_gl_draws{0u}, g_gl_budget_dropped{0u};
std::uint32_t g_draw_budget{[] { const char *v = std::getenv("PSPRECOMP_BURNOUT_DRAW_BUDGET"); return v != nullptr ? static_cast<std::uint32_t>(std::atoi(v)) : 0u; }()};  // test: draws past this in a frame are not drawn (0: all)
std::uint32_t g_gl_frame_draws{};

// A texture rewritten every frame (the menu movie) and updated in place: on
// the Vita each update of a texture the GPU drew in the last 4 frames got a
// new copy from vitaGL (1 MiB for the movie; the old one freed 4 frames
// later). With the pools full vitaGL waited 1 s per garbage collection and
// the game ended (0.0.43 and 0.0.46 after a while in the main menu). Such a
// texture now rotates through a few GL textures of its own: each update goes
// to one the GPU has not used for 5 frames, written where it is.
struct TextureRing {
    static constexpr int kSize = 6;
    GLuint names[kSize]{};
    std::uint64_t left[kSize]{};  // frame it stopped being the one drawn
    int count = 0, current = -1;
};
std::unordered_map<GLuint, TextureRing> g_rings;  // by the decode thread's texture id
std::uint64_t g_gl_present_count{};
std::uint64_t g_ring_rotations{}, g_ring_waits{};

GLuint gl_texture(GLuint id);
// True (once) for a ring texture never given its size: TexImage allocates it.
std::unordered_map<GLuint, std::uint64_t> g_ring_sizes;  // GL name -> width << 32 | height
bool fresh_ring_texture(GLuint name, std::uint32_t width, std::uint32_t height) {
    if (g_rings.empty()) return false;
    const std::uint64_t size = static_cast<std::uint64_t>(width) << 32u | height;
    for (auto &[id, ring] : g_rings)
        for (int i = 1; i < ring.count; ++i)
            if (ring.names[i] == name) {
                auto [it, inserted] = g_ring_sizes.try_emplace(name, size);
                if (!inserted && it->second == size) return false;
                it->second = size;
                return true;
            }
    return false;
}

void rotate_texture(GLuint id) {
    TextureRing &ring = g_rings[id];
    int next = -1;
    for (int i = 0; i < ring.count && next < 0; ++i) {
        const int at = (ring.current + 1 + i) % ring.count;
        if (at != ring.current && ring.left[at] + 5u <= g_gl_present_count) next = at;
    }
    if (next < 0 && ring.count < TextureRing::kSize) {
        // The first slot is the texture as it was (already the right size).
        if (ring.count == 0) {
            ring.names[0] = gl_texture(id);
            ring.left[0] = g_gl_present_count;
            ring.count = 1;
            ring.current = 0;
        }
        glGenTextures(1, &ring.names[ring.count]);
        next = ring.count++;
    }
    if (next < 0) {
        ++g_ring_waits;  // every one drawn lately: updated in place (vitaGL copies)
        return;
    }
    if (ring.current >= 0) ring.left[ring.current] = g_gl_present_count;
    ring.current = next;
    ++g_ring_rotations;
    g_gl_textures[id] = ring.names[next];
    glBindTexture(GL_TEXTURE_2D, ring.names[next]);
}

GLuint gl_texture(GLuint id) {
    if (id >= g_gl_textures.size()) g_gl_textures.resize(id + 1u, 0u);
    if (g_gl_textures[id] == 0u) glGenTextures(1, &g_gl_textures[id]);
    return g_gl_textures[id];
}

// GL thread: scale of each framebuffer id, and of the one bound (scissor and
// viewport are recorded in PSP pixels).
std::vector<int> g_framebuffer_scales;  // allocated, in eighths as g_scale
std::vector<int> g_framebuffer_drawn;   // drawn at (dynamic resolution), 0: allocated
std::vector<std::uint32_t> g_framebuffer_region;  // valid-region targets: PSP width << 16 | height, 0: others
int g_bound_scale{8};

std::vector<GLuint> g_gl_depths;  // depth/stencil renderbuffer by framebuffer id

void create_target(GLuint framebuffer_id, GLuint texture_id, int width, int height, bool clear = true) {
    gl_state_forget();  // sets GL state itself (tex103)
    if (framebuffer_id < g_gl_framebuffers.size() && g_gl_framebuffers[framebuffer_id] != 0u) {
        // Recreated at another size (dynamic resolution): the old objects go.
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glDeleteFramebuffers(1, &g_gl_framebuffers[framebuffer_id]);
        g_gl_framebuffers[framebuffer_id] = 0u;
        if (framebuffer_id < g_gl_depths.size() && g_gl_depths[framebuffer_id] != 0u) {
            glDeleteRenderbuffers(1, &g_gl_depths[framebuffer_id]);
            g_gl_depths[framebuffer_id] = 0u;
        }
        if (texture_id < g_gl_textures.size() && g_gl_textures[texture_id] != 0u) {
            glDeleteTextures(1, &g_gl_textures[texture_id]);
            g_gl_textures[texture_id] = 0u;
        }
    }
    const GLuint texture = gl_texture(texture_id);
    glBindTexture(GL_TEXTURE_2D, texture);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    GLuint depth = 0u, framebuffer = 0u;
    glGenRenderbuffers(1, &depth);
    glBindRenderbuffer(GL_RENDERBUFFER, depth);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, width, height);
    glGenFramebuffers(1, &framebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
    // Stencil too: the PSP keeps it in the frame buffer's alpha (see flush).
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, depth);
    glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    glClearDepth(0.0);
    glClearStencil(0);
    glDisable(GL_SCISSOR_TEST);
    glDepthMask(GL_TRUE);
    glStencilMask(0xFFu);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    // Not cleared (lazy): vitaGL gives a framebuffer its GXM render target and
    // depth buffer at its first scene, so a level never drawn costs nothing.
    if (clear) glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
    if (framebuffer_id >= g_gl_framebuffers.size()) g_gl_framebuffers.resize(framebuffer_id + 1u, 0u);
    g_gl_framebuffers[framebuffer_id] = framebuffer;
    if (framebuffer_id >= g_gl_depths.size()) g_gl_depths.resize(framebuffer_id + 1u, 0u);
    g_gl_depths[framebuffer_id] = depth;
}

// Latest value of each uniform slot, versioned so a program only uploads what
// changed since it last drew.
struct SlotValue {
    std::array<float, 18 * 4 * kCarGroupMax> values{};
    std::uint32_t count{}, version{};
    bool matrix{};
};
std::array<SlotValue, kSlotCount> g_slot_values;
std::unordered_map<std::uint32_t, Program *> g_variants;  // by variant key; the uber program when one failed
std::deque<Program> g_variant_programs;
Program *g_bound{};  // program in use; null after present changed it

void set_slot(std::uint32_t slot, const float *values, std::uint32_t count, bool matrix) {
    SlotValue &value = g_slot_values[slot];
    // The same values again (a native section sends each piece's uniforms):
    // nothing new for the programs to upload.
    if (value.count == count && value.matrix == matrix && std::memcmp(value.values.data(), values, count * sizeof(float)) == 0) return;
    std::memcpy(value.values.data(), values, count * sizeof(float));
    value.count = count;
    value.matrix = matrix;
    ++value.version;
}

// Preprocessor defines of a variant key (bits set in flush and
// upload_vertex_state).

// Variants met while playing are appended to this file and compiled at the
// next launch with the known ones (empty: not kept).
std::string g_variant_list;
bool g_booting{true};  // compiling the variants at launch

void remember_variant(std::uint32_t key) {
    if (g_booting || g_variant_list.empty()) return;
    if (std::FILE *file = std::fopen(g_variant_list.c_str(), "a")) {
        std::fprintf(file, "%08X\n", static_cast<unsigned>(key));
        std::fclose(file);
    }
}

std::uint32_t g_current_key{};
// GL thread state the probe modes change around a draw.
bool g_gl_depth_mask{true};
GLenum g_gl_depth_func{GL_LESS};
GLboolean g_gl_color_rgb{GL_TRUE}, g_gl_color_alpha{GL_TRUE};
bool g_prepass_next{};  // the next Draw is a cut-out drawn with a depth prepass
GLuint g_gl_bound_texture{};
std::unordered_map<GLuint, std::array<GLint, 2>> g_gl_filters;
bool g_fragment_stats_flush{};
void use_program(std::uint32_t key) {
    g_current_key = key;
    static const bool uber_only = std::getenv("PSPRECOMP_BURNOUT_UBER") != nullptr;
    auto it = g_variants.find(key);
    if (it == g_variants.end()) {
        Program *program = &g_uber;
        const double started = host_now_ms();
        if (!uber_only) {
            Program &variant = g_variant_programs.emplace_back();
            std::string error;
            if (link(variant, kVariantVertexShader, kVariantFragmentShader, false, error, variant_defines(key))) {
                program = &variant;
            } else {
                g_variant_programs.pop_back();
                trace(("program variant failed, using the general shaders: " + error).c_str());
            }
        }
        it = g_variants.emplace(key, program).first;
        if (g_probe_mode.load(std::memory_order_relaxed) == 0u) remember_variant(key);
        char line[96];
        std::snprintf(line, sizeof(line), "program variant %06X (%u so far) in %.0f ms", static_cast<unsigned>(key),
                      static_cast<unsigned>(g_variants.size()), host_now_ms() - started);
        trace(line);
    }
    if (g_bound != it->second) {
        g_bound = it->second;
        glUseProgram(g_bound->id);
    }
}


void compile_remembered_variants() {
    if (g_variant_list.empty()) return;
    std::FILE *file = std::fopen(g_variant_list.c_str(), "r");
    if (file == nullptr) return;
    unsigned key = 0u;
    while (std::fscanf(file, "%x", &key) == 1) use_program(key);
    std::fclose(file);
}

void sync_uniforms() {
    if (g_bound == nullptr) use_program(0u);
    Program &program = *g_bound;
    for (int i = 0; i < kSlotCount; ++i) {
        const GLint location = program.slots[i];
        const SlotValue &value = g_slot_values[i];
        if (location < 0 || program.versions[i] == value.version) continue;
        program.versions[i] = value.version;
        if (value.matrix) glUniformMatrix4fv(location, 1, GL_FALSE, value.values.data());
        else glUniform4fv(location, static_cast<GLsizei>(value.count / 4u), value.values.data());
    }
}

#if defined(__vita__)
// IEEE half from float, rounded to nearest even (as the Vita's __fp16 casts
// in vitaGL's vglSetUniformData).
std::uint16_t half_of(float f) {
    std::uint32_t x;
    std::memcpy(&x, &f, 4);
    const std::uint32_t sign = (x >> 16) & 0x8000u;
    const std::uint32_t exp = (x >> 23) & 0xFFu;
    std::uint32_t mant = x & 0x7FFFFFu;
    if (exp == 0xFFu) return static_cast<std::uint16_t>(sign | 0x7C00u | (mant != 0u ? 0x200u | (mant >> 13) : 0u));
    const int e = static_cast<int>(exp) - 127 + 15;
    if (e >= 31) return static_cast<std::uint16_t>(sign | 0x7C00u);
    if (e <= 0) {
        if (e < -10) return static_cast<std::uint16_t>(sign);
        mant |= 0x800000u;
        const int shift = 14 - e;
        std::uint32_t h = mant >> shift;
        const std::uint32_t rest = mant & ((1u << shift) - 1u), half = 1u << (shift - 1);
        if (rest > half || (rest == half && (h & 1u) != 0u)) ++h;
        return static_cast<std::uint16_t>(sign | h);
    }
    std::uint32_t h = static_cast<std::uint32_t>(e) << 10 | mant >> 13;
    const std::uint32_t rest = mant & 0x1FFFu;
    if (rest > 0x1000u || (rest == 0x1000u && (h & 1u) != 0u)) ++h;  // may carry into the exponent: still right
    return static_cast<std::uint16_t>(sign | h);
}
// The bound program's own uniform buffers, brought up to date; false: the
// program cannot use them (then vitaGL's, through glUniform).
bool direct_uniforms(Program &program, const void *&vertex, const void *&fragment) {
    if (!program.direct) program.direct = std::make_shared<Program::Direct>();
    Program::Direct &d = *program.direct;
    if (!d.tried) {
        d.tried = true;
        const SceGxmProgram *vgxp = nullptr, *fgxp = nullptr;
        const void *vbuf = nullptr, *fbuf = nullptr;
        std::uint32_t vbytes = 0u, fbytes = 0u;
        if (!vglGetProgramDirect(program.id, &vgxp, &fgxp, &vbuf, &vbytes, &fbuf, &fbytes)) return false;
        if (vbuf != nullptr) d.vertex.assign(static_cast<const std::uint8_t *>(vbuf), static_cast<const std::uint8_t *>(vbuf) + vbytes);
        if (fbuf != nullptr) d.fragment.assign(static_cast<const std::uint8_t *>(fbuf), static_cast<const std::uint8_t *>(fbuf) + fbytes);
        bool ok = true;
        const auto find = [&](const SceGxmProgram *gxp, const char *name, std::int32_t &at, std::uint8_t &half, std::size_t bytes) {
            at = -1;
            const SceGxmProgramParameter *param = sceGxmProgramFindParameterByName(gxp, name);
            if (param == nullptr || sceGxmProgramParameterGetCategory(param) != SCE_GXM_PARAMETER_CATEGORY_UNIFORM) return;
            const SceGxmParameterType type = sceGxmProgramParameterGetType(param);
            if (type != SCE_GXM_PARAMETER_TYPE_F32 && type != SCE_GXM_PARAMETER_TYPE_F16) {
                ok = false;
                return;
            }
            at = static_cast<std::int32_t>(sceGxmProgramParameterGetResourceIndex(param) * 4u);
            half = type == SCE_GXM_PARAMETER_TYPE_F16 ? 1u : 0u;
            if (static_cast<std::size_t>(at) >= bytes) ok = false;
        };
        for (int i = 0; i < kSlotCount; ++i) {
            find(vgxp, kSlotNames[i], d.vertex_at[i], d.vertex_half[i], d.vertex.size());
            find(fgxp, kSlotNames[i], d.fragment_at[i], d.fragment_half[i], d.fragment.size());
            d.versions[i] = UINT32_MAX;  // written at the first draw
        }
        d.ok = ok;
    }
    if (!d.ok) return false;
    for (int i = 0; i < kSlotCount; ++i) {
        const SlotValue &value = g_slot_values[i];
        if (d.versions[i] == value.version || (d.vertex_at[i] < 0 && d.fragment_at[i] < 0)) continue;
        if (value.count == 0u) continue;  // never set: vitaGL's initial bytes stay
        d.versions[i] = value.version;
        const auto write = [&](std::vector<std::uint8_t> &buffer, std::int32_t at, bool half) {
            if (at < 0) return;
            const std::size_t bytes = value.count * (half ? 2u : 4u);
            if (static_cast<std::size_t>(at) + bytes > buffer.size()) return;
            if (!half) {
                std::memcpy(buffer.data() + at, value.values.data(), bytes);
            } else {
                for (std::uint32_t k = 0; k < value.count; ++k) {
                    const std::uint16_t h = half_of(value.values[k]);
                    std::memcpy(buffer.data() + at + k * 2u, &h, 2u);
                }
            }
        };
        write(d.vertex, d.vertex_at[i], d.vertex_half[i] != 0u);
        write(d.fragment, d.fragment_at[i], d.fragment_half[i] != 0u);
    }
    vertex = d.vertex.empty() ? nullptr : d.vertex.data();
    fragment = d.fragment.empty() ? nullptr : d.fragment.data();
    return true;
}
const int g_direct_uniforms_setting = [] {
#if defined(BURNOUT_OWN_GXM)
    return 0;
#endif
    // tex102: on by default; no_direct_uniforms.txt off, direct_uniforms_ab.txt alternating.
    if (std::FILE *f = std::fopen("ux0:data/burnout/direct_uniforms_ab.txt", "rb")) { std::fclose(f); return 2; }
    if (std::FILE *f = std::fopen("ux0:data/burnout/no_direct_uniforms.txt", "rb")) { std::fclose(f); return 0; }
    return 1;
}();
#endif

// Triangle indices of a batch from its runs (see g_batch_runs).
void expand_indices(std::uint16_t *out, const std::uint32_t *runs, std::uint32_t run_words, const std::uint16_t *explicit_indices) {
    for (std::uint32_t r = 0; r + 1u < run_words; r += 2u) {
        const std::uint32_t first = runs[r], count = runs[r + 1u] & 0xFFFFFFu, kind = runs[r + 1u] >> 24u;
        switch (kind) {
        case 3u:
            for (std::uint32_t i = 0; i + 2u < count; i += 3u) {
                out[0] = static_cast<std::uint16_t>(first + i);
                out[1] = static_cast<std::uint16_t>(first + i + 1u);
                out[2] = static_cast<std::uint16_t>(first + i + 2u);
                out += 3;
            }
            break;
        case 4u:
            for (std::uint32_t i = 0; i + 2u < count; ++i) {
                out[0] = static_cast<std::uint16_t>(first + i + (i & 1u));
                out[1] = static_cast<std::uint16_t>(first + i + 1u - (i & 1u));
                out[2] = static_cast<std::uint16_t>(first + i + 2u);
                out += 3;
            }
            break;
        case 5u:
            for (std::uint32_t i = 1; i + 1u < count; ++i) {
                out[0] = static_cast<std::uint16_t>(first);
                out[1] = static_cast<std::uint16_t>(first + i);
                out[2] = static_cast<std::uint16_t>(first + i + 1u);
                out += 3;
            }
            break;
        default:
            std::memcpy(out, explicit_indices + first, count * sizeof(std::uint16_t));
            out += count;
            break;
        }
    }
}

// Static geometry in GPU buffers (GL thread). A draw of guest vertices drawn
// in place (the track, the cars' bodies: in_frame 0) was copied into GPU
// scratch memory with its expanded indices every frame (vertex+index upload,
// 6-8 ms a frame on the Vita's GL thread, beside the GE front end since
// 0.0.38). The same vertices with the same runs keep a vertex and an index
// buffer. A hash of the vertices catches the track streaming new geometry
// into the same place, and the game's own changes in place; unused
// buffers go after 300 frames, or sooner past the budget.
// PC: PSPRECOMP_BURNOUT_NO_STATIC_VBO.
struct StaticGeometry {
    GLuint vertex_buffer{}, index_buffer{};
    std::uint64_t probe{};
    std::uint32_t bytes{}, index_bytes{};
    std::uint64_t used{};
    std::uint32_t changes{};  // times its vertices were found rewritten
    bool changing{};          // rewritten again and again: copied each frame instead
#if defined(__vita__)
    vglDirectCache direct{};  // tex100: patched vertex program of the direct draw
#endif
#if defined(BURNOUT_OWN_GXM)
    burnout::gxm::MeshDraw gxm_draw{};  // gxm74: own GXM direct draws, as the native meshes
#endif
};
struct GeometryKey {
    std::uintptr_t pointer{};
    std::uint32_t bytes{}, index_count{};
    std::uint64_t runs{};
    bool operator==(const GeometryKey &o) const noexcept {
        return pointer == o.pointer && bytes == o.bytes && index_count == o.index_count && runs == o.runs;
    }
};
struct GeometryKeyHash {
    std::size_t operator()(const GeometryKey &k) const noexcept {
        std::uint64_t h = static_cast<std::uint64_t>(k.pointer) * 0x9E3779B97F4A7C15ull;
        h ^= (static_cast<std::uint64_t>(k.bytes) << 32u | k.index_count) + 0x632BE59BD9B4E019ull + (h << 6u) + (h >> 2u);
        h ^= k.runs + (h << 6u) + (h >> 2u);
        return static_cast<std::size_t>(h ^ (h >> 31u));
    }
};
const bool g_static_vbo = std::getenv("PSPRECOMP_BURNOUT_NO_STATIC_VBO") == nullptr;
// Native track pieces (2026-11-15): a Draw op of a chunk keeps the geometry
// entry it found (GL thread), so later plays skip the runs hash and the map
// lookup (~3 ms of the GL thread's "upload" a race frame with ~290 pieces).
// Any eviction bumps the generation (an entry may be gone); the vertices are
// still hashed as before. PC: PSPRECOMP_BURNOUT_NO_DRAW_CACHE;
// Vita: ux0:data/burnout/no_draw_cache.txt (draw_cache_ab.txt alternates).
struct DrawCache {
    StaticGeometry *geometry{};
    std::uint64_t generation{};
};
std::uint64_t g_geometry_generation{1u};
std::unordered_map<const std::uint32_t *, DrawCache> *g_draw_cache{};  // set by play_native
int draw_cache_setting() {
#if defined(__vita__)
    if (std::FILE *f = std::fopen("ux0:data/burnout/draw_cache_ab.txt", "rb")) { std::fclose(f); return 2; }
    // Off in 0.0.83-tex35 (Vita: the vertices' hash was the cost, not the
    // lookup). On by default since tex99: with that hash on the probe worker
    // (tex98), the A/B gives the GL thread 60.6/61.8 % against 63.7/64.8 %.
    if (std::FILE *f = std::fopen("ux0:data/burnout/no_draw_cache.txt", "rb")) { std::fclose(f); return 0; }
    return 1;
#else
    const char *v = std::getenv("PSPRECOMP_BURNOUT_DRAW_CACHE_AB");
    if (v != nullptr) return 2;
    const char *on = std::getenv("PSPRECOMP_BURNOUT_DRAW_CACHE");
    return on == nullptr || std::atoi(on) != 0 ? 1 : 0;
#endif
}
const int g_draw_cache_setting = draw_cache_setting();
std::unordered_map<GeometryKey, StaticGeometry, GeometryKeyHash> g_geometry;
std::uint64_t g_geometry_frame{}, g_geometry_bytes{};
// Static geometry: a known piece's vertices hashed once in this many frames
// (set_probe_every; PSPRECOMP_BURNOUT_PROBE_EVERY on the PC).
std::uint32_t g_probe_every = [] {
    const char *v = std::getenv("PSPRECOMP_BURNOUT_PROBE_EVERY");
    return v != nullptr ? static_cast<std::uint32_t>(std::max(1, std::atoi(v))) : 1u;
}();
std::uint64_t g_geometry_hits{}, g_geometry_misses{}, g_geometry_stale{};
// Pieces whose vertices changed once (by address, kept across evictions):
// hashed every frame from then on, whatever g_probe_every (2026-11-13: with
// one check in 4 frames, a piece the game rewrites, the road's colours in a
// tunnel, was drawn stale 3 frames in 4 until it counted 3 changes: flicker).
std::unordered_set<std::uintptr_t> g_geometry_ever_changed;
std::uint64_t g_geometry_late{};  // changes first seen by a staggered check (shown up to N-1 frames late)
std::uint32_t g_geometry_count{};  // g_geometry.size(), for the log (another thread)
constexpr std::uint64_t kGeometryBudget = 24ull << 20u;

std::uint64_t runs_hash(const std::uint32_t *runs, std::uint32_t run_words, const std::uint16_t *explicit_indices) noexcept {
    std::uint64_t h = 0xCBF29CE484222325ull ^ run_words;
    for (std::uint32_t r = 0; r < run_words; ++r) h = (h ^ runs[r]) * 0x100000001B3ull;
    // Explicit indices (runs of other kinds): their values too.
    for (std::uint32_t r = 0; r + 1u < run_words; r += 2u) {
        const std::uint32_t first = runs[r], count = runs[r + 1u] & 0xFFFFFFu, kind = runs[r + 1u] >> 24u;
        if (kind == 3u || kind == 4u || kind == 5u) continue;
        for (std::uint32_t i = 0; i < count; ++i) h = (h ^ explicit_indices[first + i]) * 0x100000001B3ull;
    }
    return h;
}

// gxm107: the sweep (once in 60 frames) dropped every piece unused for 300
// frames at once. In a fast player race that is 600-2,400 buffers: ~15 ms in
// that frame's Present, then 18-32 ms two frames later when the renderer
// gives their memory back (collect_released), once a second. The sweep now
// only takes the pieces out of the table; their buffers are deleted a few a
// frame until the next sweep. Vita no_evict_spread.txt, PC
// PSPRECOMP_BURNOUT_EVICT_SPREAD=0: all at once as before.
std::vector<GLuint> g_geometry_doomed;
const bool g_evict_spread = [] {
#if defined(__vita__)
    std::FILE *f = std::fopen("ux0:data/burnout/no_evict_spread.txt", "rb");
    if (f != nullptr) std::fclose(f);
    return f == nullptr;
#else
    const char *e = std::getenv("PSPRECOMP_BURNOUT_EVICT_SPREAD");
    return e == nullptr || e[0] != '0';
#endif
}();
void delete_doomed_geometry(std::size_t limit) {
    while (limit-- != 0u && !g_geometry_doomed.empty()) {
        glDeleteBuffers(1, &g_geometry_doomed.back());
        g_geometry_doomed.pop_back();
    }
}
void evict_geometry(bool all) {
    // Short of memory (or all asked): nothing is put off.
    const bool now = all || !g_evict_spread || g_geometry_bytes > kGeometryBudget;
    for (auto it = g_geometry.begin(); it != g_geometry.end();) {
        StaticGeometry &g = it->second;
        if (all || g.used + 300u < g_geometry_frame || (g_geometry_bytes > kGeometryBudget && g.used + 2u < g_geometry_frame)) {
            if (g.vertex_buffer != 0u) g_geometry_doomed.push_back(g.vertex_buffer);
            if (g.index_buffer != 0u) g_geometry_doomed.push_back(g.index_buffer);
            g_geometry_bytes -= std::min<std::uint64_t>(g_geometry_bytes, g.bytes + g.index_bytes);
            it = g_geometry.erase(it);
            ++g_geometry_generation;
        } else {
            ++it;
        }
    }
    g_geometry_count = static_cast<std::uint32_t>(g_geometry.size());
    if (now) delete_doomed_geometry(g_geometry_doomed.size());
}

// ------------------------------------------- static geometry probes ahead (tex93)
// The GL thread hashes each static piece's vertices to see whether the game
// rewrote them (~2.6 ms a race frame on the Vita's core 2). Since tex93 a
// worker (Vita: core 3, nearly idle since tex92) hashes them ahead: at the
// start of a frame the GL thread lists the static draws it is about to make
// (vertex pointer, bytes; probe_frame_begin) and the worker hashes them in
// that order. A draw whose hash is ready takes it; otherwise the GL thread
// hashes as before. Same hash of the same bytes: only the core changes.
// Pieces new or ever seen changing keep the GL thread's own hash at the draw
// (no change shown later than before); the others, hashed 1 frame in 4 on the
// Vita until now, get a hash every frame. A buffer is uploaded with the GL
// thread's own hash of what it uploads. Off: no_probe_worker.txt (Vita),
// PSPRECOMP_BURNOUT_PROBE_WORKER=0 (PC). It serves any renderer that keeps
// static pieces in GPU memory (the own GXM path too), not only vitaGL.
struct ProbeEntry {
    const std::uint8_t *vertices;
    std::uint32_t bytes;
    std::uint64_t probe;
};
// What the GL thread hands over (tex97): a frame draw, or a native section
// (its drawn pieces' draws, expanded by the worker from the section's table:
// sections live 120 frames past their retirement, see native_sweep).
struct ProbeToken {
    const void *chunk;  // NativeChunk, null: `entry` is a frame draw
    ProbeEntry entry;
    std::uint32_t mask_at;  // the section's drawn-piece mask in ProbeJob::masks
};
constexpr std::uint32_t kProbeMax = 2048u;
struct ProbeJob {
    std::vector<ProbeToken> tokens;    // GL thread, before posting
    std::vector<std::uint32_t> masks;
    std::unique_ptr<ProbeEntry[]> entries{new ProbeEntry[kProbeMax]};  // worker writes, GL reads below `listed`
    std::unique_ptr<std::atomic<std::uint32_t>[]> stamps{new std::atomic<std::uint32_t>[kProbeMax]};  // == serial: hashed
    std::atomic<std::uint32_t> listed{0};
    std::uint32_t serial{};
    std::atomic<std::uint32_t> gl_at{0};  // the GL thread's cursor: the worker hashes nothing below it
    std::atomic<bool> busy{false};        // the worker holds it
    // tex98: the worker walks the frame's ops itself (probe_collect); the GL
    // thread waits for that walk before the frame's buffers are released.
    const struct Frame *frame{};
    std::atomic<bool> walking{false};
    ProbeJob() {
        for (std::uint32_t i = 0; i < kProbeMax; ++i) stamps[i].store(0u, std::memory_order_relaxed);
    }
};
// 0 off, 1 on, 2 alternating per 300 frames (A/B in one run:
// probe_worker_ab.txt, PSPRECOMP_BURNOUT_PROBE_WORKER=2).
const int g_probe_worker_on = [] {
#if defined(__vita__)
    if (std::FILE *f = std::fopen("ux0:data/burnout/probe_worker_ab.txt", "rb")) { std::fclose(f); return 2; }
    // tex105: off by default. Core 0 bounds the frame since tex103 and this
    // worker's reads of the vertices slow the game's code (memory traffic):
    // A/B in a long race, 7 pairs of windows, 23.7 ms a frame without against
    // 24.1 with (user_main 16.6 against 16.9); the GL thread hashes instead
    // (68 against 62 %, still below the frame). probe_worker.txt: on.
    if (std::FILE *f = std::fopen("ux0:data/burnout/probe_worker.txt", "rb")) { std::fclose(f); return 1; }
    return 0;
#else
    const char *v = std::getenv("PSPRECOMP_BURNOUT_PROBE_WORKER");
    return v == nullptr ? 1 : std::atoi(v);
#endif
}();
// tex100: direct draws (vglDrawDirect) of cached static geometry; Vita only.
// On by default since tex101 (Vita A/B: GL thread 61.0/60.3 % against
// 63.2/62.3 %; screenshots: only animated parts differ): no_gxm_direct.txt
// off, gxm_direct_ab.txt alternating per 300 frames.
const int g_gxm_direct = [] {
#if defined(BURNOUT_OWN_GXM)
    return 0;  // vitaGL's direct draws: none without vitaGL
#elif defined(__vita__)
    if (std::FILE *f = std::fopen("ux0:data/burnout/gxm_direct_ab.txt", "rb")) { std::fclose(f); return 2; }
    if (std::FILE *f = std::fopen("ux0:data/burnout/no_gxm_direct.txt", "rb")) { std::fclose(f); return 0; }
    return 1;
#else
    return 0;
#endif
}();
std::uint64_t g_direct_draws{}, g_direct_fallbacks{}, g_direct_own_uniforms{};  // GL thread, for the log
// gxm74: static draws from GPU buffers (track pieces, in-place batches)
// drawn as the native meshes, straight to the own GXM renderer: no GL vertex
// arrays, the patched vertex program kept by the geometry. Vita
// no_static_direct.txt off, static_direct_ab.txt alternating per 300 frames.
const int g_static_direct = [] {
#if defined(__vita__)
    if (std::FILE *f = std::fopen("ux0:data/burnout/static_direct_ab.txt", "rb")) { std::fclose(f); return 2; }
    if (std::FILE *f = std::fopen("ux0:data/burnout/no_static_direct.txt", "rb")) { std::fclose(f); return 0; }
#endif
    return 1;
}();
bool static_direct_now() {
    return g_static_direct == 1 || (g_static_direct == 2 && ((g_geometry_frame / 300u) & 1u) != 0u);
}
std::uint64_t g_static_direct_draws{};
// gxm52: native meshes drawn straight to the own GXM renderer. On by
// default; Vita no_mesh_direct.txt off, mesh_direct_ab.txt alternating per
// 300 frames (on in odd windows).
const int g_mesh_direct = [] {
#if defined(__vita__)
    if (std::FILE *f = std::fopen("ux0:data/burnout/mesh_direct_ab.txt", "rb")) { std::fclose(f); return 2; }
    if (std::FILE *f = std::fopen("ux0:data/burnout/no_mesh_direct.txt", "rb")) { std::fclose(f); return 0; }
#endif
    return 1;
}();
bool mesh_direct_now() {
    return g_mesh_direct == 1 || (g_mesh_direct == 2 && ((g_geometry_frame / 300u) & 1u) != 0u);
}
bool gxm_direct_now() {
    return g_gxm_direct == 1 || (g_gxm_direct == 2 && ((g_geometry_frame / 300u) & 1u) != 0u);
}
ProbeJob g_probe_jobs[2];
ProbeJob *g_probe_job{};         // GL thread: this frame's, null: none
std::uint32_t g_probe_cursor{};  // GL thread: next entry expected
std::uint32_t g_probe_flip{};
SyncMutex g_probe_mutex{"probe"};
SyncCondition g_probe_cv{"probe", g_probe_mutex};
ProbeJob *g_probe_posted{};      // under g_probe_mutex
bool g_probe_started{};
double g_probe_collect_ms{};  // GL thread: waiting for the worker's walk of the frame
std::uint64_t g_probe_ahead{}, g_probe_own{}, g_probe_missed{}, g_probe_unlisted{}, g_probe_fresh{};  // GL thread, for the log

// Worker: lists one entry and hashes it unless the GL thread is past it.
bool probe_append(ProbeJob &job, const ProbeEntry &e) {
    const std::uint32_t i = job.listed.load(std::memory_order_relaxed);
    if (i >= kProbeMax) return false;
    job.entries[i] = e;
    if (i >= job.gl_at.load(std::memory_order_relaxed)) {
        job.entries[i].probe = fnv(e.vertices, e.bytes, 0x9AE16A3B2F90404Full ^ e.bytes);
        job.stamps[i].store(job.serial, std::memory_order_release);
    }
    job.listed.store(i + 1u, std::memory_order_release);
    return true;
}
bool probe_chunk(ProbeJob &job, const void *chunk, const std::uint32_t *mask);  // with NativeChunk
void probe_collect(const Frame &frame, ProbeJob &job);

void probe_worker() {
#if defined(__vita__)
    sceKernelChangeThreadCpuAffinityMask(sceKernelGetThreadId(), 0x80000);  // core 3
#endif
    core_load::register_current_thread("probe");
    for (;;) {
        ProbeJob *job;
        {
            std::unique_lock lock(g_probe_mutex);
            g_probe_cv.wait(lock, [] { return g_probe_posted != nullptr; });
            job = g_probe_posted;
            g_probe_posted = nullptr;
        }
        job->tokens.clear();
        job->masks.clear();
        probe_collect(*job->frame, *job);
        job->walking.store(false, std::memory_order_release);
        for (const ProbeToken &t : job->tokens) {
            if (job->gl_at.load(std::memory_order_relaxed) == UINT32_MAX) break;
            if (t.chunk == nullptr ? !probe_append(*job, t.entry) : !probe_chunk(*job, t.chunk, job->masks.data() + t.mask_at)) break;
        }
        job->busy.store(false, std::memory_order_release);
    }
}

// GL thread: hands this frame to the worker (it lists the draws itself).
void probe_frame_begin(const Frame &frame) {
    g_probe_job = nullptr;
    if (g_probe_worker_on == 0 || !g_static_vbo) return;
    if (g_probe_worker_on == 2 && ((g_geometry_frame / 300u) & 1u) == 0u) return;
    ProbeJob &job = g_probe_jobs[g_probe_flip ^= 1u];
    if (job.busy.load(std::memory_order_acquire)) return;  // still finishing an old frame: hashed here
    job.frame = &frame;
    job.walking.store(true, std::memory_order_relaxed);
    if (++job.serial == 0u) job.serial = 1u;
    job.listed.store(0u, std::memory_order_relaxed);
    job.gl_at.store(0u, std::memory_order_relaxed);
    job.busy.store(true, std::memory_order_relaxed);
    if (!g_probe_started) {
        g_probe_started = true;
        start_detached(probe_worker, 64u * 1024u);
    }
    {
        std::lock_guard lock(g_probe_mutex);
        // The previous frame's job not picked up yet: dropped (its draws are past).
        if (g_probe_posted != nullptr) {
            g_probe_posted->walking.store(false, std::memory_order_release);
            g_probe_posted->busy.store(false, std::memory_order_release);
        }
        g_probe_posted = &job;
        g_probe_cv.notify_all();
    }
    g_probe_job = &job;
    g_probe_cursor = 0u;
}
void probe_frame_end() {
    if (g_probe_job != nullptr) {
        g_probe_job->gl_at.store(UINT32_MAX, std::memory_order_relaxed);
        // The frame's buffers are released after this: the worker must be done
        // reading them (its walk ends long before the replay as a rule).
        if (g_probe_job->walking.load(std::memory_order_acquire)) {
            const double started = host_now_ms();
            while (g_probe_job->walking.load(std::memory_order_acquire)) {
#if defined(__vita__)
                sceKernelDelayThread(50);
#else
                std::this_thread::yield();
#endif
            }
            g_probe_collect_ms += host_now_ms() - started;
        }
    }
    g_probe_job = nullptr;
}
// GL thread, at each static draw (all of them, to keep the cursor): the
// worker's hash of these vertices if it is ready.
bool probe_take(const std::uint8_t *vertices, std::uint32_t bytes, std::uint64_t &probe) {
    ProbeJob *job = g_probe_job;
    if (job == nullptr) {
        ++g_probe_missed;  // no job this frame
        return false;
    }
    const std::uint32_t n = job->listed.load(std::memory_order_acquire);
    std::uint32_t k = g_probe_cursor;
    for (std::uint32_t s = 0; s < 8u; ++s, ++k) {
        if (k >= n) {
            // Not listed yet: the GL thread is ahead of the worker. The entry
            // at the cursor is this draw (same order): passed, so the cursor
            // keeps up and the worker does not hash it.
            if (s == 0u) {
                g_probe_cursor = k + 1u;
                job->gl_at.store(k + 1u, std::memory_order_relaxed);
            }
            ++g_probe_missed;
            return false;
        }
        const ProbeEntry &e = job->entries[k];
        if (e.vertices != vertices || e.bytes != bytes) continue;
        g_probe_cursor = k + 1u;
        job->gl_at.store(k + 1u, std::memory_order_relaxed);
        if (job->stamps[k].load(std::memory_order_acquire) != job->serial) {
            ++g_probe_missed;
            return false;
        }
        probe = e.probe;
        return true;
    }
    ++g_probe_unlisted;
    return false;
}

#if !defined(__vita__)
// Research (PSPRECOMP_BURNOUT_MERGE_STATE, 2026-11-16): the GL state merged
// draws and the native pieces' own draws are made with.
bool g_in_play_native{};
void merge_state_stats(const char *who) {
    static const bool on = std::getenv("PSPRECOMP_BURNOUT_MERGE_STATE") != nullptr;
    if (!on) return;
    GLboolean mask = GL_FALSE, colour[4]{};
    GLint func = 0, front = 0;
    glGetBooleanv(GL_DEPTH_WRITEMASK, &mask);
    glGetBooleanv(GL_COLOR_WRITEMASK, colour);
    glGetIntegerv(GL_DEPTH_FUNC, &func);
    glGetIntegerv(GL_FRONT_FACE, &front);
    char key[160];
    std::snprintf(key, sizeof(key), "%s depth test %d mask %d func %04X cull %d front %04X blend %d colour %d%d%d%d", who,
                  glIsEnabled(GL_DEPTH_TEST) ? 1 : 0, mask ? 1 : 0, func, glIsEnabled(GL_CULL_FACE) ? 1 : 0, front,
                  glIsEnabled(GL_BLEND) ? 1 : 0, colour[0], colour[1], colour[2], colour[3]);
    static std::map<std::string, std::uint64_t> counts;
    static std::uint64_t total = 0u;
    ++counts[key];
    if ((++total & 16383u) == 0u) {
        for (const auto &[k, n] : counts) std::fprintf(stderr, "[mstate] %llu %s\n", (unsigned long long)n, k.c_str());
        std::fprintf(stderr, "[mstate] --\n");
    }
}
#endif
void draw_body(const Frame &frame, const std::uint32_t *a, double started);
void draw(const Frame &frame, const std::uint32_t *a) {
    if (g_draw_budget != 0u && g_gl_frame_draws >= g_draw_budget) {
        g_gl_budget_dropped.store(g_gl_budget_dropped.load() + 1u);
        return;
    }
    ++g_gl_frame_draws;
    g_gl_draws.store(g_gl_draws.load() + 1u);
    // A clock read costs ~0.9 us on the Vita and this took three a draw
    // (~1.2 ms a race frame on core 2, 2026-11-13): one draw in 16 is timed
    // and counts for 16 (every draw in the detailed measure).
    static std::uint32_t draws = 0u;
    const bool timed = g_gl_time_every_draw || (++draws & 15u) == 0u;
    const double weight = g_gl_time_every_draw ? 1.0 : 16.0;
    const double started = timed ? host_now_ms() : 0.0;
#if !defined(__vita__)
    if (g_in_play_native) merge_state_stats("piece ");
#endif
    // gxm50 (measurement): the native meshes' draws (cars: 2 plain, 3 skinned), one in 4.
    static std::uint32_t mesh_draws = 0u;
    const bool mesh = a[0] == 2u || a[0] == 3u;
    const bool mesh_timed = mesh && (++mesh_draws & 3u) == 0u;
    const double mesh_started = mesh_timed ? (timed ? started : host_now_ms()) : 0.0;
    g_gl_mesh_timed = mesh_timed && g_car_detail;
    g_gl_mesh_started = mesh_started;
#if defined(BURNOUT_OWN_GXM)
    burnout::gxm::set_draw_parts(mesh_timed && g_car_detail ? g_gl_mesh_parts : nullptr);
#endif
    draw_body(frame, a, started);
#if defined(BURNOUT_OWN_GXM)
    burnout::gxm::set_draw_parts(nullptr);
#endif
    g_gl_mesh_timed = false;
    if (timed || mesh_timed) {
        const double now = host_now_ms();
        if (timed) g_gl_draw_ms.store(g_gl_draw_ms.load() + (now - started) * weight);
        if (timed) g_gl_kind_ms[a[0] == 4u ? 1u : a[0] & 3u].store(g_gl_kind_ms[a[0] == 4u ? 1u : a[0] & 3u].load() + (now - started) * weight);
        if (mesh_timed) g_gl_mesh_draw_ms[a[0] - 2u] += (now - mesh_started) * 4.0;
    }
    if (mesh) ++g_gl_mesh_draws[a[0] - 2u];
    g_gl_kind_draws[a[0] == 4u ? 1u : a[0] & 3u].store(g_gl_kind_draws[a[0] == 4u ? 1u : a[0] & 3u].load() + 1u);
}
void draw_body(const Frame &frame, const std::uint32_t *a, double started) {
    struct GlPhaseScope {
        std::uint32_t outer = gl_phase;
        GlPhaseScope() { gl_phase = 1u; }
        ~GlPhaseScope() { gl_phase = outer; }
    } gl_phase_scope;
    const std::uint32_t in_frame = a[0], source = a[1], bytes = a[2], stride = a[3] & 0xFFFFu, attribs_at = a[4];
    // In-place vertices with a shorter PSP stride (batch_source_stride): padded
    // to `stride` where they are uploaded (fields at the same offsets).
    const std::uint32_t source_stride = a[3] >> 16u;
    static std::vector<std::uint8_t> padded;
    const auto pad = [&](const std::uint8_t *from) {
        const std::uint32_t count = bytes / source_stride;
        padded.assign(static_cast<std::size_t>(count) * stride, 0u);
        for (std::uint32_t i = 0; i < count; ++i) std::memcpy(padded.data() + static_cast<std::size_t>(i) * stride, from + static_cast<std::size_t>(i) * source_stride, source_stride);
    };
    std::uint32_t upload_bytes = bytes;
    const std::uint32_t runs_at = a[5], run_words = a[6], explicit_at = a[7], index_count = a[8];
    const std::uint8_t *vertices = frame.data.data() + source;
    NativeMesh *mesh = nullptr;
    if (in_frame == 0u || in_frame == 4u) {  // 4 (gxm108): in place in a list's copy, not static
        std::uintptr_t pointer;
        std::memcpy(&pointer, vertices, sizeof(pointer));
        vertices = reinterpret_cast<const std::uint8_t *>(pointer);
    } else if (in_frame == 2u || in_frame == 3u) {
        std::uintptr_t pointer;
        std::memcpy(&pointer, vertices, sizeof(pointer));
        mesh = reinterpret_cast<NativeMesh *>(pointer);
        vertices = mesh->vertices.data();
    }
    // tex137: in_frame 3, a mesh with weights (attributes 4 and 5).
    const GLuint attrib_count = in_frame == 3u ? 6u : 4u;
    std::array<AttribSetup, 6> attribs{};
    std::memcpy(attribs.data(), frame.data.data() + attribs_at, attrib_count * sizeof(AttribSetup));
    const auto *runs = reinterpret_cast<const std::uint32_t *>(frame.data.data() + runs_at);
    const auto *explicit_indices = reinterpret_cast<const std::uint16_t *>(frame.data.data() + explicit_at);
    static std::vector<std::uint16_t> expanded;
    const void *indices = nullptr;
    std::uintptr_t base = 0u;
    bool cached = false;
    static bool vbo_failed = false;  // the GPU heap refused a buffer once: copies from then on
#if defined(__vita__)
    GLuint direct_vbo = 0u, direct_ibo = 0u;  // tex100: the cached draw's buffers
    vglDirectCache *direct_cache = nullptr;
#if defined(BURNOUT_OWN_GXM)
    StaticGeometry *static_geometry = nullptr;  // gxm74
#endif
#endif
    PERF_ONLY(const double setup_started = g_gl_detail ? host_now_ms() : 0.0; if (g_gl_detail) g_pf_entry_ms += setup_started - started);
    if (mesh != nullptr) gl_phase = 7u;
    if (mesh != nullptr && g_static_vbo && !vbo_failed) {
        // A native mesh: its buffers made at its first draw, then only bound.
        if (mesh->vertex_buffer == 0u) {
            while (glGetError() != GL_NO_ERROR) {}
            glGenBuffers(1, &mesh->vertex_buffer);
            glGenBuffers(1, &mesh->index_buffer);
            glBindBuffer(GL_ARRAY_BUFFER, mesh->vertex_buffer);
            glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(mesh->vertices.size()), mesh->vertices.data(), GL_STATIC_DRAW);
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, mesh->index_buffer);
            glBufferData(GL_ELEMENT_ARRAY_BUFFER, static_cast<GLsizeiptr>(mesh->indices.size() * sizeof(std::uint16_t)), mesh->indices.data(),
                         GL_STATIC_DRAW);
            if (glGetError() != GL_NO_ERROR) {
                vbo_failed = true;
                trace("native mesh: a GPU buffer could not be made, copies from now on");
            }
        }
        if (!vbo_failed) {
            glBindBuffer(GL_ARRAY_BUFFER, mesh->vertex_buffer);
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, mesh->index_buffer);
            cached = true;
#if defined(__vita__)
            direct_vbo = mesh->vertex_buffer;
            direct_ibo = mesh->index_buffer;
            direct_cache = &mesh->direct;
#endif
        }
    } else if (g_static_vbo && !vbo_failed && in_frame == 0u && bytes >= 256u && index_count != 0u) {
        DrawCache *dc = g_draw_cache != nullptr ? &(*g_draw_cache)[a] : nullptr;
        StaticGeometry *found = nullptr;
        bool inserted = false;
        if (dc != nullptr && dc->geometry != nullptr && dc->generation == g_geometry_generation) {
            found = dc->geometry;
        } else {
            const GeometryKey key{reinterpret_cast<std::uintptr_t>(vertices), bytes, index_count,
                                  runs_hash(runs, run_words, explicit_indices)};
            PERF_ONLY(if (g_gl_detail) g_pf_runs_hash_ms += host_now_ms() - setup_started);
            // The whole of the vertices: the game changes a few bytes of some in
            // place (the road's colours in Waterfront's tunnel), which a sparse
            // probe missed.
            PERF_ONLY(const double lookup_started = g_gl_detail ? host_now_ms() : 0.0);
            auto [it, fresh] = g_geometry.try_emplace(key);
            found = &it->second;
            inserted = fresh;
            if (dc != nullptr) *dc = {found, g_geometry_generation};
            PERF_ONLY(if (g_gl_detail) g_pf_lookup_ms += host_now_ms() - lookup_started);
        }
        StaticGeometry &g = *found;
        // (2026-11-11, optimisation: the whole hash every frame cost the
        // Vita's GL thread a large part of its 12-14 ms of "vertex+index
        // upload" in races. With g_probe_every N, a known piece is hashed
        // once in N frames, staggered by its address: a change shows at most
        // N-1 frames late.)
        const auto address = reinterpret_cast<std::uintptr_t>(vertices);
        std::uint64_t ahead = 0u;
        gl_phase = 2u;
        const bool have_ahead = probe_take(vertices, bytes, ahead);  // every static draw (cursor)
        // New or ever changing: hashed here, at the draw (see tex93 above).
        const bool must_fresh = inserted || g.changing || g.changes != 0u ||
                                ((g_probe_every > 1u || have_ahead) && g_geometry_ever_changed.count(address) != 0u);
        const bool use_ahead = have_ahead && !must_fresh;
        const bool every_frame = g_probe_every <= 1u || must_fresh;
        const bool check = use_ahead || every_frame || (g_geometry_frame + (address >> 6u)) % g_probe_every == 0u;
        PERF_ONLY(const double hash_started = g_gl_detail ? host_now_ms() : 0.0);
        std::uint64_t probe = use_ahead ? ahead : check ? fnv(vertices, bytes, 0x9AE16A3B2F90404Full ^ bytes) : g.probe;
        if (use_ahead) ++g_probe_ahead;
        else if (check) ++g_probe_own;
        if (must_fresh) ++g_probe_fresh;
        PERF_ONLY(if (g_gl_detail) { g_pf_hash_ms += host_now_ms() - hash_started; if (check && !use_ahead) g_pf_hash_bytes += bytes; });
        if (use_ahead && !inserted && g.probe != probe) {
            // Changed: seen by the worker, marked so it is hashed here from now on.
            g_geometry_ever_changed.insert(address);
        }
        if (!inserted && g.probe != probe && g_probe_every > 1u && g_geometry_ever_changed.insert(address).second && !every_frame)
            ++g_geometry_late;
        if (!inserted && !g.changing && g.probe != probe && ++g.changes >= 3u) {
            // Rewritten frame after frame (a moving piece of a menu): a new GPU
            // buffer each frame made vitaGL allocate and free one per frame.
            // Copied each frame like other changing geometry instead.
            g.changing = true;
            glDeleteBuffers(1, &g.vertex_buffer);
            glDeleteBuffers(1, &g.index_buffer);
            g.vertex_buffer = g.index_buffer = 0u;
            g_geometry_bytes -= std::min<std::uint64_t>(g_geometry_bytes, g.bytes + g.index_bytes);
            g.bytes = g.index_bytes = 0u;
        }
        if (g.changing) {
            g.used = g_geometry_frame;
        } else if (!inserted && g.probe == probe) {
            ++g_geometry_hits;
        } else {
            if (inserted) {
                glGenBuffers(1, &g.vertex_buffer);
                glGenBuffers(1, &g.index_buffer);
                ++g_geometry_misses;
#if !defined(__vita__)
                // Research (PSPRECOMP_BURNOUT_NEW_TRACE): which pieces get a new GPU buffer.
                static const bool new_trace = std::getenv("PSPRECOMP_BURNOUT_NEW_TRACE") != nullptr;
                if (new_trace && g_memory != nullptr && g_geometry_frame > 1700u) {
                    const std::uint8_t *ram = g_memory->raw_pointer(0x08800000u, 4u);
                    static std::uint64_t shown = 0u;
                    if (++shown <= 3000u)
                        std::fprintf(stderr, "[new] frame %llu guest %08X bytes %u indices %u runs %u native %d\n", (unsigned long long)g_geometry_frame,
                                     ram != nullptr ? static_cast<unsigned>(0x08800000u + (vertices - ram)) : 0u, bytes, index_count, run_words,
                                     g_in_play_native ? 1 : 0);
                }
#endif
                g_geometry_count = static_cast<std::uint32_t>(g_geometry.size());
            } else {
                ++g_geometry_stale;  // new data in the same place (streaming)
#if !defined(__vita__)
                // Research (PSPRECOMP_BURNOUT_STALE_TRACE): which pieces the game rewrites.
                static const bool stale_trace = std::getenv("PSPRECOMP_BURNOUT_STALE_TRACE") != nullptr;
                if (stale_trace && g_memory != nullptr) {
                    const std::uint8_t *ram = g_memory->raw_pointer(0x08800000u, 4u);
                    static std::uint64_t shown = 0u;
                    if (++shown <= 400u)
                        std::fprintf(stderr, "[stale] frame %llu guest %08X bytes %u native %d changes %u\n", (unsigned long long)g_geometry_frame,
                                     ram != nullptr ? static_cast<unsigned>(0x08800000u + (vertices - ram)) : 0u, bytes, g_in_play_native ? 1 : 0, g.changes);
                }
#endif
                g_geometry_bytes -= std::min<std::uint64_t>(g_geometry_bytes, g.bytes + g.index_bytes);
            }
            // The worker hashed these bytes a little earlier: the buffer keeps
            // the hash of what is uploaded now.
            if (use_ahead) probe = fnv(vertices, bytes, 0x9AE16A3B2F90404Full ^ bytes);
            expanded.resize(index_count);
            expand_indices(expanded.data(), runs, run_words, explicit_indices);
            while (glGetError() != GL_NO_ERROR) {}  // earlier errors are not this buffer's
            glBindBuffer(GL_ARRAY_BUFFER, g.vertex_buffer);
            if (source_stride != 0u) {
                pad(vertices);
                glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(padded.size()), padded.data(), GL_STATIC_DRAW);
            } else {
                glBufferData(GL_ARRAY_BUFFER, bytes, vertices, GL_STATIC_DRAW);
            }
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, g.index_buffer);
            glBufferData(GL_ELEMENT_ARRAY_BUFFER, index_count * sizeof(std::uint16_t), expanded.data(), GL_STATIC_DRAW);
            if (glGetError() != GL_NO_ERROR) {
                vbo_failed = true;
                trace("static geometry: a GPU buffer could not be made, copies from now on");
            } else {
                g.probe = probe;
                g.bytes = bytes;
                g.index_bytes = index_count * 2u;
                g_geometry_bytes += g.bytes + g.index_bytes;
            }
        }
        if (g.changing) {
        } else if (vbo_failed) {
            evict_geometry(true);
            glBindBuffer(GL_ARRAY_BUFFER, 0);
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
        } else {
            PERF_ONLY(const double bind_started = g_gl_detail ? host_now_ms() : 0.0);
            g.used = g_geometry_frame;
            glBindBuffer(GL_ARRAY_BUFFER, g.vertex_buffer);
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, g.index_buffer);
            cached = true;
#if defined(__vita__)
            direct_vbo = g.vertex_buffer;
            direct_ibo = g.index_buffer;
            direct_cache = &g.direct;
#endif
#if defined(BURNOUT_OWN_GXM)
            static_geometry = &g;
#endif
            PERF_ONLY(if (g_gl_detail) g_pf_bind_ms += host_now_ms() - bind_started);
            gl_phase = 3u;
        }
    }
    // Other draws (2D, present, filters) give client pointers: no buffer
    // left bound after this one.
    struct Unbind {
        bool on;
        ~Unbind() {
            if (!on) return;
            glBindBuffer(GL_ARRAY_BUFFER, 0);
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
        }
    } unbind{cached};
    if (!cached) {
        PERF_ONLY(const double expand_started = g_gl_detail ? host_now_ms() : 0.0; ++g_pf_dynamic_draws);
        if (mesh != nullptr) {
            indices = mesh->indices.data();
        } else {
            expanded.resize(index_count);
            expand_indices(expanded.data(), runs, run_words, explicit_indices);
            indices = expanded.data();
        }
        if (source_stride != 0u && mesh == nullptr) {
            pad(vertices);
            vertices = padded.data();
            upload_bytes = static_cast<std::uint32_t>(padded.size());
        }
        base = reinterpret_cast<std::uintptr_t>(vertices);
        PERF_ONLY(if (g_gl_detail) g_pf_expand_ms += host_now_ms() - expand_started);
    }
#if defined(__vita__)
    PERF_ONLY(const double scratch_started = g_gl_detail ? host_now_ms() : 0.0);
    if (!cached) gl_phase = 9u;
    PERF_ONLY(if (!cached) g_pf_scratch_bytes += upload_bytes + index_count * sizeof(std::uint16_t));
    if (!cached) {
        // One copy into GPU-visible scratch memory, wrapped as a vertex buffer:
        // vitaGL then draws from it instead of copying every attribute stream.
        if (void *gpu = vglAllocFromScratch(upload_bytes)) {
            sceClibMemcpy(gpu, vertices, upload_bytes);  // the system NEON copy (newlib's: ~110 MB/s here)
            glBindBuffer(GL_ARRAY_BUFFER, g_vertex_buffer);
            vglBufferData(GL_ARRAY_BUFFER, gpu);
            base = 0u;
        } else {
            glBindBuffer(GL_ARRAY_BUFFER, 0);
        }
        const std::size_t index_bytes = index_count * sizeof(std::uint16_t);
        if (void *gpu = vglAllocFromScratch(index_bytes)) {
            sceClibMemcpy(gpu, indices, index_bytes);
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, g_index_buffer);
            vglBufferData(GL_ELEMENT_ARRAY_BUFFER, gpu);
            indices = nullptr;
        } else {
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
        }
    }
#else
    if (!cached) {
        glBindBuffer(GL_ARRAY_BUFFER, 0);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
    }
#endif
#if defined(__vita__)
    PERF_ONLY(if (g_gl_detail) g_pf_scratch_ms += host_now_ms() - scratch_started);
#endif
    if (started != 0.0) {
        const double up = (host_now_ms() - started) * (g_gl_time_every_draw ? 1.0 : 16.0);
        g_gl_upload_ms.store(g_gl_upload_ms.load() + up);
        g_gl_kind_upload_ms[in_frame == 4u ? 1u : in_frame & 3u].store(g_gl_kind_upload_ms[in_frame == 4u ? 1u : in_frame & 3u].load() + up);
    }
#if defined(__vita__)
    // tex100 (own GXM path, first brick): a draw from GPU buffers goes to
    // vglDrawDirect (vertex program patched once per layout, then only the
    // stream and the draw), without the GL vertex arrays.
    if (direct_cache != nullptr && attrib_count == 4u && gxm_direct_now() && !g_prepass_next && !g_gpu_probe) {
        SceGxmVertexAttribute gxm[4]{};
        std::uint32_t layout = stride * 0x9E3779B1u;
        bool known = true;
        for (int i = 0; i < 4; ++i) {
            const AttribSetup &setup = attribs[i];
            std::uint32_t format = 0u;
            if (setup.size != 0) {
                const bool n = setup.normalized != 0u;
                switch (setup.type) {
                case GL_FLOAT: format = SCE_GXM_ATTRIBUTE_FORMAT_F32; break;
                case GL_SHORT: format = n ? SCE_GXM_ATTRIBUTE_FORMAT_S16N : SCE_GXM_ATTRIBUTE_FORMAT_S16; break;
                case GL_UNSIGNED_SHORT: format = n ? SCE_GXM_ATTRIBUTE_FORMAT_U16N : SCE_GXM_ATTRIBUTE_FORMAT_U16; break;
                case GL_BYTE: format = n ? SCE_GXM_ATTRIBUTE_FORMAT_S8N : SCE_GXM_ATTRIBUTE_FORMAT_S8; break;
                case GL_UNSIGNED_BYTE: format = n ? SCE_GXM_ATTRIBUTE_FORMAT_U8N : SCE_GXM_ATTRIBUTE_FORMAT_U8; break;
                default: known = false; break;
                }
                gxm[i].offset = static_cast<std::uint16_t>(setup.offset);
                gxm[i].format = static_cast<SceGxmAttributeFormat>(format);
                gxm[i].componentCount = static_cast<std::uint8_t>(setup.size);
            }
            layout = (layout ^ (setup.offset | static_cast<std::uint32_t>(setup.size) << 12u | format << 16u)) * 0x01000193u;
        }
        gl_phase = 4u;
        if (g_bound == nullptr) use_program(0u);
        const void *vertex_uniforms = nullptr, *fragment_uniforms = nullptr;
        const bool own = (g_direct_uniforms_setting == 1 ||
                          (g_direct_uniforms_setting == 2 && ((g_geometry_frame / 300u) & 1u) != 0u)) &&
                         direct_uniforms(*g_bound, vertex_uniforms, fragment_uniforms);
        if (!own) sync_uniforms();
        gl_phase = 5u;
        if (known && vglDrawDirect(direct_cache, layout, direct_vbo, direct_ibo, gxm, static_cast<std::uint16_t>(stride),
                                   static_cast<GLsizei>(index_count), own ? vertex_uniforms : nullptr, own ? fragment_uniforms : nullptr)) {
            ++g_direct_draws;
            if (own) ++g_direct_own_uniforms;
            return;
        }
        ++g_direct_fallbacks;
        if (own) sync_uniforms();  // not drawn: the GL path needs vitaGL's
    }
#endif
#if defined(BURNOUT_OWN_GXM)
    // gxm52: a native mesh (cars) straight to the own GXM renderer: no GL
    // vertex arrays, its patched vertex program kept by the mesh.
    if (mesh != nullptr && cached && mesh_direct_now() && !g_prepass_next && !g_gpu_probe && !g_all_probe) {
        if (g_bound == nullptr) use_program(0u);
        sync_uniforms();
        if (burnout::gxm::draw_mesh(mesh->gxm_draw, mesh->vertex_buffer, mesh->index_buffer, attribs.data(), attrib_count, stride, index_count)) {
            if (g_gl_mesh_timed) g_gl_mesh_parts[7] += static_cast<std::uint64_t>((host_now_ms() - g_gl_mesh_started) * 1000.0);
            return;
        }
    }
    if (static_geometry != nullptr && mesh == nullptr && cached && attrib_count == 4u && static_direct_now() && !g_prepass_next &&
        !g_gpu_probe && !g_all_probe) {
        gl_phase = 4u;
        if (g_bound == nullptr) use_program(0u);
        sync_uniforms();
        gl_phase = 5u;
        if (burnout::gxm::draw_mesh(static_geometry->gxm_draw, static_geometry->vertex_buffer, static_geometry->index_buffer,
                                    attribs.data(), attrib_count, stride, index_count)) {
            ++g_static_direct_draws;
            return;
        }
    }
#endif
    gl_phase = 8u;
    const double attribs_started = g_gl_mesh_timed ? host_now_ms() : 0.0;
    if (g_gl_mesh_timed) g_gl_mesh_parts[5] += static_cast<std::uint64_t>((attribs_started - g_gl_mesh_started) * 1000.0);
    // Weights: arrays 4 and 5 only while a skinned mesh draws.
    static bool weights_enabled = false;
    if (weights_enabled && attrib_count == 4u) {
        glDisableVertexAttribArray(4u);
        glDisableVertexAttribArray(5u);
        weights_enabled = false;
    }
    weights_enabled = attrib_count == 6u;
    for (GLuint i = 0; i < attrib_count; ++i) {
        const AttribSetup &setup = attribs[i];
        if (setup.size == 0) {
            glDisableVertexAttribArray(i);
            glVertexAttrib4f(i, setup.constant[0], setup.constant[1], setup.constant[2], setup.constant[3]);
        } else {
            glEnableVertexAttribArray(i);
            glVertexAttribPointer(i, setup.size, setup.type, setup.normalized != 0u ? GL_TRUE : GL_FALSE,
                                  static_cast<GLsizei>(stride), reinterpret_cast<const void *>(base + setup.offset));
        }
    }
    PERF_ONLY(const double uniform_started = g_gl_detail ? host_now_ms() : 0.0);
    const double sync_started = g_gl_mesh_timed ? host_now_ms() : 0.0;
    if (g_gl_mesh_timed) g_gl_mesh_parts[6] += static_cast<std::uint64_t>((sync_started - attribs_started) * 1000.0);
    sync_uniforms();
    if (g_gl_mesh_timed) g_gl_mesh_parts[7] += static_cast<std::uint64_t>((host_now_ms() - sync_started) * 1000.0);
    PERF_ONLY(if (g_gl_detail) g_pf_uniform_ms += host_now_ms() - uniform_started);
    if (g_prepass_next) {
        g_prepass_next = false;
        // Depth only, with the alpha test's discard...
        const std::uint32_t key = g_current_key;
        glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
        glDrawElements(GL_TRIANGLES, static_cast<GLsizei>(index_count), GL_UNSIGNED_SHORT, indices);
        glColorMask(g_gl_color_rgb, g_gl_color_rgb, g_gl_color_rgb, g_gl_color_alpha);
        // ...then the colour where that depth is (same vertex shader: the
        // same depths), by the variant without the alpha test.
        glDepthFunc(GL_EQUAL);
        glDepthMask(GL_FALSE);
        use_program(key & ~(1u << 17u | 7u << 18u | 1u << 27u));
        sync_uniforms();
        glDrawElements(GL_TRIANGLES, static_cast<GLsizei>(index_count), GL_UNSIGNED_SHORT, indices);
        glDepthFunc(g_gl_depth_func);
        glDepthMask(g_gl_depth_mask ? GL_TRUE : GL_FALSE);
        use_program(key);
        return;
    }
    if (g_gpu_probe && (g_current_key >> 17u & 1u) != 0u && (g_current_key >> 10u & 1u) != 0u) {
        // Alpha-tested textured draws: 2 nearest filtering, 3 drawn as two
        // halves (twice the draws, same pixels), 4 no depth writes.
        const std::uint32_t mode = g_probe_mode.load(std::memory_order_relaxed);
        if (mode == 2u) {
            const auto it = g_gl_filters.find(g_gl_bound_texture);
            const std::array<GLint, 2> filters =
                it != g_gl_filters.end() ? it->second : std::array<GLint, 2>{GL_NEAREST_MIPMAP_LINEAR, GL_LINEAR};
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glDrawElements(GL_TRIANGLES, static_cast<GLsizei>(index_count), GL_UNSIGNED_SHORT, indices);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filters[0]);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filters[1]);
            return;
        }
        if (mode == 3u && index_count >= 6u) {
            const std::uint32_t first = index_count / 6u * 3u;
            glDrawElements(GL_TRIANGLES, static_cast<GLsizei>(first), GL_UNSIGNED_SHORT, indices);
            glDrawElements(GL_TRIANGLES, static_cast<GLsizei>(index_count - first), GL_UNSIGNED_SHORT,
                           reinterpret_cast<const void *>(reinterpret_cast<std::uintptr_t>(indices) + first * 2u));
            return;
        }
        if (mode == 4u && g_gl_depth_mask) {
            glDepthMask(GL_FALSE);
            glDrawElements(GL_TRIANGLES, static_cast<GLsizei>(index_count), GL_UNSIGNED_SHORT, indices);
            glDepthMask(GL_TRUE);
            return;
        }
    }
#if !defined(__vita__)
    // Diagnostic (PC): fragment shader invocations per kind of draw, i.e. the
    // fragment work a tile GPU without early rejection would do.
    static const bool fragment_stats = std::getenv("PSPRECOMP_BURNOUT_FRAG_STATS") != nullptr;
    if (fragment_stats) {
        static std::vector<GLuint> pool;
        static std::vector<std::uint32_t> kinds;
        static std::size_t used = 0;
        static double totals[4]{}, draws[4]{};
        static std::uint32_t frames = 0;
        if (used == pool.size()) {
            pool.resize(pool.size() + 64u);
            glGenQueries(64, pool.data() + used);
            kinds.resize(pool.size());
        }
        const bool atest = (g_current_key >> 17u & 1u) != 0u;
        const bool textured = (g_current_key >> 10u & 1u) != 0u;
        kinds[used] = atest ? (textured ? 0u : 1u) : (textured ? 2u : 3u);
        glBeginQuery(0x82F4 /* GL_FRAGMENT_SHADER_INVOCATIONS_ARB */, pool[used]);
        glDrawElements(GL_TRIANGLES, static_cast<GLsizei>(index_count), GL_UNSIGNED_SHORT, indices);
        glEndQuery(0x82F4);
        ++used;
        if (used >= 4096u || g_fragment_stats_flush) {
            for (std::size_t i = 0; i < used; ++i) {
                unsigned long long value = 0;
                glGetQueryObjectui64v(pool[i], 0x8866 /* GL_QUERY_RESULT */, &value);
                totals[kinds[i]] += static_cast<double>(value);
                draws[kinds[i]] += 1.0;
            }
            used = 0;
        }
        if (g_fragment_stats_flush) {
            g_fragment_stats_flush = false;
            if (++frames % 300u == 0u) {
                const double px = 1024.0 * 544.0 * 300.0;
                std::fprintf(stderr,
                             "[frag] per frame, in screens of 1024x544: alpha-tested textured %.2f (%.0f draws), alpha-tested "
                             "untextured %.2f (%.0f), textured %.2f (%.0f), untextured %.2f (%.0f)\n",
                             totals[0] / px, draws[0] / 300.0, totals[1] / px, draws[1] / 300.0, totals[2] / px,
                             draws[2] / 300.0, totals[3] / px, draws[3] / 300.0);
                for (int i = 0; i < 4; ++i) totals[i] = draws[i] = 0.0;
            }
        }
        return;
    }
#endif
    if (g_all_probe && g_probe_set == 3) {
        const std::uint32_t mode = g_all_probe_mode.load(std::memory_order_relaxed);
        if (mode == 1u) {
            glDrawElements(GL_TRIANGLES, static_cast<GLsizei>(std::min<std::size_t>(index_count, 3u)), GL_UNSIGNED_SHORT, indices);
            return;
        }
        if (mode == 2u) {
            glViewport(0, 0, 1, 1);
            glDrawElements(GL_TRIANGLES, static_cast<GLsizei>(index_count), GL_UNSIGNED_SHORT, indices);
            glViewport(0, 0, g_probe_viewport[0], g_probe_viewport[1]);
            return;
        }
    } else if (g_all_probe && g_probe_set == 2) {
        const std::uint32_t mode = g_all_probe_mode.load(std::memory_order_relaxed);
        if (mode == 1u) return;
        if (mode == 2u && g_probe_fb < g_probe_effect.size() && g_probe_effect[g_probe_fb] != 0u) return;
    } else if (g_all_probe) {
        const std::uint32_t mode = g_all_probe_mode.load(std::memory_order_relaxed);
        if (mode == 1u) {
            const GLboolean on = glIsEnabled(GL_SCISSOR_TEST);
            glEnable(GL_SCISSOR_TEST);
            glScissor(0, 0, 32, 32);
            glDrawElements(GL_TRIANGLES, static_cast<GLsizei>(index_count), GL_UNSIGNED_SHORT, indices);
            glScissor(g_probe_scissor[0], g_probe_scissor[1], g_probe_scissor[2], g_probe_scissor[3]);
            if (!on) glDisable(GL_SCISSOR_TEST);
            return;
        }
        if (mode == 2u) {
            if (g_probe_white == 0u) {
                const std::uint32_t white = 0xFFFFFFFFu;
                glGenTextures(1, &g_probe_white);
                glBindTexture(GL_TEXTURE_2D, g_probe_white);
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, &white);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            }
            glBindTexture(GL_TEXTURE_2D, g_probe_white);
            glDrawElements(GL_TRIANGLES, static_cast<GLsizei>(index_count), GL_UNSIGNED_SHORT, indices);
            glBindTexture(GL_TEXTURE_2D, g_gl_bound_texture);
            return;
        }
        if (mode == 3u) {
            const GLboolean on = glIsEnabled(GL_BLEND);
            if (on) glDisable(GL_BLEND);
            glDrawElements(GL_TRIANGLES, static_cast<GLsizei>(index_count), GL_UNSIGNED_SHORT, indices);
            if (on) glEnable(GL_BLEND);
            return;
        }
    }
    glDrawElements(GL_TRIANGLES, static_cast<GLsizei>(index_count), GL_UNSIGNED_SHORT, indices);
}

// GL thread: (re)builds the filter program when the request changed.
// The last filter programs built, by fragment source (most recent first): the
// Bonus menu's preview goes back and forth between a few combinations, and
// building one costs the Vita 0.5-1.2 s.
struct CachedFilter {
    std::string fragment;
    Program program;
};
std::vector<CachedFilter> g_filter_cache;
constexpr std::size_t kFilterCacheSize = 8u;

void build_filter(FilterProgram &out, const std::vector<int> &active, const char *what) {
    out = FilterProgram{};
    const std::string fragment = filters::fragment_shader(active);
    if (fragment.empty()) {
        trace((std::string(what) + ": none").c_str());
        return;
    }
    const double started = host_now_ms();
    const auto cached = std::find_if(g_filter_cache.begin(), g_filter_cache.end(), [&](const CachedFilter &c) { return c.fragment == fragment; });
    if (cached != g_filter_cache.end()) {
        std::rotate(g_filter_cache.begin(), cached, cached + 1);
        out.program = g_filter_cache.front().program;
    } else {
        std::string error;
        if (!link(out.program, kPresentVertexShader, fragment.c_str(), true, error, {}, true)) {
            out = FilterProgram{};
            trace((std::string(what) + ": " + filters::describe(active) + " FAILED: " + error).c_str());
            return;
        }
        g_filter_cache.insert(g_filter_cache.begin(), CachedFilter{fragment, out.program});
        if (g_filter_cache.size() > kFilterCacheSize) {
            // Not one of the two in use.
            for (auto it = g_filter_cache.end(); it != g_filter_cache.begin();) {
                --it;
                if (it->program.id != g_filter.program.id && it->program.id != g_card.program.id && it->program.id != out.program.id) {
                    glDeleteProgram(it->program.id);
                    g_filter_cache.erase(it);
                    break;
                }
            }
        }
    }
    out.extent = glGetUniformLocation(out.program.id, "u_extent");
    out.pixels = glGetUniformLocation(out.program.id, "u_pixels");
    out.time = glGetUniformLocation(out.program.id, "u_time");
    out.speed = glGetUniformLocation(out.program.id, "u_speed");
    char line[256];
    std::snprintf(line, sizeof(line), "%s: %s (built in %.0f ms)", what, filters::describe(active).c_str(), host_now_ms() - started);
    trace(line);
}

// A ready-made postcard's texture (loaded once, a few kept), 0: none.
GLuint postcard_image(int filter) {
    if (g_postcard_dir.empty() || filter < 0 || filter >= static_cast<int>(filters::all().size())) return 0u;
    const std::string id = filters::all()[static_cast<std::size_t>(filter)].id;
    for (auto it = g_card_images.begin(); it != g_card_images.end(); ++it)
        if (it->first == id) {
            std::rotate(g_card_images.begin(), it, it + 1);
            return g_card_images.front().second;
        }
    std::FILE *file = std::fopen((g_postcard_dir + "/" + id + ".jpg").c_str(), "rb");
    if (file == nullptr) return 0u;
    std::vector<std::uint8_t> bytes;
    std::uint8_t chunk[16384];
    for (std::size_t n; (n = std::fread(chunk, 1, sizeof(chunk), file)) > 0u;) bytes.insert(bytes.end(), chunk, chunk + n);
    std::fclose(file);
    int w = 0, h = 0, channels = 0;
    stbi_uc *pixels = stbi_load_from_memory(bytes.data(), static_cast<int>(bytes.size()), &w, &h, &channels, 4);
    if (pixels == nullptr) return 0u;
    // Bottom row first (texture coordinates start at the bottom).
    std::vector<std::uint8_t> rows(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4u);
    for (int y = 0; y < h; ++y)
        std::memcpy(rows.data() + static_cast<std::size_t>(h - 1 - y) * static_cast<std::size_t>(w) * 4u,
                    pixels + static_cast<std::size_t>(y) * static_cast<std::size_t>(w) * 4u, static_cast<std::size_t>(w) * 4u);
    stbi_image_free(pixels);
    GLuint texture = 0u;
    glGenTextures(1, &texture);
    glBindTexture(GL_TEXTURE_2D, texture);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, rows.data());
    g_gl_bound_texture = 0u;
    g_card_images.insert(g_card_images.begin(), {id, texture});
    if (g_card_images.size() > 6u) {
        glDeleteTextures(1, &g_card_images.back().second);
        g_card_images.pop_back();
    }
    trace(("postcard picture " + id).c_str());
    return texture;
}

void update_filter_program() {
    const std::uint32_t version = g_filter_version.load(std::memory_order_acquire);
    if (version == g_filter_built) return;
    g_filter_built = version;
    std::vector<int> active, card;
    {
        std::lock_guard lock(g_filter_mutex);
        active = g_filter_request;
        card = g_card_request;
    }
    static std::vector<int> built_active{-1}, built_card{-1};
    if (active != built_active) {
        built_active = active;
        build_filter(g_filter, active, "filters");
    }
    if (card != built_card) {
        built_card = card;
        g_card_image = card.size() == 1u ? postcard_image(card[0]) : 0u;
        if (g_card_image != 0u) g_card = FilterProgram{};
        else build_filter(g_card, card, "postcard");
    }
}

// The picture (u, v = texture coordinates of its far corner; pixels = its
// size in its own pixels) drawn over the bound framebuffer, through the
// filter program when there is one.
// crop: the part of the picture drawn (x0, y0, x1, y1 as fractions, y from
// the top), all of it when null.
// corners: where the picture goes (clip space: top-left, top-right,
// bottom-left, bottom-right), the whole viewport when null.
void draw_picture(const Program &plain, GLuint texture, float u, float v, float pixels_x, float pixels_y, const FilterProgram *filter = &g_filter,
                  const float *crop = nullptr, const float *corners = nullptr) {
    const float x0 = crop != nullptr ? u * crop[0] : 0.0f, x1 = crop != nullptr ? u * crop[2] : u;
    const float top = crop != nullptr ? v * (1.0f - crop[1]) : v, bottom = crop != nullptr ? v * (1.0f - crop[3]) : 0.0f;
    static const float kWhole[8]{-1.0f, 1.0f, 1.0f, 1.0f, -1.0f, -1.0f, 1.0f, -1.0f};
    const float *c = corners != nullptr ? corners : kWhole;
    const float quad[16]{c[0], c[1], x0, top, c[2], c[3], x1, top, c[4], c[5], x0, bottom, c[6], c[7], x1, bottom};
    const bool filtered = filter != nullptr && filter->program.id != 0u;
    const Program &program = filtered ? filter->program : plain;
    glUseProgram(program.id);
    g_bound = nullptr;
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, texture);
    glUniform1i(program.texture, 0);
    if (filtered) {
        static const double start = host_now_ms();
        if (filter->extent >= 0) glUniform2f(filter->extent, u, v);
        if (filter->pixels >= 0) glUniform2f(filter->pixels, pixels_x, pixels_y);
        if (filter->time >= 0) glUniform1f(filter->time, static_cast<float>((host_now_ms() - start) / 1000.0));
        if (filter->speed >= 0) glUniform1f(filter->speed, g_car_speed.load(std::memory_order_relaxed));
    }
    glDisableVertexAttribArray(2);
    glDisableVertexAttribArray(3);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 16, quad);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 16, quad + 2);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

// The postcard: the picture through the postcard's filters in its box of the
// 960x544 target bound (its frame and caption are overlay).
bool card_shown() {
    if (g_card.program.id == 0u && g_card_image == 0u) return false;
    std::lock_guard lock(g_filter_mutex);
    return !g_card_request.empty();
}
// The race beside the menu (not the menu, nor the banners).
const float kCardCrop[4]{0.36f, 0.17f, 1.0f, 0.83f};

// The photo taken from this picture, when asked (before the screen is bound).
void take_snapshot(GLuint texture, float u, float v, float pixels_x, float pixels_y) {
    gl_state_forget();  // sets GL state itself (tex103)
    if (!g_snapshot_request.exchange(false)) return;
    if (g_snapshot_fbo == 0u) {
        glGenTextures(1, &g_snapshot_texture);
        glBindTexture(GL_TEXTURE_2D, g_snapshot_texture);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, kSnapshotW, kSnapshotH, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glGenFramebuffers(1, &g_snapshot_fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, g_snapshot_fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_snapshot_texture, 0);
        g_gl_bound_texture = 0u;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, g_snapshot_fbo);
    glViewport(0, 0, kSnapshotW, kSnapshotH);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_STENCIL_TEST);
    glDisable(GL_BLEND);
    glDisable(GL_CULL_FACE);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    draw_picture(g_present, texture, u, v, pixels_x, pixels_y, nullptr, kCardCrop);
    trace("postcard photo taken");
}

void draw_card(GLuint texture, float u, float v, float pixels_x, float pixels_y) {
    if (!card_shown()) return;
    float box[5];
    {
        std::lock_guard lock(g_filter_mutex);
        std::copy(g_card_box, g_card_box + 5, box);
    }
    // The card's corners turned around its centre, in clip space.
    const float c = std::cos(box[4]), s = std::sin(box[4]);
    float corners[8];
    const float dx[4]{-0.5f, 0.5f, -0.5f, 0.5f}, dy[4]{-0.5f, -0.5f, 0.5f, 0.5f};
    for (int i = 0; i < 4; ++i) {
        const float x = dx[i] * box[2], y = dy[i] * box[3];
        corners[i * 2] = (box[0] + x * c - y * s) / 480.0f - 1.0f;
        corners[i * 2 + 1] = 1.0f - (box[1] + x * s + y * c) / 272.0f;
    }
    glViewport(0, 0, g_screen_w, g_screen_h);
    if (g_card_image != 0u)
        draw_picture(g_present, g_card_image, 1.0f, 1.0f, 352.0f, 176.0f, nullptr, nullptr, corners);
    else if (g_snapshot_fbo != 0u)
        draw_picture(g_present, g_snapshot_texture, 1.0f, 1.0f, static_cast<float>(kSnapshotW), static_cast<float>(kSnapshotH), &g_card, nullptr, corners);
    else
        draw_picture(g_present, texture, u, v, pixels_x, pixels_y, &g_card, kCardCrop, corners);
}

bool photo_shown() {
    std::lock_guard lock(g_filter_mutex);
    return !g_photo_path.empty();
}

// A PNG with its transparency as a texture (rows bottom-up); 0 if unreadable.
// Mipmapped when asked: a large picture drawn small (the title logo).
GLuint load_png_texture(const std::string &path, bool mipmaps, float *aspect = nullptr) {
    std::vector<std::uint8_t> bytes;
    if (std::FILE *file = std::fopen(path.c_str(), "rb")) {
        std::uint8_t chunk[16384];
        for (std::size_t n; (n = std::fread(chunk, 1, sizeof(chunk), file)) > 0u;) bytes.insert(bytes.end(), chunk, chunk + n);
        std::fclose(file);
    }
    int w = 0, h = 0, channels = 0;
    stbi_uc *pixels = bytes.empty() ? nullptr : stbi_load_from_memory(bytes.data(), static_cast<int>(bytes.size()), &w, &h, &channels, 4);
    if (pixels == nullptr) {
        trace(("picture missing: " + path).c_str());
        return 0u;
    }
    std::vector<std::uint8_t> rows(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4u);
    for (int y = 0; y < h; ++y)
        std::memcpy(rows.data() + static_cast<std::size_t>(h - 1 - y) * static_cast<std::size_t>(w) * 4u,
                    pixels + static_cast<std::size_t>(y) * static_cast<std::size_t>(w) * 4u, static_cast<std::size_t>(w) * 4u);
    stbi_image_free(pixels);
    if (aspect != nullptr) *aspect = static_cast<float>(h) / static_cast<float>(w);
    GLuint texture = 0u;
    glGenTextures(1, &texture);
    glBindTexture(GL_TEXTURE_2D, texture);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, mipmaps ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, rows.data());
    if (mipmaps) glGenerateMipmap(GL_TEXTURE_2D);
    g_gl_bound_texture = 0u;
    trace(("picture " + path).c_str());
    return texture;
}

// A transparent picture in a box (centre x, y in PSP pixels, size, angle).
void draw_png(GLuint texture, const float box[5]) {
    gl_state_forget();  // sets GL state itself (tex103)
    if (texture == 0u) return;
    if (g_photo_program.id == 0u) {
        static bool tried = false;
        if (tried) return;
        tried = true;
        std::string error;
        if (!link(g_photo_program, kPresentVertexShader, kPhotoFragmentShader, true, error)) {
            trace(("photo program: " + error).c_str());
            return;
        }
    }
    const float c = std::cos(box[4]), s = std::sin(box[4]);
    float corners[8];
    const float dx[4]{-0.5f, 0.5f, -0.5f, 0.5f}, dy[4]{-0.5f, -0.5f, 0.5f, 0.5f};
    for (int i = 0; i < 4; ++i) {
        const float x = dx[i] * box[2], y = dy[i] * box[3];
        corners[i * 2] = (box[0] + x * c - y * s) / 240.0f - 1.0f;
        corners[i * 2 + 1] = 1.0f - (box[1] + x * s + y * c) / 136.0f;
    }
    // (Into the viewport set by the caller: the screen, or a 960x544 capture.)
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    draw_picture(g_photo_program, texture, 1.0f, 1.0f, 256.0f, 256.0f, nullptr, nullptr, corners);
    glDisable(GL_BLEND);
}

// The photo over the screen (set_photo): a PNG with its transparency, turned
// around its centre, loaded when its path changes.
void draw_photo() {
    std::string path;
    float box[5];
    {
        std::lock_guard lock(g_filter_mutex);
        path = g_photo_path;
        std::copy(g_photo_box, g_photo_box + 5, box);
    }
    if (path.empty()) return;
    if (path != g_photo_loaded_path) {
        g_photo_loaded_path = path;
        if (g_photo_texture != 0u) glDeleteTextures(1, &g_photo_texture);
        g_photo_texture = load_png_texture(path, false);
    }
    draw_png(g_photo_texture, box);
}

bool title_logo_shown() {
    std::lock_guard lock(g_filter_mutex);
    return !g_logo_path.empty();
}

// The title logo (set_title_logo): drawn at the window's resolution over the
// title movie, which then carries none itself (PC).
void draw_title_logo() {
    std::string path;
    float box[5];
    {
        std::lock_guard lock(g_filter_mutex);
        path = g_logo_path;
        std::copy(g_logo_box, g_logo_box + 5, box);
    }
    if (path.empty()) return;
    if (path != g_logo_loaded_path) {
        g_logo_loaded_path = path;
        if (g_logo_texture != 0u) glDeleteTextures(1, &g_logo_texture);
        g_logo_texture = load_png_texture(path, true, &g_logo_aspect);
    }
    // Box: top-centre and width given (y = its top), height from the picture.
    box[3] = box[2] * g_logo_aspect;
    box[1] += box[3] / 2.0f;
    draw_png(g_logo_texture, box);
}

bool pictures_shown() {
    std::lock_guard lock(g_filter_mutex);
    for (const Picture &p : g_pictures)
        if (!p.path.empty()) return true;
    return false;
}

// The pictures' files decoded on a thread of their own (2026-11-11: decoded
// on the GL thread as they came, 540x460 PNGs held the Vita's award screens
// for tens of milliseconds each); the GL thread only uploads them, and keeps
// the last few textures for when they come back.
struct DecodedPicture {
    int w{}, h{};
    std::vector<std::uint8_t> rows;  // RGBA, bottom-up; empty: unreadable
};
std::mutex g_decode_mutex;
std::deque<std::string> g_decode_queue;
std::unordered_map<std::string, std::shared_ptr<DecodedPicture>> g_decoded;  // done, not yet uploaded
std::unordered_set<std::string> g_decoding;                                   // asked for
bool g_decoder_started{};

void picture_decoder() {
    for (;;) {
        std::string path;
        {
            std::lock_guard lock(g_decode_mutex);
            if (!g_decode_queue.empty()) {
                path = std::move(g_decode_queue.front());
                g_decode_queue.pop_front();
            }
        }
        // (Polled, as texture_pack.cpp's decoder: no condition variable.)
        if (path.empty()) {
            host_sleep_ms(5.0);
            continue;
        }
        auto picture = std::make_shared<DecodedPicture>();
        std::vector<std::uint8_t> bytes;
        if (std::FILE *file = std::fopen(path.c_str(), "rb")) {
            std::fseek(file, 0, SEEK_END);
            const long size = std::ftell(file);
            std::fseek(file, 0, SEEK_SET);
            if (size > 0) {
                bytes.resize(static_cast<std::size_t>(size));
                bytes.resize(std::fread(bytes.data(), 1, bytes.size(), file));
            }
            std::fclose(file);
        }
        int w = 0, h = 0, channels = 0;
        if (stbi_uc *pixels = bytes.empty() ? nullptr : stbi_load_from_memory(bytes.data(), static_cast<int>(bytes.size()), &w, &h, &channels, 4)) {
            picture->w = w, picture->h = h;
            picture->rows.resize(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4u);
            for (int y = 0; y < h; ++y)
                std::memcpy(picture->rows.data() + static_cast<std::size_t>(h - 1 - y) * static_cast<std::size_t>(w) * 4u,
                            pixels + static_cast<std::size_t>(y) * static_cast<std::size_t>(w) * 4u, static_cast<std::size_t>(w) * 4u);
            stbi_image_free(pixels);
        } else {
            trace(("picture missing: " + path).c_str());
        }
        std::lock_guard lock(g_decode_mutex);
        g_decoded[path] = std::move(picture);
    }
}

void request_picture(const std::string &path) {
    std::lock_guard lock(g_decode_mutex);
    if (!g_decoder_started) {
        g_decoder_started = true;
        // (start_detached: on the Vita std::thread throws "Enable
        // multithreading", 0.0.77 died opening BONUS 2.0 on it.)
        start_detached(picture_decoder, 512u * 1024u);
    }
    if (g_decoding.insert(path).second) {
        g_decode_queue.push_back(path);
    }
}

// GL thread: the textures made, most recent first.
std::deque<std::pair<std::string, GLuint>> g_picture_textures;
constexpr std::size_t kPictureTextures = 10;

GLuint picture_texture(const std::string &path, bool wait) {
    for (std::size_t i = 0; i < g_picture_textures.size(); ++i)
        if (g_picture_textures[i].first == path) {
            const auto found = g_picture_textures[i];
            g_picture_textures.erase(g_picture_textures.begin() + static_cast<std::ptrdiff_t>(i));
            g_picture_textures.push_front(found);
            return found.second;
        }
    std::shared_ptr<DecodedPicture> decoded;
    {
        std::lock_guard lock(g_decode_mutex);
        const auto it = g_decoded.find(path);
        if (it != g_decoded.end()) {
            decoded = it->second;
            g_decoded.erase(it);
            g_decoding.erase(path);
        }
    }
    if (!decoded) {
        request_picture(path);
        if (!wait) return 0u;  // not yet: nothing drawn meanwhile
        // (Captures, PC tests: drawn only then, so waited for, 3 s at most.)
        for (int i = 0; i < 300 && !decoded; ++i) {
            host_sleep_ms(10.0);
            std::lock_guard lock(g_decode_mutex);
            const auto it = g_decoded.find(path);
            if (it != g_decoded.end()) {
                decoded = it->second;
                g_decoded.erase(it);
                g_decoding.erase(path);
            }
        }
        if (!decoded) return 0u;
    }
    GLuint texture = 0u;
    if (!decoded->rows.empty()) {
        glGenTextures(1, &texture);
        glBindTexture(GL_TEXTURE_2D, texture);
        // (No mip levels: vitaGL's glGenerateMipmap spoils textures whose
        // sizes are not powers of two, 0.0.66.)
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, decoded->w, decoded->h, 0, GL_RGBA, GL_UNSIGNED_BYTE, decoded->rows.data());
        g_gl_bound_texture = 0u;
    }
    g_picture_textures.push_front({path, texture});
    while (g_picture_textures.size() > kPictureTextures) {
        const auto old = g_picture_textures.back();
        g_picture_textures.pop_back();
        bool shown = false;
        for (const Picture &p : g_pictures) shown = shown || p.loaded == old.first;
        if (shown) {
            g_picture_textures.push_front(old);  // (kept: still on screen)
            break;
        }
        if (old.second != 0u) glDeleteTextures(1, &old.second);
    }
    return texture;
}

void draw_pictures(bool wait = false) {
    // None shown for 2 s (out of BONUS 2.0 and the awards): the kept textures
    // go, so they never weigh on a race (2026-11-11: the Vita's heap is short
    // in the heaviest races).
    {
        static int idle = 0;
        bool any = false;
        {
            std::lock_guard lock(g_filter_mutex);
            for (const Picture &p : g_pictures) any = any || !p.path.empty();
        }
        idle = any ? 0 : idle + 1;
        if (idle == 120 && !g_picture_textures.empty()) {
            for (const auto &kept : g_picture_textures)
                if (kept.second != 0u) glDeleteTextures(1, &kept.second);
            g_picture_textures.clear();
            for (Picture &p : g_pictures) p.loaded.clear();
        }
    }
    for (Picture &picture : g_pictures) {
        std::string path;
        float box[5];
        {
            std::lock_guard lock(g_filter_mutex);
            path = picture.path;
            std::copy(picture.box, picture.box + 5, box);
        }
        if (path.empty()) {
            picture.loaded.clear();
            continue;
        }
        const GLuint texture = picture_texture(path, wait);
        {
            std::lock_guard lock(g_filter_mutex);
            picture.loaded = texture != 0u ? path : std::string();
        }
        draw_png(texture, box);
    }
}

// Our overlay over the picture just drawn (GL thread).
void draw_overlay() {
    gl_state_forget();  // sets GL state itself (tex103)
    if (!overlay::visible() || !overlay::ready()) return;
    if (g_overlay.id == 0u) {
        // Linked here: the font may be loaded after the renderer started.
        static bool tried = false;
        if (tried) return;
        tried = true;
        std::string error;
        if (!link(g_overlay, kOverlayVertexShader, kOverlayFragmentShader, false, error)) {
            trace(("overlay shader failed: " + error).c_str());
            g_overlay = {};
            return;
        }
        trace("overlay shader ready");
    }
    static std::vector<overlay::Vertex> vertices;
    overlay::current(vertices);
    if (vertices.empty()) return;
    if (g_overlay_texture == 0u) {
        const auto &alpha = overlay::atlas();
        std::vector<std::uint8_t> rgba(alpha.size() * 4u, 255u);
        for (std::size_t i = 0; i < alpha.size(); ++i) rgba[i * 4u + 3u] = alpha[i];
        glGenTextures(1, &g_overlay_texture);
        glBindTexture(GL_TEXTURE_2D, g_overlay_texture);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, overlay::atlas_width(), overlay::atlas_height(), 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
    }
    glUseProgram(g_overlay.id);
    g_bound = nullptr;
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, g_overlay_texture);
    glUniform1i(g_overlay.texture, 0);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glEnableVertexAttribArray(2);
    glDisableVertexAttribArray(3);
    const auto *base = reinterpret_cast<const float *>(vertices.data());
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(overlay::Vertex), base);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(overlay::Vertex), base + 2);
    glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, sizeof(overlay::Vertex), base + 4);
    glDrawArrays(GL_TRIANGLES, 0, static_cast<GLsizei>(vertices.size()));
    glDisableVertexAttribArray(2);
    glDisable(GL_BLEND);
    g_gl_bound_texture = 0u;
}

void present_target(GLuint texture_id, int width, float fraction) {
    gl_state_forget();  // sets GL state itself (tex103)
    update_filter_program();
#if !defined(__vita__)
    // PC: only the playable build shows a picture (in its window). It is
    // made in a 960x544 target as on the Vita, then scaled into the window.
    if (!window_visible()) {
        (void)texture_id;
        (void)width;
        (void)fraction;
        return;
    }
    static GLuint window_fbo = 0u, window_color = 0u;
    if (window_fbo == 0u) {
        glGenTextures(1, &window_color);
        glBindTexture(GL_TEXTURE_2D, window_color);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, g_screen_w, g_screen_h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glGenFramebuffers(1, &window_fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, window_fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, window_color, 0);
        g_gl_bound_texture = 0u;
    }
    const GLuint screen = window_fbo;
#else
    const GLuint screen = 0u;
#endif
    if (texture_id != 0u && g_snapshot_request.load(std::memory_order_relaxed)) {
        const float k = g_valid_region && g_dynamic_resolution ? fraction : 1.0f;
        const float q = fraction * static_cast<float>(g_scale);
        take_snapshot(gl_texture(texture_id), 480.0f / static_cast<float>(width) * k, k, 60.0f * q, 34.0f * q);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, screen);
    glViewport(0, 0, g_screen_w, g_screen_h);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_STENCIL_TEST);
    glDisable(GL_BLEND);
    glDisable(GL_CULL_FACE);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    // (gl-91's mode 3, a swap with no scene on the display, crashed the Vita: removed.)
    if (texture_id != 0u) {
        const float k = g_valid_region && g_dynamic_resolution ? fraction : 1.0f;  // drawn part of a valid-region target
        const float u = 480.0f / static_cast<float>(width) * k, v = k;
        // Sharpened only when the picture is enlarged.
        // Anti-aliasing only at the full render resolution: below it the GPU
        // is the limit (0.0.5: races at 720 most of the time with it on).
        const bool full = fraction * static_cast<float>(g_scale) >= 15.5f;
        const bool fxaa = full && g_antialias.load(std::memory_order_relaxed) && !g_frame_flat.load(std::memory_order_relaxed) && g_present_fxaa.id != 0u;
        const Program &present = fxaa ? g_present_fxaa
                                 : fraction * static_cast<float>(g_scale) < 15.5f && g_present_sharp.id != 0u ? g_present_sharp
                                                                                                         : g_present;
        const float q = fraction * static_cast<float>(g_scale);  // eighths the picture was drawn at
        // DISPLAY: PSP: the 480x272 picture shown as on the PSP, each pixel
        // doubled (not smoothed nor sharpened like a lowered resolution).
        const bool psp_look = g_dynamic_pin == 8 && q < 8.5f;
        const GLuint picture = gl_texture(texture_id);
        if (psp_look) {
            glBindTexture(GL_TEXTURE_2D, picture);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        }
        draw_picture(psp_look ? g_present : present, picture, u, v, 60.0f * q, 34.0f * q,
                     // (Menus: a widget up, or a picture without 3D at all, as the track
                     // select screen, which is not a widget.)
                     g_filters_suspended.load(std::memory_order_relaxed) || g_frame_flat.load(std::memory_order_relaxed)
                         ? nullptr : &g_filter);
        if (psp_look) {
            // The game samples this target too: its filtering as before.
            glBindTexture(GL_TEXTURE_2D, picture);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        }
        draw_card(picture, u, v, 60.0f * q, 34.0f * q);
        draw_photo();
        draw_title_logo();
        draw_pictures();
        draw_overlay();
    }
#if !defined(__vita__)
    // Into the window, its proportions kept (black bars).
    int window_w = 960, window_h = 544;
    window_size(window_w, window_h);
    if (window_w > 0 && window_h > 0) {
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glViewport(0, 0, window_w, window_h);
        glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        int w = window_w, h = window_w * g_screen_h / g_screen_w;
        if (h > window_h) {
            h = window_h;
            w = window_h * g_screen_w / g_screen_h;
        }
        glViewport((window_w - w) / 2, (window_h - h) / 2, w, h);
        draw_picture(g_present, window_color, 1.0f, 1.0f, static_cast<float>(g_screen_w), static_cast<float>(g_screen_h), nullptr);
    }
#endif
    swap_buffers();
}

// PC: every filter applied to a picture (cropped to the postcard's 2:1),
// written as <id>.ppm (tools: converted to the VPK's postcards/<id>.jpg).
void make_postcards() {
    gl_state_forget();  // sets GL state itself (tex103)
    if (g_make_postcards_from.empty()) return;
    const std::string from = g_make_postcards_from, to = g_make_postcards_to;
    g_make_postcards_from.clear();
    int w = 0, h = 0, channels = 0;
    std::FILE *file = std::fopen(from.c_str(), "rb");
    if (file == nullptr) return trace(("postcards: cannot read " + from).c_str());
    std::vector<std::uint8_t> bytes;
    std::uint8_t chunk[16384];
    for (std::size_t n; (n = std::fread(chunk, 1, sizeof(chunk), file)) > 0u;) bytes.insert(bytes.end(), chunk, chunk + n);
    std::fclose(file);
    stbi_uc *pixels = stbi_load_from_memory(bytes.data(), static_cast<int>(bytes.size()), &w, &h, &channels, 4);
    if (pixels == nullptr) return trace("postcards: not a PNG/JPEG picture");
    std::vector<std::uint8_t> rows(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4u);
    for (int y = 0; y < h; ++y)
        std::memcpy(rows.data() + static_cast<std::size_t>(h - 1 - y) * static_cast<std::size_t>(w) * 4u,
                    pixels + static_cast<std::size_t>(y) * static_cast<std::size_t>(w) * 4u, static_cast<std::size_t>(w) * 4u);
    stbi_image_free(pixels);
    GLuint source = 0u, target = 0u, fbo = 0u;
    glGenTextures(1, &source);
    glBindTexture(GL_TEXTURE_2D, source);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, rows.data());
    constexpr int kW = 352, kH = 176;
    glGenTextures(1, &target);
    glBindTexture(GL_TEXTURE_2D, target);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, kW, kH, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, target, 0);
    glViewport(0, 0, kW, kH);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_STENCIL_TEST);
    glDisable(GL_BLEND);
    glDisable(GL_CULL_FACE);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    // The car and the road, without the HUD's corners: 2:1.
    const float crop[4]{0.12f, 0.165f, 0.88f, 0.835f};
    std::vector<std::uint8_t> out(static_cast<std::size_t>(kW) * kH * 4u);
    for (int i = 0; i < static_cast<int>(filters::all().size()); ++i) {
        FilterProgram program;
        build_filter(program, {i}, "postcard");
        draw_picture(g_present, source, 1.0f, 1.0f, static_cast<float>(w), static_cast<float>(h), &program, crop);
        glReadPixels(0, 0, kW, kH, GL_RGBA, GL_UNSIGNED_BYTE, out.data());
        const std::string path = to + "/" + filters::all()[static_cast<std::size_t>(i)].id + ".ppm";
        if (std::FILE *ppm = std::fopen(path.c_str(), "wb")) {
            std::fprintf(ppm, "P6\n%d %d\n255\n", kW, kH);
            for (int y = kH - 1; y >= 0; --y)
                for (int x = 0; x < kW; ++x) std::fwrite(out.data() + (static_cast<std::size_t>(y) * kW + static_cast<std::size_t>(x)) * 4u, 1, 3, ppm);
            std::fclose(ppm);
        }
    }
    glDeleteFramebuffers(1, &fbo);
    glDeleteTextures(1, &target);
    glDeleteTextures(1, &source);
    g_gl_bound_texture = 0u;
    trace(("postcards written to " + to).c_str());
}

void capture_target(GLuint framebuffer_id, int height, const std::function<void(std::vector<std::uint8_t> &)> &done, int drawn_q) {
    gl_state_forget();  // sets GL state itself (tex103)
    make_postcards();
    std::vector<std::uint8_t> rgb;
    update_filter_program();
    const bool antialias = g_antialias.load(std::memory_order_relaxed) && (!g_dynamic_resolution || !g_frame_flat.load(std::memory_order_relaxed)) && g_present_fxaa.id != 0u;
    if ((g_filter.program.id != 0u || overlay::visible() || antialias || photo_shown() || title_logo_shown() || pictures_shown()) && framebuffer_id < g_framebuffer_texture.size() && g_framebuffer_texture[framebuffer_id] != 0u) {
        // Through the filters (and our overlay): drawn into a 960x544 target and read back.
        static GLuint fbo = 0u, color = 0u;
        if (fbo == 0u) {
            glGenTextures(1, &color);
            glBindTexture(GL_TEXTURE_2D, color);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 960, 544, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
            glGenFramebuffers(1, &fbo);
            glBindFramebuffer(GL_FRAMEBUFFER, fbo);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, color, 0);
        }
        int scale = framebuffer_id < g_framebuffer_scales.size() ? g_framebuffer_scales[framebuffer_id] : g_scale;
        if (framebuffer_id < g_framebuffer_drawn.size() && g_framebuffer_drawn[framebuffer_id] != 0) scale = g_framebuffer_drawn[framebuffer_id];
        if (drawn_q != 0) scale = drawn_q;
        const float k = g_valid_region && g_dynamic_resolution ? static_cast<float>(scale) / static_cast<float>(g_scale) : 1.0f;
        take_snapshot(gl_texture(g_framebuffer_texture[framebuffer_id]), 480.0f / static_cast<float>(g_framebuffer_psp_width[framebuffer_id]) * k, k,
                      60.0f * static_cast<float>(scale), 34.0f * static_cast<float>(scale));
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glViewport(0, 0, 960, 544);
        glDisable(GL_SCISSOR_TEST);
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_STENCIL_TEST);
        glDisable(GL_BLEND);
        glDisable(GL_CULL_FACE);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        draw_picture(antialias ? g_present_fxaa : g_present, gl_texture(g_framebuffer_texture[framebuffer_id]), 480.0f / static_cast<float>(g_framebuffer_psp_width[framebuffer_id]) * k,
                     k, 60.0f * static_cast<float>(scale), 34.0f * static_cast<float>(scale));
        draw_card(gl_texture(g_framebuffer_texture[framebuffer_id]), 480.0f / static_cast<float>(g_framebuffer_psp_width[framebuffer_id]) * k, k,
                  60.0f * static_cast<float>(scale), 34.0f * static_cast<float>(scale));
        draw_photo();
        draw_title_logo();
        draw_pictures(true);
        draw_overlay();
        std::vector<std::uint8_t> rgba(960u * 544u * 4u);
        glReadPixels(0, 0, 960, 544, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
        rgb.resize(960u * 544u * 3u);
        for (std::uint32_t y = 0; y < 544u; ++y)
            for (std::uint32_t x = 0; x < 960u; ++x)
                for (int c = 0; c < 3; ++c) rgb[(y * 960u + x) * 3u + c] = rgba[((543u - y) * 960u + x) * 4u + c];
        done(rgb);
        return;
    }
    if (framebuffer_id < g_gl_framebuffers.size() && g_gl_framebuffers[framebuffer_id] != 0u) {
        glBindFramebuffer(GL_FRAMEBUFFER, g_gl_framebuffers[framebuffer_id]);
        // The visible 480x272 at the render scale, averaged back to PSP size.
        int scale = framebuffer_id < g_framebuffer_scales.size() ? g_framebuffer_scales[framebuffer_id] : g_scale;
        if (framebuffer_id < g_framebuffer_drawn.size() && g_framebuffer_drawn[framebuffer_id] != 0) scale = g_framebuffer_drawn[framebuffer_id];
        if (drawn_q != 0) scale = drawn_q;  // the scale the frame was drawn at (dynamic resolution)
        // (scale in eighths: each PSP pixel is the box [x * s / 8, (x + 1) * s / 8).)
        const auto s = static_cast<std::uint32_t>(scale);
        const std::uint32_t w = 480u * s / 8u, h = 272u * s / 8u;
        std::vector<std::uint8_t> rgba(static_cast<std::size_t>(w) * h * 4u);
        glReadPixels(0, scaled(height - 272, scale), static_cast<GLsizei>(w), static_cast<GLsizei>(h), GL_RGBA, GL_UNSIGNED_BYTE,
                     rgba.data());
#if defined(__vita__)
        static const bool full = true;  // screenshots: the picture as shown
#else
        static const bool full = std::getenv("PSPRECOMP_BURNOUT_CAPTURE_FULL") != nullptr;
#endif
        if (full) {
            // At the render resolution (capture_rgb tells the size from the bytes).
            rgb.resize(static_cast<std::size_t>(w) * h * 3u);
            for (std::uint32_t y = 0; y < h; ++y)
                for (std::uint32_t x = 0; x < w; ++x)
                    for (int c = 0; c < 3; ++c) rgb[(y * w + x) * 3u + c] = rgba[((h - 1u - y) * w + x) * 4u + c];
            done(rgb);
            return;
        }
        rgb.resize(480u * 272u * 3u);
        for (std::uint32_t y = 0; y < 272u; ++y) {
            const std::uint32_t fy = 271u - y, y0 = fy * s / 8u, y1 = (fy + 1u) * s / 8u;
            for (std::uint32_t x = 0; x < 480u; ++x) {
                const std::uint32_t x0 = x * s / 8u, x1 = (x + 1u) * s / 8u;
                for (int c = 0; c < 3; ++c) {
                    std::uint32_t sum = 0u;
                    for (std::uint32_t sy = y0; sy < y1; ++sy)
                        for (std::uint32_t sx = x0; sx < x1; ++sx) sum += rgba[(sy * w + sx) * 4u + c];
                    rgb[(y * 480u + x) * 3u + c] = static_cast<std::uint8_t>(sum / ((y1 - y0) * (x1 - x0)));
                }
            }
        }
    }
    done(rgb);
}

// Hitch probe (gl-106), GL thread: the slowest heavy op of the frame and the
// texture uploads' total.
struct HitchOps {
    double slowest_ms{}, textures_ms{};
    std::uint32_t slowest{}, a{}, b{}, textures{};
};
HitchOps g_hitch_ops;
// gxm35: once a replay passes 50 ms (checked every 256 ops), every further op
// of that frame is timed by kind, for the hitch line (free in normal frames).
double g_replay_started{};
std::uint32_t g_replay_ops{};
bool g_slow_frame{};
double g_slow_ms[64]{};
std::uint32_t g_slow_count[64]{};
double g_phase_ms[5]{};  // gxm36: forget, ops, final merge, probe begin, probe end
std::string phases_text() {
    char line[160];
    std::snprintf(line, sizeof(line), "phases (ms): state forget %.1f, ops %.1f, final merge %.1f, probe begin %.1f, probe end %.1f",
                  g_phase_ms[0], g_phase_ms[1], g_phase_ms[2], g_phase_ms[3], g_phase_ms[4]);
    return line;
}
std::string slow_ops_text() {
    std::string out = "slow frame ops (kind: ms/count):";
    bool used[64]{};
    for (int r = 0; r < 5; ++r) {
        int best = -1;
        for (int k = 0; k < 64; ++k)
            if (!used[k] && g_slow_count[k] != 0u && (best < 0 || g_slow_ms[k] > g_slow_ms[best])) best = k;
        if (best < 0) break;
        used[best] = true;
        char item[48];
        std::snprintf(item, sizeof(item), " %d: %.1f/%u", best, g_slow_ms[best], g_slow_count[best]);
        out += item;
    }
    return out;
}
#if defined(PERF_COUNTERS)
std::uint64_t g_perf_state_ops{};  // GL thread

// State op census (PERF_LOG, list item 3): per op kind, how many are replayed
// and how many repeat the arguments last replayed for the same state (so do
// nothing). Keys: the op kind, plus the capability for Enable/Disable, the
// bound texture and parameter for TexParameter, the slot for uniforms.
struct CensusKind {
    std::uint64_t total{}, redundant{};
};
std::array<CensusKind, 32> g_census{};
std::map<std::uint64_t, std::vector<std::uint32_t>> g_census_last;
std::uint64_t g_census_frames{};

void perf_state_census(Op kind, const std::uint32_t *op) {
    // op points at the kind; arguments follow.
    const std::uint32_t *args = op + 1;
    std::uint64_t key = static_cast<std::uint64_t>(kind) << 56u;
    std::vector<std::uint32_t> value;
    switch (kind) {
    case Op::Enable: case Op::Disable:
        key = (static_cast<std::uint64_t>(Op::Enable) << 56u) | args[0];  // one state per capability
        value = {static_cast<std::uint32_t>(kind)};
        break;
    case Op::BlendFunc: case Op::ColorMask: case Op::Viewport: case Op::BindFramebuffer:
        value.assign(args, args + 2);
        break;
    case Op::BlendEquation: case Op::DepthFunc: case Op::DepthMask: case Op::FrontFace: case Op::StencilMask:
    case Op::UseProgram: case Op::BindTexture:
        value.assign(args, args + 1);
        break;
    case Op::StencilFunc: case Op::StencilOp:
        value.assign(args, args + 3);
        break;
    case Op::Scissor:
        value.assign(args, args + 4);
        break;
    case Op::TexParameter:
        key |= (static_cast<std::uint64_t>(g_gl_bound_texture) << 16u) | (args[0] & 0xFFFFu);
        value = {args[1]};
        break;
    case Op::Uniform4:
    case Op::UniformMatrix:
        // Counted only: set_slot keeps the values, programs get them at draw
        // time when they changed (sync_uniforms).
        ++g_census[static_cast<unsigned>(kind) & 31u].total;
        return;
    default:
        return;
    }
    CensusKind &census = g_census[static_cast<unsigned>(kind) & 31u];
    ++census.total;
    auto &last = g_census_last[key];
    if (last == value) ++census.redundant;
    else last = std::move(value);
}
void perf_census_frame() {
    // A new frame starts from unknown state (forget_state on the decode side
    // records it all again): keep the last values, they are still what GL has.
    if (++g_census_frames % 600u != 0u) return;
    static const char *const kNames[32] = {"Enable", "Disable", "BlendFunc", "BlendEquation", "DepthFunc", "DepthMask",
                                           "ColorMask", "FrontFace", "Scissor", "Viewport", "UseProgram", "BindFramebuffer",
                                           "BindTexture", "TexParameter"};
    static const char *const kNames2[] = {"StencilFunc", "StencilOp", "StencilMask"};
    std::string line = "state census (per frame: replayed / redundant):";
    for (unsigned i = 0; i < 32u; ++i) {
        if (g_census[i].total == 0u) continue;
        const char *name = i < 14u ? kNames[i] : i == 16u ? "Uniform4" : i == 17u ? "UniformMatrix" : i >= 22u && i <= 24u ? kNames2[i - 22u] : "?";
        char item[80];
        std::snprintf(item, sizeof(item), " %s %.1f/%.1f", name, g_census[i].total / 600.0, g_census[i].redundant / 600.0);
        line += item;
    }
    perf::note(line.c_str());
    g_census = {};
}
#endif

#if defined(PERF_COUNTERS)
// GL thread's time per replayed op kind (PERF_LOG 2026-11-13, vitaGL fast path).
constexpr const char *kOpNames[] = {"Enable", "Disable", "BlendFunc", "BlendEquation", "DepthFunc", "DepthMask", "ColorMask",
                                    "FrontFace", "Scissor", "Viewport", "UseProgram", "BindFramebuffer", "BindTexture",
                                    "TexParameter", "TexImage", "TexImageP8", "Uniform4", "UniformMatrix", "Draw", "CreateTarget",
                                    "Present", "Capture", "StencilFunc", "StencilOp", "StencilMask", "Prepass", "ValidRegion",
                                    "DeleteTexture", "TexImageIndexed", "RotateTexture", "PlayNative", "FreeMesh"};
constexpr std::size_t kOpKinds = sizeof(kOpNames) / sizeof(kOpNames[0]);
double g_pf_op_ms[kOpKinds]{};
std::uint64_t g_pf_op_count[kOpKinds]{};
#endif

void play_native(const Frame &frame, const std::uint32_t *a);  // a native track section (NativeChunk)
bool g_merge_pending{};  // GL thread: merged track draws waiting (merge_flush)
void merge_flush();
// State ops met while merged draws wait: set again after them.
std::vector<std::pair<const Frame *, const std::uint32_t *>> g_merge_replay;
bool merge_deferrable(Op kind) {
    switch (kind) {
    case Op::Enable: case Op::Disable: case Op::BlendFunc: case Op::BlendEquation: case Op::DepthFunc: case Op::DepthMask:
    case Op::ColorMask: case Op::FrontFace: case Op::StencilFunc: case Op::StencilOp: case Op::StencilMask:
    case Op::UseProgram: case Op::BindTexture: case Op::TexParameter: case Op::Scissor: case Op::Viewport:
    case Op::Uniform4: case Op::UniformMatrix:
        return true;
    default:
        return false;
    }
}
void merge_replay_state();
struct NativeChunk;
bool merge_active();
bool merge_piece(NativeChunk &c, std::uint32_t p);
bool merge_set_camera(NativeChunk &c, const float view[16], const float projection[16]);
void merge_free_old_arenas();
std::string merge_report();
void replay_range(const Frame &frame, const std::uint32_t *op, const std::uint32_t *end);
void replay(const Frame &frame) {
    double t = host_now_ms();
    gl_state_forget();
    g_phase_ms[0] = host_now_ms() - t;
    t = host_now_ms();
    replay_range(frame, frame.ops.data(), frame.ops.data() + frame.ops.size());
    g_phase_ms[1] = host_now_ms() - t;
    t = host_now_ms();
    // Nothing merged waits past its frame (the state ops kept point into it).
    if (g_merge_pending) {
        merge_flush();
        merge_replay_state();
    }
    g_phase_ms[2] = host_now_ms() - t;
}
void replay_range(const Frame &frame, const std::uint32_t *op, const std::uint32_t *end) {
    const auto floats = [&](std::uint32_t at) { return reinterpret_cast<const float *>(frame.data.data() + at); };
    while (op < end) {
        const Op kind = static_cast<Op>(*op);
        // Merged native track draws wait over state ops (kept to be set again
        // after the merged draws) and go before anything else.
        if (g_merge_pending && kind != Op::PlayNative) {
            if (merge_deferrable(kind)) {
                g_merge_replay.push_back({&frame, op});
            } else {
#if !defined(__vita__)
                static std::array<std::uint64_t, 40> why{};
                static std::uint64_t told = 0u;
                ++why[static_cast<std::size_t>(kind) % 40u];
                if (++told % 3000u == 0u) {
                    std::fprintf(stderr, "[merge] flushed by op kinds:");
                    for (std::size_t k = 0; k < why.size(); ++k)
                        if (why[k] != 0u) std::fprintf(stderr, " %zu=%llu", k, static_cast<unsigned long long>(why[k]));
                    std::fputc(10, stderr);
                }
#endif
                merge_flush();
                merge_replay_state();
            }
        }
        if ((++g_replay_ops & 255u) == 0u && !g_slow_frame && host_now_ms() - g_replay_started > 50.0) g_slow_frame = true;
        const bool timed = g_slow_frame || kind == Op::TexImage || kind == Op::TexImageP8 || kind == Op::TexImageIndexed || kind == Op::CreateTarget || kind == Op::Present ||
                           kind == Op::Capture || kind == Op::DeleteTexture || kind == Op::BindFramebuffer;
        const double op_started = timed ? host_now_ms() : 0.0;
        const std::uint32_t arg0 = op + 1 < end ? op[1] : 0u, arg1 = op + 2 < end ? op[2] : 0u;
        struct TimeOp {
            bool timed;
            Op kind;
            double started;
            std::uint32_t a, b;
            ~TimeOp() {
                if (!timed) return;
                const double took = host_now_ms() - started;
                if (g_slow_frame) {
                    g_slow_ms[static_cast<unsigned>(kind) & 63u] += took;
                    ++g_slow_count[static_cast<unsigned>(kind) & 63u];
                }
                if (kind == Op::TexImage || kind == Op::TexImageP8 || kind == Op::TexImageIndexed) {
                    g_hitch_ops.textures_ms += took;
                    ++g_hitch_ops.textures;
                }
                if (took > g_hitch_ops.slowest_ms) g_hitch_ops = {took, g_hitch_ops.textures_ms, static_cast<std::uint32_t>(kind), a, b, g_hitch_ops.textures};
            }
        } time_op{timed, kind, op_started, arg0, arg1};
#if defined(PERF_COUNTERS)
        struct PerfOp {
            std::size_t kind;
            double started;
            ~PerfOp() {
                if (g_gl_detail && kind < kOpKinds) {
                    g_pf_op_ms[kind] += host_now_ms() - started;
                    ++g_pf_op_count[kind];
                }
            }
        } perf_op{static_cast<std::size_t>(kind), g_gl_detail ? host_now_ms() : 0.0};
        if (g_gl_detail) perf_state_census(kind, op);
        switch (kind) {  // GL state ops (perf_counters.hpp: state_changes)
        case Op::Enable: case Op::Disable: case Op::BlendFunc: case Op::BlendEquation: case Op::DepthFunc:
        case Op::DepthMask: case Op::ColorMask: case Op::FrontFace: case Op::Scissor: case Op::Viewport:
        case Op::UseProgram: case Op::BindFramebuffer: case Op::BindTexture: case Op::TexParameter:
        case Op::StencilFunc: case Op::StencilOp: case Op::StencilMask: case Op::Uniform4: case Op::UniformMatrix:
        case Op::ValidRegion:
            ++g_perf_state_ops;
            break;
        default:
            break;
        }
#endif
#if !defined(__vita__)
        {
            // PSPRECOMP_BURNOUT_OPCOUNT: ops replayed per kind (native track research).
            static const bool count_ops = std::getenv("PSPRECOMP_BURNOUT_OPCOUNT") != nullptr;
            static std::array<std::uint64_t, 32> counts{};
            static std::uint64_t presents = 0u;
            if (count_ops) {
                ++counts[static_cast<std::uint32_t>(kind) & 31u];
                if (kind == Op::Present && ++presents % 300u == 0u) {
                    std::fprintf(stderr, "[opcount] per frame:");
                    for (std::uint32_t k = 0; k < 31u; ++k)
                        if (counts[k] != 0u) std::fprintf(stderr, " %u=%.1f", k, counts[k] / 300.0);
                    std::fputc('\n', stderr);
                    counts.fill(0u);
                }
            }
        }
#endif
        switch (static_cast<Op>(*op++)) {
        case Op::Enable: if (!gl_cap_same(op[0], true)) glEnable(op[0]); op += 1; break;
        case Op::Disable: if (!gl_cap_same(op[0], false)) glDisable(op[0]); op += 1; break;
        case Op::BlendFunc: if (!gl_state_same(kShadowBlend, op, 2u)) glBlendFunc(op[0], op[1]); op += 2; break;
        case Op::BlendEquation: if (!gl_state_same(kShadowBlendEq, op, 1u)) glBlendEquation(op[0]); op += 1; break;
        case Op::DepthFunc:
            g_gl_depth_func = op[0];
            if (!gl_state_same(kShadowDepthFunc, op, 1u)) glDepthFunc(op[0]);
            op += 1;
            break;
        case Op::Prepass: g_prepass_next = op[0] != 0u; op += 1; break;
        case Op::DepthMask: {
            g_gl_depth_mask = op[0] != 0u;
            const std::uint32_t mask = g_gl_depth_mask ? 1u : 0u;
            if (!gl_state_same(kShadowDepthMask, &mask, 1u)) glDepthMask(op[0] != 0u ? GL_TRUE : GL_FALSE);
            op += 1;
            break;
        }
        case Op::ColorMask: {
            const GLboolean rgb = op[0] != 0u ? GL_TRUE : GL_FALSE;
            g_gl_color_rgb = rgb;
            g_gl_color_alpha = op[1] != 0u ? GL_TRUE : GL_FALSE;
            const std::uint32_t masks[2]{rgb, g_gl_color_alpha};
            if (!gl_state_same(kShadowColor, masks, 2u)) glColorMask(rgb, rgb, rgb, g_gl_color_alpha);
            op += 2;
            break;
        }
        case Op::FrontFace: if (!gl_state_same(kShadowFront, op, 1u)) glFrontFace(op[0]); op += 1; break;
        case Op::StencilFunc: if (!gl_state_same(kShadowStencilFunc, op, 3u)) glStencilFunc(op[0], static_cast<GLint>(op[1]), op[2]); op += 3; break;
        case Op::StencilOp: if (!gl_state_same(kShadowStencilOp, op, 3u)) glStencilOp(op[0], op[1], op[2]); op += 3; break;
        case Op::StencilMask: if (!gl_state_same(kShadowStencilMask, op, 1u)) glStencilMask(op[0]); op += 1; break;
        case Op::Scissor: {
            const GLsizei cut = 1;
            const int x = static_cast<int>(op[0]), y = static_cast<int>(op[1]);
            const int x0 = scaled(x, g_bound_scale), y0 = scaled(y, g_bound_scale);
            const std::uint32_t box[4]{static_cast<std::uint32_t>(x0), static_cast<std::uint32_t>(y0),
                                       static_cast<std::uint32_t>((scaled(x + static_cast<int>(op[2]), g_bound_scale) - x0) / cut),
                                       static_cast<std::uint32_t>((scaled(y + static_cast<int>(op[3]), g_bound_scale) - y0) / cut)};
            if (!gl_state_same(kShadowScissor, box, 4u))
                glScissor(x0, y0, (scaled(x + static_cast<int>(op[2]), g_bound_scale) - x0) / cut,
                          (scaled(y + static_cast<int>(op[3]), g_bound_scale) - y0) / cut);
            g_probe_scissor[0] = x0;
            g_probe_scissor[1] = y0;
            g_probe_scissor[2] = (scaled(x + static_cast<int>(op[2]), g_bound_scale) - x0) / cut;
            g_probe_scissor[3] = (scaled(y + static_cast<int>(op[3]), g_bound_scale) - y0) / cut;
        }
            op += 4;
            break;
        case Op::Viewport:
            glViewport(0, 0, scaled(static_cast<int>(op[0]), g_bound_scale), scaled(static_cast<int>(op[1]), g_bound_scale));
            g_probe_viewport[0] = scaled(static_cast<int>(op[0]), g_bound_scale);
            g_probe_viewport[1] = scaled(static_cast<int>(op[1]), g_bound_scale);
            op += 2;
            break;
        case Op::UseProgram: use_program(probe_key(op[0])); op += 1; break;
        case Op::BindFramebuffer:
            gl_state_forget();
            glBindFramebuffer(GL_FRAMEBUFFER, op[0] < g_gl_framebuffers.size() ? g_gl_framebuffers[op[0]] : 0u);
            g_probe_fb = op[0];
            g_bound_scale = op[1] != 0u ? static_cast<int>(op[1])
                            : op[0] < g_framebuffer_scales.size() ? g_framebuffer_scales[op[0]] : g_scale;
            if (op[0] >= g_framebuffer_drawn.size()) g_framebuffer_drawn.resize(op[0] + 1u, 0);
            g_framebuffer_drawn[op[0]] = static_cast<int>(op[1]);
#if defined(__vita__)
            if (op[0] < g_framebuffer_region.size() && g_framebuffer_region[op[0]] != 0u) {
                // Only the tiles of the part drawn at this level are processed.
                const int q = op[1] != 0u ? static_cast<int>(op[1]) : g_scale;
                const std::uint32_t region = g_framebuffer_region[op[0]];
                vglSetFramebufferValidRegion(scaled(static_cast<int>(region >> 16), q), scaled(static_cast<int>(region & 0xFFFFu), q));
            }
#endif
            op += 2;
            break;
        case Op::DeleteTexture:
            if (auto ring = g_rings.find(op[0]); ring != g_rings.end()) {
                // The ring's other textures (the current one is deleted below).
                for (int i = 0; i < ring->second.count; ++i)
                    if (i != ring->second.current) {
                        if (g_gl_bound_texture == ring->second.names[i]) g_gl_bound_texture = 0u;
                        g_gl_filters.erase(ring->second.names[i]);
                        glDeleteTextures(1, &ring->second.names[i]);
                    }
                for (int i = 0; i < ring->second.count; ++i) g_ring_sizes.erase(ring->second.names[i]);
                g_rings.erase(ring);
            }
            if (op[0] < g_gl_textures.size() && g_gl_textures[op[0]] != 0u) {
                if (g_gl_bound_texture == g_gl_textures[op[0]]) g_gl_bound_texture = 0u;
                g_gl_filters.erase(g_gl_textures[op[0]]);
                glDeleteTextures(1, &g_gl_textures[op[0]]);
                g_gl_textures[op[0]] = 0u;
            }
            op += 1;
            break;
        case Op::RotateTexture:
            rotate_texture(op[0]);
            g_gl_bound_texture = gl_texture(op[0]);
            glBindTexture(GL_TEXTURE_2D, g_gl_bound_texture);
            op += 1;
            break;
        case Op::BindTexture:
            g_gl_bound_texture = gl_texture(op[0]);
            glBindTexture(GL_TEXTURE_2D, g_gl_bound_texture);
            op += 1;
            break;
        case Op::TexParameter:
            if (g_gpu_probe) {
                auto &filters = g_gl_filters[g_gl_bound_texture];
                if (op[0] == GL_TEXTURE_MIN_FILTER) filters[0] = static_cast<GLint>(op[1]);
                if (op[0] == GL_TEXTURE_MAG_FILTER) filters[1] = static_cast<GLint>(op[1]);
            }
            glTexParameteri(GL_TEXTURE_2D, op[0], static_cast<GLint>(op[1]));
            op += 2;
            break;
        case Op::TexImage:
            // Flag 2: same size as before, written in place (no new texture);
            // a ring texture not allocated yet is made at that size.
            if ((op[3] & 2u) != 0u && !fresh_ring_texture(g_gl_bound_texture, op[0], op[1]))
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, static_cast<GLsizei>(op[0]), static_cast<GLsizei>(op[1]), GL_RGBA,
                                GL_UNSIGNED_BYTE, frame.blobs[op[2]].data());
            else
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, static_cast<GLsizei>(op[0]), static_cast<GLsizei>(op[1]), 0, GL_RGBA,
                             GL_UNSIGNED_BYTE, frame.blobs[op[2]].data());
            if ((op[3] & 1u) != 0u) glGenerateMipmap(GL_TEXTURE_2D);
            op += 4;
            break;
        case Op::TexImageIndexed: {
            // 4/8-bit indices (rows of op[4] bytes) through the RGBA palette.
            const std::uint32_t width = op[0], height = op[1], row_bytes = op[4];
            const std::uint8_t *indices = frame.blobs[op[2]].data();
            const std::uint8_t *palette = frame.blobs[op[2] + 1u].data();
            static std::vector<std::uint8_t> rgba;
            rgba.resize(static_cast<std::size_t>(width) * height * 4u);
            const bool nibbles = (op[3] & 4u) != 0u;
            for (std::uint32_t y = 0; y < height; ++y) {
                const std::uint8_t *row = indices + static_cast<std::size_t>(y) * row_bytes;
                std::uint8_t *out = &rgba[static_cast<std::size_t>(y) * width * 4u];
                if (nibbles)
                    for (std::uint32_t x = 0; x < width; ++x, out += 4) std::memcpy(out, palette + ((row[x / 2u] >> ((x & 1u) * 4u)) & 15u) * 4u, 4u);
                else
                    for (std::uint32_t x = 0; x < width; ++x, out += 4) std::memcpy(out, palette + row[x] * 4u, 4u);
            }
            if ((op[3] & 2u) != 0u && !fresh_ring_texture(g_gl_bound_texture, width, height))
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, static_cast<GLsizei>(width), static_cast<GLsizei>(height), GL_RGBA,
                                GL_UNSIGNED_BYTE, rgba.data());
            else
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, static_cast<GLsizei>(width), static_cast<GLsizei>(height), 0, GL_RGBA,
                             GL_UNSIGNED_BYTE, rgba.data());
            if ((op[3] & 1u) != 0u) glGenerateMipmap(GL_TEXTURE_2D);
            op += 5;
            break;
        }
        case Op::TexImageP8:
#if defined(__vita__)
            glTexImage2D(GL_TEXTURE_2D, 0, GL_COLOR_INDEX8_EXT, static_cast<GLsizei>(op[0]), static_cast<GLsizei>(op[1]), 0,
                         GL_COLOR_INDEX, GL_UNSIGNED_BYTE, frame.blobs[op[2]].data());
            glColorTable(GL_TEXTURE_2D, GL_RGBA, 256, GL_RGBA, GL_UNSIGNED_BYTE, frame.blobs[op[2] + 1u].data());
#endif
            op += 3;
            break;
        case Op::Uniform4: set_slot(op[0], floats(op[2]), op[1] * 4u, false); op += 3; break;
        case Op::UniformMatrix: set_slot(op[0], floats(op[1]), 16u, true); op += 2; break;
        case Op::Draw: draw(frame, op); op += 9; break;
        case Op::PlayNative: play_native(frame, op); op += 1; break;
        case Op::FreeMesh: {
            // After every frame that drew it (the ops run in order).
            std::uintptr_t pointer;
            std::memcpy(&pointer, frame.data.data() + op[0], sizeof(pointer));
            auto *mesh = reinterpret_cast<NativeMesh *>(pointer);
            if (mesh->vertex_buffer != 0u) glDeleteBuffers(1, &mesh->vertex_buffer);
            if (mesh->index_buffer != 0u) glDeleteBuffers(1, &mesh->index_buffer);
            delete mesh;
            op += 1;
            break;
        }
        case Op::CreateTarget: {
            const int scale = static_cast<int>(op[4] & 0xFFu);
            create_target(op[0], op[1], scaled(static_cast<int>(op[2]), scale), scaled(static_cast<int>(op[3]), scale),
                          (op[4] & 0x100u) == 0u);
            if (op[0] >= g_framebuffer_scales.size()) g_framebuffer_scales.resize(op[0] + 1u, g_scale);
            g_framebuffer_scales[op[0]] = scale;
            if (op[0] >= g_framebuffer_texture.size()) {
                g_framebuffer_texture.resize(op[0] + 1u, 0u);
                g_framebuffer_psp_width.resize(op[0] + 1u, 512u);
            }
            g_framebuffer_texture[op[0]] = op[1];
            g_framebuffer_psp_width[op[0]] = op[2];
            g_bound_scale = scale;  // create_target leaves it bound
            if (op[0] >= g_framebuffer_region.size()) g_framebuffer_region.resize(op[0] + 1u, 0u);
            g_framebuffer_region[op[0]] = (op[4] & 0x200u) != 0u ? op[2] << 16 | op[3] : 0u;
            if (op[0] >= g_probe_effect.size()) g_probe_effect.resize(op[0] + 1u, 0u);
            g_probe_effect[op[0]] = op[2] < 480u ? 1u : 0u;
            g_probe_fb = op[0];
            op += 5;
            break;
        }
        case Op::Present: {
            g_gl_frame_draws = 0u;
            ++g_geometry_frame;
            ++g_gl_present_count;
            if (g_geometry_frame % 60u == 0u || g_geometry_bytes > kGeometryBudget) evict_geometry(false);
            // gxm107: what the sweep took out, done before the next one.
            if (!g_geometry_doomed.empty()) delete_doomed_geometry(g_geometry_doomed.size() / 48u + 8u);
            merge_free_old_arenas();
            const double started = host_now_ms();
            present_target(op[0], static_cast<int>(op[1]), static_cast<float>(op[2]) / static_cast<float>(g_scale));
            g_fragment_stats_flush = true;
            g_gl_present_ms.store(g_gl_present_ms.load() + host_now_ms() - started);
            op += 3;
            break;
        }
        case Op::Capture: capture_target(op[0], static_cast<int>(op[1]), frame.captures[op[2]], static_cast<int>(op[3])); op += 4; break;
        case Op::ValidRegion:
#if defined(__vita__)
            vglSetFramebufferValidRegion(static_cast<GLsizei>(op[0]), static_cast<GLsizei>(op[1]));
            vglSetFramebufferDepthKeep((op[2] & 1u) != 0u ? GL_TRUE : GL_FALSE, (op[2] & 2u) != 0u ? GL_TRUE : GL_FALSE);
#endif
            op += 3;
            break;
        }
    }
}

void gl_thread_main() {
#if !defined(__vita__)
    core_load::register_current_thread("gl");
#endif
    {
        std::string error;
        bool ok = create_context(error);
        if (ok) trace("compiling the draw shaders");
        ok = ok && link(g_uber, kVertexShader, kFragmentShader, false, error);
        if (ok) trace("compiling the present shaders");
        ok = ok && link(g_present, kPresentVertexShader, kPresentFragmentShader, true, error, "#define SHARPEN 0\n#define FXAA 0\n");
        if (ok) {
            // Anti-aliasing: the scene's texels (the targets are drawn at the
            // render scale, 512x272 PSP pixels).
            char text[160];
            std::snprintf(text, sizeof(text), "#define SHARPEN 0\n#define FXAA %d\n#define TEXEL_X %.8f\n#define TEXEL_Y %.8f\n",
                          g_antialias_lite ? 2 : 1, 8.0 / (512.0 * g_scale), 8.0 / (272.0 * g_scale));
            std::string fxaa_error;
            if (!link(g_present_fxaa, g_antialias_lite ? kPresentLiteVertexShader : kPresentVertexShader, kPresentFragmentShader, true, fxaa_error,
                      text)) {
                trace(("anti-aliasing shader failed: " + fxaa_error).c_str());
                g_present_fxaa = {};
            }
        }
        if (ok && g_present_sharpen && (g_scale < 16 || g_dynamic_resolution)) {
            // The display target is 512x272 PSP pixels at the render scale.
            char text[160];
            std::snprintf(text, sizeof(text), "#define SHARPEN 1\n#define FXAA 0\n#define TEXEL_X %.8f\n#define TEXEL_Y %.8f\n#define STRENGTH 0.5\n",
                          8.0 / (512.0 * g_scale), 8.0 / (272.0 * g_scale));
            ok = link(g_present_sharp, kPresentVertexShader, kPresentFragmentShader, true, error, text);
        }
        if (ok) {
            trace("compiling the known program variants");
            for (const std::uint32_t key : kKnownVariants) use_program(key);
            compile_remembered_variants();
            g_booting = false;
            g_bound = nullptr;
        }
#if defined(__vita__)
        if (ok) {
            glGenBuffers(1, &g_vertex_buffer);
            glGenBuffers(1, &g_index_buffer);
        }
#endif
        std::lock_guard lock(g_gl.mutex);
        g_gl.ready = true;
        g_gl.ok = ok;
        g_gl.error = error;
        g_gl.cv.notify_all();
        if (!ok) return;
    }
    for (;;) {
        Frame frame;
        {
            std::unique_lock lock(g_gl.mutex);
            g_gl.cv.wait(lock, [] { return !g_gl.frames.empty(); });
            frame = std::move(g_gl.frames.front());
            g_gl.frames.pop_front();
            g_gl.busy = true;
        }
        const double started = host_now_ms();
        g_hitch_ops = {};
        g_replay_started = started;
        g_slow_frame = false;
        for (int k = 0; k < 64; ++k) g_slow_ms[k] = 0.0, g_slow_count[k] = 0u;
#if defined(BURNOUT_OWN_GXM)
        burnout::gxm::waits_reset();
#endif
#if defined(PERF_COUNTERS)
        const double perf_present = g_gl_present_ms.load();
        const std::uint64_t perf_draws = g_gl_draws.load(), perf_states = g_perf_state_ops;
        const std::uint64_t perf_present_count = g_gl_present_count;
#endif
        { const double t = host_now_ms(); probe_frame_begin(frame); g_phase_ms[3] = host_now_ms() - t; }
        replay(frame);
        { const double t = host_now_ms(); probe_frame_end(); g_phase_ms[4] = host_now_ms() - t; }
#if defined(PERF_COUNTERS)
        {
            // GL thread, per replayed frame (perf_counters.hpp); frames without
            // a Present (menus' partial submits) are left out.
            const double swap = g_gl_present_ms.load() - perf_present;
            if (g_gl_present_count != perf_present_count) {
                perf::push(perf::Series::GlSubmit, host_now_ms() - started - swap);
                perf::push(perf::Series::Swap, swap);
                perf::push(perf::Series::Draws, static_cast<double>(g_gl_draws.load() - perf_draws));
                perf::push(perf::Series::StateChanges, static_cast<double>(g_perf_state_ops - perf_states));
                perf_census_frame();
            }
        }
#endif
        {
            static int hitch_lines = 0;
            const double took = host_now_ms() - started;
            if ((took > 100.0 || (took > 25.0 && hitch_armed.load(std::memory_order_relaxed))) && hitch_lines < 400) {  // gxm105: bursts in races too; gxm116: 25 ms (at 20, GL-bound stretches of 20-21 ms a frame used up the lines)
                ++hitch_lines;
                char hitch[220];
                std::snprintf(hitch, sizeof(hitch), "hitch GL: frame replay %.0f ms; slowest op %u (%u, %u) %.0f ms; %u texture uploads %.0f ms",
                              took, g_hitch_ops.slowest, g_hitch_ops.a, g_hitch_ops.b, g_hitch_ops.slowest_ms, g_hitch_ops.textures,
                              g_hitch_ops.textures_ms);
#if defined(BURNOUT_OWN_GXM)
                trace((std::string(hitch) + "; " + burnout::gxm::waits_text() + "; " + slow_ops_text() + "; " + phases_text()).c_str());
#else
                trace(hitch);
#endif
            }
        }
        // Test knob: a slow GPU side (PC runs of the Vita pacing paths).
        static const int delay_ms = [] {
            const char *value = std::getenv("PSPRECOMP_BURNOUT_GL_DELAY_MS");
            return value != nullptr ? std::atoi(value) : 0;
        }();
        if (delay_ms > 0) host_sleep_ms(static_cast<double>(delay_ms));
        g_gl_busy_ms.store(g_gl_busy_ms.load() + host_now_ms() - started);
        std::vector<std::uint32_t> spare_ops = std::move(frame.ops);
        std::vector<std::uint8_t> spare_data = std::move(frame.data);
        spare_ops.clear();
        spare_data.clear();
        frame = Frame{};  // release snapshots and payloads before reporting idle
        std::lock_guard lock(g_gl.mutex);
        if (g_gl.spares.size() < 3u) g_gl.spares.emplace_back(std::move(spare_ops), std::move(spare_data));
        g_gl.busy = false;
        g_gl.cv.notify_all();
    }
}

#if defined(__vita__)
void *gl_thread_entry(void *) {
    sceKernelChangeThreadCpuAffinityMask(sceKernelGetThreadId(), SCE_KERNEL_CPU_MASK_USER_2);
    trace("GL thread started (core 2)");
    core_load::register_current_thread("gl");
    gl_thread_main();
    return nullptr;
}
#endif

// Hands the recorded frame to the GL thread (at most two wait there).
void submit_frame() {
    splice_deferred();
    std::unique_lock lock(g_gl.mutex);
    phase = 12u;  // sampled: waiting for the GL thread (two frames queued)
    const double wait_started = host_now_ms();
    g_gl.cv.wait(lock, [] { return g_gl.frames.size() < 2u; });
    g_decode_waited_gl_ms += host_now_ms() - wait_started;
    phase = 11u;
    // The next frame starts with the room this one needed, so recording it
    // does not regrow (and copy) its buffers from nothing.
    const std::size_t ops = g_frame.ops.size(), data = g_frame.data.size();
    {
        // Measure (2026-11-19): what a recorded frame holds, for the memory
        // traffic work (bytes written by the decode thread, read by the GL one).
        g_rec_bytes[0] += ops * 4u;
        g_rec_bytes[1] += data;
        for (const auto &b : g_frame.blobs) g_rec_bytes[2] += b.size();
        for (const auto &sn : g_frame.snapshots) { g_rec_bytes[3] += sn.records.size(); g_rec_bytes[4] += sn.vertices.size(); }
        g_rec_bytes[5] += g_frame.ops.capacity() * 4u + g_frame.data.capacity();
        ++g_rec_frames;
    }
    g_gl.frames.push_back(std::move(g_frame));
    g_frame = Frame{};
    if (!g_gl.spares.empty()) {
        g_frame.ops = std::move(g_gl.spares.back().first);
        g_frame.data = std::move(g_gl.spares.back().second);
        g_gl.spares.pop_back();
    }
    g_gl.cv.notify_all();
    lock.unlock();
    g_frame.ops.reserve(ops + ops / 4u);
    g_frame.data.reserve(data + data / 4u);
}

} // namespace

namespace {
SyncMutex g_trace_mutex{"gl_trace"};
std::string g_trace_queue;
bool g_trace_queued{};  // set once the renderer is up (until then a hang must leave its trace)
} // namespace

void trace(const char *message) {
#if defined(__vita__)
    if (g_trace_queued) {
        std::lock_guard lock(g_trace_mutex);
        g_trace_queue += "[gl] ";
        g_trace_queue += message;
        g_trace_queue += '\n';
        return;
    }
#endif
    std::fprintf(stderr, "[gl] %s\n", message);
    std::fflush(stderr);
}

void flush_traces() {
    std::string lines;
    {
        std::lock_guard lock(g_trace_mutex);
        lines.swap(g_trace_queue);
    }
    if (lines.empty()) return;
    std::fwrite(lines.data(), 1u, lines.size(), stderr);
    std::fflush(stderr);
}

void set_render_scale(float scale) { g_scale = std::clamp(static_cast<int>(std::lround(scale * 8.0f)), 8, 32); }
void set_dynamic_resolution(bool enabled, float min_scale, float pinned) {
    g_dynamic_resolution = g_dynamic_resolution || enabled;
    g_dynamic_min = std::clamp(static_cast<int>(std::lround(min_scale * 8.0f)), 8, 32);
    if (pinned > 0.0f) {
        g_dynamic_pin = std::clamp(static_cast<int>(std::lround(pinned * 8.0f)), 8, 32);
        g_dynamic_q = g_dynamic_pin;
    }
}
void set_picture_scale(float scale) {
    g_dynamic_pin = scale > 0.0f ? std::clamp(static_cast<int>(std::lround(scale * 8.0f)), 8, 32) : 0;
    // Back to HD: the full resolution at once (the dynamic resolution only
    // climbs a level after 1.5 s of spare time, which a race seldom has:
    // 0.0.49 stayed near 480x272 after DISPLAY went back to HD).
    if (g_dynamic_pin == 0) g_dynamic_q = g_scale;
}
void set_lazy_levels(bool enabled) { g_lazy_levels = enabled; }
void set_probe_every(std::uint32_t frames) { g_probe_every = std::max<std::uint32_t>(1u, frames); }
void set_effect_1x(bool enabled) { g_effect_1x = enabled; }
void set_tight_regions(bool enabled) { g_tight_regions = g_tight_regions || enabled; }
void set_valid_region(bool enabled) { g_valid_region = g_valid_region || enabled; }
void set_only_current_level(bool enabled) { g_only_current_level = g_only_current_level || enabled; }
void set_present_sharpen(bool enabled) { g_present_sharpen = g_present_sharpen || enabled; }
void set_antialias(bool enabled) { g_antialias.store(enabled, std::memory_order_relaxed); }
void set_trilinear(bool enabled) { g_trilinear = enabled; }
void set_antialias_lite(bool lite) { g_antialias_lite = lite; }
void set_car_speed(float mph) { g_car_speed.store(mph, std::memory_order_relaxed); }

void set_filters_suspended(bool suspended) { g_filters_suspended.store(suspended, std::memory_order_relaxed); }
void set_hide_3d(bool hide) { g_hide_3d.store(hide, std::memory_order_relaxed); }

void set_filters(const std::vector<int> &active) {
    {
        std::lock_guard lock(g_filter_mutex);
        if (active == g_filter_request) return;
        g_filter_request = active;
    }
    g_filter_version.fetch_add(1u, std::memory_order_release);
}
void set_postcard_pictures(const std::string &directory) { g_postcard_dir = directory; }
void set_present_size(int width, int height) {
    g_screen_w = width;
    g_screen_h = height;
}
void set_photo(const std::string &path, float x, float y, float width, float height, float angle) {
    std::lock_guard lock(g_filter_mutex);
    g_photo_path = path;
    g_photo_box[0] = x;
    g_photo_box[1] = y;
    g_photo_box[2] = width;
    g_photo_box[3] = height;
    g_photo_box[4] = angle;
}
// The picture of this slot drawn (its file decoded and on screen):
// BONUS 2.0 writes a Polaroid's caption only then (2026-11-13: captions
// showed alone while the pictures were still decoding).
bool picture_ready(int slot) {
    if (slot < 0 || slot >= kPictures) return true;
    std::lock_guard lock(g_filter_mutex);
    const Picture &p = g_pictures[slot];
    return p.path.empty() || p.loaded == p.path;
}

void set_picture(int slot, const std::string &path, float x, float y, float width, float height, float angle) {
    if (slot < 0 || slot >= kPictures) return;
    std::lock_guard lock(g_filter_mutex);
    Picture &p = g_pictures[slot];
    p.path = path;
    // Given in 960x544 pixels (the Bonus menu's), kept in PSP pixels.
    p.box[0] = x * 0.5f;
    p.box[1] = y * 0.5f;
    p.box[2] = width * 0.5f;
    p.box[3] = height * 0.5f;
    p.box[4] = angle;
}
void set_title_logo(const std::string &path, float x, float top, float width) {
    std::lock_guard lock(g_filter_mutex);
    g_logo_path = path;
    g_logo_box[0] = x;
    g_logo_box[1] = top;
    g_logo_box[2] = width;
    g_logo_box[3] = 0.0f;
    g_logo_box[4] = 0.0f;
}
void make_postcards(const std::string &picture, const std::string &directory) {
    g_make_postcards_from = picture;
    g_make_postcards_to = directory;
}
void set_sun_glare(float scale) { g_sun_glare = scale; }
void postcard_photo() { g_snapshot_request.store(true, std::memory_order_relaxed); }
void set_postcard(const std::vector<int> &filters, float x, float y, float width, float height, float angle) {
    {
        std::lock_guard lock(g_filter_mutex);
        g_card_box[0] = x;
        g_card_box[1] = y;
        g_card_box[2] = width;
        g_card_box[3] = height;
        g_card_box[4] = angle;
        if (filters == g_card_request) return;
        g_card_request = filters;
    }
    g_filter_version.fetch_add(1u, std::memory_order_release);
}
void set_thin_foliage(bool enabled, float near_distance, float far_distance) {
    if (!enabled) return;
    g_thin_foliage = true;
    g_thin_near = near_distance;
    g_thin_far = far_distance;
}
void set_offscreen_1x(bool enabled) { g_offscreen_1x = enabled; }
void set_stencil_ab(bool enabled) { g_stencil_ab = enabled; }
void set_gpu_probe(bool enabled) { g_gpu_probe = enabled; }
void set_all_probe(bool enabled) { g_all_probe = g_all_probe || enabled; }
void set_probe_set(int set) { g_probe_set = set; }
// Flush time so far (1 in 16 timed, x16) and batches flushed: the worker
// splits them between the static sub-lists' runs and the others (PERF).
double flush_total_ms() { return g_stats.draw_ms; }
std::uint64_t flush_batches() { return g_stats.batches; }
void set_fragment_mediump(bool enabled) { g_fragment_mediump = enabled; }
void set_merge_cutouts(bool enabled, bool all) {
    g_merge_cutouts = g_merge_cutouts || enabled;
    g_merge_all = g_merge_all || all;
}
void set_reorder_cutouts(bool enabled) { g_reorder_cutouts = g_reorder_cutouts || enabled; }
void set_blend_deferred_cutouts(bool enabled) { g_blend_deferred_cutouts = g_blend_deferred_cutouts || enabled; }
void set_no_trees(bool enabled) { g_no_cutouts = g_no_cutouts || enabled; }
void set_foliage_probe(bool enabled) { g_foliage_probe = g_foliage_probe || enabled; }
void set_cutout_prepass(bool enabled) { g_cutout_prepass = g_cutout_prepass || enabled; }
void set_draw_budget(unsigned budget) { g_draw_budget = budget; }
void set_shader_cache(const std::string &directory) { g_shader_cache = directory; }
void set_gxp_cache(const std::string &directory) { g_gxp_cache = directory; }
void set_filter_shader_cache(const std::string &directory) { g_filter_shader_cache = directory; }
void set_variant_list(const std::string &path) { g_variant_list = path; }
void set_cached_memory(bool cached) { g_cached_memory = cached; }
bool cached_memory() noexcept { return g_cached_memory; }

bool initialize(std::string &error) {
    trace("creating the context");
#if defined(__vita__)
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    pthread_attr_setstacksize(&attributes, 4 * 1024 * 1024);  // the shader compiler wants a large stack
    pthread_t thread;
    const int result = pthread_create(&thread, &attributes, gl_thread_entry, nullptr);
    pthread_attr_destroy(&attributes);
    if (result != 0) {
        error = "pthread_create failed for the GL thread";
        return false;
    }
    pthread_detach(thread);
#else
    std::thread(gl_thread_main).detach();
#endif
    std::unique_lock lock(g_gl.mutex);
    g_gl.cv.wait(lock, [] { return g_gl.ready; });
    if (!g_gl.ok) {
        error = g_gl.error;
        return false;
    }
    trace("ready");
    g_trace_queued = true;
    g_commands.fill(0u);
    return true;
}

void finish() {
    if (!g_frame.ops.empty()) submit_frame();
    {
        std::unique_lock lock(g_gl.mutex);
        g_gl.cv.wait(lock, [] { return g_gl.frames.empty() && !g_gl.busy; });
    }
    flush_traces();
}

// Commands that act even when they repeat the register's current word.
constexpr std::array<bool, 256> kActsWhenRepeated = [] {
    std::array<bool, 256> acts{};
    for (const std::uint32_t op : {0x01u, 0x02u, 0x04u, 0x07u, 0x0Cu, 0x2Au, 0x2Bu, 0x3Au, 0x3Bu, 0x3Cu, 0x3Du, 0x3Eu, 0x3Fu,
                                   0x40u, 0x41u, 0xC4u, 0xEAu})
        acts[op] = true;
    return acts;
}();

// GE bounding box test (BBOX, 0x07): false when every point of the box is
// outside the same side of the view (left, right, top, bottom) or behind the
// camera, so nothing in it can be seen. Not the far plane (the PSP may not
// clip there). Through-mode, skinned and indexed boxes count as visible.
bool bbox_visible(psprecomp::GuestMemory &memory, std::uint32_t count) {
    const std::uint32_t vtype = cmd(0x12u);
    if (count == 0u || (vtype & 0x800000u) != 0u || ((vtype >> 9u) & 3u) != 0u || ((vtype >> 11u) & 3u) != 0u) return true;
    const VertexLayout layout = vertex_layout(vtype);
    const std::uint32_t pos = (vtype >> 7u) & 3u;
    if (pos == 0u) return true;
    const std::uint8_t *raw = memory.raw_pointer(g_vertex_address, static_cast<std::size_t>(count) * layout.stride);
    if (raw == nullptr) return true;
    const float scale = pos == 1u ? 1.0f / 128.0f : pos == 2u ? 1.0f / 32768.0f : 1.0f;
    bool out[5]{true, true, true, true, true};
    for (std::uint32_t i = 0; i < count; ++i) {
        const std::uint8_t *at = raw + static_cast<std::size_t>(i) * layout.stride + layout.pos;
        float p[3];
        for (std::uint32_t k = 0; k < 3u; ++k) {
            if (pos == 1u) p[k] = static_cast<float>(static_cast<std::int8_t>(at[k])) * scale;
            else if (pos == 2u) {
                std::int16_t v;
                std::memcpy(&v, at + k * 2u, 2u);
                p[k] = static_cast<float>(v) * scale;
            } else std::memcpy(&p[k], at + k * 4u, 4u);
        }
        float w[3], e[3], c[4];
        for (int j = 0; j < 3; ++j) w[j] = p[0] * g_world[j] + p[1] * g_world[3 + j] + p[2] * g_world[6 + j] + g_world[9 + j];
        for (int j = 0; j < 3; ++j) e[j] = w[0] * g_view[j] + w[1] * g_view[3 + j] + w[2] * g_view[6 + j] + g_view[9 + j];
        for (int j = 0; j < 4; ++j) c[j] = e[0] * g_projection[j] + e[1] * g_projection[4 + j] + e[2] * g_projection[8 + j] + g_projection[12 + j];
        if (c[0] >= -c[3]) out[0] = false;
        if (c[0] <= c[3]) out[1] = false;
        if (c[1] >= -c[3]) out[2] = false;
        if (c[1] <= c[3]) out[3] = false;
        if (c[3] > 0.0f) out[4] = false;
        if (!out[0] && !out[1] && !out[2] && !out[3] && !out[4]) return true;
    }
    return false;
}

std::uint64_t g_bbox_tests{}, g_bbox_hidden{}, g_bbox_hidden_prims{}, g_bbox_hidden_vertices{};
bool g_bbox_hidden_now{};

// Culling (BJUMP, 0x09): after a BBOX found its box out of view, the GE
// jumps past the object; the commands up to the jump's target (the sub-lists
// called in between included) are followed without drawing: state, pointers
// and snapshot records kept as they are. Drawing resumes at the target, at
// the first run of the list starting just after it (control words are not
// forwarded), or at the end of the job. PC: PSPRECOMP_BURNOUT_NO_CULL.
const bool g_cull = std::getenv("PSPRECOMP_BURNOUT_NO_CULL") == nullptr;
std::uint32_t g_cull_end{};  // guest address drawing resumes at, 0: drawing
bool g_cull_drawing{};       // g_drawing before
std::uint64_t g_bbox_culled_prims{};

void end_cull() {
    if (g_cull_end == 0u) return;
    g_cull_end = 0u;
    g_drawing = g_cull_drawing;
}


void ge_command(psprecomp::GuestMemory &memory, std::uint32_t word, std::uint32_t base, std::uint32_t offset) {
    const std::uint32_t op = word >> 24u;
    // Most of a list re-sends state that is already set: nothing to do.
    if (g_commands[op] == word && !kActsWhenRepeated[op]) return;
    // Sampled phase 14 (15 for PRIMs before decode_prim takes over).
    const std::uint32_t outer_phase = phase;
    phase = op == 0x04u ? 15u : 14u;
    struct RestorePhase {
        std::uint32_t value;
        ~RestorePhase() { phase = value; }
    } restore_phase{outer_phase};
    g_memory = &memory;
    const std::uint32_t data = word & 0x00FFFFFFu;
    // Matrix uploads only end the batch when they change an element: games
    // often reload the matrix that is already there.
    const auto matrix_changes = [&]() {
        const float value = float24(data);
        switch (op) {
        case 0x3Bu: return g_world_cursor < 12u && g_world[g_world_cursor] != value;
        case 0x3Du: return g_view_cursor < 12u && g_view[g_view_cursor] != value;
        case 0x3Fu: return g_projection_cursor < 16u && g_projection[g_projection_cursor] != value;
        case 0x41u: return g_texgen_cursor < 12u && g_texgen[g_texgen_cursor] != value;
        default: return false;
        }
    };
    // (0x12 vertex type: decode_prim ends the batch if the type differs; 0x07/0x09 bounding box test and jump.)
    const bool world_only = (op == 0x3Au || op == 0x3Bu || op == 0x12u || op == 0x07u || op == 0x09u) && g_batch_world && g_batch_count != 0u;
    if (!world_only && !batch_neutral(op) && (matrix_changes() || g_commands[op] != word || op == 0xC4u || op == 0xEAu)) {
#if !defined(__vita__)
        // PSPRECOMP_BURNOUT_FLUSH_STATS: per frame, the commands that end a batch.
        static const bool flush_stats = std::getenv("PSPRECOMP_BURNOUT_FLUSH_STATS") != nullptr;
        if (flush_stats && g_batch_count != 0u && g_drawing) {
            static std::array<std::uint64_t, 256> ended{};
            static std::uint64_t last = 0;
            ++ended[op];
            if (g_stats.frames != last && g_stats.frames % 300u == 0u) {
                last = g_stats.frames;
                std::fprintf(stderr, "[flush] batches ended per frame by:");
                for (std::uint32_t i = 0; i < 256u; ++i)
                    if (ended[i] >= 300u) std::fprintf(stderr, " %02X=%.0f", i, ended[i] / 300.0);
                std::fputc('\n', stderr);
                ended.fill(0u);
            }
        }
#endif
        static const bool merge_stats = std::getenv("PSPRECOMP_BURNOUT_MERGE_STATS") != nullptr;
        if (merge_stats && g_batch_world && g_batch_count != 0u) {
            static std::array<std::uint64_t, 256> by_op{};
            static std::uint64_t n = 0;
            ++by_op[op];
            if (++n % 20000u == 0u) {
                std::string line = "[merge] world batches ended by:";
                for (std::uint32_t i = 0; i < 256u; ++i)
                    if (by_op[i] * 50u >= n) line += " " + std::to_string(i) + "=" + std::to_string(by_op[i] * 100u / n) + "%";
                std::fprintf(stderr, "%s\n", line.c_str());
            }
        }
        flush();
    }
    if (g_commands[op] != word && ((op >= 0x18u && op <= 0x1Bu) || (op >= 0x53u && op <= 0x92u))) g_lighting_dirty = true;
    g_commands[op] = word;
    const auto address = [&]() { return ((base | data) + offset) & 0x0FFFFFFFu; };
    switch (op) {
    case 0x01u: g_vertex_address = address(); break;
    case 0x02u: g_index_address = address(); break;
    case 0x04u:
        ++g_stats.primitives;
        if (g_cull_end != 0u) {
            ++g_bbox_hidden_prims;
            g_bbox_hidden_vertices += data & 0xFFFFu;
        }
        decode_prim(memory, data);
        break;
    case 0x07u: {  // BBOX
        ++g_bbox_tests;
        // A native section is converted whole: each piece starts self-contained
        // at its BBOX, and all are decoded (their visibility is redone per frame).
        if (g_native_recording) native_piece_start();
        g_bbox_hidden_now = !bbox_visible(memory, data & 0xFFFFu);
        if (g_native_recording) g_bbox_hidden_now = false;
        if (g_tpl_recording != nullptr) tpl_note_bbox(data & 0xFFFFu, !g_bbox_hidden_now);
        if (g_bbox_hidden_now) ++g_bbox_hidden;
        static std::uint64_t last_frame = 0;
        if (g_stats.frames != last_frame && g_stats.frames % 300u == 0u) {
            last_frame = g_stats.frames;
            std::fprintf(stderr, "[bbox] per frame: %.0f tests, %.0f out of view; %.0f PRIMs, %.0f vertices not drawn\n",
                         g_bbox_tests / 300.0, g_bbox_hidden / 300.0, g_bbox_hidden_prims / 300.0, g_bbox_hidden_vertices / 300.0);
            g_bbox_tests = g_bbox_hidden = g_bbox_hidden_prims = g_bbox_hidden_vertices = 0u;
        }
        break;
    }
    case 0x2Au: g_bone_cursor = data & 0x7Fu; break;
    case 0x2Bu: if (g_bone_cursor < g_bones.size()) g_bones[g_bone_cursor++] = float24(data); break;
    case 0x3Au:
        g_world_cursor = data & 0xFu;
        if (g_tpl_recording != nullptr) tpl_note_world_write(true);
        break;
    case 0x3Bu: if (g_world_cursor < 12u) g_world[g_world_cursor++] = float24(data); break;
    case 0x3Cu: g_view_cursor = data & 0xFu; break;
    case 0x3Du: if (g_view_cursor < 12u) g_view[g_view_cursor++] = float24(data); break;
    case 0x3Eu: g_projection_cursor = data & 0xFu; break;
    case 0x3Fu: if (g_projection_cursor < 16u) g_projection[g_projection_cursor++] = float24(data); break;
    case 0x40u: g_texgen_cursor = data & 0xFu; break;
    case 0x41u: if (g_texgen_cursor < 12u) g_texgen[g_texgen_cursor++] = float24(data); break;
    case 0xC4u: {  // LOAD_CLUT: the GE copies the palette on chip
        const std::uint32_t clut = (cmd(0xB0u) & 0xFFFFF0u) | ((cmd(0xB1u) << 8u) & 0x0F000000u);
        const std::uint32_t bytes = std::min<std::uint32_t>((data & 0x3Fu) * 32u, 1024u);
#if defined(PERF_COUNTERS)
        static std::uint32_t audit_clut_n = 0u;
        const bool audit_clut_timed = (audit_clut_n++ & 15u) == 0u;
        // (0.0.83-tex2/3 also compared each load with the previous palette and
        // counted palette addresses: ~370 copies of 1 KiB a frame outside the
        // timing, taken out to measure T1 cleanly.)
        const double audit_clut_resumed = audit_clut_timed ? host_now_ms() : 0.0;
#endif
        ++g_tpl_clut_loads;
        const bool cache = g_clut_cache_setting == 1 || (g_clut_cache_setting == 2 && ((g_stats.frames / 300u) & 1u) != 0u);
        const std::uint8_t *p = guest_bytes(memory, clut, bytes, false);
        // A shorter palette leaves the end of the previous one in place (as
        // on the GE): the pending one is copied first then.
        if (g_clut_pending != nullptr && (p == nullptr || !cache || bytes < g_clut_pending->bytes)) clut_now();
        if (cache && p != nullptr && bytes != 0u && static_vertices(clut)) {
            ClutEntry &entry = g_clut_cache[((clut >> 4u) * 2654435761u) >> 23u];
            if (entry.address != clut || (entry.frame != g_stats.frames && !read_cut_now(2)) || entry.bytes != bytes) {
                std::memcpy(entry.data.data(), p, bytes);
                entry.address = clut;
                entry.bytes = bytes;
                entry.hash = fnv(entry.data.data(), bytes, 0xCBF29CE484222325ull ^ bytes);
                entry.frame = g_stats.frames;
            } else {
                TEX_AUDIT(++g_tex_audit.clut_reused;)
            }
            g_clut_pending = &entry;
            g_clut_hash = entry.hash;
            if (g_native_recording) native_note_palette(clut, bytes, true);
        } else {
            if (g_native_recording) native_note_palette(clut, bytes, false);
            if (p != nullptr) std::memcpy(g_clut.data(), p, bytes);
            // The loaded entries only (16-colour palettes are 32-64 bytes): the
            // whole 1 KiB took ~1000 cycles a load on the Vita.
            g_clut_hash = fnv(g_clut.data(), bytes, 0xCBF29CE484222325ull ^ bytes);
        }
        if (bytes != 0u) {
            g_clut_loaded = bytes;
            g_clut_max = std::max(g_clut_max, bytes);
        }
#if defined(PERF_COUNTERS)
        if (audit_clut_timed) g_tex_audit.clut_ms += (host_now_ms() - audit_clut_resumed) * 16.0;
        ++g_tex_audit.clut_loads;
        g_tex_audit.clut_bytes += bytes;
#endif
        break;
    }
    default: break;
    }
}

SnapshotState g_scan;
GuestShadow g_shadow;
const std::uint8_t *g_packet_vertices{};
std::uint32_t g_packet_vertex_bytes{};
std::uint64_t g_shadow_misses{};
std::uint64_t g_shadow_hole_reads{};
bool g_shadow_check{};
std::uint64_t g_shadow_check_reads{}, g_shadow_check_bytes{}, g_shadow_diff_reads{}, g_shadow_diff_bytes{};
void shadow_check(const psprecomp::GuestMemory &memory, std::uint32_t address, const std::uint8_t *copy, std::size_t size) {
    const std::uint8_t *live = memory.raw_pointer(address, size);
    if (live == nullptr) return;
    ++g_shadow_check_reads;
    g_shadow_check_bytes += size;
    std::size_t differ = 0u;
    for (std::size_t i = 0; i < size; ++i) differ += copy[i] != live[i] ? 1u : 0u;
    if (differ != 0u) ++g_shadow_diff_reads, g_shadow_diff_bytes += differ;
}


namespace {

void append(std::vector<std::uint8_t> &arena, const std::uint8_t *bytes, std::uint32_t size) {
    arena.insert(arena.end(), bytes, bytes + size);
}

} // namespace

std::uint32_t snapshot_command(const psprecomp::GuestMemory &memory, std::uint32_t word, std::uint32_t base,
                               std::uint32_t offset, Snapshot &snapshot) {
    std::vector<std::uint8_t> &arena = snapshot.records;
    const std::uint32_t op = word >> 24u;
    const std::uint32_t data = word & 0x00FFFFFFu;
    switch (op) {
    case 0x01u: g_scan.vertex_address = ((base | data) + offset) & 0x0FFFFFFFu; return UINT32_MAX;
    case 0x02u: g_scan.index_address = ((base | data) + offset) & 0x0FFFFFFFu; return UINT32_MAX;
    case 0x12u: g_scan.vtype = data; return UINT32_MAX;
    case 0xB0u: g_scan.clut_low = data; return UINT32_MAX;
    case 0xB1u: g_scan.clut_high = data; return UINT32_MAX;
    case 0x04u: case 0xC4u: break;
    default: return UINT32_MAX;
    }
    if (op == 0x04u) {
        // Static vertices drawn in order need no record (see prim_has_record).
        static std::uint32_t layout_vtype = UINT32_MAX, layout_stride = 0u;
        if (g_scan.vtype != layout_vtype) {
            layout_vtype = g_scan.vtype;
            layout_stride = vertex_layout(g_scan.vtype).stride;
        }
        if (((g_scan.vtype >> 11u) & 3u) == 0u && static_vertices(g_scan.vertex_address)) {
            g_scan.vertex_address += (data & 0xFFFFu) * layout_stride;
            return UINT32_MAX;
        }
    }
    const auto record = static_cast<std::uint32_t>(arena.size());
    SnapshotHeader header;
    header.tag_word = word;
    header.tag_address = op == 0x04u ? (((g_scan.vtype >> 11u) & 3u) != 0u ? g_scan.index_address : g_scan.vertex_address)
                                     : (g_scan.clut_low & 0xFFFFF0u) | ((g_scan.clut_high << 8u) & 0x0F000000u);
    arena.resize(arena.size() + sizeof(header));
    if (op == 0xC4u) {
        emulation_phase = 5u;
        const std::uint32_t clut = (g_scan.clut_low & 0xFFFFF0u) | ((g_scan.clut_high << 8u) & 0x0F000000u);
        const std::uint32_t bytes = std::min<std::uint32_t>((data & 0x3Fu) * 32u, 1024u);
        if (const std::uint8_t *p = shadowed(memory, clut, bytes)) {
            header.index_bytes = bytes;
            // Palettes loaded with the track and cars do not change either.
            if (static_vertices(clut)) header.index_in_guest = 1u;
            else append(arena, p, bytes);
        }
    } else {
        // Same pointer arithmetic as decode_prim.
        const std::uint32_t count = data & 0xFFFFu;
        const std::uint32_t index = (g_scan.vtype >> 11u) & 3u;
        const std::uint32_t stride = vertex_layout(g_scan.vtype).stride;
        std::uint32_t vertex_count = count;
        bool readable = true;
        emulation_phase = 3u;
        if (index != 0u) {
            const std::uint32_t bytes = count * (index == 1u ? 1u : 2u);
            const std::uint8_t *p = shadowed(memory, g_scan.index_address, bytes);
            g_scan.index_address += bytes;
            readable = p != nullptr;
            if (readable) {
                header.index_bytes = bytes;
                append(arena, p, bytes);
                std::uint32_t max_vertex = 0u;
                for (std::uint32_t i = 0; i < count; ++i)
                    max_vertex = std::max<std::uint32_t>(max_vertex, index == 1u ? p[i] : (p[i * 2u] | (p[i * 2u + 1u] << 8u)));
                vertex_count = count == 0u ? 0u : max_vertex + 1u;
            }
        }
        emulation_phase = 4u;
        if (readable) {
            const std::uint32_t bytes = vertex_count * stride;
            if (const std::uint8_t *p = shadowed(memory, g_scan.vertex_address, bytes)) {
                if (header.index_bytes == UINT32_MAX) header.index_bytes = 0u;
                header.vertex_bytes = bytes;
                if (static_vertices(g_scan.vertex_address)) {
                    header.vertex_offset = kInGuestMemory;
                } else if (bytes > (1u << 20u)) {
                    // No real PRIM copies a megabyte; garbage words did, until
                    // the heap ran out (0.0.37: std::bad_alloc).
                    header.vertex_bytes = UINT32_MAX;
                } else {
                    header.vertex_offset = static_cast<std::uint32_t>(snapshot.vertices.size());
                    append(snapshot.vertices, p, bytes);
                }
            }
        }
        if (index == 0u) g_scan.vertex_address += count * stride;
    }
    std::memcpy(&arena[record], &header, sizeof(header));
    emulation_phase = 2u;
    return record;
}

// The most common PRIM (thousands a frame): a list, strip or fan of static
// vertices that follow the batch's in place, in its vertex type. What
// ge_command and decode_prim do for it, without their general machinery;
// false (nothing done) for anything else. PC: PSPRECOMP_BURNOUT_NO_FAST_PRIM.
const bool g_fast_prim = std::getenv("PSPRECOMP_BURNOUT_NO_FAST_PRIM") == nullptr;
std::array<std::uint64_t, 9> g_prim_paths{};  // PC stats
bool fast_prim(psprecomp::GuestMemory &memory, std::uint32_t word) {
    if (!g_fast_prim) return false;
    // Sampled phase 3 (the list loop's phase 10 after).
    struct FastPhase {
        FastPhase() { phase = 3u; }
        ~FastPhase() { phase = 10u; }
    } fast_phase;
    const std::uint32_t vtype = cmd(0x12u);
    const std::uint32_t data = word & 0x00FFFFFFu;
    if (!g_drawing) {
        // Not drawn (culled, or a skipped frame): the vertex pointer follows,
        // as in decode_prim (static unindexed vertices: no snapshot record).
        if (((vtype >> 11u) & 3u) != 0u || !static_vertices(g_vertex_address)) return false;
        static std::uint32_t layout_vtype = UINT32_MAX, layout_stride = 0u;
        if (vtype != layout_vtype) {
            layout_vtype = vtype;
            layout_stride = vertex_layout(vtype).stride;
        }
        g_commands[0x04u] = word;
        ++g_stats.primitives;
        if (g_cull_end != 0u) {
            ++g_bbox_hidden_prims;
            g_bbox_hidden_vertices += data & 0xFFFFu;
        }
        g_vertex_address += (data & 0xFFFFu) * layout_stride;
        return true;
    }
    // Drawn: starting a batch, following it in place, or appended to a
    // batch of copies.
    if (g_thin_foliage || g_merge_cutouts || g_gpu_probe || (vtype & 0x01FE1E00u) != 0u) return false;  // weights, index, morphs, through
    const bool start = g_batch_count == 0u;
    if (start ? !g_batch_runs.empty() : (g_batch_world || vtype != g_batch_vtype)) return false;
    const std::uint32_t primitive = (data >> 16u) & 7u, count = data & 0xFFFFu;
    if (primitive < 3u || primitive > 5u || count < 3u || g_batch_count + count > 65535u) return false;
    if ((cmd(0x50u) & 1u) == 0u && (cmd(0xD3u) & 1u) == 0u) return false;  // flat shading
    if (!static_vertices(g_vertex_address)) return false;
    if (start) {
        // As decode_prim begins a batch.
        g_batch_vtype = vtype;
        g_layout = batch_layout(vtype);
        g_batch_min_alpha = 255u;
        g_batch_world = false;
    }
    // The PSP's layout; the batch's is the same (drawn in place or copied)
    // or converted (copy_vertices).
    static std::uint32_t source_from = UINT32_MAX;
    static VertexLayout source;
    if (source_from != vtype) {
        source_from = vtype;
        source = vertex_layout(vtype);
    }
    const BatchLayout &out = g_layout;
    const bool same = out.same_as_psp;
    const std::uint32_t stride = source.stride;
    const std::uint8_t *raw = memory.raw_pointer(g_vertex_address, static_cast<std::size_t>(count) * stride);
    if (raw == nullptr) return false;
    if (start && same) g_batch_in_place = raw;
    const bool in_place = g_batch_in_place != nullptr;
    if (in_place && raw != g_batch_in_place + static_cast<std::size_t>(g_batch_count) * stride) return false;
    if (!g_keep_discard && (cmd(0x22u) & 1u) != 0u) {
        std::uint32_t lowest = cmd(0x58u) & 0xFFu;
        const std::uint32_t col = (vtype >> 2u) & 7u;
        if (col >= 5u) {
            const std::uint8_t *at = raw + source.col;
            for (std::uint32_t i = 0; i < count && lowest != 0u; ++i, at += stride) {
                std::uint32_t a;
                if (col == 7u) a = at[3];
                else if (col == 6u) a = (at[1] >> 4u) * 17u;
                else a = (at[1] & 0x80u) != 0u ? 255u : 0u;
                lowest = std::min(lowest, a);
            }
        }
        g_batch_min_alpha = std::min(g_batch_min_alpha, lowest);
    }
    g_commands[0x04u] = word;
    ++g_stats.primitives;
    if ((vtype & 0x800000u) == 0u && (cmd(0x17u) & 1u) != 0u) g_stats.lit_vertices += count;
    if ((vtype & 0x00FFFFFFu) == 0x11Du) {
        // gxm90: the effect quads drawn as one list (vertex colour): only
        // the same as the game's strips when the GE does not light them.
        static std::uint64_t fx_draws = 0u, fx_lit = 0u;
        if ((cmd(0x17u) & 1u) != 0u) ++fx_lit;
        if ((++fx_draws & 127u) == 0u)
            std::fprintf(stderr, "[gl] gxm90 effect batches: %llu drawn, %llu lit\n", static_cast<unsigned long long>(fx_draws),
                         static_cast<unsigned long long>(fx_lit));
    }
    g_batch_runs.push_back(g_batch_count);
    g_batch_runs.push_back(count | primitive << 24u);
    g_batch_index_total += (primitive == 3u ? count / 3u : count - 2u) * 3u;
    if (in_place) g_batch_count += count;
    else if (same) std::memcpy(append_vertices(count), raw, static_cast<std::size_t>(count) * stride);
    else copy_vertices(append_vertices(count), raw, count, out, source);
    g_vertex_address += count * stride;
    return true;
}

extern bool g_record_desync;
bool record_matches(const Snapshot &snapshot, const std::uint32_t *records, std::size_t next, std::uint32_t word,
                    std::uint32_t at);

#if !defined(__vita__)
} // namespace burnout::gl
namespace psprecomp { std::uint32_t watch_writer(std::uint32_t address) noexcept; }
namespace burnout::gl {
// Research (2026-11-15, rendu natif étape 1): with PSPRECOMP_WATCH_WRITE_AGG
// and PSPRECOMP_BURNOUT_ATTRIB, every decoded word, PRIM and vertex is counted
// against the game function that wrote it (its return address, from the
// write watch); words outside the watched buffers count against their 1 MiB
// region (static lists: model data). Printed at exit, race frames only
// (after PSPRECOMP_BURNOUT_ATTRIB frames).
struct Attribution {
    std::uint64_t words{}, prims{}, vertices{};
};
struct AttributionTable {
    std::unordered_map<std::uint32_t, Attribution> rows;
    std::array<std::uint64_t, 256> static_ops{}, frame_ops{};  // opcodes of the words in static lists / in the frame's lists
    std::uint64_t frames{};
    ~AttributionTable() {
        if (rows.empty()) return;
        for (int pass = 0; pass < 2; ++pass) {
            const auto &ops = pass == 0 ? static_ops : frame_ops;
            std::fprintf(stderr, "[attrib] opcodes in %s lists (words a frame):", pass == 0 ? "static" : "the frame's");
            for (int o = 0; o < 256; ++o)
                if (ops[o] / std::max<std::uint64_t>(frames, 1u) >= 20u)
                    std::fprintf(stderr, " %02X=%llu", o, static_cast<unsigned long long>(ops[o] / std::max<std::uint64_t>(frames, 1u)));
            std::fprintf(stderr, "\n");
        }
        std::vector<std::pair<std::uint32_t, Attribution>> v(rows.begin(), rows.end());
        std::sort(v.begin(), v.end(), [](const auto &x, const auto &y) { return x.second.words > y.second.words; });
        Attribution total;
        for (const auto &r : v) total.words += r.second.words, total.prims += r.second.prims, total.vertices += r.second.vertices;
        const double f = frames != 0u ? static_cast<double>(frames) : 1.0;
        std::fprintf(stderr, "[attrib] %llu frames: %.0f words, %.0f PRIMs, %.0f vertices a frame\n", static_cast<unsigned long long>(frames),
                     total.words / f, total.prims / f, total.vertices / f);
        for (std::size_t i = 0; i < v.size() && i < 60u; ++i) {
            const std::uint32_t k = v[i].first;
            char name[40];
            if (k & 0x80000000u) std::snprintf(name, sizeof(name), "static %03X00000", k & 0xFFFu);
            else std::snprintf(name, sizeof(name), "ra %08X", k);
            std::fprintf(stderr, "[attrib] %-18s words %8.0f (%5.1f%%) PRIMs %6.1f (%5.1f%%) vertices %8.0f (%5.1f%%)\n", name,
                         v[i].second.words / f, 100.0 * v[i].second.words / total.words, v[i].second.prims / f,
                         total.prims ? 100.0 * v[i].second.prims / total.prims : 0.0, v[i].second.vertices / f,
                         total.vertices ? 100.0 * v[i].second.vertices / total.vertices : 0.0);
        }
    }
};
AttributionTable g_attribution;
const std::uint64_t g_attribution_from = [] {
    const char *v = std::getenv("PSPRECOMP_BURNOUT_ATTRIB");
    return v != nullptr ? std::strtoull(v, nullptr, 10) : ~std::uint64_t{0};
}();
void attribute_words(const std::uint32_t *words, std::uint32_t count, std::uint32_t address) {
    if (g_stats.frames < g_attribution_from) return;
    g_attribution.frames = g_stats.frames - g_attribution_from;
    for (std::uint32_t i = 0; i < count; ++i) {
        const std::uint32_t at = address + i * 4u;
        std::uint32_t key = psprecomp::watch_writer(at);
        if (key == 0u) key = 0x80000000u | ((at >> 20u) & 0xFFFu);
        Attribution &row = g_attribution.rows[key];
        ++row.words;
        ++((key & 0x80000000u) ? g_attribution.static_ops : g_attribution.frame_ops)[words[i] >> 24u];
        if ((words[i] >> 24u) == 0x04u) {
            ++row.prims;
            row.vertices += words[i] & 0xFFFFu;
        }
    }
}
#endif
void car_record_draw(psprecomp::GuestMemory &memory, std::uint32_t tag);  // native car records (below)
void ge_run(psprecomp::GuestMemory &memory, const std::uint32_t *words, std::uint32_t count, std::uint32_t base,
            std::uint32_t offset, std::uint32_t address, const Snapshot &snapshot, const std::uint32_t *records,
            std::size_t &next_record) {
#if !defined(__vita__)
    static const bool op_stats = std::getenv("PSPRECOMP_BURNOUT_OP_STATS") != nullptr;
    static std::array<std::uint64_t, 256> seen{}, called{};
    static std::uint64_t last_frame = 0u, runs = 0u;
    ++runs;
    if (op_stats && g_stats.frames != last_frame && g_stats.frames % 300u == 0u) {
        last_frame = g_stats.frames;
        std::uint64_t total = 0u, total_called = 0u;
        for (int o = 0; o < 256; ++o) total += seen[o], total_called += called[o];
        std::fprintf(stderr, "[ops] frame %llu: %llu words/frame in %llu runs, %llu to ge_command:", static_cast<unsigned long long>(g_stats.frames),
                     static_cast<unsigned long long>(total / 300u), static_cast<unsigned long long>(runs / 300u),
                     static_cast<unsigned long long>(total_called / 300u));
        runs = 0u;
        for (int o = 0; o < 256; ++o)
            if (seen[o] / 300u >= 200u)
                std::fprintf(stderr, " %02X=%llu/%llu", o, static_cast<unsigned long long>(seen[o] / 300u),
                             static_cast<unsigned long long>(called[o] / 300u));
        std::fprintf(stderr, "\n");
        seen.fill(0u);
        called.fill(0u);
    }
#endif
#if !defined(__vita__)
    if (g_attribution_from != ~std::uint64_t{0} && address != 0u) attribute_words(words, count, address);
#endif
    phase = 10u;  // the loop itself
    if (g_cull_end != 0u && address >= g_cull_end && address <= g_cull_end + 64u) end_cull();
    for (std::uint32_t i = 0; i < count; ++i) {
        const std::uint32_t word = words[i];
        const std::uint32_t op = word >> 24u;
        if (g_cull_end != 0u && address + i * 4u == g_cull_end) end_cull();
        if (op == 0x00u && (word & 0x00FFFFFFu) == kCarMarker) {
            g_car_trust = true;
            ++g_car_markers;
            continue;
        }
        if (op == 0x00u && (word & 0x00F00000u) == kCarRecordTag) {
            car_record_draw(memory, word);
            continue;
        }
        if (op == 0x09u) {  // BJUMP
            g_commands[op] = word;
            if (g_cull && g_bbox_hidden_now && address != 0u && g_cull_end == 0u) {
                const std::uint32_t target = ((base | (word & 0x00FFFFFFu)) + offset) & 0x0FFFFFFCu;
                // Forward, in the same list (the object's draws are in the
                // sub-lists it calls before the target).
                if (target > address + i * 4u && target - address < 0x10000u) {
                    g_memory = &memory;
                    g_cull_drawing = g_drawing;
                    if (g_drawing) flush();
                    g_drawing = false;
                    g_cull_end = target;
                }
            }
            continue;
        }
#if !defined(__vita__)
        if (op_stats) {
            ++seen[op];
            if (op == 0xC4u || op == 0x04u || g_commands[op] != word || kActsWhenRepeated[op]) ++called[op];
        }
#endif
        // Matrix data, the most frequent words (bones ~9k, world ~6k a frame),
        // without the general path: what ge_command does for them.
        if (op == 0x2Bu) {
            g_commands[op] = word;
            if (g_bone_cursor < g_bones.size()) g_bones[g_bone_cursor++] = float24(word & 0x00FFFFFFu);
            continue;
        }
        if (op == 0x3Bu) {
            if (g_tpl_recording != nullptr) tpl_note_world_write(false);
            const float value = float24(word & 0x00FFFFFFu);
            if (!(g_batch_world && g_batch_count != 0u) &&
                ((g_world_cursor < 12u && g_world[g_world_cursor] != value) || g_commands[op] != word)) {
                g_memory = &memory;
                flush();
            }
            g_commands[op] = word;
            if (g_world_cursor < 12u) g_world[g_world_cursor++] = value;
            continue;
        }
        if (op == 0x04u && fast_prim(memory, word)) {
#if !defined(__vita__)
            ++g_prim_paths[0];
#endif
            continue;
        }
#if !defined(__vita__)
        if (op == 0x04u) {
            // Why the fast path was not taken (PSPRECOMP_BURNOUT_PRIM_PATHS).
            const std::uint32_t vt = cmd(0x12u);
            const std::uint32_t why = !g_drawing ? 1u : prim_has_record() ? 2u : g_batch_in_place == nullptr ? 3u
                : vt != g_batch_vtype ? 4u : (vt & 0x01FE1E00u) != 0u ? 5u : ((word >> 16u) & 7u) < 3u || ((word >> 16u) & 7u) > 5u ? 6u
                : ((cmd(0x50u) & 1u) == 0u && (cmd(0xD3u) & 1u) == 0u) ? 7u : 8u;
            ++g_prim_paths[why];
            static const bool show = std::getenv("PSPRECOMP_BURNOUT_PRIM_PATHS") != nullptr;
            static std::uint64_t last = 0;
            if (show && g_stats.frames != last && g_stats.frames % 300u == 0u) {
                last = g_stats.frames;
                std::fprintf(stderr, "[prim] per frame: fast %.0f, not drawn %.0f, recorded %.0f, batch start %.0f, other vtype %.0f, weights/index/through %.0f, prim kind %.0f, flat %.0f, other %.0f",
                             g_prim_paths[0] / 300.0, g_prim_paths[1] / 300.0, g_prim_paths[2] / 300.0, g_prim_paths[3] / 300.0,
                             g_prim_paths[4] / 300.0, g_prim_paths[5] / 300.0, g_prim_paths[6] / 300.0, g_prim_paths[7] / 300.0, g_prim_paths[8] / 300.0);
                std::fputc('\n', stderr);
                g_prim_paths.fill(0u);
            }
        }
#endif
        if (op == 0xC4u || (op == 0x04u && prim_has_record())) {
            if (!record_matches(snapshot, records, next_record, word, address != 0u ? address + i * 4u : 0u)) {
                // Out of step with the scan: nothing more of this list is
                // drawn (its records would be someone else's).
                if (g_drawing) flush();
                g_drawing = false;
                g_record_desync = true;
                continue;
            }
            use_snapshot(&snapshot, records[next_record++]);
            ge_command(memory, word, base, offset);
            use_snapshot(nullptr, 0u);
        } else if (g_commands[op] != word || kActsWhenRepeated[op]) {
            // Repeated state (most of a list) is dropped here, without a call.
            ge_command(memory, word, base, offset);
        }
    }
    if (g_cull_end != 0u && address != 0u && address + count * 4u == g_cull_end) end_cull();  // a target at the run's end
    phase = 0u;
}

void end_culling() { end_cull(); }

std::size_t g_record_count{};
bool g_record_desync{};
std::uint64_t g_record_desyncs{};
std::atomic<bool> g_any_desync{false};
bool records_desynced() noexcept { return g_any_desync.load(std::memory_order_relaxed); }
void set_record_count(std::size_t count) {
    g_record_count = count;
    g_record_desync = false;
}

// The record the scan made for this command, and the worker's state agrees
// with what the scan saw (0.0.34/0.0.35 on the Vita: draws went wrong, then a
// crash reading vertices through a record that was not this PRIM's).
bool record_matches(const Snapshot &snapshot, const std::uint32_t *records, std::size_t next, std::uint32_t word,
                    std::uint32_t at) {
    if (g_record_desync) return false;
    const char *why = nullptr;
    SnapshotHeader header;
    std::uint32_t mine = 0u;
    if (next >= g_record_count) {
        why = "no record left";
    } else if (records[next] + sizeof(header) > snapshot.records.size()) {
        why = "record outside the snapshot";
    } else {
        std::memcpy(&header, snapshot.records.data() + records[next], sizeof(header));
        const std::uint32_t op = word >> 24u;
        mine = op == 0x04u ? (((cmd(0x12u) >> 11u) & 3u) != 0u ? g_index_address : g_vertex_address)
                           : (cmd(0xB0u) & 0xFFFFF0u) | ((cmd(0xB1u) << 8u) & 0x0F000000u);
        if (header.tag_word != word) why = "other command";
        else if (header.tag_address != mine) why = "other address";
    }
    if (why == nullptr) return true;
    g_any_desync.store(true, std::memory_order_relaxed);
    if (g_record_desyncs++ < 20u) {
        char line[256];
        std::snprintf(line, sizeof(line),
                      "record desync (%s) frame %llu at %08X: word %08X addr %08X, record %u of %u: word %08X addr %08X",
                      why, static_cast<unsigned long long>(g_stats.frames), at, word, mine, static_cast<unsigned>(next),
                      static_cast<unsigned>(g_record_count), header.tag_word, header.tag_address);
        trace(line);
    }
    return false;
}

bool prim_has_record() noexcept {
    return ((cmd(0x12u) >> 11u) & 3u) != 0u || !static_vertices(g_vertex_address);
}

void use_snapshot(const Snapshot *snapshot, std::uint32_t record) {
    g_snapshot = snapshot != nullptr ? snapshot->records.data() + record : nullptr;
    g_snapshot_vertices = snapshot != nullptr ? snapshot->vertices.data() : nullptr;
}

// ---------------------------------------------------------------- static sub-list templates
namespace {
//
// Rendu natif, étape 2 (2026-11-15). Burnout draws its scenery and cars by
// CALLing display lists stored with the models (static memory): ~64 % of the
// words, ~94 % of the PRIMs decoded a race frame, ~18 ms of the decode
// thread's ~24 on the Vita (Airport pursuit, 0.0.83-tex10). Their words never
// change; what they draw only depends on the state they are called with and
// on the camera. A template is the decode of one such run from one entry
// state: the ops and data it recorded, the camera-dependent pieces to redo
// (the world x view and projection uniforms, the bounding box tests), the
// textures it bound and the decoder state it left. A later call of the run
// from the same entry state appends the ops, redoes those pieces and sets
// that state, without decoding a word.
//
// Safety: the entry fingerprint holds everything the decode reads but the
// camera; a template is only replayed after two later decodes of the same
// run from the same fingerprint recorded exactly the same ops and data (the
// camera-dependent matrices aside) and left the same state; one in 64 replays
// is decoded again and compared. Anything unusual while recording (another
// target, a texture upload, 2D, deferred or held draws, a culling jump out of
// the run, a scene region change, a record desync...) makes the run's
// template for that state unusable. PC: PSPRECOMP_BURNOUT_TEMPLATES=0 off,
// =ab alternates per 300-frame report; Vita: ux0:data/burnout/no_templates.txt,
// templates_ab.txt.

struct TemplateBbox {
    std::uint32_t vtype{}, vertex_address{}, count{};
    float world[12]{};
    bool visible{};
};
struct TemplateMatrix {
    std::uint32_t data_offset{};  // template-relative
    GLint location{};
    float world[12]{};
    bool batch_world{};
};
struct TemplateTexture {
    std::uint64_t key{};
    GLuint name{};
    Texture *texture{};             // valid while no texture was evicted since
    std::uint64_t evicted_seen{};   // g_textures_evicted then
    GLint sampling[4]{};
};
// What the decode of a run leaves behind (and what a replay sets).
struct TemplateExit {
    std::array<float, 12> world{}, texgen{};
    bool world_written{}, texgen_written{};  // the run changed them (else they are the caller's)
    std::uint32_t world_cursor{}, texgen_cursor{}, bone_cursor{};
    std::uint32_t vertex_address{}, index_address{};
    std::uint64_t clut_hash{};
    std::uint32_t clut_loaded{}, clut_max{};
    const ClutEntry *clut_pending{};
    bool clut_written{};  // the run loaded a palette (else the caller's stays)
    GlState state{};
    std::vector<std::pair<std::uint32_t, CachedUniform>> uniforms;  // slots it changed (record/compare only, cleared once verified)
    // The same, packed for the replay: slot, count, hash, then count floats.
    std::vector<std::uint32_t> packed_uniforms;
    MatrixMemo memo{};
    std::uint32_t matrix_writes_delta{};
    bool memo_current{};  // last_writes == g_matrix_writes at the end
    bool lighting_dirty{}, lighting_has_color{};
    std::uint32_t texture_min_alpha{};
    bool texture_foliage{}, draw_is_cutout{}, prepass_eligible{}, bbox_hidden_now{};
    float texture_clear{};
    BatchLayout layout{};
    std::uint32_t batch_vtype{}, batch_min_alpha{};
    bool depth_written{};
    bool depth_written_before{};  // the scene had written depth before the run (then nothing to set)
    // gxm106 (EntryPseudo bits): what the run's words neither read nor write, left as the caller has it.
    std::uint32_t pass{};
};
struct StaticTemplate {
    std::uint64_t fingerprint{};
    // Hashes of the state classes it reads (0: does not read them).
    bool uses_lighting{}, uses_texgen{}, uses_world{};
    std::uint64_t lighting_hash{}, texgen_hash{}, world_hash{};
    std::vector<std::pair<std::uint8_t, std::uint32_t>> command_writes;  // registers the run changed
    std::vector<std::uint32_t> ops;
    std::vector<std::uint8_t> data;
    std::vector<std::uint32_t> data_args;  // indices in ops of words holding data offsets
    std::vector<TemplateMatrix> matrices;
    std::vector<TemplateBbox> bboxes;
    std::vector<TemplateTexture> textures;
    TemplateExit exit;
    std::uint32_t records{};
    std::uint64_t batches{}, vertices{}, draws_3d{};
    std::uint32_t verified{}, replays{};
    std::uint64_t last_used{};
};
struct TemplateRecording {
    bool rejected{};
    const char *why{};
    bool uses_lighting{}, uses_texgen{}, uses_world{};
    int world_words{-1};  // 0x3B words since a 0x3A 0 in the run (-1: none)
    // tex108: the run wrote the whole world once; from then on every world it
    // uses comes from its own words, even while it starts writing it again
    // (a flush before the next 0x3B then saw 1 word and took the world for
    // the caller's: sections whose caller's world moves were decoded every frame).
    bool world_complete{};
    std::size_t data_begin{};
    std::vector<TemplateMatrix> matrices;
    std::vector<TemplateBbox> bboxes;
    std::vector<TemplateTexture> textures;
};
struct TemplateSlot {
    std::vector<StaticTemplate> variants;
    std::uint32_t failures{};
};
std::unordered_map<std::uint64_t, TemplateSlot> g_templates_by_run;
// Direct-mapped memo in front of the map (its lookups cost ~6 us on the Vita).
struct TemplateMemo {
    std::uint64_t run{};
    TemplateSlot *slot{};
};
std::array<TemplateMemo, 4096> g_template_memo{};
TemplateSlot &template_slot(std::uint64_t run) {
    TemplateMemo &m = g_template_memo[(run ^ (run >> 21u) ^ (run >> 43u)) & 4095u];
    if (m.slot != nullptr && m.run == run) return *m.slot;
    TemplateSlot &slot = g_templates_by_run[run];
    m = {run, &slot};
    return slot;
}
std::size_t g_template_bytes{};
struct TemplateStats {
    std::uint64_t runs{}, replays{}, recorded{}, verified{}, mismatches{}, rejected{}, bbox_misses{}, texture_misses{}, words_replayed{};
    double replay_ms{};
    // 1 run in 16 timed (x16): fingerprint, lookup and culling, textures, append, exit state.
    double t_fingerprint{}, t_lookup{}, t_textures{}, t_append{}, t_exit{}, t_record{};
    std::uint64_t bytes_appended{};
    std::array<std::uint64_t, 16> why{};
};
TemplateStats g_tpl_stats;
const char *const kTemplateWhy[16]{"op", "blob", "target sampled", "cull out of run", "scene", "deferred/held", "sun",
                                   "desync", "camera written", "in-place outside guest", "drawing off", "other", "", "", "", ""};

// Off by default since 0.0.83-tex15 (2026-11-15): on the Vita a replay cost
// ~23-25 us against ~29 us for decoding the run (memory-bound both ways),
// no gain on the frame. ux0:data/burnout/templates.txt (PC:
// PSPRECOMP_BURNOUT_TEMPLATES=1) turns them on, templates_ab.txt alternates.
int templates_setting() {
#if defined(__vita__)
    if (std::FILE *f = std::fopen("ux0:data/burnout/templates_ab.txt", "rb")) { std::fclose(f); return 2; }
    if (std::FILE *f = std::fopen("ux0:data/burnout/templates.txt", "rb")) { std::fclose(f); return 1; }
    return 0;
#else
    const char *v = std::getenv("PSPRECOMP_BURNOUT_TEMPLATES");
    if (v == nullptr) return 0;
    if (std::strcmp(v, "ab") == 0) return 2;
    return *v == '0' ? 0 : 1;
#endif
}
const int g_templates_setting = templates_setting();

inline void tpl_prefetch(const void *p) {
#if defined(_MSC_VER)
    _mm_prefetch(static_cast<const char *>(p), _MM_HINT_T0);
#else
    __builtin_prefetch(p);
#endif
}

const char *g_tpl_last_why{};
void tpl_reject(const char *why, int code) {
    if (g_tpl_recording == nullptr || g_tpl_recording->rejected) return;
    g_tpl_last_why = why;
    g_tpl_recording->rejected = true;
    g_tpl_recording->why = why;
    ++g_tpl_stats.why[static_cast<std::size_t>(code) & 15u];
}

void tpl_note_matrix(GLint location, std::uint32_t data_offset) {
    TemplateRecording &r = *g_tpl_recording;
    if (location != kWorldView && location != kProjection) return;
    TemplateMatrix m;
    m.data_offset = data_offset;
    m.location = location;
    std::memcpy(m.world, g_world.data(), sizeof(m.world));
    m.batch_world = g_batch_world;
    r.matrices.push_back(m);
}

void tpl_note_texture(std::uint64_t key, const GLint *sampling, bool target) {
    if (target) {
        tpl_reject("target sampled", 2);
        return;
    }
    TemplateTexture t;
    t.key = key;
    const auto it = g_textures.find(key);
    t.name = it != g_textures.end() ? it->second.name : 0u;
    t.texture = it != g_textures.end() ? &it->second : nullptr;
    t.evicted_seen = g_textures_evicted;
    std::memcpy(t.sampling, sampling, sizeof(t.sampling));
    g_tpl_recording->textures.push_back(t);
}

// tex108: Vita no_world_complete.txt off; PC PSPRECOMP_BURNOUT_WORLD_COMPLETE=0
// off. No alternating mode: two decodes of a section on either side of a
// switch differ (uses_world), each switch then counts a failure against every
// section, and after three they are left to the decode for good (Vita A/B
// run: native plays 9 -> 0 a frame, image 23.7 -> 29 ms).
int world_complete_setting() {
#if defined(__vita__)
    if (std::FILE *f = std::fopen("ux0:data/burnout/no_world_complete.txt", "rb")) { std::fclose(f); return 0; }
    return 1;
#else
    const char *v = std::getenv("PSPRECOMP_BURNOUT_WORLD_COMPLETE");
    return v == nullptr ? 1 : std::atoi(v);
#endif
}
const int g_world_complete_setting = world_complete_setting();
bool world_complete_on() { return g_world_complete_setting != 0; }
void tpl_note_use(int what) {
    TemplateRecording &r = *g_tpl_recording;
    if (what == 0) r.uses_lighting = true;
    if (what == 1) r.uses_texgen = true;
    if (what == 2 && r.world_words < 12 && (!r.world_complete || !world_complete_on())) r.uses_world = true;
}

void tpl_note_world_write(bool start) {
    TemplateRecording &r = *g_tpl_recording;
    if (start) r.world_words = g_world_cursor == 0u ? 0 : -1;
    else if (r.world_words >= 0 && ++r.world_words >= 12) r.world_complete = true;
}

void tpl_note_bbox(std::uint32_t count, bool visible) {
    tpl_note_use(2);
    TemplateBbox b;
    b.vtype = cmd(0x12u);
    b.vertex_address = g_vertex_address;
    b.count = count;
    std::memcpy(b.world, g_world.data(), sizeof(b.world));
    b.visible = visible;
    g_tpl_recording->bboxes.push_back(b);
}

// Words of each op (its arguments), and which of them are data offsets.
int op_arity(std::uint32_t op) {
    switch (static_cast<Op>(op)) {
    case Op::Enable: case Op::Disable: case Op::BlendEquation: case Op::DepthFunc: case Op::DepthMask: case Op::FrontFace:
    case Op::StencilMask: case Op::UseProgram: case Op::BindTexture: case Op::Prepass:
        return 1;
    case Op::BlendFunc: case Op::ColorMask: case Op::Viewport: case Op::TexParameter: case Op::UniformMatrix:
        return 2;
    case Op::StencilFunc: case Op::StencilOp: case Op::Uniform4:
        return 3;
    case Op::Scissor:
        return 4;
    case Op::Draw:
        return 9;
    default:
        return -1;  // not allowed in a template
    }
}

std::uint64_t fnv_words(const void *p, std::size_t bytes, std::uint64_t seed) {
    return fnv(static_cast<const std::uint8_t *>(p), bytes, seed);
}

// Registers no draw reads (their effect is elsewhere: addresses, matrices'
// arrays, palettes, transfers, mip levels, list control), left out of the
// fingerprint; the run's own writes to them are applied on a replay.
constexpr std::array<bool, 256> kTemplateIgnored = [] {
    std::array<bool, 256> v{};
    for (std::uint32_t op : {0x00u, 0x01u, 0x02u, 0x04u, 0x07u, 0x08u, 0x09u, 0x0Au, 0x0Bu, 0x0Cu, 0x0Eu, 0x0Fu, 0x10u, 0x13u,
                             0x14u, 0x2Au, 0x2Bu, 0x3Au, 0x3Bu, 0x3Cu, 0x3Du, 0x3Eu, 0x3Fu, 0x40u, 0x41u, 0x9Cu, 0x9Du, 0xC4u})
        v[op] = true;
    for (std::uint32_t op = 0xA1u; op <= 0xA7u; ++op) v[op] = true;
    for (std::uint32_t op = 0xA9u; op <= 0xAFu; ++op) v[op] = true;
    for (std::uint32_t op = 0xB2u; op <= 0xB7u; ++op) v[op] = true;
    for (std::uint32_t op = 0xEAu; op <= 0xEEu; ++op) v[op] = true;
    return v;
}();
// Light types, positions, directions, attenuations, spots and colours: only
// lit draws (and shade mapping) read them.
constexpr std::array<bool, 256> kLightRegister = [] {
    std::array<bool, 256> v{};
    for (std::uint32_t op = 0x5Fu; op <= 0x9Au; ++op) v[op] = true;
    return v;
}();
// The registers the fingerprint reads (neither ignored nor lights).
struct RegisterList {
    std::array<std::uint8_t, 256> ops{};
    std::size_t count{};
};
constexpr RegisterList kFingerprintRegisters = [] {
    RegisterList list{};
    for (std::uint32_t op = 0; op < 256u; ++op)
        if (!kTemplateIgnored[op] && !kLightRegister[op]) list.ops[list.count++] = static_cast<std::uint8_t>(op);
    return list;
}();
std::uint64_t lighting_hash() {
    const std::uint32_t flags = (g_lighting_dirty ? 1u : 0u) | (g_lighting_has_color ? 2u : 0u);
    std::uint64_t h = fnv_words(g_commands.data() + 0x5Fu, (0x9Bu - 0x5Fu) * 4u, 0x11u ^ flags);
    for (const std::uint32_t slot : {static_cast<std::uint32_t>(kLighting), static_cast<std::uint32_t>(kShade)})
        h = (h ^ g_uniform_hashes[slot] ^ slot) * 0x100000001B3ull;
    return h | 1u;
}
std::uint64_t texgen_hash() {
    std::uint64_t h = fnv_words(g_texgen.data(), 48u, 0x22u);
    h = (h ^ g_uniform_hashes[kTexMatrix]) * 0x100000001B3ull;
    return h | 1u;
}
std::uint64_t world_hash() { return fnv_words(g_world.data(), 48u, 0x33u) | 1u; }

// gxm106: what a section's words read of the state at its entry before they
// write it. The decode runs every word of a section in order (a hidden
// piece's words still run, with drawing off), so a register the words write
// before their first draw cannot matter at the entry: left out of the
// fingerprint, a section is not converted anew (3 frames decoded whole)
// each time another section or object is drawn before it. What the words
// neither read nor write passes through (TemplateExit::pass). Vita
// no_entry_mask.txt, PC PSPRECOMP_BURNOUT_ENTRY_MASK=0: off.
enum EntryPseudo : std::uint32_t {
    kEntryWorldCursor = 1u, kEntryTexgenCursor = 2u, kEntryBoneCursor = 4u, kEntryVertexAddress = 8u, kEntryIndexAddress = 16u,
    kEntryClut = 32u, kEntryBbox = 64u
};
struct EntryNeeds {
    std::array<bool, 256> needed{}, written{};  // registers: read before written; written anywhere
    std::array<bool, 256> executed{};  // every command the words hold (the decode keeps each one's last word)
    std::uint32_t pseudo_needed{}, pseudo_written{};
    std::vector<std::uint8_t> registers;  // the fingerprint's registers that are needed
    std::uint32_t first_draw{~0u}, words{}, calls{};
};
EntryNeeds entry_needs(const StaticSegment *segments, std::size_t segment_count) {
    EntryNeeds n;
    bool all_read = false;
    const auto read_reg = [&](std::uint32_t op) { if (!n.written[op]) n.needed[op] = true; };
    const auto read_pseudo = [&](std::uint32_t bit) { if ((n.pseudo_written & bit) == 0u) n.pseudo_needed |= bit; };
    const auto read_all = [&] {
        if (all_read) return;
        all_read = true;
        for (std::uint32_t op = 0; op < 256u; ++op) read_reg(op);
        // A draw reads no matrix cursor (only the matrix data words do).
        n.pseudo_needed |= ~n.pseudo_written & (kEntryVertexAddress | kEntryIndexAddress | kEntryClut | kEntryBbox);
        n.first_draw = n.words;
    };
    for (std::size_t k = 0; k < segment_count; ++k)
        for (std::uint32_t i = 0; i < segments[k].count; ++i, ++n.words) {
            const std::uint32_t word = segments[k].words[i], op = word >> 24u;
            if (op != 0x00u || (word & 0x00FFFFFFu) == 0u) n.executed[op] = true;
            switch (op) {
            case 0x00u: if ((word & 0x00FFFFFFu) != 0u) read_all(); break;  // car markers and records
            case 0x04u: case 0x05u: case 0x06u: read_all(); break;
            case 0x0Au: ++n.calls; read_all(); break;
            case 0xEAu: read_all(); break;
            case 0x01u: n.pseudo_written |= kEntryVertexAddress; break;
            case 0x02u: n.pseudo_written |= kEntryIndexAddress; break;
            case 0x07u:
                read_reg(0x12u);
                read_pseudo(kEntryVertexAddress);
                n.pseudo_written |= kEntryBbox;
                break;
            case 0x09u: read_pseudo(kEntryBbox); break;
            case 0x2Au: n.pseudo_written |= kEntryBoneCursor; break;
            case 0x2Bu: read_pseudo(kEntryBoneCursor); break;
            case 0x3Au: n.pseudo_written |= kEntryWorldCursor; break;
            case 0x3Bu: read_pseudo(kEntryWorldCursor); break;
            case 0x40u: n.pseudo_written |= kEntryTexgenCursor; break;
            case 0x41u: read_pseudo(kEntryTexgenCursor); break;
            case 0xC4u:
                read_reg(0xB0u);
                read_reg(0xB1u);
                n.pseudo_written |= kEntryClut;
                break;
            case 0x08u: case 0x0Bu: case 0x0Cu: case 0x0Eu: case 0x0Fu: break;
            default: n.written[op] = true; break;
            }
        }
    for (std::size_t k = 0; k < kFingerprintRegisters.count; ++k)
        if (n.needed[kFingerprintRegisters.ops[k]]) n.registers.push_back(kFingerprintRegisters.ops[k]);
    return n;
}

const bool g_entry_mask = [] {
#if defined(__vita__)
    std::FILE *f = std::fopen("ux0:data/burnout/no_entry_mask.txt", "rb");
    if (f != nullptr) std::fclose(f);
    return f == nullptr;
#else
    const char *e = std::getenv("PSPRECOMP_BURNOUT_ENTRY_MASK");
    return e == nullptr || e[0] != '0';
#endif
}();

// gxm106 (measure): what the fingerprint read, kept per track section, to
// name what changed when a section already converted needs a new variant
// (all the sections in view at once: 3 frames decoded whole, the bursts of
// 35-50 ms frames in races). Vita variant_why.txt, PC PSPRECOMP_BURNOUT_VARIANT_WHY.
struct FpTrace {
    std::array<std::uint32_t, 256> commands{};
    std::uint32_t small[24]{};
    std::uint64_t clut{};
    GlState state{};
    std::array<std::uint64_t, kSlotCount> uniforms{};
    std::uint64_t lighting{}, texgen{}, world{};
    bool have{};
};
FpTrace *g_fp_trace{};
const bool g_variant_why = [] {
#if defined(__vita__)
    std::FILE *f = std::fopen("ux0:data/burnout/variant_why.txt", "rb");
    if (f != nullptr) std::fclose(f);
    return f != nullptr;
#else
    return std::getenv("PSPRECOMP_BURNOUT_VARIANT_WHY") != nullptr;
#endif
}();

// Everything the decode of a static run reads, but the camera (view,
// projection) and the three matrix uniforms (forced anew at the run's start).
std::uint64_t template_fingerprint(std::uint64_t run, const EntryNeeds *needs = nullptr) {
#if !defined(__vita__)
    // PSPRECOMP_BURNOUT_TPL_DEBUG: which part changes between two frames for the first run seen.
    static const bool debug = std::getenv("PSPRECOMP_BURNOUT_TPL_DEBUG") != nullptr;
    static std::uint64_t watched = 0u, last_frame = 0u;
    static std::array<std::uint32_t, 256> last_commands{};
    static std::array<std::uint64_t, 8> last_parts{};
    if (debug && (watched == 0u || watched == run) && g_stats.frames != last_frame && g_stats.frames > 900u) {
        watched = run;
        last_frame = g_stats.frames;
        std::array<std::uint64_t, 8> parts{fnv_words(g_world.data(), 48u, 1u), fnv_words(g_texgen.data(), 48u, 1u),
                                          fnv_words(&g_state, sizeof(g_state), 1u), g_clut_hash,
                                          (static_cast<std::uint64_t>(g_vertex_address) << 32u) | g_index_address,
                                          static_cast<std::uint64_t>(g_scene.framebuffer) | (g_scene.full ? 1ull << 40u : 0u),
                                          static_cast<std::uint64_t>(g_lighting_dirty) | (static_cast<std::uint64_t>(g_texture_min_alpha) << 8u) |
                                              (static_cast<std::uint64_t>(g_bbox_hidden_now) << 20u),
                                          0u};
        for (std::uint32_t slot = 0; slot < kSlotCount; ++slot)
            if (slot != kWorld && slot != kWorldView && slot != kProjection && g_uniforms[slot].count != 0u)
                parts[7] ^= fnv_words(g_uniforms[slot].values.data(), g_uniforms[slot].count * 4u, slot + 1u);
        std::string changed;
        for (int k = 0; k < 256; ++k)
            if (last_commands[k] != g_commands[k]) {
                char b[16];
                std::snprintf(b, sizeof(b), " c%02X", k);
                changed += b;
            }
        const char *names[8]{"world", "texgen", "glstate", "clut", "addresses", "scene", "misc", "uniforms"};
        for (int k = 0; k < 8; ++k)
            if (parts[k] != last_parts[k]) {
                changed += " ";
                changed += names[k];
            }
        if (g_stats.frames > 902u) {
            std::string slots;
            for (std::uint32_t slot = 0; slot < kSlotCount; ++slot) {
                static std::array<std::uint64_t, kSlotCount> last_slot{};
                const std::uint64_t v = g_uniforms[slot].count ? fnv_words(g_uniforms[slot].values.data(), g_uniforms[slot].count * 4u, 1u) : 0u;
                if (v != last_slot[slot]) slots += std::string(" ") + kSlotNames[slot];
                last_slot[slot] = v;
            }
            std::fprintf(stderr, "[tpl] frame %llu run %016llx changed:%s | slots:%s\n", static_cast<unsigned long long>(g_stats.frames),
                         static_cast<unsigned long long>(run), changed.c_str(), slots.c_str());
        }
        last_commands = g_commands;
        last_parts = parts;
    }
#endif
    std::uint32_t a = static_cast<std::uint32_t>(run), b = static_cast<std::uint32_t>(run >> 32u);
    if (needs != nullptr) {
        // Only the registers the section reads before it writes them.
        for (const std::uint8_t op : needs->registers) {
            a = (a ^ g_commands[op]) * 0x01000193u;
            b = (b ^ a) * 0x85EBCA6Bu;
        }
    } else {
        for (std::size_t k = 0; k + 1u < kFingerprintRegisters.count; k += 2u) {
            a = (a ^ g_commands[kFingerprintRegisters.ops[k]]) * 0x01000193u;
            b = (b ^ g_commands[kFingerprintRegisters.ops[k + 1u]]) * 0x85EBCA6Bu;
        }
        if (kFingerprintRegisters.count & 1u) a = (a ^ g_commands[kFingerprintRegisters.ops[kFingerprintRegisters.count - 1u]]) * 0x01000193u;
    }
    std::uint64_t h = (static_cast<std::uint64_t>(a) << 32u) | b;
    // The framebuffer alternates between two from one frame to the next: only
    // whether the draw target is the bound one counts.
    GlState state = g_state;
    state.framebuffer = 0u;
    const bool bound = g_state.framebuffer == render_target(target_key(cmd(0x9Cu)), cmd(0x9Du) & 0x7FCu).framebuffer;
    std::uint32_t small[24]{g_world_cursor, g_texgen_cursor, g_bone_cursor, g_vertex_address, g_index_address,
                            g_clut_loaded, g_clut_max, bound ? 1u : 0u, 0u,
                            g_texture_min_alpha, g_texture_foliage ? 1u : 0u, std::bit_cast<std::uint32_t>(g_texture_clear),
                            g_drawing ? 1u : 0u, g_bbox_hidden_now ? 1u : 0u, 0u, g_scene.full ? 1u : 0u,
                            g_scene.op_index == SIZE_MAX ? 1u : 0u, g_hide_3d.load(std::memory_order_relaxed) ? 1u : 0u,
                            g_no_cutouts ? 1u : 0u, static_cast<std::uint32_t>(g_dynamic_q), static_cast<std::uint32_t>(g_scale),
                            static_cast<std::uint32_t>(g_skipped_cutouts.size()), g_tight_regions ? 1u : 0u, 0u};
    if (g_tight_regions && g_scene.op_index != SIZE_MAX) {
        const auto it = g_depth_carry.find(g_scene.framebuffer);
        if (it != g_depth_carry.end()) small[23] = (it->second.written ? 1u : 0u) | (it->second.loading ? 2u : 0u) |
                                                   (it->second.prev_op == SIZE_MAX ? 4u : 0u);
    }
    std::uint64_t clut_hash = g_clut_hash;
    if (needs != nullptr) {
        const std::uint32_t free = ~needs->pseudo_needed;
        if (free & kEntryWorldCursor) small[0] = 0u;
        if (free & kEntryTexgenCursor) small[1] = 0u;
        if (free & kEntryBoneCursor) small[2] = 0u;
        if (free & kEntryVertexAddress) small[3] = 0u;
        if (free & kEntryIndexAddress) small[4] = 0u;
        if (free & kEntryClut) small[5] = 0u, clut_hash = 0u;
        if (free & kEntryBbox) small[13] = 0u;
    }
    if (g_fp_trace != nullptr) {
        FpTrace &t = *g_fp_trace;
        t.commands = g_commands;
        std::memcpy(t.small, small, sizeof(small));
        t.clut = clut_hash;
        t.state = state;
        for (std::uint32_t slot = 0; slot < kSlotCount; ++slot) t.uniforms[slot] = g_uniform_hashes[slot];
        t.lighting = lighting_hash();
        t.texgen = texgen_hash();
        t.world = world_hash();
        t.have = true;
    }
    h = fnv_words(small, sizeof(small), h);
    h = fnv_words(&clut_hash, sizeof(clut_hash), h);
    h = fnv_words(&state, sizeof(state), h);
    for (std::uint32_t slot = 0; slot < kSlotCount; ++slot) {
        if (slot == kWorld || slot == kWorldView || slot == kProjection || slot == kLighting || slot == kShade || slot == kTexMatrix) continue;
        h = (h ^ g_uniform_hashes[slot] ^ slot) * 0x100000001B3ull;
    }
    return h;
}

// The three matrix uniforms are sent anew at a static run's first draw
// (record and replay alike), so a template never depends on what the draw
// before it left there.
void template_forget_matrices() {
    g_uniforms[kWorld].count = 0u;
    g_uniforms[kWorldView].count = 0u;
    g_uniforms[kProjection].count = 0u;
    g_matrix_memo.have_last = false;
}

struct SlotMark {
    std::uint32_t count{};
    std::uint64_t hash{};
};
void capture_exit(TemplateExit &e, const std::array<SlotMark, kSlotCount> &before, std::uint32_t matrix_writes_before,
                  const std::array<float, 12> &world_before, const std::array<float, 12> &texgen_before,
                  std::uint64_t clut_loads_before, bool depth_before) {
    std::memcpy(e.world.data(), g_world.data(), sizeof(float) * 12u);
    std::memcpy(e.texgen.data(), g_texgen.data(), sizeof(float) * 12u);
    e.world_written = std::memcmp(world_before.data(), g_world.data(), sizeof(float) * 12u) != 0;
    e.texgen_written = std::memcmp(texgen_before.data(), g_texgen.data(), sizeof(float) * 12u) != 0;
    e.world_cursor = g_world_cursor;
    e.texgen_cursor = g_texgen_cursor;
    e.bone_cursor = g_bone_cursor;
    e.vertex_address = g_vertex_address;
    e.index_address = g_index_address;
    e.clut_hash = g_clut_hash;
    e.clut_loaded = g_clut_loaded;
    e.clut_max = g_clut_max;
    e.clut_pending = g_clut_pending;
    e.clut_written = clut_loads_before != g_tpl_clut_loads;
    e.state = g_state;
    e.uniforms.clear();
    for (std::uint32_t slot = 0; slot < kSlotCount; ++slot) {
        const SlotMark &a = before[slot];
        const CachedUniform &b = g_uniforms[slot];
        if (a.count != b.count || (b.count != 0u && a.hash != b.hash)) e.uniforms.push_back({slot, b});
    }
    e.packed_uniforms.clear();
    for (const auto &[slot, value] : e.uniforms) {
        e.packed_uniforms.push_back(slot);
        e.packed_uniforms.push_back(value.count);
        e.packed_uniforms.push_back(static_cast<std::uint32_t>(value.hash));
        e.packed_uniforms.push_back(static_cast<std::uint32_t>(value.hash >> 32u));
        if (slot == kWorldView || slot == kProjection) continue;  // from the camera at the replay
        const auto *bits = reinterpret_cast<const std::uint32_t *>(value.values.data());
        e.packed_uniforms.insert(e.packed_uniforms.end(), bits, bits + value.count);
    }
    e.memo = g_matrix_memo;
    e.matrix_writes_delta = g_matrix_writes - matrix_writes_before;
    e.memo_current = g_matrix_memo.last_writes == g_matrix_writes;
    e.lighting_dirty = g_lighting_dirty;
    e.lighting_has_color = g_lighting_has_color;
    e.texture_min_alpha = g_texture_min_alpha;
    e.texture_foliage = g_texture_foliage;
    e.texture_clear = g_texture_clear;
    e.draw_is_cutout = g_draw_is_cutout;
    e.prepass_eligible = g_prepass_eligible;
    e.bbox_hidden_now = g_bbox_hidden_now;
    e.layout = g_layout;
    e.batch_vtype = g_batch_vtype;
    e.batch_min_alpha = g_batch_min_alpha;
    e.depth_written = false;
    if (g_tight_regions && g_scene.op_index != SIZE_MAX) {
        const auto it = g_depth_carry.find(g_scene.framebuffer);
        if (it != g_depth_carry.end()) e.depth_written = it->second.written;
    }
    e.depth_written_before = depth_before;
}

bool same_exit(const TemplateExit &a, const TemplateExit &b) {
    GlState sa = a.state, sb = b.state;
    sa.framebuffer = sb.framebuffer = 0u;
    if (a.world_written != b.world_written || a.texgen_written != b.texgen_written || a.pass != b.pass) return false;
    if ((a.world_written && a.world != b.world) || (a.texgen_written && a.texgen != b.texgen)) return false;
    if (a.world_cursor != b.world_cursor ||
        a.texgen_cursor != b.texgen_cursor || a.bone_cursor != b.bone_cursor || a.vertex_address != b.vertex_address ||
        a.index_address != b.index_address || a.clut_written != b.clut_written ||
        (a.clut_written && (a.clut_hash != b.clut_hash || a.clut_loaded != b.clut_loaded || a.clut_pending != b.clut_pending)) ||
        a.clut_max != b.clut_max ||
        std::memcmp(&sa, &sb, sizeof(GlState)) != 0 || a.uniforms.size() != b.uniforms.size() ||
        a.matrix_writes_delta != b.matrix_writes_delta || a.memo_current != b.memo_current ||
        a.lighting_dirty != b.lighting_dirty || a.lighting_has_color != b.lighting_has_color ||
        a.texture_min_alpha != b.texture_min_alpha || a.texture_foliage != b.texture_foliage ||
        a.draw_is_cutout != b.draw_is_cutout || a.prepass_eligible != b.prepass_eligible ||
        a.bbox_hidden_now != b.bbox_hidden_now || a.batch_vtype != b.batch_vtype || a.batch_min_alpha != b.batch_min_alpha ||
        a.depth_written != b.depth_written || std::bit_cast<std::uint32_t>(a.texture_clear) != std::bit_cast<std::uint32_t>(b.texture_clear))
        return false;
    for (std::size_t i = 0; i < a.uniforms.size(); ++i) {
        const auto &x = a.uniforms[i], &y = b.uniforms[i];
        if (x.first != y.first || x.second.count != y.second.count) return false;
        // The camera's matrices differ from one frame to the next.
        if (x.first == kWorldView || x.first == kProjection) continue;
        if (std::memcmp(x.second.values.data(), y.second.values.data(), x.second.count * sizeof(float)) != 0) return false;
    }
    return std::memcmp(&a.layout, &b.layout, sizeof(BatchLayout)) == 0;
}

void apply_exit(const StaticTemplate &t) {
    const TemplateExit &e = t.exit;
    for (const auto &[op, word] : t.command_writes) g_commands[op] = word;
    if (e.world_written) std::memcpy(g_world.data(), e.world.data(), sizeof(float) * 12u);
    if (e.texgen_written) std::memcpy(g_texgen.data(), e.texgen.data(), sizeof(float) * 12u);
    if ((e.pass & 1u) == 0u) g_world_cursor = e.world_cursor;
    if ((e.pass & 2u) == 0u) g_texgen_cursor = e.texgen_cursor;
    if ((e.pass & 4u) == 0u) g_bone_cursor = e.bone_cursor;
    if ((e.pass & 8u) == 0u) g_vertex_address = e.vertex_address;
    if ((e.pass & 16u) == 0u) g_index_address = e.index_address;
    if (e.clut_written) {
        // Only an upload reads the palette's bytes, and none is in a template:
        // the pending entry is switched without filling g_clut first.
        if (e.clut_pending != nullptr) g_clut_pending = e.clut_pending;
        else if (e.clut_pending != g_clut_pending) {
            clut_now();
            g_clut_pending = nullptr;
        }
        g_clut_hash = e.clut_hash;
        g_clut_loaded = e.clut_loaded;
    }
    g_clut_max = std::max(g_clut_max, e.clut_max);
    const GLuint framebuffer = g_state.framebuffer;
    g_state = e.state;
    g_state.framebuffer = framebuffer;  // the one bound now (the frame's buffer alternates)
    for (std::size_t at = 0; at < e.packed_uniforms.size();) {
        const std::uint32_t slot = e.packed_uniforms[at], count = e.packed_uniforms[at + 1u];
        CachedUniform &u = g_uniforms[slot];
        u.count = count;
        u.hash = e.packed_uniforms[at + 2u] | (static_cast<std::uint64_t>(e.packed_uniforms[at + 3u]) << 32u);
        g_uniform_hashes[slot] = u.hash;
        at += 4u;
        if (slot == kWorldView || slot == kProjection) continue;  // set by the replay from the camera
        std::memcpy(u.values.data(), e.packed_uniforms.data() + at, count * sizeof(float));
        at += count;
    }
    g_matrix_writes += e.matrix_writes_delta;
    g_matrix_memo.last_batch_world = e.memo.last_batch_world;
    g_matrix_memo.have_last = e.memo.have_last;
    std::memcpy(g_matrix_memo.last_world, e.memo.last_world, sizeof(e.memo.last_world));
    std::memcpy(g_matrix_memo.last_view, g_view.data(), sizeof(g_matrix_memo.last_view));
    std::memcpy(g_matrix_memo.last_projection, g_projection.data(), sizeof(g_matrix_memo.last_projection));
    g_matrix_memo.last_writes = e.memo_current ? g_matrix_writes : g_matrix_writes - 1u;
    g_lighting_dirty = e.lighting_dirty;
    g_lighting_has_color = e.lighting_has_color;
    g_texture_min_alpha = e.texture_min_alpha;
    g_texture_foliage = e.texture_foliage;
    g_texture_clear = e.texture_clear;
    g_draw_is_cutout = e.draw_is_cutout;
    g_prepass_eligible = e.prepass_eligible;
    if ((e.pass & 64u) == 0u) g_bbox_hidden_now = e.bbox_hidden_now;
    g_layout = e.layout;
    g_batch_vtype = e.batch_vtype;
    g_batch_min_alpha = e.batch_min_alpha;
    if (e.depth_written && !e.depth_written_before && g_tight_regions && g_scene.op_index != SIZE_MAX)
        g_depth_carry[g_scene.framebuffer].written = true;
}

// World x view, as upload_matrices computes it.
void camera_matrices(const TemplateMatrix &m, float *out) {
    if (m.location == kProjection) {
        std::memcpy(out, g_projection.data(), 16u * sizeof(float));
        return;
    }
    float world[16]{}, view[16]{};
    static constexpr float kIdentity[12]{1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f};
    const float *world_rows = m.batch_world ? kIdentity : m.world;
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 3; ++c) {
            world[r * 4 + c] = world_rows[r * 3 + c];
            view[r * 4 + c] = g_view[r * 3 + c];
        }
    world[15] = view[15] = 1.0f;
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c) {
            float sum = 0.0f;
            for (int k = 0; k < 4; ++k) sum += world[r * 4 + k] * view[k * 4 + c];
            out[r * 4 + c] = sum;
        }
}

// Appends a template's ops and data to the frame, its data offsets moved and
// its camera matrices computed for this frame.
void append_template(const StaticTemplate &t) {
    std::vector<std::uint8_t> &data = g_frame.data;
    static constexpr std::uint8_t kPadding[8]{};
    data.insert(data.end(), kPadding, kPadding + ((8u - (data.size() & 7u)) & 7u));
    const auto base = static_cast<std::uint32_t>(data.size());
    data.insert(data.end(), t.data.begin(), t.data.end());
    for (const TemplateMatrix &m : t.matrices) {
        float values[16];
        camera_matrices(m, values);
        std::memcpy(data.data() + base + m.data_offset, values, sizeof(values));
        if (m.location == kWorldView || m.location == kProjection) {
            g_uniforms[m.location].count = 16u;
            std::memcpy(g_uniforms[m.location].values.data(), values, sizeof(values));
        }
    }
    std::vector<std::uint32_t> &ops = g_frame.ops;
    const std::size_t first = ops.size();
    ops.insert(ops.end(), t.ops.begin(), t.ops.end());
    for (const std::uint32_t at : t.data_args) ops[first + at] += base;
}

bool in_guest_memory(std::uintptr_t pointer) {
    const std::uint8_t *low = g_memory->raw_pointer(0x08000000u, 4u);
    if (low == nullptr) return false;
    const auto start = reinterpret_cast<std::uintptr_t>(low);
    return pointer >= start && pointer < start + 0x02000000u;
}

// Checks the ops recorded since `ops_begin` and copies them into `t`.
bool take_ops(StaticTemplate &t, std::size_t ops_begin, std::size_t data_begin) {
    const std::vector<std::uint32_t> &ops = g_frame.ops;
    std::size_t i = ops_begin;
    t.ops.assign(ops.begin() + static_cast<std::ptrdiff_t>(ops_begin), ops.end());
    t.data_args.clear();
    // Data offsets become relative to the template's data (8-byte aligned:
    // the frame's data was padded to 8 before the run).
    const auto relative = [&](std::size_t at) {
        t.ops[at - ops_begin] -= static_cast<std::uint32_t>(data_begin);
        t.data_args.push_back(static_cast<std::uint32_t>(at - ops_begin));
    };
    while (i < ops.size()) {
        const int n = op_arity(ops[i]);
        if (n < 0 || i + 1u + static_cast<std::size_t>(n) > ops.size()) {
            tpl_reject("op", 0);
            return false;
        }
        const Op kind = static_cast<Op>(ops[i]);
        if (kind == Op::Uniform4) relative(i + 3u);
        if (kind == Op::UniformMatrix) relative(i + 2u);
        if (kind == Op::Draw) {
            if (ops[i + 1u] == 0u || ops[i + 1u] == 4u) {  // in-place vertices: their pointer must be guest memory
                std::uintptr_t pointer;
                std::memcpy(&pointer, g_frame.data.data() + ops[i + 2u], sizeof(pointer));
                if (!in_guest_memory(pointer)) {
                    tpl_reject("in-place outside guest", 9);
                    return false;
                }
            }
            relative(i + 2u);
            relative(i + 5u);
            relative(i + 6u);
            relative(i + 8u);
        }
        i += 1u + static_cast<std::size_t>(n);
    }
    t.data.assign(g_frame.data.begin() + static_cast<std::ptrdiff_t>(data_begin), g_frame.data.end());
    for (TemplateMatrix &m : t.matrices) m.data_offset -= static_cast<std::uint32_t>(data_begin);
    return true;
}

// Same ops and data, the camera matrices' payloads aside.
bool same_template(const StaticTemplate &a, const StaticTemplate &b) {
    if (a.ops != b.ops || a.data.size() != b.data.size() || a.records != b.records || a.matrices.size() != b.matrices.size() ||
        a.bboxes.size() != b.bboxes.size() || a.textures.size() != b.textures.size())
        return false;
    std::size_t from = 0u;
    for (std::size_t k = 0; k < a.matrices.size(); ++k) {
        if (a.matrices[k].data_offset != b.matrices[k].data_offset || a.matrices[k].location != b.matrices[k].location ||
            std::memcmp(a.matrices[k].world, b.matrices[k].world, sizeof(a.matrices[k].world)) != 0 ||
            a.matrices[k].batch_world != b.matrices[k].batch_world)
            return false;
        // The camera matrices' payloads differ: compare around them (in order).
        const std::size_t at = a.matrices[k].data_offset;
        if (at < from) return false;
        if (std::memcmp(a.data.data() + from, b.data.data() + from, at - from) != 0) return false;
        from = at + 64u;
    }
    if (from < a.data.size() && std::memcmp(a.data.data() + from, b.data.data() + from, a.data.size() - from) != 0) return false;
    for (std::size_t k = 0; k < a.bboxes.size(); ++k)
        if (a.bboxes[k].vertex_address != b.bboxes[k].vertex_address || a.bboxes[k].count != b.bboxes[k].count ||
            a.bboxes[k].vtype != b.bboxes[k].vtype || a.bboxes[k].visible != b.bboxes[k].visible)
            return false;
    for (std::size_t k = 0; k < a.textures.size(); ++k)
        if (a.textures[k].key != b.textures[k].key || std::memcmp(a.textures[k].sampling, b.textures[k].sampling, sizeof(a.textures[k].sampling)) != 0)
            return false;
    if (a.command_writes != b.command_writes || a.uses_lighting != b.uses_lighting || a.uses_texgen != b.uses_texgen ||
        a.uses_world != b.uses_world)
        return false;
    return same_exit(a.exit, b.exit);
}

// PC diagnostic (PSPRECOMP_BURNOUT_TPL_WHY): why two decodes differ.
std::string template_difference(const StaticTemplate &a, const StaticTemplate &b) {
    char buf[200];
    if (a.ops != b.ops) {
        std::size_t i = 0;
        while (i < a.ops.size() && i < b.ops.size() && a.ops[i] == b.ops[i]) ++i;
        // gxm118: no %zu (newlib prints "zu" and shifts the arguments); the op the word belongs to.
        std::size_t owner = 0u;
        for (std::size_t o = 0; o < a.ops.size() && o <= i;) {
            const int n = op_arity(a.ops[o]);
            if (n < 0) break;
            owner = o;
            o += 1u + static_cast<std::size_t>(n);
        }
        std::snprintf(buf, sizeof(buf), "ops (%u vs %u words, first diff at %u: %08X vs %08X, in op %u arg %u)", static_cast<unsigned>(a.ops.size()),
                      static_cast<unsigned>(b.ops.size()), static_cast<unsigned>(i), i < a.ops.size() ? a.ops[i] : 0u, i < b.ops.size() ? b.ops[i] : 0u,
                      owner < a.ops.size() ? a.ops[owner] : 0u, static_cast<unsigned>(i - owner));
        return buf;
    }
    if (a.data.size() != b.data.size()) return "data size";
    if (a.records != b.records) return "records";
    if (a.matrices.size() != b.matrices.size()) return "matrix count";
    for (std::size_t k = 0; k < a.matrices.size(); ++k)
        if (std::memcmp(a.matrices[k].world, b.matrices[k].world, sizeof(a.matrices[k].world)) != 0) return "matrix world";
    std::vector<std::uint8_t> x = a.data, y = b.data;
    for (std::size_t k = 0; k < a.matrices.size(); ++k) {
        std::memset(x.data() + a.matrices[k].data_offset, 0, 64u);
        std::memset(y.data() + b.matrices[k].data_offset, 0, 64u);
    }
    if (x != y) {
        std::size_t i = 0;
        while (i < x.size() && x[i] == y[i]) ++i;
        // Which op's payload holds byte i.
        std::string owner = "?";
        for (std::size_t o = 0; o < a.ops.size();) {
            const int n = op_arity(a.ops[o]);
            if (n < 0) break;
            for (const std::uint32_t at : a.data_args)
                if (at > o && at <= o + static_cast<std::size_t>(n) && a.ops[at] <= i) {
                    char w[48];
                    std::snprintf(w, sizeof(w), "op %u arg %u", a.ops[o], static_cast<unsigned>(at - o));
                    owner = w;
                }
            o += 1u + static_cast<std::size_t>(n);
        }
        std::snprintf(buf, sizeof(buf), "data byte %u of %u (last data op before it: %s)", static_cast<unsigned>(i), static_cast<unsigned>(x.size()), owner.c_str());
        return buf;
    }
    if (a.command_writes != b.command_writes) {
        std::string w = "command writes:";
        for (const auto &[op, word] : a.command_writes) {
            bool same = false;
            for (const auto &q : b.command_writes) same = same || (q.first == op && q.second == word);
            if (!same) {
                char c[24];
                std::snprintf(c, sizeof(c), " %02X=%06X", op, word & 0xFFFFFFu);
                w += c;
            }
        }
        return w;
    }
    const TemplateExit &e = a.exit, &f = b.exit;
    if (e.world_written != f.world_written || (e.world_written && e.world != f.world)) return "exit world";
    if (e.vertex_address != f.vertex_address || e.index_address != f.index_address) return "exit addresses";
    if (e.clut_written != f.clut_written || (e.clut_written && (e.clut_hash != f.clut_hash || e.clut_pending != f.clut_pending)))
        return "exit clut";
    if (e.uniforms.size() != f.uniforms.size()) return "exit uniform count";
    for (std::size_t k = 0; k < e.uniforms.size(); ++k)
        if (e.uniforms[k].first != f.uniforms[k].first ||
            (e.uniforms[k].first != kWorldView && e.uniforms[k].first != kProjection &&
             std::memcmp(e.uniforms[k].second.values.data(), f.uniforms[k].second.values.data(), e.uniforms[k].second.count * 4u) != 0))
            return std::string("exit uniform ") + kSlotNames[e.uniforms[k].first];
    if (e.matrix_writes_delta != f.matrix_writes_delta || e.memo_current != f.memo_current) return "exit matrix memo";
    if (std::memcmp(&e.layout, &f.layout, sizeof(BatchLayout)) != 0) return "exit layout";
    if (a.bboxes.size() != b.bboxes.size()) return "bbox count";
    if (a.textures.size() != b.textures.size()) return "texture count";
    if (e.texgen_written != f.texgen_written || (e.texgen_written && e.texgen != f.texgen)) return "exit texgen";
    if (e.world_cursor != f.world_cursor || e.texgen_cursor != f.texgen_cursor || e.bone_cursor != f.bone_cursor) return "exit cursors";
    if (e.clut_loaded != f.clut_loaded || e.clut_max != f.clut_max) return "exit clut sizes";
    {
        GlState sa = e.state, sb = f.state;
        sa.framebuffer = sb.framebuffer = 0u;
        if (std::memcmp(&sa, &sb, sizeof(GlState)) != 0) {
            if (sa.texture != sb.texture) return "exit gl texture";
            if (sa.program != sb.program) return "exit gl program";
            return "exit gl other";
        }
    }
    if (e.lighting_dirty != f.lighting_dirty || e.lighting_has_color != f.lighting_has_color) return "exit lighting flags";
    if (e.texture_min_alpha != f.texture_min_alpha || e.texture_foliage != f.texture_foliage) return "exit texture globals";
    if (e.draw_is_cutout != f.draw_is_cutout || e.prepass_eligible != f.prepass_eligible) return "exit cutout flags";
    if (e.bbox_hidden_now != f.bbox_hidden_now) return "exit bbox flag";
    if (e.batch_vtype != f.batch_vtype || e.batch_min_alpha != f.batch_min_alpha) return "exit batch vtype/min alpha";
    if (e.depth_written != f.depth_written) return "exit depth written";
    return "exit misc";
}

// Bounding box results for this frame's camera, as the template saw them.
bool same_culling(psprecomp::GuestMemory &memory, const StaticTemplate &t) {
    if (t.bboxes.empty()) return true;
    std::array<float, 12> world_saved;
    std::memcpy(world_saved.data(), g_world.data(), sizeof(float) * 12u);
    const std::uint32_t vtype_saved = g_commands[0x12u], vaddr_saved = g_vertex_address;
    bool same = true;
    for (const TemplateBbox &b : t.bboxes) {
        std::memcpy(g_world.data(), b.world, sizeof(b.world));
        g_commands[0x12u] = b.vtype;
        g_vertex_address = b.vertex_address;
        if (bbox_visible(memory, b.count) != b.visible) {
            same = false;
            break;
        }
    }
    std::memcpy(g_world.data(), world_saved.data(), sizeof(float) * 12u);
    g_commands[0x12u] = vtype_saved;
    g_vertex_address = vaddr_saved;
    return same;
}

// The textures it binds are still there, unchanged, with the sampling it set.
bool textures_ready(StaticTemplate &t) {
    for (TemplateTexture &x : t.textures) {
        if (x.texture == nullptr || x.evicted_seen != g_textures_evicted) {
            const auto it = g_textures.find(x.key);
            if (it == g_textures.end()) return false;
            x.texture = &it->second;
            x.evicted_seen = g_textures_evicted;
        }
        const Texture &texture = *x.texture;
        if (texture.name == 0u || texture.name != x.name || texture.stale || texture.pack_pending != nullptr) return false;
    }
    for (const TemplateTexture &x : t.textures) {
        x.texture->last_frame = g_stats.frames;
        std::memcpy(x.texture->sampling, x.sampling, sizeof(x.sampling));
    }
    return true;
}

// Decodes the run normally, recording it as a template. False when it does
// not qualify (then `t` is meaningless).
bool record_template(psprecomp::GuestMemory &memory, const StaticSegment *segments, std::size_t segment_count,
                     const Snapshot &snapshot, const std::uint32_t *records, std::size_t &next_record, StaticTemplate &t) {
    TemplateRecording recording;
    // Data starts 8-aligned (record_data pads the same way).
    std::vector<std::uint8_t> &data = g_frame.data;
    static constexpr std::uint8_t kPadding[8]{};
    data.insert(data.end(), kPadding, kPadding + ((8u - (data.size() & 7u)) & 7u));
    const std::size_t ops_begin = g_frame.ops.size(), data_begin = data.size(), blobs_begin = g_frame.blobs.size();
    const std::size_t next_begin = next_record;
    std::array<SlotMark, kSlotCount> uniforms_before;
    for (std::uint32_t slot = 0; slot < kSlotCount; ++slot) uniforms_before[slot] = {g_uniforms[slot].count, g_uniforms[slot].hash};
    const std::uint32_t matrix_writes_before = g_matrix_writes;
    std::array<float, 12> view_before;
    std::array<float, 16> projection_before;
    std::memcpy(view_before.data(), g_view.data(), sizeof(view_before));
    std::memcpy(projection_before.data(), g_projection.data(), sizeof(projection_before));
    const GLuint scene_fb = g_scene.framebuffer;
    const std::size_t scene_op = g_scene.op_index;
    const bool scene_full = g_scene.full;
    const std::uint64_t reloads = g_depth_reloads;
    const bool sun_valid = g_sun_box.valid;
    const std::uint64_t batches = g_stats.batches, vertices = g_stats.vertices, draws_3d = g_frame_3d_draws;
    const std::uint64_t entry_lighting = lighting_hash(), entry_texgen = texgen_hash(), entry_world = world_hash();
    static std::array<std::uint32_t, 256> commands_before;
    commands_before = g_commands;
    const std::uint64_t clut_loads_before = g_tpl_clut_loads;
    bool depth_before = false;
    if (g_tight_regions && g_scene.op_index != SIZE_MAX) {
        const auto it = g_depth_carry.find(g_scene.framebuffer);
        depth_before = it != g_depth_carry.end() && it->second.written;
    }
    std::array<float, 12> world_before, texgen_before;
    std::memcpy(world_before.data(), g_world.data(), sizeof(float) * 12u);
    std::memcpy(texgen_before.data(), g_texgen.data(), sizeof(float) * 12u);
    g_tpl_recording = &recording;
    for (std::size_t k = 0; k < segment_count; ++k) {
        const StaticSegment &g = segments[k];
        ge_run(memory, g.words, g.count, g.base, g.offset, g.address, snapshot, records, next_record);
    }
    flush();
    g_tpl_recording = nullptr;
    if (g_cull_end != 0u) tpl_reject("cull out of run", 3);
    if (!g_drawing) tpl_reject("drawing off", 10);
    if (g_frame.blobs.size() != blobs_begin) tpl_reject("blob", 1);
    if (g_scene.framebuffer != scene_fb || g_scene.op_index != scene_op || g_scene.full != scene_full || g_depth_reloads != reloads)
        tpl_reject("scene", 4);
    if (g_recording_deferred || !g_deferred_ops.empty() || !g_held.empty()) tpl_reject("deferred/held", 5);
    if (g_sun_box.valid != sun_valid) tpl_reject("sun", 6);
    if (g_record_desync) tpl_reject("desync", 7);
    if (std::memcmp(view_before.data(), g_view.data(), sizeof(view_before)) != 0 ||
        std::memcmp(projection_before.data(), g_projection.data(), sizeof(projection_before)) != 0)
        tpl_reject("camera written", 8);
    if (recording.rejected) return false;
    t.uses_lighting = recording.uses_lighting;
    t.uses_texgen = recording.uses_texgen;
    t.uses_world = recording.uses_world;
    t.lighting_hash = t.uses_lighting ? entry_lighting : 0u;
    t.texgen_hash = t.uses_texgen ? entry_texgen : 0u;
    t.world_hash = t.uses_world ? entry_world : 0u;
    t.command_writes.clear();
    for (std::uint32_t op = 0; op < 256u; ++op)
        if (g_commands[op] != commands_before[op]) t.command_writes.push_back({static_cast<std::uint8_t>(op), g_commands[op]});
    t.matrices = std::move(recording.matrices);
    t.bboxes = std::move(recording.bboxes);
    t.textures = std::move(recording.textures);
    if (!take_ops(t, ops_begin, data_begin)) return false;
    capture_exit(t.exit, uniforms_before, matrix_writes_before, world_before, texgen_before, clut_loads_before, depth_before);
    t.records = static_cast<std::uint32_t>(next_record - next_begin);
    t.batches = g_stats.batches - batches;
    t.vertices = g_stats.vertices - vertices;
    t.draws_3d = g_frame_3d_draws - draws_3d;
    return true;
}


// ---------------------------------------------------------------- native track sections
//
// Rendu natif, étape 3 (2026-11-15, PERF_LOG). The track is drawn by
// passe_piste (0x08A352E8): 17 sections, each CALLs lists stored with the
// level (0x096/0x097 MiB: ~62 % of the words, ~76 % of the vertices decoded
// a race frame). Such a list is a run of pieces: world matrix, BBOX + BJUMP,
// texture and palette, fixed states, vertices, triangle strips.
//
// A section is converted once into a NativeChunk: the GL ops of all its
// pieces (each piece self-contained: GL state and uniforms sent again at its
// BBOX), the camera-dependent matrices to compute, the boxes, textures and
// palettes it uses, and the decoder state it leaves. Each later call from the
// same entry state (fingerprint, the GL state and uniforms being forgotten at
// the start in both cases) records one PlayNative op: the GL thread runs the
// chunk's own ops in place, skipping the pieces whose box is out of view this
// frame and computing world x view from this frame's camera. No copy, no
// decode, no per-piece key.
//
// Safety: a chunk plays only after two conversions gave the same result; one
// play in 64 converts again and compares. Every texture is probed and every
// palette hashed each frame as the decoder does (no sampling); any change
// falls back to the decode. The list words are compared whole by the front
// end at each call (ge_cached_call). PC: PSPRECOMP_BURNOUT_NATIVE_TRACK=1
// (=ab alternates per 300-frame report); Vita: ux0:data/burnout/native_track.txt,
// native_track_ab.txt; on by default (no_native_track.txt: off).

int native_track_setting() {
#if defined(__vita__)
    if (std::FILE *f = std::fopen("ux0:data/burnout/native_track_ab.txt", "rb")) { std::fclose(f); return 2; }
    // On by default since 0.0.83-tex31 (tex21-tex25: ~-4.6 to -5 ms a frame,
    // PC identical to the byte); no_native_track.txt turns it off.
    if (std::FILE *f = std::fopen("ux0:data/burnout/no_native_track.txt", "rb")) { std::fclose(f); return 0; }
    return 1;
#else
    const char *v = std::getenv("PSPRECOMP_BURNOUT_NATIVE_TRACK");
    if (v == nullptr) return 1;
    if (std::strcmp(v, "ab") == 0) return 2;
    return *v == '0' ? 0 : 1;
#endif
}
const int g_native_track_setting = native_track_setting();
// Objects (2026-11-15): the models' lists of PRIMs alone (scenery props,
// cars), their state set by the caller (texture, world matrix). One chunk per
// list and entry state, the world matrix included (a placed prop keeps its
// own). PC: PSPRECOMP_BURNOUT_NATIVE_OBJECTS=1 / =ab; Vita:
// ux0:data/burnout/native_objects.txt / native_objects_ab.txt.
int native_objects_setting() {
#if defined(__vita__)
    if (std::FILE *f = std::fopen("ux0:data/burnout/native_objects_ab.txt", "rb")) { std::fclose(f); return 2; }
    if (std::FILE *f = std::fopen("ux0:data/burnout/native_objects.txt", "rb")) { std::fclose(f); return 1; }
    return 0;
#else
    const char *v = std::getenv("PSPRECOMP_BURNOUT_NATIVE_OBJECTS");
    if (v == nullptr) return 0;
    if (std::strcmp(v, "ab") == 0) return 2;
    return *v == '0' ? 0 : 1;
#endif
}
const int g_native_objects_setting = native_objects_setting();
bool native_objects_active() {
    if (g_native_objects_setting == 2) return ((g_stats.frames / 300u) & 1u) != 0u;
    return g_native_objects_setting == 1;
}

struct NativePalette {
    std::uint32_t address{}, bytes{};
    std::uint64_t hash{};
};
struct NativeChunk {
    std::uint64_t fingerprint{};
    StaticTemplate t;                    // ops/data (relative), matrices, boxes, textures, exit
    Frame frame;                         // the GL thread's copy of t's ops and data (matrices patched in place)
    std::vector<std::uint32_t> pieces;   // op index where each piece starts (piece 0: before the first BBOX)
    // Each piece without the state ops its predecessor (whole) ends with the
    // same: played instead of the whole piece when the one before was drawn.
    std::vector<std::uint32_t> delta_ops, delta_pieces;
    std::vector<NativePalette> palettes;
    std::uint32_t verified{}, plays{};
    std::uint64_t last_used{};
    bool object{};
    bool unboxed{};  // tex109: from a section without BBOX
    std::unordered_map<const std::uint32_t *, DrawCache> draw_cache;  // GL thread (play_native)
    // tex96/97: the static draws of each piece (vertex pointer, bytes), made
    // once by the probe worker (probe_chunk; it alone touches them): walking
    // the pieces' ops each frame cost the Vita's GL thread ~2.6 ms.
    std::vector<ProbeEntry> probe_entries;
    std::vector<std::uint32_t> probe_starts;  // per piece, then the end
    const std::uint32_t *probe_ops{};          // c.frame.ops.data() the table was made from
    std::size_t probe_op_count{};
    void *merge{};                       // GL thread: MergeChunk (merged track draws)
    void (*merge_free)(void *){};
};
struct NativeSlot {
    std::vector<NativeChunk *> variants;  // never freed while frames may still use them (see g_native_bytes)
    std::uint32_t failures{};
    int eligible{-1};  // 1 a track section (BBOX), 2 an object (PRIMs only), 0 neither, -1 not looked yet
    std::uint32_t conversions{}, plays{};  // objects: a list converted over and over (lit, moving) is left to the decode
    std::uint64_t words{};  // hash of the list's words
    bool unboxed{};  // tex109: a section without BBOX (one piece, always drawn)
    std::unique_ptr<FpTrace> trace;  // gxm106 (measure, variant_why): what the fingerprint read at the last call
    EntryNeeds needs;  // gxm106: of the words (eligible 1)
    bool masked{};     // the fingerprint reads only what `needs` lists
};
// gxm106: a section converted under a masked fingerprint is replayed from
// other entry states. Its exit then sets every register its words write (not
// only those the conversion saw change), and leaves what they neither read
// nor write as the caller has it.
void native_entry_fix(StaticTemplate &t, const EntryNeeds &needs) {
    std::array<bool, 256> have{};
    for (const auto &[op, word] : t.command_writes) have[op] = true;
    bool added = false;
    for (std::uint32_t op = 0; op < 256u; ++op)
        if (needs.executed[op] && !have[op]) {
            t.command_writes.push_back({static_cast<std::uint8_t>(op), g_commands[op]});
            added = true;
        }
    if (added) std::sort(t.command_writes.begin(), t.command_writes.end());
    TemplateExit &e = t.exit;
    e.pass = ~needs.pseudo_needed & ~needs.pseudo_written &
             (kEntryWorldCursor | kEntryTexgenCursor | kEntryBoneCursor | kEntryVertexAddress | kEntryIndexAddress | kEntryBbox);
    if (e.pass & kEntryWorldCursor) e.world_cursor = 0u;
    if (e.pass & kEntryTexgenCursor) e.texgen_cursor = 0u;
    if (e.pass & kEntryBoneCursor) e.bone_cursor = 0u;
    if (e.pass & kEntryVertexAddress) e.vertex_address = 0u;
    if (e.pass & kEntryIndexAddress) e.index_address = 0u;
    if (e.pass & kEntryBbox) e.bbox_hidden_now = false;
}
std::uint64_t g_entry_masked_calls{};
// gxm106: a verified chunk is converted again (decoded whole and compared)
// once in so many plays. It was 64 for all, counted from the conversion: the
// sections first seen in the same frame all came due in the same frame, once
// a second (one frame of ~5,000 PRIMs, 50-80 ms on the Vita). Now each chunk
// starts its count elsewhere and a track section is checked every 256 plays
// (no mismatch was ever logged in a race). Vita native_check_old.txt, PC
// PSPRECOMP_BURNOUT_NATIVE_CHECK_OLD: as before.
const bool g_native_check_old = [] {
#if defined(__vita__)
    std::FILE *f = std::fopen("ux0:data/burnout/native_check_old.txt", "rb");
    if (f != nullptr) std::fclose(f);
    return f != nullptr;
#else
    return std::getenv("PSPRECOMP_BURNOUT_NATIVE_CHECK_OLD") != nullptr;
#endif
}();
std::unordered_map<std::uint64_t, NativeSlot> g_native_slots;
// tex109: scenery lists without BBOX (always drawn: 59-840 words, up to 526
// PRIMs, with their own world, textures and states) were left to the decode
// (~1.3 calls and ~270 PRIMs a frame on PC). Converted as one-piece sections.
// Vita no_track_unboxed.txt off, track_unboxed_ab.txt alternating per 300
// frames; PC PSPRECOMP_BURNOUT_TRACK_UNBOXED=0 off.
int track_unboxed_setting() {
#if defined(__vita__)
    if (std::FILE *f = std::fopen("ux0:data/burnout/track_unboxed_ab.txt", "rb")) { std::fclose(f); return 2; }
    if (std::FILE *f = std::fopen("ux0:data/burnout/no_track_unboxed.txt", "rb")) { std::fclose(f); return 0; }
    return 1;
#else
    const char *v = std::getenv("PSPRECOMP_BURNOUT_TRACK_UNBOXED");
    return v == nullptr ? 1 : std::atoi(v);
#endif
}
const int g_track_unboxed_setting = track_unboxed_setting();
bool track_unboxed_on() { return g_track_unboxed_setting == 1 || (g_track_unboxed_setting == 2 && ((g_stats.frames / 300u) & 1u) != 0u); }
std::uint64_t g_unboxed_plays{};
std::size_t g_native_bytes{};
// Chunks no slot holds any more, freed once no queued frame can use them
// (the GL thread is at most two frames behind; 120 to be safe).
std::vector<std::pair<NativeChunk *, std::uint64_t>> g_native_retired;
std::size_t chunk_bytes(const NativeChunk &c) { return c.t.ops.size() * 8u + c.t.data.size() * 2u + 512u; }
void native_retire(NativeChunk *c) { g_native_retired.push_back({c, g_stats.frames}); }

void native_sweep() {
    for (std::size_t k = 0; k < g_native_retired.size();) {
        if (g_stats.frames - g_native_retired[k].second > 120u) {
            g_native_bytes -= std::min(g_native_bytes, chunk_bytes(*g_native_retired[k].first));
            if (g_native_retired[k].first->merge_free != nullptr) g_native_retired[k].first->merge_free(g_native_retired[k].first->merge);
            delete g_native_retired[k].first;
            g_native_retired[k] = g_native_retired.back();
            g_native_retired.pop_back();
        } else {
            ++k;
        }
    }
    if (g_native_bytes <= (4u << 20u)) return;
    // Over 4 MiB: the sections not drawn for 120 frames go.
    for (auto it = g_native_slots.begin(); it != g_native_slots.end();) {
        auto &v = it->second.variants;
        for (std::size_t k = 0; k < v.size();) {
            if (g_stats.frames - v[k]->last_used > 120u) {
                native_retire(v[k]);
                v[k] = v.back();
                v.pop_back();
            } else {
                ++k;
            }
        }
        it = v.empty() && it->second.eligible != 0 ? g_native_slots.erase(it) : std::next(it);
    }
}
struct NativeRecording {
    std::vector<std::uint32_t> pieces;  // g_frame.ops indices
    std::vector<NativePalette> palettes;
    bool rejected{};
};
NativeRecording *g_native_rec{};
struct NativeStats {
    std::uint64_t calls{}, plays{}, recorded{}, verified{}, mismatches{}, rejected{}, fallbacks{}, pieces{}, pieces_drawn{}, object_plays{};
    std::array<std::uint64_t, 8> why{};  // fallbacks: 0 textures not ready, 1 texture probe, 2 periodic, 3 palette, 4 records, 5 check, 6 VRAM
    double play_ms{};
};
NativeStats g_native_stats;

bool native_track_active() {
    // (The all-draw GPU probes act in draw(), on native plays too: allowed.)
    if (g_native_track_setting == 0 || g_thin_foliage || g_merge_cutouts || g_reorder_cutouts || g_gpu_probe || g_foliage_probe ||
        g_clut_cache_setting != 1)
        return false;
    if (g_native_track_setting == 2) return ((g_stats.frames / 300u) & 1u) != 0u;
    return true;
}

// Data the GL thread needs for one play: the chunk, the camera, the visible pieces.
struct NativePlay {
    NativeChunk *chunk;
    float view[12];
    float projection[16];
    std::uint32_t pieces;  // then (pieces + 31) / 32 mask words
};

// The key an op sets and a hash of the value (state ops only; false: keep
// it). Camera matrices count by what they are computed from.
bool native_state_of(const NativeChunk &c, const std::uint32_t *op, std::uint64_t &key, std::uint64_t &value) {
    const Op kind = static_cast<Op>(op[0]);
    switch (kind) {
    case Op::Enable: case Op::Disable:
        key = 0x100000000ull | op[1];
        value = kind == Op::Enable ? 1u : 2u;
        return true;
    case Op::BlendFunc: case Op::BlendEquation: case Op::DepthFunc: case Op::DepthMask: case Op::ColorMask: case Op::FrontFace:
    case Op::StencilFunc: case Op::StencilOp: case Op::StencilMask: case Op::UseProgram: case Op::BindTexture: case Op::Scissor:
    case Op::Viewport:
        key = 0x200000000ull | op[0];
        value = fnv_words(op + 1, static_cast<std::size_t>(op_arity(op[0])) * 4u, 0x51u);
        return true;
    case Op::Uniform4:
        key = 0x300000000ull | op[1];
        value = fnv_words(c.frame.data.data() + op[3], op[2] * 16u, 0x52u ^ op[2]);
        return true;
    case Op::UniformMatrix:
        key = 0x300000000ull | op[1];
        for (const TemplateMatrix &m : c.t.matrices)
            if (m.data_offset == op[2]) {
                // Recomputed per play: equal when computed from the same rows.
                value = m.location == kProjection ? 0x53u
                                                  : fnv_words(m.world, sizeof(m.world), 0x54u ^ (m.batch_world ? 1u : 0u)) ^
                                                        static_cast<std::uint32_t>(m.location);
                return true;
            }
        value = fnv_words(c.frame.data.data() + op[2], 64u, 0x55u);
        return true;
    default:
        return false;
    }
}

// Built once, when the chunk is first played (flat arrays: a piece sets a few
// dozen keys).
void native_build_delta(NativeChunk &c) {
    c.delta_ops.clear();
    c.delta_pieces.clear();
    c.delta_ops.reserve(c.frame.ops.size());
    const std::uint32_t *ops = c.frame.ops.data();
    const std::size_t total = c.frame.ops.size();
    std::vector<std::pair<std::uint64_t, std::uint64_t>> previous_end, end;
    std::vector<std::uint64_t> seen;
    const auto find = [](const std::vector<std::pair<std::uint64_t, std::uint64_t>> &v, std::uint64_t key) -> const std::uint64_t * {
        for (const auto &e : v)
            if (e.first == key) return &e.second;
        return nullptr;
    };
    for (std::size_t p = 0; p < c.pieces.size(); ++p) {
        const std::size_t begin = c.pieces[p], stop = p + 1u < c.pieces.size() ? c.pieces[p + 1u] : total;
        c.delta_pieces.push_back(static_cast<std::uint32_t>(c.delta_ops.size()));
        end.clear();
        seen.clear();
        for (std::size_t i = begin; i < stop;) {
            const int n = op_arity(ops[i]);
            const std::size_t next = i + 1u + static_cast<std::size_t>(n < 0 ? 0 : n);
            std::uint64_t key = 0u, value = 0u;
            bool drop = false;
            if (native_state_of(c, ops + i, key, value)) {
                // The first setting of a key in the piece, to the value the
                // previous piece left it at.
                if (p != 0u && std::find(seen.begin(), seen.end(), key) == seen.end()) {
                    const std::uint64_t *before = find(previous_end, key);
                    drop = before != nullptr && *before == value;
                }
                seen.push_back(key);
                bool updated = false;
                for (auto &e : end)
                    if (e.first == key) {
                        e.second = value;
                        updated = true;
                        break;
                    }
                if (!updated) end.push_back({key, value});
            }
            if (!drop) c.delta_ops.insert(c.delta_ops.end(), ops + i, ops + next);
            i = next;
        }
        previous_end.swap(end);
    }
#if !defined(__vita__)
    // Research (PSPRECOMP_BURNOUT_MATERIALS): the draws of the chunk and how
    // many distinct materials they use (every state key but the matrices).
    static const bool materials = std::getenv("PSPRECOMP_BURNOUT_MATERIALS") != nullptr;
    if (materials) {
        std::vector<std::pair<std::uint64_t, std::uint64_t>> state;
        std::vector<std::uint64_t> seen_materials;
        std::uint32_t draws = 0u;
        for (std::size_t i = 0; i < total;) {
            const int n = op_arity(ops[i]);
            std::uint64_t key = 0u, value = 0u;
            if (static_cast<Op>(ops[i]) == Op::Draw) {
                ++draws;
                std::uint64_t h = 0xCBF29CE484222325ull;
                std::vector<std::pair<std::uint64_t, std::uint64_t>> sorted = state;
                std::sort(sorted.begin(), sorted.end());
                for (const auto &e : sorted)
                    h = (h ^ e.first ^ (e.second * 31u)) * 0x100000001B3ull;
                if (std::find(seen_materials.begin(), seen_materials.end(), h) == seen_materials.end()) seen_materials.push_back(h);
                static std::vector<std::pair<std::uint64_t, std::uint64_t>> last;
                static int shown = 0;
                if (draws == 2u && shown < 12) {
                    std::string diff;
                    for (const auto &e : sorted) {
                        bool same = false;
                        for (const auto &l : last)
                            if (l.first == e.first && l.second == e.second) same = true;
                        if (!same) {
                            char b[48];
                            std::snprintf(b, sizeof(b), " %llx", static_cast<unsigned long long>(e.first));
                            diff += b;
                        }
                    }
                    if (!diff.empty()) {
                        ++shown;
                        std::fprintf(stderr, "[materials] draw 2 differs from draw 1 in keys:%s\n", diff.c_str());
                    }
                }
                last = sorted;
            } else if (native_state_of(c, ops + i, key, value) && static_cast<Op>(ops[i]) != Op::UniformMatrix) {
                bool updated = false;
                for (auto &e : state)
                    if (e.first == key) { e.second = value; updated = true; break; }
                if (!updated) state.push_back({key, value});
            }
            i += 1u + static_cast<std::size_t>(n < 0 ? 0 : n);
        }
        static std::uint64_t total_draws = 0u, total_materials = 0u, chunks = 0u;
        total_draws += draws;
        total_materials += seen_materials.size();
        ++chunks;
        std::fprintf(stderr, "[materials] chunk %llu: %zu pieces, %u draws, %zu materials (all chunks: %llu draws, %llu materials)\n",
                     static_cast<unsigned long long>(chunks), c.pieces.size(), draws, seen_materials.size(),
                     static_cast<unsigned long long>(total_draws), static_cast<unsigned long long>(total_materials));
    }
#endif
}

bool native_convert(psprecomp::GuestMemory &memory, const StaticSegment *segments, std::size_t segment_count,
                    const Snapshot &snapshot, const std::uint32_t *records, std::size_t &next_record, NativeChunk &c) {
    NativeRecording rec;
    const std::size_t ops_begin = g_frame.ops.size();
    g_native_rec = &rec;
    g_native_recording = true;
    rec.pieces.push_back(static_cast<std::uint32_t>(ops_begin));
    const bool recorded = record_template(memory, segments, segment_count, snapshot, records, next_record, c.t);
    g_native_recording = false;
    g_native_rec = nullptr;
#if !defined(__vita__)
    static const bool why = std::getenv("PSPRECOMP_BURNOUT_TPL_WHY") != nullptr;
    static std::map<std::string, std::uint64_t> reasons;
    static std::uint64_t told = 0u;
    const auto note = [&](const std::string &r) {
        if (!why || !c.object) return;
        ++reasons[r];
        if (++told % 2000u == 0u) {
            std::string line = "[native] object rejections:";
            for (const auto &[k, v] : reasons) line += " " + k + "=" + std::to_string(v);
            std::fprintf(stderr, "%s\n", line.c_str());
        }
    };
#else
    const auto note = [](const auto &) {};
#endif
    if (!recorded) note(std::string("template:") + (g_tpl_last_why != nullptr ? g_tpl_last_why : "?"));
    if (recorded && rec.rejected) note("palette");
    if (!recorded || rec.rejected) return false;
    if (c.t.bboxes.empty() && !c.object && !c.unboxed) return false;
    if (c.object)
        for (std::size_t i = 0; i < c.t.ops.size();) {
            const int n = op_arity(c.t.ops[i]);
            if (n < 0) return false;
            // Vertices copied into the frame (skinned, morphed, expanded): they
            // change; only vertices drawn in place (static) are kept.
            if (static_cast<Op>(c.t.ops[i]) == Op::Draw && c.t.ops[i + 1u] != 0u) {
                char tag[64];
                std::snprintf(tag, sizeof(tag), "in-frame(vtype %06X list %03X)", cmd(0x12u), (segments[0].address >> 20u) & 0xFFFu);
                note(tag);
                return false;
            }
            i += 1u + static_cast<std::size_t>(n);
        }
    for (std::uint32_t &p : rec.pieces) p -= static_cast<std::uint32_t>(ops_begin);
    // A piece mark past the end (a BBOX after the last draw) closes nothing.
    while (!rec.pieces.empty() && rec.pieces.back() > c.t.ops.size()) rec.pieces.pop_back();
    if (rec.pieces.size() != c.t.bboxes.size() + 1u) return false;
    for (TemplateBbox &b : c.t.bboxes) b.visible = true;  // all decoded; redone per play
    c.pieces = std::move(rec.pieces);
    c.palettes = std::move(rec.palettes);
    c.frame.ops = c.t.ops;
    c.frame.data = c.t.data;
    return true;
}

bool same_chunk(const NativeChunk &a, const NativeChunk &b) {
    if (a.pieces != b.pieces || a.palettes.size() != b.palettes.size()) return false;
    for (std::size_t k = 0; k < a.palettes.size(); ++k)
        if (a.palettes[k].address != b.palettes[k].address || a.palettes[k].bytes != b.palettes[k].bytes ||
            a.palettes[k].hash != b.palettes[k].hash)
            return false;
    return same_template(a.t, b.t);
}

// Textures probed and palettes hashed as bind_texture and LOAD_CLUT would
// this frame; false when anything changed (then the section is decoded).
bool native_inputs_unchanged(psprecomp::GuestMemory &memory, NativeChunk &c) {
    if (!textures_ready(c.t)) return ++g_native_stats.why[0], false;
    for (const TemplateTexture &x : c.t.textures) {
        Texture &texture = *x.texture;
        if (texture.checked_frame == g_stats.frames) continue;
        // VRAM: as bind_texture, only a block transfer into it makes it stale
        // (textures_ready refused those); nothing to probe.
        if ((texture.address & 0x0F000000u) == 0x04000000u) continue;
        // The decode hashes the whole texture now and then (and when the probe
        // moved): left to it.
        if (((g_stats.frames + texture.name) & 63u) == 0u) return ++g_native_stats.why[2], false;
        const std::uint8_t *source = memory.raw_pointer(texture.address, texture.bytes);
        if (source == nullptr || probe_hash(source, texture.bytes) != texture.probe) return ++g_native_stats.why[1], false;
        texture.checked_frame = g_stats.frames;
    }
    for (const NativePalette &p : c.palettes) {
        ClutEntry &entry = g_clut_cache[((p.address >> 4u) * 2654435761u) >> 23u];
        if (entry.address != p.address || entry.frame != g_stats.frames || entry.bytes != p.bytes) {
            const std::uint8_t *bytes = guest_bytes(memory, p.address, p.bytes, false);
            if (bytes == nullptr) return false;
            std::memcpy(entry.data.data(), bytes, p.bytes);
            entry.address = p.address;
            entry.bytes = p.bytes;
            entry.hash = fnv(entry.data.data(), p.bytes, 0xCBF29CE484222325ull ^ p.bytes);
            entry.frame = g_stats.frames;
        }
        if (entry.hash != p.hash) return ++g_native_stats.why[3], false;
    }
    return true;
}

bool native_track_run(psprecomp::GuestMemory &memory, const StaticSegment *segments, std::size_t segment_count,
                      const Snapshot &snapshot, const std::uint32_t *records, std::size_t &next_record) {
    if (!native_track_active() || !g_drawing || g_cull_end != 0u || g_recording_deferred || !g_deferred_ops.empty() ||
        g_record_desync || !g_held.empty())
        return false;
    // Keyed by the list's guest address (the front end keeps one copy of its
    // words per entry state: one key for them all), its words' hash checked.
    std::uint64_t run = static_cast<std::uint64_t>(segments[0].address) * 0x9E3779B97F4A7C15ull;
    std::uint32_t count = 0u;
    for (std::size_t k = 0; k < segment_count; ++k) {
        const StaticSegment &g = segments[k];
        run = (run ^ (static_cast<std::uint64_t>(g.count) << 1u) ^ (static_cast<std::uint64_t>(g.base) << 20u) ^ g.offset ^
               (static_cast<std::uint64_t>(g.address) << 32u)) * 0x100000001B3ull;
        count += g.count;
    }
    NativeSlot &slot = g_native_slots[run];
    if (slot.eligible != 0) {
        std::uint64_t words = 0x84222325CBF29CE4ull;
        for (std::size_t k = 0; k < segment_count; ++k) words = fnv_words(segments[k].words, segments[k].count * 4u, words);
        if (slot.eligible > 0 && words != slot.words) {
            // Other words at that address (another level): start again.
            for (NativeChunk *c : slot.variants) native_retire(c);
            slot.variants.clear();
            slot.failures = 0u;
            slot.eligible = -1;
        }
        slot.words = words;
    }
    if (slot.eligible < 0) {
        slot.eligible = 0;
        bool bbox = false, prim = false, other = false;
        for (std::size_t k = 0; k < segment_count; ++k)
            for (std::uint32_t i = 0; i < segments[k].count; ++i) {
                const std::uint32_t op = segments[k].words[i] >> 24u;
                if (op == 0x07u) bbox = true;
                else if (op == 0x04u) prim = true;
                else if (op != 0x0Bu && op != 0x00u) other = true;
            }
        if (bbox && count >= 64u) slot.eligible = 1;
        else if (prim && !other) slot.eligible = 2;
        else if (!bbox && prim && count >= 64u && g_track_unboxed_setting != 0) slot.eligible = 1, slot.unboxed = true;
        slot.masked = false;
        if (slot.eligible == 1 && g_entry_mask) {
            slot.needs = entry_needs(segments, segment_count);
            slot.masked = true;
        }
#if !defined(__vita__)
        if (g_variant_why && slot.eligible == 1) {
            const EntryNeeds n = entry_needs(segments, segment_count);
            std::string text;
            char b[16];
            for (const std::uint8_t op : n.registers) {
                std::snprintf(b, sizeof(b), " %02X", op);
                text += b;
            }
            std::fprintf(stderr, "[needs] run %08X: %u words, first draw at %u, %u calls, pseudo needed %X written %X, %zu registers needed:%s\n",
                         static_cast<unsigned>(run), n.words, n.first_draw, n.calls, n.pseudo_needed, n.pseudo_written, n.registers.size(), text.c_str());
        }
#endif
    }
    if (slot.eligible == 0 || slot.failures >= 3u) return false;
    if (slot.unboxed && !track_unboxed_on()) return false;
    if (slot.eligible == 2) {
        if (!native_objects_active()) return false;
        if (slot.conversions > 24u && slot.conversions > slot.plays / 4u) return false;
    }
    ++g_native_stats.calls;
    g_memory = &memory;
    // Both ways start from the same forgotten GL state and uniforms.
    flush();
    invalidate_record_caches();
    template_forget_matrices();
    const EntryNeeds *needs = slot.masked ? &slot.needs : nullptr;
    if (needs != nullptr) {
        // No texture is bound here (the caches were just forgotten): the last
        // bound texture's notes are the caller's, read by no draw before a bind.
        g_texture_min_alpha = 255u;
        g_texture_foliage = false;
        g_texture_clear = 0.0f;
        ++g_entry_masked_calls;
    }
    FpTrace fp_now;
    if (g_variant_why) g_fp_trace = &fp_now;
    const std::uint64_t fingerprint = template_fingerprint(run, needs);
    g_fp_trace = nullptr;
    NativeChunk *found = nullptr;
    bool same_fingerprint = false;
    for (NativeChunk *c : slot.variants)
        if (c->fingerprint == fingerprint) {
            same_fingerprint = true;
            if (c->t.uses_lighting && lighting_hash() != c->t.lighting_hash) continue;
            if (c->t.uses_texgen && texgen_hash() != c->t.texgen_hash) continue;
            if (c->t.uses_world && world_hash() != c->t.world_hash) continue;
            found = c;
            break;
        }
    if (g_variant_why) {
        static int lines = 0;
        if (found == nullptr && slot.eligible == 1 && !slot.variants.empty() && slot.trace != nullptr && slot.trace->have && lines < 300 &&
            race_opened.load(std::memory_order_relaxed)) {
            ++lines;
            const FpTrace &o = *slot.trace;
            std::string text;
            char b[64];
            int listed = 0;
            for (int k = 0; k < 256; ++k)
                if (o.commands[k] != fp_now.commands[k] && !kTemplateIgnored[k] && !kLightRegister[k] && (needs == nullptr || needs->needed[k]) &&
                    listed++ < 6) {
                    std::snprintf(b, sizeof(b), " c%02X %06X>%06X", k, o.commands[k] & 0xFFFFFFu, fp_now.commands[k] & 0xFFFFFFu);
                    text += b;
                }
            for (int k = 0; k < 24; ++k)
                if (o.small[k] != fp_now.small[k]) {
                    std::snprintf(b, sizeof(b), " s%d %X>%X", k, o.small[k], fp_now.small[k]);
                    text += b;
                }
            if (o.clut != fp_now.clut) text += " clut";
            if (std::memcmp(&o.state, &fp_now.state, sizeof(GlState)) != 0) {
                text += " glstate";
                const auto *x = reinterpret_cast<const std::uint32_t *>(&o.state), *y = reinterpret_cast<const std::uint32_t *>(&fp_now.state);
                for (std::size_t k = 0; k < sizeof(GlState) / 4u; ++k)
                    if (x[k] != y[k]) {
                        std::snprintf(b, sizeof(b), " g%u %X>%X", static_cast<unsigned>(k), x[k], y[k]);
                        text += b;
                    }
            }
            for (std::uint32_t k = 0; k < kSlotCount; ++k)
                if (o.uniforms[k] != fp_now.uniforms[k] && k != kWorld && k != kWorldView && k != kProjection)
                    text += std::string(" u:") + kSlotNames[k];
            if (same_fingerprint) {  // a variant with this fingerprint was passed over for one of these
                if (o.lighting != fp_now.lighting) text += " lighting";
                if (o.texgen != fp_now.texgen) text += " texgen";
                if (o.world != fp_now.world) text += " world";
            }
            char head[120];
            std::snprintf(head, sizeof(head), "variant why: frame %llu run %08X, %u variants, fingerprint %s:",
                          static_cast<unsigned long long>(g_stats.frames), static_cast<unsigned>(run), static_cast<unsigned>(slot.variants.size()),
                          same_fingerprint ? "same" : "new");
            trace((std::string(head) + text).c_str());
        }
        if (slot.trace == nullptr) slot.trace = std::make_unique<FpTrace>();
        *slot.trace = fp_now;
    }
    const std::uint32_t check_mask = slot.eligible == 1 && !g_native_check_old ? 255u : 63u;
    if (found != nullptr && found->verified >= 2u && (++found->plays & check_mask) != 0u &&
        next_record + found->t.records <= g_record_count && native_inputs_unchanged(memory, *found)) {
#if defined(PERF_COUNTERS)
        const double started = host_now_ms();
#endif
        if (found->delta_pieces.size() != found->pieces.size()) native_build_delta(*found);
        const std::uint32_t pieces = static_cast<std::uint32_t>(found->t.bboxes.size());
        const std::size_t mask_words = (pieces + 31u) / 32u;
        std::vector<std::uint8_t> &data = g_frame.data;
        static constexpr std::uint8_t kPadding[8]{};
        data.insert(data.end(), kPadding, kPadding + ((8u - (data.size() & 7u)) & 7u));
        const auto at = static_cast<std::uint32_t>(data.size());
        data.resize(data.size() + sizeof(NativePlay) + mask_words * 4u);
        NativePlay play{};
        play.chunk = found;
        std::memcpy(play.view, g_view.data(), sizeof(play.view));
        std::memcpy(play.projection, g_projection.data(), sizeof(play.projection));
        play.pieces = pieces;
        std::memcpy(data.data() + at, &play, sizeof(play));
        auto *mask = reinterpret_cast<std::uint32_t *>(data.data() + at + sizeof(NativePlay));
        std::fill(mask, mask + mask_words, 0u);
        // The boxes as the decoder tests them (BBOX), each with its piece's world.
        std::array<float, 12> world_saved;
        std::memcpy(world_saved.data(), g_world.data(), sizeof(float) * 12u);
        const std::uint32_t vtype_saved = g_commands[0x12u], vaddr_saved = g_vertex_address;
        std::uint32_t drawn = 0u;
        for (std::uint32_t k = 0; k < pieces; ++k) {
            const TemplateBbox &b = found->t.bboxes[k];
            std::memcpy(g_world.data(), b.world, sizeof(b.world));
            g_commands[0x12u] = b.vtype;
            g_vertex_address = b.vertex_address;
            ++g_bbox_tests;
            if (bbox_visible(memory, b.count)) {
                mask[k / 32u] |= 1u << (k & 31u);
                ++drawn;
            } else {
                ++g_bbox_hidden;
            }
        }
        std::memcpy(g_world.data(), world_saved.data(), sizeof(float) * 12u);
        g_commands[0x12u] = vtype_saved;
        g_vertex_address = vaddr_saved;
        record(Op::PlayNative, {at});
        apply_exit(found->t);
        // The GL thread skipped the hidden pieces: its state is not the exit's.
        invalidate_record_caches();
        template_forget_matrices();
        next_record += found->t.records;
        g_stats.batches += found->t.batches;
        g_stats.vertices += found->t.vertices;
        g_frame_3d_draws += static_cast<std::uint32_t>(found->t.draws_3d);
        found->last_used = g_stats.frames;
        ++g_native_stats.plays;
        ++slot.plays;
        if (found->unboxed) ++g_unboxed_plays;
        if (found->object) ++g_native_stats.object_plays;
        g_native_stats.pieces += pieces;
        g_native_stats.pieces_drawn += drawn;
#if defined(PERF_COUNTERS)
        g_native_stats.play_ms += host_now_ms() - started;
#endif
        return true;
    }
    if (found != nullptr && found->verified >= 2u) {
        ++g_native_stats.fallbacks;
        if ((found->plays & check_mask) == 0u) ++g_native_stats.why[5];
        else if (next_record + found->t.records > g_record_count) ++g_native_stats.why[4];
    }
    // Converted (decoded whole: every piece drawn this frame).
    auto *fresh = new NativeChunk;
    fresh->object = slot.eligible == 2;
    fresh->unboxed = slot.unboxed;
    ++slot.conversions;
    fresh->fingerprint = fingerprint;
    fresh->t.fingerprint = fingerprint;
    if (!native_convert(memory, segments, segment_count, snapshot, records, next_record, *fresh)) {
        delete fresh;
        ++g_native_stats.rejected;
        ++slot.failures;
        invalidate_record_caches();
        template_forget_matrices();
        return true;  // decoded (record_template ran the run)
    }
    invalidate_record_caches();
    template_forget_matrices();
    if (needs != nullptr) native_entry_fix(fresh->t, *needs);
    fresh->last_used = g_stats.frames;
    if (!g_native_check_old) fresh->plays = static_cast<std::uint32_t>((run >> 20u) ^ (run >> 41u) ^ (fingerprint >> 9u)) & check_mask;
    if (found == nullptr) {
        // Kept for good: a frame in flight may still point to an older one.
        if (g_native_bytes > (12u << 20u) || slot.variants.size() >= (slot.eligible == 2 ? 64u : 8u)) {
            delete fresh;
            return true;
        }
        g_native_bytes += chunk_bytes(*fresh);
        slot.variants.push_back(fresh);
        ++g_native_stats.recorded;
        return true;
    }
    if (same_chunk(*found, *fresh)) {
        if (found->verified < 2u) ++g_native_stats.verified;
        ++found->verified;
        delete fresh;
        return true;
    }
    ++g_native_stats.mismatches;
#if defined(__vita__)
    {
        // gxm117: the player's races show ~3 a race, all in one window: say which run and what differs.
        static int said = 0;
        if (said < 16) {
            ++said;
            char line[320];
            std::snprintf(line, sizeof(line), "native track: mismatch frame %llu run %016llx (verified %u, plays %u, eligible %d): %s",
                          static_cast<unsigned long long>(g_stats.frames), static_cast<unsigned long long>(run), found->verified,
                          found->plays, static_cast<int>(slot.eligible),
                          found->pieces != fresh->pieces ? "pieces" : template_difference(found->t, fresh->t).c_str());
            trace(line);
        }
    }
#endif
#if !defined(__vita__)
    static int why_left = std::getenv("PSPRECOMP_BURNOUT_TPL_WHY") != nullptr ? 40 : 0;
    if (why_left > 0) {
        --why_left;
        std::fprintf(stderr, "[native] mismatch frame %llu run %016llx (verified %u): %s\n", static_cast<unsigned long long>(g_stats.frames),
                     static_cast<unsigned long long>(run), found->verified,
                     found->pieces != fresh->pieces ? "pieces" : template_difference(found->t, fresh->t).c_str());
    }
#endif
    ++slot.failures;
    // The older one may still be queued for the GL thread: retired, not freed.
    for (NativeChunk *&c : slot.variants)
        if (c == found) {
            native_retire(c);
            g_native_bytes += chunk_bytes(*fresh);
            c = fresh;
            fresh = nullptr;
            break;
        }
    delete fresh;
    return true;
}

void native_piece_start() {
    if (g_native_rec == nullptr) return;
    flush();
    invalidate_record_caches();
    template_forget_matrices();
    g_native_rec->pieces.push_back(static_cast<std::uint32_t>(g_frame.ops.size()));
}

void native_note_palette(std::uint32_t clut, std::uint32_t bytes, bool cached) {
    if (g_native_rec == nullptr) return;
    if (!cached) {
        g_native_rec->rejected = true;
        return;
    }
    g_native_rec->palettes.push_back({clut, bytes, g_clut_hash});
}

// GL thread: a section's pieces, the hidden ones skipped, world x view and
// projection from this frame's camera (as camera_matrices computes them).
void play_native(const Frame &frame, const std::uint32_t *a) {
    struct GlPhaseNative {
        GlPhaseNative() { gl_phase = 6u; }
        ~GlPhaseNative() { gl_phase = 0u; }
    } gl_phase_native;
#if !defined(__vita__)
    struct InNative { InNative() { g_in_play_native = true; } ~InNative() { g_in_play_native = false; } } in_native;
#endif
    NativePlay play;
    std::memcpy(&play, frame.data.data() + a[0], sizeof(play));
    const auto *mask = reinterpret_cast<const std::uint32_t *>(frame.data.data() + a[0] + sizeof(NativePlay));
    NativeChunk &c = *play.chunk;
    for (const TemplateMatrix &m : c.t.matrices) {
        float out[16];
        if (m.location == kProjection) {
            std::memcpy(out, play.projection, sizeof(out));
        } else {
            float world[16]{}, view[16]{};
            static constexpr float kIdentity[12]{1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f};
            const float *world_rows = m.batch_world ? kIdentity : m.world;
            for (int r = 0; r < 4; ++r)
                for (int col = 0; col < 3; ++col) {
                    world[r * 4 + col] = world_rows[r * 3 + col];
                    view[r * 4 + col] = play.view[r * 3 + col];
                }
            world[15] = view[15] = 1.0f;
            for (int r = 0; r < 4; ++r)
                for (int col = 0; col < 4; ++col) {
                    float sum = 0.0f;
                    for (int k = 0; k < 4; ++k) sum += world[r * 4 + k] * view[k * 4 + col];
                    out[r * 4 + col] = sum;
                }
        }
        std::memcpy(c.frame.data.data() + m.data_offset, out, sizeof(out));
    }
    const std::uint32_t *ops = c.frame.ops.data();
    const std::size_t total = c.frame.ops.size();
    struct CacheScope {
        explicit CacheScope(NativeChunk &chunk) {
            const bool on = g_draw_cache_setting == 1 ||
                            (g_draw_cache_setting == 2 && ((g_geometry_frame / 300u) & 1u) != 0u);
            if (on) g_draw_cache = &chunk.draw_cache;
        }
        ~CacheScope() { g_draw_cache = nullptr; }
    } cache_scope{c};
    // A piece whose predecessor was drawn plays without the state ops that
    // one left the same (delta); after a hidden piece, the whole piece.
    const std::uint32_t *delta = c.delta_ops.data();
    const std::size_t delta_total = c.delta_ops.size();
    bool previous_drawn = true;  // piece 0 always plays
    bool merging = merge_active();
    if (merging) {
        // The camera as world x view with an identity world (the arena holds world positions).
        float view[16]{}, projection[16]{};
        for (int r = 0; r < 4; ++r)
            for (int col = 0; col < 3; ++col) view[r * 4 + col] = play.view[r * 3 + col];
        view[15] = 1.0f;
        std::memcpy(projection, play.projection, sizeof(projection));
        merging = merge_set_camera(c, view, projection);
    }
    for (std::uint32_t p = 0; p < c.pieces.size(); ++p) {
        const bool drawn = p == 0u || (mask[(p - 1u) / 32u] & (1u << ((p - 1u) & 31u))) != 0u;
        if (!drawn) {
            previous_drawn = false;
            continue;
        }
        if (merging) {
            if (merge_piece(c, p)) {
                previous_drawn = false;  // its state was not set: the next piece plays whole
                continue;
            }
            // Not merged: played whole (the replay keeps its state ops behind
            // the waiting merged draws, and draws those before its own draw).
            if (g_merge_pending) previous_drawn = false;
        }
        if (p != 0u && previous_drawn) {
            const std::size_t begin = c.delta_pieces[p], end = p + 1u < c.delta_pieces.size() ? c.delta_pieces[p + 1u] : delta_total;
            if (begin < end) replay_range(c.frame, delta + begin, delta + end);
        } else {
            const std::size_t begin = c.pieces[p], end = p + 1u < c.pieces.size() ? c.pieces[p + 1u] : total;
            if (begin < end) replay_range(c.frame, ops + begin, ops + end);
        }
        previous_drawn = true;
    }
#if !defined(__vita__)
    // Research (PSPRECOMP_BURNOUT_MATERIALS): textures of the pieces drawn per frame.
    static const bool research = std::getenv("PSPRECOMP_BURNOUT_MATERIALS") != nullptr;
    if (research) {
        static std::unordered_set<std::uint32_t> textures;
        static std::uint64_t frame = 0u, draws = 0u, frames = 0u, distinct = 0u;
        if (g_geometry_frame != frame) {
            if (frame != 0u) { ++frames; distinct += textures.size(); }
            textures.clear();
            frame = g_geometry_frame;
            if (frames != 0u && frames % 300u == 0u)
                std::fprintf(stderr, "[materials] native pieces per frame: %.1f draws, %.1f distinct textures\n",
                             static_cast<double>(draws) / frames, static_cast<double>(distinct) / frames);
        }
        for (std::uint32_t p = 0; p < c.pieces.size(); ++p) {
            const bool drawn = p == 0u || (mask[(p - 1u) / 32u] & (1u << ((p - 1u) & 31u))) != 0u;
            if (!drawn) continue;
            const std::size_t begin = c.pieces[p], end = p + 1u < c.pieces.size() ? c.pieces[p + 1u] : total;
            std::uint32_t bound = 0u;
            for (std::size_t i = begin; i < end;) {
                const int n = op_arity(ops[i]);
                if (static_cast<Op>(ops[i]) == Op::BindTexture) bound = ops[i + 1u];
                if (static_cast<Op>(ops[i]) == Op::Draw) { ++draws; textures.insert(bound); }
                i += 1u + static_cast<std::size_t>(n < 0 ? 0 : n);
            }
        }
    }
#endif
}

// tex93/97: the static draws a frame will make, in replay order: frame draws
// as entries, native sections as tokens the worker expands (probe_chunk).
// Same test as draw_body's static path; an entry the replay does not reach
// is skipped by probe_take (it looks a few entries ahead).
void probe_collect(const Frame &frame, ProbeJob &job) {
    static constexpr std::uint8_t kWords[] = {
        1, 1, 2, 1, 1, 1, 2, 1, 4, 2,  // Enable .. Viewport
        1, 2, 1, 2, 4, 3, 3, 2, 9, 5,  // UseProgram .. CreateTarget
        3, 4, 3, 3, 1, 1, 3, 1, 5,     // Present .. TexImageIndexed
        1, 1, 1};                      // RotateTexture, PlayNative, FreeMesh
    const std::uint32_t *op = frame.ops.data(), *end = op + frame.ops.size();
    while (op < end) {
        const std::uint32_t kind = *op++;
        if (kind >= sizeof(kWords)) return;  // unknown: the rest hashed on the GL thread
        if (static_cast<Op>(kind) == Op::Draw) {
            const std::uint32_t in_frame = op[0], source = op[1], bytes = op[2], index_count = op[8];
            if (in_frame == 0u && bytes >= 256u && index_count != 0u) {
                std::uintptr_t pointer;
                std::memcpy(&pointer, frame.data.data() + source, sizeof(pointer));
                job.tokens.push_back({nullptr, {reinterpret_cast<const std::uint8_t *>(pointer), bytes, 0u}, 0u});
            }
        } else if (static_cast<Op>(kind) == Op::PlayNative) {
            NativePlay play;
            std::memcpy(&play, frame.data.data() + op[0], sizeof(play));
            const auto *mask = reinterpret_cast<const std::uint32_t *>(frame.data.data() + op[0] + sizeof(NativePlay));
            const std::uint32_t words = (static_cast<std::uint32_t>(play.chunk->pieces.size()) + 31u) / 32u;
            job.tokens.push_back({play.chunk, {}, static_cast<std::uint32_t>(job.masks.size())});
            job.masks.insert(job.masks.end(), mask, mask + words);
        }
        op += kWords[kind];
    }
}

// Worker: a native section's drawn pieces' draws. Its table (made here
// once, the worker alone touches it) lists each piece's static draws.
bool probe_chunk(ProbeJob &job, const void *chunk, const std::uint32_t *mask) {
    auto &c = *const_cast<NativeChunk *>(static_cast<const NativeChunk *>(chunk));
    const std::uint32_t *ops = c.frame.ops.data();
    const std::size_t total = c.frame.ops.size();
    if (c.probe_ops != ops || c.probe_op_count != total || c.probe_starts.size() != c.pieces.size() + 1u) {
        c.probe_entries.clear();
        c.probe_starts.clear();
        for (std::uint32_t p = 0; p < c.pieces.size(); ++p) {
            c.probe_starts.push_back(static_cast<std::uint32_t>(c.probe_entries.size()));
            const std::size_t begin = c.pieces[p], stop = p + 1u < c.pieces.size() ? c.pieces[p + 1u] : total;
            for (std::size_t i = begin; i < stop;) {
                const int n = op_arity(ops[i]);
                if (n < 0) break;
                if (static_cast<Op>(ops[i]) == Op::Draw) {
                    const std::uint32_t *a = ops + i + 1u;
                    if (a[0] == 0u && a[2] >= 256u && a[8] != 0u) {
                        std::uintptr_t pointer;
                        std::memcpy(&pointer, c.frame.data.data() + a[1], sizeof(pointer));
                        c.probe_entries.push_back({reinterpret_cast<const std::uint8_t *>(pointer), a[2], 0u});
                    }
                }
                i += 1u + static_cast<std::size_t>(n);
            }
        }
        c.probe_starts.push_back(static_cast<std::uint32_t>(c.probe_entries.size()));
        c.probe_ops = ops;
        c.probe_op_count = total;
    }
    for (std::uint32_t p = 0; p < c.pieces.size(); ++p) {
        const bool drawn = p == 0u || (mask[(p - 1u) / 32u] & (1u << ((p - 1u) & 31u))) != 0u;
        if (!drawn) continue;
        if (job.gl_at.load(std::memory_order_relaxed) == UINT32_MAX) return false;
        for (std::uint32_t k = c.probe_starts[p]; k < c.probe_starts[p + 1u]; ++k)
            if (!probe_append(job, c.probe_entries[k])) return false;
    }
    return true;
}


// ------------------------------------------------- merged native track draws
// Native track v2 (2026-11-15): the opaque, unlit pieces of the native
// sections are drawn grouped by material (program, texture, every state and
// uniform but the matrices) across the sections played one after another:
// ~4 times fewer draws (PC Compact: ~130 piece draws a frame, ~32 textures).
// Each piece's vertices are put once in world space (float positions, raw
// texcoords and colours) in an arena in GPU memory; a frame appends the
// visible pieces' indices to their group, and the groups are drawn before
// any other op (flush), so blended draws and everything else keep their
// order. The world space positions are computed on the CPU (PSP order:
// row vector x world), the shader then applies the view alone: pixels can
// differ from the per-piece draws by rounding (not to the byte).
// The source vertices are hashed every frame as before; a changed piece is
// converted again. PC: PSPRECOMP_BURNOUT_MERGE=1 / =ab; Vita:
// ux0:data/burnout/merge_track.txt / merge_track_ab.txt.
int merge_setting() {
#if defined(__vita__)
    if (std::FILE *f = std::fopen("ux0:data/burnout/merge_track_ab.txt", "rb")) { std::fclose(f); return 2; }
    if (std::FILE *f = std::fopen("ux0:data/burnout/merge_track.txt", "rb")) { std::fclose(f); return 1; }
    return 0;
#else
    const char *v = std::getenv("PSPRECOMP_BURNOUT_MERGE");
    if (v == nullptr) return 0;
    if (std::strcmp(v, "ab") == 0) return 2;
    return *v == '0' ? 0 : 1;
#endif
}
const int g_merge_setting = merge_setting();
// Diagnosis (tex44: the GPU ~7 ms slower with merging): everything but the
// merged glDrawElements (the track's merged parts not drawn).
bool merge_nodraw_setting() {
#if defined(__vita__)
    if (std::FILE *f = std::fopen("ux0:data/burnout/merge_nodraw.txt", "rb")) { std::fclose(f); return true; }
    return false;
#else
    return std::getenv("PSPRECOMP_BURNOUT_MERGE_NODRAW") != nullptr;
#endif
}
const bool g_merge_nodraw = merge_nodraw_setting();
// Alpha-test (discard) materials merged too (tex45 behaviour, for comparison).
bool merge_discard_setting() {
#if defined(__vita__)
    if (std::FILE *f = std::fopen("ux0:data/burnout/merge_discard.txt", "rb")) { std::fclose(f); return true; }
    return false;
#else
    return std::getenv("PSPRECOMP_BURNOUT_MERGE_WITH_DISCARD") != nullptr;
#endif
}
const bool g_merge_discard = merge_discard_setting();
bool merge_active() {
    if (g_merge_setting == 2) return ((g_geometry_frame / 300u) & 1u) != 0u;
    return g_merge_setting == 1;
}

constexpr std::uint32_t kMergeStride = 24u;  // float3 position, float2 texcoord, colour (u16 raw or 8888)
// 64 Ki-vertex pages, each drawn with 16-bit indices from its start: vitaGL
// sets every vertex stream's index source to 16 bits (custom_shaders.c,
// INDICES_SPEEDHACK off), so 32-bit indices past 65535 are not fetched right
// on the Vita (tex42 GPUCRASH; PC GL took them).
constexpr std::uint32_t kMergePage = 1u << 16u;
constexpr std::uint32_t kMergeArenaVertices = 3u << 17u;
static_assert(kMergeArenaVertices % kMergePage == 0u);  // 9 MiB (a full arena starts a new one: every section built again)

struct MergeArena {
    GLuint buffer{};
    // Vita: one buffer per page, wrapping its part of the memory. vitaGL
    // puts an attribute's buffer offset in GXM's 16-bit attribute offset
    // when the attributes share a buffer: a page's offset (1.5 MiB and up)
    // was cut (tex43: wrong vertices, the GPU 13 ms slower).
    std::array<GLuint, (3u << 17u) / (1u << 16u)> pages{};
    std::uint8_t *memory{};  // Vita: GPU-visible memory the buffer wraps
    std::uint32_t used{};
    std::uint64_t epoch{};
};
MergeArena g_merge_arena;
std::vector<std::pair<MergeArena, std::uint64_t>> g_merge_old_arenas;  // freed some frames later
std::uint64_t g_merge_epoch{1u};

struct MergeGroup {
    Frame state;  // the state ops of the material (no matrices, no draw)
    float format[4]{};
    std::array<AttribSetup, 4> attribs{};
    // This flush's indices, per arena page (16-bit, from the page's start).
    std::vector<std::pair<std::uint32_t, std::vector<std::uint16_t>>> pages;
    bool pending{};
};
std::vector<MergeGroup> g_merge_groups;
std::unordered_map<std::uint64_t, std::uint32_t> g_merge_group_ids;
std::vector<std::uint32_t> g_merge_used_groups;  // groups with pending indices
struct MergeStats {
    std::uint64_t pieces{}, merged{}, flushes{}, group_draws{}, converted{}, rebuilt{};
    std::array<std::uint64_t, 10> why{};  // pieces left per piece: see merge_build
    std::uint64_t arenas{}, biggest{};  // arenas begun, most vertices of one draw
    std::uint64_t discard{};  // draws left: an alpha-test shader
} g_merge_stats;
// Merging stopped for good: an arena could not be allocated, or arenas
// filled too fast (tex40 on the Vita: a new 9 MiB arena per piece, 1 s frames).
bool g_merge_off{};
std::uint64_t g_merge_last_arena_frame{~0ull};
std::uint32_t g_merge_quick_arenas{};

void merge_stop(const char *why) {
    if (g_merge_off) return;
    g_merge_off = true;
    char line[200];
#if defined(__vita__)
    // Only the CDRAM pool: vitaGL's RAM pool may have no heap (its memory
    // block failed), and asking its free space then crashes (tex41).
    std::snprintf(line, sizeof(line), "merged track stopped: %s (vitaGL cdram free %u KiB)", why,
                  static_cast<unsigned>(vglMemFree(VGL_MEM_VRAM) / 1024u));
#else
    std::snprintf(line, sizeof(line), "merged track stopped: %s", why);
#endif
    trace(line);
}

bool merge_arena_reserve(std::uint32_t vertices) {
    if (vertices > kMergePage) return false;
    if (g_merge_arena.buffer != 0u && g_merge_arena.used / kMergePage != (g_merge_arena.used + vertices - 1u) / kMergePage)
        g_merge_arena.used = (g_merge_arena.used / kMergePage + 1u) * kMergePage;  // the next page
    if (g_merge_arena.buffer == 0u || g_merge_arena.used + vertices > kMergeArenaVertices) {
        if (g_merge_off || vertices > kMergeArenaVertices) return false;
        // Two arenas begun within a second: the track does not fit, stop.
        if (g_merge_arena.buffer != 0u) {
            g_merge_quick_arenas = g_geometry_frame - g_merge_last_arena_frame < 60u ? g_merge_quick_arenas + 1u : 0u;
            if (g_merge_quick_arenas >= 2u) {
                merge_stop("arenas filling too fast");
                return false;
            }
        }
        g_merge_last_arena_frame = g_geometry_frame;
        ++g_merge_stats.arenas;
        if (g_merge_arena.buffer != 0u) g_merge_old_arenas.push_back({g_merge_arena, g_geometry_frame});
        g_merge_arena = {};
        g_merge_arena.epoch = ++g_merge_epoch;
        glGenBuffers(1, &g_merge_arena.buffer);
        glBindBuffer(GL_ARRAY_BUFFER, g_merge_arena.buffer);
#if defined(__vita__)
        // Our own GPU-visible memory the buffer wraps, written in place
        // (append only: never where a queued frame reads). vitaGL's
        // glBufferSubData copies the whole buffer when it was used in the
        // last frames (6 MiB per piece: tex36 ran out of memory).
        // vitaGL's GPU-mapped pools (vglMalloc tries newlib's heap first).
        // merge_ram.txt (diagnosis, tex47): vitaGL's buffer order (main RAM
        // pools first) instead of CDRAM, as the static geometry's buffers.
        static const bool ram_first = [] {
            if (std::FILE *f = std::fopen("ux0:data/burnout/merge_ram.txt", "rb")) { std::fclose(f); return true; }
            return false;
        }();
        g_merge_arena.memory = ram_first ? nullptr : static_cast<std::uint8_t *>(vglAlloc(kMergeArenaVertices * kMergeStride, VGL_MEM_VRAM));
        if (g_merge_arena.memory == nullptr)
            // vitaGL's own buffer allocation (every GPU-mapped pool in turn).
            g_merge_arena.memory = static_cast<std::uint8_t *>(vglForceAlloc(kMergeArenaVertices * kMergeStride));
        if (g_merge_arena.memory == nullptr) {
            glBindBuffer(GL_ARRAY_BUFFER, 0);
            glDeleteBuffers(1, &g_merge_arena.buffer);
            g_merge_arena.buffer = 0u;
            merge_stop("no memory for an arena");
            return false;
        }
        vglBufferData(GL_ARRAY_BUFFER, g_merge_arena.memory);
        {
            char line[96];
            std::snprintf(line, sizeof(line), "merged track: arena at %p (%s)", static_cast<void *>(g_merge_arena.memory),
                          ram_first ? "vitaGL buffer order" : "CDRAM first");
            trace(line);
        }
        glGenBuffers(static_cast<GLsizei>(g_merge_arena.pages.size()), g_merge_arena.pages.data());
        for (std::size_t k = 0; k < g_merge_arena.pages.size(); ++k) {
            glBindBuffer(GL_ARRAY_BUFFER, g_merge_arena.pages[k]);
            vglBufferData(GL_ARRAY_BUFFER, g_merge_arena.memory + k * kMergePage * kMergeStride);
        }
#else
        glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(kMergeArenaVertices) * kMergeStride, nullptr, GL_STATIC_DRAW);
#endif
        glBindBuffer(GL_ARRAY_BUFFER, 0);
    }
    return true;
}

void merge_free_old_arenas() {
    for (std::size_t k = 0; k < g_merge_old_arenas.size();) {
        if (g_geometry_frame - g_merge_old_arenas[k].second > 4u) {
            MergeArena &a = g_merge_old_arenas[k].first;
#if defined(__vita__)
            // vitaGL's glDeleteBuffers frees the memory a buffer holds, our
            // wrapped arena included: unwrapped first, freed once by us.
            glBindBuffer(GL_ARRAY_BUFFER, a.buffer);
            vglBufferData(GL_ARRAY_BUFFER, nullptr);
            for (const GLuint page : a.pages) {
                glBindBuffer(GL_ARRAY_BUFFER, page);
                vglBufferData(GL_ARRAY_BUFFER, nullptr);
            }
            glBindBuffer(GL_ARRAY_BUFFER, 0);
            glDeleteBuffers(static_cast<GLsizei>(a.pages.size()), a.pages.data());
#endif
            glDeleteBuffers(1, &a.buffer);
#if defined(__vita__)
            if (a.memory != nullptr) vglFree(a.memory);
#endif
            g_merge_old_arenas[k] = g_merge_old_arenas.back();
            g_merge_old_arenas.pop_back();
        } else {
            ++k;
        }
    }
}

float merge_component(const std::uint8_t *p, GLenum type) {
    switch (type) {
    case GL_BYTE: return static_cast<float>(static_cast<std::int8_t>(p[0]));
    case GL_UNSIGNED_BYTE: return static_cast<float>(p[0]);
    case GL_SHORT: { std::int16_t v; std::memcpy(&v, p, 2u); return static_cast<float>(v); }
    case GL_UNSIGNED_SHORT: { std::uint16_t v; std::memcpy(&v, p, 2u); return static_cast<float>(v); }
    default: { float v; std::memcpy(&v, p, 4u); return v; }
    }
}
std::uint32_t merge_component_size(GLenum type) {
    return type == GL_BYTE || type == GL_UNSIGNED_BYTE ? 1u : type == GL_SHORT || type == GL_UNSIGNED_SHORT ? 2u : 4u;
}

// Writes one draw's vertices in world space into the arena; its indices
// (arena vertices) into `indices`. False: left to the per-piece draw.
bool merge_convert(const std::uint32_t *a, const Frame &frame, const float *world, const float format[4],
                   const float origin[3], std::uint32_t &page, std::vector<std::uint16_t> &indices) {
    const std::uint32_t source = a[1], bytes = a[2], stride = a[3] & 0xFFFFu, attribs_at = a[4];
    const std::uint32_t source_stride = (a[3] >> 16u) != 0u ? (a[3] >> 16u) : stride;
    const std::uint32_t runs_at = a[5], run_words = a[6], explicit_at = a[7], index_count = a[8];
    if (a[0] != 0u || source_stride == 0u || index_count == 0u) return false;
    std::uintptr_t pointer;
    std::memcpy(&pointer, frame.data.data() + source, sizeof(pointer));
    const auto *vertices = reinterpret_cast<const std::uint8_t *>(pointer);
    const std::uint32_t count = bytes / source_stride;
    g_merge_stats.biggest = std::max<std::uint64_t>(g_merge_stats.biggest, count);
    if (count == 0u || !merge_arena_reserve(count)) return false;
    std::array<AttribSetup, 4> attribs;
    std::memcpy(attribs.data(), frame.data.data() + attribs_at, sizeof(attribs));
    if (attribs[0].size != 3) return false;
    static std::vector<std::uint8_t> out;
    out.assign(static_cast<std::size_t>(count) * kMergeStride, 0u);
    const std::uint32_t pos_size = merge_component_size(attribs[0].type);
    const std::uint32_t tc_size = attribs[1].size != 0 ? merge_component_size(attribs[1].type) : 0u;
    for (std::uint32_t i = 0; i < count; ++i) {
        const std::uint8_t *v = vertices + static_cast<std::size_t>(i) * source_stride;
        std::uint8_t *o = out.data() + static_cast<std::size_t>(i) * kMergeStride;
        const float x = merge_component(v + attribs[0].offset, attribs[0].type) * format[0];
        const float y = merge_component(v + attribs[0].offset + pos_size, attribs[0].type) * format[0];
        const float z = merge_component(v + attribs[0].offset + 2u * pos_size, attribs[0].type) * format[0];
        // The section's own space, then the space common to the sections.
        const float p[3]{(x * world[0] + y * world[3] + z * world[6] + world[9]) + origin[0],
                         (x * world[1] + y * world[4] + z * world[7] + world[10]) + origin[1],
                         (x * world[2] + y * world[5] + z * world[8] + world[11]) + origin[2]};
        std::memcpy(o, p, 12u);
        if (tc_size != 0u) {
            const float uv[2]{merge_component(v + attribs[1].offset, attribs[1].type),
                              merge_component(v + attribs[1].offset + tc_size, attribs[1].type)};
            std::memcpy(o + 12u, uv, 8u);
        }
        if (attribs[2].size == 4) std::memcpy(o + 20u, v + attribs[2].offset, 4u);
        else if (attribs[2].size == 1) std::memcpy(o + 20u, v + attribs[2].offset, 2u);
    }
    const std::uint32_t base = g_merge_arena.used;
#if defined(__vita__)
    sceClibMemcpy(g_merge_arena.memory + static_cast<std::size_t>(base) * kMergeStride, out.data(), out.size());
#else
    glBindBuffer(GL_ARRAY_BUFFER, g_merge_arena.buffer);
    glBufferSubData(GL_ARRAY_BUFFER, static_cast<GLintptr>(base) * kMergeStride, static_cast<GLsizeiptr>(out.size()), out.data());
    glBindBuffer(GL_ARRAY_BUFFER, 0);
#endif
    g_merge_arena.used += count;
    static std::vector<std::uint16_t> expanded;
    expanded.resize(index_count);
    expand_indices(expanded.data(), reinterpret_cast<const std::uint32_t *>(frame.data.data() + runs_at), run_words,
                   reinterpret_cast<const std::uint16_t *>(frame.data.data() + explicit_at));
    indices.resize(index_count);
    for (std::uint32_t i = 0; i < index_count; ++i) {
        // An index past this draw's vertices would read another draw's (or,
        // at the arena's end, memory the GPU may not read): left per piece.
        if (expanded[i] >= count) {
            static unsigned reported = 0u;
            if (reported++ < 8u) std::fprintf(stderr, "[merge] draw index %u past its %u vertices\n", expanded[i], count);
            g_merge_arena.used = base;
            return false;
        }
        indices[i] = static_cast<std::uint16_t>(base % kMergePage + expanded[i]);
    }
    page = base / kMergePage;
    ++g_merge_stats.converted;
    return true;
}

// One Draw of a piece, merged: its group and arena indices.
struct MergeDraw {
    std::uint32_t group{};
    const std::uint32_t *op{};  // the Draw op (args after it) in the chunk's frame
    const float *world{};       // 12 floats (rows), in the chunk's template
    std::uint32_t page{};  // arena page of its vertices
    std::vector<std::uint16_t> indices;  // from the page's start
    std::uint64_t source_hash{};
    std::uint64_t source_probe{};  // probe_hash: checked every frame, the full hash 1 frame in 32
    const std::uint8_t *source{};
    std::uint32_t source_bytes{};
};
struct MergePiece {
    bool mergeable{};
    std::vector<MergeDraw> draws;
};
struct MergeChunk {
    std::vector<MergePiece> pieces;
    std::uint64_t epoch{};
    bool built{};
    // The section's origin in the common space: the game gives each section
    // the camera relative to its own origin (the view's translation differs,
    // its rotation is the same), found once from a section already placed.
    bool has_origin{};
    float origin[3]{};       // where its vertices were put: relative to baked_root
    // Sections seen in one pass are linked (union-find with offsets): each
    // has a parent and its origin relative to it; the root's space is the
    // common one. Vertices are put relative to the root at build; another
    // root later (two sets joined) builds the section again.
    struct MergeNode *node{};   // never freed: other sections may hang under it
    const struct MergeNode *baked_root{};
};
struct MergeNode {
    MergeNode *parent{};
    float to_parent[3]{};
};
// The camera of the pending merged draws (all from one pass's plays).
float g_merge_view[16]{}, g_merge_projection[16]{};

bool merge_state_op(Op kind) {
    switch (kind) {
    case Op::Enable: case Op::Disable: case Op::BlendFunc: case Op::BlendEquation: case Op::DepthFunc: case Op::DepthMask:
    case Op::ColorMask: case Op::FrontFace: case Op::StencilFunc: case Op::StencilOp: case Op::StencilMask:
    case Op::UseProgram: case Op::BindTexture: case Op::TexParameter: case Op::Scissor: case Op::Viewport: case Op::Uniform4:
        return true;
    default:
        return false;
    }
}

// The pieces of a chunk: which are mergeable, their groups (made on the way).
void merge_build(NativeChunk &c, MergeChunk &m) {
    m.pieces.assign(c.pieces.size(), {});
    m.epoch = g_merge_arena.epoch;
    m.built = true;
    const std::uint32_t *ops = c.frame.ops.data();
    const std::size_t total = c.frame.ops.size();
    for (std::size_t p = 0; p < c.pieces.size(); ++p) {
        MergePiece &piece = m.pieces[p];
        const std::size_t begin = c.pieces[p], stop = p + 1u < c.pieces.size() ? c.pieces[p + 1u] : total;
        // The state as the piece sets it (latest value of each key).
        std::vector<std::pair<std::uint64_t, const std::uint32_t *>> state;
        const float *world = nullptr;
        bool ok = true, depth = false, blend_known = false, blend = false, stencil = false, has_format = false;
        bool stencil_always = false;  // the stencil test always passes (it only writes a mark)
        for (std::size_t i = begin; i < stop && ok;) {
            const int n = op_arity(ops[i]);
            if (n < 0) { ok = false; ++g_merge_stats.why[0]; break; }
            const Op kind = static_cast<Op>(ops[i]);
            if (kind == Op::UniformMatrix) {
                if (ops[i + 1u] == static_cast<std::uint32_t>(kWorldView)) {
                    world = nullptr;
                    for (const TemplateMatrix &tm : c.t.matrices)
                        if (tm.data_offset == ops[i + 2u]) {
                            static constexpr float kIdentity[12]{1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0};
                            world = tm.batch_world ? kIdentity : tm.world;
                        }
                    if (world == nullptr) ok = false, ++g_merge_stats.why[1];
                } else if (ops[i + 1u] != static_cast<std::uint32_t>(kProjection) &&
                           ops[i + 1u] != static_cast<std::uint32_t>(kWorld) && ops[i + 1u] != static_cast<std::uint32_t>(kTexMatrix)) {
                    ok = false;
                    ++g_merge_stats.why[2];
                }
                // u_world serves lighting and texture generation, u_texmatrix the
                // matrix mapping: both left out by the u_texgen check at the draw.
            } else if (kind == Op::Draw) {
                // A stencil that always passes only marks the pixels: the same
                // mark whatever the order between the material's pieces.
                if (world == nullptr || !depth || !blend_known || blend || (stencil && !stencil_always)) {
                    ok = false;
                    ++g_merge_stats.why[world == nullptr ? 3 : !depth ? 4 : !blend_known ? 5 : blend ? 6 : 7];
                    break;
                }
                has_format = false;
                for (const auto &e : state)
                    if (e.first == (0x300000000ull | static_cast<std::uint32_t>(kFormat))) has_format = true;
                if (!has_format) { ok = false; ++g_merge_stats.why[8]; break; }
                // The material: every state key's value, u_format's position
                // scale left out (the arena holds world positions).
                std::uint64_t key = 0xCBF29CE484222325ull;
                float format[4]{1.0f, 1.0f, 1.0f, 0.0f};
                std::vector<std::pair<std::uint64_t, const std::uint32_t *>> sorted = state;
                std::sort(sorted.begin(), sorted.end(), [](const auto &x, const auto &y) { return x.first < y.first; });
                for (const auto &[k, at] : sorted) {
                    const Op sk = static_cast<Op>(at[0]);
                    std::uint64_t value;
                    if (sk == Op::Uniform4) {
                        const auto *f = reinterpret_cast<const float *>(c.frame.data.data() + at[3]);
                        if (at[1] == static_cast<std::uint32_t>(kFormat)) {
                            std::memcpy(format, f, sizeof(format));
                            const float kept[3]{f[1], f[2], f[3]};
                            value = fnv_words(kept, sizeof(kept), 0x61u);
                        } else {
                            if (at[1] == static_cast<std::uint32_t>(kTexgen) && (f[0] != 0.0f || f[3] != 0.0f)) ok = false;
                            value = fnv_words(f, at[2] * 16u, 0x62u ^ at[2]);
                        }
                    } else {
                        // tex45 on the Vita: merged draws with an alpha-test
                        // (discard) shader cost the GPU ~10 ms a frame (60 % of
                        // the merged triangles on B2/C1_V1): with discard the
                        // tiles' hidden surface removal depends on the draw
                        // order, which merging changes. Left per piece.
                        if (sk == Op::UseProgram && (at[1] & (1u << 17u)) != 0u && !g_merge_discard) {
                            ok = false;
                            ++g_merge_stats.discard;
                        }
                        value = fnv_words(at + 1, static_cast<std::size_t>(op_arity(at[0])) * 4u, 0x63u);
                    }
                    key = (key ^ k) * 0x100000001B3ull;
                    key = (key ^ value) * 0x100000001B3ull;
                }
                if (!ok) break;
                std::array<AttribSetup, 4> attribs;
                std::memcpy(attribs.data(), c.frame.data.data() + ops[i + 5u], sizeof(attribs));
                key = fnv_words(&attribs[1].size, 4u, key);
                key = fnv_words(&attribs[2].size, 4u, key);
                for (int k = 1; k <= 3; ++k)
                    if (attribs[k].size == 0) key = fnv_words(attribs[k].constant, sizeof(attribs[k].constant), key);
                auto [it, fresh] = g_merge_group_ids.try_emplace(key, static_cast<std::uint32_t>(g_merge_groups.size()));
                if (fresh) {
                    MergeGroup &g = g_merge_groups.emplace_back();
                    for (const auto &[k, at] : sorted) {
                        const Op sk = static_cast<Op>(at[0]);
                        const int sn = op_arity(at[0]);
                        if (sk == Op::Uniform4) {
                            const auto *f = c.frame.data.data() + at[3];
                            static constexpr std::uint8_t kPadding[8]{};
                            g.state.data.insert(g.state.data.end(), kPadding, kPadding + ((8u - (g.state.data.size() & 7u)) & 7u));
                            const auto offset = static_cast<std::uint32_t>(g.state.data.size());
                            g.state.data.insert(g.state.data.end(), f, f + at[2] * 16u);
                            g.state.ops.insert(g.state.ops.end(), {at[0], at[1], at[2], offset});
                        } else {
                            g.state.ops.insert(g.state.ops.end(), at, at + 1 + sn);
                        }
                    }
                    g.format[0] = 1.0f;
                    g.format[1] = format[1];
                    g.format[2] = format[2];
                    g.format[3] = format[3];
                    g.attribs[0] = {3, GL_FLOAT, 0u, 0u, {}};
                    g.attribs[1] = attribs[1].size != 0 ? AttribSetup{2, GL_FLOAT, 0u, 12u, {}} : attribs[1];
                    if (attribs[2].size == 4) g.attribs[2] = {4, GL_UNSIGNED_BYTE, 1u, 20u, {}};
                    else if (attribs[2].size == 1) g.attribs[2] = {1, GL_UNSIGNED_SHORT, 0u, 20u, {}};
                    else g.attribs[2] = attribs[2];
                    g.attribs[3] = attribs[3].size != 0 ? AttribSetup{0, 0u, 0u, 0u, {0.0f, 0.0f, 1.0f, 1.0f}} : attribs[3];
                }
                MergeDraw d;
                d.group = it->second;
                d.op = ops + i + 1u;
                d.world = world;
                std::uintptr_t pointer;
                std::memcpy(&pointer, c.frame.data.data() + ops[i + 2u], sizeof(pointer));
                d.source = reinterpret_cast<const std::uint8_t *>(pointer);
                d.source_bytes = ops[i + 3u];
                if (ops[i + 1u] != 0u || attribs[3].size != 0 ||
                    !merge_convert(ops + i + 1u, c.frame, world, format, m.origin, d.page, d.indices)) {
                    ok = false;
                    ++g_merge_stats.why[9];
                    break;
                }
                d.source_hash = fnv(d.source, d.source_bytes, 0x5EEDu);
                d.source_probe = probe_hash(d.source, d.source_bytes);
                piece.draws.push_back(std::move(d));
            } else if (merge_state_op(kind)) {
                std::uint64_t key;
                if (kind == Op::Enable || kind == Op::Disable) {
                    key = 0x100000000ull | ops[i + 1u];
                    if (ops[i + 1u] == GL_DEPTH_TEST) depth = kind == Op::Enable;
                    if (ops[i + 1u] == GL_BLEND) { blend_known = true; blend = kind == Op::Enable; }
                    if (ops[i + 1u] == GL_STENCIL_TEST) stencil = kind == Op::Enable;
                } else if (kind == Op::Uniform4) {
                    key = 0x300000000ull | ops[i + 1u];
                } else if (kind == Op::StencilFunc) {
                    key = 0x200000000ull | ops[i];
                    stencil_always = ops[i + 1u] == GL_ALWAYS;
                } else if (kind == Op::TexParameter) {
                    key = 0x400000000ull | ops[i + 1u];
                } else {
                    key = 0x200000000ull | ops[i];
                }
                bool updated = false;
                for (auto &e : state)
                    if (e.first == key) { e.second = ops + i; updated = true; break; }
                if (!updated) state.push_back({key, ops + i});
            } else {
                ok = false;
            }
            i += 1u + static_cast<std::size_t>(n);
        }
        piece.mergeable = ok && !piece.draws.empty();
        if (!piece.mergeable) piece.draws.clear();
    }
}

void merge_flush() {

    g_merge_pending = false;
    if (g_merge_used_groups.empty()) return;
    ++g_merge_stats.flushes;
    for (const std::uint32_t id : g_merge_used_groups) {
        MergeGroup &g = g_merge_groups[id];
        if (!g.pending) continue;
        g.pending = false;
        replay_range(g.state, g.state.ops.data(), g.state.ops.data() + g.state.ops.size());
        set_slot(kFormat, g.format, 4u, false);
        set_slot(kWorldView, g_merge_view, 16u, true);
        set_slot(kProjection, g_merge_projection, 16u, true);
        bool synced = false;
#if !defined(__vita__)
        // Research: merged groups drawn with an alpha-test (discard) shader.
        static const bool discard_stats = std::getenv("PSPRECOMP_BURNOUT_MERGE_DISCARD") != nullptr;
        if (discard_stats) {
            static std::uint64_t draws = 0u, discards = 0u, tris = 0u, discard_tris = 0u;
            bool discard = false;
            for (std::size_t i = 0; i < g.state.ops.size(); i += 1u + op_arity(g.state.ops[i]))
                if (static_cast<Op>(g.state.ops[i]) == Op::UseProgram && (g.state.ops[i + 1u] & (1u << 17u)) != 0u) discard = true;
            std::size_t n = 0u;
            for (const auto &e : g.pages) n += e.second.size();
            ++draws;
            tris += n / 3u;
            if (discard) { ++discards; discard_tris += n / 3u; }
            if ((draws & 4095u) == 0u)
                std::fprintf(stderr, "[merge] group draws %llu, with discard %llu; triangles %llu, with discard %llu\n",
                             (unsigned long long)draws, (unsigned long long)discards, (unsigned long long)tris, (unsigned long long)discard_tris);
        }
#endif
        for (auto &[page, list] : g.pages) {
            if (list.empty()) continue;
#if defined(__vita__)
            glBindBuffer(GL_ARRAY_BUFFER, g_merge_arena.pages[page]);
            const std::uintptr_t page_at = 0u;
#else
            glBindBuffer(GL_ARRAY_BUFFER, g_merge_arena.buffer);
            const std::uintptr_t page_at = static_cast<std::uintptr_t>(page) * kMergePage * kMergeStride;
#endif
            for (GLuint i = 0; i < 4u; ++i) {
                const AttribSetup &setup = g.attribs[i];
                if (setup.size == 0) {
                    glDisableVertexAttribArray(i);
                    glVertexAttrib4f(i, setup.constant[0], setup.constant[1], setup.constant[2], setup.constant[3]);
                } else {
                    glEnableVertexAttribArray(i);
                    glVertexAttribPointer(i, setup.size, setup.type, setup.normalized != 0u ? GL_TRUE : GL_FALSE,
                                          static_cast<GLsizei>(kMergeStride), reinterpret_cast<const void *>(page_at + setup.offset));
                }
            }
            if (!synced) {
                sync_uniforms();
                synced = true;
            }
#if !defined(__vita__)
            // PC check: every index inside the arena's written part.
            for (const std::uint16_t index : list)
                if (page * kMergePage + index >= g_merge_arena.used) {
                    static unsigned reported = 0u;
                    if (reported++ < 8u)
                        std::fprintf(stderr, "[merge] index %u of page %u past the arena's %u vertices\n", index, page, g_merge_arena.used);
                    break;
                }
#endif
            const std::size_t index_bytes = list.size() * sizeof(std::uint16_t);
            const void *indices = list.data();
#if defined(__vita__)
            if (void *gpu = vglAllocFromScratch(index_bytes)) {
                sceClibMemcpy(gpu, list.data(), index_bytes);
                glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, g_index_buffer);
                vglBufferData(GL_ELEMENT_ARRAY_BUFFER, gpu);
                indices = nullptr;
            } else {
                glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
            }
#else
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
#endif
#if !defined(__vita__)
            merge_state_stats("merged");
#endif
            // merge_chunk.txt (diagnosis, tex48): each merged list drawn in
            // slices of 3072 indices, as the pieces' own draws' sizes.
            static const bool sliced = [] {
#if defined(__vita__)
                if (std::FILE *f = std::fopen("ux0:data/burnout/merge_chunk.txt", "rb")) { std::fclose(f); return true; }
                return false;
#else
                return std::getenv("PSPRECOMP_BURNOUT_MERGE_CHUNK") != nullptr;
#endif
            }();
            if (g_merge_nodraw) {
            } else if (!sliced) {
                glDrawElements(GL_TRIANGLES, static_cast<GLsizei>(list.size()), GL_UNSIGNED_SHORT, indices);
            } else {
                for (std::size_t at = 0; at < list.size(); at += 3072u) {
                    const std::size_t n = std::min<std::size_t>(3072u, list.size() - at);
                    glDrawElements(GL_TRIANGLES, static_cast<GLsizei>(n), GL_UNSIGNED_SHORT,
                                   reinterpret_cast<const void *>(reinterpret_cast<std::uintptr_t>(indices) + at * sizeof(std::uint16_t)));
                }
            }
            ++g_gl_frame_draws;
            g_gl_draws.store(g_gl_draws.load() + 1u);
            ++g_merge_stats.group_draws;
            list.clear();
        }
    }
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
    g_merge_used_groups.clear();

}

void merge_replay_state() {
    if (g_merge_replay.empty()) return;
    // Copied: replay_range may not add to it (nothing is pending now).
    static std::vector<std::pair<const Frame *, const std::uint32_t *>> ops;
    ops.swap(g_merge_replay);
    for (const auto &[f, o] : ops) replay_range(*f, o, o + 1 + op_arity(*o));
    ops.clear();
}

// play_native's merged path: true when it handled the piece (queued).
MergeChunk &merge_chunk_of(NativeChunk &c) {
    if (c.merge == nullptr) {
        c.merge = new MergeChunk;
        c.merge_free = [](void *m) { delete static_cast<MergeChunk *>(m); };
    }
    return *static_cast<MergeChunk *>(c.merge);
}
bool merge_piece(NativeChunk &c, std::uint32_t p) {
    MergeChunk &m = merge_chunk_of(c);
    if (!m.built || m.epoch != g_merge_arena.epoch) {
        if (m.built) ++g_merge_stats.rebuilt;
        // Pending indices point into the arena in use: drawn before a build
        // that may start a new one.
        if (g_merge_pending) {
            merge_flush();
            merge_replay_state();
        }
        merge_build(c, m);
        if (m.epoch != g_merge_arena.epoch) merge_build(c, m);  // a new arena began during the build
    }
    ++g_merge_stats.pieces;
    if (p >= m.pieces.size() || !m.pieces[p].mergeable) return false;
    MergePiece &piece = m.pieces[p];
    // As the native track's textures: a probe every frame, the whole hash
    // now and then (tex44: the whole hash of ~1 MiB of source vertices each
    // frame cost the Vita's GL thread ~7 ms).
    const bool full = ((g_geometry_frame + p) & 31u) == 0u;
    for (MergeDraw &d : piece.draws)
        if (full ? fnv(d.source, d.source_bytes, 0x5EEDu) != d.source_hash
                 : probe_hash(d.source, d.source_bytes) != d.source_probe) {
            // The game rewrote these vertices in place: drawn per piece from now on.
            piece.mergeable = false;
            piece.draws.clear();
            return false;
        }
    for (MergeDraw &d : piece.draws) {
        MergeGroup &g = g_merge_groups[d.group];
        if (!g.pending) {
            g.pending = true;
            g_merge_used_groups.push_back(d.group);
        }
        auto at = std::find_if(g.pages.begin(), g.pages.end(), [&](const auto &e) { return e.first == d.page; });
        if (at == g.pages.end()) at = g.pages.insert(g.pages.end(), {d.page, {}});
        at->second.insert(at->second.end(), d.indices.begin(), d.indices.end());
    }
    g_merge_pending = true;
    ++g_merge_stats.merged;
    return true;
}

std::string merge_report() {
    char line[200];
    const double n = 300.0;
    char line2[480];
    std::snprintf(line2, sizeof(line2), "  merged track (per frame): pieces %.1f, merged %.1f, group draws %.1f, flushes %.1f, converted %.2f, rebuilt %.2f; %zu groups, arena %u vertices, %llu arenas begun%s, biggest draw %llu vertices, %llu discard draws left; left (builds) op %llu world %llu umatrix %llu noworld %llu nodepth %llu noblend %llu blend %llu stencil %llu format %llu convert %llu",
                  g_merge_stats.pieces / n, g_merge_stats.merged / n, g_merge_stats.group_draws / n, g_merge_stats.flushes / n,
                  g_merge_stats.converted / n, g_merge_stats.rebuilt / n, g_merge_groups.size(), g_merge_arena.used,
                  (unsigned long long)g_merge_stats.arenas, g_merge_off ? " (stopped)" : "", (unsigned long long)g_merge_stats.biggest,
                  (unsigned long long)g_merge_stats.discard,
                  (unsigned long long)g_merge_stats.why[0], (unsigned long long)g_merge_stats.why[1], (unsigned long long)g_merge_stats.why[2],
                  (unsigned long long)g_merge_stats.why[3], (unsigned long long)g_merge_stats.why[4], (unsigned long long)g_merge_stats.why[5],
                  (unsigned long long)g_merge_stats.why[6], (unsigned long long)g_merge_stats.why[7], (unsigned long long)g_merge_stats.why[8],
                  (unsigned long long)g_merge_stats.why[9]);
    std::snprintf(line, sizeof(line), "%s", "");
    g_merge_stats = {};
    return line2;
}

// This frame's common camera: the rotation of every section's view, the
// translation of the pass's first section moved to its root's origin.
std::uint64_t g_merge_ref_frame{~0ull};
float g_merge_rotation[12]{};
MergeNode *g_merge_ref{};      // the pass's first section
float g_merge_ref_t[3]{};      // its view's translation

// The root of a section and its origin relative to that root.
MergeNode *merge_root(MergeNode *m, float origin[3]) {
    origin[0] = origin[1] = origin[2] = 0.0f;
    while (m->parent != nullptr) {
        for (int i = 0; i < 3; ++i) origin[i] += m->to_parent[i];
        m = m->parent;
    }
    return m;
}

// False: this section is not merged this frame.
bool merge_set_camera(NativeChunk &c, const float view[16], const float projection[16]) {
    if (g_merge_off) {
        if (g_merge_pending) {
            merge_flush();
            merge_replay_state();
        }
        return false;
    }
    MergeChunk &m = merge_chunk_of(c);
    if (m.node == nullptr) m.node = new MergeNode;
    float rotation[12];
    std::memcpy(rotation, view, sizeof(rotation));
    const bool same = g_merge_ref_frame == g_geometry_frame && std::memcmp(rotation, g_merge_rotation, sizeof(rotation)) == 0 &&
                      std::memcmp(projection, g_merge_projection, sizeof(g_merge_projection)) == 0;
    const float t[3]{view[12], view[13], view[14]};
    if (!same) {
        // Another frame or camera (another pass): what waits goes first.
        if (g_merge_pending) {
            merge_flush();
            merge_replay_state();
        }
        g_merge_ref_frame = g_geometry_frame;
        std::memcpy(g_merge_rotation, rotation, sizeof(rotation));
        std::memcpy(g_merge_projection, projection, sizeof(g_merge_projection));
        g_merge_ref = m.node;
        std::memcpy(g_merge_ref_t, t, sizeof(g_merge_ref_t));
        float origin[3];
        merge_root(m.node, origin);
        // The camera for the root's space: t_root = t - O R.
        std::memcpy(g_merge_view, rotation, sizeof(rotation));
        for (int j = 0; j < 3; ++j)
            g_merge_view[12 + j] = t[j] - (origin[0] * rotation[0 * 4 + j] + origin[1] * rotation[1 * 4 + j] + origin[2] * rotation[2 * 4 + j]);
        g_merge_view[15] = 1.0f;
    }
    float ref_origin[3], origin[3];
    MergeNode *ref_root = merge_root(g_merge_ref, ref_origin);
    MergeNode *root = merge_root(m.node, origin);
    if (root != ref_root) {
        // Joined: this section's set hangs under the reference's root.
        // O_m (rel. ref root) = O_ref + (t_m - t_ref) R^T.
        const float d[3]{t[0] - g_merge_ref_t[0], t[1] - g_merge_ref_t[1], t[2] - g_merge_ref_t[2]};
        float wanted[3];
        for (int i = 0; i < 3; ++i)
            wanted[i] = ref_origin[i] + d[0] * rotation[i * 4 + 0] + d[1] * rotation[i * 4 + 1] + d[2] * rotation[i * 4 + 2];
        // root's offset to ref_root: wanted - origin (m relative to its old root).
        root->parent = ref_root;
        for (int i = 0; i < 3; ++i) root->to_parent[i] = wanted[i] - origin[i];
        root = merge_root(m.node, origin);
    }
    // Vertices put relative to another root (or another place): built again.
    if (m.built && (m.baked_root != root || std::memcmp(m.origin, origin, sizeof(origin)) != 0)) m.built = false;
    std::memcpy(m.origin, origin, sizeof(origin));
    m.has_origin = true;
    m.baked_root = root;
    return true;
}

} // namespace

std::string native_track_report() {
    char line[320];
    const double n = 300.0;
    std::snprintf(line, sizeof(line),
                  "  native track (per frame): calls %.1f, played %.1f (objects %.1f, pieces %.1f, drawn %.1f, %.2f ms), converted %.2f, verified %.2f, mismatches %.2f, rejected %.2f, fallbacks %.2f; %lu sections, %.0f KiB",
                  g_native_stats.calls / n, g_native_stats.plays / n, g_native_stats.object_plays / n, g_native_stats.pieces / n, g_native_stats.pieces_drawn / n,
                  g_native_stats.play_ms / n, g_native_stats.recorded / n, g_native_stats.verified / n, g_native_stats.mismatches / n,
                  g_native_stats.rejected / n, g_native_stats.fallbacks / n, static_cast<unsigned long>(g_native_slots.size()),
                  g_native_bytes / 1024.0);
    std::string out = line;
    char why[240];
    std::size_t chunks = 0u;
    for (const auto &[key, slot] : g_native_slots) chunks += slot.variants.size();
    std::snprintf(why, sizeof(why), "; %lu chunks; fallbacks why: textures %.2f, probe %.2f, periodic %.2f, palette %.2f, records %.2f, check %.2f, vram %.2f",
                  static_cast<unsigned long>(chunks), g_native_stats.why[0] / n, g_native_stats.why[1] / n, g_native_stats.why[2] / n, g_native_stats.why[3] / n,
                  g_native_stats.why[4] / n, g_native_stats.why[5] / n, g_native_stats.why[6] / n);
    out += why;
    {
        static std::uint64_t last_unboxed = 0u;
        std::snprintf(why, sizeof(why), "; without BBOX %.2f", static_cast<double>(g_unboxed_plays - last_unboxed) / n);
        last_unboxed = g_unboxed_plays;
        out += why;
        static std::uint64_t last_masked = 0u;
        std::snprintf(why, sizeof(why), "; entry-masked calls %.1f", static_cast<double>(g_entry_masked_calls - last_masked) / n);
        last_masked = g_entry_masked_calls;
        out += why;
    }
    g_native_stats = {};
    if (g_merge_setting != 0) out += "\n[gl] " + merge_report();
    return out;
}
namespace {

} // namespace

bool native_track_grouping() { return native_track_active(); }
std::uint64_t frame_count() { return g_stats.frames; }

bool templates_active() {
    if (g_templates_setting == 0 || g_thin_foliage || g_merge_cutouts || g_reorder_cutouts || g_gpu_probe || g_all_probe || g_foliage_probe ||
        g_clut_cache_setting != 1)
        return false;
    if (g_templates_setting == 2) return ((g_stats.frames / 300u) & 1u) != 0u;
    return true;
}

// ---------------------------------------------------------------- native meshes
//
// Rendu natif, pieces de voitures et objets poses (2026-11-16). A car part or
// placed object is drawn by its model's list of PRIMs (static vertices, no
// index), called with the material and world matrix set by the caller
// (dessin_sous_objet). Such a list is decoded twice the usual way; when both
// give the same vertices and triangles, they are kept as a NativeMesh, and
// from then on a call of the list (same vertex address and type) is one draw
// of the mesh with the current state: no PRIM read, no vertex copy, and the
// GL thread binds buffers made once (no upload, no hash). The model's vertices
// are hashed each call (the decode read them all anyway); any change converts
// again. PC: PSPRECOMP_BURNOUT_NATIVE_MESH=1 (=ab alternates per 300-frame
// report, =0 off); Vita: native_mesh_ab.txt, no_native_mesh.txt.
int native_mesh_setting() {
#if defined(__vita__)
    if (std::FILE *f = std::fopen("ux0:data/burnout/native_mesh_ab.txt", "rb")) { std::fclose(f); return 2; }
    // On by default since 0.0.83-tex50 (tex49: PC identical to the byte, Vita
    // no regression); no_native_mesh.txt turns it off.
    if (std::FILE *f = std::fopen("ux0:data/burnout/no_native_mesh.txt", "rb")) { std::fclose(f); return 0; }
    return 1;
#else
    const char *v = std::getenv("PSPRECOMP_BURNOUT_NATIVE_MESH");
    if (v == nullptr) return 1;
    if (std::strcmp(v, "ab") == 0) return 2;
    return *v == '0' ? 0 : 1;
#endif
}
const int g_native_mesh_setting = native_mesh_setting();
bool native_mesh_active() {
    if (g_native_mesh_setting == 0 || g_thin_foliage || g_merge_cutouts || g_reorder_cutouts || g_gpu_probe || g_foliage_probe) return false;
    if (g_native_mesh_setting == 2) return ((g_stats.frames / 300u) & 1u) != 0u;
    return true;
}

struct MeshSlot {
    NativeMesh *mesh{};     // verified: drawn by the GL thread
    NativeMesh *pending{};  // first conversion, waiting for a second equal one
    std::uint64_t words{};  // hash of the list's words
    std::uint64_t source{};  // hash of the model's vertices it was made from
    std::uint64_t bones{};   // skinned: hash of the bone matrices it was blended with
    std::uint32_t plays{}, changes{};
    std::uint32_t source_bytes{}, count{}, index_total{}, vertex_alpha{255u}, prims{}, last_prim{}, lit{}, batch_vtype{};
    BatchLayout layout;
    std::uint32_t failures{};
    int eligible{-1};  // 1 PRIMs only, 0 no, -1 not looked at yet
    std::uint64_t last_used{};
    std::uint64_t trusted_frame{};  // tex107: frame its vertices were last hashed equal
    std::uint64_t probe{};          // tex111: hash of three 64-byte samples of its vertices
};
// tex111: a verified mesh's model vertices (static memory) are hashed whole
// once every kMeshFullEvery frames (staggered by slot); in between, three
// 64-byte samples (start, middle, end) are compared (a model streamed in at
// the same address changes them). Core 1 read ~9k vertices of game memory a
// frame for this. Vita no_mesh_probe.txt off; PC PSPRECOMP_BURNOUT_MESH_PROBE=0 off.
constexpr std::uint64_t kMeshFullEvery = 32u;
const int g_mesh_probe_setting = [] {
#if defined(__vita__)
    std::FILE *f = std::fopen("ux0:data/burnout/no_mesh_probe.txt", "rb");
    if (f != nullptr) std::fclose(f);
    return f != nullptr ? 0 : 1;
#else
    const char *v = std::getenv("PSPRECOMP_BURNOUT_MESH_PROBE");
    return v == nullptr ? 1 : std::atoi(v);
#endif
}();
std::uint64_t mesh_probe(const std::uint8_t *source, std::uint32_t bytes) {
    if (bytes <= 192u) return fnv(source, bytes, 0x51A3ull ^ bytes);
    std::uint64_t h = fnv(source, 64u, 0x51A3ull ^ bytes);
    h = fnv(source + ((bytes / 2u) & ~3u), 64u, h);
    return fnv(source + bytes - 64u, 64u, h);
}
std::uint64_t g_mesh_probed{};
std::unordered_map<std::uint64_t, MeshSlot> g_mesh_slots;
std::size_t g_mesh_bytes{};
struct MeshStats {
    std::uint64_t calls{}, plays{}, conversions{}, verified{}, mismatches{}, changed{}, refused{}, vertices{}, skinned{}, bones_moved{};
} g_mesh_stats;

void mesh_free(NativeMesh *mesh, bool sent) {
    if (mesh == nullptr) return;
    if (!sent) {
        delete mesh;
        return;
    }
    g_mesh_bytes -= std::min(g_mesh_bytes, mesh->vertices.size() + mesh->indices.size() * 2u);
    // The GL thread may still have frames drawing it: freed there, in order.
    const auto pointer = reinterpret_cast<std::uintptr_t>(mesh);
    record(Op::FreeMesh, {record_data(&pointer, sizeof(pointer))});
}

void mesh_sweep() {
    static std::uint64_t last = 0u;
    if (g_stats.frames - last < 300u) return;
    last = g_stats.frames;
    for (auto it = g_mesh_slots.begin(); it != g_mesh_slots.end();) {
        MeshSlot &slot = it->second;
        if (g_stats.frames - slot.last_used > 600u) {
            mesh_free(slot.mesh, true);
            mesh_free(slot.pending, false);
            it = g_mesh_slots.erase(it);
        } else {
            ++it;
        }
    }
}

// The batch the list's PRIMs left (decoded from an empty batch, one draw), as
// a mesh; nullptr when it is not one.
NativeMesh *mesh_capture(MeshSlot &slot) {
    if (g_batch_runs.empty() || g_batch_count == 0u || g_batch_world) return nullptr;
    auto *mesh = new NativeMesh;
    const std::uint32_t stride = g_layout.stride;
    mesh->vertices.resize(static_cast<std::size_t>(g_batch_count) * stride);
    if (g_batch_in_place != nullptr) {
        const std::uint32_t source_stride = batch_source_stride();
        if (source_stride == 0u) {
            std::memcpy(mesh->vertices.data(), g_batch_in_place, mesh->vertices.size());
        } else {
            for (std::uint32_t i = 0; i < g_batch_count; ++i)
                std::memcpy(mesh->vertices.data() + static_cast<std::size_t>(i) * stride, g_batch_in_place + static_cast<std::size_t>(i) * source_stride,
                            source_stride);
        }
    } else {
        if (g_batch.size() < mesh->vertices.size()) {
            delete mesh;
            return nullptr;
        }
        std::memcpy(mesh->vertices.data(), g_batch.data(), mesh->vertices.size());
    }
    mesh->indices.resize(g_batch_index_total);
    expand_indices(mesh->indices.data(), g_batch_runs.data(), static_cast<std::uint32_t>(g_batch_runs.size()), g_batch_indices.data());
    slot.count = g_batch_count;
    slot.batch_vtype = g_batch_vtype;
    slot.index_total = g_batch_index_total;
    slot.layout = g_layout;
    // The vertex colours' lowest alpha (the alpha test's bound, see decode_prim).
    slot.vertex_alpha = 255u;
    const std::uint32_t col = (g_batch_vtype >> 2u) & 7u;
    if (col >= 5u)
        for (std::uint32_t i = 0; i < g_batch_count; ++i) {
            const std::uint8_t *at = mesh->vertices.data() + static_cast<std::size_t>(i) * stride + g_layout.col;
            const std::uint32_t a = col == 7u ? at[3] : col == 6u ? (at[1] >> 4u) * 17u : (at[1] & 0x80u) != 0u ? 255u : 0u;
            slot.vertex_alpha = std::min(slot.vertex_alpha, a);
        }
    return mesh;
}

bool same_mesh(const NativeMesh &a, const NativeMesh &b) { return a.vertices == b.vertices && a.indices == b.indices; }

bool native_mesh_run(psprecomp::GuestMemory &memory, const StaticSegment *segments, std::size_t segment_count,
                     const Snapshot &snapshot, const std::uint32_t *records, std::size_t &next_record) {
    if (!native_mesh_active() || !g_drawing || g_cull_end != 0u || g_recording_deferred || !g_deferred_ops.empty() || g_record_desync ||
        g_tpl_recording != nullptr || g_native_recording)
        return false;
    const std::uint32_t vtype = cmd(0x12u);
    // No index, morphs, through; static vertices. Skinned ones (weights) are
    // kept as blended by the bones of their conversion, drawn while the bones
    // are the same.
    if ((vtype & 0x01FE1800u) != 0u || !static_vertices(g_vertex_address)) return false;
    const std::uint32_t weights = ((vtype >> 9u) & 3u) != 0u ? ((vtype >> 14u) & 7u) + 1u : 0u;
    const std::uint64_t bones = weights != 0u ? fnv(reinterpret_cast<const std::uint8_t *>(g_bones.data()), weights * 12u * sizeof(float), 0x5B0E5ull) : 0u;
    const bool flat = (cmd(0x50u) & 1u) == 0u && (cmd(0xD3u) & 1u) == 0u;
    std::uint64_t key = (static_cast<std::uint64_t>(segments[0].address) << 32u | g_vertex_address) * 0x9E3779B97F4A7C15ull;
    key ^= (static_cast<std::uint64_t>(vtype) << 8u | (flat ? 1u : 0u) | static_cast<std::uint64_t>(segment_count) << 40u) * 0xC2B2AE3D27D4EB4Full;
    MeshSlot &slot = g_mesh_slots[key];
    if (slot.eligible == 0 || slot.failures >= 3u) return false;
    // Bones that move between most calls: left to the decode.
    if (slot.changes >= 16u && slot.changes > slot.plays / 4u) return false;
    std::uint64_t words = 0x84222325CBF29CE4ull;
    for (std::size_t k = 0; k < segment_count; ++k) words = fnv(reinterpret_cast<const std::uint8_t *>(segments[k].words), segments[k].count * 4u, words);
    if (slot.eligible < 0 || words != slot.words) {
        if (slot.eligible > 0) {
            mesh_free(slot.mesh, true);
            mesh_free(slot.pending, false);
            slot = MeshSlot{};
        }
        slot.words = words;
        slot.eligible = 0;
        bool prim = false;
        for (std::size_t k = 0; k < segment_count; ++k)
            for (std::uint32_t i = 0; i < segments[k].count; ++i) {
                const std::uint32_t op = segments[k].words[i] >> 24u;
                if (op == 0x04u) prim = true;
                else if (op != 0x00u && op != 0x0Bu) return false;
            }
        if (!prim) return false;
        slot.eligible = 1;
    }
    ++g_mesh_stats.calls;
    slot.last_used = g_stats.frames;
    g_memory = &memory;
    const std::uint32_t vertex_start = g_vertex_address;
    if (slot.mesh != nullptr) {
        const std::uint8_t *source = memory.raw_pointer(vertex_start, slot.source_bytes);
        if (bones != slot.bones) {
            ++slot.changes;
            ++g_mesh_stats.bones_moved;
        } else if (source != nullptr &&
                   ((g_car_trust && slot.trusted_frame != 0u && g_stats.frames - slot.trusted_frame < kCarTrustFrames && (++g_car_mesh_trusted, true)) ||
                    (g_mesh_probe_setting != 0 && slot.trusted_frame != 0u && ((g_stats.frames + key) % kMeshFullEvery) != 0u &&
                     mesh_probe(source, slot.source_bytes) == slot.probe && (++g_mesh_probed, true)) ||
                    (fnv(source, slot.source_bytes, 0x7A3B9C1Dull ^ slot.source_bytes) == slot.source &&
                     (slot.trusted_frame = g_stats.frames, slot.probe = mesh_probe(source, slot.source_bytes), true)))) {
            // Drawn: one batch, the mesh, with the state as it is now.
            flush();
            g_batch_vtype = slot.batch_vtype;
            g_layout = slot.layout;
            g_batch_world = false;
            g_batch_min_alpha = !g_keep_discard && (cmd(0x22u) & 1u) != 0u ? std::min(cmd(0x58u) & 0xFFu, slot.vertex_alpha) : 255u;
            g_batch_count = slot.count;
            g_batch_index_total = slot.index_total;
            g_batch_runs.push_back(0u);
            g_batch_runs.push_back(0u);
            g_mesh_play = slot.mesh;
            flush();
            g_mesh_play = nullptr;
            g_car_trust = false;  // tex107: only the marked sub-object's first model
            g_batch_runs.clear();
            g_batch_count = 0u;
            g_batch_index_total = 0u;
            g_commands[0x04u] = slot.last_prim;
            g_stats.primitives += slot.prims;
            g_stats.lit_vertices += slot.lit;
            g_vertex_address = vertex_start + slot.source_bytes;
            ++g_mesh_stats.plays;
            ++slot.plays;
            if (weights != 0u) ++g_mesh_stats.skinned;
            g_mesh_stats.vertices += slot.count;
            return true;
        } else {
            ++g_mesh_stats.changed;
            slot.trusted_frame = 0u;
        }
        mesh_free(slot.mesh, true);
        slot.mesh = nullptr;
    }
    // Decoded the usual way, from an empty batch; the batch it leaves is the mesh.
    ++g_mesh_stats.conversions;
    flush();
    const std::uint64_t batches = g_stats.batches, prims = g_stats.primitives, lit = g_stats.lit_vertices;
    const std::size_t record_before = next_record;
    for (std::size_t k = 0; k < segment_count; ++k) {
        const StaticSegment &g = segments[k];
        ge_run(memory, g.words, g.count, g.base, g.offset, g.address, snapshot, records, next_record);
    }
    NativeMesh *fresh = nullptr;
    const bool clean = g_drawing && !g_record_desync && next_record == record_before && g_stats.batches == batches &&
                       g_batch_vtype == (weights != 0u ? skinned_vtype(vtype) : vtype) && g_vertex_address > vertex_start && g_mesh_bytes < (8u << 20u);
    if (clean) fresh = mesh_capture(slot);
    flush();
    if (fresh == nullptr) {
        ++g_mesh_stats.refused;
        ++slot.failures;
        return true;
    }
    slot.source_bytes = g_vertex_address - vertex_start;
    slot.prims = static_cast<std::uint32_t>(g_stats.primitives - prims);
    slot.lit = static_cast<std::uint32_t>(g_stats.lit_vertices - lit);
    slot.last_prim = g_commands[0x04u];
    const std::uint8_t *source = memory.raw_pointer(vertex_start, slot.source_bytes);
    if (source == nullptr) {
        delete fresh;
        ++slot.failures;
        return true;
    }
    const std::uint64_t source_hash = fnv(source, slot.source_bytes, 0x7A3B9C1Dull ^ slot.source_bytes);
    if (slot.pending != nullptr && slot.source == source_hash && slot.bones == bones && same_mesh(*slot.pending, *fresh)) {
        delete fresh;
        slot.mesh = slot.pending;
        slot.pending = nullptr;
        slot.trusted_frame = g_stats.frames;
        slot.probe = mesh_probe(source, slot.source_bytes);
        g_mesh_bytes += slot.mesh->vertices.size() + slot.mesh->indices.size() * 2u;
        ++g_mesh_stats.verified;
        return true;
    }
    if (slot.pending != nullptr) {
        ++g_mesh_stats.mismatches;
        ++slot.failures;
        delete slot.pending;
    }
    slot.pending = fresh;
    slot.source = source_hash;
    slot.bones = bones;
    return true;
}

std::string native_mesh_report() {
    char line[320];
    const double n = 300.0;
    std::size_t meshes = 0u;
    for (const auto &[key, slot] : g_mesh_slots) meshes += slot.mesh != nullptr ? 1u : 0u;
    std::snprintf(line, sizeof(line),
                  "  native meshes (per frame): calls %.1f, drawn %.1f (%.1f skinned, %.0f vertices), bones moved %.2f, converted %.2f, verified %.2f, mismatches %.2f, changed %.2f, refused %.2f; %lu meshes, %.0f KiB",
                  g_mesh_stats.calls / n, g_mesh_stats.plays / n, g_mesh_stats.skinned / n, g_mesh_stats.vertices / n, g_mesh_stats.bones_moved / n, g_mesh_stats.conversions / n, g_mesh_stats.verified / n,
                  g_mesh_stats.mismatches / n, g_mesh_stats.changed / n, g_mesh_stats.refused / n, static_cast<unsigned long>(meshes), g_mesh_bytes / 1024.0);
    {
        static std::uint64_t last_probed = 0u;
        const std::size_t used = std::strlen(line);
        std::snprintf(line + used, sizeof(line) - used, "; sampled only %.1f", static_cast<double>(g_mesh_probed - last_probed) / n);
        last_probed = g_mesh_probed;
    }
    g_mesh_stats = {};
    return line;
}

// ---------------------------------------------------------------- native car records
//
// tex136 (native cars, records): dessin_sous_objet, native on the game's
// core, leaves one NOP (kCarRecordTag | sequence) where its vertex address,
// vertex type and CALL or PRIM were, and the model in a CarRecord. The model
// (static vertices, a list of PRIMs) becomes a NativeMesh once, read straight
// from game memory (no GE words, no snapshot record, no PRIM decode); each
// draw then compares three 64-byte samples of its vertices (a model loaded
// at the same address changes them) and one mesh a frame is hashed whole.
// Drawn with the GE state of the moment like any batch (the words around the
// record: texture, blending, world matrix).
constexpr std::uint32_t kCarRingSize = 2048u;  // ~150 records a frame (~560 bytes each): over 10 frames of slack
std::array<CarRecord, kCarRingSize> g_car_ring;
std::atomic<std::uint32_t> g_car_next{1u};
// The state for the next record (game thread only).
std::uint32_t g_car_pending[kCarStateMax];
std::uint32_t g_car_pending_count{};

std::uint32_t car_record_push(const CarRecord &record) { return car_record_push(record, record.bones); }

// gxm30 (Doro's rule): the game thread waits before writing over a record
// the decode thread has not read yet (busy moments: up to 250 records a
// frame, the ring a few frames deep; the lost draws were cars flickering).
// Bounded (4 ms), and not again while the decode thread has not moved (it
// skips whole frames when behind: those records are never read).
std::atomic<std::uint32_t> g_car_seen{0u};  // decode thread: the last record read

std::uint32_t car_record_push(const CarRecord &record, const float *bones) {
    const std::uint32_t sequence = g_car_next.fetch_add(1u, std::memory_order_relaxed);
    constexpr std::uint32_t kCarRingMargin = 64u;  // a group's records follow its head
    if (sequence - g_car_seen.load(std::memory_order_acquire) >= kCarRingSize - kCarRingMargin) {
        static std::uint32_t gave_up_at = ~0u;
        const std::uint32_t seen = g_car_seen.load(std::memory_order_acquire);
        if (seen != gave_up_at) {
            const double started = host_now_ms();
            while (sequence - g_car_seen.load(std::memory_order_acquire) >= kCarRingSize - kCarRingMargin) {
                if (host_now_ms() - started > 4.0) {
                    gave_up_at = g_car_seen.load(std::memory_order_relaxed);
                    std::fprintf(stderr, "[car] ring full: the decode thread is %u records behind, writing over\n",
                                 sequence - gave_up_at);
                    break;
                }
                host_sleep_ms(0.05);
            }
        }
    }
    CarRecord &slot = g_car_ring[sequence % kCarRingSize];
    // gxm5: the header, then only the bones the kind uses (a world matrix:
    // 12 floats; a skinned draw: 72; none otherwise).
    slot.kind = record.kind;
    slot.group = record.group;
    slot.dynamic = record.dynamic;
    slot.deferred = record.deferred;
    slot.inputs = record.inputs;
    std::memcpy(slot.picks, record.picks, sizeof(slot.picks));
    slot.vertices = record.vertices;
    slot.call = record.call;
    slot.count = record.count;
    slot.vtype = record.vtype;
    if (record.kind == CarKind::World) std::memcpy(slot.bones, bones, 12u * sizeof(float));
    else if (record.kind == CarKind::Draw && ((record.vtype >> 9u) & 3u) != 0u && record.deferred == 0u) std::memcpy(slot.bones, bones, sizeof(slot.bones));
    slot.sequence = sequence;
    slot.state_count = static_cast<std::uint8_t>(g_car_pending_count);
    std::memcpy(slot.state, g_car_pending, g_car_pending_count * sizeof(std::uint32_t));
    g_car_pending_count = 0u;
    // The decode thread reads it after the list is handed over (a system
    // call later); the fence keeps the record ahead of the NOP.
    std::atomic_thread_fence(std::memory_order_release);
    return kCarRecordTag | (sequence & kCarRecordMask);
}

// gxm24: bone inputs copied by the game thread, the bones made here.
// gxm25: the inputs go into one float ring (S, A, then only the entries the
// call uses), headers apart; a header remembers where its floats start and
// the decode thread checks they were not written over since (the 1024-block
// ring of gxm24 lost draws in busy moments of the player's race).
constexpr std::uint64_t kCarBoneFloats = 1u << 19;   // 2 MiB of floats (~20 frames of a busy race)
constexpr std::uint32_t kCarBoneHeads = 8192u;
struct CarBoneHead {
    std::uint32_t sequence{};
    std::uint32_t count{};
    std::uint64_t at{};
    // gxm29: the bones of each entry made by the GE front end thread (core 3)
    // before the list is walked; == sequence once they are there.
    std::atomic<std::uint32_t> ready{0u};
};
std::atomic<std::uint32_t> g_car_bone_published{0u};
// gxm27: allocated on first use (only with defer_bones.txt): as static
// arrays (2.1 MiB) they came with periodic hitches in gxm25/gxm26 even when
// unused (the app's memory is tight).
std::atomic<float *> g_car_bone_floats{nullptr};
std::atomic<CarBoneHead *> g_car_bone_heads{nullptr};
std::atomic<std::uint64_t> g_car_bone_written{0u};
std::uint32_t g_car_bone_next = 1u;  // game thread only

std::uint32_t car_bone_inputs_push(const float s[16], const float a[12], const float (*entries)[16], std::uint32_t count) {
    if (g_car_bone_floats.load(std::memory_order_relaxed) == nullptr) {
        g_car_bone_heads.store(new CarBoneHead[kCarBoneHeads], std::memory_order_release);
        g_car_bone_floats.store(new float[kCarBoneFloats], std::memory_order_release);
    }
    float *const ring = g_car_bone_floats.load(std::memory_order_relaxed);
    CarBoneHead *const heads = g_car_bone_heads.load(std::memory_order_relaxed);
    const std::uint32_t sequence = g_car_bone_next++;
    // S (16), A (12), the entries (16 each), then room for their bones (12 each).
    const std::uint64_t need = 28u + static_cast<std::uint64_t>(count) * 28u;
    std::uint64_t at = g_car_bone_written.load(std::memory_order_relaxed);
    if ((at % kCarBoneFloats) + need > kCarBoneFloats) at += kCarBoneFloats - at % kCarBoneFloats;  // wrap whole
    float *out = ring + at % kCarBoneFloats;
    std::memcpy(out, s, 16u * sizeof(float));
    std::memcpy(out + 16u, a, 12u * sizeof(float));
    std::memcpy(out + 28u, entries, count * 16u * sizeof(float));
    CarBoneHead &head = heads[sequence % kCarBoneHeads];
    head.count = count;
    head.at = at;
    head.sequence = sequence;
    g_car_bone_written.store(at + need, std::memory_order_release);
    g_car_bone_published.store(sequence, std::memory_order_release);
    return sequence;
}

// gxm29 (GE front end thread, core 3, once per list): the bones of every
// published block, so that the decode thread (core 1) only copies them.
void car_bones_precompute() {
    float *const ring = g_car_bone_floats.load(std::memory_order_acquire);
    CarBoneHead *const heads = g_car_bone_heads.load(std::memory_order_acquire);
    if (ring == nullptr || heads == nullptr) return;
    static std::uint32_t done = 0u;  // this thread only
    const std::uint32_t last = g_car_bone_published.load(std::memory_order_acquire);
    if (last - done > kCarBoneHeads) done = last - kCarBoneHeads;
    while (done != last) {
        ++done;
        CarBoneHead &head = heads[done % kCarBoneHeads];
        if (head.sequence != done) continue;
        float *const in = ring + head.at % kCarBoneFloats;
        float *const out = in + 28u + head.count * 16u;
        for (std::uint32_t slot = 0; slot < head.count; ++slot) car_bone_of(in, in + 28u + slot * 16u, out + slot * 12u);
        head.ready.store(done, std::memory_order_release);
    }
}

std::uint64_t g_car_bones_ready{}, g_car_bones_late{};  // decode thread: records whose bones core 3 had made / not yet
// The record's bones from its inputs (once: the record is marked done).
// false: the inputs were written over (the record is too old).
bool car_bones_resolve(CarRecord &r) {
    if (r.deferred == 0u) return true;
    const float *const ring = g_car_bone_floats.load(std::memory_order_acquire);
    const CarBoneHead *const heads = g_car_bone_heads.load(std::memory_order_acquire);
    if (ring == nullptr || heads == nullptr) return false;
    const CarBoneHead &head = heads[r.inputs % kCarBoneHeads];
    if (head.sequence != r.inputs) return false;
    const std::uint32_t count = head.count;
    const bool made = head.ready.load(std::memory_order_acquire) == r.inputs;  // by core 3
    ++(made ? g_car_bones_ready : g_car_bones_late);  // gxm63: for the log
    const std::uint64_t need = 28u + static_cast<std::uint64_t>(count) * 28u;
    const float *in = ring + head.at % kCarBoneFloats;
    const float *made_bones = in + 28u + count * 16u;
    float bones[72];
    for (std::uint32_t k = 0; k < 6u; ++k) {
        const std::uint32_t slot = r.picks[k];
        if (slot == 0xFFu) std::memcpy(bones + k * 12u, in + 16u, 12u * sizeof(float));
        else if (slot >= count) return false;
        else if (made) std::memcpy(bones + k * 12u, made_bones + slot * 12u, 12u * sizeof(float));
        else car_bone_of(in, in + 28u + slot * 16u, bones + k * 12u);
    }
    // Written over while being read: the result is not trusted.
    if (g_car_bone_written.load(std::memory_order_acquire) - head.at > kCarBoneFloats - need) return false;
    std::memcpy(r.bones, bones, sizeof(bones));
    r.deferred = 0u;
    return true;
}

void car_record_group(std::uint32_t nop, std::uint32_t count) {
    CarRecord &slot = g_car_ring[(nop & kCarRecordMask) % kCarRingSize];
    if ((slot.sequence & kCarRecordMask) == (nop & kCarRecordMask)) slot.group = static_cast<std::uint8_t>(count);
    std::atomic_thread_fence(std::memory_order_release);
}

std::uint32_t car_state_flush() {
    if (g_car_pending_count == 0u) return 0u;
    CarRecord record;
    record.kind = CarKind::State;
    return car_record_push(record);
}

std::uint32_t car_state_put(std::uint32_t word) {
    const std::uint32_t nop = g_car_pending_count == kCarStateMax ? car_state_flush() : 0u;
    g_car_pending[g_car_pending_count++] = word;
    return nop;
}

struct CarMesh {
    NativeMesh *mesh{};
    std::uint32_t source_bytes{}, count{}, index_total{}, prims{}, last_prim{};
    std::uint64_t hash{}, probe{};
    BatchLayout layout;
    std::uint64_t last_used{};
    std::uint64_t trusted_frame{};  // gxm55: last probed (static models)
    bool refused{};
};
std::unordered_map<std::uint64_t, CarMesh> g_car_meshes;
// gxm55: a static car model probed within kCarTrustFrames is not probed
// again (the sweep still hashes one model whole a frame; deformed ones are
// hashed whole each draw). Vita ux0:data/burnout/car_mesh_trust_ab.txt
// alternates per 300 frames, no_car_mesh_trust.txt off (PC:
// PSPRECOMP_BURNOUT_CAR_MESH_TRUST_AB / _NO_CAR_MESH_TRUST).
const int g_car_mesh_trust = [] {
#if defined(__vita__)
    if (std::FILE *f = std::fopen("ux0:data/burnout/car_mesh_trust_ab.txt", "rb")) { std::fclose(f); return 2; }
    if (std::FILE *f = std::fopen("ux0:data/burnout/no_car_mesh_trust.txt", "rb")) { std::fclose(f); return 0; }
#else
    if (std::getenv("PSPRECOMP_BURNOUT_CAR_MESH_TRUST_AB") != nullptr) return 2;
    if (std::getenv("PSPRECOMP_BURNOUT_NO_CAR_MESH_TRUST") != nullptr) return 0;
#endif
    return 1;
}();
bool car_mesh_trust_now() { return g_car_mesh_trust == 1 || (g_car_mesh_trust == 2 && ((g_stats.frames / 300u) & 1u) != 0u); }
std::uint64_t g_car_record_trusted{}, g_car_record_probed{};  // decode thread, for the log
struct CarStats {
    std::uint64_t records{}, drawn{}, hidden{}, made{}, changed{}, refused{}, lost{}, full{}, skinned{}, worlds{}, state_words{};
    // gxm4 (direct car draw, how much it can save): decode thread time in
    // the records, all of it and their state values' part (1 record in 4
    // timed, counted 4 times).
    double ms{}, state_ms{};
} g_car_stats;

// The model's triangles as runs (see expand_indices) and vertex count; false
// when its list holds anything but PRIMs (lists, strips, fans), NOPs and RET.
bool car_model_runs(psprecomp::GuestMemory &memory, const CarRecord &r, std::vector<std::uint32_t> &runs,
                    std::uint32_t &vertices, std::uint32_t &prims, std::uint32_t &last_prim) {
    vertices = prims = 0u;
    last_prim = 0u;
    const auto add = [&](std::uint32_t word) {
        const std::uint32_t kind = (word >> 16u) & 7u, count = word & 0xFFFFu;
        if (kind < 3u || kind > 5u || vertices + count > 65535u) return false;
        if (count >= 3u) {
            runs.push_back(vertices);
            runs.push_back(count | kind << 24u);
        }
        vertices += count;
        ++prims;
        last_prim = word;
        return true;
    };
    if (r.call == 0u) return add(0x04040000u | (r.count & 0xFFFFu));
    for (std::uint32_t i = 0; i < 4096u; ++i) {
        const std::uint8_t *p = memory.raw_pointer(r.call + i * 4u, 4u);
        if (p == nullptr) return false;
        std::uint32_t word;
        std::memcpy(&word, p, 4u);
        const std::uint32_t op = word >> 24u;
        if (op == 0x0Bu) return prims != 0u;
        if (op == 0x04u) {
            if (!add(word)) return false;
        } else if (op != 0x00u) {
            return false;
        }
    }
    return false;
}

// A bone batch's mesh (tex137): its 8-bit weights in the first 8 bytes,
// then the usual batch layout.
constexpr std::uint32_t kWeightBytes = 8u;
bool car_skinned(std::uint32_t vtype) { return ((vtype >> 9u) & 3u) == 1u && ((vtype >> 14u) & 7u) <= 7u; }
BatchLayout car_layout(std::uint32_t vtype) {
    if (((vtype >> 9u) & 3u) == 0u) return batch_layout(vtype);
    BatchLayout layout = batch_layout(vtype & ~0x0001C600u);
    layout.tc += kWeightBytes;
    layout.col += kWeightBytes;
    layout.nrm += kWeightBytes;
    layout.pos += kWeightBytes;
    layout.stride += kWeightBytes;
    layout.same_as_psp = layout.same_offsets = false;
    return layout;
}

CarMesh *car_mesh_make(psprecomp::GuestMemory &memory, const CarRecord &r, CarMesh &slot) {
    std::vector<std::uint32_t> runs;
    std::uint32_t count = 0u, prims = 0u, last_prim = 0u;
    if (!car_model_runs(memory, r, runs, count, prims, last_prim) || count == 0u || runs.empty()) return nullptr;
    const bool skinned = ((r.vtype >> 9u) & 3u) != 0u;
    if (skinned && !car_skinned(r.vtype)) return nullptr;  // 8-bit weights only
    const VertexLayout psp = vertex_layout(r.vtype);
    const BatchLayout layout = car_layout(r.vtype);
    const std::uint32_t source_bytes = count * psp.stride;
    const std::uint8_t *source = memory.raw_pointer(r.vertices, source_bytes);
    if (source == nullptr || g_mesh_bytes > (8u << 20u)) return nullptr;
    auto *mesh = new NativeMesh;
    mesh->vertices.resize(static_cast<std::size_t>(count) * layout.stride);
    if (skinned) {
        const std::uint32_t weights = ((r.vtype >> 14u) & 7u) + 1u;
        BatchLayout fields = layout;  // offsets past the weights, as copy_vertex writes them
        fields.tc -= kWeightBytes;
        fields.col -= kWeightBytes;
        fields.nrm -= kWeightBytes;
        fields.pos -= kWeightBytes;
        for (std::uint32_t i = 0; i < count; ++i) {
            std::uint8_t *out = mesh->vertices.data() + static_cast<std::size_t>(i) * layout.stride;
            const std::uint8_t *in = source + static_cast<std::size_t>(i) * psp.stride;
            std::memset(out, 0, kWeightBytes);
            std::memcpy(out, in, std::min(weights, 6u));  // the weights come first in a PSP vertex
            copy_vertex(out + kWeightBytes, in, fields, psp);
        }
    } else if (layout.same_as_psp) {
        std::memcpy(mesh->vertices.data(), source, mesh->vertices.size());
    } else {
        for (std::uint32_t i = 0; i < count; ++i)
            copy_vertex(mesh->vertices.data() + static_cast<std::size_t>(i) * layout.stride, source + static_cast<std::size_t>(i) * psp.stride, layout, psp);
    }
    std::uint32_t index_total = 0u;
    for (std::size_t k = 1; k < runs.size(); k += 2u) {
        const std::uint32_t n = runs[k] & 0xFFFFFFu, kind = runs[k] >> 24u;
        index_total += kind == 3u ? n / 3u * 3u : (n - 2u) * 3u;
    }
    mesh->indices.resize(index_total);
    expand_indices(mesh->indices.data(), runs.data(), static_cast<std::uint32_t>(runs.size()), nullptr);
    slot.mesh = mesh;
    slot.source_bytes = source_bytes;
    slot.count = count;
    slot.index_total = index_total;
    slot.prims = prims;
    slot.last_prim = last_prim;
    slot.layout = layout;
    slot.hash = fnv(source, source_bytes, 0xCA7ull ^ source_bytes);
    slot.probe = mesh_probe(source, source_bytes);
    g_mesh_bytes += mesh->vertices.size() + mesh->indices.size() * 2u;
    ++g_car_stats.made;
    return &slot;
}

void car_meshes_sweep() {
    static std::uint64_t last = 0u;
    if (g_stats.frames == last) return;
    last = g_stats.frames;
    // One mesh a frame hashed whole (the samples could miss a change).
    static std::size_t turn = 0u;
    if (!g_car_meshes.empty()) {
        auto it = g_car_meshes.begin();
        std::advance(it, static_cast<std::ptrdiff_t>(turn++ % g_car_meshes.size()));
        CarMesh &slot = it->second;
        if (slot.mesh != nullptr && g_memory != nullptr) {
            const std::uint8_t *source = g_memory->raw_pointer(static_cast<std::uint32_t>(it->first), slot.source_bytes);
            ++g_car_stats.full;
            if (source == nullptr || fnv(source, slot.source_bytes, 0xCA7ull ^ slot.source_bytes) != slot.hash) {
                mesh_free(slot.mesh, true);
                slot = CarMesh{};
                ++g_car_stats.changed;
            }
        }
    }
    if (g_stats.frames % 300u != 0u) return;
    for (auto it = g_car_meshes.begin(); it != g_car_meshes.end();) {
        if (g_stats.frames - it->second.last_used > 600u) {
            mesh_free(it->second.mesh, true);
            it = g_car_meshes.erase(it);
        } else {
            ++it;
        }
    }
}

// gxm7: the batches of one skinned sub-object (and those of its reflection
// pass) as one mesh: the batches' vertices one after another, each vertex
// with its batch's first bone column (batch x 18) in its spare weight byte
// (6), and the batches' bones side by side in u_bones. One draw (one flush)
// instead of one per batch; each vertex is skinned by the same bones as
// before.
struct CarGroupPart {
    std::uint32_t address{}, bytes{};
    std::uint64_t probe{}, hash{};
};
struct CarGroup {
    NativeMesh *mesh{};
    std::vector<CarGroupPart> parts;
    std::uint32_t count{}, index_total{}, prims{}, last_prim{}, last_bytes{};
    BatchLayout layout;
    std::uint64_t last_used{};
    std::uint64_t trusted_frame{};  // gxm59: parts last probed (as car_mesh_trust)
    bool refused{};
};
std::unordered_map<std::uint64_t, CarGroup> g_car_groups;
std::uint64_t g_car_group_draws{}, g_car_group_batches{};

bool car_group_make(psprecomp::GuestMemory &memory, const CarRecord *const *records, std::uint32_t n, CarGroup &group) {
    const std::uint32_t vtype = records[0]->vtype;
    const VertexLayout psp = vertex_layout(vtype);
    const BatchLayout layout = car_layout(vtype);
    const std::uint32_t weights = ((vtype >> 14u) & 7u) + 1u;
    BatchLayout fields = layout;  // offsets past the weights, as copy_vertex writes them
    fields.tc -= kWeightBytes;
    fields.col -= kWeightBytes;
    fields.nrm -= kWeightBytes;
    fields.pos -= kWeightBytes;
    std::vector<std::uint32_t> runs, all_runs;
    std::vector<std::uint8_t> vertices;
    std::uint32_t total = 0u, prims_total = 0u, last_prim = 0u, last_bytes = 0u;
    group.parts.clear();
    for (std::uint32_t b = 0; b < n; ++b) {
        const CarRecord &r = *records[b];
        runs.clear();
        std::uint32_t count = 0u, prims = 0u;
        if (r.vtype != vtype || !car_model_runs(memory, r, runs, count, prims, last_prim) || count == 0u || runs.empty()) return false;
        if (total + count > 65535u) return false;
        const std::uint32_t source_bytes = count * psp.stride;
        const std::uint8_t *source = memory.raw_pointer(r.vertices, source_bytes);
        if (source == nullptr) return false;
        for (std::size_t k = 0; k < runs.size(); k += 2u) {
            all_runs.push_back(runs[k] + total);
            all_runs.push_back(runs[k + 1u]);
        }
        const std::size_t first = vertices.size();
        vertices.resize(first + static_cast<std::size_t>(count) * layout.stride);
        for (std::uint32_t i = 0; i < count; ++i) {
            std::uint8_t *out = vertices.data() + first + static_cast<std::size_t>(i) * layout.stride;
            const std::uint8_t *in = source + static_cast<std::size_t>(i) * psp.stride;
            std::memset(out, 0, kWeightBytes);
            std::memcpy(out, in, std::min(weights, 6u));
            out[6] = static_cast<std::uint8_t>(b * 18u);
            copy_vertex(out + kWeightBytes, in, fields, psp);
        }
        group.parts.push_back({r.vertices, source_bytes, mesh_probe(source, source_bytes), fnv(source, source_bytes, 0xCA7ull ^ source_bytes)});
        total += count;
        prims_total += prims;
        last_bytes = source_bytes;
    }
    if (g_mesh_bytes > (8u << 20u)) return false;
    auto *mesh = new NativeMesh;
    mesh->vertices = std::move(vertices);
    std::uint32_t index_total = 0u;
    for (std::size_t k = 1; k < all_runs.size(); k += 2u) {
        const std::uint32_t c = all_runs[k] & 0xFFFFFFu, kind = all_runs[k] >> 24u;
        index_total += kind == 3u ? c / 3u * 3u : (c - 2u) * 3u;
    }
    mesh->indices.resize(index_total);
    expand_indices(mesh->indices.data(), all_runs.data(), static_cast<std::uint32_t>(all_runs.size()), nullptr);
    group.mesh = mesh;
    group.count = total;
    group.index_total = index_total;
    group.prims = prims_total;
    group.last_prim = last_prim;
    group.last_bytes = last_bytes;
    group.layout = layout;
    g_mesh_bytes += mesh->vertices.size() + mesh->indices.size() * 2u;
    ++g_car_stats.made;
    return true;
}

void car_groups_sweep() {
    static std::uint64_t last = 0u;
    if (g_stats.frames == last) return;
    last = g_stats.frames;
    // One group a frame hashed whole (the probes could miss a change).
    static std::size_t turn = 0u;
    if (!g_car_groups.empty() && g_memory != nullptr) {
        auto it = g_car_groups.begin();
        std::advance(it, static_cast<std::ptrdiff_t>(turn++ % g_car_groups.size()));
        CarGroup &group = it->second;
        if (group.mesh != nullptr) {
            ++g_car_stats.full;
            for (const CarGroupPart &part : group.parts) {
                const std::uint8_t *source = g_memory->raw_pointer(part.address, part.bytes);
                if (source == nullptr || fnv(source, part.bytes, 0xCA7ull ^ part.bytes) != part.hash) {
                    mesh_free(group.mesh, true);
                    group = CarGroup{};
                    ++g_car_stats.changed;
                    break;
                }
            }
        }
    }
    if (g_stats.frames % 300u != 0u) return;
    for (auto it = g_car_groups.begin(); it != g_car_groups.end();) {
        if (g_stats.frames - it->second.last_used > 600u) {
            mesh_free(it->second.mesh, true);
            it = g_car_groups.erase(it);
        } else {
            ++it;
        }
    }
}

// The group headed by `head`, its state already set (nothing drawn when its
// records were overwritten).
void car_group_draw(psprecomp::GuestMemory &memory, std::uint32_t tag, const CarRecord &head) {
    const std::uint32_t n = std::min<std::uint32_t>(head.group, kCarGroupMax);
    // gxm26: the head's ring slot written over by the game thread between the
    // caller's check and here (group 0: records[n - 1] read out of the array,
    // the gxm25 crash on the Vita).
    if (n < 2u || (head.sequence & kCarRecordMask) != (tag & kCarRecordMask)) {
        ++g_car_stats.lost;
        return;
    }
    const CarRecord *records[kCarGroupMax];
    std::uint64_t key = 0x9E3779B97F4A7C15ull ^ n;
    for (std::uint32_t b = 0; b < n; ++b) {
        const std::uint32_t sequence = (tag + b) & kCarRecordMask;
        const CarRecord &r = g_car_ring[sequence % kCarRingSize];
        if ((r.sequence & kCarRecordMask) != sequence || r.kind != CarKind::Draw) {
            ++g_car_stats.lost;
            return;
        }
        if (!car_bones_resolve(const_cast<CarRecord &>(r))) {
            ++g_car_stats.lost;
            return;
        }
        records[b] = &r;
        key = (key ^ r.vertices) * 0x100000001B3ull;
        key = (key ^ (r.call != 0u ? r.call : 0x80000000u | r.count)) * 0x100000001B3ull;
        key = (key ^ r.vtype) * 0x100000001B3ull;
    }
    const CarRecord &last_record = *records[n - 1u];
    flush();
    g_commands[0x10u] = 0x10000000u | ((last_record.vertices >> 8u) & 0x00FF0000u);
    g_commands[0x01u] = 0x01000000u | (last_record.vertices & 0x00FFFFFFu);
    g_commands[0x12u] = 0x12000000u | (head.vtype & 0x00FFFFFFu);
    car_groups_sweep();
    CarGroup &group = g_car_groups[key];
    group.last_used = g_stats.frames;
    // gxm59: merged models probed within kCarTrustFrames not probed again
    // (the sweep still hashes one group whole a frame).
    bool deformed = false;
    for (std::uint32_t b = 0; b < n; ++b) deformed = deformed || records[b]->dynamic != 0u;
    if (group.mesh != nullptr && !deformed && group.trusted_frame != 0u && g_stats.frames - group.trusted_frame < kCarTrustFrames &&
        car_mesh_trust_now()) {
        g_car_record_trusted += n;
    } else if (group.mesh != nullptr) {
        g_car_record_probed += n;
        bool same = true;
        for (const CarGroupPart &part : group.parts) {
            const std::uint8_t *source = memory.raw_pointer(part.address, part.bytes);
            if (source == nullptr || mesh_probe(source, part.bytes) != part.probe) {
                mesh_free(group.mesh, true);
                group = CarGroup{};
                group.last_used = g_stats.frames;
                ++g_car_stats.changed;
                same = false;
                break;
            }
        }
        if (same && !deformed) group.trusted_frame = g_stats.frames;
    }
    if (group.mesh == nullptr && (group.refused || !car_group_make(memory, records, n, group))) {
        if (!group.refused) ++g_car_stats.refused;
        group.refused = true;
        return;
    }
    g_vertex_address = last_record.vertices + group.last_bytes;
    g_commands[0x04u] = group.last_prim;
    g_stats.primitives += group.prims;
    if (!g_drawing) {
        ++g_car_stats.hidden;
        return;
    }
    // The GE bone registers as the last batch's words would have left them,
    // and the shader's columns batch after batch.
    std::memcpy(g_bones.data(), last_record.bones, sizeof(last_record.bones));
    g_bone_cursor = 72u;
    for (std::uint32_t b = 0; b < n; ++b)
        for (std::uint32_t k = 0; k < 6u; ++k)
            for (std::uint32_t j = 0; j < 3u; ++j)
                for (std::uint32_t row = 0; row < 4u; ++row)
                    g_skin_columns[((b * 6u + k) * 3u + j) * 4u + row] = records[b]->bones[k * 12u + row * 3u + j];
    g_skin_vec4s = 18u * n;
    g_car_stats.skinned += n;
    g_batch_skin = true;
    g_batch_vtype = head.vtype & 0x00FFFFFFu;
    g_layout = group.layout;
    g_batch_world = false;
    g_batch_min_alpha = !g_keep_discard && (cmd(0x22u) & 1u) != 0u ? (cmd(0x58u) & 0xFFu) : 255u;
    g_batch_count = group.count;
    g_batch_index_total = group.index_total;
    g_batch_runs.push_back(0u);
    g_batch_runs.push_back(0u);
    g_mesh_play = group.mesh;
    if (g_car_timed) g_car_flush_ms[6] += (host_now_ms() - g_car_pre_started) * 4.0;
    g_car_flush = true;
    flush();
    g_car_flush = false;
    g_mesh_play = nullptr;
    g_batch_skin = false;
    g_skin_vec4s = 18u;
    g_batch_runs.clear();
    g_batch_count = 0u;
    g_batch_index_total = 0u;
    g_car_stats.drawn += n;
    ++g_car_group_draws;
    g_car_group_batches += n;
}

void car_record_draw_body(psprecomp::GuestMemory &memory, std::uint32_t tag);

void car_record_draw(psprecomp::GuestMemory &memory, std::uint32_t tag) {
    static std::uint32_t n = 0u;
    const bool timed = (n++ & 3u) == 0u;
    g_car_timed = timed && g_car_detail;
    const double started = timed ? host_now_ms() : 0.0;
    const std::uint32_t outer = phase;
    phase = 22u;  // gxm5: car records outside flush (state values, mesh lookup)
    phase_car = 32u;
    car_record_draw_body(memory, tag);
    phase_car = 0u;
    phase = outer;
    if (timed) g_car_stats.ms += (host_now_ms() - started) * 4.0;
    g_car_timed = false;
}

void car_record_draw_body(psprecomp::GuestMemory &memory, std::uint32_t tag) {
    std::atomic_thread_fence(std::memory_order_acquire);
    // gxm5: read in place (a copy moved ~560 bytes a record).
    const CarRecord &r = g_car_ring[(tag & kCarRecordMask) % kCarRingSize];
    if ((r.sequence & kCarRecordMask) != (tag & kCarRecordMask)) {
        ++g_car_stats.lost;  // overwritten (or a NOP of the game's own): nothing to draw
        return;
    }
    g_car_seen.store(r.sequence, std::memory_order_release);
    ++g_car_stats.records;
    g_memory = &memory;
    // tex142: the record's state (texture, blending, light, reflection) as
    // the registers its words would have set, in their order (a pending
    // batch is flushed by the first change, as for list words).
    const double state_started = g_car_timed ? host_now_ms() : 0.0;
    for (std::uint32_t i = 0; i < r.state_count; ++i) ge_command(memory, r.state[i], 0u, 0u);
    if (g_car_timed) g_car_stats.state_ms += (host_now_ms() - state_started) * 4.0;
    if (g_car_timed) g_car_pre_started = host_now_ms();
    g_car_stats.state_words += r.state_count;
    if (r.kind == CarKind::State) return;
    if (r.kind == CarKind::World) {
        // tex141: dessin_objet's world matrix (the 0x3A and twelve 0x3B words).
        flush();
        std::memcpy(g_world.data(), r.bones, 12u * sizeof(float));
        g_world_cursor = 12u;
        g_commands[0x3Au] = 0x3A000000u;
        g_commands[0x3Bu] = 0x3B000000u | (std::bit_cast<std::uint32_t>(r.bones[11]) >> 8u);
        ++g_car_stats.worlds;
        return;
    }
    if (r.group > 1u && car_skinned(r.vtype)) {
        car_group_draw(memory, tag, r);  // gxm7
        return;
    }
    // What the replaced words left in the registers: BASE, VADDR, VTYPE.
    flush();
    g_commands[0x10u] = 0x10000000u | ((r.vertices >> 8u) & 0x00FF0000u);
    g_commands[0x01u] = 0x01000000u | (r.vertices & 0x00FFFFFFu);
    g_commands[0x12u] = 0x12000000u | (r.vtype & 0x00FFFFFFu);
    g_vertex_address = r.vertices;
    car_meshes_sweep();
    // Keyed by vertex address (the sweep reads it back from the key) and list.
    const std::uint64_t key = (static_cast<std::uint64_t>(r.call != 0u ? r.call : 0x80000000u | r.count) ^ (r.vtype << 16u)) << 32u | r.vertices;
    CarMesh &slot = g_car_meshes[key];
    slot.last_used = g_stats.frames;
    if (slot.mesh != nullptr && r.dynamic == 0u && slot.trusted_frame != 0u && g_stats.frames - slot.trusted_frame < kCarTrustFrames &&
        car_mesh_trust_now()) {
        ++g_car_record_trusted;  // gxm55
    } else if (slot.mesh != nullptr) {
        const std::uint8_t *source = memory.raw_pointer(r.vertices, slot.source_bytes);
        // gxm21: deformed vertices (r.dynamic) are hashed whole, not sampled.
        ++g_car_record_probed;
        if (source == nullptr || (r.dynamic != 0u ? fnv(source, slot.source_bytes, 0xCA7ull ^ slot.source_bytes) != slot.hash
                                                  : mesh_probe(source, slot.source_bytes) != slot.probe)) {
            mesh_free(slot.mesh, true);
            slot = CarMesh{};
            slot.last_used = g_stats.frames;
            ++g_car_stats.changed;
        } else if (r.dynamic == 0u) {
            slot.trusted_frame = g_stats.frames;
        }
    }
    if (slot.mesh == nullptr && (slot.refused || car_mesh_make(memory, r, slot) == nullptr)) {
        if (!slot.refused) ++g_car_stats.refused;
        slot.refused = true;
        return;
    }
    g_vertex_address = r.vertices + slot.source_bytes;
    g_commands[0x04u] = slot.last_prim;
    g_stats.primitives += slot.prims;
    if (!g_drawing) {
        ++g_car_stats.hidden;
        return;
    }
    const bool skinned = ((r.vtype >> 9u) & 3u) != 0u;
    if (skinned && !car_bones_resolve(const_cast<CarRecord &>(r))) {  // gxm24: bones made here
        ++g_car_stats.lost;
        return;
    }
    if (skinned) {
        // The GE's bone registers as the words would have left them, and
        // the shader's columns (bone k, column j: rows 0-3 of column j).
        std::memcpy(g_bones.data(), r.bones, sizeof(r.bones));
        g_bone_cursor = 72u;
        for (std::uint32_t k = 0; k < 6u; ++k)
            for (std::uint32_t j = 0; j < 3u; ++j)
                for (std::uint32_t row = 0; row < 4u; ++row) g_skin_columns[(k * 3u + j) * 4u + row] = r.bones[k * 12u + row * 3u + j];
        g_skin_vec4s = 18u;
        ++g_car_stats.skinned;
    }
    g_batch_skin = skinned;
    g_batch_vtype = r.vtype & 0x00FFFFFFu;
    g_layout = slot.layout;
    g_batch_world = false;
    g_batch_min_alpha = !g_keep_discard && (cmd(0x22u) & 1u) != 0u ? (cmd(0x58u) & 0xFFu) : 255u;
    g_batch_count = slot.count;
    g_batch_index_total = slot.index_total;
    g_batch_runs.push_back(0u);
    g_batch_runs.push_back(0u);
    g_mesh_play = slot.mesh;
    if (g_car_timed) g_car_flush_ms[6] += (host_now_ms() - g_car_pre_started) * 4.0;
    g_car_flush = true;
    flush();
    g_car_flush = false;
    g_mesh_play = nullptr;
    g_batch_skin = false;
    g_batch_runs.clear();
    g_batch_count = 0u;
    g_batch_index_total = 0u;
    ++g_car_stats.drawn;
}

std::string car_records_report() {
    char line[512];
    const double n = 300.0;
    std::snprintf(line, sizeof(line),
                  "  car records (per frame): %.1f (%.1f world matrices, %.0f state values), drawn %.1f (%.1f skinned), hidden %.1f, meshes made %.2f, changed %.2f, refused %.2f, lost %.2f, hashed whole %.2f; %lu meshes; decode time %.2f ms/frame (state values %.2f)",
                  g_car_stats.records / n, g_car_stats.worlds / n, g_car_stats.state_words / n, g_car_stats.drawn / n, g_car_stats.skinned / n, g_car_stats.hidden / n, g_car_stats.made / n, g_car_stats.changed / n,
                  g_car_stats.refused / n, g_car_stats.lost / n, g_car_stats.full / n, static_cast<unsigned long>(g_car_meshes.size()), g_car_stats.ms / n, g_car_stats.state_ms / n);
    std::string out = line;
    std::snprintf(line, sizeof(line), "; gxm7 merged draws %.1f (%.1f batches); gxm55 models trusted %.1f, probed %.1f (%s)", g_car_group_draws / n,
                  g_car_group_batches / n, g_car_record_trusted / n, g_car_record_probed / n, car_mesh_trust_now() ? "on" : "off");
    out += line;
    g_car_record_trusted = g_car_record_probed = 0u;
    std::snprintf(line, sizeof(line), "; gxm63 bones made by core 3 %.1f, made here %.1f", g_car_bones_ready / n, g_car_bones_late / n);
    out += line;
    g_car_bones_ready = g_car_bones_late = 0u;
    std::snprintf(line, sizeof(line), "; gxm50 car draw (ms/frame): before the flush %.2f, flush %.2f (target %.2f, matrices %.2f, vertex state+bones %.2f, texture %.2f, other state %.2f, draw record %.2f)",
                  g_car_flush_ms[6] / n, g_car_flush_ms[7] / n, g_car_flush_ms[0] / n, g_car_flush_ms[1] / n, g_car_flush_ms[2] / n,
                  g_car_flush_ms[3] / n, g_car_flush_ms[4] / n, g_car_flush_ms[5] / n);
    out += line;
    for (double &v : g_car_flush_ms) v = 0.0;
    g_car_group_draws = g_car_group_batches = 0u;
    g_car_stats = {};
    return out;
}

// The runs of one call of a cached static sub-list (see the templates
// above): one template for the whole call (0.0.83-tex11 made one per run,
// ~20 words each on average: the fixed cost of each outweighed the decode).
void ge_run_static(psprecomp::GuestMemory &memory, const StaticSegment *segments, std::size_t segment_count,
                   const Snapshot &snapshot, const std::uint32_t *records, std::size_t &next_record) {
    mesh_sweep();
    if (native_mesh_run(memory, segments, segment_count, snapshot, records, next_record)) return;
    if (native_track_run(memory, segments, segment_count, snapshot, records, next_record)) return;
#if !defined(__vita__)
    // Research (PSPRECOMP_BURNOUT_STATIC_STATS): the static calls decoded the
    // usual way, by list region (1 MiB) and kind (PRIMs only or not).
    static const bool research = std::getenv("PSPRECOMP_BURNOUT_STATIC_STATS") != nullptr;
    if (research) {
        static std::map<std::uint32_t, std::array<std::uint64_t, 3>> regions;  // calls, words, PRIMs
        static std::uint64_t last_frame = 0u;
        bool other = false;
        std::uint64_t words = 0u, prims = 0u;
        for (std::size_t k = 0; k < segment_count; ++k)
            for (std::uint32_t i = 0; i < segments[k].count; ++i) {
                const std::uint32_t op = segments[k].words[i] >> 24u;
                if (op == 0x04u) ++prims;
                else if (op != 0x0Bu && op != 0x00u) other = true;
                ++words;
            }
        const std::uint32_t key = ((segments[0].address >> 20u) & 0xFFFu) << 1u | (other ? 1u : 0u);
        auto &r = regions[key];
        ++r[0]; r[1] += words; r[2] += prims;
        if (g_stats.frames / 300u != last_frame / 300u) {
            std::string line = "[static] decoded per frame (region/kind: calls words PRIMs):";
            for (const auto &[k, v] : regions) {
                char b[96];
                std::snprintf(b, sizeof(b), " %03X%s %.1f %.0f %.0f", k >> 1u, (k & 1u) ? "s" : "p", v[0] / 300.0, v[1] / 300.0, v[2] / 300.0);
                line += b;
            }
            std::fprintf(stderr, "%s%c", line.c_str(), 10);
            regions.clear();
        }
        last_frame = g_stats.frames;
    }
#endif
    if (!templates_active() || !g_drawing || g_cull_end != 0u || g_recording_deferred || !g_deferred_ops.empty() || g_record_desync) {
        for (std::size_t k = 0; k < segment_count; ++k) {
            const StaticSegment &g = segments[k];
            ge_run(memory, g.words, g.count, g.base, g.offset, g.address, snapshot, records, next_record);
        }
        return;
    }
    std::uint32_t total = 0u;
    for (std::size_t k = 0; k < segment_count; ++k) total += segments[k].count;
    if (total < 8u) {  // a few state words: their decode costs less than a template's checks
        for (std::size_t k = 0; k < segment_count; ++k) {
            const StaticSegment &g = segments[k];
            ge_run(memory, g.words, g.count, g.base, g.offset, g.address, snapshot, records, next_record);
        }
        return;
    }
    g_memory = &memory;
    ++g_tpl_stats.runs;
    flush();
    template_forget_matrices();
#if defined(PERF_COUNTERS)
    static std::uint32_t timed_runs = 0u;
    const bool timed = (timed_runs++ & 15u) == 0u;
    double mark = timed ? host_now_ms() : 0.0;
    const auto lap = [&](double &into) {
        if (!timed) return;
        const double now = host_now_ms();
        into += (now - mark) * 16.0;
        mark = now;
    };
#else
    const auto lap = [](double &) {};
#endif
    std::uint64_t run = reinterpret_cast<std::uintptr_t>(segments[0].words) * 0x9E3779B97F4A7C15ull;
    std::uint32_t count = 0u;
    for (std::size_t k = 0; k < segment_count; ++k) {
        const StaticSegment &g = segments[k];
        run = (run ^ (static_cast<std::uint64_t>(g.count) << 1u) ^ (static_cast<std::uint64_t>(g.base) << 20u) ^ g.offset) * 0x100000001B3ull;
        count += g.count;
    }
    const std::uint64_t fingerprint = template_fingerprint(run);
    lap(g_tpl_stats.t_fingerprint);
    TemplateSlot &slot = template_slot(run);
    // The variant for this entry state and this frame's culling.
    StaticTemplate *found = nullptr;
    bool same_state = false;
    std::uint64_t lighting = 0u, texgen = 0u, world = 0u;
    for (StaticTemplate &t : slot.variants)
        if (t.fingerprint == fingerprint) {
            if (t.uses_lighting && (lighting != 0u ? lighting : (lighting = lighting_hash())) != t.lighting_hash) continue;
            if (t.uses_texgen && (texgen != 0u ? texgen : (texgen = texgen_hash())) != t.texgen_hash) continue;
            if (t.uses_world && (world != 0u ? world : (world = world_hash())) != t.world_hash) continue;
            same_state = true;
            if (same_culling(memory, t)) {
                found = &t;
                break;
            }
        }
    if (same_state && found == nullptr) ++g_tpl_stats.bbox_misses;
    // Its data is wanted soon: ask for it while the checks run.
    if (found != nullptr) {
        tpl_prefetch(found->command_writes.data());
        tpl_prefetch(found->exit.packed_uniforms.data());
        tpl_prefetch(found->textures.data());
        tpl_prefetch(found->matrices.data());
        tpl_prefetch(found->data_args.data());
        const std::uint8_t *d = found->data.data();
        for (std::size_t at = 0; at < found->data.size(); at += 32u) tpl_prefetch(d + at);
        const auto *o = reinterpret_cast<const std::uint8_t *>(found->ops.data());
        for (std::size_t at = 0; at < found->ops.size() * 4u; at += 32u) tpl_prefetch(o + at);
    }
    lap(g_tpl_stats.t_lookup);
    // Replay: verified, textures ready, records left, and not the 1-in-64 check.
    const bool replay = found != nullptr && found->verified >= 2u && slot.failures < 3u && (++found->replays & 63u) != 0u &&
                        next_record + found->records <= g_record_count && textures_ready(*found);
    lap(g_tpl_stats.t_textures);
    if (replay) {
#if defined(PERF_COUNTERS)
        const double started = host_now_ms();
#endif
        append_template(*found);
        lap(g_tpl_stats.t_append);
        g_tpl_stats.bytes_appended += found->data.size() + found->ops.size() * 4u;
        apply_exit(*found);
        lap(g_tpl_stats.t_exit);
        next_record += found->records;
        g_stats.batches += found->batches;
        g_stats.vertices += found->vertices;
        g_frame_3d_draws += static_cast<std::uint32_t>(found->draws_3d);
        found->last_used = g_stats.frames;
        ++g_tpl_stats.replays;
        g_tpl_stats.words_replayed += count;
#if defined(PERF_COUNTERS)
        g_tpl_stats.replay_ms += host_now_ms() - started;
#endif
        return;
    }
    // Decode it, as a template.
    StaticTemplate fresh;
    fresh.fingerprint = fingerprint;
    const bool recorded = record_template(memory, segments, segment_count, snapshot, records, next_record, fresh);
    lap(g_tpl_stats.t_record);
    if (!recorded) {
        ++g_tpl_stats.rejected;
        return;
    }
    fresh.last_used = g_stats.frames;
    if (g_template_bytes > (8u << 20u)) {
        // Over budget: the variants not used for 5 s go (all, if that is not enough).
        for (auto it = g_templates_by_run.begin(); it != g_templates_by_run.end();) {
            auto &v = it->second.variants;
            for (auto t = v.begin(); t != v.end();) {
                if (g_stats.frames - t->last_used > 300u) {
                    g_template_bytes -= std::min(g_template_bytes, t->ops.size() * 4u + t->data.size());
                    t = v.erase(t);
                } else {
                    ++t;
                }
            }
            it = v.empty() ? g_templates_by_run.erase(it) : std::next(it);
            g_template_memo.fill({});
        }
        if (g_template_bytes > (6u << 20u)) {
            g_templates_by_run.clear();
            g_template_bytes = 0u;
        }
        g_template_memo.fill({});
        return;
    }
    if (found == nullptr) {
        if (slot.variants.size() >= 4u) {
            g_template_bytes -= std::min(g_template_bytes, slot.variants.front().ops.size() * 4u + slot.variants.front().data.size());
            slot.variants.erase(slot.variants.begin());
        }
        g_template_bytes += fresh.ops.size() * 4u + fresh.data.size();
        slot.variants.push_back(std::move(fresh));
        ++g_tpl_stats.recorded;
        return;
    }
    if (same_template(*found, fresh)) {
        if (found->verified < 2u) ++g_tpl_stats.verified;
        ++found->verified;
        found->last_used = g_stats.frames;
    } else {
        // Same fingerprint, other result: something the fingerprint does not
        // hold. The newer one waits for its checks; three of these and the
        // run is decoded as before.
        ++g_tpl_stats.mismatches;
#if !defined(__vita__)
        static int why_left = std::getenv("PSPRECOMP_BURNOUT_TPL_WHY") != nullptr ? 60 : 0;
        if (why_left > 0) {
            --why_left;
            std::fprintf(stderr, "[tpl] mismatch frame %llu run %016llx (verified %u): %s\n", static_cast<unsigned long long>(g_stats.frames),
                         static_cast<unsigned long long>(run), found->verified, template_difference(*found, fresh).c_str());
        }
#endif
        ++slot.failures;
        *found = std::move(fresh);
    }
}

std::string template_report() {
    char line[512];
    const double n = 300.0;
    std::snprintf(line, sizeof(line),
                  "  static templates (per frame): runs %.1f, replayed %.1f (%.0f words, %.2f ms), recorded %.1f, verified %.2f, mismatches %.2f, rejected %.1f, bbox misses %.1f; %lu calls held, %.0f KiB",
                  g_tpl_stats.runs / n, g_tpl_stats.replays / n, g_tpl_stats.words_replayed / n, g_tpl_stats.replay_ms / n,
                  g_tpl_stats.recorded / n, g_tpl_stats.verified / n, g_tpl_stats.mismatches / n, g_tpl_stats.rejected / n,
                  g_tpl_stats.bbox_misses / n, static_cast<unsigned long>(g_templates_by_run.size()), g_template_bytes / 1024.0);
    std::string out = line;
    {
        char part[300];
        std::snprintf(part, sizeof(part), "; steps (ms/frame, 1 in 16): fingerprint %.2f, lookup %.2f, textures/records %.2f, append %.2f (%.0f KiB), exit %.2f, decode+record %.2f",
                      g_tpl_stats.t_fingerprint / n, g_tpl_stats.t_lookup / n, g_tpl_stats.t_textures / n, g_tpl_stats.t_append / n,
                      g_tpl_stats.bytes_appended / n / 1024.0, g_tpl_stats.t_exit / n, g_tpl_stats.t_record / n);
        out += part;
    }
    out += "; rejected because:";
    for (int k = 0; k < 12; ++k)
        if (g_tpl_stats.why[k] != 0u) {
            char part[64];
            std::snprintf(part, sizeof(part), " %s %.1f", kTemplateWhy[k], g_tpl_stats.why[k] / n);
            out += part;
        }
    g_tpl_stats = {};
    return out;
}

void end_list(Snapshot &&snapshot) {
    if (g_batch_in_place != nullptr) flush();
    // Recorded draws may point into it until the GL thread has replayed them.
    if (!snapshot.vertices.empty()) g_frame.snapshots.push_back(std::move(snapshot));
}

void set_drawing(bool drawing) {
    if (!drawing) flush();
    g_drawing = drawing;
}

void invalidate_textures(std::uint32_t address, std::uint32_t size) {
    TEX_AUDIT(++g_tex_audit.invalidate_calls; g_tex_audit.invalidate_scanned += g_textures.size();)
    for (auto &[key, texture] : g_textures)
        if (texture.address < address + size && address < texture.address + texture.bytes) {
            TEX_AUDIT(if (!texture.stale) ++g_tex_audit.invalidate_marked;)
            texture.stale = true;
        }
}

// Textures not drawn for ~30 s are deleted (every 10 s): every palette
// variant and every piece of scenery streamed in during a long race was kept
// forever, and on the biggest track (US/C1) the Vita ran out of memory after
// ~4 min (std::bad_alloc, gl-103d/f). One drawn again is uploaded anew.
#if defined(__vita__)
extern "C" void *sbrk(std::ptrdiff_t increment);  // newlib (unistd.h does not declare it here)
#endif
void evict_textures() {
    if (g_stats.frames % 300u != 0u) return;
    for (auto it = g_textures.begin(); it != g_textures.end();) {
        if (g_stats.frames - it->second.last_frame > 900u) {
            record(Op::DeleteTexture, {it->second.name});
            ++g_textures_evicted;
            it = g_textures.erase(it);
            g_texture_slots.fill({});
        } else {
            ++it;
        }
    }
    g_state.texture = ~0u;
}

void present(std::uint32_t address) {
    flush();
    emit_held_draws();
    // The sun box forgotten only now (2026-11-14): the copy of the box is a
    // 2D draw, held and emitted just above; forgotten before, the copy was
    // never recognised and the glare that samples it drew a bright
    // rectangle in the sky. g_sun_copy is kept from frame to frame: the
    // glare is drawn before the held copy, so a frame uses the last one
    // (it only counts while a sun box is measured in the frame).
    g_sun_box.valid = false;
    g_screen_key = UINT32_MAX;
    splice_deferred();
    evict_textures();
    native_sweep();
    TEX_AUDIT(g_tex_audit_keys.clear(); g_tex_audit_cluts.clear();)
    phase = 11u;
    ++g_stats.frames;
#if !defined(PERF_COUNTERS)
    {
        static const bool tpl_stats = std::getenv("PSPRECOMP_BURNOUT_TPL_STATS") != nullptr;
        if (tpl_stats && g_stats.frames % 300u == 0u) std::fprintf(stderr, "%s\n", template_report().c_str());
        if (g_native_track_setting != 0 && g_stats.frames % 300u == 0u) std::fprintf(stderr, "%s\n", native_track_report().c_str());
        if (g_native_mesh_setting != 0 && g_stats.frames % 300u == 0u) std::fprintf(stderr, "%s\n", native_mesh_report().c_str());
        if (g_stats.frames % 300u == 0u) std::fprintf(stderr, "%s\n", car_records_report().c_str());
    }
#endif
#if defined(PERF_COUNTERS)
    {
        // Decode thread, per presented frame (perf_counters.hpp).
        static double last_list = 0.0;
        static std::uint64_t last_vertices = 0u, last_uploads = 0u;
        perf::push(perf::Series::GeTranslate, g_stats.list_ms - last_list);
        perf::push(perf::Series::Vertices, static_cast<double>(g_stats.vertices - last_vertices));
        perf::push(perf::Series::TextureUploads, static_cast<double>(g_stats.texture_uploads - last_uploads));
        last_list = g_stats.list_ms;
        last_vertices = g_stats.vertices;
        last_uploads = g_stats.texture_uploads;
    }
#endif
    {
        // Hitch probe (gl-106), decode thread: a frame much longer than 33 ms.
        static double last_wall = host_now_ms(), last_list = 0.0, last_idle = 0.0, last_draw = 0.0;
        static std::uint64_t last_uploads = 0u, last_prims = 0u;
        static int hitch_lines = 0;
        const double wall = host_now_ms();
        if (wall - last_wall > 33.4 && hitch_armed.load(std::memory_order_relaxed) && hitch_lines < 400) {  // gxm104: 120 -> 33.4; gxm105: only at 60 fps
            ++hitch_lines;
            char hitch[220];
            std::snprintf(hitch, sizeof(hitch), "hitch decode: frame %llu took %.0f ms: decode %.0f, record %.0f, idle %.0f; %llu PRIM, %llu texture uploads",
                          static_cast<unsigned long long>(g_stats.frames), wall - last_wall,
                          g_stats.list_ms - last_list - (g_stats.draw_ms - last_draw), g_stats.draw_ms - last_draw, g_stats.idle_ms - last_idle,
                          static_cast<unsigned long long>(g_stats.primitives - last_prims),
                          static_cast<unsigned long long>(g_stats.texture_uploads - last_uploads));
            trace(hitch);
        }
        last_wall = wall;
        last_list = g_stats.list_ms;
        last_idle = g_stats.idle_ms;
        last_draw = g_stats.draw_ms;
        last_uploads = g_stats.texture_uploads;
        last_prims = g_stats.primitives;
    }
    if (g_gpu_probe) g_probe_mode.store(static_cast<std::uint32_t>((g_stats.frames / 600u) % 6u), std::memory_order_relaxed);
    if (g_foliage_probe) g_foliage_probe_mode.store(static_cast<std::uint32_t>((g_stats.frames / 300u) % 4u), std::memory_order_relaxed);
    if (g_all_probe) g_all_probe_mode.store(static_cast<std::uint32_t>((g_stats.frames / 300u) % (g_probe_set == 2 ? 2u : 3u)), std::memory_order_relaxed);
    static const char *fixed_probe = std::getenv("PSPRECOMP_BURNOUT_PROBE_MODE");
    if (fixed_probe != nullptr) {
        g_gpu_probe = true;
        g_probe_mode.store(static_cast<std::uint32_t>(std::atoi(fixed_probe)), std::memory_order_relaxed);
    }
    if (g_stats.frames <= 3u) {
        char line[64];
        std::snprintf(line, sizeof(line), "frame %llu", static_cast<unsigned long long>(g_stats.frames));
        trace(line);
    }
    if (g_stats.frames % 300u == 0u) {
        // Per-frame averages since the previous line (worker thread time).
        static Stats last;
        static double last_wall = host_now_ms();
        static double last_busy = 0.0, last_present = 0.0;
        const double wall = host_now_ms();
        const double n = static_cast<double>(g_stats.frames - last.frames);
        char line[512];
        std::snprintf(line, sizeof(line),
                      "frame %llu: %.1f ms/frame wall, decode %.1f, record %.1f, present %.1f, idle %.1f; %.0f PRIM, %.0f batches, %.0f vertices (%.0f lit), %llu texture uploads",
                      static_cast<unsigned long long>(g_stats.frames), (wall - last_wall) / n,
                      (g_stats.list_ms - last.list_ms - (g_stats.draw_ms - last.draw_ms)) / n, (g_stats.draw_ms - last.draw_ms) / n,
                      (g_gl_present_ms.load() - last_present) / n, (g_stats.idle_ms - last.idle_ms) / n,
                      static_cast<double>(g_stats.primitives - last.primitives) / n,
                      static_cast<double>(g_stats.batches - last.batches) / n, static_cast<double>(g_stats.vertices - last.vertices) / n,
                      static_cast<double>(g_stats.lit_vertices - last.lit_vertices) / n,
                      static_cast<unsigned long long>(g_stats.texture_uploads - last.texture_uploads));
        trace(line);
        if (g_foliage_probe) {
            static const char *const kNames[4]{"normal", "no foliage cut-outs", "no cut-outs", "no blended 3D"};
            char probe[96];
            std::snprintf(probe, sizeof(probe), "  transparency probe: the window above was mode %u, %s",
                          static_cast<unsigned>(((g_stats.frames - 1u) / 300u) % 4u), kNames[((g_stats.frames - 1u) / 300u) % 4u]);
            trace(probe);
        }
        static double last_upload = 0.0, last_draw = 0.0;
        static std::uint64_t last_draws = 0u, last_dropped = 0u;
        const double busy = (g_gl_busy_ms.load() - last_busy) / n, present = (g_gl_present_ms.load() - last_present) / n;
        const double upload = (g_gl_upload_ms.load() - last_upload) / n, draws_ms = (g_gl_draw_ms.load() - last_draw) / n;
        std::snprintf(line, sizeof(line), "  GL thread: %.0f draws/frame (%.0f past budget %u), present %.1f, vertex+index upload %.1f, draw calls and state %.1f, other ops %.1f ms/frame",
                      static_cast<double>(g_gl_draws.load() - last_draws) / n, static_cast<double>(g_gl_budget_dropped.load() - last_dropped) / n,
                      g_draw_budget, present, upload, draws_ms - upload, busy - present - draws_ms);
        trace(line);
        {
            static double last_ms[4]{}, last_up[4]{};
            static std::uint64_t last_n[4]{};
            std::string kinds = "  GL thread by draw kind (draws/frame, whole ms/frame, of which up to the upload):";
            static const char *const kNames[4]{"game memory", "frame copy", "native mesh", "skinned mesh"};
            for (int k = 0; k < 4; ++k) {
                const double ms = g_gl_kind_ms[k].load(), up = g_gl_kind_upload_ms[k].load();
                const std::uint64_t dn = g_gl_kind_draws[k].load();
                char item[96];
                std::snprintf(item, sizeof(item), " %s %.1f / %.2f / %.2f;", kNames[k], static_cast<double>(dn - last_n[k]) / n,
                              (ms - last_ms[k]) / n, (up - last_up[k]) / n);
                kinds += item;
                last_ms[k] = ms;
                last_up[k] = up;
                last_n[k] = dn;
            }
            trace(kinds.c_str());
        }
#if defined(PERF_COUNTERS)
        {
            static double l_hash = 0, l_expand = 0, l_scratch = 0, l_uniform = 0;
            static std::uint64_t l_hash_bytes = 0, l_scratch_bytes = 0, l_dynamic = 0;
            std::snprintf(line, sizeof(line),
                          "  GL draw path (ms/frame): geometry hash %.2f (%.0f KiB), index expansion %.2f (%.0f dynamic draws), "
                          "scratch copy %.2f (%.0f KiB), uniforms %.2f, vitaGL draw calls and state %.2f",
                          (g_pf_hash_ms - l_hash) / n, (g_pf_hash_bytes - l_hash_bytes) / 1024.0 / n,
                          (g_pf_expand_ms - l_expand) / n, static_cast<double>(g_pf_dynamic_draws - l_dynamic) / n,
                          (g_pf_scratch_ms - l_scratch) / n, (g_pf_scratch_bytes - l_scratch_bytes) / 1024.0 / n,
                          (g_pf_uniform_ms - l_uniform) / n, draws_ms - upload - (g_pf_uniform_ms - l_uniform) / n);
            trace(line);
            {
                static double l_entry = 0, l_runs = 0, l_lookup = 0, l_bind = 0;
                std::snprintf(line, sizeof(line), "  GL upload part (ms/frame): entry %.2f, runs hash %.2f, cache lookup %.2f, buffer binds %.2f",
                              (g_pf_entry_ms - l_entry) / n, (g_pf_runs_hash_ms - l_runs) / n, (g_pf_lookup_ms - l_lookup) / n, (g_pf_bind_ms - l_bind) / n);
                trace(line);
                l_entry = g_pf_entry_ms, l_runs = g_pf_runs_hash_ms, l_lookup = g_pf_lookup_ms, l_bind = g_pf_bind_ms;
            }
            l_hash = g_pf_hash_ms, l_expand = g_pf_expand_ms, l_scratch = g_pf_scratch_ms, l_uniform = g_pf_uniform_ms;
            l_hash_bytes = g_pf_hash_bytes, l_scratch_bytes = g_pf_scratch_bytes, l_dynamic = g_pf_dynamic_draws;
            // Each replayed op kind (ms/frame, count/frame), largest first.
            static double l_op_ms[kOpKinds]{};
            static std::uint64_t l_op_count[kOpKinds]{};
            std::vector<std::pair<double, std::size_t>> kinds;
            for (std::size_t k = 0; k < kOpKinds; ++k) kinds.emplace_back((g_pf_op_ms[k] - l_op_ms[k]) / n, k);
            std::sort(kinds.begin(), kinds.end(), [](auto &x, auto &y) { return x.first > y.first; });
            int at = std::snprintf(line, sizeof(line), "  GL ops (ms/frame, count/frame):");
            for (const auto &[ms, k] : kinds) {
                if (ms < 0.05 || at < 0 || at > static_cast<int>(sizeof(line)) - 48) break;
                at += std::snprintf(line + at, sizeof(line) - at, " %s %.2f (%.0f)", kOpNames[k], ms,
                                    static_cast<double>(g_pf_op_count[k] - l_op_count[k]) / n);
            }
            trace(line);
            for (std::size_t k = 0; k < kOpKinds; ++k) l_op_ms[k] = g_pf_op_ms[k], l_op_count[k] = g_pf_op_count[k];
#if defined(__vita__)
            // vitaGL's own glDrawElements, by part (patched vitaGL, vglGetDrawProfile).
            std::uint32_t us[8];
            vglGetDrawProfile(us);
            const double draws = us[7] != 0u ? static_cast<double>(us[7]) : 1.0;
            std::snprintf(line, sizeof(line),
                          "  vitaGL glDrawElements (us/draw, %.0f draws/frame): fragment program %.1f, textures %.1f, attributes %.1f, "
                          "vertex program %.1f, uniforms %.1f, streams %.1f, rest (scene, indices, sceGxmDraw) %.1f; whole %.1f",
                          us[7] / n, us[0] / draws, us[1] / draws, us[2] / draws, us[3] / draws, us[4] / draws, us[5] / draws,
                          (us[6] - us[0] - us[1] - us[2] - us[3] - us[4] - us[5]) / draws, us[6] / draws);
            trace(line);
            static const bool enabled = [] {
                vglEnableDrawProfile(g_gl_detail ? GL_TRUE : GL_FALSE);
                return true;
            }();
            (void)enabled;
#endif
        }
#endif
        {
            static std::uint64_t last_hits = 0u, last_misses = 0u, last_stale = 0u;
            const std::uint64_t hits = g_geometry_hits, misses = g_geometry_misses, stale = g_geometry_stale;
            std::snprintf(line, sizeof(line), "  static geometry: %.0f draws/frame from GPU buffers, %.1f new, %.1f changed; %u buffers, %llu KiB; hashed 1 frame in %u, %llu pieces first seen changing late (total)",
                          static_cast<double>(hits - last_hits) / n, static_cast<double>(misses - last_misses) / n,
                          static_cast<double>(stale - last_stale) / n, g_geometry_count,
                          static_cast<unsigned long long>(g_geometry_bytes / 1024u), g_probe_every,
                          static_cast<unsigned long long>(g_geometry_late));
            trace(line);
            last_hits = hits;
            last_misses = misses;
            last_stale = stale;
            static std::uint64_t last_ahead = 0u, last_own = 0u, last_missed = 0u, last_unlisted = 0u, last_fresh = 0u;
            static double last_collect = 0.0;
            std::snprintf(line, sizeof(line), "  geometry probes: %.1f/frame from the worker, %.1f/frame hashed here, %.1f/frame not ready, %.1f/frame not listed, %.1f/frame new or changing, waiting for the walk %.2f ms/frame (worker %s)",
                          static_cast<double>(g_probe_ahead - last_ahead) / n, static_cast<double>(g_probe_own - last_own) / n,
                          static_cast<double>(g_probe_missed - last_missed) / n,
                          static_cast<double>(g_probe_unlisted - last_unlisted) / n, static_cast<double>(g_probe_fresh - last_fresh) / n,
                          (g_probe_collect_ms - last_collect) / n, g_probe_worker_on == 2 ? "a/b" : g_probe_worker_on != 0 ? "on" : "off");
            trace(line);
            static std::uint64_t last_skipped = 0u;
            std::snprintf(line, sizeof(line), "  state filter: %.1f state calls/frame skipped (mode %d)",
                          static_cast<double>(g_state_skipped - last_skipped) / n, g_state_filter);
            trace(line);
            last_skipped = g_state_skipped;
            static std::uint64_t last_direct = 0u, last_direct_fallbacks = 0u;
            if (g_gxm_direct != 0) {
                static std::uint64_t last_own = 0u;
                std::snprintf(line, sizeof(line), "  direct draws: %.1f/frame (%.1f with own uniforms), %.1f/frame through GL instead (mode %d)",
                              static_cast<double>(g_direct_draws - last_direct) / n, static_cast<double>(g_direct_own_uniforms - last_own) / n,
                              static_cast<double>(g_direct_fallbacks - last_direct_fallbacks) / n, g_gxm_direct);
                last_own = g_direct_own_uniforms;
                trace(line);
            }
            last_direct = g_direct_draws;
            last_direct_fallbacks = g_direct_fallbacks;
            last_ahead = g_probe_ahead;
            last_own = g_probe_own;
            last_missed = g_probe_missed;
            last_unlisted = g_probe_unlisted;
            last_fresh = g_probe_fresh;
            last_collect = g_probe_collect_ms;
            if (!g_rings.empty()) {
                std::snprintf(line, sizeof(line), "  texture rings: %u textures, %llu updates rotated, %llu in place", static_cast<unsigned>(g_rings.size()),
                              static_cast<unsigned long long>(g_ring_rotations), static_cast<unsigned long long>(g_ring_waits));
                trace(line);
            }
        }
        last_upload = g_gl_upload_ms.load();
        last_draw = g_gl_draw_ms.load();
        last_draws = g_gl_draws.load();
        last_dropped = g_gl_budget_dropped.load();
        std::snprintf(line, sizeof(line), "  GL thread busy %.1f ms/frame; textures hashed %.0f KiB/frame; GPU probe mode %d",
                      busy,
                      static_cast<double>(g_stats.texture_bytes_hashed - last.texture_bytes_hashed) / n / 1024.0,
                      g_all_probe ? 100 * g_probe_set + static_cast<int>(((g_stats.frames - 1u) / 600u) % (g_probe_set == 2 ? 2u : 4u))
                      : g_gpu_probe ? static_cast<int>(((g_stats.frames - 1u) / 600u) % 6u) : -1);
        trace(line);
#if defined(BURNOUT_OWN_GXM)
        trace(("  " + burnout::gxm::waits_sum_text(n)).c_str());
#endif
        {
            static double l_ms[2]{};
            static std::uint64_t l_n[2]{};
            std::snprintf(line, sizeof(line), "  GL thread, native mesh draws (ms/frame, draws/frame): plain %.2f (%.1f), skinned %.2f (%.1f)",
                          (g_gl_mesh_draw_ms[0] - l_ms[0]) / n, (g_gl_mesh_draws[0] - l_n[0]) / n, (g_gl_mesh_draw_ms[1] - l_ms[1]) / n,
                          (g_gl_mesh_draws[1] - l_n[1]) / n);
            for (int k = 0; k < 2; ++k) l_ms[k] = g_gl_mesh_draw_ms[k], l_n[k] = g_gl_mesh_draws[k];
            trace(line);
            const std::uint64_t *q = g_gl_mesh_parts;
            const double f = 4.0 / 1000.0 / n;  // one draw in 4, us
            std::snprintf(line, sizeof(line), "  GL thread, native mesh draw parts (ms/frame): to the attributes %.2f, attributes %.2f, uniform sync %.2f; GXM: state %.2f, programs %.2f, streams %.2f, uniform copy %.2f, textures+draw %.2f",
                          q[5] * f, q[6] * f, q[7] * f, q[0] * f, q[1] * f, q[2] * f, q[3] * f, q[4] * f);
            trace(line);
            for (std::uint64_t &v : g_gl_mesh_parts) v = 0u;
#if defined(BURNOUT_OWN_GXM)
            trace(("  " + burnout::gxm::mesh_direct_text() + (mesh_direct_now() ? " (on)" : " (off)")).c_str());
            {
                char line[96];
                std::snprintf(line, sizeof(line), "  gxm74 static direct draws %llu (%s)", static_cast<unsigned long long>(g_static_direct_draws),
                              static_direct_now() ? "on" : "off");
                g_static_direct_draws = 0u;
                trace(line);
            }
#endif
        }
        {
            static double last_waited = 0.0;
            std::snprintf(line, sizeof(line), "  decode thread waited %.1f ms/frame for the GL thread (two frames queued)", (g_decode_waited_gl_ms - last_waited) / n);
            trace(line);
            last_waited = g_decode_waited_gl_ms;
            if (g_rec_frames != 0u) {
                const double f = static_cast<double>(g_rec_frames) * 1024.0;
                std::snprintf(line, sizeof(line), "  recorded frame (KiB/frame): ops %.0f, data %.0f, texture blobs %.0f, snapshot records %.0f, snapshot vertices %.0f; ops+data capacity %.0f",
                              g_rec_bytes[0] / f, g_rec_bytes[1] / f, g_rec_bytes[2] / f, g_rec_bytes[3] / f, g_rec_bytes[4] / f, g_rec_bytes[5] / f);
                trace(line);
                for (auto &b : g_rec_bytes) b = 0u;
                g_rec_frames = 0u;
            }
            {
                static std::uint64_t l_markers = 0u, l_tex_trusted = 0u, l_mesh_trusted = 0u, l_light_made = 0u, l_light_hits = 0u;
                if (g_read_cut != 0) {
                    std::snprintf(line, sizeof(line), "  gxm64 read cut %d: %s", g_read_cut, (((g_stats.frames - 1u) / 300u) & 1u) != 0u ? "on" : "off");
                    trace(line);
                }
                std::snprintf(line, sizeof(line), "  native cars: %.1f markers/frame, textures trusted %.1f, models trusted %.1f; gxm54 lighting sets made %.1f, remembered %.1f (%s)",
                              static_cast<double>(g_car_markers - l_markers) / n, static_cast<double>(g_car_tex_trusted - l_tex_trusted) / n,
                              static_cast<double>(g_car_mesh_trusted - l_mesh_trusted) / n, static_cast<double>(g_light_memo_made - l_light_made) / n,
                              static_cast<double>(g_light_memo_hits - l_light_hits) / n, light_memo_now() ? "on" : "off");
                trace(line);
                l_markers = g_car_markers, l_tex_trusted = g_car_tex_trusted, l_mesh_trusted = g_car_mesh_trusted;
                l_light_made = g_light_memo_made, l_light_hits = g_light_memo_hits;
            }
            {
                std::vector<std::pair<std::uint64_t, std::uint32_t>> top;
                std::array<std::uint64_t, 64> verts{};
                for (std::uint32_t i = 0u; i < 64u; ++i) {
                    const FlushKind k = g_flush_kinds[i];
                    if (k.key != 0u) top.emplace_back(k.batches, i), verts[i] = k.vertices;
                }
                std::sort(top.rbegin(), top.rend());
                std::string out = "  flushed batches by vertex type (per frame; s in place, m native mesh: batches/vertices):";
                for (std::size_t i = 0; i < top.size() && i < 12u; ++i) {
                    char item[64];
                    const std::uint32_t k = g_flush_kinds[top[i].second].key;
                    std::snprintf(item, sizeof(item), " %06X%s%s %.1f/%.0f", k & 0x00FFFFFFu, (k & 0x80000000u) ? "s" : "", (k & 0x40000000u) ? "m" : "",
                                  static_cast<double>(top[i].first) / n, static_cast<double>(verts[top[i].second]) / n);
                    out += item;
                }
                trace(out.c_str());
                g_flush_kinds.fill(FlushKind{});
            }
            static double l_tex = 0, l_state = 0, l_tail = 0;
            std::snprintf(line, sizeof(line), "  decode flush (ms/frame): state and uniforms %.2f (of which texture binding %.2f), vertices and draw record %.2f",
                          (g_flush_state_ms - l_state) / n, (g_flush_texture_ms - l_tex) / n, (g_flush_tail_ms - l_tail) / n);
            trace(line);
            l_tex = g_flush_texture_ms, l_state = g_flush_state_ms, l_tail = g_flush_tail_ms;
            static double l_mat = 0, l_vs = 0, l_tgt = 0;
            std::snprintf(line, sizeof(line), "  decode flush, state part (ms/frame): target and start %.2f, matrices %.2f, vertex state (lighting) %.2f",
                          (g_flush_target_ms - l_tgt) / n, (g_flush_matrices_ms - l_mat) / n, (g_flush_vertex_state_ms - l_vs) / n);
            trace(line);
            l_mat = g_flush_matrices_ms, l_vs = g_flush_vertex_state_ms, l_tgt = g_flush_target_ms;
            {
                static double l_snap = 0.0;
                static std::uint64_t l_snap_bytes = 0u;
                std::snprintf(line, sizeof(line), "  flush snapshot probe: %.2f ms/frame, %.0f KiB/frame", (g_snapshot_probe_ms - l_snap) / n,
                              static_cast<double>(g_snapshot_probe_bytes - l_snap_bytes) / n / 1024.0);
                trace(line);
                l_snap = g_snapshot_probe_ms;
                l_snap_bytes = g_snapshot_probe_bytes;
            }
#if defined(PERF_COUNTERS)
            {
                // Texture audit (piste 2a0): per frame over the report's frames.
                static TextureAudit l;
                const TextureAudit &a = g_tex_audit;
                const auto pf = [n](std::uint64_t now, std::uint64_t before) { return static_cast<double>(now - before) / n; };
                std::snprintf(line, sizeof(line),
                              "  texture audit (per frame): binds %.1f (targets %.1f), first binds %.1f, addresses with 2+ palettes %.1f (max keys/address %llu), table %lu, slot misses %.1f",
                              pf(a.binds, l.binds), pf(a.target_binds, l.target_binds), pf(a.first_binds, l.first_binds),
                              pf(a.shared_addresses, l.shared_addresses), static_cast<unsigned long long>(a.max_keys_per_address), static_cast<unsigned long>(g_textures.size()),
                              pf(a.slot_misses, l.slot_misses));
                trace(line);
                std::snprintf(line, sizeof(line),
                              "  texture audit (per frame): probes %.1f (%.0f KiB), full hashes %.2f (%.1f KiB) unchanged: probe %.2f periodic %.2f rewritten %.2f; uploads %.2f (VRAM rewrites %.2f); clut loads %.1f (%.0f B)",
                              pf(a.probes, l.probes), pf(a.probe_bytes, l.probe_bytes) / 1024.0, pf(a.full, l.full), pf(a.full_bytes, l.full_bytes) / 1024.0,
                              pf(a.full_unchanged_probe, l.full_unchanged_probe), pf(a.full_unchanged_periodic, l.full_unchanged_periodic),
                              pf(a.full_unchanged_rewritten, l.full_unchanged_rewritten), pf(a.uploads, l.uploads), pf(a.vram_rewrites, l.vram_rewrites),
                              pf(a.clut_loads, l.clut_loads), pf(a.clut_bytes, l.clut_bytes));
                trace(line);
                std::snprintf(line, sizeof(line),
                              "  texture audit (ms/frame, 1 bind in 16): lookup %.2f, check %.2f (of which probe %.2f, prefetch %s, 1 in 4 %s; static memory %.1f probes, %.0f KiB), tail (pack, sampling) %.2f; invalidations %.1f calls, %.0f entries scanned, %.2f marked",
                              (a.lookup_ms - l.lookup_ms) / n, (a.check_ms - l.check_ms) / n, (a.probe_ms - l.probe_ms) / n,
                              g_probe_prefetch_setting == 2 ? (((g_stats.frames - 1u) / 300u) & 1u ? "on" : "off") : g_probe_prefetch_setting ? "on" : "off",
                              g_probe_sparse_setting == 2 ? (((g_stats.frames - 1u) / 300u) & 1u ? "on" : "off") : g_probe_sparse_setting ? "on" : "off",
                              pf(a.probes_static, l.probes_static), pf(a.probe_bytes_static, l.probe_bytes_static) / 1024.0, (a.tail_ms - l.tail_ms) / n,
                              pf(a.invalidate_calls, l.invalidate_calls), pf(a.invalidate_scanned, l.invalidate_scanned), pf(a.invalidate_marked, l.invalidate_marked));
                trace(line);
                std::snprintf(line, sizeof(line),
                              "  texture audit, palettes (per frame): loads %.1f (%.0f B), same as the palette on chip %.1f, palette addresses %.1f, reused %.1f (cache %s); load time %.2f ms/frame (1 in 16)",
                              pf(a.clut_loads, l.clut_loads), pf(a.clut_bytes, l.clut_bytes), pf(a.clut_same, l.clut_same),
                              pf(a.clut_addresses, l.clut_addresses), pf(a.clut_reused, l.clut_reused),
                              g_clut_cache_setting == 2 ? (((g_stats.frames - 1u) / 300u) & 1u ? "on" : "off") : g_clut_cache_setting ? "on" : "off",
                              (a.clut_ms - l.clut_ms) / n);
                trace(line);
                l = a;
                trace(template_report().c_str());
                if (g_native_track_setting != 0) trace(native_track_report().c_str());
                if (g_native_mesh_setting != 0) trace(native_mesh_report().c_str());
                trace(car_records_report().c_str());
            }
#endif
        }
#if defined(__vita__)
        {
            // vitaGL scenes (render passes) begun, by target size (patched vitaGL).
            char scenes[320];
            vglGetSceneStats(scenes, static_cast<int>(sizeof(scenes)));
            trace((std::string("  vitaGL scenes over ") + scenes).c_str());
        }
        {
            // Texture memory (a heap exhausted after ~4 min of a race,
            // gl-103d/f). Only our own counts: asking vitaGL for its pools
            // from this thread crashed the Vita (gl-103h, C2-12828-1).
            // newlib's printf has no %zu: plain unsigned values. The heap
            // top (sbrk(0)) only rises: it climbs if something leaks.
            static const auto heap_base = reinterpret_cast<std::uintptr_t>(sbrk(0));
            const auto heap_top = reinterpret_cast<std::uintptr_t>(sbrk(0));
            unsigned long texture_bytes = 0u;
            for (const auto &entry : g_textures) texture_bytes += entry.second.bytes;
            char memory_line[240];
            std::snprintf(memory_line, sizeof(memory_line),
                          "  memory: heap top +%lu KiB; %lu textures (%lu KiB of PSP data), %lu deleted so far; %lu targets; skin cache %lu; early transfers queued %lu",
                          static_cast<unsigned long>((heap_top - heap_base) / 1024u), static_cast<unsigned long>(g_textures.size()),
                          texture_bytes / 1024u, static_cast<unsigned long>(g_textures_evicted), static_cast<unsigned long>(g_targets.size()),
                          static_cast<unsigned long>(g_skin_cache.size()), static_cast<unsigned long>(render::early_queue_size()));
            trace(memory_line);
            trace(("  " + alloc_stats::report()).c_str());
        }
#endif
        if (texture_pack::active()) trace(("  " + texture_pack::report()).c_str());
        if (g_tight_regions && g_scene_count != 0u) {
            char text[128];
            std::snprintf(text, sizeof(text), "  tight regions: %.1f scenes/frame, %.0f%% of their full area processed, %.2f depth reloads/frame",
                          static_cast<double>(g_scene_count) / n, 100.0 * static_cast<double>(g_scene_area) / static_cast<double>(g_scene_full_area),
                          static_cast<double>(g_depth_reloads) / n);
            trace(text);
            g_scene_count = g_scene_area = g_scene_full_area = 0u;
            g_depth_reloads = 0u;
        }
        // GPU work per frame, and the busiest render targets.
        std::snprintf(line, sizeof(line),
                      "gpu: %.0f prepassed, %.1f target switches, %.0f draws (%.0f blended, %.0f alpha/colour test, %.0f tests dropped, %.0f as blending, %.0f deferred in %.0f runs, %.0f 2D), %.1f target samples, %.0f textured (%.0f with mip levels, %.0f mip filter), %.0f skinned vertices (%.0f weights, %.0f calls, %.0f reused, %.2f ms), %.0f KiB re-copied per frame",
                      static_cast<double>(g_prepassed) / n, g_gpu.switches / n, g_gpu.draws / n, g_gpu.blended / n, g_gpu.discards / n, g_gpu.discards_dropped / n, g_gpu.alpha_blended / n, static_cast<double>(g_deferred_draws) / n, static_cast<double>(g_deferred_splices) / n, g_gpu.through / n,
                      g_gpu.samples / n, g_gpu.textured / n, g_gpu.mipmapped / n, g_gpu.minmip / n, g_gpu.skinned / n, g_gpu.weights / n, g_gpu.skin_calls / n, g_gpu.skin_hits / n, g_gpu.skin_ms / n, g_gpu.copied / n / 1024.0);
        trace(line);
        std::vector<std::pair<std::uint32_t, TargetUse>> used(g_gpu.targets.begin(), g_gpu.targets.end());
        std::sort(used.begin(), used.end(), [](const auto &a, const auto &b) { return a.second.draws > b.second.draws; });
        std::string targets = "gpu targets (key width: draws/binds/samples/blended/2D per frame):";
        for (std::size_t i = 0; i < used.size() && i < 6u; ++i) {
            const TargetUse &u = used[i].second;
            char item[96];
            std::snprintf(item, sizeof(item), " %06X %d: %.0f/%.1f/%.1f/%.0f/%.0f", used[i].first, u.width, u.draws / n,
                          u.binds / n, u.sampled / n, u.blended / n, u.through / n);
            targets += item;
        }
        trace(targets.c_str());
        g_gpu = GpuCounters{};
        ++g_gpu_generation;
        g_prepassed = 0u;
        g_deferred_draws = 0u;
        g_deferred_splices = 0u;
        last = g_stats;
        last_wall = wall;
        last_busy = g_gl_busy_ms.load();
        last_present = g_gl_present_ms.load();
    }
    const auto it = g_targets.find(target_key(address));
    if (!g_drawing) {
        phase = 0u;
        return;  // skipped frame: the screen keeps the previous one
    }
    end_scene();
    record(Op::Present, {it != g_targets.end() ? it->second.texture : 0u,
                         it != g_targets.end() ? static_cast<std::uint32_t>(it->second.width) : 0u,
                         it != g_targets.end() ? static_cast<std::uint32_t>(it->second.draw_q) : static_cast<std::uint32_t>(g_scale)});
    update_dynamic_resolution();
    forget_state();
    submit_frame();
    phase = 0u;
}

void trace_next_frame() { g_trace_request = 1; }

void capture(std::uint32_t address, std::function<void(std::vector<std::uint8_t> &rgb)> done) {
    flush();
    if (std::getenv("PSPRECOMP_BURNOUT_TARGET_TRACE") != nullptr)
        std::fprintf(stderr, "[tt] capture after frame %llu\n", static_cast<unsigned long long>(g_stats.frames));
    const auto it = g_targets.find(target_key(address));
    end_scene();
    record(Op::Capture, {it != g_targets.end() ? it->second.framebuffer : 0u,
                         it != g_targets.end() ? static_cast<std::uint32_t>(it->second.height) : 272u,
                         static_cast<std::uint32_t>(g_frame.captures.size()),
                         it != g_targets.end() && it->second.dynamic ? static_cast<std::uint32_t>(it->second.draw_q) : 0u});
    g_frame.captures.push_back(std::move(done));
    forget_state();
}

const Stats &stats() noexcept { return g_stats; }

void account(double list_ms, double idle_ms) noexcept {
    g_stats.list_ms += list_ms;
    g_stats.idle_ms += idle_ms;
}

} // namespace burnout::gl

#if defined(__vita__)
// vita-elf-create puts the module's import/export tables right after the code
// segment, before the data segment (64 KiB aligned), and corrupts its heap
// when they do not fit there (2026-11-15: 3536 bytes left, crash; 4404,
// fine). 8 KiB at the end of the read-only data push the data segment to the
// next 64 KiB: tens of KiB left. If the tool crashes again, check
// `readelf -l` (code end vs data start) and move this.
extern "C" __attribute__((used, aligned(16))) const unsigned char burnout_vita_modinfo_room[8192] = {1};
#endif
