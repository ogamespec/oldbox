#pragma once
#include "ata_device.hpp"
#include "pci.hpp"
#include <functional>

namespace oldbox {

// Intel 82371AB (PIIX4) IDE controller function: PCI function 8086:7111,
// class 0101.  The chip half of the IDE subsystem — the drives themselves
// are AtaDevice objects on the cable (ata_device.hpp).  The function owns
// the PCI configuration space with the IDE timing registers (IDETIM,
// SIDETIM, UDMACTL, UDMATIM), the 16-byte bus-master IDE interface (BAR4,
// BMIA) and the compatibility-range decoding of the two channel command /
// control blocks, whose cycles it forwards to the selected device on the
// cable.  INTRQ from either drive is collected into the IRQ14/IRQ15 lines
// (82371AB section 9.2: primary IRQ14, secondary IRQ15).
//
// The bus-master engine (82371AB section 9.4) walks the PRD descriptor
// table in guest memory and moves the data of the DMA command across the
// cable while the drive holds DMARQ (PDDREQ/SDDREQ) and the engine holds
// DMACK# (PDDACK#/SDDACK#); Ultra DMA bursts additionally carry the CRC-16
// the device verifies at burst termination (section 9.5).
class PiixIde : public PciDevice, public IoDevice {
    friend class StateCodec;
public:
    using IrqFn = std::function<void(int, bool)>;
    PiixIde(Bus& bus, IrqFn irq, u32 sched_mhz = 48);
    ~PiixIde() override;

    // Live scheduler-clock change: the CD-DA sample clock follows the CPU
    // clock, and the fractional sample remainder is rescaled with it.
    void set_sched_mhz(u32 mhz);

    void reset();
    void tick(u64 cpu_cycles);
    // With a CPU cycle source, CD-DA is also synchronized at packet arrival
    // inside a device tick batch. Rebase when the CPU clock is reset/restored.
    void set_cd_cycle_source(std::function<u64()> source);
    void sync_cd_clock();
    void rebase_cd_clock();

    // Cable positions of the two channels (master/slave per channel).
    [[nodiscard]] AtaDevice& drive(int channel, int unit) { return channels_[channel].drives[unit]; }
    [[nodiscard]] const AtaDevice& drive(int channel, int unit) const {
        return channels_[channel].drives[unit];
    }

    // --- drive-level convenience API ----------------------------------------
    // The board wiring the guests actually use: primary master = the hard
    // disk, secondary master = the CD-ROM.  These forward to the AtaDevice
    // in that cable position.
    bool attach_primary_master(const std::string& path);
    bool attach_primary_slave(const std::string& path);
    bool attach_secondary_master(const std::string& path);
    bool attach_secondary_slave(const std::string& path);
    // Mounts an ISO 9660 image or a BIN/CUE set in the secondary-master
    // drive; the referenced BINARY file(s) are read on demand instead of
    // being copied into guest memory, so the native HoMM2 BIN/CUE (about
    // 730 MiB) mounts without allocating it twice.
    bool mount_cdrom(const std::string& image_path);
    bool eject_cdrom();
    // Writes every dirty ATA image back to the host (hard disks only).
    void flush_all();
    [[nodiscard]] bool cdrom_attached() const;
    [[nodiscard]] bool cdrom_media_present() const;
    [[nodiscard]] const std::string& cdrom_path() const;
    [[nodiscard]] u64 cdrom_bytes() const;
    [[nodiscard]] u64 cdrom_sectors() const;
    [[nodiscard]] u32 cdrom_track_count() const;
    [[nodiscard]] u32 cdrom_track_number(u32 index) const;
    [[nodiscard]] bool cdrom_track_audio(u32 index) const;
    [[nodiscard]] u32 cdrom_track_start(u32 index) const;
    [[nodiscard]] u32 cdrom_track_length(u32 index) const;
    [[nodiscard]] bool cdrom_audio_playing() const;
    [[nodiscard]] bool cdrom_audio_paused() const;
    [[nodiscard]] u32 cdrom_audio_lba() const;
    [[nodiscard]] bool cdrom_audio_pending() const;
    void render_cd_audio(std::span<i16> out, u32 host_rate);
    [[nodiscard]] std::string status() const;

    // BIOS INT 13h services for the primary master hard disk.
    [[nodiscard]] bool hdd_present() const;
    [[nodiscard]] u32 hdd_cylinders() const;
    [[nodiscard]] u32 hdd_heads() const;
    [[nodiscard]] u32 hdd_spt() const;
    [[nodiscard]] u64 hdd_total_sectors() const;
    bool hdd_read_sector(u64 lba, u8* out);
    bool hdd_write_sector(u64 lba, const u8* in);

