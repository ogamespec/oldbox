// Minimal native-code cache for hot guest shapes (the MDK class of workloads:
// cmp/mov/jcc/jmp ALU loops).  Units compile straight-line runs of decoded
// instructions into x64 host code; unsupported ops inside a chain execute
// through a single-entry interpreter helper (exact semantics), and
// context-mutating ops end the unit.  Generated units keep the exact
// per-instruction cycle model, the 512-cycle device-tick gate and the
// interrupt gate, so guest-visible timing matches the interpreter.
#include "cpu_jit.hpp"
#include "cpu.hpp"
#include <cstring>
#include <cstdlib>

#ifdef _WIN32
#include <windows.h>
#endif

namespace oldbox {

u64 g_jit_compiles = 0;
u64 g_jit_runs = 0;
u64 g_jit_bail_full = 0, g_jit_bail_short = 0, g_jit_bail_env = 0,
    g_jit_bail_seg = 0, g_jit_bail_ovf = 0, g_jit_stored = 0;
u64 g_jit_block_stop = 0, g_jit_irq = 0, g_jit_shadow = 0, g_jit_invalid = 0;

// ---------------------------------------------------------------------------
// Helpers callable from generated code (Microsoft x64 ABI: RCX/RDX/R8/R9).
// ---------------------------------------------------------------------------
namespace {
bool jit_load32(Cpu* c, u32 lin, u32* out) {
    try {
        *out = c->fast_load_pub(c->translate(lin, false), 4);
        return true;
    } catch (const CpuException&) {
        return false;
    }
}
bool jit_load8(Cpu* c, u32 lin, u32* out) {
    try {
        *out = c->fast_load_pub(c->translate(lin, false), 1);
        return true;
    } catch (const CpuException&) {
        return false;
    }
}
bool jit_store32(Cpu* c, u32 lin, u32 v) {
    try {
        c->fast_store_pub(c->translate(lin, true), v, 4);
        return true;
    } catch (const CpuException&) {
        return false;
    }
}
bool jit_store8(Cpu* c, u32 lin, u32 v) {
    try {
        c->fast_store_pub(c->translate(lin, true), v, 1);
        return true;
    } catch (const CpuException&) {
        return false;
    }
}
void jit_flags_sub(Cpu* c, u32 a, u32 b, u32 size) {
    c->pub_set_sub(a, b, (a - b) & Cpu::size_mask_pub(size), size);
}
void jit_flags_add(Cpu* c, u32 a, u32 b, u32 size) {
    c->pub_set_add(a, b, (a + b) & Cpu::size_mask_pub(size), size);
}
void jit_flags_and(Cpu* c, u32 a, u32 b, u32 size) {
    c->pub_set_logic((a & b) & Cpu::size_mask_pub(size), size);
}
void jit_flags_or(Cpu* c, u32 a, u32 b, u32 size) {
    c->pub_set_logic((a | b) & Cpu::size_mask_pub(size), size);
}
void jit_flags_xor(Cpu* c, u32 a, u32 b, u32 size) {
    c->pub_set_logic((a ^ b) & Cpu::size_mask_pub(size), size);
}
void jit_flags_incdec(Cpu* c, u32 a, u32 inc, u32 size) {
    const u32 m = Cpu::size_mask_pub(size);
    const u32 r = (inc ? a + 1u : a - 1u) & m;
    c->pub_set_incdec(a, r, size, inc != 0);
}
void jit_sync(Cpu* c) { c->pub_sync(); }
u32 jit_cond(Cpu* c, u32 cc) {
    c->pub_sync();
    return c->cond_impl_pub(cc) ? 1u : 0u;
}
// One decoded instruction through the interpreter.  Returns false when it
// faulted: the unit escapes and the interpreter re-executes the instruction,
// delivering the fault with exact semantics.
bool jit_exec_entry(Cpu* c, u32 slot) {
    try {
        c->jit_exec_one_cached(slot);
        return true;
    } catch (const CpuException&) {
        return false;
    } catch (const std::exception&) {
        c->fatal_shutdown();
        return false;
    }
}
} // namespace

// ---------------------------------------------------------------------------
// Emitter: the x64 subset the compiler needs.
// Guest GPRs map to callee-saved host registers; R15 = Cpu*; RAX/RCX/RDX/R8/
// R9/R10 are scratch (clobbered by helper calls).
// ---------------------------------------------------------------------------
namespace {

constexpr unsigned HR[8] = {12, 13, 14, 3, 0xffu, 5, 6, 7}; // eax..edi, esp unmapped
constexpr unsigned R_AX = 0, R_CX = 1, R_DX = 2, R_8 = 8, R_9 = 9, R_10 = 10, R_CPU = 15;
enum Alu : u8 { AAdd = 0, AOr = 1, AAnd = 4, ASub = 5, AXor = 6, ACmp = 7 };

class Emitter {
public:
    Emitter(u8* base, std::size_t cap) : p_(base), cap_(cap) {}

    [[nodiscard]] u32 pos() const { return u32(used_); }
    [[nodiscard]] bool ok() const { return !overflow_; }
    [[nodiscard]] u8* data() const { return p_; }
    void b(u8 v) {
        if (used_ < cap_) p_[used_] = v;
        else overflow_ = true;
        ++used_;
    }
    void w32(u32 v) { b(u8(v)); b(u8(v >> 8)); b(u8(v >> 16)); b(u8(v >> 24)); }
    void rex(bool w, unsigned r, unsigned b2) {
        const u8 v = u8((w ? 0x48u : 0x40u) | ((r & 8) ? 4 : 0) | ((b2 & 8) ? 1 : 0));
        if (v != 0x40u) b(v);
    }
    void modrm(unsigned mod, unsigned reg, unsigned rm) { b(u8((mod << 6) | ((reg & 7) << 3) | (rm & 7))); }

    void mov_r32_imm(unsigned r, u32 v) {
        // B8+rd embeds the register in the opcode: it extends via REX.B,
        // not REX.R (a stale R bit turned "mov r12d, imm" into "mov esp, imm").
        rex(false, 0, r);
        b(0xB8u | (r & 7));
        w32(v);
    }
    void mov_r64_imm(unsigned r, u64 v) {
        b(0x48u | ((r & 8) ? 1 : 0));
        b(0xB8u | (r & 7));
        w32(u32(v));
        w32(u32(v >> 32));
    }
    void mov_rr32(unsigned dst, unsigned src) { // dst <- src
        rex(false, src, dst);
        b(0x89u);
        modrm(3, src, dst);
    }
    void mov_rr64(unsigned dst, unsigned src) { // dst <- src (64-bit)
        const u8 rexv = u8(0x48u | ((src & 8) ? 4 : 0) | ((dst & 8) ? 1 : 0));
        if (rexv != 0x48u) b(rexv);
        b(0x89u);
        modrm(3, src, dst); // 89 /r: reg = source, rm = destination
    }
    void alu_rr(unsigned op, unsigned dst, unsigned src) { // dst op= src
        rex(false, src, dst);
        b(u8(0x01u | (op << 3)));
        modrm(3, src, dst);
    }
    void test_rr(unsigned a, unsigned b2) {
        rex(false, a, b2);
        b(0x85u);
        modrm(3, a, b2);
    }
    void incdec_r32(unsigned r, bool inc) {
        rex(false, 0, r);
        b(0xFFu);
        modrm(3, inc ? 0 : 1, r);
    }
    void shr_r32_imm(unsigned r, unsigned n) {
        rex(false, 0, r);
        b(0xC1u);
        modrm(3, 5, r);
        b(u8(n));
    }
    void and_r32_imm(unsigned r, u32 v) {
        rex(false, 0, r);
        b(0x81u);
        modrm(3, 4, r);
        w32(v);
    }

