#if defined(__vita__)
#include <psp2/kernel/clib.h>
#endif
#include "core_load.hpp"
#include "ge_render.hpp"
#if defined(_WIN32)
#include "sampling_profiler_win.hpp"
#endif

#if defined(BURNOUT_GE_SOFTWARE)
#include "framebuffer_capture.hpp"
#include "ge_renderer.hpp"
#endif
#include "ge_gl.hpp"
#include "thread_sync.hpp"

#include "burnout_bench.hpp"
#include "burnout_hle.hpp"

#if defined(__vita__)
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/power.h>
#include <pthread.h>
#endif

#if defined(_MSC_VER)
#include <xmmintrin.h>
#endif
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <memory>
#include <thread>
#include <unordered_map>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <sstream>
#include <vector>

#include "frame_packet.hpp"
#include "thread_sync.hpp"
#if defined(__vita__)
#include <psp2/kernel/threadmgr.h>
#else
#include <thread>
#endif

namespace burnout::render {

namespace {

Options g_options;
std::array<std::uint32_t, 256> g_commands{};
#if defined(BURNOUT_GE_SOFTWARE)
vcs::GeTransformState g_transform{};
#endif
std::uint32_t g_vertex_address{};
std::uint32_t g_index_address{};
std::uint32_t g_clut_loaded_from{};
std::uint32_t g_clut_load_word{};
std::uint64_t g_primitives{};
std::uint64_t g_failures{};
std::uint64_t g_captures{};
std::uint64_t g_transfers{};
std::uint64_t g_transfer_bytes{};
double g_transfer_ms{};  // tex119: time in snapshot_transfer_from (emulation thread)
std::uint64_t g_transfers_to_ram{};
std::uint64_t g_transfer_failures{};
double g_render_ms{};
std::string g_first_error;

std::uint32_t crc32(const std::uint8_t *data, std::size_t size, std::uint32_t crc = 0u) {
    static const auto table = [] {
        std::array<std::uint32_t, 256> t{};
        for (std::uint32_t i = 0; i < 256u; ++i) {
            std::uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1u) ? 0xEDB88320u ^ (c >> 1u) : c >> 1u;
            t[i] = c;
        }
        return t;
    }();
    crc = ~crc;
    for (std::size_t i = 0; i < size; ++i) crc = table[(crc ^ data[i]) & 0xFFu] ^ (crc >> 8u);
    return ~crc;
}

// Uncompressed (stored-deflate) PNG: no zlib dependency, a 480x272 capture is
// ~400 KiB.
void write_png(const std::filesystem::path &path, std::uint32_t width, std::uint32_t height,
               const std::vector<std::uint8_t> &rgb) {
    std::vector<std::uint8_t> raw;
    raw.reserve(static_cast<std::size_t>(height) * (width * 3u + 1u));
    for (std::uint32_t y = 0; y < height; ++y) {
        raw.push_back(0u);
        raw.insert(raw.end(), rgb.begin() + static_cast<std::ptrdiff_t>(y) * width * 3,
                   rgb.begin() + static_cast<std::ptrdiff_t>(y + 1u) * width * 3);
    }
    std::vector<std::uint8_t> z{0x78u, 0x01u};
    std::uint32_t a = 1u, b = 0u;
    for (const std::uint8_t byte : raw) { a = (a + byte) % 65521u; b = (b + a) % 65521u; }
    for (std::size_t pos = 0; pos < raw.size() || pos == 0u;) {
        const std::size_t n = std::min<std::size_t>(65535u, raw.size() - pos);
        const bool last = pos + n == raw.size();
        z.push_back(last ? 1u : 0u);
        z.push_back(static_cast<std::uint8_t>(n)); z.push_back(static_cast<std::uint8_t>(n >> 8u));
        z.push_back(static_cast<std::uint8_t>(~n)); z.push_back(static_cast<std::uint8_t>(~n >> 8u));
        z.insert(z.end(), raw.begin() + static_cast<std::ptrdiff_t>(pos), raw.begin() + static_cast<std::ptrdiff_t>(pos + n));
        pos += n;
        if (last) break;
    }
    const std::uint32_t adler = (b << 16u) | a;
    for (int s = 24; s >= 0; s -= 8) z.push_back(static_cast<std::uint8_t>(adler >> s));

    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    const std::uint8_t signature[8]{0x89u, 'P', 'N', 'G', 0x0Du, 0x0Au, 0x1Au, 0x0Au};
    out.write(reinterpret_cast<const char *>(signature), 8);
    auto chunk = [&](const char *type, const std::vector<std::uint8_t> &body) {
        std::vector<std::uint8_t> data(type, type + 4);
        data.insert(data.end(), body.begin(), body.end());
        const std::uint32_t size = static_cast<std::uint32_t>(body.size());
        const std::uint32_t crc = crc32(data.data(), data.size());
        const std::uint8_t len[4]{static_cast<std::uint8_t>(size >> 24u), static_cast<std::uint8_t>(size >> 16u),
                                  static_cast<std::uint8_t>(size >> 8u), static_cast<std::uint8_t>(size)};
        const std::uint8_t tail[4]{static_cast<std::uint8_t>(crc >> 24u), static_cast<std::uint8_t>(crc >> 16u),
                                   static_cast<std::uint8_t>(crc >> 8u), static_cast<std::uint8_t>(crc)};
        out.write(reinterpret_cast<const char *>(len), 4);
        out.write(reinterpret_cast<const char *>(data.data()), static_cast<std::streamsize>(data.size()));
        out.write(reinterpret_cast<const char *>(tail), 4);
    };
    std::vector<std::uint8_t> header;
    for (const std::uint32_t v : {width, height})
        for (int s = 24; s >= 0; s -= 8) header.push_back(static_cast<std::uint8_t>(v >> s));
    header.insert(header.end(), {8u, 2u, 0u, 0u, 0u});  // 8-bit RGB
    chunk("IHDR", header);
    chunk("IDAT", z);
    chunk("IEND", {});
}

// TRXKICK: GE block copy between RAM and VRAM (textures are uploaded this way).
// The source rows are captured when ge_scan reaches the command; the copy into
// the destination can then happen later, in command order, on the GL worker.
// gxm120: the row buffers are recycled. A race copies two 16 KiB textures a
// frame at sceGeListEnQueue, on core 0: a fresh vector each time meant an
// allocation, a zero fill and the copy (~120 us a transfer, bound by memory).
// A buffer of the same size taken back from the pool is only copied into.
// Vita no_transfer_pool.txt, PC PSPRECOMP_BURNOUT_TRANSFER_POOL=0: as before.
const bool g_transfer_pool_on = [] {
#if defined(__vita__)
    std::FILE *f = std::fopen("ux0:data/burnout/no_transfer_pool.txt", "rb");
    if (f != nullptr) std::fclose(f);
    return f == nullptr;
#else
    const char *v = std::getenv("PSPRECOMP_BURNOUT_TRANSFER_POOL");
    return v == nullptr || v[0] != '0';
#endif
}();
struct TransferPool {
    std::atomic_flag busy = ATOMIC_FLAG_INIT;  // held for a few instructions (any thread)
    std::array<std::vector<std::uint8_t>, 8> spares;
    std::uint64_t reused{}, fresh{};
    void lock() { while (busy.test_and_set(std::memory_order_acquire)) {} }
    void unlock() { busy.clear(std::memory_order_release); }
    // A spare of exactly `bytes`, or an empty vector.
    std::vector<std::uint8_t> take(std::size_t bytes) {
        std::vector<std::uint8_t> out;
        lock();
        for (auto &spare : spares)
            if (spare.size() == bytes) { out.swap(spare); break; }
        if (out.empty()) ++fresh; else ++reused;
        unlock();
        return out;
    }
    void give(std::vector<std::uint8_t> &rows) {
        if (rows.empty() || rows.size() > (256u << 10u)) return;
        // gxm121: a full pool gives up its oldest buffer (gxm120 kept the
        // menus' sizes for ever: 23 buffers reused for 4 850 fresh in a race).
        std::vector<std::uint8_t> dropped;
        lock();
        bool placed = false;
        for (auto &spare : spares)
            if (spare.empty()) { spare.swap(rows); placed = true; break; }
        if (!placed) {
            dropped.swap(spares[next % spares.size()]);
            spares[next % spares.size()].swap(rows);
            ++next;
        }
        unlock();
    }
    std::uint32_t next{};
} g_transfer_pool;

struct Transfer {
    std::uint32_t destination{}, destination_stride{}, destination_x{}, destination_y{};
    std::uint32_t width{}, height{}, bpp{};
    std::vector<std::uint8_t> rows;
    bool valid{};
    bool repeat{};  // gxm123: the same copy as the last one into this place: nothing to do
    Transfer() = default;
    Transfer(const Transfer &) = default;
    Transfer(Transfer &&) noexcept = default;
    Transfer &operator=(const Transfer &) = default;
    Transfer &operator=(Transfer &&other) noexcept {
        if (this != &other) {
            if (g_transfer_pool_on) g_transfer_pool.give(rows);
            destination = other.destination, destination_stride = other.destination_stride;
            destination_x = other.destination_x, destination_y = other.destination_y;
            width = other.width, height = other.height, bpp = other.bpp, valid = other.valid, repeat = other.repeat;
            rows = std::move(other.rows);
        }
        return *this;
    }
    ~Transfer() {
        if (g_transfer_pool_on) g_transfer_pool.give(rows);
    }
};

// gxm122 (measure, with the prepass probe): does the game copy the same
// pixels again each frame? The last copy of each (source, destination, size)
// is kept and compared with the new one.
struct TransferRepeat {
    std::uint32_t source{}, destination{}, width{}, height{}, bpp{};
    std::vector<std::uint8_t> rows;
    std::uint64_t same{}, changed{}, changed_bytes{};
};
std::array<TransferRepeat, 8> g_transfer_repeats;
bool g_transfer_repeat_probe = false;  // set with the prepass probe
void note_transfer_repeat(std::uint32_t source, const Transfer &t) {
    TransferRepeat *slot = nullptr;
    for (auto &r : g_transfer_repeats)
        if (r.source == source && r.destination == t.destination && r.width == t.width && r.height == t.height && r.bpp == t.bpp && !r.rows.empty()) slot = &r;
    if (slot == nullptr) {
        for (auto &r : g_transfer_repeats)
            if (r.rows.empty()) { slot = &r; break; }
        if (slot == nullptr) return;
        slot->source = source, slot->destination = t.destination, slot->width = t.width, slot->height = t.height, slot->bpp = t.bpp;
        slot->rows = t.rows;
        return;
    }
    if (slot->rows.size() == t.rows.size() && std::memcmp(slot->rows.data(), t.rows.data(), t.rows.size()) == 0) {
        ++slot->same;
    } else {
        ++slot->changed;
        for (std::size_t i = 0; i < std::min(slot->rows.size(), t.rows.size()); ++i) slot->changed_bytes += slot->rows[i] != t.rows[i];
        slot->rows = t.rows;
    }
}

// Transfer registers as of a TRXKICK (`regs` indexed by command).
Transfer snapshot_transfer_from(const psprecomp::GuestMemory &memory, const std::array<std::uint32_t, 256> &regs,
                                std::uint32_t data) {
    const auto c = [&regs](std::uint32_t index) { return regs[index] & 0x00FFFFFFu; };
    Transfer t;
    const std::uint32_t source = (c(0xB2u) & 0xFFFFF0u) | ((c(0xB3u) & 0xFF0000u) << 8u);
    const std::uint32_t source_stride = c(0xB3u) & 0x7F8u;
    t.destination = (c(0xB4u) & 0xFFFFF0u) | ((c(0xB5u) & 0xFF0000u) << 8u);
    t.destination_stride = c(0xB5u) & 0x7F8u;
    const std::uint32_t source_x = c(0xEBu) & 0x3FFu, source_y = (c(0xEBu) >> 10u) & 0x3FFu;
    t.destination_x = c(0xECu) & 0x3FFu;
    t.destination_y = (c(0xECu) >> 10u) & 0x3FFu;
    t.width = (c(0xEEu) & 0x3FFu) + 1u;
    t.height = ((c(0xEEu) >> 10u) & 0x3FFu) + 1u;
    t.bpp = (data & 1u) != 0u ? 4u : 2u;
    const std::uint32_t row_bytes = t.width * t.bpp;
    const double started = host_now_ms();
    // tex119: no zero fill (reserve, then rows appended), sceClibMemcpy on
    // the Vita (newlib's memcpy was ~4x slower), one copy when the rows are
    // contiguous.
    ++g_transfers;
    if ((t.destination & 0x0F000000u) != 0x04000000u) ++g_transfers_to_ram;
    const bool whole = source_stride * t.bpp == row_bytes && source_x == 0u;
    if (g_transfer_pool_on) {
        // gxm120: into a recycled buffer of the same size (no allocation, no fill).
        const std::size_t total = static_cast<std::size_t>(row_bytes) * t.height;
        std::vector<std::uint8_t> spare = g_transfer_pool.take(total);
        if (!spare.empty()) {
            bool ok = true;
            for (std::uint32_t y = 0; y < t.height && ok; y += whole ? t.height : 1u) {
                const std::uint32_t from = source + ((source_y + y) * source_stride + source_x) * t.bpp;
                const std::uint32_t bytes = whole ? row_bytes * t.height : row_bytes;
                const std::uint8_t *src = memory.raw_pointer(from, bytes);
                if (src == nullptr) { ok = false; break; }
#if defined(__vita__)
                sceClibMemcpy(spare.data() + static_cast<std::size_t>(y) * row_bytes, src, bytes);
#else
                std::memcpy(spare.data() + static_cast<std::size_t>(y) * row_bytes, src, bytes);
#endif
            }
            if (ok) {
                t.rows = std::move(spare);
                g_transfer_bytes += t.rows.size();
                g_transfer_ms += host_now_ms() - started;
                t.valid = true;
                if (g_transfer_repeat_probe) note_transfer_repeat(source + (source_y * source_stride + source_x) * t.bpp, t);
                return t;
            }
            // A source outside memory: the old path below (it reports the failure).
        }
    }
    t.rows.clear();
    t.rows.reserve(static_cast<std::size_t>(row_bytes) * t.height);
    for (std::uint32_t y = 0; y < t.height; y += whole ? t.height : 1u) {
        const std::uint32_t from = source + ((source_y + y) * source_stride + source_x) * t.bpp;
        const std::uint32_t bytes = whole ? row_bytes * t.height : row_bytes;
        const std::uint8_t *src = memory.raw_pointer(from, bytes);
        if (src == nullptr) { ++g_transfer_failures; t.rows.resize(static_cast<std::size_t>(row_bytes) * t.height); return t; }
        const std::size_t at = t.rows.size();
        t.rows.resize(at + bytes);  // reserved: no reallocation; the fill is overwritten below
#if defined(__vita__)
        sceClibMemcpy(t.rows.data() + at, src, bytes);
#else
        std::memcpy(t.rows.data() + at, src, bytes);
#endif
    }
    g_transfer_bytes += t.rows.size();
    g_transfer_ms += host_now_ms() - started;
    t.valid = true;
    return t;
}

Transfer snapshot_transfer(const psprecomp::GuestMemory &memory, std::uint32_t data) {
    return snapshot_transfer_from(memory, g_commands, data);
}

// gxm123: copies the game repeats. In a race on Silver Lake the game copies
// 64x64 pixels from the frame buffer (0x04000000) to a texture (0x04170000)
// twice a frame. Here the frame is drawn by the GPU: the guest's VRAM bytes
// only change through block transfers, so the copy brought the same 16 KiB
// each time (gxm122: 150 of 150 identical in a window), ~120 us each on
// core 0, then written again and its textures made stale on the decoder.
// A VRAM-to-VRAM transfer with the registers of the last one into the same
// place is left out whole when no transfer wrote into its source or its
// destination since, and 64 words of the source still read as they did (a
// write by the game's code). Followed in command order by the prepass on the
// emulation thread; a transfer the prepass did not see (taken later, on
// another thread) makes every entry start again.
// Vita no_transfer_skip.txt, PC PSPRECOMP_BURNOUT_TRANSFER_SKIP=0: off.
const bool g_transfer_skip_on = [] {
#if defined(__vita__)
    std::FILE *f = std::fopen("ux0:data/burnout/no_transfer_skip.txt", "rb");
    if (f != nullptr) std::fclose(f);
    return f == nullptr;
#else
    const char *v = std::getenv("PSPRECOMP_BURNOUT_TRANSFER_SKIP");
    return v == nullptr || v[0] != '0';
#endif
}();
std::atomic<std::uint32_t> g_transfers_unseen{0u};  // transfers copied outside the prepass
// gxm124: an entry says two rectangles of VRAM hold the same bytes (the
// second was copied from the first), with the bytes' hash and 64 of their
// words. The game's pattern on Silver Lake is a save and a restore: a corner
// of the frame buffer to 0x04170000, then back, on each of the two frame
// buffers in turn; none of the four copies changes a byte here.
struct TransferRect {
    std::uint32_t lo{}, stride{}, width{}, height{};  // bytes
    std::uint32_t hi() const { return lo + (height - 1u) * stride + width; }
    bool operator==(const TransferRect &o) const { return lo == o.lo && stride == o.stride && width == o.width && height == o.height; }
    bool overlaps(const TransferRect &o) const { return lo < o.hi() && o.lo < hi(); }
};
struct TransferTrack {
    TransferRect a, b;
    std::uint64_t hash{};
    std::array<std::uint32_t, 64> samples{};
    bool valid{};
};
struct TransferTracker {
    std::array<TransferTrack, 8> entries;
    std::uint32_t next{}, unseen{};
    std::uint64_t skipped{}, copied{}, checked{}, differing{}, same_bytes{};
} g_transfer_tracker;
bool g_transfer_skip_check = false;  // with the prepass probe: each repeat compared with its destination

struct TransferShape {
    std::uint32_t source{}, source_stride{}, source_x{}, source_y{}, destination{}, destination_stride{}, destination_x{}, destination_y{};
    std::uint32_t width{}, height{}, bpp{};
    TransferRect source_rect() const {
        return {(source + (source_y * source_stride + source_x) * bpp) & 0x0FFFFFFFu, source_stride * bpp, width * bpp, height};
    }
    TransferRect destination_rect() const {
        return {(destination + (destination_y * destination_stride + destination_x) * bpp) & 0x0FFFFFFFu, destination_stride * bpp, width * bpp, height};
    }
    bool trackable() const {
        const auto vram = [](std::uint32_t a) { return (a & 0x0F000000u) == 0x04000000u; };
        const TransferRect s = source_rect(), d = destination_rect();
        return vram(source) && vram(destination) && s.width >= 4u && s.stride >= s.width && d.stride >= d.width && !s.overlaps(d);
    }
};
TransferShape transfer_shape(const std::array<std::uint32_t, 256> &regs, std::uint32_t data) {
    const auto c = [&regs](std::uint32_t index) { return regs[index] & 0x00FFFFFFu; };
    TransferShape t;
    t.source = (c(0xB2u) & 0xFFFFF0u) | ((c(0xB3u) & 0xFF0000u) << 8u);
    t.source_stride = c(0xB3u) & 0x7F8u;
    t.destination = (c(0xB4u) & 0xFFFFF0u) | ((c(0xB5u) & 0xFF0000u) << 8u);
    t.destination_stride = c(0xB5u) & 0x7F8u;
    t.source_x = c(0xEBu) & 0x3FFu, t.source_y = (c(0xEBu) >> 10u) & 0x3FFu;
    t.destination_x = c(0xECu) & 0x3FFu, t.destination_y = (c(0xECu) >> 10u) & 0x3FFu;
    t.width = (c(0xEEu) & 0x3FFu) + 1u;
    t.height = ((c(0xEEu) >> 10u) & 0x3FFu) + 1u;
    t.bpp = (data & 1u) != 0u ? 4u : 2u;
    return t;
}
// 64 words spread over a rectangle's rows (the same places whatever its address); false when one is outside memory.
bool transfer_samples(const psprecomp::GuestMemory &memory, const TransferRect &r, std::array<std::uint32_t, 64> &out) {
    for (std::uint32_t i = 0; i < 64u; ++i) {
        const std::uint32_t y = (i * r.height) / 64u;
        const std::uint32_t x = ((i * 37u) % (r.width / 4u)) * 4u;
        const std::uint8_t *at = memory.raw_pointer(r.lo + y * r.stride + x, 4u);
        if (at == nullptr) return false;
        std::memcpy(&out[i], at, 4u);
    }
    return true;
}
void transfer_tracker_sync() {
    TransferTracker &tr = g_transfer_tracker;
    const std::uint32_t unseen = g_transfers_unseen.load(std::memory_order_relaxed);
    if (unseen != tr.unseen) {
        tr.unseen = unseen;
        for (auto &e : tr.entries) e.valid = false;
    }
}
// Prepass, emulation thread, in command order, before the copy. True: source
// and destination are known to hold the same bytes; nothing to copy.
bool transfer_repeats(const psprecomp::GuestMemory &memory, const TransferShape &shape) {
    if (!g_transfer_skip_on || !shape.trackable()) return false;
    transfer_tracker_sync();
    TransferTracker &tr = g_transfer_tracker;
    const TransferRect s = shape.source_rect(), d = shape.destination_rect();
    for (auto &e : tr.entries) {
        if (!e.valid || !((e.a == s && e.b == d) || (e.a == d && e.b == s))) continue;
        std::array<std::uint32_t, 64> samples{};
        if (!transfer_samples(memory, s, samples) || samples != e.samples) return false;  // written by the game's code since
        ++tr.skipped;
        if (g_transfer_skip_check) {
            // Control: every row of the source against what the destination holds
            // (the decoder may still owe it an earlier copy: a few at the start).
            bool equal = true;
            for (std::uint32_t y = 0; y < s.height && equal; ++y) {
                const std::uint8_t *x = memory.raw_pointer(s.lo + y * s.stride, s.width);
                const std::uint8_t *z = memory.raw_pointer(d.lo + y * d.stride, d.width);
                equal = x != nullptr && z != nullptr && std::memcmp(x, z, s.width) == 0;
            }
            ++tr.checked;
            if (!equal) ++tr.differing;
        }
        return true;
    }
    return false;
}
// After a real copy (its rows in hand). What it wrote ends the entries it
// touches, except those that say its destination already held these bytes.
// True in that case: the copy changes nothing and can be left out as well.
bool transfer_copied(const psprecomp::GuestMemory &memory, const TransferShape &shape, const std::vector<std::uint8_t> &rows) {
    if (!g_transfer_skip_on) return false;
    transfer_tracker_sync();
    TransferTracker &tr = g_transfer_tracker;
    ++tr.copied;
    const TransferRect s = shape.source_rect(), d = shape.destination_rect();
    const bool trackable = shape.trackable() && rows.size() == static_cast<std::size_t>(s.width) * s.height;
    std::uint64_t hash = 1469598103934665603ull;
    if (trackable)
        for (std::size_t i = 0; i + 4u <= rows.size(); i += 4u) {
            std::uint32_t word;
            std::memcpy(&word, rows.data() + i, 4u);
            hash = (hash ^ word) * 1099511628211ull;
        }
    bool already = false;
    for (auto &e : tr.entries) {
        if (!e.valid || !(e.a.overlaps(d) || e.b.overlaps(d))) continue;
        if (trackable && e.hash == hash && (e.a == d || e.b == d) && !(e.a.overlaps(d) && e.b.overlaps(d))) already = true;
        else e.valid = false;
    }
    std::array<std::uint32_t, 64> samples{};
    if (trackable && transfer_samples(memory, s, samples)) {
        TransferTrack *slot = nullptr;
        for (auto &e : tr.entries)
            if (!e.valid) { slot = &e; break; }
        if (slot == nullptr) slot = &tr.entries[tr.next++ % tr.entries.size()];
        slot->a = s, slot->b = d, slot->hash = hash, slot->samples = samples, slot->valid = true;
    }
    if (already) ++tr.same_bytes;
    return already;
}

// Transfers copied at sceGeListEnQueue (early_transfers), in kick order, with
// the registers they were taken with.
struct EarlyTransfer {
    std::array<std::uint32_t, 8> regs{};  // B2 B3 B4 B5 EB EC EE and the kick
    Transfer transfer;
};
SyncMutex g_early_mutex{"ge_early"};
std::deque<EarlyTransfer> g_early;
std::array<std::uint32_t, 256> g_early_regs{};  // emulation thread: TRX registers seen at the top level
std::uint64_t g_early_used{}, g_early_missed{};

constexpr std::array<std::uint32_t, 7> kTransferRegisters{0xB2u, 0xB3u, 0xB4u, 0xB5u, 0xEBu, 0xECu, 0xEEu};

std::array<std::uint32_t, 8> transfer_key(const std::array<std::uint32_t, 256> &regs, std::uint32_t kick) {
    std::array<std::uint32_t, 8> key{};
    for (std::size_t i = 0; i < kTransferRegisters.size(); ++i) key[i] = regs[kTransferRegisters[i]] & 0x00FFFFFFu;
    key[7] = kick & 0x00FFFFFFu;
    return key;
}

// The copy early_transfers made for this kick, if the registers agree.
// A kick the pre-pass did not see leaves the queue alone; copies the front end
// never reaches are dropped when a later one matches, and the queue is
// bounded (kEarlyMax): before gl-103f a copy that never matched blocked the
// head (only 4 entries were looked at) and every later copy piled up behind
// it, one texture copy per frame, until the heap ran out (std::bad_alloc
// after ~4 min of a race on US/C1_V1).
constexpr std::size_t kEarlyMax = 32u;
bool take_early_transfer(std::uint32_t data, Transfer &out) {
    const auto key = transfer_key(g_commands, data);
    std::lock_guard lock(g_early_mutex);
    for (std::size_t i = 0; i < g_early.size(); ++i) {
        if (g_early[i].regs != key) continue;
        out = std::move(g_early[i].transfer);
        g_early.erase(g_early.begin(), g_early.begin() + static_cast<std::ptrdiff_t>(i) + 1);
        ++g_early_used;
        return true;
    }
    ++g_early_missed;
    return false;
}

void apply_transfer(psprecomp::GuestMemory &memory, const Transfer &t) {
    if (!t.valid) return;
    const std::uint32_t row_bytes = t.width * t.bpp;
    for (std::uint32_t y = 0; y < t.height; ++y) {
        const std::uint32_t to = t.destination + ((t.destination_y + y) * t.destination_stride + t.destination_x) * t.bpp;
        std::uint8_t *dst = memory.raw_pointer(to, row_bytes);
        if (dst == nullptr) return;
        std::memcpy(dst, &t.rows[static_cast<std::size_t>(y) * row_bytes], row_bytes);
    }
}

void block_transfer(psprecomp::GuestMemory &memory, std::uint32_t data) {
    apply_transfer(memory, snapshot_transfer(memory, data));
}

// ---------------------------------------------------------------- GL worker
//
// The game submits a whole frame's display list at the flip and only peeks at
// the GE afterwards, so the frame can be drawn on another core while the
// emulation thread runs the next one. ge_scan still walks the list on the
// emulation thread (control flow, callbacks, block transfers); the worker gets
// a copy of the commands and owns the GL context. At most two frames queue up.

// A run of a cached sub-list (ge_cached_call), read by the worker from the
// cache's own immutable copy of the words instead of a copy per frame.
// Only the emulation thread may copy or drop these references: the Vita's
// libstdc++ counts them without atomics (__gthread_active_p() is false there,
// its weak __pthread_key_create is unresolved), so a reference dropped by the
// worker raced with the emulation thread and corrupted the heap (gl-53 crash
// in _malloc_r). The worker moves the runs back in g_returned_cached.
struct CachedRun {
    std::shared_ptr<const std::vector<std::uint32_t>> words;
    std::uint32_t first{}, count{}, base{}, offset{};
    std::uint32_t address{};  // guest address of words[first] (BJUMP targets)
};

struct Job {
    enum class Kind { Commands, Present, Capture } kind{};
    std::vector<std::array<std::uint32_t, 3>> commands;
    std::vector<CachedRun> cached;  // kCachedRun entries carry their index here
    // Runs of plain commands, copied whole: a commands entry {start, count,
    // kRun} with the run's guest address, base and offset in the three words before start.
    std::vector<std::uint32_t> words;
    std::vector<std::uint32_t> records;  // snapshot records of the runs' PRIM/LOAD_CLUT, in order
    std::vector<Transfer> transfers;  // TRXKICK entries carry their index here
    gl::Snapshot snapshot;  // PRIM/LOAD_CLUT entries carry their record offset here
    bool skip{};            // frame skipped: commands followed, nothing drawn
    std::uint32_t address{};
    std::uint64_t vblank{};
};

SyncMutex g_jobs_mutex{"ge_jobs"};
SyncCondition g_jobs_cv{"ge_jobs", g_jobs_mutex};
std::deque<Job> g_jobs;
std::atomic<bool> g_capture_requested{false};
// VRAM ranges the CPU wrote (sceMpegAvcCsc movie frames): the textures there
// are uploaded again. Guarded by g_jobs_mutex, drained by the worker.
std::vector<std::pair<std::uint32_t, std::uint32_t>> g_cpu_vram_writes;
std::size_t g_queued_command_jobs{};
bool g_worker_busy{};
bool g_worker_ready{};
bool g_worker_failed{};
std::string g_worker_error;
std::vector<std::array<std::uint32_t, 3>> g_pending;
std::vector<std::uint32_t> g_pending_words, g_pending_records;
// Buffers of finished command jobs, handed back by the worker so the next
// lists reuse warm memory instead of allocating (and freeing across cores).
struct SpareBuffers {
    std::vector<std::array<std::uint32_t, 3>> commands;
    std::vector<std::uint32_t> words, records;
    std::vector<Transfer> transfers;
};
std::vector<SpareBuffers> g_spares;  // under g_jobs_mutex
// Cached runs of finished jobs, moved (never copied or destroyed) by the
// worker; the emulation thread drops their references. Under g_jobs_mutex.
std::vector<std::vector<CachedRun>> g_returned_cached;
constexpr std::uint32_t kRun = UINT32_MAX - 1u;  // commands entry tag (offsets are multiples of 256)
constexpr std::uint32_t kCachedRun = UINT32_MAX - 2u;  // commands entry tag: {index in Job::cached, 0, kCachedRun}
std::vector<CachedRun> g_pending_cached;
std::vector<Transfer> g_pending_transfers;
gl::Snapshot g_pending_snapshot;
// Overlap: the worker draws frame N while the emulation runs frame N+1. The
// guest bytes each list reads are snapshotted at scan time for that, since the
// game rewrites them while it builds the next frame.
// PSPRECOMP_BURNOUT_GL_SYNC=1 waits for each list instead.
const bool g_async = std::getenv("PSPRECOMP_BURNOUT_GL_SYNC") == nullptr;
std::uint64_t g_flips{};
psprecomp::GuestMemory *g_memory{};

void capture_rgb(const std::vector<std::uint8_t> &rgb, std::uint64_t vblank) {
    char name[64];
    std::snprintf(name, sizeof(name), "frame_%06llu.png", static_cast<unsigned long long>(vblank));
    // 480x272, or the render resolution (480 * s / 8 by 272 * s / 8).
    std::uint32_t width = 480u, height = 272u;
    for (std::uint32_t s = 1u; s <= 32u; ++s)
        if (static_cast<std::size_t>(480u * s / 8u) * (272u * s / 8u) * 3u == rgb.size()) { width = 480u * s / 8u; height = 272u * s / 8u; }
    if (static_cast<std::size_t>(width) * height * 3u != rgb.size()) return;
    write_png(g_options.capture_dir / name, width, height, rgb);
    ++g_captures;
}


// Sampling thread: histogram of gl::phase every ~1 ms.
std::array<std::atomic<std::uint32_t>, 64> g_phase_samples{};  // gxm57: 32-63 in a car record

std::array<std::atomic<std::uint32_t>, 16> g_emulation_samples{};
std::array<std::atomic<std::uint32_t>, 16> g_gl_phase_samples{};  // gxm71

void sample_phases() {
    for (std::uint32_t tick = 1u;; ++tick) {
        ++g_phase_samples[((gl::phase & 31u) + gl::phase_car) & 63u];
        ++g_emulation_samples[gl::emulation_phase & 15u];
        ++g_gl_phase_samples[gl::gl_phase & 15u];
        if (tick % 250u == 0u) gl::flush_traces();
        host_sleep_ms(1.0);  // shares a core with the GL thread: keep the wakeups rare
    }
}

void trace_op_costs() {
    std::string line = "worker phases (% of samples):";
    std::uint32_t total = 0;
    for (auto &n : g_phase_samples) total += n.load();
    for (int i = 0; i < 64; ++i) {
        if (i >= 16 && g_phase_samples[i].load() == 0u) continue;
        char item[24];
        std::snprintf(item, sizeof(item), " %d:%.1f", i, total ? 100.0 * g_phase_samples[i].load() / total : 0.0);
        line += item;
        g_phase_samples[i] = 0u;
    }
    gl::trace(line.c_str());
    {
        std::string gl_line = "GL thread phases (% of samples; 0 other/waits, 1 draw entry, 2 probe, 3 bind/upload, 4 program+uniforms, 5 GXM draw, 6 track replay, 7 mesh draw, 8 GL path draw, 9 scratch copy):";
        std::uint32_t gl_total = 0;
        for (auto &n : g_gl_phase_samples) gl_total += n.load();
        for (int i = 0; i < 10; ++i) {
            char item[24];
            std::snprintf(item, sizeof(item), " %d:%.1f", i, gl_total ? 100.0 * g_gl_phase_samples[i].load() / gl_total : 0.0);
            gl_line += item;
            g_gl_phase_samples[i] = 0u;
        }
        for (int i = 10; i < 16; ++i) g_gl_phase_samples[i] = 0u;
        gl::trace(gl_line.c_str());
    }
    line = "emulation phases (% of samples):";
    total = 0;
    for (auto &n : g_emulation_samples) total += n.load();
    for (int i = 0; i < 8; ++i) {
        char item[24];
        std::snprintf(item, sizeof(item), " %d:%.1f", i, total ? 100.0 * g_emulation_samples[i].load() / total : 0.0);
        line += item;
        g_emulation_samples[i] = 0u;
    }
    gl::trace(line.c_str());
}

#if defined(_WIN32)
// PSPRECOMP_BURNOUT_PROFILE_WORKER=path samples the decode thread (PC).
std::unique_ptr<SamplingProfiler> g_worker_profiler;
std::atomic<bool> g_worker_profiling{true};
#endif

// Rendu natif étape 2 (2026-11-15), PERF builds: decode thread time in the
// cached static sub-lists' runs and in the other runs (a batch can flush in
// the next run: approximate split).
double g_worker_cached_run_ms{}, g_worker_plain_run_ms{}, g_worker_cached_flush_ms{};
std::uint64_t g_worker_cached_batches{};
std::uint64_t g_worker_cached_words{}, g_worker_plain_words{};
void worker_loop() {
#if !defined(__vita__)
    core_load::register_current_thread("decode");
#endif
#if defined(_WIN32)
    if (std::getenv("PSPRECOMP_BURNOUT_PROFILE_WORKER") != nullptr)
        g_worker_profiler = std::make_unique<SamplingProfiler>(g_worker_profiling);
#endif
    {
        std::string error;
        const bool ok = gl::initialize(error);
        std::lock_guard lock(g_jobs_mutex);
        g_worker_ready = true;
        g_worker_failed = !ok;
        g_worker_error = error;
        g_jobs_cv.notify_all();
        if (!ok) return;
    }
    std::vector<std::pair<std::uint32_t, std::uint32_t>> cpu_writes;
    for (;;) {
        Job job;
        const double waiting = host_now_ms();
        gl::phase = 12u;
        {
            std::unique_lock lock(g_jobs_mutex);
            g_jobs_cv.wait(lock, [] { return !g_jobs.empty(); });
            job = std::move(g_jobs.front());
            g_jobs.pop_front();
            g_worker_busy = true;
            cpu_writes.swap(g_cpu_vram_writes);
        }
        for (const auto &[address, size] : cpu_writes) gl::invalidate_textures(address, size);
        cpu_writes.clear();
        const double started = host_now_ms();
        gl::phase = 0u;
        switch (job.kind) {
        case Job::Kind::Commands: {
            gl::set_drawing(!job.skip);
            gl::set_record_count(job.records.size());
            std::size_t next_record = 0u;
            static std::vector<gl::StaticSegment> segments;
            // Whole calls for the native track sections (one PlayNative per call).
            const bool kGroupCalls = gl::native_track_grouping();
            for (std::size_t ci = 0; ci < job.commands.size(); ++ci) {
                const auto &c = job.commands[ci];
                if (c[2] == kCachedRun) {
                    // The consecutive runs of one sub-list call (same words).
                    segments.clear();
                    const CachedRun &first = job.cached[c[0]];
                    std::uint32_t words = 0u;
                    for (;;) {
                        const CachedRun &run = job.cached[job.commands[ci][0]];
                        segments.push_back({run.words->data() + run.first, run.count, run.base, run.offset, run.address});
                        words += run.count;
                        // One run at a time (0.0.83-tex12 test: a whole call per template
                        // replayed far less, its lit parts changing every frame).
                        if (!kGroupCalls || ci + 1u >= job.commands.size() || job.commands[ci + 1u][2] != kCachedRun ||
                            job.cached[job.commands[ci + 1u][0]].words.get() != first.words.get())
                            break;
                        ++ci;
                    }
#if defined(PERF_COUNTERS)
                    const double run_started = host_now_ms();
                    const double flush_before = gl::flush_total_ms();
                    const std::uint64_t batches_before = gl::flush_batches();
#endif
                    gl::ge_run_static(*g_memory, segments.data(), segments.size(), job.snapshot, job.records.data(), next_record);
#if defined(PERF_COUNTERS)
                    g_worker_cached_run_ms += host_now_ms() - run_started;
                    g_worker_cached_flush_ms += gl::flush_total_ms() - flush_before;
                    g_worker_cached_batches += gl::flush_batches() - batches_before;
                    g_worker_cached_words += words;
#endif
                    (void)words;
                    continue;
                }
                if (c[2] == kRun) {
                    const std::uint32_t *words = job.words.data() + c[0];
#if defined(PERF_COUNTERS)
                    const double run_started = host_now_ms();
#endif
                    gl::ge_run(*g_memory, words, c[1], words[-2], words[-1], words[-3], job.snapshot, job.records.data(), next_record);
#if defined(PERF_COUNTERS)
                    g_worker_plain_run_ms += host_now_ms() - run_started;
                    g_worker_plain_words += c[1];
#endif
                    continue;
                }
                // A TRXKICK carries the index of its snapshot instead of base/offset.
                const std::uint32_t op = c[0] >> 24u;
                const bool snapshot = c[2] == UINT32_MAX;
                if (snapshot && op == 0xEAu) {
                    const Transfer &transfer = job.transfers[c[1]];
                    if (!transfer.repeat) {  // gxm123: a repeat's bytes are already there, the textures still right
                        gl::phase = 13u;
                        apply_transfer(*g_memory, transfer);
                        const std::uint32_t first = transfer.destination +
                            (transfer.destination_y * transfer.destination_stride + transfer.destination_x) * transfer.bpp;
                        gl::invalidate_textures(first, (transfer.height - 1u) * transfer.destination_stride * transfer.bpp +
                                                           transfer.width * transfer.bpp);
                    }
                }
                gl::phase = 0u;
                if (snapshot && op != 0xEAu) gl::use_snapshot(&job.snapshot, c[1]);
                gl::ge_command(*g_memory, c[0], c[1], c[2]);
                if (snapshot) gl::use_snapshot(nullptr, 0u);
            }
            gl::end_culling();
            gl::end_list(std::move(job.snapshot));
            gl::account(host_now_ms() - started, started - waiting);
            break;
        }
        case Job::Kind::Present:
            gl::account(0.0, started - waiting);
            gl::set_drawing(!job.skip);
            gl::present(job.address);
            gl::set_drawing(true);
            if (gl::stats().frames % 300u == 0u) trace_op_costs();
            break;
        case Job::Kind::Capture: {
            const std::uint64_t vblank = job.vblank;
            gl::capture(job.address, [vblank](std::vector<std::uint8_t> &rgb) {
                if (!rgb.empty()) capture_rgb(rgb, vblank);
            });
            break;
        }
        }
        SpareBuffers spare;
        if (job.kind == Job::Kind::Commands) {
            spare.commands.swap(job.commands);
            spare.words.swap(job.words);
            spare.records.swap(job.records);
            spare.transfers.swap(job.transfers);
            spare.commands.clear();
            spare.words.clear();
            spare.records.clear();
            spare.transfers.clear();
        }
        std::lock_guard lock(g_jobs_mutex);
        if (!job.cached.empty()) g_returned_cached.push_back(std::move(job.cached));
        if (job.kind == Job::Kind::Commands && g_spares.size() < 4u) g_spares.push_back(std::move(spare));
        if (job.kind == Job::Kind::Commands) --g_queued_command_jobs;
        g_worker_busy = false;
        g_jobs_cv.notify_all();
    }
}

#if defined(__vita__)
int sampler_entry(SceSize, void *) {
    core_load::register_current_thread("sampler");
    sample_phases();
    return 0;
}

void *worker_entry(void *) {
    // Core 1: core 0 runs the emulation.
    const int affinity = sceKernelChangeThreadCpuAffinityMask(sceKernelGetThreadId(), SCE_KERNEL_CPU_MASK_USER_1);
    core_load::register_current_thread("decode");
    char line[96];
    std::snprintf(line, sizeof(line), "worker started (core 1 affinity 0x%x, priority %d)", affinity,
                  sceKernelGetThreadCurrentPriority());
    gl::trace(line);
    const double before = host_now_ms();
    for (int i = 0; i < 10000; ++i) host_now_ms();
    std::snprintf(line, sizeof(line), "clock read costs %.2f us", (host_now_ms() - before) / 10.0);
    gl::trace(line);
    // Cheaper clocks, if any (candidates for the per-slice accounting).
    volatile std::uint32_t sink = 0u;
    double mark = host_now_ms();
    for (int i = 0; i < 10000; ++i) sink = sink + sceKernelGetProcessTimeLow();
    const double process_low = (host_now_ms() - mark) / 10.0;
    mark = host_now_ms();
    for (int i = 0; i < 10000; ++i) sink = sink + sceKernelGetProcessTimeLowCore();
    const double process_low_core = (host_now_ms() - mark) / 10.0;
    mark = host_now_ms();
    for (int i = 0; i < 10000; ++i) sink = sink + static_cast<std::uint32_t>(sceKernelGetSystemTimeWide());
    const double system_wide = (host_now_ms() - mark) / 10.0;
    std::snprintf(line, sizeof(line), "clock costs (us): ProcessTimeLow %.2f, ProcessTimeLowCore %.2f, SystemTimeWide %.2f",
                  process_low, process_low_core, system_wide);
    gl::trace(line);
    worker_loop();
    return nullptr;
}
#endif

void start_worker() {
#if defined(__vita__)
    // A pthread, so the std::mutex/condition_variable handshakes work; the
    // shader compiler wants a large stack.
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    pthread_attr_setstacksize(&attributes, 4 * 1024 * 1024);
    pthread_t thread;
    const int result = pthread_create(&thread, &attributes, worker_entry, nullptr);
    pthread_attr_destroy(&attributes);
    if (result != 0) {
        std::lock_guard lock(g_jobs_mutex);
        g_worker_ready = g_worker_failed = true;
        g_worker_error = "pthread_create failed";
        return;
    }
    pthread_detach(thread);
    const SceUID sampler = sceKernelCreateThread("ge_gl_sampler", sampler_entry, 0x100000F0, 0x4000, 0,  // gxm72: above the GL thread on core 2, or it samples it only when idle
                                                 SCE_KERNEL_CPU_MASK_USER_2, nullptr);
    if (sampler >= 0) sceKernelStartThread(sampler, 0, nullptr);
#else
    std::thread(worker_loop).detach();
    std::thread(sample_phases).detach();
#endif
}

// Commands that cannot change what the worker draws are not queued: control
// flow (ge_scan follows it), BASE/OFFSET (folded into each entry's base and
// offset) and state commands repeating the value last sent.
std::array<std::uint32_t, 256> g_last_forwarded{};
std::array<bool, 256> g_forwarded_once{};

bool forwarded(std::uint32_t op, std::uint32_t word) {
    switch (op) {
    case 0x00u: case 0x03u: case 0x08u: case 0x0Au: case 0x0Bu: case 0x0Eu: case 0x0Fu: case 0x10u: case 0x13u: case 0x14u:
        return false;
    // Actions, addresses and matrix uploads (a repeated select still resets
    // the cursor) always go.
    case 0x01u: case 0x02u: case 0x04u: case 0x0Cu: case 0x2Au: case 0x2Bu: case 0x3Au: case 0x3Bu: case 0x3Cu:
    case 0x3Du: case 0x3Eu: case 0x3Fu: case 0x40u: case 0x41u: case 0xC4u: case 0xEAu:
        return true;
    default:
        if (g_forwarded_once[op] && g_last_forwarded[op] == word) return false;
        g_forwarded_once[op] = true;
        g_last_forwarded[op] = word;
        return true;
    }
}

double g_emulation_wait_ms{};  // emulation thread blocked on the worker
bool g_skip_frame{};             // the frame being built is not drawn (frame_skip)
std::uint64_t g_skipped_frames{};
// skip_when_behind: lists turned into skipped ones because two were already
// queued (instead of the game waiting for the renderer), and the skipped
// frames in a row so far.
std::uint64_t g_behind_skips{};
std::uint32_t g_skips_in_a_row{};
double g_scan_ms{};            // emulation thread walking display lists
// Inside it (Vita trace): cached sub-lists forwarded, lists handed to the
// worker (with the wait for room), and the guest bytes snapshotted.
double g_cached_ms{}, g_submit_ms{};
std::uint64_t g_snapshot_vertex_bytes{}, g_snapshot_record_bytes{}, g_forwarded_words{};
std::uint32_t g_scans{};       // ge_scan calls (list submissions and stall updates)

} // namespace

