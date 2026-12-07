// Native cars (2026-11-20): dessin_sous_objet (0x08842A84) written by hand.
//
// tex136 (simple path) and tex137 (bone batches). The game's texture call
// (0x08A63048) and the states the function writes stay GE words for now (the
// draws around still read them); the model itself is no longer GE words: one
// NOP naming a CarRecord (car_records.hpp) where BASE/VADDR/VTYPE, the bone
// matrices and the CALL or strip PRIM were. The decode thread draws it from a
// mesh made once; bone batches are skinned by the GPU.
//
// Not handled here (the game's code, or native_funcs.cpp's subobj_run, runs):
// sub-objects with the reflection pass (0x08841CE0), vertices outside static
// model memory, model lists holding anything but PRIMs.
//
// Switch: on by default; Vita no_car_records.txt off, car_records_ab.txt
// alternating per 300 frames; PC PSPRECOMP_BURNOUT_CAR_RECORDS=0 off, =2
// alternating. PC PSPRECOMP_BURNOUT_CAR_BONES_CHECK=1: the bone matrices are
// computed here, then the game's code runs and its 0x2B words are compared.
#include "car_records.hpp"
#include "burnout_bench.hpp"

#include "psprecomp/allegrex_context.hpp"
#include "psprecomp/guest_memory.hpp"
#include "psprecomp/runtime.hpp"

#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#if defined(_MSC_VER)
#define CAR_INLINE __forceinline
#else
#define CAR_INLINE inline __attribute__((always_inline))
#endif

namespace burnout::gl {
std::uint64_t frame_count();
}

