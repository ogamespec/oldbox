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

// Captures the real-mode view of an interpreter CpuState (defined below).
[[nodiscard]] CpuStateView view_of(const CpuState& s);

struct Z86PlatformHooks {
    // INTA cycle callback in oldbox's shape (negative when the request
    // vanished); `second` distinguishes the two INTA bus cycles.
    std::function<int(bool second)> inta;
};

class Z86Cpu {
public:
    // Same construction shape as Cpu: bus for memory/I/O and the nominal
    // clock (the RTL core advances every clock; `deschutes` is accepted for
    // drop-in compatibility and ignored).  INTA is wired through
    // set_inta_cycle, matching the Cpu pin contract.
    explicit Z86Cpu(Bus& bus, u32 mhz = 0, bool deschutes = false);
    ~Z86Cpu();
    Z86Cpu(const Z86Cpu&) = delete;
    Z86Cpu& operator=(const Z86Cpu&) = delete;

    // ---- Slot 1 / S.E.C. processor interface (mirrors Cpu) -----------------
    void drive_intr(bool level);
    void pulse_nmi();
    // The latched requests surface in the committed-state shadow exactly like
    // the interpreter's CpuState latches, so the Machine run loops service
    // them at a safe point (machine.cpp run_to/run_instructions).
    void assert_smi() { smi_requested_ = true; shadow_.smi_pending = true; }
    void assert_init() { init_requested_ = true; shadow_.init_pending = true; }
    void assert_reset() { reset_requested_ = true; shadow_.reset_pending = true; }
    // A20M# masks physical bit 20 inside the RTL; the gate change must ride
    // on a serialized I/O write or reset, as on the board.
    void drive_a20m(bool asserted);
    void drive_ignne(bool asserted) { ignne_ = asserted; }  // pin state only
    void drive_stpclk(bool asserted) { stpclk_ = asserted; }  // pin state only
    void assert_flush() {}                            // no cache model
    void apic_bus_message(int vector) { (void)vector; }
    // Routes the callback into the platform bridge that answers the two
    // INTA bus cycles (defined out of line).
    void set_inta_cycle(std::function<int()> ack);
    [[nodiscard]] bool ferr() const { return false; }  // no x87 error pin
    [[nodiscard]] bool irq_line() const { return intr_; }  // LINT0 level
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

    // ---- Machine integration (interpreter-shaped surface) ------------------
    // The Machine drives the CPU with step()/reset()/pins and reads the
    // committed state through state().  The backend keeps a shadow CpuState
    // synced from the RTL after every retired instruction and every idle
    // quantum; the cycle domain is the model clock, so the PIT/RTC/scheduler
    // timing is consistent with the machine loop.  State the RTL does not
    // model (MSR array, SMM save area, debug registers) stays at reset
    // values; save states made with this backend round-trip the architectural
    // view only (docs/cpu-z86.md).
    [[nodiscard]] CpuState& state() { return shadow_; }
    [[nodiscard]] const CpuState& state() const { return shadow_; }
    // Retires one instruction (continuous mode) or, when the core is halted,
    // advances one bounded idle quantum so the scheduler and device ticks
    // keep running (INTR/NMI wake the core on their own).
    void step();
    [[nodiscard]] u64 instruction_count() const { return instructions(); }
    [[nodiscard]] bool halted() const { return shadow_.halted; }
    [[nodiscard]] bool in_smm() const { return false; }
    // Debug-surface parity with Cpu; the RTL exposes none of the LDT/TR/
    // debug-ring state, so those read as reset values.
    [[nodiscard]] std::array<u32, 64> recent_pcs() const { return pc_ring_; }
    [[nodiscard]] u32 recent_pc_pos() const { return pc_ring_pos_; }
    [[nodiscard]] u32 mhz() const { return mhz_; }
    void set_tsc_mhz(u32 mhz) { (void)mhz; }
    [[nodiscard]] u32 tsc_mhz() const { return mhz_; }
    void advance_tsc(u64) {}
    void set_deschutes(bool v) { (void)v; }
    [[nodiscard]] bool deschutes() const { return false; }
    [[nodiscard]] u16 current_instruction_cs() const { return current_cs_; }
    [[nodiscard]] u32 current_instruction_ip() const { return current_ip_; }
    // Diagnostics parity (subset the Machine and console read).
    [[nodiscard]] u32 last_interrupt() const { return 0; }
    [[nodiscard]] u32 last_opcode() const { return 0; }
    [[nodiscard]] u32 last_exception_error() const { return 0; }
    [[nodiscard]] int last_exception_vector() const { return last_exception_vector_; }
    void clear_last_exception() { last_exception_vector_ = -1; }
    [[nodiscard]] u32 ldt_base() const { return 0; }
    [[nodiscard]] u32 ldt_limit() const { return 0; }
    [[nodiscard]] u32 tr_base() const { return 0; }
    [[nodiscard]] u32 tr_limit() const { return 0; }
    [[nodiscard]] bool tr_32bit() const { return true; }
    void flush_tlb() {}  // no TLB model state to drop
    // Reset of the latched pin requests (save-state load re-establishes the
    // pin levels explicitly).
    void reset_pin_latches() { smi_requested_ = init_requested_ = reset_requested_ = false; }
    // Continues execution from the committed-state shadow (save-state load):
    // real-mode subset through the RTL init port.
    void reload_from_shadow() { load_context(view_of(shadow_)); sync_state(false, 0); }
    using TraceCb = std::function<void(const CpuState&, u16)>;
    using ControlTraceCb = std::function<void(std::string)>;
    using ExceptionHookCb = std::function<void(int, u32, u32, u32, u16)>;
    using IntHookCb = std::function<void(int, u16, u32, u32)>;
    void set_trace(TraceCb cb) { trace_ = std::move(cb); }
    void set_control_trace(ControlTraceCb cb) { control_trace_ = std::move(cb); }
    void set_exception_hook(ExceptionHookCb cb) { exception_hook_ = std::move(cb); }
    void set_int_hook(IntHookCb cb) { int_hook_ = std::move(cb); }

    // Service a latched pin request the way the Machine does: RESET# is a
    // hard reset (the CF9h RCPU path), INIT# has no RTL counterpart and
    // stays latched.  Returns true when a reset was applied.
    bool service_pin_requests();

private:
    void sync_state(bool retired, u32 retire_pc);
    void note_retirement(u32 retire_pc);

    Bus& bus_;
    std::unique_ptr<z86sim::Platform> platform_;
    std::unique_ptr<z86sim::Model> model_;
    std::function<int()> inta_ack_;
    bool a20m_ = false;
    bool intr_ = false;
    bool ignne_ = false;
    bool stpclk_ = false;
    bool smi_requested_ = false;
    bool init_requested_ = false;
    bool reset_requested_ = false;
    u32 mhz_ = 0;
    CpuState shadow_{};
    std::array<u32, 64> pc_ring_{};
    u32 pc_ring_pos_ = 0;
    u32 last_retire_pc_ = 0;
    u16 current_cs_ = 0;
    u32 current_ip_ = 0;
    int last_exception_vector_ = -1;
    TraceCb trace_;
    ControlTraceCb control_trace_;
    ExceptionHookCb exception_hook_;
    IntHookCb int_hook_;
};

}  // namespace oldbox
