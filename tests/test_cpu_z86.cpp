// Context-by-context comparison of the oldbox interpreter (Pentium II model)
// against the z86 RTL core (github.com/nand2mario/z86, vendored under z86/),
// built through Verilator when OLDBOX_WITH_Z86 is on.
//
// Both cores execute the same guest code over the same Bus.  For every
// instruction the interpreter is about to execute, the z86 core is seeded
// with that exact architectural context through the RTL init port and then
// retires the same instruction under single_step; the committed contexts
// must be identical afterwards.  Clock counts are never compared (the core
// is superscalar and out-of-order; see docs/cpu-z86.md).
//
// Flags documented as undefined on the P6 are masked out for the specific
// instruction that leaves them undefined, so a comparison failure always
// means a real architectural divergence, not a permitted freedom.
#include "tests/cpu_harness.hpp"

#ifdef OLDBOX_WITH_Z86

#include "cpu_z86.hpp"

#include <cstring>

using namespace oldbox;
using namespace oldbox::test;

namespace {

// EFLAGS bits with architectural meaning on a P6 (reserved bits are free to
// differ; bit 1 always reads as 1).
constexpr u32 kEflagsMask = 0x003f7fd7u;
// CR0 bits both cores implement: PE/MP/EM/TS/ET/NE, WP, AM, NW, CD, PG.
constexpr u32 kCr0Mask = 0x8004003fu;
// MUL/IMUL leave SF/ZF/AF/PF undefined (CF/OF are defined); BT/BTS/BTR/BTC
// and shifts/rotates additionally leave OF (multi-bit counts) undefined.
constexpr u32 kUndefinedMul = 0xd4u;    // SF|ZF|AF|PF
constexpr u32 kUndefinedShift = 0x810u; // OF|AF
constexpr u32 kUndefinedBit = 0x8d4u;   // OF|SF|ZF|AF|PF
constexpr u32 kUndefinedDiv = 0x8d5u;   // CF|OF|SF|ZF|AF|PF: everything

// One shared memory image, two cores: the interpreter and the Verilated z86
// RTL.  Every step re-seeds the RTL with the interpreter's committed
// context, retires one instruction on both sides and compares.
struct Compare {
    CpuHarness h;                 // interpreter side (its own memory image)
    Bus bus_z{4 * megabyte};      // identical second image for the RTL core
    Z86Cpu z86{bus_z, 32};
    u32 instr = 0;

    Compare() {
        h.reset_real();
        // Start the RTL's image as an exact copy: the harness constructor
        // leaves setup leftovers (e.g. the flat-GDT write) on its bus.
        std::memcpy(bus_z.ram_data(), h.bus.ram_data(), h.bus.ram_size());
    }

    // Guest memory writes go to both images; the cores never see each
    // other's stores, so a write divergence surfaces as a memory or context
    // mismatch instead of silently feeding one core the other's result.
    void wr8(u32 addr, u8 v) {
        h.bus.write8(addr, v);
        bus_z.write8(addr, v);
    }
    void wr16(u32 addr, u16 v) {
        h.bus.write16(addr, v);
        bus_z.write16(addr, v);
    }
    void prog(std::initializer_list<u8> bytes) {
        for (u8 b : bytes) wr8(h.code++, b);
    }
    void halt() { prog({0xf4}); }

    // Steps one instruction on both cores and compares the committed
    // contexts.  `ignore_flags` masks additionally undefined EFLAGS bits for
    // this instruction.
    void step(u32 ignore_flags = 0) {
        const u32 linear_before = u32(h.state().seg[1].base) + h.state().eip;
        z86.load_context(view_of(h.state()));
        h.cpu.step();
        u32 retire_pc = 0;
        if (!z86.step_one(retire_pc)) {
            fail(__FILE__, __LINE__,
                 std::format("z86 core stopped before retiring at instruction #{}", instr));
        }
        ++instr;
        compare(linear_before, retire_pc, ignore_flags);
    }