    // Channel interrupt view (INTRQ collected by the chip).
    [[nodiscard]] bool irq_asserted(int ch) const;
    [[nodiscard]] bool irq_pending(int ch) const;

    u8 io_read8(u16 port) override;
    void io_write8(u16 port, u8 value) override;
    u16 io_read16(u16 port) override;
    void io_write16(u16 port, u16 value) override;
    u32 io_read32(u16 port) override;
    void io_write32(u16 port, u32 value) override;

    void on_bar_written(u8 index, u32 value, u32 size) override;
    void pci_reset() override { reset(); }

    // PCI configuration space (IOSE gate for the BMIA window; the IDE
    // function has no channel BARs — see 82371AB section 5.1).
    u8 config_read8(u8 off) override;
    u16 config_read16(u8 off) override;
    u32 config_read32(u8 off) override;
    void config_write8(u8 off, u8 value) override;
    void config_write16(u8 off, u16 value) override;
    void config_write32(u8 off, u32 value) override;

private:
    // One bus-master IDE burst on a channel (82371AB sections 5.2/9.4): the
    // engine walks the descriptor table and moves bytes between the region
    // of the current PRD and the drive while DMARQ/DMACK# are up.
    struct DmaBurst {
        bool active = false;    // BMIDEA: SSBM set, EOT descriptor not retired
        bool dmack = false;     // DMACK# level to the transferring drive
        int unit = 0;           // cable position of the drive in the burst
        bool write_dir = false; // RWCON latched at start: 1 = memory -> drive
        u32 prd_base = 0;       // descriptor table base (BMIDTP)
        u32 prd_index = 0;      // ordinal of the current descriptor
        u32 region_addr = 0;    // next physical address in the current PRD
        u32 region_left = 0;    // bytes left in the current PRD
        bool region_eot = false;
        u64 acc = 0;            // pacing remainder (scheduler cycles)
        u32 ct_ns = 120;        // cable period latched when the burst opens
        u16 crc = AtaDevice::kUdmaCrcInit; // host CRC-16 over the burst
    };

    struct Channel {
        u16 io_base = 0;
        u16 ctrl_base = 0;
        int irq = 14;
        AtaDevice drives[2];
        u8 control = 0;
        u8 irq_reason = 0;
        int selected = 0;
        bool irq_asserted = false;
        u8 bm_command = 0;
        u8 bm_status = 0;
        u32 bm_dtp = 0;
        DmaBurst dma;
    };

    Bus& bus_;
    IrqFn irq_;
    Channel channels_[2];
    u8 pci_command_ = 0;
    bool io_enabled_ = false;
    u16 mapped_bar_[5]{};
    u16 mapped_size_[5]{};
    // IDE timing/Ultra DMA registers (PCI function 1, offsets 40h-4Bh).
    u16 idetim_[2]{};
    u8 sidetim_ = 0;
    u8 udma_ctl_ = 0;
    u16 udmatim_ = 0;
    u64 tick_acc_ = 0;
    u64 cd_clock_hz_;
    std::function<u64()> cd_cycle_source_;
    u64 cd_last_cycle_ = 0;

    [[nodiscard]] Channel* channel_for_port(u16 port, u16& reg, int& drive, bool& control);
    void reset_channel(Channel& ch);
    // Re-evaluates a channel IRQ line from the INTRQ levels of its devices
    // and drives the external IRQ callback on an edge.
    void update_channel_irq(Channel& ch);
    // Controller-side reaction to a device INTRQ change (bus-master status
    // bit plus a line refresh).
    void on_device_intrq(Channel& ch);
    void remap_bars();
    void map_bar(int idx);
    void unmap_bar(int idx);
    [[nodiscard]] u8 bmi_read(u16 offset) const;
    void bmi_write(u16 offset, u8 value);
    // Bus-master IDE engine (82371AB 9.4/9.5): start on SSBM, stop on SSBM
    // clear, close the burst when the drive drops DMARQ or the EOT
    // descriptor retires.
    void dma_start(Channel& ch);
    void dma_stop(Channel& ch);
    void dma_burst_end(Channel& ch);
    void fetch_prd(Channel& ch);
    void run_dma_engine(Channel& ch, u64 cpu_cycles);
    // Cable period in nanoseconds for a drive of the channel: the UDMA
    // cycle-time bits of UDMATIM when the drive runs the synchronous
    // protocol, the Multiword DMA cycle time otherwise.
    [[nodiscard]] u32 dma_ct_ns(const Channel& ch, int unit, bool udma) const;
};

} // namespace oldbox
