// Particles (0x088486D8), written by hand (PLAN_NATIF.md, step 1).
//
// The game's function draws one particle system: for each live particle it
// computes the position at its age, projects it, culls it by age, depth and
// screen, interpolates its colour and size over its life and writes a
// 4-vertex strip (through mode, 10-byte vertices) into the frame's vertex
// pool (0x08BC3518), with the colour words in the list (s5) each time the
// colour changes. Same arithmetic as the game's code, in its order, on plain
// floats (VFPU vector operations are lane by lane); checked against the
// game's code call by call on the PC (PSPRECOMP_BURNOUT_NATIVE_CHECK with
// PSPRECOMP_BURNOUT_PARTICLES_HAND=1: memory, saved registers, list cursor).
//
// The rotating kind (settings +0xB0 == 5) since gxm102: its colour is scaled
// by the settings' vector at +0x80 instead of the particle's +0x20, and its
// corners turn by particle +0x1C * age * *0x08B6D030 (vsin/vcos of the VFPU).

#include "psprecomp/allegrex_context.hpp"
#include "psprecomp/guest_memory.hpp"
#include "psprecomp/runtime.hpp"

#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

#include "frame_packet.hpp"
#include "thread_sync.hpp"
#if defined(__vita__)
#include "system_core.hpp"
#include <psp2/kernel/cpu.h>
#include <psp2/kernel/threadmgr.h>
#include <pthread.h>
#else
#include <cstdlib>
#include <thread>
#endif

bool burnout_native_call(psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx, std::uint32_t target, std::uint32_t return_address);

