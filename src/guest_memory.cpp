#include <cstdio>
#include "psprecomp/guest_memory.hpp"
#include "psprecomp/common.hpp"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <limits>
#include <map>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace psprecomp {

// Declared in runtime.hpp/runtime.cpp.  guest_memory.cpp intentionally avoids
// including runtime.hpp because Runtime owns a GuestMemory instance.
std::int32_t runtime_thread_uid() noexcept;
const char *runtime_thread_name() noexcept;
std::uint32_t runtime_dispatch_pc() noexcept;
std::uint32_t runtime_current_ra() noexcept;
std::uint32_t runtime_current_sp() noexcept;

namespace {
struct WriteWatch {
    bool enabled{};
    std::uint32_t address{};
    std::uint32_t size{4u};
};

const WriteWatch &write_watch() {
    static const WriteWatch watch = [] {
        WriteWatch result{};
        const char *text = std::getenv("PSPRECOMP_WATCH_WRITE");
        if (text == nullptr || *text == '\0') return result;
        char *end = nullptr;
        const unsigned long address = std::strtoul(text, &end, 0);
        if (end == text || *end != '\0' || address > 0xFFFFFFFFul) return result;
        result.enabled = true;
        result.address = static_cast<std::uint32_t>(address);
        if (const char *size_text = std::getenv("PSPRECOMP_WATCH_WRITE_SIZE")) {
            char *size_end = nullptr;
            const unsigned long size = std::strtoul(size_text, &size_end, 0);
            if (size_end != size_text && *size_end == '\0' && size != 0ul && size <= 0xFFFFFFFFul)
                result.size = static_cast<std::uint32_t>(size);
        }
        return result;
    }();
    return watch;
}

bool overlaps_watch(std::uint32_t address, std::size_t length) {
    const WriteWatch &watch = write_watch();
    if (!watch.enabled || length == 0u) return false;
    const std::uint32_t canonical_address = address & 0x1FFFFFFFu;
    const std::uint32_t canonical_watch = watch.address & 0x1FFFFFFFu;
    const std::uint64_t first_end = static_cast<std::uint64_t>(canonical_address) + length;
    const std::uint64_t watch_end = static_cast<std::uint64_t>(canonical_watch) + watch.size;
    return static_cast<std::uint64_t>(canonical_address) < watch_end &&
           static_cast<std::uint64_t>(canonical_watch) < first_end;
}

// PSPRECOMP_WATCH_WRITE_AGG=1 (research, 2026-11-15): instead of one line per
// write, count the watched writes by (dispatch pc, return address, GE opcode
// of the stored word) and print the largest counts at exit. Used to find the
// game functions that write the display lists (0x08400000-0x085FFFFF).
struct WatchAggregate {
    std::mutex mutex;
    std::unordered_map<std::uint64_t, std::uint64_t> counts;  // pc << 32 | ra
    std::unordered_map<std::uint64_t, std::uint64_t> opcodes;  // pc << 8 | opcode
    std::uint64_t total{};
    // Research (2026-12-02, render on another core): writes by (dispatch pc, 64 KiB region).
    std::unordered_map<std::uint64_t, std::uint64_t> regions;
    std::vector<std::uint32_t> writers;  // last writer's return address per watched word
    // GE CALL words (opcode 0x0A) written: the guest call chain found by a
    // stack scan (words that point just after a JAL), counted per chain.
    std::map<std::vector<std::uint32_t>, std::uint64_t> call_chains;
    ~WatchAggregate() {
        if (!call_chains.empty()) {
            std::vector<std::pair<std::vector<std::uint32_t>, std::uint64_t>> rows(call_chains.begin(), call_chains.end());
            std::sort(rows.begin(), rows.end(), [](const auto &x, const auto &y) { return x.second > y.second; });
            for (std::size_t i = 0; i < rows.size() && i < 60u; ++i) {
                std::fprintf(stderr, "[watch-call] %llu:", static_cast<unsigned long long>(rows[i].second));
                for (std::uint32_t v : rows[i].first) std::fprintf(stderr, " %08X", v);
                std::fputc('\n', stderr);
            }
        }
        if (!regions.empty()) {
            std::vector<std::pair<std::uint64_t, std::uint64_t>> rows(regions.begin(), regions.end());
            std::sort(rows.begin(), rows.end(), [](const auto &x, const auto &y) { return x.second > y.second; });
            for (std::size_t i = 0; i < rows.size() && i < 200u; ++i)
                std::fprintf(stderr, "[watch-region] pc %08X region %08X writes %llu\n", static_cast<std::uint32_t>(rows[i].first >> 32u),
                             static_cast<std::uint32_t>(rows[i].first) << 16u, static_cast<unsigned long long>(rows[i].second));
        }
        if (counts.empty()) return;
        std::vector<std::pair<std::uint64_t, std::uint64_t>> rows(counts.begin(), counts.end());
        std::sort(rows.begin(), rows.end(), [](const auto &x, const auto &y) { return x.second > y.second; });
        std::fprintf(stderr, "[watch-agg] %llu watched writes, %zu (pc, ra) pairs\n", static_cast<unsigned long long>(total), rows.size());
        for (std::size_t i = 0; i < rows.size() && i < 80u; ++i) {
            const auto pc = static_cast<std::uint32_t>(rows[i].first >> 32u), ra = static_cast<std::uint32_t>(rows[i].first);
            std::fprintf(stderr, "[watch-agg] pc %08X ra %08X writes %llu (%.2f%%)\n", pc, ra, static_cast<unsigned long long>(rows[i].second),
                         100.0 * static_cast<double>(rows[i].second) / static_cast<double>(total));
        }
        std::vector<std::pair<std::uint64_t, std::uint64_t>> ops(opcodes.begin(), opcodes.end());
        std::sort(ops.begin(), ops.end(), [](const auto &x, const auto &y) { return x.second > y.second; });
        for (std::size_t i = 0; i < ops.size() && i < 150u; ++i)
            std::fprintf(stderr, "[watch-agg] pc %08X opcode %02X words %llu\n", static_cast<std::uint32_t>(ops[i].first >> 8u),
                         static_cast<unsigned>(ops[i].first & 0xFFu), static_cast<unsigned long long>(ops[i].second));
    }
};
WatchAggregate &watch_aggregate() {
    static WatchAggregate aggregate;
    return aggregate;
}
const GuestMemory *g_watch_memory{};
const bool g_watch_aggregate = [] {
    const char *v = std::getenv("PSPRECOMP_WATCH_WRITE_AGG");
    return v != nullptr && *v != '\0' && *v != '0';
}();

} // namespace

