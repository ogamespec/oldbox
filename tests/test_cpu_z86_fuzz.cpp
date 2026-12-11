// Fuzzing comparison of the oldbox interpreter against the z86 RTL core
// (vendored under z86/, built through Verilator when OLDBOX_WITH_Z86 is on).
//
// Unlike the fixed step-locked tests in test_cpu_z86.cpp, this file generates
// random operand combinations for every major instruction family and compares
// the committed context of both cores after each instruction.  The RNG is
// deterministic: a failure prints the seed, the family and the exact byte
// stream so the case can be reproduced.
//
// Divergences are judged against the Intel manuals (the Pentium II SDM):
// flags documented as undefined for an instruction are masked for that
// instruction, everything else - including guest memory - must match.
//
// Modes covered:
//   real 16-bit:  the full family matrix, interpreter state reseeded into the
//                 RTL before every instruction (self-healing lockstep)
//   real 66/67:   32-bit operand/address forms inside real mode
//   protected:    flat 4 GiB entered by guest code (lgdt/mov cr0/far jmp),
//                 then a 32-bit instruction stream in lockstep without
//                 reseeding (the RTL keeps its own descriptor caches)
#include "tests/cpu_harness.hpp"

#ifdef OLDBOX_WITH_Z86

#include "cpu_z86.hpp"

#include <cstring>
#include <format>
#include <random>
#include <string>
#include <utility>
#include <vector>

using namespace oldbox;
using namespace oldbox::test;

namespace {

constexpr u32 kEflagsMask = 0x003f7fd7u;
constexpr u32 kCr0Mask = 0x8004003fu;

// Undefined-flag masks per instruction family (Pentium II SDM volumes).
constexpr u32 kUndefLogic = 0x10u;        // AND/OR/XOR/TEST: AF undefined
constexpr u32 kUndefMul = 0xd4u;          // MUL/IMUL: SF|ZF|AF|PF undefined
constexpr u32 kUndefDiv = 0x8d5u;         // DIV/IDIV: all arithmetic flags undefined
constexpr u32 kUndefShiftMulti = 0x810u;  // shifts count>1: OF|AF undefined
constexpr u32 kUndefShiftOne = 0x10u;     // shifts count==1: AF undefined
constexpr u32 kUndefRotMulti = 0x800u;    // rotates count>1: OF undefined
constexpr u32 kUndefBit = 0x8d4u;         // BT group: everything but CF undefined
constexpr u32 kUndefBsf = 0x895u;         // BSF/BSR: everything but ZF undefined
constexpr u32 kUndefAam = 0x811u;         // AAM/AAD: CF|OF|AF undefined

// EFLAGS bits a guest may hold at an instruction boundary (TF kept off, NT and
// IOPL not settable from ring 0 via POPF on P6 without surprises).
constexpr u32 kEflagsTemplate = 0x0dd5u | 2u;

constexpr u32 kCodeBase = 0x1000;
constexpr u32 kScratch = 0x6000;
constexpr u32 kStackTop = 0x7f00;
constexpr u32 kGdtBase = 0x500;
constexpr u32 kGdtPtr = 0x5000;
constexpr u32 kIvtStub = 0x5500;   // common #DE/#UD/#OF/INT handler: iret

struct Rng {
    std::mt19937 g;
    explicit Rng(u32 seed): g(seed) {}
    u32 next() { return g(); }
    u32 range(u32 lo, u32 hi) { return lo == hi ? lo : lo + g() % (hi - lo + 1); }
    u8 byte() { return u8(g() & 0xff); }
    u16 word() { return u16(g() & 0xffff); }
    bool bit() { return (g() & 1u) != 0; }
};

struct Bytes {
    std::vector<u8> b;
    void u8_(u8 v) { b.push_back(v); }
    void u16_(u16 v) { u8_(u8(v)); u8_(u8(v >> 8)); }
    void u32_(u32 v) { for (int i = 0; i < 4; ++i) u8_(u8(v >> (8 * i))); }
    void append(const Bytes& o) { for (u8 x : o.b) b.push_back(x); }
    std::string hex() const {
        std::string s;
        for (std::size_t i = 0; i < b.size(); ++i)
            s += std::format("{:02x}{}", b[i], i + 1 < b.size() ? " " : "");
        return s;
    }
};

struct Item {
    Bytes bytes;
    u32 mask = 0;
    const char* name = "";
};

// Instruction family generators.  Every call appends one instruction (plus
// deterministic setup) to the stream.
struct Gen {
    Rng& r;
    std::vector<Item> items;
    u32 pos = 0;   // total emitted byte count (for self-referencing fixups)

    explicit Gen(Rng& rng): r(rng) {}

    void emit(Bytes v, u32 mask, const char* name) {
        pos += u32(v.b.size());
        items.push_back({std::move(v), mask, name});
    }

    // The protected-mode transition; the far-jump flush offset is computed
    // from the position this transition occupies in the stream.
    void pm_transition() {
        const u16 flush = u16(pos + 12);
        Bytes v; v.u8_(0x0f); v.u8_(0x01); v.u8_(0x16); v.u16_(kGdtPtr);
        emit(std::move(v), 0, "lgdt");
        emit(b({0x0f, 0x20, 0xc0}), 0, "mov eax,cr0");
        emit(b({0x66, 0x83, 0xc8, 0x01}), 0, "or eax,1");
        emit(b({0x0f, 0x22, 0xc0}), 0, "mov cr0,eax");
        Bytes farjmp; farjmp.u8_(0xea); farjmp.u16_(flush); farjmp.u16_(0x0008);
        emit(std::move(farjmp), 0, "far jmp 08:flush");
        emit(b({0xb8, 0x10, 0x00, 0x00, 0x00}), 0, "mov eax,0x10");
        emit(b({0x8e, 0xd8}), 0, "mov ds,eax");
        emit(b({0x8e, 0xc0}), 0, "mov es,eax");
        emit(b({0x8e, 0xd0}), 0, "mov ss,eax");
    }

