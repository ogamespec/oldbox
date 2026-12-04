// JIT fuzzer: random x86 instruction sequences in flat protected mode,
// executed twice (interpreter and JIT), with guest state compared at equal
// instruction counts.  Reports the first divergence with the RNG seed so
// failures are reproducible.
//
// Comparison design: the JIT and the interpreter split the same instruction
// stream into different block boundaries, so states after N fixed step()
// calls differ by construction.  The sound invariant is "same instructions,
// same effects": the interpreter single-steps and records the exact state
// after every instruction; the JIT runs freely, and the state it reports at
// each step boundary (count C) must equal the interpreter's state after the
// same C instructions.  Every checkpoint is therefore an exact architectural
// comparison, escapes and exceptions included.
#include "tests/test.hpp"
#include "tests/cpu_harness.hpp"
#include "cpu_jit.hpp"
#include <array>
#include <random>
#include <vector>
// Crash diagnosis needs the SEH filter types; keep macro collisions out.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dbghelp.h>
#pragma comment(lib, "dbghelp.lib")

namespace oldbox::test {

namespace {

// Crash-diagnosis state shared with the (captureless) VEH handler below.
const void* g_jit_base = nullptr;
std::size_t g_jit_used = 0;

struct RefState {
    u32 eip = 0;
    u32 gpr[8] = {};
    u32 eflags = 0;
    u64 instructions = 0;
    u8 stop = 0; // bit0 halted, bit1 shutdown
    // Pending lazy-flag slots captured BEFORE the snapshot materialized them
    // (diagnostic for flag divergence reports).
    u8 lf_op = 0;
    u32 lf_a = 0, lf_b = 0, lf_r = 0;

