// Sphere against the track's collision tree (0x08A3C868), written by hand
// (gxm126).
//
// The car physics (0x08974394) asks once per full car and step which
// collision triangles a sphere touches: ~0.18 ms a call in the translated
// code on the Vita, 0.6-0.7 ms a frame (PERF_LOG, "Carte du coeur 0").
//
// a0 the tree (box max at +0, min at +16, half-node pairs at +32, leaves at
// +36, u16 +40/+42), a1 the sphere (centre, radius), a2 the asker (a
// direction at +160, its hit list at +496: count, then 64-byte entries).
// The function first calls 0x08A3B7E8 (left to the game's code), then walks
// the tree with a stack of (half-node, mask) and tests each leaf's triangles
// (u16 vertices x 1000 / 65536 + an s8 base x 500; index records of `stride`
// bytes, a fourth index making a second triangle) against the sphere. A hit
// that passes the surface filter is appended to the list (three vertices,
// the normal, the surface word); a full list sets the byte 0x08EBF810.
//
// Same arithmetic as the game's code, in its order, on plain floats: each
// VFPU lane operation as the runtime does it (vdot's zero lanes, the cross
// product's third lane through its prefix). The fourth lanes the game stores
// without having set them (the vertices' and the normal's) are read from the
// VFPU registers at the hook, so the entries match bit for bit.
//
// Hook: 0x08A3C88C (the return of 0x08A3B7E8, frame set, s0-s2 loaded); the
// work done, the translated code goes on at the epilogue 0x08A3D2C4.
//
// Switches: on by default. Vita no_collide_hand.txt off, collide_check.txt
// compares with the game's code (which then runs; the hand result is checked
// at the epilogue). PC PSPRECOMP_BURNOUT_COLLIDE_HAND = 0 off, 2 check.

#include "psprecomp/allegrex_context.hpp"
#include "psprecomp/guest_memory.hpp"
#include "psprecomp/runtime.hpp"

#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "burnout_bench.hpp"
#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

