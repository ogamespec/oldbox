// JIT fuzzer: random x86 instruction sequences in flat protected mode,
// executed twice (interpreter and JIT), with guest state compared
// instruction-by-instruction.  Reports the first divergence with the RNG
// seed so failures are reproducible.
#include "tests/test.hpp"
#include "tests/cpu_harness.hpp"
#include <array>
#include <random>
#include <vector>

namespace oldbox::test {

namespace {

struct StepState {
    u32 eip = 0, eax = 0, ecx = 0, edx = 0, ebx = 0, esp = 0, ebp = 0, esi = 0, edi = 0;
    u32 eflags = 0;
    u64 instructions = 0;

    bool operator==(const StepState& o) const {
        return eip == o.eip && eax == o.eax && ecx == o.ecx && edx == o.edx &&
               ebx == o.ebx && esp == o.esp && ebp == o.ebp && esi == o.esi &&
               edi == o.edi && (eflags & 0xfd5u) == (o.eflags & 0xfd5u) &&
               instructions == o.instructions;
    }
};

StepState snap(CpuHarness& h) {
    StepState s;
    s.eip = h.eip();
    for (int i = 0; i < 8; ++i)
        (&s.eax)[i] = h.r(i);
    s.eflags = h.state().eflags;
    s.instructions = h.cpu.instruction_count();
    return s;
}

// Instruction pool biased toward the shapes the JIT supports natively,
// plus a few helpers-only ops to exercise the fallback.
const std::vector<std::vector<u8>> kPool = {
    {0x39, 0xC3},                    // cmp eax, ebx
    {0x3B, 0xD8},                    // cmp ebx, eax
    {0x89, 0xD8},                    // mov eax, ebx
    {0x8B, 0xC3},                    // mov eax, ebx (8B form)
    {0x83, 0xC0, 0x01},              // add eax, 1
    {0x83, 0xE8, 0x02},              // sub eax, 2
    {0x83, 0xF8, 0x05},              // cmp eax, 5
    {0x40}, {0x41}, {0x42}, {0x43},  // inc eax..ebx
    {0x48}, {0x49},                  // dec eax, ecx
    {0x09, 0xDA},                    // or edx, ebx
    {0x21, 0xC8},                    // and eax, ecx
    {0x31, 0xD2},                    // xor edx, eax
    {0x85, 0xDB},                    // test ebx, ebx
    {0x90},                          // nop
    {0xB8, 0x10, 0x00, 0x00, 0x00},  // mov eax, 0x10
    {0xBB, 0x20, 0x00, 0x00, 0x00},  // mov ebx, 0x20
    {0x89, 0x18},                    // mov [eax], ebx
    {0x8B, 0x03},                    // mov eax, [ebx]
    {0x8D, 0x04, 0x03},              // lea eax, [ebx+eax]
    {0x75, 0x04},                    // jne +4
    {0x74, 0x02},                    // je +2
    {0xEB, 0x03},                    // jmp +3
    {0xEB, 0xFB},                    // jmp -5 (backward)
    {0xC3},                          // ret (may fault: escapes to interpreter)
};

} // namespace

// The same random program executed under both engines must produce the same
// step-by-step trace.  Memory reads/writes through the guest program are
// deterministic given identical starting state.
TEST(jit_fuzz_matches_interpreter) {
    constexpr u32 kCodeBase = 0x1000;
    constexpr u32 kDataArea = 0x4000; // scratch page away from the stack
    constexpr int kProgBytes = 96;
    constexpr int kSteps = 400;

    // Deterministic RNG so failures print a reusable seed.
    for (u32 seed = 1; seed <= 40; ++seed) {
        std::mt19937 rng(seed);

        CpuHarness hi, hj; // interpreter / jit
        auto setup = [&](CpuHarness& h) {
            h.cpu.reset();
            h.enter_flat_protected();
            h.cpu.set_irq_line(false);
            // Fill code with a random program: pick from the pool, biased to
            // short sequences so loops/jumps mostly stay in range.
            for (int i = 0; i < kProgBytes; ++i) h.bus.write8(kCodeBase + i, 0x90);
            u32 a = kCodeBase;
            while (a < kCodeBase + kProgBytes - 6) {
                const auto& ins = kPool[rng() % kPool.size()];
                if (a + ins.size() > kCodeBase + kProgBytes - 6) break;
                for (u8 b : ins) h.bus.write8(a++, b);
                // sprinkle a jump back to the top sometimes (hot loop)
                if (rng() % 8 == 0 && a - kCodeBase > 8) {
                    const i8 rel = i8(-(i32(a - kCodeBase)));
                    h.bus.write8(a++, 0xEB);
                    h.bus.write8(a++, u8(rel));
                }
            }
            // scratch memory
            for (u32 i = 0; i < 64; ++i) h.bus.write32(kDataArea + i * 4, 0x01020304 + i);
            auto& s = h.state();
            s.gpr[0] = kDataArea;
            s.gpr[3] = kDataArea + 16;
            s.gpr[1] = 0x40;
            s.gpr[4] = 0x200000; // esp
            s.eip = kCodeBase;
            // clear scratch so both runs see identical memory
        };
        // note: the second setup must reproduce identical memory; program +
        // scratch writes are deterministic, and the interpreter run may have
        // modified them — so re-write scratch after setup for both runs.
        auto reset_scratch = [&](CpuHarness& h) {
            for (u32 i = 0; i < 64; ++i) h.bus.write32(kDataArea + i * 4, 0x01020304 + i);
        };

        std::vector<StepState> ti, tj;
        bool hi_halt = false, hj_halt = false;
        std::vector<u8> program;
        {
            setup(hi);
            hi.cpu.set_jit_enabled(false);
            reset_scratch(hi);
            // Pin the exact program bytes: the second run must replay the
            // SAME sequence (setup consumes RNG for the first run only).
            program.assign(kProgBytes, 0);
            for (int i = 0; i < kProgBytes; ++i)
                program[i] = hi.bus.read8(kCodeBase + i);
            for (int i = 0; i < kSteps; ++i) {
                hi.cpu.step();
                ti.push_back(snap(hi));
                if (hi.cpu.halted() || hi.cpu.state().shutdown) {
                    hi_halt = true;
                    break;
                }
            }
        }
        {
            setup(hj);
            hj.cpu.set_jit_enabled(true);
            reset_scratch(hj);
            for (int i = 0; i < kProgBytes; ++i) hj.bus.write8(kCodeBase + i, program[i]);
            for (int i = 0; i < kSteps; ++i) {
                hj.cpu.step();
                tj.push_back(snap(hj));
                if (hj.cpu.halted() || hj.cpu.state().shutdown) {
                    hj_halt = true;
                    break;
                }
            }
        }

        // Compare step by step; report the first divergence with seed.
        for (size_t i = 0; i < ti.size() && i < tj.size(); ++i) {
            if (!(ti[i] == tj[i])) {
                fail(__FILE__, __LINE__,
                     std::format("fuzz seed={} step={} diverged: "
                                 "int(eip={:08x} eax={:08x} ebx={:08x} esp={:08x} ins={}) "
                                 "jit(eip={:08x} eax={:08x} ebx={:08x} esp={:08x} ins={})",
                                 seed, i, ti[i].eip, ti[i].eax, ti[i].ebx, ti[i].esp,
                                 ti[i].instructions, tj[i].eip, tj[i].eax, tj[i].ebx,
                                 tj[i].esp, tj[i].instructions));
                return;
            }
        }
        if (ti.size() != tj.size() || hi_halt != hj_halt) {
            fail(__FILE__, __LINE__,
                 std::format("fuzz seed={} length mismatch: int={} jit={} halt {}/{}",
                             seed, ti.size(), tj.size(), hi_halt, hj_halt));
            return;
        }
    }
}

} // namespace oldbox::test