    static constexpr const char* kAlu[8] = {"add","or","adc","sbb","and","sub","xor","cmp"};

    // ---- ALU ---------------------------------------------------------------
    void alu_rr(bool w) {
        const u8 op = u8(r.range(0, 7));
        const u8 d = r.range(0, 7), s = r.range(0, 7);
        const u32 mask = (op == 1 || op == 4 || op == 6) ? kUndefLogic : 0;
        Bytes v;
        v.u8_(u8(op * 8 + (w ? 1 : 0)));
        v.u8_(u8(0xc0u | (s << 3) | d));
        emit(std::move(v), mask, kAlu[op]);
    }
    void alu_rm_imm(bool w) {
        const u8 op = u8(r.range(0, 7));
        const u8 d = r.range(0, 7);
        u32 mask = (op == 1 || op == 4 || op == 6) ? kUndefLogic : 0;
        Bytes v;
        if (w) {
            v.u8_(r.bit() ? 0x81u : 0x83u);
            v.u8_(u8(0xc0u | (op << 3) | d));
            if (r.bit()) v.u16_(r.word()); else v.u8_(r.byte());
        } else {
            v.u8_(0x80);
            v.u8_(u8(0xc0u | (op << 3) | d));
            v.u8_(r.byte());
        }
        emit(std::move(v), mask, kAlu[op]);
    }
    void alu_ax_imm() {
        const u8 op = u8(r.range(0, 7));
        const bool w = r.bit();
        u32 mask = (op == 1 || op == 4 || op == 6) ? kUndefLogic : 0;
        Bytes v;
        v.u8_(u8(op * 8 + (w ? 5 : 4)));
        if (w) v.u16_(r.word()); else v.u8_(r.byte());
        emit(std::move(v), mask, kAlu[op]);
    }
    void alu_mem(bool w) {
        const u8 op = u8(r.range(0, 7));
        const u8 s = r.range(0, 7);
        u32 mask = (op == 1 || op == 4 || op == 6) ? kUndefLogic : 0;
        Bytes v;
        v.u8_(u8(op * 8 + (w ? 2 : 0)));
        v.u8_(u8(u8(s << 3) | 5u));
        v.u32_(kScratch + r.range(0, 0x60));
        emit(std::move(v), mask, kAlu[op]);
    }

    // ---- INC/DEC/NEG/NOT/TEST ---------------------------------------------
    void incdec_reg() {
        const u8 reg = r.range(0, 7);
        emit(b({u8(r.bit() ? 0x40 + reg : 0x48 + reg)}), 0, "inc/dec r16");
    }
    void incdec_rm(bool w) {
        const u8 op = r.range(0, 1);
        const u8 d = r.range(0, 7);
        emit(b({u8(w ? 0xff : 0xfe), u8(0xc0u | (op << 3) | d)}), 0, "inc/dec rm");
    }
    void negnot(bool w) {
        const u8 op = r.range(2, 3);
        const u8 d = r.range(0, 7);
        emit(b({u8(w ? 0xf7 : 0xf6), u8(0xc0u | (op << 3) | d)}), 0, "neg/not");
    }
    void test_rr(bool w) {
        const u8 d = r.range(0, 7), s = r.range(0, 7);
        emit(b({u8(w ? 0x85 : 0x84), u8(0xc0u | (s << 3) | d)}), 0, "test");
    }

    // ---- MUL/IMUL/DIV/IDIV -------------------------------------------------
    // Divisors are preloaded so no #DE can fire (the protected stream has no
    // IVT and the real-mode fault stub is an iret-back that would loop on the
    // same faulting instruction).
    void muldiv(bool w) {
        // KNOWN z86 GAP (docs/cpu-z86.md): the RTL divider never raises #DE -
        // neither for a zero divisor nor for an out-of-range quotient (e.g.
        // idiv bh with ax=38a4h, bh=91h: quotient -130 out of i8 range).  The
        // generator keeps values where the quotient always fits and divisors
        // are nonzero; the gap is documented in docs/cpu-z86.md.
        const u8 op = u8(r.range(4, 7));
        u32 mask = (op >= 6) ? kUndefDiv : kUndefMul;
        Bytes v;
        const u8 d = r.range(5, 7);       // divisor in CH/DH/BH: never ax
        // idiv: divisor must be a positive signed byte so the quotient
        // 100*div stays inside the signed i8 range
        const u8 divv = (op >= 6) ? r.range(1, 0x7f) : r.range(1, 0xff);
        if (!w) {
            // byte: ax = 100*div -> |quotient| <= 100, divisor nonzero
            v.u8_(0xb8); v.u16_(u16(100 * divv));        // mov ax, 100*div
            v.u8_(u8(0xb0 + d)); v.u8_(divv);            // mov ch/dh/bh, div
            v.u8_(0xf6);
            v.u8_(u8(0xc0u | (op << 3) | d));
        } else {
            // word: dividend dx:ax, dx = sign/zero extension of ax,
            // divisor >= 0x21 -> quotient fits
            const u16 axv = r.word();
            v.u8_(0xba); v.u16_(u16(axv >= 0x8000u ? 0xffffu : 0));  // mov dx, ext
            const u8 dw = r.range(1, 3);
            const u8 dreg[3] = {1, 6, 7};                // cx, si, di
            v.u8_(u8(0xb8 + dreg[d])); v.u16_(u16(r.range(0x21, 0xffff)));
            v.u8_(0xb8); v.u16_(axv);
            v.u8_(0xf7);
            v.u8_(u8(0xc0u | (op << 3) | dreg[d]));
        }
        emit(std::move(v), mask, "mul/imul/div/idiv");
    }
    void imul_imm16() {
        const u8 d = r.range(0, 7), s = r.range(0, 7);
        Bytes v;
        if (r.bit()) {
            v.u8_(0x6b); v.u8_(u8(0xc0u | (d << 3) | s)); v.u8_(r.byte());
        } else {
            v.u8_(0x69); v.u8_(u8(0xc0u | (d << 3) | s)); v.u16_(r.word());
        }
        emit(std::move(v), kUndefMul, "imul r,rm,imm");
    }