std::size_t early_queue_size() {
    std::lock_guard lock(g_early_mutex);
    return g_early.size();
}

void request_capture(bool trace_draws) {
    g_capture_requested = true;
    // (The next frame's draws in the log too, for the pad's diagnostic
    // screenshot; remote screenshots skip it: hundreds of lines written to
    // the memory card stalled the game for seconds, 2026-11-14.)
    if (trace_draws) gl::trace_next_frame();
}

void cpu_wrote_vram(std::uint32_t address, std::uint32_t size) {
    std::lock_guard lock(g_jobs_mutex);
    g_cpu_vram_writes.emplace_back(address & 0x0FFFFFFFu, size);
}

namespace {

void push_job(Job job) {
    std::unique_lock lock(g_jobs_mutex);
    if (job.kind == Job::Kind::Commands) {
        const double started = host_now_ms();
        const std::uint32_t outer = gl::emulation_phase;
        gl::emulation_phase = 7u;
        // Renderer behind: rather than slowing the game down, the rest of
        // this frame is followed without drawing (the screen keeps the last
        // one).
        if (!job.skip && g_options.frame_skip && g_options.skip_when_behind && g_queued_command_jobs >= 2u) {
            job.skip = true;
            if (!g_skip_frame) ++g_behind_skips;
            g_skip_frame = true;
        }
        // A skipped frame costs the worker little: no need to wait for it.
        // Three lists in flight: the worker's uneven frames (skinning, new
        // textures) are absorbed instead of stopping the game.
        // tex117 (measure): ux0:data/burnout/jobs4.txt, one list more in
        // flight (the GE front end waited ~0.8 ms a flip here, core 0 behind it).
        static const std::uint32_t extra = [] {
#if defined(__vita__)
            std::FILE *f = std::fopen("ux0:data/burnout/jobs4.txt", "rb");
            if (f != nullptr) std::fclose(f);
            return f != nullptr ? 1u : 0u;
#else
            return std::getenv("PSPRECOMP_BURNOUT_JOBS4") != nullptr ? 1u : 0u;
#endif
        }();
        const std::uint32_t room = (job.skip ? 4u : 3u) + extra;
        g_jobs_cv.wait(lock, [room] { return g_queued_command_jobs < room; });
        gl::emulation_phase = outer;
        g_emulation_wait_ms += host_now_ms() - started;
        ++g_queued_command_jobs;
    }
    g_jobs.push_back(std::move(job));
    g_jobs_cv.notify_all();
}

void submit_pending() {
    if (g_pending.empty()) return;
    const double submit_started = host_now_ms();
    g_snapshot_vertex_bytes += g_pending_snapshot.vertices.size();
    g_snapshot_record_bytes += g_pending_snapshot.records.size();
    g_forwarded_words += g_pending_words.size();
    Job job;
    job.kind = Job::Kind::Commands;
    job.skip = g_skip_frame;
    job.commands.swap(g_pending);
    job.cached.swap(g_pending_cached);
    job.transfers.swap(g_pending_transfers);
    job.words.swap(g_pending_words);
    job.records.swap(g_pending_records);
    std::vector<std::vector<CachedRun>> returned;
    {
        std::lock_guard lock(g_jobs_mutex);
        returned.swap(g_returned_cached);
        if (!g_spares.empty()) {
            SpareBuffers &spare = g_spares.back();
            g_pending.swap(spare.commands);
            g_pending_words.swap(spare.words);
            g_pending_records.swap(spare.records);
            g_pending_transfers.swap(spare.transfers);
            g_spares.pop_back();
        }
    }
    // Here, on the emulation thread, the finished jobs' references go.
    for (auto &runs : returned) {
        runs.clear();
        if (g_pending_cached.capacity() < runs.capacity()) g_pending_cached.swap(runs);
    }
    returned.clear();
    g_pending.reserve(job.commands.size());
    g_pending_words.reserve(job.words.size());
    g_pending_records.reserve(job.records.size());
    job.snapshot.records.swap(g_pending_snapshot.records);
    job.snapshot.vertices.swap(g_pending_snapshot.vertices);
    // Room for the next list without regrowing.
    g_pending_snapshot.records.reserve(job.snapshot.records.size());
    g_pending_snapshot.vertices.reserve(job.snapshot.vertices.size());
    push_job(std::move(job));
    g_submit_ms += host_now_ms() - submit_started;
    if (!g_async) {
        // Without snapshots the GL thread reads guest memory: let it finish too.
        std::unique_lock lock(g_jobs_mutex);
        g_jobs_cv.wait(lock, [] { return g_jobs.empty() && !g_worker_busy; });
        lock.unlock();
        gl::finish();
    }
}

void drain_worker() {
    submit_pending();
    std::unique_lock lock(g_jobs_mutex);
    g_jobs_cv.wait(lock, [] { return g_jobs.empty() && !g_worker_busy; });
    lock.unlock();
    gl::finish();
}

} // namespace

