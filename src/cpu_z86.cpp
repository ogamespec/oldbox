// z86 CPU backend implementation (see cpu_z86.hpp for the pin mapping).
#include "cpu_z86.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>

namespace oldbox {

namespace {

// The platform half of the model: forwards the RTL device-bus cycles to the
// oldbox bus, byte lane by byte lane, and routes INTA to the pin callback.
class BusPlatform final : public z86sim::Platform {
public:
    BusPlatform(Bus& bus, const Z86PlatformHooks& hooks) : bus_(bus), hooks_(hooks) {}

    u8 mem_read8(u32 addr) override {
        last_reads_[last_reads_pos_] = addr;
        last_reads_pos_ = (last_reads_pos_ + 1) % last_reads_.size();
        return bus_.read8(addr);
    }
    void mem_write8(u32 addr, u8 value) override { bus_.write8(addr, value); }
    u32 mem_read32(u32 addr) override { return bus_.read32(addr); }
    void mem_write32(u32 addr, u32 value) override { bus_.write32(addr, value); }
    u8 io_read8(u16 port) override {
        ++io_reads_;
        return bus_.io_read8(port);
    }
    void io_write8(u16 port, u8 value) override {
        ++io_writes_;
        bus_.io_write8(port, value);
    }
    u32 io_read32(u16 port) override {
        ++io_reads_;
        return bus_.io_read32(port);
    }
    void io_write32(u16 port, u32 value) override {
        ++io_writes_;
        bus_.io_write32(port, value);
    }
    unsigned io_reads_ = 0;
    unsigned io_writes_ = 0;
    u8 inta_read_vector(bool second) override {
        if (hooks_.inta) {
            const int v = hooks_.inta(second);
            return v < 0 ? u8(0xff) : u8(v);
        }
        return inta_ack_ ? u8(inta_ack_()) : u8(0xff);
    }

    void set_inta_ack(std::function<int()> ack) { inta_ack_ = std::move(ack); }

