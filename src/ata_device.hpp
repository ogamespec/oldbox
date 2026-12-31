#pragma once
#include "bus.hpp"
#include <array>
#include <deque>
#include <functional>
#include <fstream>
#include <span>
#include <string>
#include <vector>

namespace oldbox {

// One ATA/ATAPI device hanging off an IDE cable: a hard disk or an ATAPI
// CD-ROM.  The PIIX4 IDE function (piix_ide.hpp) is the other end of the
// cable — it decodes the task-file chip selects, runs the bus-master IDE
// engine and collects INTRQ into IRQ14/15 — but the device register file,
// the command processor, the media image and the CD-DA transport of a real
// drive live in the drive itself (82371AB section 9.2: "The actual ATA
// registers are implemented in the drive itself").
//
// The cable-facing contract is the task file: the controller forwards the
// command-block offsets to the selected device (task_read8/task_write8 and
// the data register), the control block write goes to both devices on the
// cable (control_write), and INTRQ comes back as a level that this device
// raises after its command latency.  The peer pointer is the other device
// on the same cable (EXECUTE DEVICE DIAGNOSTIC resets both devices).
//
// DMA transfers run over the same cable as the printed DMA signals
// (82371AB signal description: PDDREQ/PDDACK#, SDDREQ/SDDACK#): the device
// raises DMARQ while a DMA command has data to move (dmarq_level), the
// controller answers with DMACK# (dma_ack) — the UDMA burst CRC segment is
// exactly the DMACK# window — and moves the bytes themselves through
// dma_read_data/dma_write_data.
class AtaDevice {
    friend class StateCodec;
public:
    // INTRQ state changed on this device (a request was raised or cleared).
    // The controller collects the levels into the channel IRQ line and the
    // bus-master IDE interrupt status bit.
    using IntrqFn = std::function<void()>;

    AtaDevice();
    ~AtaDevice();
    AtaDevice(const AtaDevice&) = delete;
    AtaDevice& operator=(const AtaDevice&) = delete;

    // --- cable --------------------------------------------------------------
    void set_peer(AtaDevice* peer) { peer_ = peer; }
    void set_intrq_listener(IntrqFn fn) { intrq_listener_ = std::move(fn); }
    // Controller clock: the scheduler Hz used for command latency and the
    // CD-DA transport.  Also latches `now` so latencies are measured from
    // the same clock the controller uses.
    void set_clock_hz(u64 hz) { clock_hz_ = hz; }
    // Cable position (0 = master, 1 = slave): the Device register read-back
    // echoes this device's own DEV position.
    void set_unit(int unit) { unit_ = unit; }
    void tick(u64 now);

    // Task file (command block offsets 0-7).  The caller resolves channel
    // selection; reg 6 (Device) latches into this device's register file.
    // `high` is the HOB flag latched from the Device Control register bit 7.
    u8 task_read8(u16 reg, bool high);
    void task_write8(u16 reg, u8 value, bool high);
    // Status register read with its side effect: an IRQ is acknowledged by
    // a Status read while the device is not busy.
    u8 status_read();
    // Alternate status: same bits, no IRQ acknowledge.
    [[nodiscard]] u8 alt_status() const { return drive_status(); }
    // Device Control register (3Fx6): SRST and nIEN, latched per device.
    void control_write(u8 value);
    [[nodiscard]] bool nien() const { return nien_; }
    // Data register window (16/32-bit reads consume the DRQ block).
    u8 data_read8();
    u16 data_read16();
    u32 data_read32();
    void data_write8(u8 value);
    void data_write16(u16 value);
    void data_write32(u32 value);

    // --- INTRQ --------------------------------------------------------------
    [[nodiscard]] bool intrq_pending() const { return intrq_pending_; }
    [[nodiscard]] bool intrq_level(u64 now) const {
        return intrq_pending_ && !nien_ && now >= intrq_due_at_;
    }
    void raise_intrq(u64 latency);
    void clear_intrq(bool notify = true);

