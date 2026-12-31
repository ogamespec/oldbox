// Intel 82371AB (PIIX4) IDE controller function: the chip half of the IDE
// subsystem.  Written from the PIIX4 datasheet (82371AB, sections 5.1/9.x);
// the drives themselves are AtaDevice models on the cable (ata_device.cpp).
#include "piix_ide.hpp"
#include "perf.hpp"
#include <algorithm>
#include <format>
#include <sstream>

namespace oldbox {

namespace {
constexpr u16 kPrimaryCmd  = 0x1F0;
constexpr u16 kPrimaryCtrl = 0x3F6;
constexpr u16 kSecondaryCmd = 0x170;
constexpr u16 kSecondaryCtrl = 0x376;
} // namespace

// ---------------------------------------------------------------------------
// Construction / PCI configuration
// ---------------------------------------------------------------------------

PiixIde::PiixIde(Bus& bus, IrqFn irq, u32 sched_mhz)
    : PciDevice(0x8086, 0x7111, 0x01, 0x01, 0x80, 0x01),
      bus_(bus), irq_(std::move(irq)), cd_clock_hz_(u64(sched_mhz) * 1'000'000ull) {
    set_name("PIIX4 IDE");
    // Per the 82371AB datasheet (order 290552-001, section 5.1) the IDE
    // function exposes exactly one base address register: BMIA, the 16-byte
    // bus-master IDE interface at offsets 20h-23h.  There are no channel
    // BARs: in the PIIX4 the command and control blocks are hardwired to the
    // ISA compatibility ranges (1F0h/3F6h, 170h/376h) and are not reported
    // as PCI resources.  Fictional relocatable channel BARs make the PCI
    // arbiter treat e.g. 3F4h-3F7h as a movable PCI window, which collides
    // with the 82077AA floppy range; Windows 95 then fails the resource
    // assignment for the whole function and esdi_506.pdr (both channels)
    // aborts init ("Init Failure esdi_506.pdr" in BOOTLOG.TXT), leaving no
    // protected-mode IDE and no CDFS CD-ROM drive letter.
    set_bar(4, 16, true);

    cfg_[6] = 0x80;  // medium DEVSEL timing + fast back-to-back
    cfg_[7] = 0x02;
    cfg_[0x0d] = 0x40; // master latency timer
    cfg_[0x3d] = 0x01; // interrupt pin A
    cfg_[0x3c] = 14;
    interrupt_pin_ = 1;
    interrupt_line_ = 14;

    channels_[0].io_base = kPrimaryCmd;
    channels_[0].ctrl_base = kPrimaryCtrl;
    channels_[0].irq = 14;
    channels_[1].io_base = kSecondaryCmd;
    channels_[1].ctrl_base = kSecondaryCtrl;
    channels_[1].irq = 15;

    for (int ci = 0; ci < 2; ++ci) {
        Channel& ch = channels_[ci];
        for (int du = 0; du < 2; ++du) {
            AtaDevice& d = ch.drives[du];
            // The peer is the other device on the same cable: EXECUTE
            // DEVICE DIAGNOSTIC ends with the diagnostic code in the Error
            // register of both devices.
            d.set_peer(&ch.drives[du ^ 1]);
            d.set_unit(du);
            d.set_clock_hz(cd_clock_hz_);
            d.set_intrq_listener([this, ci]() { on_device_intrq(channels_[ci]); });
        }
    }

    // The legacy ports are decoded in compatibility mode regardless of the
    // PCI I/O enable bit; this is what a PC BIOS expects before enumeration.
    bus_.map_io(kPrimaryCmd, 8, this, "PIIX4 IDE");
    bus_.map_io(kPrimaryCtrl, 1, this, "PIIX4 IDE ctrl");
    bus_.map_io(kSecondaryCmd, 8, this, "PIIX4 IDE");
    bus_.map_io(kSecondaryCtrl, 1, this, "PIIX4 IDE ctrl");

    reset();
}

PiixIde::~PiixIde() {
    // The devices flush their own dirty images and close their host files
    // in their destructors.
}

// ---------------------------------------------------------------------------
// PCI configuration space
// ---------------------------------------------------------------------------

u8 PiixIde::config_read8(u8 off) {
    switch (off) {
    case 0x10: case 0x11: case 0x12: case 0x13:
    case 0x14: case 0x15: case 0x16: case 0x17:
    case 0x18: case 0x19: case 0x1a: case 0x1b:
    case 0x1c: case 0x1d: case 0x1e: case 0x1f:
        // No channel BARs exist on the PIIX4 IDE function (82371AB section
        // 5.1); the header is hardwired to zero between HEDT (0Eh) and BMIA
        // (20h).  Writes to this window are also ignored.
        return 0;
    case 0x04: return u8(cfg_[0x04] & 0x05u); // IOSE + BME only
    case 0x05: return 0;
    case 0x06: return 0x80; // FBC = 1
    case 0x07: return 0x02; // DEVT = 01
    case 0x40: return u8(idetim_[0]);
    case 0x41: return u8(idetim_[0] >> 8);
    case 0x42: return u8(idetim_[1]);
    case 0x43: return u8(idetim_[1] >> 8);
    case 0x44: return sidetim_;
    case 0x48: return udma_ctl_;
    case 0x4a: return u8(udmatim_);
    case 0x4b: return u8(udmatim_ >> 8);
    default: return PciDevice::config_read8(off);
    }
}

u16 PiixIde::config_read16(u8 off) {
    switch (off) {
    case 0x04: return u16(cfg_[0x04] & 0x05u);
    case 0x06: return 0x0280;
    case 0x40: return idetim_[0];
    case 0x42: return idetim_[1];
    case 0x44: return u16(sidetim_);
    case 0x4a: return u16(udmatim_ & 0x3fffu);
    default: return PciDevice::config_read16(off);
    }
}

u32 PiixIde::config_read32(u8 off) {
    switch (off) {
    case 0x04: return u32(cfg_[0x04] & 0x05u);
    case 0x06: return 0x0280;
    case 0x40: return u32(idetim_[0]) | (u32(idetim_[1]) << 16);
    case 0x44: return u32(sidetim_) | (u32(cfg_[0x45]) << 8) |
                      (u32(cfg_[0x46]) << 16) | (u32(cfg_[0x47]) << 24);
    case 0x48: return u32(udma_ctl_) | (u32(udmatim_ & 0x3fffu) << 16);
    default: return PciDevice::config_read32(off);
    }
}

void PiixIde::config_write8(u8 off, u8 value) {
    if (off >= 0x10 && off <= 0x1f) return; // no channel BARs (see config_read8)
    switch (off) {
    case 0x04:
        cfg_[0x04] = u8(value & 0x05u);
        break;
    case 0x05: return;
    case 0x06: return;
    case 0x07: return; // PCISTS W1C bits are handled by the generic path
    case 0x40: idetim_[0] = u16((idetim_[0] & 0xff00u) | value); return;
    case 0x41: idetim_[0] = u16((idetim_[0] & 0x00ffu) | (u16(value) << 8)); return;
    case 0x42: idetim_[1] = u16((idetim_[1] & 0xff00u) | value); return;
    case 0x43: idetim_[1] = u16((idetim_[1] & 0x00ffu) | (u16(value) << 8)); return;
    case 0x44: sidetim_ = value; return;
    case 0x48: udma_ctl_ = u8(value & 0x0fu); return;
    case 0x4a: udmatim_ = u16(((udmatim_ & 0xff00u) | value) & 0x3fffu); return;
    case 0x4b: udmatim_ = u16((((udmatim_ & 0x00ffu) | (u16(value) << 8))) & 0x3fffu); return;
    default:
        PciDevice::config_write8(off, value);
        break;
    }
    if ((off & 0xfcu) == 0x04) {
        const bool enabled = (cfg_[4] & 0x01) != 0;
        if (enabled != io_enabled_) {
            io_enabled_ = enabled;
            remap_bars();
        }
    }
}

void PiixIde::config_write16(u8 off, u16 value) {
    if (off >= 0x10 && off <= 0x1f) return; // no channel BARs (see config_read8)
    if (off == 0x04) value &= 0x0005;
    if (off >= 0x40 && off <= 0x4b) {
        config_write8(off, u8(value));
        config_write8(u8(off + 1), u8(value >> 8));
        return;
    }
    PciDevice::config_write16(off, value);
    if ((off & 0xfcu) == 0x04) {
        const bool enabled = (cfg_[4] & 0x01) != 0;
        if (enabled != io_enabled_) {
            io_enabled_ = enabled;
            remap_bars();
        }
    }
}

void PiixIde::config_write32(u8 off, u32 value) {
    if ((off & 0xfcu) >= 0x10 && (off & 0xfcu) <= 0x1c) return; // no channel BARs
    if ((off & 0xfcu) == 0x04) {
        value = (value & 0x00000005u) | (config_read32(0x04) & 0xFFFF0000u);
    }
    if (off >= 0x40 && off <= 0x4b) {
        for (int i = 0; i < 4; ++i) config_write8(u8(off + i), u8(value >> (8 * i)));
        return;
    }
    PciDevice::config_write32(off, value);
    if ((off & 0xfcu) == 0x04) {
        const bool enabled = (cfg_[4] & 0x01) != 0;
        if (enabled != io_enabled_) {
            io_enabled_ = enabled;
            remap_bars();
        }
    }
}

void PiixIde::unmap_bar(int idx) {
    if (mapped_bar_[idx] && mapped_size_[idx]) {
        bus_.unmap_io(mapped_bar_[idx], mapped_size_[idx]);
    }
    mapped_bar_[idx] = 0;
    mapped_size_[idx] = 0;
}

void PiixIde::map_bar(int idx) {
    if (idx != 4) return; // only the bus-master interface (BMIA) is a real BAR
    unmap_bar(idx);
    if (!io_enabled_) return;
    const u16 addr = u16(bars_[4] & ~3u);
    if (addr == 0) return;
    bus_.map_io(addr, 16, this, "PIIX4 IDE bus master");
    mapped_bar_[idx] = addr;
    mapped_size_[idx] = 16;
}

void PiixIde::remap_bars() {
    map_bar(4);
}

void PiixIde::on_bar_written(u8 index, u32 /*value*/, u32 /*size*/) {
    if (index == 4) map_bar(index);
}

// ---------------------------------------------------------------------------
// Reset
// ---------------------------------------------------------------------------

void PiixIde::reset_channel(Channel& ch) {
    ch.selected = 0;
    ch.control = 0;
    ch.irq_reason = 0;
    ch.bm_command = 0;
    ch.bm_status = 0;
    ch.bm_dtp = 0;
    ch.dma = DmaBurst{};
    for (AtaDevice& d : ch.drives) {
        d.reset_registers();
        d.clear_intrq(false);
    }
    update_channel_irq(ch);
}

void PiixIde::reset() {
    for (Channel& ch : channels_) reset_channel(ch);
    tick_acc_ = 0;
}

// ---------------------------------------------------------------------------
// Clocks
// ---------------------------------------------------------------------------

void PiixIde::tick(u64 cpu_cycles) {
    tick_acc_ += cpu_cycles;
    for (Channel& ch : channels_) {
        for (AtaDevice& d : ch.drives) d.tick(tick_acc_);
    }
    for (Channel& ch : channels_) run_dma_engine(ch, cpu_cycles);
    if (channels_[1].drives[0].audio_playing()) {
        if (cd_cycle_source_) sync_cd_clock();
        else channels_[1].drives[0].advance_cd_audio(cpu_cycles);
    }
    for (Channel& ch : channels_) update_channel_irq(ch);
}

void PiixIde::set_cd_cycle_source(std::function<u64()> source) {
    cd_cycle_source_ = source;
    channels_[1].drives[0].set_cd_cycle_source(source);
}

void PiixIde::set_sched_mhz(u32 mhz) {
    const u64 new_hz = u64(mhz ? mhz : 1) * 1'000'000ull;
    if (new_hz == cd_clock_hz_) return;
    if (cd_cycle_source_) sync_cd_clock();
    for (Channel& ch : channels_) {
        for (AtaDevice& drive : ch.drives) {
            drive.rescale_cd_clock(new_hz, cd_clock_hz_);
            drive.set_clock_hz(new_hz);
        }
    }
    cd_clock_hz_ = new_hz;
}

void PiixIde::rebase_cd_clock() {
    channels_[1].drives[0].rebase_cd_source();
}

void PiixIde::sync_cd_clock() {
    channels_[1].drives[0].sync_cd_audio();
}

// ---------------------------------------------------------------------------
// Channel decode / interrupts
// ---------------------------------------------------------------------------

PiixIde::Channel* PiixIde::channel_for_port(u16 port, u16& reg, int& drive, bool& control) {
    control = false;
    // The PIIX4 IDE command and control blocks are hardwired to the ISA
    // compatibility ranges (82371AB section 5.1); there are no relocatable
    // channel BARs to dispatch on.
    for (int i = 0; i < 2; ++i) {
        const u16 cb = (i == 0) ? kPrimaryCmd : kSecondaryCmd;
        const u16 ctl = (i == 0) ? kPrimaryCtrl : kSecondaryCtrl;
        if (port >= cb && port < u16(cb + 8)) {
            reg = u16(port - cb);
            drive = channels_[i].selected;
            return &channels_[i];
        }
        if (port == ctl) {
            reg = 0;
            control = true;
            drive = channels_[i].selected;
            return &channels_[i];
        }
    }
    return nullptr;
}

void PiixIde::on_device_intrq(Channel& ch) {
    // Bus-master IDE status (BMIS) bit 2 follows the device request, and the
    // channel line re-evaluates from the INTRQ levels.
    if (ch.drives[0].intrq_pending() || ch.drives[1].intrq_pending()) ch.bm_status |= 0x04;
    else ch.bm_status &= u8(~0x04);
    update_channel_irq(ch);
}

void PiixIde::update_channel_irq(Channel& ch) {
    const bool level = ch.drives[0].intrq_level(tick_acc_) || ch.drives[1].intrq_level(tick_acc_);
    if (level == ch.irq_asserted) return;
    ch.irq_asserted = level;
    if (irq_) irq_(ch.irq, level);
}

bool PiixIde::irq_pending(int ch) const {
    if (ch < 0 || ch > 1) return false;
    return channels_[ch].drives[0].intrq_pending() || channels_[ch].drives[1].intrq_pending();
}

bool PiixIde::irq_asserted(int ch) const {
    if (ch < 0 || ch > 1) return false;
    return channels_[ch].irq_asserted;
}

// ---------------------------------------------------------------------------
// I/O: task-file and bus-master cycles
// ---------------------------------------------------------------------------

u8 PiixIde::io_read8(u16 port) {
    if (io_enabled_ && mapped_bar_[4] &&
        port >= mapped_bar_[4] && port < u16(mapped_bar_[4] + 16)) {
        return bmi_read(u16(port - mapped_bar_[4]));
    }
    u16 reg = 0;
    int drv = 0;
    bool control = false;
    Channel* chp = channel_for_port(port, reg, drv, control);
    if (!chp) return 0xFF;
    Channel& ch = *chp;

    if (control) {
        const AtaDevice& d = ch.drives[ch.selected];
        if (reg == 0 || reg == 2) {
            // Alternate status: same bits, but does not acknowledge the IRQ.
            // Offset 0 is the legacy/embedded convention, offset 2 is the
            // PIIX4-style control block layout.
            return d.alt_status();
        }
        if (reg == 1 || reg == 3) {
            const u8 head = u8((d.device_register() & 0x0F) << 1);
            return u8(0x80 | (head ? 0x3C : 0x3C) | (ch.selected ? 0x02 : 0x01));
        }
        return 0xFF;
    }

    AtaDevice& d = ch.drives[drv];
    if (reg == 7) return d.status_read();
    const bool high = (ch.control & 0x80) != 0;
    return d.task_read8(reg, high);
}

u16 PiixIde::io_read16(u16 port) {
    if (io_enabled_ && mapped_bar_[4] &&
        port >= mapped_bar_[4] && port + 1 < u16(mapped_bar_[4] + 16)) {
        const u16 off = u16(port - mapped_bar_[4]);
        return u16(bmi_read(off)) | (u16(bmi_read(u16(off + 1))) << 8);
    }
    u16 reg = 0;
    int drv = 0;
    bool control = false;
    Channel* chp = channel_for_port(port, reg, drv, control);
    if (!chp) return 0xFFFF;
    if (!control && reg == 0) {
        // The data register is a single 16-bit window: both bytes must come
        // from the FIFO/buffer, not from the byte-wide register next door.
        return chp->drives[drv].data_read16();
    }
    return u16(io_read8(port)) | (u16(io_read8(u16(port + 1))) << 8);
}

u32 PiixIde::io_read32(u16 port) {
    if (io_enabled_ && mapped_bar_[4] &&
        port >= mapped_bar_[4] && port + 3 < u16(mapped_bar_[4] + 16)) {
        const u16 off = u16(port - mapped_bar_[4]);
        u32 v = 0;
        for (int i = 0; i < 4; ++i) v |= u32(bmi_read(u16(off + i))) << (i * 8);
        return v;
    }
    u16 reg = 0;
    int drv = 0;
    bool control = false;
    Channel* chp = channel_for_port(port, reg, drv, control);
    if (!chp) return 0xFFFFFFFFu;
    if (!control && reg == 0) return chp->drives[drv].data_read32();
    return u32(io_read16(port)) | (u32(io_read16(u16(port + 2))) << 16);
}

void PiixIde::io_write8(u16 port, u8 value) {
    if (io_enabled_ && mapped_bar_[4] &&
        port >= mapped_bar_[4] && port < u16(mapped_bar_[4] + 16)) {
        bmi_write(u16(port - mapped_bar_[4]), value);
        return;
    }
    u16 reg = 0;
    int drv = 0;
    bool control = false;
    Channel* chp = channel_for_port(port, reg, drv, control);
    if (!chp) return;
    Channel& ch = *chp;

    if (control) {
        // The Device Control register write reaches both devices on the
        // cable; SRST additionally resets the channel state (selected
        // device, bus-master registers) exactly like the old silicon
        // channel reset, and the value is restored afterwards so the HOB
        // bit survives the SRST=1 window.
        const bool reset = (value & 0x04) != 0;
        if (reset) reset_channel(ch);
        ch.control = value;
        for (AtaDevice& d : ch.drives) d.control_write(value);
        update_channel_irq(ch);
        return;
    }

    AtaDevice& d = ch.drives[drv];
    const bool high = (ch.control & 0x80) != 0;
    if (reg == 6) {
        // The drive/head register selects the target device; the head/LBA
        // bits belong to that device's register file, not to the previously
        // selected one.
        const int next = (value >> 4) & 1;
        ch.selected = next;
        ch.drives[next].task_write8(6, value, false);
        return;
    }
    d.task_write8(reg, value, high);
}

void PiixIde::io_write16(u16 port, u16 value) {
    if (io_enabled_ && mapped_bar_[4] &&
        port >= mapped_bar_[4] && port + 1 < u16(mapped_bar_[4] + 16)) {
        const u16 off = u16(port - mapped_bar_[4]);
        bmi_write(off, u8(value));
        bmi_write(u16(off + 1), u8(value >> 8));
        return;
    }
    u16 reg = 0;
    int drv = 0;
    bool control = false;
    Channel* chp = channel_for_port(port, reg, drv, control);
    if (!chp) return;
    if (!control && reg == 0) {
        chp->drives[drv].data_write16(value);
        return;
    }
    io_write8(port, u8(value));
    io_write8(u16(port + 1), u8(value >> 8));
}

void PiixIde::io_write32(u16 port, u32 value) {
    if (io_enabled_ && mapped_bar_[4] &&
        port >= mapped_bar_[4] && port + 3 < u16(mapped_bar_[4] + 16)) {
        const u16 off = u16(port - mapped_bar_[4]);
        for (int i = 0; i < 4; ++i) bmi_write(u16(off + i), u8(value >> (i * 8)));
        return;
    }
    u16 reg = 0;
    int drv = 0;
    bool control = false;
    Channel* chp = channel_for_port(port, reg, drv, control);
    if (!chp) return;
    if (!control && reg == 0) {
        chp->drives[drv].data_write32(value);
        return;
    }
    io_write16(port, u16(value));
    io_write16(u16(port + 2), u16(value >> 16));
}

// ---------------------------------------------------------------------------
// Bus-master IDE registers (BAR4) and the DMA engine (82371AB 5.2/9.4/9.5).
// The engine walks the PRD descriptor table in guest memory and moves the
// bytes of the drive's DMA command over the cable at the programmed rate;
// UDMA bursts carry the CRC-16 the drive verifies at termination.
// ---------------------------------------------------------------------------

u8 PiixIde::bmi_read(u16 offset) const {
    const int ci = offset >= 8 ? 1 : 0;
    const u16 reg = u16(offset & 7);
    const Channel& ch = channels_[ci];
    switch (reg) {
    case 0: return ch.bm_command;
    case 2: return ch.bm_status;
    case 4: case 5: case 6: case 7:
        return u8(ch.bm_dtp >> ((reg - 4) * 8));
    default: return 0x00;
    }
}

void PiixIde::bmi_write(u16 offset, u8 value) {
    const int ci = offset >= 8 ? 1 : 0;
    const u16 reg = u16(offset & 7);
    Channel& ch = channels_[ci];
    switch (reg) {
    case 0: {
        // BMICx: bit 0 starts/stops the engine, bit 3 (RWCON) selects the
        // direction and is READ ONLY while the bus master function is
        // active (82371AB 5.2.1); bits 2:1 are reserved.
        const bool start = (value & 0x01) != 0;
        const bool was = (ch.bm_command & 0x01) != 0;
        const u8 rwcon = ch.dma.active ? u8(ch.bm_command & 0x08) : u8(value & 0x08);
        ch.bm_command = u8(u8(ch.bm_command & ~0x09) | (value & 0x01) | rwcon);
        if (start && !was) dma_start(ch);
        else if (!start && was) dma_stop(ch);
        break;
    }
    case 2:
        if (value & 0x04) ch.bm_status &= u8(~0x04);
        if (value & 0x02) ch.bm_status &= u8(~0x02);
        ch.bm_status = u8((ch.bm_status & ~0x60) | (value & 0x60));
        break;
    case 4: case 5: case 6: case 7: {
        const unsigned shift = unsigned(reg - 4) * 8;
        ch.bm_dtp = (ch.bm_dtp & ~(0xFFu << shift)) | (u32(value) << shift);
        break;
    }
    default:
        break;
    }
}

// Loads the descriptor at prd_index into the burst state.  Entry format
// (82371AB 9.4): dword physical address, 16-bit byte count (0 = 64 Kbytes),
// bit 7 of the last byte = EOT.  When the engine reads memory (drive ->
// memory) bit 1 of the base address is masked, as on the silicon.
void PiixIde::fetch_prd(Channel& ch) {
    DmaBurst& b = ch.dma;
    u8 d[8];
    for (int i = 0; i < 8; ++i) d[i] = bus_.read8(b.prd_base + b.prd_index * 8 + u32(i));
    u32 addr = u32(d[0]) | (u32(d[1]) << 8) | (u32(d[2]) << 16) | (u32(d[3]) << 24);
    u32 count = u32(d[4]) | (u32(d[5]) << 8);
    if (count == 0) count = 65536;
    b.region_eot = (d[7] & 0x80) != 0;
    if (!b.write_dir) addr &= ~2u;
    b.region_addr = addr;
    b.region_left = count;
}

void PiixIde::dma_start(Channel& ch) {
    DmaBurst& b = ch.dma;
    b.active = true;
    ch.bm_status |= 0x01; // BMIDEA
    b.dmack = false;
    b.unit = ch.selected;
    b.write_dir = (ch.bm_command & 0x08) != 0;
    b.prd_base = ch.bm_dtp & ~3u;
    b.prd_index = 0;
    b.region_addr = 0;
    b.region_left = 0;
    b.region_eot = false;
    b.acc = 0;
    b.crc = AtaDevice::kUdmaCrcInit;
    fetch_prd(ch);
}

// SSBM cleared, channel reset, or the EOT descriptor retired: the burst is
// terminated with the CRC handshake and all engine state is lost (82371AB
// 5.2.1: master operation cannot be stopped and then resumed).
void PiixIde::dma_stop(Channel& ch) {
    DmaBurst& b = ch.dma;
    if (b.dmack) {
        ch.drives[b.unit].dma_ack(false, b.crc);
        b.dmack = false;
    }
    b.active = false;
    ch.bm_status &= u8(~0x01);
}

// The burst terminates while the engine stays armed: the drive negated
// DMARQ (its programmed count has crossed the cable) with descriptors left,
// the bit2=1/bit0=1 completion case of 82371AB table 15.  Software clears
// SSBM afterwards; dma_stop() does the bookkeeping then.
void PiixIde::dma_burst_end(Channel& ch) {
    DmaBurst& b = ch.dma;
    if (b.dmack) {
        ch.drives[b.unit].dma_ack(false, b.crc);
        b.dmack = false;
    }
    b.crc = AtaDevice::kUdmaCrcInit;
}

// Cable period for the transferring drive: the UDMA cycle-time bits of
// UDMATIM (PCT0/PCT1/SCT0/SCT1, 00 = mode 0 120 ns .. 10 = mode 2 60 ns)
// when the synchronous protocol is in play, otherwise the Multiword DMA
// mode cycle time the drive accepted (480/150/120 ns per word).
u32 PiixIde::dma_ct_ns(const Channel& ch, int unit, bool udma) const {
    if (udma) {
        static constexpr u32 kUdmaCt[4] = {120, 90, 60, 120};
        // UDMATIM fields: PCT0 [1:0], PCT1 [5:4], SCT0 [9:8], SCT1 [13:12].
        const bool primary = &channels_[0] == &ch;
        const unsigned shift = unsigned(primary ? (unit ? 4 : 0) : (unit ? 12 : 8));
        return kUdmaCt[(udmatim_ >> shift) & 3u];
    }
    static constexpr u32 kMwdmaCt[8] = {480, 150, 120, 120, 120, 120, 120, 120};
    return kMwdmaCt[ch.drives[unit].mwdma_mode() & 7u];
}

void PiixIde::run_dma_engine(Channel& ch, u64 cpu_cycles) {
    DmaBurst& b = ch.dma;
    if (!b.active) return;

    // The burst is open against the drive that raised DMARQ: the selected
    // position first, then the peer (only one drive runs a DMA command).
    AtaDevice* d = nullptr;
    for (int i = 0; i < 2; ++i) {
        const int u = (ch.selected + i) & 1;
        if (ch.drives[u].dma_command_active() && ch.drives[u].dmarq_level(tick_acc_)) {
            d = &ch.drives[u];
            b.unit = u;
            break;
        }
    }
    if (!b.dmack) {
        // Startup phase: DMARQ asserted, so DMACK# goes out and opens the
        // CRC segment; the cable period latches here (9.5, "Operation").
        if (!d) return;
        b.dmack = true;
        b.crc = AtaDevice::kUdmaCrcInit;
        b.ct_ns = dma_ct_ns(ch, b.unit, d->dma_udma_active());
        d->dma_ack(true);
    }

    // Budget: two bytes per cable period (one word per UDMATIM cycle-time /
    // MW-DMA cycle), in 1/256-byte fixed point so no rate is lost to
    // rounding across tick batches.
    const u64 cycles_per_byte_fp =
        std::max<u64>(1, u64(b.ct_ns) * cd_clock_hz_ / 7'812'500ull); // ct*Hz*256/2e9
    b.acc += cpu_cycles;
    u64 budget = b.acc * 256 / cycles_per_byte_fp;
    b.acc -= budget * cycles_per_byte_fp / 256;

    u8 tmp[4];
    while (budget > 0) {
        if (b.region_left == 0) {
            if (b.region_eot) {
                // Last transfer for the EOT descriptor performed: BMIDEA
                // clears and the engine terminates (82371AB 5.2.2 bit 0).
                dma_stop(ch);
                return;
            }
            ++b.prd_index;
            fetch_prd(ch);
            continue;
        }
        const u32 chunk = u32(std::min<u64>({budget, b.region_left, 4}));
        u32 moved = 0;
        if (b.write_dir) {
            for (u32 i = 0; i < chunk; ++i) tmp[i] = bus_.read8(b.region_addr + i);
            moved = d->dma_write_data(tmp, chunk);
        } else {
            moved = d->dma_read_data(tmp, chunk);
            for (u32 i = 0; i < moved; ++i) bus_.write8(b.region_addr + i, tmp[i]);
        }
        // The engine's CRC mirrors the device's over the same words.
        for (u32 i = 0; i + 1 < moved; i += 2) {
            b.crc = AtaDevice::udma_crc_word(b.crc, u16(u16(tmp[i]) | (u16(tmp[i + 1]) << 8)));
        }
        b.region_addr += moved;
        b.region_left -= moved;
        budget -= std::min<u64>(budget, moved);
        if (b.region_left == 0 && b.region_eot) {
            // Last transfer for the EOT descriptor performed: BMIDEA clears
            // and the engine terminates, even when the drive finished its
            // programmed count with the same word.
            dma_stop(ch);
            return;
        }
        if (moved == 0 || !d->dmarq_level(tick_acc_)) {
            // The drive negated DMARQ: programmed count complete, burst
            // terminated with the CRC handshake (9.4 step 6).  The engine
            // stays armed until software clears SSBM.
            dma_burst_end(ch);
            return;
        }
    }
}

// ---------------------------------------------------------------------------
// Drive-level convenience API (the board wiring the guests use)
// ---------------------------------------------------------------------------

bool PiixIde::attach_primary_master(const std::string& path) {
    return channels_[0].drives[0].attach(path, false);
}

bool PiixIde::attach_primary_slave(const std::string& path) {
    return channels_[0].drives[1].attach(path, false);
}

bool PiixIde::attach_secondary_master(const std::string& path) {
    return channels_[1].drives[0].attach(path, false);
}

bool PiixIde::attach_secondary_slave(const std::string& path) {
    return channels_[1].drives[1].attach(path, false);
}

bool PiixIde::mount_cdrom(const std::string& image_path) {
    return channels_[1].drives[0].mount_disc(image_path);
}

bool PiixIde::eject_cdrom() {
    Channel& ch = channels_[1];
    AtaDevice& d = ch.drives[0];
    if (!d.eject_media()) return false;
    // Cancel anything still in flight; the tray was opened by the host.
    // The line re-evaluates from the device levels, the bus-master status
    // bit keeps its write-1-to-clear semantics.
    d.abort_intrq();
    update_channel_irq(ch);
    return true;
}

void PiixIde::flush_all() {
    for (Channel& ch : channels_) {
        for (AtaDevice& d : ch.drives) d.flush();
    }
}

bool PiixIde::cdrom_attached() const { return channels_[1].drives[0].atapi(); }
bool PiixIde::cdrom_media_present() const { return channels_[1].drives[0].media_present(); }
const std::string& PiixIde::cdrom_path() const { return channels_[1].drives[0].path(); }
u64 PiixIde::cdrom_bytes() const { return channels_[1].drives[0].media_bytes(); }
u64 PiixIde::cdrom_sectors() const { return channels_[1].drives[0].sectors(); }
u32 PiixIde::cdrom_track_count() const { return channels_[1].drives[0].track_count(); }
u32 PiixIde::cdrom_track_number(u32 index) const { return channels_[1].drives[0].track_number(index); }
bool PiixIde::cdrom_track_audio(u32 index) const { return channels_[1].drives[0].track_audio(index); }
u32 PiixIde::cdrom_track_start(u32 index) const { return channels_[1].drives[0].track_start(index); }
u32 PiixIde::cdrom_track_length(u32 index) const { return channels_[1].drives[0].track_length(index); }
bool PiixIde::cdrom_audio_playing() const { return channels_[1].drives[0].audio_playing(); }
bool PiixIde::cdrom_audio_paused() const { return channels_[1].drives[0].audio_paused(); }
u32 PiixIde::cdrom_audio_lba() const { return channels_[1].drives[0].audio_lba(); }
bool PiixIde::cdrom_audio_pending() const { return channels_[1].drives[0].audio_pending(); }
void PiixIde::render_cd_audio(std::span<i16> out, u32 host_rate) {
    channels_[1].drives[0].render_cd_audio(out, host_rate);
}

bool PiixIde::hdd_present() const {
    const AtaDevice& d = channels_[0].drives[0];
    return d.present() && !d.atapi();
}

u32 PiixIde::hdd_cylinders() const { return channels_[0].drives[0].cylinders(); }
u32 PiixIde::hdd_heads() const { return channels_[0].drives[0].heads(); }
u32 PiixIde::hdd_spt() const { return channels_[0].drives[0].spt(); }
u64 PiixIde::hdd_total_sectors() const { return channels_[0].drives[0].sectors(); }
bool PiixIde::hdd_read_sector(u64 lba, u8* out) {
    return channels_[0].drives[0].read_image_sector(lba, out);
}
bool PiixIde::hdd_write_sector(u64 lba, const u8* in) {
    return channels_[0].drives[0].write_image_sector(lba, in);
}

// ---------------------------------------------------------------------------
// Status summary
// ---------------------------------------------------------------------------

std::string PiixIde::status() const {
    std::ostringstream o;
    o << "PIIX4 IDE 8086:7111 class 0101 irq 14/15\n";
    o << std::format("  ports 1f0/3f6 170/376 (compat), BAR4(BMIA)={:04x} {}\n",
                     bars_[4] & ~3u, io_enabled_ ? "io-on" : "io-off");
    o << std::format("  pri master: {}\n  pri slave : {}\n",
                     channels_[0].drives[0].describe(), channels_[0].drives[1].describe());
    o << std::format("  sec master: {}\n  sec slave : {}\n",
                     channels_[1].drives[0].describe(), channels_[1].drives[1].describe());
    return o.str();
}

} // namespace oldbox