// The return address of the last write into the watched word at `address`
// (PSPRECOMP_WATCH_WRITE_AGG): 0 when none or outside the watch.
std::uint32_t watch_writer(std::uint32_t address) noexcept {
    if (!g_watch_aggregate) return 0u;
    const WriteWatch &w = write_watch();
    const std::uint32_t a = address & 0x1FFFFFFFu, base = w.address & 0x1FFFFFFFu;
    if (a < base || a - base >= w.size) return 0u;
    WatchAggregate &agg = watch_aggregate();
    const std::uint32_t index = (a - base) / 4u;
    return index < agg.writers.size() ? agg.writers[index] : 0u;
}

namespace {
void log_write_watch(std::uint32_t address, std::size_t length, const char *operation,
                     std::uint64_t old_value, std::uint64_t new_value) {
    if (!overlaps_watch(address, length)) return;
    if (g_watch_aggregate) {
        WatchAggregate &agg = watch_aggregate();
        const std::uint32_t pc = runtime_dispatch_pc(), ra = runtime_current_ra();
        const std::uint32_t opcode = length == 4u ? static_cast<std::uint32_t>(new_value >> 24u) & 0xFFu : 0xFFu;
        std::vector<std::uint32_t> chain;
        if (opcode == 0x0Au && g_watch_memory != nullptr) {
            chain.push_back(pc);
            chain.push_back(ra);
            const std::uint32_t sp = runtime_current_sp();
            for (std::uint32_t k = 0; k < 256u && chain.size() < 10u && sp >= 0x08800000u && sp + 4u * k < 0x0A000000u; ++k) {
                const std::uint32_t v = g_watch_memory->load32(sp + 4u * k);
                if (v < 0x08804008u || v >= 0x08B00000u || (v & 3u) != 0u) continue;
                if ((g_watch_memory->load32(v - 8u) >> 26u) != 3u) continue;  // JAL before its delay slot
                if (v == ra) continue;
                chain.push_back(v);
            }
        }
        std::lock_guard lock(agg.mutex);
        if (!chain.empty()) ++agg.call_chains[chain];
        ++agg.total;
        ++agg.counts[(static_cast<std::uint64_t>(pc) << 32u) | ra];
        ++agg.opcodes[(static_cast<std::uint64_t>(pc) << 8u) | opcode];
        ++agg.regions[(static_cast<std::uint64_t>(pc) << 32u) | ((address & 0x1FFFFFFFu) >> 16u)];
        {
            const WriteWatch &w = write_watch();
            if (agg.writers.empty()) agg.writers.assign(w.size / 4u + 1u, 0u);
            const std::uint32_t first = ((address & 0x1FFFFFFFu) - (w.address & 0x1FFFFFFFu)) / 4u;
            for (std::uint32_t k = 0; k < (length + 3u) / 4u; ++k)
                if (first + k < agg.writers.size()) agg.writers[first + k] = ra;
        }
        (void)operation; (void)old_value;
        return;
    }
    std::cerr << "[watch-write] uid=" << runtime_thread_uid()
              << " name=" << runtime_thread_name()
              << " pc=" << hex32(runtime_dispatch_pc())
              << " ra=" << hex32(runtime_current_ra())
              << " op=" << operation
              << " address=" << hex32(address)
              << " size=" << length
              << " old=0x" << std::hex << old_value
              << " new=0x" << new_value << std::dec << "\n";
}
}

