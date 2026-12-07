// Research probe (2026-12-02, LB's "step 2": the game's render on another core
// while the next frame's simulation runs). PC only, Windows:
// PSPRECOMP_BURNOUT_RENDER_SPLIT=FIRST_GL_FRAME[,FRAMES].
//
// Phases: R = the game's render 0x08A36D78 rendu_image (entry hook to its
// return block 0x08A374CC), S = everything else on the emulation thread.
// Guest RAM pages (4 KiB host pages) are protected with VirtualProtect and the
// first access of each page is caught:
// - at R's entry all of RAM is no-access: R's reads and writes are recorded;
// - during the following S, R's written pages are no-access (S's reads and
//   writes of render output) and R's read-only pages read-only (S's writes of
//   what R reads: what a snapshot would have to hold).
// Accesses from other host threads (GE front, GL) open the page and mark it
// "foreign" for the frame: counted, left out. The guest stack around the
// render's entry sp is left out (locals of both phases).
#include "psprecomp/guest_memory.hpp"
#include "psprecomp/allegrex_context.hpp"
#include "burnout_bench.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#if defined(_WIN32) && !defined(__vita__)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <algorithm>
#include <map>
#include <string>
#include <string_view>
#include <tuple>
#include <mutex>
#include <vector>

namespace psprecomp {
std::uint32_t runtime_dispatch_pc() noexcept;
}
namespace burnout::gl {
std::uint64_t frame_count();
}