void configure(const Options &options) {
    g_options = options;
    g_commands.fill(0u);
#if defined(BURNOUT_GE_SOFTWARE)
    vcs::reset_ge_transform_state(g_transform);
#else
    g_options.backend = Backend::OpenGL;
#endif
    if (g_options.enabled && g_options.backend == Backend::OpenGL) {
        gl::set_render_scale(g_options.render_scale);
        gl::set_offscreen_1x(g_options.offscreen_1x);
        gl::set_shader_cache(g_options.shader_cache_dir.string());
        gl::set_cached_memory(g_options.cached_gpu_memory);
        gl::set_variant_list(g_options.variant_list.string());
        start_worker();
        std::unique_lock lock(g_jobs_mutex);
        g_jobs_cv.wait(lock, [] { return g_worker_ready; });
        if (g_worker_failed) {
            std::cerr << "[render] OpenGL unavailable: " << g_worker_error << "\n";
            g_options.enabled = false;
        }
    }
    if (g_options.enabled && !g_options.capture_vblanks.empty())
        std::filesystem::create_directories(g_options.capture_dir);
}

bool active() noexcept { return g_options.enabled; }

void account_scan(double ms) noexcept {
    g_scan_ms += ms;
    ++g_scans;
}

void finish() {
    if (g_options.enabled && g_options.backend == Backend::OpenGL) drain_worker();
#if defined(_WIN32)
    if (g_worker_profiler) {
        g_worker_profiling = false;
        g_worker_profiler->write_report(std::getenv("PSPRECOMP_BURNOUT_PROFILE_WORKER"));
    }
#endif
}