GuestMemory::GuestMemory(std::uint32_t size_bytes)
    : vram_(kVramSize, 0u), bytes_(size_bytes, 0u), write_watch_enabled_(std::getenv("PSPRECOMP_WATCH_WRITE") != nullptr) {
    if (write_watch_enabled_ && g_watch_memory == nullptr) g_watch_memory = this;
    if (size_bytes != 32u * 1024u * 1024u && size_bytes != 64u * 1024u * 1024u) {
        throw Error("PSP RAM size must be 32 MiB or 64 MiB");
    }
    // Bind the inline AOT fast paths to main RAM.  bytes_ is never resized
    // afterwards, and the instance is non-copyable, so this stays valid.
    ram_data_ = bytes_.data();
    ram_limit8_ = size_bytes - 1u;
    ram_limit16_ = size_bytes - 2u;
    ram_limit32_ = size_bytes - 4u;
    // Page table for the AOT fast view. The scratch page (plus a guard for a
    // quad access at its end) absorbs accesses where the PSP has no memory,
    // which the checked path reports as errors.
    constexpr std::uint32_t kPage = 2u * 1024u * 1024u;
    scratch_page_.assign(kPage + 16u, 0u);
    aot_pages_.resize(2048u);
    for (std::uint32_t page = 0; page < 2048u; ++page) {
        const std::uint32_t address = page * kPage;
        const std::uint32_t c = canonical(address);
        std::uint8_t *host = scratch_page_.data();
        if (c >= kPhysicalBase && c - kPhysicalBase < size_bytes) host = bytes_.data() + (c - kPhysicalBase);
        else if (is_vram_window(c)) host = vram_.data();
        aot_pages_[page] = reinterpret_cast<std::uintptr_t>(host) - address;
    }
}

#if defined(PSPRECOMP_COUNT_MIRROR_ACCESSES)
namespace {
struct MirrorReport {
    ~MirrorReport() {
        std::fprintf(stderr, "[memory] generated accesses %llu, through a mirror alias %llu\n",
                     static_cast<unsigned long long>(aot_access_count), static_cast<unsigned long long>(aot_mirror_count));
    }
} g_mirror_report;
} // namespace
#endif