    void run(int count) {
        const bool trace = std::getenv("Z86TEST_TRACE") != nullptr;
        for (int i = 0; i < count && !h.cpu.halted() && !h.state().shutdown; ++i) {
            if (trace) {
                std::printf("step %2u eip=%04x op=%02x ax=%04x bx=%04x sp=%04x fl=%04x\n",
                            instr + 1, h.state().eip,
                            h.bus.read8(u32(h.state().seg[1].base) + h.state().eip),
                            h.r16(0), h.r16(3), h.r16(4), h.r16(0) & 0xffffu);
            }
            step();
        }
    }

    void compare(u32 linear_before, u32 retire_pc, u32 ignore_flags) {
        const auto& s = h.state();
        const auto c = z86.context();
        bool bad = false;
        std::string why;
        auto diff = [&](const char* what, u64 got, u64 want) {
            if (got != want) {
                bad = true;
                why += std::format(" {}: rtl={:x} interp={:x};", what, got, want);
            }
        };
        for (int i = 0; i < 8; ++i) diff("gpr", c.gpr[i], s.gpr[i]);
        diff("eip", c.eip, s.eip);
        diff("eflags", (c.eflags | 2u) & (kEflagsMask & ~ignore_flags),
             (s.eflags | 2u) & (kEflagsMask & ~ignore_flags));
        for (int i = 0; i < 6; ++i) diff("seg", c.seg[i], s.seg[i].selector);
        diff("cr0", c.cr0 & kCr0Mask, s.cr0 & kCr0Mask);
        // NB: the rtl 'halted' bit is the single_step pause marker, not
        // architectural HLT state, so it is not part of the context diff.
        diff("retire_pc", u64(retire_pc), u64(linear_before));
        const u8* mem_a = h.bus.ram_data();
        const u8* mem_b = bus_z.ram_data();
        if (std::memcmp(mem_a, mem_b, h.bus.ram_size()) != 0) {
            u32 off = 0;
            while (off < h.bus.ram_size() && mem_a[off] == mem_b[off]) ++off;
            bad = true;
            why += std::format(" mem@{:x}: interp={:02x} rtl={:02x};", off, mem_a[off], mem_b[off]);
        }
        if (bad) {
            fail(__FILE__, __LINE__,
                 std::format("divergence at instruction #{} (linear pc {:x}):{}", instr,
                             linear_before, why));
        }
    }
};

}  // namespace

// ALU group with flag-critical operands (carry chains, AF edges, sign wrap).
TEST(z86_compare_alu_flags) {
    Compare c;
    c.prog({0xb8, 0xf7, 0xff});                                  // mov ax, 0xfff7
    c.prog({0x05, 0x11, 0x00});                                  // add ax, 0x11
    c.prog({0x83, 0xd0, 0x0f});                                  // adc ax, 0xf
    c.prog({0x83, 0xe8, 0x09});                                  // sub ax, 9
    c.prog({0x80, 0xc7, 0x01});                                  // add bh, 1
    c.prog({0x80, 0xcf, 0x80});                                  // or bh, 0x80
    c.prog({0xf6, 0xc7, 0xff});                                  // test bh, 0xff
    c.prog({0xf6, 0xd7});                                        // not bh
    c.prog({0xf6, 0xdf});                                        // neg bh
    c.prog({0xfe, 0xcf});                                        // dec bh
    c.prog({0x66, 0xb8, 0x00, 0x00, 0x00, 0x80});                // mov eax, 0x80000000
    c.prog({0x66, 0x83, 0xc0, 0x80});                            // add eax, -128
    c.halt();
    c.run(14);
    CHECK(c.h.cpu.halted());
    CHECK_EQ(c.h.r16(0), 0xff80u);  // low half of eax after add eax, -128
    CHECK_EQ(c.h.r8(7), 0x81u);     // bh
}

