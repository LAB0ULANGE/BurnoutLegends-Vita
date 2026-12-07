// Headless HLE for Burnout Legends (ULES00125).
//
// Threads are cooperative: every import runs at the outer dispatcher with the
// whole guest state in AllegrexContext, so a blocking kernel call saves the
// caller's context (resuming at $ra) and loads another thread's context.
//
// Time is virtual and deterministic. Guest work costs no virtual time; when no
// thread is runnable the clock jumps to the next event (vblank, delay expiry or
// audio buffer drain). Host time spent between two game frames is therefore the
// pure CPU cost of that frame, which is what the benchmark measures.
#include "core_load.hpp"
#include "movie.hpp"
#include "save_dialog.hpp"
#include "psp_savedata.hpp"
#include <cctype>
#include <map>
#include <sys/stat.h>
#include <chrono>
#include "burnout_hle.hpp"
#if defined(BURNOUT_SND_UNITS)
#include "snd_runtime.hpp"
#endif
#include "audio_out.hpp"
#include "burnout_bench.hpp"
#include "music.hpp"
#include "trax.hpp"
#include "sas_core.hpp"
#include "sas_worker.hpp"
#include "system_core.hpp"

#include "workload_stats.hpp"
#include "perf_counters.hpp"
#if defined(BURNOUT_GE_RENDER)
#include "ge_gl.hpp"
#include "car_records.hpp"  // gxm29: car_bones_precompute
#include "ge_render.hpp"
#include "thread_sync.hpp"
#if defined(__vita__)
#include <psp2/kernel/cpu.h>
#include <psp2/kernel/clib.h>
#include <pthread.h>
#endif
#include <thread>
#endif

#include "psprecomp/common.hpp"

#if defined(_MSC_VER)
#include <xmmintrin.h>
#endif
#include <algorithm>
#include <atomic>
#include <memory>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <iostream>
#include <map>
#include <optional>
#include <set>
#include <system_error>

#if defined(BURNOUT_VITA_PROFILE)
extern "C" volatile std::uint32_t psprecomp_profile_label;
#endif

namespace burnout::skid {
void join();  // skid_native.cpp: the vertices made on another core
}
namespace burnout::particles {
void join();  // particles_native.cpp: the particles made on another core
}

namespace burnout {
namespace {

using psprecomp::AllegrexContext;
using psprecomp::Runtime;
namespace fs = std::filesystem;

constexpr std::uint32_t kThreadReturnPc = 0x00000000u;
constexpr std::uint32_t kInterruptReturnPc = 0x00000004u;
constexpr std::uint32_t kGuestCallReturnPc = 0x00000008u;
constexpr std::uint32_t kUserRamEnd = 0x0A000000u;
constexpr std::uint32_t kVblankInterrupt = 30u;

constexpr std::uint32_t kErrorUnknownUid = 0x800200CBu;
constexpr std::uint32_t kErrorUnknownThread = 0x80020198u;
constexpr std::uint32_t kErrorUnknownSema = 0x80020199u;
constexpr std::uint32_t kErrorUnknownEventFlag = 0x8002019Au;
constexpr std::uint32_t kErrorNotDormant = 0x800201A4u;
constexpr std::uint32_t kErrorWaitTimeout = 0x800201A8u;
constexpr std::uint32_t kErrorSemaZero = 0x80020201u;
constexpr std::uint32_t kErrorSemaOverflow = 0x80020202u;
constexpr std::uint32_t kErrorEventFlagCondition = 0x8002021Cu;
constexpr std::uint32_t kErrorNoMemory = 0x80020190u;
constexpr std::uint32_t kErrorFileNotFound = 0x80010002u;
constexpr std::uint32_t kErrorBadFile = 0x80010009u;
constexpr std::uint32_t kErrorAudioBusy = 0x80260002u;
constexpr std::uint32_t kSavedataNoData = 0x80110307u;
constexpr std::uint32_t kUtilityUnsupported = 0x80110001u;

enum class ThreadState { Ready, Running, Waiting, Dormant };
enum class WaitKind { None, Delay, Sema, EventFlag, ThreadEnd, Vblank };

struct Thread {
    std::string name;
    std::uint32_t entry{};
    std::uint32_t priority{};
    std::uint32_t attr{};
    std::uint32_t stack_size{};
    std::uint32_t stack_block{};
    std::uint32_t stack_bottom{};
    std::uint32_t gp{};
    ThreadState state{ThreadState::Dormant};
    AllegrexContext ctx{};
    WaitKind wait{WaitKind::None};
    std::int32_t wait_id{};
    std::uint32_t wait_a{};
    std::uint32_t wait_b{};
    std::uint32_t wait_out{};
    std::uint32_t timeout_ptr{};
    std::uint64_t deadline{};  // 0 = none
    std::uint32_t exit_status{};
    double host_ms{};  // host time spent running this thread (thread_time_report)
    std::uint32_t wakeup_count{};
    std::int64_t ready_seq{};
};

struct Semaphore {
    std::string name;
    std::int32_t count{};
    std::int32_t max{};
};

struct EventFlag {
    std::string name;
    std::uint32_t attr{};
    std::uint32_t bits{};
};

struct MemoryBlock {
    std::uint32_t uid{};
    std::uint32_t address{};
    std::uint32_t size{};
    std::string name;
};

// An sceIoReadAsync in flight (2026-11-14): read on a thread of its own,
// the game runs on meanwhile and polls or waits, as on the PSP. Done before
// as a plain read, it stalled the emulation for the track's streaming reads
// (~8 ms/flip on average in Road Rage, in reads of tens of ms).
struct AsyncRead {
    std::atomic<bool> done{false};
    std::int64_t result{};
};

struct OpenFile {
    std::FILE *file{};
    std::string psp_path;
    std::int64_t async_result{};
    std::shared_ptr<AsyncRead> pending;
    std::uint32_t riff_key{};  // an added EA Trax track's stand-in: its RIFF size field (trax.cpp)
};

struct DirectoryItem {
    std::string name;
    fs::path path;
    bool directory{};
    std::uint64_t size{};
};

struct OpenDirectory {
    std::vector<DirectoryItem> entries;
    std::size_t next{};
};

struct PendingInterrupt {
    std::uint32_t handler{};
    std::uint32_t a0{};
    std::uint32_t a1{};
    std::uint32_t a2{};
};

struct SubInterrupt {
    std::uint32_t handler{};
    std::uint32_t arg{};
    bool enabled{};
};

struct AudioChannel {
    bool reserved{};
    std::uint32_t samples{};
    std::uint64_t busy_until{};
    bool mono{};
};

struct GeCallback {
    std::uint32_t signal_func{};
    std::uint32_t signal_arg{};
    std::uint32_t finish_func{};
    std::uint32_t finish_arg{};
};

struct GeList {
    std::uint32_t pc{};
    std::uint32_t stall{};
    std::int32_t callback{-1};
    std::uint32_t base{};
    std::uint32_t offset{};
    std::vector<std::uint32_t> call_stack;
    bool done{};
};

struct UtilityDialog {
    std::uint32_t status{};
    std::uint32_t params{};
    std::uint32_t result{};
};

// A guest function invoked from an import (e.g. the MPEG ringbuffer read
// callback). It runs on the calling thread; on return to kGuestCallReturnPc the
// caller resumes at its $ra with the import result computed from the callee's v0.
struct GuestCallFrame {
    AllegrexContext caller{};
    std::function<std::uint32_t(Runtime &, std::uint32_t callee_v0)> on_return;
};

struct MpegRingbuffer {
    std::uint32_t address{};
    bool end_of_stream{};
};

// A movie played through sceMpeg: decoded on the host from the PSMF file the
// game last opened (its ringbuffer stream is only drained).
struct MpegMovie {
    std::unique_ptr<movie::Movie> movie;
    std::vector<std::uint8_t> frame;   // last decoded, RGBA8888 480x272
    std::uint32_t pixel_mode{3u};      // sceMpegAvcDecodeMode: 3 = 8888, 0 = 565, 1 = 5551, 2 = 4444
    std::uint32_t units{};             // access units handed out
    std::uint32_t past_end{};          // "no data" answers since the last frame
    bool title_logo{};                 // its logo shown over it (set_title_logo)
};

// A title movie with a "<name>_logo.png" beside it (PC: the movie carries no
// logo, a sharp one is drawn at the window's resolution): shown over it, where
// make_title_movie.py lays it by default (260 px wide, top at 85, centred).
bool show_title_logo(const std::string &movie_path) {
#if defined(BURNOUT_GE_RENDER)
    const std::size_t dot = movie_path.find_last_of('.');
    if (dot == std::string::npos) return false;
    const std::string png = movie_path.substr(0, dot) + "_logo.png";
    struct stat info{};
    if (stat(png.c_str(), &info) != 0) return false;
    gl::set_title_logo(png, 240.0f, 85.0f, 260.0f);  // 2.0 logo (2026-11-13): 15 px higher, clear of the START line
    std::fprintf(stderr, "[movie] logo %s\n", png.c_str());
    return true;
#else
    (void)movie_path;
    return false;
#endif
}

void hide_title_logo() {
#if defined(BURNOUT_GE_RENDER)
    gl::set_title_logo(std::string(), 0.0f, 0.0f, 0.0f);
#endif
}

// Movie cost on the emulation thread, logged every 150 frames: decode
// (hardware decoder and copy out) and colour conversion into VRAM.
void movie_time(int which, std::chrono::steady_clock::time_point started) {
    static double total[2]{};
    static std::uint32_t count[2]{};
    total[which] += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    if (++count[which] == 150u) {
        std::fprintf(stderr, "[movie] %s %.2f ms/frame\n", which == 0 ? "decode" : "csc", total[which] / 150.0);
        total[which] = 0.0;
        count[which] = 0u;
    }
}

// "No data" answers past a movie's last frame before it starts over.
constexpr std::uint32_t kMovieLoopAfter = 8u;

struct Kernel {
    HleOptions options;
    HleObserver observer;

    std::uint64_t time_us{};
    std::uint64_t vblanks{};
    std::uint64_t next_vblank_us{kVblankPeriodUs};
    std::uint64_t idle_vblanks{};

    std::int32_t next_uid{0x1000};
    std::map<std::int32_t, Thread> threads;
    std::int32_t current{-1};
    std::int64_t ready_seq{};
    std::int64_t preempt_seq{};

    std::map<std::int32_t, Semaphore> semaphores;
    std::map<std::int32_t, EventFlag> event_flags;
    std::set<std::int32_t> callbacks;

    std::vector<MemoryBlock> blocks;  // sorted by address
    std::uint32_t arena_low{};
    std::uint32_t arena_high{kUserRamEnd};
    std::uint32_t interrupt_stack_top{};

    std::map<std::int32_t, OpenFile> files;
    std::map<std::int32_t, OpenDirectory> directories;
    std::int32_t next_fd{3};
    // UMD directory entries carry the file's start sector in st_private[0] and
    // the game indexes its file table by it. Sectors are synthesized: unique,
    // stable for a run and laid out like a mastered disc.
    std::map<std::string, std::uint32_t> lba_by_path;
    std::map<std::uint32_t, fs::path> path_by_lba;
    std::uint32_t next_lba{0x8000u};

    std::deque<PendingInterrupt> pending_interrupts;
    std::map<std::uint32_t, std::map<std::uint32_t, SubInterrupt>> sub_interrupts;
    bool in_interrupt{};
    bool interrupted_valid{};
    AllegrexContext interrupted{};
    std::int32_t interrupted_uid{-1};

    std::array<AudioChannel, 8> audio{};
    std::uint32_t sas_grain{256u};

    std::map<std::int32_t, GeCallback> ge_callbacks;
    std::map<std::int32_t, GeList> ge_lists;
    std::int32_t next_ge_callback{0};
    std::int32_t next_ge_list{0};
    std::uint64_t ge_lists_submitted{};
    std::uint64_t ge_commands_scanned{};

    UtilityDialog savedata;
    UtilityDialog msg_dialog;
    UtilityDialog netconf;
    UtilityDialog game_sharing;

    std::map<std::int32_t, std::vector<GuestCallFrame>> guest_calls;
    std::map<std::uint32_t, MpegRingbuffer> mpeg_ringbuffers;    // by ringbuffer address
    std::map<std::uint32_t, std::uint32_t> mpeg_ringbuffer_of;   // mpeg handle -> ringbuffer
    std::map<std::uint32_t, MpegMovie> mpeg_movies;              // by mpeg handle
    std::string movie_path;                                      // host path of the last .pmf opened
    std::string loaded_save;                                     // save name loaded or written this session
    struct SavePending {                                         // a list dialog waiting for the player's choice
        bool active{};
        std::uint32_t params{}, mode{};
        std::string game, file;
        std::vector<std::string> list;                           // the game's save names
        std::vector<std::string> names;                          // per dialog slot ("" = another version's save)
        std::vector<fs::path> folders;                           // per dialog slot
    } save_pending;
    std::map<std::string, fs::path> save_alias;                  // save played under a name of the game's list -> its folder