std::uint32_t GuestMemory::size() const noexcept { return static_cast<std::uint32_t>(bytes_.size()); }
std::uint32_t GuestMemory::vram_size() const noexcept { return static_cast<std::uint32_t>(vram_.size()); }

bool GuestMemory::is_vram_window(std::uint32_t canonical_address) const noexcept {
    return canonical_address >= kVramPhysicalBase &&
           canonical_address < kVramPhysicalBase + kVramAddressSpan;
}

std::size_t GuestMemory::vram_offset(std::uint32_t canonical_address) const noexcept {
    return static_cast<std::size_t>((canonical_address - kVramPhysicalBase) & (kVramSize - 1u));
}

bool GuestMemory::contains(std::uint32_t address, std::size_t length) const noexcept {
    const std::uint32_t c = canonical(address);
    const std::uint64_t end = static_cast<std::uint64_t>(c) + static_cast<std::uint64_t>(length);
    if (is_vram_window(c) && end <= static_cast<std::uint64_t>(kVramPhysicalBase) + kVramAddressSpan)
        return true;
    if (c >= kPhysicalBase && end <= static_cast<std::uint64_t>(kPhysicalBase) + bytes_.size())
        return true;
    return false;
}

GuestMemory::ResolvedAddress GuestMemory::resolve(std::uint32_t address, std::size_t length) const {
    if (!contains(address, length)) {
        throw Error("Guest memory access outside PSP RAM/EDRAM at " + hex32(address));
    }
    const std::uint32_t c = canonical(address);
    if (is_vram_window(c))
        return {Region::Vram, vram_offset(c)};
    return {Region::Ram, static_cast<std::size_t>(c - kPhysicalBase)};
}

const std::vector<std::uint8_t> &GuestMemory::region_bytes(Region region) const noexcept {
    return region == Region::Vram ? vram_ : bytes_;
}
std::vector<std::uint8_t> &GuestMemory::region_bytes(Region region) noexcept {
    return region == Region::Vram ? vram_ : bytes_;
}

// The `_slow` bodies below are the original aot_* implementations, reached only
// when the inline main-RAM fast path in the header declines the access: EDRAM,
// an out-of-range address, a region-crossing width, or an armed write watch.
std::uint8_t GuestMemory::aot_load8_slow(std::uint32_t address) const {
    const std::uint32_t c = canonical(address);
    if (is_vram_window(c)) return vram_[vram_offset(c)];
    if (c >= kPhysicalBase && c - kPhysicalBase < bytes_.size())
        return bytes_[static_cast<std::size_t>(c - kPhysicalBase)];
    return load8(address);
}

std::uint16_t GuestMemory::aot_load16_slow(std::uint32_t address) const {
    const std::uint32_t c = canonical(address);
    if (is_vram_window(c)) {
        const std::size_t offset = vram_offset(c);
        if (offset + 2u <= vram_.size())
            return static_cast<std::uint16_t>(vram_[offset]) |
                   static_cast<std::uint16_t>(static_cast<std::uint16_t>(vram_[offset + 1u]) << 8u);
    } else if (c >= kPhysicalBase) {
        const std::size_t offset = static_cast<std::size_t>(c - kPhysicalBase);
        if (offset + 2u <= bytes_.size())
            return static_cast<std::uint16_t>(bytes_[offset]) |
                   static_cast<std::uint16_t>(static_cast<std::uint16_t>(bytes_[offset + 1u]) << 8u);
    }
    return load16(address);
}