namespace burnout::car {
namespace {

// Guest memory as native_funcs.cpp's ClipperRam reads it: the page table on
// the Vita, main RAM as an array on the PC (other addresses checked).
struct Ram {
    psprecomp::GuestMemory &memory;
#if defined(PSPRECOMP_AOT_PAGE_TABLE)
    const psprecomp::GuestMemory::AotFastView view = memory.aot_fast_view();
    CAR_INLINE std::uint32_t l32(std::uint32_t a) const { return view.aot_load32_at(a, 0); }
    CAR_INLINE std::uint32_t lu16(std::uint32_t a) const { return view.aot_load16_at(a, 0); }
    CAR_INLINE std::uint32_t lu8(std::uint32_t a) const { return view.aot_load8_at(a, 0); }
    CAR_INLINE void s32(std::uint32_t a, std::uint32_t v) const { view.aot_store32_at(a, 0, v); }
    CAR_INLINE void s8(std::uint32_t a, std::uint32_t v) const { view.aot_store8_at(a, 0, static_cast<std::uint8_t>(v)); }
#else
    std::uint8_t *ram = memory.raw_pointer(0x08000000u, memory.size());
    std::uint32_t size = memory.size();
    CAR_INLINE static std::uint32_t off(std::uint32_t a) { return (a & 0x1FFFFFFFu) - 0x08000000u; }
    CAR_INLINE bool fast(std::uint32_t a, std::uint32_t n) const { return ram != nullptr && off(a) <= size - n; }
    CAR_INLINE std::uint32_t l32(std::uint32_t a) const {
        if (!fast(a, 4u)) return memory.load32(a);
        std::uint32_t v;
        std::memcpy(&v, ram + off(a), 4u);
        return v;
    }
    CAR_INLINE std::uint32_t lu16(std::uint32_t a) const {
        if (!fast(a, 2u)) return memory.load16(a);
        std::uint16_t v;
        std::memcpy(&v, ram + off(a), 2u);
        return v;
    }
    CAR_INLINE std::uint32_t lu8(std::uint32_t a) const { return fast(a, 1u) ? ram[off(a)] : memory.load8(a); }
    CAR_INLINE void s32(std::uint32_t a, std::uint32_t v) const {
        if (!fast(a, 4u)) { memory.store32(a, v); return; }
        std::memcpy(ram + off(a), &v, 4u);
    }
    CAR_INLINE void s8(std::uint32_t a, std::uint32_t v) const {
        if (!fast(a, 1u)) { memory.store8(a, static_cast<std::uint8_t>(v)); return; }
        ram[off(a)] = static_cast<std::uint8_t>(v);
    }
#endif
    CAR_INLINE float lf(std::uint32_t a) const { return std::bit_cast<float>(l32(a)); }
};

int setting() {
#if defined(__vita__)
    if (std::FILE *f = std::fopen("ux0:data/burnout/car_records_ab.txt", "rb")) { std::fclose(f); return 2; }
    // Same, phase swapped (on in the even windows): tells a real cost from
    // one that comes with the windows.
    if (std::FILE *f = std::fopen("ux0:data/burnout/car_records_ba.txt", "rb")) { std::fclose(f); return 3; }
    if (std::FILE *f = std::fopen("ux0:data/burnout/no_car_records.txt", "rb")) { std::fclose(f); return 0; }
    return 1;
#else
    const char *v = std::getenv("PSPRECOMP_BURNOUT_CAR_RECORDS");
    return v == nullptr ? 1 : std::atoi(v);
#endif
}
const int g_setting = setting();
// Research (2026-11-20): Vita car_no_reflect.txt leaves the sub-objects with a
// reflection pass to the game's code (is that call what costs core 0?).
#if defined(__vita__)
const bool g_no_reflect = [] {
    std::FILE *f = std::fopen("ux0:data/burnout/car_no_reflect.txt", "rb");
    if (f != nullptr) std::fclose(f);
    return f != nullptr;
}();
#else
const bool g_no_reflect = std::getenv("PSPRECOMP_BURNOUT_CAR_NO_REFLECT") != nullptr;
#endif
#if !defined(__vita__)
const bool g_bones_check = std::getenv("PSPRECOMP_BURNOUT_CAR_BONES_CHECK") != nullptr;
#else
constexpr bool g_bones_check = false;
#endif

// gxm7: skinned batches drawn in groups (Vita no_car_groups.txt, PC
// PSPRECOMP_BURNOUT_CAR_GROUPS=0: one draw a batch, in the game's order).
const bool g_group = [] {
#if defined(__vita__)
    std::FILE *f = std::fopen("ux0:data/burnout/no_car_groups.txt", "rb");
    if (f != nullptr) std::fclose(f);
    return f == nullptr;
#else
    const char *v = std::getenv("PSPRECOMP_BURNOUT_CAR_GROUPS");
    return v == nullptr || v[0] != '0';
#endif
}();
constexpr std::uint32_t kBoneTable = 0x08B6B334u;  // the car's bone matrices (4x4), 0: none
constexpr std::uint32_t kPalette = 0x08B6B338u;
constexpr std::uint32_t kBodyMatrix = 0x08B6B380u;  // 4x4

// The model's list holds only PRIMs (lists, strips, fans), NOPs and RET: what
// the decode thread's mesh accepts (checked each call: a few words).
CAR_INLINE bool model_list_ok(const Ram &m, std::uint32_t list) {
    bool prim = false;
    for (std::uint32_t i = 0; i < 256u; ++i) {
        const std::uint32_t word = m.l32(list + i * 4u), op = word >> 24u;
        if (op == 0x0Bu) return prim;
        if (op == 0x04u) {
            const std::uint32_t kind = (word >> 16u) & 7u;
            if (kind < 3u || kind > 5u) return false;
            prim = true;
        } else if (op != 0x00u) {
            return false;
        }
    }
    return false;
}

// gxm19: a list found good is taken as good again for 32 frames (static
// model data; read anew after that, as the decode thread re-hashes models).
// Only good answers are kept: a refused list is checked at each call.
struct ListMemo {
    std::uint32_t list[1024]{};
    std::uint32_t frame[1024]{};
};
ListMemo g_list_memo;
const bool g_list_memo_on = [] {
#if defined(__vita__)
    std::FILE *f = std::fopen("ux0:data/burnout/no_list_memo.txt", "rb");
    if (f != nullptr) std::fclose(f);
    return f == nullptr;
#else
    const char *v = std::getenv("PSPRECOMP_BURNOUT_LIST_MEMO");
    return v == nullptr || v[0] != '0';
#endif
}();
CAR_INLINE bool model_list_ok_memo(const Ram &m, std::uint32_t list) {
    if (!g_list_memo_on) return model_list_ok(m, list);
    const std::uint32_t frame = static_cast<std::uint32_t>(burnout::gl::frame_count());
    const std::uint32_t slot = (list >> 2u) * 2654435761u >> 22u;  // 10 bits
    if (g_list_memo.list[slot] == list && frame - g_list_memo.frame[slot] < 32u) return true;
    if (!model_list_ok(m, list)) return false;
    g_list_memo.list[slot] = list;
    g_list_memo.frame[slot] = frame;
    return true;
}

CAR_INLINE bool static_model(std::uint32_t address) { return address >= 0x08800000u && address < 0x09C00000u; }
// User RAM (32 MiB from 0x08800000 on the slim models' layout the game uses).
CAR_INLINE bool guest_ram_address(std::uint32_t address) { return address >= 0x08800000u && address < 0x0A000000u; }
// On (gxm22): checked by the player on the Vita (gxm21, wrecks look right;
// the scripted PC races have none). no_dynamic_cars.txt /
// PSPRECOMP_BURNOUT_DYNAMIC_CARS=0: the game's code, as before.
const bool g_dynamic_cars = [] {
#if defined(__vita__)
    std::FILE *f = std::fopen("ux0:data/burnout/no_dynamic_cars.txt", "rb");
    if (f != nullptr) std::fclose(f);
    return f == nullptr;
#else
    const char *v = std::getenv("PSPRECOMP_BURNOUT_DYNAMIC_CARS");
    return v == nullptr || v[0] != '0';
#endif
}();
std::uint64_t g_dynamic_draws{};

// The matrix S the bone batches start from: the body matrix with the
// sub-object's scale on its diagonal and its offset as translation.
void sub_matrix(const Ram &m, std::uint32_t sub, float s[16]) {
    for (std::uint32_t i = 0; i < 16u; ++i) s[i] = m.lf(kBodyMatrix + i * 4u);
    s[0] = m.lf(sub + 0x20u);
    s[5] = m.lf(sub + 0x24u);
    s[10] = m.lf(sub + 0x28u);
    s[12] = m.lf(sub + 0x10u);
    s[13] = m.lf(sub + 0x14u);
    s[14] = m.lf(sub + 0x18u);
}

// The game's vmmul (0x08843008, 0x08843210): S x T, both read with their
// fourth column forced to (0, 0, 0, 1) (vpfxs 0xF040), summed in the VFPU's
// order; the GE bone (4x3, rows) is its first three columns, as float24.
void bone_of(const float s[16], const float t[16], float out[12]) { burnout::gl::car_bone_of(s, t, out); }

// The bone matrices of batch `i`: bone k is A (the body) when byte
// (sub+0x40)[6i+k] is 0, else table entry byte-1 composed with S.
void batch_bones(const Ram &m, std::uint32_t sub, std::uint32_t i, const float s[16], const float a[12], float out[72]) {
    const std::uint32_t table = m.l32(kBoneTable), bytes = m.l32(sub + 0x40u);
    for (std::uint32_t k = 0; k < 6u; ++k) {
        const std::uint32_t pick = m.lu8(bytes + i * 6u + k);
        if (pick == 0u) {
            std::memcpy(out + k * 12u, a, 12u * sizeof(float));
            continue;
        }
        float t[16];
        for (std::uint32_t j = 0; j < 16u; ++j) t[j] = m.lf(table + pick * 64u - 64u + j * 4u);
        bone_of(s, t, out + k * 12u);
    }
}

// gxm17: batch_bones with each table entry's bone computed once per
// sub-object call (the batches of a sub-object share most of their bones;
// same inputs, same arithmetic: the same values). `stamp` names the call.
struct BoneMemo {
    std::uint32_t stamp[256]{};
    float bone[256][12];
    std::uint32_t call{};
};
BoneMemo g_bone_memo;
const bool g_bone_memo_on = [] {
#if defined(__vita__)
    std::FILE *f = std::fopen("ux0:data/burnout/no_bone_memo.txt", "rb");
    if (f != nullptr) std::fclose(f);
    return f == nullptr;
#else
    const char *v = std::getenv("PSPRECOMP_BURNOUT_BONE_MEMO");
    return v == nullptr || v[0] != '0';
#endif
}();
void batch_bones_memo(const Ram &m, std::uint32_t sub, std::uint32_t i, const float s[16], const float a[12], float out[72]) {
    const std::uint32_t table = m.l32(kBoneTable), bytes = m.l32(sub + 0x40u);
    BoneMemo &memo = g_bone_memo;
    for (std::uint32_t k = 0; k < 6u; ++k) {
        const std::uint32_t pick = m.lu8(bytes + i * 6u + k);
        if (pick == 0u) {
            std::memcpy(out + k * 12u, a, 12u * sizeof(float));
            continue;
        }
        if (memo.stamp[pick] != memo.call) {
            float t[16];
            for (std::uint32_t j = 0; j < 16u; ++j) t[j] = m.lf(table + pick * 64u - 64u + j * 4u);
            bone_of(s, t, memo.bone[pick]);
            memo.stamp[pick] = memo.call;
        }
        std::memcpy(out + k * 12u, memo.bone[pick], 12u * sizeof(float));
    }
}

std::uint64_t g_checked{}, g_check_bad{};
const bool g_defer_bones = [] {
#if defined(__vita__)
    // gxm29: on again, the bones made on core 3 (the gxm24/25 lost draws and
    // crash came with the card's slow log writes blocking the decode thread);
    // no_defer_bones.txt: on the game thread, as before.
    std::FILE *f = std::fopen("ux0:data/burnout/no_defer_bones.txt", "rb");
    if (f != nullptr) std::fclose(f);
    return f == nullptr;
#else
    const char *v = std::getenv("PSPRECOMP_BURNOUT_DEFER_BONES");
    return v == nullptr || v[0] != '0';
#endif
}();

// tex140: the game's texture call 0x08A63048 (a leaf: 0x08A63180 then
// 0x08A63984, no call, no wait), ported: the palette index clamped and kept
// at tex+0xB1, the texture's GE words (per mip level A8/A0/B8, then format,
// mode, filter, enable, flush, and the CLUT for 4/8-bit formats), the texture
// kept at 0x08BB5340. Called through the dynamic dispatch, the game's code
// cost ~20 us a call on the Vita (tex139: +0.35 ms a frame).
template <typename Put>
CAR_INLINE void pose_texture(const Ram &m, std::uint32_t tex, std::uint32_t palette, Put put) {
    if (static_cast<std::int32_t>(palette) >= static_cast<std::int32_t>(m.lu8(tex + 0xB0u))) palette = 0u;
    m.s8(tex + 0xB1u, palette);
    if (tex == 0u) {
        put(0x1E000000u);
        m.s32(0x08BB5340u, 0u);
        return;
    }
    if (m.l32(tex + 0x38u) == 0u) {
        put(0x1E000000u);
        return;
    }
    const std::uint32_t levels = m.lu8(tex + 0xB2u);
    std::uint32_t wlog = 0u, hlog = 0u;
    for (std::int32_t w = static_cast<std::int32_t>(m.l32(tex + 0x0Cu)); w > 1; w >>= 1) ++wlog;
    for (std::int32_t h = static_cast<std::int32_t>(m.l32(tex + 0x10u)); h > 1; h >>= 1) ++hlog;
    for (std::uint32_t l = 0; l < levels; ++l) {
        const std::uint32_t own = m.l32(tex + 0xB4u + l * 4u);
        const std::uint32_t address = own != 0u ? own : m.l32(tex + 0x38u + l * 8u);
        put(((0xA8u + l) << 24u) | m.l32(tex + 0xDCu + l * 4u) | ((address >> 8u) & 0x00FF0000u));
        put(((0xA0u + l) << 24u) | (address & 0x00FFFFFFu));
        put(((0xB8u + l) << 24u) | (hlog << 8u) | wlog);
        --wlog;
        --hlog;
    }
    const std::uint32_t format = m.l32(tex + 0x84u);
    put(format | 0xC3000000u);
    put(((levels - 1u) * 0x10000u) | 0xC2000000u | (m.l32(tex + 0x104u) != 0u ? 1u : 0u));
    put(0xC0000000u);
    put(0xC6000707u);
    put(0x1E000001u);
    put(0xCB000000u);
    if (format == 4u || format == 5u) {
        const std::uint32_t entries = format == 4u ? 0x10u : 0x100u;
        const std::uint32_t clut = m.l32(tex + 8u) + entries * m.lu8(tex + 0xB1u) * 4u;
        put(((clut >> 8u) & 0x00FF0000u) | 0xB1000000u);
        put((clut & 0x00FFFFFFu) | 0xB0000000u);
        put(entries == 0x100u ? 0xC500FF03u : 0xC5000F03u);
        put((entries >> 3u) | 0xC4000000u);
    }
    m.s32(0x08BB5340u, tex);
}
#if !defined(__vita__)
const bool g_tex_check = std::getenv("PSPRECOMP_BURNOUT_CAR_TEX_CHECK") != nullptr;
#else
constexpr bool g_tex_check = false;
#endif
std::uint64_t g_tex_checked{}, g_tex_bad{};

// tex142: register values go to the next record's state (car_records.hpp);
// a NOP is written in the list only when that state is full or flushed.
CAR_INLINE void state_put(const Ram &m, std::uint32_t &s5, std::uint32_t word) {
    if (const std::uint32_t nop = burnout::gl::car_state_put(word)) {
        m.s32(s5, nop);
        s5 += 4u;
    }
}
CAR_INLINE void state_flush(const Ram &m, std::uint32_t &s5) {
    if (const std::uint32_t nop = burnout::gl::car_state_flush()) {
        m.s32(s5, nop);
        s5 += 4u;
    }
}
// The pending state as a record ahead of the list words a game call writes
// (the check modes, a sub-object left to the game's code).
CAR_INLINE void state_flush(const Ram &m, psprecomp::AllegrexContext &ctx) { state_flush(m, ctx.gpr[21]); }

// tex142: the reflection pass 0x08841CE0 ported (its callees 0x08841C34, the
// environment map's texture words, and 0x08855BA0 kind 3 through 0x088586C4,
// the texture matrix words; 0x08BFA0B8 set). The texture matrix: (object x
// view) x body, the body's diagonal and the translation from the game's
// reflection settings (0x08B6B344.. or 0x08B04D28.., by flag 0x08B6B33D).
void affine(const float a[16], const float b[16], float out[16]);
CAR_INLINE std::uint32_t f24(float v) { return std::bit_cast<std::uint32_t>(v) >> 8u; }
template <typename Put>
void reflection_words(const Ram &m, Put put) {
    const std::uint32_t env = m.l32(0x08E3C724u);
    put(0xA8000040u | ((env >> 8u) & 0x00FF0000u));
    put(0xA0000000u | (env & 0x00FFFFFFu));
    put(0xB8000606u);
    put(0xC3000001u);
    put(0xC2000000u);
    put(0xC0000000u);
    put(0xC6000101u);
    put(0x1E000001u);
    put(0xCB000000u);
    put(0xC7000000u);
    put(0xC0000201u);
    put(0x21000001u);
    put(0x22000000u);
    const bool own = m.lu8(0x08B6B33Du) != 0u;
    float object[16], view[16], body[16], p[16], t[16];
    for (std::uint32_t j = 0; j < 16u; ++j) {
        object[j] = m.lf(0x08E3C6E0u + j * 4u);
        view[j] = m.lf(0x08BFA070u + j * 4u);
        body[j] = m.lf(kBodyMatrix + j * 4u);
    }
    const std::uint32_t diag = own ? 0x08B6B344u : 0x08B04D28u, shift = own ? 0x08B6B350u : 0x08B04D34u;
    body[0] = m.lf(diag);
    body[5] = m.lf(diag + 4u);
    body[10] = m.lf(diag + 8u);
    affine(object, view, p);
    affine(p, body, t);
    t[12] = m.lf(shift);
    t[13] = m.lf(shift + 4u);
    t[14] = m.lf(shift + 8u);
    put(0x40000000u);
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 3; ++c) put(0x41000000u | f24(t[r * 4 + c]));
    m.s8(0x08BFA0B8u, 1u);
    put(0xDF0000AAu);
    if (own) {
        put(0xE0000000u | (m.l32(0x08B6B35Cu) & 0x00FFFFFFu));
        put(0xE1FFFFFFu);
    } else {
        const std::uint32_t a = (m.l32(0x08B6B360u) * m.l32(0x08B6B340u)) >> 8u, b = m.l32(0x08B6B364u);
        put(0xE0000000u | (a << 16u) | (a << 8u) | a);
        put(0xE1000000u | (b << 16u) | (b << 8u) | b);
    }
}
#if !defined(__vita__)
const bool g_reflect_check = std::getenv("PSPRECOMP_BURNOUT_CAR_REFLECT_CHECK") != nullptr;
#else
constexpr bool g_reflect_check = false;
#endif
std::uint64_t g_reflect_checked{}, g_reflect_bad{};
// The reflection pass: the port into the next record's state, or (check
// mode) the game's call, its words compared with the port's. false: the
// game's call stopped (check mode only; the registers it hands back with
// are the caller's business).
bool reflection_pass(psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx, const Ram &m, std::uint32_t &s5, std::uint32_t ret) {
    if (!g_reflect_check) {
        reflection_words(m, [&](std::uint32_t word) { state_put(m, s5, word); });
        return true;
    }
    state_flush(m, s5);
    ctx.gpr[21] = s5;
    const std::uint32_t from = s5;
    ctx.gpr[31] = ret;
    if (!burnout_native_call(rt, ctx, 0x08841CE0u, ret)) return false;
    std::uint32_t mine[64];
    std::uint32_t n = 0u;
    reflection_words(m, [&](std::uint32_t word) { if (n < 64u) mine[n++] = word; });
    const std::uint32_t game = (ctx.gpr[21] - from) / 4u;
    bool same = game == n;
    std::uint32_t first = 0u;
    for (; same && first < n; ++first) same = mine[first] == m.l32(from + first * 4u);
    ++g_reflect_checked;
    if (!same && g_reflect_bad++ < 10u)
        std::fprintf(stderr, "[carreflect] game %u words, port %u, first difference at %u: game %08X port %08X\n", game, n, first - 1u,
                     first > 0u ? m.l32(from + (first - 1u) * 4u) : 0u, first > 0u ? mine[first - 1u] : 0u);
    if ((g_reflect_checked & 255u) == 0u)
        std::fprintf(stderr, "[carreflect] %llu calls checked, %llu different\n", static_cast<unsigned long long>(g_reflect_checked),
                     static_cast<unsigned long long>(g_reflect_bad));
    s5 = ctx.gpr[21];
    return true;
}

// The texture's words: the game's code then the port compared (check mode),
// or the port into the next record's state. false: the game's call stopped
// (check mode only).
bool texture_words(psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx, const Ram &m, std::uint32_t tex, std::uint32_t palette,
                   std::uint32_t ret) {
    if (!g_tex_check) {
        std::uint32_t s5 = ctx.gpr[21];
        pose_texture(m, tex, palette, [&](std::uint32_t word) { state_put(m, s5, word); });
        ctx.gpr[21] = s5;
        return true;
    }
    state_flush(m, ctx);
    const std::uint32_t from = ctx.gpr[21];
    ctx.gpr[4] = tex;
    ctx.gpr[5] = palette;
    ctx.gpr[31] = ret;
    if (!burnout_native_call(rt, ctx, 0x08A63048u, ret)) return false;
    std::uint32_t mine[64];
    std::uint32_t n = 0u;
    const std::uint32_t kept = m.l32(0x08BB5340u);
    pose_texture(m, tex, palette, [&](std::uint32_t word) { if (n < 64u) mine[n++] = word; });
    const std::uint32_t game = (ctx.gpr[21] - from) / 4u;
    bool same = game == n && kept == m.l32(0x08BB5340u);
    for (std::uint32_t i = 0; same && i < n; ++i) same = mine[i] == m.l32(from + i * 4u);
    ++g_tex_checked;
    if (!same && g_tex_bad++ < 10u) std::fprintf(stderr, "[cartex] texture %08X: game %u words, port %u words, differ\n", tex, game, n);
    if ((g_tex_checked & 1023u) == 0u)
        std::fprintf(stderr, "[cartex] %llu calls checked, %llu different\n", static_cast<unsigned long long>(g_tex_checked),
                     static_cast<unsigned long long>(g_tex_bad));
    return true;
}
// Calls handled, and left to the game's code by reason (logged per 300 frames).
enum Left { kDone, kBonedReflection, kBatches, kBoneVertices, kBoneList, kVertices, kList, kReasons };
std::uint64_t g_counts[kReasons]{};
// gxm16 (measure): core 0 time of the native producers, by phase (ms summed
// over the 300 frames of a report): checks, bones, texture words, the rest
// (records, reflection, state); objet_record whole (its sub-objects included).
// The clock is a system call on the Vita (~1 us): these timers cost ~0.3 ms
// a frame in a busy race, so they are off unless car_timers.txt (PC:
// PSPRECOMP_BURNOUT_CAR_TIMERS=1) asks for them.
const bool g_car_timers = [] {
#if defined(__vita__)
    std::FILE *f = std::fopen("ux0:data/burnout/car_timers.txt", "rb");
    if (f != nullptr) std::fclose(f);
    return f != nullptr;
#else
    return std::getenv("PSPRECOMP_BURNOUT_CAR_TIMERS") != nullptr;
#endif
}();
inline double car_now() { return g_car_timers ? burnout::host_now_ms() : 0.0; }
double g_t_check{}, g_t_bones{}, g_t_tex{}, g_t_rest{}, g_t_objet{};
std::uint64_t g_t_calls{}, g_t_batches{}, g_t_objets{};
// gxm21 (measure): sub-objects left to the game's code from objet_record
// (deformed cars?), their time; the vertex addresses refused (first ones).
double g_t_left{};
std::uint64_t g_t_lefts{};
void note_refused_vertices(std::uint32_t address, std::uint32_t sub) {
    static std::uint32_t seen[16]{};
    static int count = 0;
    for (int i = 0; i < count; ++i)
        if (seen[i] == (address & 0xFFFF0000u)) return;
    if (count >= 16) return;
    seen[count++] = address & 0xFFFF0000u;
    std::fprintf(stderr, "[carnative] vertices outside the models: %08X (sub-object %08X, frame %llu)\n", address, sub,
                 static_cast<unsigned long long>(burnout::gl::frame_count()));
}
int counted(int reason, int result) {
    ++g_counts[reason];
    static std::uint64_t last = 0u;
    const std::uint64_t frame = burnout::gl::frame_count();
    if (frame / 300u != last / 300u) {
        const double n = 300.0;
        std::fprintf(stderr, "[carnative] per frame: recorded %.1f; game's code: bones+reflection %.1f, batch count %.1f, bone vertices %.1f, bone list %.1f, vertices %.1f, list %.1f",
                     g_counts[kDone] / n, g_counts[kBonedReflection] / n, g_counts[kBatches] / n, g_counts[kBoneVertices] / n,
                     g_counts[kBoneList] / n, g_counts[kVertices] / n, g_counts[kList] / n);
        std::fputc(10, stderr);
        std::fprintf(stderr, "[carnative] core 0 ms/frame: sub-objects %.2f (%.1f calls, %.1f batches: checks %.2f, bones %.2f, texture %.2f, records+reflection+state %.2f); objects whole %.2f (%.1f calls); left to the game's code from objects %.2f (%.1f calls)",
                     (g_t_check + g_t_bones + g_t_tex + g_t_rest) / n, g_t_calls / n, g_t_batches / n, g_t_check / n, g_t_bones / n,
                     g_t_tex / n, g_t_rest / n, g_t_objet / n, g_t_objets / n, g_t_left / n, g_t_lefts / n);
        std::fputc(10, stderr);
        g_t_check = g_t_bones = g_t_tex = g_t_rest = g_t_objet = g_t_left = 0.0;
        g_t_calls = g_t_batches = g_t_objets = g_t_lefts = 0u;
        for (std::uint64_t &c : g_counts) c = 0u;
    }
    last = frame;
    return result;
}
void check_bones(const Ram &m, std::uint32_t from, std::uint32_t to, const float (*bones)[72], std::uint32_t batches) {
    int batch = -1;
    std::uint32_t k = 0u;
    for (std::uint32_t at = from; at < to; at += 4u) {
        const std::uint32_t word = m.l32(at);
        if ((word >> 24u) == 0x2Au) {
            ++batch;
            k = 0u;
        } else if ((word >> 24u) == 0x2Bu && batch >= 0 && static_cast<std::uint32_t>(batch) < batches && k < 72u) {
            const std::uint32_t mine = std::bit_cast<std::uint32_t>(bones[batch][k]) >> 8u;
            ++g_checked;
            if (mine != (word & 0x00FFFFFFu) && g_check_bad++ < 20u)
                std::fprintf(stderr, "[carbones] batch %d value %u: game %06X native %06X\n", batch, k, word & 0x00FFFFFFu, mine);
            ++k;
        }
    }
    static std::uint64_t last = 0u;
    const std::uint64_t frame = burnout::gl::frame_count();
    if (frame / 300u != last / 300u)
        std::fprintf(stderr, "[carbones] %llu values checked, %llu different\n", static_cast<unsigned long long>(g_checked),
                     static_cast<unsigned long long>(g_check_bad));
    last = frame;
}

// keep_state: the state after the last draw stays pending (the caller
// writes more records: objet_record).
int subobj_impl(psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx, bool keep_state) {
    if (!burnout_natives_on() || g_setting == 0) return -1;
    if (g_setting == 2 && (burnout::gl::frame_count() / 300u) % 2u == 0u) return -1;
    if (g_setting == 3 && (burnout::gl::frame_count() / 300u) % 2u != 0u) return -1;
    const double t0 = car_now();
    psprecomp::GuestMemory &memory = rt.memory();
    const Ram m{memory};
    const std::uint32_t object = ctx.gpr[4], sub = ctx.gpr[6];
    const bool boned = m.l32(kBoneTable) != 0u;
    const std::uint32_t flags = m.lu16(sub + 0x5Cu), material = m.lu8(sub + 0x5Eu);
    // The reflection pass (0x08841CE0) follows when the object reflects and
    // this flag holds.
    bool reflect = !(m.l32(0x08B6B340u) < 10u && m.lu8(0x08B6B33Du) == 0u);
    if ((flags & 2u) != 0u) reflect = false;
    const bool transparent = (flags & 0x300u) != 0u;
    if (transparent) reflect = material == 2u;
    const bool reflection = reflect && m.lu8(object + 0x19u) != 0u;
    if (reflection && g_no_reflect) return counted(kBonedReflection, -1);
    // tex138-139: the reflection pass is the game's call between two records.
    const std::uint32_t batches = boned ? m.l32(sub + 0x0Cu) : 1u;
    if (boned) {
        if (batches == 0u || batches > 64u) return counted(kBatches, -1);
        const std::uint32_t vlist = m.l32(sub + 0x30u), calls = m.l32(sub + 0x4Cu), counts = m.l32(sub + 0x3Cu);
        for (std::uint32_t i = 0; i < batches; ++i) {
            const std::uint32_t list = calls != 0u ? m.l32(calls + i * 4u) : 0u;
            if (!static_model(m.l32(vlist + i * 4u))) return counted(kBoneVertices, -1);
            if (list != 0u ? !model_list_ok_memo(m, list) : m.lu16(counts + i * 2u) < 3u) return counted(kBoneList, -1);
        }
    } else {
        const std::uint32_t list = m.l32(sub + 0x44u);
        // gxm21: vertices outside the static models (a deformed car) are
        // drawn natively too, marked dynamic (no_dynamic_cars.txt: the game's
        // code, as before).
        if (!static_model(m.l32(sub + 0x34u))) {
            note_refused_vertices(m.l32(sub + 0x34u), sub);
            if (!g_dynamic_cars || !guest_ram_address(m.l32(sub + 0x34u))) return counted(kVertices, -1);
        }
        if (list != 0u ? !model_list_ok_memo(m, list) : m.lu16(sub + 0x38u) < 3u) return counted(kList, -1);
    }
    const double t1 = car_now();
    // The bone matrices (computed before anything is written: the check
    // mode compares them with the game's own words).
    static float bones[64][72];
    // gxm24: the bones computed on the decode thread (core 1): this thread
    // copies S, A and the table entries the batches use, and each record
    // names them (no_defer_bones.txt: computed here, as before).
    bool defer = g_defer_bones && g_group && !g_reflect_check && !g_tex_check && !g_bones_check;
    std::uint32_t inputs = 0u;
    static std::uint8_t picks_of[64][6];
    if (boned) {
        float s[16], a[12], body[16];
        sub_matrix(m, sub, s);
        for (std::uint32_t j = 0; j < 16u; ++j) body[j] = m.lf(kBodyMatrix + j * 4u);
        bone_of(s, body, a);
        if (defer) {
            static float entries[burnout::gl::kCarBoneEntries][16];
            static std::uint32_t stamp[256]{};
            static std::uint8_t slot_of[256];
            static std::uint32_t call_id = 0u;
            if (++call_id == 0u) {
                std::memset(stamp, 0, sizeof(stamp));
                call_id = 1u;
            }
            const std::uint32_t table = m.l32(kBoneTable), bytes = m.l32(sub + 0x40u);
            std::uint32_t count = 0u;
            for (std::uint32_t i = 0; i < batches && defer; ++i)
                for (std::uint32_t k = 0; k < 6u; ++k) {
                    const std::uint32_t pick = m.lu8(bytes + i * 6u + k);
                    if (pick == 0u) {
                        picks_of[i][k] = 0xFFu;
                        continue;
                    }
                    if (stamp[pick] != call_id) {
                        if (count == burnout::gl::kCarBoneEntries) {
                            defer = false;
                            break;
                        }
                        stamp[pick] = call_id;
                        slot_of[pick] = static_cast<std::uint8_t>(count);
                        for (std::uint32_t j = 0; j < 16u; ++j) entries[count][j] = m.lf(table + pick * 64u - 64u + j * 4u);
                        ++count;
                    }
                    picks_of[i][k] = slot_of[pick];
                }
            if (defer) inputs = burnout::gl::car_bone_inputs_push(s, a, entries, count);
        }
        if (defer) {
            // nothing more here: the decode thread makes the bones
        } else if (g_bone_memo_on) {
            if (++g_bone_memo.call == 0u) {  // wrapped: no stamp may match
                std::memset(g_bone_memo.stamp, 0, sizeof(g_bone_memo.stamp));
                g_bone_memo.call = 1u;
            }
            for (std::uint32_t i = 0; i < batches; ++i) batch_bones_memo(m, sub, i, s, a, bones[i]);
        } else {
            for (std::uint32_t i = 0; i < batches; ++i) batch_bones(m, sub, i, s, a, bones[i]);
        }
        if (g_bones_check) {
            // The game's code writes the words (this function steps aside
            // inside it); its 0x2B words are compared with these.
            static bool inside = false;
            if (inside) return -1;
            inside = true;
            state_flush(m, ctx);
            const std::uint32_t from = ctx.gpr[21], ra = ctx.gpr[31];
            const bool done = burnout_native_call(rt, ctx, 0x08842A84u, ra);
            inside = false;
            if (done) check_bones(m, from, ctx.gpr[21], bones, batches);
            return done ? 1 : 0;
        }
    }
    const double t2 = car_now();
    // The game's prologue up to its texture call: if that call stops (check
    // modes), the game's code goes on from 0x08842ADC with this frame.
    ctx.gpr[29] -= 736u;
    const std::uint32_t sp = ctx.gpr[29];
    m.s32(sp + 720u, ctx.gpr[22]);
    ctx.gpr[22] = sub;
    m.s32(sp + 664u, object);
    ctx.gpr[4] = object + material * 4u;
    ctx.gpr[6] = m.l32(ctx.gpr[4] + 28u);
    m.s32(sp + 660u, material);
    ctx.gpr[5] = m.l32(kPalette);
    m.s32(sp + 656u, ctx.gpr[4]);
    m.s32(sp + 700u, ctx.gpr[16]);
    m.s32(sp + 704u, ctx.gpr[17]);
    m.s32(sp + 708u, ctx.gpr[18]);
    m.s32(sp + 712u, ctx.gpr[19]);
    m.s32(sp + 716u, ctx.gpr[20]);
    m.s32(sp + 724u, ctx.gpr[23]);
    m.s32(sp + 728u, ctx.gpr[30]);
    const std::uint32_t ra = ctx.gpr[31];
    m.s32(sp + 732u, ra);
    if (!texture_words(rt, ctx, m, ctx.gpr[6], ctx.gpr[5], 0x08842ADCu)) return 0;
    const double t3 = car_now();

    // tex142: every register value goes to the next record's state; the
    // list gets only the records' NOPs.
    std::uint32_t s5 = ctx.gpr[21];
    const auto put = [&](std::uint32_t word) { state_put(m, s5, word); };
    const auto draw = [&](const burnout::gl::CarRecord &record) {
        m.s32(s5, burnout::gl::car_record_push(record));
        s5 += 4u;
    };
    put(0x22000000u);
    put(0xDF000032u);
    put(0xE7000000u);
    put((flags & 2u) == 0u ? 0x5F000001u : 0x5F000000u);
    if (!transparent) {
        put(m.l32(sub + 0x54u) != 0u ? 0x21000001u : 0x21000000u);
    } else {
        put(0x21000001u);
        put(0x22000001u);
        put(0xE7000001u);
        put(0xDF0000AAu);
        put(0xE0000000u | (m.l32(0x08B6B370u) & 0x00FFFFFFu));
        put(0xE1000000u | (m.l32(0x08B6B374u) & 0x00FFFFFFu));
    }
    if (!boned) {
        burnout::gl::CarRecord record;
        record.vertices = m.l32(sub + 0x34u);
        record.call = m.l32(sub + 0x44u);
        record.count = m.lu16(sub + 0x38u);
        record.vtype = 0x122u;
        record.dynamic = static_model(record.vertices) ? 0u : 1u;
        if (record.dynamic != 0u) ++g_dynamic_draws;
        draw(record);
        if (reflection) {
            // The reflection pass (check mode: the game's call, with the
            // registers its own code holds there: if it stops, the game's
            // code goes on from 0x08842E40 with this frame).
            if (g_reflect_check) {
                ctx.gpr[16] = 0x00FFFFFFu;
                ctx.gpr[17] = 0x10000000u;
                ctx.gpr[18] = 0x00FF0000u;
                ctx.gpr[19] = 0x12000122u;
                ctx.gpr[20] = 0x01000000u;
                ctx.gpr[23] = 0xDF000032u;
                ctx.gpr[4] = transparent ? 0u : m.lu8(0x08B6B33Eu);
            }
            if (!reflection_pass(rt, ctx, m, s5, 0x08842E40u)) return 0;
            draw(record);
            if (g_reflect_check) {
                ctx.gpr[16] = m.l32(sp + 700u);
                ctx.gpr[17] = m.l32(sp + 704u);
                ctx.gpr[18] = m.l32(sp + 708u);
                ctx.gpr[19] = m.l32(sp + 712u);
                ctx.gpr[20] = m.l32(sp + 716u);
                ctx.gpr[23] = m.l32(sp + 724u);
            }
        }
        put(0xDF000032u);
        put(0xC0000100u);
    } else {
        const std::uint32_t vlist = m.l32(sub + 0x30u), calls = m.l32(sub + 0x4Cu), counts = m.l32(sub + 0x3Cu);
        // The reflection flag and argument the game's loop keeps on its
        // stack (sp+688, sp+689); S as its loop reads it (sp+16).
        bool again = reflect;
        std::uint32_t argument = transparent ? 0u : m.lu8(0x08B6B33Eu);
        if (reflection && g_reflect_check) {
            float sm[16];
            sub_matrix(m, sub, sm);
            for (std::uint32_t j = 0; j < 16u; ++j) m.s32(sp + 16u + j * 4u, std::bit_cast<std::uint32_t>(sm[j]));
        }
        if (g_group && !g_reflect_check && !g_tex_check) {
            // gxm7: the body batches as groups drawn as one, then (when the
            // object reflects) the reflection pass once and its strips as
            // groups, then the state the last batch left. The game draws
            // batch, reflection, batch, reflection...: the same state each
            // time (reflection_words and the texture words only read
            // globals), and the reflection is depth tested over its own
            // batch, so drawing it after the later batches looks the same.
            const auto groups = [&](bool strips) {
                std::uint32_t i = 0;
                while (i < batches) {
                    std::uint32_t head = 0u, n = 0u;
                    for (; i < batches && n < burnout::gl::kCarGroupMax; ++i) {
                        burnout::gl::CarRecord record;
                        record.vertices = m.l32(vlist + i * 4u);
                        record.call = strips || calls == 0u ? 0u : m.l32(calls + i * 4u);
                        record.count = m.lu16(counts + i * 2u);
                        if (strips && record.count < 3u) continue;
                        record.vtype = 0x14322u;
                        if (defer) {
                            record.deferred = 1u;
                            record.inputs = inputs;
                            std::memcpy(record.picks, picks_of[i], sizeof(record.picks));
                        }
                        const std::uint32_t nop = burnout::gl::car_record_push(record, bones[i]);
                        if (n == 0u) {
                            head = nop;
                            m.s32(s5, nop);
                            s5 += 4u;
                        }
                        ++n;
                    }
                    if (n > 1u) burnout::gl::car_record_group(head, n);
                }
            };
            groups(false);
            if (m.lu8(object + 0x19u) != 0u && again) {
                if (!reflection_pass(rt, ctx, m, s5, 0x088436E8u)) return 0;
                groups(true);
                put(0xDF000032u);
                put(0xC0000100u);
                ctx.gpr[21] = s5;
                if (!texture_words(rt, ctx, m, m.l32(object + material * 4u + 28u), m.l32(kPalette), 0x088437A8u)) return 0;
                s5 = ctx.gpr[21];
                put(0x22000000u);
                put(0xDF000032u);
                put(0xE7000000u);
                put((flags & 2u) != 0u ? 0x5F000000u : 0x5F000001u);
                if (!transparent) {
                    put(m.l32(sub + 0x54u) != 0u ? 0x21000001u : 0x21000000u);
                } else {
                    put(0x21000001u);
                    put(0x22000001u);
                    put(0xE7000001u);
                    put(0xDF0000AAu);
                    put(0xE0000000u | (m.l32(0x08B6B370u) & 0x00FFFFFFu));
                    put(0xE1000000u | (m.l32(0x08B6B374u) & 0x00FFFFFFu));
                }
            }
        } else
        for (std::uint32_t i = 0; i < batches; ++i) {
            burnout::gl::CarRecord record;
            record.vertices = m.l32(vlist + i * 4u);
            record.call = calls != 0u ? m.l32(calls + i * 4u) : 0u;
            record.count = m.lu16(counts + i * 2u);
            record.vtype = 0x14322u;
            std::memcpy(record.bones, bones[i], sizeof(record.bones));
            draw(record);
            if (m.lu8(object + 0x19u) == 0u || !again) continue;
            if (g_reflect_check) {
                // The game's loop state at its reflection call (0x088436D8):
                // if a call below stops, its code goes on from there.
                m.s32(sp + 668u, sub);
                m.s32(sp + 672u, i * 6u);
                m.s32(sp + 676u, i * 4u);
                m.s32(sp + 680u, i * 2u);
                m.s32(sp + 684u, i);
                const std::uint32_t flag_word = m.l32(sp + 688u);
                m.s32(sp + 688u, (flag_word & 0xFFFF0000u) | (argument & 0xFFu) << 8u | 1u);
                m.s32(sp + 692u, sp + 448u);
                ctx.gpr[13] = sub;
                ctx.gpr[14] = i * 6u;
                ctx.gpr[16] = 0x2B000000u;
                ctx.gpr[17] = sp + 448u;
                ctx.gpr[18] = sp + 432u;
                ctx.gpr[19] = sp + 416u;
                ctx.gpr[20] = sp + 400u;
                ctx.gpr[22] = sp + 256u;
                ctx.gpr[23] = sp + 240u;
                ctx.gpr[30] = sp + 224u;
                ctx.gpr[4] = argument;
            }
            if (!reflection_pass(rt, ctx, m, s5, 0x088436E8u)) return 0;
            // The second draw is always a strip of (sub+0x3C)[i] vertices
            // (none when that count is under 3).
            if (record.count >= 3u) {
                record.call = 0u;
                draw(record);
            }
            put(0xDF000032u);
            put(0xC0000100u);
            if (g_tex_check) {
                // The loop state at the texture call (0x088437A0).
                m.s32(sp + 696u, sub);
                ctx.gpr[17] = 0xDF000032u;
            }
            ctx.gpr[21] = s5;
            if (!texture_words(rt, ctx, m, m.l32(object + material * 4u + 28u), m.l32(kPalette), 0x088437A8u)) return 0;
            s5 = ctx.gpr[21];
            put(0x22000000u);
            put(0xDF000032u);
            put(0xE7000000u);
            if ((flags & 2u) != 0u) {
                put(0x5F000000u);
                again = false;
            } else {
                put(0x5F000001u);
            }
            if (!transparent) {
                put(m.l32(sub + 0x54u) != 0u ? 0x21000001u : 0x21000000u);
            } else {
                if (material == 2u) again = true;
                argument = 0u;
                put(0x21000001u);
                put(0x22000001u);
                put(0xE7000001u);
                put(0xDF0000AAu);
                put(0xE0000000u | (m.l32(0x08B6B370u) & 0x00FFFFFFu));
                put(0xE1000000u | (m.l32(0x08B6B374u) & 0x00FFFFFFu));
            }
        }
        // The saved registers this path used, back.
        ctx.gpr[16] = m.l32(sp + 700u);
        ctx.gpr[17] = m.l32(sp + 704u);
        ctx.gpr[18] = m.l32(sp + 708u);
        ctx.gpr[19] = m.l32(sp + 712u);
        ctx.gpr[20] = m.l32(sp + 716u);
        ctx.gpr[23] = m.l32(sp + 724u);
        ctx.gpr[30] = m.l32(sp + 728u);
    }
    // The state left after the last draw as a State record, unless the
    // caller goes on with more records (objet_record).
    if (!keep_state) state_flush(m, s5);
    ctx.gpr[21] = s5;
    // Epilogue: s6 back (no other saved register was used), frame popped.
    ctx.gpr[22] = m.l32(sp + 720u);
    ctx.gpr[29] = sp + 736u;
    ctx.gpr[31] = ra;
    ctx.pc = ra;
    const double t4 = car_now();
    g_t_check += t1 - t0;
    g_t_bones += t2 - t1;
    g_t_tex += t3 - t2;
    g_t_rest += t4 - t3;
    ++g_t_calls;
    g_t_batches += batches;
    return counted(kDone, 1);
}

}  // namespace