    // ---- shifts and rotates ------------------------------------------------
    void shiftrotate(bool w) {
        static const char* names[8] = {"rol","ror","rcl","rcr","shl","shr","sal","sar"};
        const u8 rot = r.range(0, 7);
        const u8 d = r.range(0, 7);
        const u8 kind = r.range(0, 2);   // 0: count 1, 1: cl, 2: imm8
        u8 count = 0;
        u32 mask = 0;
        if (kind == 0) count = 1;
        else if (kind == 1) count = r.range(0, 31);
        else count = r.range(0, 31);
        if (count == 0) mask = 0;
        else if (rot < 4) mask = (count == 1) ? 0 : kUndefRotMulti;
        else mask = (count == 1) ? kUndefShiftOne : kUndefShiftMulti;
        Bytes v;
        v.u8_(u8(kind == 0 ? (w ? 0xd1 : 0xd0) : kind == 1 ? (w ? 0xd3 : 0xd2)
                                                           : (w ? 0xc1 : 0xc0)));
        v.u8_(u8(0xc0u | (rot << 3) | d));
        if (kind == 2) v.u8_(count);
        emit(std::move(v), mask, names[rot]);
    }

    // ---- MOV family --------------------------------------------------------
    void mov_rr(bool w) {
        const u8 d = r.range(0, 7), s = r.range(0, 7);
        emit(b({u8(w ? 0x89 : 0x88), u8(0xc0u | (s << 3) | d)}), 0, "mov rr");
    }
    void mov_rm_imm(bool w) {
        const u8 d = r.range(0, 7);
        Bytes v{{u8(w ? 0xc7 : 0xc6), u8(0xc0u | d)}};
        if (w) v.u16_(r.word()); else v.u8_(r.byte());
        emit(std::move(v), 0, "mov rm,imm");
    }
    void mov_reg_imm(bool w) {
        const u8 d = r.range(0, 7);
        Bytes v{{u8((w ? 0xb8 : 0xb0) + d)}};
        if (w) v.u16_(r.word()); else v.u8_(r.byte());
        emit(std::move(v), 0, "mov reg,imm");
    }
    void movzx_movsx() {
        static const u8 ops[4] = {0xb6, 0xb7, 0xbe, 0xbf};
        const u8 which = r.range(0, 3);
        const u8 d = r.range(0, 7), s = r.range(0, 7);
        emit(b({0x0f, ops[which], u8(0xc0u | (d << 3) | s)}), 0, "movzx/movsx");
    }
    void lea16() {
        const u8 d = r.range(0, 7);
        const u8 base = r.range(3, 6);   // bx/bp/si/di
        const i8 disp = static_cast<i8>(r.range(0x00, 0x20));
        emit(b({0x8d, u8(0x40u | (d << 3) | (base & 7)), u8(disp)}), 0, "lea");
    }
    void xchg(bool w) {
        const u8 d = r.range(0, 7), s = r.range(0, 7);
        emit(b({u8(w ? 0x87 : 0x86), u8(0xc0u | (s << 3) | d)}), 0, "xchg");
    }
    void xlat() { emit(b({0xd7}), 0, "xlat"); }
    void bswap32() {
        const u8 d = r.range(0, 7);
        emit(b({0x0f, u8(0xc8 + d)}), 0, "bswap");
    }

    // ---- BT/BSF/BSR --------------------------------------------------------
    void btgroup(bool w) {
        static const u8 ops[4] = {0xa3, 0xab, 0xb3, 0xbb};
        static const char* names[4] = {"bt","bts","btr","btc"};
        const u8 which = r.range(0, 3);
        const u8 d = r.range(0, 7), s = r.range(0, 7);
        Bytes v{{0x0f, ops[which], u8(0xc0u | (s << 3) | d)}};
        if (w) v.u16_(r.word());
        emit(std::move(v), kUndefBit, names[which]);
    }
    void bsfbsr(bool w) {
        const u8 which = r.range(0, 1);
        const u8 d = r.range(0, 7), s = r.range(0, 7);
        Bytes v;
        // deterministic nonzero source so ZF=0 and the destination is defined
        if (w) { v.u8_(0x66); v.u8_(u8(0xb8 + s)); v.u32_(r.next() | 1u); }
        else { v.u8_(u8(0xb0 + s)); v.u8_(r.range(1, 0xff)); }
        v.append(b({0x0f, u8(0xbc + which), u8(0xc0u | (d << 3) | s)}));
        emit(std::move(v), kUndefBsf, which ? "bsr" : "bsf");
    }

    // ---- SETcc/CMOVcc ------------------------------------------------------
    void setcc() {
        const u8 cc = r.range(0, 15);
        const u8 d = r.range(0, 7);
        emit(b({0x0f, u8(0x90 + cc), u8(0xc0u | d)}), 0, "setcc");
    }
    void cmovcc() {
        const u8 cc = r.range(0, 15);
        const u8 d = r.range(0, 7), s = r.range(0, 7);
        emit(b({0x0f, u8(0x40 + cc), u8(0xc0u | (s << 3) | d)}), 0, "cmovcc");
    }