std::uint32_t GuestMemory::aot_load32_slow(std::uint32_t address) const {
    const std::uint32_t c = canonical(address);
    const std::vector<std::uint8_t> *data = nullptr;
    std::size_t offset = 0u;
    if (is_vram_window(c)) {
        data = &vram_;
        offset = vram_offset(c);
    } else if (c >= kPhysicalBase) {
        data = &bytes_;
        offset = static_cast<std::size_t>(c - kPhysicalBase);
    }
    if (data != nullptr && offset + 4u <= data->size()) {
        return static_cast<std::uint32_t>((*data)[offset]) |
               (static_cast<std::uint32_t>((*data)[offset + 1u]) << 8u) |
               (static_cast<std::uint32_t>((*data)[offset + 2u]) << 16u) |
               (static_cast<std::uint32_t>((*data)[offset + 3u]) << 24u);
    }
    return load32(address);
}

std::uint32_t GuestMemory::aot_load_word_left(std::uint32_t address, std::uint32_t existing) const {
    const std::uint32_t shift = (address & 3u) * 8u;
    const std::uint32_t memory_word = aot_load32(address & ~3u);
    return (existing & (0x00FFFFFFu >> shift)) | (memory_word << (24u - shift));
}
std::uint32_t GuestMemory::aot_load_word_right(std::uint32_t address, std::uint32_t existing) const {
    const std::uint32_t shift = (address & 3u) * 8u;
    const std::uint32_t memory_word = aot_load32(address & ~3u);
    return (existing & (0xFFFFFF00u << (24u - shift))) | (memory_word >> shift);
}

void GuestMemory::aot_store8_slow(std::uint32_t address, std::uint8_t value) {
    if (write_watch_enabled_) { store8(address, value); return; }
    const std::uint32_t c = canonical(address);
    if (is_vram_window(c)) { vram_[vram_offset(c)] = value; return; }
    if (c >= kPhysicalBase && c - kPhysicalBase < bytes_.size()) {
        bytes_[static_cast<std::size_t>(c - kPhysicalBase)] = value;
        return;
    }
    store8(address, value);
}
void GuestMemory::aot_store16_slow(std::uint32_t address, std::uint16_t value) {
    if (write_watch_enabled_) { store16(address, value); return; }
    const std::uint32_t c = canonical(address);
    std::vector<std::uint8_t> *data = nullptr;
    std::size_t offset = 0u;
    if (is_vram_window(c)) { data = &vram_; offset = vram_offset(c); }
    else if (c >= kPhysicalBase) { data = &bytes_; offset = static_cast<std::size_t>(c - kPhysicalBase); }
    if (data != nullptr && offset + 2u <= data->size()) {
        (*data)[offset] = static_cast<std::uint8_t>(value & 0xFFu);
        (*data)[offset + 1u] = static_cast<std::uint8_t>((value >> 8u) & 0xFFu);
        return;
    }
    store16(address, value);
}
void GuestMemory::aot_load_quad_slow(std::uint32_t address, float *value) {
    for (std::uint32_t i = 0; i < 4u; ++i) value[i] = std::bit_cast<float>(aot_load32(address + i * 4u));
}

void GuestMemory::aot_store_quad_slow(std::uint32_t address, const float *value) {
    for (std::uint32_t i = 0; i < 4u; ++i) aot_store32(address + i * 4u, std::bit_cast<std::uint32_t>(value[i]));
}

void GuestMemory::aot_store32_slow(std::uint32_t address, std::uint32_t value) {
    if (write_watch_enabled_) { store32(address, value); return; }
    const std::uint32_t c = canonical(address);
    std::vector<std::uint8_t> *data = nullptr;
    std::size_t offset = 0u;
    if (is_vram_window(c)) { data = &vram_; offset = vram_offset(c); }
    else if (c >= kPhysicalBase) { data = &bytes_; offset = static_cast<std::size_t>(c - kPhysicalBase); }
    if (data != nullptr && offset + 4u <= data->size()) {
        (*data)[offset] = static_cast<std::uint8_t>(value & 0xFFu);
        (*data)[offset + 1u] = static_cast<std::uint8_t>((value >> 8u) & 0xFFu);
        (*data)[offset + 2u] = static_cast<std::uint8_t>((value >> 16u) & 0xFFu);
        (*data)[offset + 3u] = static_cast<std::uint8_t>((value >> 24u) & 0xFFu);
        return;
    }
    store32(address, value);
}
void GuestMemory::aot_store_word_left(std::uint32_t address, std::uint32_t value) {
    const std::uint32_t shift = (address & 3u) * 8u;
    const std::uint32_t aligned = address & ~3u;
    const std::uint32_t memory_word = aot_load32(aligned);
    aot_store32(aligned, (value >> (24u - shift)) | (memory_word & (0xFFFFFF00u << shift)));
}
void GuestMemory::aot_store_word_right(std::uint32_t address, std::uint32_t value) {
    const std::uint32_t shift = (address & 3u) * 8u;
    const std::uint32_t aligned = address & ~3u;
    const std::uint32_t memory_word = aot_load32(aligned);
    aot_store32(aligned, (value << shift) | (memory_word & (0x00FFFFFFu >> (24u - shift))));
}

