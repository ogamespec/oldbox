// Slot 1 / S.E.C. pin contract of the CPU model (issue #2).
//
// Every external entry point of Cpu corresponds to a real Pentium II signal
// (Intel 24333503, Appendix A.1); these tests drive the pins the way the
// reference board (EPoX EP-61BXA-M, PIIX4E through the 74F244 buffer) drives
// them and check the visible behaviour at the cartridge edge.
#include "tests/cpu_harness.hpp"

using namespace oldbox;
using namespace oldbox::test;

static void idt_gate(CpuHarness& h, int vector, u16 sel, u32 off, u8 type = 0x8e) {
    h.state().idtr_base = 0x600;
    h.state().idtr_limit = 0x7ff;
    const u32 g = 0x600 + u32(vector) * 8;
    h.bus.write16(g, u16(off));
    h.bus.write16(g + 2, sel);
    h.bus.write8(g + 4, 0);
    h.bus.write8(g + 5, type);
    h.bus.write16(g + 6, u16(off >> 16));
    h.bus.write8(off, 0xf4);
}

// A20M# (A.1.2): asserted masks physical address bit 20 for processor
// accesses.  RAM above 1 MiB holds a different byte than the wraparound
// window, so only the masked pin makes 0x100042 read the low byte.
TEST(pin_a20m_masks_processor_address_bit20) {
    CpuHarness h;
    h.bus.write8(0x42, 0x5a);
    h.bus.write8(0x100042, 0xcc);
    CHECK(!h.cpu.a20m());
    h.cpu.drive_a20m(true);
    CHECK(h.cpu.a20m());
    CHECK(!h.bus.a20());
    CHECK_EQ(h.cpu.read_linear8(0x100042), 0x5au);
    h.cpu.drive_a20m(false);
    CHECK(!h.cpu.a20m());
    CHECK(h.bus.a20());
    CHECK_EQ(h.cpu.read_linear8(0x100042), 0xccu);
}

// LINT1/NMI (A.1.28): edge input, one delivery per assertion.
TEST(pin_nmi_latches_once_per_pulse) {
    CpuHarness h;
    h.enter_flat_protected();
    idt_gate(h, 2, 0x08, 0x4000);
    h.cpu.pulse_nmi();
    CHECK(h.state().nmi_pending);
    h.cpu.step(); // delivery
    CHECK_EQ(h.cpu.last_interrupt(), 2u);
    CHECK(!h.state().nmi_pending);
    h.cpu.step(); // handler HLT
    CHECK(h.cpu.halted());
    h.cpu.pulse_nmi();
    h.cpu.step(); // NMI wakes the halted core
    CHECK(!h.cpu.halted());
    CHECK_EQ(h.cpu.last_interrupt(), 2u);
}

// STPCLK# (A.1.44): Stop-Grant freezes the core but SMI#/NMI/INTR are still
// recognised, and the pin level (not an instruction) ends the state.
TEST(pin_stpclk_stop_grant_freezes_core_and_services_interrupts) {
    {
        CpuHarness h;
        h.enter_flat_protected();
        h.nop(); // one instruction at the entry point
        h.cpu.drive_stpclk(true);
        const u32 eip0 = h.eip();
        const u64 cycles0 = h.state().cycles;
        for (int i = 0; i < 10; ++i) h.cpu.step();
        CHECK(h.cpu.stop_grant());
        CHECK_EQ(h.eip(), eip0);      // no instruction retired
        CHECK(h.state().cycles > cycles0); // the clock domain still ticks
        h.cpu.drive_stpclk(false);
        h.cpu.step();
        CHECK_EQ(h.eip(), eip0 + 1);
    }
    {
        // NMI is serviced while the pin is asserted.
        CpuHarness h;
        h.enter_flat_protected();
        idt_gate(h, 2, 0x08, 0x4000);
        h.cpu.drive_stpclk(true);
        h.cpu.pulse_nmi();
        h.cpu.step();
        CHECK_EQ(h.cpu.last_interrupt(), 2u);
    }
    {
        // INTR is acknowledged (INTA bus cycles) while the pin is asserted.
        CpuHarness h;
        h.enter_flat_protected();
        idt_gate(h, 0x20, 0x08, 0x4000);
        int inta_cycles = 0;
        h.cpu.set_inta_cycle([&] { ++inta_cycles; return 0x20; });
        h.state().eflags |= IF; // maskable delivery needs interrupts enabled
        h.cpu.drive_intr(true);
        h.cpu.drive_stpclk(true);
        h.cpu.step();
        CHECK_EQ(inta_cycles, 1);
        CHECK_EQ(h.cpu.last_interrupt(), 0x20u);
    }
}

