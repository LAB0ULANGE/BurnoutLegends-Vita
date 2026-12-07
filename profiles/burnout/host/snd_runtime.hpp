#pragma once
// The game's SND thread (0x08A73C20) on its own host thread (snd_host in burnout_hle.cpp).
//
// The translated units are written against psprecomp::Runtime, whose chained
// calls keep their state (depth, starvation counter, scheduler boundary) in
// the runtime itself: one host thread only. The units the SND thread runs
// (tools/make_snd_units.py: the same generated code, entries renamed
// snd_unit_NNNN_entry) are compiled a second time against this class, which
// offers the methods they use with a state of its own and never enters the
// emulation's scheduler.
#include "psprecomp/runtime.hpp"

#include <cstdint>
#include <cstdio>

namespace burnout {

class SndRuntime {
public:
    using Entry = void (*)(SndRuntime &, psprecomp::AllegrexContext &, std::uint16_t, psprecomp::GuestMemory::AotFastView &);
    static constexpr std::uint32_t kUnitBase = 0x08804000u;  // unit N covers kUnitBase + N * 16 KiB
    static constexpr std::uint32_t kUnits = 256u;
    static constexpr std::uint32_t kDepthLimit = 48u;

    explicit SndRuntime(psprecomp::Runtime &real) noexcept : real_(real) {}

    // The host hooks patched into the units (patch_native.py) take the real runtime.
    operator psprecomp::Runtime &() noexcept { return real_; }
    psprecomp::GuestMemory &memory() noexcept { return real_.memory(); }

    void unsupported(std::uint32_t pc, std::uint32_t instruction, const char *reason) { fail("unsupported", pc, instruction, reason); }
    template <typename Text>
    void unsupported(std::uint32_t pc, std::uint32_t instruction, const Text &reason) { fail("unsupported", pc, instruction, reason.c_str()); }
    void arithmetic_overflow(std::uint32_t pc, std::uint32_t instruction) { fail("overflow", pc, instruction, ""); }

    // An indirect call (ctx.pc is the target): run there when it is one of the
    // copied units; false sends the caller back to the thread's loop.
    [[nodiscard]] bool invoke_chained_call(psprecomp::AllegrexContext &ctx, psprecomp::GuestMemory::AotFastView *view) {
        if (failed_ || depth_ >= kDepthLimit || view == nullptr) return false;
        const std::uint32_t unit = (ctx.pc - kUnitBase) >> 14u;
        if (unit >= kUnits || entries[unit] == nullptr) return false;
        ++depth_;
        entries[unit](*this, ctx, 0u, *view);
        --depth_;
        return !failed_;
    }

    template <auto Function, std::uint32_t UnitIndex, std::uint16_t EntryId = 0u, std::uint32_t TargetPc = 0u>
    [[nodiscard]] bool invoke_chained_direct(psprecomp::AllegrexContext &ctx, psprecomp::GuestMemory::AotFastView *view) {
        if (failed_ || depth_ >= kDepthLimit || view == nullptr) {
            if constexpr (TargetPc != 0u) ctx.pc = TargetPc;
            return false;
        }
        if constexpr (EntryId == 0u && TargetPc != 0u) ctx.pc = TargetPc;  // the callee finds its entry from ctx.pc
        ++depth_;
        Function(*this, ctx, EntryId, *view);
        --depth_;
        return !failed_;
    }

    // A unit outside the copied set was called (snd_units_table.cpp).
    void outside(std::uint32_t unit, psprecomp::AllegrexContext &ctx) { fail("outside unit", ctx.pc, unit, ""); }

    [[nodiscard]] bool failed() const noexcept { return failed_; }
    void fail(const char *what, std::uint32_t pc, std::uint32_t value, const char *detail) {
        if (!failed_)
            std::fprintf(stderr, "[snd] SND thread on the host: %s at %08X (%08X) %s\n", what, static_cast<unsigned>(pc),
                         static_cast<unsigned>(value), detail);
        failed_ = true;
    }

    static const Entry entries[kUnits];  // snd_units_table.cpp: the copied units, null elsewhere

private:
    psprecomp::Runtime &real_;
    std::uint32_t depth_{};
    bool failed_{};
};

} // namespace burnout