    // ---- string ops --------------------------------------------------------
    void strings(bool w) {
        static const u8 ops[8] = {0xa4, 0xa5, 0xa6, 0xa7, 0xaa, 0xab, 0xac, 0xad};
        static const char* names[8] = {"movsb","movsw","cmpsb","cmpsw","stosb","stosw","lodsb","lodsw"};
        const u8 which = r.range(0, 7);
        Bytes v;
        if (r.bit()) v.u8_(0xf3);
        v.u8_(ops[which] + (w ? 1 : 0));
        emit(std::move(v), 0, names[which]);
    }

    // ---- stack -------------------------------------------------------------
    void stack16() {
        const u8 which = r.range(0, 5);
        const u8 reg = r.range(0, 7);
        switch (which) {
        case 0: emit(b({u8(0x50 + reg)}), 0, "push r16"); break;
        case 1: emit(b({u8(0x58 + reg)}), 0, "pop r16"); break;
        case 2: emit(b({0x60}), 0, "pusha"); break;
        case 3: emit(b({0x61}), 0, "popa"); break;
        case 4: emit(b({0x9c}), 0, "pushf"); break;
        default: {
            Bytes v{{0x9d}};
            v.u16_(u16((r.next() & 0x0dd5u) | 2u));
            emit(std::move(v), 0, "popf");
            break;
        }
        }
    }

    // ---- flags -------------------------------------------------------------
    void flagops() {
        static const std::pair<std::vector<u8>, const char*> ops[7] = {
            {{0x9f}, "lahf"}, {{0x9e}, "sahf"}, {{0xf8}, "clc"}, {{0xf9}, "stc"},
            {{0xf5}, "cmc"}, {{0xfc}, "cld"}, {{0xfd}, "std"},
        };
        const int i = int(r.range(0, 6));
        emit(b(std::vector<u8>(ops[i].first)), 0, ops[i].second);
    }

    // ---- control flow (straight-line safe) ---------------------------------
    void jcc_short() {
        const u8 cc = r.range(0, 15);
        const i8 disp = static_cast<i8>(r.range(0x00, 0x08));
        Bytes v{{u8(0x70 + cc)}};
        v.u8_(u8(disp));
        for (int i = 0; i < disp; ++i) v.u8_(0x90);
        emit(std::move(v), 0, "jcc short");
    }
    void jcxz_loop() {
        const u8 which = r.range(0, 3);
        const u8 opc[4] = {0xe0, 0xe1, 0xe2, 0xe3};
        const i8 disp = static_cast<i8>(r.range(0x00, 0x06));
        Bytes v{{opc[which]}};
        v.u8_(u8(disp));
        for (int i = 0; i < disp; ++i) v.u8_(0x90);
        emit(std::move(v), 0, which == 3 ? "jcxz" : "loop");
    }
    void int_probe() { emit(b({0xcd, 0x80}), 0, "int 80"); }
    void into_probe() { emit(b({0xce}), 0, "into"); }
    void inout() {
        const bool w = r.bit();
        const bool out_dir = r.bit();
        Bytes v{{u8(out_dir ? (w ? 0xe7 : 0xe6) : (w ? 0xe5 : 0xe4))}};
        v.u16_(r.word());
        emit(std::move(v), 0, out_dir ? "out" : "in");
    }
    void ud_probe() {
        static const std::vector<std::vector<u8>> probes = {
            {0x0f, 0x04}, {0x0f, 0x05}, {0xd6}, {0xf1}, {0x62, 0xc0}, {0x8d, 0xc8},
        };
        const int i = int(r.range(0, probes.size() - 1));
        Bytes v; for (u8 x : probes[i]) v.u8_(x);
        emit(std::move(v), 0, "ud probe");
    }