int subobj_record(psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) { return subobj_impl(rt, ctx, false); }

namespace {
// The game's vmmul of two affine matrices (fourth columns forced to
// (0, 0, 0, 1)): rows of A x B, first three columns, full floats.
void affine(const float a[16], const float b[16], float out[16]) {
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 3; ++c) {
            float sum = 0.0f;
            for (int k = 0; k < 4; ++k) sum += (k == 3 ? (r == 3 ? 1.0f : 0.0f) : a[r * 4 + k]) * (k == 3 ? b[12 + c] : b[k * 4 + c]);
            out[r * 4 + c] = sum;
        }
        out[r * 4 + 3] = r == 3 ? 1.0f : 0.0f;
    }
}
constexpr std::uint32_t kObjectMatrix = 0x08E3C6E0u;  // the object's matrix, kept by 0x0884258C
constexpr std::uint32_t kViewMatrix = 0x08BFA070u;    // 4x4 (0x08BF9B80 + 1264)
constexpr std::uint32_t kLight = 0x08B6EE54u;         // light 0 direction (world)
const bool g_objects = [] {
#if defined(__vita__)
    std::FILE *f = std::fopen("ux0:data/burnout/no_car_objects.txt", "rb");
    if (f != nullptr) std::fclose(f);
    return f == nullptr;
#else
    const char *v = std::getenv("PSPRECOMP_BURNOUT_CAR_OBJECTS");
    return v == nullptr || v[0] != '0';
#endif
}();
}  // namespace

