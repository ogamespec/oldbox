#include "cpu.hpp"
#include "cpu_jit.hpp"
#include "cpu_exception.hpp"
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <excpt.h>
#endif
#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstring>
#include <limits>

namespace oldbox {
extern u64 g_jit_runs;
extern u64 g_jit_block_stop, g_jit_irq, g_jit_shadow, g_jit_invalid;
namespace {
[[nodiscard]] u32 truncate(u32 v, int size) {
    if (size == 1) return v & 0xffu;
    if (size == 2) return v & 0xffffu;
    return v;
}
[[nodiscard]] u32 next_pow2(u32 v) {
    u32 p = 1;
    while (p < v) p <<= 1;
    return p;
}
// Temporary block-executor diagnostics (OLDBOX_BLOCK_STATS=1): block starts,
// instructions per block and the reasons the block loop hands control back to
// step().  Printed from status_text, removed once the hot path settles.
struct BlockStats {
    u64 runs = 0, instrs = 0;
    u64 br_irq = 0, br_watch = 0, br_gate = 0, br_tf = 0, br_nolink = 0,
        br_budget = 0, br_dyn = 0, br_fall = 0;
    u64 lk_chain = 0, lk_empty = 0, lk_phys = 0, lk_cr3 = 0, lk_key = 0, lk_gen = 0, lk_stale = 0;
    u64 br_stale = 0;
    u64 op_sample[2048] = {};  // opcode histogram, sampled; 0-255 plain,
                               // 256+second byte for 0F, 768+seg for 8E
    u64 op_total = 0;
    u64 generic_ops[16] = {};
    u64 ph_a = 0, ph_b = 0, ph_c = 0, ph_n = 0; // per-phase cycle accumulators
    u64 cs_sample[8] = {};   // sampled instructions per CS selector
    u32 cs_ids[8] = {};
    u32 cs_n = 0;
    u64 interrupts = 0;
    u64 exceptions = 0;
    u64 fall_eip[32] = {};
    u32 fall_n = 0;
};
BlockStats g_block_stats;
int g_no_blocks = -1;
int g_no_faststore = -1;
int g_no_cross = -1;
}


Cpu::Cpu(Bus& bus, u32 mhz, bool deschutes)
    : bus_(bus), mhz_(mhz), tsc_mhz_(mhz), deschutes_(deschutes) {
    // The decode cache covers the whole guest RAM: one slot per 4 KiB
    // physical page, so a cached decode can exist for every page at once.
    // A 64 MiB machine gets 16K slots (~1.3 MiB), a 512 MiB one 128K slots
    // (~10 MiB).  The page-generation table mirrors that granularity.
    const u32 pages = (bus_.ram_size() + (page_size - 1)) / page_size;
    dcache_slots_ = std::max(kMinDecodeCacheSlots, next_pow2(pages));
    dcache_shift_ = 32 - u32(std::bit_width(dcache_slots_ - 1));
    page_gen_slots_ = std::max(16384u, next_pow2(pages));
    dcache_ = std::make_unique<DecodeCacheEntry[]>(dcache_slots_);
    page_gen_ = std::make_unique<PageGen[]>(page_gen_slots_);
    dcache_next_ = std::make_unique<u32[]>(dcache_slots_);
    dcache_hot_ = std::make_unique<u16[]>(dcache_slots_);
    // Indexed like page_gen_ (masked, tag-aliased): decodes can live in ROM or
    // PAM pages far above the RAM size, so the map must cover all of them.
    code_page_ = std::make_unique<u8[]>(page_gen_slots_);
    std::fill_n(dcache_next_.get(), dcache_slots_, kNoDcacheLink);
    tlb_tag_.fill(0xffffffffu);
    tlb_phys_.fill(0);
    tlb_flags_.fill(0);
    refresh_fast_mem();
    reset();
    // The JIT is opt-in while its code generator is being validated:
    // OLDBOX_JIT=1 enables native units over the block executor.
    set_jit_enabled(std::getenv("OLDBOX_JIT") != nullptr);
}

void Cpu::set_jit_enabled(bool v) {
    jit_enabled_ = v;
    if (v && !jit_) jit_ = std::make_unique<CpuJit>(*this);
}

Cpu::~Cpu() = default;

void Cpu::refresh_fast_mem() {
    fast_disabled_ = std::getenv("OLDBOX_NO_FASTSTORE") != nullptr;
    fast_ram_ = bus_.ram_data();
    fast_ram_pages_ = bus_.ram_page_map();
    fast_ram_size_ = bus_.ram_size();
    bus_debug_watch_ = bus_.debug_watch();
    bus_write_watch_ = bus_.write_watch_active();
    fast_a20_mask_ = state_.a20 ? 0xffffffffu : ~0x100000u;
}

void Cpu::reset() {
    vme_policy_fault_ = false;
    state_ = CpuState{};
    block_stop_ = 0;
    refresh_perf_en();
    tsc_frac_ = 0;
    state_.eflags = 0x00000002;
    state_.cr0 = 0x60000010;
    state_.mtrrcap = 0x0000000000000508ull;
    state_.mtrrdef = 0x00000000;
    state_.gdtr_limit = 0xffff;
    state_.idtr_limit = 0xffff;
    state_.mode = CpuMode::real;
    reset_segments_real();
    state_.seg[unsigned(SegReg::cs)].selector = 0xf000;
    state_.seg[unsigned(SegReg::cs)].base = 0xffff0000u;
    state_.seg[unsigned(SegReg::cs)].limit = 0xffff;
    state_.seg[unsigned(SegReg::cs)].access = 0x9b;
    state_.seg[unsigned(SegReg::cs)].flags = 0;
    state_.eip = 0xfff0;
    state_.fpu_control = 0x037f;
    state_.fpu_status = 0;
    state_.fpu_top = 0;
    state_.fpu_tag = 0xffff;
    for (auto& r : state_.fpu) r.empty = true;
    state_.halted = false;
    state_.shutdown = false;
    state_.nmi_pending = false;
    state_.dr[6] = 0xffff0ff0u;
    state_.dr[7] = 0x00000400u;
    debug_suppress_ = false;
    debug_pending_ = 0;
    clear_prefixes();
    flush_tlb();
    ldt_base_ = ldt_limit_ = 0;
    tr_base_ = tr_limit_ = 0;
    tr_selector_ = 0;
    apic_base_ = 0xfee00000;
    msr_.fill(0);
    perf_.fill(0);
    mcg_status_ = 0;
    mc_ctl_.fill(0); mc_status_.fill(0); mc_addr_.fill(0); mc_misc_.fill(0);
    last_interrupt_ = 0;
    last_opcode_ = 0;
    flush_decode_cache();
}

// ---------------------------------------------------------------------------
// Decode cache
// ---------------------------------------------------------------------------

void Cpu::flush_decode_cache() {
    // Only the cache arrays and the page-generation table are cleared: an
    // instruction in flight (recording or replaying) keeps its scratch entry,
    // so a flush triggered mid-instruction (A20 toggled from an OUT) cannot
    // corrupt execution.  Its entry is then unreachable because the reset
    // generation table never matches the recorded generations.
    DecodeCacheEntry active{};
    DecodeCacheEntry* active_ptr = nullptr;
    if (dcache_hit_ && dcache_hit_ >= dcache_.get() &&
        dcache_hit_ < dcache_.get() + dcache_slots_) {
        active = *dcache_hit_; // rare: only when a flush races a replay
        active_ptr = const_cast<DecodeCacheEntry*>(dcache_hit_);
    }
    std::fill_n(dcache_.get(), dcache_slots_, DecodeCacheEntry{});
    std::fill_n(page_gen_.get(), page_gen_slots_, PageGen{});
    std::fill_n(dcache_next_.get(), dcache_slots_, kNoDcacheLink);
    std::fill_n(code_page_.get(), page_gen_slots_, u8(0));
    if (active_ptr) *active_ptr = active;
    dcache_epoch_ = 1;
    dcache_hits_ = 0;
    dcache_misses_ = 0;
    dcache_cur_ = 0;
    dcache_mrm_idx_ = 0;
    dcache_prefix_state_ = 0xffffu;
    block_watch_count_ = 0;
    block_watch_hit_ = false;
    if (jit_) jit_->reset();
    if (dcache_hot_) std::fill_n(dcache_hot_.get(), dcache_slots_, u16(0));
}

u32 Cpu::dcache_context() const {
    const u32 mode = state_.mode == CpuMode::protected_mode   ? 1u
                     : state_.mode == CpuMode::virtual86 ? 2u
                                                          : 0u;
    const u32 d = (state_.seg[unsigned(SegReg::cs)].flags & 0x40u) ? 1u : 0u;
    const u32 smm = state_.smm ? 1u : 0u;
    return mode | (smm << 2) | (d << 3) | (u32(state_.seg[unsigned(SegReg::cs)].selector) << 4);
}

u32 Cpu::page_gen(u32 phys) const {
    const u32 page = phys >> 12;
    const PageGen& g = page_gen_[page & (page_gen_slots_ - 1)];
    return g.tag == page ? g.gen : 0;
}

void Cpu::bump_page_gen(u32 phys) {
    const u32 page = phys >> 12;
    PageGen& g = page_gen_[page & (page_gen_slots_ - 1)];
    if (g.tag == page) ++g.gen;
    else { g.tag = page; g.gen = ++dcache_epoch_; }
    if (g.gen == 0) g.gen = ++dcache_epoch_;
    if (dcache_epoch_ == 0) dcache_epoch_ = 1;
}

void Cpu::invalidate_code(u32 phys, u32 size) {
    if (size == 0) return;
    u32 page = phys >> 12;
    const u32 last = (phys + size - 1) >> 12;
    for (;;) {
        // Only pages that actually hold a cached decode need a generation
        // bump; a store into plain data (stack, heap, video RAM) would
        // otherwise pay the bump on every write.  The store self-mod watch of
        // the block executor rides on the same check.
        const u32 m = page & (page_gen_slots_ - 1);
        if (code_page_[m]) {
            // Block self-mod watch: is the written page one of the pages the
            // currently running block decodes from?  Checked only here (on a
            // code-page write), never on the per-instruction path.
            for (u32 i = 0; i < block_watch_count_; ++i) {
                if (block_watch_pages_[i] == page) {
                    block_watch_hit_ = true;
                    stop(kStopWatch);
                    break;
                }
            }
            bump_page_gen(page << 12);
        }
        if (page == last) break;
        ++page;
    }
}

u16 Cpu::pack_prefixes() const {
    u16 p = 0;
    if (opsize32_) p |= 0x01;
    if (addrsize32_) p |= 0x02;
    if (rep_) p |= 0x04;
    if (repne_) p |= 0x08;
    if (lock_) p |= 0x10;
    if (seg_override_) p |= 0x20 | (u16(u8(*seg_override_)) << 6); // 3 bits: es..gs
    return p;
}

void Cpu::apply_prefixes(u16 p) {
    opsize32_ = (p & 0x01) != 0;
    addrsize32_ = (p & 0x02) != 0;
    rep_ = (p & 0x04) != 0;
    repne_ = (p & 0x08) != 0;
    lock_ = (p & 0x10) != 0;
    // The prefix bytes themselves are not re-parsed on a replay, so the
    // "already seen" latches must be set to match the end of prefix decoding.
    opsize_prefix_seen_ = true;
    addrsize_prefix_seen_ = true;
    if (p & 0x20) seg_override_ = SegReg((p >> 6) & 7);
    else seg_override_.reset();
}

// The decode-time page-directory: paging off makes everything identity
// mapped, so CR3 is irrelevant and normalized to 0.
u32 Cpu::decode_cr3() const {
    return (state_.cr0 & 0x80000000u) ? (state_.cr3 & ~0xfffu) : 0;
}

// Physical address of the instruction following `e`, whose linear start is
// `instr_start` and fall-through address `fall_eip`.  Inside one linear page
// the physical layout is contiguous; a boundary crossing is signalled by
// returning e.phys0 (the caller re-translates in that case).
static u32 next_phys_of(const DecodeCacheEntry& e, u32 instr_start, u32 fall_eip) {
    if ((instr_start & ~0xfffu) != (fall_eip & ~0xfffu)) return e.phys0;
    return e.page_count == 2
        ? e.phys1 + (e.len - (0x1000u - (e.phys0 & 0xfffu)))
        : e.phys0 + e.len;
}

u32 Cpu::dcache_slot(u32 phys, u64 key2) const {
    // Direct-mapped slot from a cheap shift/xor mix.  Folding the upper
    // address bits into the low ones keeps page-aligned code (protected-mode
    // segment bases) spread over the whole table, and the context term
    // separates aliased code (same bytes executed in different
    // modes/segments).  No multiply: the lookup runs on every instruction.
    return (phys ^ (phys >> dcache_shift_) ^ u32(key2)) & (dcache_slots_ - 1);
}

u32 Cpu::dcache_lookup() {
    dcache_replay_ = false;
    dcache_record_ = false;
    dcache_hit_ = nullptr;
    dcache_cur_ = 0;
    dcache_mrm_idx_ = 0;
    dcache_imm_idx_ = 0;
    if (!dcache_lookup_enabled_) return kNoDcacheLink; // disabled: exact pre-cache execution path
    const auto& cs = state_.seg[unsigned(SegReg::cs)];
    dcache_mask_ = state_.mode == CpuMode::protected_mode ? 0xffffffffu : 0xffffu;
    const u32 off = state_.eip & dcache_mask_;
    // The first fetch checks the code limit before touching the page tables;
    // replicate that order here so the same fault is delivered as #GP.
    if (state_.mode == CpuMode::protected_mode && off > cs.limit) exception_gp(0);
    const u32 lin = cs.base + off;
    // Key on the bus-level physical address: the A20 gate changes which
    // memory the bytes come from, so mask it exactly like the bus does.
    const u32 phys = translate(lin, false) & (state_.a20 ? 0xffffffffu : ~(1u << 20));
    const u32 ctx = dcache_context();
    const u32 idx = dcache_slot(phys, ctx);
    const u64 key2 = (u64(cs.limit) << 32) | ctx;
    const DecodeCacheEntry& e = dcache_[idx];
    const u32 cr3 = decode_cr3();
    if (e.phys0 == phys && e.cr3 == cr3 && e.key2 == key2 && e.len != 0 &&
        e.gen0 == page_gen(e.phys0) &&
        (e.page_count == 1 || e.gen1 == page_gen(e.phys1))) {
        ++dcache_hits_;
        return idx;
    }
    // Cache miss: decode and record this execution.
    pending_ = DecodeCacheEntry{};
    pending_.phys0 = phys;
    pending_.gen0 = page_gen(phys);
    pending_.cr3 = cr3;
    pending_.page_count = 1;
    pending_.key2 = key2;
    dcache_record_ = true;
    ++dcache_misses_;
    return kNoDcacheLink;
}

void Cpu::dcache_arm_hit(u32 idx) {
    // Cache hit: execute from the recorded decode, pointing straight
    // into the cache array (no per-instruction copy).  EIP advances over
    // the whole instruction at once: the replayed fetches are pure
    // buffer reads, and relative branches computed by the handlers as
    // eip+disp still resolve against the instruction end, exactly as on
    // the decode path.
    const DecodeCacheEntry& e = dcache_[idx];
    dcache_hit_ = &e;
    dcache_replay_ = true;
    dcache_record_ = false;
    dcache_cur_ = e.opcode_ofs;
    dcache_mrm_idx_ = 0;
    dcache_imm_idx_ = 0;
    // Flat-mode code usually repeats the same (default) prefix word on every
    // instruction; only a change needs the latch stores.
    if (e.prefixes != dcache_prefix_state_) {
        set_prefix_state(e.prefixes);
        dcache_prefix_state_ = e.prefixes;
    }
    state_.eip = (state_.eip & ~dcache_mask_) | ((state_.eip + e.len) & dcache_mask_);
    if (e.opcode_ofs) cycles_ += 2 * int(e.opcode_ofs);
}

void Cpu::dcache_begin() {
    const u32 idx = dcache_lookup();
    if (idx != kNoDcacheLink) dcache_arm_hit(idx);
}

// Minimal arming for entries that execute straight from the decoded record:
// no replay cursor, no ModRM/immediate indices, no record flag.  Blocks only
// run in protected mode, so the EIP advance needs no 16-bit mask.
void Cpu::dcache_arm_lean(u32 idx) {
    const DecodeCacheEntry& e = dcache_[idx];
    dcache_hit_ = nullptr;
    dcache_replay_ = false;
    dcache_record_ = false;
    if (e.prefixes != dcache_prefix_state_) {
        set_prefix_state(e.prefixes);
        dcache_prefix_state_ = e.prefixes;
    }
    state_.eip += e.len;
    if (e.opcode_ofs) cycles_ += 2 * int(e.opcode_ofs);
}

void Cpu::set_prefix_state(u16 p) {
    // The replay path never re-parses prefix bytes, so the "already seen"
    // latches are always at their end-of-decode values.
    opsize32_ = (p & 0x01u) != 0;
    addrsize32_ = (p & 0x02u) != 0;
    rep_ = (p & 0x04u) != 0;
    repne_ = (p & 0x08u) != 0;
    lock_ = (p & 0x10u) != 0;
    if (p & 0x20u) seg_override_ = SegReg((p >> 6) & 7);
    else seg_override_.reset();
    opsize_prefix_seen_ = true;
    addrsize_prefix_seen_ = true;
}

void Cpu::dcache_mark_code(const DecodeCacheEntry& e) {
    const u32 mask = page_gen_slots_ - 1;
    code_page_[(e.phys0 >> 12) & mask] = 1;
    if (e.page_count == 2) code_page_[(e.phys1 >> 12) & mask] = 1;
}

u32 Cpu::dcache_commit() {
    if (!dcache_record_) return kNoDcacheLink;
    dcache_record_ = false;
    if (pending_.len == 0) return kNoDcacheLink;
    const u32 idx = dcache_slot(pending_.phys0, u32(pending_.key2));
    pending_.lean_tag = dcache_lean_tag(pending_);
    dcache_[idx] = pending_;
    dcache_mark_code(pending_);
    return idx;
}

// ---------------------------------------------------------------------------
// Block executor
// ---------------------------------------------------------------------------

bool Cpu::can_block() const {
    if (g_no_blocks < 0) g_no_blocks = std::getenv("OLDBOX_NO_BLOCKS") ? 1 : 0;
    if (g_no_blocks) return false;
    // The block executor needs the per-instruction interrupt model of step()
    // to collapse into its cheap gate (IF AND PIC line), which holds only
    // without the VME/PVI VIF games and outside SMM.  Debug facilities,
    // tracing and the standalone-CPU mode (no wired PIC line) stay on the
    // legacy path so their exact per-instruction semantics are untouched.
    return dcache_lookup_enabled_ && irq_line_known_ && !trace_ && !memory_logging_ &&
           state_.mode == CpuMode::protected_mode && (state_.cr4 & 3u) == 0 && !state_.smm &&
           !state_.halted && !state_.shutdown && !state_.nmi_pending && !state_.smi_pending &&
           apic_vectors_.empty() && !ss_inhibit_ && !sti_inhibit_ &&
           (state_.dr[7] & 0x000000ffu) == 0 && // no breakpoints armed (reset DR7 is 0x400)
           (state_.eflags & (TF | RF)) == 0;
}

bool Cpu::chain_breaks(const DecodeCacheEntry& e) {
    // Instructions that can change the execution context while still falling
    // through never link a fall-through, so blocks always end on them.
    // Transfers that move EIP (jumps, calls, returns, interrupts) need no
    // entry here: the fall-through check ends the block on them anyway.
    const u8 op = e.opcode;
    if (op == 0xcc || op == 0xcd || op == 0xce) return true; // int3/int/into
    if (op == 0x0f) {
        const u8 op2 = e.bytes[e.opcode_ofs + 1];
        switch (op2) {
        case 0x00: case 0x01:            // group 6/7: lldt/ltr/lgdt/lidt/lmsw/invlpg
        case 0x06: case 0x08: case 0x09: // clts/invd/wbinvd
        case 0x20: case 0x22: case 0x23: // mov to/from CR/DR: paging and debug state
        case 0xaa:                       // rsm
            return true;
        default:
            return false;
        }
    }
    return false;
}

u32 Cpu::dcache_link_fallthrough(u32 idx, u32 next_phys, u64 key2) {
    if (chain_breaks(dcache_[idx])) { ++g_block_stats.lk_chain; return kNoDcacheLink; }
    const u32 next = dcache_slot(next_phys, u32(key2));
    const DecodeCacheEntry& e2 = dcache_[next];
    if (e2.len == 0) { ++g_block_stats.lk_empty; return kNoDcacheLink; }
    if (e2.phys0 != next_phys) { ++g_block_stats.lk_phys; return kNoDcacheLink; }
    if (e2.cr3 != dcache_[idx].cr3) { ++g_block_stats.lk_cr3; return kNoDcacheLink; }
    if (e2.key2 != key2) { ++g_block_stats.lk_key; return kNoDcacheLink; }
    if (e2.gen0 != page_gen(e2.phys0) ||
        (e2.page_count == 2 && e2.gen1 != page_gen(e2.phys1))) { ++g_block_stats.lk_gen; return kNoDcacheLink; }
    dcache_next_[idx] = next;
    return next;
}

u32 Cpu::block_enter(u32 target_eip) {
    // Resolve a taken relative transfer to a cached slot without returning to
    // step().  The fault checks mirror dcache_lookup: a fetch fault at the
    // target belongs to the target instruction, and the caller has already
    // pointed opcode_ip_ at it.
    if (!dcache_lookup_enabled_) return kNoDcacheLink;
    const auto& cs = state_.seg[unsigned(SegReg::cs)];
    dcache_mask_ = state_.mode == CpuMode::protected_mode ? 0xffffffffu : 0xffffu;
    const u32 off = target_eip & dcache_mask_;
    if (state_.mode == CpuMode::protected_mode && off > cs.limit) return kNoDcacheLink;
    const u32 lin = cs.base + off;
    const u32 phys = translate(lin, false) & (state_.a20 ? 0xffffffffu : ~(1u << 20));
    const u32 ctx = dcache_context();
    const u32 idx = dcache_slot(phys, ctx);
    const u64 key2 = (u64(cs.limit) << 32) | ctx;
    const u32 cr3 = decode_cr3();
    const DecodeCacheEntry& e = dcache_[idx];
    if (e.phys0 != phys || e.cr3 != cr3 || e.key2 != key2 || e.len == 0 ||
        e.gen0 != page_gen(e.phys0) ||
        (e.page_count == 2 && e.gen1 != page_gen(e.phys1))) return kNoDcacheLink;
    ++dcache_hits_;
    return idx;
}

void Cpu::run_block() {
    // First instruction.  A miss decodes through the legacy path (whose
    // faults step() already handles); a hit is validated by the lookup and
    // armed by the loop below.
    u32 idx = dcache_lookup();
    const u64 instr_at_entry = state_.instructions;
    ++g_block_stats.runs;
    auto end_stats = [&]() { g_block_stats.instrs += state_.instructions - instr_at_entry; };
    u64 key2 = 0;
    u32 cur_page = 0xffffffffu;
    u32 budget = kMaxBlockInstructions;
    bool jit_cold = false; // a JIT dispatch miss: retry the dispatcher after 8 instructions
    // Function scope: the interpreter loop re-enters the JIT dispatch via the
    // JitDispatch label (a compile attempt may have produced a unit for the
    // current eip), so these cannot live inside the dispatch block.
    bool ran_any = false;
    const u64 ins_at_dispatch = state_.instructions;
    block_watch_count_ = 0;
    block_watch_hit_ = false;
    clear_stop(kStopWatch);
    if (idx == kNoDcacheLink) {
        execute_one();
        idx = dcache_commit();
        if (last_opcode_ != 0xcf && last_opcode_ != 0x0faau) state_.eflags &= ~RF;
        finish_instruction();
        tick_check();
        if (idx == kNoDcacheLink) { end_stats(); return; }
        const DecodeCacheEntry& e0 = dcache_[idx];
        key2 = e0.key2;
        // Fall-through from the freshly decoded instruction: same linear
        // page links by physical contiguity, a linear page boundary
        // re-translates (identical to the in-loop chain below; under paging
        // phys0+len would point at an unrelated page).
        const u32 mask = dcache_mask_;
        const u32 start = opcode_ip_;
        const u32 fall = (start & ~mask) | ((start + e0.len) & mask);
        if (state_.eip != fall) { end_stats(); return; }
        u32 next = kNoDcacheLink;
        if ((start & ~0xfffu) == (fall & ~0xfffu)) {
            const u32 next_phys = e0.page_count == 2
                ? e0.phys1 + (e0.len - (0x1000u - (e0.phys0 & 0xfffu)))
                : e0.phys0 + e0.len;
            next = dcache_link_fallthrough(idx, next_phys, key2);
        } else {
            opcode_ip_ = fall;
            next = block_enter(fall);
        }
        if (next == kNoDcacheLink) { end_stats(); return; }
        idx = next;
        if (state_.instructions >= ins_stop_) { end_stats(); return; }
    } else {
        key2 = dcache_[idx].key2;
        // Native-code unit: entry validation (generations, EIP anchor, gates),
        // then run compiled units back to back while the next anchor matches
        // the EIP the previous unit left behind; the per-unit gates keep
        // interrupt and tick parity with the interpreter.  Falling back to
        // the interpretive loop below is always allowed: it re-validates the
        // anchor itself, so a unit that made no progress cannot wedge the
        // dispatcher (the interpreter executes at least one instruction).
        if (jit_enabled_ && jit_) {
JitDispatch:
            for (;;) {
                // budget: same 1024-instruction limit as the interpretive loop
                if (state_.instructions - ins_at_dispatch >= 1024u) break;
                if (state_.instructions >= ins_stop_) break; // test hook: unit-boundary stop
                JitUnit* u = jit_->unit(idx);
                if (!u || block_stop_ != 0 || irq_line_ || ss_inhibit_ || sti_inhibit_ ||
                    !u->valid(*this)) {
                    if (u == nullptr && idx < dcache_slots_ && !jit_->full() &&
                        ++dcache_hot_[idx] >= 64u) {
                        dcache_hot_[idx] = 0;
                        jit_->compile(idx);
                    }
                    // Only 8 interpreted instructions before the dispatcher
                    // retries: units whose entry the flow passes through must
                    // be picked up promptly, not after 1024 interpreted ones.
                    budget = 8;
                    jit_cold = true;
                    break;
                }
                sync_flags();
                ++g_jit_runs;
                ran_any = true;
                if (std::getenv("OLDBOX_JIT_TRACE"))
                    std::fprintf(stderr, "jit run slot=%u eip=%08x end=%08x\n",
                                 u->first_slot, u->eip_start, u->eip_end);
                if (tick_check()) { budget = 8; jit_cold = true; break; } // tick boundary: interpreter handles
                if (!jit_->call_trapped(this, u)) {
                    // The generated code faulted: drop the unit, rewind to
                    // the anchor and let the interpreter re-execute it.
                    std::fprintf(stderr, "JIT: fault inside unit slot=%u eip_start=%08x, guest eip=%08x\n",
                                 u->first_slot, u->eip_start, state_.eip);
                    jit_->drop(u->first_slot);
                    state_.eip = u->eip_start;
                    state_.cycles += 1;
                    budget = 8;
                    jit_cold = true;
                    break;
                }
                // The unit keeps the exact per-instruction model itself.
                if (idx < dcache_slots_) dcache_hot_[idx] = 0;
                block_watch_count_ = 0;
                block_watch_hit_ = false;
                clear_stop(kStopWatch);
                // locate the decode slot of the instruction the unit ended at
                const u32 eip = state_.eip;
                const auto& cs = state_.seg[unsigned(SegReg::cs)];
                const u32 lin = cs.base + eip;
                const u32 phys = translate(lin, false) & (state_.a20 ? 0xffffffffu : ~0x100000u);
                const u32 c2 = dcache_context();
                const u64 k2 = (u64(cs.limit) << 32) | c2;
                const u32 next_idx = dcache_slot(phys, c2);
                const DecodeCacheEntry& e2 = dcache_[next_idx];
                if (e2.len == 0 || e2.phys0 != phys || e2.cr3 != decode_cr3() ||
                    e2.key2 != k2 || e2.gen0 != page_gen(e2.phys0)) {
                    budget = 8;
                    jit_cold = true;
                    break;
                }
                idx = next_idx;
            }
            if (ran_any) {
                // Units executed at least one instruction each; materialize
                // any pending lazy flags so the caller always sees current
                // EFLAGS, then return with instruction boundaries exact.
                sync_flags();
                end_stats();
                return;
            }
            // nothing ran: fall through, `idx` still anchors state_.eip and
            // the interpretive loop below executes this instruction.
        }
    }
    for (;;) {
        if (state_.instructions >= ins_stop_) { end_stats(); return; }
        DecodeCacheEntry& e = dcache_[idx];
        // Per-page work, once per page per pass: generation validation and
        // registering the page with the self-modification watch.
        const u32 pg = e.phys0 >> 12;
        if (pg != cur_page) {
            if (e.gen0 != page_gen(e.phys0) ||
                (e.page_count == 2 && e.gen1 != page_gen(e.phys1))) break;
            bool watched = false;
            for (u32 i = 0; i < block_watch_count_; ++i)
                if (block_watch_pages_[i] == pg) { watched = true; break; }
            if (!watched) {
                // Every page the block decodes from must stay in the watch
                // set; once it is full a new page would be unguarded against
                // self-modification, so the block ends here instead.
                if (block_watch_count_ >= kMaxBlockWatchPages) break;
                block_watch_pages_[block_watch_count_++] = pg;
            }
            cur_page = pg;
        }
        cycles_ = 0;
        const u32 instr_start = state_.eip;
        opcode_ip_ = instr_start;
        // Copy the chain-relevant fields: the handler call may write memory,
        // so the compiler would otherwise treat the entry as mutable.
        const u32 e_len = e.len;
        const u32 e_phys0 = e.phys0;
        const u32 e_page2 = e.page_count;
        const u32 e_cr3 = e.cr3;
        const u8 e_tag = e.lean_tag;
        const u64 t0 = (++g_block_stats.ph_n & 63) == 1 ? __rdtsc() : 0;
        if (e_tag) dcache_arm_lean(idx);
        else {
            dcache_arm_hit(idx);
            // The debug PC ring keeps step() granularity only on the legacy
            // path; a block records its entry point once per run_block call.
            pc_ring_[pc_ring_pos_++ & 63u] = (u32(state_.seg[1].selector) << 16) | (instr_start & 0xffffu);
        }
        const u64 t1 = t0 ? __rdtsc() : 0;
        if (std::getenv("OLDBOX_BLK_TRACE"))
            std::fprintf(stderr, "blk ins=%llu eip=%04x->%04x tag=%u op=%02x idx=%u budget=%u\n",
                         (unsigned long long)state_.instructions, instr_start, state_.eip,
                         e_tag, e.opcode, idx, budget);
        try {
            if (e_tag) dcache_lean_execute(e);
            else execute_one();
        } catch (const CpuException& ex) {
            // Restart the faulting instruction, exactly like the legacy step():
            // handle_exception rewinds EIP to opcode_ip_.
            opcode_ip_ = instr_start;
            ++g_block_stats.exceptions;
            handle_exception(ex.vector, ex.error, ex.has_error);
            finish_instruction();
            end_stats();
            return;
        } catch (const std::exception& ex) {
            debug_pending_ = 0;
            logf(LogLevel::error, "cpu", "fatal at {:04x}:{:08x}: {}",
                 state_.seg[unsigned(SegReg::cs)].selector, instr_start, ex.what());
            state_.shutdown = true; stop(kStopShutdown);
            finish_instruction();
            end_stats();
            return;
        }
        // debug_pending_ can never be set inside a block (DR7 is disarmed at
        // entry and MOV DR ends blocks), so only RF needs the one-instruction
        // lifetime treatment here.
        if (state_.eflags & RF) {
            if (last_opcode_ != 0xcf && last_opcode_ != 0x0faau) state_.eflags &= ~RF;
        }
        const u64 t2 = t0 ? __rdtsc() : 0;
        finish_instruction();
        if ((state_.instructions & 0x3ff) == 0) {
            if (e.opcode == 0x0f && e.len >= 2)
                ++g_block_stats.op_sample[256u + e.bytes[e.opcode_ofs + 1]];
            else if (e.opcode == 0x8e && e.mrm_count == 1)
                ++g_block_stats.op_sample[768u + e.mrm[0].reg_field];
            else
                ++g_block_stats.op_sample[e.opcode];
            ++g_block_stats.op_total;
            const u32 sel = state_.seg[1].selector;
            u32 k = 0;
            for (; k < g_block_stats.cs_n; ++k)
                if (g_block_stats.cs_ids[k] == sel) break;
            if (k == g_block_stats.cs_n && g_block_stats.cs_n < 8) {
                g_block_stats.cs_ids[k] = sel;
                ++g_block_stats.cs_n;
            }
            if (k < 8) ++g_block_stats.cs_sample[k];
        }
        tick_check();
        if (t0) {
            g_block_stats.ph_a += t1 - t0;
            g_block_stats.ph_b += t2 - t1;
            g_block_stats.ph_c += __rdtsc() - t2;
        }
        if (--budget == 0) {
            ++g_block_stats.br_budget;
            if (jit_cold && jit_enabled_ && jit_) {
                // EIP already names the next instruction (the arm advanced it
                // past the one just executed, and a taken jcc rewrote it to
                // its target), while idx still names the executed slot.
                // Re-resolve the chain position from EIP before handing
                // control to the dispatcher, or the next dispatch executes
                // the wrong decode.
                opcode_ip_ = state_.eip;
                idx = block_enter(state_.eip);
                cur_page = ~0u;
                block_watch_count_ = 0;
                if (idx != kNoDcacheLink) goto JitDispatch;
            }
            break;
        }
        // --- gates: anything that needs the full step() machinery ----------
        // dr7 and mode cannot change while falling through a block (MOV DR,
        // LMSW and the CR writes are chain-breaking; protected-mode POPF
        // cannot flip the mode), so the stop byte, the interrupt line/IF pair
        // and the single-step flags are the only per-instruction tests.
        if (block_stop_) {
            if (block_stop_ & kStopWatch) { ++g_block_stats.br_watch; break; }
            ++g_block_stats.br_gate;
            break;
        }
        {
            const u32 efl = state_.eflags;
            if (irq_line_ && (efl & IF)) { ++g_block_stats.br_irq; break; }
            if (efl & (TF | RF)) {
                if (efl & TF) { ++g_block_stats.br_tf; break; }
                if (last_opcode_ != 0xcf && last_opcode_ != 0x0faau) state_.eflags &= ~RF;
            }
        }
        // --- fall-through chain --------------------------------------------
        const u32 mask = dcache_mask_;
        const u32 fall_eip = (instr_start & ~mask) | ((instr_start + e_len) & mask);
        if (state_.eip == fall_eip) {
            if ((instr_start & ~0xfffu) == (fall_eip & ~0xfffu)) {
                // Same linear page: the physical layout is contiguous.
                const u32 next_phys = e_page2 == 2
                    ? dcache_[idx].phys1 + (e_len - (0x1000u - (e_phys0 & 0xfffu)))
                    : e_phys0 + e_len;
                u32 next = dcache_next_[idx];
                if (next != kNoDcacheLink) {
                    const DecodeCacheEntry& e2 = dcache_[next];
                    if (e2.phys0 == next_phys && e2.cr3 == e.cr3 && e2.key2 == key2) {
                        idx = next;
                        continue;
                    }
                    // Stale link: the slot was evicted by a hash collision.
                    // Drop it and link anew right away.
                    dcache_next_[idx] = kNoDcacheLink;
                    ++g_block_stats.lk_stale;
                    next = kNoDcacheLink;
                }
                next = dcache_link_fallthrough(idx, next_phys, key2);
                if (next != kNoDcacheLink) {
                    const DecodeCacheEntry& e2 = dcache_[next];
                    if (e2.phys0 == next_phys && e2.cr3 == e_cr3 && e2.key2 == key2) {
                        idx = next;
                        continue;
                    }
                }
            } else {
                // Linear page boundary: the next physical address comes from
                // the current mapping, so re-translate every time (a fetch
                // fault here belongs to the next instruction).  The link is
                // deliberately not cached: a PTE edit or remap would make a
                // cached one silently stale, and crossings are rare.
                if (g_no_cross < 0) g_no_cross = std::getenv("OLDBOX_NO_CROSS") ? 1 : 0;
                if (g_no_cross) break;
                opcode_ip_ = fall_eip;
                const u32 next = block_enter(fall_eip);
                if (next != kNoDcacheLink) {
                    const DecodeCacheEntry& e2 = dcache_[next];
                    if (e2.cr3 == e_cr3 && e2.key2 == key2) {
                        idx = next;
                        continue;
                    }
                }
            }
            ++g_block_stats.br_fall;
            if ((g_block_stats.br_fall & 1023) == 1 && g_block_stats.fall_n < 32)
                g_block_stats.fall_eip[g_block_stats.fall_n++] =
                    (u64(state_.seg[1].selector) << 48) | (u64(instr_start) << 16) | e.len;
            break;
        }
        // --- taken relative transfer ---------------------------------------
        // jcc/jmp rel/call rel/loop have static targets: continue the block at
        // the destination instead of returning to step().  Dynamic transfers
        // (ret, jmp reg/mem, int, ...) end the block here.
        switch (e.lean_tag) {
        case 6:  // jcc rel8
        case 19: // jmp rel8
        case 20: // jmp rel32/16
        case 21: // call rel
        case 41: // 0F jcc rel
        case 48: // loop/jcxz
            break;
        default:
            ++g_block_stats.br_dyn;
            block_watch_count_ = 0;
            block_watch_hit_ = false;
            clear_stop(kStopWatch);
            end_stats();
            return;
        }
        // Taken relative transfer: resolve the target through the TLB (a
        // fetch fault at the target is the target's fault).
        opcode_ip_ = state_.eip;
        idx = block_enter(state_.eip);
        cur_page = 0xffffffffu;
        if (idx == kNoDcacheLink) { ++g_block_stats.br_nolink; break; }
    }
    block_watch_count_ = 0;
    block_watch_hit_ = false;
    clear_stop(kStopWatch);
    end_stats();
}

// Classifies an opcode for the lean (fully pre-parsed) execution path, or 0
// when the instruction must go through the generic replay.
u8 Cpu::dcache_lean_tag(const DecodeCacheEntry& e) const {
    const u8 op = e.opcode;
    if (op <= 0x3b && (op & 7u) <= 3u) return 1;                  // ALU r/m
    if (op <= 0x3d && ((op & 7u) == 4u || (op & 7u) == 5u)) return 2; // ALU acc,imm
    if (op >= 0x40 && op <= 0x4f) return 3;                      // inc/dec reg
    if (op >= 0x50 && op <= 0x57) return 4;                      // push reg
    if (op >= 0x58 && op <= 0x5f) return 5;                      // pop reg
    if (op >= 0x70 && op <= 0x7f) return 6;                      // jcc rel8
    if (op >= 0x80 && op <= 0x83) return 7;                      // group 1
    if (op == 0x84 || op == 0x85) return 8;                      // test r/m
    if (op >= 0x88 && op <= 0x8b) return 9;                      // mov r/m
    if (op == 0x90) return 10;                                   // nop
    if (op >= 0x91 && op <= 0x97) return 11;                     // xchg eax,reg
    if (op >= 0xb0 && op <= 0xb7) return 12;                     // mov r8,imm8
    if (op >= 0xb8 && op <= 0xbf) return 13;                     // mov r,imm
    if (op == 0xc3) return 14;                                   // ret near
    if (op == 0x8d) return 15;                                   // lea
    if (op >= 0xa0 && op <= 0xa3) return 16;                     // mov moffs
    if (op == 0xa8 || op == 0xa9) return 17;                     // test acc,imm
    if (op == 0xc7) return 18;                                   // mov r/m,imm
    if (op == 0xeb) return 19;                                   // jmp rel8
    if (op == 0xe9) return 20;                                   // jmp rel
    if (op == 0xe8) return 21;                                   // call rel
    if (op == 0xcc) return 22;                                   // int3
    if (op == 0xcd) return 23;                                   // int imm8
    if (op == 0xf6 || op == 0xf7) return 24;                     // group 3
    if (op == 0xfe) return 25;                                   // group 4
    if (op == 0xff) return 26;                                   // group 5
    if (op == 0xc0 || op == 0xc1 || op == 0xd0 || op == 0xd1 || op == 0xd2 || op == 0xd3) return 27; // shifts
    if (op == 0x8f) return 28;                                   // pop r/m
    if (op == 0xc6) return 29;                                   // mov r/m8,imm8
    if (op == 0xc2) return 30;                                   // ret imm16
    if (op == 0xce) return 31;                                   // into
    if (op == 0xc9) return 32;                                   // leave
    if (op == 0xc8) return 33;                                   // enter
    if (op == 0xd4) return 34;                                   // aam
    if (op == 0xd5) return 35;                                   // aad
    if (op == 0x86 || op == 0x87) return 36;                     // xchg r/m
    if (op == 0x68) return 37;                                   // push imm
    if (op == 0x6a) return 38;                                   // push imm8
    if (op == 0x60 || op == 0x61) return 39;                     // pusha/popa
    if (op == 0x69 || op == 0x6b) return 47;                     // imul r,r/m,imm
    if (op >= 0xe0 && op <= 0xe3) return 48;                     // loop/jcxz
    if (op == 0x9c || op == 0x9d) return 49;                     // pushf/popf
    if (op == 0x98 || op == 0x99) return 50;                     // cbw/cwd/cdq
    if (op == 0x9e || op == 0x9f) return 51;                     // sahf/lahf
    if (op == 0xd7) return 52;                                   // xlat
    if (op == 0x0f) {
        const u8 op2 = e.bytes[e.opcode_ofs + 1];
        const bool locked = (e.prefixes & 0x10) != 0;
        if (op2 >= 0x40 && op2 <= 0x4f && !locked) return 40;    // cmovcc
        if (op2 >= 0x80 && op2 <= 0x8f && !locked) return 41;    // jcc rel
        if (op2 >= 0x90 && op2 <= 0x9f && !locked) return 42;    // setcc
        if (op2 == 0xaf && !locked) return 43;                   // imul r,r/m
        if ((op2 == 0xb6 || op2 == 0xb7 || op2 == 0xbe || op2 == 0xbf) && !locked) return 44; // movzx/movsx
        if (op2 >= 0xc8 && op2 <= 0xcf && !locked) return 45;    // bswap
        if ((op2 == 0xb0 || op2 == 0xb1)) return 46;             // cmpxchg (lock allowed)
        if ((op2 == 0xa0 || op2 == 0xa1 || op2 == 0xa8 || op2 == 0xa9) && !locked) return 54; // push/pop fs/gs
        if ((op2 == 0xa3 || op2 == 0xab || op2 == 0xb3 || op2 == 0xbb)) return 55; // bt family (lock allowed)
        if ((op2 == 0xa4 || op2 == 0xa5 || op2 == 0xac || op2 == 0xad) && !locked) return 56; // shld/shrd
        if ((op2 == 0x20 || op2 == 0x21) && !locked) return 57;  // mov r,cr/dr
        if ((op2 == 0x22 || op2 == 0x23) && !locked) return 58;  // mov cr/dr,r
        if (op2 == 0x31 && !locked) return 59;                   // rdtsc
    }
    return 0;
}

// Hot-subset execution straight from the decoded entry: no byte fetches, no
// ModRM re-parse, no opcode switch.  The operand templates and immediate
// slots were captured at decode time; the semantics of each block below are
// copied verbatim from the matching execute_one() cases.
void Cpu::dcache_lean_execute() {
    dcache_lean_execute(*dcache_hit_);
}

void Cpu::dcache_lean_execute(const DecodeCacheEntry& e) {
    const u8 op = e.opcode;
    last_opcode_ = op;
    cycles_ += 2;
    if (op == 0x02 && std::getenv("OLDBOX_LEAN_TRACE"))
        std::fprintf(stderr, "lean02 cpu=%p replay=%d eip=%08x eax_before=%08x\n",
                     (void*)this, int(dcache_replay_), opcode_ip_, state_.gpr[0]);
    if (lock_) {
        const bool alu_memory = op <= 0x31 && (op & 7) <= 1;
        if (!alu_memory && op != 0x0f && op != 0x80 && op != 0x81 && op != 0x82 && op != 0x83 &&
            op != 0x86 && op != 0x87 && op != 0xf6 && op != 0xf7 && op != 0xfe && op != 0xff)
            raise_exception(6);
    }
    auto ea = [&](const ModRmTemplate& t) -> u32 {
        if (t.addr_size == 2) {
            u32 off = modrm_offset_16(t.rm);
            if (t.mod == 0 && t.rm == 6) off = t.disp;
            else if (t.mod == 1 || t.mod == 2) off = (off + t.disp) & 0xffffu;
            return off;
        }
        u32 idx = 0;
        if (t.index_reg != 0xff) idx = state_.gpr[t.index_reg] << t.scale;
        u32 off = t.disp + idx;
        if (t.base_reg != 0xff) off += state_.gpr[t.base_reg];
        return off;
    };
    auto rm_read = [&](const ModRmTemplate& t, int size) -> u32 {
        if (t.is_register) return read_reg_index(t.rm, size);
        return read_mem(ea(t), size, SegReg(t.segment));
    };
    auto rm_write = [&](const ModRmTemplate& t, u32 v, int size) {
        if (t.is_register) write_reg_index(t.rm, v, size);
        else write_mem(ea(t), v, size, SegReg(t.segment));
    };
    auto imm_of = [&](u8 slot, int size) -> u32 {
        return e.imm_size[slot] == 4 ? e.imm[slot] : (e.imm[slot] & 0xffffu);
    };
    (void)imm_of;
    switch (e.lean_tag) {
    case 1: { // ALU r/m, 0x00-0x3B
        const int kind = op >> 3;
        const int size = (op & 1) ? opsize() : 1;
        const bool rm_dest = (op & 2) == 0;
        const ModRmTemplate& t = e.mrm[0];
        u32 a, b;
        if (rm_dest) { a = rm_read(t, size); b = read_reg_index(t.reg_field, size); }
        else { a = read_reg_index(t.reg_field, size); b = rm_read(t, size); }
        u32 r = 0;
        switch (kind) {
        case 0: r = a + b; lf_set(LfAdd, a, b, r, size); break;
        case 1: r = a | b; lf_set(LfLogic, a, b, r, size); break;
        case 2: { const u32 c = get_flag(CF) ? 1u : 0u; r = a + b + c; lf_set(LfAdd, a, b + c, r, size); break; }
        case 3: { const u32 c = get_flag(CF) ? 1u : 0u; r = a - b - c; lf_set(LfSub, a, b + c, r, size); break; }
        case 4: r = a & b; lf_set(LfLogic, a, b, r, size); break;
        case 5: r = a - b; lf_set(LfSub, a, b, r, size); break;
        case 6: r = a ^ b; lf_set(LfLogic, a, b, r, size); break;
        default: r = a - b; lf_set(LfSub, a, b, r, size); break;
        }
        if (kind != 7) {
            if (rm_dest) rm_write(t, r, size);
            else write_reg_index(t.reg_field, r, size);
        }
        break;
    }
    case 2: { // ALU acc,imm
        const int kind = op >> 3;
        const int size = (op & 1) ? opsize() : 1;
        const u32 imm = size == 1 ? e.bytes[e.len - 1]
                                  : (e.imm_size[0] == 4 ? e.imm[0] : (e.imm[0] & 0xffffu));
        const u32 a = size == 1 ? reg8(0) : (size == 2 ? reg16(0) : state_.gpr[0]);
        u32 r = 0;
        switch (kind) {
        case 0: r = a + imm; lf_set(LfAdd, a, imm, r, size); break;
        case 1: r = a | imm; lf_set(LfLogic, a, imm, r, size); break;
        case 2: { const u32 c = get_flag(CF) ? 1u : 0u; r = a + imm + c; lf_set(LfAdd, a, imm + c, r, size); break; }
        case 3: { const u32 c = get_flag(CF) ? 1u : 0u; r = a - imm - c; lf_set(LfSub, a, imm + c, r, size); break; }
        case 4: r = a & imm; lf_set(LfLogic, a, imm, r, size); break;
        case 5: r = a - imm; lf_set(LfSub, a, imm, r, size); break;
        case 6: r = a ^ imm; lf_set(LfLogic, a, imm, r, size); break;
        default: r = a - imm; lf_set(LfSub, a, imm, r, size); break;
        }
        if (kind != 7) {
            if (size == 1) set_reg8(0, u8(r)); else if (size == 2) set_reg16(0, u16(r)); else set_reg(0, r);
        }
        break;
    }
    case 3: { // inc/dec reg
        const int i = op & 7;
        const int size = opsize();
        const bool inc = op < 0x48;
        const u32 a = read_reg_index(i, size);
        const u32 r = inc ? a + 1 : a - 1;
        lf_set(inc ? LfInc : LfDec, a, 0, r, size);
        write_reg_index(i, r, size);
        break;
    }
    case 4: // push reg
        push_value(read_reg_index(op & 7, opsize()), opsize());
        break;
    case 5: // pop reg
        write_reg_index(op & 7, pop_value(opsize()), opsize());
        break;
    case 6: { // jcc rel8
        const i8 disp = i8(e.bytes[e.len - 1]);
        if (cond(op & 15)) state_.eip = near_ip(state_.eip + u32(i32(disp)));
        break;
    }
    case 7: { // group 1: 0x80-0x83
        const ModRmTemplate& t = e.mrm[0];
        const int size = (op == 0x80 || op == 0x82) ? 1 : opsize();
        u32 imm;
        if (op == 0x83) imm = u32(i32(i8(e.bytes[e.len - 1])));
        else if (size == 1) imm = e.bytes[e.len - 1];
        else imm = e.imm_size[0] == 4 ? e.imm[0] : (e.imm[0] & 0xffffu);
        const u32 a = rm_read(t, size);
        u32 r = 0;
        switch (t.reg_field) {
        case 0: r = a + imm; lf_set(LfAdd, a, imm, r, size); break;
        case 1: r = a | imm; lf_set(LfLogic, a, imm, r, size); break;
        case 2: { const u32 c = get_flag(CF) ? 1u : 0u; r = a + imm + c; lf_set(LfAdd, a, imm + c, r, size); break; }
        case 3: { const u32 c = get_flag(CF) ? 1u : 0u; r = a - imm - c; lf_set(LfSub, a, imm + c, r, size); break; }
        case 4: r = a & imm; lf_set(LfLogic, a, imm, r, size); break;
        case 5: r = a - imm; lf_set(LfSub, a, imm, r, size); break;
        case 6: r = a ^ imm; lf_set(LfLogic, a, imm, r, size); break;
        default: r = a - imm; lf_set(LfSub, a, imm, r, size); break;
        }
        if (t.reg_field != 7) rm_write(t, r, size);
        break;
    }
    case 8: { // test r/m
        const int size = (op & 1) ? opsize() : 1;
        const ModRmTemplate& t = e.mrm[0];
        const u32 a = rm_read(t, size);
        const u32 r = a & read_reg_index(t.reg_field, size);
        lf_set(LfLogic, a, r, r, size);
        break;
    }
    case 9: { // mov r/m
        const int size = (op & 1) ? opsize() : 1;
        const ModRmTemplate& t = e.mrm[0];
        if (op & 2) write_reg_index(t.reg_field, rm_read(t, size), size); // 8A/8B
        else rm_write(t, read_reg_index(t.reg_field, size), size);        // 88/89
        break;
    }
    case 10: // nop
        break;
    case 11: { // xchg eax,reg
        const int i = op & 7;
        const int size = opsize();
        u32 a = read_reg_index(0, size), b = read_reg_index(i, size);
        write_reg_index(0, b, size);
        write_reg_index(i, a, size);
        break;
    }
    case 12: // mov r8,imm8
        set_reg8(op & 7, e.bytes[e.len - 1]);
        break;
    case 13: { // mov r,imm
        const int size = opsize();
        write_reg_index(op & 7, e.imm_size[0] == 4 ? e.imm[0] : (e.imm[0] & 0xffffu), size);
        break;
    }
    case 14: { // ret near
        const u32 target = read_mem(stack_pointer(), opsize(), SegReg::ss);
        trace_control("RET", target, stack_pointer());
        state_.eip = pop_value(opsize());
        break;
    }
    case 15: { // lea
        const ModRmTemplate& t = e.mrm[0];
        if (t.is_register) raise_exception(6);
        write_reg_index(t.reg_field, ea(t), opsize());
        break;
    }
    case 16: { // mov moffs (0xA0-0xA3)
        const int size = (op & 1) ? opsize() : 1;
        const int asz = addrsize32_ ? 4 : 2;
        const u32 off = asz == 4 ? le32(e.bytes + e.len - 4) : le16(e.bytes + e.len - 2);
        const SegReg s = seg_override_.value_or(SegReg::ds);
        if (op < 0xa2) {
            const u32 v = read_mem(off, size, s);
            if (size == 1) set_reg8(0, u8(v)); else if (size == 2) set_reg16(0, u16(v)); else set_reg(0, v);
        } else {
            const u32 v = size == 1 ? reg8(0) : (size == 2 ? reg16(0) : state_.gpr[0]);
            write_mem(off, v, size, s);
        }
        break;
    }
    case 17: { // test acc,imm
        const int size = (op & 1) ? opsize() : 1;
        const u32 imm = size == 1 ? e.bytes[e.len - 1]
                                  : (e.imm_size[0] == 4 ? e.imm[0] : (e.imm[0] & 0xffffu));
        const u32 a = size == 1 ? reg8(0) : (size == 2 ? reg16(0) : state_.gpr[0]);
        const u32 r = a & imm;
        lf_set(LfLogic, a, r, r, size);
        break;
    }
    case 18: { // mov r/m,imm (C7)
        const int size = opsize();
        const ModRmTemplate& t = e.mrm[0];
        if (t.reg_field != 0) raise_exception(6);
        const u32 imm = e.imm_size[0] == 4 ? e.imm[0] : (e.imm[0] & 0xffffu);
        rm_write(t, imm, size);
        break;
    }
    case 19: { // jmp rel8
        const i8 rel = i8(e.bytes[e.len - 1]);
        const u32 target = near_ip(state_.eip + u32(i32(rel)));
        trace_control("JMP", target);
        state_.eip = target;
        break;
    }
    case 20: { // jmp rel
        const i32 rel = e.imm_size[0] == 4 ? i32(e.imm[0]) : i32(i16(u16(e.imm[0])));
        const u32 target = near_ip(state_.eip + u32(rel));
        trace_control("JMP", target);
        state_.eip = target;
        break;
    }
    case 21: { // call rel
        const i32 rel = e.imm_size[0] == 4 ? i32(e.imm[0]) : i32(i16(u16(e.imm[0])));
        const u32 target = near_ip(state_.eip + u32(rel));
        trace_control("CALL", target, stack_pointer());
        push_value(state_.eip, opsize());
        state_.eip = target;
        break;
    }
    case 22: // int3
        trace_control("INT3", 0, stack_pointer());
        software_interrupt(3);
        break;
    case 23: { // int imm8
        const u8 v = e.bytes[e.len - 1];
        trace_control("INT", v, stack_pointer());
        software_interrupt(v);
        break;
    }
    case 24: { // group 3 (F6/F7)
        const bool is8 = op == 0xf6;
        const int size = is8 ? 1 : opsize();
        const ModRmTemplate& t = e.mrm[0];
        const u32 a = rm_read(t, size);
        const u32 mask = size_mask(size);
        switch (t.reg_field) {
        case 0: case 1: {
            const u32 imm = is8 ? e.bytes[e.len - 1]
                                : (e.imm_size[0] == 4 ? e.imm[0] : (e.imm[0] & 0xffffu));
            set_logic(a & imm, size);
            break;
        }
        case 2: rm_write(t, ~a, size); break;
        case 3: { const u32 r = (0 - a) & mask; lf_set(LfSub, 0, a, r, size); rm_write(t, r, size); break; }
        case 4: {
            if (size == 1) { const u16 r = u16(u32(reg8(0)) * (a & 0xffu)); set_reg16(0, r); set_flag(CF, (r & 0xff00u) != 0); set_flag(OF, (r & 0xff00u) != 0); }
            else if (size == 2) { const u32 r = u32(reg16(0)) * (a & 0xffffu); set_reg16(0, u16(r)); set_reg16(2, u16(r >> 16)); set_flag(CF, (r >> 16) != 0); set_flag(OF, (r >> 16) != 0); }
            else { const u64 r = u64(state_.gpr[0]) * a; state_.gpr[0] = u32(r); state_.gpr[2] = u32(r >> 32); set_flag(CF, (r >> 32) != 0); set_flag(OF, (r >> 32) != 0); }
            break;
        }
        case 5: {
            if (size == 1) { const i16 r = i16(i8(reg8(0))) * i16(i8(u8(a))); set_reg16(0, u16(r)); set_flag(CF, r != i16(i8(u8(r)))); set_flag(OF, r != i16(i8(u8(r)))); }
            else if (size == 2) { const i32 r = i32(i16(reg16(0))) * i32(i16(u16(a))); set_reg16(0, u16(r)); set_reg16(2, u16(u32(r) >> 16)); set_flag(CF, r != i32(i16(u16(r)))); set_flag(OF, r != i32(i16(u16(r)))); }
            else { const i64 r = i64(i32(state_.gpr[0])) * i64(i32(a)); state_.gpr[0] = u32(r); state_.gpr[2] = u32(u64(r) >> 32); set_flag(CF, r != i64(i32(u32(r)))); set_flag(OF, r != i64(i32(u32(r)))); }
            break;
        }
        case 6: {
            if (a == 0) raise_exception(0);
            if (size == 1) { const u16 dividend = reg16(0); const u16 q = dividend / (a & 0xffu); const u16 rem = dividend % (a & 0xffu); if (q > 0xff) raise_exception(0); set_reg8(0, u8(q)); set_reg8(4, u8(rem)); }
            else if (size == 2) { const u32 dividend = (u32(reg16(2)) << 16) | reg16(0); const u32 q = dividend / (a & 0xffffu); const u32 rem = dividend % (a & 0xffffu); if (q > 0xffff) raise_exception(0); set_reg16(0, u16(q)); set_reg16(2, u16(rem)); }
            else { const u64 dividend = (u64(state_.gpr[2]) << 32) | state_.gpr[0]; const u64 q = dividend / a; if (q > 0xffffffffull) raise_exception(0); const u64 rem = dividend % a; state_.gpr[0] = u32(q); state_.gpr[2] = u32(rem); }
            break;
        }
        default: {
            if (a == 0) raise_exception(0);
            if (size == 1) { const i16 dividend = i16(reg16(0)); const i16 q = dividend / i16(i8(u8(a))); const i16 rem = dividend % i16(i8(u8(a))); if (q > 127 || q < -128) raise_exception(0); set_reg8(0, u8(q)); set_reg8(4, u8(rem)); }
            else if (size == 2) {
                const i32 dividend = i32((u32(reg16(2)) << 16) | reg16(0));
                const i32 divisor = i32(i16(u16(a)));
                if (dividend == std::numeric_limits<i32>::min() && divisor == -1) raise_exception(0);
                const i32 q = dividend / divisor; const i32 rem = dividend % divisor;
                if (q > 32767 || q < -32768) raise_exception(0);
                set_reg16(0, u16(q)); set_reg16(2, u16(rem));
            } else {
                const i64 dividend = i64((u64(state_.gpr[2]) << 32) | state_.gpr[0]);
                const i64 divisor = i64(i32(a));
                if (dividend == std::numeric_limits<i64>::min() && divisor == -1) raise_exception(0);
                const i64 q = dividend / divisor; const i64 rem = dividend % divisor;
                if (q > std::numeric_limits<i32>::max() || q < std::numeric_limits<i32>::min()) raise_exception(0);
                state_.gpr[0] = u32(q); state_.gpr[2] = u32(rem);
            }
            break;
        }
        }
        break;
    }
    case 25: { // group 4 (FE)
        const ModRmTemplate& t = e.mrm[0];
        const u32 a = rm_read(t, 1);
        if (t.reg_field == 0) { const u32 r = a + 1; lf_set(LfInc, a, 0, r, 1); rm_write(t, r, 1); }
        else if (t.reg_field == 1) { const u32 r = a - 1; lf_set(LfDec, a, 0, r, 1); rm_write(t, r, 1); }
        else raise_exception(6);
        break;
    }
    case 26: { // group 5 (FF)
        const int size = opsize();
        const ModRmTemplate& t = e.mrm[0];
        switch (t.reg_field) {
        case 0: { const u32 a = rm_read(t, size); const u32 r = a + 1; lf_set(LfInc, a, 0, r, size); rm_write(t, r, size); break; }
        case 1: { const u32 a = rm_read(t, size); const u32 r = a - 1; lf_set(LfDec, a, 0, r, size); rm_write(t, r, size); break; }
        case 2: {
            const u32 target = rm_read(t, size) & (size == 2 ? 0xffffu : 0xffffffffu);
            trace_control("CALLI", target, stack_pointer());
            push_value(state_.eip, size);
            state_.eip = target;
            break;
        }
        case 3: {
            if (t.is_register) exception_gp(0);
            const u32 off = ea(t);
            const u32 foff = read_mem(off, size, SegReg(t.segment));
            const u16 sel = u16(read_mem(off + u32(size), 2, SegReg(t.segment)));
            trace_control("CALLF", foff, stack_pointer());
            do_far_call(sel, foff, size);
            break;
        }
        case 4: {
            const u32 target = rm_read(t, size) & (size == 2 ? 0xffffu : 0xffffffffu);
            trace_control("JMPI", target);
            state_.eip = target;
            break;
        }
        case 5: {
            if (t.is_register) exception_gp(0);
            const u32 off = ea(t);
            const u32 foff = read_mem(off, size, SegReg(t.segment));
            const u16 sel = u16(read_mem(off + u32(size), 2, SegReg(t.segment)));
            trace_control("JMPF", foff);
            do_far_jump(sel, foff);
            break;
        }
        case 6: push_value(rm_read(t, size), size); break;
        default: raise_exception(6); break;
        }
        break;
    }
    case 27: { // group 2 shifts (C0/C1/D0-D3)
        const int size = (op == 0xc0 || op == 0xd0 || op == 0xd2) ? 1 : opsize();
        const ModRmTemplate& t = e.mrm[0];
        u32 count;
        if (op == 0xc0 || op == 0xc1) count = e.bytes[e.len - 1] & 0x1f;
        else if (op == 0xd0 || op == 0xd1) count = 1;
        else count = state_.gpr[1] & 0x1f;
        const u32 value = rm_read(t, size);
        const u32 mask = size_mask(size);
        const u32 msb = sign_bit(size);
        u32 r = value & mask;
        if (count != 0) {
            switch (t.reg_field) {
            case 0: { // ROL
                for (u32 i = 0; i < count; ++i) { r = ((r << 1) | (r >> (size * 8 - 1))) & mask; }
                set_flag(CF, (r & 1) != 0);
                if (count == 1) set_flag(OF, ((r & msb) != 0) != get_flag(CF));
                break;
            }
            case 1: { // ROR
                for (u32 i = 0; i < count; ++i) { r = ((r >> 1) | ((r & 1) << (size * 8 - 1))) & mask; }
                set_flag(CF, (r & msb) != 0);
                if (count == 1) set_flag(OF, ((r & msb) != 0) != ((r & (msb >> 1)) != 0));
                break;
            }
            case 2: { // RCL
                bool cf = get_flag(CF);
                for (u32 i = 0; i < count; ++i) { const bool nb = (r & msb) != 0; r = ((r << 1) & mask) | (cf ? 1u : 0u); cf = nb; }
                set_flag(CF, cf);
                if (count == 1) set_flag(OF, ((r & msb) != 0) != get_flag(CF));
                break;
            }
            case 3: { // RCR
                bool cf = get_flag(CF);
                for (u32 i = 0; i < count; ++i) { const bool nb = (r & 1) != 0; r = (r >> 1) | (cf ? msb : 0u); cf = nb; }
                set_flag(CF, cf);
                if (count == 1) set_flag(OF, ((r & msb) != 0) != ((r & (msb >> 1)) != 0));
                break;
            }
            case 4: case 6: { // SHL/SAL
                for (u32 i = 0; i < count; ++i) { const bool nb = (r & msb) != 0; r = (r << 1) & mask; set_flag(CF, nb); }
                set_flag(OF, ((r & msb) != 0) != get_flag(CF));
                set_szp(r, size);
                break;
            }
            case 5: { // SHR
                for (u32 i = 0; i < count; ++i) { const bool nb = (r & 1) != 0; r >>= 1; set_flag(CF, nb); }
                set_flag(OF, (value & msb) != 0);
                set_szp(r, size);
                break;
            }
            default: { // SAR
                const u32 sgn = value & msb;
                for (u32 i = 0; i < count; ++i) { const bool nb = (r & 1) != 0; r = (r >> 1) | sgn; set_flag(CF, nb); }
                set_flag(OF, false);
                set_szp(r, size);
                break;
            }
            }
        }
        rm_write(t, r, size);
        break;
    }
    case 28: { // pop r/m (0x8F)
        const int size = opsize();
        const ModRmTemplate& t = e.mrm[0];
        if (t.is_register) {
            write_reg_index(t.rm, pop_value(size), size);
        } else {
            // Compute the effective address before the pop (the decode phase
            // did the same), then apply the ESP increment for ESP-based
            // addresses.
            const u32 old_esp = state_.gpr[4];
            const u32 off_pre = ea(t);
            const u32 v = pop_value(size);
            u32 off = off_pre;
            if (t.esp_base) off += state_.gpr[4] - old_esp;
            write_mem(off, v, size, SegReg(t.segment));
        }
        break;
    }
    case 29: { // mov r/m8,imm8 (0xC6)
        const ModRmTemplate& t = e.mrm[0];
        if (t.reg_field != 0) raise_exception(6);
        rm_write(t, e.bytes[e.len - 1], 1);
        break;
    }
    case 30: { // ret imm16 (0xC2)
        const u16 n = le16(e.bytes + e.len - 2);
        const u32 target = read_mem(stack_pointer(), opsize(), SegReg::ss);
        trace_control("RET", target, stack_pointer());
        state_.eip = pop_value(opsize());
        set_stack_pointer(stack_pointer() + n);
        break;
    }
    case 31: // into (0xCE)
        if (get_flag(OF)) { trace_control("INTO", 0, stack_pointer()); software_interrupt(4); }
        break;
    case 32: { // leave (0xC9)
        set_stack_pointer(state_.gpr[5]);
        if (opsize() == 4) state_.gpr[5] = pop_value(4);
        else set_reg16(5, u16(pop_value(2)));
        break;
    }
    case 33: { // enter (0xC8)
        const u16 alloc = le16(e.bytes + e.len - 3);
        const u8 level = u8(e.bytes[e.len - 1] & 31);
        const int opsz = opsize();
        push_value(state_.gpr[5], opsz);
        const u32 frame = stack_pointer();
        if (level > 0) {
            for (int i = 1; i < int(level); ++i) {
                const u32 bp = stack32() ? state_.gpr[5] : (state_.gpr[5] & 0xffffu);
                const u32 off = (bp - u32(i * opsz)) & (stack32() ? 0xffffffffu : 0xffffu);
                push_value(read_mem(off, opsz, SegReg::ss), opsz);
            }
            push_value(frame, opsz);
        }
        if (stack32()) state_.gpr[5] = frame;
        else set_reg16(5, u16(frame));
        set_stack_pointer(stack_pointer() - alloc);
        break;
    }
    case 34: { // aam (0xD4)
        const u8 base = e.bytes[e.len - 1];
        if (base == 0) raise_exception(0);
        const u8 al = reg8(0);
        const u16 quot = u16(al) / base;
        const u16 rem = u16(al) % base;
        set_reg16(0, u16(quot * 0x100 + rem));
        set_szp(u8(rem), 1);
        break;
    }
    case 35: { // aad (0xD5)
        const u8 base = e.bytes[e.len - 1];
        const u16 ax = reg16(0);
        set_reg16(0, u16(((ax >> 8) * base + (ax & 0xff)) & 0xff));
        set_szp(reg8(0), 1);
        break;
    }
    case 36: { // xchg r/m (0x86/0x87)
        const int size = (op & 1) ? opsize() : 1;
        const ModRmTemplate& t = e.mrm[0];
        const u32 a = rm_read(t, size), b = read_reg_index(t.reg_field, size);
        rm_write(t, b, size);
        write_reg_index(t.reg_field, a, size);
        break;
    }
    case 40: { // 0F cmovcc
        cycles_ += 2;
        const u8 op2 = e.bytes[e.opcode_ofs + 1];
        const int size = opsize();
        const ModRmTemplate& t = e.mrm[0];
        const u32 value = rm_read(t, size);
        if (cond(op2 & 15)) write_reg_index(t.reg_field, value, size);
        break;
    }
    case 41: { // 0F jcc rel
        cycles_ += 2;
        const u8 op2 = e.bytes[e.opcode_ofs + 1];
        const i32 rel = opsize32_ ? i32(le32(e.bytes + e.len - 4)) : i32(i16(le16(e.bytes + e.len - 2)));
        if (cond(op2 & 15)) state_.eip = near_ip(state_.eip + u32(rel));
        break;
    }
    case 42: { // 0F setcc
        cycles_ += 2;
        const u8 op2 = e.bytes[e.opcode_ofs + 1];
        const ModRmTemplate& t = e.mrm[0];
        rm_write(t, cond(op2 & 15) ? 1u : 0u, 1);
        break;
    }
    case 43: { // 0F imul r,r/m
        cycles_ += 2;
        const int size = opsize();
        const ModRmTemplate& t = e.mrm[0];
        const u32 a = read_reg_index(t.reg_field, size);
        const u32 b = rm_read(t, size);
        const i64 r = size == 2 ? i64(i16(u16(a))) * i64(i16(u16(b))) : i64(i32(a)) * i64(i32(b));
        const u32 out = u32(r);
        write_reg_index(t.reg_field, out, size);
        const bool ov = size == 2 ? (r != i64(i16(u16(out)))) : (r != i64(i32(out)));
        set_flag(CF, ov); set_flag(OF, ov);
        break;
    }
    case 44: { // 0F movzx/movsx
        cycles_ += 2;
        const u8 op2 = e.bytes[e.opcode_ofs + 1];
        const int src_size = (op2 & 1) ? 2 : 1;
        const int dst_size = opsize();
        const ModRmTemplate& t = e.mrm[0];
        u32 v = rm_read(t, src_size);
        if (op2 >= 0xbe) {
            if (src_size == 1) v = u32(i32(i8(u8(v))));
            else v = u32(i32(i16(u16(v))));
        }
        write_reg_index(t.reg_field, v, dst_size);
        break;
    }
    case 45: { // 0F bswap
        cycles_ += 2;
        const u8 op2 = e.bytes[e.opcode_ofs + 1];
        const int r = op2 & 7;
        u32 v = state_.gpr[r];
        v = ((v & 0x000000ffu) << 24) | ((v & 0x0000ff00u) << 8) |
            ((v & 0x00ff0000u) >> 8) | ((v & 0xff000000u) >> 24);
        state_.gpr[r] = v;
        break;
    }
    case 46: { // 0F cmpxchg
        cycles_ += 2;
        const u8 op2 = e.bytes[e.opcode_ofs + 1];
        const int size = (op2 & 1) ? opsize() : 1;
        const ModRmTemplate& t = e.mrm[0];
        const u32 dst = rm_read(t, size);
        const u32 acc = size == 1 ? reg8(0) : (size == 2 ? reg16(0) : state_.gpr[0]);
        set_sub(acc, dst, acc - dst, size);
        if (acc == dst) {
            set_flag(ZF, true);
            rm_write(t, read_reg_index(t.reg_field, size), size);
        } else {
            set_flag(ZF, false);
            if (size == 1) set_reg8(0, u8(dst)); else if (size == 2) set_reg16(0, u16(dst)); else state_.gpr[0] = dst;
        }
        break;
    }
    case 37: // push imm (0x68)
        push_value(e.imm_size[0] == 4 ? e.imm[0] : (e.imm[0] & 0xffffu), opsize());
        break;
    case 38: // push imm8 (0x6A)
        push_value(u32(i32(i8(e.bytes[e.len - 1]))), opsize());
        break;
    case 39: { // pusha/popa (0x60/0x61)
        const int size = opsize();
        if (op == 0x60) {
            const u32 sp = stack_pointer();
            for (int i = 0; i < 8; ++i) {
                if (i == 4) push_value(sp, size);
                else push_value(read_reg_index(i, size), size);
            }
        } else {
            for (int i = 7; i >= 0; --i) {
                const u32 v = pop_value(size);
                if (i != 4) write_reg_index(i, v, size);
            }
        }
        break;
    }
    case 47: { // imul r,r/m,imm (0x69/0x6B)
        const ModRmTemplate& t = e.mrm[0];
        const u32 a = rm_read(t, opsize());
        const i32 b = op == 0x69
                          ? (opsize32_ ? i32(le32(e.bytes + e.len - 4)) : i32(i16(le16(e.bytes + e.len - 2))))
                          : i32(i8(e.bytes[e.len - 1]));
        const i64 r = (opsize32_ ? i64(i32(a)) : i64(i16(u16(a)))) * b;
        write_reg_index(t.reg_field, u32(r), opsize());
        const bool ov = r != (opsize32_ ? i64(i32(u32(r))) : i64(i16(u16(r))));
        set_flag(CF, ov); set_flag(OF, ov);
        break;
    }
    case 48: { // loop/jcxz (0xE0-0xE3)
        const i8 d = i8(e.bytes[e.len - 1]);
        const u32 c0 = addrsize32_ ? state_.gpr[1] : (state_.gpr[1] & 0xffffu);
        if (op != 0xe3) {
            const u32 c = c0 - 1;
            if (addrsize32_) state_.gpr[1] = c; else set_reg16(1, u16(c));
            const bool take = op == 0xe2 ? (c != 0) : (op == 0xe1 ? (c != 0 && get_flag(ZF)) : (c != 0 && !get_flag(ZF)));
            if (take) state_.eip = loop_ip(state_.eip + u32(i32(d)));
        } else {
            if (c0 == 0) state_.eip = loop_ip(state_.eip + u32(i32(d)));
        }
        break;
    }
    case 49: { // pushf/popf (0x9C/0x9D)
        if (op == 0x9c) {
            if (state_.mode == CpuMode::virtual86 && ((state_.eflags >> 12) & 3u) != 3u)
                raise_exception(13, 0, true);
            sync_flags();
            push_value(state_.eflags & (opsize32_ ? 0x00fcffffu : 0x0000ffffu), opsize());
        } else {
            if (state_.mode == CpuMode::virtual86 && ((state_.eflags >> 12) & 3u) != 3u)
                raise_exception(13, 0, true);
            sync_flags();
            const u32 f = pop_value(opsize());
            if (state_.mode == CpuMode::virtual86) {
                if (opsize32_) {
                    const u32 mask = 0x00fcffffu & ~u32(IOPL | VIF | VIP);
                    state_.eflags = (state_.eflags & ~mask) | (f & mask) | 2u;
                } else {
                    const u32 mask = 0x0000ffffu & ~u32(IOPL);
                    state_.eflags = (state_.eflags & ~mask) | (f & mask) | 2u;
                }
            } else if (opsize32_) {
                u32 mask = 0x00fcffffu & ~u32(VIF | VIP | VM);
                state_.eflags &= ~(VIF | VIP);
                if (state_.mode == CpuMode::real) mask &= ~VM;
                if (cpl() != 0) mask &= ~IOPL;
                if (cpl() > int((state_.eflags >> 12) & 3)) mask &= ~IF;
                state_.eflags = (f & mask) | (state_.eflags & ~mask) | 2u;
            } else {
                u32 mask = 0x0000ffffu;
                if (cpl() != 0) mask &= ~IOPL;
                if (cpl() > int((state_.eflags >> 12) & 3)) mask &= ~IF;
                state_.eflags = (state_.eflags & ~mask) | (f & mask) | 2u;
            }
            update_mode_from_cr0();
        }
        break;
    }
    case 50: // cbw/cwd/cdq (0x98/0x99)
        if (op == 0x98) {
            if (opsize32_) set_reg(0, u32(i32(i16(u16(state_.gpr[0])))));
            else set_reg16(0, u16(i8(u8(state_.gpr[0]))));
        } else {
            if (opsize32_) state_.gpr[2] = (state_.gpr[0] & 0x80000000u) ? 0xffffffffu : 0;
            else set_reg16(2, (reg16(0) & 0x8000u) ? 0xffffu : 0);
        }
        break;
    case 51: // sahf/lahf (0x9E/0x9F)
        sync_flags();
        sync_flags();
        if (op == 0x9e) state_.eflags = (state_.eflags & ~0xd5u) | (u32(reg8(4)) & 0xd5u);
        else set_reg8(4, u8(state_.eflags & 0xd5u));
        break;
    case 52: { // xlat (0xD7)
        const u8 al = reg8(0);
        const u32 off = ((addrsize32_ ? state_.gpr[3] : reg16(3)) + al) & (addrsize32_ ? 0xffffffffu : 0xffffu);
        set_reg8(0, u8(read_mem(off, 1, seg_override_.value_or(SegReg::ds))));
        break;
    }
    case 54: { // 0F push/pop fs/gs
        cycles_ += 2;
        const u8 op2 = e.bytes[e.opcode_ofs + 1];
        const SegReg s = (op2 == 0xa0 || op2 == 0xa1) ? SegReg::fs : SegReg::gs;
        if (op2 & 1) load_segment(s, u16(pop_value(opsize())));
        else push_value(state_.seg[unsigned(s)].selector, opsize());
        break;
    }
    case 55: { // 0F BT/BTS/BTR/BTC
        cycles_ += 2;
        const u8 op2 = e.bytes[e.opcode_ofs + 1];
        const int size = opsize();
        const ModRmTemplate& t = e.mrm[0];
        const u32 raw = read_reg_index(t.reg_field, size);
        const i32 signed_offset = size == 2 ? i32(i16(u16(raw))) : i32(raw);
        u32 bit;
        u32 off_adj = 0;
        if (t.is_register) {
            bit = u32(signed_offset) % (u32(size) * 8u);
        } else {
            const i32 bits = i32(size) * 8;
            i32 word = signed_offset / bits;
            i32 rem = signed_offset % bits;
            if (rem < 0) { rem += bits; --word; }
            off_adj = u32(word) * u32(size);
            bit = u32(rem);
        }
        u32 base_val;
        if (t.is_register) base_val = read_reg_index(t.rm, size);
        else base_val = read_mem(ea(t) + off_adj, size, SegReg(t.segment));
        set_flag(CF, (base_val & (1u << bit)) != 0);
        if (op2 == 0xab || op2 == 0xb3 || op2 == 0xbb) {
            if (op2 == 0xab) base_val |= (1u << bit);
            else if (op2 == 0xb3) base_val &= ~(1u << bit);
            else base_val ^= (1u << bit);
            if (t.is_register) write_reg_index(t.rm, base_val, size);
            else write_mem(ea(t) + off_adj, base_val, size, SegReg(t.segment));
        }
        break;
    }
    case 56: { // 0F SHLD/SHRD
        cycles_ += 2;
        const u8 op2 = e.bytes[e.opcode_ofs + 1];
        const int size = opsize();
        const ModRmTemplate& t = e.mrm[0];
        const u32 count = (op2 & 1) ? (state_.gpr[1] & 0x1f) : (e.bytes[e.len - 1] & 0x1f);
        u32 dst = rm_read(t, size);
        const u32 src = read_reg_index(t.reg_field, size);
        const u32 mask = size_mask(size);
        const int bits = size * 8;
        if (count) {
            if (count > u32(bits)) {
                set_flag(CF, false);
                set_szp(0, size);
                rm_write(t, 0, size);
            } else if (op2 == 0xa4 || op2 == 0xa5) {
                u64 r;
                if (count == u32(bits)) { r = src & mask; set_flag(CF, (dst & 1u) != 0); }
                else {
                    r = ((u64(dst) << count) | (u64(src) >> (bits - count))) & mask;
                    set_flag(CF, ((dst >> (bits - count)) & 1) != 0);
                }
                set_szp(u32(r), size);
                if (count == 1) set_flag(OF, ((dst ^ u32(r)) & sign_bit(size)) != 0);
                rm_write(t, u32(r), size);
            } else {
                u64 r;
                if (count == u32(bits)) { r = src & mask; set_flag(CF, (dst & sign_bit(size)) != 0); }
                else {
                    r = ((u64(dst) >> count) | (u64(src) << (bits - count))) & mask;
                    set_flag(CF, ((dst >> (count - 1)) & 1) != 0);
                }
                set_szp(u32(r), size);
                if (count == 1) set_flag(OF, ((dst ^ u32(r)) & sign_bit(size)) != 0);
                rm_write(t, u32(r), size);
            }
        }
        break;
    }
    case 57: { // 0F mov r,cr/dr
        cycles_ += 2;
        const u8 op2 = e.bytes[e.opcode_ofs + 1];
        if (cpl() != 0) exception_gp(0);
        const ModRmTemplate& t = e.mrm[0];
        if (!t.is_register) exception_gp(0);
        int cr = t.reg_field;
        if (op2 == 0x21) {
            if (cr == 4 || cr == 5) {
                if (state_.cr4 & 0x8u) raise_exception(6); // CR4.DE
                cr = cr == 4 ? 6 : 7;
            }
            if (state_.dr[7] & 0x2000u) {
                state_.dr[6] |= 0x2000u;
                state_.dr[7] &= ~0x2000u;
                state_.eflags |= RF;
                raise_exception(1);
            }
        }
        u32 v = 0;
        if (op2 == 0x20) {
            switch (cr) {
            case 0: v = state_.cr0; break;
            case 2: v = state_.cr2; break;
            case 3: v = state_.cr3; break;
            case 4: v = state_.cr4; break;
            default: exception_gp(0);
            }
        } else {
            v = state_.dr[cr & 7];
        }
        write_reg_index(t.rm, v, 4);
        break;
    }
    case 58: { // 0F mov cr/dr,r
        cycles_ += 2;
        const u8 op2 = e.bytes[e.opcode_ofs + 1];
        if (cpl() != 0) exception_gp(0);
        const ModRmTemplate& t = e.mrm[0];
        if (!t.is_register) exception_gp(0);
        const u32 v = read_reg_index(t.rm, 4);
        int dr = t.reg_field;
        if (op2 == 0x23) {
            if (dr == 4 || dr == 5) {
                if (state_.cr4 & 0x8u) raise_exception(6); // CR4.DE
                dr = dr == 4 ? 6 : 7;
            }
            if (state_.dr[7] & 0x2000u) {
                state_.dr[6] |= 0x2000u;
                state_.dr[7] &= ~0x2000u;
                state_.eflags |= RF;
                raise_exception(1);
            }
        }
        if (op2 == 0x22) {
            switch (t.reg_field) {
            case 0: {
                const u32 old = state_.cr0;
                if (!(v & 1u) && (v & 0x80000000u)) exception_gp(0); // PG requires PE
                state_.cr0 = v;
                if ((old ^ v) & 0x80000000u) flush_tlb();
                update_mode_from_cr0();
                if (!(state_.cr0 & 0x80000000u) && !(state_.eflags & VM) && (old & 1u) && !(v & 1u)) {
                    state_.mode = CpuMode::real;
                }
                break;
            }
            case 2: state_.cr2 = v; break;
            case 3: state_.cr3 = v; flush_tlb((state_.cr4 & 0x80u) != 0); break;
            case 4: { const u32 old = state_.cr4; state_.cr4 = v; if ((old ^ v) & 0xb0u) flush_tlb(); break; }
            default: exception_gp(0);
            }
        } else state_.dr[dr & 7] = v;
        break;
    }
    case 59: // 0F rdtsc
        cycles_ += 2;
        check_tsc_privilege();
        state_.gpr[0] = u32(state_.tsc);
        state_.gpr[2] = u32(state_.tsc >> 32);
        break;
    default:
        break;
    }
}

void Cpu::reset_segments_real() {
    for (auto& s : state_.seg) {
        s.selector = 0;
        s.base = 0;
        s.limit = 0xffff;
        s.access = 0x93;
        s.flags = 0;
        s.valid = true;
    }
    state_.seg[unsigned(SegReg::cs)].access = 0x9b;
    state_.seg[unsigned(SegReg::ss)].access = 0x93;
}

void Cpu::flush_tlb(bool preserve_global) {
    for (size_t i = 0; i < tlb_tag_.size(); ++i) {
        if (preserve_global && (tlb_flags_[i] & 8u)) continue;
        tlb_tag_[i] = 0xffffffffu;
        tlb_flags_[i] = 0;
    }
    // The block executor's transfer links point at entries resolved under
    // the translations this flush discards; drop them together.
    std::fill_n(dcache_next_.get(), dcache_slots_, kNoDcacheLink);
}

void Cpu::invalidate_tlb_page(u32 linear) {
    const u32 page = (linear >> 12) & 0x3ffu;
    tlb_tag_[page] = 0xffffffffu;
    tlb_flags_[page] = 0;
    std::fill_n(dcache_next_.get(), dcache_slots_, kNoDcacheLink);
}

void Cpu::update_mode_from_cr0() {
    if (state_.cr0 & 1u) {
        if (state_.eflags & VM) state_.mode = CpuMode::virtual86;
        else state_.mode = CpuMode::protected_mode;
    } else {
        // Clearing PE always leaves virtual-8086 mode; VM is only meaningful
        // together with protected mode.
        state_.mode = CpuMode::real;
        state_.eflags &= ~VM;
    }
}

// Called only after the inline TLB probe in cpu.hpp missed.
u32 Cpu::translate_slow(u32 linear, bool write, bool supervisor) {
    const u32 page = (linear >> 12) & 0x3ff;
    const u32 tag = linear >> 12;
    const bool user = !supervisor && cpl() == 3;
    u32 pd = state_.cr3 & ~0xfffu;
    if (state_.cr4 & 0x20u) {
        // PAE: 3-level page table with 64-bit entries, 36-bit physical addresses.
        const u32 pdpt = (state_.cr3 & ~0x1fu) + (((linear >> 30) & 3) * 8);
        const u64 pdpe = bus_.read32(pdpt) | (u64(bus_.read32(pdpt + 4)) << 32);
        if (!(pdpe & 1)) { state_.cr2 = linear; throw CpuException{14, u32((write ? 2u : 0u) | (user ? 4u : 0u)), true}; }
        // Legacy PAE PDPTEs have no U/S, R/W, accessed or dirty bits.
        const u64 pde_addr = (pdpe & 0x000ffffffffff000ull) + (((linear >> 21) & 0x1ff) * 8);
        const u64 pde = bus_.read32(u32(pde_addr)) | (u64(bus_.read32(u32(pde_addr + 4))) << 32);
        if (!(pde & 1)) { state_.cr2 = linear; throw CpuException{14, u32((write ? 2u : 0u) | (user ? 4u : 0u)), true}; }
        if (pde & 0x80) { // 2 MiB page
            if (user && !(pde & 4)) { state_.cr2 = linear; throw CpuException{14, u32(5 | (write ? 2 : 0)), true}; }
            if (write && !(pde & 2) && (user || (state_.cr0 & 0x10000u))) { state_.cr2 = linear; throw CpuException{14, u32(3 | (user ? 4 : 0)), true}; }
            const u32 phys = u32(pde & 0x000fffffffe00000ull) | (linear & 0x1fffffu);
            bus_.write32(u32(pde_addr), u32(pde) | 0x20u | (write ? 0x40u : 0));
            tlb_leaf_[page] = u32(pde_addr);
            tlb_tag_[page] = tag; tlb_phys_[page] = phys & ~0xfffu;
            tlb_flags_[page] = 1 | ((pde & 2) ? 2 : 0) | ((pde & 4) ? 4 : 0) | ((pde & 0x100) ? 8 : 0) | (write ? 16 : 0);
            return phys;
        }
        const u64 pte_addr = (pde & 0x000ffffffffff000ull) + (((linear >> 12) & 0x1ff) * 8);
        const u64 pte = bus_.read32(u32(pte_addr)) | (u64(bus_.read32(u32(pte_addr + 4))) << 32);
        if (!(pte & 1)) { state_.cr2 = linear; throw CpuException{14, u32((write ? 2u : 0u) | (user ? 4u : 0u)), true}; }
        if (user && (!(pde & 4) || !(pte & 4))) { state_.cr2 = linear; throw CpuException{14, u32(5 | (write ? 2 : 0)), true}; }
        if (write && (!(pde & 2) || !(pte & 2)) && (user || (state_.cr0 & 0x10000u))) { state_.cr2 = linear; throw CpuException{14, u32(3 | (user ? 4 : 0)), true}; }
        const u32 phys = u32(pte & 0x000ffffffffff000ull) | (linear & 0xfffu);
        bus_.write32(u32(pde_addr), u32(pde) | 0x20u);
        bus_.write32(u32(pte_addr), u32(pte) | 0x20u | (write ? 0x40u : 0));
        tlb_leaf_[page] = u32(pte_addr);
        tlb_tag_[page] = tag; tlb_phys_[page] = phys & ~0xfffu;
        tlb_flags_[page] = 1 | (((pde & pte) & 2) ? 2 : 0) | (((pde & pte) & 4) ? 4 : 0) | ((pte & 0x100) ? 8 : 0) | (write ? 16 : 0);
        return phys;
    }
    const u32 pde_addr = pd + ((linear >> 22) * 4);
    u32 pde = bus_.read32(pde_addr);
    if (!(pde & 1)) { state_.cr2 = linear; throw CpuException{14, u32((write ? 2u : 0u) | (user ? 4u : 0u)), true}; }
    u32 phys;
    bool is_user, writable;
    bool is_4m = (pde & 0x80) && (state_.cr4 & 0x10u);
    u32 pte = 0;
    if (is_4m) {
        if (user && !(pde & 4)) { state_.cr2 = linear; throw CpuException{14, u32(5 | (write ? 2 : 0)), true}; }
        if (write && !(pde & 2) && (user || (state_.cr0 & 0x10000u))) { state_.cr2 = linear; throw CpuException{14, u32(3 | (user ? 4 : 0)), true}; }
        phys = (pde & 0xffc00000u) | (linear & 0x3fffffu);
        is_user = (pde & 4) != 0;
        writable = (pde & 2) != 0;
        bus_.write32(pde_addr, pde | 0x20u | (write ? 0x40u : 0));
        tlb_leaf_[page] = pde_addr;
    } else {
        pte = bus_.read32((pde & 0xfffff000u) + (((linear >> 12) & 0x3ff) * 4));
        if (!(pte & 1)) { state_.cr2 = linear; throw CpuException{14, u32((write ? 2u : 0u) | (user ? 4u : 0u)), true}; }
        if (user && (!(pde & 4) || !(pte & 4))) { state_.cr2 = linear; throw CpuException{14, u32(5 | (write ? 2 : 0)), true}; }
        if (write && (!(pde & 2) || !(pte & 2)) && (user || (state_.cr0 & 0x10000u))) { state_.cr2 = linear; throw CpuException{14, u32(3 | (user ? 4 : 0)), true}; }
        phys = (pte & 0xfffff000u) | (linear & 0xfffu);
        is_user = ((pde & pte) & 4) != 0;
        writable = ((pde & pte) & 2) != 0;
        bus_.write32(pde_addr, pde | 0x20u);
        bus_.write32((pde & 0xfffff000u) + (((linear >> 12) & 0x3ff) * 4),
                     pte | 0x20u | (write ? 0x40u : 0));
        tlb_leaf_[page] = (pde & 0xfffff000u) + (((linear >> 12) & 0x3ff) * 4);
    }
    tlb_tag_[page] = tag;
    tlb_phys_[page] = phys & ~0xfffu;
    const u32 global = (is_4m ? (pde & 0x100u) : (pte & 0x100u)) != 0;
    tlb_flags_[page] = 1 | (writable ? 2 : 0) | (is_user ? 4 : 0) | (global ? 8 : 0) | (write ? 16 : 0);
    return phys;
}

u8 Cpu::read_linear8(u32 addr) { return u8(fast_load(translate(addr, false), 1)); }
u16 Cpu::read_linear16(u32 addr) {
    if ((state_.cr0 & 0x80000000u) && (addr & 0xfffu) == 0xfffu)
        return u16(read_linear8(addr) | (u16(read_linear8(addr + 1)) << 8));
    return u16(fast_load(translate(addr, false), 2));
}
u32 Cpu::read_linear32(u32 addr) {
    if ((state_.cr0 & 0x80000000u) && (addr & 0xfffu) > 0xffcu) {
        u32 result = 0;
        for (u32 i = 0; i < 4; ++i) result |= u32(read_linear8(addr + i)) << (i * 8);
        return result;
    }
    return fast_load(translate(addr, false), 4);
}
void Cpu::write_linear8(u32 addr, u8 v) { bus_.write8(translate(addr, true), v); }
void Cpu::write_linear16(u32 addr, u16 v) {
    if ((state_.cr0 & 0x80000000u) && (addr & 0xfffu) == 0xfffu) {
        write_linear8(addr, u8(v)); write_linear8(addr + 1, u8(v >> 8));
        return;
    }
    bus_.write16(translate(addr, true), v);
}
void Cpu::write_linear32(u32 addr, u32 v) {
    if ((state_.cr0 & 0x80000000u) && (addr & 0xfffu) > 0xffcu) {
        for (u32 i = 0; i < 4; ++i) write_linear8(addr + i, u8(v >> (i * 8)));
        return;
    }
    fast_store(translate(addr, true), v, 4);
}

// Descriptor tables, the TSS and paging structures are accessed with
// supervisor privilege even while the current CPL is 3 (for example when a
// V86 monitor's TSS lives in a supervisor page).
u8 Cpu::read_linear8_super(u32 addr) { return bus_.read8(translate(addr, false, true)); }
u16 Cpu::read_linear16_super(u32 addr) {
    if ((state_.cr0 & 0x80000000u) && (addr & 0xfffu) == 0xfffu)
        return u16(read_linear8_super(addr) | (u16(read_linear8_super(addr + 1)) << 8));
    return bus_.read16(translate(addr, false, true));
}
u32 Cpu::read_linear32_super(u32 addr) {
    if ((state_.cr0 & 0x80000000u) && (addr & 0xfffu) > 0xffcu) {
        u32 result = 0;
        for (u32 i = 0; i < 4; ++i) result |= u32(read_linear8_super(addr + i)) << (i * 8);
        return result;
    }
    return bus_.read32(translate(addr, false, true));
}
void Cpu::write_linear8_super(u32 addr, u8 v) { bus_.write8(translate(addr, true, true), v); }
void Cpu::write_linear16_super(u32 addr, u16 v) {
    if ((state_.cr0 & 0x80000000u) && (addr & 0xfffu) == 0xfffu) {
        write_linear8_super(addr, u8(v)); write_linear8_super(addr + 1, u8(v >> 8));
        return;
    }
    bus_.write16(translate(addr, true, true), v);
}
void Cpu::write_linear32_super(u32 addr, u32 v) {
    if ((state_.cr0 & 0x80000000u) && (addr & 0xfffu) > 0xffcu) {
        for (u32 i = 0; i < 4; ++i) write_linear8_super(addr + i, u8(v >> (i * 8)));
        return;
    }
    bus_.write32(translate(addr, true, true), v);
}

u32 Cpu::offset_mask(int address_size) const { return address_size == 2 ? 0xffffu : 0xffffffffu; }

void Cpu::update_performance_counters(bool instruction, bool interrupt, u64 count) {
    if (!perf_en_) return; // EN is in EVNTSEL0, cached
    for (int i = 0; i < 2; ++i) {
        const u64 sel = msr_[0x186 + u32(i)];
        const u32 event = u32(sel & 0xffu);
        const bool os = (sel & (1ull << 17)) != 0;
        const bool usr = (sel & (1ull << 16)) != 0;
        if (cpl() == 0 ? !os : !usr) continue;
        u64 add = 0;
        if (instruction && (event == 0xc0u || event == 0xd0u)) add = count;
        if (interrupt && event == 0xc8u) add = 1;
        if (add == 0) continue;
        perf_[i] = (perf_[i] + add) & 0xffffffffffull;
    }
}

void Cpu::note_data_access(u32 linear, int size, bool write) {
    if (debug_suppress_ || (state_.eflags & RF)) return;
    const u32 dr7 = state_.dr[7];
    if ((dr7 & 0x000000ffu) == 0) return;
    for (int i = 0; i < 4; ++i) {
        const bool enabled = (dr7 & (1u << (i * 2))) || (dr7 & (2u << (i * 2)));
        if (!enabled) continue;
        const u32 rw = (dr7 >> (16 + i * 4)) & 3u;
        if (rw == 0 || rw == 2) continue; // execute or I/O breakpoint
        if (rw == 1 && !write) continue;
        const u32 len_code = (dr7 >> (18 + i * 4)) & 3u;
        const u32 len = len_code == 0 ? 1u : (len_code == 1 ? 2u : (len_code == 2 ? 8u : 4u));
        const u64 start = state_.dr[i];
        const u64 end = start + len;
        const u64 acc_start = linear;
        const u64 acc_end = u64(linear) + u64(size);
        if (acc_start < end && start < acc_end) debug_pending_ |= (1u << i);
    }
}

u32 Cpu::debug_instruction_breakpoint() const {
    if (debug_suppress_ || (state_.eflags & RF)) return 0;
    const u32 dr7 = state_.dr[7];
    if ((dr7 & 0x000000ffu) == 0) return 0;
    const u32 linear = state_.seg[unsigned(SegReg::cs)].base + state_.eip;
    for (int i = 0; i < 4; ++i) {
        const bool enabled = (dr7 & (1u << (i * 2))) || (dr7 & (2u << (i * 2)));
        if (!enabled) continue;
        const u32 rw = (dr7 >> (16 + i * 4)) & 3u;
        if (rw != 0) continue;
        if (linear == state_.dr[i]) return 1u << i;
    }
    return 0;
}

u32 Cpu::near_ip(u32 v) const {
    if (opsize32_) {
        // Real/V86 code segments are still limited to 64 KiB; a 32-bit
        // operand-size branch outside that window faults instead of wrapping.
        if (state_.mode != CpuMode::protected_mode && v > 0xffffu) throw CpuException{13, 0, true};
        return v;
    }
    return v & 0xffffu;
}

u32 Cpu::loop_ip(u32 v) const {
    if (opsize32_) {
        // LOOP has no real-mode fault for a 32-bit target, but a V86 task
        // still cannot leave its 64 KiB CS window.
        if (state_.mode == CpuMode::virtual86 && v > 0xffffu) throw CpuException{13, 0, true};
        return v;
    }
    return v & 0xffffu;
}

void Cpu::check_segment(SegReg s, u32 offset, u32 size, bool write) {
    const auto& sg = state_.seg[unsigned(s)];
    // Fast path: a valid, present, expand-up, writable 32-bit data segment
    // with a full-size limit (the flat-model shape) cannot fault unless the
    // access itself wraps past the end of the address space.
    if ((sg.access & 0x1eu) == 0x12u && sg.valid && sg.limit >= 0xfffffffcu) {
        if (offset <= sg.limit - (u32(size == 0 ? 1 : size) - 1)) return;
    }
    if (!sg.valid) { exception_gp(sg.selector & ~3u); return; }
    if (state_.mode == CpuMode::real) {
        // Real-address mode does not enforce 64 KiB segment limits; a 32-bit
        // address-size override uses the full offset (the A20 mask is applied
        // by the bus).
        (void)write;
        return;
    }
    if (state_.mode == CpuMode::virtual86) {
        // V86 segments are real 64 KiB windows: any byte of the access outside
        // offset 0..FFFF raises #GP/#SS, not just an offset above FFFF.
        (void)write;
        const u32 n = size == 0 ? 1u : u32(size);
        if (u64(offset) + n - 1u > 0xffffu) {
            if (s == SegReg::ss) exception_ss(sg.selector & ~3u);
            else exception_gp(sg.selector & ~3u);
        }
        return;
    }
    if (size == 0) size = 1;
    const bool code = (sg.access & 0x18) == 0x18;
    if (segment_limit_fault(sg, offset, size)) {
        if (s == SegReg::ss) exception_ss(sg.selector & ~3u);
        else exception_gp(sg.selector & ~3u);
        return;
    }
    if (write) {
        // Code segments are never writable, even when execute/read.
        if (code || !(sg.access & 0x02)) exception_gp(sg.selector & ~3u);
    } else if (code && !(sg.access & 0x02)) {
        // Execute-only code cannot be read through a data-segment register.
        exception_gp(sg.selector & ~3u);
    }
}

void Cpu::exception_gp(u32 error) { throw CpuException{13, error, true}; }
void Cpu::exception_ss(u32 error) { throw CpuException{12, error, true}; }

void Cpu::raise_exception(int vector, u32 error, bool has_error) {
    throw CpuException{vector, error, has_error};
}

u8 Cpu::fetch8_cold() {
    if (instruction_bytes_ == 15) exception_gp(0);
    ++instruction_bytes_;
    const auto& cs = state_.seg[unsigned(SegReg::cs)];
    // Real-address and virtual-8086 mode are native 16-bit environments; the
    // D bit of a cached CS descriptor is irrelevant there.
    // CS.D selects default operand/address sizes, not the width of EIP.
    // A 32-bit near branch in a 16-bit protected segment retains its full EIP.
    const u32 mask = state_.mode == CpuMode::protected_mode ? 0xffffffffu : 0xffffu;
    const u32 off = state_.eip & mask;
    if (state_.mode == CpuMode::protected_mode && off > cs.limit) { exception_gp(0); }
    const u32 lin = cs.base + off;
    // Opcode bytes are code references for the chipset's SMRAM decoder
    // (SMRAM.D_CLS forwards data references to PCI while code still executes
    // from DRAM).  translate() may walk page tables with data references, so
    // only the final memory read is marked as a code fetch.
    if (dcache_record_) {
        // Record: capture the byte and the physical pages it spans.  The
        // page generations are latched before the instruction executes, so a
        // self-modifying write inside this very instruction invalidates the
        // entry when it is committed.  The address is A20-masked, matching
        // the bus-level location the byte is actually read from.
        const u32 phys = translate(lin, false) & (state_.a20 ? 0xffffffffu : ~(1u << 20));
        if (pending_.page_count == 1 && (phys >> 12) != (pending_.phys0 >> 12)) {
            pending_.phys1 = phys;
            pending_.gen1 = page_gen(phys);
            pending_.page_count = 2;
        }
        bus_.set_code_fetch(true);
        const u8 v = bus_.read8(phys);
        bus_.set_code_fetch(false);
        pending_.bytes[pending_.len++] = v;
        state_.eip = (state_.eip & ~mask) | ((off + 1) & mask);
        return v;
    }
    bus_.set_code_fetch(true);
    const u8 v = read_linear8(lin);
    bus_.set_code_fetch(false);
    state_.eip = (state_.eip & ~mask) | ((off + 1) & mask);
    return v;
}

void Cpu::clear_prefixes() {
    const bool cs32 = state_.mode == CpuMode::protected_mode &&
                      (state_.seg[unsigned(SegReg::cs)].flags & 0x40) != 0;
    opsize32_ = cs32;
    addrsize32_ = cs32;
    opsize_prefix_seen_ = false;
    addrsize_prefix_seen_ = false;
    rep_ = false;
    repne_ = false;
    lock_ = false;
    seg_override_.reset();
    cycles_ = 0;
    dcache_prefix_state_ = 0xffffu;
}

u8 Cpu::default_operand_size() const {
    return (state_.mode == CpuMode::protected_mode && (state_.seg[unsigned(SegReg::cs)].flags & 0x40)) ? 4 : 2;
}
u8 Cpu::default_address_size() const {
    return (state_.mode == CpuMode::protected_mode && (state_.seg[unsigned(SegReg::cs)].flags & 0x40)) ? 4 : 2;
}

u32 Cpu::stack_pointer() const {
    return stack32() ? state_.gpr[4] : (state_.gpr[4] & 0xffffu);
}
void Cpu::set_stack_pointer(u32 v) {
    if (stack32()) state_.gpr[4] = v;
    else state_.gpr[4] = (state_.gpr[4] & 0xffff0000u) | (v & 0xffffu);
}
void Cpu::push_value(u32 v, int size) {
    const u32 sp = stack_pointer();
    const u32 nsp = (sp - u32(size)) & offset_mask(stack32() ? 4 : 2);
    check_segment(SegReg::ss, nsp, u32(size), true);
    if (size == 2) write_mem(nsp, v & 0xffffu, 2, SegReg::ss);
    else write_mem(nsp, v, 4, SegReg::ss);
    set_stack_pointer(nsp);
}
void Cpu::push16(u16 v) { push_value(v, 2); }
void Cpu::push32(u32 v) { push_value(v, 4); }
u32 Cpu::pop_value(int size) {
    const u32 sp = stack_pointer();
    check_segment(SegReg::ss, sp, u32(size), false);
    const u32 v = size == 2 ? read_mem(sp, 2, SegReg::ss) : read_mem(sp, 4, SegReg::ss);
    set_stack_pointer((sp + u32(size)) & offset_mask(stack32() ? 4 : 2));
    return v;
}
u16 Cpu::pop16() { return u16(pop_value(2)); }
u32 Cpu::pop32() { return pop_value(4); }

u32 Cpu::modrm_offset_16(u8 rm) {
    switch (rm) {
    case 0: return (state_.gpr[3] + state_.gpr[6]) & 0xffffu;
    case 1: return (state_.gpr[3] + state_.gpr[7]) & 0xffffu;
    case 2: return (state_.gpr[5] + state_.gpr[6]) & 0xffffu;
    case 3: return (state_.gpr[5] + state_.gpr[7]) & 0xffffu;
    case 4: return state_.gpr[6] & 0xffffu;
    case 5: return state_.gpr[7] & 0xffffu;
    case 6: return state_.gpr[5] & 0xffffu;
    case 7: return state_.gpr[3] & 0xffffu;
    }
    return 0;
}

ModRm Cpu::decode_modrm_raw(int operand_size, bool check_limit) {
    const u32 rec_start = dcache_record_ ? pending_.len : 0;
    u8 base_reg = 0xff, index_reg = 0xff, scale = 0;
    u32 disp = 0;
    ModRm m;
    m.raw = fetch8();
    m.mod = m.raw >> 6;
    m.reg_field = (m.raw >> 3) & 7;
    m.rm = m.raw & 7;
    if (lock_) {
        const u32 op = last_opcode_;
        const bool group1 = op == 0x80 || op == 0x81 || op == 0x82 || op == 0x83;
        const bool group3 = op == 0xf6 || op == 0xf7;
        const bool group45 = op == 0xfe || op == 0xff;
        if (m.mod == 3 || (group1 && m.reg_field == 7) ||
            (group3 && m.reg_field != 2 && m.reg_field != 3) ||
            (group45 && m.reg_field > 1) ||
            (op == 0x0fba && m.reg_field < 5) ||
            (op == 0x0fc7 && m.reg_field != 1)) raise_exception(6);
    }
    m.size = operand_size;
    m.address_size = addrsize32_ ? 4 : 2;
    m.segment = SegReg::ds;
    if (m.mod == 3) {
        m.is_register = true;
        m.offset = m.rm;
    } else {
        m.is_register = false;
        u32 off = 0;
        SegReg default_seg = SegReg::ds;
        if (m.address_size == 2) {
            off = modrm_offset_16(m.rm);
            if (m.rm == 2 || m.rm == 3 || m.rm == 6) default_seg = SegReg::ss;
            if (m.mod == 0 && m.rm == 6) {
                disp = fetch16();
                off = disp;
                default_seg = SegReg::ds;
            } else if (m.mod == 1) {
                disp = u32(i32(i8(fetch8())));
                off = (off + disp) & 0xffffu;
            } else if (m.mod == 2) {
                disp = fetch16();
                off = (off + disp) & 0xffffu;
            }
        } else {
            if (m.rm == 4) {
                const u8 sib = fetch8();
                scale = sib >> 6;
                index_reg = (sib >> 3) & 7;
                if (index_reg == 4) index_reg = 0xff; // no index
                base_reg = sib & 7;
                u32 idx = (index_reg == 0xff) ? 0 : state_.gpr[index_reg];
                idx <<= scale;
                if (base_reg == 5 && m.mod == 0) {
                    base_reg = 0xff; // no base
                    disp = fetch32();
                    off = disp + idx;
                    default_seg = SegReg::ds;
                } else {
                    off = state_.gpr[base_reg] + idx;
                    default_seg = (base_reg == 4 || base_reg == 5) ? SegReg::ss : SegReg::ds;
                    if (base_reg == 4) m.esp_base = true; // POP r/m needs the post-increment address
                    if (m.mod == 1) { disp = u32(i32(i8(fetch8()))); off += disp; }
                    else if (m.mod == 2) { disp = fetch32(); off += disp; }
                }
            } else if (m.rm == 5 && m.mod == 0) {
                base_reg = 0xff; // no base
                disp = fetch32();
                off = disp;
                default_seg = SegReg::ds;
            } else {
                base_reg = m.rm;
                off = state_.gpr[m.rm];
                default_seg = (m.rm == 4 || m.rm == 5) ? SegReg::ss : SegReg::ds;
                if (m.mod == 1) { disp = u32(i32(i8(fetch8()))); off += disp; }
                else if (m.mod == 2) { disp = fetch32(); off += disp; }
            }
        }
        m.segment = seg_override_.value_or(default_seg);
        m.offset = off;
        const auto& seg = state_.seg[unsigned(m.segment)];
        m.linear = seg.base + off;
        if (check_limit && state_.mode == CpuMode::protected_mode &&
            segment_limit_fault(seg, off, u32(operand_size))) {
            exception_gp(seg.selector & ~3u);
        }
    }
    if (dcache_record_ && pending_.mrm_count < 2) {
        ModRmTemplate t;
        t.raw = m.raw;
        t.mod = m.mod;
        t.reg_field = m.reg_field;
        t.rm = m.rm;
        t.is_register = m.is_register ? 1 : 0;
        t.byte_len = u8(pending_.len - rec_start);
        t.segment = u8(m.segment);
        t.addr_size = u8(m.address_size);
        t.base_reg = base_reg;
        t.index_reg = index_reg;
        t.scale = scale;
        t.esp_base = m.esp_base ? 1 : 0;
        t.disp = disp;
        pending_.mrm[pending_.mrm_count++] = t;
    }
    return m;
}

u32 Cpu::read_mem(u32 offset, int size, SegReg seg) {
    check_segment(seg, offset, u32(size), false);
    const u32 lin = state_.seg[unsigned(seg)].base + offset;
    if (size > 1 && (state_.cr0 & 0x40000u) && (state_.eflags & AC) && cpl() == 3 &&
        (state_.mode == CpuMode::protected_mode || state_.mode == CpuMode::virtual86) &&
        (lin % u32(size)) != 0) raise_exception(17, 0, false);
    note_data_access(lin, size, false);
    if (size == 1) return read_linear8(lin);
    if (size == 2) return read_linear16(lin);
    return read_linear32(lin);
}
void Cpu::write_mem(u32 offset, u32 v, int size, SegReg seg) {
    check_segment(seg, offset, u32(size), true);
    const u32 lin = state_.seg[unsigned(seg)].base + offset;
    if (size > 1 && (state_.cr0 & 0x40000u) && (state_.eflags & AC) && cpl() == 3 &&
        (state_.mode == CpuMode::protected_mode || state_.mode == CpuMode::virtual86) &&
        (lin % u32(size)) != 0) raise_exception(17, 0, false);
    note_data_access(lin, size, true);
    if (size == 1) write_linear8(lin, u8(v));
    else if (size == 2) write_linear16(lin, u16(v));
    else write_linear32(lin, v);
}
u32 Cpu::read_rm(const ModRm& m, int size) {
    if (m.is_register) return read_reg_index(m.rm, size);
    return read_mem(m.offset, size, m.segment);
}
void Cpu::write_rm(const ModRm& m, u32 v, int size) {
    if (m.is_register) write_reg_index(m.rm, v, size);
    else write_mem(m.offset, v, size, m.segment);
}
u32 Cpu::read_reg_field(const ModRm& m, int size) { return read_reg_index(m.reg_field, size); }
void Cpu::write_reg_field(const ModRm& m, u32 v, int size) { write_reg_index(m.reg_field, v, size); }
u32 Cpu::read_reg_index(int i, int size) {
    if (size == 1) return reg8(i);
    if (size == 2) return reg16(i);
    return state_.gpr[i];
}
void Cpu::write_reg_index(int i, u32 v, int size) {
    if (size == 1) set_reg8(i, u8(v));
    else if (size == 2) set_reg16(i, u16(v));
    else state_.gpr[i] = v;
}

bool Cpu::parity(u8 v) { return (0x9669u >> ((v ^ (v >> 4)) & 0xf)) & 1; }

// Materialize the pending arithmetic flags into EFLAGS.
void Cpu::sync_flags() {
    if (lf_op_ == LfNone) return;
    const u32 m = size_mask(lf_size_);
    const u32 a = lf_a_ & m, b = lf_b_ & m, r = lf_r_ & m;
    const u32 sign = sign_bit(lf_size_);
    u32 flags = state_.eflags & ~(CF | PF | AF | ZF | SF | OF);
    if ((state_.eip >= 0x1000 && state_.eip < 0x1040) && std::getenv("OLDBOX_CF_TRACE"))
        std::fprintf(stderr, "sync cpu=%p eip=%08x op=%d a=%08x b=%08x r=%08x eflags_in=%08x\n",
                     (void*)this, state_.eip, lf_op_, a, b, r, state_.eflags);
    switch (lf_op_) {
    case LfLogic:
        break; // CF, OF and AF cleared
    case LfAdd:
        if (u64(a) + u64(b) > m) flags |= CF;
        if ((~(a ^ b) & (a ^ r)) & sign) flags |= OF;
        if ((a ^ b ^ r) & 0x10u) flags |= AF;
        break;
    case LfSub:
        if (a < b) flags |= CF;
        if (((a ^ b) & (a ^ r)) & sign) flags |= OF;
        if ((a ^ b ^ r) & 0x10u) flags |= AF;
        break;
    case LfInc:
    case LfDec:
        // INC/DEC leave CF alone: the mask above stripped it, so restore the
        // stored bit before the SZP/AF/OF recompute (Intel SDM Vol. 1,
        // INC/DEC: "the CF flag is not affected").
        if (state_.eflags & CF) flags |= CF;
        if (lf_op_ == LfInc) {
            if (((a & sign) == 0) && ((r & sign) != 0)) flags |= OF; else flags &= ~OF;
        } else {
            if (((a & sign) != 0) && ((r & sign) == 0)) flags |= OF; else flags &= ~OF;
        }
        if ((a ^ r) & 0x10u) flags |= AF; else flags &= ~AF;
        break;
    }
    if (r == 0) flags |= ZF;
    if (r & sign) flags |= SF;
    if (parity(u8(r))) flags |= PF;
    state_.eflags = flags;
    lf_op_ = LfNone;
}

// Single-flag reads for cond(): no full materialization, no EFLAGS traffic.
bool Cpu::lf_cf() const {
    const u32 m = size_mask(lf_size_);
    const u32 a = lf_a_ & m, b = lf_b_ & m;
    switch (lf_op_) {
    case LfLogic: return false;
    case LfAdd: return u64(a) + u64(b) > m;
    case LfSub: return a < b;
    case LfInc:
    case LfDec: return (state_.eflags & CF) != 0; // preserved by INC/DEC
    default: return (state_.eflags & CF) != 0;
    }
}

bool Cpu::lf_of() const {
    const u32 m = size_mask(lf_size_);
    const u32 a = lf_a_ & m, b = lf_b_ & m, r = lf_r_ & m;
    const u32 sign = sign_bit(lf_size_);
    switch (lf_op_) {
    case LfLogic: return false;
    case LfAdd: return ((~(a ^ b) & (a ^ r)) & sign) != 0;
    case LfSub: return (((a ^ b) & (a ^ r)) & sign) != 0;
    case LfInc: return ((a & sign) == 0) && ((r & sign) != 0);
    case LfDec: return ((a & sign) != 0) && ((r & sign) == 0);
    default: return (state_.eflags & OF) != 0;
    }
}

u32 Cpu::get_flag(u32 f) {
    if (lf_op_ != LfNone) sync_flags();
    return state_.eflags & f;
}

void Cpu::set_szp(u32 result, int size) {
    sync_flags();
    result = truncate(result, size);
    set_flag(ZF, result == 0);
    set_flag(SF, (result & sign_bit(size)) != 0);
    set_flag(PF, parity(u8(result)));
}
void Cpu::set_add(u32 a, u32 b, u32 r, int size, u32 carry) {
    sync_flags();
    const u32 m = size_mask(size);
    r &= m; a &= m; b &= m;
    const u64 full = u64(a) + u64(b) + u64(carry);
    set_flag(CF, full > m);
    set_flag(OF, ((~(a ^ b) & (a ^ r)) & sign_bit(size)) != 0);
    set_flag(AF, ((a ^ b ^ r) & 0x10u) != 0);
    set_szp(r, size);
}
void Cpu::set_sub(u32 a, u32 b, u32 r, int size, u32 carry) {
    sync_flags();
    const u32 m = size_mask(size);
    r &= m; a &= m; b &= m;
    const u64 subtrahend = u64(b) + u64(carry);
    set_flag(CF, u64(a) < subtrahend);
    set_flag(OF, (((a ^ b) & (a ^ r)) & sign_bit(size)) != 0);
    set_flag(AF, ((a ^ b ^ r) & 0x10u) != 0);
    set_szp(r, size);
}
void Cpu::set_logic(u32 r, int size) { sync_flags(); set_flag(CF, false); set_flag(OF, false); set_flag(AF, false); set_szp(r, size); }
void Cpu::set_incdec(u32 a, u32 r, int size, bool inc) {
    sync_flags();
    const u32 m = size_mask(size);
    a &= m; r &= m;
    // Signed overflow for INC/DEC: INC overflows when a positive value wraps
    // to negative; DEC overflows when a negative value wraps to positive.
    if (inc) set_flag(OF, ((a & sign_bit(size)) == 0) && ((r & sign_bit(size)) != 0));
    else set_flag(OF, ((a & sign_bit(size)) != 0) && ((r & sign_bit(size)) == 0));
    set_flag(AF, ((a ^ r) & 0x10u) != 0);
    set_szp(r, size);
}

bool Cpu::cond(int cc) {
    if (lf_op_ != LfNone) {
        switch (cc) {
        case 0: return lf_of();
        case 1: return !lf_of();
        case 2: return lf_cf();
        case 3: return !lf_cf();
        case 4: return (lf_r_ & size_mask(lf_size_)) == 0;
        case 5: return (lf_r_ & size_mask(lf_size_)) != 0;
        case 6: return lf_cf() || (lf_r_ & size_mask(lf_size_)) == 0;
        case 7: return !lf_cf() && (lf_r_ & size_mask(lf_size_)) != 0;
        case 8: return (lf_r_ & sign_bit(lf_size_)) != 0;
        case 9: return (lf_r_ & sign_bit(lf_size_)) == 0;
        case 10: return parity(u8(lf_r_));
        case 11: return !parity(u8(lf_r_));
        case 12: return ((lf_r_ & sign_bit(lf_size_)) != 0) != lf_of();
        case 13: return ((lf_r_ & sign_bit(lf_size_)) != 0) == lf_of();
        case 14: return (lf_r_ & size_mask(lf_size_)) == 0 ||
                        (((lf_r_ & sign_bit(lf_size_)) != 0) != lf_of());
        default: return (lf_r_ & size_mask(lf_size_)) != 0 &&
                        (((lf_r_ & sign_bit(lf_size_)) != 0) == lf_of());
        }
    }
    return cond_impl(cc);
}

bool Cpu::cond_impl(int cc) const {
    // LfNone here: plain EFLAGS reads, no materialization needed.
    const bool cf = (state_.eflags & CF) != 0, zf = (state_.eflags & ZF) != 0,
               sf = (state_.eflags & SF) != 0, of = (state_.eflags & OF) != 0,
               pf = (state_.eflags & PF) != 0;
    switch (cc & 15) {
    case 0x0: return of;                    // O
    case 0x1: return !of;                   // NO
    case 0x2: return cf;                    // B/C
    case 0x3: return !cf;                   // AE/NC
    case 0x4: return zf;                    // Z/E
    case 0x5: return !zf;                   // NZ/NE
    case 0x6: return cf || zf;              // BE
    case 0x7: return !cf && !zf;            // A
    case 0x8: return sf;                    // S
    case 0x9: return !sf;                   // NS
    case 0xa: return pf;                    // P
    case 0xb: return !pf;                   // NP
    case 0xc: return sf != of;              // L
    case 0xd: return sf == of;              // GE
    case 0xe: return zf || sf != of;        // LE
    case 0xf: return !zf && sf == of;       // G
    }
    return false;
}

Descriptor Cpu::read_descriptor_checked(u16 selector) {
    if ((selector & ~7u) == 0) exception_gp(0);
    const u32 base = (selector & 4u) ? ldt_base_ : state_.gdtr_base;
    const u32 table_limit = (selector & 4u) ? ldt_limit_ : state_.gdtr_limit;
    if ((selector & ~7u) + 7u > table_limit) exception_gp(selector & ~3u);
    return read_descriptor(base, selector);
}

void Cpu::set_descriptor_accessed(u16 selector) {
    // The processor sets the Accessed bit when a code/data descriptor is
    // loaded (Intel PRM Vol. 3, 3.4.3).  It only writes when the bit is clear.
    if (state_.mode != CpuMode::protected_mode) return;
    const u32 table = (selector & 4u) ? ldt_base_ : state_.gdtr_base;
    const u32 limit = (selector & 4u) ? ldt_limit_ : state_.gdtr_limit;
    if ((selector & ~7u) + 7u > limit) return;
    const u32 lin = table + (selector & 0xfff8u) + 5;
    const u8 access = read_linear8_super(lin);
    if ((access & 0x10) && !(access & 0x01)) write_linear8_super(lin, u8(access | 0x01));
}

Descriptor Cpu::read_descriptor(u32 base, u16 selector) {
    const u32 off = selector & 0xfff8u;
    if (off + 7 > (selector & 4 ? 0xffffu : 0xffffu)) {
        // Limits are checked by callers with the actual table limit.
    }
    const u32 lin = base + off;
    const u8 b[8] = {read_linear8_super(lin), read_linear8_super(lin + 1), read_linear8_super(lin + 2), read_linear8_super(lin + 3),
                     read_linear8_super(lin + 4), read_linear8_super(lin + 5), read_linear8_super(lin + 6), read_linear8_super(lin + 7)};
    Descriptor d;
    d.limit = u32(le16(b)) | (u32(b[6] & 0x0f) << 16);
    d.base = u32(le16(b + 2)) | (u32(b[4]) << 16) | (u32(b[7]) << 24);
    d.access = b[5];
    d.flags = b[6] & 0xf0;
    // Gate descriptors reuse bytes 0-3 and 6 for selector/offset/parameters.
    d.offset = u32(le16(b)) | (u32(le16(b + 6)) << 16);
    d.selector = le16(b + 2);
    d.param_count = b[4] & 0x1f;
    if (b[6] & 0x80) { d.limit = (d.limit << 12) | 0xfff; }
    return d;
}

void Cpu::load_segment_8086(SegReg seg, u16 selector) {
    auto& s = state_.seg[unsigned(seg)];
    s.selector = selector;
    s.base = u32(selector) << 4;
    if (state_.mode == CpuMode::real) {
        // On the 386+ a real-mode load writes only the visible selector and
        // the hidden base (selector << 4): the cached limit, attributes and
        // validity survive from the last protected-mode load.  This residual
        // state is the basis of unreal mode, and DOS/4GW's VMM depends on it
        // (e.g. an ES whose 64 KiB limit came from a protected-mode alias
        // keeps that limit after "mov es, ax" in real mode).  A segment that
        // was unusable (null selector in protected mode) stays unusable in
        // real-address mode (PRM Vol. 3, 8.8).  V86-mode loads, in contrast,
        // reset the hidden part to a 64 KiB data segment.
    } else {
        s.limit = 0xffff;
        s.access = seg == SegReg::cs ? 0x9b : 0x93;
        s.flags = 0;
        s.valid = true;
    }
}

void Cpu::load_segment_raw(SegReg seg, u16 selector) {
    if (state_.mode != CpuMode::protected_mode) {
        load_segment_8086(seg, selector);
        return;
    }
    auto& s = state_.seg[unsigned(seg)];
    s.selector = selector;
    s.valid = true;
    if ((selector & ~3u) == 0) {
        s.base = 0; s.limit = 0; s.access = 0; s.flags = 0; s.valid = false;
        return;
    }
    const u32 base = (selector & 4u) ? ldt_base_ : state_.gdtr_base;
    const u32 table_limit = (selector & 4u) ? ldt_limit_ : state_.gdtr_limit;
    if ((selector & ~7u) + 7 > table_limit) exception_gp(selector & ~3u);
    const Descriptor d = read_descriptor(base, selector);
    if (!(d.access & 0x80)) { // present
        exception_gp(selector & ~3u);
    }
    set_descriptor_accessed(selector);
    s.base = d.base;
    s.limit = d.limit;
    s.access = d.access;
    s.flags = d.flags;
    s.valid = true;
}

void Cpu::load_stack_segment(u16 selector, int cpl) {
    // Privilege stack loaded by an interlevel return or interrupt: the
    // selector must name a present, writable data segment with DPL=RPL=CPL.
    // Expand-down stacks are allowed (Intel SDM Vol. 3, 4.8.5).
    if ((selector & ~7u) == 0) exception_gp(0);
    const Descriptor d = read_descriptor_checked(selector);
    const u8 type = d.access & 0x1f;
    const bool data = (d.access & 0x10) && !(d.access & 0x08);
    if (!data || !(type & 2) || ((d.access >> 5) & 3) != cpl || (selector & 3) != cpl)
        exception_gp(selector & ~3u);
    if (!(d.access & 0x80)) throw CpuException{11, u32(selector & ~3u), true};
    load_segment_raw(SegReg::ss, selector);
}

void Cpu::load_segment(SegReg seg, u16 selector) {
    // MOV SS / POP SS / LSS inhibit interrupts until after the following
    // instruction.  The Award flash utility's real-mode call thunk relies on
    // this when it switches stacks without CLI.
    if (seg == SegReg::ss) { ss_inhibit_ = true; stop(kStopSsShadow); }
    if (state_.mode != CpuMode::protected_mode) {
        load_segment_8086(seg, selector);
        return;
    }
    if (seg == SegReg::cs) { load_cs_far(selector, state_.eip); return; }
    if ((selector & ~3u) == 0 && seg != SegReg::ss) {
        load_segment_raw(seg, selector);
        return;
    }
    const u32 table_base = (selector & 4u) ? ldt_base_ : state_.gdtr_base;
    const u32 table_limit = (selector & 4u) ? ldt_limit_ : state_.gdtr_limit;
    if ((selector & ~7u) + 7 > table_limit) exception_gp(selector & ~3u);
    const Descriptor d = read_descriptor(table_base, selector);
    const u8 type = d.access & 0x1f;
    const bool code = (type & 0x18) == 0x18;
    // A data segment has S=1 and the code/data type bit (bit 3) clear.  The
    // S bit alone is also set for code segments and must not make a code
    // segment acceptable for SS.
    const bool data = (type & 0x10) != 0 && (type & 0x08) == 0;
    const int dpl = (d.access >> 5) & 3;
    // Type and privilege checks precede the present check (Intel PRM Vol. 2,
    // MOV): a non-present SS descriptor gives #SS, a non-present DS/ES/FS/GS
    // descriptor gives #NP.
    if (seg == SegReg::ss) {
        // SS must be a writable data segment; expand-down stacks are valid.
        if (!data || !(type & 2)) exception_gp(selector & ~3u);
        if (dpl != cpl()) exception_gp(selector & ~3u);
        if ((selector & 3) != cpl()) exception_gp(selector & ~3u);
        if (!(d.access & 0x80)) throw CpuException{12, u32(selector & ~3u), true};
    } else {
        if (!data && !(code && (type & 2))) exception_gp(selector & ~3u);
        // The E bit in a data descriptor is the expand-down flag, not the
        // conforming bit of a code descriptor.  Only conforming code skips
        // the DPL check when loaded into DS/ES/FS/GS.
        if (data || !(type & 0x04)) {
            if (dpl < std::max(cpl(), int(selector & 3))) exception_gp(selector & ~3u);
        }
        if (!(d.access & 0x80)) throw CpuException{11, u32(selector & ~3u), true};
    }
    load_segment_raw(seg, selector);
}

void Cpu::clear_inaccessible_data_segments(int new_cpl) {
    for (SegReg seg : {SegReg::es, SegReg::ds, SegReg::fs, SegReg::gs}) {
        auto& s = state_.seg[unsigned(seg)];
        if (!s.valid) continue;
        // Conforming code segments are always accessible at a numerically
        // greater CPL and must not be cleared on a return to an outer ring
        // (Intel SDM Vol. 3, 4.8.6 step 5).
        const bool code = (s.access & 0x18) == 0x18;
        const bool conforming = code && (s.access & 0x04);
        if (!conforming && ((s.access >> 5) & 3) < new_cpl) {
            s.selector = 0;
            s.base = 0;
            s.limit = 0;
            s.access = 0;
            s.flags = 0;
            s.valid = false;
        }
    }
}

void Cpu::load_cs_far_8086(u16 selector, u32 offset, bool wide) {
    if (wide && offset > 0xffffu) exception_gp(0);
    load_segment_8086(SegReg::cs, selector);
    state_.eip = wide ? offset : (offset & 0xffffu);
    clear_prefixes();
}

void Cpu::load_cs_far_raw(u16 selector, u32 offset, int cpl_override) {
    if (state_.mode != CpuMode::protected_mode) {
        load_cs_far_8086(selector, offset, state_.mode == CpuMode::virtual86 && opsize32_);
        return;
    }
    auto& cs = state_.seg[unsigned(SegReg::cs)];
    const u32 base = (selector & 4u) ? ldt_base_ : state_.gdtr_base;
    const u32 lim = (selector & 4u) ? ldt_limit_ : state_.gdtr_limit;
    if ((selector & ~7u) + 7 > lim) exception_gp(selector & ~3u);
    const Descriptor d = read_descriptor(base, selector);
    if (!(d.access & 0x08) || !(d.access & 0x10)) exception_gp(selector & ~3u); // not code
    if (!(d.access & 0x80)) throw CpuException{11, u32(selector & ~3u), true};  // not present
    const int cpl_now = cpl_override >= 0 ? cpl_override : cpl();
    const int rpl = selector & 3;
    const int dpl = (d.access >> 5) & 3;
    // A direct far transfer may only stay at the same privilege level (or
    // enter a conforming segment); privilege changes require a gate.
    if (d.access & 0x04) {
        // Conforming code: the RPL is ignored; DPL is the lowest CPL allowed.
        if (dpl > cpl_now) exception_gp(selector & ~3u);
    } else {
        if (rpl > cpl_now) exception_gp(selector & ~3u);
        if (dpl != cpl_now) exception_gp(selector & ~3u);
    }
    if (offset > d.limit) exception_gp(0);
    set_descriptor_accessed(selector);
    // CS.RPL always reflects the new CPL, even if the selector image used a
    // smaller RPL (interrupt gates, conforming transfers, returns).
    cs.selector = u16((selector & ~3u) | u16(cpl_now & 3));
    cs.base = d.base;
    cs.limit = d.limit;
    cs.access = d.access;
    cs.flags = d.flags;
    cs.valid = true;
    state_.eip = offset;
    clear_prefixes();
}
void Cpu::load_cs_far(u16 selector, u32 offset, int cpl_override) { load_cs_far_raw(selector, offset, cpl_override); }

void Cpu::do_far_transfer(u16 sel, u32 off, bool call, int size) {
    if (state_.mode != CpuMode::protected_mode) {
        // Real-address and virtual-8086 far transfers only use 8086-style
        // selectors; gates and TSS descriptors do not exist there.
        if (call) {
            if (state_.mode == CpuMode::virtual86 && size == 4 && off > 0xffffu) exception_gp(0);
            push_value(state_.seg[unsigned(SegReg::cs)].selector, size);
            push_value(state_.eip, size);
        }
        load_cs_far(sel, off);
        return;
    }
    if ((sel & ~7u) == 0) exception_gp(0);
    const Descriptor d = read_descriptor_checked(sel);
    const bool present = (d.access & 0x80) != 0;
    const u8 type = d.access & 0x1f;
    if (d.access & 0x10) { // code or data segment descriptor
        if (!(d.access & 0x08)) exception_gp(sel & ~3u); // not a code segment
        if (!present) throw CpuException{11, u32(sel & ~3u), true};
        if (off > d.limit) exception_gp(0);
        if (call) {
            push_value(state_.seg[unsigned(SegReg::cs)].selector, size);
            push_value(state_.eip, size);
        }
        load_cs_far(sel, off);
        return;
    }
    if (!present) throw CpuException{11, u32(sel & ~3u), true};
    const int gate_dpl = (d.access >> 5) & 3;
    const int rpl = sel & 3;
    if (type == 0x04 || type == 0x0c) { // call gate
        do_call_gate(sel, d, off, call, size);
        return;
    }
    if (type == 0x05) { // task gate
        if (gate_dpl < cpl() || gate_dpl < rpl) exception_gp(sel & ~3u);
        do_task_switch(d.selector, call, false, false);
        return;
    }
    if (type == 0x01 || type == 0x03 || type == 0x09 || type == 0x0b) { // TSS descriptor
        if (gate_dpl < cpl() || gate_dpl < rpl) exception_gp(sel & ~3u);
        if (type == 0x03 || type == 0x0b) exception_gp(sel & ~3u); // busy
        do_task_switch(sel, call, false, false);
        return;
    }
    exception_gp(sel & ~3u);
}

void Cpu::do_far_jump(u16 sel, u32 off) { do_far_transfer(sel, off, false, opsize()); }
void Cpu::do_far_call(u16 sel, u32 off, int size) { do_far_transfer(sel, off, true, size); }

void Cpu::do_call_gate(u16 gate_selector, const Descriptor& gate, u32 offset, bool call, int size) {
    const int old_cpl = cpl();
    const int gate_dpl = (gate.access >> 5) & 3;
    if (gate_dpl < old_cpl || gate_dpl < (gate_selector & 3)) exception_gp(gate_selector & ~3u);
    if (!(gate.access & 0x80)) throw CpuException{11, u32(gate_selector & ~3u), true};
    const u16 target_sel = gate.selector;
    if ((target_sel & ~7u) == 0) exception_gp(0);
    // The RPL bits of a call gate's target selector are not part of the
    // privilege check: Windows 95 stores the ring-3 alias (for example
    // 1D2F) in the gate and expects the gate to enter ring 0 at 1D2C.
    // load_cs_far_raw() applies direct-far-transfer rules, so mask the RPL
    // before handing it the gate target.
    const u16 target_cs = u16(target_sel & ~3u);
    const Descriptor target = read_descriptor_checked(target_sel);
    const u8 ttype = target.access & 0x1f;
    const bool code = (target.access & 0x10) && (target.access & 0x08);
    const int target_dpl = (target.access >> 5) & 3;
    if (!code || target_dpl > old_cpl) exception_gp(target_sel & ~3u);
    if (!(target.access & 0x80)) throw CpuException{11, u32(target_sel & ~3u), true};
    const bool conforming = (ttype & 0x04) != 0;
    const bool more_privilege = call && !conforming && target_dpl < old_cpl;
    if (!call && !conforming && target_dpl != old_cpl) exception_gp(target_sel & ~3u);
    const bool gate32 = (gate.access & 0x0f) == 0x0c;
    const int push_size = gate32 ? 4 : 2;
    u32 target_off = gate.offset;
    if (!gate32) target_off &= 0xffffu;
    if (target_off > target.limit) exception_gp(0);
    const u16 old_ss = state_.seg[unsigned(SegReg::ss)].selector;
    const u32 old_sp = stack_pointer();
    if (more_privilege) {
        if (tr_selector_ == 0) throw CpuException{10, u32(tr_selector_ & ~3u), true};
        const u32 esp_off = tr_32bit_ ? (4u + u32(target_dpl) * 8u) : (2u + u32(target_dpl) * 4u);
        const u32 ss_off = esp_off + (tr_32bit_ ? 4u : 2u);
        if (ss_off + (tr_32bit_ ? 1u : 1u) > tr_limit_) throw CpuException{10, u32(tr_selector_ & ~3u), true};
        const u32 new_esp = tr_32bit_ ? read_linear32_super(tr_base_ + esp_off)
                                      : u32(read_linear16_super(tr_base_ + esp_off));
        const u16 new_ss = u16(read_linear16_super(tr_base_ + ss_off));
        if ((new_ss & ~7u) == 0) throw CpuException{10, u32(new_ss & ~3u), true};
        const Descriptor sd = read_descriptor_checked(new_ss);
        if (((sd.access >> 5) & 3) != target_dpl || (new_ss & 3) != target_dpl ||
            !(sd.access & 0x10) || !(sd.access & 0x02) || (sd.access & 0x08) != 0)
            throw CpuException{10, u32(new_ss & ~3u), true};
        if (!(sd.access & 0x80)) throw CpuException{12, u32(new_ss & ~3u), true};
        const u32 nparams = gate.param_count;
        std::array<u32, 32> params{};
        for (u32 i = 0; i < nparams; ++i) {
            params[i] = read_mem(old_sp + i * u32(push_size), push_size, SegReg::ss);
        }
        load_segment_raw(SegReg::ss, new_ss);
        state_.gpr[4] = new_esp;
        cpl_override_ = target_dpl;
        push_value(old_ss, push_size);
        push_value(old_sp, push_size);
        for (u32 i = nparams; i > 0; --i) push_value(params[i - 1], push_size);
        push_value(state_.seg[unsigned(SegReg::cs)].selector, push_size);
        push_value(state_.eip, push_size);
        load_cs_far_raw(target_cs, target_off, target_dpl);
        cpl_override_ = -1;
    } else {
        if (call) {
            push_value(state_.seg[unsigned(SegReg::cs)].selector, push_size);
            push_value(state_.eip, push_size);
        }
        load_cs_far_raw(target_cs, target_off, old_cpl);
    }
}
void Cpu::do_far_return(int size, u16 extra) {
    const u32 initial_sp = stack_pointer();
    const u32 off = read_mem(initial_sp, size, SegReg::ss);
    const u16 sel = u16(read_mem((initial_sp + u32(size)) & offset_mask(stack32() ? 4 : 2), size, SegReg::ss));
    if (state_.mode == CpuMode::protected_mode && (sel & 3) < cpl()) exception_gp(sel & ~3u);

    if (state_.mode != CpuMode::protected_mode) {
        // Real-address and V86 returns only use the 8086 selector rules.  Load
        // CS before consuming the frame: if the target offset is outside the
        // V86 limit the fault is restartable and SS:SP must stay untouched.
        load_cs_far(sel, off, state_.mode == CpuMode::virtual86 ? int(sel & 3) : -1);
        set_stack_pointer(initial_sp + u32(size) * 2);
        if (extra) set_stack_pointer(stack_pointer() + extra);
        return;
    }

    const int old_cpl = cpl();
    const int new_cpl = sel & 3;
    if (new_cpl <= old_cpl) {
        // Same-level (or conforming) return.  A not-present code descriptor
        // raises #NP and Windows 95's demand loader retries the RETF after
        // marking the LDT entry present.  The frame must therefore not be
        // popped before the descriptor is validated: the #NP frame records
        // SS:SP at the start of the instruction, and the handler returns to
        // the same RETF with the same stack.  Previously the pops happened
        // first, the retry consumed the next two words (usually zero) and
        // turned a successful lazy load into #GP(0) — the SUWIN GP fault.
        load_cs_far(sel, off, new_cpl);
        set_stack_pointer(initial_sp + u32(size) * 2);
        if (extra) set_stack_pointer(stack_pointer() + extra);
        return;
    }

    // Interlevel (outer-privilege) return: the frame also carries SS:ESP.
    // RET imm16 discards the callee's parameters before SS:ESP is popped
    // (Intel SDM Vol. 2, RET: ESP <- ESP + SRC in RETURN-OUTER-PRIVILEGE).
    const u32 sp = initial_sp + u32(size) * 2 + extra;
    const u32 esp = read_mem(sp, size, SegReg::ss);
    const u16 ss = u16(read_mem(sp + u32(size), size, SegReg::ss));
    load_stack_segment(ss, new_cpl);
    state_.gpr[4] = size == 2 ? (esp & 0xffffu) : esp;
    load_cs_far(sel, off, new_cpl);
    clear_inaccessible_data_segments(sel & 3);
}
void Cpu::do_iret(int size) {
    sync_flags();
    if (state_.mode == CpuMode::real) {
        const u32 off = pop_value(size);
        const u16 sel = u16(pop_value(size));
        const u32 flags = pop_value(size);
        if (size == 2) {
            state_.eflags = (state_.eflags & 0xffff0000u) | (flags & 0xffffu) | 2u;
        } else {
            state_.eflags = (flags & 0x00ffffffu) | 2u;
        }
        load_cs_far_8086(sel, off, false);
        return;
    }
    if (state_.mode == CpuMode::virtual86) {
        // An IRET executed while already in virtual-8086 mode is an 8086-style
        // return: it stays in V86, does not pop the segment registers, and
        // cannot change VM, IOPL, VIP or VIF.
        if (((state_.eflags >> 12) & 3u) != 3u) exception_gp(0);
        u32 off = pop_value(size);
        const u16 sel = u16(pop_value(size));
        u32 flags = pop_value(size);
        if (size == 2) {
            off &= 0xffffu;
            state_.eflags = (state_.eflags & (0xffff0000u | IOPL)) |
                            (flags & 0xffffu & ~u32(IOPL)) | 2u;
        } else {
            state_.eflags = (flags & 0x00ffffffu & ~(VM | IOPL | VIF | VIP)) |
                            (state_.eflags & (VM | IOPL | VIF | VIP)) | 2u;
        }
        if (off > 0xffffu) exception_gp(0);
        load_cs_far_8086(sel, off, false);
        return;
    }
    if (state_.eflags & NT) {
        // Nested-task return: the link field of the current TSS names the
        // suspended task.  Mark the current task not busy and switch back.
        if (tr_selector_ == 0 || tr_limit_ < 1) exception_gp(0);
        const u16 link = u16(read_linear16_super(tr_base_));
        do_task_switch(link, false, false, true);
        return;
    }

    const int old_cpl = cpl();
    // An IRET fault is precise: the exception frame must describe the stack
    // pointer at the start of the instruction.  The VM-return path below can
    // discover an invalid 32-bit EIP only after reading the complete 8086
    // image, so keep the original pointer and put it back before raising #GP.
    const u32 iret_esp = state_.gpr[4];
    u32 off = pop_value(size);
    const u16 sel = u16(pop_value(size));
    u32 flags = pop_value(size);
    if (size == 2) { off &= 0xffffu; flags &= 0xffffu; }
    // Only a CPL-0 IRET may return to virtual-8086 mode.  At CPL>0 a VM bit in
    // the popped image is a #GP(0), not silently ignored.
    if ((flags & VM) && old_cpl != 0) exception_gp(0);
    const bool to_v86 = (flags & VM) != 0 && old_cpl == 0;
    if (to_v86) {
        // Return to virtual-8086 mode.  Read the complete frame from the ring-0
        // stack before switching SS:ESP, then load the 8086-style segments.
        u32 esp = 0;
        u16 ss = 0, es = 0, ds = 0, fs = 0, gs = 0;
        try {
            esp = pop_value(size);
            ss = u16(pop_value(size));
            es = u16(pop_value(size));
            ds = u16(pop_value(size));
            fs = u16(pop_value(size));
            gs = u16(pop_value(size));
        } catch (const CpuException&) {
            state_.gpr[4] = iret_esp;
            throw;
        }
        if (size == 2) esp &= 0xffffu;
        if (off > 0xffffu) {
            // The 8086 return image has been read; the fault must still leave
            // the caller's stack untouched (Intel SDM Vol. 3, IRET).
            state_.gpr[4] = iret_esp;
            exception_gp(0);
        }
        load_segment_8086(SegReg::ss, ss);
        state_.gpr[4] = esp;
        state_.mode = CpuMode::virtual86;
        state_.eflags = (flags & 0x00ffffffu) | 2u;
        state_.eflags |= VM;
        load_segment_8086(SegReg::es, es);
        load_segment_8086(SegReg::ds, ds);
        load_segment_8086(SegReg::fs, fs);
        load_segment_8086(SegReg::gs, gs);
        load_cs_far_8086(sel, off, false);
        update_mode_from_cr0();
        return;
    }

    // Protected-mode return.  The return selector may not request more
    // privilege than the handler is running at.
    const int new_cpl = sel & 3;
    if (new_cpl < old_cpl) exception_gp(sel & ~3u);
    const bool outer = new_cpl > old_cpl;
    if (outer) {
        const u32 esp = pop_value(size);
        const u16 ss = u16(pop_value(size));
        load_stack_segment(ss, new_cpl);
        state_.gpr[4] = size == 2 ? (esp & 0xffffu) : esp;
    }
    load_cs_far_raw(sel, off, new_cpl);
    if (outer) clear_inaccessible_data_segments(new_cpl);
    // EFLAGS update follows the IRET rules: arithmetic flags and NT always,
    // RF/AC/ID only for a 32-bit IRET, IOPL only at CPL 0, VM/VIF/VIP only at
    // CPL 0 with a 32-bit IRET, and IF only when CPL <= IOPL.  The CPL used by
    // these checks is the CPL at the time IRET executes, before the outer-ring
    // return changes it (Intel PRM Vol. 2, RETURN-TO-OUTER-PRIVILEGE-LEVEL);
    // DOS extenders rely on a ring-0 handler returning to ring 3 with IOPL=3.
    // A protected-mode return cannot enter V86 (that case was handled above).
    u32 nf = state_.eflags;
    const u32 arithmetic = CF | PF | AF | ZF | SF | TF | DF | OF | NT;
    nf = (nf & ~arithmetic) | (flags & arithmetic);
    if (size == 4) nf = (nf & ~(RF | AC | ID)) | (flags & (RF | AC | ID));
    if (old_cpl == 0) {
        nf = (nf & ~IOPL) | (flags & IOPL);
        if (size == 4) nf = (nf & ~(VIF | VIP)) | (flags & (VIF | VIP));
        nf &= ~VM;
    }
    if (old_cpl <= int((nf >> 12) & 3u)) nf = (nf & ~IF) | (flags & IF);
    sync_flags();
    state_.eflags = nf | 2u;
    update_mode_from_cr0();
}

void Cpu::software_interrupt(int vector) {
    if (int_hook_)
        int_hook_(vector, u16(state_.gpr[0]), state_.seg[unsigned(SegReg::cs)].selector, state_.eip);
    if (vector == 3 || vector == 4) { /* debug/trap */ }
    // The interrupt always goes through the IDT/IVT to the firmware's own
    // handler; there is no interception mechanism by design.
    deliver_interrupt(vector, true);
}

bool Cpu::v86_redirect_bit(u8 vector) {
    // The interrupt redirection bitmap is the 32 bytes immediately below the
    // TSS I/O permission bitmap.  A set bit means "handle through the
    // protected-mode IDT".  A missing map behaves like all bits set.
    if ((state_.cr4 & 1u) == 0 || tr_selector_ == 0 || tr_limit_ < 0x67) return true;
    if (!tr_32bit_) return true;
    const u16 iobase = read_linear16_super(tr_base_ + 0x66);
    if (iobase < 0x68) return true;
    if (u32(iobase) > tr_limit_ + 1u) return true;
    const u32 map_base = u32(iobase) - 32u;
    if (map_base + 32u > u32(tr_limit_) + 1u) return true;
    const u8 bits = read_linear8_super(tr_base_ + map_base + (vector >> 3));
    return (bits & (1u << (vector & 7))) != 0;
}

void Cpu::v86_redirect_interrupt(u8 vector) {
    // Method 5: call the 8086-style handler without leaving V86.
    if (u32(vector) * 4u + 3u > 0x3ffu) exception_gp(0);
    const u16 off = u16(read_linear16(u32(vector) * 4u));
    const u16 seg = u16(read_linear16(u32(vector) * 4u + 2u));
    // The pushed flags image always carries IOPL=3, independent of the
    // stored IOPL (Intel SDM Vol. 1, 21.1: "the IOPL field is always 3").
    // NT is pushed as stored; V86 code cannot set it.
    const u32 flags = ((state_.eflags & 0xffffu) & ~u32(NT)) | IOPL;
    push16(u16(flags));
    push16(state_.seg[unsigned(SegReg::cs)].selector);
    push16(u16(state_.eip));
    state_.eflags &= ~(IF | TF);
    load_cs_far_8086(seg, off, false);
}

void Cpu::deliver_interrupt(int vector, bool software) {
    struct DebugSuppress {
        bool& flag;
        bool old;
        explicit DebugSuppress(bool& f) : flag(f), old(f) { flag = true; }
        ~DebugSuppress() { flag = old; }
    } debug_suppress_guard(debug_suppress_);
    if (vector < 0 || vector > 255) return;
    last_interrupt_ = u32(vector);
    sync_flags();
    const u32 old_flags = state_.eflags;
    const u16 old_cs = state_.seg[unsigned(SegReg::cs)].selector;
    const u32 old_eip = state_.eip;

    if (state_.mode == CpuMode::real) {
        if (vector * 4 + 3 > 0x3ff) return;
        const u16 off = u16(read_physical8(vector * 4) | (u16(read_physical8(vector * 4 + 1)) << 8));
        const u16 seg = u16(read_physical8(vector * 4 + 2) | (u16(read_physical8(vector * 4 + 3)) << 8));
        push16(u16(old_flags));
        push16(old_cs);
        push16(u16(old_eip));
        // Interrupt/exception entry clears NT in the handler's EFLAGS after
        // the interrupted image has been saved (Intel SDM Vol. 3, 6.12.1.2).
        state_.eflags &= ~(IF | TF | NT);
        load_cs_far_8086(seg, off, false);
        last_delivery_size_ = 2;
        return;
    }

    if (!software) update_performance_counters(false, true);
    const bool v86 = state_.mode == CpuMode::virtual86;
    const bool policy_fault = vme_policy_fault_;
    vme_policy_fault_ = false;
    const int old_cpl = cpl();
    const u8 ivec = u8(vector);
    if (v86) {
        const u32 iopl = (old_flags >> 12) & 3u;
        if (software && ivec != 3) {
            // INT3 is the one software interrupt exempt from the V86 IOPL
            // check; every other INTn is sensitive to it.
            if (state_.cr4 & 1u) {
                if (v86_redirect_bit(ivec)) {
                    if (iopl < 3) {
                        // The #GP is generated by the VME policy itself; it
                        // must reach the protected-mode monitor, not be
                        // re-redirected through method 6.
                        vme_policy_fault_ = true;
                        throw CpuException{13, 0, true};
                    }
                    // IOPL=3 and redirection bit set: protected-mode handler.
                } else {
                    v86_redirect_interrupt(ivec);
                    return;
                }
            } else if (iopl < 3) {
                throw CpuException{13, 0, true};
            }
        } else if (!software && (state_.cr4 & 1u) && iopl < 3 &&
                   !v86_redirect_bit(ivec) &&
                   !(vector >= 32 && (old_flags & VIF)) &&
                   !(vector == 13 && policy_fault)) {
            // VME method 6: with IOPL<3 and the redirection bit clear the
            // event goes to the 8086 program's IVT.  With VIF set only
            // exceptions and NMI (vectors below 32) take this path;
            // maskable interrupts use method 4.
            v86_redirect_interrupt(ivec);
            return;
        }
    }

    if (u32(vector) * 8 + 7 > state_.idtr_limit) { logf(LogLevel::error, "cpu", "IDT limit exceeded for vector {} (limit {:x})", vector, state_.idtr_limit); state_.shutdown = true; stop(kStopShutdown); return; }
    const u32 g = state_.idtr_base + u32(vector) * 8;
    const u8 type = read_linear8_super(g + 5);
    if (!(type & 0x80)) { logf(LogLevel::error, "cpu", "IDT gate {} not present (type {:02x})", vector, type); state_.shutdown = true; stop(kStopShutdown); return; }
    const u8 attr = type & 0x1f;
    if (attr == 0x05) { // task gate
        const u16 task_sel = u16(read_linear8_super(g + 2) | (u16(read_linear8_super(g + 3)) << 8));
        const u8 gate_dpl = (type >> 5) & 3;
        if (software && gate_dpl < old_cpl) throw CpuException{13, u32(task_sel & ~3u), true};
        do_task_switch(task_sel, false, true, false);
        last_delivery_size_ = 4;
        return;
    }
    const bool is32 = (attr & 0x0f) == 0x0e || (attr & 0x0f) == 0x0f;
    if (!is32 && !((attr & 0x0f) == 0x06 || (attr & 0x0f) == 0x07)) { logf(LogLevel::error, "cpu", "bad gate type {:02x} for vector {}", attr, vector); state_.shutdown = true; stop(kStopShutdown); return; }
    if (v86 && !is32) throw CpuException{13, 0, true};
    u32 off = u32(read_linear8_super(g)) | (u32(read_linear8_super(g + 1)) << 8) |
              (u32(read_linear8_super(g + 6)) << 16) | (u32(read_linear8_super(g + 7)) << 24);
    const u16 sel = u16(read_linear8_super(g + 2) | (u16(read_linear8_super(g + 3)) << 8));
    if (!is32) off &= 0xffffu;
    const u8 dpl = (type >> 5) & 3;
    if (software && dpl < old_cpl) throw CpuException{13, u32(sel & ~3u), true};
    if ((sel & ~7u) == 0 || (sel & ~7u) + 7 > ((sel & 4) ? ldt_limit_ : state_.gdtr_limit))
        throw CpuException{13, u32(sel & ~3u), true};
    const Descriptor target = read_descriptor((sel & 4) ? ldt_base_ : state_.gdtr_base, sel);
    if (!(target.access & 0x10) || !(target.access & 0x08))
        throw CpuException{13, u32(sel & ~3u), true};
    if (!(target.access & 0x80)) throw CpuException{11, u32(sel & ~3u), true};
    const int new_cpl = (target.access >> 5) & 3;
    if (v86 && new_cpl != 0) throw CpuException{13, u32(sel & ~3u), true};
    const bool change_privilege = (new_cpl < old_cpl) || (old_flags & VM) != 0;
    auto tss_stack = [&](u32& out_esp, u16& out_ss) {
        if (tr_selector_ == 0) throw CpuException{10, u32(tr_selector_ & ~3u), true};
        if (tr_32bit_) {
            if (tr_limit_ < 0x67) throw CpuException{10, u32(tr_selector_ & ~3u), true};
            out_esp = read_linear32_super(tr_base_ + 4);
            out_ss = u16(read_linear16_super(tr_base_ + 8));
        } else {
            // 16-bit TSS: SP0/SS0 live at offsets 2 and 4.  Windows 95
            // standard mode uses such a TSS for its protected-mode handlers;
            // treating every TSS as 32-bit raised #TS(0x88) here.
            if (tr_limit_ < 0x2b) throw CpuException{10, u32(tr_selector_ & ~3u), true};
            out_esp = u32(read_linear16_super(tr_base_ + 2));
            out_ss = u16(read_linear16_super(tr_base_ + 4));
        }
    };
    if (v86) {
        // Virtual-8086 calls the protected-mode handler through a ring-0
        // TSS stack.  The complete 8086 register image is preserved.
        u32 new_esp = 0;
        u16 new_ss = 0;
        tss_stack(new_esp, new_ss);
        const u16 old_ss = state_.seg[unsigned(SegReg::ss)].selector;
        const u32 old_esp = state_.gpr[4];
        const u16 old_es = state_.seg[unsigned(SegReg::es)].selector;
        const u16 old_ds = state_.seg[unsigned(SegReg::ds)].selector;
        const u16 old_fs = state_.seg[unsigned(SegReg::fs)].selector;
        const u16 old_gs = state_.seg[unsigned(SegReg::gs)].selector;
        // Leave V86 before loading the ring-0 stack descriptor.
        state_.eflags &= ~(VM | TF | RF | NT);
        state_.mode = CpuMode::protected_mode;
        // The privilege change is architecturally complete before the frame is
        // written; use the target CPL for page checks.
        cpl_override_ = 0;
        load_segment_raw(SegReg::ss, new_ss);
        state_.gpr[4] = new_esp;
        u32 frame_flags = old_flags;
        if ((state_.cr4 & 1u) && ((old_flags >> 12) & 3u) < 3u) {
            // Method 4/6 image: IOPL reads as 3 and IF mirrors VIF.
            frame_flags = (frame_flags | IOPL) & ~IF;
            if (old_flags & VIF) frame_flags |= IF;
        }
        push32(old_gs);
        push32(old_fs);
        push32(old_ds);
        push32(old_es);
        push32(old_ss);
        push32(old_esp);
        push32(frame_flags);
        push32(old_cs);
        push32(old_eip);
        if (!((attr & 0x0f) == 0x07 || (attr & 0x0f) == 0x0f)) state_.eflags &= ~IF;
        state_.eflags &= ~(TF | RF | NT);
        load_cs_far_raw(sel, off, 0);
        cpl_override_ = -1;
        load_segment_raw(SegReg::es, 0);
        load_segment_raw(SegReg::ds, 0);
        load_segment_raw(SegReg::fs, 0);
        load_segment_raw(SegReg::gs, 0);
        last_delivery_size_ = 4;
        return;
    }
    if (change_privilege) {
        u32 new_esp = 0;
        u16 new_ss = 0;
        tss_stack(new_esp, new_ss);
        const u16 old_ss = state_.seg[unsigned(SegReg::ss)].selector;
        const u32 old_esp = state_.gpr[4];
        cpl_override_ = new_cpl;
        load_segment_raw(SegReg::ss, new_ss);
        set_stack_pointer(new_esp);
        if (is32) {
            push32(old_ss);
            push32(old_esp);
            push32(old_flags);
            push32(old_cs);
            push32(old_eip);
        } else {
            push16(u16(old_ss));
            push16(u16(old_esp));
            push16(u16(old_flags));
            push16(old_cs);
            push16(u16(old_eip));
        }
    } else {
        if (is32) {
            push32(old_flags);
            push32(old_cs);
            push32(old_eip);
        } else {
            push16(u16(old_flags));
            push16(old_cs);
            push16(u16(old_eip));
        }
    }
    state_.eflags &= ~(TF | RF | NT);
    if (!((attr & 0x0f) == 0x07 || (attr & 0x0f) == 0x0f)) state_.eflags &= ~IF;
    state_.eflags &= ~VM;
    load_cs_far_raw(sel, off, new_cpl);
    cpl_override_ = -1;
    last_delivery_size_ = is32 ? 4 : 2;
}

// access-byte bit tests used by the string bulk path
[[nodiscard]] static bool bit_test(u8 v, int bit) { return (v >> bit) & 1u; }

// Forward dword-granular REP MOVSD (mov=true) / STOSD (mov=false) between
// flat segments.  Both linear ranges are walked page by page: translate once
// per page (the TLB hit is the common case), memcpy inside plain RAM, bump
// generations of code pages once per page, and commit ESI/EDI/ECX after each
// page so a page fault mid-string restarts with the remaining count, exactly
// like the element-wise path.
void Cpu::bulk_string(bool mov, u32 count) {
    u64 src = mov ? (u64(state_.seg[unsigned(seg_override_.value_or(SegReg::ds))].base) + string_index(6))
                  : 0;
    u64 dst = u64(state_.seg[unsigned(SegReg::es)].base) + string_index(7);
    const u32 fill = state_.gpr[0];
    // Overlapping ranges must keep the element-wise copy order: restart the
    // string with element granularity (the caller's loop handles it).
    const u64 bytes = u64(count) * 4;
    if (mov && src < dst + bytes && dst < src + bytes) {
        state_.gpr[1] = count; // restore the full count for the element loop
        return;
    }
    while (count) {
        // dwords that fit before the next page boundary on either side
        const u32 src_room = mov ? u32(0x1000u - (u32(src) & 0xfffu)) >> 2 : 0xffffffffu;
        const u32 dst_room = u32(0x1000u - (u32(dst) & 0xfffu)) >> 2;
        u32 n = count < src_room ? count : src_room;
        if (dst_room < n) n = dst_room;
        if (n == 0) {
            // a single element straddles the next boundary: fall back to the
            // element path for it (handles the page crossing), then continue
            if (mov) {
                const u32 v = read_mem(u32(src), 4, seg_override_.value_or(SegReg::ds));
                write_mem(u32(dst), v, 4, SegReg::es);
                advance_string(6, 4);
            } else {
                write_mem(u32(dst), fill, 4, SegReg::es);
            }
            advance_string(7, 4);
            --count;
            if (mov) src += 4;
            dst += 4;
            continue;
        }
        if (mov) {
            const u32 spa = translate(u32(src), false) & fast_a20_mask_;
            const u32 dpa = translate(u32(dst), true) & fast_a20_mask_;
            // both sides must be plain RAM for the memcpy
            const bool ram = spa < fast_ram_size_ && fast_ram_pages_[spa >> 16] &&
                             dpa < fast_ram_size_ && fast_ram_pages_[dpa >> 16];
            if (ram) {
                std::memcpy(fast_ram_ + dpa, fast_ram_ + spa, size_t(n) * 4);
                if (code_page_[(dpa >> 12) & (page_gen_slots_ - 1)]) {
                    const u32 page = dpa >> 12;
                    for (u32 i = 0; i < block_watch_count_; ++i)
                        if (block_watch_pages_[i] == page) { block_watch_hit_ = true; stop(kStopWatch); }
                    bump_page_gen(dpa);
                }
            } else {
                for (u32 i = 0; i < n; ++i)
                    write_mem(u32(dst) + i * 4, read_mem(u32(src) + i * 4, 4, seg_override_.value_or(SegReg::ds)), 4, SegReg::es);
            }
            advance_string(6, int(n) * 4);
            src += u64(n) * 4;
        } else {
            const u32 dpa = translate(u32(dst), true) & fast_a20_mask_;
            if (dpa < fast_ram_size_ && fast_ram_pages_[dpa >> 16]) {
                u32* p = reinterpret_cast<u32*>(fast_ram_ + dpa);
                for (u32 i = 0; i < n; ++i) p[i] = fill;
                if (code_page_[(dpa >> 12) & (page_gen_slots_ - 1)]) {
                    const u32 page = dpa >> 12;
                    for (u32 i = 0; i < block_watch_count_; ++i)
                        if (block_watch_pages_[i] == page) { block_watch_hit_ = true; stop(kStopWatch); }
                    bump_page_gen(dpa);
                }
            } else {
                for (u32 i = 0; i < n; ++i)
                    write_mem(u32(dst) + i * 4, fill, 4, SegReg::es);
            }
        }
        advance_string(7, int(n) * 4);
        dst += u64(n) * 4;
        count -= n;
    }
}

void Cpu::execute_string(u8 op) {
    const int size = (op & 1) ? opsize() : 1;
    int kind = 0;
    if (op <= 0xa5) kind = (op <= 0xa5) ? 0 : 1;
    if (op == 0xa6 || op == 0xa7) kind = 1;
    else if (op >= 0xaa && op <= 0xaf) kind = (op == 0xae || op == 0xaf) ? 3 : 2;
    // 0=movs 1=cmps 2=stos/lods 3=scas
    const u32 old_ecx = addrsize32_ ? state_.gpr[1] : (state_.gpr[1] & 0xffffu);
    u32 count = rep_ ? old_ecx : 1;
    if (rep_ && count == 0) return;
    const bool direction = get_flag(DF);
    const int delta = direction ? -size : size;
    // Bulk path for the video-blit shapes (forward REP MOVSD/STOSD between
    // plain-RAM flat segments): translates page by page and memcpys, so the
    // per-element segment/alignment/TLB work collapses into a few checks per
    // 4 KiB.  A fault mid-run commits progress page by page, exactly like the
    // element-wise restart after a #PF.
    if (rep_ && size == 4 && !direction && (kind == 0 || (kind == 2 && (op == 0xaa || op == 0xab))) &&
        addrsize32_ && cpl() != 3 && (state_.dr[7] & 0x000000ffu) == 0) {
        const SegReg src_seg = kind == 0 ? seg_override_.value_or(SegReg::ds) : SegReg::ds;
        const auto& ss = state_.seg[unsigned(src_seg)];
        const auto& sd = state_.seg[unsigned(SegReg::es)];
        // Flat, expand-up, present data segments on both sides (the same
        // predicate check_segment would enforce per element).
        const bool flat = ss.valid && !bit_test(ss.access, 2) && bit_test(ss.access, 4) && ss.limit >= 0xfffffffcu &&
                          sd.valid && !bit_test(sd.access, 2) && bit_test(sd.access, 4) && sd.limit >= 0xfffffffcu;
        if (flat) {
            bulk_string(kind == 0, count);
            // The bulk loop consumes the whole REP count; mirror it in ECX
            // exactly like the element-wise loop would.
            if (addrsize32_) state_.gpr[1] = 0;
            else set_reg16(1, 0);
            return;
        }
    }
    for (u32 i = 0; i < count; ++i) {
        if (kind == 0) {
            const u32 v = read_mem(string_index(6), size, seg_override_.value_or(SegReg::ds));
            write_mem(string_index(7), v, size, SegReg::es);
            advance_string(6, delta); advance_string(7, delta);
        } else if (kind == 1) {
            const u32 a = read_mem(string_index(6), size, seg_override_.value_or(SegReg::ds));
            const u32 b = read_mem(string_index(7), size, SegReg::es);
            set_sub(a, b, a - b, size);
            advance_string(6, delta); advance_string(7, delta);
        } else if (kind == 2) {
            if (op == 0xac || op == 0xad) { // lods
                const u32 v = read_mem(string_index(6), size, seg_override_.value_or(SegReg::ds));
                if (size == 1) set_reg8(0, u8(v)); else if (size == 2) set_reg16(0, u16(v)); else set_reg(0, v);
                advance_string(6, delta);
            } else { // stos
                if (size == 1) write_mem(string_index(7), reg8(0), 1, SegReg::es);
                else if (size == 2) write_mem(string_index(7), reg16(0), 2, SegReg::es);
                else write_mem(string_index(7), state_.gpr[0], 4, SegReg::es);
                advance_string(7, delta);
            }
        } else {
            const u32 a = size == 1 ? reg8(0) : (size == 2 ? reg16(0) : state_.gpr[0]);
            const u32 b = read_mem(string_index(7), size, SegReg::es);
            set_sub(a, b, a - b, size);
            advance_string(7, delta);
        }
        if (rep_) {
            const u32 next = (addrsize32_ ? state_.gpr[1] : (state_.gpr[1] & 0xffffu)) - 1;
            if (addrsize32_) state_.gpr[1] = next; else state_.gpr[1] = (state_.gpr[1] & 0xffff0000u) | (next & 0xffffu);
            if (kind == 1 || kind == 3) {
                const bool z = get_flag(ZF);
                if (repne_ ? z : !z) break;
            }
        }
    }
}

bool Cpu::io_allowed(u16 port) {
    if (state_.mode == CpuMode::real) return true;
    if (state_.mode != CpuMode::virtual86 && cpl() <= int((state_.eflags >> 12) & 3)) return true;
    if (tr_selector_ == 0) return false;
    if (tr_limit_ < (tr_32bit_ ? 0x67u : 0x2bu)) return false;
    // The 286 TSS has no I/O bitmap. In a 386 TSS byte 64h holds T,
    // while the independent 16-bit bitmap offset starts at 66h (Vol. 3, 6-2).
    if (!tr_32bit_) return false;
    const u16 iobase = read_linear16_super(tr_base_ + 0x66);
    if (iobase > tr_limit_) return false;
    const u32 off = u32(iobase) + (port >> 3);
    if (off > tr_limit_) return false;
    const u8 bits = read_linear8_super(tr_base_ + off);
    return (bits & (1u << (port & 7))) == 0;
}

void Cpu::inject_machine_check(u32 bank, u64 status, u64 address) {
    if (bank >= mc_status_.size()) return;
    if (mcg_status_ & 0x4u) { // a second machine check while MCIP is set shuts down
        state_.shutdown = true; stop(kStopShutdown);
        return;
    }
    mc_status_[bank] = status;
    mc_addr_[bank] = address & 0xfffffffffull;
    mcg_status_ |= 0x7u; // RIPV | EIPV | MCIP
    if ((state_.cr4 & 0x40u) && mc_ctl_[bank] != 0) {
        try {
            deliver_interrupt(18);
        } catch (...) {
            state_.shutdown = true; stop(kStopShutdown);
        }
    }
}

bool Cpu::interrupts_enabled() const {
    if (state_.mode == CpuMode::virtual86 && (state_.cr4 & 1u) &&
        ((state_.eflags >> 12) & 3u) < 3u) {
        return (state_.eflags & VIF) != 0;
    }
    if (state_.mode == CpuMode::protected_mode && (state_.cr4 & 2u) && cpl() == 3 &&
        ((state_.eflags >> 12) & 3u) < 3u) {
        return (state_.eflags & VIF) != 0;
    }
    return (state_.eflags & IF) != 0;
}

void Cpu::check_io_privilege(u16 port, u32 size) {
    if (state_.mode == CpuMode::real) return;
    for (u32 i = 0; i < size; ++i) {
        if (!io_allowed(u16(port + i))) throw CpuException{13, 0, true};
    }
}

u32 Cpu::ioport_read(int size) {
    const u16 port = u16(state_.gpr[2]);
    check_io_privilege(port, u32(size));
    state_.io_reads++;
    // Port I/O reaches the ISA bus through the PIIX4 bridge; a cycle to an
    // ISA device takes roughly a microsecond even on a fast host CPU, which
    // guest timing loops (AdLib detection waits, BIOS POST polls) rely on.
    cycles_ += 16 + 8 * size;
    if (size == 1) return bus_.io_read8(port);
    if (size == 2) return bus_.io_read16(port);
    return bus_.io_read32(port);
}
void Cpu::ioport_write(int size, u32 v) {
    const u16 port = u16(state_.gpr[2]);
    check_io_privilege(port, u32(size));
    state_.io_writes++;
    cycles_ += 16 + 8 * size;
    if (size == 1) bus_.io_write8(port, u8(v));
    else if (size == 2) bus_.io_write16(port, u16(v));
    else bus_.io_write32(port, v);
}

void Cpu::trace_current() {
    if (!trace_) return;
    CpuState t = state_;
    t.eip = opcode_ip_;
    t.seg[1].selector = opcode_cs_;
    trace_(t, u16(last_opcode_));
}

void Cpu::trace_control(const char* what, u32 target, u32 sp) {
    if (!control_trace_) return;
    const auto& cs = state_.seg[unsigned(SegReg::cs)];
    control_trace_(std::format("{} {:04x}:{:08x} -> {:04x}:{:08x} sp={:04x}", what, cs.selector, opcode_ip_,
                               cs.selector, target, sp & 0xffffu));
}

void Cpu::handle_exception(int vector, u32 error, bool has_error) {
    debug_pending_ = 0;
    cpl_override_ = -1;
    last_exception_vector_ = vector;
    last_exception_error_ = error;
    if (exception_hook_)
        exception_hook_(vector, error, state_.seg[unsigned(SegReg::cs)].selector, opcode_ip_, last_opcode_);
    logf(LogLevel::debug, "cpu", "exception {} err={} at {:04x}:{:08x} op={:04x}", vector, error,
         state_.seg[unsigned(SegReg::cs)].selector, opcode_ip_, last_opcode_);
    state_.eip = opcode_ip_;
    clear_prefixes();
    try {
        deliver_interrupt(vector);
        if (has_error) {
            const int sz = last_delivery_size_;
            const u32 sp = stack_pointer();
            const u32 nsp = (sp - u32(sz)) & offset_mask(stack32() ? 4 : 2);
            write_mem(nsp, error, sz, SegReg::ss);
            set_stack_pointer(nsp);
        }
    } catch (const CpuException& nested) {
        logf(LogLevel::warn, "cpu", "fault {} err={} while delivering exception {}", nested.vector, nested.error, vector);
        state_.shutdown = true; stop(kStopShutdown);
    } catch (...) {
        state_.shutdown = true; stop(kStopShutdown);
    }
}

void Cpu::step() {
    cpl_override_ = -1;
    if (state_.shutdown) { state_.cycles += 1; return; }
    // MOV SS/POP SS/LSS and STI inhibit maskable interrupts for exactly one
    // following instruction.  NMI and exceptions are not affected.
    const bool irq_shadow = ss_inhibit_ || sti_inhibit_;
    ss_inhibit_ = false;
    sti_inhibit_ = false;
    clear_stop(kStopSsShadow | kStopStiShadow);
    const bool ints_on = interrupts_enabled();
    // A wired PIC keeps irq_line_ current; a standalone CPU (unit tests) has
    // no line source and must poll the acknowledge callback as before.
    const bool irq_candidate = !irq_line_known_ || irq_line_;
    refresh_stop_flags();
    if (state_.halted) {
        state_.cycles += 1;
        if (state_.smi_pending && !state_.smm) { enter_smm(); return; }
        if (state_.nmi_pending && !state_.smm) { state_.halted = false; state_.nmi_pending = false; clear_stop(kStopNmi | kStopHalted); deliver_interrupt(2); }
        else if (ints_on && irq_candidate) {
            if (irq_ack_) { int v = irq_ack_(); if (v >= 0) { state_.halted = false; deliver_interrupt(v); } }
        }
        return;
    }
    if (!state_.smm && ints_on && !apic_vectors_.empty()) {
        const int v = apic_vectors_.front();
        apic_vectors_.pop_front();
        deliver_interrupt(v);
        return;
    }
    if (state_.smi_pending && !state_.smm) {
        enter_smm();
        return;
    }
    if (state_.nmi_pending && !state_.smm) {
        state_.nmi_pending = false;
        clear_stop(kStopNmi);
        deliver_interrupt(2);
        state_.halted = false;
        clear_stop(kStopHalted);
    } else if (!state_.smm && !irq_shadow && ints_on && irq_candidate) {
        const int v = irq_ack_ ? irq_ack_() : -1;
        if (v >= 0) {
            deliver_interrupt(v);
        }
    }
    const bool trace_tf = (state_.eflags & TF) != 0;
    pc_ring_[pc_ring_pos_++ & 63u] = (u32(state_.seg[1].selector) << 16) | (state_.eip & 0xffffu);
    opcode_ip_ = state_.eip;
    opcode_cs_ = state_.seg[1].selector;
    instruction_bytes_ = 0;
    clear_prefixes();
    debug_pending_ = 0;
    const u32 ibp = debug_instruction_breakpoint();
    if (ibp) {
        state_.dr[6] |= ibp | 0xffff0ff0u;
        state_.eflags |= RF;
        try {
            deliver_interrupt(1);
        } catch (...) {
            state_.shutdown = true; stop(kStopShutdown);
        }
    } else {
        bool completed = false;
        try {
            if (can_block()) {
                run_block(); // executes whole instruction chains, with its own fault handling
                return;
            }
            dcache_begin();
            if (dcache_hit_ && dcache_hit_->lean_tag) dcache_lean_execute();
            else execute_one();
            completed = true;
        } catch (const CpuException& e) {
            handle_exception(e.vector, e.error, e.has_error);
        } catch (const std::exception& ex) {
            debug_pending_ = 0;
            logf(LogLevel::error, "cpu", "fatal at {:04x}:{:08x}: {}", state_.seg[unsigned(SegReg::cs)].selector, state_.eip, ex.what());
            state_.shutdown = true; stop(kStopShutdown);
        }
        if (completed) {
            dcache_commit();
            u32 dbg = debug_pending_;
            debug_pending_ = 0;
            if (trace_tf) dbg |= 0x4000u; // DR6.BS
            if (dbg) {
                state_.dr[6] |= dbg | 0xffff0ff0u;
                state_.eflags |= RF;
                try {
                    deliver_interrupt(1);
                } catch (...) {
                    state_.shutdown = true; stop(kStopShutdown);
                }
            } else if (last_opcode_ != 0xcf && last_opcode_ != 0x0faau) {
                // RF lives for exactly one instruction after IRET/RSM.
                state_.eflags &= ~RF;
            }
        }
    }
    finish_instruction();
}

// One decoded instruction through the normal interpreter paths, for the JIT's
// single-entry fallback.  The unit emits its own cycle/instruction counters,
// so this must not add any.
void Cpu::jit_exec_one_cached(u32 slot) {
    // The unit may have pending lazy flags (native ALU items keep CF/OF/...
    // unmaterialized); the interpreter instruction about to run must read
    // current EFLAGS, so materialize first.
    sync_flags();
    const DecodeCacheEntry& e = dcache_[slot];
    dcache_hit_ = &e;
    dcache_replay_ = true;
    dcache_record_ = false;
    dcache_mask_ = 0xffffffffu;
    dcache_cur_ = e.opcode_ofs;
    dcache_mrm_idx_ = 0;
    dcache_imm_idx_ = 0;
    if (e.prefixes != dcache_prefix_state_) {
        set_prefix_state(e.prefixes);
        dcache_prefix_state_ = e.prefixes;
    }
    opcode_ip_ = state_.eip;
    state_.eip = state_.eip + e.len;
    if (e.lean_tag) dcache_lean_execute();
    else execute_one();
    dcache_hit_ = nullptr;
    dcache_replay_ = false;
    dcache_cur_ = 0;
}

void Cpu::fatal_shutdown() {
    debug_pending_ = 0;
    logf(LogLevel::error, "cpu", "fatal at {:04x}:{:08x}",
         state_.seg[unsigned(SegReg::cs)].selector, state_.eip);
    state_.shutdown = true;
    stop(kStopShutdown);
}

// The single device-tick cadence gate (512 cycles per batch, as the classic
// per-instruction scheduler did).  Used by the block loop and by Machine's
// run_to loop; the reference lives here so both paths stay in lockstep.
bool Cpu::tick_check() {
    const u64 now = state_.cycles;
    if (now - tick_last_ < 512) return false;
    tick_last_ = now;
    if (tick_cb_enabled_ && tick_cb_) tick_cb_(now);
    return true;
}

// The per-instruction accounting tail shared by the legacy step() path and
// the block executor.
void Cpu::finish_instruction() {
    update_performance_counters(true, false);
    state_.instructions++;
    const u64 c = u64(std::max(cycles_, 1));
    state_.cycles += c;
    advance_tsc(c);
    if (trace_) trace_current();
}

// The TSC is an architectural clock: it must count at the CPU's nominal
// frequency even though instructions are scheduled at a lower rate.  Convert
// the per-instruction cost (measured in mhz_ ticks) with a remainder so the
// long-term rate is exact.
void Cpu::advance_tsc(u64 cycles) {
    if (!mhz_ || tsc_mhz_ == mhz_ || !tsc_scale_) {
        state_.tsc += cycles;
        return;
    }
    // 32.32 fixed point instead of a 64-bit divide on every instruction.
    tsc_frac_ += cycles * tsc_scale_;
    state_.tsc += tsc_frac_ >> 32;
    tsc_frac_ &= 0xffffffffull;
}

void Cpu::run_cycles(u64 cycles) {
    const u64 end = state_.cycles + cycles;
    while (state_.cycles < end && !state_.shutdown) step();
}

void Cpu::execute_one() {
    const u8 op = fetch8();
    last_opcode_ = op;
    if (dcache_record_) {
        // The prefix recursion enters execute_one() once per prefix byte; the
        // final call (the opcode itself) overwrites the snapshot, so the
        // entry records the position of the first non-prefix byte and the
        // prefix state that was in effect when it was fetched.
        pending_.opcode = op;
        pending_.opcode_ofs = u8(pending_.len - 1);
        pending_.prefixes = pack_prefixes();
    }
    cycles_ += 2;
    if (lock_) {
        const bool prefix = op == 0x66 || op == 0x67 || op == 0xf0 || op == 0xf2 || op == 0xf3 ||
                            op == 0x26 || op == 0x2e || op == 0x36 || op == 0x3e || op == 0x64 || op == 0x65;
        const bool alu_memory = op <= 0x31 && (op & 7) <= 1;
        if (!prefix && !alu_memory && op != 0x0f && op != 0x80 && op != 0x81 && op != 0x82 &&
            op != 0x83 && op != 0x86 && op != 0x87 && op != 0xf6 && op != 0xf7 &&
            op != 0xfe && op != 0xff) raise_exception(6);
    }
    switch (op) {
    // A prefix marks its attribute as overridden; a repeated prefix of the
    // same group does not toggle the attribute back (the effective size is
    // selected by prefix presence, not by parity).
    case 0x66:
        if (!opsize_prefix_seen_) { opsize32_ = !opsize32_; opsize_prefix_seen_ = true; }
        execute_one();
        break;
    case 0x67:
        if (!addrsize_prefix_seen_) { addrsize32_ = !addrsize32_; addrsize_prefix_seen_ = true; }
        execute_one();
        break;
    case 0xf0: lock_ = true; execute_one(); break;
    case 0xf2: rep_ = true; repne_ = true; execute_one(); break;
    case 0xf3: rep_ = true; repne_ = false; execute_one(); break;
    case 0x26: seg_override_ = SegReg::es; execute_one(); break;
    case 0x2e: seg_override_ = SegReg::cs; execute_one(); break;
    case 0x36: seg_override_ = SegReg::ss; execute_one(); break;
    case 0x3e: seg_override_ = SegReg::ds; execute_one(); break;
    case 0x64: seg_override_ = SegReg::fs; execute_one(); break;
    case 0x65: seg_override_ = SegReg::gs; execute_one(); break;
    // ADD r/m8,r8 ... CMP
    case 0x00: case 0x01: case 0x02: case 0x03:
    case 0x08: case 0x09: case 0x0a: case 0x0b:
    case 0x10: case 0x11: case 0x12: case 0x13:
    case 0x18: case 0x19: case 0x1a: case 0x1b:
    case 0x20: case 0x21: case 0x22: case 0x23:
    case 0x28: case 0x29: case 0x2a: case 0x2b:
    case 0x30: case 0x31: case 0x32: case 0x33:
    case 0x38: case 0x39: case 0x3a: case 0x3b:
    {
        const int kind = op >> 3;
        const int size = (op & 1) ? opsize() : 1;
        const bool rm_dest = (op & 2) == 0;
        const ModRm m = decode_modrm(size);
        u32 a, b;
        if (rm_dest) { a = read_rm(m, size); b = read_reg_field(m, size); }
        else { a = read_reg_field(m, size); b = read_rm(m, size); }
        u32 r = 0;
        switch (kind) {
        case 0: r = a + b; set_add(a, b, r, size); break;
        case 1: r = a | b; set_logic(r, size); break;
        case 2: { const u32 c = get_flag(CF) ? 1u : 0u; r = a + b + c; set_add(a, b, r, size, c); } break;
        case 3: { const u32 c = get_flag(CF) ? 1u : 0u; r = a - b - c; set_sub(a, b, r, size, c); } break;
        case 4: r = a & b; set_logic(r, size); break;
        case 5: r = a - b; set_sub(a, b, r, size); break;
        case 6: r = a ^ b; set_logic(r, size); break;
        case 7: r = a - b; set_sub(a, b, r, size); break;
        }
        if (kind != 7) {
            if (rm_dest) write_rm(m, r, size);
            else write_reg_field(m, r, size);
        }
        break;
    }
    case 0x04: case 0x05: case 0x0c: case 0x0d:
    case 0x14: case 0x15: case 0x1c: case 0x1d:
    case 0x24: case 0x25: case 0x2c: case 0x2d:
    case 0x34: case 0x35: case 0x3c: case 0x3d:
    {
        const int kind = op >> 3;
        const int size = (op & 1) ? opsize() : 1;
        const u32 imm = (size == 1) ? fetch8() : fetch_imm();
        const u32 a = size == 1 ? reg8(0) : (size == 2 ? reg16(0) : state_.gpr[0]);
        u32 r = 0;
        switch (kind) {
        case 0: r = a + imm; set_add(a, imm, r, size); break;
        case 1: r = a | imm; set_logic(r, size); break;
        case 2: { const u32 c = get_flag(CF); r = a + imm + c; set_add(a, imm, r, size, c); break; }
        case 3: { const u32 c = get_flag(CF); r = a - imm - c; set_sub(a, imm, r, size, c); break; }
        case 4: r = a & imm; set_logic(r, size); break;
        case 5: r = a - imm; set_sub(a, imm, r, size); break;
        case 6: r = a ^ imm; set_logic(r, size); break;
        case 7: r = a - imm; set_sub(a, imm, r, size); break;
        }
        if (kind != 7) {
            if (size == 1) set_reg8(0, u8(r)); else if (size == 2) set_reg16(0, u16(r)); else set_reg(0, r);
        }
        break;
    }
    case 0x06: push_value(state_.seg[0].selector, opsize()); break;
    case 0x07: load_segment(SegReg::es, u16(pop_value(opsize()))); break;
    case 0x0e: push_value(state_.seg[1].selector, opsize()); break;
    case 0x16: push_value(state_.seg[2].selector, opsize()); break;
    case 0x17: load_segment(SegReg::ss, u16(pop_value(opsize()))); break;
    case 0x1e: push_value(state_.seg[3].selector, opsize()); break;
    case 0x1f: load_segment(SegReg::ds, u16(pop_value(opsize()))); break;
    case 0x27: { // DAA
        u8 al = reg8(0); const u8 old = al; bool cf = get_flag(CF);
        if ((al & 0x0f) > 9 || get_flag(AF)) { al += 6; cf = cf || al < old; set_flag(AF, true); } else set_flag(AF, false);
        if (old > 0x99 || get_flag(CF)) { al += 0x60; cf = true; }
        set_reg8(0, al); set_flag(CF, cf); set_szp(al, 1); break;
    }
    case 0x2f: { // DAS
        u8 al = reg8(0); const u8 old = al; bool cf = get_flag(CF);
        if ((al & 0x0f) > 9 || get_flag(AF)) { al -= 6; cf = cf || al > old; set_flag(AF, true); } else set_flag(AF, false);
        if (old > 0x99 || get_flag(CF)) { al -= 0x60; cf = true; }
        set_reg8(0, al); set_flag(CF, cf); set_szp(al, 1); break;
    }
    case 0x37: { // AAA
        const u8 al = reg8(0);
        if ((al & 0x0f) > 9 || get_flag(AF)) {
            const u8 adjusted = u8(al + 6);
            set_reg16(0, u16((reg16(0) & 0xff00u) + 0x100u + (adjusted & 0x0fu)));
            set_flag(AF, true); set_flag(CF, true);
        } else {
            set_reg16(0, u16(reg16(0) & 0xff00u) | (al & 0x0fu));
            set_flag(AF, false); set_flag(CF, false);
        }
        break;
    }
    case 0x3f: { // AAS
        const u8 al = reg8(0);
        if ((al & 0x0f) > 9 || get_flag(AF)) {
            const u8 adjusted = u8(al - 6);
            set_reg16(0, u16((reg16(0) & 0xff00u) - 0x100u + (adjusted & 0x0fu)));
            set_flag(AF, true); set_flag(CF, true);
        } else {
            set_reg16(0, u16(reg16(0) & 0xff00u) | (al & 0x0fu));
            set_flag(AF, false); set_flag(CF, false);
        }
        break;
    }
    case 0x40: case 0x41: case 0x42: case 0x43: case 0x44: case 0x45: case 0x46: case 0x47:
    {
        const int i = op & 7; const int size = opsize(); const u32 a = read_reg_index(i, size);
        const u32 r = a + 1; set_incdec(a, r, size, true); write_reg_index(i, r, size); break;
    }
    case 0x48: case 0x49: case 0x4a: case 0x4b: case 0x4c: case 0x4d: case 0x4e: case 0x4f:
    {
        const int i = op & 7; const int size = opsize(); const u32 a = read_reg_index(i, size);
        const u32 r = a - 1; set_incdec(a, r, size, false); write_reg_index(i, r, size); break;
    }
    case 0x50: case 0x51: case 0x52: case 0x53: case 0x54: case 0x55: case 0x56: case 0x57:
        push_value(read_reg_index(op & 7, opsize()), opsize()); break;
    case 0x58: case 0x59: case 0x5a: case 0x5b: case 0x5c: case 0x5d: case 0x5e: case 0x5f:
        write_reg_index(op & 7, pop_value(opsize()), opsize()); break;
    case 0x60: { // PUSHA/PUSHAD
        const int size = opsize(); const u32 sp = stack_pointer();
        const int n = size == 2 ? 8 : 8;
        for (int i = 0; i < n; ++i) {
            if (i == 4) push_value(sp, size);
            else push_value(read_reg_index(i, size), size);
        }
        break;
    }
    case 0x61: { // POPA/POPAD
        const int size = opsize();
        for (int i = 7; i >= 0; --i) {
            const u32 v = pop_value(size);
            if (i != 4) write_reg_index(i, v, size);
        }
        break;
    }
    case 0x62: { // BOUND
        const ModRm m = decode_modrm(opsize());
        if (m.is_register) raise_exception(6);
        const u32 idx = read_reg_field(m, opsize());
        const u32 lower = read_mem(m.offset, opsize(), m.segment);
        const u32 upper = read_mem(m.offset + u32(opsize()), opsize(), m.segment);
        const i64 si = opsize32_ ? i64(i32(idx)) : i64(i16(u16(idx)));
        const i64 lo = opsize32_ ? i64(i32(lower)) : i64(i16(u16(lower)));
        const i64 hi = opsize32_ ? i64(i32(upper)) : i64(i16(u16(upper)));
        if (si < lo || si > hi) raise_exception(5);
        break;
    }
    case 0x63: { // ARPL
        if (state_.mode != CpuMode::protected_mode) raise_exception(6);
        const ModRm m = decode_modrm(2);
        u32 dst = read_rm(m, 2), src = read_reg_field(m, 2);
        if ((dst & 3) < (src & 3)) { set_flag(ZF, true); dst = (dst & ~3u) | (src & 3); write_rm(m, dst, 2); }
        else set_flag(ZF, false);
        break;
    }
    case 0x68: push_value(fetch_imm(), opsize()); break;
    case 0x69: {
        // IMUL r, r/m, imm: the destination is the ModRM reg field, NOT
        // always EAX.  The memtest86+ loader does "imul edx, edx, 0x14"
        // whose result must land in EDX.
        const ModRm m = decode_modrm(opsize());
        const u32 a = read_rm(m, opsize());
        const i32 b = opsize32_ ? i32(fetch32()) : i32(i16(fetch16()));
        const i64 r = (opsize32_ ? i64(i32(a)) : i64(i16(u16(a)))) * b;
        write_reg_field(m, u32(r), opsize());
        const bool ov = r != (opsize32_ ? i64(i32(u32(r))) : i64(i16(u16(r))));
        set_flag(CF, ov); set_flag(OF, ov);
        break;
    }
    case 0x6a: push_value(u32(i32(i8(fetch8()))), opsize()); break;
    case 0x6b: {
        // IMUL r, r/m, imm8: the destination is the ModRM reg field, NOT
        // always EAX.  The memtest86+ loader does "imul edx, edx, 0x14"
        // whose result must land in EDX.
        const ModRm m = decode_modrm(opsize());
        const u32 a = read_rm(m, opsize());
        const i32 b = i32(i8(fetch8()));
        const i64 r = (opsize32_ ? i64(i32(a)) : i64(i16(u16(a)))) * b;
        write_reg_field(m, u32(r), opsize());
        const bool ov = r != (opsize32_ ? i64(i32(u32(r))) : i64(i16(u16(r))));
        set_flag(CF, ov); set_flag(OF, ov);
        break;
    }
    case 0x6c: case 0x6d: case 0x6e: case 0x6f: { // INS/OUTS
        const int size = (op & 1) ? opsize() : 1;
        const bool ins = op < 0x6e;
        u32 count = rep_ ? (addrsize32_ ? state_.gpr[1] : (state_.gpr[1] & 0xffffu)) : 1;
        if (rep_ && count == 0) break;
        for (u32 i = 0; i < count; ++i) {
            if (ins) {
                const u32 v = ioport_read(size);
                write_mem(string_index(7), v, size, SegReg::es);
                advance_string(7, get_flag(DF) ? -size : size);
            } else {
                const u32 v = read_mem(string_index(6), size, seg_override_.value_or(SegReg::ds));
                ioport_write(size, v);
                advance_string(6, get_flag(DF) ? -size : size);
            }
            if (rep_) {
                u32 c = (addrsize32_ ? state_.gpr[1] : (state_.gpr[1] & 0xffffu)) - 1;
                if (addrsize32_) state_.gpr[1] = c; else state_.gpr[1] = (state_.gpr[1] & 0xffff0000u) | (c & 0xffffu);
            }
        }
        break;
    }
    case 0x70: case 0x71: case 0x72: case 0x73: case 0x74: case 0x75: case 0x76: case 0x77:
    case 0x78: case 0x79: case 0x7a: case 0x7b: case 0x7c: case 0x7d: case 0x7e: case 0x7f:
    {
        const i8 disp = i8(fetch8());
        if (cond(op & 15)) state_.eip = near_ip(state_.eip + u32(i32(disp)));
        break;
    }
    case 0x80: case 0x81: case 0x82: case 0x83: execute_grp1(op); break;
    case 0x84: case 0x85: { const int size = (op & 1) ? opsize() : 1; const ModRm m = decode_modrm(size); const u32 v = read_rm(m, size) & read_reg_field(m, size); set_logic(v, size); break; }
    case 0x86: case 0x87: { const int size = (op & 1) ? opsize() : 1; const ModRm m = decode_modrm(size); u32 a = read_rm(m, size), b = read_reg_field(m, size); write_rm(m, b, size); write_reg_field(m, a, size); break; }
    case 0x88: case 0x89: { const int size = (op & 1) ? opsize() : 1; const ModRm m = decode_modrm(size); write_rm(m, read_reg_field(m, size), size); break; }
    case 0x8a: case 0x8b: { const int size = (op & 1) ? opsize() : 1; const ModRm m = decode_modrm(size); write_reg_field(m, read_rm(m, size), size); break; }
    case 0x8c: { // MOV r/m16,Sreg; a 32-bit register destination is zero-extended
        const ModRm m = decode_modrm(2);
        if (m.reg_field > 5) raise_exception(6); // no ES..GS register 6/7
        const u16 sel = state_.seg[m.reg_field].selector;
        if (m.is_register && opsize32_) write_reg_index(m.rm, sel, 4);
        else write_rm(m, sel, 2);
        break;
    }
    case 0x8d: { const ModRm m = decode_modrm(opsize(), false); if (m.is_register) raise_exception(6); write_reg_field(m, m.offset, opsize()); break; }
    case 0x8e: { const ModRm m = decode_modrm(2); if (m.reg_field > 5 || m.reg_field == 1) raise_exception(6); load_segment(SegReg(m.reg_field), u16(read_rm(m, 2))); break; }
    case 0x8f: { // POP r/m
        // The destination's effective address is calculated after the stack
        // pointer is incremented.  Decode the ModRM (and displacement) first,
        // but defer the memory limit check and the write until the pop has
        // updated ESP; otherwise "pop [esp+8]" stores to [esp+8] instead of
        // [esp+12] and corrupts the far-return frame used by KRNL386.
        const int size = opsize();
        ModRm m = decode_modrm(size, false);
        if (m.is_register) {
            write_rm(m, pop_value(size), size);
        } else {
            // Use the full ESP value: with a 16-bit SS the stack pointer wraps
            // in its low 16 bits while the upper half of ESP is preserved.
            const u32 old_esp = state_.gpr[4];
            const u32 v = pop_value(size);
            if (m.esp_base) m.offset += state_.gpr[4] - old_esp;
            write_rm(m, v, size);
        }
        break;
    }
    case 0x90: break;
    case 0x91: case 0x92: case 0x93: case 0x94: case 0x95: case 0x96: case 0x97: {
        const int i = op & 7; const int size = opsize(); u32 a = read_reg_index(0, size), b = read_reg_index(i, size);
        write_reg_index(0, b, size); write_reg_index(i, a, size); break;
    }
    case 0x98: if (opsize32_) set_reg(0, u32(i32(i16(u16(state_.gpr[0]))))); else set_reg16(0, u16(i8(u8(state_.gpr[0])))); break;
    case 0x99: if (opsize32_) state_.gpr[2] = (state_.gpr[0] & 0x80000000u) ? 0xffffffffu : 0; else set_reg16(2, (reg16(0) & 0x8000u) ? 0xffffu : 0); break;
    case 0x9a: { const u32 off = fetch_imm(); const u16 sel = u16(fetch16()); trace_control("CALLF", off, stack_pointer()); do_far_call(sel, off, opsize()); break; }
    case 0x9b: if ((state_.cr0 & 0x4u) || ((state_.cr0 & 0x8u) && (state_.cr0 & 0x2u))) raise_exception(7); break; // FWAIT
    case 0x9c: {
        if (state_.mode == CpuMode::virtual86 && ((state_.eflags >> 12) & 3u) != 3u)
            raise_exception(13, 0, true);
        push_value(state_.eflags & (opsize32_ ? 0x00fcffffu : 0x0000ffffu), opsize());
        break;
    }
    case 0x9d: {
        if (state_.mode == CpuMode::virtual86 && ((state_.eflags >> 12) & 3u) != 3u)
            raise_exception(13, 0, true);
        const u32 f = pop_value(opsize());
        if (state_.mode == CpuMode::virtual86) {
            if (opsize32_) {
                // VM, RF, IOPL, VIP and VIF are not modifiable by POPF in V86.
                const u32 mask = 0x00fcffffu & ~u32(IOPL | VIF | VIP);
                state_.eflags = (state_.eflags & ~mask) | (f & mask) | 2u;
            } else {
                const u32 mask = 0x0000ffffu & ~u32(IOPL);
                state_.eflags = (state_.eflags & ~mask) | (f & mask) | 2u;
            }
        } else if (opsize32_) {
            // POPF cannot enter V86; only a task switch or a VM image in
            // IRET may do that (Intel SDM Vol. 3, 12.2.1).
            u32 mask = 0x00fcffffu & ~u32(VIF | VIP | VM);
            state_.eflags &= ~(VIF | VIP); // cleared, not merely masked
            if (state_.mode == CpuMode::real) mask &= ~VM;
            if (cpl() != 0) mask &= ~IOPL;
            if (cpl() > int((state_.eflags >> 12) & 3)) mask &= ~IF;
            state_.eflags = (f & mask) | (state_.eflags & ~mask) | 2u;
        } else {
            u32 mask = 0x0000ffffu;
            if (cpl() != 0) mask &= ~IOPL;
            if (cpl() > int((state_.eflags >> 12) & 3)) mask &= ~IF;
            state_.eflags = (state_.eflags & ~mask) | (f & mask) | 2u;
        }
        update_mode_from_cr0();
        break;
    }
    case 0x9e: sync_flags();
        state_.eflags = (state_.eflags & ~0xd5u) | (u32(reg8(4)) & 0xd5u); break; // SAHF
    case 0x9f: sync_flags(); set_reg8(4, u8(state_.eflags & 0xd5u)); break; // LAHF
    case 0xa0: case 0xa1: case 0xa2: case 0xa3: {
        const int size = (op & 1) ? opsize() : 1;
        const u32 off = addrsize32_ ? fetch32() : fetch16();
        const SegReg s = seg_override_.value_or(SegReg::ds);
        if (op < 0xa2) { const u32 v = read_mem(off, size, s); if (size == 1) set_reg8(0, u8(v)); else if (size == 2) set_reg16(0, u16(v)); else set_reg(0, v); }
        else { const u32 v = size == 1 ? reg8(0) : (size == 2 ? reg16(0) : state_.gpr[0]); write_mem(off, v, size, s); }
        break;
    }
    case 0xa4: case 0xa5: case 0xa6: case 0xa7: case 0xaa: case 0xab: case 0xac: case 0xad: case 0xae: case 0xaf:
        execute_string(op); break;
    case 0xa8: case 0xa9: { const int size = (op & 1) ? opsize() : 1; const u32 imm = (size == 1) ? fetch8() : fetch_imm(); const u32 a = size == 1 ? reg8(0) : (size == 2 ? reg16(0) : state_.gpr[0]); set_logic(a & imm, size); break; }
    case 0xb0: case 0xb1: case 0xb2: case 0xb3: case 0xb4: case 0xb5: case 0xb6: case 0xb7: set_reg8(op & 7, u8(fetch8())); break;
    case 0xb8: case 0xb9: case 0xba: case 0xbb: case 0xbc: case 0xbd: case 0xbe: case 0xbf: write_reg_index(op & 7, fetch_imm(), opsize()); break;
    case 0xc0: case 0xc1: case 0xd0: case 0xd1: case 0xd2: case 0xd3: execute_grp2(op); break;
    case 0xc2: { const u16 n = fetch16(); const u32 target = read_mem(stack_pointer(), opsize(), SegReg::ss); trace_control("RET", target, stack_pointer()); state_.eip = pop_value(opsize()); set_stack_pointer(stack_pointer() + n); break; }
    case 0xc3: { const u32 target = read_mem(stack_pointer(), opsize(), SegReg::ss); trace_control("RET", target, stack_pointer()); state_.eip = pop_value(opsize()); break; }
    case 0xc4: case 0xc5: {
        const int psize = opsize();
        const ModRm m = decode_modrm(psize);
        if (m.is_register) exception_gp(0);
        const u32 off = read_mem(m.offset, psize, m.segment);
        const u16 sel = u16(read_mem(m.offset + u32(psize), 2, m.segment));
        load_segment(op == 0xc4 ? SegReg::es : SegReg::ds, sel);
        write_reg_field(m, off, psize);
        break;
    }
    case 0xc6: case 0xc7: {
        const int size = (op & 1) ? opsize() : 1;
        const ModRm m = decode_modrm(size);
        if (m.reg_field != 0) raise_exception(6); // MOV r/m,imm has only /0
        const u32 imm = (size == 1) ? fetch8() : fetch_imm();
        write_rm(m, imm, size);
        break;
    }
    case 0xc8: {
        const u16 alloc = fetch16(); const u8 level = u8(fetch8() & 31);
        const int opsz = opsize();
        push_value(state_.gpr[5], opsz);
        const u32 frame = stack_pointer();
        if (level > 0) {
            for (int i = 1; i < int(level); ++i) {
                const u32 bp = stack32() ? state_.gpr[5] : (state_.gpr[5] & 0xffffu);
                const u32 off = (bp - u32(i * opsz)) & (stack32() ? 0xffffffffu : 0xffffu);
                push_value(read_mem(off, opsz, SegReg::ss), opsz);
            }
            push_value(frame, opsz);
        }
        // The stack-address size, not the operand size, selects BP or EBP as
        // the frame pointer; a 16-bit stack write preserves EBP's upper half.
        if (stack32()) state_.gpr[5] = frame;
        else set_reg16(5, u16(frame));
        set_stack_pointer(stack_pointer() - alloc);
        break;
    }
    case 0xc9:
        set_stack_pointer(state_.gpr[5]);
        // LEAVE pops BP (not EBP) with a 16-bit operand size.  Writing BP
        // must preserve the upper 16 bits: DOS/4GW keeps a 32-bit TSF
        // pointer in EBP across 16-bit ENTER/LEAVE pairs.
        if (opsize() == 4) state_.gpr[5] = pop_value(4);
        else set_reg16(5, u16(pop_value(2)));
        break;
    case 0xca: { const u16 n = fetch16(); trace_control("RETF", read_mem(stack_pointer(), opsize(), SegReg::ss), stack_pointer()); do_far_return(opsize(), n); break; }
    case 0xcb: trace_control("RETF", read_mem(stack_pointer(), opsize(), SegReg::ss), stack_pointer()); do_far_return(opsize()); break;
    case 0xcc: trace_control("INT3", 0, stack_pointer()); software_interrupt(3); break;
    case 0xcd: { const u8 v = fetch8(); trace_control("INT", v, stack_pointer()); software_interrupt(v); break; }
    case 0xce: if (get_flag(OF)) { trace_control("INTO", 0, stack_pointer()); software_interrupt(4); } break;
    case 0xcf: trace_control("IRET", read_mem(stack_pointer(), opsize(), SegReg::ss), stack_pointer()); do_iret(opsize()); break;
    case 0xd4: { const u8 base = u8(fetch8()); if (base == 0) { raise_exception(0); } const u8 al = reg8(0); const u16 quot = u16(al) / base; const u16 rem = u16(al) % base; set_reg16(0, u16(quot * 0x100 + rem)); set_szp(u8(rem), 1); break; }
    case 0xd5: { const u8 base = u8(fetch8()); const u16 ax = reg16(0); set_reg16(0, u16(((ax >> 8) * base + (ax & 0xff)) & 0xff)); set_szp(reg8(0), 1); break; }
    case 0xd6: set_reg8(0, get_flag(CF) ? 0xff : 0); break;
    case 0xd7: { const u8 al = reg8(0); const u32 off = ((addrsize32_ ? state_.gpr[3] : reg16(3)) + al) & (addrsize32_ ? 0xffffffffu : 0xffffu); set_reg8(0, u8(read_mem(off, 1, seg_override_.value_or(SegReg::ds)))); break; }
    case 0xd8: case 0xd9: case 0xda: case 0xdb: case 0xdc: case 0xdd: case 0xde: case 0xdf: execute_x87(op); break;
    // LOOP/JCXZ select CX or ECX by address size, but the target EIP is
    // masked according to the operand-size attribute (Intel PRM Vol. 2,
    // LOOP/LOOPcc and Jcc: "IF OperandSize = 16 THEN EIP <- EIP AND FFFFH").
    case 0xe0: { const i8 d = i8(fetch8()); u32 c = (addrsize32_ ? state_.gpr[1] : (state_.gpr[1] & 0xffffu)) - 1; if (addrsize32_) state_.gpr[1] = c; else set_reg16(1, u16(c)); if (c != 0 && !get_flag(ZF)) state_.eip = loop_ip(state_.eip + u32(i32(d))); break; }
    case 0xe1: { const i8 d = i8(fetch8()); u32 c = (addrsize32_ ? state_.gpr[1] : (state_.gpr[1] & 0xffffu)) - 1; if (addrsize32_) state_.gpr[1] = c; else set_reg16(1, u16(c)); if (c != 0 && get_flag(ZF)) state_.eip = loop_ip(state_.eip + u32(i32(d))); break; }
    case 0xe2: { const i8 d = i8(fetch8()); u32 c = (addrsize32_ ? state_.gpr[1] : (state_.gpr[1] & 0xffffu)) - 1; if (addrsize32_) state_.gpr[1] = c; else set_reg16(1, u16(c)); if (c != 0) state_.eip = loop_ip(state_.eip + u32(i32(d))); break; }
    case 0xe3: { const i8 d = i8(fetch8()); const u32 c = addrsize32_ ? state_.gpr[1] : (state_.gpr[1] & 0xffffu); if (c == 0) state_.eip = loop_ip(state_.eip + u32(i32(d))); break; }
    case 0xe4: { const u16 p = fetch8(); check_io_privilege(p, 1); set_reg8(0, bus_.io_read8(p)); cycles_ += 24; break; }
    case 0xe5: { const u16 port = fetch8(); const int sz = opsize32_ ? 4 : 2; check_io_privilege(port, u32(sz)); if (sz == 4) set_reg(0, bus_.io_read32(port)); else set_reg16(0, bus_.io_read16(port)); cycles_ += 16 + 8 * sz; break; }
    case 0xe6: { const u16 p = fetch8(); check_io_privilege(p, 1); bus_.io_write8(p, reg8(0)); cycles_ += 24; break; }
    case 0xe7: { const u16 port = fetch8(); const int sz = opsize32_ ? 4 : 2; check_io_privilege(port, u32(sz)); if (sz == 4) bus_.io_write32(port, state_.gpr[0]); else bus_.io_write16(port, reg16(0)); cycles_ += 16 + 8 * sz; break; }
    case 0xe8: { const i32 rel = fetch_simm(); const u32 target = near_ip(state_.eip + u32(rel)); trace_control("CALL", target, stack_pointer()); push_value(state_.eip, opsize()); state_.eip = target; break; }
    case 0xe9: { const i32 rel = fetch_simm(); const u32 target = near_ip(state_.eip + u32(rel)); trace_control("JMP", target); state_.eip = target; break; }
    case 0xea: { const u32 off = fetch_imm(); const u16 sel = u16(fetch16()); trace_control("JMPF", off); do_far_jump(sel, off); break; }
    case 0xeb: { const i8 rel = i8(fetch8()); const u32 target = near_ip(state_.eip + u32(i32(rel))); trace_control("JMP", target); state_.eip = target; break; }
    case 0xec: set_reg8(0, ioport_read(1)); break;
    case 0xed: if (opsize32_) set_reg(0, ioport_read(4)); else set_reg16(0, u16(ioport_read(2))); break;
    case 0xee: ioport_write(1, reg8(0)); break;
    case 0xef: if (opsize32_) ioport_write(4, state_.gpr[0]); else ioport_write(2, reg16(0)); break;
    case 0x0f: execute_0f(); break;
    case 0xf1: trace_control("INT1", 0, stack_pointer()); deliver_interrupt(1, false); break; // ICEBP
    case 0xf4: if (state_.mode != CpuMode::real && cpl() != 0) raise_exception(13, 0, true); state_.halted = true; stop(kStopHalted); break;
    case 0xf5: set_flag(CF, !get_flag(CF)); break;
    case 0xf6: case 0xf7: execute_grp3(op); break;
    case 0xf8: set_flag(CF, false); break;
    case 0xf9: set_flag(CF, true); break;
    case 0xfa: do_cli(); break;
    case 0xfb: do_sti(); break;
    case 0xfc: set_flag(DF, false); break;
    case 0xfd: set_flag(DF, true); break;
    case 0xfe: execute_grp4(op); break;
    case 0xff: execute_grp5(op); break;
    default:
        logf(LogLevel::warn, "cpu", "unimplemented opcode {:02x} at {:04x}:{:08x}", op,
             state_.seg[unsigned(SegReg::cs)].selector, opcode_ip_);
        cycles_ += 20;
        break;
    }
}

void Cpu::do_cli() {
    if (state_.mode == CpuMode::real) { set_flag(IF, false); return; }
    const u32 iopl = (state_.eflags >> 12) & 3u;
    if (state_.mode == CpuMode::virtual86) {
        if (state_.cr4 & 1u) {
            if (iopl == 3u) set_flag(IF, false);
            else state_.eflags &= ~VIF;
        } else if (iopl == 3u) {
            set_flag(IF, false);
        } else {
            raise_exception(13, 0, true);
        }
        return;
    }
    if ((state_.cr4 & 2u) && cpl() == 3 && iopl < 3u) { state_.eflags &= ~VIF; return; }
    if (cpl() > int(iopl)) raise_exception(13, 0, true);
    set_flag(IF, false);
}

void Cpu::do_sti() {
    if (state_.mode == CpuMode::real) { set_flag(IF, true); sti_inhibit_ = true; stop(kStopStiShadow); return; }
    const u32 iopl = (state_.eflags >> 12) & 3u;
    if (state_.mode == CpuMode::virtual86) {
        if (state_.cr4 & 1u) {
            if (iopl == 3u) {
                set_flag(IF, true);
            } else {
                if (state_.eflags & VIP) raise_exception(13, 0, true);
                state_.eflags |= VIF;
            }
        } else if (iopl == 3u) {
            set_flag(IF, true);
        } else {
            raise_exception(13, 0, true);
        }
        sti_inhibit_ = true;
        stop(kStopStiShadow);
        return;
    }
    if ((state_.cr4 & 2u) && cpl() == 3 && iopl < 3u) {
        if (state_.eflags & VIP) raise_exception(13, 0, true);
        state_.eflags |= VIF;
        sti_inhibit_ = true;
        stop(kStopStiShadow);
        return;
    }
    if (cpl() > int(iopl)) raise_exception(13, 0, true);
    set_flag(IF, true);
    sti_inhibit_ = true;
    stop(kStopStiShadow);
}

void Cpu::execute_grp1(u8 opcode) {
    const ModRm m = decode_modrm((opcode == 0x80 || opcode == 0x82) ? 1 : opsize());
    const int size = (opcode == 0x80 || opcode == 0x82) ? 1 : opsize();
    u32 imm;
    if (opcode == 0x83) imm = u32(i32(i8(fetch8())));
    else if (size == 1) imm = fetch8();
    else imm = fetch_imm();
    const u32 a = read_rm(m, size);
    u32 r = 0;
    switch (m.reg_field) {
    case 0: r = a + imm; set_add(a, imm, r, size); break;
    case 1: r = a | imm; set_logic(r, size); break;
    case 2: { const u32 c = get_flag(CF); r = a + imm + c; set_add(a, imm, r, size, c); break; }
    case 3: { const u32 c = get_flag(CF); r = a - imm - c; set_sub(a, imm, r, size, c); break; }
    case 4: r = a & imm; set_logic(r, size); break;
    case 5: r = a - imm; set_sub(a, imm, r, size); break;
    case 6: r = a ^ imm; set_logic(r, size); break;
    case 7: r = a - imm; set_sub(a, imm, r, size); break;
    }
    if (m.reg_field != 7) write_rm(m, r, size);
}

void Cpu::execute_grp2(u8 opcode) {
    const int size = (opcode == 0xc0 || opcode == 0xd0 || opcode == 0xd2) ? 1 : opsize();
    const ModRm m = decode_modrm(size);
    u32 count;
    if (opcode == 0xc0 || opcode == 0xc1) count = fetch8() & 0x1f;
    else if (opcode == 0xd0 || opcode == 0xd1) count = 1;
    else count = state_.gpr[1] & 0x1f;
    const u32 value = read_rm(m, size);
    const u32 mask = size_mask(size);
    const u32 msb = sign_bit(size);
    u32 r = value & mask;
    if (count == 0) { write_rm(m, r, size); return; }
    switch (m.reg_field) {
    case 0: { // ROL
        for (u32 i = 0; i < count; ++i) { r = ((r << 1) | (r >> (size * 8 - 1))) & mask; }
        set_flag(CF, (r & 1) != 0);
        if (count == 1) set_flag(OF, ((r & msb) != 0) != get_flag(CF));
        break;
    }
    case 1: { // ROR
        for (u32 i = 0; i < count; ++i) { r = ((r >> 1) | ((r & 1) << (size * 8 - 1))) & mask; }
        set_flag(CF, (r & msb) != 0);
        if (count == 1) set_flag(OF, ((r & msb) != 0) != ((r & (msb >> 1)) != 0));
        break;
    }
    case 2: { // RCL
        bool cf = get_flag(CF);
        for (u32 i = 0; i < count; ++i) { const bool nb = (r & msb) != 0; r = ((r << 1) & mask) | (cf ? 1u : 0u); cf = nb; }
        set_flag(CF, cf);
        if (count == 1) set_flag(OF, ((r & msb) != 0) != get_flag(CF));
        break;
    }
    case 3: { // RCR
        bool cf = get_flag(CF);
        for (u32 i = 0; i < count; ++i) { const bool nb = (r & 1) != 0; r = (r >> 1) | (cf ? msb : 0u); cf = nb; }
        set_flag(CF, cf);
        if (count == 1) set_flag(OF, ((r & msb) != 0) != ((r & (msb >> 1)) != 0));
        break;
    }
    case 4: case 6: { // SHL/SAL
        for (u32 i = 0; i < count; ++i) { const bool nb = (r & msb) != 0; r = (r << 1) & mask; set_flag(CF, nb); }
        set_flag(OF, ((r & msb) != 0) != get_flag(CF));
        set_szp(r, size);
        break;
    }
    case 5: { // SHR
        for (u32 i = 0; i < count; ++i) { const bool nb = (r & 1) != 0; r >>= 1; set_flag(CF, nb); }
        set_flag(OF, (value & msb) != 0);
        set_szp(r, size);
        break;
    }
    case 7: { // SAR
        const u32 sgn = value & msb;
        for (u32 i = 0; i < count; ++i) { const bool nb = (r & 1) != 0; r = (r >> 1) | sgn; set_flag(CF, nb); }
        set_flag(OF, false);
        set_szp(r, size);
        break;
    }
    }
    write_rm(m, r, size);
}

void Cpu::execute_grp3(u8 opcode) {
    const bool is16 = (opcode == 0xf6);
    const int size = is16 ? 1 : opsize();
    const ModRm m = decode_modrm(size);
    const u32 a = read_rm(m, size);
    const u32 mask = size_mask(size);
    switch (m.reg_field) {
    case 0: case 1: {
        const u32 imm = is16 ? fetch8() : fetch_imm();
        set_logic(a & imm, size);
        break;
    }
    case 2: write_rm(m, ~a, size); break;
    case 3: { const u32 r = (0 - a) & mask; set_sub(0, a, r, size); write_rm(m, r, size); break; }
    case 4: { // MUL
        if (size == 1) { const u16 r = u16(u32(reg8(0)) * (a & 0xffu)); set_reg16(0, r); set_flag(CF, (r & 0xff00u) != 0); set_flag(OF, (r & 0xff00u) != 0); }
        else if (size == 2) { const u32 r = u32(reg16(0)) * (a & 0xffffu); set_reg16(0, u16(r)); set_reg16(2, u16(r >> 16)); set_flag(CF, (r >> 16) != 0); set_flag(OF, (r >> 16) != 0); }
        else { const u64 r = u64(state_.gpr[0]) * a; state_.gpr[0] = u32(r); state_.gpr[2] = u32(r >> 32); set_flag(CF, (r >> 32) != 0); set_flag(OF, (r >> 32) != 0); }
        break;
    }
    case 5: { // IMUL
        if (size == 1) { const i16 r = i16(i8(reg8(0))) * i16(i8(u8(a))); set_reg16(0, u16(r)); set_flag(CF, r != i16(i8(u8(r)))); set_flag(OF, r != i16(i8(u8(r)))); }
        else if (size == 2) { const i32 r = i32(i16(reg16(0))) * i32(i16(u16(a))); set_reg16(0, u16(r)); set_reg16(2, u16(u32(r) >> 16)); set_flag(CF, r != i32(i16(u16(r)))); set_flag(OF, r != i32(i16(u16(r)))); }
        else { const i64 r = i64(i32(state_.gpr[0])) * i64(i32(a)); state_.gpr[0] = u32(r); state_.gpr[2] = u32(u64(r) >> 32); set_flag(CF, r != i64(i32(u32(r)))); set_flag(OF, r != i64(i32(u32(r)))); }
        break;
    }
    case 6: { // DIV
        if (a == 0) { raise_exception(0); }
        if (size == 1) { const u16 dividend = reg16(0); const u16 q = dividend / (a & 0xffu); const u16 rem = dividend % (a & 0xffu); if (q > 0xff) raise_exception(0); set_reg8(0, u8(q)); set_reg8(4, u8(rem)); }
        else if (size == 2) { const u32 dividend = (u32(reg16(2)) << 16) | reg16(0); const u32 q = dividend / (a & 0xffffu); const u32 rem = dividend % (a & 0xffffu); if (q > 0xffff) raise_exception(0); set_reg16(0, u16(q)); set_reg16(2, u16(rem)); }
        else { const u64 dividend = (u64(state_.gpr[2]) << 32) | state_.gpr[0]; const u64 q = dividend / a; if (q > 0xffffffffull) raise_exception(0); const u64 rem = dividend % a; state_.gpr[0] = u32(q); state_.gpr[2] = u32(rem); }
        break;
    }
    case 7: { // IDIV
        if (a == 0) raise_exception(0);
        if (size == 1) { const i16 dividend = i16(reg16(0)); const i16 q = dividend / i16(i8(u8(a))); const i16 rem = dividend % i16(i8(u8(a))); if (q > 127 || q < -128) raise_exception(0); set_reg8(0, u8(q)); set_reg8(4, u8(rem)); }
        else if (size == 2) {
            const i32 dividend = i32((u32(reg16(2)) << 16) | reg16(0));
            const i32 divisor = i32(i16(u16(a)));
            if (dividend == std::numeric_limits<i32>::min() && divisor == -1) raise_exception(0);
            const i32 q = dividend / divisor; const i32 rem = dividend % divisor;
            if (q > 32767 || q < -32768) raise_exception(0);
            set_reg16(0, u16(q)); set_reg16(2, u16(rem));
        }
        else {
            const i64 dividend = i64((u64(state_.gpr[2]) << 32) | state_.gpr[0]);
            const i64 divisor = i64(i32(a));
            if (dividend == std::numeric_limits<i64>::min() && divisor == -1) raise_exception(0);
            const i64 q = dividend / divisor; const i64 rem = dividend % divisor;
            if (q > std::numeric_limits<i32>::max() || q < std::numeric_limits<i32>::min()) raise_exception(0);
            state_.gpr[0] = u32(q); state_.gpr[2] = u32(rem);
        }
        break;
    }
    }
}

void Cpu::execute_grp4(u8 opcode) {
    (void)opcode;
    const ModRm m = decode_modrm(1);
    const u32 a = read_rm(m, 1);
    if (m.reg_field == 0) { const u32 r = a + 1; set_incdec(a, r, 1, true); write_rm(m, r, 1); }
    else if (m.reg_field == 1) { const u32 r = a - 1; set_incdec(a, r, 1, false); write_rm(m, r, 1); }
    else raise_exception(6); // FE /2../7 is an invalid opcode
}

void Cpu::execute_grp5(u8 opcode) {
    const ModRm m = decode_modrm(opsize());
    const int size = opsize();
    switch (m.reg_field) {
    case 0: { const u32 a = read_rm(m, size); const u32 r = a + 1; set_incdec(a, r, size, true); write_rm(m, r, size); break; }
    case 1: { const u32 a = read_rm(m, size); const u32 r = a - 1; set_incdec(a, r, size, false); write_rm(m, r, size); break; }
    case 2: { // CALL near r/m16/32
        const u32 target = read_rm(m, size) & (size == 2 ? 0xffffu : 0xffffffffu);
        trace_control("CALLI", target, stack_pointer());
        push_value(state_.eip, size);
        state_.eip = target;
        break;
    }
    case 3: { // CALL far m16:16 / m16:32
        if (m.is_register) exception_gp(0);
        const u32 off = read_mem(m.offset, size, m.segment);
        const u16 sel = u16(read_mem(m.offset + u32(size), 2, m.segment));
        trace_control("CALLF", off, stack_pointer());
        do_far_call(sel, off, size);
        break;
    }
    case 4: { // JMP near r/m16/32
        const u32 target = read_rm(m, size) & (size == 2 ? 0xffffu : 0xffffffffu);
        trace_control("JMPI", target);
        state_.eip = target;
        break;
    }
    case 5: { // JMP far m16:16 / m16:32
        if (m.is_register) exception_gp(0);
        const u32 off = read_mem(m.offset, size, m.segment);
        const u16 sel = u16(read_mem(m.offset + u32(size), 2, m.segment));
        trace_control("JMPF", off);
        do_far_jump(sel, off);
        break;
    }
    case 6: push_value(read_rm(m, size), size); break;
    default: raise_exception(6); break; // FF /7 is #UD
    }
    (void)opcode;
}

void Cpu::fpu_push(long double v) {
    state_.fpu_top = (state_.fpu_top - 1) & 7;
    state_.fpu[state_.fpu_top].value = v;
    state_.fpu[state_.fpu_top].empty = false;
    fpu_update_tag();
}
long double Cpu::fpu_pop(bool& empty) {
    auto& r = state_.fpu[state_.fpu_top];
    empty = r.empty;
    const long double v = r.value;
    r.empty = true;
    state_.fpu_top = (state_.fpu_top + 1) & 7;
    fpu_update_tag();
    return v;
}
long double Cpu::fpu_st(int i) const { return state_.fpu[(state_.fpu_top + i) & 7].value; }
void Cpu::fpu_set_st(int i, long double v) {
    auto& r = state_.fpu[(state_.fpu_top + i) & 7];
    r.value = v;
    r.empty = false;
    fpu_update_tag();
}
void Cpu::fpu_update_tag() {
    // Tag bits are indexed by physical register R0..R7, not by stack position
    // (Intel PRM Vol. 2, 7.3.6).
    state_.fpu_tag = 0;
    for (int phys = 0; phys < 8; ++phys) {
        if (state_.fpu[phys].empty) state_.fpu_tag |= u16(3u << (phys * 2));
    }
}



// Temporary block-executor diagnostics (OLDBOX_BLOCK_STATS=1): block starts,
// instructions per block and the reasons the block loop hands control back to
// step().  Printed from Machine::status_text; removed once the hot path
// settles.
const void* oldbox_block_stats() {
    static std::string s;
    const unsigned long long n = g_block_stats.instrs;
    const unsigned long long r = g_block_stats.runs;
    s = std::format("runs={} instrs={} avg={:.2f}  breaks: budget={} dyn={} fall={} gate={} nolink={} tf={} watch={} irq={}",
                    r, n, r ? double(n) / double(r) : 0.0,
                    g_block_stats.br_budget, g_block_stats.br_dyn, g_block_stats.br_fall,
                    g_block_stats.br_gate, g_block_stats.br_nolink,
                    g_block_stats.br_tf, g_block_stats.br_watch, g_block_stats.br_irq);
    s += std::format("  links: chain={} empty={} phys={} cr3={} key={} gen={} stale={}",
                     g_block_stats.lk_chain, g_block_stats.lk_empty, g_block_stats.lk_phys,
                     g_block_stats.lk_cr3, g_block_stats.lk_key, g_block_stats.lk_gen,
                     g_block_stats.lk_stale);
    s += std::format(" br_stale={}", g_block_stats.br_stale);
    s += " cs:";
    for (u32 k = 0; k < g_block_stats.cs_n; ++k)
        s += std::format(" {:04x}:{:.1f}%", g_block_stats.cs_ids[k],
                         100.0 * double(g_block_stats.cs_sample[k]) / double(g_block_stats.op_total));
    s += std::format(" exceptions={}", g_block_stats.exceptions);
    if (g_block_stats.ph_n) {
        const double n = double(g_block_stats.ph_n >> 6 << 6);
        s += std::format(" phA={:.1f} phB={:.1f} phC={:.1f} cycles/inst={:.1f}",
                         g_block_stats.ph_a / n, g_block_stats.ph_b / n, g_block_stats.ph_c / n,
                         double(g_block_stats.ph_a + g_block_stats.ph_b + g_block_stats.ph_c) / n);
    }
    {
        // top-16 sampled opcodes
        u32 idx[16] = {};
        for (u32 k = 0; k < 16; ++k) {
            u32 best = 0;
            for (u32 j = 0; j < 256; ++j) {
                bool used = false;
                for (u32 m = 0; m < k; ++m) if (idx[m] == j) used = true;
                if (!used && g_block_stats.op_sample[j] > g_block_stats.op_sample[best]) best = j;
            }
            idx[k] = best;
        }
        s += " top:";
        for (u32 k = 0; k < 16; ++k)
            s += std::format(" {:02x}:{}", idx[k], g_block_stats.op_sample[idx[k]]);
        s += std::format(" sampled={}", g_block_stats.op_total);
        // Two-level detail: the sampled 0F instructions by second byte and
        // the sampled mov-seg (8E) instructions by destination segment.
        u32 detail_idx[12], detail_n = 0;
        u32 worst = 0;
        // collect keys with samples outside the top-16 view
        for (u32 k = 0; k < 2048; ++k) {
            const u32 v = g_block_stats.op_sample[k];
            if (v == 0) continue;
            const bool plain = k < 256;
            const bool in_top = plain && [&] {
                for (u32 t = 0; t < 16; ++t) if (idx[t] == k) return true;
                return false;
            }();
            if (!in_top) {
                bool dup = false;
                for (u32 t = 0; t < detail_n; ++t) if (detail_idx[t] == k) dup = true;
                if (!dup && detail_n < 12) detail_idx[detail_n++] = k;
                (void)worst;
            }
        }
        std::sort(detail_idx, detail_idx + detail_n,
                  [&](u32 a, u32 b) { return g_block_stats.op_sample[a] > g_block_stats.op_sample[b]; });
        s += " detail:";
        for (u32 t = 0; t < detail_n && t < 8; ++t) {
            const u32 k = detail_idx[t];
            if (k >= 768) s += std::format(" 8e->{}:{}", k & 7, g_block_stats.op_sample[k]);
            else if (k >= 256) s += std::format(" 0f{:02x}:{}", k - 256, g_block_stats.op_sample[k]);
            else s += std::format(" {:02x}:{}", k, g_block_stats.op_sample[k]);
        }
    }
    s += " fall@";
    for (u32 i = 0; i < g_block_stats.fall_n; ++i)
        s += std::format(" {:04x}:{:08x}+{}", u16(g_block_stats.fall_eip[i] >> 48),
                         u32(g_block_stats.fall_eip[i] >> 16) & 0xffffffffu,
                         g_block_stats.fall_eip[i] & 0xffffu);
    return s.c_str();
}

} // namespace oldbox
