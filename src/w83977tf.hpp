#pragma once
#include "bus.hpp"
#include <array>
#include <functional>

namespace oldbox {

// Winbond W83977TF Super I/O chip (the reference board's W83977TF-AW): the
// house of the FDC, two UARTs, the parallel port, the 8042 KBC interface and
// the GPIO/ACPI blocks.  This module models the plug-and-play configuration
// space (spec section 8/11); the floppy core itself is the separate
// FloppyController model (the 82077-compatible FDC function), which the
// machine re-decodes from logical device 0 when the configuration changes.
//
// Compatible PnP protocol (spec 8.1):
//   - HEFRAS (CR26 bit 6, POR strap) selects the config window:
//     0 -> write 87h twice to 3F0h, 1 -> write 87h twice to 370h;
//   - EFIR (index) at the first port of the pair, EFDR (data) at the second;
//   - exit: write AAh to EFER; LOCKREG (CR26 bit 5) freezes the registers.
// CR07 selects the logical device (0 FDC, 1 PRT, 2/3 UARTs, 5 KBC, 7/8/9
// GPIO, A ACPI; 4 and 6 are reserved stubs the BIOS still deactivates).
// Registers CR30+ exist per logical device; CR00-CR2F are global.  The chip
// IDs are CR20=0x97, CR21=0x73.
class W83977TF : public IoDevice {
    friend class StateCodec;
public:
    W83977TF();
    void reset();

    // Fired whenever a configuration write changed something the board decode
    // depends on (LDN0 activate/base/IRQ/DMA, CRF1/CRF2 media bits, HEFRAS).
    using ChangeFn = std::function<void()>;
    void set_config_change_callback(ChangeFn fn) { change_ = std::move(fn); }

    // Configuration window (EFER/EFIR/EFDR): 3F0h/3F1h by default, 370h/371h
    // when HEFRAS is set.
    [[nodiscard]] u16 config_base() const { return hefras() ? 0x370 : 0x3f0; }
    [[nodiscard]] bool hefras() const { return (global_[0x26] & 0x40) != 0; }
    [[nodiscard]] bool in_config() const { return in_config_; }
    [[nodiscard]] bool lockreg() const { return (global_[0x26] & 0x20) != 0; }

    u8 io_read8(u16 port) override;
    void io_write8(u16 port, u8 value) override;

    // --- logical device 0 (FDC) decode ---------------------------------------
    [[nodiscard]] bool fdc_active() const;
    // FDC I/O base: the 8-byte command/control block (AT convention: DIR and
    // the Configuration Control Register at base+7).
    [[nodiscard]] u16 fdc_base() const;
    [[nodiscard]] int fdc_irq() const;
    [[nodiscard]] int fdc_dma() const;
    // Tape Drive Register value composed from CRF1/CRF2 (spec 2.2.4): media
    // ID bits 7:6, drive type 5:4, boot drive 3:2, tape select 1:0.
    [[nodiscard]] u8 tape_drive_register() const;
    [[nodiscard]] bool fdc_write_disabled() const;
    [[nodiscard]] bool fdc_forced_write_protect() const;
    [[nodiscard]] bool kbc_active() const;

private:
    static constexpr int kLdnCount = 11;          // LDN 0..A
    static constexpr int kLdnBase = 0x30;         // first per-LDN index
    static constexpr int kLdnSpan = 256 - kLdnBase;

    void init_defaults();
    [[nodiscard]] u8 cr_read(u8 index) const;
    void cr_write(u8 index, u8 value);
    [[nodiscard]] const std::array<u8, kLdnSpan>& ldn0() const { return ldn_[0]; }
    void notify() { if (change_) change_(); }

    bool in_config_ = false;
    u8 pending_87_ = 0;   // counts consecutive 87h writes at EFER
    u8 index_ = 0;
    std::array<u8, kLdnBase> global_{};
    std::array<std::array<u8, kLdnSpan>, kLdnCount> ldn_{};
    ChangeFn change_;
};

} // namespace oldbox