namespace {
constexpr std::uint32_t kPage = 4096u;
enum : std::uint8_t { kNone = 0, kRead = 1, kWrite = 2 };

struct Probe {
    bool enabled{};
    std::uint64_t first{}, frames{300u};
    std::uint8_t *base{};          // host address of guest 0x08000000
    std::uintptr_t lo{}, hi{};     // whole pages inside RAM
    std::uint32_t pages{};
    DWORD thread{};
    std::mutex mutex;
    int phase{};                   // 0 off, 1 R, 2 S
    std::uint32_t stack_lo{}, stack_hi{};  // guest pages left out
    std::vector<std::uint8_t> r, s, foreign;  // per page: R access, S access, opened by another thread
    std::uint64_t done{};
    // totals over the measured frames
    std::uint64_t r_read{}, r_write{}, s_read_rw{}, s_write_rw{}, s_write_ro{}, foreign_pages{}, faults{};
    std::map<std::uint32_t, std::uint64_t> region_rw, region_s_rw, region_s_ro, region_foreign;  // 64 KiB region -> pages
    std::map<std::uint64_t, std::uint64_t> s_pc;  // (pc << 32 | region) -> S faults on R pages
    PVOID handler{};
};
Probe g_probe;

std::uint32_t guest_of(std::uintptr_t host) { return 0x08000000u + static_cast<std::uint32_t>(host - reinterpret_cast<std::uintptr_t>(g_probe.base)); }

void protect(std::uint32_t page, DWORD mode) {
    DWORD old = 0;
    VirtualProtect(reinterpret_cast<void *>(g_probe.lo + std::uintptr_t{page} * kPage), kPage, mode, &old);
}
void protect_all(DWORD mode) {
    DWORD old = 0;
    VirtualProtect(reinterpret_cast<void *>(g_probe.lo), std::size_t{g_probe.pages} * kPage, mode, &old);
}
bool in_stack(std::uint32_t page) {
    const std::uint32_t g = guest_of(g_probe.lo + std::uintptr_t{page} * kPage);
    return g + kPage > g_probe.stack_lo && g < g_probe.stack_hi;
}

LONG CALLBACK on_fault(EXCEPTION_POINTERS *info) {
    if (info->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || info->ExceptionRecord->NumberParameters < 2) return EXCEPTION_CONTINUE_SEARCH;
    const auto address = static_cast<std::uintptr_t>(info->ExceptionRecord->ExceptionInformation[1]);
    if (address < g_probe.lo || address >= g_probe.hi) return EXCEPTION_CONTINUE_SEARCH;
    const bool write = info->ExceptionRecord->ExceptionInformation[0] == 1;
    const auto page = static_cast<std::uint32_t>((address - g_probe.lo) / kPage);
    std::lock_guard lock(g_probe.mutex);
    ++g_probe.faults;
    if (GetCurrentThreadId() != g_probe.thread || g_probe.phase == 0) {
        g_probe.foreign[page] = 1;
        protect(page, PAGE_READWRITE);
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (g_probe.phase == 1) {
        g_probe.r[page] |= write ? kWrite : kRead;
        protect(page, write ? PAGE_READWRITE : PAGE_READONLY);
    } else {
        g_probe.s[page] |= write ? kWrite : kRead;
        protect(page, PAGE_READWRITE);
        if (!g_probe.foreign[page] && !in_stack(page) && (g_probe.r[page] & kWrite) != 0) {
            const std::uint32_t region = guest_of(address) >> 16u;
            ++g_probe.s_pc[(std::uint64_t{psprecomp::runtime_dispatch_pc()} << 32u) | region];
        }
    }
    return EXCEPTION_CONTINUE_EXECUTION;
}

// The S phase that just ended: its accesses to R's pages, added to the totals.
void close_frame() {
    for (std::uint32_t p = 0; p < g_probe.pages; ++p) {
        if (g_probe.foreign[p]) {
            ++g_probe.foreign_pages;
            ++g_probe.region_foreign[guest_of(g_probe.lo + std::uintptr_t{p} * kPage) >> 20u];
            continue;
        }
        if (in_stack(p)) continue;
        const std::uint8_t r = g_probe.r[p], s = g_probe.s[p];
        const std::uint32_t region = guest_of(g_probe.lo + std::uintptr_t{p} * kPage) >> 16u;
        if (r & kWrite) {
            ++g_probe.r_write;
            ++g_probe.region_rw[region];
            if (s & kRead) ++g_probe.s_read_rw;
            if (s & kWrite) ++g_probe.s_write_rw;
            if (s) ++g_probe.region_s_rw[region];
        } else if (r & kRead) {
            ++g_probe.r_read;
            if (s & kWrite) { ++g_probe.s_write_ro; ++g_probe.region_s_ro[region]; }
        }
    }
}

void report() {
    const double n = static_cast<double>(std::max<std::uint64_t>(g_probe.done, 1u));
    std::fprintf(stderr,
                 "[render-split] %llu frames, per frame (4 KiB pages): render reads only %.1f, render writes %.1f; next simulation "
                 "reads %.1f / writes %.1f of the render's written pages, writes %.1f of its read-only pages; foreign %.1f; faults %llu\n",
                 static_cast<unsigned long long>(g_probe.done), g_probe.r_read / n, g_probe.r_write / n, g_probe.s_read_rw / n,
                 g_probe.s_write_rw / n, g_probe.s_write_ro / n, g_probe.foreign_pages / n, static_cast<unsigned long long>(g_probe.faults));
    for (const auto &[region, count] : g_probe.region_rw)
        std::fprintf(stderr, "[render-split] render-written region %08X: %.1f pages, touched by the simulation %.1f\n", region << 16u, count / n,
                     g_probe.region_s_rw.count(region) ? g_probe.region_s_rw[region] / n : 0.0);
    for (const auto &[region, count] : g_probe.region_s_ro)
        std::fprintf(stderr, "[render-split] render-read region %08X: %.1f pages written by the simulation\n", region << 16u, count / n);
    for (const auto &[region, count] : g_probe.region_foreign)
        std::fprintf(stderr, "[render-split] foreign MiB %08X: %.1f pages\n", region << 20u, count / n);
    std::vector<std::pair<std::uint64_t, std::uint64_t>> rows(g_probe.s_pc.begin(), g_probe.s_pc.end());
    std::sort(rows.begin(), rows.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
    for (std::size_t i = 0; i < rows.size() && i < 80u; ++i)
        std::fprintf(stderr, "[render-split] simulation pc %08X region %08X: %llu first touches\n", static_cast<std::uint32_t>(rows[i].first >> 32u),
                     static_cast<std::uint32_t>(rows[i].first) << 16u, static_cast<unsigned long long>(rows[i].second));
}

bool setup(psprecomp::GuestMemory &memory) {
    static const bool wanted = [] {
        const char *v = std::getenv("PSPRECOMP_BURNOUT_RENDER_SPLIT");
        if (v == nullptr || *v == '\0') return false;
        char *end = nullptr;
        g_probe.first = std::strtoull(v, &end, 10);
        if (end != nullptr && *end == ',') g_probe.frames = std::strtoull(end + 1, nullptr, 10);
        return true;
    }();
    if (!wanted) return false;
    if (g_probe.base == nullptr) {
        g_probe.base = memory.raw_pointer(0x08000000u, memory.size());
        const auto start = reinterpret_cast<std::uintptr_t>(g_probe.base);
        g_probe.lo = (start + kPage - 1u) & ~std::uintptr_t{kPage - 1u};
        g_probe.hi = (start + memory.size()) & ~std::uintptr_t{kPage - 1u};
        g_probe.pages = static_cast<std::uint32_t>((g_probe.hi - g_probe.lo) / kPage);
        g_probe.r.assign(g_probe.pages, 0u);
        g_probe.s.assign(g_probe.pages, 0u);
        g_probe.foreign.assign(g_probe.pages, 0u);
        g_probe.thread = GetCurrentThreadId();
        g_probe.handler = AddVectoredExceptionHandler(1, on_fault);
        std::fprintf(stderr, "[render-split] armed: GL frame %llu, %llu frames, %u pages\n", static_cast<unsigned long long>(g_probe.first),
                     static_cast<unsigned long long>(g_probe.frames), g_probe.pages);
    }
    return true;
}
} // namespace

// Second mode (2026-12-02, which code the render runs, to copy only that for
// a render thread): PSPRECOMP_BURNOUT_RENDER_CODE=FIRST_GL_FRAME[,FRAMES].
// During R the executable's .text is made non-executable; each page the
// emulation thread executes faults once a frame and is counted. The pages are
// written to render_code_pages.txt (RVA, frames) at the end, to be matched
// with the linker map (/MAP). The fault handler lives in its own code section
// and calls only the system.
namespace {
struct CodeProbe {
    bool wanted{}, active{}, reported{};
    std::uint64_t first{}, frames{300u}, done{};
    std::uintptr_t base{}, lo{}, hi{};
    std::uint32_t pages{};
    std::uint32_t *counts{};   // frames in which each page ran in R (emulation thread)
    std::uint32_t *foreign{};  // frames in which another thread opened it first
    DWORD thread{};
};
CodeProbe g_code;

#pragma code_seg(push, ".rsp")
__declspec(safebuffers) LONG CALLBACK code_fault(EXCEPTION_POINTERS *info) {
    const EXCEPTION_RECORD *record = info->ExceptionRecord;
    if (record->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || record->NumberParameters < 2 || record->ExceptionInformation[0] != 8)
        return EXCEPTION_CONTINUE_SEARCH;
    const std::uintptr_t address = record->ExceptionInformation[1];
    if (address < g_code.lo || address >= g_code.hi) return EXCEPTION_CONTINUE_SEARCH;
    const std::uint32_t page = static_cast<std::uint32_t>((address - g_code.lo) >> 12u);
    if (GetCurrentThreadId() == g_code.thread) ++g_code.counts[page];
    else ++g_code.foreign[page];
    DWORD old = 0;
    VirtualProtect(reinterpret_cast<void *>(g_code.lo + (std::uintptr_t{page} << 12u)), 4096u, PAGE_EXECUTE_READ, &old);
    return EXCEPTION_CONTINUE_EXECUTION;
}
__declspec(safebuffers) void code_close() {
    DWORD old = 0;
    VirtualProtect(reinterpret_cast<void *>(g_code.lo), g_code.hi - g_code.lo, PAGE_EXECUTE_READ, &old);
    g_code.active = false;
}
#pragma code_seg(pop)

void code_report() {
    std::FILE *f = std::fopen("render_code_pages.txt", "w");
    if (f == nullptr) return;
    std::fprintf(f, "# frames %llu text_rva %llX pages %u\n", static_cast<unsigned long long>(g_code.done),
                 static_cast<unsigned long long>(g_code.lo - g_code.base), g_code.pages);
    for (std::uint32_t p = 0; p < g_code.pages; ++p)
        if (g_code.counts[p] != 0u || g_code.foreign[p] != 0u)
            std::fprintf(f, "%llX %u %u\n", static_cast<unsigned long long>(g_code.lo - g_code.base + (std::uintptr_t{p} << 12u)), g_code.counts[p],
                         g_code.foreign[p]);
    std::fclose(f);
    std::fprintf(stderr, "[render-code] %llu frames written to render_code_pages.txt\n", static_cast<unsigned long long>(g_code.done));
}

// true when the code mode is on (the data mode is then off).
bool code_enter() {
    static const bool wanted = [] {
        const char *v = std::getenv("PSPRECOMP_BURNOUT_RENDER_CODE");
        if (v == nullptr || *v == '\0') return false;
        char *end = nullptr;
        g_code.first = std::strtoull(v, &end, 10);
        if (end != nullptr && *end == ',') g_code.frames = std::strtoull(end + 1, nullptr, 10);
        const auto base = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
        const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
        const auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS *>(base + dos->e_lfanew);
        const IMAGE_SECTION_HEADER *section = IMAGE_FIRST_SECTION(nt);
        for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++section)
            if (std::memcmp(section->Name, ".text", 6) == 0) {
                g_code.base = base;
                g_code.lo = base + section->VirtualAddress;
                g_code.hi = (g_code.lo + section->Misc.VirtualSize) & ~std::uintptr_t{4095u};
            }
        if (g_code.lo == 0u) return false;
        g_code.pages = static_cast<std::uint32_t>((g_code.hi - g_code.lo) >> 12u);
        g_code.counts = static_cast<std::uint32_t *>(VirtualAlloc(nullptr, g_code.pages * 4u, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        g_code.foreign = static_cast<std::uint32_t *>(VirtualAlloc(nullptr, g_code.pages * 4u, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        AddVectoredExceptionHandler(1, code_fault);
        std::fprintf(stderr, "[render-code] armed: GL frame %llu, %llu frames, .text %u pages\n", static_cast<unsigned long long>(g_code.first),
                     static_cast<unsigned long long>(g_code.frames), g_code.pages);
        return true;
    }();
    if (!wanted) return false;
    if (g_code.done >= g_code.frames) {
        if (!g_code.reported) { g_code.reported = true; code_report(); }
        return true;
    }
    if (burnout::gl::frame_count() < g_code.first) return true;
    g_code.thread = GetCurrentThreadId();
    g_code.active = true;
    DWORD old = 0;
    VirtualProtect(reinterpret_cast<void *>(g_code.lo), g_code.hi - g_code.lo, PAGE_READONLY, &old);
    return true;
}
} // namespace

// Third mode: PSPRECOMP_BURNOUT_RENDER_IMPORTS=1, the system calls made
// inside rendu_image (counted by library and NID, printed at exit).
namespace psprecomp {
std::int32_t runtime_thread_uid() noexcept;
void set_runtime_import_observer(void (*)(std::string_view, std::uint32_t, const AllegrexContext &)) noexcept;
}
namespace {
struct ImportCounts {
    bool in_render{};
    std::int32_t uid{};
    std::uint64_t renders{}, other{};
    double start{};
    psprecomp::GuestMemory *memory{};
    // The pure part (0x08A370E8 to the return): own imports there, and its time.
    bool pure{};
    std::uint64_t pure_own{}, pure_other{}, pure_count{};
    double pure_start{}, pure_ms{}, total_ms{};
    std::map<std::pair<std::string, std::uint32_t>, std::uint64_t> counts;
    std::map<std::tuple<std::uint32_t, int, std::uint32_t, std::int32_t>, std::uint64_t> sema;  // (semaphore id, from the render, ra, uid) -> calls
    ~ImportCounts() {
        if (renders == 0u) return;
        for (const auto &[key, count] : sema)
            std::fprintf(stderr, "[render-imports] semaphore %08X %s ra %08X thread %d: %llu calls\n", std::get<0>(key), std::get<1>(key) ? "render" : "elsewhere",
                         std::get<2>(key), std::get<3>(key), static_cast<unsigned long long>(count));
        std::fprintf(stderr, "[render-imports] %llu renders, %.2f calls a render from other guest threads\n", static_cast<unsigned long long>(renders),
                     static_cast<double>(other) / static_cast<double>(renders));
        std::fprintf(stderr, "[render-pure] %llu pure parts: own imports %llu, other threads' %llu; pure %.3f ms of %.3f ms a render\n",
                     static_cast<unsigned long long>(pure_count), static_cast<unsigned long long>(pure_own), static_cast<unsigned long long>(pure_other),
                     pure_ms / static_cast<double>(renders), total_ms / static_cast<double>(renders));
        for (const auto &[key, count] : counts)
            std::fprintf(stderr, "[render-imports] %s %08X: %.2f a render\n", key.first.c_str(), key.second,
                         static_cast<double>(count) / static_cast<double>(renders));
    }
};
ImportCounts g_imports;
void observe_import(std::string_view library, std::uint32_t nid, const psprecomp::AllegrexContext &ctx) {
    const bool sema = nid == 0x4E3A1105u || nid == 0x3F53E640u;
    if (sema)
        ++g_imports.sema[{ctx.gpr[4], (g_imports.in_render && psprecomp::runtime_thread_uid() == g_imports.uid) ? 1 : 0, ctx.gpr[31],
                          psprecomp::runtime_thread_uid()}];
    // The list lock taken by the main thread outside rendu_image: who calls (stack scan for return addresses).
    static int chains = 0;
    if (nid == 0x4E3A1105u && ctx.gpr[4] == 0x1010u && !g_imports.in_render && g_imports.memory != nullptr && g_imports.renders > 100u &&
        psprecomp::runtime_thread_uid() == g_imports.uid && chains < 6) {
        ++chains;
        std::fprintf(stderr, "[render-lock] outside the render: ra %08X, stack:", ctx.gpr[31]);
        const std::uint32_t sp = ctx.gpr[29];
        int found = 0;
        for (std::uint32_t k = 0; k < 512u && found < 12; ++k) {
            const std::uint32_t v = g_imports.memory->load32(sp + 4u * k);
            if (v < 0x08804008u || v >= 0x08B00000u || (v & 3u) != 0u) continue;
            if ((g_imports.memory->load32(v - 8u) >> 26u) != 3u) continue;
            std::fprintf(stderr, " %08X", v);
            ++found;
        }
        std::fputc('\n', stderr);
    }
    if (!g_imports.in_render) return;
    const bool own = psprecomp::runtime_thread_uid() == g_imports.uid;
    if (g_imports.renders >= 400u && g_imports.renders < 403u)
        std::fprintf(stderr, "[render-seq] render %llu +%.3f ms %s %.*s %08X ra %08X a0 %08X\n", static_cast<unsigned long long>(g_imports.renders),
                     burnout::host_now_ms() - g_imports.start, own ? "own  " : "other", static_cast<int>(library.size()), library.data(), nid, ctx.gpr[31],
                     ctx.gpr[4]);
    if (!own) {
        ++g_imports.other;
        if (g_imports.pure) ++g_imports.pure_other;
        return;
    }
    ++g_imports.counts[{std::string(library), nid}];
    if (g_imports.pure) {
        ++g_imports.pure_own;
        if (g_imports.pure_own <= 20u)
            std::fprintf(stderr, "[render-pure] own import in the pure part: %.*s %08X ra %08X\n", static_cast<int>(library.size()), library.data(), nid,
                         ctx.gpr[31]);
    }
}
bool imports_wanted() {
    static const bool wanted = [] {
        const char *v = std::getenv("PSPRECOMP_BURNOUT_RENDER_IMPORTS");
        if (v == nullptr || *v == '\0' || *v == '0') return false;
        psprecomp::set_runtime_import_observer(&observe_import);
        return true;
    }();
    return wanted;
}
} // namespace

bool pure_mode() {
    static const bool on = [] {
        const char *v = std::getenv("PSPRECOMP_BURNOUT_RENDER_SPLIT_PURE");
        return v != nullptr && *v == '1';
    }();
    return on;
}
void data_enter(psprecomp::GuestMemory &memory, const psprecomp::AllegrexContext &ctx);

// rendu_image's entry: the S phase before it ends, R starts.
void render_split_enter(psprecomp::GuestMemory &memory, const psprecomp::AllegrexContext &ctx) {
    if (imports_wanted()) {
        g_imports.in_render = true;
        g_imports.uid = psprecomp::runtime_thread_uid();
        g_imports.memory = &memory;
        if (g_imports.renders == 100u)
            std::fprintf(stderr, "[render-imports] rendu_image called with ra %08X sp %08X a0 %08X a1 %08X\n", ctx.gpr[31], ctx.gpr[29], ctx.gpr[4], ctx.gpr[5]);
        ++g_imports.renders;
        g_imports.start = burnout::host_now_ms();
        return;
    }
    if (code_enter()) return;
    if (pure_mode()) return;  // R starts at the pure part instead
    data_enter(memory, ctx);
}

// The data mode's R start (rendu_image's entry, or its pure part with
// PSPRECOMP_BURNOUT_RENDER_SPLIT_PURE=1).
void data_enter(psprecomp::GuestMemory &memory, const psprecomp::AllegrexContext &ctx) {
    if (!setup(memory)) return;
    if (!g_probe.enabled && burnout::gl::frame_count() < g_probe.first) return;
    std::lock_guard lock(g_probe.mutex);
    if (g_probe.done >= g_probe.frames) return;
    if (g_probe.phase == 2) {
        protect_all(PAGE_READWRITE);
        close_frame();
        if (++g_probe.done == g_probe.frames) {
            g_probe.phase = 0;
            report();
            return;
        }
    }
    g_probe.enabled = true;
    std::fill(g_probe.r.begin(), g_probe.r.end(), 0u);
    std::fill(g_probe.s.begin(), g_probe.s.end(), 0u);
    std::fill(g_probe.foreign.begin(), g_probe.foreign.end(), 0u);
    const std::uint32_t sp = ctx.gpr[29];
    g_probe.stack_lo = (sp - 0x10000u) & ~(kPage - 1u);
    g_probe.stack_hi = sp + 0x4000u;
    g_probe.thread = GetCurrentThreadId();
    g_probe.phase = 1;
    protect_all(PAGE_NOACCESS);
}

// rendu_image after its last system call (0x088574F0 returned): the pure part starts.
void render_split_pure(psprecomp::GuestMemory &memory, const psprecomp::AllegrexContext &ctx) {
    if (pure_mode()) {
        data_enter(memory, ctx);
        return;
    }
    if (!g_imports.in_render || g_imports.pure) return;
    g_imports.pure = true;
    ++g_imports.pure_count;
    g_imports.pure_start = burnout::host_now_ms();
}

// rendu_image's return block: R ends, the next S starts.
void render_split_exit() {
    if (g_imports.in_render && g_imports.renders >= 400u && g_imports.renders < 403u)
        std::fprintf(stderr, "[render-seq] render %llu ends +%.3f ms\n", static_cast<unsigned long long>(g_imports.renders), burnout::host_now_ms() - g_imports.start);
    if (g_imports.in_render) {
        const double now = burnout::host_now_ms();
        g_imports.total_ms += now - g_imports.start;
        if (g_imports.pure) g_imports.pure_ms += now - g_imports.pure_start;
    }
    g_imports.pure = false;
    g_imports.in_render = false;
    if (g_code.active) {
        code_close();
        ++g_code.done;
        return;
    }
    if (!g_probe.enabled) return;
    std::lock_guard lock(g_probe.mutex);
    if (g_probe.phase != 1) return;
    protect_all(PAGE_READWRITE);
    for (std::uint32_t p = 0; p < g_probe.pages; ++p) {
        if (g_probe.foreign[p] || in_stack(p)) continue;
        if (g_probe.r[p] & kWrite) protect(p, PAGE_NOACCESS);
        else if (g_probe.r[p] & kRead) protect(p, PAGE_READONLY);
    }
    g_probe.phase = 2;
}

#else
void render_split_enter(psprecomp::GuestMemory &, const psprecomp::AllegrexContext &) {}
void render_split_exit() {}
void render_split_pure(psprecomp::GuestMemory &, const psprecomp::AllegrexContext &) {}
#endif

// patch_native.py hooks: rendu_image's return block, and its pure part's start.
void burnout_hook_08A374CC(psprecomp::GuestMemory &, psprecomp::AllegrexContext &) { render_split_exit(); }
void burnout_hook_08A370E8(psprecomp::GuestMemory &memory, psprecomp::AllegrexContext &ctx) { render_split_pure(memory, ctx); }