    // --- cable: DMA (PDDREQ/PDDACK#, SDDREQ/SDDACK#) ------------------------
    // True while a DMA command (ATA READ/WRITE DMA or ATAPI PACKET with the
    // DMA protocol bit) holds data for the bus-master engine.
    [[nodiscard]] bool dma_command_active() const { return dma_cmd_; }
    // DMARQ level: asserted once the command data is staged, dropped when the
    // programmed count has crossed the interface.
    [[nodiscard]] bool dmarq_level(u64 now) const {
        return dma_cmd_ && !dma_await_end_ && now >= dma_ready_at_;
    }
    // True when the pending DMA command uses the synchronous UDMA protocol
    // (SET FEATURES 03h transfer mode 4Xh); MW-DMA (2Xh) runs without CRC.
    [[nodiscard]] bool dma_udma_active() const { return dma_cmd_ && udma_mode_ != kNoDmaMode; }
    // Selected MW-DMA mode (SET FEATURES 03h 2Xh), kNoDmaMode when none.
    [[nodiscard]] u8 mwdma_mode() const { return mwdma_mode_; }
    // DMACK# from the controller.  Assertion opens a burst segment and resets
    // the CRC register; negation terminates the burst: the device latches the
    // controller CRC value (UDMA) and finishes or aborts the command.
    void dma_ack(bool asserted, u16 host_crc = 0);
    // DMA data cycles on DD[15:0]: the engine pulls/stores bytes of the
    // command buffer.  Both return the number of bytes actually moved (the
    // programmed sector count bounds the transfer, not the PRD size).
    u32 dma_read_data(u8* dst, u32 bytes);
    u32 dma_write_data(const u8* src, u32 bytes);
    // ATA-5 UDMA CRC-16 (x^16+x^15+x^2+1, initial value 4C49h, data words
    // fed most significant bit first, low cable byte first).  Shared by the
    // device and the PIIX4 engine so a burst comparison uses one definition.
    static u16 udma_crc_word(u16 crc, u16 word);
    static constexpr u16 kUdmaCrcInit = 0x4C49;
    // SET FEATURES 03h has not selected a DMA transfer mode.
    static constexpr u8 kNoDmaMode = 0xFF;
    // Controller-side SRST/reset handling (see PiixIde::reset_channel).
    void reset_registers();
    // Drops an in-flight request without telling the controller (used when
    // the host ejects the medium; the bus-master bit is left untouched).
    void abort_intrq() { intrq_pending_ = false; intrq_due_at_ = 0; }

    // --- media --------------------------------------------------------------
    // Attaches a hard-disk image (512-byte sectors) or an ATAPI packet
    // device with no medium yet.
    bool attach(const std::string& path, bool atapi);
    // Mounts/ejects a CD image (ISO 9660, raw BIN or BIN/CUE set) in the
    // tray.  A real drive keeps its electronics attached when the tray
    // opens: IDENTIFY/INQUIRY keep working, TEST UNIT READY reports
    // 02/3A/00 (medium not present).
    bool mount_disc(const std::string& image_path);
    bool eject_media();
    // Writes every dirty host image back (hard disks only) and closes the
    // backing streams.
    void flush();
    [[nodiscard]] bool present() const { return present_; }
    [[nodiscard]] bool atapi() const { return atapi_; }
    [[nodiscard]] bool dirty() const { return dirty_; }
    [[nodiscard]] const std::string& path() const { return path_; }
    [[nodiscard]] u64 sectors() const { return sectors_; }
    [[nodiscard]] u64 media_bytes() const { return atapi_ ? cd_.bytes : data_.size(); }
    [[nodiscard]] bool media_present() const { return atapi_ && sectors_ != 0; }
    // Geometry of the attached disk (CHS translation from recompute_geometry).
    [[nodiscard]] u32 cylinders() const { return cylinders_; }
    [[nodiscard]] u32 heads() const { return heads_; }
    [[nodiscard]] u32 spt() const { return spt_; }
    // The Device register contents (used by the controller's control-block
    // drive-diagnostic byte).
    [[nodiscard]] u8 device_register() const { return device_; }
    // BIOS INT 13h services against the raw image (the machine board logic
    // needs them before the guest drivers exist).
    [[nodiscard]] bool read_image_sector(u64 lba, u8* out) const;
    bool write_image_sector(u64 lba, const u8* in);