    // Ring of the last physical read addresses (boot-run diagnostics).
    static constexpr unsigned kReadRing = 32;
    std::array<u32, kReadRing> last_reads_{};
    unsigned last_reads_pos_ = 0;

private:
    Bus& bus_;
    Z86PlatformHooks hooks_;
    std::function<int()> inta_ack_;
};

}  // namespace

Z86Cpu::Z86Cpu(Bus& bus, u32 mhz, bool deschutes)
    : bus_(bus), mhz_(mhz) {
    (void)deschutes;
    auto platform = std::make_unique<BusPlatform>(bus_, Z86PlatformHooks{});
    BusPlatform* raw = platform.get();
    // The RTL $readmem's the microcode images from .build/microcode-rtl
    // relative to the working directory; the z86 checkout is the anchor
    // (tests and the emulator run from the repository root).
    model_ = std::make_unique<z86sim::Model>(*raw, 0, nullptr, "z86");
    platform_ = std::move(platform);
    reset();
}

Z86Cpu::~Z86Cpu() = default;

void Z86Cpu::set_inta_cycle(std::function<int()> ack) {
    inta_ack_ = std::move(ack);
    // The INTA bus cycles are answered by the platform bridge; route the pin
    // callback through to it (the header's inline setter only stores the
    // function for this class's own INTA hook, so keep both in sync).
    static_cast<BusPlatform&>(*platform_).set_inta_ack(inta_ack_);
}

void Z86Cpu::drive_intr(bool level) {
    if (getenv("OLDBOX_Z86_TRACE") != nullptr) {
        static int last = -1;
        if ((int)level != last) {
            last = (int)level;
            std::fprintf(stderr, "z86 INTR level -> %d\n", last);
        }
    }
    model_->set_intr(level);
}

void Z86Cpu::pulse_nmi() {
    model_->pulse_nmi();
}

void Z86Cpu::drive_a20m(bool asserted) {
    a20m_ = asserted;
    model_->set_a20(!asserted);
}

void Z86Cpu::reset() {
    z86sim::InitState init;
    // Fresh core state, mirroring Cpu::reset(): real mode, F000:FFF0, pin
    // levels (A20M#/IGNNE#/STPCLK#) survive because they are board driven.
    init.eip = 0xfff0;
    init.eflags = 0x00000002;
    init.cr0 = 0x60000010;
    init.seg[1] = 0xf000;  // cs; the RTL derives base = selector << 4
    model_->reset_with_context(init);
    smi_requested_ = init_requested_ = reset_requested_ = false;
    pc_ring_.fill(0);
    pc_ring_pos_ = 0;
    current_cs_ = 0xf000;
    current_ip_ = 0xfff0;
    last_exception_vector_ = -1;
    shadow_ = CpuState{};
    shadow_.eflags = 0x00000002;
    shadow_.cr0 = 0x60000010;
    shadow_.gdtr_limit = 0xffff;
    shadow_.idtr_limit = 0xffff;
    shadow_.mode = CpuMode::real;
    shadow_.seg[1].selector = 0xf000;
    shadow_.seg[1].base = 0xf0000;
    shadow_.seg[1].access = 0x9b;
    shadow_.eip = 0xfff0;
    for (int i = 0; i < 6; ++i) {
        auto& seg = shadow_.seg[i];
        seg.valid = true;
        seg.limit = 0xffff;
        if (i != 1) seg.access = 0x93;
    }
    sync_state(false, 0);
}

bool Z86Cpu::service_pin_requests() {
    if (reset_requested_) {
        reset_requested_ = false;
        reset();
        return true;
    }
    return false;  // INIT#/SMI# stay latched: not modeled by the RTL backend
}

void Z86Cpu::load_context(const CpuStateView& view) {
    model_->reset_with_context(view);
}

bool Z86Cpu::step_one(u32& retire_pc, u64 max_clocks) {
    const u64 before = model_->instructions();
    const bool ok = model_->step_instruction(max_clocks);
    retire_pc = model_->retire_pc();
    return ok && model_->instructions() > before;
}

bool Z86Cpu::step_continuous(u32& retire_pc, u64 max_clocks) {
    model_->set_single_step(false);
    const u64 before = model_->instructions();
    const bool ok = model_->step_instruction(max_clocks);
    model_->set_single_step(true);
    retire_pc = model_->retire_pc();
    return ok && model_->instructions() > before;
}

z86sim::Context Z86Cpu::context() const {
    // The context readout only drives the combinational dbg_sel scan port;
    // no architectural state changes, so const stays honest.
    return const_cast<z86sim::Model&>(*model_).context();
}

u64 Z86Cpu::instructions() const {
    return model_->instructions();
}

u64 Z86Cpu::clocks() const {
    return model_->clocks();
}

void Z86Cpu::step() {
    u32 pc = 0;
    const bool retired = step_continuous(pc, 20000);
    sync_state(retired, pc);
    if (retired) {
        if (trace_) trace_(shadow_, u16(shadow_.seg[1].selector));
    } else if (model_->bus_reads() + model_->bus_writes() == 0) {
        // Wedge detector: no retirement AND no bus activity at all.
        static unsigned wedges = 0;
        if (++wedges <= 5) {
            std::fprintf(stderr,
                         "z86 WEDGE #%u: fetch_valid=%d fetch_pc=%08x clocks=%llu instr=%llu\n",
                         wedges, model_->fetch_valid() ? 1 : 0, model_->fetch_pc(),
                         (unsigned long long)model_->clocks(),
                         (unsigned long long)model_->instructions());
        }
    }
    // Boot-run diagnostic (OLDBOX_Z86_TRACE=1): throughput + wedge detector.
    static const bool dbg = std::getenv("OLDBOX_Z86_TRACE") != nullptr;
    if (dbg) {
        using steady = std::chrono::steady_clock;
        static auto last = steady::now();
        static u64 last_instr = 0, last_clocks = 0, steps = 0;
        ++steps;
        const auto now = steady::now();
        if (now - last >= std::chrono::seconds(5)) {
            const u64 i = model_->instructions(), c = model_->clocks();
            std::fprintf(stderr,
                         "z86: steps=%llu instr=%llu (+%llu) clocks=%llu (+%llu) "
                         "cs=%04x eip=%08x cr0=%08x eflags=%08x halted=%d bus=%llu\n",
                         (unsigned long long)steps,
                         (unsigned long long)i, (unsigned long long)(i - last_instr),
                         (unsigned long long)c, (unsigned long long)(c - last_clocks),
                         shadow_.seg[1].selector, shadow_.eip, shadow_.cr0,
                         shadow_.eflags, int(shadow_.halted),
                         (unsigned long long)(model_->bus_reads() + model_->bus_writes()));
            auto& plat = static_cast<BusPlatform&>(*platform_);
            const unsigned head = plat.last_reads_pos_;
            std::fprintf(stderr, "z86 io=%u/%u reads:", static_cast<BusPlatform&>(*platform_).io_reads_,
                         static_cast<BusPlatform&>(*platform_).io_writes_);
            std::fprintf(stderr, "z86 reads:");
            for (unsigned k = 0; k < BusPlatform::kReadRing; ++k) {
                std::fprintf(stderr, " %08x", plat.last_reads_[(head + k) % BusPlatform::kReadRing]);
            }
            std::fprintf(stderr, "\n");
            last = now;
            last_instr = i;
            last_clocks = c;
            steps = 0;
        }
    }
}

void Z86Cpu::note_retirement(u32 retire_pc) {
    pc_ring_[pc_ring_pos_] = retire_pc;
    pc_ring_pos_ = (pc_ring_pos_ + 1) % pc_ring_.size();
    last_retire_pc_ = retire_pc;
    // Real-mode CS:IP of the retired instruction (the boot code the backend
    // targets lives below 1 MiB; the RTL reports linear PCs).
    const u32 base = u32(shadow_.seg[1].selector) << 4;
    current_cs_ = shadow_.seg[1].selector;
    current_ip_ = retire_pc >= base ? retire_pc - base : 0;
}

void Z86Cpu::sync_state(bool retired, u32 retire_pc) {
    const auto c = model_->context_light();
    auto& s = shadow_;
    s.cycles = model_->clocks();
    s.instructions = model_->instructions();
    for (int i = 0; i < 8; ++i) s.gpr[i] = c.gpr[i];
    s.eip = c.eip;
    s.eflags = c.eflags | 2u;
    for (int i = 0; i < 6; ++i) {
        auto& seg = s.seg[i];
        seg.selector = c.seg[i];
        seg.base = u32(seg.selector) << 4;
        seg.limit = 0xffff;
        seg.access = i == 1 ? 0x9b : 0x93;
        seg.flags = 0;
        seg.valid = true;
    }
    s.cr0 = c.cr0;
    s.cr2 = c.cr2;
    s.cr3 = c.cr3;
    s.cr4 = c.cr4;
    s.halted = c.halted;
    s.shutdown = c.triple_fault;
    s.mode = (c.eflags >> 17) & 1u   ? CpuMode::virtual86
             : (c.cr0 & 1u) ? CpuMode::protected_mode
                            : CpuMode::real;
    if (retired) note_retirement(retire_pc);
    if (c.faulted && c.fault_vector != u8(last_exception_vector_ < 0 ? -2 : last_exception_vector_)) {
        last_exception_vector_ = c.fault_vector;
        if (exception_hook_) {
            exception_hook_(c.fault_vector, 0, current_cs_, current_ip_, 0);
        }
    }
}

CpuStateView view_of(const CpuState& s) {
    CpuStateView v;
    for (int i = 0; i < 8; ++i) v.gpr[i] = s.gpr[i];
    v.eip = s.eip;
    v.eflags = s.eflags;
    for (int i = 0; i < 6; ++i) v.seg[i] = s.seg[i].selector;
    v.cr0 = s.cr0;
    return v;
}

}  // namespace oldbox