namespace {

// One command on its way to the GL worker (emulation thread).
void forward_command(psprecomp::GuestMemory &memory, std::uint32_t word, std::uint32_t base, std::uint32_t offset) {
    const std::uint32_t op = word >> 24u;
    const std::uint32_t data = word & 0x00FFFFFFu;
    g_commands[op] = word;
    if (op == 0xEAu) {
        gl::emulation_phase = 6u;
        Transfer transfer;
        if (!take_early_transfer(data, transfer)) {
            transfer = snapshot_transfer(memory, data);
            g_transfers_unseen.fetch_add(1u, std::memory_order_relaxed);  // gxm123: the prepass's entries start again
        }
        if ((transfer.destination & 0x0F000000u) == 0x04000000u) {
            // Into VRAM, which only the GE reads: replay in command order.
            g_pending.push_back({word, static_cast<std::uint32_t>(g_pending_transfers.size()), UINT32_MAX});
            g_pending_transfers.push_back(std::move(transfer));
            return;
        }
        apply_transfer(memory, transfer);  // guest RAM: stays synchronous
    }
    if (!forwarded(op, word)) return;
    if (g_async) {
        // The worker may draw this list while the game builds the next one.
        const std::uint32_t record = gl::snapshot_command(memory, word, base, offset, g_pending_snapshot);
        if (record != UINT32_MAX) {
            g_pending.push_back({word, record, UINT32_MAX});
            return;
        }
    }
    g_pending.push_back({word, base, offset});
    if (op == 0x0Cu) submit_pending();  // END: hand the list to the worker
}

} // namespace

namespace {

// Starts loading the cache line at `address` (no effect on the result).
inline void prefetch_line(const void *address) {
#if defined(_MSC_VER)
    _mm_prefetch(static_cast<const char *>(address), _MM_HINT_T0);
#else
    __builtin_prefetch(address);
#endif
}

enum class ForwardKind : std::uint8_t { Plain, Pointer, Snapshot, Transfer, Control, Nop };
// How the emulation thread treats each opcode inside a run: snapshot pointer
// and PRIM/LOAD_CLUT commands, TRXKICK, and the control flow that ends a run
// (as ge_scan's ge_is_control).
constexpr std::array<ForwardKind, 256> kForwardKind = [] {
    std::array<ForwardKind, 256> kinds{};
    for (const std::uint32_t op : {0x01u, 0x02u, 0x12u, 0xB0u, 0xB1u}) kinds[op] = ForwardKind::Pointer;
    for (const std::uint32_t op : {0x04u, 0xC4u}) kinds[op] = ForwardKind::Snapshot;
    kinds[0xEAu] = ForwardKind::Transfer;
    kinds[0x00u] = ForwardKind::Nop;  // gxm75: a frame packet entry's NOP
    for (const std::uint32_t op : {0x08u, 0x0Au, 0x0Bu, 0x0Cu, 0x0Eu, 0x0Fu, 0x10u, 0x13u, 0x14u})
        kinds[op] = ForwardKind::Control;
    return kinds;
}();

// The run goes to the worker as one block (it ignores repeated state
// itself); only the commands snapshots and transfers need are looked at.
// With `stop_at_control`, the run ends at the first control command
// (ge_plain_commands); returns the commands taken.
std::uint32_t forward_run(psprecomp::GuestMemory &memory, const std::uint8_t *words, std::uint32_t count,
                          std::uint32_t base, std::uint32_t offset, bool stop_at_control, std::uint32_t pc) {
    std::uint32_t start = 0u;
    const auto emit_run = [&](std::uint32_t end) {
        if (end == start) return;
        g_pending_words.push_back(pc != 0u ? pc + start * 4u : 0u);  // the run's guest address (0: unknown)
        g_pending_words.push_back(base);
        g_pending_words.push_back(offset);
        const auto at = static_cast<std::uint32_t>(g_pending_words.size());
        const auto *first = reinterpret_cast<const std::uint32_t *>(words) + start;  // guest words are 4-byte aligned
        g_pending_words.insert(g_pending_words.end(), first, first + (end - start));
        g_pending.push_back({at, end - start, kRun});
    };
    const auto *list = reinterpret_cast<const std::uint32_t *>(words);
    std::uint32_t i = 0u;
    for (; i < count; ++i) {
        if ((i & 7u) == 0u) prefetch_line(list + i + 64u);  // long runs: stream ahead
        const std::uint32_t word = list[i];
        const std::uint32_t op = word >> 24u;
        const ForwardKind kind = kForwardKind[op];
        if (kind == ForwardKind::Plain) {
            g_commands[op] = word;
            continue;
        }
        if (kind == ForwardKind::Nop) {
            g_commands[op] = word;
            if ((word & 0x00F00000u) == packet::kTag) {
                if (packet::Entry *entry = packet::find(word)) {
                    // gxm75: the entry's commands in the NOP's place, with
                    // its vertices at 0x0B000000 + offset.
                    emit_run(i);
                    // gxm109: the list's vertex type back after an entry that drew in its own.
                    for (std::size_t k = entry->words.size() > 4u ? entry->words.size() - 4u : 0u; k < entry->words.size(); ++k)
                        if (entry->words[k] == packet::kRestoreVtype) {
                            static std::uint64_t odd = 0u;
                            if ((g_commands[0x12u] & 0x00FFFFFFu) != 0x800102u && odd++ < 8u)
                                std::fprintf(stderr, "[packet] gxm109: the list's vertex type before a batched entry is %08X\n", g_commands[0x12u]);
                            entry->words[k] = (g_commands[0x12u] >> 24u) == 0x12u ? g_commands[0x12u] : 0u;
                        }
                    gl::g_packet_vertices = entry->vertices.data();
                    gl::g_packet_vertex_bytes = static_cast<std::uint32_t>(entry->vertices.size());
                    forward_run(memory, reinterpret_cast<const std::uint8_t *>(entry->words.data()),
                                static_cast<std::uint32_t>(entry->words.size()), packet::kVertexBase, 0u, false, 0u);
                    gl::g_packet_vertices = nullptr;
                    gl::g_packet_vertex_bytes = 0u;
                    packet::release(*entry);
                    start = i + 1u;
                }
            }
            continue;
        }
        if (kind == ForwardKind::Control && stop_at_control) break;
        g_commands[op] = word;
        if (kind == ForwardKind::Pointer) {
            const std::uint32_t data = word & 0x00FFFFFFu;
            switch (op) {
            case 0x01u: gl::g_scan.vertex_address = ((base | data) + offset) & 0x0FFFFFFFu; break;
            case 0x02u: gl::g_scan.index_address = ((base | data) + offset) & 0x0FFFFFFFu; break;
            case 0x12u: gl::g_scan.vtype = data; break;
            case 0xB0u: gl::g_scan.clut_low = data; break;
            default: gl::g_scan.clut_high = data; break;
            }
        } else if (kind == ForwardKind::Snapshot) {
            const std::uint32_t record = gl::snapshot_command(memory, word, base, offset, g_pending_snapshot);
            if (record != UINT32_MAX) g_pending_records.push_back(record);
            gl::emulation_phase = 2u;
        } else if (kind == ForwardKind::Transfer) {
            emit_run(i);
            forward_command(memory, word, base, offset);
            start = i + 1u;
        }
    }
    emit_run(i);
    gl::emulation_phase = 1u;
    return i;
}

// ------------------------------------------------------- cached sub-lists
//
// Most of a frame's commands are in sub-lists the top level CALLs (models),
// and most of those are the same words every frame, called in the same
// state. A sub-list already seen with the same words and the same entry
// state is forwarded from a copy made the first time, with the snapshot
// records it needed then, instead of being walked command by command. Only
// leaf sub-lists qualify: no control flow but BASE/OFFSET and the final RET,
// no SIGNAL/FINISH, no transfer, and nothing drawn from outside the static
// range, so what they forward depends only on their words and entry state.

struct CallKey {
    std::uint32_t target{}, base{}, offset{};
    gl::SnapshotState entry{};
    bool operator==(const CallKey &other) const noexcept {
        return target == other.target && base == other.base && offset == other.offset && entry.vtype == other.entry.vtype &&
               entry.vertex_address == other.entry.vertex_address && entry.index_address == other.entry.index_address &&
               entry.clut_low == other.entry.clut_low && entry.clut_high == other.entry.clut_high;
    }
};
struct CallKeyHash {
    std::size_t operator()(const CallKey &k) const noexcept {
        std::uint64_t h = (static_cast<std::uint64_t>(k.target) << 32u) ^ k.base ^ (k.offset * 0x9E3779B1u);
        for (const std::uint32_t v : {k.entry.vtype, k.entry.vertex_address, k.entry.index_address, k.entry.clut_low, k.entry.clut_high})
            h = (h ^ v) * 0x100000001B3ull;
        return static_cast<std::size_t>(h ^ (h >> 29u));
    }
};
// A stretch of the sub-list forwarded with one base and offset.
struct CallSegment {
    std::uint32_t base{}, offset{}, first{}, count{};
};
struct CachedCall {
    bool cacheable{};
    std::uint32_t changes{};                 // times the words were found changed
    // Every word up to the RET (excluded), as in memory. Never changed once
    // built (a rewrite makes a new one): queued jobs may still read it.
    std::shared_ptr<const std::vector<std::uint32_t>> words;
    std::vector<CallSegment> segments;       // the plain words among them
    std::vector<std::uint8_t> records;       // snapshot records the words needed
    std::vector<std::uint32_t> record_offsets;
    gl::SnapshotState exit{};                // pointer state after the RET
    std::uint32_t exit_base{}, exit_offset{};
    std::uint64_t used{};                    // last flip it was looked up
    std::uint32_t target{};                  // its guest address
};
std::unordered_map<CallKey, CachedCall, CallKeyHash> g_calls;
std::uint64_t g_call_hits{}, g_call_walked{}, g_call_hit_words{};
// Bytes held by g_calls. gl-104: with only an entry count bound (32768), the
// cache kept every sub-list ever seen with its vertex records; on the long
// tracks new ones keep coming (~200 per 10 s, ~12 KiB each) and the heap ran
// out after ~5 min (bad_alloc). Now bounded in bytes, least recently used
// entries going first.
std::size_t g_call_bytes{};
std::uint64_t g_call_evicted{};
constexpr std::size_t kCallBudget = 8u << 20u;
constexpr std::size_t kCallMax = 4096u;

std::size_t call_bytes(const CachedCall &call) noexcept {
    return 96u + (call.words != nullptr ? call.words->capacity() * 4u : 0u) + call.segments.capacity() * sizeof(CallSegment) +
           call.records.capacity() + call.record_offsets.capacity() * 4u;
}

// Drops the entries not looked up for a while; everything if that is not
// enough (queued jobs keep the words they use through their shared_ptr).
void evict_calls() {
    const std::size_t before = g_calls.size();
    for (std::uint64_t idle : {600u, 120u, 8u}) {
        for (auto it = g_calls.begin(); it != g_calls.end();) {
            if (it->second.used + idle < g_flips) {
                g_call_bytes -= std::min(g_call_bytes, call_bytes(it->second));
                it = g_calls.erase(it);
            } else {
                ++it;
            }
        }
        if (g_call_bytes <= kCallBudget / 2u && g_calls.size() <= kCallMax / 2u) break;
    }
    if (g_call_bytes > kCallBudget * 3u / 4u || g_calls.size() > kCallMax * 3u / 4u) {
        g_calls.clear();
        g_call_bytes = 0u;
    }
    g_call_evicted += before - g_calls.size();
}

// memcmp(...) == 0 for the sub-list check: both sides are usually cold (the
// sub-lists are scattered), so the lines a few iterations ahead are fetched
// while these compare, and a difference is only looked for every 8 words.
bool same_words(const std::uint8_t *live_bytes, const std::uint32_t *copy, std::uint32_t count) noexcept {
    const auto *live = reinterpret_cast<const std::uint32_t *>(live_bytes);  // guest words are 4-byte aligned
    for (std::uint32_t at = 0u; at < count && at < 32u; at += 8u) {
        prefetch_line(live + at);
        prefetch_line(copy + at);
    }
    std::uint32_t i = 0u;
    for (; i + 8u <= count; i += 8u) {
        prefetch_line(live + i + 32u);
        prefetch_line(copy + i + 32u);
        std::uint32_t diff = 0u;
        for (std::uint32_t j = 0u; j < 8u; ++j) diff |= live[i + j] ^ copy[i + j];
        if (diff != 0u) return false;
    }
    std::uint32_t diff = 0u;
    for (; i < count; ++i) diff |= live[i] ^ copy[i];
    return diff == 0u;
}

bool static_range(std::uint32_t address) noexcept { return address >= 0x08800000u && address < 0x09C00000u; }

void forget_words(CachedCall &call) {
    call.words.reset();
    call.segments = {};
    call.records = {};
    call.record_offsets = {};
}

// Walks the sub-list at `target` as ge_scan and forward_run would, into
// `call`, from the current pointer state. False when it does not qualify (the
// caller then walks it as usual); the pointer state is left as it was.
bool classify_call(const psprecomp::GuestMemory &memory, std::uint32_t target, std::uint32_t base, std::uint32_t offset,
                   CachedCall &call) {
    constexpr std::uint32_t kMaxWords = 8192u;
    forget_words(call);
    std::vector<std::uint32_t> words;
    const gl::SnapshotState saved = gl::g_scan;
    gl::Snapshot snapshot;
    bool ok = false;
    std::uint32_t segment_start = 0u;
    const auto close_segment = [&](std::uint32_t end) {
        // The plain words since the last control word, at the base and
        // offset they were read with.
        if (end > segment_start) call.segments.push_back({base, offset, segment_start, end - segment_start});
    };
    for (std::uint32_t i = 0; i < kMaxWords; ++i) {
        const std::uint32_t pc = target + i * 4u;
        const std::uint8_t *at = memory.raw_pointer(pc, 4u);
        if (at == nullptr) break;
        std::uint32_t word;
        std::memcpy(&word, at, 4u);
        const std::uint32_t op = word >> 24u;
        const std::uint32_t data = word & 0x00FFFFFFu;
        if (op == 0x0Bu) {  // RET
            close_segment(i);
            ok = true;
            break;
        }
        bool fail = false;
        bool control = false;
        switch (op) {
        case 0x10u: control = true; close_segment(i); base = (data << 8u) & 0x0F000000u; break;  // BASE
        case 0x13u: control = true; close_segment(i); offset = data << 8u; break;                // OFFSET_ADDR
        case 0x14u: control = true; close_segment(i); offset = pc; break;                        // ORIGIN_ADDR
        case 0x08u: case 0x0Au: case 0x0Cu: case 0x0Eu: case 0x0Fu:  // JUMP CALL END SIGNAL FINISH
        case 0xB2u: case 0xB3u: case 0xB4u: case 0xB5u: case 0xEAu: case 0xEBu: case 0xECu: case 0xEDu: case 0xEEu:
            fail = true;
            break;
        case 0x04u: {
            const bool indexed = ((gl::g_scan.vtype >> 11u) & 3u) != 0u;
            fail = !static_range(gl::g_scan.vertex_address) || (indexed && !static_range(gl::g_scan.index_address));
            break;
        }
        case 0xC4u: {
            const std::uint32_t clut = (gl::g_scan.clut_low & 0xFFFFF0u) | ((gl::g_scan.clut_high << 8u) & 0x0F000000u);
            fail = !static_range(clut);
            break;
        }
        default: break;
        }
        if (fail) {
            static int reported = 0;
            if (std::getenv("PSPRECOMP_BURNOUT_CALL_DEBUG") != nullptr && reported++ < 40)
                std::fprintf(stderr, "[calls] %08X fails at word %u op %02X vtype %06x vaddr %08x\n", target, i, op,
                             gl::g_scan.vtype, gl::g_scan.vertex_address);
            break;
        }
        words.push_back(word);
        if (control) {
            segment_start = i + 1u;
            continue;
        }
        if (kForwardKind[op] == ForwardKind::Pointer || kForwardKind[op] == ForwardKind::Snapshot) {
            const std::uint32_t record = gl::snapshot_command(memory, word, base, offset, snapshot);
            if (record != UINT32_MAX) call.record_offsets.push_back(record);
            if (!snapshot.vertices.empty()) break;  // vertices copied: not static after all
        }
    }
    ok = ok && snapshot.vertices.empty() && !words.empty();
    if (ok) call.words = std::make_shared<const std::vector<std::uint32_t>>(std::move(words));
    call.exit = gl::g_scan;
    call.exit_base = base;
    call.exit_offset = offset;
    gl::g_scan = saved;
    call.records.swap(snapshot.records);
    call.cacheable = ok;
    if (!ok) forget_words(call);
    return ok;
}

// What walking the sub-list would have forwarded, from the copy.
void forward_cached(const CachedCall &call) {
    gl::g_scan = call.exit;
    for (const CallSegment &segment : call.segments) {
        g_pending.push_back({static_cast<std::uint32_t>(g_pending_cached.size()), 0u, kCachedRun});
        g_pending_cached.push_back({call.words, segment.first, segment.count, segment.base, segment.offset,
                                    call.target + segment.first * 4u});
    }
    const auto first = static_cast<std::uint32_t>(g_pending_snapshot.records.size());
    g_pending_snapshot.records.insert(g_pending_snapshot.records.end(), call.records.begin(), call.records.end());
    for (const std::uint32_t record : call.record_offsets) g_pending_records.push_back(first + record);
}

} // namespace