// Shifts and rotates, immediate and CL counts, including the zero-count case.
TEST(z86_compare_shifts_rotates) {
    Compare c;
    c.prog({0xb9, 0x03, 0x00});                                  // mov cx, 3
    c.prog({0xb8, 0x01, 0x80});                                  // mov ax, 0x8001
    c.prog({0xd1, 0xe0}); c.step(kUndefinedShift);               // shl ax, 1
    c.prog({0xd1, 0xc8}); c.step(kUndefinedShift);               // ror ax, 1
    c.prog({0xd0, 0xd0}); c.step(kUndefinedShift);               // rcl al, 1
    c.prog({0xd0, 0xd8}); c.step(kUndefinedShift);               // rcr al, 1
    c.prog({0xd2, 0xe0}); c.step(kUndefinedShift);               // shl al, cl
    c.prog({0xd2, 0xc8}); c.step(kUndefinedShift);               // ror al, cl
    c.prog({0xf8});                                              // clc
    c.prog({0xd0, 0xe0}); c.step(kUndefinedShift);               // shl al, 1
    c.prog({0xb3, 0x00});                                        // mov bl, 0
    c.prog({0xd0, 0xe3}); c.step(kUndefinedShift);               // shl bl, 1
    c.prog({0xd0, 0xfb}); c.step(kUndefinedShift);               // sar bl, 1
    c.prog({0x66, 0xb8, 0x00, 0x00, 0xc0, 0x40});                // mov eax, 0x40c00000
    c.prog({0x66, 0xc1, 0xe8, 0x0c}); c.step(kUndefinedShift);   // shr eax, 12
    c.halt();
    c.run(18);
    CHECK(c.h.cpu.halted());
}

// MUL/DIV with defined and undefined flag fields.
TEST(z86_compare_mul_div) {
    Compare c;
    c.prog({0xb8, 0xff, 0xff});                                  // mov ax, 0xffff
    c.prog({0xf6, 0xe1}); c.step(kUndefinedMul);                 // mul cl (cl = 0)
    c.prog({0xb8, 0x03, 0x00});                                  // mov ax, 3
    c.prog({0xb3, 0x07});                                        // mov bl, 7
    c.prog({0xf6, 0xef}); c.step(kUndefinedDiv);                 // idiv bl
    c.prog({0xb8, 0xf9, 0xff});                                  // mov ax, -7
    c.prog({0xf6, 0xef}); c.step(kUndefinedDiv);                 // idiv bl
    c.prog({0x66, 0xb8, 0x00, 0x00, 0x01, 0x00});                // mov eax, 0x10000
    c.prog({0x66, 0xf7, 0xe1}); c.step(kUndefinedMul);           // mul ecx (ecx = 0)
    c.prog({0xb8, 0x64, 0x00});                                  // mov ax, 100
    c.prog({0xf6, 0xe3}); c.step(kUndefinedMul);                 // mul bl
    c.halt();
    c.run(14);
    CHECK(c.h.cpu.halted());
    CHECK_EQ(c.h.r16(0), 700u);  // 100 * 7
}

// Memory addressing modes and stack operations, both directions.
TEST(z86_compare_memory_stack) {
    Compare c;
    c.prog({0xbb, 0x00, 0x20});                                  // mov bx, 0x2000
    c.prog({0xbe, 0x04, 0x00});                                  // mov si, 4
    c.prog({0xc7, 0x07, 0x34, 0x12});                            // mov word [bx], 0x1234
    c.prog({0x8b, 0x40, 0xf8});                                  // mov ax, [bx+si-4]
    c.prog({0x89, 0x48, 0x02});                                  // mov [bx+si+2], cx
    c.prog({0x8a, 0x1f});                                        // mov bl, [bx]
    c.prog({0xb8, 0xbb, 0xaa});                                  // mov ax, 0xaabb
    c.prog({0x50});                                              // push ax
    c.prog({0x53});                                              // push bx
    c.prog({0x5b});                                              // pop bx
    c.prog({0x58});                                              // pop ax
    c.prog({0x9c});                                              // pushf
    c.prog({0x9d});                                              // popf
    c.prog({0x60});                                              // pusha
    c.prog({0x61});                                              // popa
    c.halt();
    c.run(18);
    CHECK(c.h.cpu.halted());
    CHECK_EQ(c.h.r16(0), 0xaabbu);
    CHECK_EQ(c.h.r16(3), 0x2034u);
}

