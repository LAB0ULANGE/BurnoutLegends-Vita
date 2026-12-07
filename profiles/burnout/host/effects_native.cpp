// Effect quads (0x088523E8), written by hand (gxm85, frame packet lot 4).
//
// The effect system 0x08852844 (4 calls a frame) jumps over a 25 616-byte
// block of its list, points 0x08B6E86C at it (aligned 16) and calls
// 0x088523E8, which, for 200 elements of 4 particles (element stride 144:
// 4 birth times, then 4 x position and velocity), draws each live particle
// as a camera-facing quad: position at its age (velocity, half age squared,
// gravity on y, floor at w), minus the camera; colour interpolated over its
// life; corners +-right +-up (camera matrix columns, x0.03) scaled to s16;
// 8-byte vertices (u8 uv, s16 xyz) in the block and 6 words per quad in the
// list (colour, alpha, BASE, VADDR, VTYPE, PRIM).
//
// Same arithmetic as the game's code, in its order, on plain floats (the
// VFPU lane operations one by one, its f2i/i2x conversions as the runtime
// does them). With the frame packet on, the vertices and words go to an
// entry (one VADDR, colour words when the colour changes, one VTYPE) and the
// list keeps a NOP and the BASE the game's words leave; the block is noted
// empty, so the enqueue copy leaves it out.
//
// Switches: on by default. Vita no_fx_hand.txt off, fx_check.txt compares
// with the game's code (which then runs: the hand result is computed first
// and checked at the call's return, 0x08852938). PC PSPRECOMP_BURNOUT_FX_HAND
// = 0 off, 2 check.

#include "psprecomp/allegrex_context.hpp"
#include "psprecomp/guest_memory.hpp"
#include "psprecomp/runtime.hpp"

#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <vector>

#include "burnout_bench.hpp"
#include "frame_packet.hpp"
#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