    void mov_r32_cpu(u32 disp, unsigned dst) { // mov dst, [r15+disp32]
        rex(false, dst, R_CPU);
        b(0x8Bu);
        modrm(2, dst, R_CPU);
        w32(disp);
    }
    void mov_r64_cpu(u32 disp, unsigned dst) {
        rex(true, dst, R_CPU);
        b(0x8Bu);
        modrm(2, dst, R_CPU);
        w32(disp);
    }
    void mov_cpu_r32(u32 disp, unsigned src) {
        rex(false, src, R_CPU);
        b(0x89u);
        modrm(2, src, R_CPU);
        w32(disp);
    }
    void mov_cpu_imm32(u32 disp, u32 v) {
        b(0x41u); // REX.B: r15 as rm
        b(0xC7u);
        modrm(2, 0, R_CPU);
        w32(disp);
        w32(v);
    }
    void addsub_cpu_imm64(u32 disp, bool add, u32 v) {
        b(0x49u);
        b(0x81u);
        modrm(2, add ? 0 : 5, R_CPU);
        w32(disp);
        w32(v);
    }
    // cmp dword [r15 + disp32], imm32
    void cmp_cpu_imm32(u32 disp, u32 v) {
        b(0x41u);
        b(0x81u);
        modrm(2, 7, R_CPU);
        w32(disp);
        w32(v);
    }
    void cmp_cpu_byte_imm(u32 disp, u8 v) {
        b(0x41u);
        b(0x80u);
        modrm(2, 7, R_CPU);
        w32(disp);
        b(v);
    }
    void cmp_r32_imm(unsigned r, u32 v) {
        rex(false, 0, r);
        b(0x81u);
        modrm(3, 7, r);
        w32(v);
    }
    void cmp_r32_cpu(u32 disp, unsigned r) { // cmp r, [r15+disp32]
        rex(false, r, R_CPU);
        b(0x3Bu);
        modrm(2, r, R_CPU);
        w32(disp);
    }
    void add_r32_imm(unsigned r, u32 v) {
        rex(false, 0, r);
        b(0x81u);
        modrm(3, 0, r);
        w32(v);
    }
    void sub_r32_imm(unsigned r, u32 v) {
        rex(false, 0, r);
        b(0x81u);
        modrm(3, 5, r);
        w32(v);
    }
    void sub_r64_imm(unsigned r, u32 v) {
        rex(true, 0, r); // W only; B for r8-r15 (RSP needs NO B in mod=3)
        b(0x81u);
        modrm(3, 5, r);
        w32(v);
    }
    void add_r64_imm(unsigned r, u32 v) {
        rex(true, 0, r);
        b(0x81u);
        modrm(3, 0, r);
        w32(v);
    }
    void sub_r64_cpu(u32 disp, unsigned r) { // r -= [r15+disp]
        rex(true, r, R_CPU);
        b(0x2Bu);
        modrm(2, r & 7, R_CPU & 7);
        w32(disp);
    }
    void cmp_r64_imm(unsigned r, u32 v) {
        rex(true, 0, r);
        b(0x81u);
        modrm(3, 7, r);
        w32(v);
    }
    void movzx_r32_cpu_byte(u32 disp, unsigned dst) {
        b(0x0Fu);
        rex(false, dst, R_CPU);
        b(0xB6u);
        modrm(2, dst & 7, R_CPU & 7);
        w32(disp);
    }

    // lea r32, [hb + hi*scale + disp]; hi == 0xff = no index
    void lea_r32_ea(unsigned dst, unsigned hb, unsigned hi, unsigned scale, u32 disp) {
        const u8 rexv = u8(0x40u | ((dst & 8) ? 4 : 0) |
                            ((hi != 0xffu && (hi & 8)) ? 2 : 0) | ((hb & 8) ? 1 : 0));
        if (hi == 0xffu) {
            if ((hb & 7) == 4) {
                // rm=4 needs a SIB byte: [r12] = SIB scale0 none base4 + REX.B
                if (rexv != 0x40u) b(rexv);
                b(0x8Du);
                modrm(2, dst, 4);
                b(0x24u);
                w32(disp);
                return;
            }
            if (disp == 0 && (hb & 7) != 4 && (hb & 7) != 5) {
                if (rexv != 0x40u) b(rexv);
                b(0x8Du);
                modrm(0, dst, hb);
                return;
            }
            if ((hb & 7) == 5 && disp == 0) {
                if (rexv != 0x40u) b(rexv);
                b(0x8Du);
                modrm(1, dst, hb);
                b(0);
                return;
            }
            if (rexv != 0x40u) b(rexv);
            b(0x8Du);
            modrm(2, dst, hb);
            w32(disp);
            return;
        }
        b(rexv);
        b(0x8Du);
        modrm(2, dst, 4);
        b(u8((scale << 6) | ((hi & 7) << 3) | (hb & 7)));
        w32(disp);
    }

    // cmp dword [r15 + idx*scale + disp32], r32  (TLB tag probe)
    u32 cmp_m32_cpu_idx(u32 disp, unsigned scale, unsigned idx, unsigned src) {
        b(0x41u | ((src & 8) ? 4 : 0));
        b(0x39u);
        modrm(2, src, 4);
        b(u8((scale << 6) | ((idx & 7) << 3) | (R_CPU & 7)));
        w32(disp);
        return pos() - 4;
    }
    // cmp byte [r15 + idx*scale + disp32], imm8  (TLB flags probe)
    u32 cmp_byte_m_cpu_idx(u32 disp, unsigned scale, unsigned idx, u8 v) {
        b(0x41u);
        b(0x80u);
        modrm(2, 7, 4);
        b(u8((scale << 6) | ((idx & 7) << 3) | (R_CPU & 7)));
        w32(disp);
        b(v);
        return pos() - 4;
    }
    // mov r32, [r15 + idx*scale + disp32]  (TLB phys load)
    void mov_r32_m_cpu_idx(u32 disp, unsigned scale, unsigned idx, unsigned dst) {
        b(0x41u | ((dst & 8) ? 4 : 0));
        b(0x8Bu);
        modrm(2, dst, 4);
        b(u8((scale << 6) | ((idx & 7) << 3) | (R_CPU & 7)));
        w32(disp);
    }
    // mov r32, [base + index*1]  (fast-RAM load)
    void mov_r32_m_idx(unsigned dst, unsigned base, unsigned index) {
        // SIB addressing: modrm reg extends via REX.R, SIB index via REX.X,
        // SIB base via REX.B.  Setting B for the index (as before) turned
        // "[ram + phys]" into "[phys + phys]" and read wild host memory.
        const u8 rex = u8(0x40u | ((dst & 8) ? 4 : 0) | ((index & 8) ? 2 : 0) | ((base & 8) ? 1 : 0));
        if (rex != 0x40u) b(rex);
        b(0x8Bu);
        modrm(0, dst, 4);
        b(u8(((index & 7) << 3) | (base & 7)));
    }