// String operations with REP/REPE/REPNE and both direction flags.
TEST(z86_compare_strings) {
    Compare c;
    for (int i = 0; i < 8; ++i) c.wr8(0x3000 + u32(i), u8(0x11 * (i + 1)));
    c.prog({0xbe, 0x00, 0x30});                                  // mov si, 0x3000
    c.prog({0xbf, 0x00, 0x40});                                  // mov di, 0x4000
    c.prog({0xb9, 0x04, 0x00});                                  // mov cx, 4
    c.prog({0xfc});                                              // cld
    c.prog({0xf3, 0xa4});                                        // rep movsb
    c.prog({0xb0, 0x77});                                        // mov al, 0x77
    c.prog({0xb9, 0x03, 0x00});                                  // mov cx, 3
    c.prog({0xf3, 0xaa});                                        // rep stosb
    c.prog({0xbe, 0x00, 0x40});                                  // mov si, 0x4000
    c.prog({0xbf, 0x00, 0x30});                                  // mov di, 0x3000
    c.prog({0xb9, 0x02, 0x00});                                  // mov cx, 2
    c.prog({0xf3, 0xa6});                                        // repe cmpsb
    c.prog({0xfd});                                              // std
    c.prog({0xb9, 0x02, 0x00});                                  // mov cx, 2
    c.prog({0xf3, 0xae});                                        // repe scasb
    c.prog({0xfc});                                              // cld
    c.prog({0xad});                                              // lodsw
    c.halt();
    c.run(20);
    CHECK(c.h.cpu.halted());
    CHECK_EQ(c.h.r16(0), 0x4433u);  // lodsw from 0x3002
}

// Control flow: JCXZ taken/not-taken, JE, CALL/RET round trip.
TEST(z86_compare_control_flow) {
    Compare c;
    c.prog({0x31, 0xdb});                    // xor bx, bx
    c.prog({0xb9, 0x02, 0x00});              // mov cx, 2
    c.prog({0xe3, 0x06});                    // jcxz +6 -> 100d (not taken)
    c.prog({0x49});                          // 1007: dec cx -> 1
    c.prog({0xe3, 0x02});                    // jcxz +2 -> 100c (not taken)
    c.prog({0x49});                          // 100a: dec cx -> 0
    c.prog({0xe3, 0x02});                    // 100b: jcxz +2 -> 100f (taken)
    c.prog({0x43, 0x43});                    // 100d/100e: skipped inc bx
    c.prog({0xb8, 0x05, 0x00});              // 100f: mov ax, 5
    c.prog({0x3d, 0x05, 0x00});              // cmp ax, 5
    c.prog({0x74, 0x02});                    // je +2 -> 1019
    c.prog({0x43, 0x43});                    // skipped inc bx
    c.prog({0xe8, 0x03, 0x00});              // call +3 (ret addr 101c)
    c.prog({0xeb, 0x03});                    // 101c: jmp +3 -> 1021
    c.prog({0x90});                          // 101e: pad
    c.prog({0x4b});                          // 101f: dec bx (callee)
    c.prog({0xc3});                          // ret
    c.halt();                                 // 1021
    c.run(22);
    CHECK(c.h.cpu.halted());
    CHECK_EQ(c.h.r16(3), 0xffffu);  // only the callee's dec bx
    CHECK_EQ(c.h.r16(1), 0u);       // cx drained
}

// Software INT through the IVT with a real handler and IRET back.
TEST(z86_compare_int_iret) {
    Compare c;
    const u32 handler = 0x5000;
    c.wr16(0x84, u16(handler));            // vector 21h: ip
    c.wr16(0x86, 0x0000);                  // vector 21h: cs
    c.wr8(handler, 0xb0);                  // mov al, 0x5a
    c.wr8(handler + 1, 0x5a);
    c.wr8(handler + 2, 0xcf);              // iret
    c.prog({0xcd, 0x21});                        // int 0x21
    c.prog({0x9c});                              // pushf
    c.prog({0xcd, 0x21});                        // int 0x21
    c.prog({0x9d});                              // popf
    c.halt();
    c.run(12);  // 5 program steps + 2 handler steps per INT
    CHECK(c.h.cpu.halted());
    CHECK_EQ(c.h.r8(0), 0x5au);
}

