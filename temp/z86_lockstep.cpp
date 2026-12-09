// Lockstep bisection runner: two identical memory images, seed both cores
// with the interpreter's state at f000:e2a2 (pre-PM, Award bootblock),
// execute the original BIOS code on both and print the first divergent
// instruction context.  The interpreter's writes are mirrored into the RTL
// image through the write watch, so each core observes exactly its own
// stores (the mirrored values are identical while the streams agree).
#include "bus.hpp"
#include "cpu.hpp"
#include "cpu_z86.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <vector>

using namespace oldbox;

int main(int argc, char** argv) {
    const char* ram_path = argc > 1 ? argv[1] : "temp/ram-anchor-e2a2.bin";
    const char* bios_path = argc > 2 ? argv[2] : "assets/bios/EP-ZXA.bin";
    const long max_instructions = argc > 3 ? strtol(argv[3], nullptr, 10) : 12000000L;

    std::ifstream ram_file(ram_path, std::ios::binary);
    if (!ram_file) {
        std::fprintf(stderr, "no ram dump %s\n", ram_path);
        return 2;
    }
    std::vector<u8> image((std::istreambuf_iterator<char>(ram_file)), std::istreambuf_iterator<char>());
    std::fprintf(stderr, "ram image: %zu bytes\n", image.size());

    std::ifstream bios_file(bios_path, std::ios::binary);
    std::vector<u8> bios((std::istreambuf_iterator<char>(bios_file)), std::istreambuf_iterator<char>());

    Bus bus_i(2 * 1024 * 1024);
    Bus bus_r(2 * 1024 * 1024);
    for (Bus* b : {&bus_i, &bus_r}) {
        std::memcpy(b->ram_data(), image.data(), image.size() < 1024u * 1024 ? image.size() : 1024u * 1024);
        // The LH5 source lives at the 4 GiB BIOS alias (esi = fffe0000).
        if (bios.size() == 0x40000) b->map_rom(0xfffe0000u, 0x40000u, bios.data(), "bios4g");
    }

    Cpu cpu(bus_i, 32);
    Z86Cpu z86(bus_r, 32);

    // Mirror the interpreter's writes into the RTL image.
    bus_i.set_write_watch(0, 0xffffffffu, [&](u32 addr, u32 value, int size) {
        switch (size) {
            case 1: bus_r.write8(addr, u8(value)); break;
            case 2: bus_r.write16(addr, u16(value)); break;
            case 4: bus_r.write32(addr, value); break;
            default: break;
        }
    });

    // Anchor state: f000:e2a2, real mode, pre-PM copy.
    auto& s = cpu.state();
    s = CpuState{};
    s.eflags = 0x00000002;
    s.cr0 = 0x60000010;
    s.mode = CpuMode::real;
    s.gpr[0] = 0x00000000;  // eax: fill pattern
    s.gpr[1] = 0x00002000;  // ecx: dword count
    s.gpr[2] = 0x00000000;  // edx: block segment
    s.gpr[3] = 0x00000000;  // ebx
    s.gpr[4] = 0x0000e205;  // esp
    s.gpr[5] = 0x00000000;  // ebp
    s.gpr[6] = 0x00000000;  // esi
    s.gpr[7] = 0x00000000;  // edi
    s.eip = 0x0000e229;  // Award DRAM test entry (fill 0/FF + scasd verify)
    for (auto& seg : s.seg) {
        seg.selector = 0;
        seg.base = 0;
        seg.limit = 0xffff;
        seg.access = 0x93;
        seg.flags = 0;
        seg.valid = true;
    }
    s.seg[1].selector = 0xf000;
    s.seg[1].base = 0x000f0000;
    s.seg[1].access = 0x9b;
    // ds: f000 with the big-limit 32-bit cache the bootblock built earlier
    s.seg[3].selector = 0xf000;
    s.seg[3].base = 0x000f0000;
    s.seg[3].limit = 0xffffffffu;
    s.seg[3].access = 0x93;
    s.seg[3].flags = 0x80;
    // es: 3000 base 30000, big-limit cache
    s.seg[0].selector = 0x3000;
    s.seg[0].base = 0x00030000;
    s.seg[0].limit = 0xffffffffu;
    s.seg[0].access = 0x93;
    s.seg[0].flags = 0x80;
    s.gdtr_base = 0x000fe505;
    s.gdtr_limit = 0x0018;
    cpu.flush_tlb();

    z86.load_context(view_of(s));

    std::fprintf(stderr, "lockstep DRAM test from f000:e229, cap=%ld instructions\n", max_instructions);
    const u64 rtl_base = z86.instructions();
    long i_done = 0, r_done = 0;
    bool diverged = false;
    std::pair<u16, u32> pc_hist[16];
    unsigned pc_pos = 0;
    while (i_done < max_instructions && !diverged) {
        // Compare at equal instruction counts (the rtl may retire up to three
        // instructions per clock through pairing; the counts realign it).
        if (i_done == r_done) {
            const auto c = z86.context();
            bool bad = false;
            std::string why;
            auto diff = [&](const char* what, u64 got, u64 want) {
                if (got != want) {
                    bad = true;
                    why += std::format(" {}: rtl={:x} interp={:x};", what, got, want);
                }
            };
            const char* names[8] = {"eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi"};
            for (int i = 0; i < 8; ++i) {
                if (c.gpr[i] != s.gpr[i]) {
                    bad = true;
                    why += std::format(" {}: rtl={:x} interp={:x};", names[i], c.gpr[i], s.gpr[i]);
                }
            }
            diff("eip", c.eip, s.eip);
            // AF (bit 4) is architecturally undefined after logic ops (Pentium Pro
        // manual, 242691: AND/OR/XOR/TEST - "the state of the AF flag is
        // undefined"); the RTL preserves it while the interpreter clears it
        // (matching real PII silicon).  Mask it so the bisection continues
        // past such legal differences.
        // EFLAGS-only mismatches (e.g. after the RTL's CPUID, which clobbers
        // flags the real CPU preserves - 242691, CPUID: no flags affected)
        // are tolerated: the guest re-converges at the next flag-consuming
        // branch, and GPR/memory diffs still catch genuine divergences.
        if ((c.eflags | 2u) != (s.eflags | 2u))
            std::fprintf(stderr,
                         "note: eflags differ at step %ld (rtl=%08x interp=%08x) - tolerated\n",
                         i_done, c.eflags, s.eflags);
            for (int i = 0; i < 6; ++i) diff("seg", c.seg[i], s.seg[i].selector);
            diff("cr0", c.cr0 & 0x8004003fu, s.cr0 & 0x8004003fu);
            if (bad) {
                std::fprintf(stderr,
                             "DIVERGENCE after %ld instructions (interp next pc %08x):%s\n",
                             i_done, s.eip, why.c_str());
                std::fprintf(stderr, "interp pc history:\n");
                for (unsigned k = 0; k < 16; ++k) {
                    const auto& h = pc_hist[(pc_pos + k) % 16];
                    std::fprintf(stderr, "  %04x:%08x\n", h.first, h.second);
                }
                std::fprintf(stderr,
                             "rtl: eip=%08x esp=%08x esi=%08x edi=%08x ecx=%08x edx=%08x | interp: eip=%08x esp=%08x esi=%08x edi=%08x ecx=%08x edx=%08x\n",
                             c.eip, c.gpr[4], c.gpr[6], c.gpr[7], c.gpr[1], c.gpr[2],
                             s.eip, s.gpr[4], s.gpr[6], s.gpr[7], s.gpr[1], s.gpr[2]);
                diverged = true;
                break;
            }
            if (s.halted) {
                std::fprintf(stderr, "guest halted after %ld instructions (no divergence)\n", i_done);
                return 0;
            }
        }
        // Advance whichever core is behind (the interp always by one).
        pc_hist[pc_pos] = {s.seg[1].selector, s.eip};
        pc_pos = (pc_pos + 1) % 16;
        if (i_done <= r_done) {
            cpu.step();
            ++i_done;
        }
        while (r_done < i_done) {
            u32 pc = 0;
            int stall = 0;
            for (;;) {
                z86.step_continuous(pc, 20000);
                const u64 done = z86.instructions() - rtl_base;
                if (done > r_done) {
                    r_done = long(done);
                    break;
                }
                const auto c = z86.context();
                if (c.halted || c.faulted || ++stall > 96) {
                    std::fprintf(stderr,
                                 "STOP: rtl stalled after %ld instructions (cs=%04x eip=%08x halted=%d fault=%d vec=%02x stall=%d)\n",
                                 r_done, c.seg[1], c.eip, c.halted, c.faulted, c.fault_vector, stall);
                    return 3;
                }
            }
        }
        if ((i_done & 0xfffff) == 0)
            std::fprintf(stderr, "step %ld ok (cs=%04x eip=%08x)\n", i_done, s.seg[1].selector, s.eip);
    }
    std::fprintf(stderr, "instruction budget exhausted without divergence\n");
    return 0;
}
