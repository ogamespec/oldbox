#pragma once
#include "bus.hpp"
#include "config.hpp"
#include "emu8000.hpp"
#include "opl3.hpp"
#include <array>
#include <functional>
#include <span>
#include <string>
#include <vector>

namespace oldbox {

class Dma;

// Creative Sound Blaster AWE64 Gold (CT4390 class): the ISA card around the
// EMU8000 chip (emu8000.hpp) — a Sound Blaster 16 compatible DSP, an MPU-401
// UART, a Creative mixer and a YMF262-compatible FM block.  The card is an
// ISA Plug and Play device (spec v1.0a): its EEPROM-backed configuration
// interface answers on the ADDRESS/WRITE_DATA ports (279h/A79h) and on the
// relocatable READ_DATA port, is isolated by the BIOS POST and configured by
// Windows 95 (see specs/isa-pnp.md).  The AWE64 Gold's 4 MiB instrument ROM
// is not present in the supplied documentation set, so the default ROM is
// generated from a small, clearly-documented wavetable bank; a real ROM dump
// can be loaded with Awe64::load_rom().
class Awe64 : public IoDevice {
public:
    using IrqFn = std::function<void(int, bool)>;
    Awe64(Bus& bus, Dma& dma, const AudioConfig& cfg, u32 cpu_mhz, IrqFn irq);
    ~Awe64() override;

    void reset();

    // ISA PnP pins.  ADDRESS (279h) and WRITE_DATA (A79h) are fixed ports;
    // the READ_DATA port is placed by SET_RD_DATA and moves with it.
    void pnp_address_write(u8 value);
    void pnp_data_write(u8 value);
    [[nodiscard]] u8 pnp_read();
    [[nodiscard]] u16 pnp_read_port() const { return pnp_read_base_; }
    [[nodiscard]] u8 pnp_csn() const { return pnp_csn_; }
    void tick(u64 cpu_cycles);
    // Live scheduler-clock change: FM/DMA and the OPL timers follow the CPU.
    void set_cpu_mhz(u32 mhz);
    // Renders the card output.  `cd_in` is the analog CD-DA stream arriving
    // over the drive's 4-pin audio cable; it is mixed through the CT1745 CD
    // input level (registers 0x28/0x36/0x37) just like the real card.
    // FM/DAC use tick-produced audio after the first tick(); before that,
    // standalone render-only callers synthesize on demand.
    void render(std::span<i16> out, u32 host_rate,
                std::span<const i16> cd_in = {});
    [[nodiscard]] u32 sample_rate() const { return output_rate_; }
    [[nodiscard]] const AudioConfig& config() const { return cfg_; }
    [[nodiscard]] std::string status() const;
    void load_rom(std::span<const u8> rom) { emu_.set_rom(rom); }
    [[nodiscard]] Emu8000& emu() { return emu_; }
    [[nodiscard]] Opl3& opl3() { return opl3_; }
    [[nodiscard]] bool irq_pending() const { return irq_pending_; }

    u8 io_read8(u16 port) override;
    void io_write8(u16 port, u8 value) override;
    u16 io_read16(u16 port) override;
    void io_write16(u16 port, u16 value) override;
    u32 io_read32(u16 port) override;
    void io_write32(u16 port, u32 value) override;

private:
    // ISA Plug and Play state machine (spec section 4.1, figure 8).
    enum class PnpState { wait_for_key, sleep, isolation, config };

    // Per-logical-device register file: Activate (30h), I/O Range Check (31h),
    // eight I/O base pairs (60h-6Fh), two interrupt selects (70h-73h) and two
    // DMA selects (74h/75h) — table A-2/A-5/A-6/A-7 of the spec.
    struct PnpLogicalDevice {
        bool active = true;
        bool range_check = false;
        bool range_check_55 = true;
        std::array<u16, 8> io{};       // programmed I/O base, 0 = unused
        std::array<u8, 2> irq{};       // interrupt level, 0 = none
        std::array<u8, 2> irq_type{};
        std::array<u8, 2> dma{};       // DMA channel, 4 = none (cascade)
    };

    static constexpr u32 mix_ring_size = 16384;

