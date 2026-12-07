// Tyre marks (0x0884AB9C), written by hand (PLAN_NATIF.md; out/research/skid_notes.md).
//
// For each pair of consecutive history slots (the car's matrix at the last
// few moments, 0x08E3C7A0), each side and each wheel, the marks' points still
// alive at both moments are placed by the two slot matrices, widened along
// the mark's normal and written as 4 packed vertices (8 bytes: a texture
// short and three 16-bit coordinates) into the frame's pool (0x08E3C794),
// with the wheel's colour words and its strips in the list (s5). Same
// arithmetic and order as the game's VFPU code (plain float products, the
// VFPU's own min/max, cross product, dot, rsq, f2in and i2s). Checked against
// the game's code call by call on the PC (PSPRECOMP_BURNOUT_SKID_CHECK=1).

#include "psprecomp/allegrex_context.hpp"
#include "psprecomp/guest_memory.hpp"
#include "psprecomp/runtime.hpp"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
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
#include <thread>
#endif

bool burnout_native_call(psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx, std::uint32_t target, std::uint32_t return_address);

namespace burnout::skid {
namespace {

struct Ram {
    psprecomp::GuestMemory &memory;
#if defined(PSPRECOMP_AOT_PAGE_TABLE)
    const psprecomp::GuestMemory::AotFastView view = memory.aot_fast_view();
    std::uint32_t l32(std::uint32_t a) const { return view.aot_load32_at(a, 0); }
    std::uint32_t lu8(std::uint32_t a) const { return view.aot_load8_at(a, 0); }
    void s32(std::uint32_t a, std::uint32_t v) const { view.aot_store32_at(a, 0, v); }
#else
    std::uint32_t l32(std::uint32_t a) const { return memory.load32(a); }
    std::uint32_t lu8(std::uint32_t a) const { return memory.load8(a); }
    void s32(std::uint32_t a, std::uint32_t v) const { memory.store32(a, v); }
#endif
    float lf(std::uint32_t a) const { return std::bit_cast<float>(l32(a)); }
};

// MUL.S as the translated code does it (inf * 0 gives the PSP's NaN).
inline float mul(float a, float b) {
    const std::uint32_t x = std::bit_cast<std::uint32_t>(a) & 0x7FFFFFFFu, y = std::bit_cast<std::uint32_t>(b) & 0x7FFFFFFFu;
    if ((x == 0x7F800000u && y == 0u) || (y == 0x7F800000u && x == 0u)) return std::bit_cast<float>(0x7FC00000u);
    return a * b;
}
inline bool lt(float a, float b) { return !std::isnan(a) && !std::isnan(b) && a < b; }
inline bool eq(float a, float b) { return !std::isnan(a) && !std::isnan(b) && a == b; }

// VFPU vmax on one lane (psprecomp::AllegrexContext::vfpu_minmax_bits).
inline float vmax(float source, float target) {
    return std::bit_cast<float>(psprecomp::AllegrexContext::vfpu_minmax_bits(std::bit_cast<std::uint32_t>(source),
                                                                             std::bit_cast<std::uint32_t>(target), true));
}
// VF2IN with the exponent 31: round to nearest even, saturated; NaN gives INT_MAX.
inline std::int32_t f2in31(float v) {
    if (std::isnan(v)) return std::numeric_limits<std::int32_t>::max();
    const double scaled = static_cast<double>(v * std::ldexp(1.0f, 31));
    if (scaled > static_cast<double>(std::numeric_limits<std::int32_t>::max())) return std::numeric_limits<std::int32_t>::max();
    if (scaled <= static_cast<double>(std::numeric_limits<std::int32_t>::min())) return std::numeric_limits<std::int32_t>::min();
    return static_cast<std::int32_t>(psprecomp::AllegrexContext::round_ties_to_even(scaled));
}
// One packed vertex: VF2IN of (x, x, y, z), lane 0 replaced by `head`, then VI2S.
inline void pack(const float v[3], std::uint32_t head, std::uint32_t out[2]) {
    const std::uint32_t x = static_cast<std::uint32_t>(f2in31(v[0]));
    const std::uint32_t y = static_cast<std::uint32_t>(f2in31(v[1]));
    const std::uint32_t z = static_cast<std::uint32_t>(f2in31(v[2]));
    out[0] = ((head >> 16u) & 0xFFFFu) | (((x >> 16u) & 0xFFFFu) << 16u);
    out[1] = ((y >> 16u) & 0xFFFFu) | (((z >> 16u) & 0xFFFFu) << 16u);
}

// PC: PSPRECOMP_BURNOUT_SKID_RED=1 draws this effect bright red and opaque (to find it on screen).
const bool g_red = [] {
#if defined(__vita__)
    return false;
#else
    const char *v = std::getenv("PSPRECOMP_BURNOUT_SKID_RED");
    return v != nullptr && v[0] == '1';
#endif
}();

constexpr std::uint32_t kSlots = 0x08E3C7A0u;     // history: 80-byte slots (matrix, time at +64), 0x1E0 per ring
constexpr std::uint32_t kSlotRing = 0x08E3C980u;  // which ring
constexpr std::uint32_t kPool = 0x08E3C794u;      // the frame's vertex pool pointer

// MTX columns as 4 vec4 at `a`.
struct Matrix {
    float c[4][4];
};
inline Matrix load_matrix(const Ram &m, std::uint32_t a) {
    Matrix x;
    for (int c = 0; c < 4; ++c)
        for (int l = 0; l < 4; ++l) x.c[c][l] = m.lf(a + c * 16u + l * 4u);
    return x;
}
// VTFM3 (columns 0-2 by x, y, z; the third row adds the matrix's zero corner) then + column 3.
inline void transform(const Matrix &x, const float p[3], float out[3]) {
    for (int r = 0; r < 3; ++r) {
        float sum = 0.0f;
        sum += x.c[0][r] * p[0];
        sum += x.c[1][r] * p[1];
        sum += x.c[2][r] * p[2];
        if (r == 2) sum += x.c[3][2] * 0.0f;  // VTFM3's last row: four lanes, the fourth input 0
        out[r] = sum + x.c[3][r];
    }
}

// gxm38 (Doro's method): core 0 keeps the cheap part (the age tests, the
// list words, the pool pointer: the game's memory as the game leaves it,
// except the vertices); the vertices are computed and written on another
// core from a copy of their inputs, before the list is handed to the GE
// (join(), called by sceGeListEnQueue and the stall updates).
struct PointJob {
    std::uint32_t cursor;  // where its 4 vertices go (in the frame's pool)
    std::uint32_t slot;
    float d, d1, pos[4], vel[4];
};
struct SlotJob {
    Matrix m0, m1;
    std::uint32_t head[4];
};
struct Job {
    const Ram *m{};
    // gxm79: the vertices go to this frame packet entry (cursor: an offset in it).
    burnout::packet::Entry *packet{};
    float width{}, scale{}, drop{};
    std::vector<SlotJob> slots;
    std::vector<PointJob> points;
};

void compute_point(const Ram &m, const Job &job, const PointJob &pj) {
    const SlotJob &sj = job.slots[pj.slot];
    const float d = pj.d, d1 = pj.d1;
    const float dd = d * d, dd1 = d1 * d1;
    const float fall[4]{0.0f, job.drop, 0.0f, job.drop};
    float pa[4], pb[4];
    for (int l = 0; l < 4; ++l) {
        pa[l] = (pj.vel[l] * d + pj.pos[l]) + fall[l] * dd;
        pb[l] = (pj.vel[l] * d1 + pj.pos[l]) + fall[l] * dd1;
    }
    pa[1] = vmax(pa[1], pa[3]);
    pb[1] = vmax(pb[1], pb[3]);
    float wa[3], wb[3];
    transform(sj.m0, pa, wa);
    transform(sj.m1, pb, wb);
    const float dv[3]{wb[0] - wa[0], wb[1] - wa[1], wb[2] - wa[2]};
    float n[3];
    n[0] = wa[1] * dv[2] - wa[2] * dv[1];
    n[1] = wa[2] * dv[0] - wa[0] * dv[2];
    n[2] = ((wa[0] * dv[1] + wa[1] * -dv[0]) + wa[2] * 0.0f) + 0.0f * dv[2];
    float len = ((n[0] * n[0] + n[1] * n[1]) + n[2] * n[2]) + 0.0f * 0.0f;
    len = 1.0f / std::sqrt(len);
    for (int l = 0; l < 3; ++l) n[l] = (n[l] * len) * job.width;
    float v[4][3];
    for (int l = 0; l < 3; ++l) {
        v[0][l] = (wa[l] + n[l]) * job.scale;
        v[1][l] = (wa[l] - n[l]) * job.scale;
        v[2][l] = (wb[l] + n[l]) * job.scale;
        v[3][l] = (wb[l] - n[l]) * job.scale;
    }
    std::uint32_t out[4][2];
    for (int k2 = 0; k2 < 4; ++k2) pack(v[k2], sj.head[k2], out[k2]);
    const std::uint32_t c = pj.cursor;
    if (job.packet != nullptr) {
        std::memcpy(job.packet->vertices.data() + c, out, 32u);  // out[k] = the two words of vertex k
        return;
    }
    m.s32(c + 0u, out[0][0]);
    m.s32(c + 4u, out[0][1]);
    m.s32(c + 8u, out[1][0]);
    m.s32(c + 12u, out[1][1]);
    m.s32(c + 16u, out[2][0]);
    m.s32(c + 20u, out[2][1]);
    m.s32(c + 24u, out[3][0]);
    m.s32(c + 28u, out[3][1]);
}

// The worker (core 3 when the system lets it run there, else core 2).
burnout::SyncMutex g_mutex{"fx_worker"};
burnout::SyncCondition g_cv{"fx_worker", g_mutex};
std::vector<std::unique_ptr<Job>> g_queue, g_spare;
bool g_working{};
bool g_started{};
std::uint64_t g_jobs{}, g_join_waits{};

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
        for (const PointJob &pj : job->points) compute_point(*job->m, *job, pj);
        std::lock_guard lock(g_mutex);
        job->slots.clear();
        job->points.clear();
        g_spare.push_back(std::move(job));
        g_working = false;
        g_cv.notify_all();
    }
}
#if defined(__vita__)
void *worker_main(void *) {
    const bool core3 = burnout::move_to_system_core(SCE_KERNEL_CPU_MASK_USER_2);
    std::fprintf(stderr, "[fx] worker thread on %s\n", core3 ? "core 3" : "core 2");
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
std::unique_ptr<Job> take_job() {
    std::lock_guard lock(g_mutex);
    if (g_spare.empty()) return std::make_unique<Job>();
    std::unique_ptr<Job> job = std::move(g_spare.back());
    g_spare.pop_back();
    return job;
}

// Vita: on by default (no_skid_async.txt: the vertices on core 0 as before);
// PC: PSPRECOMP_BURNOUT_SKID_ASYNC=1.
const bool g_async_setting = [] {
#if defined(__vita__)
    std::FILE *f = std::fopen("ux0:data/burnout/no_skid_async.txt", "rb");
    if (f != nullptr) std::fclose(f);
    return f == nullptr;
#else
    const char *v = std::getenv("PSPRECOMP_BURNOUT_SKID_ASYNC");
    return v != nullptr && v[0] == '1';
#endif
}();

}  // namespace