    // --- CD-DA --------------------------------------------------------------
    // Disc table of contents (1-based cue track numbers, LBA space).
    [[nodiscard]] u32 track_count() const { return u32(cd_.tracks.size()); }
    [[nodiscard]] u32 track_number(u32 index) const;
    [[nodiscard]] bool track_audio(u32 index) const;
    [[nodiscard]] u32 track_start(u32 index) const;
    [[nodiscard]] u32 track_length(u32 index) const;
    // Transport state.  The drive generates the analog audio stream that a
    // real CD-ROM feeds to the sound card through its 4-pin cable.
    [[nodiscard]] bool audio_playing() const;
    [[nodiscard]] bool audio_paused() const;
    [[nodiscard]] u32 audio_lba() const;
    [[nodiscard]] bool audio_pending() const { return !cd_play_.samples.empty(); }
    // Advances the transport by guest clock cycles (scheduler Hz clock_hz_).
    void advance_cd_audio(u64 cpu_cycles);
    // Host-cycle clocking of the transport: the controller forwards the CPU
    // cycle source so the transport also settles at packet arrival, not only
    // at device tick batches.
    void set_cd_cycle_source(std::function<u64()> source);
    void rebase_cd_source();
    void sync_cd_audio();
    void settle_cd_audio() { sync_cd_audio(); }
    // Consumes only previously generated CD-DA samples (or silence on
    // underrun), resampled to host_rate.  This cannot move the transport.
    void render_cd_audio(std::span<i16> out, u32 host_rate);
    // Rescales the fractional transport remainder after a scheduler clock
    // change so emulated time stays continuous.
    void rescale_cd_clock(u64 new_hz, u64 old_hz);

    // --- task file / diagnostics view ---------------------------------------
    // One-line state summary for the console status panel.
    [[nodiscard]] std::string describe() const;

private:
    enum class Phase { idle, ata_read, ata_write, ata_dma_read, ata_dma_write,
                       identify, atapi_cmd, atapi_in };

    // One entry of the CD table of contents.  `start_lba`/`end_lba` use the
    // logical block address space of the whole disc (LBA 0 = MSF 00:02:00),
    // and `file_offset` points at INDEX 01 inside the BINARY image.
    struct CdTrack {
        u32 number = 0;
        bool audio = false;
        bool mode2 = false;
        bool preemphasis = false;
        u32 sector_size = 2352;
        u32 start_lba = 0;
        u32 end_lba = 0;
        u64 file_offset = 0;
        std::string path;
    };

    struct CdImage {
        std::vector<CdTrack> tracks;
        u32 leadout_lba = 0;
        u64 bytes = 0;
    };

    // CD-DA transport: 75 sectors/s, each carrying 588 stereo frames
    // (2352 bytes of little-endian S16). The fractional guest clock belongs
    // to the transport; the bounded host-output queue has its own resampler.
    static constexpr u32 cd_sample_rate = 44100;
    static constexpr u32 cd_sector_frames = 588;
    static constexpr size_t cd_queue_frames = 4096;
    struct CdPlayback {
        bool active = false;
        bool paused = false;
        bool completed = false;
        u64 pos = 0; // next source frame
        u64 end = 0; // exclusive end frame
        u64 clock_remainder = 0; // (guest cycles * 44100) modulo scheduler Hz
        u32 start_lba = 0;
        u32 end_lba = 0;
        u64 cached_lba = ~u64(0);
        std::vector<u8> cache;
        std::deque<std::array<i16, 2>> samples;
        u64 mix_phase = 0;
        u32 mix_rate = 0;
    };

