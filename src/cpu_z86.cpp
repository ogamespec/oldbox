// z86 CPU backend implementation (see cpu_z86.hpp for the pin mapping).
#include "cpu_z86.hpp"

namespace oldbox {

namespace {

// The platform half of the model: forwards the RTL device-bus cycles to the
// oldbox bus, byte lane by byte lane, and routes INTA to the pin callback.
class BusPlatform final : public z86sim::Platform {
public:
    BusPlatform(Bus& bus, const Z86PlatformHooks& hooks) : bus_(bus), hooks_(hooks) {}

    u8 mem_read8(u32 addr) override { return bus_.read8(addr); }
    void mem_write8(u32 addr, u8 value) override { bus_.write8(addr, value); }
    u8 io_read8(u16 port) override { return bus_.io_read8(port); }
    void io_write8(u16 port, u8 value) override { bus_.io_write8(port, value); }
    u8 inta_read_vector(bool second) override {
        if (hooks_.inta) {
            const int v = hooks_.inta(second);
            return v < 0 ? u8(0xff) : u8(v);
        }
        return inta_ack_ ? u8(inta_ack_()) : u8(0xff);
    }

    void set_inta_ack(std::function<int()> ack) { inta_ack_ = std::move(ack); }

private:
    Bus& bus_;
    Z86PlatformHooks hooks_;
    std::function<int()> inta_ack_;
};

}  // namespace

Z86Cpu::Z86Cpu(Bus& bus, u32 mhz, Z86PlatformHooks hooks)
    : bus_(bus), hooks_(std::move(hooks)) {
    (void)mhz;  // the RTL core advances every clock; no scheduling here
    auto platform = std::make_unique<BusPlatform>(bus_, hooks_);
    BusPlatform* raw = platform.get();
    // The RTL $readmem's the microcode images from .build/microcode-rtl
    // relative to the working directory; the z86 checkout is the anchor
    // (tests and the emulator run from the repository root).
    model_ = std::make_unique<z86sim::Model>(*raw, 0, nullptr, "z86");
    platform_ = std::move(platform);
}

Z86Cpu::~Z86Cpu() = default;

void Z86Cpu::drive_intr(bool level) {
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