// Segment register loads, segment-override and xlat.
TEST(z86_compare_segments_xlat) {
    Compare c;
    c.wr8(0x10004, 0x77);
    c.wr8(0x10015, 0x33);
    c.prog({0xb8, 0x00, 0x10});                                  // mov ax, 0x1000
    c.prog({0x8e, 0xd8});                                        // mov ds, ax
    c.prog({0xbb, 0x04, 0x00});                                  // mov bx, 4
    c.prog({0xb0, 0x11});                                        // mov al, 0x11
    c.prog({0xd7});                                              // xlatb: [ds:bx+al] -> 33h
    c.prog({0xb8, 0x00, 0x10});                                  // mov ax, 0x1000 (xlatb clobbered al)
    c.prog({0x8e, 0xc0});                                        // mov es, ax
    c.prog({0x26, 0x8a, 0x07});                                  // mov al, [es:bx]
    c.halt();
    c.run(14);
    CHECK(c.h.cpu.halted());
    CHECK_EQ(c.h.r8(0), 0x77u);   // [es:bx]
    CHECK_EQ(c.h.r8(3), 4u);      // xlatb leaves bx alone
}

// Bit operations, BSF/BSR, SETCC and CMOVcc (i686 instruction set).
TEST(z86_compare_bits_setcc_cmov) {
    Compare c;
    c.prog({0xbb, 0xf0, 0x00});                                  // mov bx, 0xf0
    c.prog({0xba, 0x04, 0x00});                                  // mov dx, 4
    c.prog({0x66, 0x0f, 0xa3, 0xd3}); c.step(kUndefinedBit);     // bt ebx, edx
    c.prog({0x66, 0x0f, 0xab, 0xd3}); c.step(kUndefinedBit);     // bts ebx, edx
    c.prog({0x66, 0x0f, 0xb3, 0xd0}); c.step(kUndefinedBit);     // btr eax, edx
    c.prog({0x0f, 0xbc, 0xc3});                                  // bsf ax, bx
    c.prog({0x0f, 0xbd, 0xcb});                                  // bsr cx, bx
    c.prog({0x31, 0xc0});                                        // xor ax, ax
    c.prog({0x83, 0xfb, 0x10});                                  // cmp bx, 0x10
    c.prog({0x0f, 0x92, 0xc0});                                  // setb al
    c.prog({0x0f, 0x94, 0xc4});                                  // sete ah
    c.prog({0xb8, 0x11, 0x11});                                  // mov ax, 0x1111
    c.prog({0x31, 0xd2});                                        // xor dx, dx
    c.prog({0x0f, 0x44, 0xd0});                                  // cmove dx, ax
    c.prog({0x83, 0xfb, 0xf0});                                  // cmp bx, -0x10
    c.prog({0x0f, 0x45, 0xd0});                                  // cmovne dx, ax
    c.prog({0x66, 0x0f, 0xc8});                                  // bswap eax
    c.halt();
    c.run(20);
    CHECK(c.h.cpu.halted());
    CHECK_EQ(c.h.r16(2), 0x1111u);   // dx: cmovne taken
    CHECK_EQ(c.h.r(0), 0x11110000u); // eax bswapped
}

// SHLD/SHRD and XADD (0F double-byte group).
TEST(z86_compare_shld_shrd_xadd) {
    Compare c;
    c.prog({0xb8, 0x34, 0x12});                                  // mov ax, 0x1234
    c.prog({0xbb, 0x78, 0x56});                                  // mov bx, 0x5678
    c.prog({0xb9, 0x04, 0x00});                                  // mov cx, 4
    c.prog({0x0f, 0xa4, 0xd8, 0x00});                            // shld ax, bx, 0
    c.prog({0x0f, 0xa5, 0xd8}); c.step(kUndefinedShift);         // shld ax, bx, cl
    c.prog({0x0f, 0xad, 0xd8}); c.step(kUndefinedShift);         // shrd ax, bx, cl
    c.prog({0xba, 0x02, 0x00});                                  // mov dx, 2
    c.prog({0xbf, 0x00, 0x60});                                  // mov di, 0x6000
    c.prog({0xc7, 0x05, 0x99, 0x99});                            // mov word [di], 0x9999
    c.prog({0x0f, 0xc1, 0x15});                                  // xadd [di], dx
    c.halt();
    c.run(14);
    CHECK(c.h.cpu.halted());
    CHECK_EQ(c.h.r16(2), 0x9999u);   // dx: old memory value
    CHECK_EQ(c.h.bus.read16(0x6000), 0x999bu);
}