    std::set<std::pair<std::string, std::uint32_t>> implemented;
    std::map<std::string, std::uint64_t> stub_calls;
};

Kernel k;

std::uint32_t arg(const AllegrexContext &ctx, unsigned index) {
    // Allegrex EABI: a0-a3 then t0-t3 carry the first eight words.
    return ctx.gpr[index < 4u ? 4u + index : 8u + (index - 4u)];
}

void ret(AllegrexContext &ctx, std::uint32_t value) { ctx.gpr[2] = value; }

void ret64(AllegrexContext &ctx, std::uint64_t value) {
    ctx.gpr[2] = static_cast<std::uint32_t>(value);
    ctx.gpr[3] = static_cast<std::uint32_t>(value >> 32u);
}

void store64(Runtime &rt, std::uint32_t address, std::uint64_t value) {
    rt.memory().store32(address, static_cast<std::uint32_t>(value));
    rt.memory().store32(address + 4u, static_cast<std::uint32_t>(value >> 32u));
}

void log_line(const std::string &line) {
    if (k.options.verbose) std::cerr << "[hle] " << line << "\n";
}

bool trace_hle_enabled() {
    static const bool enabled = std::getenv("BURNOUT_TRACE_HLE") != nullptr;
    return enabled;
}

#if defined(PERF_COUNTERS)
// Host time of each import on the emulation thread, and the part of it inside
// interrupt handlers (PERF_LOG 2026-11-13: the vblank handler 0x08A37B94
// costs ~0.05 ms on the PC, 1.6-6 ms on the Vita). Reported by
// thread_time_report.
struct HleTime {
    double ms{}, interrupt_ms{};
    std::uint32_t calls{};
};
std::map<std::uint32_t, HleTime> g_hle_times;
bool in_interrupt_slice();
// gxm118 (measure): the game's SND thread (0x08A73C20, core 0) cut at its
// imports: for each import, the guest code that ran before it since the
// previous one (or since the thread was switched in) and the import itself,
// up to the switch when it blocks. Vita snd_probe.txt, PC
// PSPRECOMP_BURNOUT_SND_PROBE=1. Reported by thread_time_report.
struct SndSegment {
    double guest_ms{}, hle_ms{};
    std::uint32_t calls{};
};
std::map<std::uint32_t, SndSegment> g_snd_segments;
struct SndProbe {
    double last_end{}, pending_started{};
    std::uint32_t pending_nid{};
} g_snd_probe;
bool snd_probe_wanted() {
    static const bool on = [] {
#if defined(__vita__)
        std::FILE *f = std::fopen("ux0:data/burnout/snd_probe.txt", "rb");
        if (f != nullptr) std::fclose(f);
        return f != nullptr;
#else
        const char *v = std::getenv("PSPRECOMP_BURNOUT_SND_PROBE");
        return v != nullptr && std::atoi(v) != 0;
#endif
    }();
    return on;
}
bool snd_probe_current();   // the running guest thread is SND, outside interrupts
double snd_probe_slice_started();
#endif

bool snd_closure_wanted();
int snd_closure_kind();
void reg(Runtime &rt, const char *library, std::uint32_t nid, Runtime::HleFunction function) {
    k.implemented.emplace(library, nid);
    if (snd_closure_wanted()) {  // measure: the imports the SND thread calls, each said once (stub address, ra)
        function = [nid, library, inner = std::move(function)](Runtime &r, AllegrexContext &ctx) {
            static std::set<std::uint64_t> seen;
            if (snd_closure_kind() == 0 && seen.insert((static_cast<std::uint64_t>(nid) << 32u) | ctx.pc).second)
                std::fprintf(stderr, "[sndclosure] import %s %08X pc %08X ra %08X a0 %08X a1 %08X\n", library, static_cast<unsigned>(nid),
                             static_cast<unsigned>(ctx.pc), static_cast<unsigned>(ctx.gpr[31]), static_cast<unsigned>(ctx.gpr[4]),
                             static_cast<unsigned>(ctx.gpr[5]));
            inner(r, ctx);
        };
    }
#if defined(PERF_COUNTERS)
    function = [nid, inner = std::move(function)](Runtime &r, AllegrexContext &ctx) {
        const bool interrupt = in_interrupt_slice();
        const double started = host_now_ms();
        const bool snd = snd_probe_wanted() && snd_probe_current();
        if (snd) {
            SndSegment &segment = g_snd_segments[nid];
            segment.guest_ms += started - std::max(g_snd_probe.last_end, snd_probe_slice_started());
            ++segment.calls;
            g_snd_probe.pending_nid = nid;
            g_snd_probe.pending_started = started;
        }
        inner(r, ctx);
        if (snd && g_snd_probe.pending_nid == nid) {  // not switched out (close_slice takes it then)
            g_snd_probe.last_end = host_now_ms();
            g_snd_segments[nid].hle_ms += g_snd_probe.last_end - started;
            g_snd_probe.pending_nid = 0u;
        }
        HleTime &time = g_hle_times[nid];
        const double ms = host_now_ms() - started;
        time.ms += ms;
        if (interrupt) time.interrupt_ms += ms;
        ++time.calls;
    };
#endif
    if (trace_hle_enabled()) {
        const std::string name = rt.nids().resolve(library, nid).value_or(psprecomp::hex32(nid));
        function = [name, inner = std::move(function)](Runtime &r, AllegrexContext &ctx) {
            const std::int32_t uid = k.current;
            std::cerr << "[call] vb=" << k.vblanks << " t=" << uid << " " << name << "("
                      << psprecomp::hex32(ctx.gpr[4]) << ", " << psprecomp::hex32(ctx.gpr[5]) << ", "
                      << psprecomp::hex32(ctx.gpr[6]) << ", " << psprecomp::hex32(ctx.gpr[7]) << ") ra="
                      << psprecomp::hex32(ctx.gpr[31]);
            inner(r, ctx);
            if (k.current == uid) std::cerr << " -> " << psprecomp::hex32(ctx.gpr[2]) << "\n";
            else std::cerr << " -> switch to " << k.current << "\n";
        };
    }
#if defined(BURNOUT_VITA_PROFILE)
    // Attribute samples taken inside an import to its NID, and the host work
    // after it (dispatch, scheduling) to a runtime marker, until the next block.
    function = [nid, inner = std::move(function)](Runtime &r, AllegrexContext &ctx) {
        psprecomp_profile_label = nid;
        inner(r, ctx);
        psprecomp_profile_label = 0xEEEEEEEEu;
    };
#endif
    rt.register_hle(library, nid, std::move(function));
}

void reg_value(Runtime &rt, const char *library, std::uint32_t nid, std::uint32_t value) {
    reg(rt, library, nid, [value](Runtime &, AllegrexContext &ctx) { ret(ctx, value); });
}

std::int32_t new_uid() { return k.next_uid++; }

Thread *find_thread(std::int32_t uid) {
    if (uid == 0) uid = k.current;
    const auto it = k.threads.find(uid);
    return it == k.threads.end() ? nullptr : &it->second;
}

// ---------------------------------------------------------------- memory

std::optional<std::uint32_t> allocate(std::uint32_t size, std::uint32_t type, std::uint32_t hint,
                                      std::string name) {
    size = (size + 0xFFu) & ~0xFFu;
    if (size == 0u) size = 0x100u;
    struct Gap { std::uint32_t start, end; };
    std::vector<Gap> gaps;
    std::uint32_t cursor = k.arena_low;
    for (const auto &block : k.blocks) {
        if (block.address > cursor) gaps.push_back({cursor, block.address});
        cursor = std::max(cursor, block.address + block.size);
    }
    if (k.arena_high > cursor) gaps.push_back({cursor, k.arena_high});

    std::optional<std::uint32_t> address;
    if (type == 2u) {  // PSP_SMEM_Addr
        for (const auto &gap : gaps) {
            if (hint >= gap.start && hint + size <= gap.end) { address = hint; break; }
        }
    } else if (type == 1u) {  // PSP_SMEM_High
        for (auto it = gaps.rbegin(); it != gaps.rend(); ++it) {
            if (it->end - it->start >= size) { address = it->end - size; break; }
        }
    } else {
        for (const auto &gap : gaps) {
            if (gap.end - gap.start >= size) { address = gap.start; break; }
        }
    }
    if (!address) return std::nullopt;
    MemoryBlock block{static_cast<std::uint32_t>(new_uid()), *address, size, std::move(name)};
    k.blocks.insert(std::upper_bound(k.blocks.begin(), k.blocks.end(), block,
                                     [](const auto &a, const auto &b) { return a.address < b.address; }),
                    block);
    return *address;
}

std::uint32_t block_uid_at(std::uint32_t address) {
    for (const auto &block : k.blocks)
        if (block.address == address) return block.uid;
    return 0u;
}

void free_block(std::uint32_t uid) {
    k.blocks.erase(std::remove_if(k.blocks.begin(), k.blocks.end(),
                                  [uid](const auto &b) { return b.uid == uid; }),
                   k.blocks.end());
}

std::uint32_t max_free() {
    std::uint32_t best = 0u, cursor = k.arena_low;
    for (const auto &block : k.blocks) {
        if (block.address > cursor) best = std::max(best, block.address - cursor);
        cursor = std::max(cursor, block.address + block.size);
    }
    if (k.arena_high > cursor) best = std::max(best, k.arena_high - cursor);
    return best;
}

// ---------------------------------------------------------------- scheduler

void dispatch_next(Runtime &rt, AllegrexContext &ctx);

void make_ready(Thread &thread, std::uint32_t result) {
    thread.ctx.gpr[2] = result;
    thread.state = ThreadState::Ready;
    thread.wait = WaitKind::None;
    thread.deadline = 0u;
    thread.ready_seq = k.ready_seq++;
}

void suspend_current(const AllegrexContext &ctx, WaitKind wait, std::uint64_t deadline = 0u) {
    Thread *thread = find_thread(k.current);
    if (thread == nullptr) return;
    thread->ctx = ctx;
    thread->ctx.pc = ctx.gpr[31];
    thread->ctx.gpr[2] = 0u;
    thread->state = ThreadState::Waiting;
    thread->wait = wait;
    thread->deadline = deadline;
}

Thread *best_ready(std::int32_t *uid_out) {
    Thread *best = nullptr;
    for (auto &[uid, thread] : k.threads) {
        if (thread.state != ThreadState::Ready) continue;
        if (best == nullptr || thread.priority < best->priority ||
            (thread.priority == best->priority && thread.ready_seq < best->ready_seq)) {
            best = &thread;
            *uid_out = uid;
        }
    }
    return best;
}

// Interrupt handler time by handler address (thread_time_report).
struct InterruptTime {
    double ms{};
    std::uint32_t count{};
};
std::map<std::uint32_t, InterruptTime> g_interrupt_times;
std::uint32_t g_interrupt_handler{};

void start_interrupt(AllegrexContext &ctx) {
    const PendingInterrupt pending = k.pending_interrupts.front();
    g_interrupt_handler = pending.handler;
    ++g_interrupt_times[pending.handler].count;
    k.pending_interrupts.pop_front();
    k.in_interrupt = true;
    ctx.gpr[4] = pending.a0;
    ctx.gpr[5] = pending.a1;
    ctx.gpr[6] = pending.a2;
    ctx.gpr[28] = k.options.module_gp;
    ctx.gpr[29] = k.interrupt_stack_top;
    ctx.gpr[31] = kInterruptReturnPc;
    ctx.pc = pending.handler;
    psprecomp::set_runtime_thread_identity(-2, "interrupt");
}

void wake_wait_timeout(Thread &thread) {
    if (thread.timeout_ptr != 0u) thread.timeout_ptr = 0u;
    make_ready(thread, kErrorWaitTimeout);
}

// ---------------------------------------------------------------------------
// Native SND_SAS (2026-11-24, game sound off core 0, PERF_LOG "Son du jeu en
// natif"): the game's SND_SAS thread (0x08A738FC) runs as a host thread
// (Vita: the system core) instead of a guest thread on the emulation core.
// Each grain it does what the game's loop does: the 32 voice slots at
// 0x08ED7A9C (volume/pitch updates, position count), __sceSasCore into the
// game's double buffer, output on the game's channel 1. The SAS state then
// has one owner: every SAS call of the game (setters, end flags, envelope
// heights) takes g_snd_sas_mutex and works on the voices being mixed, as on
// the PSP where SND_SAS (priority 17) preempts the game at any point.
// Grains are paced by the emulation's time (published at each process_time).
// Vita: on unless ux0:data/burnout/no_native_snd_sas.txt; PC: with
// PSPRECOMP_BURNOUT_NATIVE_SND_SAS=1.
namespace snd_native {
constexpr std::uint32_t kSasThreadEntry = 0x08A738FCu;
constexpr std::uint32_t kVoiceSlots = 0x08ED7A9Cu;   // 32 x 0x18
constexpr std::uint32_t kQuit = 0x08ED7A98u;          // the sound threads end when not 0
constexpr std::uint32_t kBufferIndex = 0x08ED7A90u;   // which of the two grains
constexpr std::uint32_t kBuffers = 0x08ED7A88u;       // two grain addresses
constexpr std::uint32_t kSasReady = 0x08BF8D00u;      // the wrapper's "SAS initialised"
constexpr std::uint32_t kChannelHandles = 0x08BF8CCCu;  // the wrapper's channel table
// gxm41: the sound lock as a spin lock (the holder, the native SND_SAS
// thread on another core, keeps it one voice at a time: a few us). The
// kernel mutex put core 0 to sleep and woke it again at each SAS call that
// found it taken (SetVolume ~2.6 % of core 0 in the player's race).
// Vita no_sas_spin.txt: the kernel mutex as before.
class SoundMutex {
public:
    void lock() {
        if (!spin_) {
#if defined(__vita__)
            if (sceKernelTryLockMutex(kernel_.id(), 1) >= 0) return;
            ++contended_;
#endif
            kernel_.lock();
            return;
        }
        if (!flag_.test_and_set(std::memory_order_acquire)) return;
        ++contended_;
        std::uint32_t spins = 0u;
        while (flag_.test_and_set(std::memory_order_acquire)) {
            if (++spins > 20000u) {
                // The holder was put aside: let it run. A real sleep: with two
                // holders on the system core (SND_SAS at priority 70, the
                // game's SND thread at 72), the first spinning for a lock
                // the second holds never lets it run again (gxm141 froze the
                // Vita; host_sleep_ms(0) was no sleep at all).
                host_sleep_ms(0.05);
                spins = 0u;
            }
        }
    }
    void unlock() {
        if (!spin_) kernel_.unlock();
        else flag_.clear(std::memory_order_release);
    }
    std::uint64_t contended() const { return contended_; }
    bool spin() const { return spin_; }

private:
    const bool spin_ = [] {
#if defined(__vita__)
        std::FILE *f = std::fopen("ux0:data/burnout/no_sas_spin.txt", "rb");
        if (f != nullptr) std::fclose(f);
        return f == nullptr;
#else
        return true;
#endif
    }();
    SyncMutex kernel_{"snd_sas"};
    std::atomic_flag flag_ = ATOMIC_FLAG_INIT;
    std::uint64_t contended_{};
};
SoundMutex g_mutex;
std::atomic<bool> g_active{false};
std::atomic<bool> g_stop{false}, g_ended{false};  // the run is over (PC); the thread has left
std::atomic<std::uint64_t> g_time_us{0u};
psprecomp::GuestMemory *g_memory{};
std::atomic<std::uint64_t> g_busy_us{0u}, g_grains{0u};

bool wanted() {
    static const bool on = [] {
#if defined(__vita__)
        std::FILE *f = std::fopen("ux0:data/burnout/no_native_snd_sas.txt", "rb");
        if (f != nullptr) std::fclose(f);
        return f == nullptr;
#else
        const char *v = std::getenv("PSPRECOMP_BURNOUT_NATIVE_SND_SAS");
        return v != nullptr && std::atoi(v) != 0;
#endif
    }();
    return on;
}

// Measure: snd_dump.txt writes what the game's SND thread outputs (its
// channel, not the SAS grains) to ux0:data/burnout/snd_dump.raw, 150 s at
// most, each buffer after a header (channel, bytes, emulated time in ms):
// compared by numbers between the SND thread on the host and in the emulation.
void output_dump(std::uint32_t channel, const std::uint8_t *data, std::uint32_t bytes) {
#if defined(__vita__)
    static std::FILE *dump = [] {
        std::FILE *f = std::fopen("ux0:data/burnout/snd_dump.txt", "rb");
        if (f == nullptr) return static_cast<std::FILE *>(nullptr);
        std::fclose(f);
        return std::fopen("ux0:data/burnout/snd_dump.raw", "wb");
    }();
    static std::uint64_t written = 0u;
    if (dump == nullptr || data == nullptr) return;
    const std::uint32_t header[3]{channel, bytes, static_cast<std::uint32_t>(g_time_us.load(std::memory_order_relaxed) / 1000u)};
    std::fwrite(header, 4u, 3u, dump);
    std::fwrite(data, 1u, bytes, dump);
    written += bytes;
    if (written >= 44100ull * 4u * 150u) {
        std::fclose(dump);
        dump = nullptr;
    }
#else
    (void)channel; (void)data; (void)bytes;
#endif
}

std::uint32_t load32(std::uint32_t address) { return g_memory->load32(address); }
std::int32_t load32s(std::uint32_t address) { return static_cast<std::int32_t>(g_memory->load32(address)); }
float loadf(std::uint32_t address) { return std::bit_cast<float>(g_memory->load32(address)); }

// The game's volume update 0x08A72F70 (same float order: single-precision
// products left to right, truncated), then its SetVolume. Under g_mutex.
void voice_volume(std::uint32_t object) {
    const std::uint32_t b = 0x08ED7388u + object * 0x2Cu;  // pan pair at +0/+4, results at +0x1C..+0x28
    const std::int32_t voice = load32s(b + 0x18u);
    if (voice == -1) return;
    const std::uint32_t owner = load32(0x08ED6CDCu) + object * 0x90u;
    const std::uint32_t slot = kVoiceSlots + static_cast<std::uint32_t>(voice) * 0x18u;
    const float level = loadf(owner + 0x48u);
    const float f5 = level * static_cast<float>(static_cast<std::int8_t>(g_memory->load8(owner + 0x5Fu)));
    const float b0 = loadf(b), b4 = loadf(b + 4u);
    constexpr float k3225 = 32.25f;
    const auto store = [](std::uint32_t at, float value) { g_memory->store32(at, static_cast<std::uint32_t>(static_cast<std::int32_t>(value))); };
    store(b + 0x1Cu, (f5 * b4) * k3225);
    store(b + 0x20u, (f5 * b0) * k3225);
    const float v8 = static_cast<float>(load32s(slot + 8u));
    store(b + 0x24u, ((level * b4) * v8) * k3225);
    store(b + 0x28u, ((level * b0) * v8) * k3225);
    if (load32(slot + 0x14u) != 0u && load32(kSasReady) != 0u)
        sas::set_volume(voice, load32s(b + 0x1Cu), load32s(b + 0x20u));
}

// One pass of the game's SND_SAS loop body over the 32 slots. Under g_mutex.
void voice_pass() {
    const bool ready = load32(kSasReady) != 0u;
    for (std::uint32_t i = 0; i < 32u; ++i) {
        const std::uint32_t p = kVoiceSlots + i * 0x18u;
        std::int32_t pitch = load32s(p + 0x14u);
        if (g_memory->load8(p + 3u) != 0u) {
            if (pitch == 0) {
                pitch = 1;
                if (ready) sas::set_volume(static_cast<int>(i), 0, 0);
            }
            const std::uint8_t flags = g_memory->load8(p + 3u);
            if ((flags & 2u) != 0u && load32s(p + 4u) != -1) voice_volume(load32(p + 4u));
            if (ready) sas::set_pitch(static_cast<int>(i), static_cast<std::uint32_t>(pitch));
            g_memory->store8(p + 3u, 0u);
        }
        std::uint32_t at = load32(p + 0xCu) + static_cast<std::uint32_t>(pitch) * 0x100u;
        if (load32(p + 0x10u) < at) at = load32(p + 0x10u);
        g_memory->store32(p + 0xCu, at);
        const std::int8_t count = static_cast<std::int8_t>(g_memory->load8(p));
        if (count > 0 && count < 4) g_memory->store8(p, static_cast<std::uint8_t>(count + 1));
    }
}

void run() {
    std::uint64_t next_us = 0u;
    while (!g_stop.load(std::memory_order_relaxed) && load32(kQuit) == 0u) {
        const std::uint32_t channel = load32(kChannelHandles + 4u);
        const std::uint32_t grain = k.sas_grain;
        if (load32(kSasReady) == 0u || channel >= k.audio.size() || !k.audio[channel].reserved || grain == 0u) {
            static int told = 0;
            if (told++ % 50 == 0)
                std::fprintf(stderr, "[snd] native SND_SAS waiting: sas ready %u, channel %u, grain %u\n", load32(kSasReady), channel, grain);
            host_sleep_ms(2.0);
            continue;
        }
        // Paced like the guest's blocking output: one grain per its length
        // of emulated time (scaled by the host queue's pace).
        const std::uint64_t now = g_time_us.load(std::memory_order_relaxed);
        if (next_us == 0u || next_us + 200000u < now) next_us = now;  // start, or far behind (a load)
        if (now < next_us) {
            host_sleep_ms(1.0);
            continue;
        }
        const double started = host_now_ms();
        const std::uint32_t index = load32(kBufferIndex) & 1u;
        const std::uint32_t out = load32(kBuffers + index * 4u);
        {
            static int told = 0;
            if (told++ < 3) std::fprintf(stderr, "[snd] native SND_SAS grain: buffer %08X, channel %u, %u samples, time %llu\n", out, channel, k.audio[channel].samples, static_cast<unsigned long long>(now));
        }
        {
            std::lock_guard lock(g_mutex);
            voice_pass();
        }
        if (out != 0u && (out & 0x3Fu) == 0u && g_memory->contains(out, grain * 4u)) {
            // gxm19: locked voice by voice (the game's SAS calls on core 0
            // waited for whole grains). The mix buffer is this thread's.
            // no_sas_steps.txt: the whole grain under one lock, as before.
            static const bool steps = [] {
#if defined(__vita__)
                std::FILE *f = std::fopen("ux0:data/burnout/no_sas_steps.txt", "rb");
                if (f != nullptr) std::fclose(f);
                return f == nullptr;
#else
                return true;
#endif
            }();
            auto *samples = reinterpret_cast<std::int16_t *>(g_memory->raw_pointer(out, grain * 4u));
            if (steps) {
                sas::mix_begin();
                for (int i = 0; i < sas::voice_count(); ++i) {
                    std::lock_guard lock(g_mutex);
                    sas::mix_one(i);
                }
                sas::mix_end(samples);
            } else {
                std::lock_guard lock(g_mutex);
                sas::mix(samples);
            }
#if defined(__vita__)
            // Measure: sas_dump.txt writes the first 240 s of mixed grains
            // (stereo 16-bit, 44.1 kHz) to ux0:data/burnout/sas_dump.raw, for
            // checks by numbers (levels, silences, jumps).
            static std::FILE *dump = [] {
                std::FILE *f = std::fopen("ux0:data/burnout/sas_dump.txt", "rb");
                if (f == nullptr) return static_cast<std::FILE *>(nullptr);
                std::fclose(f);
                return std::fopen("ux0:data/burnout/sas_dump.raw", "wb");
            }();
            static std::uint64_t dumped = 0u;
            if (dump != nullptr) {
                std::fwrite(samples, 4u, grain, dump);
                dumped += grain;
                if (dumped >= 44100ull * 240u) {
                    std::fclose(dump);
                    dump = nullptr;
                }
            }
#endif
        }
        if (out != 0u && g_memory->contains(out, grain * 4u)) {
            const auto &ch = k.audio[channel];
            audio::submit(channel, reinterpret_cast<const std::int16_t *>(g_memory->raw_pointer(out, ch.samples * (ch.mono ? 2u : 4u))),
                          ch.samples, !ch.mono, 0x8000u, 0x8000u);
        }
        g_memory->store32(kBufferIndex, index ^ 1u);
        next_us += static_cast<std::uint64_t>(static_cast<double>(k.audio[channel].samples) * 1000000.0 / 44100.0 * audio::pace(channel));
        g_busy_us.fetch_add(static_cast<std::uint64_t>((host_now_ms() - started) * 1000.0), std::memory_order_relaxed);
        g_grains.fetch_add(1u, std::memory_order_relaxed);
    }
    if (!g_stop) std::fprintf(stderr, "[snd] native SND_SAS ended (the game's quit flag)\n");
    g_ended = true;
}

// End of the run: the thread stops before the guest memory goes.
void stop() {
    if (!g_active) return;
    g_stop = true;
    for (int i = 0; i < 200 && !g_ended; ++i) host_sleep_ms(1.0);
}

#if defined(__vita__)
void *thread_main(void *) {
    const bool system_core = move_to_system_core(SCE_KERNEL_CPU_MASK_USER_2);
    sceKernelChangeThreadPriority(sceKernelGetThreadId(), 70);
    core_load::register_current_thread("snd_sas");
    std::fprintf(stderr, "[snd] native SND_SAS on %s\n", system_core ? "the system core (3)" : "core 2");
    run();
    return nullptr;
}
#endif

// Emulation thread, at the game's sceKernelStartThread of SND_SAS.
bool start(psprecomp::GuestMemory &memory) {
    if (g_active || !wanted() || !audio::enabled()) return false;
    g_memory = &memory;
    g_time_us = k.time_us;
    // One bank of voices: the emulation thread's SAS calls work on it too.
    sas_worker::drain();
    sas::set_state_only(false);
    g_active = true;
#if defined(__vita__)
    pthread_t thread;
    if (pthread_create(&thread, nullptr, thread_main, nullptr) != 0) {
        g_active = false;
        return false;
    }
    pthread_detach(thread);
#else
    std::thread(run).detach();
#endif
    std::fprintf(stderr, "[snd] SND_SAS runs natively (no_native_snd_sas.txt turns it off)\n");
    return true;
}
bool active() noexcept { return g_active.load(std::memory_order_relaxed); }
} // namespace snd_native

#if defined(BURNOUT_SND_UNITS)
// gxm141: the game's SND thread (0x08A73C20: sequencer of the 40 objects,
// mixing of the streamed voices, output of its 2 channels; ~0.55 ms a frame
// of core 0) on a host thread of its own. Its code is a second copy of the
// translated units it runs (snd_runtime.hpp, make_snd_units.py); its imports
// are served here without the emulation's scheduler. The sound lock (the
// game's semaphore, taken ~16 times a frame by the game's thread) is tied to
// a host lock: held by the emulation's side while the semaphore's count is
// 0, by this thread between its WaitSema and SignalSema.
// Needs the native SND_SAS (the SAS calls then lock by themselves).
// Vita: on unless ux0:data/burnout/no_snd_thread.txt; PC: with
// PSPRECOMP_BURNOUT_SND_THREAD=1.
namespace snd_host {
constexpr std::uint32_t kEntry = 0x08A73C20u;
constexpr std::uint32_t kStubGetThreadId = 0x08A9EE78u, kStubWaitSema = 0x08A9EEC0u, kStubSignalSema = 0x08A9EEB8u,
                        kStubDelay = 0x08A9EEA0u, kStubTick = 0x08A9F018u, kStubDataLen = 0x08A9ED70u,
                        kStubOutputPanned = 0x08A9ED50u, kStubSasEndFlag = 0x08A9ECB8u, kStubSasKeyOff = 0x08A9ED10u;
// The game's sound semaphore between the two sides. Either side may keep it a
// long time (the game across a blocking call, a load), so a waiter spins a
// moment and then sleeps: gxm141 used the SAS spin lock, and this thread
// (priority 72 on the system core) spinning under a long hold starved the
// lists thread and the system's own threads; the Vita stopped answering.
class HoldLock {
public:
    void lock() {
        std::uint32_t spins = 0u;
        while (flag_.test_and_set(std::memory_order_acquire)) {
            if (++spins > 2000u) {
                host_sleep_ms(0.25);
                sleeps_.fetch_add(1u, std::memory_order_relaxed);
            }
        }
    }
    void unlock() { flag_.clear(std::memory_order_release); }
    std::uint64_t sleeps() const { return sleeps_.load(std::memory_order_relaxed); }

private:
    std::atomic_flag flag_ = ATOMIC_FLAG_INIT;
    std::atomic<std::uint64_t> sleeps_{0u};
};
HoldLock g_lock;
std::atomic<std::int32_t> g_sema{-1};    // its uid, learnt at this thread's first WaitSema
std::atomic<int> g_sync{0};              // 1: this thread waits for the emulation's side to take its part (sync), 2: done
bool g_holding{};                        // this thread, between its WaitSema and SignalSema
bool g_emulation_holds{};                // emulation thread only
double g_emulation_since{}, g_emulation_longest_ms{};  // its holds, host time
std::uint64_t g_emulation_holds_count{}, g_emulation_long_holds{};  // all, and those over 2 ms
std::atomic<bool> g_active{false}, g_ended{false};
std::atomic<std::uint64_t> g_busy_us{0u}, g_loops{0u}, g_waited_us{0u};
psprecomp::Runtime *g_runtime{};
AllegrexContext g_ctx;
std::int32_t g_uid{-1};

bool wanted() {
    static const bool on = [] {
#if defined(__vita__)
        // Off unless asked for: gxm141 froze the Vita, gxm143 lost the sound (2026-12-01).
        std::FILE *f = std::fopen("ux0:data/burnout/snd_thread.txt", "rb");
        if (f != nullptr) std::fclose(f);
        return f != nullptr;
#else
        const char *v = std::getenv("PSPRECOMP_BURNOUT_SND_THREAD");
        return v != nullptr && std::atoi(v) != 0;
#endif
    }();
    return on;
}
bool stopping() { return snd_native::g_stop.load(std::memory_order_relaxed); }

// Emulation thread, after its WaitSema or SignalSema changed the semaphore's count.
void emulation_sema_changed(std::int32_t uid, std::int32_t count) {
    if (uid != g_sema.load(std::memory_order_relaxed)) return;
    if (count <= 0 && !g_emulation_holds) {
        const double started = host_now_ms();
        g_lock.lock();
        g_waited_us.fetch_add(static_cast<std::uint64_t>((host_now_ms() - started) * 1000.0), std::memory_order_relaxed);
        g_emulation_holds = true;
        g_emulation_since = host_now_ms();
    } else if (count > 0 && g_emulation_holds) {
        g_emulation_holds = false;
        const double held = host_now_ms() - g_emulation_since;
        ++g_emulation_holds_count;
        if (held > 2.0) ++g_emulation_long_holds;
        if (held > g_emulation_longest_ms) g_emulation_longest_ms = held;
        g_lock.unlock();
    }
}

// Emulation thread (process_time): the semaphore's uid was just learnt. If the
// emulation's side holds the semaphore now, it takes the host lock too.
void sync() {
    const auto it = k.semaphores.find(g_sema.load(std::memory_order_relaxed));
    if (it != k.semaphores.end() && it->second.count <= 0 && !g_emulation_holds) {
        g_lock.lock();
        g_emulation_holds = true;
        g_emulation_since = host_now_ms();
    }
    g_sync.store(2, std::memory_order_release);
}

// Waits until the emulation's clock reaches `until_us` (as the guest's blocking calls do).
bool wait_until(std::uint64_t until_us) {
    while (snd_native::g_time_us.load(std::memory_order_relaxed) < until_us) {
        if (stopping()) return false;
        host_sleep_ms(1.0);
    }
    return true;
}

// One import of the thread (ctx.pc at its stub). False: not one this thread serves.
bool import(psprecomp::GuestMemory &memory, AllegrexContext &ctx, std::uint64_t &audio_next_us) {
    const std::uint32_t a0 = ctx.gpr[4], a1 = ctx.gpr[5];
    std::uint32_t result = 0u;
    switch (ctx.pc) {
    case kStubGetThreadId: result = static_cast<std::uint32_t>(g_uid); break;
    case kStubWaitSema: {
        std::int32_t expected = -1;
        if (g_sema.compare_exchange_strong(expected, static_cast<std::int32_t>(a0))) {
            std::fprintf(stderr, "[snd] SND thread: the sound semaphore is %d\n", static_cast<int>(a0));
            // The emulation's side may hold the semaphore without the host
            // lock (taken before the uid was known): it says so first.
            g_sync.store(1, std::memory_order_release);
            while (g_sync.load(std::memory_order_acquire) != 2) {
                if (stopping()) return true;
                host_sleep_ms(1.0);
            }
        } else if (expected != static_cast<std::int32_t>(a0)) return false;
        g_lock.lock();
        g_holding = true;
        break;
    }
    case kStubSignalSema:
        if (static_cast<std::int32_t>(a0) != g_sema.load(std::memory_order_relaxed) || !g_holding) return false;
        g_holding = false;
        g_lock.unlock();
        if ((g_loops.fetch_add(1u, std::memory_order_relaxed) + 1u) % 4096u == 0u)
            std::fprintf(stderr, "[snd] SND thread: %llu holds, busy %.1f s, the game waited %.1f ms for the lock, %llu sleeps\n",
                         static_cast<unsigned long long>(g_loops.load(std::memory_order_relaxed)),
                         static_cast<double>(g_busy_us.load(std::memory_order_relaxed)) / 1.0e6,
                         static_cast<double>(g_waited_us.load(std::memory_order_relaxed)) / 1.0e3,
                         static_cast<unsigned long long>(g_lock.sleeps()));
        break;
    case kStubDelay:
        if (!wait_until(snd_native::g_time_us.load(std::memory_order_relaxed) + a0)) return true;
        break;
    case kStubTick: {
        constexpr std::uint64_t kTicks2006 = 63271180800ull * 1000000ull;
        const std::uint64_t tick = kTicks2006 + snd_native::g_time_us.load(std::memory_order_relaxed);
        if (a0 != 0u) {
            memory.store32(a0, static_cast<std::uint32_t>(tick));
            memory.store32(a0 + 4u, static_cast<std::uint32_t>(tick >> 32u));
        }
        break;
    }
    case kStubDataLen:
        if (a0 < k.audio.size()) k.audio[a0].samples = a1;
        break;
    case kStubOutputPanned: {
        if (a0 >= k.audio.size()) { result = 0x80260003u; break; }
        const auto &ch = k.audio[a0];
        const std::uint32_t buffer = ctx.gpr[7], bytes = ch.samples * (ch.mono ? 2u : 4u);
        if (audio::enabled() && buffer != 0u && memory.contains(buffer, bytes)) {
            audio::submit(a0, reinterpret_cast<const std::int16_t *>(memory.raw_pointer(buffer, bytes)), ch.samples, !ch.mono, a1, ctx.gpr[6]);
            snd_native::output_dump(a0, memory.raw_pointer(buffer, bytes), bytes);
        }
        // Blocking as the guest's call: one buffer per its length of emulated time.
        const std::uint64_t now = snd_native::g_time_us.load(std::memory_order_relaxed);
        if (audio_next_us == 0u || audio_next_us + 200000u < now) audio_next_us = now;  // start, or far behind (a load)
        audio_next_us += static_cast<std::uint64_t>(static_cast<double>(ch.samples) * 1000000.0 / 44100.0 *
                                                    (audio::enabled() ? audio::pace(a0) : 1.0));
        if (!wait_until(audio_next_us)) return true;
        break;
    }
    case kStubSasEndFlag: {
        std::lock_guard lock(snd_native::g_mutex);
        result = audio::enabled() ? sas::end_flags() : 0xFFFFFFFFu;
        break;
    }
    case kStubSasKeyOff: {
        std::lock_guard lock(snd_native::g_mutex);
        sas::key_off(static_cast<int>(a1));
        break;
    }
    default: return false;
    }
    ctx.gpr[2] = result;
    ctx.pc = ctx.gpr[31];
    return true;
}

void run() {
    SndRuntime runtime(*g_runtime);
    psprecomp::GuestMemory &memory = g_runtime->memory();
    auto view = memory.aot_fast_view();
    AllegrexContext &ctx = g_ctx;
    std::uint64_t audio_next_us = 0u;
    double busy_started = host_now_ms();
    while (!stopping() && !runtime.failed() && ctx.pc != kThreadReturnPc) {
        const std::uint32_t unit = (ctx.pc - SndRuntime::kUnitBase) >> 14u;
        if (unit < SndRuntime::kUnits && SndRuntime::entries[unit] != nullptr && (ctx.pc < 0x08A9EC00u || ctx.pc >= 0x08A9F400u)) {
            SndRuntime::entries[unit](runtime, ctx, 0u, view);
            continue;
        }
        const bool blocking = ctx.pc == kStubOutputPanned || ctx.pc == kStubDelay || ctx.pc == kStubWaitSema;
        if (g_holding && (ctx.pc == kStubOutputPanned || ctx.pc == kStubDelay)) {
            static int told = 0;
            if (told++ < 4) std::fprintf(stderr, "[snd] SND thread: blocking call %08X under the sound lock\n", static_cast<unsigned>(ctx.pc));
        }
        if (blocking) g_busy_us.fetch_add(static_cast<std::uint64_t>((host_now_ms() - busy_started) * 1000.0), std::memory_order_relaxed);
        const std::uint32_t pc = ctx.pc;
        if (!import(memory, ctx, audio_next_us)) {
            runtime.fail("import or address not served", pc, ctx.gpr[31], "");
            break;
        }
        if (blocking) busy_started = host_now_ms();
    }
    std::fprintf(stderr, "[snd] SND thread on the host ended (pc %08X%s)\n", static_cast<unsigned>(ctx.pc), runtime.failed() ? ", failed: no more sequenced sound" : "");
    if (g_holding) {  // never leave the game's side waiting for a thread that is gone
        g_holding = false;
        g_lock.unlock();
    }
    g_ended = true;
}

void stop() {
    if (!g_active) return;
    for (int i = 0; i < 300 && !g_ended; ++i) host_sleep_ms(1.0);
    std::fprintf(stderr, "[snd] SND thread: %llu holds of its own; the game's side held the sound lock %llu times, %llu over 2 ms, longest %.1f ms, waited %.1f ms for it; %llu sleeps\n",
                 static_cast<unsigned long long>(g_loops.load()), static_cast<unsigned long long>(g_emulation_holds_count),
                 static_cast<unsigned long long>(g_emulation_long_holds), g_emulation_longest_ms,
                 static_cast<double>(g_waited_us.load()) / 1.0e3, static_cast<unsigned long long>(g_lock.sleeps()));
}

#if defined(__vita__)
void *thread_main(void *) {
    // snd_thread_core2.txt: on user core 2 (with the GL thread), away from the system core.
    std::FILE *user_core = std::fopen("ux0:data/burnout/snd_thread_core2.txt", "rb");
    if (user_core != nullptr) {
        std::fclose(user_core);
        sceKernelChangeThreadCpuAffinityMask(sceKernelGetThreadId(), SCE_KERNEL_CPU_MASK_USER_2);
    }
    const bool system_core = user_core == nullptr && move_to_system_core(SCE_KERNEL_CPU_MASK_USER_2);
    sceKernelChangeThreadPriority(sceKernelGetThreadId(), 72);
    core_load::register_current_thread("snd_game");
    std::fprintf(stderr, "[snd] the game's SND thread on %s\n", system_core ? "the system core (3)" : "core 2");
    run();
    return nullptr;
}
#endif

// Emulation thread, at the game's sceKernelStartThread of SND: true when the
// thread runs on the host (its guest thread then stays dormant).
bool start(psprecomp::Runtime &runtime, const AllegrexContext &ctx, std::int32_t uid) {
    if (g_active || !wanted() || !snd_native::wanted() || !audio::enabled()) return false;
    g_runtime = &runtime;
    g_ctx = ctx;
    g_uid = uid;
    g_active = true;
#if defined(__vita__)
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 512u * 1024u);
    pthread_t thread;
    const int made = pthread_create(&thread, &attr, thread_main, nullptr);
    pthread_attr_destroy(&attr);
    if (made != 0) {
        g_active = false;
        return false;
    }
    pthread_detach(thread);
#else
    std::thread(run).detach();
#endif
    std::fprintf(stderr, "[snd] the game's SND thread runs on a host thread (snd_thread.txt)\n");
    return true;
}
bool active() noexcept { return g_active.load(std::memory_order_relaxed); }
} // namespace snd_host
#endif

void process_time(Runtime &rt) {
    snd_native::g_time_us.store(k.time_us, std::memory_order_relaxed);
#if defined(BURNOUT_SND_UNITS)
    if (snd_host::g_sync.load(std::memory_order_acquire) == 1) snd_host::sync();
#endif
    while (k.next_vblank_us <= k.time_us) {
        ++k.vblanks;
        k.next_vblank_us += kVblankPeriodUs;
        // The mixer thread may lag (the game reads the shadow voices); only
        // a long queue makes the emulation wait.
        sas_worker::drain_if_behind(256u);
        for (auto &[uid, thread] : k.threads) {
            (void)uid;
            if (thread.state == ThreadState::Waiting && thread.wait == WaitKind::Vblank &&
                k.vblanks >= thread.wait_a)
                make_ready(thread, 0u);
        }
        if (const auto it = k.sub_interrupts.find(kVblankInterrupt); it != k.sub_interrupts.end()) {
            for (const auto &[sub, handler] : it->second) {
                if (handler.enabled && handler.handler != 0u && k.pending_interrupts.size() < 64u)
                    k.pending_interrupts.push_back({handler.handler, sub, handler.arg, 0u});
            }
        }
        if (k.observer.on_vblank) k.observer.on_vblank(k.vblanks);
        if (rt.stopped()) return;
    }
    for (auto &[uid, thread] : k.threads) {
        (void)uid;
        if (thread.state != ThreadState::Waiting || thread.deadline == 0u || thread.deadline > k.time_us)
            continue;
        if (thread.wait == WaitKind::Delay) {
            make_ready(thread, 0u);
        } else {
            if (thread.timeout_ptr != 0u) rt.memory().store32(thread.timeout_ptr, 0u);
            wake_wait_timeout(thread);
        }
    }
}

std::uint64_t next_event_time() {
    std::uint64_t next = k.next_vblank_us;
    for (const auto &[uid, thread] : k.threads) {
        (void)uid;
        if (thread.state == ThreadState::Waiting && thread.deadline != 0u)
            next = std::min(next, thread.deadline);
    }
    return std::max(next, k.time_us);
}

// Host time of the running guest thread, charged when it switches out.
double g_sas_ms{};  // host time in sas::mix (thread_time_report)
std::uint32_t g_sas_grains{};
// Guest address of the grain last handed to the SAS worker: its output call
// is queued behind the mix.
std::uint32_t g_sas_out{};
double g_interrupt_ms{};  // host time in interrupt handlers (the slice uid kInterruptSlice)
constexpr std::int32_t kInterruptSlice = -2;

struct Slice {
    std::int32_t uid{-1};
    double started{};
} g_slice;
std::uint32_t g_dispatches{};  // thread switches and interrupt entries (thread_time_report)
#if defined(PERF_COUNTERS)
bool in_interrupt_slice() { return g_slice.uid == kInterruptSlice; }
bool snd_probe_current() {
    if (g_slice.uid < 0 || k.in_interrupt) return false;
    const auto it = k.threads.find(g_slice.uid);
    return it != k.threads.end() && it->second.entry == 0x08A73C20u;
}
double snd_probe_slice_started() { return g_slice.started; }
#endif

double g_user_main_ms{};  // host time of user_main's closed slices, in all

void close_slice() {
    if (g_slice.uid == kInterruptSlice) {
        const double ms = host_now_ms() - g_slice.started;
        g_interrupt_ms += ms;
        g_interrupt_times[g_interrupt_handler].ms += ms;
    }
    if (g_slice.uid < 0) return;
    const auto it = k.threads.find(g_slice.uid);
    if (it != k.threads.end()) {
        const double ran = host_now_ms() - g_slice.started;
        it->second.host_ms += ran;
        if (it->second.name == "user_main") g_user_main_ms += ran;  // never reset (loop probe)
    }
#if defined(PERF_COUNTERS)
    if (g_snd_probe.pending_nid != 0u) {  // gxm118: the SND thread's import that switched it out
        if (it != k.threads.end() && it->second.entry == 0x08A73C20u) {
            const double now = host_now_ms();
            g_snd_segments[g_snd_probe.pending_nid].hle_ms += now - g_snd_probe.pending_started;
            g_snd_probe.last_end = now;
        }
        g_snd_probe.pending_nid = 0u;
    }
#endif
    g_slice.uid = -1;
}

// Measure only (Vita loop_probe.txt, PC PSPRECOMP_BURNOUT_LOOP_PROBE=1): the
// game's frame on user_main cut in two with the two marks the host already
// has: the hook after the loop of 1/60 s steps (0x0880F48C,
// burnout_frame_steps) and the frame's sceDisplayWaitVblankCB. Host time of
// the thread's own slices (other threads and interrupts left out), by the
// number of steps the frame ran. Nothing in the game's behaviour changes.
struct LoopProbe {
    double frame_cpu{-1.0}, steps_cpu{-1.0};
    std::uint32_t steps_run{0u};
    double before_ms[5]{}, after_ms[5]{};
    std::uint64_t frames[5]{};
} g_loop_probe;
bool loop_probe_wanted() {
    static const bool on = [] {
#if defined(__vita__)
        std::FILE *f = std::fopen("ux0:data/burnout/loop_probe.txt", "rb");
        if (f != nullptr) std::fclose(f);
        return f != nullptr;
#else
        return std::getenv("PSPRECOMP_BURNOUT_LOOP_PROBE") != nullptr;
#endif
    }();
    return on;
}
// Host ms user_main has run so far; -1 when another thread is running.
double loop_probe_cpu() {
    if (g_slice.uid < 0 || g_slice.uid != k.current) return -1.0;
    const auto it = k.threads.find(g_slice.uid);
    if (it == k.threads.end() || it->second.name != "user_main") return -1.0;
    return g_user_main_ms + (host_now_ms() - g_slice.started);
}
// Marks of a measuring build (patch_loop_marks.py: every label of the game's
// frame function): user_main's own time between two marks in a row, by pair.
struct LoopSegment {
    double ms{};
    std::uint64_t count{};
};
std::map<std::uint64_t, LoopSegment> g_loop_segments;
std::uint32_t g_loop_last_mark{};
double g_loop_last_cpu{-1.0};
std::uint64_t g_loop_frames{};
// Measure (PC, PSPRECOMP_BURNOUT_SND_CLOSURE=1, units marked by
// patch_loop_marks.py): which labels the game's SND thread (0x08A73C20) runs,
// which the other threads and the interrupt handlers run, each said once.
bool snd_closure_wanted() {
    static const bool on = std::getenv("PSPRECOMP_BURNOUT_SND_CLOSURE") != nullptr;
    return on;
}
int snd_closure_kind() {
    if (k.in_interrupt) return 2;
    const auto it = k.threads.find(k.current);
    return it != k.threads.end() && it->second.entry == 0x08A73C20u ? 0 : 1;
}
void snd_closure_note(std::uint32_t address, std::uint32_t target) {
    static std::map<std::uint64_t, std::uint32_t> seen;
    static const char *const names[3]{"snd", "other", "interrupt"};
    const int kind = snd_closure_kind();
    std::uint32_t &mask = seen[(static_cast<std::uint64_t>(address) << 32u) | target];
    if ((mask & (1u << kind)) != 0u) return;
    mask |= 1u << kind;
    if (target == 0u) std::fprintf(stderr, "[sndclosure] label %08X %s\n", static_cast<unsigned>(address), names[kind]);
    else std::fprintf(stderr, "[sndclosure] call %08X -> %08X %s\n", static_cast<unsigned>(address), static_cast<unsigned>(target), names[kind]);
}
void loop_mark(std::uint32_t address) {
    if (snd_closure_wanted()) {
        snd_closure_note(address, 0u);
        return;
    }
    if (!loop_probe_wanted()) return;
    const double now = loop_probe_cpu();
    if (now < 0.0) return;
    if (g_loop_last_cpu >= 0.0) {
        LoopSegment &segment = g_loop_segments[(static_cast<std::uint64_t>(g_loop_last_mark) << 32u) | address];
        segment.ms += now - g_loop_last_cpu;
        ++segment.count;
    }
    g_loop_last_mark = address;
    g_loop_last_cpu = now;
}
std::map<std::uint64_t, std::uint64_t> g_loop_targets;  // (site, target) of the marked indirect calls
void loop_target(std::uint32_t site, std::uint32_t target) {
    if (snd_closure_wanted()) {
        snd_closure_note(site, target);
        return;
    }
    if (loop_probe_wanted() && loop_probe_cpu() >= 0.0) ++g_loop_targets[(static_cast<std::uint64_t>(site) << 32u) | target];
}
void loop_segments_print() {
    if (g_loop_segments.empty() || g_loop_frames == 0u) return;
    for (const auto &[key, count] : g_loop_targets)
        std::fprintf(stderr, "[looptarget] %08X -> %08X: %.2f a frame\n", static_cast<unsigned>(key >> 32u), static_cast<unsigned>(key),
                     static_cast<double>(count) / static_cast<double>(g_loop_frames));
    g_loop_targets.clear();
    std::vector<std::pair<std::uint64_t, LoopSegment>> all(g_loop_segments.begin(), g_loop_segments.end());
    std::sort(all.begin(), all.end(), [](const auto &a, const auto &b) { return a.second.ms > b.second.ms; });
    const double frames = static_cast<double>(g_loop_frames);
    double total = 0.0;
    for (const auto &[key, segment] : all) total += segment.ms;
    std::fprintf(stderr, "[loop] %llu frames, %.2f ms a frame between marks (FFFFFFFF = the vblank wait):\n", static_cast<unsigned long long>(g_loop_frames), total / frames);
    for (std::size_t i = 0; i < all.size() && i < 28u; ++i)
        std::fprintf(stderr, "[loop]   %08X -> %08X: %.3f ms a frame, %.2f times\n", static_cast<unsigned>(all[i].first >> 32u), static_cast<unsigned>(all[i].first),
                     all[i].second.ms / frames, static_cast<double>(all[i].second.count) / frames);
    g_loop_segments.clear();
    g_loop_frames = 0u;
}

void loop_probe_wait() {  // user_main reaches the frame's vblank wait
    if (!loop_probe_wanted()) return;
    if (loop_probe_cpu() >= 0.0) {
        loop_mark(0xFFFFFFFFu);
        ++g_loop_frames;
    }
    const double now = loop_probe_cpu();
    if (now < 0.0) return;
    LoopProbe &p = g_loop_probe;
    if (p.frame_cpu >= 0.0 && p.steps_cpu >= p.frame_cpu && p.steps_run != 0u) {
        const std::uint32_t i = std::min<std::uint32_t>(p.steps_run, 4u);
        p.before_ms[i] += p.steps_cpu - p.frame_cpu;
        p.after_ms[i] += now - p.steps_cpu;
        ++p.frames[i];
    }
    p.frame_cpu = now;
    p.steps_cpu = -1.0;
}
void loop_probe_after_steps(std::uint32_t ran) {  // the step loop of this frame is over
    if (!loop_probe_wanted()) return;
    g_loop_probe.steps_cpu = loop_probe_cpu();
    g_loop_probe.steps_run = ran;
}
std::string loop_probe_report() {
    if (!loop_probe_wanted()) return {};
    loop_segments_print();
    std::string out = "; user_main by steps (frames: ms up to the end of the step loop + ms after it):";
    char item[96];
    for (std::uint32_t i = 1; i <= 4u; ++i) {
        LoopProbe &p = g_loop_probe;
        if (p.frames[i] == 0u) continue;
        std::snprintf(item, sizeof(item), " %u step%s %llu: %.2f + %.2f", static_cast<unsigned>(i), i == 4u ? "+" : "", static_cast<unsigned long long>(p.frames[i]),
                      p.before_ms[i] / static_cast<double>(p.frames[i]), p.after_ms[i] / static_cast<double>(p.frames[i]));
        out += item;
        p.before_ms[i] = p.after_ms[i] = 0.0;
        p.frames[i] = 0u;
    }
    return out;
}

// Asynchronous GE front end (see ge_front_start): callbacks it produced become
// pending interrupts here; with nothing runnable, the emulation waits for it
// instead of moving virtual time on.
void ge_front_deliver();
bool ge_front_wait();

void dispatch_next(Runtime &rt, AllegrexContext &ctx) {
    close_slice();
    ++g_dispatches;
    for (;;) {
        if (rt.stopped()) return;
        ge_front_deliver();
        if (!k.pending_interrupts.empty()) {
            k.interrupted_valid = false;
            k.current = -1;
            start_interrupt(ctx);
            g_slice = {kInterruptSlice, host_now_ms()};
            return;
        }
        std::int32_t uid = -1;
        if (Thread *thread = best_ready(&uid)) {
            thread->state = ThreadState::Running;
            k.current = uid;
            k.idle_vblanks = 0u;
            g_slice = {uid, host_now_ms()};
            ctx = thread->ctx;
            psprecomp::set_runtime_thread_identity(uid, thread->name);
            return;
        }
        // Nothing runnable: the GE finishing is the next event when it is
        // still busy; otherwise jump virtual time to the next one.
        if (ge_front_wait()) continue;
        const std::uint64_t before = k.vblanks;
        k.time_us = next_event_time();
        process_time(rt);
        if (k.vblanks != before && ++k.idle_vblanks > 60u * 30u) {
            rt.stop("PSP scheduler deadlock: no runnable thread for 30 s of virtual time");
            return;
        }
    }
}

// Called after a non-blocking import that may have readied a higher-priority
// thread: PSP preempts immediately.
void maybe_preempt(Runtime &rt, AllegrexContext &ctx) {
    if (k.in_interrupt) return;
    Thread *current = find_thread(k.current);
    if (current == nullptr) return;
    std::int32_t uid = -1;
    Thread *best = best_ready(&uid);
    if (best == nullptr || best->priority >= current->priority) return;
    current->ctx = ctx;
    current->ctx.pc = ctx.gpr[31];
    current->state = ThreadState::Ready;
    current->wait = WaitKind::None;
    current->ready_seq = --k.preempt_seq;  // preempted thread resumes first in its band
    dispatch_next(rt, ctx);
}

void block_and_switch(Runtime &rt, AllegrexContext &ctx, WaitKind wait, std::uint64_t deadline = 0u) {
    if (k.in_interrupt) {
        rt.stop("blocking kernel call inside an interrupt handler");
        return;
    }
    suspend_current(ctx, wait, deadline);
    dispatch_next(rt, ctx);
}

void exit_thread(Runtime &rt, AllegrexContext &ctx, std::uint32_t status, bool remove) {
    const std::int32_t uid = k.current;
    if (Thread *thread = find_thread(uid)) {
        thread->state = ThreadState::Dormant;
        thread->exit_status = status;
        for (auto &[other_uid, other] : k.threads) {
            (void)other_uid;
            if (other.state == ThreadState::Waiting && other.wait == WaitKind::ThreadEnd && other.wait_id == uid)
                make_ready(other, status);
        }
        log_line("thread exit uid=" + std::to_string(uid) + " name=" + thread->name);
        if (remove) {
            free_block(thread->stack_block);
            k.threads.erase(uid);
        }
    }
    k.current = -1;
    dispatch_next(rt, ctx);
}

std::uint64_t timeout_deadline(Runtime &rt, std::uint32_t timeout_ptr) {
    if (timeout_ptr == 0u) return 0u;
    return k.time_us + std::max<std::uint32_t>(1u, rt.memory().load32(timeout_ptr));
}

// gxm119 (PC measure, PSPRECOMP_BURNOUT_SND_POINTERS=1): the function
// pointers the game's SND loop (0x08A73C20) calls through, read at each of
// its lock calls: the set a native loop would have to cover.
void snd_pointer_probe(Runtime &r) {
    static const bool on = [] {
        const char *v = std::getenv("PSPRECOMP_BURNOUT_SND_POINTERS");
        return v != nullptr && std::atoi(v) != 0;
    }();
    if (!on) return;
    const Thread *self = find_thread(k.current);
    if (self == nullptr || self->entry != 0x08A73C20u) return;
    static std::map<std::string, std::uint64_t> seen;
    static std::uint64_t calls = 0u;
    auto &m = r.memory();
    const auto ok = [&](std::uint32_t a) { return a >= 0x08800000u && a < 0x0A000000u - 4u; };
    const auto l32 = [&](std::uint32_t a) { return ok(a) ? m.load32(a) : 0u; };
    const auto note = [&](const char *what, std::uint32_t value) {
        char key[96];
        std::snprintf(key, sizeof(key), "%s %08X", what, static_cast<unsigned>(value));
        ++seen[key];
    };
    note("hook_6d30", l32(0x08ED6D30u));
    note("hook_6d34", l32(0x08ED6D34u));
    note("lock_57a8", l32(0x08BB57A8u));
    note("unlock_57ac", l32(0x08BB57ACu));
    note("mixfn_736c", l32(0x08ED736Cu));
    note("post_7370", l32(0x08ED7370u));
    note("post_7370_enabled_6d40", l32(0x08ED6D40u) != 0u);
    note("pre_out_7180", l32(0x08ED7180u));
    note("stream_mode_7a70", l32(0x08ED7A70u));
    note("rate_6b2e", m.load16(0x08ED6B2Eu));
    note("interleave_717a", m.load8(0x08ED717Au));
    const std::uint32_t tick_fns = m.load8(0x08ED6C72u);
    note("tick_fn_count", tick_fns);
    for (std::uint32_t i = 0; i < tick_fns && i < 16u; ++i) note("tick_fn", l32(0x08ED6B08u + 0x174u + i * 4u));
    note("objects_6c74", m.load16(0x08ED6C74u));
    const std::uint32_t voices = m.load8(0x08ED7178u), channels = m.load8(0x08ED7179u);
    note("voices_7178", voices);
    note("channels_7179", channels);
    note("aux_57cc", l32(0x08BB57CCu));
    const std::uint32_t voice_base = l32(0x08ED7368u);
    std::uint32_t playing = 0u;
    for (std::uint32_t i = 0; i < voices && i < 64u; ++i) {
        const std::uint32_t v = voice_base + i * 0x5Cu;
        if (!ok(v) || m.load8(v) != 2u) continue;
        ++playing;
        const std::uint32_t source = l32(v + 0x40u);
        note("voice_source_vtable", l32(source));
        {   // gxm119: the chain of upstream sources (each object: its function at +0, the next object at +8)
            std::uint32_t up = l32(source + 8u);
            char chain[64] = "voice_chain";
            for (int d = 0; d < 5 && up != 0u; ++d, up = l32(up + 8u)) {
                std::snprintf(chain, sizeof(chain), "voice_up%d_fn", d + 1);
                note(chain, l32(up));
            }
            note("voice_rate_1c", l32(source + 0x1Cu) == 0x10000u ? 1u : 0u);
        }
    }
    note("voices_playing", playing);
    for (std::uint32_t i = 0; i < channels && i < 8u; ++i) {
        const std::uint32_t c = 0x08ED7170u + i * 4u;
        const std::uint32_t out = l32(c + 0x120u), filter = l32(c + 0x138u);
        note("channel_out_fn", l32(out));
        {
            std::uint32_t up = l32(out + 8u);
            char chain[64];
            for (int d = 0; d < 5 && up != 0u; ++d, up = l32(up + 8u)) {
                std::snprintf(chain, sizeof(chain), "channel_up%d_fn", d + 1);
                note(chain, l32(up));
            }
        }
        note("channel_filter", filter);
        if (filter != 0u) note("channel_filter_fn", l32(filter));
    }
    for (std::uint32_t i = 0; i < 16u; ++i) {  // the callback queue (entries stay after the count is reset)
        const std::uint32_t e = 0x08ED6D64u + i * 8u;
        const std::uint32_t kind = m.load16(e), index = m.load16(e + 2u);
        const std::uint32_t object = l32(0x08ED7064u + index * 4u);
        if (object == 0u) continue;
        note(kind == 0u ? "queue_fn_5c" : "queue_fn_58", l32(object + (kind == 0u ? 0x5Cu : 0x58u)));
    }
    note("queue_count_now", l32(0x08ED6D60u));
    std::uint32_t node = l32(0x08ED70E4u);
    for (int i = 0; i < 16 && node != 0u; ++i, node = l32(node)) note("timer_fn", l32(node + 8u));
    if ((++calls % 2000u) == 0u) {
        std::fprintf(stderr, "[sndptr] after %llu lock calls:\n", static_cast<unsigned long long>(calls));
        for (const auto &[key, count] : seen) std::fprintf(stderr, "[sndptr]   %s x%llu\n", key.c_str(), static_cast<unsigned long long>(count));
    }
}

// ---------------------------------------------------------------- semaphores / event flags

void wake_semaphore_waiters(std::int32_t sema_uid) {
    auto &sema = k.semaphores[sema_uid];
    std::vector<Thread *> waiters;
    for (auto &[uid, thread] : k.threads) {
        (void)uid;
        if (thread.state == ThreadState::Waiting && thread.wait == WaitKind::Sema && thread.wait_id == sema_uid)
            waiters.push_back(&thread);
    }
    std::sort(waiters.begin(), waiters.end(), [](auto *a, auto *b) { return a->ready_seq < b->ready_seq; });
    for (Thread *thread : waiters) {
        const auto need = static_cast<std::int32_t>(thread->wait_a);
        if (sema.count < need) break;
        sema.count -= need;
        make_ready(*thread, 0u);
    }
}

bool event_flag_matches(std::uint32_t bits, std::uint32_t pattern, std::uint32_t mode) {
    return (mode & 1u) != 0u ? (bits & pattern) != 0u : (bits & pattern) == pattern;
}

void apply_event_flag_clear(EventFlag &flag, std::uint32_t pattern, std::uint32_t mode) {
    if ((mode & 0x10u) != 0u) flag.bits = 0u;            // PSP_EVENT_WAITCLEARALL
    else if ((mode & 0x20u) != 0u) flag.bits &= ~pattern;  // PSP_EVENT_WAITCLEAR
}

void wake_event_flag_waiters(Runtime &rt, std::int32_t flag_uid) {
    auto &flag = k.event_flags[flag_uid];
    for (auto &[uid, thread] : k.threads) {
        (void)uid;
        if (thread.state != ThreadState::Waiting || thread.wait != WaitKind::EventFlag || thread.wait_id != flag_uid)
            continue;
        if (!event_flag_matches(flag.bits, thread.wait_a, thread.wait_b)) continue;
        if (thread.wait_out != 0u) rt.memory().store32(thread.wait_out, flag.bits);
        apply_event_flag_clear(flag, thread.wait_a, thread.wait_b);
        make_ready(thread, 0u);
    }
}

// ---------------------------------------------------------------- files

std::string lower(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return text;
}

const fs::path kVirtualRoot{"<umd>"};
const fs::path kVirtualPspGame{"<umd>/PSP_GAME"};
const fs::path kVirtualSysdir{"<umd>/PSP_GAME/SYSDIR"};

std::optional<fs::path> map_path(const std::string &psp_path) {
    std::string device, rest = psp_path;
    if (const auto colon = psp_path.find(':'); colon != std::string::npos) {
        device = lower(psp_path.substr(0, colon));
        rest = psp_path.substr(colon + 1u);
    }
    std::replace(rest.begin(), rest.end(), '\\', '/');
    while (!rest.empty() && rest.front() == '/') rest.erase(rest.begin());
    fs::path clean;
    for (const auto &part : fs::path(rest)) {
        if (part == "..") return std::nullopt;
        if (part != "." && !part.empty()) clean /= part;
    }
    if (device == "ms0" || device == "fatms0") return k.options.memstick / clean;
    if (device.empty()) return k.options.usrdir / clean;  // relative path

    // UMD layout: the root holds PSP_GAME/{PARAM.SFO,SYSDIR,USRDIR}. Only USRDIR
    // and the loose disc files exist on the host; the directories above are
    // synthesized so the game's whole-disc file table sees real UMD paths.
    std::vector<fs::path> parts(clean.begin(), clean.end());
    const auto part_is = [&](std::size_t index, const char *name) {
        return parts.size() > index && lower(parts[index].string()) == name;
    };
    const auto tail = [&](std::size_t from) {
        fs::path out;
        for (std::size_t i = from; i < parts.size(); ++i) out /= parts[i];
        return out;
    };
    if (parts.empty()) return kVirtualRoot;
    if (!part_is(0, "psp_game")) return k.options.disc_root / clean;
    if (parts.size() == 1u) return kVirtualPspGame;
    if (part_is(1, "usrdir")) return k.options.usrdir / tail(2);
    if (part_is(1, "sysdir")) return parts.size() == 2u ? kVirtualSysdir : k.options.disc_root / tail(2);
    return k.options.disc_root / tail(1);
}

bool is_virtual_directory(const fs::path &path) {
    return path == kVirtualRoot || path == kVirtualPspGame || path == kVirtualSysdir;
}

std::vector<DirectoryItem> virtual_directory_items(const fs::path &path) {
    std::vector<DirectoryItem> items;
    std::error_code ec;
    if (path == kVirtualRoot) {
        items.push_back({"PSP_GAME", kVirtualPspGame, true, 2048u});
    } else if (path == kVirtualPspGame) {
        const fs::path sfo = k.options.disc_root / "PARAM.SFO";
        if (fs::exists(sfo, ec)) items.push_back({"PARAM.SFO", sfo, false, fs::file_size(sfo, ec)});
        items.push_back({"SYSDIR", kVirtualSysdir, true, 2048u});
        items.push_back({"USRDIR", k.options.usrdir, true, 2048u});
    }
    return items;
}

void write_datetime(Runtime &rt, std::uint32_t address) {
    rt.memory().store16(address + 0u, 2005u);
    rt.memory().store16(address + 2u, 8u);
    rt.memory().store16(address + 4u, 3u);
    rt.memory().store16(address + 6u, 12u);
    rt.memory().store16(address + 8u, 0u);
    rt.memory().store16(address + 10u, 0u);
    rt.memory().store32(address + 12u, 0u);
}

void write_stat(Runtime &rt, std::uint32_t address, bool directory, std::uint64_t size) {
    rt.memory().zero(address, 88u);
    rt.memory().store32(address + 0u, directory ? 0x11FFu : 0x21FFu);
    rt.memory().store32(address + 4u, directory ? 0x10u : 0x20u);
    store64(rt, address + 8u, size);
    write_datetime(rt, address + 16u);
    write_datetime(rt, address + 32u);
    write_datetime(rt, address + 48u);
}

std::uint32_t lba_for(const fs::path &host, std::uint64_t size) {
    const std::string key = lower(host.lexically_normal().generic_string());
    if (const auto it = k.lba_by_path.find(key); it != k.lba_by_path.end()) return it->second;
    const std::uint32_t lba = k.next_lba;
    k.next_lba += static_cast<std::uint32_t>(std::max<std::uint64_t>(1u, (size + 2047u) / 2048u));
    k.lba_by_path.emplace(key, lba);
    k.path_by_lba.emplace(lba, host);
    return lba;
}

// "disc0:/sce_lbn0x<sector>_size0x<bytes>" opens raw sectors. Returns the file
// containing that sector and the byte offset inside it.
std::optional<std::pair<fs::path, std::uint64_t>> map_lbn_path(const std::string &psp_path) {
    const std::string lowered = lower(psp_path);
    const auto at = lowered.find("sce_lbn");
    if (at == std::string::npos) return std::nullopt;
    // Both numbers are hexadecimal, with or without a 0x prefix.
    const char *digits = lowered.c_str() + at + 7u;
    if (digits[0] == '0' && digits[1] == 'x') digits += 2;
    const auto sector = static_cast<std::uint32_t>(std::strtoul(digits, nullptr, 16));
    auto it = k.path_by_lba.upper_bound(sector);
    if (it == k.path_by_lba.begin()) return std::nullopt;
    --it;
    return std::make_pair(it->second, static_cast<std::uint64_t>(sector - it->first) * 2048u);
}

void finish_async(OpenFile &file);  // below: waits for a read in flight

// The player's added EA Trax tracks (trax.cpp, 2026-11-14): music/EATraxNN.mus
// for n >= 24 exists for the game as a copy of EATrax22.mus (the smallest)
// whose RIFF size field, odd unlike every real one, tells music.cpp which
// MP3 to play. Returns n, or -1.
int added_track(const fs::path &host) {
    const std::string name = lower(host.filename().string());
    unsigned n = 0u;
    char tail[8]{};
    if (name.size() != 12u || std::sscanf(name.c_str(), "eatrax%2u%7s", &n, tail) != 2 || std::strcmp(tail, ".mus") != 0) return -1;
    return n >= 24u && !trax::file_of(n).empty() ? static_cast<int>(n) : -1;
}
fs::path added_track_template(const fs::path &host) { return host.parent_path() / "EATrax22.mus"; }
std::uint32_t added_track_key(const fs::path &stand_in, int n) {
    std::uint32_t riff = 0u;
    if (std::FILE *f = std::fopen(stand_in.string().c_str(), "rb")) {
        std::uint8_t head[8]{};
        if (std::fread(head, 1u, 8u, f) == 8u) riff = head[4] | (head[5] << 8u) | (head[6] << 16u) | (static_cast<std::uint32_t>(head[7]) << 24u);
        std::fclose(f);
    }
    return riff == 0u ? 0u : (riff | 1u) + 2u * static_cast<std::uint32_t>(n - 24);
}

std::int64_t file_read(Runtime &rt, std::int32_t fd, std::uint32_t buffer, std::uint32_t size) {
    const auto it = k.files.find(fd);
    if (it == k.files.end() || it->second.file == nullptr) return static_cast<std::int32_t>(kErrorBadFile);
    finish_async(it->second);
    std::uint8_t *host = rt.memory().raw_pointer(buffer, size);
    if (host == nullptr && size != 0u) return static_cast<std::int32_t>(kErrorBadFile);
    const double started = host_now_ms();
    const long position = it->second.riff_key != 0u ? std::ftell(it->second.file) : 0L;
    const auto read = static_cast<std::int64_t>(std::fread(host, 1u, size, it->second.file));
    // An added track's stand-in: its own RIFF size field (bytes 4-7).
    if (it->second.riff_key != 0u && read > 0)
        for (long b = 4; b < 8; ++b)
            if (b >= position && b < position + read) host[b - position] = static_cast<std::uint8_t>(it->second.riff_key >> (8 * (b - 4)));
#if defined(BURNOUT_GE_RENDER)
    const double took = host_now_ms() - started;
    gl::io_read_ms += took;
    gl::io_read_max_ms = std::max(gl::io_read_max_ms, took);
#else
    (void)started;  // no renderer trace in the headless builds
#endif
    return read;
}

// Async reads on (the Vita), or off: read in the call as before (PC by
// default, PSPRECOMP_BURNOUT_ASYNC_IO=1 to try; ux0:data/burnout/sync_io.txt
// turns them off on the Vita).
bool async_io_enabled() {
    static const bool on = [] {
#if defined(__vita__)
        std::FILE *f = std::fopen("ux0:data/burnout/sync_io.txt", "rb");
        if (f != nullptr) std::fclose(f);
        return f == nullptr;
#else
        return std::getenv("PSPRECOMP_BURNOUT_ASYNC_IO") != nullptr;
#endif
    }();
    return on;
}

// Reads on a thread of its own. The Vita's libstdc++ has no std::thread
// ("Enable multithreading to use std::thread", 2026-11-14): a pthread there,
// as the renderer's threads.
struct AsyncJob {
    std::shared_ptr<AsyncRead> op;
    std::FILE *file;
    std::uint8_t *host;
    std::uint32_t size;
};

void run_async_read(AsyncJob *job) {
    job->op->result = static_cast<std::int64_t>(job->size != 0u ? std::fread(job->host, 1u, job->size, job->file) : 0u);
    job->op->done.store(true, std::memory_order_release);
    delete job;
}

void start_async_read(const std::shared_ptr<AsyncRead> &op, std::FILE *file, std::uint8_t *host, std::uint32_t size) {
    auto *job = new AsyncJob{op, file, host, size};
#if defined(__vita__)
    pthread_t thread;
    if (pthread_create(&thread, nullptr, [](void *arg) -> void * {
            run_async_read(static_cast<AsyncJob *>(arg));
            return nullptr;
        }, job) == 0) {
        pthread_detach(thread);
        return;
    }
    run_async_read(job);  // no thread: read now
#else
    std::thread([job] { run_async_read(job); }).detach();
#endif
}

// Waits for the file's read in flight, if any; its result becomes the
// file's async result.
void finish_async(OpenFile &file) {
    if (!file.pending) return;
    if (!file.pending->done.load(std::memory_order_acquire)) {
        const double started = host_now_ms();
        while (!file.pending->done.load(std::memory_order_acquire)) host_sleep_ms(0.2);
#if defined(BURNOUT_GE_RENDER)
        const double took = host_now_ms() - started;
        gl::io_read_ms += took;
        gl::io_read_max_ms = std::max(gl::io_read_max_ms, took);
#else
        (void)started;
#endif
    }
    file.async_result = file.pending->result;
    file.pending.reset();
}

// Starts loading the cache line at `address` (no effect on the result).
inline void prefetch_line(const void *address) {
#if defined(_MSC_VER)
    _mm_prefetch(static_cast<const char *>(address), _MM_HINT_T0);
#else
    __builtin_prefetch(address);
#endif
}


// ---------------------------------------------------------------- GE

void ge_queue_callback(std::int32_t callback_id, bool finish, std::uint32_t value) {
    const auto it = k.ge_callbacks.find(callback_id);
    if (it == k.ge_callbacks.end()) return;
    const std::uint32_t func = finish ? it->second.finish_func : it->second.signal_func;
    const std::uint32_t data = finish ? it->second.finish_arg : it->second.signal_arg;
    if (func != 0u) k.pending_interrupts.push_back({func, value & 0xFFFFu, data, 0u});
}

// The opcodes ge_scan acts on: JUMP, CALL, RET, END, SIGNAL, FINISH, BASE,
// OFFSET_ADDR and ORIGIN_ADDR.
constexpr bool ge_is_control(std::uint8_t op) noexcept {
    return op == 0x08u || op == 0x0Au || op == 0x0Bu || op == 0x0Cu || op == 0x0Eu || op == 0x0Fu || op == 0x10u ||
           op == 0x13u || op == 0x14u;
}

// Walks a display list only far enough to honour SIGNAL/FINISH callbacks; the
// commands themselves are discarded (no renderer in the headless build).
// A SIGNAL or FINISH met by the asynchronous front end, or the end of a list.
struct GeEvent {
    std::int32_t callback{-1};
    bool finish{};
    std::uint32_t value{};
    std::int32_t list_done{-1};  // a list id: that list is complete (no callback)
};

// With `events`, callbacks are recorded there instead of queued (the front
// end's thread must not touch the kernel state).
void ge_scan(Runtime &rt, GeList &list, std::vector<GeEvent> *events = nullptr) {
#if defined(BURNOUT_GE_RENDER)
    struct ScanTimer {
        double started = host_now_ms();
        ScanTimer() { gl::emulation_phase = 1u; }
        ~ScanTimer() {
            gl::emulation_phase = 0u;
            render::account_scan(host_now_ms() - started);
        }
    } timer;
#endif
    constexpr std::uint64_t kCommandLimit = 4u * 1024u * 1024u;
    // Display lists are long and GuestMemory::load32 reads byte by byte.
    const auto memory = rt.memory().aot_fast_view();
    // Without workload statistics only the control commands below matter, so
    // runs of other commands (nearly all of a list) are skipped in place.
#if defined(BURNOUT_GE_RENDER)
    // With the renderer, such runs go to it in one call instead.
    const bool render_runs = !workload::collecting() && render::active();
    const bool skip_plain = !workload::collecting();
#else
    const bool skip_plain = !workload::collecting();
#endif
#if !defined(__vita__)
    // PC test: the front end's walk spread over time as on the Vita (one
    // pause every 256 steps), so the game runs on in the middle of it.
    static const int slow_walk_us = [] {
        const char *env = std::getenv("PSPRECOMP_BURNOUT_FRONT_SLOW_WALK_US");
        return env != nullptr ? std::atoi(env) : 0;
    }();
    std::uint32_t steps = 0u;
#endif
    for (std::uint64_t count = 0; count < kCommandLimit && !list.done; ++count) {
#if !defined(__vita__)
        if (slow_walk_us > 0 && events != nullptr && (++steps & 255u) == 0u)
            std::this_thread::sleep_for(std::chrono::microseconds(slow_walk_us));
#endif
        const std::uint32_t pc = list.pc & 0x0FFFFFFFu;
        if (list.stall != 0u && pc == (list.stall & 0x0FFFFFFFu)) return;
        if (skip_plain) {
            std::uint64_t span = std::min<std::uint64_t>(4096u, kCommandLimit - count);
            const std::uint32_t stall = list.stall & 0x0FFFFFFFu;
            if (list.stall != 0u && stall > pc) span = std::min<std::uint64_t>(span, (stall - pc) / 4u);
#if defined(BURNOUT_GE_RENDER)
            // Inside the front end's copy of the buffer: read the copy, up to its end.
            const gl::GuestShadow &shadow = gl::g_shadow;
            if (shadow.data != nullptr && pc >= shadow.lo && pc < shadow.hi) {
                span = std::min<std::uint64_t>(span, (shadow.hi - pc) / 4u);
                // gxm46: and up to the next hole (a run ends at the JUMP over
                // its block; the window must not reach the uncopied tail).
                for (std::uint32_t h = 0; h < shadow.hole_count; ++h) {
                    const std::uint32_t from = shadow.holes[2u * h], to = shadow.holes[2u * h + 1u];
                    if (to <= pc) continue;
                    if (from > pc) span = std::min<std::uint64_t>(span, (from - pc) / 4u);
                    break;
                }
                if (span == 0u) span = 1u;
            }
            if (const std::uint8_t *words = gl::shadowed(rt.memory(), pc, static_cast<std::size_t>(span) * 4u)) {
#else
            if (const std::uint8_t *words = rt.memory().raw_pointer(pc, static_cast<std::size_t>(span) * 4u)) {
#endif
                std::uint32_t plain = 0u;
#if defined(BURNOUT_GE_RENDER)
                if (render_runs) {
                    // One pass finds the run's end and hands it to the renderer.
                    plain = render::ge_plain_commands(rt.memory(), words, static_cast<std::uint32_t>(span), list.base,
                                                      list.offset, pc);
                } else
#endif
                    while (plain < span && !ge_is_control(words[plain * 4u + 3u])) ++plain;
                if (plain != 0u) {
                    list.pc = pc + plain * 4u;
                    if (events == nullptr) k.ge_commands_scanned += plain;
                    count += plain - 1u;
                    continue;
                }
            }
        }
#if defined(BURNOUT_GE_RENDER)
        const std::uint8_t *at = gl::shadowed(rt.memory(), pc, 4u);
        if (at == nullptr) { list.done = true; return; }
        std::uint32_t word;
        std::memcpy(&word, at, 4u);
        (void)memory;
#else
        if (!rt.memory().contains(pc, 4u)) { list.done = true; return; }
        const std::uint32_t word = memory.aot_load32(pc);
#endif
        const std::uint32_t op = word >> 24u;
        const std::uint32_t data = word & 0x00FFFFFFu;
        list.pc = pc + 4u;
        if (events == nullptr) {
            ++k.ge_commands_scanned;
            workload::ge_command(rt.memory(), pc, word, list.base, list.offset);
        }
#if defined(BURNOUT_GE_RENDER)
        render::ge_command(rt.memory(), pc, word, list.base, list.offset);
#endif
        const auto target = [&]() { return ((list.base | data) + list.offset) & 0x0FFFFFFCu; };
        switch (op) {
        case 0x08u: list.pc = target(); break;                         // JUMP
        case 0x0Au: {  // CALL
#if defined(BURNOUT_GE_RENDER)
            // An unchanged sub-list seen before goes to the renderer whole
            // (on the front end's thread too: such sub-lists are in the static
            // range, outside the list buffers the game rewrites).
            if (render_runs &&
                render::ge_cached_call(rt.memory(), target(), list.base, list.offset, list.stall))
                break;
#endif
            list.call_stack.push_back(list.pc);
            list.pc = target();
            // The sub-lists (models, ~1500 a frame) are scattered: start
            // loading the ones the next caller words call, so their cache
            // misses overlap instead of following one another.
            if (const std::uint8_t *ahead = rt.memory().raw_pointer(pc + 4u, 64u)) {
                for (std::uint32_t at = 0; at < 64u; at += 4u) {
                    std::uint32_t next;
                    std::memcpy(&next, ahead + at, 4u);
                    if ((next >> 24u) != 0x0Au) continue;
                    const std::uint32_t callee = ((list.base | (next & 0x00FFFFFFu)) + list.offset) & 0x0FFFFFFCu;
                    if (const std::uint8_t *host = rt.memory().raw_pointer(callee, 64u)) {
                        prefetch_line(host);
                        prefetch_line(host + 32);
                    }
                }
            }
            if (const std::uint8_t *host = rt.memory().raw_pointer(list.pc, 64u)) prefetch_line(host + 32);
            break;
        }
        case 0x0Bu:                                                     // RET
            if (!list.call_stack.empty()) { list.pc = list.call_stack.back(); list.call_stack.pop_back(); }
            break;
        case 0x0Cu: list.done = true; break;                           // END
        case 0x0Eu:  // SIGNAL
            if (events != nullptr) events->push_back({list.callback, false, data});
            else ge_queue_callback(list.callback, false, data);
            break;
        case 0x0Fu:  // FINISH
            if (events != nullptr) events->push_back({list.callback, true, data});
            else ge_queue_callback(list.callback, true, data);
            break;
        case 0x10u: list.base = (data << 8u) & 0x0F000000u; break;     // BASE
        case 0x13u: list.offset = data << 8u; break;                   // OFFSET_ADDR
        case 0x14u: list.offset = pc; break;                           // ORIGIN_ADDR
        default: break;
        }
    }
    list.done = true;
}

// ---------------------------------------------------------------- GE front end
//
// On the Vita the display lists are walked on another core, as the PSP's GE
// runs beside its CPU: sceGeListEnQueue returns at once and the list's
// SIGNAL/FINISH callbacks arrive when the walk is done. The game double
// buffers its lists and waits for FINISH before reusing one, as it must on
// the PSP. Requests (lists, stall updates, flips) are handled in order on the
// front end's thread, which alone touches the renderer; the kernel state stays
// on the emulation thread. Off (the default on PC), everything runs inline and
// the runs stay reproducible.
namespace front {

struct Request {
    enum class Kind : std::uint8_t { List, Stall, Flip, CopyPart } kind{};
    // CopyPart: the front end's share of a list copy (copy split, see
    // ge_front_post_list); the emulation thread waits for it.
    std::uint8_t *copy_to{};
    const std::uint8_t *copy_from{};
    std::size_t copy_size{};
    std::int32_t id{};
    GeList list;
    // The list's buffer as it was queued (see gl::GuestShadow); empty: none.
    std::vector<std::uint8_t> shadow;  // kept at 1 MiB or more: shadow_size bytes in use
    std::uint32_t shadow_size{};
    std::uint32_t shadow_lo{};
    std::vector<std::uint32_t> holes;  // tex116: not copied, see gl::GuestShadow
    std::uint32_t address{}, stride{}, format{};
    std::uint64_t vblank{};
    double posted_ms{};  // tex112 measure: when the list was queued
};

#if defined(BURNOUT_GE_RENDER)
Runtime *g_runtime{};
bool g_enabled{};
SyncMutex g_mutex{"ge_front"};
SyncCondition g_cv{"ge_front", g_mutex};
std::deque<Request> g_requests;
std::vector<GeEvent> g_events;
std::vector<std::vector<std::uint8_t>> g_shadow_spares;  // under g_mutex: buffers for the next copies
std::uint64_t g_shadowed_lists{}, g_unshadowed_lists{}, g_shadow_bytes{};
double g_prepass_ms{}, g_copy_ms{};  // emulation thread: early_transfers' walk, the copy
std::uint64_t g_fused_copies{};  // tex114: lists copied by the prepass's walk
std::uint64_t g_sparse_lists{}, g_sparse_bytes{};  // tex116
std::uint32_t g_sparse_margin{32768u};  // emulation thread
bool g_busy{};                     // a request is being handled
std::uint32_t g_queued_flips{};
// gxm4: requests other than flips queued or being handled (walks, stall
// updates, copy halves). A list waits for these only: waiting for the whole
// front end also waited for the flip the game posts just before it (in the
// same vblank interrupt), i.e. for core 3 to wake, take it and wake core 0
// back (~1.1-1.7 ms of core 0 a race frame at 60, PERF_LOG 2026-11-24).
std::uint32_t g_pending_walks{};
volatile bool g_has_events{};
std::set<std::int32_t> g_open_lists;     // emulation thread: lists not complete yet
std::uint32_t g_uncovered_count{};      // lists not covered since the last report
std::set<std::int32_t> g_uncovered_lists;  // emulation thread: open lists early_transfers did not cover
std::map<std::int32_t, GeList> g_lists;  // front end thread: lists waiting on a stall address
double g_wait_ms{};                // emulation thread blocked on the front end
double g_wait_enqueue_ms{}, g_wait_copy_ms{};  // its parts: before a list is accepted, the copy split's other half
double g_wait_sync_ms{}, g_wait_flip_ms{};  // gxm88: and in sceGeDrawSync/ListSync, before a flip
std::atomic<std::uint64_t> g_busy_us{}, g_list_busy_us{};  // gxm88: front end thread time on requests (all, lists)
volatile std::uint32_t g_cpu_samples[4]{};  // requests handled per core (Vita)

void handle(Request &request, std::vector<GeEvent> &events) {
    Runtime &rt = *g_runtime;
    switch (request.kind) {
    case Request::Kind::List:
#if !defined(__vita__)
        // Research (PSPRECOMP_BURNOUT_COPY_DIFF): what the game changed in
        // the list's buffer between its queuing (the copy) and this walk.
        if (static const bool diff = std::getenv("PSPRECOMP_BURNOUT_COPY_DIFF") != nullptr; diff && request.shadow_size != 0u) {
            static int told = 0;
            host_sleep_ms(6.0);  // a wider window, as a slower front end would have
            const std::uint8_t *live = rt.memory().raw_pointer(request.shadow_lo, request.shadow_size);
            if (live != nullptr && told < 40) {
                std::uint32_t first = ~0u, last = 0u, changed = 0u, runs = 0u;
                bool in_run = false;
                for (std::uint32_t o = 0; o + 4u <= request.shadow_size; o += 4u) {
                    const std::uint32_t at = request.shadow_lo + o;
                    bool hole = false;
                    for (std::size_t k = 0; k + 1u < request.holes.size(); k += 2u)
                        if (at >= request.holes[k] && at < request.holes[k + 1u]) { hole = true; break; }
                    const bool differs = !hole && std::memcmp(live + o, request.shadow.data() + o, 4u) != 0;
                    if (differs) {
                        first = std::min(first, o);
                        last = o;
                        ++changed;
                        if (!in_run) ++runs;
                    }
                    in_run = differs;
                }
                if (changed != 0u) {
                    ++told;
                    std::fprintf(stderr, "[copydiff] list %d at %08X (%u bytes): %u words changed in %u runs, offsets %u-%u\n", request.id,
                                 request.shadow_lo, request.shadow_size, changed, runs, first, last);
                }
            }
        }
#endif
        gl::car_bones_precompute();  // gxm29: car bones on this core (3)
        if (request.shadow_size != 0u)
            gl::g_shadow = {request.shadow_lo, request.shadow_lo + request.shadow_size,
                            request.shadow.data(), request.holes.data(), static_cast<std::uint32_t>(request.holes.size() / 2u)};
        ge_scan(rt, request.list, &events);
        gl::g_shadow = {};
        if (request.list.done) events.push_back({-1, false, 0u, request.id});
        else g_lists[request.id] = std::move(request.list);
        break;
    case Request::Kind::Stall: {
        const auto it = g_lists.find(request.id);
        if (it == g_lists.end()) break;
        it->second.stall = request.address;
        ge_scan(rt, it->second, &events);
        if (it->second.done) {
            g_lists.erase(it);
            events.push_back({-1, false, 0u, request.id});
        }
        break;
    }
    case Request::Kind::Flip:
        render::frame_buffer_set(rt.memory(), request.address, request.stride, request.format, request.vblank);
        break;
    case Request::Kind::CopyPart:
#if defined(__vita__)
        sceClibMemcpy(request.copy_to, request.copy_from, request.copy_size);
#else
        std::memcpy(request.copy_to, request.copy_from, request.copy_size);
#endif
        break;
    }
}

#if defined(PERF_COUNTERS)
// tex112 (measure, ux0:data/burnout/rewrite_timing.txt): when the game
// rewrites a queued list. The front end compares the copy with the live
// buffer as it starts the walk and as it ends it, with the time since the
// list was queued: if the first rewrites come late, the copy could be taken
// off core 0 (on the front end, at once) instead of in the vblank handler.
struct RewriteTiming {
    std::uint32_t lists{}, changed_start{}, changed_end{};
    double bytes_start{}, bytes_end{}, at_start_ms{}, at_end_ms{}, first_page_start{};
    double min_start_ms{1e9};  // earliest walk start that already saw a change
    std::uint32_t hist[6]{};   // walk starts by delay: <0.5, <1, <2, <4, <8, more ms
} g_rewrite_timing;
std::uint32_t rewritten_bytes(const Request &request) {
    const std::uint8_t *live = g_runtime->memory().raw_pointer(request.shadow_lo, request.shadow_size);
    if (live == nullptr) return 0u;
    std::uint32_t changed = 0u;
    for (std::size_t i = 0; i + 4u <= request.shadow_size; i += 4u) {
        std::uint32_t a, b;
        std::memcpy(&a, request.shadow.data() + i, 4u);
        std::memcpy(&b, live + i, 4u);
        changed += a != b ? 4u : 0u;
    }
    return changed;
}
void rewrite_timing(const Request &request, bool start) {
    RewriteTiming &t = g_rewrite_timing;
    const double at = host_now_ms() - request.posted_ms;
    const std::uint32_t changed = rewritten_bytes(request);
    if (start) {
        ++t.lists;
        t.at_start_ms += at;
        t.bytes_start += changed;
        if (changed != 0u) ++t.changed_start, t.min_start_ms = std::min(t.min_start_ms, at);
        ++t.hist[at < 0.5 ? 0 : at < 1.0 ? 1 : at < 2.0 ? 2 : at < 4.0 ? 3 : at < 8.0 ? 4 : 5];
        return;
    }
    t.at_end_ms += at;
    t.bytes_end += changed;
    if (changed != 0u) ++t.changed_end;
    if (t.lists < 300u) return;
    char line[400];
    std::snprintf(line, sizeof(line),
                  "rewrite timing over %u lists: walk start %.2f ms after queuing (<0.5:%u <1:%u <2:%u <4:%u <8:%u more:%u), "
                  "rewritten then %u lists (%.1f KiB avg, earliest %.2f ms); walk end %.2f ms, rewritten then %u lists (%.1f KiB avg)",
                  t.lists, t.at_start_ms / t.lists, t.hist[0], t.hist[1], t.hist[2], t.hist[3], t.hist[4], t.hist[5], t.changed_start,
                  t.bytes_start / 1024.0 / t.lists, t.changed_start != 0u ? t.min_start_ms : -1.0, t.at_end_ms / t.lists, t.changed_end,
                  t.bytes_end / 1024.0 / t.lists);
    perf::note(line);
    gl::trace(line);
    t = {};
    std::snprintf(line, sizeof(line), "walk reads from the copy over 300 lists: %llu reads (%.0f KiB), %llu of them already rewritten in guest memory (%llu bytes differ)",
                  static_cast<unsigned long long>(gl::g_shadow_check_reads), gl::g_shadow_check_bytes / 1024.0,
                  static_cast<unsigned long long>(gl::g_shadow_diff_reads), static_cast<unsigned long long>(gl::g_shadow_diff_bytes));
    gl::trace(line);
    gl::g_shadow_check_reads = gl::g_shadow_check_bytes = gl::g_shadow_diff_reads = gl::g_shadow_diff_bytes = 0u;
}
const bool g_rewrite_timing_on = [] {
#if defined(__vita__)
    std::FILE *f = std::fopen("ux0:data/burnout/rewrite_timing.txt", "rb");
#else
    std::FILE *f = std::getenv("PSPRECOMP_BURNOUT_REWRITE_TIMING") ? std::fopen("NUL", "rb") : nullptr;
#endif
    if (f != nullptr) std::fclose(f);
    return f != nullptr;
}();

// Piste 1 (PERF_LOG 2026-11-13): which parts of the list buffer the game has
// rewritten by the end of the walk, against the copy taken at enqueue. If it
// is a small, fixed region, only that needs copying on the emulation thread.
// Front end thread only (core 2).
void rewrite_census(const Request &request) {
    static std::uint32_t lists = 0u, rewritten_lists = 0u;
    static std::uint64_t bytes = 0u, rewritten_bytes = 0u;
    static std::map<std::uint32_t, std::uint32_t> pages;  // 4 KiB page address -> lists with a change there
    static std::uint32_t lo_min = ~0u, lo_max = 0u;
    const std::uint32_t lo = request.shadow_lo;
    const std::size_t size = request.shadow_size;
    const std::uint8_t *live = g_runtime->memory().raw_pointer(lo, static_cast<std::uint32_t>(size));
    if (live == nullptr) return;
    ++lists;
    bytes += size;
    lo_min = std::min(lo_min, lo);
    lo_max = std::max(lo_max, lo);
    bool changed = false;
    std::uint32_t last_page = ~0u;
    for (std::size_t i = 0; i + 4u <= size; i += 4u) {
        std::uint32_t a, b;
        std::memcpy(&a, request.shadow.data() + i, 4u);
        std::memcpy(&b, live + i, 4u);
        if (a == b) continue;
        changed = true;
        rewritten_bytes += 4u;
        const std::uint32_t page = (lo + static_cast<std::uint32_t>(i)) & ~0xFFFu;
        if (page != last_page) ++pages[page], last_page = page;
    }
    rewritten_lists += changed ? 1u : 0u;
    if (lists < 300u) return;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> top(pages.begin(), pages.end());
    std::sort(top.begin(), top.end(), [](auto &x, auto &y) { return x.second > y.second; });
    char line[1024];
    int n = std::snprintf(line, sizeof(line),
                          "list rewrites: %u of %u lists rewritten during the walk, %.1f KiB of %.1f KiB a list, "
                          "lists start 0x%08X-0x%08X, %zu pages touched; top:",
                          rewritten_lists, lists, rewritten_bytes / 1024.0 / lists, bytes / 1024.0 / lists, lo_min, lo_max,
                          pages.size());
    for (std::size_t k = 0; k < top.size() && k < 16u && n > 0 && n < static_cast<int>(sizeof(line)) - 24; ++k)
        n += std::snprintf(line + n, sizeof(line) - n, " %08X:%u", top[k].first, top[k].second);
    perf::note(line);
    lists = rewritten_lists = 0u;
    bytes = rewritten_bytes = 0u;
    pages.clear();
    lo_min = ~0u;
    lo_max = 0u;
}
#endif

void *thread_main(void *) {
#if defined(__vita__)
    // Core 2, beside the GL thread (core 1's decode worker is the busier,
    // ~85%), ahead of it in priority: the game may wait for the walk.
    int mask = SCE_KERNEL_CPU_MASK_USER_2, priority = 150;
    // gxm89: on core 3 it was the lowest there (audio 64, SND_SAS 70, SAS
    // worker 80, particle and tyre mark workers 100), and the game waits for
    // its list ends (~1.2 ms a frame, gxm88): 90, below the audio only.
    // front_prio.txt: the priority it holds (e.g. 150, the old one).
    priority = 90;
    if (std::FILE *f = std::fopen("ux0:data/burnout/front_prio.txt", "rb")) {
        int v = 0;
        if (std::fscanf(f, "%d", &v) == 1 && v >= 64 && v <= 191) priority = v;
        std::fclose(f);
    }
#if defined(PERF_COUNTERS)
    // Test (2026-11-13): core 2 is the busiest in 60 fps races and the
    // emulation waits ~4.5 ms a frame for this walk; on core 0 the walk fills
    // those waits. ux0:data/burnout/front_core0.txt ("h": ahead of the
    // emulation, otherwise behind it).
    if (std::FILE *f = std::fopen("ux0:data/burnout/front_core0.txt", "rb")) {
        const int c = std::fgetc(f);
        std::fclose(f);
        mask = SCE_KERNEL_CPU_MASK_USER_0;
        priority = c == 'h' ? 150 : 170;
    }
#endif
    const int changed = sceKernelChangeThreadCpuAffinityMask(sceKernelGetThreadId(), mask);
    sceKernelChangeThreadPriority(sceKernelGetThreadId(), priority);
    core_load::register_current_thread("ge_front");
    char line[128];
    std::snprintf(line, sizeof(line), "GE front end started: affinity change 0x%x, mask 0x%x, priority %d, cpu %d",
                  static_cast<unsigned>(changed), static_cast<unsigned>(sceKernelGetThreadCpuAffinityMask(sceKernelGetThreadId())),
                  sceKernelGetThreadCurrentPriority(), sceKernelGetCpuId());
    gl::trace(line);
#else
    core_load::register_current_thread("ge_front");  // PC: PSPRECOMP_PROFILE_THREAD=ge_front
#endif
    std::vector<GeEvent> events;
#if defined(__vita__)
    // Test (2026-11-15): core 2 is full with the native track (GL thread +
    // this walk, ~5 ms a frame) while core 3 (system core, CapUnlocker) runs
    // only the audio. ux0:data/burnout/front_core3.txt: on core 3;
    // front_core3_ab.txt: core 3 and core 2 alternate per 300-frame report.
    // On core 3 by default since tex92 (60 fps work: core 2 92 -> 72 % in
    // tex26); no_front_core3.txt keeps it on core 2.
    int core3 = 1;
    if (std::FILE *f = std::fopen("ux0:data/burnout/front_core3_ab.txt", "rb")) { std::fclose(f); core3 = 2; }
    else if (std::FILE *f = std::fopen("ux0:data/burnout/no_front_core3.txt", "rb")) { std::fclose(f); core3 = 0; }
    int current_mask = mask;
#endif
    for (;;) {
#if defined(__vita__)
        if (core3 != 0) {
            const bool on3 = core3 == 1 || ((gl::frame_count() / 300u) & 1u) != 0u;
            const int want = on3 ? 0x80000 : mask;
            if (want != current_mask) {
                const int r = sceKernelChangeThreadCpuAffinityMask(sceKernelGetThreadId(), want);
                char line[96];
                std::snprintf(line, sizeof(line), "GE front end: mask 0x%x (result 0x%x), cpu %d", want, static_cast<unsigned>(r), sceKernelGetCpuId());
                gl::trace(line);
                current_mask = want;
            }
        }
#endif
        Request request;
        {
            std::unique_lock lock(g_mutex);
            g_cv.wait(lock, [] { return !g_requests.empty(); });
            request = std::move(g_requests.front());
            g_requests.pop_front();
            g_busy = true;
        }
        events.clear();
#if defined(__vita__)
        ++g_cpu_samples[sceKernelGetCpuId() & 3];
#endif
#if !defined(__vita__)
        // PC test: a walk as slow as on the Vita (the game runs on meanwhile).
        static const int slow_ms = [] {
            const char *env = std::getenv("PSPRECOMP_BURNOUT_FRONT_SLOW_MS");
            return env != nullptr ? std::atoi(env) : 0;
        }();
        if (slow_ms > 0 && request.kind == Request::Kind::List)
            std::this_thread::sleep_for(std::chrono::milliseconds(slow_ms));
#endif
#if defined(PERF_COUNTERS)
        const bool timing = g_rewrite_timing_on && request.kind == Request::Kind::List && request.shadow_size != 0u;
        if (timing) rewrite_timing(request, true);
        gl::g_shadow_check = timing;
#endif
#if defined(PERF_COUNTERS)
        // 2026-11-24 (core 0 offload): times only, no compare (rewrite_timing
        // compares every walk read and drops a race to ~20 fps).
        // ux0:data/burnout/walk_timing.txt.
        static const bool walk_timing = [] {
#if defined(__vita__)
            std::FILE *f = std::fopen("ux0:data/burnout/walk_timing.txt", "rb");
#else
            std::FILE *f = std::getenv("PSPRECOMP_BURNOUT_WALK_TIMING") ? std::fopen("NUL", "rb") : nullptr;
#endif
            if (f != nullptr) std::fclose(f);
            return f != nullptr;
        }();
        const double handle_started = walk_timing ? host_now_ms() : 0.0;
#endif
        const double busy_started = host_now_ms();
        handle(request, events);
        {
            const auto took = static_cast<std::uint64_t>((host_now_ms() - busy_started) * 1000.0);
            g_busy_us.fetch_add(took, std::memory_order_relaxed);
            if (request.kind == Request::Kind::List) g_list_busy_us.fetch_add(took, std::memory_order_relaxed);
        }
#if defined(PERF_COUNTERS)
        gl::g_shadow_check = false;
        if (timing) rewrite_timing(request, false);
        if (walk_timing) {
            static double list_ms = 0.0, flip_ms = 0.0, start_delay = 0.0, max_list = 0.0, last_post = 0.0, gap = 0.0;
            static std::uint32_t lists = 0u, flips = 0u;
            const double took = host_now_ms() - handle_started;
            if (request.kind == Request::Kind::List) {
                list_ms += took;
                max_list = std::max(max_list, took);
                start_delay += handle_started - request.posted_ms;
                if (last_post != 0.0) gap += request.posted_ms - last_post;
                last_post = request.posted_ms;
                if (++lists == 300u) {
                    char line[256];
                    std::snprintf(line, sizeof(line),
                                  "walk timing over 300 lists: walk %.2f ms avg (max %.1f), started %.2f ms after queuing, lists %.2f ms apart; flips %u, %.2f ms each",
                                  list_ms / 300.0, max_list, start_delay / 300.0, gap / 299.0, flips, flips != 0u ? flip_ms / flips : 0.0);
                    gl::trace(line);
                    list_ms = flip_ms = start_delay = max_list = gap = 0.0;
                    lists = flips = 0u;
                }
            } else if (request.kind == Request::Kind::Flip) {
                flip_ms += took;
                ++flips;
            }
        }
#endif
#if defined(PERF_COUNTERS)
        // (0.0.83-perfc measurement: it re-reads each list on this core.)
        static const bool census = [] {
#if defined(__vita__)
            std::FILE *f = std::fopen("ux0:data/burnout/rewrite_census.txt", "rb");
#else
            std::FILE *f = std::getenv("PSPRECOMP_BURNOUT_REWRITE_CENSUS") ? std::fopen("NUL", "rb") : nullptr;
#endif
            if (f != nullptr) std::fclose(f);
            return f != nullptr;
        }();
        if (census && request.shadow_size != 0u) rewrite_census(request);
#endif
        std::lock_guard lock(g_mutex);
        if (request.shadow.capacity() != 0u && g_shadow_spares.size() < 3u) g_shadow_spares.push_back(std::move(request.shadow));
        if (request.kind == Request::Kind::Flip) --g_queued_flips;
        else --g_pending_walks;
        g_busy = false;
        if (!events.empty()) {
            g_events.insert(g_events.end(), events.begin(), events.end());
            g_has_events = true;
        }
        g_cv.notify_all();
    }
    return nullptr;
}

void post(Request request) {
    std::lock_guard lock(g_mutex);
    if (request.kind == Request::Kind::Flip) ++g_queued_flips;
    else ++g_pending_walks;
    g_requests.push_back(std::move(request));
    g_cv.notify_all();
}

bool idle_locked() { return g_requests.empty() && !g_busy; }
bool walks_done_locked() { return g_pending_walks == 0u; }

// Copy split (PERF_LOG 2026-11-13): the list copy taken at enqueue (~350 KiB,
// 2.0 ms a race frame on the Vita's core 0) shared with the front end's
// thread, idle at that point (the enqueue waits for it): each copies half.
// 0 off, 1 on; g_copy_split_alternate switches it at each thread time report
// (A/B within one run).
int g_copy_split{1};  // on: measured 2026-11-13 (PERF_LOG)
bool g_copy_split_alternate{};
// Measurement (PERF builds): every other thread time report, the GL thread
// drops its draws (GPU and GL thread nearly idle, black picture) while the
// game runs on: core 0's load with and without that memory traffic.
bool g_draw_skip_alternate{}, g_draw_skip{};

// Blocks the emulation thread until `done` holds (under the lock).
template <typename Predicate> void wait(Predicate done) {
    const double started = host_now_ms();
    {
        std::unique_lock lock(g_mutex);
        g_cv.wait(lock, done);
    }
    g_wait_ms += host_now_ms() - started;
    PERF_ONLY(perf::emulation_blocked(host_now_ms() - started));
}
#endif

} // namespace front

bool ge_front_post_list(std::int32_t id, GeList &list) {
#if defined(BURNOUT_GE_RENDER)
    if (!front::g_enabled) return false;
    // The game reports a list complete at once (see ge_front_sync) and keeps
    // two list buffers: it rewrites one only after queuing the other. So the
    // walk of every earlier list ends before this one is accepted: the game
    // builds a frame while the previous one is walked, never more (gl-47
    // allowed two frames of lag, and lists were rewritten mid-walk).
    {
        const double before = front::g_wait_ms;
        front::wait([] { return front::walks_done_locked(); });
        front::g_wait_enqueue_ms += front::g_wait_ms - before;
    }
    bool desynced = gl::records_desynced();
#if !defined(__vita__)
    // PC test of the fallback: as if the records fell out of step at this vblank.
    static const std::uint64_t fake_at = [] {
        const char *env = std::getenv("PSPRECOMP_BURNOUT_FRONT_OFF_AT");
        return env != nullptr ? std::strtoull(env, nullptr, 10) : 0ull;
    }();
    if (fake_at != 0u && k.vblanks >= fake_at) desynced = true;
#endif
    if (desynced) {
        // The walk on the other core went wrong once: inline from now on
        // (the front end is idle; later lists are walked here, as in 0.0.36).
        front::g_enabled = false;
        gl::trace("GE front end off: a list's records fell out of step");
        return false;
    }
    std::uint32_t end = 0u;
    front::Request request;
    {
        std::lock_guard lock(front::g_mutex);
        if (!front::g_shadow_spares.empty()) {
            request.shadow = std::move(front::g_shadow_spares.back());
            front::g_shadow_spares.pop_back();
        }
    }
    // Buffers keep 1 MiB or more (resized once; their size is not the copy's).
    if (request.shadow.size() < (1u << 20u)) request.shadow.resize(1u << 20u);
    const double prepass_started = host_now_ms();
    // tex114: the copy made by the prepass's walk itself (one read of the
    // buffer instead of two). Measured slower on the Vita (walk + copy 2.9 ms
    // on core 0 against 0.7 + 2.0 with half the copy on core 3: the copy is
    // bound by memory, not by the second read): off by default. Vita
    // fused_copy.txt on; PC PSPRECOMP_BURNOUT_FUSED_COPY=1 on.
    static const int fused_setting = [] {
#if defined(__vita__)
        std::FILE *f = std::fopen("ux0:data/burnout/fused_copy.txt", "rb");
        if (f != nullptr) std::fclose(f);
        return f != nullptr ? 1 : 0;
#else
        const char *v = std::getenv("PSPRECOMP_BURNOUT_FUSED_COPY");
        return v == nullptr ? 0 : std::atoi(v);
#endif
    }();
    bool fused = false;
    // tex116: sparse copy, without the unused tails of the list's data
    // blocks (PC: the walk reads ~120 of ~380 KiB). Vita no_sparse_copy.txt
    // off; PC PSPRECOMP_BURNOUT_SPARSE_COPY=0 off, PSPRECOMP_BURNOUT_SPARSE_MARGIN bytes.
    static const int sparse_setting = [] {
#if defined(__vita__)
        std::FILE *f = std::fopen("ux0:data/burnout/no_sparse_copy.txt", "rb");
        if (f != nullptr) std::fclose(f);
        return f != nullptr ? 0 : 1;
#else
        const char *v = std::getenv("PSPRECOMP_BURNOUT_SPARSE_COPY");
        return v == nullptr ? 1 : std::atoi(v);
#endif
    }();
    // Margin: PC Compact race, 8 KiB left walk reads in the holes, 16 KiB
    // none; 32 KiB by default, doubled at each report that saw one.
    static const bool margin_set = [] {
#if !defined(__vita__)
        if (const char *v = std::getenv("PSPRECOMP_BURNOUT_SPARSE_MARGIN")) front::g_sparse_margin = static_cast<std::uint32_t>(std::atoi(v));
#endif
        return true;
    }();
    (void)margin_set;
    const std::uint32_t sparse_margin = front::g_sparse_margin;
    if (!render::early_transfers(front::g_runtime->memory(), list.pc, list.stall, list.base, list.offset, &end,
                                 fused_setting != 0 ? request.shadow.data() : nullptr, request.shadow.size(), &fused,
                                 sparse_setting != 0 && fused_setting == 0 ? &request.holes : nullptr, sparse_margin)) {
        front::g_uncovered_lists.insert(id);
        ++front::g_uncovered_count;
    }
    const double copy_started = host_now_ms();
    front::g_prepass_ms += copy_started - prepass_started;
    front::g_open_lists.insert(id);
    // The game may rewrite the buffer while the front end walks it (it does
    // on the Vita, never on the PC): the walk reads a copy of [pc, END].
    const std::uint32_t lo = list.pc & 0x0FFFFFFCu;
    const std::uint8_t *live = end > lo ? front::g_runtime->memory().raw_pointer(lo, end - lo) : nullptr;
    if (live != nullptr) {
        // 0.0.42: assign() through newlib's memcpy took 5.9 ms a flip for
        // ~390 KiB on the Vita. Buffers keep 1 MiB (no reallocation as the
        // size moves) and sceClibMemcpy (the system's NEON copy) does it.
        const std::size_t size = end - lo;
        if (request.shadow.size() < size) request.shadow.resize(size);
#if defined(__vita__)
        static const bool timed = [] {
            // Once: what each copy costs here, for the log.
            std::vector<std::uint8_t> from(400u << 10u, 1u), to(400u << 10u);
            double t0 = host_now_ms();
            for (int i = 0; i < 8; ++i) std::memcpy(to.data(), from.data(), from.size());
            double t1 = host_now_ms();
            for (int i = 0; i < 8; ++i) sceClibMemcpy(to.data(), from.data(), from.size());
            double t2 = host_now_ms();
            char line[160];
            std::snprintf(line, sizeof(line), "400 KiB copy: memcpy %.2f ms, sceClibMemcpy %.2f ms", (t1 - t0) / 8.0, (t2 - t1) / 8.0);
            gl::trace(line);
            return true;
        }();
        (void)timed;
        const auto copy = [](std::uint8_t *to, const std::uint8_t *from, std::size_t bytes) { sceClibMemcpy(to, from, bytes); };
#else
        const auto copy = [](std::uint8_t *to, const std::uint8_t *from, std::size_t bytes) { std::memcpy(to, from, bytes); };
#endif
        if (fused) {
            ++front::g_fused_copies;
#if !defined(__vita__)
            // PC check (PSPRECOMP_BURNOUT_FUSED_CHECK): the fused copy is the buffer.
            static const bool check = std::getenv("PSPRECOMP_BURNOUT_FUSED_CHECK") != nullptr;
            if (check && std::memcmp(request.shadow.data(), live, size) != 0) {
                static int told = 0;
                if (told++ < 10) std::fprintf(stderr, "[fused] copy differs from the buffer (%zu bytes)\n", size);
            }
#endif
        } else if (!request.holes.empty()) {
            // tex116: the parts between the holes.
            std::uint32_t from = lo;
            std::size_t copied = 0u;
            for (std::size_t k = 0; k + 1u < request.holes.size(); k += 2u) {
                if (request.holes[k] > from) copy(request.shadow.data() + (from - lo), live + (from - lo), request.holes[k] - from), copied += request.holes[k] - from;
                from = request.holes[k + 1u];
            }
            if (end > from) copy(request.shadow.data() + (from - lo), live + (from - lo), end - from), copied += end - from;
            front::g_sparse_bytes += copied;
            ++front::g_sparse_lists;
        } else if (front::g_copy_split != 0 && size >= (64u << 10u)) {
            const std::size_t half = (size / 2u) & ~static_cast<std::size_t>(63u);
            front::Request part;
            part.kind = front::Request::Kind::CopyPart;
            part.copy_to = request.shadow.data() + half;
            part.copy_from = live + half;
            part.copy_size = size - half;
            front::post(std::move(part));
            copy(request.shadow.data(), live, half);
            const double before = front::g_wait_ms;
            front::wait([] { return front::idle_locked(); });
            front::g_wait_copy_ms += front::g_wait_ms - before;
        } else {
            copy(request.shadow.data(), live, size);
        }
        request.shadow_lo = lo;
        request.shadow_size = static_cast<std::uint32_t>(size);
        ++front::g_shadowed_lists;
        front::g_shadow_bytes += end - lo;
    } else {
        ++front::g_unshadowed_lists;
    }
    front::g_copy_ms += host_now_ms() - copy_started;
    request.kind = front::Request::Kind::List;
    request.posted_ms = host_now_ms();
    request.id = id;
    request.list = std::move(list);
    front::post(std::move(request));
    return true;
#else
    (void)id;
    (void)list;
    return false;
#endif
}

void ge_front_deliver() {
#if defined(BURNOUT_GE_RENDER)
    if (!front::g_has_events) return;
    std::vector<GeEvent> events;
    {
        std::lock_guard lock(front::g_mutex);
        events.swap(front::g_events);
        front::g_has_events = false;
    }
    for (const GeEvent &event : events) {
        if (event.list_done >= 0) {
            front::g_open_lists.erase(event.list_done);
            front::g_uncovered_lists.erase(event.list_done);
        }
        else ge_queue_callback(event.callback, event.finish, event.value);
    }
#endif
}

bool ge_front_wait() {
#if defined(BURNOUT_GE_RENDER)
    if (!front::g_enabled || front::g_open_lists.empty()) return false;
    {
        std::lock_guard lock(front::g_mutex);
        if (front::idle_locked() && !front::g_has_events) return false;
    }
    front::wait([] { return front::g_has_events || front::idle_locked(); });
    ge_front_deliver();
    return true;
#else
    return false;
#endif
}

// sceGeDrawSync / sceGeListSync: mode 0 waits, otherwise the state is peeked
// (0 complete, 2 drawing). Burnout polls right after sceGeListEnQueue until
// the GE is done and then refills the RAM its block transfers read from, so a
// peek reports completion at once: those sources were copied when the list
// was queued (render::early_transfers), and the game still waits for each
// list's FINISH before reusing it.
std::uint32_t ge_front_sync(std::uint32_t mode, std::int32_t list_id) {
#if defined(BURNOUT_GE_RENDER)
    if (!front::g_enabled) return 0u;
    const auto pending = [list_id] {
        return list_id < 0 ? !front::g_open_lists.empty() : front::g_open_lists.count(list_id) != 0u;
    };
    ge_front_deliver();
    if (mode != 0u) {
        // Honest while a list the pre-pass could not cover is still open.
        const bool uncovered = list_id < 0 ? !front::g_uncovered_lists.empty()
                                           : front::g_uncovered_lists.count(list_id) != 0u;
        return uncovered && pending() ? 2u : 0u;
    }
    while (pending()) {
        const double before = front::g_wait_ms;
        front::wait([] { return front::g_has_events || front::idle_locked(); });
        front::g_wait_sync_ms += front::g_wait_ms - before;
        ge_front_deliver();
    }
    return 0u;
#else
    (void)mode;
    (void)list_id;
    return 0u;
#endif
}

std::uint32_t ge_enqueue(Runtime &rt, const AllegrexContext &ctx) {
    ::burnout::skid::join();  // the vertices made on another core are in place
    ::burnout::particles::join();
    const std::int32_t id = k.next_ge_list++;
    GeList list;
    list.pc = arg(ctx, 0);
    list.stall = arg(ctx, 1);
    list.callback = static_cast<std::int32_t>(arg(ctx, 2));
    ++k.ge_lists_submitted;
    workload::ge_list_submitted();
    if (ge_front_post_list(id, list)) return static_cast<std::uint32_t>(id);
    ge_scan(rt, list);
    if (!list.done) k.ge_lists[id] = std::move(list);
    return static_cast<std::uint32_t>(id);
}

// ---------------------------------------------------------------- utility dialogs

void utility_init(UtilityDialog &dialog, std::uint32_t params, std::uint32_t result) {
    dialog.status = 1u;
    dialog.params = params;
    dialog.result = result;
}

std::uint32_t utility_status(Runtime &rt, UtilityDialog &dialog) {
    const std::uint32_t status = dialog.status;
    if (dialog.status == 1u) {
        dialog.status = 2u;
    } else if (dialog.status == 2u) {
        if (dialog.params != 0u) rt.memory().store32(dialog.params + 28u, dialog.result);
        dialog.status = 3u;
    } else if (dialog.status == 4u) {
        dialog.status = 0u;
    }
    return status;
}

// ---------------------------------------------------------------- registration

void install_threadman(Runtime &rt) {
    constexpr const char *lib = "ThreadManForUser";
    reg(rt, lib, 0x446D8DE6u, [](Runtime &r, AllegrexContext &ctx) {  // sceKernelCreateThread
        Thread thread;
        thread.name = arg(ctx, 0) ? r.memory().read_c_string(arg(ctx, 0), 32u) : "thread";
        thread.entry = arg(ctx, 1);
        thread.priority = arg(ctx, 2);
        thread.stack_size = std::max<std::uint32_t>((arg(ctx, 3) + 0xFFu) & ~0xFFu, 0x1000u);
        thread.attr = arg(ctx, 4);
        thread.gp = ctx.gpr[28];
        const auto stack = allocate(thread.stack_size, 1u, 0u, "stack:" + thread.name);
        if (!stack) { ret(ctx, kErrorNoMemory); return; }
        thread.stack_bottom = *stack;
        thread.stack_block = block_uid_at(*stack);
        const std::int32_t uid = new_uid();
        log_line("create thread uid=" + std::to_string(uid) + " name=" + thread.name + " entry=" +
                 psprecomp::hex32(thread.entry) + " prio=" + std::to_string(thread.priority) +
                 " stack=" + psprecomp::hex32(thread.stack_size));
        k.threads.emplace(uid, std::move(thread));
        ret(ctx, static_cast<std::uint32_t>(uid));
    });
    reg(rt, lib, 0xF475845Du, [](Runtime &r, AllegrexContext &ctx) {  // sceKernelStartThread
        Thread *thread = find_thread(static_cast<std::int32_t>(arg(ctx, 0)));
        if (thread == nullptr) { ret(ctx, kErrorUnknownThread); return; }
        if (thread->state != ThreadState::Dormant) { ret(ctx, kErrorNotDormant); return; }
        const std::uint32_t top = thread->stack_bottom + thread->stack_size;
        r.memory().zero(thread->stack_bottom, thread->stack_size);
        const std::uint32_t kernel_context = top - 0x100u;
        r.memory().store32(kernel_context + 0xC8u, thread->stack_bottom);
        r.memory().store32(kernel_context + 0xF8u, 0xFFFFFFFFu);
        r.memory().store32(kernel_context + 0xFCu, 0xFFFFFFFFu);
        std::uint32_t sp = kernel_context;
        const std::uint32_t arg_length = arg(ctx, 1);
        const std::uint32_t arg_pointer = arg(ctx, 2);
        std::uint32_t copied = 0u;
        if (arg_pointer != 0u && arg_length != 0u) {
            sp = (sp - arg_length) & ~0xFu;
            std::vector<std::uint8_t> bytes(arg_length);
            r.memory().copy_out(arg_pointer, bytes);
            r.memory().copy_in(sp, bytes);
            copied = sp;
        }
        thread->ctx = ctx;
        thread->ctx.gpr.fill(0u);
        thread->ctx.gpr[4] = arg_length;
        thread->ctx.gpr[5] = copied;
        thread->ctx.gpr[26] = kernel_context;
        thread->ctx.gpr[28] = thread->gp;
        thread->ctx.gpr[29] = sp - 0x40u;
        thread->ctx.gpr[31] = kThreadReturnPc;
        thread->ctx.pc = thread->entry;
        if (thread->entry == snd_native::kSasThreadEntry && snd_native::start(r.memory())) {
            // The game's SND_SAS runs on the host: its guest thread stays dormant.
            log_line("SND_SAS (" + std::to_string(arg(ctx, 0)) + ") runs natively");
            ret(ctx, 0u);
            return;
        }
#if defined(BURNOUT_SND_UNITS)
        if (thread->entry == snd_host::kEntry && snd_host::start(r, thread->ctx, static_cast<std::int32_t>(arg(ctx, 0)))) {
            log_line("SND (" + std::to_string(arg(ctx, 0)) + ") runs on a host thread");
            ret(ctx, 0u);
            return;
        }
#endif
        make_ready(*thread, 0u);
        thread->ctx.gpr[2] = 0u;
        ret(ctx, 0u);
        maybe_preempt(r, ctx);
    });
    reg(rt, lib, 0xAA73C935u, [](Runtime &r, AllegrexContext &ctx) {  // sceKernelExitThread
        exit_thread(r, ctx, arg(ctx, 0), false);
    });
    reg(rt, lib, 0x809CE29Bu, [](Runtime &r, AllegrexContext &ctx) {  // sceKernelExitDeleteThread
        exit_thread(r, ctx, arg(ctx, 0), true);
    });
    reg(rt, lib, 0x9FA03CD3u, [](Runtime &, AllegrexContext &ctx) {  // sceKernelDeleteThread
        const auto uid = static_cast<std::int32_t>(arg(ctx, 0));
        Thread *thread = find_thread(uid);
        if (thread == nullptr) { ret(ctx, kErrorUnknownThread); return; }
        if (thread->state != ThreadState::Dormant) { ret(ctx, kErrorNotDormant); return; }
        free_block(thread->stack_block);
        k.threads.erase(uid);
        ret(ctx, 0u);
    });
    reg(rt, lib, 0x293B45B8u, [](Runtime &, AllegrexContext &ctx) {  // sceKernelGetThreadId
        ret(ctx, static_cast<std::uint32_t>(k.current));
    });
    reg(rt, lib, 0xEA748E31u, [](Runtime &, AllegrexContext &ctx) { ret(ctx, 0u); });  // ChangeCurrentThreadAttr
    reg(rt, lib, 0x71BC9871u, [](Runtime &r, AllegrexContext &ctx) {  // sceKernelChangeThreadPriority
        Thread *thread = find_thread(static_cast<std::int32_t>(arg(ctx, 0)));
        if (thread == nullptr) { ret(ctx, kErrorUnknownThread); return; }
        if (arg(ctx, 1) != 0u) thread->priority = arg(ctx, 1);
        ret(ctx, 0u);
        maybe_preempt(r, ctx);
    });
    reg(rt, lib, 0x278C0DF5u, [](Runtime &r, AllegrexContext &ctx) {  // sceKernelWaitThreadEnd
        const auto uid = static_cast<std::int32_t>(arg(ctx, 0));
        Thread *thread = find_thread(uid);
        if (thread == nullptr) { ret(ctx, kErrorUnknownThread); return; }
        if (thread->state == ThreadState::Dormant) { ret(ctx, thread->exit_status); return; }
        const std::uint32_t timeout = arg(ctx, 1);
        const std::uint64_t deadline = timeout_deadline(r, timeout);
        Thread *self = find_thread(k.current);
        if (self) { self->wait_id = uid; self->timeout_ptr = timeout; }
        block_and_switch(r, ctx, WaitKind::ThreadEnd, deadline);
    });
    reg(rt, lib, 0x3B183E26u, [](Runtime &, AllegrexContext &ctx) {  // sceKernelGetThreadExitStatus
        Thread *thread = find_thread(static_cast<std::int32_t>(arg(ctx, 0)));
        if (thread == nullptr) { ret(ctx, kErrorUnknownThread); return; }
        ret(ctx, thread->state == ThreadState::Dormant ? thread->exit_status : kErrorNotDormant);
    });
    const auto delay = [](Runtime &r, AllegrexContext &ctx) {  // sceKernelDelayThread(CB)
        const std::uint64_t us = std::max<std::uint32_t>(arg(ctx, 0), 1u);
        block_and_switch(r, ctx, WaitKind::Delay, k.time_us + us);
    };
    reg(rt, lib, 0xCEADEB47u, delay);
    reg(rt, lib, 0x82826F70u, delay);
    reg(rt, lib, 0xD59EAD2Fu, [](Runtime &, AllegrexContext &ctx) {  // sceKernelWakeupThread
        Thread *thread = find_thread(static_cast<std::int32_t>(arg(ctx, 0)));
        if (thread == nullptr) { ret(ctx, kErrorUnknownThread); return; }
        ++thread->wakeup_count;
        ret(ctx, 0u);
    });

    reg(rt, lib, 0xD6DA4BA1u, [](Runtime &r, AllegrexContext &ctx) {  // sceKernelCreateSema
        const std::int32_t uid = new_uid();
        Semaphore sema;
        sema.name = arg(ctx, 0) ? r.memory().read_c_string(arg(ctx, 0), 32u) : "sema";
        sema.count = static_cast<std::int32_t>(arg(ctx, 2));
        sema.max = static_cast<std::int32_t>(arg(ctx, 3));
        k.semaphores.emplace(uid, std::move(sema));
        ret(ctx, static_cast<std::uint32_t>(uid));
    });
    reg(rt, lib, 0x28B6489Cu, [](Runtime &r, AllegrexContext &ctx) {  // sceKernelDeleteSema
        const auto uid = static_cast<std::int32_t>(arg(ctx, 0));
        if (k.semaphores.erase(uid) == 0u) { ret(ctx, kErrorUnknownSema); return; }
        for (auto &[tid, thread] : k.threads) {
            (void)tid;
            if (thread.state == ThreadState::Waiting && thread.wait == WaitKind::Sema && thread.wait_id == uid)
                make_ready(thread, 0x800201B5u);  // SCE_KERNEL_ERROR_WAIT_DELETE
        }
        ret(ctx, 0u);
        maybe_preempt(r, ctx);
    });
    reg(rt, lib, 0x3F53E640u, [](Runtime &r, AllegrexContext &ctx) {  // sceKernelSignalSema
        const auto uid = static_cast<std::int32_t>(arg(ctx, 0));
        const auto it = k.semaphores.find(uid);
        if (it == k.semaphores.end()) { ret(ctx, kErrorUnknownSema); return; }
        const auto signal = static_cast<std::int32_t>(arg(ctx, 1));
        if (it->second.max > 0 && it->second.count + signal > it->second.max) { ret(ctx, kErrorSemaOverflow); return; }
        it->second.count += signal;
        wake_semaphore_waiters(uid);
#if defined(BURNOUT_SND_UNITS)
        if (snd_host::active()) snd_host::emulation_sema_changed(uid, it->second.count);
#endif
        ret(ctx, 0u);
        maybe_preempt(r, ctx);
    });
    reg(rt, lib, 0x4E3A1105u, [](Runtime &r, AllegrexContext &ctx) {  // sceKernelWaitSema
        snd_pointer_probe(r);
        const auto uid = static_cast<std::int32_t>(arg(ctx, 0));
        const auto it = k.semaphores.find(uid);
        if (it == k.semaphores.end()) { ret(ctx, kErrorUnknownSema); return; }
        const auto need = static_cast<std::int32_t>(arg(ctx, 1));
        if (it->second.count >= need) {
            it->second.count -= need;
#if defined(BURNOUT_SND_UNITS)
            if (snd_host::active()) snd_host::emulation_sema_changed(uid, it->second.count);
#endif
            ret(ctx, 0u);
            return;
        }
        Thread *self = find_thread(k.current);
        if (self) { self->wait_id = uid; self->wait_a = arg(ctx, 1); self->timeout_ptr = arg(ctx, 2); }
        block_and_switch(r, ctx, WaitKind::Sema, timeout_deadline(r, arg(ctx, 2)));
    });
    reg(rt, lib, 0x58B1F937u, [](Runtime &, AllegrexContext &ctx) {  // sceKernelPollSema
        const auto it = k.semaphores.find(static_cast<std::int32_t>(arg(ctx, 0)));
        if (it == k.semaphores.end()) { ret(ctx, kErrorUnknownSema); return; }
        const auto need = static_cast<std::int32_t>(arg(ctx, 1));
        if (it->second.count < need) { ret(ctx, kErrorSemaZero); return; }
        it->second.count -= need;
        ret(ctx, 0u);
    });

    reg(rt, lib, 0x55C20A00u, [](Runtime &r, AllegrexContext &ctx) {  // sceKernelCreateEventFlag
        const std::int32_t uid = new_uid();
        EventFlag flag;
        flag.name = arg(ctx, 0) ? r.memory().read_c_string(arg(ctx, 0), 32u) : "evf";
        flag.attr = arg(ctx, 1);
        flag.bits = arg(ctx, 2);
        k.event_flags.emplace(uid, std::move(flag));
        ret(ctx, static_cast<std::uint32_t>(uid));
    });
    reg(rt, lib, 0xEF9E4C70u, [](Runtime &, AllegrexContext &ctx) {  // sceKernelDeleteEventFlag
        ret(ctx, k.event_flags.erase(static_cast<std::int32_t>(arg(ctx, 0))) ? 0u : kErrorUnknownEventFlag);
    });
    reg(rt, lib, 0x1FB15A32u, [](Runtime &r, AllegrexContext &ctx) {  // sceKernelSetEventFlag
        const auto uid = static_cast<std::int32_t>(arg(ctx, 0));
        const auto it = k.event_flags.find(uid);
        if (it == k.event_flags.end()) { ret(ctx, kErrorUnknownEventFlag); return; }
        it->second.bits |= arg(ctx, 1);
        wake_event_flag_waiters(r, uid);
        ret(ctx, 0u);
        maybe_preempt(r, ctx);
    });
    reg(rt, lib, 0x812346E4u, [](Runtime &, AllegrexContext &ctx) {  // sceKernelClearEventFlag
        const auto it = k.event_flags.find(static_cast<std::int32_t>(arg(ctx, 0)));
        if (it == k.event_flags.end()) { ret(ctx, kErrorUnknownEventFlag); return; }
        it->second.bits &= arg(ctx, 1);
        ret(ctx, 0u);
    });
    reg(rt, lib, 0x402FCF22u, [](Runtime &r, AllegrexContext &ctx) {  // sceKernelWaitEventFlag
        const auto uid = static_cast<std::int32_t>(arg(ctx, 0));
        const auto it = k.event_flags.find(uid);
        if (it == k.event_flags.end()) { ret(ctx, kErrorUnknownEventFlag); return; }
        const std::uint32_t pattern = arg(ctx, 1), mode = arg(ctx, 2), out = arg(ctx, 3);
        if (event_flag_matches(it->second.bits, pattern, mode)) {
            if (out != 0u) r.memory().store32(out, it->second.bits);
            apply_event_flag_clear(it->second, pattern, mode);
            ret(ctx, 0u);
            return;
        }
        Thread *self = find_thread(k.current);
        if (self) {
            self->wait_id = uid; self->wait_a = pattern; self->wait_b = mode;
            self->wait_out = out; self->timeout_ptr = arg(ctx, 4);
        }
        block_and_switch(r, ctx, WaitKind::EventFlag, timeout_deadline(r, arg(ctx, 4)));
    });

    reg(rt, lib, 0xE81CAF8Fu, [](Runtime &, AllegrexContext &ctx) {  // sceKernelCreateCallback
        const std::int32_t uid = new_uid();
        k.callbacks.insert(uid);
        ret(ctx, static_cast<std::uint32_t>(uid));
    });
    reg_value(rt, lib, 0xEDBA5844u, 0u);  // sceKernelDeleteCallback
    reg_value(rt, lib, 0x349D6D6Cu, 0u);  // sceKernelCheckCallback
    reg(rt, lib, 0x82BC5777u, [](Runtime &, AllegrexContext &ctx) { ret64(ctx, k.time_us); });
    reg(rt, lib, 0x369ED59Du, [](Runtime &, AllegrexContext &ctx) {
        ret(ctx, static_cast<std::uint32_t>(k.time_us));
    });
}

void install_kernel_misc(Runtime &rt) {
    reg(rt, "SysMemUserForUser", 0x237DBD4Fu, [](Runtime &r, AllegrexContext &ctx) {  // AllocPartitionMemory
        const std::string name = arg(ctx, 1) ? r.memory().read_c_string(arg(ctx, 1), 32u) : "block";
        const auto address = allocate(arg(ctx, 3), arg(ctx, 2), arg(ctx, 4), name);
        if (!address) { ret(ctx, kErrorNoMemory); return; }
        log_line("alloc " + name + " size=" + psprecomp::hex32(arg(ctx, 3)) + " at " + psprecomp::hex32(*address));
        ret(ctx, block_uid_at(*address));
    });
    reg(rt, "SysMemUserForUser", 0xB6D61D02u, [](Runtime &, AllegrexContext &ctx) {
        free_block(arg(ctx, 0));
        ret(ctx, 0u);
    });
    reg(rt, "SysMemUserForUser", 0x9D9A5BA1u, [](Runtime &, AllegrexContext &ctx) {  // GetBlockHeadAddr
        for (const auto &block : k.blocks)
            if (block.uid == arg(ctx, 0)) { ret(ctx, block.address); return; }
        ret(ctx, kErrorUnknownUid);
    });
    reg(rt, "SysMemUserForUser", 0xA291F107u, [](Runtime &, AllegrexContext &ctx) { ret(ctx, max_free()); });

    reg(rt, "UtilsForUser", 0x91E4F6A7u, [](Runtime &, AllegrexContext &ctx) {  // LibcClock
        ret(ctx, static_cast<std::uint32_t>(k.time_us));
    });
    reg(rt, "UtilsForUser", 0x27CC57F0u, [](Runtime &r, AllegrexContext &ctx) {  // LibcTime
        const auto seconds = static_cast<std::uint32_t>(1136073600u + k.time_us / 1000000u);  // 2006-01-01
        if (arg(ctx, 0) != 0u) r.memory().store32(arg(ctx, 0), seconds);
        ret(ctx, seconds);
    });
    reg(rt, "UtilsForUser", 0x71EC4271u, [](Runtime &r, AllegrexContext &ctx) {  // LibcGettimeofday
        if (arg(ctx, 0) != 0u) {
            r.memory().store32(arg(ctx, 0), static_cast<std::uint32_t>(1136073600u + k.time_us / 1000000u));
            r.memory().store32(arg(ctx, 0) + 4u, static_cast<std::uint32_t>(k.time_us % 1000000u));
        }
        ret(ctx, 0u);
    });
    reg_value(rt, "UtilsForUser", 0x6AD345D7u, 0u);  // SetGPO

    reg_value(rt, "sceSuspendForUser", 0x090CCB3Fu, 0u);  // PowerTick
    reg(rt, "sceSuspendForUser", 0x3E0271D3u, [](Runtime &r, AllegrexContext &ctx) {  // VolatileMemLock
        if (arg(ctx, 1) != 0u) r.memory().store32(arg(ctx, 1), 0x08400000u);
        if (arg(ctx, 2) != 0u) r.memory().store32(arg(ctx, 2), 0x00400000u);
        ret(ctx, 0u);
    });
    reg_value(rt, "sceSuspendForUser", 0xA569E425u, 0u);

    reg_value(rt, "LoadExecForUser", 0x4AC57943u, 0u);  // RegisterExitCallback
    reg(rt, "LoadExecForUser", 0x05572A5Fu, [](Runtime &r, AllegrexContext &) { r.stop("sceKernelExitGame"); });

    std::int32_t *next_module = new std::int32_t(0x500);
    const auto load_module = [next_module](Runtime &r, AllegrexContext &ctx) {
        log_line("load module " + (arg(ctx, 0) ? r.memory().read_c_string(arg(ctx, 0), 128u) : std::string("<buffer>")));
        ret(ctx, static_cast<std::uint32_t>((*next_module)++));
    };
    reg(rt, "ModuleMgrForUser", 0x977DE386u, load_module);
    reg(rt, "ModuleMgrForUser", 0xF9275D98u, load_module);
    reg(rt, "ModuleMgrForUser", 0x50F0C1ECu, [](Runtime &r, AllegrexContext &ctx) {  // StartModule
        if (arg(ctx, 3) != 0u) r.memory().store32(arg(ctx, 3), 0u);
        ret(ctx, arg(ctx, 0));
    });
    reg(rt, "ModuleMgrForUser", 0xD675EBB8u, [](Runtime &r, AllegrexContext &) { r.stop("sceKernelSelfStopUnloadModule"); });

    reg_value(rt, "StdioForUser", 0x172D316Eu, 0u);
    reg_value(rt, "StdioForUser", 0xA6BAB2E9u, 1u);
    reg_value(rt, "StdioForUser", 0xF78BA90Au, 2u);

    reg(rt, "InterruptManager", 0xCA04A2B9u, [](Runtime &, AllegrexContext &ctx) {  // RegisterSubIntrHandler
        auto &handler = k.sub_interrupts[arg(ctx, 0)][arg(ctx, 1)];
        handler.handler = arg(ctx, 2);
        handler.arg = arg(ctx, 3);
        log_line("sub interrupt " + std::to_string(arg(ctx, 0)) + "/" + std::to_string(arg(ctx, 1)) +
                 " handler=" + psprecomp::hex32(arg(ctx, 2)));
        ret(ctx, 0u);
    });
    reg(rt, "InterruptManager", 0xD61E6961u, [](Runtime &, AllegrexContext &ctx) {
        k.sub_interrupts[arg(ctx, 0)].erase(arg(ctx, 1));
        ret(ctx, 0u);
    });
    reg(rt, "InterruptManager", 0xFB8E22ECu, [](Runtime &, AllegrexContext &ctx) {
        k.sub_interrupts[arg(ctx, 0)][arg(ctx, 1)].enabled = true;
        ret(ctx, 0u);
    });
}

void install_io(Runtime &rt) {
    constexpr const char *lib = "IoFileMgrForUser";
    reg(rt, lib, 0x109F50BCu, [](Runtime &r, AllegrexContext &ctx) {  // sceIoOpen
        const std::string psp_path = r.memory().read_c_string(arg(ctx, 0), 256u);
        const std::uint32_t flags = arg(ctx, 1);
        const auto lbn = map_lbn_path(psp_path);
        const auto host = lbn ? std::optional<fs::path>(lbn->first) : map_path(psp_path);
        if (k.observer.on_file_open) k.observer.on_file_open(lbn ? host->generic_string() : psp_path);
        if (!host) { ret(ctx, kErrorFileNotFound); return; }
        const bool write = (flags & 2u) != 0u;
        std::FILE *file = nullptr;
        std::uint32_t riff_key = 0u;
        std::string opened = host->string();
        if (!write) {
#if defined(__vita__)
            // The title movie with the 2.0 logo ships in the VPK
            // (2026-11-13): read before the player's copy of the game's.
            if (lower(host->generic_string()).find("ovid/startb.pmf") != std::string::npos) {
                file = std::fopen("app0:ovid/startB.pmf", "rb");
                if (file != nullptr) opened = "app0:ovid/startB.pmf";
            }
            if (file == nullptr)
#endif
            file = std::fopen(host->string().c_str(), "rb");
            if (file == nullptr) {
                if (const int n = added_track(*host); n >= 0) {
                    const fs::path stand_in = added_track_template(*host);
                    riff_key = added_track_key(stand_in, n);
                    if (riff_key != 0u) file = std::fopen(stand_in.string().c_str(), "rb");
                    if (file != nullptr) {
                        music::add_mp3(riff_key, trax::file_of(static_cast<std::uint32_t>(n)));
                        opened = stand_in.string();
                    }
                }
            }
            if (file != nullptr && lbn) std::fseek(file, static_cast<long>(lbn->second), SEEK_SET);
        } else {
            std::error_code ec;
            fs::create_directories(host->parent_path(), ec);
            const bool exists = fs::exists(*host, ec);
            const char *mode = (flags & 0x400u) != 0u || !exists ? ((flags & 0x200u) != 0u || exists ? "w+b" : nullptr)
                                                                 : "r+b";
            if (mode != nullptr) file = std::fopen(host->string().c_str(), mode);
            if (file != nullptr && (flags & 0x100u) != 0u) std::fseek(file, 0, SEEK_END);
        }
        log_line("open " + psp_path + (file ? "" : " -> not found"));
        if (file == nullptr) { ret(ctx, kErrorFileNotFound); return; }
        const std::int32_t fd = k.next_fd++;
        k.files[fd] = OpenFile{file, psp_path, 0};
        k.files[fd].riff_key = riff_key;
        {
            const std::string name = lower(host->generic_string());
            const bool credits = name.size() >= 11u && name.compare(name.size() - 11u, 11u, "credits.pmf") == 0;
            // The credits' movie (2026-11-11): not played, the names scroll on
            // black. With it (~300 texture uploads a frame) the Vita ran out of
            // memory in the credits (0.0.69); PSPRECOMP_BURNOUT_CREDITS_MOVIE=1 keeps it.
            if (credits && std::getenv("PSPRECOMP_BURNOUT_CREDITS_MOVIE") == nullptr) std::fprintf(stderr, "[movie] credits: no movie\n");
            else if (name.size() > 4u && name.compare(name.size() - 4u, 4u, ".pmf") == 0) k.movie_path = opened;
        }
        ret(ctx, static_cast<std::uint32_t>(fd));
    });
    reg(rt, lib, 0x810C4BC3u, [](Runtime &, AllegrexContext &ctx) {  // sceIoClose
        const auto it = k.files.find(static_cast<std::int32_t>(arg(ctx, 0)));
        if (it == k.files.end()) { ret(ctx, kErrorBadFile); return; }
        finish_async(it->second);
        std::fclose(it->second.file);
        k.files.erase(it);
        ret(ctx, 0u);
    });
    reg(rt, lib, 0x6A638D83u, [](Runtime &r, AllegrexContext &ctx) {  // sceIoRead
        ret(ctx, static_cast<std::uint32_t>(file_read(r, static_cast<std::int32_t>(arg(ctx, 0)), arg(ctx, 1), arg(ctx, 2))));
    });
    reg(rt, lib, 0xA0B5A7C2u, [](Runtime &r, AllegrexContext &ctx) {  // sceIoReadAsync
        const auto fd = static_cast<std::int32_t>(arg(ctx, 0));
        const auto it = k.files.find(fd);
        if (async_io_enabled() && it != k.files.end() && it->second.file != nullptr && it->second.riff_key == 0u) {
            finish_async(it->second);
            const std::uint32_t size = arg(ctx, 2);
            std::uint8_t *host = r.memory().raw_pointer(arg(ctx, 1), size);
            if (host != nullptr || size == 0u) {
                auto op = std::make_shared<AsyncRead>();
                std::FILE *file = it->second.file;
                it->second.pending = op;
                start_async_read(op, file, host, size);
                ret(ctx, 0u);
                return;
            }
        }
        const std::int64_t result = file_read(r, fd, arg(ctx, 1), arg(ctx, 2));
        if (const auto at = k.files.find(fd); at != k.files.end()) at->second.async_result = result;
        ret(ctx, result < 0 ? static_cast<std::uint32_t>(result) : 0u);
    });
    reg(rt, lib, 0x3251EA56u, [](Runtime &r, AllegrexContext &ctx) {  // sceIoPollAsync: 1 while busy
        const auto it = k.files.find(static_cast<std::int32_t>(arg(ctx, 0)));
        if (it == k.files.end()) { ret(ctx, kErrorBadFile); return; }
        if (it->second.pending && !it->second.pending->done.load(std::memory_order_acquire)) { ret(ctx, 1u); return; }
        finish_async(it->second);
        if (arg(ctx, 1) != 0u) store64(r, arg(ctx, 1), static_cast<std::uint64_t>(it->second.async_result));
        ret(ctx, 0u);
    });
    reg(rt, lib, 0x35DBD746u, [](Runtime &r, AllegrexContext &ctx) {  // sceIoWaitAsyncCB
        const auto it = k.files.find(static_cast<std::int32_t>(arg(ctx, 0)));
        if (it == k.files.end()) { ret(ctx, kErrorBadFile); return; }
        finish_async(it->second);
        if (arg(ctx, 1) != 0u) store64(r, arg(ctx, 1), static_cast<std::uint64_t>(it->second.async_result));
        ret(ctx, 0u);
    });
    reg(rt, lib, 0x42EC03ACu, [](Runtime &r, AllegrexContext &ctx) {  // sceIoWrite
        const auto fd = static_cast<std::int32_t>(arg(ctx, 0));
        const std::uint32_t size = arg(ctx, 2);
        const std::uint8_t *data = r.memory().raw_pointer(arg(ctx, 1), size);
        if (data == nullptr) { ret(ctx, kErrorBadFile); return; }
        if (fd == 1 || fd == 2) {
            if (k.options.verbose) std::cerr.write(reinterpret_cast<const char *>(data), size);
            ret(ctx, size);
            return;
        }
        const auto it = k.files.find(fd);
        if (it == k.files.end()) { ret(ctx, kErrorBadFile); return; }
        finish_async(it->second);
        ret(ctx, static_cast<std::uint32_t>(std::fwrite(data, 1u, size, it->second.file)));
    });
    reg(rt, lib, 0x27EB27B8u, [](Runtime &, AllegrexContext &ctx) {  // sceIoLseek
        const auto it = k.files.find(static_cast<std::int32_t>(arg(ctx, 0)));
        if (it == k.files.end()) { ret64(ctx, static_cast<std::uint64_t>(static_cast<std::int64_t>(static_cast<std::int32_t>(kErrorBadFile)))); return; }
        finish_async(it->second);
        const auto offset = static_cast<std::int64_t>(static_cast<std::uint64_t>(arg(ctx, 2)) |
                                                      (static_cast<std::uint64_t>(arg(ctx, 3)) << 32u));
        const int whence = arg(ctx, 4) == 1u ? SEEK_CUR : arg(ctx, 4) == 2u ? SEEK_END : SEEK_SET;
#if defined(_WIN32)
        _fseeki64(it->second.file, offset, whence);
        ret64(ctx, static_cast<std::uint64_t>(_ftelli64(it->second.file)));
#else
        std::fseek(it->second.file, static_cast<long>(offset), whence);
        ret64(ctx, static_cast<std::uint64_t>(std::ftell(it->second.file)));
#endif
    });
    reg(rt, lib, 0xACE946E8u, [](Runtime &r, AllegrexContext &ctx) {  // sceIoGetstat
        const auto host = map_path(r.memory().read_c_string(arg(ctx, 0), 256u));
        std::error_code ec;
        if (host && is_virtual_directory(*host)) { write_stat(r, arg(ctx, 1), true, 2048u); ret(ctx, 0u); return; }
        if (host && !fs::exists(*host, ec) && added_track(*host) >= 0) {
            write_stat(r, arg(ctx, 1), false, fs::file_size(added_track_template(*host), ec));
            ret(ctx, 0u);
            return;
        }
        if (!host || !fs::exists(*host, ec)) { ret(ctx, kErrorFileNotFound); return; }
        const bool directory = fs::is_directory(*host, ec);
        write_stat(r, arg(ctx, 1), directory, directory ? 0u : fs::file_size(*host, ec));
        ret(ctx, 0u);
    });
    reg(rt, lib, 0xB29DDF9Cu, [](Runtime &r, AllegrexContext &ctx) {  // sceIoDopen
        const std::string psp_path = r.memory().read_c_string(arg(ctx, 0), 256u);
        const auto host = map_path(psp_path);
        std::error_code ec;
        log_line("dopen " + psp_path);
        if (!host || (!is_virtual_directory(*host) && !fs::is_directory(*host, ec))) {
            ret(ctx, kErrorFileNotFound);
            return;
        }
        // Match a mastered UMD: case-insensitive order. The game recurses into
        // every directory entry, so "." and ".." are not reported.
        OpenDirectory directory;
        std::vector<DirectoryItem> items = virtual_directory_items(*host);
        if (!is_virtual_directory(*host)) for (const auto &entry : fs::directory_iterator(*host, ec)) {
            const bool is_directory = entry.is_directory(ec);
            items.push_back({entry.path().filename().string(), entry.path(), is_directory,
                             is_directory ? 2048u : entry.file_size(ec)});
        }
        // The added EA Trax tracks' stand-ins (trax.cpp) in the music folder.
        if (trax::added() > 0 && lower(host->filename().string()) == "music" ||
            (trax::added() > 0 && host->filename().empty() && lower(host->parent_path().filename().string()) == "music")) {
            const fs::path folder = host->filename().empty() ? host->parent_path() : *host;
            const auto size = fs::file_size(added_track_template(folder / "x"), ec);
            for (std::uint32_t n = 24u; !ec && !trax::file_of(n).empty(); ++n) {
                char name[32];
                std::snprintf(name, sizeof(name), "EATrax%02u.mus", n);
                items.push_back({name, folder / name, false, size});
            }
        }
        std::sort(items.begin(), items.end(), [](const auto &a, const auto &b) { return lower(a.name) < lower(b.name); });
        directory.entries.insert(directory.entries.end(), items.begin(), items.end());
        const std::int32_t fd = k.next_fd++;
        k.directories[fd] = std::move(directory);
        ret(ctx, static_cast<std::uint32_t>(fd));
    });
    reg(rt, lib, 0xE3EB004Cu, [](Runtime &r, AllegrexContext &ctx) {  // sceIoDread
        const auto it = k.directories.find(static_cast<std::int32_t>(arg(ctx, 0)));
        if (it == k.directories.end()) { ret(ctx, kErrorBadFile); return; }
        if (it->second.next >= it->second.entries.size()) { ret(ctx, 0u); return; }
        const auto &entry = it->second.entries[it->second.next++];
        const std::uint32_t dirent = arg(ctx, 1);
        write_stat(r, dirent, entry.directory, entry.size);
        r.memory().store32(dirent + 64u, lba_for(entry.path, entry.size));  // st_private[0]: start sector
        r.memory().zero(dirent + 88u, 256u);
        std::vector<std::uint8_t> bytes(entry.name.begin(), entry.name.end());
        if (bytes.size() > 255u) bytes.resize(255u);
        r.memory().copy_in(dirent + 88u, bytes);
        ret(ctx, 1u);
    });
    reg(rt, lib, 0xEB092469u, [](Runtime &, AllegrexContext &ctx) {  // sceIoDclose
        ret(ctx, k.directories.erase(static_cast<std::int32_t>(arg(ctx, 0))) ? 0u : kErrorBadFile);
    });
    reg(rt, lib, 0x54F5FB11u, [](Runtime &r, AllegrexContext &ctx) {  // sceIoDevctl
        const std::uint32_t command = arg(ctx, 1);
        const std::uint32_t out = arg(ctx, 4), out_length = arg(ctx, 5);
        if (command == 0x01F20001u && out_length >= 8u && r.memory().contains(out, 8u)) {  // UMD disc type
            r.memory().store32(out + 0u, 0u);
            r.memory().store32(out + 4u, 0x10u);  // PSP game disc
        }
        // Memory stick state: the game asks whether it is inserted before each
        // autosave and turns autosave off when the answer is no (the output
        // used to stay unwritten, read as "not inserted").
        if (command == 0x02025806u && out_length >= 4u && r.memory().contains(out, 4u)) r.memory().store32(out, 1u);  // inserted
        if (command == 0x02025801u && out_length >= 4u && r.memory().contains(out, 4u)) r.memory().store32(out, 4u);  // ready
        if (command == 0x02425818u && arg(ctx, 2) != 0u) {  // ms0 free space
            const std::uint32_t info = r.memory().load32(arg(ctx, 2));
            if (r.memory().contains(info, 20u)) {
                r.memory().store32(info + 0u, 0x10000u);
                r.memory().store32(info + 4u, 0x8000u);
                r.memory().store32(info + 8u, 0x8000u);
                r.memory().store32(info + 12u, 512u);
                r.memory().store32(info + 16u, 64u);
            }
        }
        ret(ctx, 0u);
    });
    reg_value(rt, lib, 0xB293727Fu, 0u);  // ChangeAsyncPriority
    reg_value(rt, lib, 0x779103A0u, 0u);  // Rename
}


void call_guest(AllegrexContext &ctx, std::uint32_t function, std::initializer_list<std::uint32_t> args,
                std::function<std::uint32_t(Runtime &, std::uint32_t)> on_return);

void install_display_input(Runtime &rt) {
    reg_value(rt, "sceDisplay", 0x0E20F177u, 0u);  // SetMode
    reg(rt, "sceDisplay", 0x289D82FEu, [](Runtime &r, AllegrexContext &ctx) {  // SetFrameBuf
        workload::end_frame(r.memory());
        PERF_ONLY(perf::emulation_flip(k.vblanks, 0.0, sas_worker::active()));
#if defined(BURNOUT_GE_RENDER)
        if (front::g_enabled) {
            // At most two frames ahead of the front end.
            const double before = front::g_wait_ms;
            front::wait([] { return front::g_queued_flips < 2u; });
            front::g_wait_flip_ms += front::g_wait_ms - before;
            front::Request request;
            request.kind = front::Request::Kind::Flip;
            request.address = arg(ctx, 0);
            request.stride = arg(ctx, 1);
            request.format = arg(ctx, 2);
            request.vblank = k.vblanks;
            front::post(std::move(request));
        } else {
            render::frame_buffer_set(r.memory(), arg(ctx, 0), arg(ctx, 1), arg(ctx, 2), k.vblanks);
        }
        static std::uint32_t flips = 0u;
        if (++flips % 300u == 0u) gl::trace(("emulation threads (ms/flip): " + thread_time_report(300.0)).c_str());
        if (flips % 300u == 0u) {
            const std::string load = core_load::report();
            if (!load.empty()) gl::trace(load.c_str());
        }
#endif
        if (k.observer.on_set_frame_buffer) k.observer.on_set_frame_buffer(arg(ctx, 0), k.vblanks);
        ret(ctx, 0u);
    });
    reg(rt, "sceDisplay", 0x8EB9EC49u, [](Runtime &r, AllegrexContext &ctx) {  // WaitVblankCB
        loop_probe_wait();
        if (k.observer.on_wait_vblank) k.observer.on_wait_vblank(k.current, k.vblanks);
        if (Thread *self = find_thread(k.current)) self->wait_a = static_cast<std::uint32_t>(k.vblanks + 1u);
        block_and_switch(r, ctx, WaitKind::Vblank);
    });

    reg(rt, "sceCtrl", 0x1F4011E6u, [](Runtime &, AllegrexContext &ctx) { ret(ctx, 0u); });  // SetSamplingMode
    reg(rt, "sceCtrl", 0x1F803938u, [](Runtime &r, AllegrexContext &ctx) {  // ReadBufferPositive
        const std::uint32_t buttons = k.observer.controller_buttons ? k.observer.controller_buttons(k.vblanks) : 0u;
        const std::uint32_t count = std::max<std::uint32_t>(arg(ctx, 1), 1u);
        for (std::uint32_t i = 0; i < count; ++i) {
            const std::uint32_t pad = arg(ctx, 0) + i * 16u;
            r.memory().zero(pad, 16u);
            r.memory().store32(pad + 0u, static_cast<std::uint32_t>(k.time_us));
            r.memory().store32(pad + 4u, buttons);
            const std::uint32_t analog = k.observer.controller_analog ? k.observer.controller_analog() : 0x8080u;
            r.memory().store8(pad + 8u, static_cast<std::uint8_t>(analog & 0xFFu));
            r.memory().store8(pad + 9u, static_cast<std::uint8_t>((analog >> 8u) & 0xFFu));
        }
        ret(ctx, count);
        std::uint32_t function = 0u, a0 = 0u, a1 = 0u;
        if (k.observer.guest_call && k.observer.guest_call(function, a0, a1))
            call_guest(ctx, function, {a0, a1}, [count](Runtime &, std::uint32_t) { return count; });
    });
}

void install_ge(Runtime &rt) {
    constexpr const char *lib = "sceGe_user";
    reg_value(rt, lib, 0xE47E40E4u, 0x04000000u);  // EdramGetAddr
    reg(rt, lib, 0xAB49E76Au, [](Runtime &r, AllegrexContext &ctx) { ret(ctx, ge_enqueue(r, ctx)); });
    reg(rt, lib, 0x1C0D95A6u, [](Runtime &r, AllegrexContext &ctx) { ret(ctx, ge_enqueue(r, ctx)); });
    reg(rt, lib, 0xE0D68148u, [](Runtime &r, AllegrexContext &ctx) {  // UpdateStallAddr
        ::burnout::skid::join();  // the vertices made on another core are in place
        ::burnout::particles::join();
#if defined(BURNOUT_GE_RENDER)
        if (front::g_enabled) {
            const auto id = static_cast<std::int32_t>(arg(ctx, 0));
            if (front::g_open_lists.count(id) != 0u) {
                front::Request request;
                request.kind = front::Request::Kind::Stall;
                request.id = id;
                request.address = arg(ctx, 1);
                front::post(std::move(request));
            }
            ret(ctx, 0u);
            return;
        }
#endif
        const auto it = k.ge_lists.find(static_cast<std::int32_t>(arg(ctx, 0)));
        if (it != k.ge_lists.end()) {
            it->second.stall = arg(ctx, 1);
            ge_scan(r, it->second);
            if (it->second.done) k.ge_lists.erase(it);
        }
        ret(ctx, 0u);
    });
    // ListSync and DrawSync: inline, every accepted list is complete.
    reg(rt, lib, 0x03444EB4u, [](Runtime &, AllegrexContext &ctx) {  // ListSync(id, mode)
        ret(ctx, ge_front_sync(arg(ctx, 1), static_cast<std::int32_t>(arg(ctx, 0))));
    });
    reg(rt, lib, 0xB287BD61u, [](Runtime &, AllegrexContext &ctx) {  // DrawSync(mode)
        ret(ctx, ge_front_sync(arg(ctx, 0), -1));
    });
    reg_value(rt, lib, 0xB448EC0Du, 0u);  // Break
    reg_value(rt, lib, 0x4C06E472u, 0u);  // Continue
    reg(rt, lib, 0xA4FC06A4u, [](Runtime &r, AllegrexContext &ctx) {  // SetCallback
        const std::uint32_t data = arg(ctx, 0);
        GeCallback callback{r.memory().load32(data), r.memory().load32(data + 4u),
                            r.memory().load32(data + 8u), r.memory().load32(data + 12u)};
        const std::int32_t id = k.next_ge_callback++;
        k.ge_callbacks[id] = callback;
        log_line("ge callback " + std::to_string(id) + " signal=" + psprecomp::hex32(callback.signal_func) +
                 " finish=" + psprecomp::hex32(callback.finish_func));
        ret(ctx, static_cast<std::uint32_t>(id));
    });
    reg(rt, lib, 0x05DB22CEu, [](Runtime &, AllegrexContext &ctx) {
        k.ge_callbacks.erase(static_cast<std::int32_t>(arg(ctx, 0)));
        ret(ctx, 0u);
    });
}

// Hands one output buffer of a channel to the host sound output.
void audio_submit(Runtime &r, std::uint32_t channel, std::uint32_t left, std::uint32_t right, std::uint32_t buffer) {
    if (!audio::enabled() || channel >= k.audio.size() || buffer == 0u) return;
    const auto &ch = k.audio[channel];
    const std::uint32_t bytes = ch.samples * (ch.mono ? 2u : 4u);
    const std::uint8_t *data = r.memory().raw_pointer(buffer, bytes);
    if (data == nullptr) return;
    const auto *samples = reinterpret_cast<const std::int16_t *>(data);
    if (sas_worker::active() && buffer == g_sas_out) {
        sas_worker::post([channel, samples, frames = ch.samples, stereo = !ch.mono, left, right] {
            audio::submit(channel, samples, frames, stereo, left, right);
        });
        return;
    }
    audio::submit(channel, samples, ch.samples, !ch.mono, left, right);
    if (k.current >= 0) {
        const Thread *self = find_thread(k.current);
        if (self != nullptr && self->entry == 0x08A73C20u) snd_native::output_dump(channel, data, bytes);
    }
}

// Virtual time one output call of `channel` lasts: the samples' real length,
// scaled so the game keeps the host queue fed when it runs slower than real
// time (see audio::pace).
std::uint64_t audio_duration(std::uint32_t channel) {
    const double us = static_cast<double>(k.audio[channel].samples) * 1000000.0 / 44100.0;
    return static_cast<std::uint64_t>(us * (audio::enabled() ? audio::pace(channel) : 1.0));
}

void audio_block(Runtime &r, AllegrexContext &ctx, std::uint32_t channel) {
    if (channel >= k.audio.size()) { ret(ctx, 0x80260003u); return; }
    auto &ch = k.audio[channel];
    const std::uint64_t duration = audio_duration(channel);
    const std::uint64_t start = std::max(k.time_us, ch.busy_until);
    ch.busy_until = start + duration;
    if (start <= k.time_us) { ret(ctx, 0u); return; }
    block_and_switch(r, ctx, WaitKind::Delay, start);
}


void install_audio(Runtime &rt) {
    constexpr const char *lib = "sceAudio";
    reg(rt, lib, 0x5EC81C55u, [](Runtime &, AllegrexContext &ctx) {  // ChReserve
        auto channel = static_cast<std::int32_t>(arg(ctx, 0));
        if (channel < 0) {
            channel = -1;
            for (std::size_t i = 0; i < k.audio.size(); ++i)
                if (!k.audio[i].reserved) { channel = static_cast<std::int32_t>(i); break; }
        }
        if (channel < 0 || channel >= static_cast<std::int32_t>(k.audio.size())) { ret(ctx, 0x80260002u); return; }
        k.audio[static_cast<std::size_t>(channel)] = AudioChannel{true, arg(ctx, 1), k.time_us, arg(ctx, 2) == 0x10u};
        ret(ctx, static_cast<std::uint32_t>(channel));
    });
    reg(rt, lib, 0x6FC46853u, [](Runtime &, AllegrexContext &ctx) {
        if (arg(ctx, 0) < k.audio.size()) k.audio[arg(ctx, 0)] = AudioChannel{};
        ret(ctx, 0u);
    });
    reg(rt, lib, 0x136CAF51u, [](Runtime &r, AllegrexContext &ctx) {  // OutputBlocking(channel, volume, buffer)
        audio_submit(r, arg(ctx, 0), arg(ctx, 1), arg(ctx, 1), arg(ctx, 2));
        audio_block(r, ctx, arg(ctx, 0));
    });
    reg(rt, lib, 0x13F592BCu, [](Runtime &r, AllegrexContext &ctx) {  // OutputPannedBlocking(channel, left, right, buffer)
        audio_submit(r, arg(ctx, 0), arg(ctx, 1), arg(ctx, 2), arg(ctx, 3));
        audio_block(r, ctx, arg(ctx, 0));
    });
    reg(rt, lib, 0xE2D56B2Du, [](Runtime &r, AllegrexContext &ctx) {  // OutputPanned (non-blocking)
        if (arg(ctx, 0) >= k.audio.size()) { ret(ctx, 0x80260003u); return; }
        auto &ch = k.audio[arg(ctx, 0)];
        const std::uint64_t duration = audio_duration(arg(ctx, 0));
        if (ch.busy_until > k.time_us + duration) { ret(ctx, kErrorAudioBusy); return; }
        ch.busy_until = std::max(k.time_us, ch.busy_until) + duration;
        audio_submit(r, arg(ctx, 0), arg(ctx, 1), arg(ctx, 2), arg(ctx, 3));
        ret(ctx, 0u);
    });
    reg(rt, lib, 0xB011922Fu, [](Runtime &, AllegrexContext &ctx) {  // GetChannelRestLength
        if (arg(ctx, 0) >= k.audio.size()) { ret(ctx, 0x80260003u); return; }
        const auto &ch = k.audio[arg(ctx, 0)];
        const std::uint64_t rest_us = ch.busy_until > k.time_us ? ch.busy_until - k.time_us : 0u;
        ret(ctx, static_cast<std::uint32_t>(rest_us * 44100u / 1000000u));
    });
    reg(rt, lib, 0xCB2E439Eu, [](Runtime &, AllegrexContext &ctx) {  // SetChannelDataLen
        if (arg(ctx, 0) < k.audio.size()) k.audio[arg(ctx, 0)].samples = arg(ctx, 1);
        ret(ctx, 0u);
    });
    reg(rt, lib, 0x95FD0C2Du, [](Runtime &, AllegrexContext &ctx) {  // ChangeChannelConfig(channel, format)
        if (arg(ctx, 0) < k.audio.size()) k.audio[arg(ctx, 0)].mono = arg(ctx, 1) == 0x10u;
        ret(ctx, 0u);
    });
    reg_value(rt, lib, 0xB7E1D8E7u, 0u);

    constexpr const char *sas = "sceSasCore";
    // With a mixer thread, each call also updates the shadow voices the
    // emulation thread keeps (sas::set_state_only), so the end flags and
    // envelope heights the game reads after each grain need no wait.
    const auto sas_apply = [](std::function<void()> work) {
        if (snd_native::active()) {
            std::lock_guard lock(snd_native::g_mutex);
            work();
            return;
        }
        if (sas_worker::active()) work();
        sas_worker::post_deferred(std::move(work));
    };
    // With sound off, init fails as it did while the import stubs were not
    // dispatched (the wrapper's own 0x80420000): the game then leaves its SAS
    // voices alone, which saves it real CPU time and keeps the PC validation
    // runs as they were.
    reg(rt, sas, 0x42778A9Fu, [](Runtime &, AllegrexContext &ctx) {  // __sceSasInit(core, grain, voices, mode, rate)
        std::fprintf(stderr, "[snd] __sceSasInit grain %u voices %u, sound %s\n", arg(ctx, 1), arg(ctx, 2), audio::enabled() ? "on" : "off");
        if (!audio::enabled()) { ret(ctx, 0x80420000u); return; }
        k.sas_grain = std::max<std::uint32_t>(arg(ctx, 1), 64u);
        sas_worker::drain();
        std::lock_guard lock(snd_native::g_mutex);
        sas::init(k.sas_grain);
        sas::set_state_only(sas_worker::active() && !snd_native::active());
        ret(ctx, 0u);
    });
    reg(rt, sas, 0xA3589D81u, [](Runtime &r, AllegrexContext &ctx) {  // __sceSasCore(core, out)
        workload::sas_core(k.time_us);
        if (!r.memory().contains(arg(ctx, 1), k.sas_grain * 4u)) { ret(ctx, 0u); return; }
        if (audio::enabled()) {
            auto *out = reinterpret_cast<std::int16_t *>(r.memory().raw_pointer(arg(ctx, 1), k.sas_grain * 4u));
            g_sas_out = arg(ctx, 1);
            ++g_sas_grains;
            if (snd_native::active()) {
                std::lock_guard lock(snd_native::g_mutex);
                sas::mix(out);
            } else if (sas_worker::active()) {
                const double started = host_now_ms();
                sas::mix(out);  // the shadow voices' state only
                g_sas_ms += host_now_ms() - started;
                PERF_ONLY(perf::add_audio_ms(host_now_ms() - started));
                sas_worker::post([out] { sas::mix(out); });
            } else {
                const double started = host_now_ms();
                sas::mix(out);
                g_sas_ms += host_now_ms() - started;
                PERF_ONLY(perf::add_audio_ms(host_now_ms() - started));
            }
        }
        else r.memory().zero(arg(ctx, 1), k.sas_grain * 4u);
        ret(ctx, 0u);
    });
    reg(rt, sas, 0x68A46B95u, [](Runtime &, AllegrexContext &ctx) {  // GetEndFlag (shadow with a mixer thread)
        std::lock_guard lock(snd_native::g_mutex);
        ret(ctx, audio::enabled() ? sas::end_flags() : 0xFFFFFFFFu);
    });
    const auto voice = [](const AllegrexContext &ctx) { return static_cast<int>(arg(ctx, 1)); };
    reg(rt, sas, 0x99944089u, [voice, sas_apply](Runtime &r, AllegrexContext &ctx) {  // SetVoice(core, voice, vag, size, loop)
        workload::sas_set_voice(arg(ctx, 1), arg(ctx, 3), arg(ctx, 4) != 0u);
        sas_apply([v = voice(ctx), vag = r.memory().raw_pointer(arg(ctx, 2), arg(ctx, 3)), size = arg(ctx, 3),
                          loop = arg(ctx, 4) != 0u] { sas::set_voice(v, vag, size, loop); });
        ret(ctx, 0u);
    });
    reg(rt, sas, 0xAD84D37Fu, [voice, sas_apply](Runtime &, AllegrexContext &ctx) {  // SetPitch
        workload::sas_set_pitch(arg(ctx, 1), arg(ctx, 2));
        sas_apply([v = voice(ctx), pitch = arg(ctx, 2)] { sas::set_pitch(v, pitch); });
        ret(ctx, 0u);
    });
    reg(rt, sas, 0x76F01ACAu, [voice, sas_apply](Runtime &, AllegrexContext &ctx) {  // SetKeyOn
        workload::sas_key_on(arg(ctx, 1), k.time_us);
        sas_apply([v = voice(ctx)] { sas::key_on(v); });
        ret(ctx, 0u);
    });
    reg(rt, sas, 0xA0CF2FA4u, [voice, sas_apply](Runtime &, AllegrexContext &ctx) {  // SetKeyOff
        workload::sas_key_off(arg(ctx, 1));
        sas_apply([v = voice(ctx)] { sas::key_off(v); });
        ret(ctx, 0u);
    });
    reg(rt, sas, 0x440CA7D8u, [voice, sas_apply](Runtime &, AllegrexContext &ctx) {  // SetVolume(core, voice, l, r, effect l, effect r)
        sas_apply([v = voice(ctx), left = static_cast<std::int32_t>(arg(ctx, 2)),
                          right = static_cast<std::int32_t>(arg(ctx, 3))] { sas::set_volume(v, left, right); });
        ret(ctx, 0u);
    });
    reg(rt, sas, 0xB7660A23u, [voice, sas_apply](Runtime &, AllegrexContext &ctx) {  // SetNoise(core, voice, frequency)
        sas_apply([v = voice(ctx), frequency = arg(ctx, 2)] { sas::set_noise(v, frequency); });
        ret(ctx, 0u);
    });
    reg(rt, sas, 0x019B25EBu, [voice, sas_apply](Runtime &, AllegrexContext &ctx) {  // SetADSR(core, voice, flags, a, d, s, r)
        sas_apply([v = voice(ctx), flags = arg(ctx, 2), a = static_cast<std::int32_t>(arg(ctx, 3)),
                          d = static_cast<std::int32_t>(arg(ctx, 4)), sl = static_cast<std::int32_t>(arg(ctx, 5)),
                          rl = static_cast<std::int32_t>(arg(ctx, 6))] { sas::set_adsr(v, flags, a, d, sl, rl); });
        ret(ctx, 0u);
    });
    reg(rt, sas, 0x9EC3676Au, [voice, sas_apply](Runtime &, AllegrexContext &ctx) {  // SetADSRmode(core, voice, flags, a, d, s, r)
        sas_apply([v = voice(ctx), flags = arg(ctx, 2), a = arg(ctx, 3), d = arg(ctx, 4), sl = arg(ctx, 5),
                          rl = arg(ctx, 6)] { sas::set_adsr_mode(v, flags, a, d, sl, rl); });
        ret(ctx, 0u);
    });
    reg(rt, sas, 0x5F9529F6u, [voice, sas_apply](Runtime &, AllegrexContext &ctx) {  // SetSL(core, voice, level)
        sas_apply([v = voice(ctx), level = static_cast<std::int32_t>(arg(ctx, 2))] { sas::set_sustain_level(v, level); });
        ret(ctx, 0u);
    });
    reg(rt, sas, 0xCBCD4F79u, [voice, sas_apply](Runtime &, AllegrexContext &ctx) {  // SetSimpleADSR(core, voice, env1, env2)
        sas_apply([v = voice(ctx), env1 = arg(ctx, 2), env2 = arg(ctx, 3)] { sas::set_simple_adsr(v, env1, env2); });
        ret(ctx, 0u);
    });
    reg(rt, sas, 0x74AE582Au, [voice, sas_apply](Runtime &, AllegrexContext &ctx) {  // GetEnvelopeHeight(core, voice)
        std::lock_guard lock(snd_native::g_mutex);
        ret(ctx, audio::enabled() ? static_cast<std::uint32_t>(sas::envelope_height(voice(ctx))) : 0u);
    });
    // Reverb (RevVON, RevEVOL, RevType, RevParam): not modelled.
    for (const std::uint32_t nid : {0xF983B186u, 0xD5A229C9u, 0x33D4AB37u, 0x267A6DD2u}) reg_value(rt, sas, nid, 0u);

    constexpr const char *atrac = "sceAtrac3plus";
    // Music: with sound on, the RIFF header the game hands over picks a
    // pre-converted track (see music.hpp); otherwise silent frames, as before.
    //
    // The game streams each .mus file into the decoder (GetStreamDataInfo /
    // AddStreamData) with an endless loop count, and moves on to the next
    // track when its reads reach the file's end. So the stream asks for the
    // file's bytes at the pace the track plays (a little slower: the end
    // always comes from our side), and once the track has played through it
    // stays silent and asks for all that is left, until the game lets it go.
    struct AtracStream {
        std::uint32_t buffer{};
        std::uint32_t buffer_size{};
        int track{-1};
        std::int32_t loops{};
        double bytes_per_frame{};  // of the .mus file, per decoded frame
        double wanted{};           // bytes the stream asks the game for
        bool ended{};              // played through with an endless count
        std::uint64_t decoded{};
    };
    std::int32_t *next_atrac = new std::int32_t(0);
    auto *streams = new std::map<std::int32_t, AtracStream>();
    static const bool atrac_trace = std::getenv("PSPRECOMP_BURNOUT_ATRAC_TRACE") != nullptr;
    reg(rt, atrac, 0x7A20E7AFu, [next_atrac, streams](Runtime &r, AllegrexContext &ctx) {  // SetDataAndGetID(buffer, size)
        workload::atrac_set_data(r.memory(), arg(ctx, 0), arg(ctx, 1));
        const std::int32_t id = (*next_atrac)++ % 6;
        AtracStream &stream = (*streams)[id];
        music::close(stream.track);
        stream = AtracStream{arg(ctx, 0), arg(ctx, 1)};
        if (audio::enabled()) stream.track = music::open(r.memory().raw_pointer(arg(ctx, 0), 8u), 8u);
        const std::uint32_t file_bytes = r.memory().contains(arg(ctx, 0), 8u) ? r.memory().load32(arg(ctx, 0) + 4u) + 8u : 0u;
        const std::uint32_t frames = stream.track >= 0 ? music::total_frames(stream.track) : 0u;
        if (frames != 0u && file_bytes > stream.buffer_size)
            stream.bytes_per_frame = 0.98 * static_cast<double>(file_bytes - stream.buffer_size) / frames;
        if (atrac_trace)
            std::fprintf(stderr, "[atrac] vb=%llu set id=%d buf=%08X size=%u file=%u frames=%u track=%d\n",
                         static_cast<unsigned long long>(k.vblanks), id, arg(ctx, 0), arg(ctx, 1), file_bytes, frames, stream.track);
        ret(ctx, static_cast<std::uint32_t>(id));
    });
    reg(rt, atrac, 0x61EB33F5u, [streams](Runtime &, AllegrexContext &ctx) {  // ReleaseAtracID
        const auto it = streams->find(static_cast<std::int32_t>(arg(ctx, 0)));
        if (it != streams->end()) {
            if (atrac_trace)
                std::fprintf(stderr, "[atrac] vb=%llu release id=%d played=%.1fs ended=%d\n",
                             static_cast<unsigned long long>(k.vblanks), static_cast<int>(arg(ctx, 0)),
                             it->second.decoded / 44100.0, it->second.ended ? 1 : 0);
            music::close(it->second.track);
            streams->erase(it);
        }
        ret(ctx, 0u);
    });
    reg(rt, atrac, 0x6A8C3CD5u, [streams](Runtime &r, AllegrexContext &ctx) {  // DecodeData(id, out, samples, finish, remain)
        constexpr std::uint32_t kSamples = 2048u;
        workload::atrac_decode();
        const auto it = streams->find(static_cast<std::int32_t>(arg(ctx, 0)));
        std::uint32_t finished = 0u;
        if (!r.memory().contains(arg(ctx, 1), kSamples * 4u)) {
        } else if (it != streams->end() && it->second.track >= 0 && !it->second.ended) {
            AtracStream &stream = it->second;
            auto *out = reinterpret_cast<std::int16_t *>(r.memory().raw_pointer(arg(ctx, 1), kSamples * 4u));
            stream.decoded += kSamples;
            stream.wanted += stream.bytes_per_frame * kSamples;
            if (stream.loops < 0) {
                // Endless count: one pass, the game moves on at its file's end.
                std::int32_t once = 0;
                if (!music::decode(stream.track, out, kSamples, once)) {
                    stream.ended = true;
                    if (atrac_trace)
                        std::fprintf(stderr, "[atrac] vb=%llu end id=%d played=%.1fs\n",
                                     static_cast<unsigned long long>(k.vblanks), static_cast<int>(arg(ctx, 0)),
                                     stream.decoded / 44100.0);
                }
            } else if (!music::decode(stream.track, out, kSamples, stream.loops)) {
                finished = 1u;
            }
        } else {
            r.memory().zero(arg(ctx, 1), kSamples * 4u);
        }
        if (arg(ctx, 2) != 0u) r.memory().store32(arg(ctx, 2), kSamples);
        if (arg(ctx, 3) != 0u) r.memory().store32(arg(ctx, 3), finished);
        if (arg(ctx, 4) != 0u) r.memory().store32(arg(ctx, 4), 0xFFFFFFFFu);
        ret(ctx, 0u);
    });
    reg(rt, atrac, 0x5D268707u, [streams](Runtime &r, AllegrexContext &ctx) {  // GetStreamDataInfo(id, &write, &writable, &offset)
        const auto it = streams->find(static_cast<std::int32_t>(arg(ctx, 0)));
        std::uint32_t writable = 0u;
        if (it != streams->end() && it->second.track >= 0) {
            const AtracStream &stream = it->second;
            writable = stream.ended ? stream.buffer_size
                                    : static_cast<std::uint32_t>(std::min<double>(stream.wanted, stream.buffer_size));
        }
        if (arg(ctx, 1) != 0u) r.memory().store32(arg(ctx, 1), it == streams->end() ? 0u : it->second.buffer);
        if (arg(ctx, 2) != 0u) r.memory().store32(arg(ctx, 2), writable);
        if (arg(ctx, 3) != 0u) r.memory().store32(arg(ctx, 3), 0u);
        ret(ctx, 0u);
    });
    reg(rt, atrac, 0x7DB31251u, [streams](Runtime &, AllegrexContext &ctx) {  // AddStreamData(id, bytes)
        const auto it = streams->find(static_cast<std::int32_t>(arg(ctx, 0)));
        if (it != streams->end()) it->second.wanted = std::max(0.0, it->second.wanted - static_cast<double>(arg(ctx, 1)));
        ret(ctx, 0u);
    });
    reg(rt, atrac, 0x868120B5u, [streams](Runtime &, AllegrexContext &ctx) {  // SetLoopNum(id, loops)
        const auto it = streams->find(static_cast<std::int32_t>(arg(ctx, 0)));
        if (it != streams->end()) it->second.loops = static_cast<std::int32_t>(arg(ctx, 1));
        ret(ctx, 0u);
    });
}

void call_guest(AllegrexContext &ctx, std::uint32_t function, std::initializer_list<std::uint32_t> args,
                std::function<std::uint32_t(Runtime &, std::uint32_t)> on_return) {
    GuestCallFrame frame;
    frame.caller = ctx;
    frame.caller.pc = ctx.gpr[31];
    frame.on_return = std::move(on_return);
    k.guest_calls[k.current].push_back(std::move(frame));
    unsigned index = 0;
    for (const std::uint32_t value : args) ctx.gpr[4u + index++] = value;
    ctx.gpr[29] = (ctx.gpr[29] - 0x100u) & ~0xFu;
    ctx.gpr[31] = kGuestCallReturnPc;
    ctx.pc = function;
}

void guest_call_return(Runtime &rt, AllegrexContext &ctx) {
    auto &frames = k.guest_calls[k.current];
    if (frames.empty()) { rt.stop("guest call return without a pending frame"); return; }
    GuestCallFrame frame = std::move(frames.back());
    frames.pop_back();
    const std::uint32_t callee_v0 = ctx.gpr[2];
    ctx = frame.caller;
    ctx.gpr[2] = frame.on_return(rt, callee_v0);
}

// SceMpegRingbuffer: packets, packetsRead, packetsWritten, packetsFree,
// packetSize, data, callback, cbArg, dataUpperBound, semaID, mpeg.
void install_mpeg(Runtime &rt) {
    constexpr const char *lib = "sceMpeg";
    reg(rt, lib, 0x37295ED8u, [](Runtime &r, AllegrexContext &ctx) {  // RingbufferConstruct
        const std::uint32_t rb = arg(ctx, 0), packets = arg(ctx, 1);
        r.memory().zero(rb, 44u);
        r.memory().store32(rb + 0u, packets);
        r.memory().store32(rb + 12u, packets);
        r.memory().store32(rb + 16u, 2048u);
        r.memory().store32(rb + 20u, arg(ctx, 2));
        r.memory().store32(rb + 24u, arg(ctx, 4));
        r.memory().store32(rb + 28u, arg(ctx, 5));
        r.memory().store32(rb + 32u, arg(ctx, 2) + packets * 2048u);
        k.mpeg_ringbuffers[rb] = MpegRingbuffer{rb, false};
        ret(ctx, 0u);
    });
    reg(rt, lib, 0xD8C5F121u, [](Runtime &, AllegrexContext &ctx) {  // sceMpegCreate
        k.mpeg_ringbuffer_of[arg(ctx, 0)] = arg(ctx, 3);
        // The game opens the movie's file after creating its decoder: the
        // file is bound at the first access unit request.
        k.mpeg_movies[arg(ctx, 0)] = MpegMovie{};
        k.movie_path.clear();
        ret(ctx, 0u);
    });
    reg(rt, lib, 0x606A4649u, [](Runtime &, AllegrexContext &ctx) {  // sceMpegDelete
        if (const auto it = k.mpeg_movies.find(arg(ctx, 0)); it != k.mpeg_movies.end() && it->second.title_logo) hide_title_logo();
        k.mpeg_movies.erase(arg(ctx, 0));
        ret(ctx, 0u);
    });
    reg(rt, lib, 0xA11C7026u, [](Runtime &r, AllegrexContext &ctx) {  // sceMpegAvcDecodeMode {unknown, pixel mode}
        const auto it = k.mpeg_movies.find(arg(ctx, 0));
        if (it != k.mpeg_movies.end() && r.memory().contains(arg(ctx, 1), 8u)) {
            const std::uint32_t mode = r.memory().load32(arg(ctx, 1) + 4u);
            if (mode <= 3u) it->second.pixel_mode = mode;
        }
        ret(ctx, 0u);
    });
    reg(rt, lib, 0x211A057Cu, [](Runtime &r, AllegrexContext &ctx) {  // sceMpegAvcQueryYCbCrSize(mpeg, mode, w, h, &size)
        const std::uint32_t width = arg(ctx, 2), height = arg(ctx, 3), out = arg(ctx, 4);
        if (r.memory().contains(out, 4u)) r.memory().store32(out, (width / 2u) * (height / 2u) * 6u + 128u);
        ret(ctx, 0u);
    });
    // sceMpegAvcDecodeYCbCr(mpeg, au, buffer, &init): the next frame, decoded on the host.
    reg(rt, lib, 0xF0EB1125u, [](Runtime &r, AllegrexContext &ctx) {
        const auto it = k.mpeg_movies.find(arg(ctx, 0));
        bool decoded = false;
        const auto started = std::chrono::steady_clock::now();
        if (it != k.mpeg_movies.end() && it->second.movie) decoded = it->second.movie->next_frame(it->second.frame);
        movie_time(0, started);
        static const bool debug = std::getenv("PSPRECOMP_BURNOUT_MOVIE_DEBUG") != nullptr;
        if (debug && decoded && it->second.units % 60u == 10u) {
            std::uint64_t sum = 0u;
            for (std::size_t i = 0; i < it->second.frame.size(); i += 4u) sum += it->second.frame[i + 1u];
            std::fprintf(stderr, "[movie] frame %u mean green %llu\n", it->second.units,
                         static_cast<unsigned long long>(sum / (it->second.frame.size() / 4u)));
        }
        if (r.memory().contains(arg(ctx, 3), 4u)) r.memory().store32(arg(ctx, 3), decoded ? 1u : 0u);
        ret(ctx, 0u);
    });
    // sceMpegAvcCsc(mpeg, source, range {x, y, w, h}, frame width, destination):
    // the last decoded frame, in the decode mode's pixel format.
    reg(rt, lib, 0x31BD0272u, [](Runtime &r, AllegrexContext &ctx) {
        const auto it = k.mpeg_movies.find(arg(ctx, 0));
        const std::uint32_t range = arg(ctx, 2), stride = arg(ctx, 3), destination = arg(ctx, 4);
        if (it == k.mpeg_movies.end() || it->second.frame.empty() || !r.memory().contains(range, 16u)) { ret(ctx, 0u); return; }
        const auto x0 = static_cast<std::int32_t>(r.memory().load32(range + 0u)), y0 = static_cast<std::int32_t>(r.memory().load32(range + 4u));
        const auto w = static_cast<std::int32_t>(r.memory().load32(range + 8u)), h = static_cast<std::int32_t>(r.memory().load32(range + 12u));
        const MpegMovie &state = it->second;
        const std::uint32_t bpp = state.pixel_mode == 3u ? 4u : 2u;
        static bool logged = false;
        if (!logged) {
            logged = true;
            std::fprintf(stderr, "[movie] csc range %d,%d %dx%d stride %u mode %u -> 0x%08X\n", x0, y0, w, h, stride,
                         state.pixel_mode, destination);
        }
        const auto started = std::chrono::steady_clock::now();
        static const bool white = std::getenv("PSPRECOMP_BURNOUT_MOVIE_WHITE") != nullptr;
        // 8888 rows inside the frame: copied as they are (alpha forced opaque).
        const bool direct = bpp == 4u && !white && x0 >= 0 && w > 0 && x0 + w <= movie::kWidth;
        for (std::int32_t y = 0; y < h && w > 0; ++y) {
            const std::int32_t sy = y0 + y;
            if (direct) {
                if (sy < 0 || sy >= movie::kHeight) continue;
                std::uint8_t *out = r.memory().raw_pointer(destination + static_cast<std::uint32_t>(y) * stride * 4u, static_cast<std::uint32_t>(w) * 4u);
                if (out == nullptr) continue;
                std::memcpy(out, &state.frame[(static_cast<std::size_t>(sy) * movie::kWidth + static_cast<std::size_t>(x0)) * 4u],
                            static_cast<std::size_t>(w) * 4u);
                for (std::int32_t x = 0; x < w; ++x) out[x * 4 + 3] = 0xFFu;
                continue;
            }
            if (sy < 0 || sy >= movie::kHeight) continue;
            std::uint8_t *out = r.memory().raw_pointer(destination + static_cast<std::uint32_t>(y) * stride * bpp,
                                                       static_cast<std::uint32_t>(w) * bpp);
            if (out == nullptr) continue;
            for (std::int32_t x = 0; x < w; ++x) {
                const std::int32_t sx = x0 + x;
                const bool inside = sx >= 0 && sx < movie::kWidth;
                const std::uint8_t *p = inside ? &state.frame[(static_cast<std::size_t>(sy) * movie::kWidth + static_cast<std::size_t>(sx)) * 4u] : nullptr;
                const std::uint8_t cr = white ? 0xFFu : p ? p[0] : 0u, cg = white ? 0xFFu : p ? p[1] : 0u, cb = white ? 0xFFu : p ? p[2] : 0u;
                if (bpp == 4u) {
                    out[x * 4 + 0] = cr;
                    out[x * 4 + 1] = cg;
                    out[x * 4 + 2] = cb;
                    out[x * 4 + 3] = 0xFFu;
                } else {
                    std::uint16_t v = 0u;
                    if (state.pixel_mode == 0u) v = static_cast<std::uint16_t>((cr >> 3) | ((cg >> 2) << 5) | ((cb >> 3) << 11));
                    else if (state.pixel_mode == 1u) v = static_cast<std::uint16_t>((cr >> 3) | ((cg >> 3) << 5) | ((cb >> 3) << 10) | 0x8000u);
                    else v = static_cast<std::uint16_t>((cr >> 4) | ((cg >> 4) << 4) | ((cb >> 4) << 8) | 0xF000u);
                    out[x * 2 + 0] = static_cast<std::uint8_t>(v);
                    out[x * 2 + 1] = static_cast<std::uint8_t>(v >> 8);
                }
            }
        }
#if defined(BURNOUT_GE_RENDER)
        if ((destination & 0x0F000000u) == 0x04000000u && h > 0)
            render::cpu_wrote_vram(destination, static_cast<std::uint32_t>(h) * stride * bpp);
#endif
        movie_time(1, started);
        ret(ctx, 0u);
    });
    reg(rt, lib, 0xB5F6DC87u, [](Runtime &r, AllegrexContext &ctx) {  // RingbufferAvailableSize
        ret(ctx, r.memory().load32(arg(ctx, 0) + 12u));
    });
    reg(rt, lib, 0xB240A59Eu, [](Runtime &r, AllegrexContext &ctx) {  // RingbufferPut: runs the game's reader
        const std::uint32_t rb = arg(ctx, 0);
        const std::uint32_t packets = r.memory().load32(rb + 0u);
        const std::uint32_t written = r.memory().load32(rb + 8u);
        const std::uint32_t free = r.memory().load32(rb + 12u);
        const std::uint32_t index = packets ? written % packets : 0u;
        const std::uint32_t count = std::min({arg(ctx, 1), arg(ctx, 2), free, packets - index});
        const std::uint32_t callback = r.memory().load32(rb + 24u);
        if (count == 0u || callback == 0u) { ret(ctx, 0u); return; }
        const std::uint32_t data = r.memory().load32(rb + 20u) + index * 2048u;
        call_guest(ctx, callback, {data, count, r.memory().load32(rb + 28u)},
                   [rb](Runtime &rr, std::uint32_t read) -> std::uint32_t {
                       if (static_cast<std::int32_t>(read) <= 0) {
                           k.mpeg_ringbuffers[rb].end_of_stream = true;
                           return read;
                       }
                       rr.memory().store32(rb + 4u, rr.memory().load32(rb + 4u) + read);
                       rr.memory().store32(rb + 8u, rr.memory().load32(rb + 8u) + read);
                       rr.memory().store32(rb + 12u, rr.memory().load32(rb + 12u) - std::min(read, rr.memory().load32(rb + 12u)));
                       return read;
                   });
    });
    // Headless: nothing is decoded. Each access unit request drains whatever the
    // game has streamed in; once its reader hits EOF the movie ends.
    reg(rt, lib, 0xFE246728u, [](Runtime &r, AllegrexContext &ctx) {  // sceMpegGetAvcAu
        const auto mapping = k.mpeg_ringbuffer_of.find(arg(ctx, 0));
        if (mapping == k.mpeg_ringbuffer_of.end()) { ret(ctx, 0x80618001u); return; }
        const std::uint32_t rb = mapping->second;
        const std::uint32_t packets = r.memory().load32(rb + 0u);
        const bool streamed = r.memory().load32(rb + 12u) < packets;
        if (streamed) r.memory().store32(rb + 12u, packets);  // the stream itself is only drained
        auto movie = k.mpeg_movies.find(arg(ctx, 0));
        if (movie != k.mpeg_movies.end() && !movie->second.movie && !k.movie_path.empty()) {
            std::string error;
            movie->second.movie = movie::open(k.movie_path, error);
            const std::string what = movie->second.movie ? std::to_string(movie->second.movie->frame_count()) + " frames" : error;
            std::fprintf(stderr, "[movie] %s: %s\n", k.movie_path.c_str(), what.c_str());
            if (movie->second.movie) movie->second.title_logo = show_title_logo(k.movie_path);
            k.movie_path.clear();
        }
        if (movie != k.mpeg_movies.end() && movie->second.movie) {
            // SceMpegAu: pts (hi, lo), dts (hi, lo), es buffer, es size; 29.97 fps at 90 kHz.
            MpegMovie &state = movie->second;
            if (state.units >= state.movie->frame_count()) {
                // A one-shot movie (intro) is torn down as soon as the game
                // gets "no data"; a menu movie keeps being asked for frames:
                // it starts over.
                if (++state.past_end < kMovieLoopAfter) {
                    if (std::getenv("PSPRECOMP_BURNOUT_MOVIE_TRACE")) std::fprintf(stderr, "[movie] past end %u\n", state.past_end);
                    ret(ctx, 0x80618001u);
                    return;
                }
                std::fprintf(stderr, "[movie] loop\n");
                state.past_end = 0;
                state.movie->rewind();
                state.units = 0;
            }
            const std::uint32_t au = arg(ctx, 2);
            const std::uint64_t pts = 90000u + static_cast<std::uint64_t>(state.units) * 3003u;
            ++state.units;
            if (r.memory().contains(au, 24u)) {
                r.memory().store32(au + 0u, static_cast<std::uint32_t>(pts >> 32u));
                r.memory().store32(au + 4u, static_cast<std::uint32_t>(pts));
                r.memory().store32(au + 8u, static_cast<std::uint32_t>(pts >> 32u));
                r.memory().store32(au + 12u, static_cast<std::uint32_t>(pts));
                r.memory().store32(au + 20u, 1u);
            }
            if (r.memory().contains(arg(ctx, 3), 4u)) r.memory().store32(arg(ctx, 3), 1u);
            ret(ctx, 0u);
            return;
        }
        ret(ctx, streamed ? 0u : 0x80618001u);  // SCE_MPEG_ERROR_NO_DATA
    });
}

// SceUtilitySavedataParam (FW 1.x layout): mode @48, gameName[13] @60,
// saveName[20] @76, saveNameList @96, fileName[13] @100, dataBuf @116,
// dataBufSize @120, dataSize @124. Saves are stored unencrypted under ms0:,
// which is also how a save prepared with PPSSPP's EncryptSave=False looks.
// Save activity always reaches the log (stderr; ux0:data/burnout-<build>.log on the Vita).
void save_log(const std::string &line) {
    std::fprintf(stderr, "[save] %s\n", line.c_str());
    std::fflush(stderr);
}

std::vector<std::uint8_t> read_whole(const fs::path &path) {
    std::vector<std::uint8_t> bytes;
    if (std::FILE *in = std::fopen(path.string().c_str(), "rb")) {
        std::uint8_t chunk[16384];
        for (std::size_t n; (n = std::fread(chunk, 1u, sizeof(chunk), in)) > 0u;) bytes.insert(bytes.end(), chunk, chunk + n);
        std::fclose(in);
    }
    return bytes;
}

bool write_whole(const fs::path &path, const std::uint8_t *data, std::size_t size) {
    std::FILE *out = std::fopen(path.string().c_str(), "wb");
    if (out == nullptr) return false;
    const bool ok = std::fwrite(data, 1u, size, out) == size;
    std::fclose(out);
    return ok;
}

} // namespace

// Saves of `game` kept by an older build as plain files under `old_root`
// (no PARAM.SFO) are rewritten in the PSP format under `new_root`: same
// folder name when free there, else the first free one of SAVE000..SAVE007.
// The old root is renamed afterwards so it is done once.
void migrate_plain_saves(const fs::path &old_root, const fs::path &new_root, const std::string &game) {
    std::error_code ec;
    if (!fs::is_directory(old_root, ec)) return;
    fs::create_directories(new_root, ec);
    std::vector<fs::path> sources;
    for (const auto &entry : fs::directory_iterator(old_root, ec))
        if (entry.is_directory(ec) && entry.path().filename().string().rfind(game, 0) == 0) sources.push_back(entry.path());
    std::sort(sources.begin(), sources.end());
    for (const auto &source : sources) {
        const auto data = read_whole(source / "DATA.BIN");
        if (data.empty()) continue;
        std::string name = source.filename().string();
        for (int i = 0; fs::exists(new_root / name, ec) && i < 8; ++i) {
            char candidate[32];
            std::snprintf(candidate, sizeof(candidate), "%sSAVE%03d", game.c_str(), i);
            name = candidate;
        }
        if (fs::exists(new_root / name, ec)) {
            save_log("migrate " + source.generic_string() + ": no free slot, left in place");
            continue;
        }
        fs::create_directories(new_root / name, ec);
        psp_savedata::Hash hash{};
        const auto stored = psp_savedata::encrypt(data.data(), data.size(), hash);
        psp_savedata::SfoInfo info;
        info.title = "BURNOUT LEGENDS";
        info.savedata_title = "Profil recomp";
        info.directory = name;
        const auto sfo = psp_savedata::build_sfo(info, "DATA.BIN", hash, {});
        const bool ok = write_whole(new_root / name / "DATA.BIN", stored.data(), stored.size()) &&
                        write_whole(new_root / name / "PARAM.SFO", sfo.data(), sfo.size());
        save_log("migrate " + source.generic_string() + " -> " + (new_root / name).generic_string() + (ok ? "" : " FAILED"));
    }
    fs::rename(old_root, old_root.parent_path() / (old_root.filename().string() + "_migrated"), ec);
}

namespace {

// ---------------------------------------------------------------- save folders
//
// Every PSP memory stick Adrenaline may use on a Vita is looked at (ux0, uma0,
// imc0, ur0): the game's saves are listed wherever they are and written back
// where they were, so a player never moves a file. Saves of the game's other
// versions (US, JP...) hold the same data: they are listed too, played as this
// version's and written back to their own folder.

constexpr std::size_t kSaveDataSize = 63200u;  // Burnout Legends' DATA.BIN (plain)

std::vector<fs::path> save_roots() {
    std::vector<fs::path> roots;
    std::error_code ec;
    const auto add = [&](const fs::path &stick) {
        const fs::path dir = stick / "PSP" / "SAVEDATA";
        if (std::find(roots.begin(), roots.end(), dir) == roots.end() && fs::is_directory(dir, ec)) roots.push_back(dir);
    };
    add(k.options.memstick);
    for (const auto &stick : k.options.extra_memsticks) add(stick);
    return roots;
}

// Where a new save goes: the first memory stick already holding one of the
// game's saves (the one Adrenaline uses), else the configured one.
fs::path new_save_root(const std::string &game) {
    std::error_code ec;
    for (const auto &root : save_roots())
        for (const auto &entry : fs::directory_iterator(root, ec))
            if (entry.path().filename().string().rfind(game, 0) == 0) return root;
    return k.options.memstick / "PSP" / "SAVEDATA";
}

// The folder of save `name`: another version's save this session plays
// under that name, else the first memory stick holding it, else where a new
// one goes.
fs::path save_folder(const std::string &game, const std::string &name) {
    if (const auto it = k.save_alias.find(game + name); it != k.save_alias.end()) return it->second;
    std::error_code ec;
    for (const auto &root : save_roots())
        if (fs::exists(root / (game + name), ec)) return root / (game + name);
    return new_save_root(game) / (game + name);
}

std::string upper(std::string s) {
    for (char &c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return s;
}

// "US", "JP"... from a folder name's game id (ULUS10025SAVE000 -> US).
std::string region_of(const std::string &folder) {
    const std::string kind = folder.substr(0, std::min<std::size_t>(4u, folder.size()));
    if (kind == "ULUS" || kind == "UCUS" || kind == "NPUH") return "US";
    if (kind == "ULES" || kind == "UCES" || kind == "NPEH") return "EU";
    if (kind == "ULJM" || kind == "ULJS" || kind == "UCJS" || kind == "NPJH") return "JP";
    if (kind == "ULKS" || kind == "UCKS") return "KR";
    if (kind == "ULAS" || kind == "UCAS") return "Asie";
    return folder.substr(0, std::min<std::size_t>(9u, folder.size()));
}

// A save of another version of the game: PARAM.SFO titled Burnout Legends
// (or the US version's id) and a data file of this version's size.
bool other_version_save(const fs::path &folder, const std::string &game, const std::string &file) {
    const std::string name = folder.filename().string();
    if (name.rfind(game, 0) == 0) return false;
    std::error_code ec;
    if (!fs::is_regular_file(folder / file, ec)) return false;
    psp_savedata::SfoInfo info;
    if (!psp_savedata::read_sfo(read_whole(folder / "PARAM.SFO"), info)) return false;
    const std::string title = upper(info.title);
    const bool legends = name.rfind("ULUS10025", 0) == 0 ||
                         (title.find("BURNOUT") != std::string::npos && title.find("LEGEND") != std::string::npos);
    if (!legends) return false;
    const auto size = fs::file_size(folder / file, ec);
    return !ec && (size == kSaveDataSize || size == kSaveDataSize + 16u);
}

// A save listed in the dialog as the PSP does: the profile name, then the
// detail (play time, completion, points). "- PSP" marks a save a PSP or
// Adrenaline wrote (only they make PARAM.SFO's console-bound hash), with the
// version when it is another one.
save_dialog::Slot save_slot(const fs::path &folder, const std::string &file, std::size_t index, bool other) {
    save_dialog::Slot slot;
    std::error_code ec;
    slot.exists = fs::exists(folder / file, ec);
    slot.title = "Profil " + std::to_string(index + 1u);
    slot.subtitle = "Burnout Legends";
    slot.detail = folder.filename().string();
    if (!slot.exists) return slot;
    const auto sfo = read_whole(folder / "PARAM.SFO");
    psp_savedata::SfoInfo info;
    if (psp_savedata::read_sfo(sfo, info)) {
        if (!info.savedata_title.empty()) slot.title = info.savedata_title;
        if (!info.detail.empty()) {
            slot.subtitle = info.detail.substr(0, info.detail.find('\n'));
            slot.detail = info.detail;
        }
    }
    slot.psp = psp_savedata::console_signed(sfo);
    if (slot.psp) slot.title += other ? " - PSP " + region_of(folder.filename().string()) : " - PSP";
    else if (other) slot.title += " - " + region_of(folder.filename().string());
    struct stat st {};
    if (stat((folder / file).string().c_str(), &st) == 0) slot.modified = st.st_mtime;
    return slot;
}

// Once, before the first save is written: a copy of the game's save folders
// as they were (Adrenaline's, on the Vita), never overwritten afterwards.
void backup_saves_once(const std::string &game, const std::string &file) {
    static bool done = false;
    if (done || k.options.save_backup.empty()) return;
    done = true;
    std::error_code ec;
    if (fs::exists(k.options.save_backup, ec)) return;
    for (const auto &root : save_roots()) {
        // Folders of another memory stick than the main one are prefixed with it (uma0_...).
        const std::string stick = root == k.options.memstick / "PSP" / "SAVEDATA" ? std::string()
                                  : root.root_name().string().empty() ? std::string("other_")
                                  : root.root_name().string().substr(0, root.root_name().string().find(':')) + "_";
        for (const auto &entry : fs::directory_iterator(root, ec)) {
            const std::string name = entry.path().filename().string();
            if (!entry.is_directory(ec) || (name.rfind(game, 0) != 0 && !other_version_save(entry.path(), game, file))) continue;
            const fs::path target = k.options.save_backup / (stick + name);
            fs::create_directories(target, ec);
            fs::copy(entry.path(), target, fs::copy_options::recursive | fs::copy_options::overwrite_existing, ec);
            save_log("backup " + entry.path().generic_string() + " -> " + target.generic_string() + (ec ? " FAILED " + ec.message() : ""));
        }
    }
    fs::create_directories(k.options.save_backup, ec);
}

constexpr std::uint32_t kSavedataPending = 0xFFFFFFFFu;  // the native dialog answers later
std::uint32_t savedata_perform(Runtime &r, std::uint32_t params, std::uint32_t mode, const std::string &game, const std::string &save,
                               const std::string &file);

// The native dialog's answer: the chosen entry is loaded or saved; a cancel
// is the PSP dialog's "cancelled" result (1). Another version's save is
// played under a free name of this version's list (else the first), its
// folder remembered for the saves that follow.
std::uint32_t savedata_resolve(Runtime &r, int choice) {
    Kernel::SavePending pending = std::move(k.save_pending);
    k.save_pending = Kernel::SavePending{};
    if (choice < 0 || static_cast<std::size_t>(choice) >= pending.folders.size()) {
        save_log("savedata mode=" + std::to_string(pending.mode) + ": cancelled");
        return 1u;
    }
    const auto index = static_cast<std::size_t>(choice);
    std::string name = pending.names[index];
    if (name.empty()) {
        std::error_code ec;
        for (const auto &candidate : pending.list)
            if (name.empty() && !fs::exists(save_folder(pending.game, candidate) / pending.file, ec)) name = candidate;
        if (name.empty() && !pending.list.empty()) name = pending.list.front();
    }
    k.save_alias[pending.game + name] = pending.folders[index];
    return savedata_perform(r, pending.params, pending.mode, pending.game, name, pending.file);
}

std::uint32_t savedata_execute(Runtime &r, std::uint32_t params) {
    auto &memory = r.memory();
    const std::uint32_t mode = memory.load32(params + 48u);
    const std::string game = memory.read_c_string(params + 60u, 13u);
    std::string save = memory.read_c_string(params + 76u, 20u);
    const std::string file = memory.read_c_string(params + 100u, 13u);
    std::error_code ec;

    const bool list_mode = mode == 4u || mode == 5u;
    if (list_mode && memory.load32(params + 96u) != 0u) {
        // Without a dialog (PC test tool): a load takes the profile chosen on
        // the launch menu (save_slot) when it exists, else the first one that
        // exists; a save keeps the profile loaded this session, else takes the
        // first free entry (a new profile never overwrites another).
        const std::uint32_t list = memory.load32(params + 96u);
        std::vector<std::string> candidates;
        for (std::uint32_t i = 0; i < 64u; ++i) {
            const std::string candidate = memory.read_c_string(list + i * 20u, 20u);
            if (candidate.empty()) break;
            candidates.push_back(candidate);
        }
        const auto exists = [&](const std::string &candidate) { return fs::exists(save_folder(game, candidate) / file, ec); };
        std::string chosen;
        if (mode == 4u) {
            if (k.options.save_slot < candidates.size() && exists(candidates[k.options.save_slot])) chosen = candidates[k.options.save_slot];
            for (const auto &candidate : candidates) if (chosen.empty() && exists(candidate)) chosen = candidate;
        } else {
            for (const auto &candidate : candidates) if (candidate == k.loaded_save) chosen = candidate;
            for (const auto &candidate : candidates) if (chosen.empty() && !exists(candidate)) chosen = candidate;
            if (chosen.empty() && !candidates.empty()) chosen = candidates.front();
        }
        // The Vita's own save dialog: this version's list, then (to load)
        // the other versions' saves. The choice comes later
        // (sceUtilitySavedataGetStatus answers "running" meanwhile).
        Kernel::SavePending pending{true, params, mode, game, file, candidates, {}, {}};
        std::vector<save_dialog::Slot> slots;
        int focus = -1;
        for (std::size_t i = 0; i < candidates.size(); ++i) {
            const fs::path folder = save_folder(game, candidates[i]);
            slots.push_back(save_slot(folder, file, i, k.save_alias.count(game + candidates[i]) != 0u));
            pending.names.push_back(candidates[i]);
            pending.folders.push_back(folder);
            if (focus < 0 && candidates[i] == chosen) focus = static_cast<int>(i);
        }
        if (mode == 4u) {
            for (const auto &root : save_roots())
                for (const auto &entry : fs::directory_iterator(root, ec)) {
                    if (!entry.is_directory(ec) || !other_version_save(entry.path(), game, file)) continue;
                    if (std::find(pending.folders.begin(), pending.folders.end(), entry.path()) != pending.folders.end()) continue;
                    slots.push_back(save_slot(entry.path(), file, slots.size(), true));
                    pending.names.emplace_back();
                    pending.folders.push_back(entry.path());
                }
        }
        if (save_dialog::start(mode == 5u, slots, focus)) {
            save_log("savedata mode=" + std::to_string(mode) + ": native dialog, " + std::to_string(slots.size()) + " entries");
            k.save_pending = std::move(pending);
            return kSavedataPending;
        }
        if (chosen.empty()) {
            save_log("savedata mode=" + std::to_string(mode) + " " + game + ": no listed save");
            return kSavedataNoData;
        }
        save = chosen;
    }
    return savedata_perform(r, params, mode, game, save, file);
}

// The load or save of `save` (a list dialog's choice written back into the
// parameters), in its folder.
std::uint32_t savedata_perform(Runtime &r, std::uint32_t params, std::uint32_t mode, const std::string &game, const std::string &save,
                               const std::string &file) {
    auto &memory = r.memory();
    std::error_code ec;
    if (mode == 4u || mode == 5u) {
        std::vector<std::uint8_t> name(20u, 0u);
        std::copy_n(save.begin(), std::min<std::size_t>(save.size(), 19u), name.begin());
        memory.copy_in(params + 76u, name);
    }
    const fs::path folder = save_folder(game, save);
    const fs::path path = folder / file;
    const std::uint32_t buffer = memory.load32(params + 116u);
    const std::uint32_t buffer_size = memory.load32(params + 120u);

    if (mode == 0u || mode == 2u || mode == 4u) {  // AUTOLOAD / LOAD / LISTLOAD
        if (!fs::exists(path, ec)) {
            save_log("savedata load " + path.generic_string() + ": no data");
            return kSavedataNoData;
        }
        // A file written by a PSP (or Adrenaline, or this port) is encrypted
        // when its PARAM.SFO says so; an older plain one is read as it is.
        std::vector<std::uint8_t> data = read_whole(path);
        const auto sfo = read_whole(folder / "PARAM.SFO");
        std::string how = "plain";
        if (psp_savedata::crypt_mode(sfo) == 1) {
            std::vector<std::uint8_t> plain;
            psp_savedata::Hash hash{}, recorded{};
            psp_savedata::decrypt(data, plain, hash);
            const bool listed = psp_savedata::file_hash(sfo, file, recorded);
            how = listed && hash == recorded ? "decrypted" : "decrypted, HASH MISMATCH";
            data = std::move(plain);
        } else if (psp_savedata::crypt_mode(sfo) != 0) {
            how = "UNSUPPORTED hash mode " + std::to_string(psp_savedata::crypt_mode(sfo));
        }
#if !defined(__vita__)
        // PC tests: the decrypted profile written to PSPRECOMP_BURNOUT_DUMP_SAVE.
        if (const char *dump = std::getenv("PSPRECOMP_BURNOUT_DUMP_SAVE"))
            write_whole(dump, data.data(), data.size());
        // PC tests: the profile completed (World Tour golds, Signatures,
        // Trophy objectives, cars), PSPRECOMP_BURNOUT_COMPLETE_SAVE=1.
        // Or PSPRECOMP_BURNOUT_CLEAR_SIGNATURES=1: every Signature Takedown
        // undone (a test save whose next "every reward" shows them again).
        // Or PSPRECOMP_BURNOUT_SAVE_FROM=<file>: the profile replaced by that
        // decrypted one (made by a script), written back as the PSP's.
        const bool complete = std::getenv("PSPRECOMP_BURNOUT_COMPLETE_SAVE") != nullptr;
        const char *from = std::getenv("PSPRECOMP_BURNOUT_SAVE_FROM");
        if ((complete || from != nullptr || std::getenv("PSPRECOMP_BURNOUT_CLEAR_SIGNATURES") != nullptr) && data.size() >= 0xF6E0u) {
            if (from != nullptr) {
                const std::vector<std::uint8_t> given = read_whole(from);
                if (given.size() == data.size()) data = given;
                else save_log("savedata load: SAVE_FROM has the wrong size");
            } else if (complete) {
                std::fill(data.begin() + 0xF56A, data.begin() + 0xF5B5, std::uint8_t{3});
                std::fill(data.begin() + 0xF5BA, data.begin() + 0xF61E, std::uint8_t{3});
                std::fill(data.begin() + 0xF61E, data.begin() + 0xF61E + 20, std::uint8_t{1});
                std::fill(data.begin() + 0xF63C, data.begin() + 0xF63C + 89, std::uint8_t{1});
                std::fill(data.begin() + 0xF6C9, data.begin() + 0xF6C9 + 20, std::uint8_t{1});
            } else {
                std::fill(data.begin() + 0xF61E, data.begin() + 0xF61E + 20, std::uint8_t{0});
                // (And PSPRECOMP_BURNOUT_UNDO_EVENT=<offset>: that event undone.)
                if (const char *undo = std::getenv("PSPRECOMP_BURNOUT_UNDO_EVENT")) {
                    const unsigned long at = std::strtoul(undo, nullptr, 16);
                    if (at >= 0xF56Au && at < 0xF61Eu) data[at] = 0xFFu;
                }
            }
            // The game's check: the sum of the words before 0xF6DC, stored there.
            std::uint32_t sum = 0u;
            for (std::size_t at = 0; at < 0xF6DCu; at += 4u) {
                std::uint32_t word;
                std::memcpy(&word, data.data() + at, 4u);
                sum += word;
            }
            std::memcpy(data.data() + 0xF6DCu, &sum, 4u);
            // Written back as the PSP writes it, so the completed profile stays.
            if (psp_savedata::crypt_mode(sfo) == 1) {
                psp_savedata::SfoInfo info;
                psp_savedata::read_sfo(sfo, info);
                psp_savedata::Hash written{};
                const auto stored = psp_savedata::encrypt(data.data(), data.size(), written);
                const auto new_sfo = psp_savedata::build_sfo(info, file, written, sfo);
                const bool ok = write_whole(path, stored.data(), stored.size()) && write_whole(folder / "PARAM.SFO", new_sfo.data(), new_sfo.size());
                save_log(std::string("savedata load: completed profile written back ") + (ok ? "ok" : "FAILED"));
            }
            save_log("savedata load: profile completed (test)");
        }
#endif
        const std::size_t read = std::min<std::size_t>(data.size(), buffer_size);
        if (std::uint8_t *host = memory.raw_pointer(buffer, static_cast<std::uint32_t>(read)); host != nullptr && read != 0u)
            std::memcpy(host, data.data(), read);
        memory.store32(params + 124u, static_cast<std::uint32_t>(read));
        k.loaded_save = save;
        save_log("savedata load " + path.generic_string() + " " + std::to_string(read) + " bytes (" + how + ")");
        return 0u;
    }
    if (mode == 1u || mode == 3u || mode == 5u) {  // AUTOSAVE / SAVE / LISTSAVE
        const std::uint32_t size = std::min(memory.load32(params + 124u), buffer_size);
        const std::uint8_t *host = memory.raw_pointer(buffer, size);
        backup_saves_once(game, file);
        fs::create_directories(folder, ec);
        // As the PSP firmware writes it (hash mode 1), so that a PSP or
        // Adrenaline reads it too: the file encrypted, PARAM.SFO with the
        // game's title and detail and the file's hash, signed; the icons.
        const fs::path sfo_path = folder / "PARAM.SFO";
        const auto previous = read_whole(sfo_path);
        psp_savedata::SfoInfo info;
        psp_savedata::read_sfo(previous, info);
        // SceUtilitySavedataParam.sfoParam: title @128, savedataTitle @256,
        // detail @384, parentalLevel @1408 (kept as they were when empty).
        if (const std::string title = memory.read_c_string(params + 128u, 128u); !title.empty()) {
            info.title = title;
            info.savedata_title = memory.read_c_string(params + 256u, 128u);
            info.detail = memory.read_c_string(params + 384u, 1024u);
            info.parental_level = memory.load8(params + 1408u);
        }
        if (info.title.empty()) info.title = "BURNOUT LEGENDS";
        info.directory = folder.filename().string();  // another version's save keeps its own id
        psp_savedata::Hash hash{};
        const auto stored = host != nullptr ? psp_savedata::encrypt(host, size, hash) : std::vector<std::uint8_t>{};
        const bool data_ok = host != nullptr && write_whole(path, stored.data(), stored.size());
        const auto sfo = psp_savedata::build_sfo(info, file, hash, previous);
        const bool sfo_ok = write_whole(sfo_path, sfo.data(), sfo.size());
        // icon0 @1412, icon1 @1428, pic1 @1444, snd0 @1460: {buf, bufSize, size, unknown}.
        static const char *const kExtras[4]{"ICON0.PNG", "ICON1.PMF", "PIC1.PNG", "SND0.AT3"};
        for (std::uint32_t i = 0; i < 4u; ++i) {
            const std::uint32_t at = params + 1412u + i * 16u;
            const std::uint32_t extra = memory.load32(at), extra_size = memory.load32(at + 8u);
            if (extra == 0u || extra_size == 0u) continue;
            if (const std::uint8_t *bytes = memory.raw_pointer(extra, extra_size)) write_whole(folder / kExtras[i], bytes, extra_size);
        }
        k.loaded_save = save;
        save_log("savedata save mode=" + std::to_string(mode) + " " + path.generic_string() + " " + std::to_string(size) +
                 " bytes: " + (data_ok && sfo_ok ? "written (PSP format) '" + info.savedata_title + "'" : std::string("WRITE FAILED")));
        return 0u;
    }
    save_log("savedata mode=" + std::to_string(mode) + " (not emulated)");
    return 0u;
}

void install_utility(Runtime &rt) {
    constexpr const char *lib = "sceUtility";
    reg(rt, lib, 0x50C4CD57u, [](Runtime &r, AllegrexContext &ctx) {  // SavedataInitStart
        const std::uint32_t params = arg(ctx, 0);
        utility_init(k.savedata, params, savedata_execute(r, params));
        ret(ctx, 0u);
    });
    reg(rt, lib, 0x9790B33Cu, [](Runtime &, AllegrexContext &ctx) { k.savedata.status = 4u; ret(ctx, 0u); });
    reg_value(rt, lib, 0xD4B95FFBu, 0u);
    reg(rt, lib, 0x8874DBE0u, [](Runtime &r, AllegrexContext &ctx) {  // SavedataGetStatus
        if (k.save_pending.active && k.savedata.status == 2u) {
            const int choice = save_dialog::poll();
            if (choice == save_dialog::kRunning) { ret(ctx, 2u); return; }
            k.savedata.result = savedata_resolve(r, choice);
        }
        ret(ctx, utility_status(r, k.savedata));
    });

    reg(rt, lib, 0x2AD8E239u, [](Runtime &r, AllegrexContext &ctx) {  // MsgDialogInitStart
        const std::uint32_t params = arg(ctx, 0);
        if (r.memory().contains(params + 576u, 4u)) r.memory().store32(params + 576u, 1u);  // "Yes"
        log_line("msg dialog");
        utility_init(k.msg_dialog, params, 0u);
        ret(ctx, 0u);
    });
    reg(rt, lib, 0x67AF3428u, [](Runtime &, AllegrexContext &ctx) { k.msg_dialog.status = 4u; ret(ctx, 0u); });
    reg_value(rt, lib, 0x95FC253Bu, 0u);
    reg(rt, lib, 0x9A1C91D7u, [](Runtime &r, AllegrexContext &ctx) { ret(ctx, utility_status(r, k.msg_dialog)); });

    reg(rt, lib, 0x4DB1E739u, [](Runtime &, AllegrexContext &ctx) { utility_init(k.netconf, arg(ctx, 0), kUtilityUnsupported); ret(ctx, 0u); });
    reg(rt, lib, 0xF88155F6u, [](Runtime &, AllegrexContext &ctx) { k.netconf.status = 4u; ret(ctx, 0u); });
    reg_value(rt, lib, 0x91E70E35u, 0u);
    reg(rt, lib, 0x6332AA39u, [](Runtime &r, AllegrexContext &ctx) { ret(ctx, utility_status(r, k.netconf)); });
    reg(rt, lib, 0xC492F751u, [](Runtime &, AllegrexContext &ctx) { utility_init(k.game_sharing, arg(ctx, 0), kUtilityUnsupported); ret(ctx, 0u); });
    reg(rt, lib, 0xEFC6F80Fu, [](Runtime &, AllegrexContext &ctx) { k.game_sharing.status = 4u; ret(ctx, 0u); });
    reg_value(rt, lib, 0x7853182Du, 0u);
    reg(rt, lib, 0x946963F3u, [](Runtime &r, AllegrexContext &ctx) { ret(ctx, utility_status(r, k.game_sharing)); });

    reg(rt, lib, 0xA5DA2406u, [](Runtime &r, AllegrexContext &ctx) {  // GetSystemParamInt
        std::uint32_t value = 0u;
        switch (arg(ctx, 0)) {
        case 8u: value = static_cast<std::uint32_t>(save_dialog::system_language()); break;  // the console's language
        case 9u: value = 1u; break;  // confirm button: cross
        default: break;
        }
        if (arg(ctx, 1) != 0u) r.memory().store32(arg(ctx, 1), value);
        ret(ctx, 0u);
    });
    reg(rt, lib, 0x34B78343u, [](Runtime &r, AllegrexContext &ctx) {  // GetSystemParamString
        const std::string nickname = "PLAYER";
        std::vector<std::uint8_t> bytes(nickname.begin(), nickname.end());
        bytes.push_back(0u);
        if (arg(ctx, 2) >= bytes.size()) r.memory().copy_in(arg(ctx, 1), bytes);
        ret(ctx, 0u);
    });

    reg_value(rt, "sceUmdUser", 0x46EBB729u, 1u);  // CheckMedium
    for (const std::uint32_t nid : {0xC6183D47u, 0x8EF08FCEu, 0x20628E6Fu, 0xAEE7404Du, 0xBD2BDE07u})
        reg_value(rt, "sceUmdUser", nid, 0u);
    reg_value(rt, "scePower", 0x04B7766Eu, 0u);
    reg(rt, "sceRtc", 0x3F7AD767u, [](Runtime &r, AllegrexContext &ctx) {  // GetCurrentTick
        constexpr std::uint64_t kTicks2006 = 63271180800ull * 1000000ull;
        if (arg(ctx, 0) != 0u) store64(r, arg(ctx, 0), kTicks2006 + k.time_us);
        ret(ctx, 0u);
    });
    reg_value(rt, "sceWlanDrv", 0xD7763699u, 0u);
}

void thread_return(Runtime &rt, AllegrexContext &ctx) { exit_thread(rt, ctx, ctx.gpr[2], false); }

void interrupt_return(Runtime &rt, AllegrexContext &ctx) {
    if (!k.pending_interrupts.empty()) {
        close_slice();
        start_interrupt(ctx);
        g_slice = {kInterruptSlice, host_now_ms()};
        return;
    }
    k.in_interrupt = false;
    if (k.interrupted_valid) {
        k.interrupted_valid = false;
        ctx = k.interrupted;
        k.current = k.interrupted_uid;
        if (Thread *thread = find_thread(k.current)) psprecomp::set_runtime_thread_identity(k.current, thread->name);
        return;
    }
    dispatch_next(rt, ctx);
}

} // namespace

std::uint64_t virtual_time_us() noexcept { return k.time_us; }
std::uint64_t vblank_count() noexcept { return k.vblanks; }

void install_hle(Runtime &runtime, const HleOptions &options, HleObserver observer) {
    k = Kernel{};
    k.options = options;
    k.observer = std::move(observer);
    k.arena_low = (options.user_arena_start + 0xFFu) & ~0xFFu;
    const auto interrupt_stack = allocate(0x10000u, 1u, 0u, "interrupt stack");
    k.interrupt_stack_top = interrupt_stack.value_or(kUserRamEnd) + 0x10000u - 0x40u;

    install_threadman(runtime);
    install_kernel_misc(runtime);
    install_io(runtime);
    install_display_input(runtime);
    install_ge(runtime);
    install_audio(runtime);
    install_utility(runtime);
    install_mpeg(runtime);
    runtime.register_function(kThreadReturnPc, &thread_return, "psp_thread_return");
    runtime.register_function(kInterruptReturnPc, &interrupt_return, "psp_interrupt_return");
    runtime.register_function(kGuestCallReturnPc, &guest_call_return, "psp_guest_call_return");
}

void install_fallback_stubs(Runtime &runtime, const std::vector<std::pair<std::string, std::uint32_t>> &imports) {
    for (const auto &[library, nid] : imports) {
        if (k.implemented.contains({library, nid})) continue;
        const std::string name = library + "::" +
            runtime.nids().resolve(library, nid).value_or(psprecomp::hex32(nid));
        runtime.register_hle(library, nid, [name](Runtime &, AllegrexContext &ctx) {
            const std::uint64_t calls = ++k.stub_calls[name];
            if (calls <= 3u)
                std::cerr << "[stub] " << name << " a0=" << psprecomp::hex32(ctx.gpr[4])
                          << " a1=" << psprecomp::hex32(ctx.gpr[5]) << " a2=" << psprecomp::hex32(ctx.gpr[6])
                          << " vblank=" << k.vblanks << "\n";
            ret(ctx, 0u);
        });
    }
}

void prepare_boot_thread(Runtime &runtime, const std::string &boot_path) {
    Thread thread;
    thread.name = "user_main";
    thread.priority = 0x20u;
    thread.stack_size = 0x40000u;
    thread.gp = k.options.module_gp;
    const auto stack = allocate(thread.stack_size, 1u, 0u, "stack:user_main");
    if (!stack) throw psprecomp::Error("cannot allocate the boot thread stack");
    thread.stack_bottom = *stack;
    thread.stack_block = block_uid_at(*stack);
    const std::uint32_t top = thread.stack_bottom + thread.stack_size;
    runtime.memory().zero(thread.stack_bottom, thread.stack_size);
    const std::uint32_t kernel_context = top - 0x100u;
    runtime.memory().store32(kernel_context + 0xC8u, thread.stack_bottom);
    runtime.memory().store32(kernel_context + 0xF8u, 0xFFFFFFFFu);
    runtime.memory().store32(kernel_context + 0xFCu, 0xFFFFFFFFu);
    std::vector<std::uint8_t> argument(boot_path.begin(), boot_path.end());
    argument.push_back(0u);
    const std::uint32_t args = (kernel_context - static_cast<std::uint32_t>(argument.size())) & ~0xFu;
    runtime.memory().copy_in(args, argument);

    auto &cpu = runtime.cpu();
    cpu.gpr[4] = static_cast<std::uint32_t>(argument.size());
    cpu.gpr[5] = args;
    cpu.gpr[26] = kernel_context;
    cpu.gpr[28] = thread.gp;
    cpu.gpr[29] = args - 0x40u;
    cpu.gpr[31] = kThreadReturnPc;
    thread.state = ThreadState::Running;
    const std::int32_t uid = new_uid();
    k.threads.emplace(uid, std::move(thread));
    k.current = uid;
    psprecomp::set_runtime_thread_identity(uid, "user_main");
}

bool ge_front_start(psprecomp::Runtime &runtime) {
#if defined(BURNOUT_GE_RENDER)
    if (!render::active()) return false;
    front::g_runtime = &runtime;
#if defined(__vita__)
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    pthread_attr_setstacksize(&attributes, 256 * 1024);
    pthread_t thread;
    const int result = pthread_create(&thread, &attributes, front::thread_main, nullptr);
    pthread_attr_destroy(&attributes);
    if (result != 0) return false;
    pthread_detach(thread);
#else
    std::thread(front::thread_main, nullptr).detach();
#endif
    front::g_enabled = true;
#if !defined(__vita__)
    // PC: PSPRECOMP_BURNOUT_COPY_SPLIT=1 (on) or 2 (alternating).
    if (const char *split = std::getenv("PSPRECOMP_BURNOUT_COPY_SPLIT")) ge_front_copy_split(std::atoi(split));
#else
    // Vita: copy_split_ab.txt alternates the split at each 300-frame report
    // (memory traffic measure, 2026-11-19).
    if (std::FILE *f = std::fopen("ux0:data/burnout/copy_split_ab.txt", "rb")) {
        std::fclose(f);
        ge_front_copy_split(2);
    }
#endif
    return true;
#else
    (void)runtime;
    return false;
#endif
}

void ge_front_copy_split(int mode) {
#if defined(BURNOUT_GE_RENDER)
    front::g_copy_split = mode != 0 ? 1 : 0;
    front::g_copy_split_alternate = mode == 2;
#else
    (void)mode;
#endif
}

void ge_front_draw_skip_alternate() {
#if defined(BURNOUT_GE_RENDER)
    front::g_draw_skip_alternate = true;
#endif
}

void ge_front_drain() {
#if defined(BURNOUT_GE_RENDER)
    if (!front::g_enabled) return;
    PERF_ONLY(const double started = host_now_ms());
    std::unique_lock lock(front::g_mutex);
    front::g_cv.wait(lock, [] { return front::idle_locked(); });
    PERF_ONLY(perf::emulation_blocked(host_now_ms() - started));
#endif
}

std::string thread_time_report(double frames) {
    const std::int32_t running = g_slice.uid;
    close_slice();
    if (running != -1) g_slice = {running, host_now_ms()};
    std::string report;
    static double last_report = host_now_ms();
    const double now = host_now_ms();
    double accounted = g_interrupt_ms;
    for (auto &[uid, thread] : k.threads) {
        (void)uid;
        accounted += thread.host_ms;
        if (thread.host_ms / frames >= 0.05) {
            char item[96];
            std::snprintf(item, sizeof(item), "%s%s %.1f", report.empty() ? "" : ", ", thread.name.c_str(),
                          thread.host_ms / frames);
            report += item;
        }
        thread.host_ms = 0.0;
    }
    if (snd_native::active()) {
        char item[128];
        const double busy = static_cast<double>(snd_native::g_busy_us.exchange(0u)) / 1000.0;
        const double grains = static_cast<double>(snd_native::g_grains.exchange(0u));
        std::snprintf(item, sizeof(item), "; native SND_SAS %.2f ms (%.1f grains, other core; %s lock, %llu waits)", busy / frames, grains / frames,
                      snd_native::g_mutex.spin() ? "spin" : "kernel", static_cast<unsigned long long>(snd_native::g_mutex.contended()));
        report += item;
    }
    if (sas_worker::active()) g_sas_ms = sas_worker::take_busy_ms();
    if (g_sas_grains != 0u) {
        char item[160];
        std::snprintf(item, sizeof(item), "; sas mix %.1f (%.1f grains%s)", g_sas_ms / frames, g_sas_grains / frames,
                      sas_worker::active() ? ", other core" : "");
        report += item;
        if (sas_worker::active()) {
            std::uint64_t waits = 0u;
            const double waited = sas_worker::take_wait_ms(waits);
            std::snprintf(item, sizeof(item), ", emulation waited %.1f in %.1f waits", waited / frames,
                          static_cast<double>(waits) / frames);
            report += item;
        }
        g_sas_ms = 0.0;
        g_sas_grains = 0u;
    }
    char item[512];
    std::snprintf(item, sizeof(item), "; interrupts %.1f, outside threads %.1f; %.0f dispatches", g_interrupt_ms / frames,
                  (now - last_report - accounted) / frames, g_dispatches / frames);
    g_dispatches = 0u;
    report += item;
#if defined(BURNOUT_GE_RENDER)
    if (front::g_enabled) {
        std::snprintf(item, sizeof(item), "; waited %.1f for the GE front end (%.2f before a list, %.2f for the copy's other half, %.2f in sync, %.2f before a flip; front end busy %.2f, lists %.2f; on cores %u/%u/%u/%u, %u lists uncovered)",
                      front::g_wait_ms / frames, front::g_wait_enqueue_ms / frames, front::g_wait_copy_ms / frames,
                      front::g_wait_sync_ms / frames, front::g_wait_flip_ms / frames,
                      static_cast<double>(front::g_busy_us.exchange(0u)) / 1000.0 / frames,
                      static_cast<double>(front::g_list_busy_us.exchange(0u)) / 1000.0 / frames,
                      front::g_cpu_samples[0], front::g_cpu_samples[1], front::g_cpu_samples[2],
                      front::g_cpu_samples[3], front::g_uncovered_count);
        front::g_uncovered_count = 0u;
        report += item;
        std::snprintf(item, sizeof(item), "; lists walked from a copy %llu (%.0f KiB each, %llu reads outside), live %llu; prepass %.2f, copy %.2f ms/flip (split %s)",
                      static_cast<unsigned long long>(front::g_shadowed_lists),
                      front::g_shadowed_lists != 0u ? front::g_shadow_bytes / 1024.0 / static_cast<double>(front::g_shadowed_lists) : 0.0,
                      static_cast<unsigned long long>(gl::g_shadow_misses),
                      static_cast<unsigned long long>(front::g_unshadowed_lists), front::g_prepass_ms / frames,
                      front::g_copy_ms / frames, front::g_fused_copies != 0u ? "fused" : front::g_copy_split != 0 ? "on" : "off");
        front::g_fused_copies = 0u;
        report += item;
        report += render::prepass_probe_report();
        report += loop_probe_report();
        std::snprintf(item, sizeof(item), "; sparse copies %llu (%.0f KiB each), walk reads in holes %llu",
                      static_cast<unsigned long long>(front::g_sparse_lists),
                      front::g_sparse_lists != 0u ? front::g_sparse_bytes / 1024.0 / static_cast<double>(front::g_sparse_lists) : 0.0,
                      static_cast<unsigned long long>(gl::g_shadow_hole_reads));
        front::g_sparse_lists = front::g_sparse_bytes = 0u;
        if (gl::g_shadow_hole_reads != 0u && front::g_sparse_margin < (1u << 20u)) {
            front::g_sparse_margin *= 2u;
            std::snprintf(item, sizeof(item), "; sparse copy margin raised to %u KiB", front::g_sparse_margin >> 10u);
            report += item;
        }
        gl::g_shadow_hole_reads = 0u;
        if (front::g_copy_split_alternate) front::g_copy_split = front::g_copy_split != 0 ? 0 : 1;
        if (front::g_draw_skip_alternate) {
            report += front::g_draw_skip ? "; draws skipped" : "; draws on";
            front::g_draw_skip = !front::g_draw_skip;
            gl::set_draw_budget(front::g_draw_skip ? 1u : 0u);
        }
        front::g_prepass_ms = front::g_copy_ms = 0.0;
        report += item;
        front::g_shadowed_lists = front::g_unshadowed_lists = front::g_shadow_bytes = 0u;
        gl::g_shadow_misses = 0u;
        for (auto &count : front::g_cpu_samples) count = 0u;
        front::g_wait_ms = front::g_wait_enqueue_ms = front::g_wait_copy_ms = front::g_wait_sync_ms = front::g_wait_flip_ms = 0.0;
    }
#endif
    for (auto &[handler, time] : g_interrupt_times) {
        if (time.ms / frames < 0.1) continue;
        std::snprintf(item, sizeof(item), " [%08X: %.1f ms, %.1f/flip]", static_cast<unsigned>(handler), time.ms / frames,
                      time.count / frames);
        report += item;
    }
    g_interrupt_times.clear();
#if defined(PERF_COUNTERS)
    {
        std::vector<std::pair<std::uint32_t, HleTime>> top(g_hle_times.begin(), g_hle_times.end());
        std::sort(top.begin(), top.end(), [](auto &a, auto &b) { return a.second.ms > b.second.ms; });
        report += "; imports ms/flip (in interrupts, calls/flip):";
        for (std::size_t i = 0; i < top.size() && i < 10u; ++i) {
            if (top[i].second.ms / frames < 0.05) break;
            std::snprintf(item, sizeof(item), " %08X %.2f (%.2f, %.1f)", static_cast<unsigned>(top[i].first),
                          top[i].second.ms / frames, top[i].second.interrupt_ms / frames, top[i].second.calls / frames);
            report += item;
        }
        g_hle_times.clear();
        if (!g_snd_segments.empty()) {
            // gxm118: ms/flip of guest code before each import of SND, of the import, calls/flip.
            report += "; SND by import (guest before, import, calls/flip):";
            double guest = 0.0, hle = 0.0;
            for (const auto &[nid, segment] : g_snd_segments) {
                guest += segment.guest_ms;
                hle += segment.hle_ms;
                std::snprintf(item, sizeof(item), " %08X %.3f %.3f %.1f", static_cast<unsigned>(nid), segment.guest_ms / frames,
                              segment.hle_ms / frames, segment.calls / frames);
                report += item;
            }
            std::snprintf(item, sizeof(item), "; SND total guest %.3f, imports %.3f", guest / frames, hle / frames);
            report += item;
            g_snd_segments.clear();
        }
    }
#endif
    g_interrupt_ms = 0.0;
    last_report = now;
    return report;
}

void print_hle_summary() {
    snd_native::stop();
#if defined(BURNOUT_SND_UNITS)
    snd_host::stop();
#endif
    std::cerr << "[hle] virtual time " << k.time_us / 1000u << " ms, vblanks " << k.vblanks
              << ", GE lists " << k.ge_lists_submitted << " (" << k.ge_commands_scanned << " commands scanned)\n";
    for (const auto &[uid, thread] : k.threads) {
        const char *state = thread.state == ThreadState::Running ? "running"
            : thread.state == ThreadState::Ready ? "ready"
            : thread.state == ThreadState::Waiting ? "waiting" : "dormant";
        std::cerr << "[hle] thread " << uid << " " << thread.name << " prio=" << thread.priority
                  << " " << state << " wait=" << static_cast<int>(thread.wait)
                  << " pc=" << psprecomp::hex32(thread.ctx.pc) << "\n";
    }
    for (const auto &[name, calls] : k.stub_calls) std::cerr << "[hle] stub " << name << " x" << calls << "\n";
}

// 60 frames a second (tools/patch_frame_rate.py). The game picks 30 frames a
// second in menus and 60 in races (time step 1/60 s, 0x08A4A144), but its
// vblank handler still shows a race frame every second vblank. With the
// option on, a frame goes every vblank while the step is 1/60 s.
namespace {
bool g_sixty = false;
bool g_single_step = false;  // measuring: one step a frame whatever the time gone
}
void loop_probe_steps(std::uint32_t ran) { loop_probe_after_steps(ran); }
void loop_probe_mark(std::uint32_t address) { loop_mark(address); }
void loop_probe_target(std::uint32_t site, std::uint32_t target) { loop_target(site, target); }
void set_sixty_fps(bool on) noexcept { g_sixty = on; }
void set_single_step(bool on) noexcept { g_single_step = on; }
bool single_step() noexcept { return g_single_step; }
bool sixty_fps() noexcept { return g_sixty; }
} // namespace burnout

// Called at each screen change: logged every time. Left as the game asks
// (forcing 60 from the boot call held the title screen).
std::uint32_t burnout_frame_rate(std::uint32_t half_rate) {
    std::fprintf(stderr, "[fps] vblank %llu: the game sets %u frames a second\n",
                 static_cast<unsigned long long>(burnout::vblank_count()), half_rate != 0u ? 30u : 60u);
    return half_rate;
}

// The vblank handler's 2 vblanks a frame (0x088553F4, every vblank while the
// byte at 0x08DCC999 is 0). display: the object holding them (+1332).
std::uint32_t burnout_vblanks_per_frame(psprecomp::GuestMemory &memory, std::uint32_t display, std::uint32_t vblanks) {
    const std::uint32_t step_ms = memory.load32(0x08ED6B00u);
    const std::uint32_t chosen = burnout::sixty_fps() && step_ms == 16u ? 1u : vblanks;
    static std::uint32_t calls = 0u;
    if (++calls % 600u == 1u)
        std::fprintf(stderr, "[fps] vblank %llu: step %u ms, %u vblanks a frame, game frames %u\n",
                     static_cast<unsigned long long>(burnout::vblank_count()), step_ms, chosen,
                     memory.load32(0x08BB3D50u));
    (void)display;
    return chosen;
}

// 0x0880F48C: the steps of 1/60 s the next frame runs (2 in races). At 60
// frames a second: the vblanks gone since the last frame (1 to 4), so the
// race keeps its speed when a frame is late.
// Measuring builds (patch_loop_marks.py).
void burnout_loop_mark(std::uint32_t address) { burnout::loop_probe_mark(address); }
void burnout_loop_target(std::uint32_t site, std::uint32_t target) { burnout::loop_probe_target(site, target); }

std::uint32_t burnout_frame_steps(psprecomp::GuestMemory &memory, std::uint32_t steps) {
    static std::uint64_t last = 0u;
    const std::uint64_t now = burnout::vblank_count();
    std::uint32_t chosen = steps;
    if (burnout::sixty_fps() && memory.load32(0x08ED6B00u) == 16u && last != 0u)
        chosen = burnout::single_step() ? 1u : static_cast<std::uint32_t>(std::clamp<std::uint64_t>(now - last, 1u, 4u));
    last = now;
    {
        // Measure: the frame that just ran its steps ran the count chosen at the last call.
        static std::uint32_t ran = 0u;
        burnout::loop_probe_steps(ran);
        ran = chosen;
    }
    static std::uint32_t calls = 0u;
    if (++calls % 600u == 1u)
        std::fprintf(stderr, "[fps] vblank %llu: the game's steps %u, run %u\n", static_cast<unsigned long long>(now),
                     steps, chosen);
    return chosen;
}