void GuestMemory::aot_copy_lz_match(std::uint32_t destination, std::uint32_t source,
                                    std::uint32_t length) {
    if (length == 0u) return;

    const std::uint32_t canonical_destination = canonical(destination);
    const std::uint32_t canonical_source = canonical(source);
    if (canonical_source >= canonical_destination)
        throw Error("Invalid forward LZ match from " + hex32(source) + " to " + hex32(destination));

    // Write watches and mirrored EDRAM boundaries need the ordinary accessors
    // so every byte retains the same observability and wrapping behavior.
    const auto bytewise_copy = [&] {
        for (std::uint32_t index = 0u; index < length; ++index)
            aot_store8(destination + index, aot_load8(source + index));
    };
    if (write_watch_enabled_) {
        bytewise_copy();
        return;
    }

    const ResolvedAddress destination_resolved = resolve(destination, length);
    const ResolvedAddress source_resolved = resolve(source, length);
    if (destination_resolved.region != source_resolved.region) {
        bytewise_copy();
        return;
    }

    auto &data = region_bytes(destination_resolved.region);
    if (destination_resolved.offset + length > data.size() ||
        source_resolved.offset + length > data.size() ||
        source_resolved.offset >= destination_resolved.offset) {
        bytewise_copy();
        return;
    }

    const std::size_t destination_offset = destination_resolved.offset;
    const std::size_t source_offset = source_resolved.offset;
    const std::size_t total = static_cast<std::size_t>(length);
    const std::size_t distance = destination_offset - source_offset;

    // Seed one full match-distance (or the entire short copy), then duplicate
    // the already produced prefix in geometrically growing non-overlapping
    // chunks. This is equivalent to the guest's forward byte loop, including
    // distance=1 runs, but completes in O(log(length)) host copies.
    std::size_t copied = std::min(distance, total);
    std::memcpy(data.data() + destination_offset, data.data() + source_offset, copied);
    while (copied < total) {
        const std::size_t chunk = std::min(copied, total - copied);
        std::memcpy(data.data() + destination_offset + copied, data.data() + destination_offset, chunk);
        copied += chunk;
    }
}

std::uint8_t *GuestMemory::raw_pointer(std::uint32_t address, std::size_t length) noexcept {
    return const_cast<std::uint8_t *>(
        static_cast<const GuestMemory *>(this)->raw_pointer(address, length));
}

const std::uint8_t *GuestMemory::raw_pointer(std::uint32_t address, std::size_t length) const noexcept {
    const std::uint32_t c = canonical(address);
    if (is_vram_window(c)) {
        const std::size_t offset = vram_offset(c);
        // A run that would wrap past the end of the 2 MiB EDRAM image is not
        // contiguous in host memory even though it is legal in guest space.
        if (offset + length <= vram_.size()) return vram_.data() + offset;
        return nullptr;
    }
    if (c < kPhysicalBase) return nullptr;
    const std::size_t offset = static_cast<std::size_t>(c - kPhysicalBase);
    if (offset + length <= bytes_.size()) return bytes_.data() + offset;
    return nullptr;
}