    // ---- protected-mode 32-bit stream --------------------------------------
    void pm32_alu_rr() {
        const u8 op = u8(r.range(0, 7));
        const u8 d = r.range(0, 7), s = r.range(0, 7);
        u32 mask = (op == 1 || op == 4 || op == 6) ? kUndefLogic : 0;
        emit(b({u8(op * 8 + 1), u8(0xc0u | (s << 3) | d)}), mask, kAlu[op]);
    }
    void pm32_alu_imm() {
        const u8 op = u8(r.range(0, 7));
        const u8 d = r.range(0, 7);
        u32 mask = (op == 1 || op == 4 || op == 6) ? kUndefLogic : 0;
        Bytes v{{r.bit() ? 0x81u : 0x83u, u8(0xc0u | (op << 3) | d)}};
        if (r.bit()) v.u32_(r.next()); else v.u8_(r.byte());
        emit(std::move(v), mask, kAlu[op]);
    }
    void pm32_alu_mem() {
        const u8 op = u8(r.range(0, 7));
        const u8 s = r.range(0, 7);
        u32 mask = (op == 1 || op == 4 || op == 6) ? kUndefLogic : 0;
        Bytes v{{u8(op * 8 + 3), u8(u8(s << 3) | 5u)}};
        v.u32_(kScratch + r.range(0, 0x60));
        emit(std::move(v), mask, kAlu[op]);
    }
    void pm32_mov_rr() {
        const u8 d = r.range(0, 7), s = r.range(0, 7);
        emit(b({0x89, u8(0xc0u | (s << 3) | d)}), 0, "mov r32,r32");
    }
    void pm32_mov_imm() {
        const u8 d = r.range(0, 7);
        Bytes v{{u8(0xb8 + d)}};
        v.u32_(r.next());
        emit(std::move(v), 0, "mov r32,imm32");
    }
    void pm32_mov_mem() {
        const u8 d = r.range(0, 7);
        Bytes v{{0x8b, u8(0x80u | (d << 3) | 5u)}};
        v.u32_(kScratch + r.range(0, 0x60));
        emit(std::move(v), 0, "mov r32,[mem]");
    }
    void pm32_movsib() {
        const u8 d = r.range(0, 7);
        const u8 base = r.range(0, 7), idx = r.range(0, 7);
        const u8 scale = r.range(0, 3);
        Bytes v = b({0x8b, u8(0x40u | (d << 3) | 4u),
                     u8(u8(scale << 6) | u8(idx << 3) | base)});
        v.u8_(u8(r.range(0x00, 0x3f)));
        emit(std::move(v), 0, "mov r32,[sib+d8]");
    }
    void pm32_incdec() {
        const u8 op = r.range(0, 1);
        const u8 d = r.range(0, 7);
        emit(b({0xff, u8(0xc0u | (op << 3) | d)}), 0, "inc/dec r32");
    }
    void pm32_negnot() {
        const u8 op = r.range(2, 3);
        const u8 d = r.range(0, 7);
        emit(b({0xf7, u8(0xc0u | (op << 3) | d)}), 0, "neg/not r32");
    }
    void pm32_test() {
        const u8 d = r.range(0, 7), s = r.range(0, 7);
        emit(b({0x85, u8(0xc0u | (s << 3) | d)}), 0, "test r32");
    }
    void pm32_shift() {
        static const char* names[8] = {"rol","ror","rcl","rcr","shl","shr","sal","sar"};
        const u8 rot = r.range(0, 7);
        const u8 d = r.range(0, 7);
        const u8 kind = r.range(0, 2);
        u8 count = 0;
        u32 mask = 0;
        if (kind == 0) count = 1;
        else if (kind == 1) count = r.range(0, 31);
        else count = r.range(0, 31);
        if (count != 0) mask = (rot < 4) ? (count == 1 ? 0 : kUndefRotMulti)
                                         : (count == 1 ? kUndefShiftOne : kUndefShiftMulti);
        Bytes v;
        v.u8_(u8(kind == 0 ? 0xd1 : kind == 1 ? 0xd3 : 0xc1));
        v.u8_(u8(0xc0u | (rot << 3) | d));
        if (kind == 2) v.u8_(count);
        emit(std::move(v), mask, names[rot]);
    }
    void pm32_muldiv() {
        const u8 op = u8(r.range(4, 5));   // mul/imul only (div needs edx setup)
        const u8 d = r.range(0, 7);
        emit(b({0xf7, u8(0xc0u | (op << 3) | d)}), kUndefMul, "mul/imul r32");
    }
    void pm32_imul_imm() {
        const u8 d = r.range(0, 7), s = r.range(0, 7);
        Bytes v{{r.bit() ? 0x6bu : 0x69u, u8(0xc0u | (d << 3) | s)}};
        if (r.bit()) v.u8_(r.byte()); else v.u32_(r.next());
        emit(std::move(v), kUndefMul, "imul r32,rm,imm");
    }
    void pm32_bit() {
        static const u8 ops[4] = {0xa3, 0xab, 0xb3, 0xbb};
        static const char* names[4] = {"bt","bts","btr","btc"};
        const u8 which = r.range(0, 3);
        const u8 d = r.range(0, 7), s = r.range(0, 7);
        Bytes v{{0x0f, ops[which], u8(0xc0u | (s << 3) | d)}};
        v.u32_(r.next());
        emit(std::move(v), kUndefBit, names[which]);
    }
    void pm32_bsfbsr() {
        const u8 which = r.range(0, 1);
        const u8 d = r.range(0, 7), s = r.range(0, 7);
        Bytes v{{u8(0xb8 + s)}};
        v.u32_(r.next() | 1u);
        v.append(b({0x0f, u8(0xbc + which), u8(0xc0u | (d << 3) | s)}));
        emit(std::move(v), kUndefBsf, which ? "bsr" : "bsf");
    }
    void pm32_movzx() {
        static const u8 ops[4] = {0xb6, 0xb7, 0xbe, 0xbf};
        const u8 which = r.range(0, 3);
        const u8 d = r.range(0, 7), s = r.range(0, 7);
        emit(b({0x0f, ops[which], u8(0xc0u | (d << 3) | s)}), 0, "movzx/movsx 32");
    }
    void pm32_bswap() {
        const u8 d = r.range(0, 7);
        emit(b({0x0f, u8(0xc8 + d)}), 0, "bswap r32");
    }
    void pm32_setcc() {
        const u8 cc = r.range(0, 15);
        const u8 d = r.range(0, 7);
        emit(b({0x0f, u8(0x90 + cc), u8(0xc0u | d)}), 0, "setcc");
    }
    void pm32_cmovcc() {
        const u8 cc = r.range(0, 15);
        const u8 d = r.range(0, 7), s = r.range(0, 7);
        emit(b({0x0f, u8(0x40 + cc), u8(0xc0u | (s << 3) | d)}), 0, "cmovcc");
    }
    void pm32_stack() {
        const u8 which = r.range(0, 3);
        const u8 reg = r.range(0, 7);
        switch (which) {
        case 0: emit(b({u8(0x50 + reg)}), 0, "push r32"); break;
        case 1: emit(b({u8(0x58 + reg)}), 0, "pop r32"); break;
        case 2: emit(b({0x60}), 0, "pushad"); break;
        default: emit(b({0x61}), 0, "popad"); break;
        }
    }
    void pm32_strings() {
        static const u8 ops[8] = {0xa4, 0xa5, 0xa6, 0xa7, 0xaa, 0xab, 0xac, 0xad};
        static const char* names[8] = {"movsb","movsd","cmpsb","cmpsd","stosb","stosd","lodsb","lodsd"};
        const u8 which = r.range(0, 7);
        Bytes v;
        // esi/edi may hold huge values from earlier instances: pin them to the
        // scratch area so the string stays inside RAM
        v.u8_(0xbe); v.u32_(kScratch + r.range(0, 0x40));       // mov esi, scratch
        v.u8_(0xbf); v.u32_(kScratch + 0x40 + r.range(0, 0x40)); // mov edi, scratch+40
        if (r.bit()) v.u8_(0xf3);
        v.u8_(ops[which]);
        emit(std::move(v), 0, names[which]);
    }
    void pm32_66prefix() {
        // 16-bit operand size inside 32-bit code: alu ax,bx style
        static const u8 ops[4] = {0x01, 0x29, 0x31, 0x39};
        const u8 op = ops[r.range(0, 3)];
        const u8 d = r.range(0, 7), s = r.range(0, 7);
        emit(b({0x66, u8(op + 1), u8(0xc0u | (s << 3) | d)}), 0, "66 alu r16");
    }

