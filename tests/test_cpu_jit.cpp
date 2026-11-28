// Deterministic JIT validation: known instruction chains under the
// CpuHarness (flat protected mode) are executed twice — interpreter only and
// with the JIT enabled — and the final guest state (GPRs, EIP, arithmetic
// flags, instruction/cycle counts) must match exactly.
#include "tests/test.hpp"
#include "tests/cpu_harness.hpp"
#include <array>
#include <cstring>

namespace oldbox::test {

namespace {

struct RunResult {
    std::array<u32, 8> gpr{};
    u32 eip = 0;
    u32 eflags = 0;
    u64 instructions = 0;
    u64 cycles = 0;
    bool halted = false;

    bool operator==(const RunResult& o) const {
        return gpr == o.gpr && eip == o.eip && eflags == o.eflags &&
               instructions == o.instructions && cycles == o.cycles &&
               halted == o.halted;
    }
};

RunResult snapshot(CpuHarness& h, bool halted) {
    RunResult r;
    for (int i = 0; i < 8; ++i) r.gpr[i] = h.r(i);
    r.eip = h.eip();
    // arithmetic flags + IF; strip the fixed bit 1 and reserved bits so the
    // comparison sees only meaningful state
    r.eflags = h.state().eflags & 0xfd5u;
    r.instructions = h.cpu.instruction_count();
    r.cycles = h.state().cycles;
    r.halted = halted;
    return r;
}

// One program run: set up guest state, step until hlt or step budget.
template <typename Setup>
RunResult run_program(CpuHarness& h, bool jit, Setup setup, int max_steps = 3000) {
    const bool trace = std::getenv("OLDBOX_JIT_TRACE") != nullptr;
    h.cpu.reset(); // fresh state, decode cache and JIT units
    h.enter_flat_protected();
    h.cpu.set_irq_line(false); // wired line: block executor and JIT allowed
    h.cpu.set_jit_enabled(jit);
    setup();
    bool halted = false;
    for (int i = 0; i < max_steps; ++i) {
        h.cpu.step();
        if (trace && i < 12)
            std::printf("  %s step %2d: eip=%08x eax=%08x esp=%08x [esp]=%08x ins=%llu cyc=%llu\n",
                        jit ? "jit" : "int", i, h.eip(), h.r(0), h.r(4),
                        h.bus.read32(h.r(4)),
                        (unsigned long long)h.cpu.instruction_count(),
                        (unsigned long long)h.state().cycles);
        if (h.cpu.halted() || h.cpu.state().shutdown) {
            halted = h.cpu.halted();
            break;
        }
    }
    return snapshot(h, halted);
}

// Writes a program into guest RAM at `eip` through the bus (decode-cache
// invalidation included), mirrors how real code lands in memory.
void program(CpuHarness& h, u32 eip, std::initializer_list<u8> bytes) {
    u32 a = eip;
    for (u8 b : bytes) h.bus.write8(a++, b);
}

} // namespace

// 1. Pure-ALU loop: sub/jne back-edge/hlt. Exercises SAlu+fused jcc, the
//    internal-backedge emission, and cycle/tick parity across many
//    iterations.
TEST(jit_arith_loop) {
    CpuHarness h;
    auto setup = [&] {
        h.state().gpr[0] = 100; // eax: loop counter
        h.state().gpr[3] = 1;   // ebx: step
        h.state().gpr[1] = 7;   // ecx: untouched sentinel
        h.set_eip(0x1000);
        program(h, 0x1000,
                {0x2B, 0xC3, // 1000: sub eax, ebx
                 0x75, 0xFC, // 1002: jne 1000
                 0xF4});     // 1004: hlt
    };
    const RunResult interp = run_program(h, false, setup);
    const RunResult jit = run_program(h, true, setup);
    if (!(interp == jit)) {
        fail(__FILE__, __LINE__,
             std::format("JIT arith loop mismatch: interp(eip={:08x} eax={:08x} ins={} cyc={}) "
                         "jit(eip={:08x} eax={:08x} ins={} cyc={})",
                         interp.eip, interp.gpr[0], interp.instructions, interp.cycles,
                         jit.eip, jit.gpr[0], jit.instructions, jit.cycles));
        return;
    }
    if (interp.gpr[0] != 0 || interp.eip != 0x1005u || !interp.halted) {
        fail(__FILE__, __LINE__, "program semantics broken in interpreter reference run");
    }
}

// 2. Memory operations through the inline TLB/RAM path: mov loads/stores,
//    inc dec on memory, crossing a 4 KiB page boundary inside the unit.
TEST(jit_memory_ops) {
    CpuHarness h;
    auto setup = [&] {
        h.state().gpr[0] = 0x2000; // eax: pointer
        h.state().gpr[3] = 0x12345678;
        h.state().gpr[4] = 0x200000; // esp
        h.set_eip(0x1000);
        program(h, 0x1000,
                {0x89, 0x18,       // 1000: mov [eax], ebx
                 0x8B, 0x08,       // 1002: mov ecx, [eax]
                 0xFF, 0x00,       // 1004: inc dword [eax]
                 0x8B, 0x10,       // 1006: mov edx, [eax]
                 0x83, 0xE9, 0x01, // 1008: sub ecx, 1
                 0xF4});           // 100b: hlt
        h.bus.write32(0x2000, 0);
    };
    const RunResult interp = run_program(h, false, setup);
    const RunResult jit = run_program(h, true, setup);
    if (!(interp == jit)) {
        fail(__FILE__, __LINE__, "JIT memory ops mismatch vs interpreter");
        return;
    }
    if (h.bus.read32(0x2000) != 0x12345679u) {
        fail(__FILE__, __LINE__, "memory result wrong in reference run");
    }
}

// 3. taken jcc escaping the unit mid-chain, plus a call/ret pair through the
//    helper fallback.
TEST(jit_branches_and_helper) {
    CpuHarness h;
    auto setup = [&] {
        h.state().gpr[0] = 0;
        h.state().gpr[4] = 0x200000; // esp
        h.set_eip(0x1000);
        program(h, 0x1000,
                {0x83, 0xC0, 0x05,             // 1000: add eax, 5
                 0x83, 0xF8, 0x03,             // 1003: cmp eax, 3
                 0x7D, 0x03,                   // 1006: jge 100b
                 0x83, 0xC0, 0x0A,             // 1008: add eax, 10 (skipped)
                 0xE8, 0x05, 0x00, 0x00, 0x00, // 100b: call 1015
                 0xEB, 0x07,                   // 1010: jmp 1019
                 0x90, 0x90, 0x90,             // 1012..1014: nop
                 0x83, 0xC0, 0x01,             // 1015: inc eax (call target)
                 0xC3,                         // 1018: ret
                 0xF4});                       // 101a: hlt
    };
    const RunResult interp = run_program(h, false, setup);
    const RunResult jit = run_program(h, true, setup);
    if (!(interp == jit)) {
        fail(__FILE__, __LINE__,
             std::format("JIT branches mismatch: eax interp={} jit={}", interp.gpr[0],
                         jit.gpr[0]));
        return;
    }
    if (interp.gpr[0] != 6u || interp.eip != 0x101au || !interp.halted) {
        fail(__FILE__, __LINE__, "branch program semantics broken in reference run");
    }
}

} // namespace oldbox::test
