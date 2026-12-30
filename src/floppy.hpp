#pragma once
#include "bus.hpp"
#include <functional>
#include <initializer_list>
#include <optional>
#include <string>
#include <vector>

namespace oldbox {

class Dma;

// Intel 82077AA / PC-AT floppy disk controller, primary interface at
// 0x3F0-0x3F7, IRQ6, 8-bit DMA channel 2.  On the reference board the FDC
// function lives inside the W83977TF Super I/O chip; it is modelled here as
// the standalone 82077AA core its register semantics follow.
class FloppyController : public IoDevice {
    friend class StateCodec;
public:
    using IrqFn = std::function<void(int, bool)>;
    FloppyController(Bus& bus, Dma& dma, IrqFn irq);
    ~FloppyController() override;

    bool attach(const std::string& path);
    // Board decode of logical device 0 (the W83977TF FDC function): the
    // machine re-decodes these when the SuperIO configuration changes.
    // `active=false` floats the register window (LDN0 deactivated).
    void set_decode(bool active, u16 base);
    void map_windows();
    void set_irq_line(int irq) { irq_line_ = irq; }
    void set_dma_channel(int channel) { dma_channel_ = u8(channel & 7); }
    // Tape Drive Register (read base+3): media ID / drive type / boot drive
    // bits composed by the SuperIO from LDN0 CRF1/CRF2 (spec 2.2.4).
    void set_tape_drive_register(u8 value) { tape_drive_ = value; }
    // CRF1 bit 0 (SWWP): the drive reports write-protected regardless of WP.
    void set_forced_write_protect(bool on) { forced_write_protect_ = on; }
    // CRF1 bit 1 (DISFDDWR): write gating to the medium is disabled.
    void set_write_disabled(bool on) { write_disabled_ = on; }
    [[nodiscard]] u16 base() const { return base_; }
    // Ejects the medium without resetting the 82077AA: only the disk-change
    // line latches, so the guest sees the same media-change sequence as on a
    // real drive.  Dirty media is written back first.
    void eject();
    void eject_b();
    void flush() { writeback(); }
    bool read_chs(u32 cylinder, u32 head, u32 sector, u8* out);
    [[nodiscard]] bool present() const { return present_; }
    [[nodiscard]] u32 tracks() const { return geo_.tracks; }
    [[nodiscard]] u32 heads() const { return geo_.heads; }
    [[nodiscard]] u32 sectors_per_track() const { return geo_.spt; }
    [[nodiscard]] const std::string& path() const { return path_; }
    [[nodiscard]] u64 media_bytes() const { return disk_.size(); }
    [[nodiscard]] bool write_protected() const { return write_protect_; }

    // Second drive (B:): the 82077AA selects it with the DS1 bit in every
    // command, so the BIOS INT 13h path reaches it like drive A:.
    bool attach_b(const std::string& path);
    bool read_chs_b(u32 cylinder, u32 head, u32 sector, u8* out);
    [[nodiscard]] bool present_b() const { return present_b_; }
    [[nodiscard]] u32 tracks_b() const { return geo_b_.tracks; }
    [[nodiscard]] u32 heads_b() const { return geo_b_.heads; }
    [[nodiscard]] u32 sectors_per_track_b() const { return geo_b_.spt; }
    [[nodiscard]] const std::string& path_b() const { return path_b_; }
    [[nodiscard]] u64 media_bytes_b() const { return disk_b_.size(); }
    [[nodiscard]] bool write_protected_b() const { return write_protect_b_; }
    void reset();
    void tick(u64 cpu_cycles);
    [[nodiscard]] std::string status() const;

    u8 io_read8(u16 port) override;
    void io_write8(u16 port, u8 value) override;

private:
    struct Geometry {
        u32 tracks = 80;
        u32 heads = 2;
        u32 spt = 18;
        u32 sector_size = 512;
    };

    Bus& bus_;
    Dma& dma_;
    IrqFn irq_;
    u16 base_ = 0x3f0;
    bool decoded_ = false;
    u8 irq_line_ = 6;   // LDN0 CR70
    u8 dma_channel_ = 2; // LDN0 CR74
    u8 tape_drive_ = 0x30; // CRF2 drive type A = 11 (2.88 MB), rest 0
    bool power_down_ = false; // DSR bit 6
    bool forced_write_protect_ = false; // LDN0 CRF1 bit 0 (SWWP)
    bool write_disabled_ = false;       // LDN0 CRF1 bit 1 (DISFDDWR)
    std::string path_;
    std::vector<u8> disk_;
    std::vector<u8> disk_b_;
    std::string path_b_;
    bool present_b_ = false;
    Geometry geo_b_;
    bool present_ = false;
    bool write_protect_ = false;
    bool dirty_ = false;
    bool dirty_b_ = false;
    bool motor_ = false;
    u8 dor_ = 0;
    u8 data_ = 0;
    u8 command_[16]{};
    int command_len_ = 0;
    int command_pos_ = 0;
    int expect_ = 0;
    std::vector<u8> result_;
    int result_pos_ = 0;
    // Execution phase: the 82077 presents a command's result only after the
    // drive has done its work (a rotation or a seek).  While the phase is
    // active the controller reports busy with no data; the Award boot block
    // relies on this window when it sends back-to-back commands.
    std::vector<u8> exec_result_;
    u64 exec_cycles_left_ = 0;
    int cylinder_ = 0, head_ = 0, sector_ = 1;      // drive A position
    int cylinder_b_ = 0, head_b_ = 0, sector_b_ = 1; // drive B position
    bool write_protect_b_ = false;
    bool ready_ = false;
    // DSKCHG (disk-change) pin state: active until the head steps.  The DIR
    // bit 7 reflects the OPPOSITE of this pin (82077AA section 2.1.8a).
    bool disk_changed_ = true;
    Geometry geo_;

    u8 data_rate_ = 0;
    u8 dsr_ = 0;
    u8 dcr_ = 0;
    u8 gap_wgate_ = 0;  // PERPENDICULAR MODE command result (GAP/WGATE)
    u8 specify_[3]{};
    u8 config_[4]{};
    u8 dump_[10]{};
    bool dumped_ = false;
    bool irq_pending_ = false;
    bool seek_pending_ = false;
    u8 pending_st0_ = 0;
    u8 pending_pcn_ = 0;
    bool lock_ = false;
    bool dma_ok_ = true;
    u64 motor_cycles_ = 0;
    u64 total_cycles_ = 0;
    u8 version_ = 0x90;

    void execute();
    u32 dma_read(u32 lba, u32 count, bool drive_b);
    u32 dma_write(u32 lba, u32 count, bool drive_b);
    void set_result(std::initializer_list<u8> bytes);
    void set_result(const std::vector<u8>& bytes);
    void defer_result(std::initializer_list<u8> bytes);
    void raise_irq();
    void clear_irq();
    void reset_state();
    void determine_geometry();
    void writeback();
    [[nodiscard]] int lba() const {
        return int((cylinder_ * int(geo_.heads) + head_) * int(geo_.spt) + (sector_ - 1));
    }
    [[nodiscard]] u32 total_sectors() const { return u32(disk_.size() / 512); }
    [[nodiscard]] static int command_size(u8 cmd);
};

} // namespace oldbox