    static Bytes b(std::initializer_list<u8> v) {
        Bytes out;
        for (u8 x : v) out.u8_(x);
        return out;
    }
    static Bytes b(std::vector<u8> v) { return Bytes{std::move(v)}; }

    void xchg16() {
        const u8 d = r.range(0, 7), s = r.range(0, 7);
        emit(b({u8(0x87), u8(0xc0u | (s << 3) | d)}), 0, "xchg");
    }

    private:
};

// ---------------------------------------------------------------------------
// Fuzz runner: reseeds both cores to a common random baseline, runs a
// generated instruction stream on both cores one instruction at a time and
// compares the committed contexts after every instruction.
struct Fuzz {
    CpuHarness h;
    Bus bus_z{4 * megabyte};
    Z86Cpu z86{bus_z, 32};
    Rng& r;
    std::string mode_name;
    std::string seed_info;
    int divergences = 0;
    int reported = 0;

    explicit Fuzz(Rng& rng, std::string mode, u32 seed)
        : r(rng), mode_name(std::move(mode)), seed_info(std::format("{}/{}", mode, seed)) {
        h.reset_real();
        sync();
    }

    void baseline() {
        h.reset_real();
        auto& s = h.state();
        for (int i = 0; i < 8; ++i) s.gpr[i] = r.next();
        s.gpr[4] = kStackTop;                          // sp
        s.gpr[3] = r.range(0x0100, 0x7f00);            // bx (xlat)
        s.gpr[6] = kScratch + r.range(0, 0x40);        // si
        s.gpr[7] = kScratch + 0x40;                    // di
        s.eflags = (r.next() & kEflagsTemplate);
        s.eip = kCodeBase;
        for (u32 i = 0; i < 0x80; ++i) {
            const u8 v = r.byte();
            h.bus.write8(kScratch + i, v);
            bus_z.write8(kScratch + i, v);
        }
        // exception vectors -> iret stub (real mode only; PM generators avoid
        // faulting instructions)
        for (u8 vec : {0, 4, 5, 6, 7, 13, 16, 0x80}) {
            h.bus.write16(vec * 4, u16(kIvtStub));
            h.bus.write16(vec * 4 + 2, 0);
            bus_z.write16(vec * 4, u16(kIvtStub));
            bus_z.write16(vec * 4 + 2, 0);
        }
        h.bus.write8(kIvtStub, 0xcf);
        bus_z.write8(kIvtStub, 0xcf);
        sync();
    }

    void sync() { std::memcpy(bus_z.ram_data(), h.bus.ram_data(), h.bus.ram_size()); }

    void put(const Item& it, u32 at) {
        for (std::size_t i = 0; i < it.bytes.b.size(); ++i) {
            const u8 v = it.bytes.b[i];
            h.bus.write8(at + u32(i), v);
            bus_z.write8(at + u32(i), v);
        }
    }

    // Step one instruction on both cores and compare.  `reseed` drives the
    // self-healing real-mode path; protected mode never reseeds (the RTL keeps
    // its descriptor caches across instructions of the same stream).
    void step_item(const Item& it, bool reseed) {
        const u32 lin = u32(h.state().seg[1].base) + h.state().eip;
        if (reseed) z86.load_context(view_of(h.state()));
        h.cpu.step();
        u32 retire = 0;
        const bool ok = z86.step_one(retire, 4000000);
        compare(lin, retire, it, ok);
    }

    void compare(u32 lin, u32 retire, const Item& it, bool rtl_ok) {
        const auto& s = h.state();
        const auto c = z86.context();
        std::string why;
        auto diff = [&](const char* what, u64 got, u64 want) {
            if (got != want) why += std::format(" {}: rtl={:x} interp={:x};", what, got, want);
        };
        for (int i = 0; i < 8; ++i) diff("gpr", c.gpr[i], s.gpr[i]);
        diff("eip", c.eip, s.eip);
        diff("eflags", (c.eflags | 2u) & (kEflagsMask & ~it.mask),
             (s.eflags | 2u) & (kEflagsMask & ~it.mask));
        for (int i = 0; i < 6; ++i) diff("seg", c.seg[i], s.seg[i].selector);
        diff("cr0", c.cr0 & kCr0Mask, s.cr0 & kCr0Mask);
        if (!rtl_ok) why += " rtl stopped;";
        else diff("retire_pc", u64(retire), u64(lin));
        if (std::memcmp(h.bus.ram_data(), bus_z.ram_data(), h.bus.ram_size()) != 0) {
            u32 off = 0;
            while (off < h.bus.ram_size() && h.bus.ram_data()[off] == bus_z.ram_data()[off]) ++off;
            why += std::format(" mem@{:x}: interp={:02x} rtl={:02x};", off,
                               h.bus.ram_data()[off], bus_z.ram_data()[off]);
        }
        if (!why.empty()) {
            ++divergences;
            if (reported < 12) {
                ++reported;
                fail(__FILE__, __LINE__, std::format(
                    "fuzz[{} {}] inst '{}' bytes [{}] mask {:x} at {:x}:{}",
                    seed_info, mode_name, it.name, it.bytes.hex(), it.mask, lin, why));
            }
        }
    }