namespace burnout::collide {
namespace {

constexpr std::uint32_t kEpilogue = 0x08A3D2C4u;
constexpr std::uint32_t kFull = 0x08EBF810u;    // byte: a hit list overflowed
constexpr std::uint32_t kMargin = 0x08BAED98u;  // float: the inner box is centre +- this / radius
constexpr std::uint32_t kMaxHits = 96u;

int mode_from_switches() {
#if defined(__vita__)
    const auto exists = [](const char *path) {
        std::FILE *f = std::fopen(path, "rb");
        if (f != nullptr) std::fclose(f);
        return f != nullptr;
    };
    if (exists("ux0:data/burnout/no_collide_hand.txt")) return 0;
    return exists("ux0:data/burnout/collide_check.txt") ? 2 : 1;
#else
    const char *v = std::getenv("PSPRECOMP_BURNOUT_COLLIDE_HAND");
    return v != nullptr ? std::atoi(v) : 1;
#endif
}
const int g_mode = mode_from_switches();

// The game's RAM as one host block (0x08000000, 32 MiB); addresses wrap in
// it, so a wild pointer reads the wrong bytes instead of leaving the block.
struct Ram {
    std::uint8_t *base;
    std::uint8_t *at(std::uint32_t a) const { return base + ((a - 0x08000000u) & 0x01FFFFFFu); }
    std::uint32_t l32(std::uint32_t a) const { std::uint32_t v; std::memcpy(&v, at(a), 4); return v; }
    float lf(std::uint32_t a) const { float v; std::memcpy(&v, at(a), 4); return v; }
};
std::uint16_t h16(const std::uint8_t *p) { std::uint16_t v; std::memcpy(&v, p, 2); return v; }
float hf(const std::uint8_t *p) { float v; std::memcpy(&v, p, 4); return v; }

struct Result {
    std::uint32_t hits{};
    bool full{};               // the byte kFull set, the walk stopped there
    std::uint32_t triangles{}, nodes{}, leaves{};
    std::uint32_t words[kMaxHits][16];
};

// vdot.t as the runtime does it: the fourth lanes are zeros.
inline float dot3(const float *s, const float *t) { return s[0] * t[0] + s[1] * t[1] + s[2] * t[2] + 0.0f * 0.0f; }

// The end of the sphere-triangle decision, once an edge test passed (0x08A3D07C on).
inline bool decide_end(float aa, float bb, float dd, float ab, float bd, float da, float rr) {
    const float s6[3]{aa - ab, bb - bd, dd - da};
    const float s7[3]{bb - ab, dd - bd, aa - da};
    const float s9[3]{bb * aa - ab * ab, dd * bb - bd * bd, aa * dd - da * da};
    const float s0[3]{da * s7[0] + bd * s6[0], ab * s7[1] + da * s6[1], bd * s7[2] + ab * s6[2]};
    const float s2[3]{(s6[0] + s7[0]) * rr, (s6[1] + s7[1]) * rr, (s6[2] + s7[2]) * rr};
    if (!(s9[0] <= s2[0] || s9[0] > s0[0])) return false;
    if (!(s9[1] <= s2[1] || s9[1] > s0[1])) return false;
    if (s9[2] <= s2[2]) return true;
    return !(s9[2] <= s0[2]);
}

// The sphere-triangle decision on the six dot products (0x08A3CF98 on).
inline bool decide(float aa, float bb, float dd, float ab, float bd, float da, float rr) {
    if (aa <= rr || bb <= rr || dd <= rr) return true;
    bool edges;
    if (aa > bb) {
        if (bb > dd) edges = da <= dd || bd <= dd;
        else edges = ab <= bb || bd <= bb;
    } else if (dd > aa) {
        edges = ab <= aa || da <= aa;
    } else {
        edges = da <= dd || bd <= dd;
    }
    return edges && decide_end(aa, bb, dd, ab, bd, da, rr);
}

// vus2i, vi2f 31 and x 1000 in one product: u16 x 2^-16 is exact, so the
// only rounding is the one of u16 x 1000 / 65536, as in the game's code.
constexpr float kVertexScale = 1000.0f / 65536.0f;

#if defined(__ARM_NEON)
// gxm134-138: the lane operations as NEON ones. Same products and sums in
// the same order; a zero's sign may differ in the dot products, which are
// only compared. Measured on the Vita in one race (gxm138, warm caches): the
// tests ~40 us a call of ~70 triangles either way, NEON ~5 % under the
// scalar code; floating point is what this costs on the Cortex-A9.
// One vertex: 6 bytes, three u16 (8 bytes read, as the game's code does).
inline void vertex(const std::uint8_t *p, const float *base, float *out) {
    const float32x4_t f = vcvtq_f32_u32(vmovl_u16(vreinterpret_u16_u8(vld1_u8(p))));
    vst1q_f32(out, vaddq_f32(vmulq_n_f32(f, kVertexScale), vld1q_f32(base)));
}

inline float32x4_t yzx(float32x4_t v) {
    const float32x2_t lo = vget_low_f32(v);
    return vcombine_f32(vext_f32(lo, vget_high_f32(v), 1), lo);
}

// The triangle against the sphere; the normal as the game's code leaves it.
inline bool touches(const float *v0, const float *v1, const float *v2, const float *c, float rr, float abs_radius, float *normal) {
    // gxm136: the six dot products and their decision first (no square root);
    // the normal and the plane test only for a triangle they keep. Same
    // result: a hit is both, in either order.
    const float32x4_t q0 = vld1q_f32(v0), q1 = vld1q_f32(v1), q2 = vld1q_f32(v2), qc = vld1q_f32(c);
    const float32x4_t a = vsubq_f32(q0, qc), b = vsubq_f32(q1, qc), d = vsubq_f32(q2, qc);
    // x, y, z of (a, b, d, a); the dot products of the three with themselves and with the next one.
    const float32x4x2_t t0 = vtrnq_f32(a, b), t1 = vtrnq_f32(d, a);
    const float32x4_t x = vcombine_f32(vget_low_f32(t0.val[0]), vget_low_f32(t1.val[0]));
    const float32x4_t y = vcombine_f32(vget_low_f32(t0.val[1]), vget_low_f32(t1.val[1]));
    const float32x4_t z = vcombine_f32(vget_high_f32(t0.val[0]), vget_high_f32(t1.val[0]));
    // (gxm137 tried decide()'s comparisons as NEON masks gathered in one word: slower, 90 us a call against 55.)
    float sq[4], cr[4];
    vst1q_f32(sq, vaddq_f32(vaddq_f32(vmulq_f32(x, x), vmulq_f32(y, y)), vmulq_f32(z, z)));
    vst1q_f32(cr, vaddq_f32(vaddq_f32(vmulq_f32(x, vextq_f32(x, x, 1)), vmulq_f32(y, vextq_f32(y, y, 1))),
                            vmulq_f32(z, vextq_f32(z, z, 1))));
    if (!decide(sq[0], sq[1], sq[2], cr[0], cr[1], cr[2], rr)) return false;
    const float32x4_t e1 = vsubq_f32(q1, q0), e2 = vsubq_f32(q2, q0);
    float32x4_t n = yzx(vsubq_f32(vmulq_f32(e1, yzx(e2)), vmulq_f32(yzx(e1), e2)));
    float nf[4];
    vst1q_f32(nf, n);
    if (nf[2] == 0.0f) {  // the third lane goes through a prefix in the game's code: its zero's sign
        float f1[4], f2[4];
        vst1q_f32(f1, e1);
        vst1q_f32(f2, e2);
        nf[2] = f1[0] * f2[1] + f1[1] * (-f2[0]) + f1[2] * 0.0f + 0.0f * f2[2];
        n = vld1q_f32(nf);
    }
    const float inverse = 1.0f / std::sqrt(nf[0] * nf[0] + nf[1] * nf[1] + nf[2] * nf[2] + 0.0f * 0.0f);
    const float32x4_t unit = vmulq_n_f32(n, inverse);
    vst1q_f32(normal, unit);
    float pf[4];
    vst1q_f32(pf, vmulq_f32(a, unit));
    return !(pf[0] + pf[1] + pf[2] > abs_radius);
}
#else
inline void vertex(const std::uint8_t *p, const float *base, float *out) {
    for (std::uint32_t i = 0; i < 3u; ++i) out[i] = static_cast<float>(h16(p + 2u * i)) * kVertexScale + base[i];
}

inline bool touches(const float *v0, const float *v1, const float *v2, const float *c, float rr, float abs_radius, float *normal) {
    float e1[3], e2[3], n[3], a[3], b[3], d[3];
    for (std::uint32_t k = 0; k < 3u; ++k) {
        a[k] = v0[k] - c[k];
        b[k] = v1[k] - c[k];
        d[k] = v2[k] - c[k];
    }
    if (!decide(dot3(a, a), dot3(b, b), dot3(d, d), dot3(a, b), dot3(b, d), dot3(d, a), rr)) return false;
    for (std::uint32_t k = 0; k < 3u; ++k) {
        e1[k] = v1[k] - v0[k];
        e2[k] = v2[k] - v0[k];
    }
    n[0] = e1[1] * e2[2] - e1[2] * e2[1];
    n[1] = e1[2] * e2[0] - e1[0] * e2[2];
    n[2] = e1[0] * e2[1] + e1[1] * (-e2[0]) + e1[2] * 0.0f + 0.0f * e2[2];
    const float inverse = 1.0f / std::sqrt(dot3(n, n));
    for (std::uint32_t k = 0; k < 3u; ++k) normal[k] = n[k] * inverse;
    return !(dot3(a, normal) > abs_radius);
}
#endif

// The walk and the tests; nothing written to the game's memory. count and
// full: the list's count and the byte kFull at the call. False: a case left
// to the game's code (stack depth, axis out of range).
bool compute(const Ram &m, const psprecomp::AllegrexContext &ctx, std::uint32_t a0, std::uint32_t a1, std::uint32_t a2,
             std::uint32_t count, bool full, Result &r) {
    r.hits = 0u;
    r.full = false;
    r.triangles = r.nodes = r.leaves = 0u;
    float c[4];
    std::memcpy(c, m.at(a1), 16);
    const float radius = c[3];
    float lo[3], hi[3], lo2[3], hi2[3];
    const float margin = psprecomp::fpu_mul(m.lf(kMargin), 1.0f / radius);
    for (std::uint32_t i = 0; i < 3u; ++i) {
        lo[i] = c[i] - radius;
        hi[i] = c[i] + radius;
        lo2[i] = c[i] - margin;
        hi2[i] = c[i] + margin;
    }
    float box_max[3], box_min[3];
    std::memcpy(box_max, m.at(a0), 12);
    std::memcpy(box_min, m.at(a0 + 16u), 12);
    if (!(box_min[0] <= hi[0]) || !(box_min[1] <= hi[1]) || !(box_min[2] <= hi[2])) return true;
    if (box_max[0] < lo[0] || box_max[1] < lo[1] || box_max[2] < lo[2]) return true;

    // The fourth lanes the game's code never sets (C600 C610 C620, C100).
    float lanes[4];
    std::uint32_t w24, w25, w26, w4;
    ctx.read_vfpu_vector_ct<24u, 4u>(lanes); w24 = std::bit_cast<std::uint32_t>(lanes[3]);
    ctx.read_vfpu_vector_ct<25u, 4u>(lanes); w25 = std::bit_cast<std::uint32_t>(lanes[3]);
    ctx.read_vfpu_vector_ct<26u, 4u>(lanes); w26 = std::bit_cast<std::uint32_t>(lanes[3]);
    ctx.read_vfpu_vector_ct<4u, 4u>(lanes); w4 = std::bit_cast<std::uint32_t>(lanes[3]);

    const std::uint8_t *const nodes = m.at(m.l32(a0 + 32u));
    const std::uint32_t leaves = m.l32(a0 + 36u);
    float up[3];
    std::memcpy(up, m.at(a2 + 160u), 12);

    // The root as the game builds it on its stack: a half-node of index 0,
    // inner (0xFF) when the tree has nodes.
    std::uint8_t root[8]{};
    const std::uint8_t *ap = m.at(a0 + 40u);
    root[7] = h16(ap + 2) != 0u ? 0xFFu : static_cast<std::uint8_t>(h16(ap));
    struct Entry {
        const std::uint8_t *node;
        std::uint32_t mask;
    };
    constexpr std::uint32_t kDepth = 76u;  // the game's own stack holds 79 entries
    Entry stack[kDepth + 2u];
    stack[0].node = root;
    stack[0].mask = (box_min[0] < lo2[0] ? 1u : 0u) | (box_min[1] < lo2[1] ? 4u : 0u) | (box_min[2] < lo2[2] ? 16u : 0u) |
                    (!(box_max[0] <= hi2[0]) ? 2u : 0u) | (!(box_max[1] <= hi2[1]) ? 8u : 0u) |
                    (!(box_max[2] <= hi2[2]) ? 32u : 0u);
    const float rr = radius * radius;
    const float abs_radius = std::fabs(radius);
    std::uint32_t t = 0u;
    for (;;) {
        std::uint32_t first, leaf_count;
        for (;;) {
            ++r.nodes;
            const std::uint8_t *node = stack[t].node;
            const std::uint32_t mask = stack[t].mask;
            if (node[7] != 0xFFu) {
                first = h16(node + 4);
                leaf_count = 1u;
                break;
            }
            const std::uint8_t *pair = nodes + static_cast<std::uint32_t>(h16(node + 4)) * 16u;
            if (mask == 0u) {  // wholly inside: every leaf under this node
                const std::uint8_t *left = pair;
                while (left[7] == 0xFFu) left = nodes + static_cast<std::uint32_t>(h16(left + 4)) * 16u;
                const std::uint8_t *right = pair + 8;
                while (right[7] == 0xFFu) right = nodes + static_cast<std::uint32_t>(h16(right + 4)) * 16u + 8;
                first = h16(left + 4);
                leaf_count = (static_cast<std::uint32_t>(h16(right + 4)) - first + 1u) & 0xFFFFu;
                break;
            }
            const std::uint32_t axis = pair[6];
            if (axis > 2u) return false;
            if (!(hf(pair + 8) <= hi[axis])) {
                stack[t].node = pair;
                continue;
            }
            stack[t].node = pair + 8;
            if (hf(pair) < lo[axis]) continue;
            if (!(hf(pair + 8) < lo2[axis])) stack[t].mask &= ~(1u << axis);
            if (++t >= kDepth) return false;
            stack[t].node = pair;
            stack[t].mask = mask;
            if (hf(pair) <= hi2[axis]) stack[t].mask &= ~(2u << axis);
        }
        r.leaves += leaf_count;
        for (std::uint32_t i = 0; i < leaf_count; ++i) {
            const std::uint8_t *leaf = m.at(leaves + ((first + i) & 0xFFFFu) * 16u);
            std::uint32_t tri, vertices;
            std::memcpy(&tri, leaf, 4);
            std::memcpy(&vertices, leaf + 4, 4);
            const std::uint32_t stride = leaf[13];
            const std::uint32_t end = tri + stride * leaf[14];
            float base[4]{};
            for (std::uint32_t k = 0; k < 3u; ++k) base[k] = static_cast<float>(static_cast<std::int8_t>(leaf[10u + k])) * 500.0f;
            float v0[4]{}, v1[4]{}, v2[4]{}, normal[4]{};
            bool second = false;
            while (tri < end) {
                const std::uint8_t *p = m.at(tri);
                if (!second) {
                    vertex(m.at(vertices + p[0] * 6u), base, v0);
                    vertex(m.at(vertices + p[1] * 6u), base, v1);
                    vertex(m.at(vertices + p[2] * 6u), base, v2);
                } else {
                    std::memcpy(v0, v2, sizeof(v0));
                    w24 = w26;
                    vertex(m.at(vertices + p[3] * 6u), base, v2);
                }
                ++r.triangles;
                const bool hit = touches(v0, v1, v2, c, rr, abs_radius, normal);
                if (hit) {
                    const std::uint32_t surface = h16(p + 4);
                    const std::uint32_t kind = surface & 0xFFu;
                    bool keep = true;
                    if (kind == 35u || kind == 34u || (surface & 0x1000u) != 0u) keep = false;
                    else if (kind >= 21u && kind < 33u && !(dot3(normal, up) <= 0.5f)) keep = false;
                    if (keep) {
                        if (full || count + r.hits >= kMaxHits) {
                            r.full = true;
                            return true;
                        }
                        std::uint32_t *w = r.words[r.hits++];
                        std::memcpy(w, v0, 12);
                        w[3] = (w24 & 0xFFFF0000u) | surface;
                        std::memcpy(w + 4, v1, 12);
                        w[7] = w25;
                        std::memcpy(w + 8, v2, 12);
                        w[11] = w26;
                        std::memcpy(w + 12, normal, 12);
                        w[15] = w4;
                    }
                }
                if (p[3] < 255u && !second) {
                    second = true;
                } else {
                    tri += stride;
                    second = false;
                }
            }
        }
        if (t == 0u) return true;
        --t;
    }
}

struct Stats {
    std::uint64_t calls{}, triangles{}, hits{}, left{}, nodes{}, leaves{};
    double ms{};
    std::uint64_t checks{}, bad{}, reported{};
    double game_ms{}, warm_ms{};
} g_stats;

struct Pending {
    bool valid{}, computed{};
    std::uint32_t list{}, count{};
    bool full{};
    double started{};
    Result result;
} g_pending;

Ram ram_of(psprecomp::GuestMemory &memory) {
    static std::uint8_t *base = memory.raw_pointer(0x08000000u, 0x02000000u);
    return Ram{base};
}

}  // namespace

// 0x08A3C88C: v0 the result of 0x08A3B7E8, s0 s1 s2 = a0 a1 a2. Returns the
// epilogue's address, or 0 (the game's code runs).
std::uint32_t enter(psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
    if (g_mode == 0) return 0u;
    const Ram m = ram_of(rt.memory());
    if (m.base == nullptr) return 0u;
    static bool said = false;
    if (!said) std::fprintf(stderr, "[hand] 08A3C868 collision: first call (mode %d)\n", g_mode);
    said = true;
    if (ctx.gpr[2] == 0u) return g_mode == 2 ? 0u : kEpilogue;
    const std::uint32_t list = m.l32(ctx.gpr[18] + 496u);
    const std::uint32_t count = m.l32(list);
    const bool full = *m.at(kFull) != 0u;
    const bool timed = g_mode == 2 || (g_stats.calls & 15u) == 0u;  // the clock is a system call
    const double t0 = timed ? burnout::host_now_ms() : 0.0;
    if (g_mode == 2) {
        g_pending.computed = compute(m, ctx, ctx.gpr[16], ctx.gpr[17], ctx.gpr[18], count, full, g_pending.result);
        g_pending.valid = true;
        g_pending.list = list;
        g_pending.count = count;
        g_pending.full = full;
        g_stats.ms += burnout::host_now_ms() - t0;
        {  // the same walk once more, its memory now in the caches
            static Result again;
            const double w0 = burnout::host_now_ms();
            compute(m, ctx, ctx.gpr[16], ctx.gpr[17], ctx.gpr[18], count, full, again);
            g_stats.warm_ms += burnout::host_now_ms() - w0;
        }
        g_pending.started = burnout::host_now_ms();
        return 0u;
    }
    static Result result;
    if (!compute(m, ctx, ctx.gpr[16], ctx.gpr[17], ctx.gpr[18], count, full, result)) {
        ++g_stats.left;
        return 0u;
    }
    if (result.hits != 0u) {
        std::memcpy(m.at(m.l32(list + 4u) + count * 64u), result.words, static_cast<std::size_t>(result.hits) * 64u);
        const std::uint32_t now = count + result.hits;
        std::memcpy(m.at(list), &now, 4);
    }
    if (result.full) *m.at(kFull) = 1u;
    if (timed) g_stats.ms += (burnout::host_now_ms() - t0) * 16.0;
    g_stats.triangles += result.triangles;
    g_stats.hits += result.hits;
    if ((++g_stats.calls & 1023u) == 0u) {
        std::fprintf(stderr, "[hand] 08A3C868 collision: %.1f us a call, %.1f triangles and %.2f hits a call over the last 1024 calls (%llu left to the game's code in all)\n",
                     g_stats.ms * 1000.0 / 1024.0, static_cast<double>(g_stats.triangles) / 1024.0,
                     static_cast<double>(g_stats.hits) / 1024.0, static_cast<unsigned long long>(g_stats.left));
        g_stats.ms = 0.0;
        g_stats.triangles = g_stats.hits = 0u;
    }
    return kEpilogue;
}

// collide_check: 0x08A3D2C4, the game's code has done the call; compare.
void check_return(psprecomp::GuestMemory &memory) {
    if (!g_pending.valid) return;
    g_pending.valid = false;
    g_stats.game_ms += burnout::host_now_ms() - g_pending.started;
    const Ram m = ram_of(memory);
    const Result &r = g_pending.result;
    ++g_stats.checks;
    g_stats.triangles += r.triangles;
    g_stats.hits += r.hits;
    g_stats.nodes += r.nodes;
    g_stats.leaves += r.leaves;
    if (!g_pending.computed) {
        ++g_stats.left;
    } else {
        const std::uint32_t count = m.l32(g_pending.list);
        const bool full = *m.at(kFull) != 0u;
        bool ok = count == g_pending.count + r.hits && full == (g_pending.full || r.full);
        std::uint32_t first = 0xFFFFFFFFu;
        if (ok && r.hits != 0u) {
            const std::uint8_t *game = m.at(m.l32(g_pending.list + 4u) + g_pending.count * 64u);
            for (std::uint32_t i = 0; i < r.hits * 16u; ++i) {
                std::uint32_t word;
                std::memcpy(&word, game + 4u * i, 4);
                if (word != r.words[i / 16u][i % 16u]) {
                    ok = false;
                    first = i;
                    break;
                }
            }
        }
        if (!ok) {
            ++g_stats.bad;
            if (g_stats.reported < 8u) {
                ++g_stats.reported;
                std::fprintf(stderr, "[hand] 08A3C868 check: mismatch (count %u -> %u, hand %u hits, full %d -> %d, hand %d, first word %08X)\n",
                             g_pending.count, count, r.hits, g_pending.full ? 1 : 0, full ? 1 : 0, r.full ? 1 : 0, first);
            }
        }
    }
    if ((g_stats.checks & 1023u) == 0u) {
        std::fprintf(stderr, "[hand] 08A3C868 check: %llu calls, %llu mismatched, %llu left; hand %.1f us (%.1f again), the game's code %.1f us a call, %.1f triangles and %.2f hits, %.1f nodes and %.1f leaves a call (last 1024)\n",
                     static_cast<unsigned long long>(g_stats.checks), static_cast<unsigned long long>(g_stats.bad),
                     static_cast<unsigned long long>(g_stats.left), g_stats.ms * 1000.0 / 1024.0, g_stats.warm_ms * 1000.0 / 1024.0, g_stats.game_ms * 1000.0 / 1024.0,
                     static_cast<double>(g_stats.triangles) / 1024.0, static_cast<double>(g_stats.hits) / 1024.0,
                     static_cast<double>(g_stats.nodes) / 1024.0, static_cast<double>(g_stats.leaves) / 1024.0);
        g_stats.ms = g_stats.game_ms = g_stats.warm_ms = 0.0;
        g_stats.triangles = g_stats.hits = g_stats.nodes = g_stats.leaves = 0u;
    }
}


// ---------------------------------------------------------------------------
// Triangle against a box (0x08A3EEF8), written by hand (gxm133).
//
// The car physics (0x08973F24) clips each hit triangle, moved into the car's
// space, against the car's box: a0 the output polygon (16-byte vertices), a2
// the box (max at +0, min at +16), a3 the triangle. Three passes of the slab
// clipper 0x08A3EC60 (x into the output, z into a temporary, y back into the
// output), each stopping the function when fewer than 3 vertices are left;
// v0 the vertex count or 0.
//
// The clipper keeps its interpolated vertices in VFPU registers it loads
// from its own stack frame without setting it: their fourth lanes are what
// that memory held (frame at sp - 304 - 384: +12, +60, +108, +156), read
// here the same way. Not written: the game's temporaries below its stack.
namespace clip {
namespace {

constexpr std::uint32_t kReturnBlock = 0x08A3EFB4u;
constexpr std::uint32_t kMaxVertices = 15u;

struct Vertex {
    float v[3];
    std::uint32_t w;
};

inline void blend(const Vertex &now, const Vertex &before, float t, std::uint32_t w, Vertex &out) {
    const float s = 1.0f - t;
    for (std::uint32_t k = 0; k < 3u; ++k) out.v[k] = now.v[k] * t + before.v[k] * s;
    out.w = w;
}

// 0x08A3EC60. Returns the count, or 0xFFFFFFFF past kMaxVertices.
std::uint32_t slab(Vertex *dst, const Vertex *src, std::uint32_t n, std::uint32_t axis, float lo, float hi, const std::uint32_t *w) {
    const float last = src[n - 1u].v[axis];
    std::uint32_t before = last < lo ? 1u : (!(last <= hi) ? 2u : 0u);
    std::uint32_t count = 0u;
    for (std::uint32_t i = 0; i < n; ++i) {
        const float value = src[i].v[axis];
        const std::uint32_t now = !(lo <= value) ? 1u : (hi < value ? 2u : 0u);
        if (count + 3u > kMaxVertices) return 0xFFFFFFFFu;
        if (before != now) {
            const Vertex &other = src[i != 0u ? i - 1u : n - 1u];
            const float from = other.v[axis];
            const float inverse = 1.0f / (value - from);
            if (before == 1u) blend(src[i], other, psprecomp::fpu_mul(lo - from, inverse), w[0], dst[count++]);
            else if (before == 2u) blend(src[i], other, psprecomp::fpu_mul(hi - from, inverse), w[1], dst[count++]);
            if (now == 1u) blend(src[i], other, psprecomp::fpu_mul(lo - from, inverse), w[2], dst[count++]);
            else if (now == 2u) blend(src[i], other, psprecomp::fpu_mul(hi - from, inverse), w[3], dst[count++]);
        }
        if (now == 0u) dst[count++] = src[i];
        before = now;
    }
    return count;
}

struct Clipped {
    bool computed{};
    std::uint32_t first{}, result{};  // vertices of the first pass (in the output too), v0
    bool third{};                     // the third pass ran: its vertices are the output's
    Vertex a[kMaxVertices + 1u], c[kMaxVertices + 1u];
};

void compute(const Ram &m, const psprecomp::AllegrexContext &ctx, Clipped &r) {
    r.computed = false;
    r.third = false;
    r.result = 0u;
    const std::uint32_t frame = ctx.gpr[29] - 304u - 384u;
    const std::uint32_t w[4]{m.l32(frame + 12u), m.l32(frame + 60u), m.l32(frame + 108u), m.l32(frame + 156u)};
    float box[8];
    std::memcpy(box, m.at(ctx.gpr[6]), 32);
    Vertex triangle[3], b[kMaxVertices + 1u];
    std::memcpy(triangle, m.at(ctx.gpr[7]), 48);
    r.first = slab(r.a, triangle, 3u, 0u, box[4], box[0], w);
    if (r.first == 0xFFFFFFFFu) return;
    r.computed = true;
    if (r.first < 3u) return;
    const std::uint32_t second = slab(b, r.a, r.first, 2u, box[6], box[2], w);
    if (second == 0xFFFFFFFFu) { r.computed = false; return; }
    if (second < 3u) return;
    const std::uint32_t third = slab(r.c, b, second, 1u, box[5], box[1], w);
    if (third == 0xFFFFFFFFu) { r.computed = false; return; }
    r.third = true;
    r.first = r.first;
    r.result = third < 3u ? 0u : third;
    r.c[kMaxVertices].w = third;  // the count written, kept beside the vertices
}

struct ClipStats {
    std::uint64_t calls{}, left{}, vertices{};
    double ms{}, game_ms{};
    std::uint64_t checks{}, bad{}, reported{};
} g_clip;

struct ClipPending {
    bool valid{};
    std::uint32_t out{};
    double started{};
    Clipped result;
} g_clip_pending;

}  // namespace

// 0x08A3EEF8's entry: returns ra, or 0 (the game's code runs).
std::uint32_t enter(psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
    if (g_mode == 0) return 0u;
    const Ram m = ram_of(rt.memory());
    if (m.base == nullptr) return 0u;
    const bool timed = g_mode == 2 || (g_clip.calls & 63u) == 0u;
    const double t0 = timed ? burnout::host_now_ms() : 0.0;
    if (g_mode == 2) {
        compute(m, ctx, g_clip_pending.result);
        g_clip_pending.valid = true;
        g_clip_pending.out = ctx.gpr[4];
        g_clip.ms += burnout::host_now_ms() - t0;
        g_clip_pending.started = burnout::host_now_ms();
        return 0u;
    }
    static Clipped r;
    compute(m, ctx, r);
    if (!r.computed) {
        ++g_clip.left;
        return 0u;
    }
    std::uint8_t *out = m.at(ctx.gpr[4]);
    std::memcpy(out, r.a, static_cast<std::size_t>(r.first) * 16u);
    if (r.third) std::memcpy(out, r.c, static_cast<std::size_t>(r.c[kMaxVertices].w) * 16u);
    ctx.gpr[2] = r.result;
    if (timed) g_clip.ms += (burnout::host_now_ms() - t0) * 64.0;
    g_clip.vertices += r.result;
    if ((++g_clip.calls & 8191u) == 0u) {
        std::fprintf(stderr, "[hand] 08A3EEF8 box clip: %.2f us a call, %.2f vertices a call over the last 8192 calls (%llu left to the game's code in all)\n",
                     g_clip.ms * 1000.0 / 8192.0, static_cast<double>(g_clip.vertices) / 8192.0, static_cast<unsigned long long>(g_clip.left));
        g_clip.ms = 0.0;
        g_clip.vertices = 0u;
    }
    return ctx.gpr[31];
}

// collide_check: 0x08A3EFB4 (v0 set, s1 the output), the game's code has clipped; compare.
void check_return(psprecomp::GuestMemory &memory, psprecomp::AllegrexContext &ctx) {
    if (!g_clip_pending.valid) return;
    g_clip_pending.valid = false;
    g_clip.game_ms += burnout::host_now_ms() - g_clip_pending.started;
    const Ram m = ram_of(memory);
    const Clipped &r = g_clip_pending.result;
    ++g_clip.checks;
    if (!r.computed) {
        ++g_clip.left;
    } else {
        bool ok = ctx.gpr[2] == r.result && ctx.gpr[17] == g_clip_pending.out;
        if (ok && r.result != 0u) ok = std::memcmp(m.at(g_clip_pending.out), r.c, static_cast<std::size_t>(r.result) * 16u) == 0;
        g_clip.vertices += r.result;
        if (!ok) {
            ++g_clip.bad;
            if (g_clip.reported < 8u) {
                ++g_clip.reported;
                std::fprintf(stderr, "[hand] 08A3EEF8 check: mismatch (v0 %u, hand %u)\n", ctx.gpr[2], r.result);
            }
        }
    }
    if ((g_clip.checks & 8191u) == 0u) {
        std::fprintf(stderr, "[hand] 08A3EEF8 check: %llu calls, %llu mismatched, %llu left; hand %.2f us, the game's code %.2f us a call, %.2f vertices a call (last 8192)\n",
                     static_cast<unsigned long long>(g_clip.checks), static_cast<unsigned long long>(g_clip.bad),
                     static_cast<unsigned long long>(g_clip.left), g_clip.ms * 1000.0 / 8192.0, g_clip.game_ms * 1000.0 / 8192.0,
                     static_cast<double>(g_clip.vertices) / 8192.0);
        g_clip.ms = g_clip.game_ms = 0.0;
        g_clip.vertices = 0u;
    }
}

}  // namespace clip

}  // namespace burnout::collide

std::uint32_t burnout_jump_08A3C88C(psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
    return burnout::collide::enter(rt, ctx);
}
void burnout_hook_08A3D2C4(psprecomp::GuestMemory &memory, psprecomp::AllegrexContext &) {
    burnout::collide::check_return(memory);
}
std::uint32_t burnout_jump_08A3EEF8(psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
    return burnout::collide::clip::enter(rt, ctx);
}
void burnout_hook_08A3EFB4(psprecomp::GuestMemory &memory, psprecomp::AllegrexContext &ctx) {
    burnout::collide::clip::check_return(memory, ctx);
}