bool ge_cached_call(const psprecomp::GuestMemory &memory, std::uint32_t target, std::uint32_t &base, std::uint32_t &offset,
                    std::uint32_t stall) {
    if (!g_options.enabled || g_options.backend != Backend::OpenGL || !g_async || !g_options.cache_sublists) return false;
    target &= 0x0FFFFFFCu;
    if (!static_range(target)) return false;
    // Each entry state of each sub-list is a key: bounded in bytes and count.
    if (g_call_bytes > kCallBudget || g_calls.size() > kCallMax) evict_calls();
    auto [it, inserted] = g_calls.try_emplace(CallKey{target, base, offset, gl::g_scan});
    CachedCall &call = it->second;
    call.used = g_flips;
    call.target = target;
    if (inserted) g_call_bytes += call_bytes(call);
    if (!inserted && !call.cacheable) return false;
    const auto bytes = static_cast<std::uint32_t>(call.words != nullptr ? call.words->size() * 4u : 0u);
    // A stall address inside the sub-list: the GE stops there, walk it.
    const std::uint32_t stop = stall & 0x0FFFFFFFu;
    if (stall != 0u && stop >= target && stop <= target + std::max<std::uint32_t>(bytes, 8192u * 4u) + 4u) return false;
    if (!inserted) {
        const std::uint8_t *live = memory.raw_pointer(target, bytes + 4u);
        std::uint32_t ret = 0u;
        if (live != nullptr) std::memcpy(&ret, live + bytes, 4u);
        const double started = host_now_ms();
        if (live != nullptr && (ret >> 24u) == 0x0Bu && same_words(live, call.words->data(), bytes / 4u)) {
            forward_cached(call);
            g_cached_ms += host_now_ms() - started;
            base = call.exit_base;
            offset = call.exit_offset;
            ++g_call_hits;
            g_call_hit_words += call.words->size();
            return true;
        }
        // Rewritten: a sub-list the game rebuilds is not worth caching.
        if (++call.changes > 4u) {
            g_call_bytes -= std::min(g_call_bytes, call_bytes(call));
            call.cacheable = false;
            forget_words(call);
            g_call_bytes += call_bytes(call);
            return false;
        }
    }
    ++g_call_walked;
    g_call_bytes -= std::min(g_call_bytes, call_bytes(call));
    const bool classified = classify_call(memory, target, base, offset, call);
    g_call_bytes += call_bytes(call);
    if (!classified) return false;
    forward_cached(call);
    base = call.exit_base;
    offset = call.exit_offset;
    return true;
}