namespace burnout::particles {
namespace {

struct Ram {
    psprecomp::GuestMemory &memory;
#if defined(PSPRECOMP_AOT_PAGE_TABLE)
    const psprecomp::GuestMemory::AotFastView view = memory.aot_fast_view();
    std::uint32_t l32(std::uint32_t a) const { return view.aot_load32_at(a, 0); }
    std::uint32_t lu16(std::uint32_t a) const { return view.aot_load16_at(a, 0); }
    void s32(std::uint32_t a, std::uint32_t v) const { view.aot_store32_at(a, 0, v); }
    void s16(std::uint32_t a, std::uint32_t v) const { view.aot_store16_at(a, 0, static_cast<std::uint16_t>(v)); }
#else
    std::uint32_t l32(std::uint32_t a) const { return memory.load32(a); }
    std::uint32_t lu16(std::uint32_t a) const { return memory.load16(a); }
    void s32(std::uint32_t a, std::uint32_t v) const { memory.store32(a, v); }
    void s16(std::uint32_t a, std::uint32_t v) const { memory.store16(a, static_cast<std::uint16_t>(v)); }
#endif
    float lf(std::uint32_t a) const { return std::bit_cast<float>(l32(a)); }
};

// MUL.S as the translated code does it (inf * 0 gives the PSP's NaN).
inline float mul(float a, float b) {
    const std::uint32_t x = std::bit_cast<std::uint32_t>(a) & 0x7FFFFFFFu, y = std::bit_cast<std::uint32_t>(b) & 0x7FFFFFFFu;
    if ((x == 0x7F800000u && y == 0u) || (y == 0x7F800000u && x == 0u)) return std::bit_cast<float>(0x7FC00000u);
    return a * b;
}
// C.LT.S / C.LE.S / C.EQ.S (false with a NaN).
inline bool lt(float a, float b) { return !std::isnan(a) && !std::isnan(b) && a < b; }
inline bool le(float a, float b) { return !std::isnan(a) && !std::isnan(b) && a <= b; }
inline bool eq(float a, float b) { return !std::isnan(a) && !std::isnan(b) && a == b; }

constexpr std::uint32_t kCamera = 0x08BF9B80u;  // s1: screen size at +0/+4, view-projection at +1264
constexpr std::uint32_t kPool = 0x08BC3518u;    // the frame's vertex pool pointer
constexpr std::uint32_t kPrim = 0x04040004u;    // PRIM: a 4-vertex strip

// What the loop needs besides the particle (gathered once per call).
struct Consts {
    std::uint32_t u_max, v_max, count;
    float col[4][4];
    float c144, c148, cam_near, cam_far, near_z, far_z;
    float w1240, w1244, size_x, size_y, fade_near, fade_far, half_w, half_h;
    std::int32_t screen_w, screen_h;
    float k1, k2, k_size, k_depth;
    float gravity[3];
    float life, split, now, min_half, max_half;
    // gxm102: the rotating kind (settings +0xB0 == 5).
    bool rotating;
    float spin, rot_scale;  // *0x08B6D030 (angle per age), *0x08B6D034 (corner scale)
};
// The run being written: list cursor, pool cursor, strip state.
struct State {
    std::uint32_t s5, pool;
    std::uint32_t quads = 0u;         // vertices in the pending strip run (r12)
    std::uint32_t colour_words = 0u;  // the run's colour (sp+424), 0 at the start
    std::uint32_t last_colour = 0u;   // the last particle's colour (sp+420)
    // gxm75: words and vertices go to this frame packet entry (pool0: the
    // pool pointer at the call's start, offset 0 of the entry's vertices).
    burnout::packet::Entry *packet = nullptr;
    std::uint32_t pool0 = 0u;
    // gxm109: one draw a call (the run's colour in its vertices, 16 bytes each).
    bool batch = false;
    bool skip_draw = false;  // gxm114 (measure, gpu_ab.txt): no quads in this window
    std::uint32_t entry_vertices = 0u;  // vertices of the runs already closed
    std::uint32_t batch_quads = 0u;
    std::uint32_t exit_colour = 0u;     // the last run's colour: what the colour words hold after the call
};
// gxm109: each particle has its own colour, set by two words in the list
// (1.07 quads a colour run): a draw a particle, ~70 draws a frame for ~280
// vertices in a race. The vertices are in through mode (never lit): with the
// run's colour in each vertex (type 0x80011E, as the HUD's), a system's
// quads are one draw. Each quad keeps the colour of the run the game's code
// put it in. After the quads: the colour words of the last run, and the
// list's vertex type (frame_packet.hpp kRestoreVtype). Only in the frame
// packet. Vita no_particles_batch.txt, PC PSPRECOMP_BURNOUT_PARTICLES_BATCH=0: off.
constexpr std::uint32_t kVtypeBatch = 0x1280011Eu;
const bool g_batch = [] {
#if defined(__vita__)
    std::FILE *f = std::fopen("ux0:data/burnout/no_particles_batch.txt", "rb");
    if (f != nullptr) std::fclose(f);
    return f == nullptr;
#else
    const char *e = std::getenv("PSPRECOMP_BURNOUT_PARTICLES_BATCH");
    return e == nullptr || e[0] != '0';
#endif
}();
// Reads of the particle (p+0..47) and of the system's settings (a+0..255).
struct GuestReader {
    const Ram &m;
    std::uint32_t p, a;
    float pf(std::uint32_t o) const { return m.lf(p + o); }
    std::uint32_t pw(std::uint32_t o) const { return m.l32(p + o); }
    float af(std::uint32_t o) const { return m.lf(a + o); }
};
struct CopyReader {
    const std::uint32_t *part, *settings;
    float pf(std::uint32_t o) const { return std::bit_cast<float>(part[o / 4u]); }
    std::uint32_t pw(std::uint32_t o) const { return part[o / 4u]; }
    float af(std::uint32_t o) const { return std::bit_cast<float>(settings[o / 4u]); }
};

// gxm92 (measure): draws (colour runs) against quads.
std::uint64_t g_flushes = 0u, g_flush_quads = 0u;
void flush(const Ram &m, State &st, std::uint32_t colour) {
    g_flush_quads += st.quads >> 2u;
    if ((++g_flushes & 16383u) == 0u) {
        std::fprintf(stderr, "[hand] particles: %llu colour runs, %.2f quads a run\n", static_cast<unsigned long long>(g_flushes),
                     static_cast<double>(g_flush_quads) / 16384.0);
        g_flush_quads = 0u;
    }
    if (st.packet != nullptr && st.batch) {
        std::uint8_t *v = st.packet->vertices.data() + static_cast<std::size_t>(st.entry_vertices) * 16u;
        for (std::uint32_t k = 0; k < st.quads; ++k) std::memcpy(v + k * 16u + 4u, &colour, 4u);
        st.entry_vertices += st.quads;
        st.batch_quads += st.quads >> 2u;
        st.exit_colour = colour;
        st.pool += st.quads * 10u;  // the game's pool pointer moves as before
        st.quads = 0u;
        return;
    }
    if (st.packet != nullptr) {
        std::vector<std::uint32_t> &w = st.packet->words;
        w.push_back(0x55000000u | (colour & 0x00FFFFFFu));
        w.push_back(0x58000000u | (colour >> 24u));
        w.push_back(0x01000000u | (st.pool - st.pool0));  // BASE 0x0B (kVertexBase): the forward run's base
        w.insert(w.end(), st.quads >> 2u, kPrim);
        st.pool += st.quads * 10u;
        st.quads = 0u;
        return;
    }
    m.s32(st.s5, 0x55000000u | (colour & 0x00FFFFFFu));
    m.s32(st.s5 + 4u, 0x58000000u | (colour >> 24u));
    m.s32(st.s5 + 8u, 0x10000000u | ((st.pool >> 8u) & 0x00FF0000u));
    m.s32(st.s5 + 12u, 0x01000000u | (st.pool & 0x00FFFFFFu));
    st.s5 += 16u;
    for (std::uint32_t k = 0; k < (st.quads >> 2u); ++k, st.s5 += 4u) m.s32(st.s5, kPrim);
    st.pool += st.quads * 10u;
    st.quads = 0u;
}

// Everything after the age test, for one particle (the game's order).
#if !defined(__vita__)
float g_dbg_colour[4], g_dbg_set[4], g_dbg_a44, g_dbg_alpha, g_dbg_scale;
std::uint32_t g_dbg_bytes;
#endif
template <class Reader>
void particle(const Consts &K, const Reader &r, float age, const psprecomp::AllegrexContext &cv, const Ram &m, State &st) {
    // Position at its age: pos + vel * age + gravity * age^2.
    // (VFPU: plain products; MUL.S, the FPU's, goes through mul().)
    const float age2 = age * age;
    float w[3];
    for (int l = 0; l < 3; ++l) {
        const float v = r.pf(16u + l * 4u) * age, g = K.gravity[l] * age2;
        w[l] = (v + r.pf(l * 4u)) + g;
    }
    // Projected (columns 0-2, then column 3), y and z negated.
    float clip[3];
    for (int row = 0; row < 3; ++row) {
        float sum = 0.0f;
        sum += K.col[0][row] * w[0];
        sum += K.col[1][row] * w[1];
        sum += K.col[2][row] * w[2];
        if (row == 2) sum += 0.0f * 0.0f;
        clip[row] = sum + K.col[3][row];
    }
    clip[1] = -clip[1];
    clip[2] = -clip[2];
    const float z = clip[2];
    if (lt(z, K.near_z) || !lt(z, K.far_z)) return;
    {
        const float rx = mul(z, K.c148), ry = mul(z, K.c144);
        if (!lt(clip[0], rx) || lt(clip[0], -rx) || !lt(clip[1], ry) || lt(clip[1], -ry)) return;
    }
    // Life stage: colour and size.
    float colour[4], size;
    if (!le(K.split, age)) {
        const float t = age / K.split;
        const float s0 = r.af(212u), s1 = r.af(216u);
        size = eq(s0, s1) ? s1 : s0 + mul(s1 - s0, t);
        for (int l = 0; l < 4; ++l) {
            const float c0 = r.af(64u + l * 4u), c1 = r.af(80u + l * 4u);
            colour[l] = c0 + mul(c1 - c0, t);
        }
    } else {
        const float t = (age - K.split) / (K.life - K.split);
        const float s0 = r.af(216u), s1 = r.af(220u);
        size = eq(s0, s1) ? s1 : s0 + mul(s1 - s0, t);
        for (int l = 0; l < 4; ++l) {
            const float c0 = r.af(80u + l * 4u), c1 = r.af(96u + l * 4u);
            colour[l] = c0 + mul(c1 - c0, t);
        }
    }
    const float pixels = mul(mul(r.pf(40u), K.k_size), size);
    const float inv_z = 1.0f / z;
    const float s = mul(inv_z, pixels);
    const float inv2 = 1.0f / 2.0f;
    float half_x = (K.size_x * s) * inv2, half_y = (K.size_y * s) * inv2;
    if (!le(half_x, K.max_half)) half_x = half_y = K.max_half;
    if (lt(half_x, K.min_half)) return;
    // Fade at both ends of the depth window.
    const float fa = mul(z - K.near_z, K.fade_near), fb = mul(K.far_z - z, K.fade_far);
    float alpha;
    if (lt(fa, fb)) alpha = lt(fa, 1.0f) ? fa : 1.0f;
    else alpha = lt(fb, 1.0f) ? fb : 1.0f;
    if (le(alpha, 0.005f)) return;
    // Screen position.
    float sx = ((clip[0] * inv_z) * K.w1240) * K.k1 + K.half_w;
    float sy = ((clip[1] * inv_z) * K.w1244) * K.k2 + K.half_h;
    if (K.count >= 60u) {
        const std::int32_t ix = static_cast<std::int32_t>(cv.fpu_float_to_word_ct<1u>(sx));
        const std::int32_t iy = static_cast<std::int32_t>(cv.fpu_float_to_word_ct<1u>(sy));
        const std::int32_t hx = static_cast<std::int32_t>(cv.fpu_float_to_word_ct<1u>(-half_x));
        const std::int32_t hy = static_cast<std::int32_t>(cv.fpu_float_to_word_ct<1u>(-half_y));
        if (ix < hx || iy < hy || K.screen_w < ix + hx || K.screen_h < iy + hy) return;
    }
    const float depth = mul(1.0f / ((z - K.cam_near) / (K.cam_far - K.cam_near)), K.k_depth);
    // Colour bytes.
    float c[4];
    if (K.rotating) {
        for (int l = 0; l < 4; ++l) c[l] = colour[l] * r.af(128u + l * 4u);
    } else {
        const float scale = std::bit_cast<float>(r.pw(32u));
        for (int l = 0; l < 4; ++l) c[l] = colour[l] * scale;
    }
    c[3] = c[3] * r.pf(44u);
    // The rotating kind's code keeps the settings' vector in the register the
    // gain (2, 2, 2) is loaded into elsewhere (only its w gets the alpha):
    // its colour is scaled by that vector twice and never doubled.
    const float gain[4]{K.rotating ? r.af(128u) : 2.0f, K.rotating ? r.af(132u) : 2.0f, K.rotating ? r.af(136u) : 2.0f, alpha};
    std::uint32_t bytes = 0u;
    for (int l = 0; l < 4; ++l) {
        float v = (c[l] * gain[l]) * (1.0f / 255.0f);
        v = v <= 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
        v = v * 255.0f;
        bytes |= (cv.fpu_float_to_word_ct<1u>(v) & 0xFFu) << (l * 8u);
    }
    st.last_colour = bytes;
#if !defined(__vita__)
    if (K.rotating) {  // gxm102 research (PC): the last particle's colour inputs
        g_dbg_colour[0] = colour[0], g_dbg_colour[1] = colour[1], g_dbg_colour[2] = colour[2], g_dbg_colour[3] = colour[3];
        for (int l = 0; l < 4; ++l) g_dbg_set[l] = r.af(128u + l * 4u);
        g_dbg_a44 = r.pf(44u), g_dbg_alpha = alpha, g_dbg_bytes = bytes, g_dbg_scale = std::bit_cast<float>(r.pw(32u));
    }
#endif
    if ((bytes >> 24u) < 18u) return;
    if (st.skip_draw) return;  // gxm114 (measure)
    if (st.colour_words != bytes && st.quads > 0u) {
        flush(m, st, st.colour_words);
        st.colour_words = bytes;
    }
    // The strip: (-x,-y) (-x,+y) (+x,-y) (+x,+y) with their texture corners.
    const std::uint32_t pool = st.pool + st.quads * 10u;
    float corner[4][2]{{-half_x, -half_y}, {-half_x, half_y}, {half_x, -half_y}, {half_x, half_y}};
    if (K.rotating) {
        // 0x088493DC: q = angle * 2/pi, sin and cos of q quarter turns; the
        // game's y factor is 2 sin^2 cos. Corners (vertex order 0, 1, 2, 3):
        // (-s, c), (c, y2), -(c, y2), -(-s, c), each times the scaled halves.
        const float angle = mul(mul(r.pf(28u), age), K.spin);
        const float q = angle * std::bit_cast<float>(0x3F22F983u);
        const float s = psprecomp::vfpu_sin(q * 1.57079632679489661923f);
        const float co = psprecomp::vfpu_cos(q * 1.57079632679489661923f);
        float y2 = s * s;
        y2 = y2 * co;
        y2 = y2 + y2;
        const float hx = half_x * K.rot_scale, hy = half_y * K.rot_scale;
        const float ns = -s;
        corner[0][0] = ns * hx;
        corner[0][1] = co * hy;
        corner[1][0] = co * hx;
        corner[1][1] = y2 * hy;
        corner[2][0] = (-co) * hx;
        corner[2][1] = (-y2) * hy;
        corner[3][0] = (-ns) * hx;
        corner[3][1] = (-co) * hy;
    }
    const std::uint32_t uv[4][2]{{0u, 0u}, {K.u_max, 0u}, {0u, K.v_max}, {K.u_max, K.v_max}};
    const std::uint32_t iz = cv.fpu_float_to_word_ct<1u>(depth);
    if (st.packet != nullptr && st.batch) {
        std::vector<std::uint8_t> &v = st.packet->vertices;
        const std::size_t at = static_cast<std::size_t>(st.entry_vertices + st.quads) * 16u;
        if (v.size() < at + 64u) v.resize(at + 64u);
        for (int k = 0; k < 4; ++k) {
            // u16 uv, the run's colour (set when the run closes), u16 xyz, pad.
            const std::uint16_t h[8]{static_cast<std::uint16_t>(uv[k][0]), static_cast<std::uint16_t>(uv[k][1]), 0u, 0u,
                                     static_cast<std::uint16_t>(cv.fpu_float_to_word_ct<1u>(sx + corner[k][0])),
                                     static_cast<std::uint16_t>(cv.fpu_float_to_word_ct<1u>(sy + corner[k][1])),
                                     static_cast<std::uint16_t>(iz), 0u};
            std::memcpy(v.data() + at + k * 16u, h, 16u);
        }
        st.quads += 4u;
        return;
    }
    if (st.packet != nullptr) {
        std::vector<std::uint8_t> &v = st.packet->vertices;
        const std::size_t at = pool - st.pool0;
        if (v.size() < at + 40u) v.resize(at + 40u);
        for (int k = 0; k < 4; ++k) {
            const std::uint16_t h[5]{static_cast<std::uint16_t>(uv[k][0]), static_cast<std::uint16_t>(uv[k][1]),
                                     static_cast<std::uint16_t>(cv.fpu_float_to_word_ct<1u>(sx + corner[k][0])),
                                     static_cast<std::uint16_t>(cv.fpu_float_to_word_ct<1u>(sy + corner[k][1])),
                                     static_cast<std::uint16_t>(iz)};
            std::memcpy(v.data() + at + k * 10u, h, 10u);
        }
        st.quads += 4u;
        return;
    }
    for (int k = 0; k < 4; ++k) {
        const std::uint32_t at = pool + k * 10u;
        m.s16(at + 4u, cv.fpu_float_to_word_ct<1u>(sx + corner[k][0]));
        m.s16(at + 6u, cv.fpu_float_to_word_ct<1u>(sy + corner[k][1]));
        m.s16(at + 8u, iz);
        m.s16(at + 0u, uv[k][0]);
        m.s16(at + 2u, uv[k][1]);
    }
    st.quads += 4u;
}

// gxm45: the particles past their age test computed on a worker (core 3 when
// allowed), from copies; core 0 reserves the worst case in the list (5 words
// a particle) and in the pool (40 bytes a particle) of the frame's fixed
// particle block, and the worker pads the list words it did not use with
// NOPs. Off by default (Vita particles_async.txt on; PC
// PSPRECOMP_BURNOUT_PARTICLES_ASYNC=1): the list then differs from the
// game's (padding, pool pointer) though the picture does not.
struct Job {
    Consts K;
    std::uint32_t settings[64];
    std::vector<std::uint32_t> parts;  // 12 words a particle
    std::vector<float> ages;
    std::uint32_t s5, s5_end, pool;
};
burnout::SyncMutex g_mutex{"particles_worker"};
burnout::SyncCondition g_cv{"particles_worker", g_mutex};
std::vector<std::unique_ptr<Job>> g_queue, g_spare;
bool g_working{}, g_started{};
std::uint64_t g_jobs{}, g_join_waits{}, g_fallbacks{};
const Ram *g_worker_ram{};

void work(const Job &job) {
    static const psprecomp::AllegrexContext cv{};
    const Ram &m = *g_worker_ram;
    State st{job.s5, job.pool};
    for (std::size_t i = 0; i < job.ages.size(); ++i) {
        const CopyReader r{job.parts.data() + i * 12u, job.settings};
        particle(job.K, r, job.ages[i], cv, m, st);
    }
    if (st.quads > 0u) flush(m, st, st.last_colour);
    for (; st.s5 < job.s5_end; st.s5 += 4u) m.s32(st.s5, 0u);  // NOP
}
void worker_loop() {
    for (;;) {
        std::unique_ptr<Job> job;
        {
            std::unique_lock lock(g_mutex);
            g_cv.wait(lock, [] { return !g_queue.empty(); });
            job = std::move(g_queue.front());
            g_queue.erase(g_queue.begin());
            g_working = true;
        }
        work(*job);
        std::lock_guard lock(g_mutex);
        job->parts.clear();
        job->ages.clear();
        g_spare.push_back(std::move(job));
        g_working = false;
        g_cv.notify_all();
    }
}
#if defined(__vita__)
void *worker_main(void *) {
    const bool core3 = burnout::move_to_system_core(SCE_KERNEL_CPU_MASK_USER_2);
    std::fprintf(stderr, "[fx] particles worker on %s\n", core3 ? "core 3" : "core 2");
    sceKernelChangeThreadPriority(sceKernelGetThreadId(), 100);
    worker_loop();
    return nullptr;
}
#endif
void start_worker() {
    if (g_started) return;
    g_started = true;
#if defined(__vita__)
    pthread_t t;
    if (pthread_create(&t, nullptr, worker_main, nullptr) == 0) pthread_detach(t);
#else
    std::thread(worker_loop).detach();
#endif
}
const bool g_async_setting = [] {
#if defined(__vita__)
    std::FILE *f = std::fopen("ux0:data/burnout/particles_async.txt", "rb");
    if (f != nullptr) std::fclose(f);
    return f != nullptr;
#else
    const char *v = std::getenv("PSPRECOMP_BURNOUT_PARTICLES_ASYNC");
    return v != nullptr && v[0] == '1';
#endif
}();
// The frame's particle block: [lo, hi), found from the BASE/JUMP words the
// game writes just before it (0x08849xxx reserves 143 208 bytes).
std::uint32_t g_block_lo{}, g_block_hi{};
bool in_block(const Ram &m, std::uint32_t pool, std::uint32_t bytes) {
    const std::uint32_t at = pool & 0x0FFFFFFFu;
    const std::uint32_t base_word = m.l32(pool - 8u), jump_word = m.l32(pool - 4u);
    if ((base_word >> 24u) == 0x10u && (jump_word >> 24u) == 0x08u) {
        const std::uint32_t hi = ((base_word & 0x00FF0000u) << 8u) | (jump_word & 0x00FFFFFFu);
        if (hi - at == 143200u) {
            g_block_lo = at;
            g_block_hi = hi;
        }
    }
    return g_block_hi != 0u && at >= g_block_lo && at < g_block_hi && bytes <= g_block_hi - at;
}

}  // namespace

void join() {
    if (!g_started) return;
    static std::uint64_t joins = 0u;
    {
        std::unique_lock lock(g_mutex);
        if (!g_queue.empty() || g_working) ++g_join_waits;
        g_cv.wait(lock, [] { return g_queue.empty() && !g_working; });
    }
    if (++joins % 1200u == 0u)
        std::fprintf(stderr, "[fx] particles on the worker: %llu jobs, %llu left here (block full or unknown), %llu of %llu joins waited%c",
                     static_cast<unsigned long long>(g_jobs), static_cast<unsigned long long>(g_fallbacks),
                     static_cast<unsigned long long>(g_join_waits), static_cast<unsigned long long>(joins), 10);
}

// The hook: true when the call was done (ctx.pc = ra), false to leave it to
// the game's code (nothing written).
// gxm102: the rotating kind by hand. Vita no_particles_rot.txt off; PC
// PSPRECOMP_BURNOUT_PARTICLES_ROT=0 off.
const bool g_rotating_hand = [] {
#if defined(__vita__)
    std::FILE *f = std::fopen("ux0:data/burnout/no_particles_rot.txt", "rb");
    if (f != nullptr) std::fclose(f);
    return f == nullptr;
#else
    const char *v = std::getenv("PSPRECOMP_BURNOUT_PARTICLES_ROT");
    return v == nullptr || v[0] != '0';
#endif
}();

bool run(psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx, bool async_ok) {
    const Ram m{rt.memory()};
    const std::uint32_t list = ctx.gpr[4], a = ctx.gpr[5], ra = ctx.gpr[31];
    if (m.l32(a + 176u) == 5u && !g_rotating_hand) return false;  // rotating sprites: the game's code
    if (m.l32(a + 176u) == 5u) {
        static std::uint64_t rotating_calls = 0u;
        if ((++rotating_calls & 255u) == 1u)
            std::fprintf(stderr, "[hand] particles: rotating kind, %llu calls\n", static_cast<unsigned long long>(rotating_calls));
    }

    // 0x08847E88: texture and blend words.
    ctx.gpr[4] = a;
    ctx.gpr[31] = 0x0884887Cu;
    if (!burnout_native_call(rt, ctx, 0x08847E88u, 0x0884887Cu)) return false;

    Consts K{};
    K.u_max = 0u;
    K.v_max = 0u;
    if (const std::uint32_t tex = m.l32(a + 56u); tex != 0u) {
        K.u_max = m.l32(tex + 12u) & 0xFFFFu;
        K.v_max = m.l32(tex + 16u) & 0xFFFFu;
    }
    // View-projection columns.
    for (int c = 0; c < 4; ++c)
        for (int l = 0; l < 4; ++l) K.col[c][l] = m.lf(kCamera + 1264u + c * 16u + l * 4u);
    const float vp0 = m.lf(kCamera + 1248u), vp1 = m.lf(kCamera + 1252u);
    const std::uint32_t cam = m.l32(kCamera + 1088u);
    K.c144 = m.lf(cam + 144u);
    K.c148 = m.lf(cam + 148u);
    // Depth window.
    K.cam_near = m.lf(cam + 180u);
    K.cam_far = m.lf(cam + 184u);
    K.near_z = K.cam_near;
    if (const float p = mul(mul(K.c144, m.lf(a + 200u)), m.lf(0x08B6D01Cu)); le(K.near_z, p)) K.near_z = p;
    K.far_z = m.lf(cam + 184u);
    if (const float p = mul(K.c144, m.lf(a + 204u)); !lt(K.far_z, p)) K.far_z = p;
    K.w1240 = static_cast<float>(static_cast<std::int32_t>(m.l32(kCamera + 1240u)));
    K.w1244 = static_cast<float>(static_cast<std::int32_t>(m.l32(kCamera + 1244u)));
    K.size_x = K.w1240 / mul(vp0, 4.0f);
    K.size_y = K.w1244 / mul(vp1, 4.0f);
    K.fade_near = 1.0f / mul(m.lf(a + 192u), K.c144);
    K.fade_far = 1.0f / mul(m.lf(a + 196u), K.c144);
    K.half_w = mul(static_cast<float>(static_cast<std::int32_t>(m.l32(kCamera))), 0.5f);
    K.half_h = mul(static_cast<float>(static_cast<std::int32_t>(m.l32(kCamera + 4u))), 0.5f);
    K.screen_w = static_cast<std::int32_t>(m.l32(kCamera));
    K.screen_h = static_cast<std::int32_t>(m.l32(kCamera + 4u));
    K.k1 = m.lf(0x08B6D020u);
    K.k2 = m.lf(0x08B6D024u);
    K.k_size = m.lf(0x08B6D014u);
    const float k_max = m.lf(0x08B6D018u);
    K.k_depth = m.lf(0x08B6D028u);
    K.gravity[0] = m.lf(a + 160u);
    K.gravity[1] = m.lf(a + 164u);
    K.gravity[2] = m.lf(a + 168u);
    K.life = m.lf(a + 180u);
    K.split = mul(m.lf(a + 184u), K.life);
    K.rotating = m.l32(a + 176u) == 5u;
    K.spin = m.lf(0x08B6D030u);
    K.rot_scale = m.lf(0x08B6D034u);
    K.now = m.lf(a + 188u);
    K.min_half = m.lf(a + 156u);
    K.max_half = mul(mul(m.lf(a + 208u), 0.5f), k_max);
    K.count = m.l32(list + 4u);
    const std::uint32_t count = K.count, array = m.l32(list);

    // gxm42: the particles ahead asked for while this one is tested (most are
    // rejected by their age alone: the loop waits on memory). Vita
    // no_particles_prefetch.txt off.
    static const bool prefetch = [] {
#if defined(__vita__)
        std::FILE *f = std::fopen("ux0:data/burnout/no_particles_prefetch.txt", "rb");
        if (f != nullptr) std::fclose(f);
        return f == nullptr;
#else
        return true;
#endif
    }();
    const std::uint8_t *host_array = prefetch ? rt.memory().raw_pointer(array, count * 48u) : nullptr;
    State st{ctx.gpr[21], m.l32(kPool)};
    bool done_async = false;
    if (async_ok && g_async_setting && host_array != nullptr) {
        // The age tests here; the rest on the worker.
        std::unique_ptr<Job> job;
        {
            std::lock_guard lock(g_mutex);
            if (!g_spare.empty()) {
                job = std::move(g_spare.back());
                g_spare.pop_back();
            }
        }
        if (job == nullptr) job = std::make_unique<Job>();
        for (std::uint32_t i = 0; i < count; ++i) {
            const std::uint32_t p = array + i * 48u;
#if defined(__GNUC__)
            if (i + 6u < count) __builtin_prefetch(host_array + (i + 6u) * 48u);
#endif
            const float age = K.now - m.lf(p + 12u);
            if (!lt(age, K.life) || le(age, 0.0f)) continue;
            job->ages.push_back(age);
            std::uint32_t words[12];
            std::memcpy(words, host_array + i * 48u, 48u);
            job->parts.insert(job->parts.end(), words, words + 12);
        }
        const std::uint32_t n = static_cast<std::uint32_t>(job->ages.size());
        if (n != 0u && in_block(m, st.pool, n * 40u)) {
            for (std::uint32_t k = 0; k < 64u; ++k) job->settings[k] = m.l32(a + k * 4u);
            job->K = K;
            job->s5 = st.s5;
            job->s5_end = st.s5 + n * 20u;
            job->pool = st.pool;
            st.s5 = job->s5_end;
            st.pool += n * 40u;
            static const Ram worker_ram{rt.memory()};
            g_worker_ram = &worker_ram;
            start_worker();
            std::lock_guard lock(g_mutex);
            ++g_jobs;
            g_queue.push_back(std::move(job));
            g_cv.notify_all();
            done_async = true;
        } else {
            if (n != 0u) ++g_fallbacks;
            job->parts.clear();
            job->ages.clear();
            std::lock_guard lock(g_mutex);
            g_spare.push_back(std::move(job));
        }
    }
    if (!done_async) {
        // gxm75: into a frame packet entry (the list gets its NOP, then the
        // BASE the game's words leave).
        if (burnout::packet::enabled()) {
            st.packet = &burnout::packet::begin();
            st.pool0 = st.pool;
            st.batch = g_batch;
            st.skip_draw = (burnout::packet::gpu_ab_phase() & 2) != 0;
            // The frame's particle block (its start: right after the game's BASE and JUMP over it).
            if ((m.l32(st.pool - 8u) >> 24u) == 0x10u && (m.l32(st.pool - 4u) >> 24u) == 0x08u) burnout::packet::note_empty_pool(st.pool);
        }
        // gxm94: through host pointers when the particle array and the
        // settings are plain RAM (one lookup a call instead of one a float).
        const std::uint8_t *host_settings = host_array != nullptr ? rt.memory().raw_pointer(a, 256u) : nullptr;
        for (std::uint32_t i = 0; i < count; ++i) {
            const std::uint32_t p = array + i * 48u;
#if defined(__GNUC__)
            if (host_array != nullptr && i + 6u < count) __builtin_prefetch(host_array + (i + 6u) * 48u);
#endif
            if (host_settings != nullptr) {
                const auto *part = reinterpret_cast<const std::uint32_t *>(host_array + i * 48u);
                const float age = K.now - std::bit_cast<float>(part[3]);
                if (!lt(age, K.life) || le(age, 0.0f)) continue;
                particle(K, CopyReader{part, reinterpret_cast<const std::uint32_t *>(host_settings)}, age, ctx, m, st);
                continue;
            }
            const float age = K.now - m.lf(p + 12u);
            if (!lt(age, K.life) || le(age, 0.0f)) continue;
            particle(K, GuestReader{m, p, a}, age, ctx, m, st);
        }
        if (st.quads > 0u) flush(m, st, st.last_colour);
#if !defined(__vita__)
        if (K.rotating && std::getenv("PSPRECOMP_BURNOUT_PARTICLES_ROTDBG") != nullptr) {
            static int shown = 0;
            if (shown++ < 40)
                std::fprintf(stderr, "[rotdbg] last %08X colour %.6g %.6g %.6g %.6g set %.6g %.6g %.6g %.6g a44 %.6g alpha %.6g scale32 %.6g\n",
                             g_dbg_bytes, g_dbg_colour[0], g_dbg_colour[1], g_dbg_colour[2], g_dbg_colour[3], g_dbg_set[0], g_dbg_set[1],
                             g_dbg_set[2], g_dbg_set[3], g_dbg_a44, g_dbg_alpha, g_dbg_scale);
        }
#endif
        if (st.packet != nullptr && st.batch && st.batch_quads != 0u) {
            std::vector<std::uint32_t> &w = st.packet->words;
            w.push_back(0x01000000u);  // the entry's first vertex (BASE 0x0B)
            w.push_back(kVtypeBatch);
            w.insert(w.end(), st.batch_quads, kPrim);
            w.push_back(0x55000000u | (st.exit_colour & 0x00FFFFFFu));
            w.push_back(0x58000000u | (st.exit_colour >> 24u));
            w.push_back(burnout::packet::kRestoreVtype);
            st.packet->vertices.resize(static_cast<std::size_t>(st.entry_vertices) * 16u);
        }
        if (st.packet != nullptr && !st.packet->words.empty()) {
            m.s32(st.s5, burnout::packet::commit(*st.packet));
            // gxm78: no VADDR after it (it pointed into the particle block,
            // which the enqueue copy then kept with its margin).
            m.s32(st.s5 + 4u, 0x10000000u | ((st.pool >> 8u) & 0x00FF0000u));
            st.s5 += 8u;
        }
    }
    m.s32(kPool, st.pool);

    // 0x08847F34: the closing words.
    ctx.gpr[21] = st.s5;
    ctx.gpr[4] = a;
    ctx.gpr[31] = 0x08849834u;
    if (!burnout_native_call(rt, ctx, 0x08847F34u, 0x08849834u)) return false;
    ctx.gpr[31] = ra;
    ctx.pc = ra;
    return true;
}

}  // namespace burnout::particles
