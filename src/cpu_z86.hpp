// z86 CPU backend: the open P6-class RTL core (github.com/nand2mario/z86,
// Apache 2.0, vendored under z86/) adapted into oldbox's software-model
// contract through Verilator.
//
// The public surface mirrors the Slot 1 pin contract of `Cpu` (see
// specs/pentium2-pinout.md) so the second core can run side by side with the
// interpreter and both can be compared context by context.  Signal mapping:
//
//   Cpu pin                z86 RTL          notes
//   ---------------------- ---------------- ------------------------------
//   drive_intr             intr input       LINT0 level, sampled per clock
//   pulse_nmi              nmi input        LINT1 edge, latched in core
//   set_inta_cycle         inta output      two INTA bus cycles, vector on
//                                           the second (rtl/bus/ebl.sv)
//   drive_a20m             a20_enable input asserted A20M# = a20_enable 0;
//                                           the RTL asserts the gate may
//                                           change only during reset or a
//                                           serialized I/O write, exactly
//                                           like the 8042/port 92h path
//   reset                  reset_n + init   coordinated reset with the
//                                           verification init port
//   assert_smi             -                not modeled: the RTL has no SMM
//   assert_init            -                not modeled: no INIT# pin
//   drive_ignne            -                no FERR#/IGNNE# pair in the RTL
//   drive_stpclk           -                no Stop-Grant
//   assert_flush           -                no cache model; nothing to flush
//   apic_bus_message       -                no local APIC in the RTL
//
// Unmodeled pins keep the contract methods (recorded, no effect) so a
// comparison run can drive both cores through the same pin calls; the gaps
// are CPU-model limits of the z86 backend, not oldbox shortcuts.
//
// Context-by-context comparison: the RTL's single_step input retires exactly
// one instruction and latches halted (rtl/out_of_order/event_detection.sv).
// `step_one` drives that: load the expected architectural context through the
// init port (real-mode state; that is what the port restores), retire one
// instruction, drain to the quiescent point and read the committed context.
#pragma once

#include "common.hpp"
#include "bus.hpp"
#include "cpu.hpp"
#include "sim/z86_model.hpp"

#include <array>
#include <cstdint>
#include <functional>
#include <memory>

namespace oldbox {

// The architectural slice exchanged between the oldbox interpreter and the
// z86 backend.  Real mode only for now: the RTL init port restores segment
// selectors (bases derived as selector<<4) plus GPR/EIP/EFLAGS/CR0.
// `z86sim::Context` (the committed-state readout) converts back to it.
using CpuStateView = z86sim::InitState;

struct Z86PlatformHooks {
    // INTA cycle callback in oldbox's shape (negative when the request
    // vanished); `second` distinguishes the two INTA bus cycles.
    std::function<int(bool second)> inta;
};

class Z86Cpu {
public:
    // Same construction shape as Cpu: bus for memory/I/O and the nominal
    // clock (ignored by the RTL core beyond its platform straps).
    explicit Z86Cpu(Bus& bus, u32 mhz = 0, Z86PlatformHooks hooks = {});
    ~Z86Cpu();
    Z86Cpu(const Z86Cpu&) = delete;
    Z86Cpu& operator=(const Z86Cpu&) = delete;

    // ---- Slot 1 / S.E.C. processor interface (mirrors Cpu) -----------------
    void drive_intr(bool level);
    void pulse_nmi();
    void assert_smi() { smi_requested_ = true; }     // no SMM in the RTL
    void assert_init() { init_requested_ = true; }   // no INIT# pin in the RTL
    void assert_reset() { reset_requested_ = true; }
    // A20M# masks physical bit 20 inside the RTL; the gate change must ride
    // on a serialized I/O write or reset, as on the board.
    void drive_a20m(bool asserted);
    void drive_ignne(bool asserted) { ignne_ = asserted; }  // pin state only
    void drive_stpclk(bool asserted) { stpclk_ = asserted; }  // pin state only
    void assert_flush() {}                            // no cache model
    void apic_bus_message(int vector) { (void)vector; }
    void set_inta_cycle(std::function<int()> ack) { inta_ack_ = std::move(ack); }
    [[nodiscard]] bool ferr() const { return false; }  // no x87 error pin
    // Pin observers (parity with Cpu).
    [[nodiscard]] bool a20m() const { return a20m_; }
    [[nodiscard]] bool ignne() const { return ignne_; }
    [[nodiscard]] bool stop_grant() const { return stpclk_; }
    [[nodiscard]] bool smi_requested() const { return smi_requested_; }
    [[nodiscard]] bool init_requested() const { return init_requested_; }

    // ---- core control ------------------------------------------------------
    // RESET#: fresh real-mode core state (F000:FFF0); memory and pin levels
    // survive, matching Cpu::reset().
    void reset();
    // Loads an architectural context (real-mode subset) through the RTL init
    // port.  Both comparison directions use this: the harness feeds the
    // interpreter's committed state in and takes the RTL's committed state
    // out after one retirement.
    void load_context(const CpuStateView& view);
    // Retires one instruction; returns false if the core stopped before any
    // retirement (halted/faulted/timeout).  `retire_pc` receives the PC of
    // the retired instruction.
    bool step_one(u32& retire_pc, u64 max_clocks = 20000);
    // Continuous mode (no single_step): retires instructions as they commit.
    bool step_continuous(u32& retire_pc, u64 max_clocks);
    // Committed architectural context at the current quiescent point.
    [[nodiscard]] z86sim::Context context() const;
    [[nodiscard]] u64 instructions() const;
    [[nodiscard]] u64 clocks() const;

    // Service a latched pin request the way the Machine does: RESET# is a
    // hard reset (the CF9h RCPU path), INIT# has no RTL counterpart and
    // stays latched.  Returns true when a reset was applied.
    bool service_pin_requests();

private:
    Bus& bus_;
    std::unique_ptr<z86sim::Platform> platform_;
    std::unique_ptr<z86sim::Model> model_;
    Z86PlatformHooks hooks_;
    std::function<int()> inta_ack_;
    bool a20m_ = false;
    bool ignne_ = false;
    bool stpclk_ = false;
    bool smi_requested_ = false;
    bool init_requested_ = false;
    bool reset_requested_ = false;
};

// Captures the real-mode view of an interpreter CpuState.
[[nodiscard]] CpuStateView view_of(const CpuState& s);

}  // namespace oldbox