namespace {
// gxm39: the opcodes the walk acts on; every other word is skipped in runs.
constexpr std::array<bool, 256> kWalkStops = [] {
    std::array<bool, 256> t{};
    for (const std::uint32_t op : {0x08u, 0x0Bu, 0x0Cu, 0x10u, 0x01u, 0x02u, 0x13u, 0x14u, 0xB2u, 0xB3u, 0xB4u, 0xB5u,
                                   0xEBu, 0xECu, 0xEEu, 0xEAu, 0x0Au, 0x12u})
        t[op] = true;
    return t;
}();
// gxm49: while the vertex pointer is in a large data block, the draws too
// (their exact extents); elsewhere the walk skips them as before.
constexpr std::array<bool, 256> kWalkStopsDraw = [] {
    std::array<bool, 256> t = kWalkStops;
    for (const std::uint32_t op : {0x04u, 0x05u, 0x06u}) t[op] = true;
    return t;
}();
constexpr std::uint32_t kLargeBlock = 32768u;
// gxm46: bytes of one vertex of this VTYPE (weights, texcoord, colour,
// normal, position, each aligned to its size; times the morph count).
std::uint32_t walk_vertex_stride(std::uint32_t vtype) {
    static constexpr std::uint32_t tc_s[4]{0, 1, 2, 4}, col_s[8]{0, 0, 0, 0, 2, 2, 2, 4}, n_s[4]{0, 1, 2, 4};
    const std::uint32_t tc = vtype & 3u, col = (vtype >> 2u) & 7u, nrm = (vtype >> 5u) & 3u, pos = (vtype >> 7u) & 3u;
    const std::uint32_t weight = (vtype >> 9u) & 3u;
    const std::uint32_t weights = weight != 0u ? ((vtype >> 14u) & 7u) + 1u : 0u;
    const std::uint32_t morphs = ((vtype >> 18u) & 7u) + 1u;
    std::uint32_t offset = 0u, alignment = 1u;
    const auto place = [&](std::uint32_t size, std::uint32_t n) {
        offset = (offset + size - 1u) & ~(size - 1u);
        offset += size * n;
        alignment = std::max(alignment, size);
    };
    if (weights != 0u) place(n_s[weight], weights);
    if (tc != 0u) place(tc_s[tc], 2u);
    if (col >= 4u) place(col_s[col], 1u);
    if (nrm != 0u) place(n_s[nrm], 3u);
    place(std::max<std::uint32_t>(n_s[pos], 1u), 3u);
    return ((offset + alignment - 1u) & ~(alignment - 1u)) * morphs;
}

// gxm46: the used part of a data block ends where its last draw's vertices
// (or indices) end, not at its last pointer plus a margin. Indexed vertices
// and patches keep the margin. Vita no_exact_holes.txt off; PC
// PSPRECOMP_BURNOUT_EXACT_HOLES=0 off.
const bool g_exact_holes = [] {
#if defined(__vita__)
    std::FILE *f = std::fopen("ux0:data/burnout/no_exact_holes.txt", "rb");
    if (f != nullptr) std::fclose(f);
    return f == nullptr;
#else
    const char *v = std::getenv("PSPRECOMP_BURNOUT_EXACT_HOLES");
    return v == nullptr || v[0] != '0';
#endif
}();

// gxm119 (measure, Vita prepass_probe.txt, PC PSPRECOMP_BURNOUT_PREPASS_PROBE=1):
// what the prepass on core 0 is made of: words skipped by the fast run,
// words acted on, block transfers snapshotted (and their time), the part
// after the walk (publishing, holes).
const bool g_prepass_probe = [] {
#if defined(__vita__)
    std::FILE *f = std::fopen("ux0:data/burnout/prepass_probe.txt", "rb");
    if (f != nullptr) std::fclose(f);
    return f != nullptr;
#else
    return std::getenv("PSPRECOMP_BURNOUT_PREPASS_PROBE") != nullptr;
#endif
}();
struct PrepassProbe {
    std::uint64_t lists{}, skipped_words{}, acted_words{}, runs{}, transfers{}, transfer_bytes{}, tracked_draws{}, blocks{}, holes{};
    double walk_ms{}, transfer_ms{}, tail_ms{}, again_ms{}, again8_ms{}, bare8_ms{}, clock_ms{};
} g_prepass;
bool g_prepass_again = false;  // gxm120: the probe's second walk (no snapshot, nothing published)

bool early_transfers_walk(const psprecomp::GuestMemory &memory, std::uint32_t pc, std::uint32_t stall, std::uint32_t base,
                          std::uint32_t offset, std::uint32_t *end, std::uint8_t *copy, std::size_t capacity, bool *copied,
                          std::vector<std::uint32_t> *holes, std::uint32_t margin, bool fast, bool publish) {
    const bool probe = g_prepass_probe && publish;
    g_transfer_repeat_probe = g_prepass_probe;
    g_transfer_skip_check = g_prepass_probe;
    const double probe_started = probe ? host_now_ms() : 0.0;
    double probe_transfer_ms = 0.0;
    if (end != nullptr) *end = 0u;
    if (holes != nullptr) holes->clear();
    // tex116: data blocks jumped over ([from, to)) and the vertex/index
    // pointers seen (into them).
    static std::vector<std::uint32_t> blocks, pointers;
    blocks.clear();
    pointers.clear();
    // gxm46: the draw registers the exact extents need.
    const bool exact = holes != nullptr && g_exact_holes;
    // A VADDR/IADDR is held (pending) until a draw uses it: an exact draw
    // gives its extent (draws), anything else makes it a pointer kept with
    // the margin, as before gxm46.
    std::uint32_t vtype = 0u, vaddr = 0u, iaddr = 0u;
    bool vtype_known = false, vaddr_known = false, iaddr_known = false, v_pending = false, i_pending = false;
    static std::vector<std::pair<std::uint32_t, std::uint32_t>> draws;  // [start, end) of each exact draw
    draws.clear();
    // Research (PC, PSPRECOMP_BURNOUT_LIST_REPORT=N): every N-th list, its
    // words by kind and its data blocks with the draws into them. Vita
    // (gxm82) list_report.txt: every list looked at, printed only when its
    // copy keeps 96 KiB or more (40 lists at most).
    static const unsigned list_report = [] {
#if defined(__vita__)
        std::FILE *f = std::fopen("ux0:data/burnout/list_report.txt", "rb");
        if (f != nullptr) std::fclose(f);
        return f != nullptr ? 1u : 0u;
#else
        const char *v = std::getenv("PSPRECOMP_BURNOUT_LIST_REPORT");
        return v != nullptr ? static_cast<unsigned>(std::atoi(v)) : 0u;
#endif
    }();
    static unsigned report_lists = 0u;
    const bool report = list_report != 0u && holes != nullptr && (++report_lists % list_report) == 0u;
    static std::uint32_t op_counts[256];
    static std::uint64_t skipped_words;
    static std::vector<std::array<std::uint32_t, 3>> draw_info;  // vaddr start, vtype, prim word
    if (report) std::memset(op_counts, 0, sizeof(op_counts)), skipped_words = 0u, draw_info.clear();
    const auto release = [&] {
        if (v_pending) pointers.push_back(vaddr);
        if (i_pending) pointers.push_back(iaddr);
        v_pending = i_pending = false;
    };
    // gxm49: draws are followed only while the vertex pointer is in a large
    // block (the only ones a margin wastes much of).
    bool tracking = false;
    const bool *stops = kWalkStops.data();
    static std::vector<std::pair<std::uint32_t, std::uint32_t>> large;
    large.clear();
    const auto in_large = [&](std::uint32_t a) {
        for (std::size_t k = large.size(); k-- > 0u && large.size() - k <= 4u;)
            if (a >= large[k].first && a < large[k].second) return true;
        return false;
    };
    const auto stop_tracking = [&] {
        release();
        tracking = false;
        vaddr_known = iaddr_known = false;
        stops = kWalkStops.data();
    };
    if (copied != nullptr) *copied = false;
    if (!g_options.enabled || g_options.backend != Backend::OpenGL) return false;
    const std::uint32_t lo = pc & 0x0FFFFFFCu;
    std::uint32_t hi = lo;
    bool contiguous = true;
    constexpr std::uint32_t kLimit = 1u << 20u;
    std::vector<EarlyTransfer> found;
    bool covered = false;  // reached END, and every transfer goes to VRAM
    bool to_ram = false;
    // tex114: [lo, filled) of the buffer is in `copy`.
    std::uint32_t filled = lo;
    bool copy_ok = copy != nullptr;
    const auto copy_upto = [&](std::uint32_t to) {
        if (to <= filled) return true;
        if (to < lo || to - lo > capacity) return false;
        const std::uint8_t *from = memory.raw_pointer(filled, to - filled);
        if (from == nullptr) return false;
#if defined(__vita__)
        sceClibMemcpy(copy + (filled - lo), from, to - filled);
#else
        std::memcpy(copy + (filled - lo), from, to - filled);
#endif
        filled = to;
        return true;
    };
    // tex118: words read through a 16 KiB window of host memory (a
    // raw_pointer call per word made the walk ~90 ns a word on the Vita).
    const std::uint8_t *window = nullptr;
    std::uint32_t window_lo = 1u, window_hi = 0u;
    for (std::uint32_t count = 0; count < kLimit; ++count) {
        pc &= 0x0FFFFFFCu;
        if (stall != 0u && pc == (stall & 0x0FFFFFFFu)) break;
        if (pc < window_lo || pc + 4u > window_hi) {
            window = memory.raw_pointer(pc, 16384u);
            window_lo = pc;
            window_hi = window != nullptr ? pc + 16384u : pc + 4u;
            if (window == nullptr) window = memory.raw_pointer(pc, 4u);
        }
        const std::uint8_t *at = window != nullptr ? window + (pc - window_lo) : nullptr;
        if (at == nullptr) break;
        if (fast && !stops[at[3]]) {
            // A run of words the walk does not act on (nearly all of a list):
            // to the next one it acts on, the window's end or the stall.
            std::uint32_t limit = window_hi;
            const std::uint32_t stop = stall & 0x0FFFFFFFu;
            if (stall != 0u && stop > pc && stop < limit) limit = stop;
            std::uint32_t next = pc;
            const std::uint8_t *q = at;
            while (next + 4u <= limit && !stops[q[3]]) {
#if defined(__GNUC__)
                if ((next & 63u) == 0u && next + 512u + 4u <= window_hi) __builtin_prefetch(q + 512);
#endif
                q += 4;
                next += 4u;
            }
            const std::uint32_t words = (next - pc) / 4u;
            if (report) skipped_words += words;
            if (probe) g_prepass.skipped_words += words, ++g_prepass.runs;
            if (pc < lo || next - 4u >= lo + (1u << 20u)) contiguous = false;
            if (copy_ok && next - 4u >= filled + 4096u && !copy_upto(next - 4u)) copy_ok = false;
            hi = std::max(hi, next);
            pc = next;
            count += words - 1u;  // the loop's ++count adds the last
            continue;
        }
        // tex120: the next lines asked for ahead (the words were just written
        // by the game: cold in the cache; the A9 prefetches little itself).
#if defined(__GNUC__)
        if ((pc & 63u) == 0u && pc + 512u + 4u <= window_hi) __builtin_prefetch(at + 512);
#endif
        std::uint32_t word;
        std::memcpy(&word, at, 4u);
        const std::uint32_t op = word >> 24u;
        const std::uint32_t data = word & 0x00FFFFFFu;
        if (report) {
            ++op_counts[op];
            if (op == 0x04u) draw_info.push_back({vaddr, vtype, word});
        }
        if (probe) ++g_prepass.acted_words;
        if (pc < lo || pc >= lo + (1u << 20u)) contiguous = false;
        // tex114b: copied in 4 KiB blocks right behind the walk (still in
        // the cache; word by word cost 2.9 ms against 0.7 + 2.0).
        if (copy_ok && pc >= filled + 4096u && !copy_upto(pc)) copy_ok = false;
        hi = std::max(hi, pc + 4u);
        pc += 4u;
        switch (op) {
        case 0x08u:  // JUMP
            if (holes != nullptr && (((base | data) + offset) & 0x0FFFFFFCu) > pc) {
                const std::uint32_t to = ((base | data) + offset) & 0x0FFFFFFCu;
                blocks.push_back(pc), blocks.push_back(to);
                if (exact && to - pc >= kLargeBlock) large.emplace_back(pc, to);
            }
            pc = (base | data) + offset;
            // The data it jumps over (vertices kept in the list) with the rest.
            if (copy_ok && (pc & 0x0FFFFFFCu) > filled && !copy_upto(pc & 0x0FFFFFFCu)) copy_ok = false;
            continue;
        case 0x0Bu: case 0x0Cu: covered = true; count = kLimit; continue;  // RET at the top level, END
        case 0x10u: base = (data << 8u) & 0x0F000000u; continue;
        case 0x01u: case 0x02u:  // VADDR, IADDR
        {
            const std::uint32_t address = ((base | data) + offset) & 0x0FFFFFFFu;
            if (exact && op == 0x01u && !tracking && in_large(address)) {
                // Into a large block: the draws from here are followed (the
                // vertex type is followed everywhere).
                tracking = true;
                stops = kWalkStopsDraw.data();
            } else if (exact && op == 0x01u && tracking && !in_large(address)) {
                stop_tracking();
            }
            if (tracking) {
                if (op == 0x01u) {
                    if (v_pending) pointers.push_back(vaddr);
                    vaddr = address;
                    vaddr_known = v_pending = true;
                } else {
                    if (i_pending) pointers.push_back(iaddr);
                    iaddr = address;
                    iaddr_known = i_pending = true;
                }
            } else if (holes != nullptr) {
                pointers.push_back(address);
            }
            continue;
        }
        case 0x12u: if (exact) vtype = data, vtype_known = true; continue;
        case 0x0Au: {  // CALL
            if (!exact) continue;
            // A sub-list in a data block keeps the margin after its start;
            // the draw registers are unknown after it.
            pointers.push_back(((base | data) + offset) & 0x0FFFFFFCu);
            if (tracking) stop_tracking();
            vtype_known = false;
            continue;
        }
        case 0x04u:  // PRIM: its vertices (or indices) end here
            if (tracking) {
                const std::uint32_t count = data & 0xFFFFu;
                const std::uint32_t index = (vtype >> 11u) & 3u;
                if (!vtype_known || !vaddr_known || (index != 0u && !iaddr_known)) {
                    // State left by a sub-list: no exact extent (the addresses are unknown after it).
                    release();
                    vaddr_known = iaddr_known = false;
                } else if (index == 0u) {
                    const std::uint32_t start = vaddr;
                    vaddr += count * walk_vertex_stride(vtype);
                    draws.emplace_back(start, vaddr);
                    v_pending = false;
                } else {
                    const std::uint32_t start = iaddr;
                    iaddr += count * (index == 3u ? 4u : index);
                    draws.emplace_back(start, iaddr);
                    i_pending = false;
                    // the vertices it indexes: their extent is not known here (the margin)
                    pointers.push_back(vaddr);
                    v_pending = false;
                }
            }
            continue;
        case 0x05u: case 0x06u:  // BEZIER, SPLINE: the margin
            if (tracking) {
                pointers.push_back(vaddr);
                pointers.push_back(iaddr);
                v_pending = i_pending = false;
            }
            continue;
        case 0x13u: offset = data << 8u; continue;
        case 0x14u: offset = pc - 4u; continue;
        case 0xB2u: case 0xB3u: case 0xB4u: case 0xB5u: case 0xEBu: case 0xECu: case 0xEEu:
            g_early_regs[op] = word;
            continue;
        case 0xEAu: {
            EarlyTransfer early;
            const double transfer_started = probe ? host_now_ms() : 0.0;
            if (g_prepass_again) continue;
            early.regs = transfer_key(g_early_regs, data);
            {
                const TransferShape shape = transfer_shape(g_early_regs, data);
                bool repeat = publish && transfer_repeats(memory, shape);
                if (!repeat) {
                    early.transfer = snapshot_transfer_from(memory, g_early_regs, data);
                    // gxm124: bytes its destination already holds: left out as well.
                    if (publish && early.transfer.valid && transfer_copied(memory, shape, early.transfer.rows)) repeat = true;
                }
                if (repeat) {
                    // gxm123: only its place is kept (no rows; the decoder does nothing with it).
                    early.transfer = Transfer{};
                    early.transfer.destination = shape.destination, early.transfer.destination_stride = shape.destination_stride;
                    early.transfer.destination_x = shape.destination_x, early.transfer.destination_y = shape.destination_y;
                    early.transfer.width = shape.width, early.transfer.height = shape.height, early.transfer.bpp = shape.bpp;
                    early.transfer.repeat = true;
                }
            }
            if (probe) probe_transfer_ms += host_now_ms() - transfer_started, ++g_prepass.transfers;
            // A copy into RAM may feed a later transfer: its source is only
            // right once the front end has done the first.
            if ((early.transfer.destination & 0x0F000000u) != 0x04000000u) to_ram = true;
            found.push_back(std::move(early));
            continue;
        }
        default: continue;  // CALL: sub-lists hold no transfers
        }
    }
    const double probe_walked = probe ? host_now_ms() : 0.0;
    if (publish && !found.empty()) {
        std::lock_guard lock(g_early_mutex);
        for (EarlyTransfer &early : found) g_early.push_back(std::move(early));
        while (g_early.size() > kEarlyMax) g_early.pop_front();
    }
    if (exact) release();
    if (end != nullptr && covered && contiguous) *end = hi;
    if (holes != nullptr && covered && contiguous && !blocks.empty()) {
        // Each block's used part: up to its last pointer plus the margin
        // (the game fills its data blocks from the start).
        std::sort(pointers.begin(), pointers.end());
        if (exact) std::sort(draws.begin(), draws.end());
        // gxm75: the particle block holds nothing while the particles go to
        // the frame packet: left out whole when nothing points into it.

        for (std::size_t k = 0; k + 1u < blocks.size(); k += 2u) {
            const std::uint32_t from = blocks[k], to = blocks[k + 1u];
            const auto it = std::lower_bound(pointers.begin(), pointers.end(), to);
            std::uint32_t used = from;
            const bool pointed = it != pointers.begin() && *(it - 1) >= from;
            if (pointed) used = *(it - 1);
            std::uint32_t keep = used + margin < used ? to : std::min(to, (used + margin + 63u) & ~63u);
            if (exact) {
                // gxm46: the margin only after the block's last pointer; the
                // exact draws in it up to their furthest end.
                std::uint32_t furthest = from;
                bool drawn = false;
                // draws sorted by start: only this block's
                for (auto d = std::lower_bound(draws.begin(), draws.end(), std::make_pair(from, 0u)); d != draws.end() && d->first < to; ++d)
                    furthest = std::max(furthest, d->second), drawn = true;
                if (!pointed && drawn) keep = from;  // a block nothing points into keeps the margin (as before)
                keep = std::max(keep, std::min(to, (furthest + 63u) & ~63u));
            }
            if (!pointed && packet::empty_pool(from) &&
                (!exact || std::lower_bound(draws.begin(), draws.end(), std::make_pair(from, 0u)) == draws.end() ||
                 std::lower_bound(draws.begin(), draws.end(), std::make_pair(from, 0u))->first >= to))
                keep = from;
            // gxm46: holes of 4 KiB or more only (a few bytes saved are not worth
            // the window reads of the walk that cross them).
            if (keep < to && (!exact || to - keep >= 4096u)) holes->push_back(keep), holes->push_back(to);
        }
        // Ascending (blocks come in walk order; JUMPs go forward).
        bool sorted = true;
        for (std::size_t k = 2; k < holes->size(); k += 2u) sorted = sorted && (*holes)[k] >= (*holes)[k - 1u];
        if (!sorted) holes->clear();
    }
    bool report_now = report;
#if defined(__vita__)
    if (report_now) {
        static unsigned printed = 0u;
        std::uint32_t total = hi - lo;
        if (holes != nullptr)
            for (std::size_t h = 0; h + 1u < holes->size(); h += 2u) total -= (*holes)[h + 1u] - (*holes)[h];
        // gxm83: the race frame's lists only (the two 1 MiB buffers at 0x08400000).
        report_now = total >= (96u << 10u) && printed < 40u && lo >= 0x08400000u && lo < 0x08600000u;
        if (report_now) ++printed;
    }
#endif
    if (report_now) {
        std::fprintf(stderr, "[listrep] list %u: %08X..%08X, %llu words skipped fast, stops:", report_lists, lo, hi,
                     static_cast<unsigned long long>(skipped_words));
        for (unsigned o = 0; o < 256u; ++o)
            if (op_counts[o] != 0u) std::fprintf(stderr, " %02X:%u", o, op_counts[o]);
        std::fprintf(stderr, "\n");
        for (std::size_t k = 0; k + 1u < blocks.size(); k += 2u) {
            const std::uint32_t from = blocks[k], to = blocks[k + 1u];
            if (to - from < 2048u) continue;
            std::uint32_t kept = to - from;
            for (std::size_t h = 0; h + 1u < holes->size(); h += 2u)
                if ((*holes)[h] >= from && (*holes)[h + 1u] <= to) kept -= (*holes)[h + 1u] - (*holes)[h];
            unsigned n = 0u, verts = 0u;
            std::uint32_t vt = 0u, prim = 0u;
            for (const auto &d : draw_info)
                if (d[0] >= from && d[0] < to) { if (n++ == 0u) vt = d[1], prim = d[2]; verts += d[2] & 0xFFFFu; }
            std::fprintf(stderr, "[listrep]   block %08X size %u kept %u: %u draws (%u vertices), first vtype %06X prim %08X\n", from,
                         to - from, kept, n, verts, vt, prim);
        }
    }
    if (copy_ok && covered && contiguous && !copy_upto(hi)) copy_ok = false;
    if (copied != nullptr) *copied = copy_ok && covered && contiguous && filled == hi;
    if (probe) {
        const double now = host_now_ms();
        ++g_prepass.lists;
        g_prepass.walk_ms += probe_walked - probe_started - probe_transfer_ms;
        g_prepass.transfer_ms += probe_transfer_ms;
        g_prepass.tail_ms += now - probe_walked;
        g_prepass.tracked_draws += draws.size();
        g_prepass.blocks += blocks.size() / 2u;
        if (holes != nullptr) g_prepass.holes += holes->size() / 2u;
    }
    return covered && !to_ram;
}

// gxm39: the fast walk on by default (Vita no_fast_walk.txt off; PC
// PSPRECOMP_BURNOUT_FAST_WALK=0 off). PC PSPRECOMP_BURNOUT_WALK_CHECK=1: each
// list walked both ways, the results compared.
const bool g_fast_walk = [] {
#if defined(__vita__)
    std::FILE *f = std::fopen("ux0:data/burnout/no_fast_walk.txt", "rb");
    if (f != nullptr) std::fclose(f);
    return f == nullptr;
#else
    const char *v = std::getenv("PSPRECOMP_BURNOUT_FAST_WALK");
    return v == nullptr || v[0] != '0';
#endif
}();
#if !defined(__vita__)
const bool g_walk_check = std::getenv("PSPRECOMP_BURNOUT_WALK_CHECK") != nullptr;
#else
constexpr bool g_walk_check = false;
#endif
} // namespace