    // --- command engine -----------------------------------------------------
    void write_command(u8 command);
    void abort_command(u8 err = kErrAbort);
    // Rejects an ATA-only command on a PACKET device: ABRT plus the PACKET
    // task-file signature.
    void abort_ata_command();
    void present_packet_signature();
    void start_ata_read(bool lba48, bool multiple);
    void start_ata_write(bool lba48, bool multiple);
    // READ/WRITE DMA: stage the whole programmed count in the drive buffer
    // and hand it to the bus-master engine over DMARQ/DMACK#.
    void start_ata_dma(bool read, bool lba48);
    // The first block of a command waits for the command latency; a block
    // that continues a running transfer follows the previous one at the
    // interface pace (see block_latency).
    void prepare_read_block(bool continuation);
    void prepare_write_block(bool continuation);
    void finish_read_block();
    void finish_write_block();
    void start_identify(bool atapi);
    [[nodiscard]] u8 read_data_byte();
    void write_data_byte(u8 value);
    // Time a drive needs to hand over a block of `sectors` after the
    // previous one: the sector crosses the interface in 256 words at the
    // PIO mode 4 cycle time the IDENTIFY data advertises (120 ns).
    [[nodiscard]] u64 block_latency(u32 sectors) const;
    void build_identify(bool atapi);
    void recompute_geometry();
    bool persist_sectors(u64 lba, const u8* data, u32 count);
    void write_image_bytes(u64 lba, const u8* in);
    void close_host_file();
    [[nodiscard]] u64 selected_lba() const;
    [[nodiscard]] u32 selected_count(bool lba48) const;
    [[nodiscard]] u8 drive_status() const;

    void atapi_command();
    void atapi_execute();
    void atapi_complete();
    void atapi_error(u8 key, u8 asc, u8 ascq);
    void atapi_data_in(std::vector<u8> data);
    void atapi_set_sense(u8 key, u8 asc, u8 ascq);
    // Bytes still to be transferred in the current DRQ data block: the whole
    // rest of the transfer, capped by the host byte count limit (SFF-8090
    // PACKET: the device must not exceed the limit the host wrote before the
    // command; a limit of 0 means 65536).
    [[nodiscard]] u32 atapi_batch_bytes() const;
    [[nodiscard]] static u32 cdb_lba(const std::array<u8, 12>& p, int off, int len);

    bool load_iso(const std::string& path);
    bool load_cue(const std::string& path);
    bool load_raw_bin(const std::string& path);
    bool finish_cd_mount(std::vector<CdTrack> tracks, u64 bytes, const std::string& path);
    [[nodiscard]] const CdTrack* cd_track_at(u32 lba) const;
    [[nodiscard]] u32 cd_track_index_at(u32 lba) const;
    bool cd_read_raw(u32 lba, std::vector<u8>& out) const;
    bool cd_read_user_range(u32 lba, u32 count, u8* out) const;
    bool cd_play(u32 start_lba, u32 length_lba);
    void cd_stop(bool completed);
    static void clear_cd_output(CdPlayback& p);
    [[nodiscard]] static u8 cd_audio_status(const CdPlayback& p);

    // --- media image --------------------------------------------------------
    std::string path_;
    std::vector<u8> data_;
    std::fstream host_file_;
    u64 sectors_ = 0;
    bool present_ = false;
    bool atapi_ = false;
    bool removable_ = false;
    u16 identify_[256]{};
    CdImage cd_;
    CdPlayback cd_play_;