void join() {
    if (!g_started) return;
    static std::uint64_t joins = 0u;
    static double waited_ms = 0.0;
    const auto t = std::chrono::steady_clock::now();
    {
        std::unique_lock lock(g_mutex);
        if (!g_queue.empty() || g_working) ++g_join_waits;
        g_cv.wait(lock, [] { return g_queue.empty() && !g_working; });
    }
    waited_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
    if (++joins % 1200u == 0u)
        std::fprintf(stderr, "[fx] wheel effect on the worker: %llu jobs, %llu of %llu joins waited, %.3f ms waited per join\n",
                     static_cast<unsigned long long>(g_jobs), static_cast<unsigned long long>(g_join_waits),
                     static_cast<unsigned long long>(joins), waited_ms / static_cast<double>(joins));
}

bool run(psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx, bool async_ok) {
    const Ram m{rt.memory()};
    const std::uint32_t p = ctx.gpr[4], ra = ctx.gpr[31];
    const std::uint32_t a = m.l32(p + 232u);
    const float low = mul(m.lf(0x08C30E00u + 28u), 2.0f);  // marks younger than this: not drawn yet
    const float drop = mul(m.lf(a + 80u), 0.5f);           // fall per age^2 (C130's y and w)
    // 0x08A63180: the texture's words.
    ctx.gpr[4] = m.l32(p + 236u);
    ctx.gpr[5] = 0x40000000u;
    ctx.gpr[31] = 0x0884AC1Cu;
    if (!burnout_native_call(rt, ctx, 0x08A63180u, 0x0884AC1Cu)) return false;

    const std::uint32_t ring = m.l32(kSlotRing) * 480u + kSlots;
    const float life = m.lf(a + 92u);
    std::uint32_t slots = 0u;
    for (; slots < 5u; ++slots) {
        const std::uint32_t s = ring + slots * 80u;
        if (!lt(m.lf(ring + 64u) - m.lf(s + 64u), life)) break;
        if (eq(m.lf(s + 64u), m.lf(s + 144u))) break;
    }
    const float width = m.lf(a + 88u);
    const std::uint32_t pool_start = m.l32(kPool);
    const float now = m.lf(ring + 64u);
    const float inv_life = 1.0f / life;
    const float scale = m.lf(0x08B6D518u);
    const float two31 = std::bit_cast<float>(0x4F000000u);

    static const Ram worker_ram{rt.memory()};
    const bool async = async_ok && g_async_setting;
    std::unique_ptr<Job> job = take_job();
    job->m = &worker_ram;
    job->width = width;
    job->scale = scale;
    job->drop = drop;
    std::uint32_t s5 = ctx.gpr[21];
    // gxm79: into a frame packet entry (the list gets its NOP and the BASE).
    burnout::packet::Entry *entry = burnout::packet::enabled() ? &burnout::packet::begin() : nullptr;
    job->packet = entry;
    if (entry != nullptr) burnout::packet::note_empty_pool(pool_start);  // its block (start within 64 bytes of it), for the enqueue copy
    std::uint32_t cursor = entry != nullptr ? 0u : pool_start;  // r3/r4: where the next point's vertices go
    std::uint32_t written = 0u;          // r20: vertices written by the flushed runs
    for (std::uint32_t slot = 0; slot < slots; ++slot) {
        const std::uint32_t s = ring + slot * 80u;
        const float t0 = m.lf(s + 64u), t1 = m.lf(s + 144u);
        const float fa = mul(now - t0, inv_life), fb = mul(now - t1, inv_life);
        const std::uint32_t b0 = ctx.fpu_float_to_word_ct<1u>(mul(fa, 255.0f)) & 0xFFu;
        const std::uint32_t b1 = ctx.fpu_float_to_word_ct<1u>(mul(fb, 255.0f)) & 0xFFu;
        const std::uint32_t head[4]{(b0 | 0xFF00u) << 16u, b0 << 16u, (b1 | 0xFF00u) << 16u, b1 << 16u};
        job->slots.push_back({load_matrix(m, s), load_matrix(m, s + 80u), {head[0], head[1], head[2], head[3]}});
        // The game's loop runs its "side" counter only once (++i < 1): the
        // lists at P+64 only (the ones at P+148 are never used here).
        {
            for (std::uint32_t wheel = 0; wheel < 4u; ++wheel) {
                const std::uint32_t list = p + 64u + wheel * 20u;
                const std::uint32_t colour = p + wheel * 16u;
                const float threshold = m.lf(list + 12u);
                const std::int32_t points = static_cast<std::int32_t>(m.l32(list + 4u));
                const std::int32_t groups = (points + static_cast<std::int32_t>(static_cast<std::uint32_t>(points >> 2) >> 30u)) >> 2;
                const std::uint32_t base = m.l32(list);
                std::uint32_t vertices = 0u;  // r16
                // gxm43: the groups ahead asked for (the age tests wait on memory).
                const std::uint8_t *host_base = groups > 0 ? rt.memory().raw_pointer(base, static_cast<std::uint32_t>(groups) * 144u) : nullptr;
                for (std::int32_t g = 0; g < groups; ++g) {
                    const std::uint32_t at = base + static_cast<std::uint32_t>(g) * 144u;
#if defined(__GNUC__)
                    if (host_base != nullptr && g + 3 < groups) {
                        __builtin_prefetch(host_base + (g + 3) * 144);
                        __builtin_prefetch(host_base + (g + 3) * 144 + 64);
                        __builtin_prefetch(host_base + (g + 3) * 144 + 128);
                    }
#endif
                    for (std::uint32_t k = 0; k < 4u; ++k) {
                        const float pt = m.lf(at + k * 4u);
                        const float d = t0 - pt;
                        if (d >= threshold || d <= low) continue;  // VCMP GE / LE (false with a NaN)
                        const std::uint32_t q = at + 16u + k * 32u;
                        PointJob pj{cursor, slot, d, t1 - pt, {}, {}};
                        for (int l = 0; l < 4; ++l) {
                            pj.pos[l] = m.lf(q + l * 4u);
                            pj.vel[l] = m.lf(q + 16u + l * 4u);
                        }
                        if (async) job->points.push_back(pj);
                        else {
                            if (entry != nullptr && entry->vertices.size() < cursor + 32u) entry->vertices.resize(cursor + 32u);
                            compute_point(m, *job, pj);
                        }
                        cursor += 32u;
                        vertices += 4u;
                    }
                }
                if (vertices == 0u) continue;
                // The wheel's colour (floats 0-255; >= 2^31 as unsigned) and its strips.
                const auto word = [&](float f) {
                    return lt(f, two31) ? ctx.fpu_float_to_word_ct<1u>(f) : ctx.fpu_float_to_word_ct<1u>(f - two31) + 0x80000000u;
                };
                const std::uint32_t rgb = word(m.lf(colour)) | word(m.lf(colour + 4u)) << 8u | word(m.lf(colour + 8u)) << 16u | 0x55000000u;
                if (entry != nullptr) {
                    std::vector<std::uint32_t> &w = entry->words;
                    w.push_back(g_red ? 0x550000FFu : rgb);
                    w.push_back(g_red ? 0x580000FFu : (word(m.lf(colour + 12u)) | 0x58000000u));
                    w.push_back(0x01000000u | (written * 8u));  // BASE kVertexBase
                    w.insert(w.end(), vertices >> 2u, 0x04040004u);
                    m.s32(kPool, m.l32(kPool) + vertices * 8u);
                    written += vertices;
                    continue;
                }
                m.s32(s5, g_red ? 0x550000FFu : rgb);
                m.s32(s5 + 4u, g_red ? 0x580000FFu : (word(m.lf(colour + 12u)) | 0x58000000u));
                const std::uint32_t run = pool_start + written * 8u;
                m.s32(s5 + 8u, ((run >> 8u) & 0x00FF0000u) | 0x10000000u);
                m.s32(s5 + 12u, (run & 0x00FFFFFFu) | 0x01000000u);
                s5 += 16u;
                for (std::uint32_t k = 0; k < (vertices >> 2u); ++k, s5 += 4u) m.s32(s5, 0x04040004u);
                m.s32(kPool, m.l32(kPool) + vertices * 8u);
                written += vertices;
            }
        }
    }
    if (entry != nullptr && !entry->words.empty()) {
        if (entry->vertices.size() < cursor) entry->vertices.resize(cursor);  // before the worker writes them
        m.s32(s5, burnout::packet::commit(*entry));
        m.s32(s5 + 4u, 0x10000000u | ((pool_start >> 8u) & 0x00FF0000u));
        s5 += 8u;
    }
    if (async && !job->points.empty()) {
        start_worker();
        std::lock_guard lock(g_mutex);
        ++g_jobs;
        g_queue.push_back(std::move(job));
        g_cv.notify_all();
    } else {
        job->slots.clear();
        job->points.clear();
        std::lock_guard lock(g_mutex);
        g_spare.push_back(std::move(job));
    }
    ctx.gpr[21] = s5;
    ctx.gpr[31] = ra;
    ctx.pc = ra;
    return true;
}

}  // namespace burnout::skid
