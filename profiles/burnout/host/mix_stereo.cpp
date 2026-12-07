// Stereo interleave of the game's mixer (0x08A76818, path a1 == 2), ported
// from Burnout Dominator (burnout-legends-d2, de7dc82, mix_dom.cpp: same code
// at 0x08AFA3A8; PC check 0 mismatches over 16 384 calls, Vita SND 2.4 -> 2.2
// ms there). Hooks (patch_native.py): the loop 0x08A7685C, the return
// 0x08A768B0. Off with no_native_mix.txt; Vita interleave_check.txt checks.
#include "psprecomp/runtime.hpp"

// 0x08A76818: the stereo path (a1 == 2)
// interleaves two s16 channels, t0 = left (8 samples a pass), t1 = right, t3
// the output, t2 the count (-8 a pass, the loop at 0x08A7685C goes on while it
// stays > 0). Its VFPU loop expands and packs each sample (vs2i / vi2s), which
// gives the sample back unchanged. The host does every pass but the last; the
// game's code runs the last one, so the registers (VFPU ones included) end
// exactly as before. dom_prof7: 1.4 % of the samples (0x08A7685C 99 %).
// PC check (PSPRECOMP_BURNOUT_NATIVE_CHECK): the whole result is computed
// first, the game's code runs, the bytes are compared at 0x08A768B0.
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {
bool interleave_setting() {
#if defined(__vita__)
    std::FILE *f = std::fopen("ux0:data/burnout/no_native_mix.txt", "rb");  // ux0:data/dominator/ (fopen_dom_vita.cpp)
    if (f != nullptr) std::fclose(f);
    return f == nullptr;
#else
    return std::getenv("PSPRECOMP_BURNOUT_NATIVE_MIX") != nullptr;
#endif
}
bool check_setting() {
#if defined(__vita__)
    std::FILE *f = std::fopen("ux0:data/burnout/interleave_check.txt", "rb");
    if (f != nullptr) std::fclose(f);
    return f != nullptr;
#else
    return std::getenv("PSPRECOMP_BURNOUT_NATIVE_CHECK") != nullptr;
#endif
}
const bool g_interleave = interleave_setting();
const bool g_interleave_check = check_setting();

struct InterleaveCheck {
    std::uint8_t expected[16384]{};
    std::uint32_t address{}, bytes{};
    bool pending{};
    std::uint64_t calls{}, mismatches{};
} g_il;
}  // namespace

void burnout_hook_08A7685C(psprecomp::GuestMemory &memory, psprecomp::AllegrexContext &ctx) {
    if (!g_interleave || g_il.pending) return;
    const std::uint32_t left = ctx.gpr[8], right = ctx.gpr[9], count = ctx.gpr[10], dst = ctx.gpr[11];
    if (static_cast<std::int32_t>(count) <= 8 || count > 4096u) return;
    const std::uint32_t passes = (count + 7u) / 8u;
    const std::uint32_t done = g_interleave_check ? passes : passes - 1u;
    const std::uint32_t in_bytes = done * 16u, out_bytes = done * 32u;
    const std::uint8_t *l = memory.raw_pointer(left, in_bytes);
    const std::uint8_t *r = memory.raw_pointer(right, in_bytes);
    std::uint8_t *d = memory.raw_pointer(dst, out_bytes);
    if (l == nullptr || r == nullptr || d == nullptr) return;
    // The output must not run over an input still to be read.
    if ((dst < left + in_bytes && left < dst + out_bytes) || (dst < right + in_bytes && right < dst + out_bytes)) return;
    std::uint8_t *out = g_interleave_check ? g_il.expected : d;
    for (std::uint32_t i = 0; i < done * 8u; ++i) {
        std::memcpy(out + 4u * i, l + 2u * i, 2u);
        std::memcpy(out + 4u * i + 2u, r + 2u * i, 2u);
    }
    if (g_interleave_check) {
        g_il.address = dst;
        g_il.bytes = out_bytes;
        g_il.pending = true;
        return;
    }
    ctx.gpr[8] = left + in_bytes;
    ctx.gpr[9] = right + in_bytes;
    ctx.gpr[10] = count - done * 8u;
    ctx.gpr[11] = dst + out_bytes;
}

void burnout_hook_08A768B0(psprecomp::GuestMemory &memory, psprecomp::AllegrexContext &) {
    if (!g_il.pending) return;
    g_il.pending = false;
    ++g_il.calls;
    const std::uint8_t *actual = memory.raw_pointer(g_il.address, g_il.bytes);
    if (actual != nullptr && std::memcmp(actual, g_il.expected, g_il.bytes) != 0) {
        ++g_il.mismatches;
        if (g_il.mismatches <= 10u) {
            std::uint32_t at = 0u;
            while (at < g_il.bytes && actual[at] == g_il.expected[at]) ++at;
            std::uint32_t a = 0u, e = 0u;
            std::memcpy(&a, actual + (at & ~3u), 4u);
            std::memcpy(&e, g_il.expected + (at & ~3u), 4u);
            std::fprintf(stderr, "[native] 08A76818 interleave: call %llu differs at byte %u of %u: game %08X host %08X\n",
                         static_cast<unsigned long long>(g_il.calls), at, g_il.bytes, a, e);
        }
    }
    if ((g_il.calls & (g_il.calls - 1u)) == 0u && g_il.calls >= 1024u)
        std::fprintf(stderr, "[native] 08A76818 interleave: %llu calls checked, %llu mismatches\n",
                     static_cast<unsigned long long>(g_il.calls), static_cast<unsigned long long>(g_il.mismatches));
}