// The z86 core's 16-byte writeback bursts must land on the stored byte
// lanes.  The software model originally sampled the bus write data after
// the clock edge that increments the EBL beat counter, pairing beat N's
// address with beat N+1's data: every 16-byte writeback shifted one dword
// low, which corrupted the Award boot's shadow copies.  A store above the
// 1 MiB uncached mask takes the fill-buffer write-back path even in this
// (uncached-low) test build, so the regression is exercised here: both
// cores run the same store + WBINVD and the two bus images must agree.
TEST(z86_writeback_beat_lanes) {
    CpuHarness h;
    h.reset_real();
    Bus bus_z{4 * megabyte};
    Z86Cpu z86{bus_z, 32};
    std::memcpy(bus_z.ram_data(), h.bus.ram_data(), h.bus.ram_size());

    // Guest at cs=0x07c0 (linear 0x7c00), data segment 0x2000:
    //   mov ax,0x2000 / mov ds,ax / mov ax,0x1234 / mov [6],ax / wbinvd / hlt
    // The store targets linear 0x20006 - the high dword of its qword, the
    // exact lane layout that used to come out one dword low.
    const u32 code_lin = 0x7c00;
    const std::initializer_list<u8> prog = {
        0xb8, 0x00, 0x20,       // mov ax, 0x2000
        0x8e, 0xd8,             // mov ds, ax
        0xb8, 0x34, 0x12,       // mov ax, 0x1234
        0xa3, 0x06, 0x00,       // mov [0x0006], ax  -> linear 0x20006
        0x0f, 0x09,             // wbinvd (flush the dirty line to the bus)
        0xf4,                   // hlt
    };
    for (std::size_t i = 0; i < prog.size(); ++i) {
        h.bus.write8(code_lin + u32(i), *(prog.begin() + i));
        bus_z.write8(code_lin + u32(i), *(prog.begin() + i));
    }

    auto& s = h.state();
    s.seg[unsigned(SegReg::cs)] = Segment{0x07c0, 0x07c00u, 0xffff, 0x9b, 0, true};
    s.seg[unsigned(SegReg::ds)] = Segment{0x2000, 0x20000u, 0xffff, 0x93, 0, true};
    s.eip = 0;
    h.cpu.flush_tlb();

    z86sim::InitState init;
    init.eip = 0;
    init.eflags = 2;
    init.cr0 = 0x60000010;
    init.gpr[4] = 0x0100;                    // sp
    init.seg[1] = 0x07c0;                    // cs
    init.seg[2] = 0x0000;                    // ss
    init.seg[3] = 0x2000;                    // ds
    z86.reset();
    z86.load_context(init);

    // Interpreter: step to the halt.  RTL: continuous until it stops retiring.
    while (!h.cpu.halted() && !h.state().shutdown) h.cpu.step();
    CHECK(h.cpu.halted());
    u32 pc = 0;
    for (int i = 0; i < 64; ++i) {
        z86.step_continuous(pc, 200000);
        const auto c = z86.context();
        if (c.halted) break;
    }

    CHECK_EQ(bus_z.read16(0x20006), u16(0x1234));   // the exact byte lanes
    CHECK_EQ(h.bus.read16(0x20006), u16(0x1234));
    // The full images must agree: the wbinvd pushed the whole dirty line out.
    CHECK_EQ(std::memcmp(h.bus.ram_data(), bus_z.ram_data(), h.bus.ram_size()), 0);
}

#endif  // OLDBOX_WITH_Z86
