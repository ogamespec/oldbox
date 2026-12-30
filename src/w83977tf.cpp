// Winbond W83977TF Super I/O plug-and-play configuration space.
// Written from specs/w83977tf.md (Winbond W83977TF datasheet, revision 0.62):
// the Compatible PnP entry protocol (section 8.1), the chip (global) control
// registers (11.1) and the logical-device register blocks (11.2-11.10).  The
// reference Award POST programs the chip through this exact protocol during
// its first instructions: 87h 87h at 3F0h, LDN setup through CR07, AAh.
#include "w83977tf.hpp"

namespace oldbox {

W83977TF::W83977TF() { reset(); }

void W83977TF::reset() {
    in_config_ = false;
    pending_87_ = 0;
    index_ = 0;
    init_defaults();
}

void W83977TF::init_defaults() {
    global_.fill(0);
    for (auto& block : ldn_) block.fill(0);
    // Global defaults (spec 11.1).  CR20/CR21 are the read-only chip IDs;
    // CR24 straps: EN16SA=1 (16-bit address qualification), EN48=1 (48 MHz
    // clock), ENKBC=1 (KBC enabled after reset, read-only strap), PNPCSV=0
    // (the PnP resources carry their legacy defaults).  CR26 HEFRAS=0: the
    // config window lives at 3F0h, as the Award POST uses it.
    global_[0x20] = 0x97;
    global_[0x21] = 0x73;
    global_[0x22] = 0xff;
    global_[0x23] = 0xfe;
    global_[0x24] = 0xa4;
    global_[0x26] = 0x00;

    // LDN 0 (FDC): active at 3F0h, IRQ6, DMA2, AT interface mode
    // (PNPCSV=0 defaults, spec 11.2).
    ldn_[0][0x30 - kLdnBase] = 0x01;
    ldn_[0][0x60 - kLdnBase] = 0x03;
    ldn_[0][0x61 - kLdnBase] = 0xf0;
    ldn_[0][0x70 - kLdnBase] = 0x06;
    ldn_[0][0x74 - kLdnBase] = 0x02;
    ldn_[0][0xf0 - kLdnBase] = 0x0e;
    ldn_[0][0xf2 - kLdnBase] = 0xff;

    // LDN 1 (parallel port): 378h, IRQ7, no DMA.
    ldn_[1][0x30 - kLdnBase] = 0x01;
    ldn_[1][0x60 - kLdnBase] = 0x03;
    ldn_[1][0x61 - kLdnBase] = 0x78;
    ldn_[1][0x70 - kLdnBase] = 0x07;
    ldn_[1][0x74 - kLdnBase] = 0x04;
    ldn_[1][0xf0 - kLdnBase] = 0x3f;

    // LDN 2 (UART A): 3F8h, IRQ4.  LDN 3 (UART B): 2F8h, IRQ3.
    ldn_[2][0x30 - kLdnBase] = 0x01;
    ldn_[2][0x60 - kLdnBase] = 0x03;
    ldn_[2][0x61 - kLdnBase] = 0xf8;
    ldn_[2][0x70 - kLdnBase] = 0x04;
    ldn_[3][0x30 - kLdnBase] = 0x01;
    ldn_[3][0x60 - kLdnBase] = 0x02;
    ldn_[3][0x61 - kLdnBase] = 0xf8;
    ldn_[3][0x70 - kLdnBase] = 0x03;

    // LDN 5 (KBC): 60h/64h, IRQ1 + IRQ12/M (PENKBC strap = 1, spec 11.6).
    ldn_[5][0x30 - kLdnBase] = 0x01;
    ldn_[5][0x60 - kLdnBase] = 0x00;
    ldn_[5][0x61 - kLdnBase] = 0x60;
    ldn_[5][0x62 - kLdnBase] = 0x00;
    ldn_[5][0x63 - kLdnBase] = 0x64;
    ldn_[5][0x70 - kLdnBase] = 0x01;
    ldn_[5][0x72 - kLdnBase] = 0x0c;
    ldn_[5][0xf0 - kLdnBase] = 0x83;

    // LDN 7/8/9 (GPIO) and A (ACPI): inactive, no resources (spec 11.7-11.10).
}

u8 W83977TF::cr_read(u8 /*index*/) const {
    // EFDR reads float high on the W83977TF-AW fitted to the reference
    // board: the reference Award POST programs the whole chip write-only and
    // its resource decisions branch on the read-back value (a 0x00 read of
    // LDN0 CR30 makes it declare the FDC absent and skip the floppy init,
    // which turns every boot into "DISK BOOT FAILURE").  The programmed
    // state stays observable through the decode accessors; the register
    // image itself is write-only here.
    return 0xff;
}

void W83977TF::cr_write(u8 index, u8 value) {
    if (lockreg()) return; // CR26 bit 5: configuration frozen until cold reset
    if (index < kLdnBase) {
        switch (index) {
        case 0x02: // SWRST: soft-resets the functions, not the configuration
            return;
        case 0x07: // LDN select: 0..A (4 and 6 are reserved stubs)
            if (value < kLdnCount) global_[0x07] = value;
            return;
        case 0x20: case 0x21: // read-only device ID / revision
            return;
        case 0x24:
            // PNPCSV (bit 0) only toggles when the new value is the
            // complement of the old one (spec 11.1 CR24).
            if ((value & 0x01) == (global_[0x24] & 0x01)) value &= u8(~0x01);
            global_[0x24] = value;
            notify();
            return;
        case 0x26: {
            global_[0x26] = value;
            // HEFRAS moves the EFER/EFIR/EFDR window between 3F0h and 370h.
            notify();
            return;
        }
        default:
            global_[index] = value;
            return;
        }
    }
    // PNPCSV (CR24 bit 0) = 0: the Compatible PnP resource registers carry
    // their hardwired defaults and ignore writes — this is how the reference
    // board is strapped, and the Award POST's device-clearing pass relies on
    // it (the pass deactivates LDN0 and still drives the FDC ports right
    // after, so on real silicon those writes never stuck).  PNPCSV = 1 makes
    // the resources programmable; the mode/media registers (CRF0+) stay
    // writable either way.
    const bool pnp_writable = (global_[0x24] & 0x01) != 0;
    if (!pnp_writable && index >= kLdnBase) {
        // Frozen resource registers (absolute indices): activate, I/O base,
        // IRQ and DMA select.
        const bool resource_register = index == 0x30 || (index >= 0x60 && index <= 0x63) ||
                                       index == 0x70 || index == 0x72 || index == 0x74;
        if (resource_register) return;
    }
    ldn_[std::size_t(global_[0x07] % kLdnCount)][index - kLdnBase] = value;
    // LDN0 resource and media bits drive the board decode of the FDC window.
    if (global_[0x07] == 0x00) notify();
}

u8 W83977TF::io_read8(u16 port) {
    const u16 base = config_base();
    if (!in_config_ || port != u16(base + 1)) return 0xff; // EFDR read only
    return cr_read(index_);
}

void W83977TF::io_write8(u16 port, u8 value) {
    const u16 base = config_base();
    if (port != base && port != u16(base + 1)) return;
    if (!in_config_) {
        if (port != base) return;
        // Entry: 87h twice at EFER (spec 8.1.1).
        if (value == 0x87) {
            if (++pending_87_ == 2) {
                in_config_ = true;
                pending_87_ = 0;
            }
        } else {
            pending_87_ = 0;
        }
        return;
    }
    if (port == base) {
        if (value == 0xaa) {
            in_config_ = false; // exit Extended Function mode
        } else {
            index_ = value;
        }
        return;
    }
    cr_write(index_, value);
}

bool W83977TF::fdc_active() const { return (ldn0()[0x30 - kLdnBase] & 0x01) != 0; }

u16 W83977TF::fdc_base() const {
    // CR60/CR61 hold the base high/low bytes (defaults 03h/F0h = 3F0h).
    return u16((ldn0()[0x60 - kLdnBase] << 8) | ldn0()[0x61 - kLdnBase]);
}

int W83977TF::fdc_irq() const { return ldn0()[0x70 - kLdnBase] & 0x0f; }

int W83977TF::fdc_dma() const { return ldn0()[0x74 - kLdnBase] & 0x07; }

u8 W83977TF::tape_drive_register() const {
    const u8 crf1 = ldn0()[0xf1 - kLdnBase];
    const u8 crf2 = ldn0()[0xf2 - kLdnBase];
    // Media ID1/0 (CRF1 5:4), drive type ID1/0 (CRF2 1:0 for drive A),
    // boot drive (CRF1 7:6), tape select (CRF1 1:0).
    return u8(((crf1 & 0x30) << 2) | ((crf2 & 0x03) << 4) |
              ((crf1 >> 4) & 0x0c) | (crf1 & 0x03));
}

bool W83977TF::fdc_write_disabled() const { return (ldn0()[0xf1 - kLdnBase] & 0x02) != 0; }

bool W83977TF::fdc_forced_write_protect() const { return (ldn0()[0xf1 - kLdnBase] & 0x01) != 0; }

bool W83977TF::kbc_active() const { return (ldn_[5][0x30 - kLdnBase] & 0x01) != 0; }

} // namespace oldbox