std::string prepass_probe_report() {
    if (!g_prepass_probe || g_prepass.lists == 0u) return {};
    char line[520];
    const double n = static_cast<double>(g_prepass.lists);
    std::snprintf(line, sizeof(line),
                  "; prepass a list: walk %.3f ms (again, cached: %.3f; one of eight more %.3f, without blocks and pointers %.3f, one clock read %.4f; %.0f words skipped in %.0f runs, %.0f acted on), transfers %.3f ms (%.1f; buffers reused %llu, fresh %llu), after the walk %.3f ms (%.1f tracked draws, %.1f blocks, %.1f holes)",
                  g_prepass.walk_ms / n, g_prepass.again_ms / n, g_prepass.again8_ms / n, g_prepass.bare8_ms / n, g_prepass.clock_ms / n, g_prepass.skipped_words / n, g_prepass.runs / n, g_prepass.acted_words / n, g_prepass.transfer_ms / n,
                  g_prepass.transfers / n, static_cast<unsigned long long>(g_transfer_pool.reused), static_cast<unsigned long long>(g_transfer_pool.fresh), g_prepass.tail_ms / n, g_prepass.tracked_draws / n, g_prepass.blocks / n, g_prepass.holes / n);
    g_prepass = {};
    std::string out = line;
    std::snprintf(line, sizeof(line), "; gxm124 transfers left out as repeats %llu, copied %llu (%llu of them the same bytes), repeats checked %llu, differing from their destination %llu (in all)",
                  static_cast<unsigned long long>(g_transfer_tracker.skipped), static_cast<unsigned long long>(g_transfer_tracker.copied),
                  static_cast<unsigned long long>(g_transfer_tracker.same_bytes),
                  static_cast<unsigned long long>(g_transfer_tracker.checked), static_cast<unsigned long long>(g_transfer_tracker.differing));
    out += line;
    for (auto &r : g_transfer_repeats) {
        if (r.rows.empty() || r.same + r.changed == 0u) continue;
        std::snprintf(line, sizeof(line), "; transfer %08X -> %08X %ux%u x%u: same %llu, changed %llu (%llu bytes)", static_cast<unsigned>(r.source),
                      static_cast<unsigned>(r.destination), static_cast<unsigned>(r.width), static_cast<unsigned>(r.height), static_cast<unsigned>(r.bpp),
                      static_cast<unsigned long long>(r.same), static_cast<unsigned long long>(r.changed), static_cast<unsigned long long>(r.changed_bytes));
        out += line;
        r.same = r.changed = r.changed_bytes = 0u;
    }
    return out;
}

bool early_transfers(const psprecomp::GuestMemory &memory, std::uint32_t pc, std::uint32_t stall, std::uint32_t base,
                     std::uint32_t offset, std::uint32_t *end, std::uint8_t *copy, std::size_t capacity, bool *copied,
                     std::vector<std::uint32_t> *holes, std::uint32_t margin) {
    if (g_walk_check && copy == nullptr) {
        // The slow walk first (not published), then the fast one; compared.
        std::uint32_t end_slow = 0u;
        std::vector<std::uint32_t> holes_slow;
        const bool slow = early_transfers_walk(memory, pc, stall, base, offset, &end_slow, nullptr, 0u, nullptr,
                                               holes != nullptr ? &holes_slow : nullptr, margin, false, false);
        const bool quick = early_transfers_walk(memory, pc, stall, base, offset, end, copy, capacity, copied, holes, margin, true, true);
        static std::uint64_t lists = 0u, mismatches = 0u;
        ++lists;
        const bool same = slow == quick && (end == nullptr || end_slow == *end) && (holes == nullptr || holes_slow == *holes);
        if (!same && ++mismatches <= 20u)
            std::fprintf(stderr, "[walk] list %llu: slow %d end %08X holes %zu, fast %d end %08X holes %zu\n",
                         static_cast<unsigned long long>(lists), slow ? 1 : 0, end_slow, holes_slow.size(), quick ? 1 : 0,
                         end != nullptr ? *end : 0u, holes != nullptr ? holes->size() : 0u);
        if ((lists & (lists - 1u)) == 0u && lists >= 64u)
            std::fprintf(stderr, "[walk] %llu lists walked both ways, %llu mismatches\n", static_cast<unsigned long long>(lists),
                         static_cast<unsigned long long>(mismatches));
        return quick;
    }
    const bool result = early_transfers_walk(memory, pc, stall, base, offset, end, copy, capacity, copied, holes, margin, g_fast_walk, true);
    // (gxm120-121 walked each list 17 more times here to tell cache from computing: it is computing,
    // ~0.3 us a word acted on; the extra walks made the menus drop the scripts' presses and are gone.)
    return result;
}

void ge_commands(psprecomp::GuestMemory &memory, const std::uint8_t *words, std::uint32_t count, std::uint32_t base,
                 std::uint32_t offset) {
    if (!g_options.enabled || g_options.backend != Backend::OpenGL) return;
    g_memory = &memory;
    gl::emulation_phase = 2u;
    if (!g_async) {
        for (std::uint32_t i = 0; i < count; ++i) {
            std::uint32_t word;
            std::memcpy(&word, words + i * 4u, 4u);
            forward_command(memory, word, base, offset);
        }
        gl::emulation_phase = 1u;
        return;
    }
    forward_run(memory, words, count, base, offset, false, 0u);
}

std::uint32_t ge_plain_commands(psprecomp::GuestMemory &memory, const std::uint8_t *words, std::uint32_t span,
                                std::uint32_t base, std::uint32_t offset, std::uint32_t pc) {
    if (g_options.enabled && g_options.backend == Backend::OpenGL && g_async) {
        g_memory = &memory;
        gl::emulation_phase = 2u;
        return forward_run(memory, words, span, base, offset, true, pc);
    }
    std::uint32_t plain = 0u;
    while (plain < span && kForwardKind[words[plain * 4u + 3u]] != ForwardKind::Control) ++plain;
    if (plain != 0u) ge_commands(memory, words, plain, base, offset);
    return plain;
}

void ge_command(psprecomp::GuestMemory &memory, std::uint32_t pc, std::uint32_t word, std::uint32_t base,
                std::uint32_t offset) {
    (void)pc;
    if (!g_options.enabled) return;
    const std::uint32_t op = word >> 24u;
    const std::uint32_t data = word & 0x00FFFFFFu;
    g_commands[op] = word;
    if (g_options.backend == Backend::OpenGL) {
        g_memory = &memory;
        gl::emulation_phase = 2u;
        forward_command(memory, word, base, offset);
        gl::emulation_phase = 1u;
        return;
    }
#if defined(BURNOUT_GE_SOFTWARE)
    if (op >= 0x2Au && op <= 0x41u) vcs::update_ge_transform_state(g_transform, op, data);
    const auto address = [&]() { return ((base | data) + offset) & 0x0FFFFFFFu; };
    switch (op) {
    case 0xC4u:                                        // LOAD_CLUT
        g_clut_loaded_from = (g_commands[0xB0u] & 0x00FFFFF0u) | ((g_commands[0xB1u] << 8u) & 0x0F000000u);
        g_clut_load_word = data;
        break;
    case 0xEAu: block_transfer(memory, data); break;  // TRXKICK
    case 0x01u: g_vertex_address = address(); break;  // VADDR
    case 0x02u: g_index_address = address(); break;   // IADDR
    case 0x03u: {                                      // BBOX: only advances the vertex pointer here
        vcs::GeBoundingBoxResult result{};
        std::string error;
        if (vcs::test_ge_bounding_box(memory, g_commands, g_transform, g_vertex_address, g_index_address,
                                      data & 0xFFFFu, result, error)) {
            g_vertex_address = result.next_vertex_address;
            g_index_address = result.next_index_address;
        }
        break;
    }
    case 0x04u: {                                      // PRIM
        // Bring-up knob: PSPRECOMP_BURNOUT_SKIP_TEXTURE=addr skips textured draws
        // sampling that address.
        static const std::uint32_t skip_texture = [] {
            const char *env = std::getenv("PSPRECOMP_BURNOUT_SKIP_TEXTURE");
            return env != nullptr ? static_cast<std::uint32_t>(std::stoul(env, nullptr, 16)) : 0u;
        }();
        if (skip_texture != 0u && (g_commands[0x1Eu] & 1u) != 0u &&
            ((g_commands[0xA0u] & 0xFFFFF0u) | ((g_commands[0xA8u] << 8u) & 0x0F000000u)) == skip_texture)
            break;
        const auto started = std::chrono::steady_clock::now();
        vcs::GeRenderStats stats{};
        std::string error;
        ++g_primitives;
        const std::uint64_t vblank = vblank_count();
        const bool trace = vblank >= g_options.trace_from && vblank <= g_options.trace_to;
        const std::uint32_t draw_vertex_address = g_vertex_address;
        // Bring-up knob: PSPRECOMP_BURNOUT_MASK=c1,c2 renders with those GE
        // command registers cleared (e.g. 1f disables fog).
        static const std::vector<std::uint32_t> masked = [] {
            std::vector<std::uint32_t> list;
            if (const char *env = std::getenv("PSPRECOMP_BURNOUT_MASK")) {
                std::istringstream items(env);
                for (std::string item; std::getline(items, item, ',');) list.push_back(std::stoul(item, nullptr, 16));
            }
            return list;
        }();
        std::array<std::uint32_t, 8> saved{};
        for (std::size_t i = 0; i < masked.size() && i < saved.size(); ++i) {
            saved[i] = g_commands[masked[i]];
            g_commands[masked[i]] &= 0xFF000000u;
        }
        if (vcs::render_ge_primitive(memory, g_commands, g_transform, g_vertex_address, g_index_address, data, stats,
                                     error, 1u, 0u, 0u, 0u, trace)) {
            g_vertex_address = stats.next_vertex_address;
            g_index_address = stats.next_index_address;
        } else if (g_failures++ == 0u) {
            g_first_error = error;
        }
        for (std::size_t i = 0; i < masked.size() && i < saved.size(); ++i) g_commands[masked[i]] = saved[i];
        if (trace) {
            const auto c = [&](std::uint32_t index) { return g_commands[index] & 0x00FFFFFFu; };
            std::fprintf(stderr,
                         "[draw] vb=%llu prim=%u n=%u vtype=%06x vaddr=%08x tex=%u fmt=%u taddr=%08x clut=%08x loaded=%08x/%02x cfmt=%06x tfunc=%06x "
                         "light=%u blend=%u/%06x fix=%06x/%06x atest=%u/%06x ztest=%u/%06x zw=%u fog=%u mat=%06x amb=%06x "
                         "fb=%06x map=%06x shade=%06x tsize=%06x tmode=%06x uv=%06x,%06x,%06x,%06x wrap=%06x tflt=%06x tested=%llu written=%llu tris=%llu culled=%llu scr=[%.0f,%.0f:%.0f,%.0f]\n",
                         static_cast<unsigned long long>(vblank), (data >> 16u) & 7u, data & 0xFFFFu, c(0x12u),
                         draw_vertex_address, c(0x1Eu) & 1u, c(0xC3u) & 0xFu, (c(0xA0u) & 0xFFFFF0u) | ((c(0xA8u) << 8u) & 0x0F000000u),
                         (c(0xB0u) & 0xFFFFF0u) | ((c(0xB1u) << 8u) & 0x0F000000u), g_clut_loaded_from, g_clut_load_word & 0x3Fu,
                         c(0xC5u), c(0xC9u), c(0x17u) & 1u,
                         c(0x21u) & 1u, c(0xDFu), c(0xE0u), c(0xE1u), c(0x22u) & 1u, c(0xDBu), c(0x23u) & 1u, c(0xDEu), c(0xE7u) & 1u,
                         c(0x1Fu) & 1u, c(0x53u), c(0x55u), c(0x9Cu), c(0xC0u), c(0xC1u), c(0xB8u), c(0xC2u), c(0x48u), c(0x49u),
                         c(0x4Au), c(0x4Bu), c(0xC7u), c(0xC6u),
                         static_cast<unsigned long long>(stats.pixels_tested),
                         static_cast<unsigned long long>(stats.pixels_written),
                         static_cast<unsigned long long>(stats.triangles),
                         static_cast<unsigned long long>(stats.culled_triangles), stats.screen_min_x,
                         stats.screen_min_y, stats.screen_max_x, stats.screen_max_y);
        }
        g_render_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
        break;
    }
    default: break;
    }
#endif
}