    bool same_arch(const RefState& o) const {
        if (eip != o.eip || eflags != o.eflags || stop != o.stop) return false;
        for (int i = 0; i < 8; ++i)
            if (gpr[i] != o.gpr[i]) return false;
        return true;
    }
};

RefState snap(CpuHarness& h) {
    // Lazy flags may be pending (INC/DEC keep CF in EFLAGS but SZP/AF/OF
    // wait in the lazy slots); a snapshot must see materialized EFLAGS.
    const auto lf = h.cpu.lf_debug();
    h.cpu.finalize_flags();
    RefState s;
    s.eip = h.cpu.state().eip;
    for (int i = 0; i < 8; ++i) s.gpr[i] = h.cpu.state().gpr[i];
    s.eflags = h.cpu.state().eflags & 0xfd5u; // CF PF AF ZF SF TF IF DF OF
    s.instructions = h.cpu.state().instructions;
    s.stop = u8((h.cpu.halted() ? 1 : 0) | (h.cpu.state().shutdown ? 2 : 0));
    s.lf_op = lf.op;
    s.lf_a = lf.a;
    s.lf_b = lf.b;
    s.lf_r = lf.r;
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
    {0x75, 0x04},                    // jne +4
    {0x74, 0x02},                    // je +2
    {0xEB, 0x03},                    // jmp +3
    {0xEB, 0xFB},                    // jmp -5 (backward)
    {0xF4},                          // hlt (terminal)
    // NOTE: no ret/call/int — these redirect EIP to garbage in random
    // programs, and the OS unwinder cannot walk JIT frames without full
    // unwind metadata, crashing before the SEH filter runs.
};

// Random program in the first kProgBytes of `prog`; the rest is hlt padding
// so that straight-line run-offs terminate quickly.
std::vector<u8> make_program(std::mt19937& rng) {
    std::vector<u8> prog(4096, 0xF4);
    u32 a = 0;
    while (a < 90) {
        const auto& ins = kPool[rng() % kPool.size()];
        if (a + ins.size() > 90) break;
        for (u8 b : ins) prog[a++] = b;
        // sprinkle a jump back near the top sometimes (hot loop)
        if (rng() % 8 == 0 && a > 8) {
            const i8 rel = i8(-i32(a));
            prog[a++] = 0xEB;
            prog[a++] = u8(rel);
        }
    }
    return prog;
}

void setup(CpuHarness& h, const std::vector<u8>& prog) {
    h.cpu.reset();
    h.enter_flat_protected();
    h.cpu.set_irq_line(false);
    constexpr u32 kCodeBase = 0x1000;
    for (u32 i = 0; i < prog.size(); ++i) h.bus.write8(kCodeBase + i, prog[i]);
    constexpr u32 kDataArea = 0x4000;
    for (u32 i = 0; i < 64; ++i) h.bus.write32(kDataArea + i * 4, 0x01020304 + i);
    auto& s = h.state();
    s.gpr[0] = kDataArea;
    s.gpr[3] = kDataArea + 16;
    s.gpr[1] = 0x40;
    s.gpr[4] = 0x200000; // esp
    s.eip = kCodeBase;
}

std::string gpr_str(const RefState& s) {
    return std::format("r0={:08x} r1={:08x} r2={:08x} r3={:08x} r4={:08x} r5={:08x} r6={:08x} r7={:08x}",
                       s.gpr[0], s.gpr[1], s.gpr[2], s.gpr[3], s.gpr[4], s.gpr[5], s.gpr[6], s.gpr[7]);
}

} // namespace

// The same random program executed under both engines must produce identical
// architectural state at every matched instruction count.
TEST(jit_fuzz_matches_interpreter) {
    // Crash diagnosis: report the faulting RIP so a host crash inside (or
    // outside) the JIT arena can be attributed.  The first-chance handler
    // runs before any unwinding; the last-chance filter covers fail-fast.
    AddVectoredExceptionHandler(1, [](PEXCEPTION_POINTERS p) -> LONG {
        // Noise filters: C++ exceptions (0xE06D7363) and guards the machinery
        // uses internally are not interesting.
        const DWORD code = p->ExceptionRecord->ExceptionCode;
        if (code == 0xE06D7363u) return EXCEPTION_CONTINUE_SEARCH;
        const auto& c = *p->ContextRecord;
        void* frames[16];
        const WORD n = CaptureStackBackTrace(0, 16, frames, nullptr);
        static bool sym_ready = false;
        if (!sym_ready) {
            SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
            sym_ready = SymInitialize(GetCurrentProcess(), nullptr, TRUE);
        }
        std::fprintf(stderr, "\n1ST-CHANCE code=%08lx rip=%016llx rsp=%016llx\n",
                     static_cast<unsigned long>(code),
                     static_cast<unsigned long long>(c.Rip),
                     static_cast<unsigned long long>(c.Rsp));
        std::fprintf(stderr,
                     "  rax=%016llx rbx=%016llx rcx=%016llx rdx=%016llx r8=%016llx r9=%016llx\n"
                     "  r10=%016llx r11=%016llx rbp=%016llx rsi=%016llx rdi=%016llx r12=%016llx r13=%016llx\n",
                     static_cast<unsigned long long>(c.Rax), static_cast<unsigned long long>(c.Rbx),
                     static_cast<unsigned long long>(c.Rcx), static_cast<unsigned long long>(c.Rdx),
                     static_cast<unsigned long long>(c.R8), static_cast<unsigned long long>(c.R9),
                     static_cast<unsigned long long>(c.R10), static_cast<unsigned long long>(c.R11),
                     static_cast<unsigned long long>(c.Rbp), static_cast<unsigned long long>(c.Rsi),
                     static_cast<unsigned long long>(c.Rdi), static_cast<unsigned long long>(c.R12),
                     static_cast<unsigned long long>(c.R13));
        for (int i = 0; i < 8; ++i) {
            u64 v = 0;
            std::memcpy(&v, reinterpret_cast<const void*>(c.Rsp + i * 8), sizeof v);
            std::fprintf(stderr, "  [rsp+%02d]=%016llx\n", i * 8, static_cast<unsigned long long>(v));
        }
        // Scan the stack for code pointers: module return addresses and JIT
        // arena return addresses reconstruct the call chain that led here.
        const u64 mod = reinterpret_cast<u64>(GetModuleHandleA(nullptr));
        std::fprintf(stderr, "  module=%016llx jit-arena=%p..%p\n",
                     static_cast<unsigned long long>(mod), g_jit_base,
                     static_cast<const u8*>(g_jit_base) + g_jit_used);
        for (int i = -4; i < 96; ++i) {
            u64 v = 0;
            if (!memcpy(&v, reinterpret_cast<const void*>(c.Rsp + i * 8), sizeof v)) continue;
            const bool in_mod = v >= mod && v < mod + 0x1000000u;
            const bool in_jit = g_jit_base && v >= reinterpret_cast<u64>(g_jit_base) &&
                                v < reinterpret_cast<u64>(g_jit_base) + g_jit_used;
            if (in_mod || in_jit)
                std::fprintf(stderr, "  CODE[rsp%+03d]=%016llx %s\n", i * 8,
                             static_cast<unsigned long long>(v), in_jit ? "JIT" : "mod");
        }
        char buf[sizeof(SYMBOL_INFO) + 128] = {};
        auto* si = reinterpret_cast<SYMBOL_INFO*>(buf);
        si->SizeOfStruct = sizeof(SYMBOL_INFO);
        si->MaxNameLen = 127;
        for (WORD i = 0; i < n && i < 12; ++i) {
            const u64 a = reinterpret_cast<u64>(frames[i]);
            const u64 off = a - reinterpret_cast<u64>(GetModuleHandleA(nullptr));
            if (sym_ready && SymFromAddr(GetCurrentProcess(), a, nullptr, si))
                std::fprintf(stderr, "  #%u %p +%06llx %s\n", i, frames[i],
                             static_cast<unsigned long long>(off), si->Name);
            else
                std::fprintf(stderr, "  #%u %p +%06llx\n", i, frames[i],
                             static_cast<unsigned long long>(off));
            si->Name[0] = 0;
        }
        std::fflush(stderr);
        return EXCEPTION_CONTINUE_SEARCH;
    });
    SetUnhandledExceptionFilter([](PEXCEPTION_POINTERS p) -> LONG {
        const auto& c = *p->ContextRecord;
        std::fprintf(stderr, "\nHOST FAULT code=%08lx rip=%016llx rsp=%016llx rax=%016llx rcx=%016llx\n",
                     static_cast<unsigned long>(p->ExceptionRecord->ExceptionCode),
                     static_cast<unsigned long long>(c.Rip),
                     static_cast<unsigned long long>(c.Rsp),
                     static_cast<unsigned long long>(c.Rax),
                     static_cast<unsigned long long>(c.Rcx));
        std::fflush(stderr);
        return EXCEPTION_CONTINUE_SEARCH;
    });
    constexpr u32 kInsMax = 20000;    // interpreter reference trace length
    // Helper-dense escape regions execute one helper unit per step; give the
    // JIT as many steps as the reference has instructions so it can reach the
    // same terminal state.
    constexpr int kJitStepsMax = 20000;

    u32 skipped = 0;
    u32 seed_first = 1, seed_last = 40;
    if (const char* env = std::getenv("OLDBOX_FUZZ_SEED")) {
        seed_first = seed_last = u32(std::atoi(env));
    }
    for (u32 seed = seed_first; seed <= seed_last; ++seed) {
        if (std::getenv("OLDBOX_FUZZ_VERBOSE"))
            std::printf("fuzz seed %u...\n", seed), std::fflush(stdout);
        std::mt19937 rng(seed);

        bool tested = false;
        bool js_mem_check = true; // diagnostic: one-shot memory compare per attempt
        for (int attempt = 0; attempt < 4 && !tested; ++attempt) {
            const std::vector<u8> prog = make_program(rng);
            constexpr u32 kCodeBase = 0x1000;

            // ---- reference: interpreter, one instruction at a time --------
            if (std::getenv("OLDBOX_FUZZ_VERBOSE"))
                std::fprintf(stderr, "seed %u attempt %d: ref phase\n", seed, attempt),
                    std::fflush(stderr);
            CpuHarness hi;
            setup(hi, prog);
            hi.cpu.set_jit_enabled(false);
            // Both phases must start from IDENTICAL memory: setup()'s
            // enter_flat_protected() leaves descriptor tables in low RAM, and
            // the JIT phase wipes RAM before rewriting the program.  Give the
            // reference the same zeroed baseline (the flat segments are cached
            // in the CPU state, so the wiped tables are no longer needed).
            constexpr u32 kDataArea = 0x4000;
            std::memset(hi.bus.ram_data(), 0, hi.bus.ram_size());
            for (u32 i = 0; i < prog.size(); ++i) hi.bus.write8(0x1000 + i, prog[i]);
            for (u32 i = 0; i < 64; ++i) hi.bus.write32(kDataArea + i * 4, 0x01020304 + i);
            std::vector<RefState> ref;
            std::vector<std::array<u8, 256>> ref_mem; // diagnostic: low RAM per count
            auto capture_mem = [&] {
                std::array<u8, 256> m;
                for (u32 a = 0; a < m.size(); ++a) m[a] = hi.bus.read8(a);
                ref_mem.push_back(m);
            };
            capture_mem(); // count 0
            ref.push_back(snap(hi)); // count 0: the initial state
            hi.cpu.set_ins_stop(1);
            bool ref_done = false; // reached halted/shutdown
            for (u32 k = 1; k <= kInsMax; ++k) {
                hi.cpu.step();
                capture_mem();
                ref.push_back(snap(hi));
                if (hi.cpu.halted() || hi.cpu.state().shutdown) {
                    ref_done = true;
                    break;
                }
                hi.cpu.set_ins_stop(k + 1);
            }
            if (std::getenv("OLDBOX_FUZZ_VERBOSE"))
                std::fprintf(stderr, "seed %u attempt %d: ref done ins=%llu done=%d\n", seed,
                             attempt, (unsigned long long)hi.cpu.state().instructions, int(ref_done)),
                    std::fflush(stderr);

            // ---- run under test: JIT, free-stepping ------------------------
            if (std::getenv("OLDBOX_FUZZ_VERBOSE")) {
                std::fprintf(stderr, "seed %u attempt %d program:", seed, attempt);
                for (int j = 0; j < 96; ++j) std::fprintf(stderr, " %02x", prog[j]);
                std::fprintf(stderr, "\n");
                std::fflush(stderr);
            }
            CpuHarness hj;
            setup(hj, prog);
            hj.cpu.set_jit_enabled(true);
            g_jit_base = hj.cpu.jit()->code_base();
            g_jit_used = hj.cpu.jit()->code_used();
            if (std::getenv("OLDBOX_FUZZ_VERBOSE"))
                std::fprintf(stderr, "seed %u attempt %d: jit phase arena %p..%p\n", seed, attempt,
                             g_jit_base, static_cast<const u8*>(g_jit_base) + g_jit_used),
                    std::fflush(stderr);
            std::memset(hj.bus.ram_data(), 0, hj.bus.ram_size());
            for (u32 i = 0; i < prog.size(); ++i) hj.bus.write8(kCodeBase + i, prog[i]);
            for (u32 i = 0; i < 64; ++i) hj.bus.write32(kDataArea + i * 4, 0x01020304 + i);
            std::vector<RefState> jsteps;
            hj.cpu.set_ins_stop(1);
            for (int i = 0; i < kJitStepsMax; ++i) {
                if (std::getenv("OLDBOX_FUZZ_VERBOSE"))
                    std::fprintf(stderr, "jit step %d: ins=%llu eip=%08x\n", i,
                                 (unsigned long long)hj.cpu.state().instructions,
                                 hj.cpu.state().eip),
                        std::fflush(stderr);
                hj.cpu.step();
                jsteps.push_back(snap(hj));
                if (hj.cpu.halted() || hj.cpu.state().shutdown) break;
                // Diagnostic (seed triage): catch a memory divergence at the
                // exact checkpoint where it first appears.
                if (js_mem_check) {
                    const u64 c = jsteps.back().instructions;
                    if (c < ref_mem.size()) {
                        for (u32 a = 0; a < 0x100; ++a) {
                            if (ref_mem[size_t(c)][a] != hj.bus.read8(a)) {
                                std::fprintf(stderr,
                                             "MEM-DIVERGE seed=%u count=%llu addr=%03x int=%02x jit=%02x "
                                             "eip=%08x\n",
                                             seed, (unsigned long long)c, a, ref_mem[size_t(c)][a],
                                             hj.bus.read8(a), hj.cpu.state().eip);
                                std::fflush(stderr);
                                js_mem_check = false;
                                break;
                            }
                        }
                    }
                }
                // Step to the next unit boundary: the dispatcher stops at the
                // first unit end past the marker, so checkpoints sample the
                // stream at unit granularity.
                hj.cpu.set_ins_stop(hj.cpu.state().instructions + 1);
            }

            // ---- checkpoint matching ---------------------------------------
            bool failed = false;
            for (const RefState& js : jsteps) {
                const u64 c = js.instructions;
                if (c >= ref.size()) {
                    // Only a terminated reference makes "ran past" a bug: a
                    // capped reference (non-terminating loop) simply leaves
                    // the tail of the JIT run uncompared, and the whole
                    // covered window has already been verified.
                    if (ref_done) {
                        fail(__FILE__, __LINE__,
                             std::format("fuzz seed={} attempt={} jit ran past a terminated "
                                         "reference (count {} >= {}): {}",
                                         seed, attempt, c, ref.size(), gpr_str(js)));
                        failed = true;
                    }
                    break;
                } else if (!ref[c].same_arch(js)) {
                    std::string seq;
                    for (u64 k = c > 8 ? c - 8 : 1; k < c; ++k)
                        seq += std::format("{:08x} ", ref[k].eip);
                    std::string jtraj;
                    for (const auto& s : jsteps) {
                        if (s.instructions < c - 24) continue;
                        jtraj += std::format("[{} eip={:08x} r0={:08x} r3={:08x} efl={:03x}] ", s.instructions,
                                             s.eip, s.gpr[0], s.gpr[3], s.eflags);
                    }
                    std::string itraj;
                    for (u64 k = c > 24 ? c - 24 : 1; k <= c; ++k)
                        itraj += std::format("[{} eip={:08x} r0={:08x} r3={:08x} efl={:03x}] ", k,
                                             ref[k].eip, ref[k].gpr[0], ref[k].gpr[3], ref[k].eflags);
                    std::fprintf(stderr, "PROGRAM:");
                    for (int j = 0; j < 96; ++j)
                        std::fprintf(stderr, " %02x", prog[j]);
                    std::fprintf(stderr, "\n");
                    std::fprintf(stderr, "INT-MEM:");
                    for (int j = 0; j < 64; ++j)
                        std::fprintf(stderr, " %02x", hi.bus.read8(0x1000 + j));
                    std::fprintf(stderr, "\nJIT-MEM:");
                    for (int j = 0; j < 64; ++j)
                        std::fprintf(stderr, " %02x", hj.bus.read8(0x1000 + j));
                    std::fprintf(stderr, "\nINT-LOW:");
                    for (int j = 0; j < 128; ++j)
                        std::fprintf(stderr, " %02x", hi.bus.read8(j));
                    std::fprintf(stderr, "\nJIT-LOW:");
                    for (int j = 0; j < 128; ++j)
                        std::fprintf(stderr, " %02x", hj.bus.read8(j));
                    std::fprintf(stderr, "\n");
                    std::fprintf(stderr, "JIT-TRAJECTORY: %s\n", jtraj.c_str());
                    std::fprintf(stderr, "INT-TRAJECTORY: %s\n", itraj.c_str());
                    std::fprintf(stderr, "INT-LF: op=%u a=%08x b=%08x r=%08x\n",
                                 ref[c].lf_op, ref[c].lf_a, ref[c].lf_b, ref[c].lf_r);
                    std::fprintf(stderr, "JIT-LF: op=%u a=%08x b=%08x r=%08x\n",
                                 js.lf_op, js.lf_a, js.lf_b, js.lf_r);
                    fail(__FILE__, __LINE__,
                         std::format("fuzz seed={} attempt={} count={} diverged: "
                                     "int(eip={:08x} {} efl={:08x} stop={}) "
                                     "jit(eip={:08x} {} efl={:08x} stop={}) recent-int-eips: {}",
                                     seed, attempt, c,
                                     ref[c].eip, gpr_str(ref[c]), ref[c].eflags, ref[c].stop,
                                     js.eip, gpr_str(js), js.eflags, js.stop, seq));
                    failed = true;
                }
                if (failed) break;
            }
            if (failed) return;
            // Terminal parity: if the reference terminated, the JIT must have
            // stopped for the same reason at the same count (checked above via
            // the final checkpoint); if the reference was cut by kInsMax the
            // checkpoints already cover everything the JIT could compare.
            if (ref_done && !jsteps.empty() && !jsteps.back().same_arch(ref.back())) {
                fail(__FILE__, __LINE__,
                     std::format("fuzz seed={} attempt={} terminal mismatch: "
                                 "int(count={} eip={:08x} stop={}) "
                                 "jit(count={} eip={:08x} stop={})",
                                 seed, attempt, ref.back().instructions, ref.back().eip,
                                 ref.back().stop, jsteps.back().instructions, jsteps.back().eip,
                                 jsteps.back().stop));
                return;
            }
            tested = true;
        }
        if (!tested) ++skipped;
    }
    if (skipped)
        std::printf("jit_fuzz: %u/40 seeds skipped (no terminating program)\n", skipped);
}

} // namespace oldbox::test