// FLUSH# (A.1.22): invalidates the internal caches.  Without a cache model
// the visible effect is a TLB invalidation: after the pin, a re-translated
// page picks up the new page-table entry without touching CR3.
TEST(pin_flush_invalidates_translations) {
    CpuHarness h;
    h.enter_flat_protected();
    // Page directory at 0x2000, PDE for 0x00400000, page table at 0x3000,
    // PTE maps 0x00400000 -> 0x5000.
    h.bus.write32(0x2000 + 1 * 4, 0x00003003);
    h.bus.write32(0x3000 + 0 * 4, 0x00005007);
    h.bus.write8(0x5000, 0x55);
    h.bus.write8(0x6000, 0x77);
    h.state().cr3 = 0x2000;
    h.state().cr0 |= 0x80000000u;
    h.cpu.flush_tlb();
    CHECK_EQ(h.cpu.read_linear8(0x400000), 0x55u);
    // Retarget the page in the page tables; the stale TLB entry hides it.
    h.bus.write32(0x3000 + 0 * 4, 0x00006007);
    CHECK_EQ(h.cpu.read_linear8(0x400000), 0x55u);
    h.cpu.assert_flush();
    CHECK_EQ(h.cpu.read_linear8(0x400000), 0x77u);
}

// FERR# (A.1.21) follows the unmasked exception bits of the x87 status word,
// IGNNE# (A.1.26) is a stored input level.
TEST(pin_ferr_follows_unmasked_x87_errors_and_ignne_latches) {
    CpuHarness h;
    // IE pending but masked: no FERR#.
    h.state().fpu_status = 0x01;
    h.state().fpu_control = 0x037f;
    CHECK(!h.cpu.ferr());
    // Unmask IE through FNSTCW and the pin asserts.
    h.set_eip(0x1000); h.code = 0x1000;
    h.emit(0xd9); h.emit(0x38); // fnstcw [eax]
    h.set_r(0, 0x2000);
    h.state().fpu_control = 0x037e; // every mask except IE
    h.cpu.step();
    CHECK_EQ(h.bus.read16(0x2000), 0x037eu);
    CHECK(h.cpu.ferr());
    // FNCLEX clears the status word and FERR# deasserts.
    h.emit(0xdb); h.emit(0xe2);
    h.cpu.step();
    CHECK_EQ(h.state().fpu_status & 0x01, 0x0u);
    CHECK(!h.cpu.ferr());
    // IGNNE# input level.
    CHECK(!h.cpu.ignne());
    h.cpu.drive_ignne(true);
    CHECK(h.cpu.ignne());
}

// INIT# (A.1.27) and RESET# (A.1.37) latch on the CPU; the board services
// them at a safe point.  Input pin levels survive the core reset, the
// latches do not.
TEST(pin_init_and_reset_latch_and_survive_a_core_reset) {
    CpuHarness h;
    h.cpu.drive_a20m(true);
    h.cpu.drive_stpclk(true);
    h.cpu.assert_init();
    h.cpu.assert_reset();
    CHECK(h.state().init_pending);
    CHECK(h.state().reset_pending);
    h.cpu.step(); // the interpreter never consumes the latches itself
    CHECK(h.state().init_pending);
    CHECK(h.state().reset_pending);
    h.cpu.reset();
    CHECK(!h.state().init_pending);
    CHECK(!h.state().reset_pending);
    CHECK(h.cpu.a20m());     // board-driven inputs persist through RESET#
    CHECK(h.cpu.stop_grant());
}

// APIC bus message (PICD[1:0]) queues a vector that beats the SMI#/NMI/INTR
// order only when interrupts are enabled (P6 priority model of the local
// APIC queue).
TEST(pin_apic_bus_message_delivers_vector) {
    CpuHarness h;
    h.enter_flat_protected();
    idt_gate(h, 0x40, 0x08, 0x4000);
    h.emit(0xf4); // the entry instruction is HLT
    h.state().eflags |= IF; // the APIC queue only delivers with IF=1
    h.cpu.apic_bus_message(0x40);
    h.cpu.step();
    CHECK_EQ(h.cpu.last_interrupt(), 0x40u);
}
