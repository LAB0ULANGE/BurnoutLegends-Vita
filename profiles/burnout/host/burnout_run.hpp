#pragma once

#include "burnout_bench.hpp"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace psprecomp {
class GuestMemory;
}

namespace burnout {

inline constexpr std::uint64_t kAutoMeasureStart = UINT64_MAX;

struct BenchOptions {
    std::filesystem::path elf;
    std::filesystem::path usrdir;
    std::filesystem::path disc_root;
    std::filesystem::path memstick;
    std::uint32_t save_slot{};  // profile: entry of the game's save list loaded (0 = first)
    std::filesystem::path save_backup;  // copy of the save folders before the first write (empty: none)
    std::vector<std::filesystem::path> extra_memsticks;  // other PSP memory sticks searched for saves
    InputScript script;
    std::vector<std::filesystem::path> nid_tables;
    std::uint64_t max_vblanks{60u * 60u * 5u};
    std::uint64_t measure_start{kAutoMeasureStart};
    std::uint64_t measure_vblanks{3600u};      // 60 s of PSP time
    std::uint64_t auto_settle_vblanks{600u};   // race intro + countdown
    std::string race_marker{"/streamed.dat"};  // first opened when a race loads
    std::filesystem::path frames_csv;
    // PC research: guest RAM (0x08000000-0x0A000000) written to
    // <ram_dump_dir>/ram_<vblank>.bin at these vblanks.
    std::vector<std::uint64_t> ram_dump_vblanks;
    // Once per vblank on the emulation thread, with the guest memory (the
    // Bonus menu), and the pad as the game reads it.
    std::function<void(psprecomp::GuestMemory &)> per_vblank;
    std::function<std::uint32_t(std::uint32_t)> button_filter;
    std::function<bool(std::uint32_t &, std::uint32_t &, std::uint32_t &)> guest_call;
    std::filesystem::path ram_dump_dir;
    // Optional: before the measured window, every 60 vblanks, one line with the user
    // RAM hash and the hash of each 64 KiB block (to locate host divergences).
    std::filesystem::path hash_trace;
    // Append renderer/audio workload statistics for the window to the report.
    bool workload{};
    std::string title{"burnout-bench"};
    bool verbose{};
    bool trace_files{};
    std::atomic<bool> *measuring{};  // optional: set while the window is open (profiler)
    // Interactive builds: buttons OR-ed with the script (a real pad), pacing so
    // virtual vblanks never run ahead of real time, and a quit request.
    std::function<std::uint32_t()> live_buttons;
    std::function<std::uint32_t()> live_analog;  // x | y << 8, 128 = centre
    // Test races driven on the Vita (2026-11-24): CROSS held from 20 s after
    // the race data loads (the event intro's button, then the throttle).
    bool hold_cross_in_race{};
    // Called at each pad read once the race data has loaded, with the vblanks since.
    std::function<void(std::uint64_t)> race_tick;
    bool realtime{};
    // Walk the display lists on another core (ge_front_start).
    bool async_ge{};
    std::function<bool()> quit_requested;
};

struct BenchResult {
    std::string report;
    std::string stop_reason;
    bool complete{};
    double host_seconds{};
};

// Boots the recompiled game with the headless HLE and measures the race window.
[[nodiscard]] BenchResult run_benchmark(const BenchOptions &options);

} // namespace burnout
