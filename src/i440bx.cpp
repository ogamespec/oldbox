#include "chipset.hpp"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <sstream>

namespace oldbox {

namespace {

constexpr u32 kMb = 1024u * 1024u;
constexpr u32 kTomLimit = 0x40000000u;      // DRAM is selected only with A[31:30]=0
constexpr u32 kCompatLimit = 0x100000u;     // 1 MiB
constexpr u32 kHiSmramAlias = 0x100A0000u;  // 256 MiB + A0000h
constexpr u32 kHiSmramSize = 0x60000u;      // 384 KiB (A0000h-FFFFFh)
constexpr u32 kAliasBase = 0x10000000u;     // 256 MiB, boundary of the SMM aliases

u32 trailing_zeroes6(u8 value) {
    u32 n = 0;
    while (n < 6 && (value & 1u) == 0) {
        value = u8(value >> 1);
        ++n;
    }
    return n;
}

// The two AGP memory windows are 16-bit registers whose bits 15:4 carry
// A[31:20].  Bits 3:0 are reserved and read as zero.
u32 pci_window_base(u8 lo, u8 hi) { return (u32(lo) | (u32(hi) << 8)) & 0xfff0u; }

} // namespace

// ===========================================================================
// Device 0: register file
// ===========================================================================

I440BX::I440BX(Bus& bus, u32 memory_mb, bool agp_disabled, bool host_100mhz)
    : PciDevice(0x8086, 0x7190, 0x06, 0x00, 0x00, 0x02),
      bus_(bus), memory_mb_(memory_mb), agp_disabled_(agp_disabled), host_100mhz_(host_100mhz) {
    set_name("82443BX Host Bridge");
    init_registers();
    refresh_mappings();
}

I440BX::~I440BX() = default;

void I440BX::init_registers() {
    d_lck_ = false;
    svid_written_ = false;
    sid_written_ = false;
    pm2_ctl_ = 0;
    serr_level_ = false;
    gart_tlb_.fill({});

    // Preserve the strapped identity bytes programmed by PciDevice.
    const u8 vid0 = cfg_[0x00], vid1 = cfg_[0x01], did0 = cfg_[0x02], did1 = cfg_[0x03];
    const u8 rid = cfg_[0x08], bcc = cfg_[0x0b], subc = cfg_[0x0a];
    std::memset(cfg_, 0, sizeof cfg_);
    cfg_[0x00] = vid0; cfg_[0x01] = vid1; cfg_[0x02] = did0; cfg_[0x03] = did1;
    cfg_[0x08] = rid; cfg_[0x0a] = subc; cfg_[0x0b] = bcc;

    // Table 3-1 reset values.
    cfg_[0x04] = 0x06; cfg_[0x05] = 0x00;   // PCICMD = 0006h
    cfg_[0x06] = 0x10; cfg_[0x07] = 0x02;   // PCISTS  = 0210h (CLIST, DEVT=01)
    cfg_[0x0d] = 0x00;                      // MLT
    cfg_[0x0e] = 0x00;                      // HDR
    // APBASE at reset is 00000008h: bits 31:4 zero, bit 3 prefetchable = 1.
    cfg_[0x10] = cfg_[0x11] = cfg_[0x12] = cfg_[0x13] = 0x00;
    cfg_[0x2c] = cfg_[0x2d] = cfg_[0x2e] = cfg_[0x2f] = 0x00; // SVID/SID
    // NBXCFG: bit 13:12 = host/DRAM frequency strap (10b = 66 MHz, 00b =
    // 100 MHz), bit 2 = in-order queue depth strap (pulled up = 1).
    cfg_[0x50] = 0x00;
    cfg_[0x51] = u8(host_100mhz_ ? 0x00 : 0x10);
    cfg_[0x52] = 0x04; // IOQD = 1
    cfg_[0x53] = 0x00;
    cfg_[0x57] = 0x00; // DRAMC
    cfg_[0x58] = 0x03; // DRAMT
    for (int i = 0; i < 7; ++i) cfg_[0x59 + i] = 0x00; // PAM[6:0]

    // DRB[7:0]: populate rows to describe the fitted SDRAM.  The real chip
    // starts with 01h per row and BIOS programs the values from SPD; this
    // model has no SPD EEPROM behind the north bridge, so the board's
    // populated rows are the reset value (see specs/i440bx.md).
    const u32 units = std::max<u32>(1, (memory_mb_ + 7u) / 8u);
    const u32 rows = std::clamp<u32>(units, 1, 4);
    for (int i = 0; i < 8; ++i) {
        const u32 base = units / rows;
        cfg_[0x60 + i] = u8(std::min<u32>(units, (i < int(rows)) ? base * u32(i + 1) : units));
    }

    cfg_[0x68] = 0x00; // FDHC
    for (int i = 0x69; i <= 0x6e; ++i) cfg_[u8(i)] = 0x00; // MBSC
    cfg_[0x71] = 0x1f; // Intel reserved
    cfg_[0x72] = 0x02; // SMRAM: C_BASE_SEG = 010b
    cfg_[0x73] = 0x38; // ESMRAMC: SM_CACHE/SM_L1/SM_L2 forced 1
    cfg_[0x74] = cfg_[0x75] = 0x00; // RPS
    cfg_[0x76] = cfg_[0x77] = 0x00; // SDRAMC
    cfg_[0x78] = cfg_[0x79] = 0x00; // PGPOL
    cfg_[0x7a] = u8((agp_disabled_ ? 0x02 : 0x00)); // PMCR (AGP_DIS strap in bit 1)
    cfg_[0x7b] = 0x38; cfg_[0x7c] = 0x00; // SCRR = 0038h
    for (int i = 0x7d; i <= 0x7f; ++i) cfg_[u8(i)] = 0x00;
    for (int i = 0x80; i <= 0x83; ++i) cfg_[u8(i)] = 0x00; // EAP
    for (int i = 0x84; i <= 0x8f; ++i) cfg_[u8(i)] = 0x00;
    cfg_[0x90] = 0x80; // ERRCMD
    cfg_[0x91] = cfg_[0x92] = 0x00; // ERRSTS
    cfg_[0x93] = 0x00;
    cfg_[0x94] = 0x04; cfg_[0x95] = 0x61; cfg_[0x96] = 0x00; cfg_[0x97] = 0x00; // 00006104h
    cfg_[0x98] = 0x00; cfg_[0x99] = 0x05; cfg_[0x9a] = 0x00;                    // 0500h
    for (int i = 0x9b; i <= 0x9f; ++i) cfg_[u8(i)] = 0x00;
    // The AGP capability block is synthesized in config_read8(); only the
    // programmable AGPSTAT data-rate bits are stored.
    cfg_[0xa4] = 0x03;
    for (int i = 0xa8; i <= 0xab; ++i) cfg_[u8(i)] = 0x00; // AGPCMD
    for (int i = 0xac; i <= 0xaf; ++i) cfg_[u8(i)] = 0x00;
    for (int i = 0xb0; i <= 0xb3; ++i) cfg_[u8(i)] = 0x00; // AGPCTRL
    cfg_[0xb4] = 0x00; // APSIZE
    for (int i = 0xb5; i <= 0xb7; ++i) cfg_[u8(i)] = 0x00;
    for (int i = 0xb8; i <= 0xbb; ++i) cfg_[u8(i)] = 0x00; // ATTBASE
    for (int i = 0xbc; i <= 0xbf; ++i) cfg_[u8(i)] = 0x00;
    for (int i = 0xc0; i <= 0xc7; ++i) cfg_[u8(i)] = 0x00; // Intel reserved
    cfg_[0xc8] = 0x18; cfg_[0xc9] = 0x0c;
    for (int i = 0xca; i <= 0xcc; ++i) cfg_[u8(i)] = 0x00; // MBFS
    for (int i = 0xcd; i <= 0xcf; ++i) cfg_[u8(i)] = 0x00;
    for (int i = 0xd0; i <= 0xd7; ++i) cfg_[u8(i)] = 0x00; // BSPAD
    for (int i = 0xd8; i <= 0xdf; ++i) cfg_[u8(i)] = 0x00; // Intel reserved
    for (int i = 0xe0; i <= 0xef; ++i) cfg_[u8(i)] = 0x00; // DWTC/DRTC
    cfg_[0xf0] = cfg_[0xf1] = 0x00;                        // BUFFC
    cfg_[0xf2] = 0x00; cfg_[0xf3] = 0x00; cfg_[0xf4] = 0x00; cfg_[0xf5] = 0xf8;
    cfg_[0xf6] = 0x00; cfg_[0xf7] = 0x00; // Intel reserved 0000F800h
    cfg_[0xf8] = 0x20; cfg_[0xf9] = 0x0f; cfg_[0xfa] = 0x00; cfg_[0xfb] = 0x00; // 00000F20h
    cfg_[0xfc] = cfg_[0xfd] = cfg_[0xfe] = cfg_[0xff] = 0x00;
    shadow_.fill(0);
}

void I440BX::pci_reset() {
    if (serr_level_ && serr_cb_) serr_cb_(false);
    serr_level_ = false;
    init_registers();
    refresh_mappings();
}

void I440BX::on_config_master_abort() {
    cfg_[0x07] |= 0x20; // PCISTS.RMAS
}

bool I440BX::serr_gate() const {
    if ((cfg_[0x05] & 0x01) != 0) return true; // PCICMD.SERRE
    if (agp_bridge_ && agp_bridge_->config_space_enabled() &&
        (agp_bridge_->config_read8(0x05) & 0x01) != 0)
        return true; // PCICMD1.SERRE1
    return false;
}

void I440BX::assert_serr() {
    if (!serr_gate()) return;
    if ((cfg_[0x90] & 0x04) != 0) { // level mode
        if (!serr_level_) {
            serr_level_ = true;
            if (serr_cb_) serr_cb_(true);
        }
    } else if (serr_cb_) { // one PCI clock pulse
        serr_cb_(true);
        serr_cb_(false);
    }
}

void I440BX::refresh_serr_level() {
    if (!serr_level_) return;
    const u16 s = u16(cfg_[0x92]) << 8 | cfg_[0x91];
    const u8 cmd = cfg_[0x90];
    bool active = false;
    if ((s & 0x0001) && (cmd & 0x01)) active = true;
    if ((s & 0x0010) && (cmd & 0x02)) active = true;
    if ((s & 0x0100) && (cmd & 0x20)) active = true;
    if ((s & 0x0200) && (cmd & 0x40)) active = true;
    if ((s & 0x0400) && (cmd & 0x80)) active = true;
    if ((s & 0x1800) && (cmd & 0x08)) active = true;
    if (!serr_gate()) active = false;
    if (!active) {
        serr_level_ = false;
        if (serr_cb_) serr_cb_(false);
    }
}

void I440BX::refresh_serr() { refresh_serr_level(); }

void I440BX::set_errsts(u16 bits) {
    cfg_[0x91] |= u8(bits) & 0x1f;         // bits 7:0 (RO row fields preserved)
    cfg_[0x92] |= u8(bits >> 8) & 0x1f;    // bits 12:8
}

void I440BX::log_dram_ecc_error(bool multiple, u8 row, u32 addr) {
    const auto log_address = [this](u32 a) {
        // EAP[31:12] holds the 4 KiB block address; only bits 1:0 are flags.
        const u32 block = a & 0xfffff000u;
        cfg_[0x80] = u8(cfg_[0x80] & 0x03);
        cfg_[0x81] = u8(block >> 8);
        cfg_[0x82] = u8(block >> 16);
        cfg_[0x83] = u8(block >> 24);
    };
    if (multiple) {
        const u16 s = u16(cfg_[0x92]) << 8 | cfg_[0x91];
        if ((s & 0x0010) == 0)
            cfg_[0x91] = u8((cfg_[0x91] & ~0xe0u) | ((row & 0x07u) << 5)); // MBFRE
        set_errsts(0x0010);
        if ((cfg_[0x80] & 0x03) == 0) {
            log_address(addr);
            cfg_[0x80] |= 0x02; // MBE
        }
        if (cfg_[0x90] & 0x02) assert_serr();
    } else {
        const u16 s = u16(cfg_[0x92]) << 8 | cfg_[0x91];
        if ((s & 0x0001) == 0)
            cfg_[0x91] = u8((cfg_[0x91] & ~0x0eu) | ((row & 0x07u) << 1)); // SBFRE
        set_errsts(0x0001);
        if ((cfg_[0x80] & 0x03) == 0) {
            log_address(addr);
            cfg_[0x80] |= 0x01; // SBE
        }
        if (cfg_[0x90] & 0x01) assert_serr();
    }
}

void I440BX::log_aperture_error() {
    set_errsts(0x0100); // AIGATT
    if (cfg_[0x90] & 0x20) assert_serr();
}

void I440BX::log_agp_outside_aperture() {
    set_errsts(0x0400);
    if (cfg_[0x90] & 0x80) assert_serr();
}

void I440BX::log_invalid_agp_dram_read() {
    set_errsts(0x0200);
    if (cfg_[0x90] & 0x40) assert_serr();
}

void I440BX::log_thermal(bool read) {
    set_errsts(read ? 0x1000 : 0x0800);
    if (cfg_[0x90] & 0x08) assert_serr();
}

void I440BX::report_target_abort(AccessOrigin origin) {
    if (origin == AccessOrigin::agp && agp_bridge_)
        agp_bridge_->set_ssts_status(0x10); // RTAS1
    else
        cfg_[0x07] |= 0x10; // PCISTS.RTAS
    if (cfg_[0x90] & 0x10) assert_serr();
}

void I440BX::report_master_abort(AccessOrigin origin) {
    if (origin == AccessOrigin::agp && agp_bridge_)
        agp_bridge_->set_ssts_status(0x20); // RMAS1
    else
        cfg_[0x07] |= 0x20; // PCISTS.RMAS
}

void I440BX::report_parity_error(AccessOrigin origin) {
    if (origin == AccessOrigin::agp) {
        if (agp_bridge_) {
            agp_bridge_->set_ssts_status(0x80); // DPE1
            if (agp_bridge_->config_read8(0x3e) & 0x01) assert_serr();
        }
    } else {
        cfg_[0x07] |= 0x80; // PCISTS.DPE
        if (cfg_[0x04] & 0x40) assert_serr(); // PERRE
    }
}

void I440BX::log_extended_smram_error() {
    cfg_[0x73] |= 0x40; // ESMRAMC.E_SMERR
}

// ---------------------------------------------------------------------------
// Byte-level configuration access.  Every register is described in terms of
// readable bytes so 8-, 16- and 32-bit accesses compose naturally and W1C
// writes behave identically for any access width.
// ---------------------------------------------------------------------------

u8 I440BX::config_read8(u8 off) { return read_cfg8(off); }

u8 I440BX::read_cfg8(u8 off) const {
    switch (off) {
    case 0x02: return agp_disabled_ ? 0x92 : cfg_[0x02]; // DID = 7192h when AGP_DIS
    case 0x03: return cfg_[0x03];
    case 0x04: return u8((cfg_[0x04] & 0x40) | 0x06); // PERRE, BME+MAE hardwired
    case 0x05: return u8(cfg_[0x05] & 0x01);          // SERRE
    case 0x06: return agp_disabled_ ? 0x00 : 0x10;    // PCISTS.CLIST
    case 0x07: return u8((cfg_[0x07] & 0xf0) | 0x02); // DPE/SSE/RMAS/RTAS + DEVT
    case 0x0d: return u8(cfg_[0x0d] & 0xf8);          // MLT: bits 2:0 reserved
    case 0x0e: return 0x00;                           // HDR
    case 0x10: return 0x08;                           // APBASE bits 7:0
    case 0x11: return 0x00;                           // APBASE bits 15:8
    case 0x12: {                                      // APBASE bits 23:16
        const u8 apsize = u8(cfg_[0xb4] & 0x3f);
        return u8(cfg_[0x12] & ((apsize & 0x03) << 6));
    }
    case 0x13: {                                      // APBASE bits 31:24
        const u8 apsize = u8(cfg_[0xb4] & 0x3f);
        return u8((cfg_[0x13] & 0xf0) | (cfg_[0x13] & ((apsize >> 2) & 0x0f)));
    }
    case 0x34: return agp_disabled_ ? 0x00 : 0xa0; // CAPPTR
    case 0x57: return u8(cfg_[0x57] & 0x3f);       // DRAMC
    case 0x58: return u8(cfg_[0x58] & 0x03);       // DRAMT
    case 0x68: return u8(cfg_[0x68] & 0xc0);       // FDHC
    case 0x6e: return 0x00;                        // MBSC[47:40] reserved
    case 0x71: return 0x1f;                        // Intel reserved
    case 0x72:
        // D_LCK is set-only; enforce the derived state even if a stale value
        // was restored from a snapshot.
        return u8((cfg_[0x72] & 0x78) | 0x02 | (d_lck_ ? 0x10 : 0x00));
    case 0x73: return u8(cfg_[0x73] | 0x38);
    case 0x76: return cfg_[0x76];
    case 0x77: return u8(cfg_[0x77] & 0x03);
    case 0x78: return u8(cfg_[0x78] & 0x0f); // PGPOL: bit 4 Intel reserved
    case 0x7a: return cfg_[0x7a];
    case 0x7c: return u8(cfg_[0x7c] & 0x1f); // SCRR bits 15:13 reserved
    case 0xa0: return agp_disabled_ ? 0x00 : 0x02; // ACAPID
    case 0xa1: return 0x00;
    case 0xa2: return agp_disabled_ ? 0x00 : 0x10; // AGP major revision 1
    case 0xa3: return 0x00;
    case 0xa4: return agp_disabled_ ? 0x00 : u8(cfg_[0xa4] & 0x03); // AGPSTAT data rate
    case 0xa5: return agp_disabled_ ? 0x00 : 0x02; // side-band addressing supported
    case 0xa6: return 0x00;
    case 0xa7: return agp_disabled_ ? 0x00 : 0x1f; // max request queue depth
    case 0xa8: return u8(cfg_[0xa8] & 0x03);       // AGPCMD: SBA + AGP enable
    case 0xa9: return u8(cfg_[0xa9] & 0x03);       // AGPCMD: data rate
    case 0xaa: return 0x00;
    case 0xab: return 0x00;
    case 0xb0: return u8(cfg_[0xb0] & 0x80); // AGPCTRL: GTLB enable (bit 7)
    case 0xb1: return u8(cfg_[0xb1] & 0xa0); // AGPCTRL: AGPDCD (15), AGPRSE (13)
    case 0xb2: return 0x00;
    case 0xb3: return 0x00;
    case 0xb4: return u8(cfg_[0xb4] & 0x3f); // APSIZE
    case 0xca: return cfg_[0xca];
    case 0xcb: return cfg_[0xcb];
    case 0xcc: return u8(cfg_[0xcc] & 0x7f); // MBFS bit 23 reserved
    case 0xe5: case 0xe6: case 0xed: case 0xee: case 0xef:
        if (off == 0xe5 || off == 0xed) return u8(cfg_[off] & 0x3f);
        return 0x00;
    case 0xe7: return u8(cfg_[0xe7] & 0x80); // DWTC.TLOCK
    case 0xf0: return u8(cfg_[0xf0] & 0xc0); // BUFFC bits 9:8
    case 0xf1: return u8(cfg_[0xf1] & 0x03); // BUFFC bits 7:6 (bits 5:0 reserved)
    default:
        break;
    }
    if (off >= 0x59 && off <= 0x5f) return u8(cfg_[off] & 0x33); // PAM
    return cfg_[off];
}

u32 I440BX::register_dword(u8 off) const {
    return u32(read_cfg8(u8(off))) | (u32(read_cfg8(u8(off + 1))) << 8) |
           (u32(read_cfg8(u8(off + 2))) << 16) | (u32(read_cfg8(u8(off + 3))) << 24);
}

u16 I440BX::config_read16(u8 off) {
    return u16(read_cfg8(off)) | (u16(read_cfg8(u8(off + 1))) << 8);
}

u32 I440BX::config_read32(u8 off) { return register_dword(off); }

void I440BX::config_write16(u8 off, u16 value) {
    if (off == 0x2c && !svid_written_) {
        cfg_[0x2c] = u8(value); cfg_[0x2d] = u8(value >> 8);
        svid_written_ = true;
        return;
    }
    if (off == 0x2e && !sid_written_) {
        cfg_[0x2e] = u8(value); cfg_[0x2f] = u8(value >> 8);
        sid_written_ = true;
        return;
    }
    if (off == 0x06) { // PCISTS: byte 0 is read-only
        config_write8(0x07, u8(value >> 8));
        return;
    }
    config_write8(off, u8(value));
    config_write8(u8(off + 1), u8(value >> 8));
}

void I440BX::config_write32(u8 off, u32 value) {
    if (off == 0x2c) {
        config_write16(0x2c, u16(value));
        config_write16(0x2e, u16(value >> 16));
        return;
    }
    config_write16(off, u16(value));
    config_write16(u8(off + 2), u16(value >> 16));
}

void I440BX::write_register_byte(u8 off, u8 value) {
    if (off <= 0x03 || off == 0x08 || off == 0x0a || off == 0x0b || off == 0x0e || off == 0x34) return;

    switch (off) {
    case 0x04: cfg_[0x04] = u8(value & 0x40); refresh_serr_level(); return; // PERRE only
    case 0x05: cfg_[0x05] = u8(value & 0x01); refresh_serr_level(); return; // SERRE only
    case 0x06: return;
    case 0x07: cfg_[0x07] &= u8(~(value & 0xf0)); return; // W1C
    case 0x09: case 0x0c: case 0x0f: return;            // Reserved
    case 0x0d: cfg_[0x0d] = u8(value & 0xf8); return;
    case 0x10: case 0x11: case 0x12: case 0x13: {
        // APBASE: bits 31:28 always writable; bits 27:22 writable only where
        // the matching APSIZE bit is set; bits 21:4 read-only zero.
        const u32 shift = u32(off - 0x10) * 8u;
        u32 merged = (register_dword(0x10) & ~(0xffu << shift)) | (u32(value) << shift);
        const u32 writable = 0xf0000000u | ((u32(cfg_[0xb4]) & 0x3fu) << 22);
        merged &= writable;
        cfg_[0x10] = u8(merged); cfg_[0x11] = u8(merged >> 8);
        cfg_[0x12] = u8(merged >> 16); cfg_[0x13] = u8(merged >> 24);
        gart_tlb_.fill({});
        refresh_mappings();
        return;
    }
    case 0x2c: case 0x2d:
        if (svid_written_) return;
        cfg_[off] = value; svid_written_ = true; return;
    case 0x2e: case 0x2f:
        if (sid_written_) return;
        cfg_[off] = value; sid_written_ = true; return;
    case 0x50: case 0x51: case 0x52: case 0x53: {
        // NBXCFG: bit 14 is Intel reserved and bits 13:12, 2 are strap
        // read-only; everything else in the low half is R/W.
        u32 raw = u32(cfg_[0x50]) | (u32(cfg_[0x51]) << 8) | (u32(cfg_[0x52]) << 16) |
                  (u32(cfg_[0x53]) << 24);
        const u32 writable = 0xff078fe8u; // bits 31:24, 18:15, 11:7, 6, 5, 3
        const u32 shift = u32(off - 0x50) * 8u;
        raw = (raw & ~(0xffu << shift)) | (u32(value) << shift);
        raw &= writable;
        raw |= (host_100mhz_ ? 0x00000000u : 0x00001000u); // NBXCFG[13:12] strap
        raw |= 0x00000004u;                                // NBXCFG[2] IOQD strap
        cfg_[0x50] = u8(raw); cfg_[0x51] = u8(raw >> 8);
        cfg_[0x52] = u8(raw >> 16); cfg_[0x53] = u8(raw >> 24);
        gart_tlb_.fill({});
        refresh_mappings();
        return;
    }
    case 0x54: case 0x55: case 0x56: return;
    case 0x57: cfg_[0x57] = u8(value & 0x1f); return; // MMCONFIG bit 5 is strap RO
    case 0x58: cfg_[0x58] = u8(value & 0x03); return;
    case 0x68: cfg_[0x68] = u8(value & 0xc0); refresh_mappings(); return;
    case 0x6e: return;
    case 0x6f: case 0x70: return;
    case 0x71: return; // Intel reserved
    case 0x72: {
        if (d_lck_) return;
        const bool lock = (value & 0x10) != 0;
        u8 v = u8(value & 0x78); // D_LCK, D_OPEN, D_CLS, G_SMRAME
        if (lock) {
            v = u8(v & ~0x40); // setting D_LCK resets D_OPEN
            v |= 0x10;
        }
        cfg_[0x72] = u8(v | 0x02);
        d_lck_ = lock;
        refresh_mappings();
        return;
    }
    case 0x73: {
        if (d_lck_) return;
        u8 v = u8(cfg_[0x73] & 0x40);   // E_SMERR (W1C)
        if (value & 0x40) v = u8(v & ~0x40);
        v |= u8(value & 0x87);          // H_SMRAM_EN, TSEG_SZ, TSEG_EN
        v |= 0x38;                      // SM_CACHE/SM_L1/SM_L2 forced 1
        cfg_[0x73] = v;
        refresh_mappings();
        return;
    }
    case 0x74: case 0x75: case 0x76: case 0x77: case 0x78: case 0x79:
        // RPS/SDRAMC/PGPOL: written through their 16-bit masks below.
        break;
    case 0x7a: // PMCR: bits 3 (QSTART) and 1 (AGP_DIS) are strap read-only
        cfg_[0x7a] = u8((cfg_[0x7a] & 0x0a) | (value & 0xf5));
        return;
    case 0x7b: case 0x7c:
        break;
    case 0x80: cfg_[0x80] &= u8(~(value & 0x03)); return; // EAP flags W1C
    case 0x81: case 0x82: case 0x83: return;              // EAP address RO
    case 0x84: case 0x85: case 0x86: case 0x87: case 0x88: case 0x89:
    case 0x8a: case 0x8b: case 0x8c: case 0x8d: case 0x8e: case 0x8f:
        return;
    case 0x90: cfg_[0x90] = value; refresh_serr_level(); return; // ERRCMD
    case 0x91: cfg_[0x91] &= u8(~(value & 0x11)); refresh_serr_level(); return;
    case 0x92: cfg_[0x92] &= u8(~(value & 0x1f)); refresh_serr_level(); return;
    case 0x93: cfg_[0x93] = value; return;
    case 0x94: case 0x95: case 0x96: case 0x97:
    case 0x98: case 0x99: case 0x9a:
    case 0x9b: case 0x9c: case 0x9d: case 0x9e: case 0x9f:
        return; // Intel reserved
    case 0xa0: case 0xa1: case 0xa2: case 0xa3: return; // ACAPID RO
    case 0xa4: case 0xa5: case 0xa6: case 0xa7:
        // Only the two data-transfer-rate bits are programmable, and only
        // while the AGP interface is enabled.
        if (!agp_disabled_ && off == 0xa4) cfg_[0xa4] = u8(value & 0x03);
        return;
    case 0xa8: case 0xa9: case 0xaa: case 0xab:
        cfg_[off] = u8(value & ((off == 0xa8 || off == 0xa9) ? 0x03 : 0x00));
        return;
    case 0xac: case 0xad: case 0xae: case 0xaf: return;
    case 0xb0: cfg_[0xb0] = u8(value & 0x80); gart_tlb_.fill({}); return;
    case 0xb1: cfg_[0xb1] = u8(value & 0xa0); return;
    case 0xb2: case 0xb3: return;
    case 0xb4: {
        const u8 old = cfg_[0xb4];
        cfg_[0xb4] = u8(value & 0x3f);
        if (old != cfg_[0xb4]) {
            // Newly hardwired APBASE bits fall to zero.
            const u32 writable = 0xf0000000u | ((u32(cfg_[0xb4]) & 0x3fu) << 22);
            u32 raw = register_dword(0x10) & 0xfffffff8u & writable;
            cfg_[0x10] = u8(raw); cfg_[0x11] = u8(raw >> 8);
            cfg_[0x12] = u8(raw >> 16); cfg_[0x13] = u8(raw >> 24);
            gart_tlb_.fill({});
            refresh_mappings();
        }
        return;
    }
    case 0xb5: case 0xb6: case 0xb7: return;
    case 0xb8: case 0xb9: case 0xba: case 0xbb:
        cfg_[off] = value;
        gart_tlb_.fill({});
        return;
    case 0xbc: case 0xbd: case 0xbe: case 0xbf: return;
    case 0xc0: case 0xc1: case 0xc2: case 0xc3: case 0xc4: case 0xc5: case 0xc6: case 0xc7:
    case 0xc8: case 0xc9: return; // Intel reserved
    case 0xca: case 0xcb: case 0xcc:
        cfg_[off] = value;
        if (off == 0xcc) cfg_[0xcc] = u8(value & 0x7f);
        return;
    case 0xcd: case 0xce: case 0xcf: return;
    case 0xd0: case 0xd1: case 0xd2: case 0xd3:
    case 0xd4: case 0xd5: case 0xd6: case 0xd7:
        cfg_[off] = value; return; // BIOS scratch pad
    case 0xd8: case 0xd9: case 0xda: case 0xdb:
    case 0xdc: case 0xdd: case 0xde: case 0xdf:
        return; // Intel reserved
    case 0xe0: case 0xe1: case 0xe2: case 0xe3: case 0xe4:
    case 0xe8: case 0xe9: case 0xea: case 0xeb: case 0xec:
        if (cfg_[0xe7] & 0x80) return; // TLOCK
        cfg_[off] = value; return;
    case 0xe5:
        if (cfg_[0xe7] & 0x80) return;
        cfg_[0xe5] = u8(value & 0x3f); return;
    case 0xe6:
        if (cfg_[0xe7] & 0x80) return;
        return; // reserved
    case 0xe7:
        if (cfg_[0xe7] & 0x80) return;
        cfg_[0xe7] = u8(value & 0x80); return; // TLOCK
    case 0xed:
        if (cfg_[0xe7] & 0x80) return;
        cfg_[0xed] = u8(value & 0x3f); return;
    case 0xee: case 0xef:
        return; // DRTC bits 63:48 reserved
    case 0xf0: case 0xf1:
        break; // BUFFC/RPS-style 16-bit mask below
    case 0xf2: case 0xf3: case 0xf4: case 0xf5:
    case 0xf6: case 0xf7: case 0xf8: case 0xf9:
    case 0xfa: case 0xfb: case 0xfc: case 0xfd: case 0xfe: case 0xff:
        return; // Intel reserved
    default:
        break;
    }

    if (off >= 0x59 && off <= 0x5f) { cfg_[off] = u8(value & 0x33); return; }
    if (off >= 0x60 && off <= 0x67) {
        if (d_lck_ && off == 0x67) return; // DRB7 frozen by D_LCK
        cfg_[off] = value;
        return;
    }
    if (off >= 0x69 && off <= 0x6d) { cfg_[off] = value; return; }

    // 16-bit registers whose low byte reaches this path from a byte write.
    switch (off) {
    case 0x74: case 0x75: cfg_[off] = value; return; // RPS
    case 0x76: cfg_[off] = value; return;            // SDRAMC
    case 0x77: cfg_[off] = u8(value & 0x03); return;
    case 0x78: cfg_[0x78] = u8(value & 0x0f); return; // PGPOL
    case 0x79: cfg_[0x79] = value; return;
    case 0x7b: cfg_[0x7b] = value; return;            // SCRR
    case 0x7c: cfg_[0x7c] = u8(value & 0x1f); return;
    case 0xf0: cfg_[0xf0] = u8(value & 0xc0); return; // BUFFC
    case 0xf1: cfg_[0xf1] = u8(value & 0x03); return;
    default: break;
    }

    // Reserved device-specific space above 3Fh: ignore.
}

void I440BX::config_write8(u8 off, u8 value) {
    write_register_byte(off, value);
}

// ===========================================================================
// PM2_CTL (I/O 0022h)
// ===========================================================================

u8 I440BX::io_read8(u16 port) {
    if (port == 0x22 && (cfg_[0x7a] & 0x40) != 0) return u8(pm2_ctl_ & 0x01);
    return 0xff;
}

void I440BX::io_write8(u16 port, u8 value) {
    if (port == 0x22 && (cfg_[0x7a] & 0x40) != 0) pm2_ctl_ = u8(value & 0x01);
}

// ===========================================================================
// System address map
// ===========================================================================

u32 I440BX::top_of_memory() const {
    return std::min<u32>(u32(cfg_[0x67]) << 23, kTomLimit);
}

u32 I440BX::row_size_mb(int row) const {
    if (row < 0 || row > 7) return 0;
    const u8 hi = cfg_[0x60 + row];
    const u8 lo = row == 0 ? 0 : cfg_[0x60 + row - 1];
    return hi > lo ? u32(hi - lo) : 0;
}

int I440BX::dram_row(u32 addr) const {
    if ((addr & 0xc0000000u) != 0) return -1; // DRAM is selected only if A[31:30]=0
    const u32 top = top_of_memory();
    if (addr >= top) return -1;
    for (int row = 0; row < 8; ++row) {
        const u32 limit = u32(cfg_[0x60 + row]) << 23;
        if (addr < limit) return row;
    }
    return -1;
}

bool I440BX::dram_selected(u32 addr) const { return dram_row(addr) >= 0; }

u8 I440BX::pam_attributes(u32 addr) const {
    if (addr < 0xc0000u || addr > 0xfffffu) return 0x00;
    if (addr >= 0xf0000u) return u8((cfg_[0x59] >> 4) & 0x0f);
    int index;
    u8 reg;
    if (addr >= 0xe0000u) {
        index = int((addr - 0xe0000u) / 0x4000u); // 0..3
        reg = u8(0x5e + index / 2);
    } else {
        index = int((addr - 0xc0000u) / 0x4000u); // 0..7
        reg = u8(0x5a + index / 2);
    }
    const u8 v = cfg_[reg];
    return (index & 1) ? u8((v >> 4) & 0x0f) : u8(v & 0x0f);
}

u32 I440BX::tseg_size() const {
    return 0x20000u << ((cfg_[0x73] >> 1) & 0x03); // 128K << 0..3
}

bool I440BX::tseg_range(u32 addr, u32& start, u32& end) const {
    const u32 size = tseg_size();
    const u32 tom = top_of_memory();
    if (tom < size) return false;
    start = kAliasBase + (tom - size);
    end = kAliasBase + tom;
    return addr >= start && addr < end;
}

bool I440BX::hi_smram_range(u32 addr) const {
    return addr >= kHiSmramAlias && addr < kHiSmramAlias + kHiSmramSize;
}

bool I440BX::smram_visible(bool smm, bool code) const {
    if (!smram_global_enabled()) return false;
    // D_OPEN is a pre-lock initialization window and makes the SMM RAM
    // visible regardless of SMM mode (D_LCK forces D_OPEN back to 0).
    if (smram_open()) return true;
    if (!smm) return false;
    // D_CLS forwards data references to PCI while code still runs from DRAM.
    return code || !smram_closed();
}

u32 I440BX::aperture_size() const {
    // APSIZE[5:0] controls which APBASE[27:22] bits are writable; the lowest
    // hardwired zero decides the naturally aligned aperture size.
    return 4u * kMb << trailing_zeroes6(u8(cfg_[0xb4] & 0x3f));
}

u32 I440BX::aperture_base() const {
    const u32 raw = register_dword(0x10) & 0xfffff000u; // bits 21:4 are hardwired zero
    const u32 size = aperture_size();
    return raw & ~(size - 1u);
}

bool I440BX::in_aperture(u32 addr) const {
    const u32 base = aperture_base();
    const u32 size = aperture_size();
    return addr >= base && u64(addr) < u64(base) + size;
}

bool I440BX::translate_aperture(u32 addr, u32& dram_addr, bool& invalid_entry) {
    invalid_entry = false;
    if (!in_aperture(addr)) return false;
    const u32 index = (addr - aperture_base()) >> 12;
    for (const auto& entry : gart_tlb_) {
        if (entry.tag == index) {
            if (!entry.valid) {
                invalid_entry = true;
                return true;
            }
            dram_addr = entry.page | (addr & 0x0fffu);
            return true;
        }
    }
    const u32 table = register_dword(0xb8) & 0xfffff000u;
    const u64 entry_addr = u64(table) + u64(index) * 4u;
    if (entry_addr + 4u > 0x100000000ull) {
        invalid_entry = true;
        return true;
    }
    const u32 entry = bus_.read32_raw(u32(entry_addr));
    // Graphics Aperture Translation Table entry: bits 31:12 page frame,
    // bit 0 valid, bits 11:1 reserved.  See specs/i440bx.md.
    const bool valid = (entry & 1u) != 0;
    const u32 page = entry & 0xfffff000u;
    if (valid && (page >= top_of_memory() || u64(page) + 0x1000ull > u64(top_of_memory()))) {
        // A page outside populated DRAM is not a usable translation.
        GartTlbEntry& slot = gart_tlb_[index & 15u];
        slot = {index, 0, false};
        invalid_entry = true;
        return true;
    }
    GartTlbEntry& slot = gart_tlb_[index & 15u];
    slot = {index, page, valid};
    if (!valid) {
        invalid_entry = true;
        return true;
    }
    dram_addr = page | (addr & 0x0fffu);
    return true;
}

I440BX::MemoryDecode I440BX::decode_memory(u32 addr, AccessOrigin origin, AccessKind kind, bool write) {
    MemoryDecode d;
    d.address = addr;

    // --- compatibility area (0-1 MiB) -------------------------------------
    if (addr < kCompatLimit) {
        if (addr < 0x80000u) { // 0-512 KiB is always main DRAM
            d.target = MemoryTarget::dram;
            return d;
        }
        if (addr < 0xa0000u) { // 512-640 KiB: FDHC hole option
            const bool hole = ((cfg_[0x68] >> 6) == 0x01) && addr >= 0x80000u && addr < 0xa0000u;
            d.target = hole ? MemoryTarget::pci : MemoryTarget::dram;
            return d;
        }
        if (addr < 0xc0000u) { // A0000h-BFFFFh: compatible SMRAM or VGA
            if (smram_visible(smm_active(), kind == AccessKind::code)) {
                d.target = MemoryTarget::smram;
                return d;
            }
            const bool agp_vga = agp_bridge_ && agp_bridge_->vga_enabled() &&
                                 !(mda_present() && addr >= 0xb0000u && addr < 0xb8000u);
            d.target = agp_vga ? MemoryTarget::agp : MemoryTarget::pci;
            return d;
        }
        // C0000h-FFFFFh: PAM attributes.
        const u8 attr = pam_attributes(addr);
        const bool enabled = write ? (attr & 0x02) != 0 : (attr & 0x01) != 0;
        d.target = enabled ? MemoryTarget::dram : MemoryTarget::pci;
        return d;
    }

    const u32 tom = top_of_memory();

    // --- extended SMRAM aliases -------------------------------------------
    if (hi_smram_range(addr) && hi_smram_enabled() && smram_global_enabled()) {
        if (smram_visible(smm_active(), kind == AccessKind::code)) {
            d.target = MemoryTarget::smram;
            d.address = addr - kAliasBase; // 100A0000h -> A0000h
        } else {
            d.target = MemoryTarget::pci;
            d.address = 0;
        }
        return d;
    }
    if (tseg_enabled() && smram_global_enabled()) {
        u32 start = 0, end = 0;
        if (tseg_range(addr, start, end)) {
            if (smram_visible(smm_active(), kind == AccessKind::code)) {
                d.target = MemoryTarget::tseg;
                d.address = addr - kAliasBase; // alias -> TOM - TSEG
            } else {
                d.target = MemoryTarget::pci;
                d.address = 0;
            }
            return d;
        }
    }

    // --- reserved PCI sub-ranges ------------------------------------------
    // APIC configuration space (FEC00000h-FECFFFFFh, FEE00000h-FEEFFFFFh)
    // and the 2 MiB High BIOS alias at the top of the 4 GiB space are always
    // forwarded to PCI.
    if ((addr >= 0xfec00000u && addr < 0xfed00000u) ||
        (addr >= 0xfee00000u && addr < 0xff000000u) ||
        addr >= 0xffe00000u) {
        d.target = MemoryTarget::pci;
        return d;
    }

    // --- graphics aperture -------------------------------------------------
    if (aperture_global_enabled() && in_aperture(addr) &&
        (origin != AccessOrigin::pci || aperture_pci_enabled())) {
        u32 dram = addr;
        bool invalid = false;
        (void)translate_aperture(addr, dram, invalid);
        if (invalid) {
            d.target = MemoryTarget::none; // terminated, AIGATT logged by the window
            d.address = 0;
            d.valid_entry = false;
        } else {
            d.target = MemoryTarget::dram;
            d.address = dram;
            d.valid_entry = true;
        }
        return d;
    }

    // --- AGP memory windows (Device 1) ------------------------------------
    // The bridge positively decodes the non-prefetchable and prefetchable AGP
    // windows.  Per the decode rules, a PCI master may only *write* into the
    // non-prefetchable window (reads are not claimed), and an AGP master's
    // reads outside DRAM/the aperture are master-aborted by the initiator.
    if (agp_bridge_ && agp_bridge_->config_space_enabled() &&
        (agp_bridge_->in_memory_window(addr) || agp_bridge_->in_prefetchable_window(addr))) {
        const bool agp_protocol_read = origin == AccessOrigin::agp && !write;
        const bool pci_read = origin == AccessOrigin::pci && !write;
        if (!agp_protocol_read && !pci_read) {
            d.target = MemoryTarget::agp;
            return d;
        }
    }

    // --- main DRAM (1 MiB .. TOM) -----------------------------------------
    if (addr >= kCompatLimit && addr < tom) {
        // The top TSEG block is removed from normal DRAM when enabled; the
        // SMM handler reaches it through the 256 MiB alias above.
        if (tseg_enabled() && smram_global_enabled() && addr >= tom - tseg_size() && addr < tom) {
            d.target = MemoryTarget::pci;
            return d;
        }
        // FDHC 15-16 MiB hole.
        if (((cfg_[0x68] >> 6) == 0x02) && addr >= 0xf00000u && addr < 0x1000000u) {
            d.target = MemoryTarget::pci;
            return d;
        }
        d.target = MemoryTarget::dram;
        return d;
    }

    d.target = MemoryTarget::pci;
    return d;
}

I440BX::IoDecode I440BX::decode_io(u16 port) const {
    // Configuration mechanism #1 lives inside the host bridge; 0CF9h is the
    // PIIX4 reset-control register and is not claimed here.
    if (port == 0xcf8 || port == 0xcfc) return IoDecode::internal;
    if (port == 0x22 && (cfg_[0x7a] & 0x40) != 0) return IoDecode::internal;

    if (agp_bridge_ && agp_bridge_->config_space_enabled() && agp_bridge_->vga_enabled() &&
        agp_bridge_->in_vga_io_range(port)) {
        if (mda_present() && agp_bridge_->in_mda_io_range(port)) return IoDecode::pci;
        return IoDecode::agp;
    }
    if (agp_bridge_ && agp_bridge_->config_space_enabled() && agp_bridge_->in_io_window(port)) {
        // ISA_EN keeps the top 768 bytes of each 1 KiB block on PCI.
        if (agp_bridge_->isa_enabled() && (port & 0x03ffu) >= 0x0100u) return IoDecode::pci;
        return IoDecode::agp;
    }
    return IoDecode::pci;
}

// ===========================================================================
// Chipset-owned bus windows
// ===========================================================================

// A PCI hole carved out of DRAM.  Cycles that hit it are forwarded to PCI:
// in this machine nothing claims them, so reads return all ones and writes
// are dropped.
class PciHoleWindow final : public MemoryDevice {
public:
    u8 read8(u32) override { return 0xff; }
    void write8(u32, u8) override {}
    u16 read16(u32) override { return 0xffff; }
    void write16(u32, u16) override {}
    u32 read32(u32) override { return 0xffffffffu; }
    void write32(u32, u32) override {}
};

// Translates each access through the GART and forwards it to DRAM.  Invalid
// entries terminate the cycle (reads return all ones, writes are dropped) and
// set ERRSTS.AIGATT.
class ApertureWindow final : public MemoryDevice {
public:
    explicit ApertureWindow(I440BX& nb) : nb_(nb) {}
    u8 read8(u32 off) override {
        u32 dram = 0;
        bool invalid = false;
        if (!nb_.translate_aperture(nb_.aperture_base() + off, dram, invalid)) return 0xff;
        if (invalid) {
            nb_.log_aperture_error();
            return 0xff;
        }
        return nb_.bus_.read8_raw(dram);
    }
    void write8(u32 off, u8 value) override {
        u32 dram = 0;
        bool invalid = false;
        if (!nb_.translate_aperture(nb_.aperture_base() + off, dram, invalid)) return;
        if (invalid) {
            nb_.log_aperture_error();
            return;
        }
        nb_.bus_.write8_raw(dram, value);
    }
    u16 read16(u32 off) override {
        return u16(read8(off)) | (u16(read8(off + 1)) << 8);
    }
    void write16(u32 off, u16 value) override {
        write8(off, u8(value));
        write8(off + 1, u8(value >> 8));
    }
    u32 read32(u32 off) override {
        return u32(read16(off)) | (u32(read16(off + 2)) << 16);
    }
    void write32(u32 off, u32 value) override {
        write16(off, u16(value));
        write16(off + 2, u16(value >> 16));
    }
private:
    I440BX& nb_;
};

// HI-SMRAM (256M+A0000h-256M+FFFFFh) and the TSEG alias (256M+TOM-TSEG ..
// 256M+TOM) both remap to DRAM only while SMRAM decode is active.  Otherwise
// the cycle is forwarded to PCI (reads see 0xFF here) and E_SMRERR is logged
// for a non-SMM, non-D_OPEN access.
class SmramAliasWindow final : public MemoryDevice {
public:
    SmramAliasWindow(I440BX& nb, Bus& bus, u32 alias_base, u32 dram_base, u32 size)
        : nb_(nb), bus_(bus), alias_base_(alias_base), dram_base_(dram_base), size_(size) {}
    u8 read8(u32 off) override {
        if (nb_.smram_visible(nb_.smm_active(), bus_.code_fetch()))
            return bus_.ram_data()[dram_base_ + off];
        if (!nb_.smm_active() && !nb_.smram_open()) nb_.log_extended_smram_error();
        return 0xff;
    }
    void write8(u32 off, u8 value) override {
        if (nb_.smram_visible(nb_.smm_active(), bus_.code_fetch())) {
            bus_.ram_data()[dram_base_ + off] = value;
            return;
        }
        if (!nb_.smm_active() && !nb_.smram_open()) nb_.log_extended_smram_error();
    }
    u16 read16(u32 off) override { return u16(read8(off)) | (u16(read8(off + 1)) << 8); }
    void write16(u32 off, u16 value) override {
        write8(off, u8(value));
        write8(off + 1, u8(value >> 8));
    }
    u32 read32(u32 off) override { return u32(read16(off)) | (u32(read16(off + 2)) << 16); }
    void write32(u32 off, u32 value) override {
        write16(off, u16(value));
        write16(off + 2, u16(value >> 16));
    }
    [[nodiscard]] u32 alias_base() const { return alias_base_; }
    [[nodiscard]] u32 size() const { return size_; }
private:
    I440BX& nb_;
    Bus& bus_;
    u32 alias_base_;
    u32 dram_base_;
    u32 size_;
};

void I440BX::refresh_mappings() {
    const auto overlap = [this](u32 base, u32 size, const MemoryDevice* self) {
        const u64 end = u64(base) + size;
        for (const auto& r : bus_.regions()) {
            if (r.device == self) continue;
            const u64 rend = u64(r.base) + r.size;
            if (u64(base) < rend && u64(r.base) < end) return true;
        }
        return false;
    };
    const auto unmap = [this](std::unique_ptr<MemoryDevice>& dev, u32& base, u32& size) {
        if (!dev) return;
        bool present = false;
        for (const auto& r : bus_.regions())
            if (r.device == dev.get() && r.base == base && r.size == size) present = true;
        if (present) bus_.unmap_device(base, size, dev.get());
        dev.reset();
        base = 0;
        size = 0;
    };
    if (!pci_hole_) pci_hole_ = std::make_unique<PciHoleWindow>();
    const auto set_hole = [&](bool want, u32 base, u32 size, bool& mapped, u32& mapped_base,
                              u32& mapped_size) {
        if (mapped) {
            bus_.unmap_device(mapped_base, mapped_size, pci_hole_.get());
            mapped = false;
        }
        if (want) {
            bus_.map_mmio(base, size, pci_hole_.get(), "82443BX PCI hole");
            mapped = true;
            mapped_base = base;
            mapped_size = size;
        }
    };
    // FDHC fixed holes and the TSEG block removed from normal DRAM.  These
    // are overlays on the static RAM mapping; unmap_device() removes only the
    // overlay, never the underlying RAM region.
    const u8 hole_mode = u8((cfg_[0x68] >> 6) & 0x03);
    const u32 tom = top_of_memory();
    set_hole(hole_mode == 0x01, 0x00080000u, 0x00020000u, fdhc_low_mapped_,
             fdhc_low_base_, fdhc_low_size_);
    const bool high_hole = hole_mode == 0x02 && tom > 0x00f00000u;
    set_hole(high_hole, 0x00f00000u, 0x00100000u,
             fdhc_high_mapped_, fdhc_high_base_, fdhc_high_size_);
    const u32 tseg_byte_size = tseg_size();
    set_hole(!high_hole && smram_global_enabled() && tseg_enabled() && tom >= tseg_byte_size,
             tom - tseg_byte_size, tseg_byte_size, tseg_hole_mapped_, tseg_hole_base_,
             tseg_hole_size_);

    // Graphics aperture: only meaningful above Top of Memory and only while
    // NBXCFG.AGPGNT (bit 9) is set.
    {
        const u32 base = aperture_base();
        const u32 size = aperture_size();
        const bool want = aperture_global_enabled() && base != 0 && base >= top_of_memory() &&
                          u64(base) + size <= 0x100000000ull;
        if (want) {
            if (aperture_window_ && base == aperture_map_base_ && size == aperture_map_size_) {
                // Already mapped with the same geometry.
            } else {
                unmap(aperture_window_, aperture_map_base_, aperture_map_size_);
                if (!overlap(base, size, nullptr)) {
                    aperture_window_ = std::make_unique<ApertureWindow>(*this);
                    bus_.map_mmio(base, size, aperture_window_.get(), "AGP aperture");
                    aperture_map_base_ = base;
                    aperture_map_size_ = size;
                }
            }
        } else {
            unmap(aperture_window_, aperture_map_base_, aperture_map_size_);
        }
    }

    // HI-SMRAM.  The alias is above 256 MiB, so it cannot overlap the RAM
    // region of a machine with <= 256 MiB; larger configurations fall back to
    // the compatible A0000h window.
    {
        const bool want = smram_global_enabled() && hi_smram_enabled() &&
                          bus_.ram_size() <= kHiSmramAlias;
        if (want) {
            if (!hi_window_) {
                hi_window_ = std::make_unique<SmramAliasWindow>(*this, bus_, kHiSmramAlias, 0xa0000u,
                                                                kHiSmramSize);
                bus_.map_mmio(kHiSmramAlias, kHiSmramSize, hi_window_.get(), "HI-SMRAM alias");
                hi_map_base_ = kHiSmramAlias;
                hi_map_size_ = kHiSmramSize;
            }
        } else if (hi_window_) {
            unmap(hi_window_, hi_map_base_, hi_map_size_);
        }
    }

    // TSEG alias.  Normal accesses to [TOM-TSEG, TOM) are already forwarded
    // to PCI by decode_memory(); the alias at 256 MiB + (TOM-TSEG) is a real
    // bus window so SMM code can execute from it.
    {
        const u32 top = top_of_memory();
        const u32 size = tseg_size();
        const bool want = smram_global_enabled() && tseg_enabled() && top >= size &&
                          top <= bus_.ram_size() && u64(kAliasBase) + top <= 0x100000000ull;
        if (want) {
            const u32 alias = kAliasBase + (top - size);
            if (tseg_window_ && alias == tseg_map_base_ && size == tseg_map_size_) {
                // Already mapped.
            } else {
                unmap(tseg_window_, tseg_map_base_, tseg_map_size_);
                if (!overlap(alias, size, nullptr)) {
                    tseg_window_ = std::make_unique<SmramAliasWindow>(*this, bus_, alias, top - size, size);
                    bus_.map_mmio(alias, size, tseg_window_.get(), "TSEG SMM alias");
                    tseg_map_base_ = alias;
                    tseg_map_size_ = size;
                }
            }
        } else {
            unmap(tseg_window_, tseg_map_base_, tseg_map_size_);
        }
    }
}

std::string I440BX::describe() const {
    return std::format("Intel 82443BX ({} MiB SDRAM, TOM={} MiB, aperture {} MiB @ {:08x})",
                       memory_mb_, top_of_memory() / kMb, aperture_size() / kMb, aperture_base());
}

// ===========================================================================
// PamWindow: PAM-controlled C0000h-FFFFFh window
// ===========================================================================

u8 PamWindow::pam_bits(u32 addr) const { return nb_.pam_attributes(addr); }

u32 PamWindow::flash_offset(u32 addr) const {
    if (!rom_size_) return 0;
    // A 256 KiB flash covers the whole C0000-FFFFF window; C8000-DFFFF is
    // visible through PAM as well (SeaBIOS keeps code and data there).
    if (rom_size_ >= 0x40000u && addr >= 0xc0000u) return addr - 0xc0000u;
    if (addr >= 0xf0000u)
        return (rom_size_ >= 0x10000u ? rom_size_ - 0x10000u : 0) + (addr - 0xf0000u);
    if (addr >= 0xe0000u)
        return (rom_size_ >= 0x20000u ? rom_size_ - 0x20000u : 0) + (addr - 0xe0000u);
    return 0;
}

u8 PamWindow::rom_byte(u32 addr) const {
    // C0000-C7FFF (PAM1) serves the VGA option ROM before the system flash.
    if (addr < 0xc8000u) {
        if (vga_rom_ && vga_rom_size_ && (addr - kBase) < vga_rom_size_) return vga_rom_[addr - kBase];
        return 0xff; // nothing on the expansion bus
    }
    if (!rom_ || !rom_size_) return 0xff;
    const u32 off = flash_offset(addr);
    return flash_ ? flash_->read8(off) : rom_[off % rom_size_];
}

u8 PamWindow::read8(u32 offset) {
    const u32 addr = kBase + offset;
    if (addr < 0x100000u && (pam_bits(addr) & 0x01u)) return ram_[addr];
    // The 256 KiB flash is decoded by board logic across C8000-FFFFF, so the
    // E0000-EFFFF range always serves it here; the PIIX4's XBCS
    // LOWER_BIOS_EN bit gates only its own BIOSCS# path, which this board
    // does not route through (the Award boot block reads its main BIOS block
    // from E0000 long before it programs XBCS).
    return rom_byte(addr);
}

u16 PamWindow::read16(u32 offset) {
    return u16(read8(offset)) | (u16(read8(offset + 1)) << 8);
}

u32 PamWindow::read32(u32 offset) {
    return u32(read16(offset)) | (u32(read16(offset + 2)) << 16);
}

void PamWindow::write8(u32 offset, u8 value) {
    const u32 addr = kBase + offset;
    if (std::getenv("OLDBOX_PAM_TRACE"))
        std::fprintf(stderr, "PAM wr %05x = %02x pam=%02x\n", addr, value, pam_bits(addr));
    if (addr < 0x100000u && (pam_bits(addr) & 0x02u)) {
        ram_[addr] = value;
        return;
    }
    // PAM WE=0 forwards the write to the flash (this is how the boot block
    // and AWDFLASH program the chip through the low window).
    if (flash_ && addr >= 0xe0000u && addr < 0x100000u)
        flash_->write8(flash_offset(addr), value);
}

void PamWindow::write16(u32 offset, u16 value) {
    write8(offset, u8(value));
    write8(offset + 1, u8(value >> 8));
}

void PamWindow::write32(u32 offset, u32 value) {
    write16(offset, u16(value));
    write16(offset + 2, u16(value >> 16));
}

// ===========================================================================
// SmramWindow: compatible SMRAM at A0000h-BFFFFh
// ===========================================================================
// Word and doubleword accesses keep their width all the way to the VGA side:
// the S3 runs one engine cycle per command-register write, so a word write
// that arrives as two bytes executes half-loaded commands (the Windows 9x
// MMIO overlay at A0000h + register offset drew nothing that way), and its
// indexed read register advances on every byte read.  Only an access that
// would run past the end of the window falls back to the byte path.

bool SmramWindow::dram_visible() const {
    return nb_.smram_visible(smm_ ? smm_() : nb_.smm_active(), bus_.code_fetch());
}

u8 SmramWindow::read8(u32 offset) {
    if (dram_visible()) return bus_.ram_data()[kBase + offset];
    return vga_->read8(offset);
}

void SmramWindow::write8(u32 offset, u8 value) {
    if (dram_visible()) {
        bus_.ram_data()[kBase + offset] = value;
        return;
    }
    vga_->write8(offset, value);
}

u16 SmramWindow::read16(u32 offset) {
    if (offset + 2 > kSize) return u16(read8(offset)) | (u16(read8(offset + 1)) << 8);
    if (dram_visible()) return le16(bus_.ram_data() + kBase + offset);
    return vga_->read16(offset);
}

void SmramWindow::write16(u32 offset, u16 value) {
    if (offset + 2 > kSize) {
        write8(offset, u8(value));
        write8(offset + 1, u8(value >> 8));
        return;
    }
    if (dram_visible()) {
        put_le16(bus_.ram_data() + kBase + offset, value);
        return;
    }
    vga_->write16(offset, value);
}

u32 SmramWindow::read32(u32 offset) {
    if (offset + 4 > kSize) return u32(read16(offset)) | (u32(read16(offset + 2)) << 16);
    if (dram_visible()) return le32(bus_.ram_data() + kBase + offset);
    return vga_->read32(offset);
}

void SmramWindow::write32(u32 offset, u32 value) {
    if (offset + 4 > kSize) {
        write16(offset, u16(value));
        write16(offset + 2, u16(value >> 16));
        return;
    }
    if (dram_visible()) {
        put_le32(bus_.ram_data() + kBase + offset, value);
        return;
    }
    vga_->write32(offset, value);
}

// ===========================================================================
// AgpBridge: Device 1, the virtual PCI-to-PCI bridge
// ===========================================================================

AgpBridge::AgpBridge(Bus& bus, I440BX* northbridge)
    : PciDevice(0x8086, 0x7191, 0x06, 0x04, 0x00, 0x02), bus_(bus), northbridge_(northbridge) {
    set_name("82443BX AGP Bridge");
    for (int i = 0; i < 256; ++i) cfg_[i] = 0;
    cfg_[0x00] = 0x86; cfg_[0x01] = 0x80; // VID
    cfg_[0x02] = 0x91; cfg_[0x03] = 0x71; // DID
    cfg_[0x08] = 0x02;                    // RID (B-1)
    cfg_[0x0a] = 0x04;                    // SUBC: PCI-to-PCI bridge
    cfg_[0x0b] = 0x06;                    // BCC: bridge
    cfg_[0x0e] = 0x01;                    // HDR1
    cfg_[0x06] = 0x20; cfg_[0x07] = 0x02; // PCISTS1 = 0220h
    cfg_[0x1c] = 0xf0;                    // IOBASE = F0h (base > limit: empty)
    cfg_[0x1e] = 0xa0; cfg_[0x1f] = 0x02; // SSTS = 02A0h
    cfg_[0x20] = 0xf0; cfg_[0x21] = 0xff; // MBASE = FFF0h
    cfg_[0x24] = 0xf0; cfg_[0x25] = 0xff; // PMBASE = FFF0h
    cfg_[0x3e] = 0x80;                    // BCTRL: 66 MHz capable hardwired 1
}

bool AgpBridge::config_space_enabled() const {
    return !(northbridge_ && northbridge_->agp_disabled());
}

u8 AgpBridge::config_read8(u8 off) {
    if (!config_space_enabled()) return 0xff;
    switch (off) {
    case 0x00: case 0x01: case 0x02: case 0x03: return cfg_[off]; // VID/DID RO
    case 0x04: return u8(cfg_[0x04] & 0x1f);
    case 0x05: return u8(cfg_[0x05] & 0x01);
    case 0x06: return 0x20; // 66 MHz capable
    case 0x07: return 0x02; // DEVT1 = 01
    case 0x08: case 0x0a: case 0x0b: return cfg_[off];
    case 0x0d: return u8(cfg_[0x0d] & 0xf8);
    case 0x0e: return 0x01;
    case 0x18: return 0x00; // PBUSN hardwired 0
    case 0x1c: case 0x1d: return u8(cfg_[off] & 0xf0);
    case 0x1e: return 0xa0; // FB2B + 66 MHz
    case 0x1f: return u8((cfg_[0x1f] & 0xf0) | 0x02);
    case 0x20: return u8(cfg_[0x20] & 0xf0);
    case 0x21: return cfg_[0x21];
    case 0x22: return u8(cfg_[0x22] & 0xf0);
    case 0x23: return cfg_[0x23];
    case 0x24: return u8(cfg_[0x24] & 0xf0);
    case 0x25: return cfg_[0x25];
    case 0x26: return u8(cfg_[0x26] & 0xf0);
    case 0x27: return cfg_[0x27];
    case 0x3e: return u8((cfg_[0x3e] & 0x0d) | 0x80);
    default: return cfg_[off];
    }
}

u16 AgpBridge::config_read16(u8 off) {
    return u16(config_read8(off)) | (u16(config_read8(u8(off + 1))) << 8);
}

u32 AgpBridge::config_read32(u8 off) {
    return u32(config_read8(off)) | (u32(config_read8(u8(off + 1))) << 8) |
           (u32(config_read8(u8(off + 2))) << 16) | (u32(config_read8(u8(off + 3))) << 24);
}

void AgpBridge::config_write8(u8 off, u8 value) {
    if (!config_space_enabled()) return;
    switch (off) {
    case 0x00: case 0x01: case 0x02: case 0x03:
    case 0x08: case 0x0a: case 0x0b: case 0x0e: case 0x18:
        return; // RO
    case 0x04: cfg_[0x04] = u8(value & 0x1f); return;
    case 0x05:
        cfg_[0x05] = u8(value & 0x01);
        if (northbridge_) northbridge_->refresh_serr();
        return;
    case 0x06: case 0x07: return; // status bits hardwired
    case 0x0d: cfg_[0x0d] = u8(value & 0xf8); return;
    case 0x19: case 0x1a: cfg_[off] = value; return;
    case 0x1b: cfg_[0x1b] = u8(value & 0xf8); return;
    case 0x1c: case 0x1d: cfg_[off] = u8(value & 0xf0); return;
    case 0x1e: return;
    case 0x1f: cfg_[0x1f] = u8((cfg_[0x1f] & 0x02) | (cfg_[0x1f] & ~(value & 0xf0))); return;
    case 0x20: case 0x22: case 0x24: case 0x26:
        cfg_[off] = u8(value & 0xf0); return;
    case 0x21: case 0x23: case 0x25: case 0x27:
        cfg_[off] = value; return;
    case 0x3e: cfg_[0x3e] = u8((value & 0x0d) | 0x80); return;
    default:
        // Reserved device-specific space: writes are ignored.
        return;
    }
}

void AgpBridge::config_write16(u8 off, u16 value) {
    config_write8(off, u8(value));
    config_write8(u8(off + 1), u8(value >> 8));
}

void AgpBridge::config_write32(u8 off, u32 value) {
    config_write16(off, u16(value));
    config_write16(u8(off + 2), u16(value >> 16));
}

void AgpBridge::on_config_master_abort() {
    if (northbridge_) northbridge_->report_master_abort(I440BX::AccessOrigin::agp);
}

bool AgpBridge::in_io_window(u16 port) const {
    const u16 base = u16((cfg_[0x1c] & 0xf0) << 8);
    const u16 limit = u16(((cfg_[0x1d] & 0xf0) << 8) | 0x0fff);
    return base <= limit && port >= base && port <= limit;
}

bool AgpBridge::in_memory_window(u32 addr) const {
    const u32 base = pci_window_base(cfg_[0x20], cfg_[0x21]) << 16;
    const u32 limit = (pci_window_base(cfg_[0x22], cfg_[0x23]) << 16) | 0x000fffffu;
    return base <= limit && addr >= base && addr <= limit;
}

bool AgpBridge::in_prefetchable_window(u32 addr) const {
    const u32 base = pci_window_base(cfg_[0x24], cfg_[0x25]) << 16;
    const u32 limit = (pci_window_base(cfg_[0x26], cfg_[0x27]) << 16) | 0x000fffffu;
    return base <= limit && addr >= base && addr <= limit;
}

bool AgpBridge::in_vga_io_range(u16 port) const {
    const u16 a = u16(port & 0x03ffu);
    return (a >= 0x03b0u && a <= 0x03bbu) || (a >= 0x03c0u && a <= 0x03dfu);
}

bool AgpBridge::in_mda_io_range(u16 port) const {
    const u16 a = u16(port & 0x03ffu);
    return a == 0x03b4u || a == 0x03b5u || a == 0x03b8u || a == 0x03b9u ||
           a == 0x03bau || a == 0x03bfu;
}

} // namespace oldbox