std::uint8_t GuestMemory::load8(std::uint32_t address) const {
    const auto r = resolve(address, 1u);
    return region_bytes(r.region)[r.offset];
}
std::uint16_t GuestMemory::load16(std::uint32_t address) const {
    return static_cast<std::uint16_t>(load8(address)) |
           static_cast<std::uint16_t>(static_cast<std::uint16_t>(load8(address + 1u)) << 8u);
}
std::uint32_t GuestMemory::load32(std::uint32_t address) const {
    return static_cast<std::uint32_t>(load8(address)) |
           (static_cast<std::uint32_t>(load8(address + 1u)) << 8u) |
           (static_cast<std::uint32_t>(load8(address + 2u)) << 16u) |
           (static_cast<std::uint32_t>(load8(address + 3u)) << 24u);
}
std::uint32_t GuestMemory::load_word_left(std::uint32_t address, std::uint32_t existing) const {
    const std::uint32_t shift = (address & 3u) * 8u;
    const std::uint32_t memory_word = load32(address & ~3u);
    return (existing & (0x00FFFFFFu >> shift)) | (memory_word << (24u - shift));
}
std::uint32_t GuestMemory::load_word_right(std::uint32_t address, std::uint32_t existing) const {
    const std::uint32_t shift = (address & 3u) * 8u;
    const std::uint32_t memory_word = load32(address & ~3u);
    return (existing & (0xFFFFFF00u << (24u - shift))) | (memory_word >> shift);
}
void GuestMemory::store8(std::uint32_t address, std::uint8_t value) {
    const auto r = resolve(address, 1u);
    auto &data = region_bytes(r.region);
    const std::uint8_t old = data[r.offset];
    log_write_watch(address, 1u, "store8", old, value);
    data[r.offset] = value;
}
void GuestMemory::store16(std::uint32_t address, std::uint16_t value) {
    const std::uint16_t old = load16(address);
    log_write_watch(address, 2u, "store16", old, value);
    const auto write_byte = [this](std::uint32_t byte_address, std::uint8_t byte) {
        const auto r = resolve(byte_address, 1u);
        region_bytes(r.region)[r.offset] = byte;
    };
    write_byte(address, static_cast<std::uint8_t>(value & 0xFFu));
    write_byte(address + 1u, static_cast<std::uint8_t>((value >> 8u) & 0xFFu));
}
void GuestMemory::store32(std::uint32_t address, std::uint32_t value) {
    const std::uint32_t old = load32(address);
    log_write_watch(address, 4u, "store32", old, value);
    const auto write_byte = [this](std::uint32_t byte_address, std::uint8_t byte) {
        const auto r = resolve(byte_address, 1u);
        region_bytes(r.region)[r.offset] = byte;
    };
    write_byte(address, static_cast<std::uint8_t>(value & 0xFFu));
    write_byte(address + 1u, static_cast<std::uint8_t>((value >> 8u) & 0xFFu));
    write_byte(address + 2u, static_cast<std::uint8_t>((value >> 16u) & 0xFFu));
    write_byte(address + 3u, static_cast<std::uint8_t>((value >> 24u) & 0xFFu));
}
void GuestMemory::store_word_left(std::uint32_t address, std::uint32_t value) {
    const std::uint32_t shift = (address & 3u) * 8u;
    const std::uint32_t aligned = address & ~3u;
    const std::uint32_t memory_word = load32(aligned);
    store32(aligned, (value >> (24u - shift)) | (memory_word & (0xFFFFFF00u << shift)));
}
void GuestMemory::store_word_right(std::uint32_t address, std::uint32_t value) {
    const std::uint32_t shift = (address & 3u) * 8u;
    const std::uint32_t aligned = address & ~3u;
    const std::uint32_t memory_word = load32(aligned);
    store32(aligned, (value << shift) | (memory_word & (0x00FFFFFFu >> (24u - shift))));
}
void GuestMemory::memory_barrier() const noexcept {
    std::atomic_thread_fence(std::memory_order_seq_cst);
}
void GuestMemory::copy_in(std::uint32_t address, std::span<const std::uint8_t> source) {
    if (!contains(address, source.size()))
        throw Error("Guest memory access outside PSP RAM/EDRAM at " + hex32(address));
    log_write_watch(address, source.size(), "copy_in", 0u, 0u);
    std::size_t copied = 0u;
    while (copied < source.size()) {
        const std::uint32_t current = address + static_cast<std::uint32_t>(copied);
        const auto r = resolve(current, 1u);
        auto &data = region_bytes(r.region);
        const std::size_t chunk = std::min(source.size() - copied, data.size() - r.offset);
        std::copy_n(source.begin() + static_cast<std::ptrdiff_t>(copied), chunk,
                    data.begin() + static_cast<std::ptrdiff_t>(r.offset));
        copied += chunk;
    }
}
void GuestMemory::copy_out(std::uint32_t address, std::span<std::uint8_t> destination) const {
    if (!contains(address, destination.size()))
        throw Error("Guest memory access outside PSP RAM/EDRAM at " + hex32(address));
    std::size_t copied = 0u;
    while (copied < destination.size()) {
        const std::uint32_t current = address + static_cast<std::uint32_t>(copied);
        const auto r = resolve(current, 1u);
        const auto &data = region_bytes(r.region);
        const std::size_t chunk = std::min(destination.size() - copied, data.size() - r.offset);
        std::copy_n(data.begin() + static_cast<std::ptrdiff_t>(r.offset), chunk,
                    destination.begin() + static_cast<std::ptrdiff_t>(copied));
        copied += chunk;
    }
}
void GuestMemory::zero(std::uint32_t address, std::size_t length) {
    if (!contains(address, length))
        throw Error("Guest memory access outside PSP RAM/EDRAM at " + hex32(address));
    log_write_watch(address, length, "zero", 0u, 0u);
    std::size_t cleared = 0u;
    while (cleared < length) {
        const std::uint32_t current = address + static_cast<std::uint32_t>(cleared);
        const auto r = resolve(current, 1u);
        auto &data = region_bytes(r.region);
        const std::size_t chunk = std::min(length - cleared, data.size() - r.offset);
        std::fill_n(data.begin() + static_cast<std::ptrdiff_t>(r.offset), chunk, 0u);
        cleared += chunk;
    }
}
std::string GuestMemory::read_c_string(std::uint32_t address, std::size_t max_length) const {
    std::string out;
    out.reserve(std::min<std::size_t>(max_length, 64u));
    for (std::size_t i = 0; i < max_length; ++i) {
        const char ch = static_cast<char>(load8(address + static_cast<std::uint32_t>(i)));
        if (ch == '\0') return out;
        out.push_back(ch);
    }
    throw Error("Unterminated guest string at " + hex32(address));
}
const std::vector<std::uint8_t> &GuestMemory::bytes() const noexcept { return bytes_; }
const std::vector<std::uint8_t> &GuestMemory::vram_bytes() const noexcept { return vram_; }

} // namespace psprecomp

#if defined(PSPRECOMP_AOT_PAGE_TABLE) && defined(PSPRECOMP_AOT_CHECK_BASED)
#include <atomic>
namespace psprecomp {
namespace {
std::atomic<std::uint64_t> g_based_checks{0u}, g_based_mismatches{0u};
struct BasedReport {
    ~BasedReport() {
        std::fprintf(stderr, "[memory] based accesses %llu, mismatches %llu\n",
                     static_cast<unsigned long long>(g_based_checks.load()),
                     static_cast<unsigned long long>(g_based_mismatches.load()));
    }
} g_based_report;
} // namespace
void GuestMemory::AotFastView::check_based(std::uint32_t base, std::int32_t offset) const noexcept {
    g_based_checks.fetch_add(1u, std::memory_order_relaxed);
    const std::uint32_t address = base + static_cast<std::uint32_t>(offset);
    if (pages_[base >> 21u].offset + base + offset != page_pointer(address)) {
        if (g_based_mismatches.fetch_add(1u, std::memory_order_relaxed) < 20u)
            std::fprintf(stderr, "[memory] based access mismatch: base %08X offset %d\n", base, offset);
    }
}
} // namespace psprecomp
#endif