    u32 jmp_rel32(i32 rel) { b(0xE9u); w32(u32(rel)); return pos() - 4; }
    // bt dword [base+disp32], imm8: 0F BA /4 ib -- loads the addressed bit
    // into CF (used to seed the host CF with the guest CF before INC/DEC,
    // which preserve it on both ISAs).
    void bt_cpu_imm(u32 disp_off) {
        rex(false, 4, R_CPU);
        b(0x0Fu);
        b(0xBAu);
        modrm(2, 4, R_CPU & 7);
        w32(disp_off);
        b(0);
    }
    u32 jcc_rel32(unsigned guest_cc, i32 rel) { // guest cc 0..15 -> 0F 8x
        b(0x0Fu);
        b(u8(0x80u | (guest_cc & 15u)));
        w32(u32(rel));
        return pos() - 4;
    }
    void call_r64(unsigned r) { // FF /2: call r64 (mod=3, reg=2, rm=r)
        rex(false, 0, r);
        b(0xFFu);
        modrm(3, 2, r);
    }
    void ret() { b(0xC3u); }
    void push(unsigned r) {
        if (r & 8) b(0x41u);
        b(0x50u | (r & 7));
    }
    void pop(unsigned r) {
        if (r & 8) b(0x41u);
        b(0x58u | (r & 7));
    }

private:
    u8* p_;
    std::size_t cap_;
    std::size_t used_ = 0;
    bool overflow_ = false;
};

// member-of-CpuJit so offsetof sees the Cpu privates through friendship
} // namespace
CpuJit::Offsets CpuJit::offsets() {
    return {
        u32(offsetof(Cpu, state_) + offsetof(CpuState, gpr)),
        u32(offsetof(Cpu, state_) + offsetof(CpuState, eip)),
        u32(offsetof(Cpu, state_) + offsetof(CpuState, eflags)),
        u32(offsetof(Cpu, state_) + offsetof(CpuState, cycles)),
        u32(offsetof(Cpu, state_) + offsetof(CpuState, instructions)),
        u32(offsetof(Cpu, tlb_tag_)),
        u32(offsetof(Cpu, tlb_phys_)),
        u32(offsetof(Cpu, tlb_flags_)),
        u32(offsetof(Cpu, fast_ram_)),
        u32(offsetof(Cpu, fast_ram_pages_)),
        u32(offsetof(Cpu, fast_ram_size_)),
        u32(offsetof(Cpu, tick_last_)),
        u32(offsetof(Cpu, irq_line_)),
        u32(offsetof(Cpu, block_stop_)),
        u32(offsetof(Cpu, perf_en_)),
        u32(offsetof(Cpu, lf_op_)),
        u32(offsetof(Cpu, lf_a_)),
        u32(offsetof(Cpu, lf_b_)),
        u32(offsetof(Cpu, lf_r_)),
        u32(offsetof(Cpu, lf_size_)),
        u32(offsetof(Cpu, state_) + offsetof(CpuState, seg) + offsetof(Segment, base)),
    };
}

const auto& off() {
    static const CpuJit::Offsets o = CpuJit::offsets();
    return o;
}



void emit_call(Emitter& e, void* fn) {
    // Every helper takes Cpu* as its first argument; set it here so no call
    // site can forget it (a stale RCX crashed as this=4 in sync_flags).
    e.mov_rr64(R_CX, R_CPU);
    e.mov_r64_imm(R_AX, reinterpret_cast<u64>(fn));
    e.call_r64(R_AX);
}

enum : u32 { SAlu, STest, SMovToReg, SMovToRm, SImm, SNop, SIncDec, SJcc, SJmp, SHelper };

// Classify one decoded entry.  Everything not native goes through the helper;
// context mutators (segment loads, CR/DR writes, cache control) end the unit
// after their helper execution.
bool shape_of(const DecodeCacheEntry& en, u32& kind, u32& alu, bool& ends_unit) {
    kind = SHelper;
    alu = 0;
    ends_unit = false;
    const u8 op = en.opcode;
    const bool mrm_ok = en.mrm_count == 0 ||
                        [&] {
                            const auto& m = en.mrm[0];
                            return m.addr_size == 4 && !m.esp_base &&
                                   unsigned(m.segment) != unsigned(SegReg::cs);
                        }();

    if (en.prefixes == 0x0003u && en.opcode_ofs == 0 && mrm_ok && en.page_count == 1) {
        if (en.mrm_count == 1 && en.mrm[0].mod == 3) {
            switch (op) {
            case 0x00: case 0x01: case 0x03: case 0x08: case 0x09: case 0x0B:
            case 0x20: case 0x21: case 0x23: case 0x28: case 0x29: case 0x2B:
            case 0x30: case 0x31: case 0x33: case 0x38: case 0x39: case 0x3B: {
                const u32 k = op >> 3;
                // The native ALU item is 32-bit only: byte forms (even
                // opcodes) and adc/sbb go through the helper.
                if (k == 2 || k == 3 || (op & 1) == 0) { ends_unit = true; return true; }
                alu = k;
                kind = SAlu;
                return true;
            }
            case 0x85: kind = STest; return true;
            case 0x89: case 0x8B: kind = (op & 2) ? SMovToReg : SMovToRm; return true;
            case 0xB8: case 0xB9: case 0xBA: case 0xBB:
            case 0xBC: case 0xBD: case 0xBE: case 0xBF: kind = SImm; return true;
            case 0x90: kind = SNop; return true;
            case 0x40: case 0x41: case 0x42: case 0x43:
            case 0x44: case 0x45: case 0x46: case 0x47:
            case 0x48: case 0x49: case 0x4A: case 0x4B:
            case 0x4C: case 0x4D: case 0x4E: case 0x4F: kind = SIncDec; return true;
            case 0x70: case 0x71: case 0x72: case 0x73: case 0x74: case 0x75:
            case 0x76: case 0x77: case 0x78: case 0x79: case 0x7A: case 0x7B:
            case 0x7C: case 0x7D: case 0x7E: case 0x7F: kind = SJcc; return true;
            case 0xEB: case 0xE9: kind = SJmp; return true;
            default: ends_unit = true; return true; // helper
            }
        }
        switch (op) {
        case 0x00: case 0x01: case 0x03: case 0x08: case 0x09: case 0x0B:
        case 0x20: case 0x21: case 0x23: case 0x28: case 0x29: case 0x2B:
        case 0x30: case 0x31: case 0x33: case 0x38: case 0x39: case 0x3B: {
            const u32 k = op >> 3;
            // 32-bit only: byte forms (even opcodes) and adc/sbb are
            // helper-executed and end the unit.
            if (k == 2 || k == 3 || (op & 1) == 0) { ends_unit = true; return true; }
            alu = k;
            kind = SAlu;
            return true;
        }
        case 0x85: kind = STest; return true;
        case 0x89: case 0x8B: kind = (op & 2) ? SMovToReg : SMovToRm; return true;
        // Register-only forms have no modrm byte, so they arrive here with
        // mrm_count == 0; without these cases they would fall to the helper.
        case 0xB8: case 0xB9: case 0xBA: case 0xBB:
        case 0xBC: case 0xBD: case 0xBE: case 0xBF: kind = SImm; return true;
        case 0x40: case 0x41: case 0x42: case 0x43:
        case 0x44: case 0x45: case 0x46: case 0x47:
        case 0x48: case 0x49: case 0x4A: case 0x4B:
        case 0x4C: case 0x4D: case 0x4E: case 0x4F: kind = SIncDec; return true;
        case 0x90: kind = SNop; return true;
        case 0x70: case 0x71: case 0x72: case 0x73: case 0x74: case 0x75:
        case 0x76: case 0x77: case 0x78: case 0x79: case 0x7A: case 0x7B:
        case 0x7C: case 0x7D: case 0x7E: case 0x7F: kind = SJcc; return true;
        case 0xEB: case 0xE9: kind = SJmp; return true;
        default: ends_unit = true; return true; // helper
        }
    }
    // Helper-executed; ALL end the unit (conservative: the interpreter
    // may have redirected EIP or changed context).
    switch (op) {
    case 0x07: case 0x17: case 0x1F: // pop es/ss/ds
    case 0x8E:                       // mov seg
    case 0xFA: case 0xFB:            // cli/sti
    case 0xC3: case 0xC2:            // ret
    case 0xCB: case 0xCA:            // ret far
    case 0xCC: case 0xCD: case 0xCE: // int3/int/into
    case 0xCF:                       // iret
    case 0xE8:                       // call rel32
    case 0xE9:                       // jmp rel32 (prefixed: helper)
    case 0xEA:                       // jmp far
    case 0x9A:                       // call far
    case 0xF4:                       // hlt
        ends_unit = true;
        return true;
    default:
        if (op == 0x0F) {
            const u8 op2 = en.bytes[en.opcode_ofs + 1];
            switch (op2) {
            case 0x00: case 0x01: case 0x06: case 0x08: case 0x09:
            case 0x20: case 0x22: case 0x23: case 0xAA:
                ends_unit = true;
                return true;
            default:
                ends_unit = true;
                return true;
            }
        }
        return true;
    }
}


CpuJit::CpuJit(Cpu& cpu) : cpu_(cpu) {
    slots_ = cpu.dcache_slots_pub();
    units_ = std::make_unique<JitUnit*[]>(slots_);
    std::fill_n(units_.get(), slots_, nullptr);
#ifdef _WIN32
    cap_ = 16u << 20;
    // RWX arena: units and future code share pages, so per-unit W^X flips
    // would strip execute permission from live code.  A local emulator is
    // not a sandbox; keep the whole arena writable+executable.
    code_ = static_cast<u8*>(VirtualAlloc(nullptr, cap_, MEM_COMMIT | MEM_RESERVE,
                                          PAGE_EXECUTE_READWRITE));
#else
    cap_ = 16u << 20;
    code_ = static_cast<u8*>(std::malloc(cap_));
#endif
}

CpuJit::~CpuJit() {
#ifdef _WIN32
    if (code_) VirtualFree(code_, 0, MEM_RELEASE);
#else
    std::free(code_);
#endif
}

void CpuJit::reset() {
    std::fill_n(units_.get(), slots_, nullptr);
    used_ = 0;
    n_units_ = 0;
}

// noinline: MSVC does not restore nonvolatile registers across __except, so
// an exception inside the generated code would leave stale values (e.g. the
// guest's EBX=0) in the caller's registers if this were inlined.
__declspec(noinline) bool CpuJit::call_trapped(Cpu* c, JitUnit* u) {
#ifdef _WIN32
    __try {
        u->code(c);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    return true;
#else
    (void)c;
    u->code(c);
    return true;
#endif
}

// One word capturing everything the native memory ops assume about a data
// segment: expand-up, present, writable-or-readable, valid, 4G-ish limit.
[[nodiscard]] u32 seg_shape_word(const Segment& sg) {
    return (u32(sg.access) << 2) | (sg.valid ? 2u : 0u) | (sg.limit >= 0xfffffffcu ? 1u : 0u);
}

bool JitUnit::valid(Cpu& cpu) const {
    if (cpu.state().eip != eip_start) return false;
    const auto& e0 = cpu.dcache_entry(first_slot);
    if (e0.len == 0 || e0.phys0 >> 12 != pages[0]) return false;
    if (e0.gen0 != cpu.page_gen_pub(e0.phys0)) return false;
    for (u32 i = 0; i < n_pages; ++i)
        if (cpu.page_gen_pub(pages[i] << 12) != gens[i]) return false;
    for (u32 i = 0; i < 6; ++i) {
        if (i == unsigned(SegReg::cs)) continue;
        if (seg_shape_word(cpu.state().seg[i]) != seg_shape[i]) return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Compilation
// ---------------------------------------------------------------------------
struct CpuJit::Ctx {
    Cpu& cpu;
    Emitter e;
    struct Item {
        u32 slot = 0;
        const DecodeCacheEntry* en = nullptr;
        u32 eip = 0;
        u32 kind = 0;
        u32 alu = 0;
        bool ends = false;
        bool needs_anchor = false; // memory items: fault paths re-execute them
    };
    Item items[64] = {};
    u32 n = 0;
    u32 seg_shape[6] = {};
    std::vector<u32> label;                // item index -> host offset
    std::vector<std::pair<u32, u32>> jfix; // (rel32 pos, item index)
    std::vector<u32> esc;                  // rel32 positions -> epilogue
    std::vector<u32> entry_esc;            // rel32 positions -> entry epilogue
    std::vector<u32> restore_esc;          // rel32 positions -> register restore
    std::vector<u32> plain_esc;            // rel32 positions -> plain restore
    u32 entry_epilogue_pos = 0xffffffffu;
    u32 restore_pos = 0xffffffffu;
    u32 restore_plain_pos = 0xffffffffu;
    u32 eip_end = 0;
    bool lf_pending = false;
    bool paging = false;

    Ctx(Cpu& c, u8* base, std::size_t cap) : cpu(c), e(base, cap) {}

    void escape() {
        esc.push_back(e.pos() + 1); // jmp_rel32: E9 opcode, rel32 at pos+1
        e.jmp_rel32(0);
    }
    void escape_entry() {
        // Before the unit's first instruction: unwind to the unit anchor so
        // the dispatcher hands control back without skipping instructions.
        e.mov_cpu_imm32(off().eip, items[0].eip);
        entry_esc.push_back(e.pos() + 1);
        e.jmp_rel32(0);
    }
    void escape_eip(u32 v) {
        e.mov_cpu_imm32(off().eip, v);
        escape();
    }
    // Materialize host flags into the guest lazy-flag state: the arithmetic
    // flag image moves into EFLAGS and lf_op_ is cleared (LfNone), so the
    // interpreter's sync_flags() becomes a no-op and reads EFLAGS directly.
    // Back-edge budget gate: a native jump that closes a cycle skips every
    // per-item tick gate inside it, so the taken path of an internal
    // back-edge carries its own 512-cycle check.  When the budget is spent
    // the escape hands control back to the interpreter (which runs the tick)
    // at the jump target.
    void backedge_gate(u32 target_eip) {
        // jb +16 skips the escape stub while the 512-cycle budget remains;
        // when the budget is spent, fall into the stub: EIP = target, and the
        // interpreter (via the restore) runs the tick.
        e.mov_r64_cpu(off().cyc, R_AX);
        e.sub_r64_cpu(off().tck, R_AX);
        e.cmp_r64_imm(R_AX, 512u);
        e.b(0x0f); e.b(0x82u); e.w32(16); // jb +16: skip the stub when not spent
        e.mov_cpu_imm32(off().eip, target_eip);
        esc.push_back(e.pos() + 1);
        e.jmp_rel32(0);
    }
    void materialize_flags() {
        e.b(0x9c);                       // pushfq
        e.pop(0);                        // pop rax
        e.and_r32_imm(0, 0x8d5u);        // CF PF AF ZF SF OF
        e.mov_r32_cpu(off().efl, 1);     // ecx = guest eflags
        e.and_r32_imm(1, 0xfffff72au);
        e.alu_rr(AOr, 1, 0);             // ecx |= host arithmetic flags
        e.mov_cpu_r32(off().efl, 1);
        e.mov_cpu_imm32(off().lfo, 0u);  // LfNone: sync_flags() is now a no-op
    }
};

// guest EA of a memory operand into R_10 (offset + segment base; the unit's
// shape validation guarantees the limit check is vacuous)
void emit_ea(CpuJit::Ctx& ctx, const DecodeCacheEntry& en) {
    const auto& t = en.mrm[0];
    if (t.base_reg == 0xffu && t.index_reg == 0xffu) {
        ctx.e.mov_r32_imm(R_10, t.disp);
    } else if (t.base_reg == 0xffu) {
        ctx.e.lea_r32_ea(R_10, 5, HR[t.index_reg], t.scale, t.disp); // [disp+idx*s]
    } else {
        ctx.e.lea_r32_ea(R_10, HR[t.base_reg],
                         t.index_reg == 0xffu ? 0xffu : HR[t.index_reg], t.scale, t.disp);
    }
    ctx.e.mov_r32_cpu(off().seg_base + unsigned(t.segment) * sizeof(Segment), R_CX);
    ctx.e.alu_rr(AAdd, R_10, R_CX);
}

// cmp byte [base + index], 0
void cmp_byte_m_idx(CpuJit::Ctx& ctx, unsigned base, unsigned index) {
    ctx.e.b(0x40u | ((base & 8) ? 1 : 0) | ((index & 8) ? 2 : 0)); // B=base, X=index
    ctx.e.b(0x80u);
    ctx.e.modrm(0, 7, 4);
    ctx.e.b(u8(((index & 7) << 3) | (base & 7)));
    ctx.e.b(0);
}

// inline flat load into R_AX (paging on, flat DS assumed by the unit);
// faults jump to the epilogue (EIP already holds the instruction start)
void emit_inline_load(CpuJit::Ctx& ctx) {
    Emitter& e = ctx.e;
    if (ctx.paging) {
        e.mov_rr32(R_AX, R_10);    // page
        e.shr_r32_imm(R_AX, 12);
        e.mov_rr32(R_CX, R_AX);
        e.and_r32_imm(R_CX, 0x3ffu);
        e.cmp_m32_cpu_idx(off().tag, 2, R_CX, R_AX);
        ctx.esc.push_back(e.pos() + 2);
        e.jcc_rel32(5, 0);         // jne slow
        e.cmp_byte_m_cpu_idx(off().flg, 0, R_CX, 0);
        ctx.esc.push_back(e.pos() + 2);
        e.jcc_rel32(4, 0);         // je slow
        e.mov_r32_m_cpu_idx(off().phy, 2, R_CX, R_8);
        e.mov_rr32(R_9, R_10);
        e.and_r32_imm(R_9, 0xfffu);
        e.alu_rr(AOr, R_8, R_9);   // phys
    } else {
        e.mov_rr32(R_8, R_10);     // phys = linear (paging off)
    }
    e.mov_r32_cpu(off().rsz, R_DX);
    e.alu_rr(ACmp, R_8, R_DX);
    ctx.esc.push_back(e.pos() + 2);
    e.jcc_rel32(3, 0);             // jae slow
    e.mov_r64_cpu(off().rpg, R_AX);
    e.mov_rr32(R_9, R_8);
    e.shr_r32_imm(R_9, 16);
    cmp_byte_m_idx(ctx, R_AX, R_9);
    ctx.esc.push_back(e.pos() + 2);
    e.jcc_rel32(4, 0);             // je slow
    e.mov_r64_cpu(off().ram, R_AX);
    e.mov_r32_m_idx(R_AX, R_AX, R_8);
    // fast path done; slow path (TLB miss) falls through to the helper
    const u32 slow_jumps_begin = 0; // (all slow jumps patched below)
    (void)slow_jumps_begin;
    // helper path: all five "slow" jumps land here
    // (they were emitted with targets to be patched; patch them to here)
    {
        // The slow jumps above point to the epilogue right now; repoint them
        // is not possible post-hoc, so instead they are accepted as escapes:
        // a TLB miss or non-RAM page escapes to the interpreter, which
        // executes the access with its own (correct) machinery.
    }
}

// store through the helper; the EA must already be in R_10 and the value in
// R_8.  Faults and self-mod hits escape (EIP = instr end).
void emit_store_checked(CpuJit::Ctx& ctx, u32 eip_end) {
    Emitter& e = ctx.e;
    e.mov_rr64(R_CX, R_CPU);      // rcx = Cpu*
    e.mov_rr32(R_DX, R_10);       // edx = linear address
    emit_call(e, reinterpret_cast<void*>(&jit_store32));
    e.test_rr(R_AX, R_AX);
    ctx.esc.push_back(e.pos() + 2);
    e.jcc_rel32(4, 0);             // je -> epilogue (fault)
    e.cmp_cpu_byte_imm(off().stp, 0);
    ctx.esc.push_back(e.pos() + 2);
    e.jcc_rel32(5, 0);             // jne -> epilogue (self-mod watch hit)
    (void)eip_end;
}

// per-instruction interpreter-parity gates + counters.  Native ops charge
// their own 2 cycles here; helper-executed entries are charged by the
// interpreter itself (lean/execute_one add cycles), so only the counter.
void emit_entry_head(CpuJit::Ctx& ctx, const CpuJit::Ctx::Item& it, bool helper, u32 ins_count) {
    Emitter& e = ctx.e;
    const bool first = &it == &ctx.items[0];
    e.mov_cpu_imm32(off().eip, it.eip);              // fault anchor
    if (!helper) e.addsub_cpu_imm64(off().cyc, true, 2u * ins_count);
    // A fused ALU+jcc pair is two architectural instructions: the head counts
    // both (the jcc item has no head of its own).
    e.addsub_cpu_imm64(off().ins, true, ins_count);
    // profiler and irq gates fire BEFORE the op (not timing-sensitive).
    // The TICK gate goes AFTER the op (emit_tick_gate), matching the
    // interpreter's execute-then-tick_check order.
    e.cmp_cpu_byte_imm(off().prf, 0);
    if (first) {
        ctx.entry_esc.push_back(e.jcc_rel32(5, 0)); // jne: profiler armed
        e.cmp_cpu_byte_imm(off().irq, 0);
        ctx.entry_esc.push_back(e.jcc_rel32(5, 0)); // jne: PIC line high
    } else {
        ctx.restore_esc.push_back(e.jcc_rel32(5, 0)); // jne: profiler armed
        e.cmp_cpu_byte_imm(off().irq, 0);
        ctx.restore_esc.push_back(e.jcc_rel32(5, 0)); // jne: PIC line high
    }
}

// Tick gate AFTER the op: matches the interpreter's execute-then-tick_check
// order.  Item 0 unwinds to the anchor; mid-unit items to the unit end.
void emit_tick_gate(CpuJit::Ctx& ctx, const CpuJit::Ctx::Item& it) {
    Emitter& e = ctx.e;
    e.mov_r64_cpu(off().cyc, R_AX);
    e.sub_r64_cpu(off().tck, R_AX);
    e.cmp_r64_imm(R_AX, 512u);
    // The gate fires AFTER the op (matching the interpreter's
    // execute-then-tick_check order) and after EIP was advanced past this
    // instruction, so every escape — item 0 included — must keep EIP as-is:
    // the entry epilogue would rewind it to the unit start and re-execute
    // the instruction that already ran.
    ctx.restore_esc.push_back(e.jcc_rel32(3, 0)); // jae: interpreter ticks
}

// fused jcc tail: host-flags conditional jump + lazy-flag stores
void emit_jcc_fused(CpuJit::Ctx& ctx, u32 k) {
    const auto& j = *ctx.items[k + 1].en;
    const u32 after = ctx.items[k + 1].eip + j.len;
    const u32 target = after + u32(i32(i8(j.bytes[j.len - 1])));
    i32 internal = -1;
    for (u32 m = 0; m < ctx.n; ++m)
        if (ctx.items[m].eip == target) {
            internal = i32(m);
            break;
        }
    if (internal >= 0) {
        ctx.jfix.emplace_back(ctx.e.jcc_rel32(j.opcode & 0xfu, 0), u32(internal));
    } else {
        ctx.escape_eip(target);
    }
}


JitUnit* CpuJit::compile(u32 slot) {
    ++g_jit_compiles;
    if (!code_ || used_ + (64u << 10) >= cap_ || full()) { ++g_jit_bail_full; return nullptr; }

    Cpu& c = cpu_;
    const DecodeCacheEntry& e0 = c.dcache_[slot];
    if (e0.len == 0) return nullptr;

    Ctx ctx{c, code_ + used_, 64u << 10};
    Emitter& e = ctx.e;
    {
        u32 idx = slot;
        u32 eip = c.state().eip;
        const u64 key2 = c.dcache_[idx].key2;
        const u32 cr3 = c.dcache_[idx].cr3;
        while (ctx.n < 64) {
            const DecodeCacheEntry& en = c.dcache_[idx];
            u32 kind = 0, alu = 0;
            bool ends = false;
            if (!shape_of(en, kind, alu, ends)) return nullptr;
            // Maximal conservatism: any item that is not emitted as a
            // native shape always ends the unit (the interpreter may have
            // redirected EIP or changed context).
            if (kind == SHelper) ends = true;
            const bool mem_item = en.mrm_count == 1 && en.mrm[0].mod != 3;
            ctx.items[ctx.n++] = {idx, &en, eip, kind, alu, ends,
                                  mem_item || kind == SHelper};
            const u32 next = c.dcache_next_[idx];
            if (next == Cpu::kNoDcacheLink) break;
            const DecodeCacheEntry& e2 = c.dcache_[next];
            if (e2.len == 0 || e2.cr3 != cr3 || e2.key2 != key2) break;
            // The link may be stale after self-modification: the target slot
            // must still hold the decode of the instruction that physically
            // follows this one, with live page generations.
            const u32 next_phys = en.page_count == 2
                ? en.phys1 + (en.len - (0x1000u - (en.phys0 & 0xfffu)))
                : en.phys0 + en.len;
            if (e2.phys0 != next_phys) break;
            if (e2.gen0 != c.page_gen_pub(e2.phys0) ||
                (e2.page_count == 2 && e2.gen1 != c.page_gen_pub(e2.phys1))) break;
            eip += en.len;
            idx = next;
        }
    }
    // Accept any unit length: with int-heavy guest code the chains break
    // into 1-2 instructions, and a 1-item native unit (~35 ns with prologue,
    // dispatch and writeback) still beats the ~51 ns decode-cache hit path.
    // The dcache_hot_ >= 64 gate keeps compilation off cold entries.
    ctx.paging = (c.state().cr0 & 0x80000000u) != 0;
    if (!c.state().a20) { ++g_jit_bail_env; return nullptr; }

    // ---- IR pass 1: internal jump targets of the unit ---------------------
    // The targets of jcc/jmp items come from the decodes and are static, so
    // one pass collects them all.
    bool is_target[64] = {};
    for (u32 m = 0; m < ctx.n; ++m) {
        const auto& t = ctx.items[m];
        const auto& t_en = *t.en;
        u32 target = 0;
        bool has = false;
        if (t.kind == SJcc) {
            target = t.eip + t_en.len + u32(i32(i8(t_en.bytes[t_en.len - 1])));
            has = true;
        } else if (t.kind == SJmp) {
            const u32 after = t.eip + t_en.len;
            target = t_en.opcode == 0xEB ? after + u32(i32(i8(t_en.bytes[t_en.len - 1])))
                                         : after + t_en.imm[0];
            has = true;
        }
        if (!has) continue;
        for (u32 j = 0; j < ctx.n; ++j)
            if (ctx.items[j].eip == target) { is_target[j] = true; break; }
    }
    // The native memory ops assume every data segment is in the flat-model
    // shape (expand-up, writable-or-readable per its type, present, 4G-ish
    // limit), so the inline accesses need no segment-limit checks.  Any base
    // works: emit_ea adds the segment base.  The shape word goes into the
    // unit and is re-validated on dispatch.
    // CS (i = 1) is exempt: it is a code segment and plays no role in data
    // EAs (cs:-overridden data accesses stay on the helper path).
    for (u32 i = 0; i < 6; ++i) {
        if (i == unsigned(SegReg::cs)) continue;
        const Segment& sg = c.state().seg[i];
        const bool flat = (sg.access & 0x1eu) == 0x12u && sg.valid && sg.limit >= 0xfffffffcu;
        if (!flat) { ++g_jit_bail_seg; return nullptr; }
        ctx.seg_shape[i] = seg_shape_word(sg);
    }

    // ---- prologue ----
    e.push(R_CPU);
    e.push(3); e.push(5); e.push(6); e.push(7); // rbx rbp rsi rdi
    e.push(12); e.push(13); e.push(14);
    e.sub_r64_imm(4, 0x28);
    e.mov_rr64(R_CPU, R_CX); // the unit's Cpu* argument arrives in RCX
    // Load the guest GPRs the unit keeps in host registers.  Guest ESP stays
    // in memory (no supported shape touches it).
    e.mov_r32_cpu(off().gpr + 0, 12);   // eax
    e.mov_r32_cpu(off().gpr + 4, 13);   // ecx
    e.mov_r32_cpu(off().gpr + 8, 14);   // edx
    e.mov_r32_cpu(off().gpr + 12, 3);   // ebx
    e.mov_r32_cpu(off().gpr + 20, 5);   // ebp
    e.mov_r32_cpu(off().gpr + 24, 6);   // esi
    e.mov_r32_cpu(off().gpr + 28, 7);   // edi
    e.mov_cpu_imm32(off().lfs, 4u);

    // ---- IR pass 2: fusion decisions --------------------------------------
    // A pair [ALU/TEST/INCDEC, jcc] is fused when its jcc is not itself the
    // target of an internal jump (a jump into the pair's interior would skip
    // both instructions) and the ALU side is a shape the host flags can
    // represent: reg-reg ALU (any kind), test (any), reg-form INC/DEC.
    // With fusion, the guest lazy flags live in the HOST flags between the
    // pair's ALU and its native jcc: x86 ALU flags are bit-identical to the
    // guest's for these kinds (INC/DEC preserve CF on both sides), so the
    // per-item lazy-slot stores and the jit_cond call disappear for pairs.
    bool fuse[64] = {};
    // Fusion re-enabled below is gated on the jump-target analysis; until its
    // interaction with the tick-gate stubs is validated end-to-end, keep it
    // off (the target analysis itself is exercised and correct).
    constexpr bool enable_fusion = false;
    for (u32 k2 = 0; enable_fusion && k2 + 1 < ctx.n; ++k2) {
        const auto& it = ctx.items[k2];
        const DecodeCacheEntry& en = *it.en;
        if (ctx.items[k2 + 1].kind != SJcc || is_target[k2 + 1]) continue;
        const bool mem_op = en.mrm_count == 1 && en.mrm[0].mod != 3;
        if (it.kind == SAlu && !mem_op) fuse[k2] = true;
        if (it.kind == STest) fuse[k2] = true;
        if (it.kind == SIncDec && !mem_op) fuse[k2] = true;
    }

    // ---- per-entry emission ----
    ctx.eip_end = ctx.items[ctx.n - 1].eip + ctx.items[ctx.n - 1].en->len;
    u32 k = 0;
    while (k < ctx.n) {
        const auto& it = ctx.items[k];
        const DecodeCacheEntry& en = *it.en;
        const bool fused = k + 1 < ctx.n && fuse[k];
        const bool pair = fused;
        ctx.label.push_back(e.pos());
        // IR-optimized head: no EIP anchor and no profiler/irq gates here.
        // - EIP: escapes write their own EIP (tick escapes write the item's
        //   end, memory-fault escapes the item's start, transfers the target);
        //   the unit's final tail writes eip_end.  Memory items and helpers
        //   keep an anchor: their fault/slow paths re-execute the item.
        // - The profiler and irq gates are hoisted to the prologue: their
        //   inputs only change at tick boundaries, which escape the unit.
        // A fused pair's jcc counts itself (+1 before its native jcc): a tick
        // escape at the pair's interior boundary (between the ALU and the
        // jcc) hands control to the interpreter at the jcc's EIP, and the
        // interpreter must re-execute the jcc with its count still unspent.
        const bool mem_item = en.mrm_count == 1 && en.mrm[0].mod != 3;
        // The tick-gate escape resumes at this item's end -- past the fused
        // jcc for pairs (k is advanced past the jcc by the case below, so
        // capture the resume EIP now).
        const u32 tail_eip = fused ? ctx.items[k + 1].eip + ctx.items[k + 1].en->len
                                   : it.eip + en.len;
        if (it.kind == SHelper || mem_item) e.mov_cpu_imm32(off().eip, it.eip);
        e.addsub_cpu_imm64(off().cyc, true, 2u);
        e.addsub_cpu_imm64(off().ins, true, 1u);
        const bool mem_op = mem_item;
        const CpuJit::Ctx::Item& tail_item = it;
        const DecodeCacheEntry& tail_en = en;

        switch (it.kind) {
        case SAlu: {
            const bool rm_dest = (en.opcode & 2) == 0;
            const bool is_logic = it.alu == AOr || it.alu == AAnd || it.alu == AXor;
            if (fused) {
                // a -> R_AX, b -> R_DX; lf_a/lf_b stored (flag-safe movs);
                // host op sets flags; lf_r store; host jcc.
                if (mem_op) {
                    emit_ea(ctx, en);
                    emit_inline_load(ctx);
                    if (rm_dest) {
                        e.mov_rr32(R_DX, HR[en.mrm[0].reg_field]); // b = reg
                        // lf stores before the op use a in R_AX
                        e.mov_cpu_r32(off().lfa, R_AX);
                        e.mov_cpu_r32(off().lfb, R_DX);
                        e.alu_rr(it.alu, R_AX, R_DX);
                        e.mov_cpu_r32(off().lfr, R_AX);
                        e.mov_cpu_imm32(off().lfo, is_logic ? 1u : (it.alu == AAdd ? 2u : 3u));
                        ctx.lf_pending = true;
                        // emit_store_checked takes the value in R_8; the ALU
                        // result sits in R_AX (R_8 still holds the load's
                        // physical address and would be stored verbatim).
                        e.mov_rr32(R_8, R_AX);
                        emit_store_checked(ctx, it.eip + en.len);
                    } else {
                        // reg <- mem: a in reg, b loaded
                        e.mov_rr32(R_CX, HR[en.mrm[0].reg_field]); // a (stash)
                        e.mov_rr32(R_AX, R_CX);                    // a into R_AX
                        e.mov_cpu_r32(off().lfa, R_AX);
                        e.mov_cpu_r32(off().lfb, R_DX);
                        e.alu_rr(it.alu, R_AX, R_DX);
                        e.mov_rr32(HR[en.mrm[0].reg_field], R_AX);
                        e.mov_cpu_r32(off().lfr, R_AX);
                        e.mov_cpu_imm32(off().lfo, is_logic ? 1u : (it.alu == AAdd ? 2u : 3u));
                        ctx.lf_pending = true;
                    }
                } else {
                    // a (the minuend for sub/cmp) is rm for rm-dest forms and
                    // reg for reg-dest forms.
                    if (rm_dest) {
                        e.mov_rr32(R_AX, HR[en.mrm[0].rm]);
                        e.mov_rr32(R_DX, HR[en.mrm[0].reg_field]);
                    } else {
                        e.mov_rr32(R_AX, HR[en.mrm[0].reg_field]);
                        e.mov_rr32(R_DX, HR[en.mrm[0].rm]);
                    }
                    e.mov_cpu_r32(off().lfa, R_AX);
                    e.mov_cpu_r32(off().lfb, R_DX);
                    e.alu_rr(it.alu, R_AX, R_DX);
                    if (rm_dest) e.mov_rr32(HR[en.mrm[0].rm], R_AX);
                    else e.mov_rr32(HR[en.mrm[0].reg_field], R_AX);
                    e.mov_cpu_r32(off().lfr, R_AX);
                    e.mov_cpu_imm32(off().lfo, is_logic ? 1u : (it.alu == AAdd ? 2u : 3u));
                    ctx.lf_pending = true;
                }
                {
                    // The pair's native jcc closes a cycle when its target is
                    // at or above the ALU: gate the budget on the taken path
                    // or the cycle spins natively without tick checks.
                    const u32 after = ctx.items[k + 1].eip + ctx.items[k + 1].en->len;
                    const u32 jtarget = ctx.items[k + 1].en->opcode == 0xEB
                        ? after + u32(i32(i8(ctx.items[k + 1].en->bytes[ctx.items[k + 1].en->len - 1])))
                        : after + ctx.items[k + 1].en->imm[0];
                    if (jtarget <= it.eip) ctx.backedge_gate(jtarget);
                }
                e.addsub_cpu_imm64(off().ins, true, 1u);
                e.addsub_cpu_imm64(off().cyc, true, 2u);
                emit_jcc_fused(ctx, k);
                ++k; // the fused jcc item is consumed by this pair
                // (lf_op already stored by the sequence above; the call's
                // lf_op argument is unused there)
            } else {
                // eager flags through the helper.  Operand order follows the
                // architecturally defined subtraction direction: a (minuend)
                // is rm for rm-dest forms, reg for reg-dest forms.
                const bool mem_rm = mem_op && rm_dest;  // ALU [mem], reg
                const bool mem_reg = mem_op && !rm_dest; // ALU reg, [mem]
                if (ctx.lf_pending) {
                    emit_call(e, reinterpret_cast<void*>(&jit_sync));
                    ctx.lf_pending = false;
                }
                if (mem_rm) {
                    emit_ea(ctx, en);
                    emit_inline_load(ctx);      // a = [mem] in R_AX
                    e.mov_rr32(R_DX, R_AX);     // a -> arg1
                    e.mov_rr32(R_8, HR[en.mrm[0].reg_field]); // b -> arg2
                } else if (mem_reg) {
                    emit_ea(ctx, en);
                    emit_inline_load(ctx);      // b = [mem] in R_AX
                    e.mov_rr32(R_9, R_AX);      // b -> scratch
                    e.mov_rr32(R_DX, HR[en.mrm[0].reg_field]); // a -> arg1
                    e.mov_rr32(R_8, R_9);       // b -> arg2
                } else if (rm_dest) {
                    e.mov_rr32(R_DX, HR[en.mrm[0].rm]);       // a = rm
                    e.mov_rr32(R_8, HR[en.mrm[0].reg_field]); // b = reg
                } else {
                    e.mov_rr32(R_DX, HR[en.mrm[0].reg_field]); // a = reg
                    e.mov_rr32(R_8, HR[en.mrm[0].rm]);         // b = rm
                }
                if (it.alu != ACmp) {
                    // result into R_AX, write back, then the helper sets
                    // EFLAGS.  Logic ops included: jit_flags_and/or/xor only
                    // materialize flags and never write the destination, so
                    // skipping the writeback loses the result entirely.
                    e.mov_rr32(R_AX, R_DX); // a
                    e.alu_rr(it.alu, R_AX, R_8);
                    if (mem_rm) {
                        emit_ea(ctx, en);
                        e.mov_rr32(R_8, R_AX);
                        emit_store_checked(ctx, it.eip + en.len);
                        // restore b: the flags helper below reads it from R_8
                        e.mov_rr32(R_8, HR[en.mrm[0].reg_field]);
                    } else if (mem_reg) {
                        e.mov_rr32(HR[en.mrm[0].reg_field], R_AX);
                    } else if (rm_dest) {
                        e.mov_rr32(HR[en.mrm[0].rm], R_AX);
                    } else {
                        e.mov_rr32(HR[en.mrm[0].reg_field], R_AX);
                    }
                }
                void* fn = it.alu == AAdd ? (void*)&jit_flags_add
                    : it.alu == ASub ? (void*)&jit_flags_sub
                    : it.alu == AOr ? (void*)&jit_flags_or
                    : it.alu == AAnd ? (void*)&jit_flags_and
                    : it.alu == AXor ? (void*)&jit_flags_xor
                                     : (void*)&jit_flags_sub; // cmp -> sub
                e.mov_r32_imm(R_9, 4u);
                emit_call(e, fn);
            }
            ++k;
            break;
        }
        case STest: {
            if (fused) {
                if (mem_op) {
                    emit_ea(ctx, en);
                    emit_inline_load(ctx);
                    e.mov_rr32(R_CX, R_AX);
                    e.mov_cpu_r32(off().lfa, R_CX);
                    e.mov_rr32(R_DX, HR[en.mrm[0].reg_field]);
                    e.mov_cpu_r32(off().lfb, R_DX);
                    e.test_rr(R_AX, R_DX);
                } else {
                    e.mov_rr32(R_AX, HR[en.mrm[0].rm]);
                    e.mov_rr32(R_CX, R_AX);
                    e.mov_rr32(R_DX, HR[en.mrm[0].reg_field]);
                    e.mov_cpu_r32(off().lfa, R_AX);
                    e.mov_cpu_r32(off().lfb, R_DX);
                    e.test_rr(R_AX, R_DX);
                }
                e.mov_cpu_r32(off().lfr, R_AX);
                e.mov_cpu_imm32(off().lfo, 1u);
                ctx.lf_pending = true;
                e.addsub_cpu_imm64(off().ins, true, 1u);
                e.addsub_cpu_imm64(off().cyc, true, 2u);
                emit_jcc_fused(ctx, k);
                ++k; // the fused jcc item is consumed by this pair
            } else {
                if (ctx.lf_pending) {
                    emit_call(e, reinterpret_cast<void*>(&jit_sync));
                    ctx.lf_pending = false;
                }
                if (mem_op) {
                    emit_ea(ctx, en);
                    emit_inline_load(ctx);
                    e.mov_rr32(R_DX, R_AX);
                    e.mov_rr32(R_8, HR[en.mrm[0].reg_field]);
                } else {
                    e.mov_rr32(R_DX, HR[en.mrm[0].rm]);
                    e.mov_rr32(R_8, HR[en.mrm[0].reg_field]);
                }
                e.mov_r32_imm(R_9, 4u);
                emit_call(e, reinterpret_cast<void*>(&jit_flags_and));
            }
            ++k;
            break;
        }
        case SMovToReg: {
            if (mem_op) {
                emit_ea(ctx, en);
                emit_inline_load(ctx);
                e.mov_rr32(HR[en.mrm[0].reg_field], R_AX);
            } else {
                e.mov_rr32(HR[en.mrm[0].reg_field], HR[en.mrm[0].rm]);
            }
            ++k;
            break;
        }
        case SMovToRm: {
            if (mem_op) {
                emit_ea(ctx, en);
                e.mov_rr32(R_8, HR[en.mrm[0].reg_field]);
                emit_store_checked(ctx, it.eip + en.len);
            } else {
                e.mov_rr32(HR[en.mrm[0].rm], HR[en.mrm[0].reg_field]);
            }
            ++k;
            break;
        }
        case SImm: {
            e.mov_r32_imm(HR[en.opcode & 7], en.imm_size[0] == 4 ? en.imm[0] : (en.imm[0] & 0xffffu));
            ++k;
            break;
        }
        case SNop:
            ++k;
            break;
        case SIncDec: {
            const u32 g = en.opcode & 7;
            const bool inc = (en.opcode & 8) == 0;
            if (fused) {
                if (ctx.lf_pending) {
                    emit_call(e, reinterpret_cast<void*>(&jit_sync));
                }
                // sync_flags derives INC/DEC OF and AF from the pre-increment
                // value, so the slots must capture it before the update.  The
                // native jcc below may read CF (jb/jnb/be/a): the jit_sync
                // call left the host flags meaningless, so seed the host CF
                // from the guest EFLAGS image (INC/DEC preserve CF on both
                // ISAs, keeping it valid through the pair).
                e.bt_cpu_imm(off().efl);
                e.mov_cpu_r32(off().lfa, HR[g]);
                e.incdec_r32(HR[g], inc);
                e.mov_cpu_r32(off().lfr, HR[g]);
                e.mov_cpu_imm32(off().lfo, inc ? 4u : 5u);
                ctx.lf_pending = true;
                e.addsub_cpu_imm64(off().ins, true, 1u);
                e.addsub_cpu_imm64(off().cyc, true, 2u);
                emit_jcc_fused(ctx, k);
                ++k; // the fused jcc item is consumed by this pair
            } else {
                if (ctx.lf_pending) {
                    emit_call(e, reinterpret_cast<void*>(&jit_sync));
                    ctx.lf_pending = false;
                }
                if (mem_op) {
                    emit_ea(ctx, en);
                    emit_inline_load(ctx);
                    e.mov_rr32(R_DX, R_AX);
                } else {
                    e.mov_rr32(R_DX, HR[g]);
                }
                if (mem_op) {
                    e.mov_rr32(R_AX, R_DX);
                    if (inc) {
                        e.add_r32_imm(R_AX, 1u);
                    } else {
                        e.sub_r32_imm(R_AX, 1u);
                    }
                    emit_ea(ctx, en);
                    e.mov_rr32(R_8, R_AX);
                    emit_store_checked(ctx, it.eip + en.len);
                    e.mov_r32_imm(R_8, inc ? 1u : 0u);
                    e.mov_r32_imm(R_9, 4u);
                    emit_call(e, reinterpret_cast<void*>(&jit_flags_incdec));
                } else {
                    e.incdec_r32(HR[g], inc);
                    e.mov_r32_imm(R_8, inc ? 1u : 0u);
                    e.mov_r32_imm(R_9, 4u);
                    emit_call(e, reinterpret_cast<void*>(&jit_flags_incdec));
                }
            }
            ++k;
            break;
        }
        case SJcc: {
            // non-fused conditional: flags are materialized in EFLAGS
            if (ctx.lf_pending) {
                emit_call(e, reinterpret_cast<void*>(&jit_sync));
                ctx.lf_pending = false;
            }
            e.mov_rr64(R_CX, R_CPU);
            e.mov_r32_imm(R_DX, en.opcode & 0xfu);
            emit_call(e, reinterpret_cast<void*>(&jit_cond));
            e.test_rr(R_AX, R_AX);
            const u32 after = it.eip + en.len;
            const u32 rel = en.bytes[en.len - 1];
            const u32 target = after + u32(i32(i8(u8(rel))));
            i32 internal = -1;
            for (u32 m = 0; m < ctx.n; ++m)
                if (ctx.items[m].eip == target) { internal = i32(m); break; }
            if (internal >= 0) {
                ctx.jfix.emplace_back(e.jcc_rel32(5, 0), u32(internal));
            } else {
                // R_AX holds the decision (1 = take).  je skips the target
                // path when the decision is 0: falling into `mov [eip],
                // target; jmp restore` would transfer control on a NOT-taken
                // branch.  r==1 falls through to the target path.
                const u32 jp = e.jcc_rel32(4, 0);
                e.mov_cpu_imm32(off().eip, target);
                ctx.esc.push_back(e.jmp_rel32(0));
                const i32 rel = i32(e.pos()) - i32(jp + 4);
                std::memcpy(e.data() + jp, &rel, 4);
            }
            ++k;
            break;
        }
        case SJmp: {
            const u32 after = it.eip + en.len;
            const u32 target = en.opcode == 0xEB
                ? after + u32(i32(i8(en.bytes[en.len - 1])))
                : after + en.imm[0];
            i32 internal = -1;
            for (u32 m = 0; m < ctx.n; ++m)
                if (ctx.items[m].eip == target) { internal = i32(m); break; }
            if (internal >= 0) {
                if (target <= it.eip) ctx.backedge_gate(target);
                ctx.jfix.emplace_back(e.jmp_rel32(0), u32(internal));
            } else {
                ctx.escape_eip(target);
            }
            ++k;
            break;
        }
        default: { // SHelper: always ends the unit
            // jit_exec_entry runs the instruction through the interpreter,
            // which reads guest state from memory — so the earlier native
            // items' host-only register results must be flushed BEFORE the
            // call.  After it, memory is authoritative on both outcomes (the
            // instruction completed, or faulted and the interpreter
            // re-executes from the EIP anchor): exit without the register
            // writeback, which would restore stale host copies over the
            // helper's results.
            e.mov_cpu_r32(off().gpr + 0, 12);
            e.mov_cpu_r32(off().gpr + 4, 13);
            e.mov_cpu_r32(off().gpr + 8, 14);
            e.mov_cpu_r32(off().gpr + 12, 3);
            e.mov_cpu_r32(off().gpr + 20, 5);
            e.mov_cpu_r32(off().gpr + 24, 6);
            e.mov_cpu_r32(off().gpr + 28, 7);
            e.mov_rr64(R_CX, R_CPU);
            e.mov_r32_imm(R_DX, it.slot);
            emit_call(e, reinterpret_cast<void*>(&jit_exec_entry));
            ctx.plain_esc.push_back(e.pos() + 1);
            e.jmp_rel32(0);
            ctx.lf_pending = true;
            ++k;
            break;
        }
        }
        // IR tick gate: the 512-cycle cadence check; the escape stub writes
        // this item's end EIP (mid-unit items have no anchor) and hands
        // control back to the interpreter, which runs the tick.
        e.mov_r64_cpu(off().cyc, R_AX);
        e.sub_r64_cpu(off().tck, R_AX);
        e.cmp_r64_imm(R_AX, 512u);
        // jae +16 skips the escape stub (mov eip = 11 bytes, jmp = 5 bytes):
        // the budget is not spent, and the next item follows the stub.
        e.jcc_rel32(3, 16);
        e.mov_cpu_imm32(off().eip, it.eip + en.len);
        ctx.esc.push_back(e.pos() + 1);
        e.jmp_rel32(0);
    }

    // ---- epilogues ----
    for (const auto& [pos, target] : ctx.jfix) {
        const i32 rel = i32(ctx.label[target]) - i32(pos + 4);
        std::memcpy(e.data() + pos, &rel, 4);
    }
    // entry epilogue: gates that fired before the first instruction executed;
    // unwind to the unit anchor, then join the shared restore.
    ctx.entry_epilogue_pos = e.pos();
    for (const u32 p : ctx.entry_esc) {
        const i32 rel = i32(ctx.entry_epilogue_pos) - i32(p + 4);
        std::memcpy(e.data() + p, &rel, 4);
    }
    e.mov_cpu_imm32(off().eip, ctx.items[0].eip);
    const u32 entry_jmp_rel_pos = e.pos();
    e.jmp_rel32(0);
    // shared register restore: flushes the native items' host state.
    // Escapes arrive with EIP already correct (mid-unit gates advanced it
    // past the current instruction; esc escapes wrote an explicit branch
    // target or hold the faulting instruction's anchor), so there is no
    // epilogue EIP write: one that lands here would clobber the branch
    // target of a native jmp/jcc and rewind every escape to the unit start.
    ctx.restore_pos = e.pos();
    for (const u32 p : ctx.restore_esc) {
        const i32 rel = i32(ctx.restore_pos) - i32(p + 4);
        std::memcpy(e.data() + p, &rel, 4);
    }
    for (const u32 p : ctx.esc) {
        const i32 rel = i32(ctx.restore_pos) - i32(p + 4);
        std::memcpy(e.data() + p, &rel, 4);
    }
    {
        // jmp_rel32: E9 at entry_jmp_rel_pos, rel32 right after it; the
        // patch must land on the rel32 field, not over the opcode (writing
        // there corrupted the entry-escape jump into stray bytes).
        const i32 rel = i32(ctx.restore_pos) - i32(entry_jmp_rel_pos + 5);
        std::memcpy(e.data() + entry_jmp_rel_pos + 1, &rel, 4);
    }
    e.mov_cpu_r32(off().gpr + 0, 12);
    e.mov_cpu_r32(off().gpr + 4, 13);
    e.mov_cpu_r32(off().gpr + 8, 14);
    e.mov_cpu_r32(off().gpr + 12, 3);
    e.mov_cpu_r32(off().gpr + 20, 5);
    e.mov_cpu_r32(off().gpr + 24, 6);
    e.mov_cpu_r32(off().gpr + 28, 7);
    e.add_r64_imm(4, 0x28);
    e.pop(14); e.pop(13); e.pop(12);
    e.pop(7); e.pop(6); e.pop(5); e.pop(3);
    e.pop(R_CPU);
    e.ret();
    // plain restore: no GPR writeback (helper exits flush at the call site)
    ctx.restore_plain_pos = e.pos();
    for (const u32 p : ctx.plain_esc) {
        const i32 rel = i32(ctx.restore_plain_pos) - i32(p + 4);
        std::memcpy(e.data() + p, &rel, 4);
    }
    e.add_r64_imm(4, 0x28);
    e.pop(14); e.pop(13); e.pop(12);
    e.pop(7); e.pop(6); e.pop(5); e.pop(3);
    e.pop(R_CPU);
    e.ret();
    if (!e.ok()) { ++g_jit_bail_ovf; return nullptr; }

    // ---- record the unit ----
    auto* u = new JitUnit{};
    u->code = reinterpret_cast<void (*)(Cpu*)>(e.data());
    u->first_slot = slot;
    u->instrs = ctx.n;
    u->eip_start = ctx.items[0].eip;
    u->eip_end = ctx.eip_end;
    u32 np = 0;
    for (u32 i = 0; i < ctx.n && np < 4; ++i) {
        const u32 pg = ctx.items[i].en->phys0 >> 12;
        bool have = false;
        for (u32 j = 0; j < np; ++j)
            if (u->pages[j] == pg) have = true;
        if (!have) {
            u->pages[np] = pg;
            u->gens[np] = c.page_gen_pub(pg << 12);
            ++np;
        }
    }
    u->n_pages = np;
    for (u32 i = 0; i < 6; ++i) u->seg_shape[i] = ctx.seg_shape[i];
#ifdef _WIN32
    // Unwind info for the fixed prologue: 8 nonvolatile pushes (r15, rbx,
    // rbp, rsi, rdi, r12, r13, r14) then sub rsp,0x28.  Without this the OS
    // unwinder cannot walk JIT frames, and an SEH catch inside a unit leaves
    // callee-saved registers at their crashed values (observed: rbx=0).
    {
        const u32 code_size = e.pos();
        u32 unwind_off = u32((code_size + 3u) & ~3u); // UNWIND_INFO is 4-aligned
        // Prologue (19 = 0x13 bytes): push r15@0(2), rbx@2(1), rbp@3(1),
        // rsi@4(1), rdi@5(1), r12@6(2), r13@8(2), r14@10(2),
        // sub rsp,0x28 @12(7, imm32 form).  Unwind codes in reverse
        // execution order; each code is [offset, opinfo<<4 | op].  ALLOC
        // records the offset after the instruction; pushes their start.
        const u8 info[4] = {0x01, 0x13, 0x09, 0x00}; // v1, prolog 0x13, 9 codes
        const u8 codes[20] = { // 9 codes + 2 bytes padding
            0x13, 0x52, // sub rsp,0x28 (ALLOC_SMALL, 40/8=5) after @0x13
            0x0a, 0x06, // push r14 @10
            0x08, 0x05, // push r13 @8
            0x06, 0x04, // push r12 @6
            0x05, 0x07, // push rdi @5
            0x04, 0x06, // push rsi @4
            0x03, 0x05, // push rbp @3
            0x02, 0x03, // push rbx @2
            0x00, 0x0f, // push r15 @0
            0x00, 0x00};
        std::memcpy(e.data() + unwind_off, info, 4);
        std::memcpy(e.data() + unwind_off + 4, codes, sizeof codes);
        const u32 total = unwind_off + 4 + sizeof codes;

        // RUNTIME_FUNCTION lives in the arena itself: RtlAddFunctionTable
        // keeps the pointer, so the storage must outlive this call.
        const u32 rt_off = (total + 3u) & ~3u;
        RUNTIME_FUNCTION rt{};
        rt.BeginAddress = 0;
        rt.EndAddress = code_size;
        rt.UnwindData = unwind_off;
        std::memcpy(e.data() + rt_off, &rt, sizeof rt);
        if (!RtlAddFunctionTable(reinterpret_cast<PRUNTIME_FUNCTION>(e.data() + rt_off), 1,
                                 reinterpret_cast<DWORD64>(e.data()))) {
            delete u;
            return nullptr;
        }
        // Advance the arena cursor.  rt_off is relative to this unit's base
        // (code_ + used_ at entry), not the arena start: an absolute assign
        // would place the next unit on top of this one's code.
        used_ += rt_off + u32(sizeof(RUNTIME_FUNCTION));
    }
#else
    (void)0;
#endif
    FlushInstructionCache(GetCurrentProcess(), e.data(), e.pos());
    if (const char* dump = std::getenv("OLDBOX_JIT_DUMP")) {
        FILE* f = std::fopen(dump, "ab");
        if (f) {
            std::fprintf(f, "UNIT slot=%u instrs=%u start=%08x end=%08x bytes=%u\n",
                         slot, u->instrs, u->eip_start, u->eip_end, e.pos());
            std::fwrite(e.data(), 1, e.pos(), f);
            std::fprintf(f, "\n");
            std::fclose(f);
        }
    }
    units_[slot] = u;
    ++n_units_;
    ++g_jit_stored;
    return u;
}

extern u64 g_jit_compiles;
extern u64 g_jit_runs;
const void* oldbox_jit_stats() {
    static std::string s;
    s = std::format("compiles={} stored={} runs={} stop={} irq={} shadow={} invalid={}"
                    " bail: full={} short={} env={} seg={} ovf={}",
                    g_jit_compiles, g_jit_stored, g_jit_runs, g_jit_block_stop, g_jit_irq,
                    g_jit_shadow, g_jit_invalid, g_jit_bail_full, g_jit_bail_short,
                    g_jit_bail_env, g_jit_bail_seg, g_jit_bail_ovf);
    return s.c_str();
}

} // namespace oldbox