namespace burnout::effects {
namespace {

struct Ram {
    psprecomp::GuestMemory &memory;
#if defined(PSPRECOMP_AOT_PAGE_TABLE)
    const psprecomp::GuestMemory::AotFastView view = memory.aot_fast_view();
    std::uint32_t l32(std::uint32_t a) const { return view.aot_load32_at(a, 0); }
    void s32(std::uint32_t a, std::uint32_t v) const { view.aot_store32_at(a, 0, v); }
#else
    std::uint32_t l32(std::uint32_t a) const { return memory.load32(a); }
    void s32(std::uint32_t a, std::uint32_t v) const { memory.store32(a, v); }
#endif
    float lf(std::uint32_t a) const { return std::bit_cast<float>(l32(a)); }
    void l4(std::uint32_t a, float *v) const {
        for (std::uint32_t i = 0; i < 4u; ++i) v[i] = lf(a + 4u * i);
    }
};

constexpr std::uint32_t kCamera = 0x08BF9B80u;   // camera matrix rows at +1264/+1280/+1296, position at +1216
constexpr std::uint32_t kNow = 0x08C30E20u;      // the effects' clock
constexpr std::uint32_t kScale = 0x08B6E868u;    // position scale to s16
constexpr std::uint32_t kVertices = 0x08B6E86Cu; // the block's vertices (set by 0x08852844)
constexpr std::uint32_t kVtype = 0x12000101u;    // u8 uv, s16 position
constexpr std::uint32_t kPrim = 0x04040004u;     // a 4-vertex strip
constexpr std::uint32_t kReturn = 0x08852938u;   // in 0x08852844, after the call

int mode_from_switches() {
#if defined(__vita__)
    const auto exists = [](const char *path) {
        std::FILE *f = std::fopen(path, "rb");
        if (f != nullptr) std::fclose(f);
        return f != nullptr;
    };
    if (exists("ux0:data/burnout/no_fx_hand.txt")) return 0;
    return exists("ux0:data/burnout/fx_check.txt") ? 2 : 1;
#else
    const char *v = std::getenv("PSPRECOMP_BURNOUT_FX_HAND");
    return v != nullptr ? std::atoi(v) : 1;
#endif
}
const int g_mode = mode_from_switches();

// VF2IN (round to nearest even) of one lane, as the translated code does it
// (value * 2^shift in float, NaN and out of range saturated, ties to even).
// gxm93: floats only (gxm85-92 used ldexp and doubles: ~716 us a call of
// ~170 quads on the Vita, 8.5 % of core 0 in an effect-heavy race). The
// float to compare is the same as the double of it, and |s| < 2^23 is
// rounded by adding and taking off 2^23 (exact, ties to even in the default
// rounding mode); from 2^23 up a float is already whole.
#if defined(__arm__)
// gxm97: on the Vita a float compare that branches stalls (VFP flags to the
// core): the conversion is one VCVTR (round to nearest even per FPSCR,
// saturating like the clamps above), NaN tested on the bits; the scale by
// 2^Shift is exact.
template <int Shift> inline std::int32_t f2i(float value) {
    constexpr float kScale = Shift == 31 ? 2147483648.0f : 16777216.0f;
    const std::uint32_t bits = std::bit_cast<std::uint32_t>(value);
    if ((bits & 0x7FFFFFFFu) > 0x7F800000u) return std::numeric_limits<std::int32_t>::max();
    const float s = value * kScale;
    float r;
    __asm__("vcvtr.s32.f32 %0, %1" : "=t"(r) : "t"(s));
    return std::bit_cast<std::int32_t>(r);
}
// a >= b and a <= b as VFP compares give them (false with a NaN), on the bits.
inline bool f_nan(std::uint32_t x) { return (x & 0x7FFFFFFFu) > 0x7F800000u; }
inline std::int32_t f_key(std::uint32_t x) {
    return static_cast<std::int32_t>(x) < 0 ? static_cast<std::int32_t>(~(x & 0x7FFFFFFFu) + 1u) : static_cast<std::int32_t>(x);
}
inline bool f_ge(float a, float b) {
    const std::uint32_t x = std::bit_cast<std::uint32_t>(a), y = std::bit_cast<std::uint32_t>(b);
    return !(f_nan(x) | f_nan(y)) & (f_key(x) >= f_key(y));
}
inline bool f_le(float a, float b) { return f_ge(b, a); }
template <int Shift> inline std::int32_t f2i_slow(float value) {
#else
inline bool f_ge(float a, float b) { return a >= b; }
inline bool f_le(float a, float b) { return a <= b; }
template <int Shift> inline std::int32_t f2i(float value) {
#endif
    constexpr float kScale = Shift == 31 ? 2147483648.0f : Shift == 24 ? 16777216.0f : 0.0f;
    static_assert(kScale != 0.0f);
    if (value != value) return std::numeric_limits<std::int32_t>::max();
    float s = value * kScale;
    if (s >= 2147483648.0f) return std::numeric_limits<std::int32_t>::max();
    if (s <= -2147483648.0f) return std::numeric_limits<std::int32_t>::min();
    if (s >= 0.0f) {
        if (s < 8388608.0f) {
            const float t = s + 8388608.0f;  // (no fast-math: never folded)
            s = t - 8388608.0f;
        }
    } else if (s > -8388608.0f) {
        const float t = s - 8388608.0f;
        s = t + 8388608.0f;
    }
    return static_cast<std::int32_t>(s);
}
inline std::uint32_t hi16(std::int32_t v) { return (static_cast<std::uint32_t>(v) >> 16u) & 0xFFFFu; }

// gxm110: a quad's 16 conversions (12 corner coordinates, 4 colour lanes)
// were one VCVTR each with a NaN test on the bits (two moves between the VFP
// and the core a value): most of the ~1.7 us a quad, ~1.5 ms a frame on core
// 0 while sparks fly (4 calls of ~180 quads). With NEON they are 5 vector
// conversions. NEON only truncates, and the game's rounds to nearest even:
// the two agree when the scaled value is whole, that is |x| >= 2^-8 for a
// corner coordinate (x * 2^31 is then at least 2^23), and for a colour lane
// >= 0 its byte (bits 24-31) is the same either way. A quad with a
// coordinate below 2^-8, a negative colour lane or a NaN takes the scalar
// path as before. Vita no_fx_neon.txt: scalar only.
#if defined(__ARM_NEON)
const bool g_neon = [] {
    std::FILE *f = std::fopen("ux0:data/burnout/no_fx_neon.txt", "rb");
    if (f != nullptr) std::fclose(f);
    return f == nullptr;
}();
std::uint64_t g_neon_quads{}, g_scalar_quads{};
#endif

// What a call draws: its quads' vertices (32 bytes each) and colours.
struct Result {
    std::vector<std::uint8_t> vertices;
    std::vector<std::uint32_t> colours;
};

// `wide` (gxm115, the frame packet's one draw a call): 16-byte vertices with
// the quad's colour in each (u8 uv, pad, 8888 colour, s16 xyz, pad: vertex
// type 0x11D), 64 bytes a quad instead of 32.
void compute(const Ram &m, std::uint32_t s0, Result &out, bool wide = false) {
    out.vertices.clear();
    out.colours.clear();
    const std::uint32_t quad_bytes = wide ? 64u : 32u;
    const float k003 = std::bit_cast<float>(0x3CF5C28Fu);
    float r0[4], r1[4], r2[4], cam[4];
    m.l4(kCamera + 1264u, r0);
    m.l4(kCamera + 1280u, r1);
    m.l4(kCamera + 1296u, r2);
    m.l4(kCamera + 1216u, cam);
    // 0x08852308 transposes the 3x3: right = column 0, up = column 1.
    const float right[3]{r0[0] * k003, r1[0] * k003, r2[0] * k003};
    const float up[3]{r0[1] * k003, r1[1] * k003, r2[1] * k003};

    const float now = m.lf(kNow);
    const std::uint32_t emitter = m.l32(s0 + 28800u);
    const float life = m.lf(emitter + 12u);
    const float gravity = m.lf(emitter + 72u);
    const float inv_life = 1.0f / life;
    const float oldest = now - life;
    const std::uint32_t a = static_cast<std::int32_t>(m.l32(m.l32(s0 + 28804u) + 12u)) < 16 ? 128u : 255u;
    const std::uint32_t uv[4]{0u, a, a << 8u, a | (a << 8u)};  // high halves of S220..S223
    const float scale = m.lf(kScale);
    float c0[4], c1[4], dc[4];
    m.l4(s0 + 28832u, c0);
    m.l4(s0 + 28848u, c1);
    for (int k = 0; k < 4; ++k) dc[k] = c1[k] - c0[k];

    // gxm94: the 200 elements read through one host pointer (one lookup a
    // call instead of one a float), the output reserved once, the floor
    // (VMAX) in line for finite values. Same arithmetic as before.
    const std::uint8_t *host = m.memory.raw_pointer(s0, 200u * 144u);
    const auto load = [&](std::uint32_t offset) {
        if (host != nullptr) {
            float v;
            std::memcpy(&v, host + offset, 4);
            return v;
        }
        return m.lf(s0 + offset);
    };
    out.vertices.resize(800u * quad_bytes);
    out.colours.reserve(800u);
    std::uint8_t *vout = out.vertices.data();
#if defined(__ARM_NEON)
    const float right4[4]{right[0], right[1], right[2], 0.0f}, up4[4]{up[0], up[1], up[2], 0.0f};
    const float32x4_t vright = vld1q_f32(right4), vup = vld1q_f32(up4), vscale = vdupq_n_f32(scale);
    const float32x4_t vlimit = vdupq_n_f32(0.00390625f), vzero = vdupq_n_f32(0.0f);
#endif
    for (std::uint32_t e = 0; e < 200u; ++e) {
        const std::uint32_t base = e * 144u;
#if defined(__GNUC__)
        // gxm98: the elements are cold (one miss each, ~460 ns): ask for
        // the one 3 ahead (its 144 bytes: five 32-byte lines).
        // gxm112: a miss takes ~0.35 us here and a dead element ~20 cycles:
        // 3 ahead was too near. The birth times' line 10 elements ahead, the
        // positions and velocities 4 ahead.
        if (host != nullptr) {
            if (e + 10u < 200u) __builtin_prefetch(host + base + 10u * 144u);
            if (e + 4u < 200u)
                for (std::uint32_t l = 32u; l < 160u; l += 32u) __builtin_prefetch(host + base + 4u * 144u + l);
        }
#endif
        for (std::uint32_t j = 0; j < 4u; ++j) {
            const float t = load(base + 4u * j);
            if (f_ge(t, now) | f_le(t, oldest)) continue;  // vcmp GE: not born yet; LE: dead
            float pos[4], vel[4];
            for (std::uint32_t k = 0; k < 4u; ++k) {
                pos[k] = load(base + 16u + 32u * j + 4u * k);
                vel[k] = load(base + 32u + 32u * j + 4u * k);
            }
            const float age = now - t;
            const float age2 = age * age;
            const float half = age2 * 0.5f;
            const float fall = half * gravity;
            float c[4];
            for (int k = 0; k < 4; ++k) c[k] = pos[k] + vel[k] * age;
            c[0] = c[0] + half;
            c[1] = c[1] + fall;
            c[2] = c[2] + half;
            c[3] = c[3] + fall;
            c[1] = std::bit_cast<float>(psprecomp::AllegrexContext::vfpu_minmax_bits(
                std::bit_cast<std::uint32_t>(c[1]), std::bit_cast<std::uint32_t>(c[3]), true));
            for (int k = 0; k < 4; ++k) c[k] = c[k] - cam[k];
            const float frac = age * inv_life;
#if defined(__ARM_NEON)
            if (g_neon) {
                float lanes[4];
                for (int k = 0; k < 4; ++k) lanes[k] = c0[k] + dc[k] * frac;
                const float32x4_t vv = vld1q_f32(lanes);
                uint32x4_t fine = vcgeq_f32(vv, vzero);  // false for a NaN
                const float32x4_t cc = vld1q_f32(c);
                const float32x4_t less = vsubq_f32(cc, vright), more = vaddq_f32(cc, vright);
                float32x4_t x[4]{vsubq_f32(less, vup), vsubq_f32(more, vup), vaddq_f32(less, vup), vaddq_f32(more, vup)};
                for (int n = 0; n < 4; ++n) {
                    x[n] = vsetq_lane_f32(1.0f, vmulq_f32(x[n], vscale), 3);  // lane 3 is not a coordinate
                    fine = vandq_u32(fine, vcageq_f32(x[n], vlimit));       // |x| >= 2^-8, false for a NaN
                }
                const uint32x2_t both = vand_u32(vget_low_u32(fine), vget_high_u32(fine));
                if ((vget_lane_u32(both, 0) & vget_lane_u32(both, 1)) == 0xFFFFFFFFu) {
                    const uint16x4_t bytes = vmovn_u32(vshrq_n_u32(vreinterpretq_u32_s32(vcvtq_n_s32_f32(vv, 24)), 24));
                    const uint8x8_t packed = vmovn_u16(vcombine_u16(bytes, bytes));
                    const std::uint32_t colour = vget_lane_u32(vreinterpret_u32_u8(packed), 0);
                    for (int n = 0; n < 4; ++n) {
                        // The high halves of x, y, z.
                        uint16x4_t h = vmovn_u32(vshrq_n_u32(vreinterpretq_u32_s32(vcvtq_n_s32_f32(x[n], 31)), 16));
                        if (wide) {
                            const std::uint32_t head[2]{uv[n], colour};
                            std::memcpy(vout + 16 * n, head, 8);
                            h = vset_lane_u16(0u, h, 3);
                            vst1_u16(reinterpret_cast<std::uint16_t *>(vout + 16 * n + 8), h);
                        } else {
                            // After the corner's uv: u16 uv, x, y, z.
                            h = vext_u16(h, h, 3);
                            h = vset_lane_u16(static_cast<std::uint16_t>(uv[n]), h, 0);
                            vst1_u16(reinterpret_cast<std::uint16_t *>(vout + 8 * n), h);
                        }
                    }
                    vout += quad_bytes;
                    out.colours.push_back(colour);
                    ++g_neon_quads;
                    continue;
                }
                ++g_scalar_quads;
            }
#endif
            std::uint32_t colour = 0u;
            for (int k = 0; k < 4; ++k) {
                const float v = c0[k] + dc[k] * frac;
                colour |= ((static_cast<std::uint32_t>(f2i<24>(v)) >> 24u) & 0xFFu) << (8u * k);
            }
            float q[4][3];
            for (int k = 0; k < 3; ++k) {
                q[0][k] = (c[k] - right[k]) - up[k];
                q[1][k] = (c[k] + right[k]) - up[k];
                q[2][k] = (c[k] - right[k]) + up[k];
                q[3][k] = (c[k] + right[k]) + up[k];
            }
            for (int n = 0; n < 4; ++n) {
                const std::uint32_t hx = hi16(f2i<31>(q[n][0] * scale)), hy = hi16(f2i<31>(q[n][1] * scale)), hz = hi16(f2i<31>(q[n][2] * scale));
                if (wide) {
                    const std::uint32_t words[4]{uv[n], colour, hx | (hy << 16u), hz};
                    std::memcpy(vout + 16 * n, words, 16);
                    continue;
                }
                const std::uint32_t w0 = uv[n] | (hx << 16u);
                const std::uint32_t w1 = hy | (hz << 16u);
                std::memcpy(vout + 8 * n, &w0, 4);
                std::memcpy(vout + 8 * n + 4, &w1, 4);
            }
            vout += quad_bytes;
            out.colours.push_back(colour);
        }
    }
    out.vertices.resize(static_cast<std::size_t>(vout - out.vertices.data()));
}

// gxm96 (measure): only the age tests of the 800 slots, as compute() reads them.
std::uint32_t scan_only(const Ram &m, std::uint32_t s0) {
    const float now = m.lf(kNow);
    const float life = m.lf(m.l32(s0 + 28800u) + 12u);
    const float oldest = now - life;
    const std::uint8_t *host = m.memory.raw_pointer(s0, 200u * 144u);
    std::uint32_t alive = 0u;
    for (std::uint32_t e = 0; e < 200u; ++e)
        for (std::uint32_t j = 0; j < 4u; ++j) {
#if defined(__GNUC__)
            if (j == 0u && host != nullptr && e + 10u < 200u) __builtin_prefetch(host + (e + 10u) * 144u);
#endif
            float t;
            if (host != nullptr) std::memcpy(&t, host + e * 144u + 4u * j, 4);
            else t = m.lf(s0 + e * 144u + 4u * j);
            if (f_ge(t, now) | f_le(t, oldest)) continue;
            ++alive;
        }
    return alive;
}

// The game's words for the quads, from list address s5, vertices from gp.
inline void game_words(std::uint32_t colour, std::uint32_t vaddr, std::uint32_t *w) {
    w[0] = 0x55000000u | (colour & 0x00FFFFFFu);
    w[1] = 0x58000000u | (colour >> 24u);
    w[2] = 0x10000000u | ((vaddr >> 8u) & 0x00FF0000u);
    w[3] = 0x01000000u | (vaddr & 0x00FFFFFFu);
    w[4] = kVtype;
    w[5] = kPrim;
}

// gxm90, gxm115: one draw a call (the quad's colour in its vertices) instead
// of a draw each time the colour changes (20-45 a frame while sparks fly).
// Exact only if the GE does not light these draws: counted on the Vita
// (gxm111: 77,824 draws of this kind, none lit). gxm90 turned the strips
// into triangles after the fact (+60 us a call on core 0); since gxm115
// compute() writes the 16-byte vertices itself and the strips stay strips
// (consecutive PRIMs in one state are one batch). In the frame packet only.
// Vita no_fx_batch.txt, PC PSPRECOMP_BURNOUT_FX_BATCH=0: off.
constexpr std::uint32_t kVtypeBatch = 0x1200011Du;  // u8 uv, 8888 colour, s16 position
const bool g_batch = [] {
#if defined(__vita__)
    std::FILE *f = std::fopen("ux0:data/burnout/no_fx_batch.txt", "rb");
    if (f != nullptr) std::fclose(f);
    return f == nullptr;
#else
    const char *v = std::getenv("PSPRECOMP_BURNOUT_FX_BATCH");
    return v == nullptr || v[0] != '0';
#endif
}();

struct Stats {
    std::uint64_t batches{};
    std::uint64_t calls{}, quads{};
    double ms{};
    std::uint64_t checks{}, bad{}, reported{};
} g_stats;

// fx_check: the hand result waiting for the game's code to finish the call.
struct Pending {
    bool valid = false;
    std::uint32_t s5{}, gp{};
    Result result;
    double game_started{};  // gxm95: the game's code timed against compute()
} g_pending;
double g_hand_ms{}, g_game_ms{}, g_scan_ms{};
std::uint64_t g_alive{}, g_host_null{};
std::uint64_t g_timed{};

}  // namespace

// Entry of 0x088523E8: draws by hand and returns to 0x08852938, or 0 (the
// game's code runs).
std::uint32_t enter(psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
    if (g_mode == 0) return 0u;
    if (g_stats.calls == 0u && g_stats.checks == 0u) {
        static bool said = false;
        if (!said) std::fprintf(stderr, "[hand] 088523E8 effect quads: first call (mode %d, batch %d)\n", g_mode, g_batch ? 1 : 0);
        said = true;
    }
    const Ram m{rt.memory()};
    const double t0 = burnout::host_now_ms();
    const std::uint32_t s0 = ctx.gpr[4];
    const std::uint32_t gp = m.l32(kVertices);
    std::uint32_t s5 = ctx.gpr[21];
    if (g_mode == 2) {
        if (ctx.gpr[31] != kReturn) return 0u;
        const double c0 = burnout::host_now_ms();
        const std::uint32_t alive = scan_only(m, s0);
        const double c1 = burnout::host_now_ms();
        compute(m, s0, g_pending.result);
        const double c2 = burnout::host_now_ms();
        g_scan_ms += c1 - c0;
        g_hand_ms += c2 - c1;
        g_alive += alive;
        g_host_null += m.memory.raw_pointer(s0, 200u * 144u) == nullptr ? 1u : 0u;
        g_pending.game_started = burnout::host_now_ms();
        g_pending.valid = true;
        g_pending.s5 = s5;
        g_pending.gp = gp;
        return 0u;
    }
    static Result result;
    const bool wide = g_batch && burnout::packet::enabled();
    compute(m, s0, result, wide);
    if ((burnout::packet::gpu_ab_phase() & 1) != 0) {  // gxm114 (measure): no effect quads in this window
        result.vertices.clear();
        result.colours.clear();
    }
    const std::uint32_t quads = static_cast<std::uint32_t>(result.colours.size());
    if (burnout::packet::enabled()) {
        burnout::packet::note_empty_pool(gp);
        if (quads != 0u && wide) {
            // gxm115 (Doro, one draw a call): the strips with the colour in
            // each vertex (compute's wide vertices); then the colour words
            // and the vertex type the game's words leave.
            burnout::packet::Entry &entry = burnout::packet::begin();
            entry.vertices.assign(result.vertices.begin(), result.vertices.end());
            const std::uint32_t last = result.colours[quads - 1u];
            std::vector<std::uint32_t> &w = entry.words;
            w.reserve(quads + 6u);
            w.push_back(0x01000000u);   // offset 0 (BASE 0x0B)
            w.push_back(kVtypeBatch);
            w.insert(w.end(), quads, kPrim);  // the vertex address runs on after each PRIM
            w.push_back(0x55000000u | (last & 0x00FFFFFFu));
            w.push_back(0x58000000u | (last >> 24u));
            w.push_back(kVtype);
            m.s32(s5, burnout::packet::commit(entry));
            m.s32(s5 + 4u, 0x10000000u | (((gp + 32u * (quads - 1u)) >> 8u) & 0x00FF0000u));
            s5 += 8u;
            ++g_stats.batches;
        } else if (quads != 0u) {
            burnout::packet::Entry &entry = burnout::packet::begin();
            entry.vertices.assign(result.vertices.begin(), result.vertices.end());
            std::vector<std::uint32_t> &w = entry.words;
            w.reserve(quads * 3u + 4u);
            std::uint32_t last = ~result.colours[0];
            for (std::uint32_t q = 0; q < quads; ++q) {
                const std::uint32_t colour = result.colours[q];
                if (colour != last || q == 0u) {
                    w.push_back(0x55000000u | (colour & 0x00FFFFFFu));
                    w.push_back(0x58000000u | (colour >> 24u));
                    last = colour;
                }
                if (q == 0u) {
                    w.push_back(0x01000000u);  // offset 0 (BASE 0x0B: the forward run's base)
                    w.push_back(kVtype);
                }
                w.push_back(kPrim);  // the vertex address runs on after each PRIM
            }
            m.s32(s5, burnout::packet::commit(entry));
            m.s32(s5 + 4u, 0x10000000u | (((gp + 32u * (quads - 1u)) >> 8u) & 0x00FF0000u));
            s5 += 8u;
        }
    } else {
        std::uint32_t w[6];
        for (std::uint32_t q = 0; q < quads; ++q) {
            const std::uint32_t at = gp + 32u * q;
            for (std::uint32_t i = 0; i < 32u; i += 4u) {
                std::uint32_t word;
                std::memcpy(&word, result.vertices.data() + 32u * q + i, 4);
                m.s32(at + i, word);
            }
            game_words(result.colours[q], at, w);
            for (std::uint32_t i = 0; i < 6u; ++i, s5 += 4u) m.s32(s5, w[i]);
        }
    }
    ctx.gpr[21] = s5;
    g_stats.quads += quads;
    g_stats.ms += burnout::host_now_ms() - t0;
    if ((++g_stats.calls & 511u) == 0u) {
        std::fprintf(stderr, "[hand] 088523E8 effect quads: %.1f us a call, %.1f quads a call over the last 512 calls (%llu batched draws in all)\n",
                     g_stats.ms * 1000.0 / 512.0, static_cast<double>(g_stats.quads) / 512.0,
                     static_cast<unsigned long long>(g_stats.batches));
#if defined(__ARM_NEON)
        std::fprintf(stderr, "[hand] 088523E8 effect quads, gxm110: %llu by NEON, %llu by the scalar path (in all)\n",
                     static_cast<unsigned long long>(g_neon_quads), static_cast<unsigned long long>(g_scalar_quads));
#endif
        g_stats.ms = 0.0;
        g_stats.quads = 0u;
    }
    return ctx.gpr[31];
}

// fx_check: 0x08852938, the game's code has drawn the call; compare.
void check_return(psprecomp::GuestMemory &memory, psprecomp::AllegrexContext &ctx) {
    if (!g_pending.valid) return;
    g_pending.valid = false;
    g_game_ms += burnout::host_now_ms() - g_pending.game_started;
    if ((++g_timed & 255u) == 0u) {
        std::fprintf(stderr, "[hand] 088523E8 timing: compute %.1f us, the game's code %.1f us, age scan alone %.1f us a call; %.1f alive, %llu without host pointer (last 256 calls)\n",
                     g_hand_ms * 1000.0 / 256.0, g_game_ms * 1000.0 / 256.0, g_scan_ms * 1000.0 / 256.0,
                     static_cast<double>(g_alive) / 256.0, static_cast<unsigned long long>(g_host_null));
        g_hand_ms = g_game_ms = g_scan_ms = 0.0;
        g_alive = g_host_null = 0u;
    }
    const Ram m{memory};
    const Result &r = g_pending.result;
    const std::uint32_t quads = static_cast<std::uint32_t>(r.colours.size());
    bool ok = ctx.gpr[21] == g_pending.s5 + 24u * quads;
    std::uint32_t first = 0xFFFFFFFFu;
    for (std::uint32_t i = 0; ok && i < r.vertices.size(); i += 4u) {
        std::uint32_t word;
        std::memcpy(&word, r.vertices.data() + i, 4);
        if (m.l32(g_pending.gp + i) != word) { ok = false; first = i; }
    }
    std::uint32_t w[6];
    for (std::uint32_t q = 0; ok && q < quads; ++q) {
        game_words(r.colours[q], g_pending.gp + 32u * q, w);
        for (std::uint32_t i = 0; i < 6u; ++i)
            if (m.l32(g_pending.s5 + 24u * q + 4u * i) != w[i]) { ok = false; first = 0x80000000u | (q * 6u + i); break; }
    }
    ++g_stats.checks;
    g_stats.quads += quads;
    if (!ok) {
        ++g_stats.bad;
        if (g_stats.reported < 8u) {
            ++g_stats.reported;
            std::fprintf(stderr, "[hand] 088523E8 check: mismatch (%u quads, list %08X -> %08X expected %08X, first %08X)\n",
                         quads, g_pending.s5, ctx.gpr[21], g_pending.s5 + 24u * quads, first);
        }
    }
    if ((g_stats.checks & 1023u) == 0u) {
        std::fprintf(stderr, "[hand] 088523E8 check: %llu calls, %llu mismatched, %.1f quads a call\n",
                     static_cast<unsigned long long>(g_stats.checks), static_cast<unsigned long long>(g_stats.bad),
                     static_cast<double>(g_stats.quads) / 1024.0);
        g_stats.quads = 0u;
    }
}

}  // namespace burnout::effects

std::uint32_t burnout_jump_088523E8(psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
    return burnout::effects::enter(rt, ctx);
}
void burnout_hook_08852938(psprecomp::GuestMemory &memory, psprecomp::AllegrexContext &ctx) {
    burnout::effects::check_return(memory, ctx);
}

// patch_native.py lists 0x08A03C24 (effect, conditional) as a probe entry but
// nothing defined it: units that get it (the labelled profiling set) failed
// to link. Never skipped: the game's code runs.
bool burnout_native_08A03C24(psprecomp::GuestMemory &, psprecomp::AllegrexContext &) { return false; }
