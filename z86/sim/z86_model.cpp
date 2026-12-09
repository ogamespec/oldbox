// z86 software model implementation (see z86_model.hpp for the contract).
#include "z86_model.hpp"

#include <cstdio>
#include <cstdlib>
#include <filesystem>

#include "Vz86.h"
#include "verilated.h"

namespace z86sim {

namespace {
constexpr std::uint64_t kMaxTotalClocks = 1ull << 40;  // guard rail only
}

Model::Model(Platform& platform, int argc, char** argv, const std::string& readmem_dir)
    : platform_(platform), tx_ring_(kTxRing), sig_ring_(kSigRing) {
    Verilated::commandArgs(argc, argv);
    trace_on_ = getenv("OLDBOX_Z86_TRACE") != nullptr;
    top_ = new Vz86;
    // Static input straps: bare z86 core without the L2 cluster, so the
    // line/burst transport is unused (rtl/z86.sv hardwires burstcount=1,
    // line_read=0 and asserts line_resp_valid stays low).  The 128-bit
    // line_din and AXI payloads default to zero and stay undriven.
    top_->line_resp_valid = 0;
    top_->snoop_valid = 0;
    top_->snoop_addr = 0;
    top_->device_mmio_enable = 0;
    top_->device_mmio_base = 0;
    top_->cpu_speed_sel = 0;
    top_->predict_enable = 1;
    top_->ready = 1;             // device never applies backpressure
    top_->resp_valid = 0;
    top_->din = 0;
    top_->dbg_sel = 0;
    top_->init_valid = 0;
    top_->init_ip = 0;
    top_->init_flags = 2;
    top_->init_cr0 = 0x60000010;
    for (int i = 0; i < 8; ++i) top_->init_gpr[i] = 0;
    for (int i = 0; i < 6; ++i) top_->init_seg[i] = 0;
    top_->intr = 0;
    top_->nmi = 0;
    top_->a20_enable = 1;
    top_->single_step = 1;  // per-instruction stepping by default; see set_single_step()
    top_->memory_reset_n = 0;
    top_->memory_base = 0;
    top_->cache_invalidate = 0;
    top_->coherent_valid = 0;
    top_->coherent_write = 0;
    top_->coherent_address = 0;
    top_->coherent_size = 0;
    top_->coherent_mask = 0;
    top_->m_axi_awready = 0;
    top_->m_axi_wready = 0;
    top_->m_axi_bid = 0;
    top_->m_axi_bvalid = 0;
    top_->m_axi_arready = 0;
    top_->m_axi_rid = 0;
    top_->m_axi_rresp = 0;
    top_->m_axi_rvalid = 0;
    top_->m_axi_rlast = 0;
    top_->clk = 0;
    top_->reset_n = 0;
    // The first evaluation runs the $readmem initial blocks; their image
    // paths resolve against the process working directory, so switch to the
    // microcode root for it.
    if (!readmem_dir.empty()) {
        const auto saved = std::filesystem::current_path();
        std::filesystem::current_path(readmem_dir);
        top_->eval();
        std::filesystem::current_path(saved);
    } else {
        top_->eval();
    }
}

Model::~Model() {
    top_->final();
    delete top_;
}

void Model::reset_with_context(const InitState& init) {
    // Hold the core in reset, stage the verification init values, then raise
    // reset_n with init_valid high for exactly one edge - the pattern the
    // corpus harness uses (rtl/z86.sv asserts init_valid only on the first
    // edge with reset_n high; init_valid stays low while reset is low).
    top_->init_valid = 0;
    top_->init_ip = init.eip;
    top_->init_flags = init.eflags;
    top_->init_cr0 = init.cr0;
    for (int i = 0; i < 8; ++i) top_->init_gpr[i] = init.gpr[i];
    for (int i = 0; i < 6; ++i) top_->init_seg[i] = init.seg[i];
    top_->reset_n = 0;
    a20_ = a20_target_;  // the gate may change freely during reset
    for (int i = 0; i < 4; ++i) tick();
    top_->init_valid = 1;
    top_->reset_n = 1;
    tick();                 // init port applied on this edge
    top_->init_valid = 0;
    retired_ = 0;
    clocks_ = 0;
    read_pending_ = false;
    inta_pending_ = false;
    inta_phase_ = false;
}

void Model::service_bus() {
    // Stage the interrupt lines: INTR level, NMI edge (held one clock).
    top_->intr = intr_ ? 1 : 0;
    top_->nmi = nmi_pulse_ ? 1 : 0;
    top_->a20_enable = a20_ ? 1 : 0;
    top_->single_step = single_step_ ? 1 : 0;
    // Answer a read/INTA scheduled during the previous acceptance cycle.
    if (read_pending_) {
        // The response is in flight for the rising edge of this clock; the
        // ebl samples din/resp_valid synchronously, then the slot frees.
        read_pending_ = false;
        inta_pending_ = false;
        std::uint32_t value = 0;
        const std::uint32_t base = read_addr_ << 2;
        if (read_io_) {
            if (read_be_ == 0xf) {
                // Full-dword port cycle: PCI config and other dword-semantic
                // registers require the single-cycle form.
                value = platform_.io_read32(static_cast<std::uint16_t>(base & 0xffffu));
            } else {
                for (int lane = 0; lane < 4; ++lane) {
                    if (read_be_ & (1u << lane)) {
                        const auto port = static_cast<std::uint16_t>((base + unsigned(lane)) & 0xffffu);
                        value |= std::uint32_t(platform_.io_read8(port)) << (8 * lane);
                    }
                }
            }
        } else if (inta_pending_) {
            value = std::uint32_t(platform_.inta_read_vector(inta_phase_));
        } else if (read_be_ == 0xf) {
            value = platform_.mem_read32(base);
        } else {
            for (int lane = 0; lane < 4; ++lane) {
                if (read_be_ & (1u << lane)) {
                    value |= std::uint32_t(platform_.mem_read8(base + unsigned(lane))) << (8 * lane);
                }
            }
        }
        top_->din = value;
        top_->resp_valid = 1;
    } else {
        top_->din = 0;
        top_->resp_valid = 0;
    }
}

void Model::tick() {
    top_->clk = 0;
    service_bus();
    top_->eval();
    // Per-cycle bus signal ring for wedge analysis (OLDBOX_Z86_TRACE).
    if (trace_on_) {
        auto& r = sig_ring_[sig_pos_];
        r.clock = clocks_;
        r.valid = top_->valid != 0;
        r.write = top_->write != 0;
        r.io = top_->io != 0;
        r.inta = top_->inta != 0;
        r.addr = std::uint32_t(top_->addr) << 2;
        r.be = top_->be;
        r.din = top_->din;
        r.resp = top_->resp_valid != 0;
        r.accepted = (top_->valid && top_->ready) ? 1 : 0;
        sig_pos_ = (sig_pos_ + 1) % kSigRing;
    }

    const bool accepted = top_->valid && top_->ready;
    const bool accepted_read = accepted && !top_->write;
    const std::uint32_t addr = std::uint32_t(top_->addr);
    const std::uint32_t be = top_->be;
    // Sample the write data in the same (low) phase as addr/be: `dout` is
    // combinational on the EBL beat counter, and that counter increments at
    // this edge for multi-beat line writebacks - reading it after the edge
    // paired beat N's address with beat N+1's data, shifting every 16-byte
    // writeback by one dword (the Award boot's shadow copies landed -4).
    const std::uint32_t dout = std::uint32_t(top_->dout);

    top_->clk = 1;
    top_->eval();  // rising edge: the core samples ready/din/resp_valid here

    if (accepted) {
        // Diagnostics: remember the accepted transaction.
        {
            auto& t = tx_ring_[tx_pos_];
            t.addr = addr << 2;
            t.data = dout;
            t.be = std::uint8_t(be);
            t.write = top_->write != 0;
            t.io = top_->io != 0;
            t.inta = top_->inta != 0;
            tx_pos_ = (tx_pos_ + 1) % kTxRing;
        }
        // A20 gate changes ride serialized I/O writes (rtl/z86.sv contract).
        if (top_->io && top_->write && a20_ != a20_target_) a20_ = a20_target_;
        static const bool dbg = getenv("OLDBOX_Z86_TRACE") != nullptr;
        if (dbg && top_->inta) {
            static unsigned inta_seen = 0;
            if (++inta_seen <= 5)
                std::fprintf(stderr, "z86 INTA cycle #%u accepted (phase second=%d)\n",
                             inta_seen, int(inta_phase_));
        }
        if (top_->inta) {
            // Two INTA bus cycles; the vector returns on the second one
            // (rtl/bus/ebl.sv ack_second/ack_gap sequencing).
            inta_pending_ = true;
            read_io_ = false;
            inta_phase_ = !inta_phase_;
            read_addr_ = 0;
            read_be_ = 0xf;
        } else if (top_->write) {
            ++bus_writes_;
            const std::uint32_t data = dout;
            const std::uint32_t base = addr << 2;
            if (top_->io) {
                if (be == 0xf) {
                    platform_.io_write32(static_cast<std::uint16_t>(base & 0xffffu), data);
                } else {
                    for (int lane = 0; lane < 4; ++lane) {
                        if (be & (1u << lane)) {
                            const auto port = static_cast<std::uint16_t>((base + unsigned(lane)) & 0xffffu);
                            platform_.io_write8(port, std::uint8_t(data >> (8 * lane)));
                        }
                    }
                }
            } else if (be == 0xf) {
                platform_.mem_write32(base, data);
            } else {
                for (int lane = 0; lane < 4; ++lane) {
                    if (be & (1u << lane)) {
                        platform_.mem_write8(base + unsigned(lane), std::uint8_t(data >> (8 * lane)));
                    }
                }
            }
        } else {
            // Scalar read: single-beat response on the next cycle.
            ++bus_reads_;
            read_pending_ = true;
            read_io_ = top_->io != 0;
            inta_pending_ = false;
            read_addr_ = addr;
            read_be_ = be ? be : 0xf;
        }
    }

    // NMI high for exactly one clock (edge-detected inside event_control).
    if (nmi_pulse_) nmi_pulse_ = 0;

    ++clocks_;
    if (clocks_ >= kMaxTotalClocks) {
        std::fputs("z86sim: clock guard rail hit\n", stderr);
        std::abort();
    }
}

bool Model::step_instruction(std::uint64_t max_clocks) {
    const std::uint64_t start = clocks_;
    int halted_run = 0;
    bool retired_any = false;
    bool saw_halted = false;
    for (;;) {
        tick();
        const unsigned lanes = (top_->retire_valid ? 1u : 0u) + (top_->retire_valid1 ? 1u : 0u) +
                               (top_->retire_valid2 ? 1u : 0u);
        if (lanes != 0) {
            retired_ += lanes;
            retire_pc_ = std::uint32_t(top_->retire_pc);
            retired_any = true;
        }
        if (top_->triple_fault_reset) return retired_any;
        // Stall diagnostics: the frontend stopped fetching while the core is
        // neither halted nor faulted - print the bus pins and debug state
        // once so the stuck transaction/engine can be identified.
        static const bool dbg_stall = getenv("OLDBOX_Z86_TRACE") != nullptr;
        if (dbg_stall && lanes == 0) {
            static unsigned stall = 0;
            if (++stall == 4096) {
                top_->dbg_sel = 0x12;
                top_->eval();
                const std::uint32_t mode = top_->dbg_data;
                top_->dbg_sel = 0x14;
                top_->eval();
                const std::uint32_t rob = top_->dbg_data;
                top_->dbg_sel = 0x1b;
                top_->eval();
                const std::uint32_t win_pc = top_->dbg_data;
                top_->dbg_sel = 0;
                std::fprintf(stderr,
                             "z86 STALL: valid=%d write=%d io=%d inta=%d addr=%05x be=%x "
                             "din=%08x resp_valid=%d fetch_valid=%d fetch_pc=%08x bus_debug=%06x "
                             "intr=%d\n",
                             top_->valid ? 1 : 0, top_->write ? 1 : 0,
                             top_->io ? 1 : 0, top_->inta ? 1 : 0, (unsigned)top_->addr << 2,
                             top_->be, (unsigned)top_->din, top_->resp_valid ? 1 : 0,
                             top_->dbg_fetch_valid ? 1 : 0, (unsigned)top_->dbg_fetch_pc,
                             (unsigned)top_->bus_debug, intr_ ? 1 : 0);
                std::fprintf(stderr,
                             "z86 STALL mode=%08x [stack32=%d fault=%d vec=%02x halted=%d "
                             "event_busy=%d event_flush=%d ev_del=%d tf_rst=%d] rob=%08x win_pc=%08x\n",
                             mode,
                             (mode >> 5) & 1, (mode >> 7) & 1, (mode >> 16) & 0xff,
                             (mode >> 6) & 1, (mode >> 9) & 1, (mode >> 8) & 1,
                             (mode >> 10) & 1, (mode >> 11) & 1, rob, win_pc);
                std::fprintf(stderr, "z86 responder: read_pending=%d inta_pending=%d inta_phase=%d\n",
                             read_pending_ ? 1 : 0, inta_pending_ ? 1 : 0, inta_phase_ ? 1 : 0);
                std::fprintf(stderr, "z86 tx ring (oldest first):\n");
                for (unsigned k = 0; k < kTxRing; ++k) {
                    const auto& t = tx_ring_[(tx_pos_ + k) % kTxRing];
                    std::fprintf(stderr, "  %s %s %s addr=%08x be=%x data=%08x\n",
                                 t.write ? "WR" : "RD", t.io ? "IO" : "MM",
                                 t.inta ? "INTA" : "   ", t.addr, t.be, t.data);
                }
                std::fprintf(stderr, "z86 bus signals, last %u clocks:\n", kSigRing);
                for (unsigned k = 0; k < kSigRing; ++k) {
                    const auto& g = sig_ring_[(sig_pos_ + k) % kSigRing];
                    std::fprintf(stderr,
                                 "  c=%llu %s v=%d w=%d io=%d inta=%d addr=%08x be=%x din=%08x resp=%d\n",
                                 (unsigned long long)g.clock, g.accepted ? "ACC" : "   ",
                                 g.valid ? 1 : 0, g.write ? 1 : 0, g.io ? 1 : 0,
                                 g.inta ? 1 : 0, g.addr, g.be, g.din, g.resp ? 1 : 0);
                }
            } else if (stall > 4096 && lanes != 0) {
                stall = 0;
            }
        }
        if (!single_step_ && lanes != 0) {
            // Continuous mode: hand control back after the first retirement
            // so the caller (machine scheduler, test harness) paces the run.
            return retired_any;
        }
        if (single_step_) {
            // Per-instruction stepping: the RTL latches halted at
            // retire_publish and stops dispatch.  Drain to that quiescent
            // point so the committed-state observation ports read the exact
            // post-instruction context.  A fault delivery clears halted via
            // event_flush; stop there and let the caller inspect the state.
            if (top_->halted) {
                saw_halted = true;
                if (++halted_run >= 8) {
                    // Let the posted uncached-write queue and any pending
                    // writebacks reach the platform before the caller reads
                    // memory (rtl/bus/ebl.sv uc_wq drains on the idle bus).
                    for (int i = 0; i < 64; ++i) tick();
                    return retired_any;
                }
            } else {
                if (saw_halted) return retired_any;  // event delivery took over
                halted_run = 0;
            }
        } else if (top_->faulted || top_->halted) {
            if (++halted_run >= 64) return retired_any;
        } else {
            halted_run = 0;
        }
        if (clocks_ - start >= max_clocks) return retired_any;
    }
}

ContextRecord record_of(const Context& c) {
    ContextRecord r;
    for (int i = 0; i < 8; ++i) r.gpr[i] = c.gpr[i];
    r.eip = c.eip;
    r.eflags = c.eflags;
    for (int i = 0; i < 6; ++i) r.seg[i] = c.seg[i];
    r.cr0 = c.cr0;
    return r;
}

bool Model::fetch_valid() {
    top_->eval();
    return top_->dbg_fetch_valid != 0;
}

std::uint32_t Model::fetch_pc() {
    top_->eval();
    return std::uint32_t(top_->dbg_fetch_pc);
}

Context Model::context_light() {
    // Committed ports only: GPR/EFLAGS/segment selectors/CR0 + the committed
    // EIP via a single dbg scan.  The per-clock scheduler calls this after
    // every retirement, so it must stay cheap (no CR2/CR3/CR4/CS-base/CPL
    // scan; use context() for those).
    Context c;
    for (int i = 0; i < 8; ++i) c.gpr[i] = std::uint32_t(top_->gpr[i]);
    c.eflags = std::uint32_t(top_->eflags);
    for (int i = 0; i < 6; ++i) c.seg[i] = std::uint16_t(top_->segments[i]);
    c.cr0 = std::uint32_t(top_->cr0);
    top_->dbg_sel = 0x08;
    top_->eval();
    c.eip = std::uint32_t(top_->dbg_data);
    top_->dbg_sel = 0;
    c.halted = top_->halted != 0;
    c.faulted = top_->faulted != 0;
    c.fault_vector = std::uint8_t(top_->fault_vector);
    return c;
}

Context Model::context() {
    Context c;
    for (int i = 0; i < 8; ++i) c.gpr[i] = std::uint32_t(top_->gpr[i]);
    c.eflags = std::uint32_t(top_->eflags);
    for (int i = 0; i < 6; ++i) c.seg[i] = std::uint16_t(top_->segments[i]);
    c.cr0 = std::uint32_t(top_->cr0);
    // dbg scan (rtl/core.sv dbg_state_mux); combinational, settle with eval().
    auto peek = [&](std::uint8_t sel) {
        top_->dbg_sel = sel;
        top_->eval();
        return std::uint32_t(top_->dbg_data);
    };
    c.eip = peek(0x08);
    c.cr2 = peek(0x0f);
    c.cr3 = peek(0x10);
    c.cr4 = peek(0x11);
    const std::uint32_t mode = peek(0x12);
    c.cs_base = peek(0x0d);
    c.cpl = int(mode & 3u);
    c.triple_fault = (mode & (1u << 11)) != 0;
    c.faulted = (mode & (1u << 7)) != 0;
    c.halted = (mode & (1u << 6)) != 0;
    c.stack32 = (mode & (1u << 5)) != 0;
    c.code32 = (mode & (1u << 4)) != 0;
    c.paging = (mode & (1u << 3)) != 0;
    c.vm86 = (c.eflags >> 17) & 1u;
    c.fault_vector = std::uint8_t((mode >> 16) & 0xffu);
    return c;
}

}  // namespace z86sim