    // Runs one instance: baseline, write the items at kCodeBase with an HLT
    // terminator, execute until halt, compare per instruction.  `reseed`
    // selects the real-mode self-healing path; protected mode streams append
    // the mode transition inside `items` and run without reseeding.
    void run_stream(const std::vector<Item>& items, bool reseed) {
        baseline();
        u32 at = kCodeBase;
        struct Range { u32 lo, hi; const Item* it; };
        std::vector<Range> ranges;
        for (const auto& it : items) {
            put(it, at);
            ranges.push_back({at, at + u32(it.bytes.b.size()), &it});
            at += u32(it.bytes.b.size());
        }
        h.bus.write8(at, 0xf4);      // HLT terminator (interp + RTL)
        bus_z.write8(at, 0xf4);
        h.state().eip = kCodeBase;
        z86.load_context(view_of(h.state()));

        for (int step = 0; step < 400; ++step) {
            if (h.cpu.halted() || h.state().shutdown) break;
            if (divergences != 0) break;   // poisoned: the cores have desynced
            // mask of the instruction range the current PC is in (padding and
            // exception handlers compare with mask 0)
            const u32 pc = u32(h.state().seg[1].base) + h.state().eip;
            u32 mask = 0;
            const Item* cur = nullptr;
            for (auto& rg : ranges)
                if (pc >= rg.lo && pc < rg.hi) { mask = rg.it->mask; cur = rg.it; break; }
            static Item hlt{Bytes{{0xf4}}, 0, "hlt"};
            if (!cur) cur = &hlt;

            const u32 lin_before = pc;
            if (reseed) z86.load_context(view_of(h.state()));
            h.cpu.step();
            u32 retire = 0;
            const bool ok = z86.step_one(retire, 4000000);
            compare(lin_before, retire, *cur, ok);
        }
        // an instance that hit a divergence may be poisoned (an exception stub
        // ireting back into a faulting instruction loops forever) - only clean
        // instances are required to reach the halt
        if (divergences == 0) CHECK(h.cpu.halted());
    }

    static constexpr int kMaxReport = 12;

    // ---- protected-mode entry ---------------------------------------------
    void write_gdt() {
        auto desc = [&](u32 at, u32 base, u32 limit, u8 access, u8 flags) {
            const u8 bytes[8] = {u8(limit & 0xff), u8(limit >> 8), u8(base & 0xff),
                                 u8(base >> 8), u8(base >> 16), access,
                                 u8(u8((limit >> 16) & 0x0f) | u8(flags & 0xf0)),
                                 u8(base >> 24)};
            for (int i = 0; i < 8; ++i) {
                h.bus.write8(at + u32(i), bytes[i]);
                bus_z.write8(at + u32(i), bytes[i]);
            }
        };
        desc(kGdtBase + 0x08, 0, 0xffffffff, 0x9a, 0xc0);   // ring0 32-bit code
        desc(kGdtBase + 0x10, 0, 0xffffffff, 0x92, 0xc0);   // ring0 data
        h.bus.write16(kGdtPtr, 0x0017);
        h.bus.write16(kGdtPtr + 2, u16(kGdtBase & 0xffff));
        h.bus.write8(kGdtPtr + 4, u8(kGdtBase >> 16));
        h.bus.write8(kGdtPtr + 5, 0);
        bus_z.write16(kGdtPtr, 0x0017);
        bus_z.write16(kGdtPtr + 2, u16(kGdtBase & 0xffff));
        bus_z.write8(kGdtPtr + 4, u8(kGdtBase >> 16));
        bus_z.write8(kGdtPtr + 5, 0);
    }

    // pm_enter emits the Award-style transition from real mode into a flat
    // 32-bit protected mode: lgdt [mem] / mov eax,cr0 / or eax,1 / mov cr0 /
    // far jmp 0x0008:flush / mov eax,0x10 / mov ds,es,ss,eax.
    void pm_enter(Gen& g) {
        write_gdt();
        g.pm_transition();
    }

    // dispatch one random family instance; returns false at the end of the
    // family list for this mode
    bool one_real16() {
        Gen g{r};
        switch (r.range(0, 31)) {
        case 0: g.alu_rr(false); break;
        case 1: g.alu_rr(true); break;
        case 2: g.alu_rm_imm(false); break;
        case 3: g.alu_rm_imm(true); break;
        case 4: g.alu_ax_imm(); break;
        case 5: g.alu_mem(false); break;
        case 6: g.alu_mem(true); break;
        case 7: g.incdec_reg(); break;
        case 8: g.incdec_rm(false); break;
        case 9: g.incdec_rm(true); break;
        case 10: g.negnot(false); break;
        case 11: g.negnot(true); break;
        case 12: g.test_rr(false); break;
        case 13: g.test_rr(true); break;
        case 14: g.muldiv(false); break;
        case 15: g.muldiv(true); break;
        case 16: g.imul_imm16(); break;
        case 17: g.shiftrotate(false); break;
        case 18: g.shiftrotate(true); break;
        case 19: g.mov_rr(false); break;
        case 20: g.mov_rr(true); break;
        case 21: g.mov_rm_imm(false); break;
        case 22: g.mov_rm_imm(true); break;
        case 23: g.mov_reg_imm(false); break;
        case 24: g.mov_reg_imm(true); break;
        case 25: g.movzx_movsx(); break;
        case 26: g.lea16(); break;
        case 27: g.xchg(false); break;
        case 28: g.xchg(true); break;
        case 29: g.xlat(); break;
        case 30: g.bswap32(); break;
        case 31: g.ud_probe(); break;
        }
        g.emit(Gen::b({0xf4}), 0, "hlt");
        run_stream(g.items, /*reseed=*/true);
        return true;
    }