void frame_buffer_set(const psprecomp::GuestMemory &memory, std::uint32_t address, std::uint32_t stride,
                      std::uint32_t format, std::uint64_t vblank) {
    if (!g_options.enabled) return;
    if (g_options.backend == Backend::OpenGL) {
        submit_pending();
        Job present;
        present.kind = Job::Kind::Present;
        present.address = address;
        present.skip = g_skip_frame;
        push_job(std::move(present));
        // Decide for the next frame: skip it when the worker is still busy
        // with earlier lists, but never two frames in a row.
        g_skips_in_a_row = g_skip_frame ? g_skips_in_a_row + 1u : 0u;
        if (g_options.frame_skip) {
            std::lock_guard lock(g_jobs_mutex);
            // skip_when_behind allows several in a row (at most 3), so the
            // game keeps its speed whatever the GPU manages.
            const bool may_skip = g_options.skip_when_behind ? g_skips_in_a_row < 3u : !g_skip_frame;
            g_skip_frame = may_skip && g_queued_command_jobs >= 2u;
            if (g_skip_frame) ++g_skipped_frames;
        } else {
            g_skip_frame = false;
        }
#if defined(__vita__)
        {
            // Measure (2026-11-19): decode_skip_ab.txt skips every frame of
            // one 600-flip window in two (no draw recorded or drawn, the
            // screen keeps its last picture): what the decode thread's and
            // the GL thread's memory traffic costs the game's code on core 0.
            static const bool decode_skip_ab = [] {
                std::FILE *f = std::fopen("ux0:data/burnout/decode_skip_ab.txt", "rb");
                if (f != nullptr) std::fclose(f);
                return f != nullptr;
            }();
            // gxm14, playable form for the player's own races: half_skip_ab.txt
            // skips one frame in two during one 600-flip window in two (that
            // window shows 30 pictures a second, the game still runs at its
            // speed): core 1 records half as much there, so twice the
            // user_main gap between the windows is what the recording costs.
            static const bool half_skip_ab = [] {
                std::FILE *f = std::fopen("ux0:data/burnout/half_skip_ab.txt", "rb");
                if (f != nullptr) std::fclose(f);
                return f != nullptr;
            }();
            static std::uint64_t flips = 0u;
            ++flips;
            if (decode_skip_ab && ((flips / 600u) & 1u) != 0u) g_skip_frame = true;  // 600: one 300-flip report per window is whole
            if (half_skip_ab && ((flips / 600u) & 1u) != 0u && (flips & 1u) != 0u) g_skip_frame = true;
        }
#endif
        // Longest gap between two flips: the hitches a player sees.
        static double last_flip = host_now_ms(), worst_flip = 0.0;
        const double now = host_now_ms();
        worst_flip = std::max(worst_flip, now - last_flip);
        // gxm103 (LB: "cycles 60, 50, 45 fps"): where in the 300-flip window
        // the long flips fall (report? periodic probes?), up to 16 of them.
        static std::uint32_t long_at[16], long_ms[16], long_n = 0u;
        if (now - last_flip > 33.4 && long_n < 16u) {
            long_at[long_n] = static_cast<std::uint32_t>((g_flips + 1u) % 300u);
            long_ms[long_n++] = static_cast<std::uint32_t>(now - last_flip);
        }
        // Hitch probe (gl-106): where a long flip went on this thread.
        static double prev_scan = 0.0, prev_wait = 0.0, prev_io = 0.0;
        static int hitch_lines = 0;
        // gxm105: armed only while flips run at 60 a second (the 30 fps menus used up the 400 lines in gxm104).
        static std::uint64_t last_fast = 0u;
        const bool armed = g_flips >= 2u && g_flips - last_fast <= 8u && last_fast != 0u;
        if (now - last_flip < 20.0) last_fast = g_flips + 1u;
        gl::hitch_armed.store(g_flips + 1u - last_fast <= 8u && last_fast != 0u, std::memory_order_relaxed);
        if (now - last_flip > 33.4 && (armed || now - last_flip > 120.0) && hitch_lines < 400) {  // gxm104: 120 -> 33.4 (the bursts LB sees)
            ++hitch_lines;
            const double scan = g_scan_ms - prev_scan, wait = g_emulation_wait_ms - prev_wait, io = gl::io_read_ms - prev_io;
            char hitch[200];
            std::snprintf(hitch, sizeof(hitch), "hitch emulation: flip %llu took %.0f ms: list scan %.0f, waited for the worker %.0f, file reads %.0f, game code %.0f",
                          static_cast<unsigned long long>(g_flips), now - last_flip, scan, wait, io, now - last_flip - scan - wait - io);
            gl::trace(hitch);
        }
        last_flip = now;
        if (++g_flips % 300u == 0u) {
            if (long_n != 0u) {
                std::string longs = "long flips (index in the 300, ms):";
                for (std::uint32_t k = 0; k < long_n; ++k) longs += " " + std::to_string(long_at[k]) + ":" + std::to_string(long_ms[k]);
                gl::trace(longs.c_str());
                long_n = 0u;
            }
            std::fflush(stderr);  // gxm20: the log goes to the card once a report (buffered on the Vita)
            char line[900];
            std::uint64_t early_used = 0u, early_missed = 0u;
            {
                std::lock_guard lock(g_early_mutex);
                early_used = g_early_used;
                early_missed = g_early_missed;
            }
            std::snprintf(line, sizeof(line),
                          "emulation: list scan %.1f ms/flip in %.0f scans, waited %.1f ms/flip for the worker, %llu of 300 frames skipped; "
                          "worst flip %.0f ms; file reads %.0f ms (longest %.0f); early transfers %llu used, %llu missed; %llu skipped when behind; "
                          "sub-lists %.0f cached (%.0f words), %.1f walked anew per flip, cache %lu entries %lu KiB %lu evicted; in the scan: cached sub-lists %.1f ms, submit %.1f ms, "
                          "%.0f words forwarded, %.0f KiB vertices and %.0f KiB records copied per flip",
                          g_scan_ms / 300.0, g_scans / 300.0, g_emulation_wait_ms / 300.0, static_cast<unsigned long long>(g_skipped_frames),
                          worst_flip, gl::io_read_ms, gl::io_read_max_ms, static_cast<unsigned long long>(early_used),
                          static_cast<unsigned long long>(early_missed), static_cast<unsigned long long>(g_behind_skips),
                          g_call_hits / 300.0, g_call_hit_words / 300.0, g_call_walked / 300.0, static_cast<unsigned long>(g_calls.size()),
                          static_cast<unsigned long>(g_call_bytes / 1024u), static_cast<unsigned long>(g_call_evicted), g_cached_ms / 300.0, g_submit_ms / 300.0,
                          g_forwarded_words / 300.0, g_snapshot_vertex_bytes / 300.0 / 1024.0, g_snapshot_record_bytes / 300.0 / 1024.0);
            {
                static std::uint64_t l_tb = 0u, l_tn = 0u;
                static double l_tm = 0.0;
                char t_line[160];
                std::snprintf(t_line, sizeof(t_line), "block transfer copies (ms/flip): %.2f ms, %.1f KiB in %.1f transfers",
                              (g_transfer_ms - l_tm) / 300.0, static_cast<double>(g_transfer_bytes - l_tb) / 1024.0 / 300.0,
                              static_cast<double>(g_transfers - l_tn) / 300.0);
                l_tm = g_transfer_ms, l_tb = g_transfer_bytes, l_tn = g_transfers;
                gl::trace(t_line);
            }
#if defined(PERF_COUNTERS)
            {
                static double l_cached = 0.0, l_plain = 0.0, l_cf = 0.0;
                static std::uint64_t l_cb = 0u;
                static std::uint64_t l_cw = 0u, l_pw = 0u;
                char extra[300];
                std::snprintf(extra, sizeof(extra), "decode thread runs (ms/flip): static sub-lists %.2f (%.0f words; flushes in them %.2f ms, %.0f batches), other %.2f (%.0f words)",
                              (g_worker_cached_run_ms - l_cached) / 300.0, static_cast<double>(g_worker_cached_words - l_cw) / 300.0,
                              (g_worker_cached_flush_ms - l_cf) / 300.0, static_cast<double>(g_worker_cached_batches - l_cb) / 300.0,
                              (g_worker_plain_run_ms - l_plain) / 300.0, static_cast<double>(g_worker_plain_words - l_pw) / 300.0);
                l_cached = g_worker_cached_run_ms, l_plain = g_worker_plain_run_ms, l_cf = g_worker_cached_flush_ms, l_cb = g_worker_cached_batches, l_cw = g_worker_cached_words, l_pw = g_worker_plain_words;
                gl::trace(extra);
            }
#endif
            g_cached_ms = g_submit_ms = 0.0;
            g_snapshot_vertex_bytes = g_snapshot_record_bytes = g_forwarded_words = 0u;
            g_call_hits = g_call_hit_words = g_call_walked = 0u;
            g_behind_skips = 0u;
            worst_flip = 0.0;
            gl::io_read_ms = gl::io_read_max_ms = 0.0;
            g_skipped_frames = 0u;
            g_scan_ms = 0.0;
            g_scans = 0u;
            gl::trace(line);
#if defined(__vita__)
            // A plugin may change the clocks behind the game's back.
            std::snprintf(line, sizeof(line), "clocks: ARM %d MHz, GPU %d MHz, GPU crossbar %d MHz", scePowerGetArmClockFrequency(),
                          scePowerGetGpuClockFrequency(), scePowerGetGpuXbarClockFrequency());
            gl::trace(line);
#endif
            g_emulation_wait_ms = 0.0;
        }
        prev_scan = g_scan_ms;
        prev_wait = g_emulation_wait_ms;
        prev_io = gl::io_read_ms;
    }
    // A capture asked for from the pad (request_capture), else the planned ones.
    const bool requested = g_capture_requested.exchange(false);
    if (requested) {
        std::error_code ec;
        std::filesystem::create_directories(g_options.capture_dir, ec);
    } else {
        if (g_options.capture_vblanks.empty()) return;
        const auto next = g_options.capture_vblanks.begin();
        if (vblank < *next) return;
        g_options.capture_vblanks.erase(next);
    }
    if (address == 0u || stride == 0u) return;
    if (g_options.backend == Backend::OpenGL) {
        Job capture;
        capture.kind = Job::Kind::Capture;
        capture.address = address;
        capture.vblank = vblank;
        push_job(std::move(capture));
        return;
    }
    try {
        std::vector<std::uint8_t> rgb;
#if defined(BURNOUT_GE_SOFTWARE)
        rgb = vcs::decode_framebuffer_rgb(memory, vcs::FramebufferDescription{address, 480u, 272u, stride, format});
#endif
        capture_rgb(rgb, vblank);
    } catch (const std::exception &e) {
        std::cerr << "[render] capture at vblank " << vblank << " failed: " << e.what() << "\n";
    }
}

std::string report() {
    if (!g_options.enabled) return {};
    std::ostringstream out;
    if (g_options.backend == Backend::OpenGL) {
        drain_worker();
        const auto &s = gl::stats();
        out << "GE OpenGL render: " << s.primitives << " PRIM in " << s.batches << " batches (" << s.vertices
            << " vertices, " << s.skipped_primitives << " PRIM skipped), " << s.texture_uploads << " texture uploads, "
            << s.render_targets << " render targets, " << s.frames << " frames, " << g_captures << " captures\n"
            << "GE OpenGL time: decode " << (s.list_ms - s.draw_ms) / 1000.0 << " s, draw " << s.draw_ms / 1000.0
            << " s, present " << s.present_ms / 1000.0 << " s, idle " << s.idle_ms / 1000.0 << " s\n";
    }
    out << "GE software render: " << g_primitives << " PRIM, " << g_failures << " failed"
        << (g_first_error.empty() ? "" : " (first: " + g_first_error + ")") << ", " << g_render_ms / 1000.0
        << " s in the rasterizer, " << g_captures << " captures\n"
        << "GE block transfers: " << g_transfers << " (" << g_transfer_bytes / 1024u << " KiB, " << g_transfers_to_ram
        << " into RAM, " << g_transfer_failures << " out of range)\n";
    return out.str();
}

// Flips so far (the sampling profiler tags its windows with it).
std::uint64_t flip_count() { return g_flips; }

} // namespace burnout::render

// ---------------------------------------------------------------- frame packet (gxm75)
namespace burnout::packet {
namespace {
std::array<Entry, kRing> g_ring;
std::uint32_t g_next{1u};  // producer: the next sequence
std::uint64_t g_entries{}, g_waits{}, g_overwrites{}, g_missing{};
std::atomic<std::uint64_t> g_forwarded{0u};
const bool g_enabled = [] {
#if defined(__vita__)
    std::FILE *f = std::fopen("ux0:data/burnout/no_packet.txt", "rb");
    if (f != nullptr) std::fclose(f);
    return f == nullptr;
#else
    const char *v = std::getenv("PSPRECOMP_BURNOUT_PACKET");
    return v == nullptr || v[0] != '0';
#endif
}();
} // namespace

bool enabled() { return g_enabled && burnout::render::g_async; }

int gpu_ab_phase() {
#if defined(__vita__)
    static const bool on = [] {
        std::FILE *f = std::fopen("ux0:data/burnout/gpu_ab.txt", "rb");
        if (f != nullptr) std::fclose(f);
        return f != nullptr;
    }();
    if (!on) return 0;
    static int last = -1;
    const std::uint64_t flips = burnout::render::flip_count();
    const int phase = static_cast<int>((flips / 300u) & 3u);
    if (phase != last) {
        last = phase;
        std::fprintf(stderr, "[packet] gpu_ab: phase %d from flip %llu\n", phase, static_cast<unsigned long long>(flips));
    }
    return phase;
#else
    return 0;
#endif
}

Entry &begin() {
    Entry &entry = g_ring[g_next % kRing];
    if (entry.busy.load(std::memory_order_acquire)) {
        // Doro's rule: wait for the front end to read it (never more than ~50 ms).
        ++g_waits;
        for (int k = 0; k < 500 && entry.busy.load(std::memory_order_acquire); ++k) {
#if defined(__vita__)
            sceKernelDelayThread(100);
#else
            std::this_thread::sleep_for(std::chrono::microseconds(100));
#endif
        }
        if (entry.busy.load(std::memory_order_acquire)) ++g_overwrites;
    }
    entry.busy.store(false, std::memory_order_relaxed);
    entry.words.clear();
    entry.vertices.clear();
    return entry;
}

std::uint32_t commit(Entry &entry) {
    entry.sequence = g_next++;
    if (g_next == 0u) g_next = 1u;
    entry.busy.store(true, std::memory_order_release);
    if ((++g_entries & 0x7FFu) == 0u) {
        char line[200];
        std::snprintf(line, sizeof(line), "frame packet: %llu entries, %llu forwarded, %llu waits, %llu overwritten, %llu NOPs not found",
                      static_cast<unsigned long long>(g_entries), static_cast<unsigned long long>(g_forwarded.load()),
                      static_cast<unsigned long long>(g_waits), static_cast<unsigned long long>(g_overwrites),
                      static_cast<unsigned long long>(g_missing));
        burnout::gl::trace(line);
    }
    return kTag | (entry.sequence & kMask);
}

Entry *find(std::uint32_t word) {
    Entry &entry = g_ring[(word & kMask) % kRing];
    if (!entry.busy.load(std::memory_order_acquire) || (entry.sequence & kMask) != (word & kMask)) {
        ++g_missing;
        return nullptr;
    }
    return &entry;
}

namespace {
std::uint32_t g_empty_pools[64]{};
std::uint32_t g_empty_next{};
} // namespace
void note_empty_pool(std::uint32_t address) {
    address &= 0x0FFFFFFFu;
    for (std::uint32_t a : g_empty_pools)
        if (a == address) return;
    g_empty_pools[g_empty_next++ & 63u] = address;
}
bool empty_pool(std::uint32_t address) {
    // gxm81: a noted start up to 64 bytes into the block (the tyre marks'
    // pool starts aligned after the JUMP).
    address &= 0x0FFFFFFFu;
    for (std::uint32_t a : g_empty_pools)
        if (a != 0u && a - address < 64u) return true;
    return false;
}

void release(Entry &entry) {
    g_forwarded.fetch_add(1u, std::memory_order_relaxed);
    entry.busy.store(false, std::memory_order_release);
}

} // namespace burnout::packet