    Bus& bus_;
    Dma& dma_;
    AudioConfig cfg_;
    u32 cpu_mhz_;
    IrqFn irq_;
    Emu8000 emu_;
    u32 output_rate_ = 44100;
    bool irq_pending_ = false;
    u8 irq_source_ = 0;

    // SB DSP state.
    u8 reset_state_ = 0;
    bool dsp_ready_ = false;
    u8 dsp_command_ = 0;
    u8 dsp_params_needed_ = 0;
    std::vector<u8> dsp_params_;
    std::vector<u8> dsp_out_;
    u32 dsp_out_pos_ = 0;
    u8 dsp_version_major_ = 4, dsp_version_minor_ = 16;
    bool speaker_on_ = false;
    bool sb_uart_ = false;
    bool sb_midi_in_ = false;
    bool dsp_high_speed_ = false;
    bool midi_out_pending_ = false;
    u8 dsp_time_constant_ = 0;
    bool rate_from_tc_ = false;
    // Register file behind the undocumented 0Fh/0Eh/F9h DSP commands (see
    // dsp_execute): 0Fh rr reads and 0Eh rr vv writes dsp_regs_, F9h rr reads
    // the read-only dsp_f9_ table.  reset() loads the power-up values.
    std::array<u8, 256> dsp_regs_{};
    std::array<u8, 256> dsp_f9_{};
    u32 silence_samples_ = 0;
    bool silence_irq_ = false;

    // Digitized audio DMA.
    u8 dma_channel_ = 1;
    bool dma16_ = false;
    bool dma_word_channel_ = false; // 16-bit ISA channel (word count)
    bool dma_auto_ = false;
    bool dma_paused_ = false;
    bool dma_running_ = false;
    bool dma_record_ = false;
    bool dma_signed_ = false;
    bool dma_stereo_ = false;
    bool dma_exit_auto_ = false;
    u32 dma_block_frames_ = 0;
    u32 dma_frames_left_ = 0;
    u16 dsp_block_size_ = 0;
    u32 dma_addr_ = 0;
    u32 dma_len_ = 0;
    u32 dma_pos_ = 0;
    double dma_phase_ = 0.0;
    // DAC output uses linear interpolation between the two latest guest
    // frames (see read_dma_frame) instead of a zero-order hold, which
    // mirrored every guest band around its own Nyquist into the mix, plus a
    // two-pole ~16 kHz low-pass emulating the SB16 DSP analog output stage.
    i16 dma_prev_l_ = 0, dma_prev_r_ = 0;
    i16 dma_cur_l_ = 0, dma_cur_r_ = 0;
    float dac_lp1_l_ = 0.0f, dac_lp2_l_ = 0.0f;
    float dac_lp1_r_ = 0.0f, dac_lp2_r_ = 0.0f;
    float dac_lp_a_ = 0.8977f;  // one-pole coefficient at the internal rate
    u8 dma_adpcm_bits_ = 0;
    bool dma_adpcm_ref_ = false;
    u8 dma_adpcm_step_ = 16;
    i32 dma_adpcm_sample_ = 0;
    bool dma_adpcm_first_ = true;
    u8 dma_adpcm_half_ = 0;
    u8 dma_adpcm_byte_ = 0;
    u32 dma_adpcm_acc_ = 0;
    u8 dma_adpcm_bits_left_ = 0;
    i16 direct_l_ = 0, direct_r_ = 0;
    bool direct_active_ = false;
    u32 sample_rate_ = 22050;
    u32 sample_counter_ = 0;
    // Bus-activity counters for the status line: whether anything on the
    // ISA bus (a DOS program, SB16.VXD, a game) has talked to the card.
    u32 io_reads_ = 0, io_writes_ = 0, dsp_resets_ = 0, dma_starts_ = 0, dsp_data_writes_ = 0, pnp_writes_ = 0;
    std::array<u8, 16> last_cmds_{};
    u32 cmd_ring_ = 0;
    // Journal of the PnP register traffic: {op 'W'/'R', index, value, logical
    // device} with the emulated time of each access.  The status line shows
    // the writes; OLDBOX_PNP_JOURNAL=<file> dumps the whole journal.
    std::array<std::array<u8, 4>, 8192> pnp_log_{};
    std::array<double, 8192> pnp_log_time_{};
    u32 pnp_log_ring_ = 0;
    u64 tick_cycles_ = 0;  // CPU cycles seen by tick(), the journals' clock
    [[nodiscard]] double emulated_seconds() const {
        return double(tick_cycles_) / (double(u64(cpu_mhz_) * 1'000'000ull) + 1.0);
    }
    void pnp_journal(char op, u8 index, u8 value);
    // Journal of the card's own I/O ports (DSP, mixer, FM, MPU-401, EMU8000,
    // game port): {op 'W'/'R', port low, port high, value}.  The last 16384
    // accesses are kept, consecutive identical ones counted; OLDBOX_SB_JOURNAL
    // dumps the journal at exit.
    std::array<std::array<u8, 4>, 16384> sb_log_{};
    std::array<double, 16384> sb_log_time_{};
    std::array<u32, 16384> sb_log_count_{};  // repeats of the same access in a row
    u32 sb_log_ring_ = 0;
    void sb_journal(char op, u16 port, u8 value);
    [[nodiscard]] bool device_window(u16 port) const;
    [[nodiscard]] u8 io_read8_value(u16 port);
    void io_write8_value(u16 port, u8 value);

