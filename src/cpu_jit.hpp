#pragma once
// Minimal native-code cache for the hottest guest shapes (the MDK class of
// workloads: cmp/mov/jcc/jmp ALU loops).  Units compile straight-line runs of
// lean-decoded instructions into x64 host code; everything outside the
// supported subset stays on the block executor's interpreter path, which
// remains the semantic reference.
#include "common.hpp"
#include <array>

namespace oldbox {

class Cpu;

struct JitUnit {
    void (*code)(Cpu*);
    u32 first_slot = 0;
    u32 instrs = 0;
    u32 eip_start = 0, eip_end = 0;
    u32 n_pages = 0;
    std::array<u32, 4> pages{};
    std::array<u32, 4> gens{};
    // Flat-model shape word of each data segment at compile time (packed
    // access/valid/limit-full); the native memory ops assume it.  The
    // dispatcher re-validates so a segment reload recompiles the unit.
    std::array<u32, 6> seg_shape{};

    // Entry validation: the unit's code pages must be untouched and the first
    // entry must still be the one it was compiled from.
    [[nodiscard]] bool valid(class Cpu& cpu) const;
};

class CpuJit {
public:
    explicit CpuJit(Cpu& cpu);
    ~CpuJit();
    CpuJit(const CpuJit&) = delete;
    CpuJit& operator=(const CpuJit&) = delete;

    [[nodiscard]] JitUnit* unit(u32 slot) { return units_[slot]; }
    // Call the unit with a structured-exception guard (Windows); returns
    // false when the generated code faulted.
    bool call_trapped(Cpu* c, JitUnit* u);
    [[nodiscard]] JitUnit* const* unit_table() const { return units_.get(); }
    JitUnit* compile(u32 slot);
    void drop(u32 slot) { units_[slot] = nullptr; }
    void reset();
    [[nodiscard]] u64 compiled() const { return n_units_; }
    // Short 1-2 item units are common now, and the hot set of a long run
    // (boot phases + a workload) easily exceeds the old 4096-unit cap; the
    // units_ table is dcache_slots_ entries, so allow filling it.
    [[nodiscard]] bool full() const { return n_units_ >= 16384u; }
    // Crash diagnosis: the code arena range (code lives at code_..code_+used_).
    [[nodiscard]] const u8* code_base() const { return code_; }
    [[nodiscard]] std::size_t code_used() const { return used_; }

    struct Ctx;
    friend struct Ctx;

    // Cpu member offsets for the generated code (friend access).
    struct Offsets {
        u32 gpr, eip, efl, cyc, ins, tag, phy, flg, ram, rpg, rsz, tck, irq, stp, prf, lfo, lfa, lfb, lfr, lfs;
        u32 seg_base; // state_.seg[0].base; stride = sizeof(Segment)
    };
    static Offsets offsets();

private:
    Cpu& cpu_;
    u8* code_ = nullptr;
    std::size_t cap_ = 0, used_ = 0;
    std::unique_ptr<JitUnit*[]> units_;
    u32 slots_ = 0;
    u64 n_units_ = 0;
#ifdef _WIN32
    unsigned long old_protect_ = 0; // VirtualProtect's DWORD, no windows.h here
#endif
};

} // namespace oldbox