    // --- task file ----------------------------------------------------------
    u8 error_ = 0, feature_ = 0;
    u8 sector_count_ = 0, lba_low_ = 0, lba_mid_ = 0, lba_high_ = 0;
    // LBA48 upper halves, written second.
    u8 sector_count_hi_ = 0, lba_low_hi_ = 0, lba_mid_hi_ = 0, lba_high_hi_ = 0;
    u8 device_ = 0;
    u8 command_ = 0;
    bool lba_mode_ = false;
    bool lba48_ = false;
    u8 pio_mode_ = 4;
    // Selected DMA transfer modes (SET FEATURES 03h, ATA-4 8.44.2): one of
    // Multiword DMA (2Xh) or Ultra DMA (4Xh) is active at a time; both
    // forgotten on reset like the PIO default.
    u8 mwdma_mode_ = kNoDmaMode;
    u8 udma_mode_ = kNoDmaMode;
    u32 heads_ = 16;
    u32 spt_ = 63;
    u32 cylinders_ = 0;
    u32 sector_size_ = 512;
    bool standby_ = false;
    bool write_cache_ = true;
    bool dirty_ = false;

    // --- transfer state -----------------------------------------------------
    Phase phase_ = Phase::idle;
    std::vector<u8> buffer_;
    u32 buf_pos_ = 0;
    u32 transfer_remaining_ = 0;
    u32 block_sectors_ = 1;
    u32 current_block_ = 0;
    u32 multiple_sectors_ = 1;
    u64 transfer_lba_ = 0;
    bool drq_ = false;
    bool data_in_ = false;
    bool multiple_ = false;
    // DMA command state: `dma_cmd_` spans the whole command (ATA READ/
    // WRITE DMA or an ATAPI PACKET issued with the DMA protocol bit),
    // `dma_await_end_` marks the programmed count delivered and the
    // burst waiting for its CRC-terminated end.
    bool dma_cmd_ = false;
    bool dma_await_end_ = false;
    bool atapi_dma_cmd_ = false;
    u64 dma_ready_at_ = 0;
    u16 dma_crc_ = kUdmaCrcInit;
    // Error register bit 7 (ATA-4 8.44.2.1): UltraDMA CRC mismatch latched at
    // burst termination, reported together with ABRT.
    static constexpr u8 kErrIcrc = 0x80;

    // --- ATAPI state --------------------------------------------------------
    std::array<u8, 12> packet_{};
    u32 packet_pos_ = 0;
    u8 sense_key_ = 0, asc_ = 0, ascq_ = 0;
    u32 atapi_block_size_ = 2048;
    u8 atapi_speed_ = 0;
    bool atapi_phase_cmd_ = false;
    bool atapi_phase_data_ = false;
    bool atapi_check_ = false;
    // The byte count the host wrote before PACKET: the largest DRQ data
    // block it accepts for this command (0 decodes as 65536).  The device
    // reports the same limit back through the byte count registers.
    u16 atapi_bc_limit_ = 0;

    // --- cable / clocks -----------------------------------------------------
    AtaDevice* peer_ = nullptr;
    IntrqFn intrq_listener_;
    int unit_ = 0;
    bool nien_ = false;
    bool intrq_pending_ = false;
    bool intrq_asserted_ = false;
    u64 intrq_due_at_ = 0;
    u64 now_ = 0;
    u64 clock_hz_ = 48'000'000;
    std::function<u64()> cd_cycle_source_;
    u64 cd_last_cycle_ = 0;
    // A real ATA/ATAPI drive spends hundreds of microseconds to milliseconds
    // executing a command before asserting INTRQ.  The instant assertion turns
    // the CD-ROM polling loop into an IRQ storm; DOS/4GW then receives an IRQ
    // inside its brief A20-off window and corrupts its VMM state (Error [35]
    // in the HoMM2 installer).
    static constexpr u64 kCommandLatency = 50000;
    static constexpr u64 kPioCycleNs = 120;

    static constexpr u32 kAtapiSector = 2048;
    // Command failure codes latched into the Error register.
    static constexpr u8 kErrAbort = 0x04;
    static constexpr u8 kErrIdnf = 0x10;
};

} // namespace oldbox