// tex141: dessin_objet (0x088439BC) by hand. Its matrix call 0x0884258C (a
// leaf: the object's matrix kept at 0x08E3C6E0, light 0's direction into
// view space, normalised, as 0x5F/0x63-0x65 words) ported; the world matrix
// ((S x object) x view, S the first sub-object's) goes to the decode thread
// as a record (vtype 0) instead of 0x3A + 12 0x3B words; the sub-objects are
// called directly (subobj_record, else the game's code). Registers and frame
// as the game's own, so a sub-object that stops hands the loop back at
// 0x08843D8C. Vita no_car_objects.txt off; PC PSPRECOMP_BURNOUT_CAR_OBJECTS=0.
int objet_record(psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
    if (!burnout_natives_on() || g_setting == 0 || !g_objects) return -1;
    if (g_setting == 2 && (burnout::gl::frame_count() / 300u) % 2u == 0u) return -1;
    if (g_setting == 3 && (burnout::gl::frame_count() / 300u) % 2u != 0u) return -1;
    const double objet_started = car_now();
    psprecomp::GuestMemory &memory = rt.memory();
    const Ram m{memory};
    const std::uint32_t object = ctx.gpr[4], second = ctx.gpr[5], matrix = ctx.gpr[6], parts = ctx.gpr[7];
    const std::uint32_t mask = ctx.gpr[8] & 0xFFFFu, extra = ctx.gpr[9] & 0xFFFFu;
    const std::uint32_t ra = ctx.gpr[31];
    // The game's frame and saved registers (0x088439BC).
    ctx.gpr[29] -= 464u;
    const std::uint32_t sp = ctx.gpr[29];
    m.s32(sp + 416u, std::bit_cast<std::uint32_t>(ctx.fpr[20]));
    m.s32(sp + 420u, ctx.gpr[16]);
    m.s32(sp + 424u, ctx.gpr[17]);
    m.s32(sp + 428u, ctx.gpr[18]);
    m.s32(sp + 432u, ctx.gpr[19]);
    m.s32(sp + 436u, ctx.gpr[20]);
    m.s32(sp + 440u, ctx.gpr[22]);
    m.s32(sp + 444u, ctx.gpr[23]);
    m.s32(sp + 448u, ra);
    ctx.gpr[16] = object;
    ctx.gpr[17] = second;
    ctx.gpr[18] = parts;
    ctx.gpr[19] = mask;
    ctx.gpr[20] = extra;
    ctx.gpr[22] = matrix;
    ctx.fpr[20] = ctx.fpr[12];
    std::uint32_t s5 = ctx.gpr[21];
    const auto put = [&](std::uint32_t word) { state_put(m, s5, word); };
    const auto count = [&] { return static_cast<std::int32_t>(static_cast<std::int8_t>(m.lu8(parts))); };
    if (count() >= 0) {
        float view[16], object_matrix[16];
        for (std::uint32_t j = 0; j < 16u; ++j) {
            object_matrix[j] = m.lf(matrix + j * 4u);
            m.s32(kObjectMatrix + j * 4u, std::bit_cast<std::uint32_t>(object_matrix[j]));
            view[j] = m.lf(kViewMatrix + j * 4u);
        }
        // Light 0: (L x view) normalised (vtfm3, vdot, vrsq, vscl).
        const float l[3]{m.lf(kLight), m.lf(kLight + 4u), m.lf(kLight + 8u)};
        float d[3];
        for (int r = 0; r < 3; ++r) {
            float sum = 0.0f;
            for (int c = 0; c < 3; ++c) sum += view[c * 4 + r] * l[c];
            d[r] = sum;
        }
        const float scale = 1.0f / std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
        put(0x5F000001u);
        put(0x63000000u | f24(d[0] * scale));
        put(0x64000000u | f24(d[1] * scale));
        put(0x65000000u | f24(d[2] * scale));
        // World: (S x object) x view.
        float s[16], w1[16], w2[16];
        sub_matrix(m, m.l32(parts + 4u), s);
        affine(s, object_matrix, w1);
        affine(w1, view, w2);
        burnout::gl::CarRecord record;
        record.kind = burnout::gl::CarKind::World;
        for (int r = 0; r < 4; ++r)
            for (int c = 0; c < 3; ++c) record.bones[r * 3 + c] = std::bit_cast<float>(f24(w2[r * 4 + c]) << 8u);
        m.s32(s5, burnout::gl::car_record_push(record));  // with light 0's values as its state
        s5 += 4u;
        ctx.gpr[21] = s5;
        for (std::int32_t i = 0; i < count(); ++i) {
            const std::uint32_t sub = m.l32(parts + 4u) + static_cast<std::uint32_t>(i) * 0x60u;
            if ((m.lu16(sub + 0x5Cu) & mask) == 0u) continue;
            // As the game's loop calls it (0x08843D74-0x08843D88).
            ctx.gpr[4] = object;
            ctx.gpr[5] = second;
            ctx.gpr[6] = sub;
            ctx.gpr[7] = extra;
            ctx.fpr[12] = ctx.fpr[20];
            ctx.gpr[22] = static_cast<std::uint32_t>(i);
            ctx.gpr[23] = static_cast<std::uint32_t>(i) * 0x60u;
            ctx.gpr[31] = 0x08843D8Cu;
            const int done = subobj_impl(rt, ctx, true);
            if (done == 0) return 0;
            if (done < 0) {
                state_flush(m, ctx);  // ahead of the game's words
                const double left_started = car_now();
                if (!burnout_native_call(rt, ctx, 0x08842A84u, 0x08843D8Cu)) return 0;
                g_t_left += car_now() - left_started;
                ++g_t_lefts;
            }
        }
        state_flush(m, ctx);
    }
    // Epilogue (0x08843DA0).
    ctx.fpr[20] = std::bit_cast<float>(m.l32(sp + 416u));
    ctx.gpr[16] = m.l32(sp + 420u);
    ctx.gpr[17] = m.l32(sp + 424u);
    ctx.gpr[18] = m.l32(sp + 428u);
    ctx.gpr[19] = m.l32(sp + 432u);
    ctx.gpr[20] = m.l32(sp + 436u);
    ctx.gpr[22] = m.l32(sp + 440u);
    ctx.gpr[23] = m.l32(sp + 444u);
    ctx.gpr[29] = sp + 464u;
    ctx.gpr[31] = ra;
    ctx.pc = ra;
    g_t_objet += car_now() - objet_started;
    ++g_t_objets;
    return 1;
}

}  // namespace burnout::car