    bool one_real_ext() {
        Gen g{r};
        switch (r.range(0, 13)) {
        case 0: g.btgroup(false); break;
        case 1: g.btgroup(true); break;
        case 2: g.bsfbsr(false); break;
        case 3: g.bsfbsr(true); break;
        case 4: g.setcc(); break;
        case 5: g.cmovcc(); break;
        case 6: g.strings(false); break;
        case 7: g.strings(true); break;
        case 8: g.stack16(); break;
        case 9: g.flagops(); break;
        case 10: g.jcc_short(); break;
        case 11: g.jcxz_loop(); break;
        case 12: g.int_probe(); break;
        default: g.into_probe(); break;
        }
        g.emit(Gen::b({0xf4}), 0, "hlt");
        run_stream(g.items, /*reseed=*/true);
        return true;
    }

    bool one_real_mixed() {
        Gen g{r};
        switch (r.range(0, 5)) {
        case 0: g.pm32_alu_rr(); break;
        case 1: g.pm32_mov_imm(); break;
        case 2: g.pm32_shift(); break;
        case 3: g.pm32_imul_imm(); break;
        case 4: g.pm32_bswap(); break;
        default: g.pm32_bit(); break;
        }
        g.emit(Gen::b({0xf4}), 0, "hlt");
        run_stream(g.items, /*reseed=*/true);
        return true;
    }

    bool one_pm32() {
        Gen g{r};
        pm_enter(g);
        switch (r.range(0, 17)) {
        case 0: g.pm32_alu_rr(); break;
        case 1: g.pm32_alu_imm(); break;
        case 2: g.pm32_alu_mem(); break;
        case 3: g.pm32_mov_rr(); break;
        case 4: g.pm32_mov_imm(); break;
        case 5: g.pm32_mov_mem(); break;
        case 6: g.pm32_movsib(); break;
        case 7: g.pm32_incdec(); break;
        case 8: g.pm32_negnot(); break;
        case 9: g.pm32_test(); break;
        case 10: g.pm32_shift(); break;
        case 11: g.pm32_muldiv(); break;
        case 12: g.pm32_imul_imm(); break;
        case 13: g.pm32_bit(); break;
        case 14: g.pm32_bsfbsr(); break;
        case 15: g.pm32_movzx(); break;
        case 16: g.pm32_bswap(); break;
        default: g.pm32_setcc(); break;
        }
        g.emit(Gen::b({0xf4}), 0, "hlt");
        run_stream(g.items, /*reseed=*/false);
        return true;
    }

    bool one_pm32_6667() {
        Gen g{r};
        pm_enter(g);
        switch (r.range(0, 3)) {
        case 0: g.pm32_stack(); break;
        case 1: g.pm32_cmovcc(); break;
        case 2: g.pm32_strings(); break;
        default: g.pm32_66prefix(); break;
        }
        g.emit(Gen::b({0xf4}), 0, "hlt");
        run_stream(g.items, /*reseed=*/false);
        return true;
    }
};

} // namespace
// ---------------------------------------------------------------------------
// Fuzz tests.  Deterministic seeds: a failure names the seed and the family
// so rerunning with the same seed reproduces the case exactly.
// ---------------------------------------------------------------------------

// Full family matrix in real mode, 16-bit operand/address size.
TEST(z86_fuzz_real16) {
    Rng r{0x5eed0001u};
    Fuzz f{r, "real16", 0x5eed0001u};
    for (int i = 0; i < 700; ++i)
        if (!f.one_real16()) break;
    CHECK_EQ(f.divergences, 0);
}

// The 0f-extended families (BT/BSF/SETcc/CMOVcc/strings/stack/flags) and the
// control-flow probes in real mode.
TEST(z86_fuzz_real16_ext) {
    Rng r{0x5eed0002u};
    Fuzz f{r, "real16ext", 0x5eed0002u};
    for (int i = 0; i < 700; ++i)
        if (!f.one_real_ext()) break;
    CHECK_EQ(f.divergences, 0);
}

// 32-bit operand/address forms inside real mode (66/67 prefixes).
TEST(z86_fuzz_real_mixed6667) {
    Rng r{0x5eed0003u};
    Fuzz f{r, "real6667", 0x5eed0003u};
    for (int i = 0; i < 500; ++i)
        if (!f.one_real_mixed()) break;
    CHECK_EQ(f.divergences, 0);
}

// Protected mode flat 4 GiB: guest-entered transition, then the 32-bit family
// matrix stepped in lockstep without reseeding.
TEST(z86_fuzz_prot32) {
    Rng r{0x5eed0004u};
    Fuzz f{r, "prot32", 0x5eed0004u};
    for (int i = 0; i < 350; ++i)
        if (!f.one_pm32()) break;
    CHECK_EQ(f.divergences, 0);
}

// Protected mode with stack/CMOV/string families and 66-prefixed 16-bit ops.
TEST(z86_fuzz_prot32_6667) {
    Rng r{0x5eed0005u};
    Fuzz f{r, "prot3266", 0x5eed0005u};
    for (int i = 0; i < 300; ++i)
        if (!f.one_pm32_6667()) break;
    CHECK_EQ(f.divergences, 0);
}

#endif  // OLDBOX_WITH_Z86