    // Mixer (CT1745).
    u8 mixer_index_ = 0;
    std::array<u8, 256> mixer_{};

    // MPU-401 UART.
    bool mpu_uart_ = false;
    std::vector<u8> mpu_rx_;
    u32 mpu_rx_pos_ = 0;
    std::vector<u8> mpu_tx_;
    u8 mpu_cmd_ = 0;
    u8 midi_status_ = 0;
    u8 midi_running_ = 0;
    std::array<u8, 2> midi_data_{};
    u8 midi_count_ = 0;
    bool midi_sysex_ = false;

    // OPL3-compatible FM synthesizer (separate module).
    Opl3 opl3_;

    // Internal 44100 Hz mix ring and resampler.
    std::array<i16, mix_ring_size * 2> mix_ring_{};
    u64 mix_generated_ = 0;
    double mix_pos_ = 0.0;
    // DAC samples produced by the DSP DMA engine.  DMA position and block
    // IRQs belong to emulated time, so tick() advances this queue even when
    // the host does not consume audio (headless); render() drains it.
    std::array<i16, mix_ring_size * 2> dac_ring_{};
    u64 dac_written_ = 0;
    u64 dac_read_ = 0;
    // FM is synthesized at tick time so register writes between host audio
    // callbacks retain their position in the audio timeline.
    std::array<i16, mix_ring_size * 2> fm_ring_{};
    u64 fm_written_ = 0;
    u64 fm_read_ = 0;
    u64 tick_acc_ = 0;
    // Shared clock ownership for DAC and FM; render-only callers use fallback.
    bool dma_tick_clocked_ = false;
    static constexpr u32 mix_block = 1024;
    std::array<i16, mix_block * 2> emu_scratch_{};
    std::array<i16, mix_block * 2> fm_scratch_{};
    // The FM chip synthesizes at twice the internal rate; render_fm_block()
    // decimates the oversampled chunk with a windowed-sinc FIR so synthesis
    // harmonics near/above the 44.1 kHz Nyquist roll off like the real
    // chip + analog output chain instead of folding back into the mix.
    static constexpr u32 fm_fir_taps = 64;
    std::array<i16, mix_block * 2 * 2> fm_os_scratch_{};
    std::array<i16, size_t(fm_fir_taps) * 2> fm_os_hist_{};  // interleaved
    u32 fm_os_pos_ = 0;   // oldest history entry
    u64 fm_os_count_ = 0; // oversampled frames pushed, for the 2:1 stride

    // Cached CT1745 gains.  Recomputing six pow() calls plus tanh() for
    // every internal sample was the main cause of audio underruns.
    float master_l_ = 1.0f, master_r_ = 1.0f;
    float voice_l_ = 1.0f, voice_r_ = 1.0f;
    float music_l_ = 1.0f, music_r_ = 1.0f;
    float out_gain_l_ = 1.0f, out_gain_r_ = 1.0f;

    // ISA PnP interface state (spec "Plug and Play ISA Specification" 1.0a).
    PnpState pnp_state_ = PnpState::wait_for_key;
    u8 pnp_index_ = 0;        // selected Plug and Play register
    u8 pnp_key_lfsr_ = 0x6a;  // initiation-key LFSR (appendix B.1)
    u32 pnp_key_bytes_ = 0;   // matched bytes of the 32-byte initiation key
    u8 pnp_csn_ = 0;
    u8 pnp_ld_number_ = 0;    // selected logical device (register 07h)
    u16 pnp_read_base_ = 0;   // READ_DATA port, 0 = uninitialized
    u32 pnp_serial_pos_ = 0;  // byte-serial pointer: 9 ID bytes + resource data
    u32 pnp_iso_bit_ = 0;     // next serial-identifier bit (0..71)
    bool pnp_iso_pair_ = false;          // first read of the 55/AA pair
    u8 pnp_iso_lfsr_ = 0x6a;             // checksum LFSR, reset by WAKE
    std::array<u8, 9> pnp_id_{};         // serial identifier with checksum
    std::vector<u8> pnp_resource_;       // EEPROM resource data
    std::array<PnpLogicalDevice, 4> pnp_ld_{};
    // Effective decode/resources follow the active logical devices.  LD0:
    // audio (DSP+mixer+FM alias), IO1 MPU-401, IO2 FM; LD1: EMU8000 ×3;
    // LD2: 3D Stereo Enhancement port; LD3: game port.
    u16 eff_sb_base_ = 0, eff_mpu_base_ = 0, eff_fm_base_ = 0;
    u16 eff_3d_base_ = 0, eff_game_base_ = 0;
    u8 eff_irq_ = 5, eff_dma8_ = 1, eff_dma16_ = 5;
    struct IoWindow { u16 base; u16 size; };
    std::vector<IoWindow> mapped_windows_;

    [[nodiscard]] u8 pnp_isolation_read();
    [[nodiscard]] u8 pnp_read_value();
    void pnp_wake(u8 csn);
    void pnp_config_control(u8 value);
    void pnp_ld_register_write(u8 reg, u8 value);
    [[nodiscard]] u8 pnp_ld_register_read(u8 reg) const;
    void pnp_load_power_up();
    // Rebuilds the bus I/O windows from the logical-device registers: the
    // card decodes exactly the ranges its active LDs claim.
    void apply_decode();
    void unmap_decode();
    // Updates the CT1745 interrupt/DMA view (registers 80h/81h) from the
    // effective wiring; mixer levels are untouched.
    void refresh_pnp_mixer_view();
    [[nodiscard]] bool emu_window_offset(u16 port, u16& offset) const;
    [[nodiscard]] static u8 lfsr_next(u8 lfsr) {
        return u8((lfsr >> 1) | ((((lfsr >> 1) ^ lfsr) & 0x01) << 7));
    }
    void build_serial_identifier();
    void build_resource_data();

    void dsp_reset();
    void dsp_write(u8 value);
    [[nodiscard]] u8 dsp_read();
    void dsp_execute();
    void dsp_queue(u8 value);
    void dsp_clear_output();
    void start_dma(u32 addr, u32 len, u8 mode);
    void stop_dma();
    void dma_block_end();
    void read_dma_frame(i16& l, i16& r);
    [[nodiscard]] std::optional<u8> fetch_dma_byte();
    [[nodiscard]] std::optional<u16> fetch_dma_word();
    void reset_mixer();
    void refresh_mixer_gains();
    [[nodiscard]] u8 mixer_read(u8 reg) const;
    void mixer_write(u8 reg, u8 value);
    void update_irq();
    void raise_irq(u8 source);
    void clear_irq(u8 source);
    void midi_feed(u8 byte);
    void midi_message(u8 status, u8 d1, u8 d2);
    void mix_internal(u32 frames);
    // Renders `frames` internal FM frames: synthesizes 2x oversampled at the
    // chip and decimates through the FIR into `out` (interleaved stereo).
    void render_fm_block(u32 frames, i16* out);
    void advance_dma(u32 frames);
    void advance_fm(u64 frames);
    void pop_dac(i16& l, i16& r);
    [[nodiscard]] float mixer_gain(u8 value, u8 maximum) const;
    [[nodiscard]] bool port_in_range(u16 port, u16 base, u16 size) const {
        return port >= base && u32(port) < u32(base) + size;
    }
};

} // namespace oldbox
