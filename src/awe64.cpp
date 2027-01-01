// Sound Blaster 16 / AWE64 card front end: DSP, mixer, MPU-401 and FM.
//
// References: Creative "Sound Blaster Series Hardware Programming Guide"
// (reset sequence, DSP command set, CT1745 mixer, MPU-401 UART mode) and the
// "AWE32/EMU8000 Programmer's Guide" for the wavetable block.  The AWE64
// Gold has no Yamaha YM3812/YMF262: its FM block is Creative CQM, a digital
// OPL3-compatible emulator.  The model below is a small original 2-operator
// FM approximation of that register interface, not a CQM or YMF262 clone; it
// is intentionally limited to what DOS AdLib games need.

#include "awe64.hpp"
#include "piix_dma.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <string_view>

namespace oldbox {
namespace {

constexpr float kInternalRate = 44100.0f;
constexpr float kTwoPi = 6.283185307179586f;

[[nodiscard]] float clampf(float v, float lo, float hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

[[nodiscard]] i16 clamp_i16(float v) {
    return i16(std::lround(clampf(v, -32768.0f, 32767.0f)));
}

[[nodiscard]] u32 adpcm_frame_count(u32 bytes, u8 bits, bool reference) {
    if (bytes == 0 || bits == 0) return 0;
    const u32 data_bytes = bytes - (reference ? 1u : 0u);
    return (reference ? 1u : 0u) + (data_bytes * 8u) / bits;
}

// 64-tap windowed-sinc low-pass for the 88.2 kHz -> 44.1 kHz FM decimation.
// Cutoff 16.5 kHz: synthesis harmonics above the 44.1 kHz Nyquist are
// attenuated before they can fold, and the 16-22 kHz range rolls off like
// the real chip through the card's analog output stage.
const std::array<float, 64>& fm_decim_fir() {
    static const std::array<float, 64> table = [] {
        std::array<float, 64> t{};
        constexpr u32 kTaps = 64;
        constexpr double kFc = 16500.0 / 88200.0;  // normalized cutoff
        double sum = 0.0;
        for (u32 i = 0; i < kTaps; ++i) {
            const double x = double(i) - double(kTaps - 1) / 2.0;
            const double sinc = x == 0.0 ? 2.0 * kFc
                : std::sin(2.0 * kTwoPi * kFc * x) / (kTwoPi * x);
            const double w = 0.54 - 0.46 *
                std::cos(kTwoPi * double(i) / double(kTaps - 1));
            t[i] = float(sinc * w);
            sum += t[i];
        }
        for (float& v : t) v = float(v / sum);
        return t;
    }();
    return table;
}

// Mixer level to linear gain.  The CT1745 uses 2 dB steps over 62 dB for
// the 5-bit controls, 4 dB steps over 60 dB for the compatibility controls
// and 6 dB steps over 18 dB for the PC-speaker control.
[[nodiscard]] float level_gain(u8 value, u8 maximum, float range_db) {
    if (maximum == 0 || value == 0) return 0.0f;
    if (value >= maximum) return 1.0f;
    return std::pow(10.0f, -range_db * (1.0f - float(value) / float(maximum)) / 20.0f);
}

} // namespace

Awe64::Awe64(Bus& bus, Dma& dma, const AudioConfig& cfg, u32 cpu_mhz, IrqFn irq)
    : bus_(bus), dma_(dma), cfg_(cfg), cpu_mhz_(cpu_mhz ? cpu_mhz : 233), irq_(std::move(irq)) {
    opl3_.set_cpu_mhz(cpu_mhz_);
    // FM synthesizes at twice the internal rate and is decimated by an FIR
    // low-pass in render_fm_block(); see the fm_os_* members in awe64.hpp.
    opl3_.set_sample_rate(u32(kInternalRate) * 2);
    build_serial_identifier();
    build_resource_data();
    reset();
    // The AWE64 Gold ROM dump is not available; use the 1 MiB E-mu GM
    // SoundFont shipped with the project.  A relative path is enough for
    // the normal run-from-the-repository layout, and the parent fallbacks
    // cover starting the binary from build/ or a preset directory.
    const std::array<std::string, 4> candidates = {
        cfg_.wavetable, "assets/audio/1mgm.sf2",
        "../assets/audio/1mgm.sf2", "../../assets/audio/1mgm.sf2"};
    for (const std::string& path : candidates) {
        if (!path.empty() && emu_.load_sf2_file(path)) break;
    }
}

Awe64::~Awe64() {
    unmap_decode();
    // Diagnostic dump of the PnP register journal (see pnp_journal()).
    if (const char* path = std::getenv("OLDBOX_PNP_JOURNAL"); path && *path) {
        if (FILE* f = std::fopen(path, "w")) {
            const u32 count = std::min<u32>(pnp_log_ring_, u32(pnp_log_.size()));
            for (u32 i = 0; i < count; ++i) {
                const u32 k = (pnp_log_ring_ - count + i) % u32(pnp_log_.size());
                const auto& e = pnp_log_[k];
                std::fprintf(f, "%10.3f %c %02X=%02X LD%u\n", pnp_log_time_[k], e[0], e[1], e[2], e[3]);
            }
            std::fclose(f);
        }
    }
    if (const char* path = std::getenv("OLDBOX_SB_JOURNAL"); path && *path) {
        if (FILE* f = std::fopen(path, "w")) {
            const u32 count = std::min<u32>(sb_log_ring_, u32(sb_log_.size()));
            for (u32 i = 0; i < count; ++i) {
                const u32 k = (sb_log_ring_ - count + i) % u32(sb_log_.size());
                std::fprintf(f, "%10.3f %c %03X=%02X  x%u\n", sb_log_time_[k], sb_log_[k][0],
                             unsigned(sb_log_[k][1]) | (unsigned(sb_log_[k][2]) << 8), sb_log_[k][3],
                             sb_log_count_[k]);
            }
            std::fclose(f);
        }
    }
}

void Awe64::sb_journal(char op, u16 port, u8 value) {
    const std::array<u8, 4> entry = {u8(op), u8(port), u8(port >> 8), value};
    // A driver polling one register thousands of times is one line: the
    // journal counts consecutive identical accesses instead of storing them.
    if (sb_log_ring_ != 0) {
        const u32 last = (sb_log_ring_ - 1) % u32(sb_log_.size());
        if (sb_log_[last] == entry) {
            ++sb_log_count_[last];
            return;
        }
    }
    const u32 k = sb_log_ring_ % u32(sb_log_.size());
    sb_log_[k] = entry;
    sb_log_count_[k] = 1;
    sb_log_time_[k] = emulated_seconds();
    ++sb_log_ring_;
}

bool Awe64::device_window(u16 port) const {
    const PnpLogicalDevice& audio = pnp_ld_[0];
    if (audio.active && eff_sb_base_ && port_in_range(port, eff_sb_base_, 0x10)) return true;
    if (audio.active && eff_mpu_base_ && port_in_range(port, eff_mpu_base_, 2)) return true;
    if (audio.active && eff_fm_base_ && port_in_range(port, eff_fm_base_, 4)) return true;
    u16 emu_off = 0;
    if (emu_window_offset(port, emu_off)) return true;
    if (pnp_ld_[2].active && eff_3d_base_ && port == eff_3d_base_) return true;
    return pnp_ld_[3].active && eff_game_base_ && port_in_range(port, eff_game_base_, 8);
}

void Awe64::pnp_journal(char op, u8 index, u8 value) {
    pnp_log_[pnp_log_ring_ % pnp_log_.size()] = {u8(op), index, value, u8(pnp_ld_number_)};
    pnp_log_time_[pnp_log_ring_ % pnp_log_time_.size()] = emulated_seconds();
    ++pnp_log_ring_;
}

void Awe64::reset_mixer() {
    mixer_.fill(0);
    // Fine-grained controls of figure 4-3 (Sound Blaster Hardware
    // Programming Guide, "CT1745 Mixer"): the 32-level volumes of registers
    // 30h-3Ah live in bits 7-3, the PC-speaker volume (3Bh) and the gains
    // (3Fh-42h) in bits 7-6, treble/bass (44h-47h) in bits 7-4, the switch
    // registers are right-aligned.  The CT1745 reset value is 24/31 (-14 dB)
    // for the main paths, but DOS software (Megafortress predates the SB16)
    // never programs the mixer and real installations normally leave it at
    // 0 dB via the Creative mixer utility.  Boot at full scale so OPL3 music
    // is audible without a separate mixer setup.
    mixer_[0x30] = 0xf8;
    mixer_[0x31] = 0xf8;
    mixer_[0x32] = 0xf8;
    mixer_[0x33] = 0xf8;
    mixer_[0x34] = 0xf8;
    mixer_[0x35] = 0xf8;
    // CD audio is an analog input from the drive's 4-pin cable.  Boot it at
    // 0 dB as well: DOS games often start a CD track without programming the
    // mixer, and a real installation leaves the Creative mixer at full scale.
    mixer_[0x36] = 0xf8; // CD input L
    mixer_[0x37] = 0xf8; // CD input R
    mixer_[0x38] = 0x00;
    mixer_[0x39] = 0x00;
    mixer_[0x3a] = 0x00;
    mixer_[0x3b] = 0x00;
    mixer_[0x3c] = 0x1f; // output switches: Line.L/R, CD.L/R, Mic
    mixer_[0x3d] = 0x15; // input L: Line.L, CD.L, Mic
    mixer_[0x3e] = 0x0b; // input R: Line.R, CD.R, Mic
    mixer_[0x3f] = 0x00;
    mixer_[0x40] = 0x00;
    mixer_[0x41] = 0x00;
    mixer_[0x42] = 0x00;
    mixer_[0x43] = 0x00;
    mixer_[0x44] = 0x80;
    mixer_[0x45] = 0x80;
    mixer_[0x46] = 0x80;
    mixer_[0x47] = 0x80;

    // The CT1745 interrupt/DMA view reports the card's current wiring.  On
    // the PnP board this is set by the configuration EEPROM (logical device
    // 0 registers); the registers themselves are read-only for software
    // (see mixer_write).
    refresh_pnp_mixer_view();
    mixer_[0x82] = 0;
    refresh_mixer_gains();
}

void Awe64::reset() {
    stop_dma();
    // RESET_DRV: enter Wait for Key with CSN 0, reload the power-up
    // resources from the configuration EEPROM and make the READ_DATA port
    // uninitialized (spec sections 4.3/4.4).  The PnP engine runs before
    // the DSP/mixer reset so the mixer reports the restored wiring.
    pnp_state_ = PnpState::wait_for_key;
    pnp_key_lfsr_ = 0x6a;
    pnp_key_bytes_ = 0;
    pnp_csn_ = 0;
    pnp_read_base_ = 0;
    pnp_ld_number_ = 0;
    pnp_serial_pos_ = 0;
    pnp_iso_bit_ = 0;
    pnp_iso_pair_ = false;
    pnp_iso_lfsr_ = 0x6a;
    pnp_load_power_up();
    apply_decode();
    reset_mixer();
    mixer_index_ = 0;
    if (irq_pending_) {
        irq_pending_ = false;
        if (irq_) irq_(eff_irq_, false);
    }
    irq_source_ = 0;
    dsp_reset();
    // Power-up contents of the 0Fh/0Eh/F9h register file (dsp_execute).
    dsp_regs_.fill(0x00);
    dsp_regs_[0x09] = 0xf8;
    dsp_f9_.fill(0x00);
    dsp_f9_[0x0e] = 0xff;
    dsp_f9_[0x0f] = 0x07;
    dsp_f9_[0x37] = 0x38;
    emu_.reset();
    sample_rate_ = 22050;
    sample_counter_ = 0;
    dma16_ = false;
    dma_auto_ = false;
    dma_paused_ = false;
    dma_running_ = false;
    dma_record_ = false;
    dma_stereo_ = false;
    dma_signed_ = false;
    dma_block_frames_ = 0;
    dma_frames_left_ = 0;
    dsp_block_size_ = 0;
    dma_addr_ = 0;
    dma_len_ = 0;
    dma_pos_ = 0;
    dma_phase_ = 0.0;
    dma_adpcm_bits_ = 0;
    dma_adpcm_ref_ = false;
    dma_adpcm_first_ = true;
    dma_adpcm_half_ = 0;
    dma_adpcm_byte_ = 0;
    dma_adpcm_acc_ = 0;
    dma_adpcm_bits_left_ = 0;
    direct_l_ = direct_r_ = 0;
    dma_prev_l_ = dma_prev_r_ = 0;
    dma_cur_l_ = dma_cur_r_ = 0;
    dac_lp1_l_ = dac_lp2_l_ = 0.0f;
    dac_lp1_r_ = dac_lp2_r_ = 0.0f;
    // Two cascaded one-pole sections at ~16 kHz (SB16 DSP analog output
    // stage) over the internal 44.1 kHz DAC stream.
    dac_lp_a_ = 1.0f - std::exp(-kTwoPi * 16000.0f / kInternalRate);
    direct_active_ = false;
    speaker_on_ = false;
    sb_uart_ = false;
    sb_midi_in_ = false;
    dsp_high_speed_ = false;
    midi_out_pending_ = false;
    dsp_time_constant_ = 0;
    rate_from_tc_ = false;
    dma_word_channel_ = false;
    silence_samples_ = 0;
    silence_irq_ = false;
    mpu_uart_ = false;
    mpu_rx_.clear();
    mpu_rx_pos_ = 0;
    mpu_tx_.clear();
    mpu_cmd_ = 0;
    midi_status_ = 0;
    midi_running_ = 0;
    midi_count_ = 0;
    midi_sysex_ = false;
    opl3_.reset();
    fm_os_hist_.fill(0);
    fm_os_pos_ = 0;
    fm_os_count_ = 0;
    mix_ring_.fill(0);
    mix_generated_ = 0;
    mix_pos_ = 0.0;
    dac_ring_.fill(0);
    dac_written_ = 0;
    dac_read_ = 0;
    fm_ring_.fill(0);
    fm_written_ = 0;
    fm_read_ = 0;
    tick_acc_ = 0;
    dma_tick_clocked_ = false;
}

void Awe64::dsp_reset() {
    ++dsp_resets_;
    stop_dma();
    reset_state_ = 0;
    dsp_ready_ = true;
    dsp_command_ = 0;
    dsp_params_needed_ = 0;
    dsp_params_.clear();
    dsp_clear_output();
    dsp_queue(0xaa);
    sample_rate_ = 22050;
    speaker_on_ = false;
    sb_uart_ = false;
    sb_midi_in_ = false;
    dsp_high_speed_ = false;
    midi_out_pending_ = false;
    rate_from_tc_ = false;
    silence_samples_ = 0;
    silence_irq_ = false;
    clear_irq(0x01);
    clear_irq(0x02);
}

void Awe64::dsp_clear_output() {
    dsp_out_.clear();
    dsp_out_pos_ = 0;
}

void Awe64::dsp_queue(u8 value) {
    if (dsp_out_.size() >= 1024) dsp_clear_output();
    dsp_out_.push_back(value);
}

u8 Awe64::dsp_read() {
    if (dsp_out_pos_ >= dsp_out_.size()) return 0xff;
    const u8 v = dsp_out_[dsp_out_pos_++];
    if (dsp_out_pos_ >= dsp_out_.size()) dsp_clear_output();
    return v;
}

void Awe64::dsp_write(u8 value) {
    // In high-speed DMA mode the DSP accepts no commands (a reset is
    // performed through port 2x6h instead).
    if (dsp_high_speed_) return;
    if (midi_out_pending_) {
        midi_out_pending_ = false;
        midi_feed(value);
        return;
    }
    if (sb_uart_) {
        midi_feed(value);
        return;
    }
    if (dsp_command_ == 0) {
        dsp_command_ = value;
        dsp_params_.clear();
        // Trace ring of the last commands (diagnostics: what the driver sent)
        last_cmds_[cmd_ring_ % 16] = value;
        ++cmd_ring_;
        u8 need = 0;
        if (value == 0x10 || value == 0x40 || value == 0x0f || value == 0xf9) {
            need = 1;
        } else if (value == 0x0e) {
            // 0Eh rr vv: register write (two parameters).
            need = 2;
        } else if (value == 0x14 || value == 0x16 || value == 0x17 || value == 0x24 ||
                   value == 0x74 || value == 0x75 || value == 0x76 || value == 0x77 ||
                   value == 0x41 || value == 0x42 || value == 0x48 || value == 0x80) {
            need = 2;
        } else if (value >= 0xb0 && value <= 0xcf) {
            // Bxh/Cxh: bMode, wLength.LowByte, wLength.HighByte.
            need = 3;
        }
        dsp_params_needed_ = need;
        if (need == 0) dsp_execute();
    } else {
        dsp_params_.push_back(value);
        if (u8(dsp_params_.size()) >= dsp_params_needed_) dsp_execute();
    }
}

void Awe64::dsp_execute() {
    const u8 cmd = dsp_command_;
    const auto p = [&](std::size_t i) -> u8 { return i < dsp_params_.size() ? dsp_params_[i] : 0; };

    switch (cmd) {
    case 0x10: // direct 8-bit DAC
        direct_l_ = i16((int(p(0)) - 128) << 8);
        direct_r_ = direct_l_;
        direct_active_ = true;
        break;
    case 0x14: { // 8-bit single-cycle output
        const u32 frames = (u32(p(0)) | (u32(p(1)) << 8)) + 1;
        start_dma(0, frames, 0x00);
        break;
    }
    case 0x1c: { // 8-bit auto-init output
        const u32 frames = u32(dsp_block_size_) + 1;
        start_dma(0, frames, 0x01);
        break;
    }
    case 0x24: { // 8-bit single-cycle input (record silence)
        const u32 frames = (u32(p(0)) | (u32(p(1)) << 8)) + 1;
        start_dma(0, frames, 0x80);
        break;
    }
    case 0x2c: { // 8-bit auto-init input
        const u32 frames = u32(dsp_block_size_) + 1;
        start_dma(0, frames, 0x81);
        break;
    }
    case 0x20: // direct 8-bit ADC, no analog input modelled
        dsp_queue(0x80);
        break;
    case 0x40: { // time constant (re-applied when the DMA mode is known)
        dsp_time_constant_ = p(0);
        rate_from_tc_ = true;
        const u32 divisor = 65536u - (u32(dsp_time_constant_) << 8);
        const u32 channels = dma_stereo_ ? 2u : 1u;
        if (divisor > 0) {
            const u32 rate = 256000000u / (divisor * channels);
            sample_rate_ = std::clamp(rate, 5000u, 45000u);
        }
        break;
    }
    case 0x41: // output sample rate
    case 0x42: { // input sample rate
        const u32 rate = (u32(p(0)) << 8) | p(1);
        sample_rate_ = std::clamp(rate, 5000u, 45000u);
        rate_from_tc_ = false;
        break;
    }
    case 0x48:
        dsp_block_size_ = u16(p(0)) | (u16(p(1)) << 8);
        break;
    case 0x80:
        silence_samples_ = (u32(p(0)) | (u32(p(1)) << 8)) + 1;
        silence_irq_ = true;
        break;
    case 0x90: // high speed 8-bit auto-init output
        dsp_high_speed_ = true;
        start_dma(0, u32(dsp_block_size_) + 1, 0x01);
        break;
    case 0x91: // high speed 8-bit single-cycle output
        dsp_high_speed_ = true;
        start_dma(0, u32(dsp_block_size_) + 1, 0x00);
        break;
    case 0x98: // high speed 8-bit auto-init input
        dsp_high_speed_ = true;
        start_dma(0, u32(dsp_block_size_) + 1, 0x81);
        break;
    case 0x99: // high speed 8-bit single-cycle input
        dsp_high_speed_ = true;
        start_dma(0, u32(dsp_block_size_) + 1, 0x80);
        break;
    case 0xd0:
        if (!dma16_) {
            dma_paused_ = true;
            dma_.set_dreq(dma_channel_, false);
        }
        break;
    case 0xd1:
        speaker_on_ = true;
        break;
    case 0xd3:
        speaker_on_ = false;
        break;
    case 0xd4:
        if (!dma16_) {
            dma_paused_ = false;
            if (dma_running_) dma_.set_dreq(dma_channel_, true);
        }
        break;
    case 0xd5:
        if (dma16_) {
            dma_paused_ = true;
            dma_.set_dreq(dma_channel_, false);
        }
        break;
    case 0xd6:
        if (dma16_) {
            dma_paused_ = false;
            if (dma_running_) dma_.set_dreq(dma_channel_, true);
        }
        break;
    case 0xd8:
        dsp_queue(speaker_on_ ? 0xff : 0x00);
        break;
    case 0xd9:
        if (dma16_) dma_exit_auto_ = true;
        break;
    case 0xda:
        if (!dma16_) dma_exit_auto_ = true;
        break;
    case 0xe0: // DSP test
    case 0xe2: // identify (SB16/AWE compatibility helper)
        dsp_queue(0xaa);
        break;
    case 0xe1: // version
        dsp_queue(dsp_version_major_);
        dsp_queue(dsp_version_minor_);
        break;
    case 0xe3:
        // DSP copyright string.  Not in the Sound Blaster Hardware
        // Programming Guide; the Creative AWE64 Gold driver (SB16.VXD on the
        // AWE64G CD) sends E3h right after the E1h version check and polls
        // 2xEh for the reply, with the string it expects embedded in the
        // driver at offset 53604.  Without the reply the driver polls the
        // data-available status 512 times, reports "Dynamic init success" and
        // never exposes the wave device (traced with OLDBOX_SB_JOURNAL).
        for (const char c : std::string_view("COPYRIGHT (C) CREATIVE TECHNOLOGY LTD, 1992."))
            dsp_queue(u8(c));
        dsp_queue(0x00);  // NUL terminator: the driver polls one byte past the text
        break;
    case 0x0f: // read register rr (evidence: the comment at case 0xf9)
        dsp_queue(dsp_regs_[p(0)]);
        break;
    case 0x0e: // write register rr = vv
        dsp_regs_[p(0)] = p(1);
        break;
    case 0xf9:
        // Read-only table behind F9h rr.  Neither this nor 0Fh rr / 0Eh rr vv
        // is in the Sound Blaster Hardware Programming Guide; the evidence is
        // Creative's own AWE64 Gold driver (SB16.VXD on the AWE64G CD,
        // disassembled from the loaded image).  Its DSP reset reads 0Fh 05h
        // and writes the value back with bits 0-1 set; its device init ends
        // with a chip check that answers 0Fh 09h with F8h and then F9h with
        // 0Eh, 0Fh, 0Bh, 23h, 24h, 2Bh, 2Ch, 2Dh, 37h expecting FFh, 07h, six
        // times 00h and 38h.  On any mismatch (or a timeout) the PnP config
        // handler removes the device and returns CONFIGMG error 13h: Windows
        // then loads neither sb16snd.drv nor sbfm.drv, which is exactly what
        // the journal showed before this table existed.  0Fh 06h/08h/10h/83h
        // are read-modify-written by the same driver and need only storage.
        dsp_queue(dsp_f9_[p(0)]);
        break;
    case 0x30: // MIDI input, polling
        sb_midi_in_ = true;
        break;
    case 0x31: // MIDI input, interrupt
        sb_midi_in_ = true;
        break;
    case 0x32: // MIDI output (polling/interrupt variants)
    case 0x33:
    case 0x38:
        midi_out_pending_ = true;
        break;
    case 0x34: // UART MIDI, polling
    case 0x36: // UART MIDI, polling with time stamp
        sb_uart_ = true;
        sb_midi_in_ = true;
        break;
    case 0x35: // UART MIDI, interrupt
    case 0x37: // UART MIDI, interrupt with time stamp
        sb_uart_ = true;
        sb_midi_in_ = true;
        break;
    case 0x16:
    case 0x17:
    case 0x74:
    case 0x75:
    case 0x76:
    case 0x77: {
        const u32 bytes = (u32(p(0)) | (u32(p(1)) << 8)) + 1;
        const u8 bits = (cmd == 0x16 || cmd == 0x17)
                            ? 2
                            : ((cmd == 0x74 || cmd == 0x75) ? 4 : 3);
        const bool reference = (cmd == 0x17 || cmd == 0x75 || cmd == 0x77);
        dma_adpcm_bits_ = bits;
        dma_adpcm_ref_ = reference;
        dma_adpcm_first_ = true;
        dma_adpcm_half_ = 0;
        dma_adpcm_byte_ = 0;
        dma_adpcm_acc_ = 0;
        dma_adpcm_bits_left_ = 0;
        dma_adpcm_step_ = 16;
        dma_adpcm_sample_ = 0;
        start_dma(0, adpcm_frame_count(bytes, bits, reference), 0x40);
        break;
    }
    case 0x1f:
    case 0x7d:
    case 0x7f: {
        const u32 bytes = u32(dsp_block_size_) + 1;
        const u8 bits = cmd == 0x1f ? 2 : (cmd == 0x7d ? 4 : 3);
        dma_adpcm_bits_ = bits;
        dma_adpcm_ref_ = true;
        dma_adpcm_first_ = true;
        dma_adpcm_half_ = 0;
        dma_adpcm_byte_ = 0;
        dma_adpcm_acc_ = 0;
        dma_adpcm_bits_left_ = 0;
        dma_adpcm_step_ = 16;
        dma_adpcm_sample_ = 0;
        start_dma(0, adpcm_frame_count(bytes, bits, true), 0x41);
        break;
    }
    default:
        if (cmd >= 0xb0 && cmd <= 0xcf) {
            const bool is16 = cmd < 0xc0;
            const bool input = (cmd & 0x08) != 0;   // D3: A/D
            const bool auto_init = (cmd & 0x04) != 0; // D2: auto-init
            const u8 mode = p(0);
            const u32 count = (u32(p(1)) | (u32(p(2)) << 8)) + 1;
            // The transfer count is expressed in single-sample units: bytes
            // for 8-bit, words for 16-bit, in total (not per channel), so a
            // stereo block holds count/2 frames.  DMX (DOOM) programs 8-bit
            // stereo with count 256 and refills 256 bytes per interrupt;
            // counting frames made our interrupt fire every 512 bytes and the
            // mixer permanently under-ran, replaying half the ring as stale
            // init silence (audible as a garbled reverb on every effect).
            const u32 frames = count / ((mode & 0x20) ? 2u : 1u);
            u8 flags = is16 ? 0x02 : 0x00;
            if (auto_init) flags |= 0x01;
            if (mode & 0x20) flags |= 0x04; // stereo
            if (mode & 0x10) flags |= 0x08; // signed
            if (input) flags |= 0x80;
            start_dma(0, frames, flags);
        }
        break;
    }

    dsp_command_ = 0;
    dsp_params_needed_ = 0;
    dsp_params_.clear();
}

void Awe64::start_dma(u32 addr, u32 len, u8 mode) {
    direct_active_ = false;
    silence_samples_ = 0;
    if ((mode & 0x40) == 0) dma_adpcm_bits_ = 0;
    dma16_ = (mode & 0x02) != 0;
    dma_auto_ = (mode & 0x01) != 0;
    dma_record_ = (mode & 0x80) != 0;
    dma_stereo_ = (mode & 0x04) != 0;
    dma_signed_ = (mode & 0x08) != 0;
    dma_channel_ = dma16_ ? eff_dma16_ : eff_dma8_;
    dma_word_channel_ = dma16_ && dma_channel_ >= 4;
    if (rate_from_tc_) {
        const u32 divisor = 65536u - (u32(dsp_time_constant_) << 8);
        const u32 channels = dma_stereo_ ? 2u : 1u;
        if (divisor > 0) {
            const u32 rate = 256000000u / (divisor * channels);
            sample_rate_ = std::clamp(rate, 5000u, 45000u);
        }
    }
    dma_block_frames_ = len ? len : 1;
    dma_frames_left_ = dma_block_frames_;
    dma_addr_ = addr;
    dma_len_ = len;
    dma_pos_ = 0;
    dma_phase_ = 0.0;
    dma_prev_l_ = dma_prev_r_ = 0;
    dma_cur_l_ = dma_cur_r_ = 0;
    dma_paused_ = false;
    dma_running_ = true;
    ++dma_starts_;
    dma_exit_auto_ = false;
    dma_.acknowledge(dma_channel_);
    dma_.set_dreq(dma_channel_, true);
}

void Awe64::stop_dma() {
    if (dma_running_) dma_.set_dreq(dma_channel_, false);
    dma_running_ = false;
    dma_paused_ = false;
    dma_frames_left_ = 0;
}

void Awe64::dma_block_end() {
    dma_.acknowledge(dma_channel_);
    raise_irq(dma16_ ? 0x02 : 0x01);
    if (dma_auto_ && !dma_exit_auto_) {
        dma_frames_left_ = dma_block_frames_;
        dma_pos_ = 0;
        if (dma_adpcm_bits_ != 0) {
            dma_adpcm_first_ = true;
            dma_adpcm_half_ = 0;
            dma_adpcm_byte_ = 0;
            dma_adpcm_acc_ = 0;
            dma_adpcm_bits_left_ = 0;
            dma_adpcm_step_ = 16;
            dma_adpcm_sample_ = 0;
        }
        dma_.set_dreq(dma_channel_, true);
    } else {
        dma_running_ = false;
        dma_paused_ = false;
        dsp_high_speed_ = false;
        dma_.set_dreq(dma_channel_, false);
    }
}

std::optional<u16> Awe64::fetch_dma_word() {
    if (auto w = dma_.read_word16(dma_channel_)) {
        dma_pos_ += 2;
        return w;
    }
    if (dma_addr_ != 0) {
        const u16 v = bus_.read16(dma_addr_);
        dma_addr_ += 2;
        dma_pos_ += 2;
        return v;
    }
    return std::nullopt;
}

std::optional<u8> Awe64::fetch_dma_byte() {
    if (auto b = dma_.read_byte(dma_channel_)) {
        ++dma_pos_;
        return b;
    }
    // Fallback for configurations where the DMA controller has not been
    // programmed (unit tests, or a driver that only set up the DSP block).
    if (dma_addr_ != 0) {
        const u8 v = bus_.read8(dma_addr_);
        ++dma_addr_;
        ++dma_pos_;
        return v;
    }
    return std::nullopt;
}

void Awe64::read_dma_frame(i16& l, i16& r) {
    l = 0;
    r = 0;
    if (silence_samples_ > 0) {
        --silence_samples_;
        l = r = 0;
        if (silence_samples_ == 0 && silence_irq_) {
            silence_irq_ = false;
            raise_irq(0x01);
        }
    } else if (!dma_running_ || dma_paused_) {
        l = direct_l_;
        r = direct_r_;
    } else {
        dma_phase_ += double(sample_rate_) / double(kInternalRate);
        if (dma_phase_ > 64.0) dma_phase_ = 64.0;

        while (dma_phase_ >= 1.0) {
            dma_phase_ -= 1.0;
            // Advance the interpolation window: the previously newest guest frame
            // becomes the reference for the linear ramp (see the tail of this
            // function).
            dma_prev_l_ = dma_cur_l_;
            dma_prev_r_ = dma_cur_r_;

            if (dma_record_) {
                // No analog input is modelled; consume the programmed byte count
                // and feed the PCM midpoint back to the DMA controller.
                const u8 channels = dma_stereo_ ? 2 : 1;
                if (dma16_) {
                    const u16 silence = dma_signed_ ? 0x0000u : 0x8000u;
                    for (u8 i = 0; i < channels; ++i) {
                        if (dma_word_channel_) {
                            dma_.write_word16(dma_channel_, silence);
                        } else {
                            dma_.write_byte(dma_channel_, u8(silence & 0xff));
                            dma_.write_byte(dma_channel_, u8(silence >> 8));
                        }
                    }
                } else {
                    const u8 silence = dma_signed_ ? 0x00 : 0x80;
                    for (u8 i = 0; i < channels; ++i)
                        dma_.write_byte(dma_channel_, silence);
                }
            } else if (dma_adpcm_bits_ != 0) {
                const u8 bits = dma_adpcm_bits_;
                bool have = true;
                if (dma_adpcm_first_ && dma_adpcm_ref_) {
                    const auto byte = fetch_dma_byte();
                    if (!byte) {
                        have = false;
                    } else {
                        dma_adpcm_first_ = false;
                        dma_adpcm_sample_ = (int(*byte) - 128) << 8;
                        dma_adpcm_half_ = 0;
                        dma_adpcm_acc_ = 0;
                        dma_adpcm_bits_left_ = 0;
                    }
                } else {
                    int nibble = 0;
                    if (bits == 4) {
                        if (dma_adpcm_half_ == 0) {
                            const auto byte = fetch_dma_byte();
                            if (!byte) {
                                have = false;
                            } else {
                                dma_adpcm_byte_ = *byte;
                                nibble = dma_adpcm_byte_ & 0x0f;
                                dma_adpcm_half_ = 1;
                            }
                        } else {
                            nibble = (dma_adpcm_byte_ >> 4) & 0x0f;
                            dma_adpcm_half_ = 0;
                        }
                    } else {
                        // 2/3-bit Creative ADPCM packs samples LSB-first into a
                        // continuous bit stream: 4 samples per byte for 2-bit and
                        // 8 samples per 3 bytes for 3-bit data.
                        while (dma_adpcm_bits_left_ < bits) {
                            const auto byte = fetch_dma_byte();
                            if (!byte) {
                                have = false;
                                break;
                            }
                            dma_adpcm_acc_ |= u32(*byte) << dma_adpcm_bits_left_;
                            dma_adpcm_bits_left_ += 8;
                        }
                        if (have) {
                            const u32 mask = (1u << bits) - 1u;
                            nibble = int(dma_adpcm_acc_ & mask);
                            dma_adpcm_acc_ >>= bits;
                            dma_adpcm_bits_left_ -= bits;
                        }
                    }
                    if (have) {
                        const int sign = nibble & (1 << (bits - 1));
                        const int mag = nibble & ((1 << (bits - 1)) - 1);
                        const int delta = mag * int(dma_adpcm_step_);
                        dma_adpcm_sample_ += sign ? -delta : delta;
                        dma_adpcm_sample_ = std::clamp(dma_adpcm_sample_, -32768, 32767);
                        if (mag >= ((1 << (bits - 1)) - 1))
                            dma_adpcm_step_ = u8(std::min(4096, int(dma_adpcm_step_) + int(dma_adpcm_step_) / 4));
                        else
                            dma_adpcm_step_ = u8(std::max(8, int(dma_adpcm_step_) - int(dma_adpcm_step_) / 8));
                    }
                }
                dma_cur_l_ = dma_cur_r_ = have ? clamp_i16(float(dma_adpcm_sample_)) : i16(0);
            } else if (dma16_) {
                i16 left = 0, right = 0;
                auto get16 = [&](i16& out) {
                    std::optional<u16> raw;
                    if (dma_word_channel_) {
                        raw = fetch_dma_word();
                    } else {
                        const auto lo = fetch_dma_byte();
                        const auto hi = fetch_dma_byte();
                        if (lo && hi) raw = u16(u16(*lo) | (u16(*hi) << 8));
                    }
                    if (!raw) {
                        out = 0;
                        return;
                    }
                    if (dma_signed_) out = i16(*raw);
                    else out = i16(int(*raw) - 32768);
                };
                get16(left);
                if (dma_stereo_) get16(right);
                else right = left;
                dma_cur_l_ = left;
                dma_cur_r_ = right;
            } else {
                i16 left = 0, right = 0;
                auto get8 = [&](i16& out) {
                    const auto b = fetch_dma_byte();
                    if (!b) {
                        out = 0;
                        return;
                    }
                    if (dma_signed_) out = i16(int(i8(*b)) << 8);
                    else out = i16((int(*b) - 128) << 8);
                };
                get8(left);
                if (dma_stereo_) get8(right);
                else right = left;
                dma_cur_l_ = left;
                dma_cur_r_ = right;
            }

            // The 8237 terminal count and the DSP block boundary normally
            // coincide; honour the DMA controller if it finishes first.
            if (!dma_record_ && dma_adpcm_bits_ == 0 &&
                dma_.terminal_count(dma_channel_) && dma_frames_left_ > 1) {
                // ADPCM packs several output samples into one DMA byte, so its
                // DSP block ends on the decoded frame count, not on the byte TC.
                dma_frames_left_ = 1;
            }
            if (dma_frames_left_ > 0) {
                --dma_frames_left_;
                if (dma_frames_left_ == 0) {
                    dma_block_end();
                    break;
                }
            }
        }
        // DAC output: linear interpolation between the two latest guest frames
        // at the fractional clock position.  The old zero-order hold repeated
        // each guest frame 44100/sample_rate times, which mirrors every guest
        // band around its own Nyquist (an 11 kHz effect reappears at ~11 kHz)
        // and reads as a harsh metallic ring.  Only the output values change:
        // the number of DMA bytes consumed and the block/IRQ timing stay exact.
        const float frac = float(dma_phase_);
        l = clamp_i16(float(dma_prev_l_) +
                      (float(dma_cur_l_) - float(dma_prev_l_)) * frac);
        r = clamp_i16(float(dma_prev_r_) +
                      (float(dma_cur_r_) - float(dma_prev_r_)) * frac);
        // Optional raw stereo PCM capture of the DAC stream before the output
        // low-pass, for audio debugging/regression comparisons:
        // OLDBOX_DAC_DUMP=/path/to/capture.pcm (44100 Hz, S16LE, interlaced).
        static std::FILE* dac_dump = [] {
            if (const char* p = std::getenv("OLDBOX_DAC_DUMP")) return std::fopen(p, "wb");
            return static_cast<std::FILE*>(nullptr);
        }();
        if (dac_dump) {
            const i16 pair[2] = {l, r};
            std::fwrite(pair, 2, 2, dac_dump);
        }
        // SB16 DSP analog output stage: a gentle ~16 kHz rolloff on the DMA
        // playback stream.  Filtering lives on the frame-production path
        // (this function runs from emulated time), so it cannot smear audio
        // past the frames the sources actually produced.  The direct-DAC and
        // silence-command paths stay exact per-sample.
        dac_lp1_l_ += dac_lp_a_ * (float(l) - dac_lp1_l_);
        dac_lp2_l_ += dac_lp_a_ * (dac_lp1_l_ - dac_lp2_l_);
        dac_lp1_r_ += dac_lp_a_ * (float(r) - dac_lp1_r_);
        dac_lp2_r_ += dac_lp_a_ * (dac_lp1_r_ - dac_lp2_r_);
        l = clamp_i16(dac_lp2_l_);
        r = clamp_i16(dac_lp2_r_);
    }
}

void Awe64::raise_irq(u8 source) {
    irq_source_ |= source;
    mixer_[0x82] = irq_source_;
    update_irq();
}

void Awe64::clear_irq(u8 source) {
    irq_source_ &= u8(~source);
    mixer_[0x82] = irq_source_;
    update_irq();
}

void Awe64::update_irq() {
    const bool pending = irq_source_ != 0;
    if (pending != irq_pending_) {
        irq_pending_ = pending;
        if (irq_) irq_(eff_irq_, pending);
    }
}

u8 Awe64::mixer_read(u8 reg) const {
    if (reg == 0x82) return irq_source_;
    // 0x04/0x22/0x26/0x28/0x2E and 0x0A are compatibility views of the
    // fine 5-bit controls, not independent registers.
    switch (reg) {
    // The 4-bit level is the upper half of the 5-bit one (bits 7-4 of the
    // fine register), so no scaling is involved.
    case 0x04: return u8((mixer_[0x32] & 0xf0) | (mixer_[0x33] >> 4));
    case 0x22: return u8((mixer_[0x30] & 0xf0) | (mixer_[0x31] >> 4));
    case 0x26: return u8((mixer_[0x34] & 0xf0) | (mixer_[0x35] >> 4));
    case 0x28: return u8((mixer_[0x36] & 0xf0) | (mixer_[0x37] >> 4));
    case 0x2E: return u8((mixer_[0x38] & 0xf0) | (mixer_[0x39] >> 4));
    case 0x0A: return u8((u32(mixer_[0x3A] >> 3) * 7u + 15u) / 31u);
    default: return mixer_[reg];
    }
}

void Awe64::mixer_write(u8 reg, u8 value) {
    switch (reg) {
    case 0x00:
        reset_mixer();
        break;
    case 0x80:
    case 0x81:
        break; // AWE64 is a PnP board: IRQ/DMA setup is read-only
    case 0x82:
        break; // interrupt status is read-only
    // CT1345-compatible registers are views of the fine controls (guide
    // section "Registers 0x04, 0x0A, 0x22, 0x26, 0x28, 0x2E"): a write lands
    // in bits 7-3 of the paired 32-level registers.
    case 0x04:
        mixer_[0x32] = value & 0xf0;
        mixer_[0x33] = u8((value & 0x0f) << 4);
        break;
    case 0x22:
        mixer_[0x30] = value & 0xf0;
        mixer_[0x31] = u8((value & 0x0f) << 4);
        break;
    case 0x26:
        mixer_[0x34] = value & 0xf0;
        mixer_[0x35] = u8((value & 0x0f) << 4);
        break;
    case 0x28:
        mixer_[0x36] = value & 0xf0;
        mixer_[0x37] = u8((value & 0x0f) << 4);
        break;
    case 0x2E:
        mixer_[0x38] = value & 0xf0;
        mixer_[0x39] = u8((value & 0x0f) << 4);
        break;
    case 0x0A:
        mixer_[0x3A] = u8(((u32(value & 0x07) * 31u + 3u) / 7u) << 3);
        break;
    case 0x30: case 0x31: case 0x32: case 0x33: case 0x34: case 0x35:
    case 0x36: case 0x37: case 0x38: case 0x39: case 0x3A:
        mixer_[reg] = value & 0xf8;
        break;
    case 0x3B: mixer_[reg] = value & 0xc0; break;
    case 0x3C: mixer_[reg] = value & 0x1f; break;
    case 0x3D: case 0x3E: mixer_[reg] = value & 0x7f; break;
    case 0x3F: case 0x40: case 0x41: case 0x42: mixer_[reg] = value & 0xc0; break;
    case 0x43: mixer_[reg] = value & 0x01; break;
    case 0x44: case 0x45: case 0x46: case 0x47: mixer_[reg] = value & 0xf0; break;
    default: mixer_[reg] = value; break;
    }
    refresh_mixer_gains();
}

float Awe64::mixer_gain(u8 value, u8 maximum) const {
    const float range = maximum == 31 ? 62.0f : (maximum == 15 ? 60.0f : 18.0f);
    return level_gain(value, maximum, range);
}

void Awe64::refresh_mixer_gains() {
    // The CT1745 paths are static between mixer writes.  Caching them keeps
    // the per-sample mixer to one multiply/add per source instead of six
    // pow() calls, which is what made the audio thread miss its deadline.
    master_l_ = mixer_gain(mixer_[0x30] >> 3, 31);
    master_r_ = mixer_gain(mixer_[0x31] >> 3, 31);
    voice_l_ = mixer_gain(mixer_[0x32] >> 3, 31);
    voice_r_ = mixer_gain(mixer_[0x33] >> 3, 31);
    music_l_ = mixer_gain(mixer_[0x34] >> 3, 31);
    music_r_ = mixer_gain(mixer_[0x35] >> 3, 31);
    // Output gain, figure 4-3: 2 bits in D7-D6, 0 to 18 dB in 6 dB steps.
    out_gain_l_ = std::pow(10.0f, 6.0f * float(mixer_[0x41] >> 6) / 20.0f);
    out_gain_r_ = std::pow(10.0f, 6.0f * float(mixer_[0x42] >> 6) / 20.0f);
}

void Awe64::midi_feed(u8 byte) {
    if (byte >= 0xf8) return; // real-time messages are ignored
    if (byte & 0x80) {
        if (byte == 0xf0) {
            midi_sysex_ = true;
            midi_status_ = 0;
            midi_running_ = 0;
            midi_count_ = 0;
            return;
        }
        if (byte == 0xf7) {
            midi_sysex_ = false;
            return;
        }
        if (byte < 0xf0) {
            midi_status_ = byte;
            midi_running_ = byte;
            midi_count_ = 0;
        } else {
            midi_status_ = 0;
        }
        return;
    }
    if (midi_sysex_) return;

    const u8 status = midi_status_ ? midi_status_ : midi_running_;
    if (status == 0) return;
    if (midi_count_ < 2) midi_data_[midi_count_++] = byte;
    const u8 type = status & 0xf0;
    const u8 need = (type == 0xc0 || type == 0xd0) ? 1 : 2;
    if (midi_count_ >= need) {
        midi_message(status, midi_data_[0], need > 1 ? midi_data_[1] : 0);
        midi_count_ = 0;
    }
}

void Awe64::midi_message(u8 status, u8 d1, u8 d2) {
    const u32 ch = status & 0x0f;
    switch (status & 0xf0) {
    case 0x80:
        emu_.note_off(ch, d1);
        break;
    case 0x90:
        if (d2 == 0) emu_.note_off(ch, d1);
        else emu_.note_on(ch, d1, d2);
        break;
    case 0xa0:
        break;
    case 0xb0:
        if (d1 == 123 || d1 == 120) emu_.all_notes_off(ch);
        else emu_.control_change(ch, d1, d2);
        break;
    case 0xc0:
        emu_.program_change(ch, d1);
        break;
    case 0xd0:
        break;
    case 0xe0: {
        const int bend = (int(d2) << 7 | int(d1)) - 8192;
        emu_.pitch_bend(ch, bend);
        break;
    }
    default:
        break;
    }
}

void Awe64::advance_dma(u32 frames) {
    while (frames--) {
        i16 l = 0, r = 0;
        read_dma_frame(l, r);
        const u32 idx = u32(dac_written_ & (mix_ring_size - 1));
        dac_ring_[size_t(idx) * 2] = l;
        dac_ring_[size_t(idx) * 2 + 1] = r;
        ++dac_written_;
        // Headless runs never drain this queue; keep the newest samples and
        // let the old ones go instead of growing without bound.  DMA position,
        // block completion and IRQs still advance with emulated time.
        if (dac_written_ - dac_read_ > mix_ring_size)
            dac_read_ = dac_written_ - mix_ring_size;
    }
}

void Awe64::render_fm_block(u32 frames, i16* out) {
    // Synthesize at twice the internal rate, then decimate through the FIR.
    // On a real card the YMF262 is clocked near 49.7 kHz and its output
    // passes the analog low-pass of the SB chain; synthesizing directly at
    // 44.1 kHz folded every harmonic above 22.05 kHz back into the audible
    // band, which read as a harsh fizz over FM music (worst with the high
    // feedback voices DOS drivers use).
    opl3_.render(fm_os_scratch_.data(), frames * 2);
    const std::array<float, 64>& taps = fm_decim_fir();
    for (u32 i = 0; i < frames * 2; ++i) {
        const u32 p = fm_os_pos_;
        fm_os_hist_[size_t(p) * 2] = fm_os_scratch_[size_t(i) * 2];
        fm_os_hist_[size_t(p) * 2 + 1] = fm_os_scratch_[size_t(i) * 2 + 1];
        fm_os_pos_ = p + 1 == fm_fir_taps ? 0 : p + 1;
        ++fm_os_count_;
        // One output frame per two oversampled frames; the FIR window is
        // consumed oldest-first with h[0] on the newest sample.
        if ((fm_os_count_ & 1u) != 0) continue;
        float l = 0.0f, r = 0.0f;
        u32 idx = fm_os_pos_;
        for (u32 t = 0; t < fm_fir_taps; ++t) {
            const float w = taps[fm_fir_taps - 1u - t];
            l += float(fm_os_hist_[size_t(idx) * 2]) * w;
            r += float(fm_os_hist_[size_t(idx) * 2 + 1]) * w;
            idx = idx + 1 == fm_fir_taps ? 0 : idx + 1;
        }
        out[size_t(i / 2) * 2] = clamp_i16(l);
        out[size_t(i / 2) * 2 + 1] = clamp_i16(r);
    }
}

void Awe64::advance_fm(u64 frames) {
    // Discard old queued audio when headless, but synthesize every elapsed
    // frame so envelopes, oscillators and LFOs never stop at the queue limit.
    while (frames) {
        const u32 n = u32(std::min<u64>(frames, mix_block));
        render_fm_block(n, fm_scratch_.data());
        for (u32 i = 0; i < n; ++i) {
            const u32 idx = u32(fm_written_ & (mix_ring_size - 1));
            fm_ring_[size_t(idx) * 2] = fm_scratch_[size_t(i) * 2];
            fm_ring_[size_t(idx) * 2 + 1] = fm_scratch_[size_t(i) * 2 + 1];
            ++fm_written_;
            if (fm_written_ - fm_read_ > mix_ring_size)
                fm_read_ = fm_written_ - mix_ring_size;
        }
        frames -= n;
    }
}

void Awe64::pop_dac(i16& l, i16& r) {
    if (dac_read_ < dac_written_) {
        const u32 idx = u32(dac_read_ & (mix_ring_size - 1));
        l = dac_ring_[size_t(idx) * 2];
        r = dac_ring_[size_t(idx) * 2 + 1];
        ++dac_read_;
        return;
    }
    if (dma_tick_clocked_) {
        // The engine is advanced by tick().  If the host top-up asks for
        // more samples than emulated time has produced, output silence
        // rather than double-advancing DMA and firing block IRQs early.
        l = 0;
        r = 0;
        return;
    }
    // render() called without a preceding tick() (unit tests do this):
    // generate the DAC sample on demand.
    l = 0;
    r = 0;
    read_dma_frame(l, r);
}

void Awe64::mix_internal(u32 frames) {
    // Block synthesis: EMU8000 renders here; tick-clocked FM drains its queue.
    // The CT1745 mixer and the DSP DAC are then applied per sample.
    // Previously render_internal_frame() called both synthesizers one sample
    // at a time and recomputed every mixer gain (and a tanh) per sample,
    // which could not keep up with the audio device.
    // Mixer maximum is unity.  An additional fixed boost clips normal PCM
    // and loud FM/voice combinations before they reach the host volume control.
    while (frames) {
        const u32 n = std::min(frames, mix_block);
        emu_.render(emu_scratch_.data(), n, 44100);
        if (!dma_tick_clocked_) render_fm_block(n, fm_scratch_.data());
        for (u32 i = 0; i < n; ++i) {
            i16 fm_l = fm_scratch_[size_t(i) * 2];
            i16 fm_r = fm_scratch_[size_t(i) * 2 + 1];
            if (dma_tick_clocked_) {
                fm_l = fm_r = 0;
                if (fm_read_ < fm_written_) {
                    const u32 fi = u32(fm_read_ & (mix_ring_size - 1));
                    fm_l = fm_ring_[size_t(fi) * 2];
                    fm_r = fm_ring_[size_t(fi) * 2 + 1];
                    ++fm_read_;
                }
            }
            i16 dac_l = 0, dac_r = 0;
            pop_dac(dac_l, dac_r);
            float l = float(emu_scratch_[size_t(i) * 2]) * music_l_ +
                      float(fm_l) * music_l_ +
                      float(dac_l) * voice_l_;
            float r = float(emu_scratch_[size_t(i) * 2 + 1]) * music_r_ +
                      float(fm_r) * music_r_ +
                      float(dac_r) * voice_r_;
            l *= master_l_ * out_gain_l_;
            r *= master_r_ * out_gain_r_;
            const u32 idx = u32(mix_generated_ & (mix_ring_size - 1));
            mix_ring_[size_t(idx) * 2] = clamp_i16(l);
            mix_ring_[size_t(idx) * 2 + 1] = clamp_i16(r);
            ++mix_generated_;
            ++sample_counter_;
        }
        frames -= n;
    }
}

void Awe64::tick(u64 cpu_cycles) {
    // OPL3 timers, FM synthesis and DSP DMA run from emulated CPU time, even
    // headless.  Register changes therefore cannot erase an unrendered note.
    tick_cycles_ += cpu_cycles;
    opl3_.tick(cpu_cycles);
    dma_tick_clocked_ = true;
    const u64 cycles_per_second = u64(cpu_mhz_) * 1'000'000ull;
    if (cycles_per_second == 0) return;
    // Fractional sample clock: tick_acc_ is in (cycles * 44100), so FM and DMA
    // run at exactly 44.1 kHz instead of a truncated integer divisor
    // (which would slowly overrun the audio ring on a long session).
    tick_acc_ += cpu_cycles * 44100ull;
    const u64 samples = tick_acc_ / cycles_per_second;
    tick_acc_ %= cycles_per_second;
    if (samples) {
        advance_fm(samples);
        advance_dma(u32(std::min<u64>(samples, 65536ull)));
    }
}

void Awe64::set_cpu_mhz(u32 mhz) {
    mhz = mhz ? mhz : 1;
    if (mhz == cpu_mhz_) return;
    tick_acc_ = tick_acc_ * u64(mhz) / u64(cpu_mhz_);
    cpu_mhz_ = mhz;
    opl3_.set_cpu_mhz(mhz);
}

void Awe64::render(std::span<i16> out, u32 host_rate, std::span<const i16> cd_in) {
    if (out.size() < 2) return;
    const u32 frames = u32(out.size() / 2);
    const u32 rate = host_rate ? host_rate : output_rate_;
    const double ratio = double(kInternalRate) / double(rate);
    const bool have_cd = cd_in.size() >= size_t(frames) * 2;
    // CT1745 output mixer switches 0x3C (figure 4-3: Line.L/R = D4/D3,
    // CD.L/R = D2/D1, Mic = D0).
    const float cd_gain_l = (mixer_[0x3c] & 0x04 ? 1.0f : 0.0f) *
                            mixer_gain(mixer_[0x36] >> 3, 31) * master_l_ * out_gain_l_;
    const float cd_gain_r = (mixer_[0x3c] & 0x02 ? 1.0f : 0.0f) *
                            mixer_gain(mixer_[0x37] >> 3, 31) * master_r_ * out_gain_r_;

    // Generate the internal 44.1 kHz stream in chunks that fit the ring.
    // In tick-clocked mode, never synthesize beyond the FM frames produced by
    // emulated time just to satisfy the resampler's one-sample lookahead.
    u32 done = 0;
    while (done < frames) {
        const u32 chunk = std::min(frames - done, mix_block);
        const double last_pos = mix_pos_ + ratio * double(chunk - 1);
        const u64 last_idx = u64(std::floor(last_pos));
        const u64 target = last_idx + 1 +
            (!dma_tick_clocked_ || mix_generated_ + (fm_written_ - fm_read_) > last_idx + 1);
        if (target > mix_generated_) {
            u64 need = target - mix_generated_;
            need = std::min<u64>(need, mix_ring_size / 2);
            if (need) mix_internal(u32(need));
        }

        for (u32 f = 0; f < chunk; ++f) {
            if (mix_pos_ < 0.0) mix_pos_ = 0.0;
            const u64 idx = u64(std::floor(mix_pos_));
            const float frac = float(mix_pos_ - double(idx));
            if (idx + 1 >= mix_generated_) {
                const u64 sample_target = idx + 1 +
                    (!dma_tick_clocked_ || mix_generated_ + (fm_written_ - fm_read_) > idx + 1);
                if (sample_target > mix_generated_) mix_internal(u32(sample_target - mix_generated_));
            }
            const u32 i0 = u32(idx & (mix_ring_size - 1));
            // Hold only for missing interpolation lookahead.  Do not cache a
            // zero at idx+1: it would displace real FM audio on the next tick.
            const u32 i1 = u32((idx + (idx + 1 < mix_generated_)) & (mix_ring_size - 1));
            float l = float(mix_ring_[size_t(i0) * 2]) * (1.0f - frac) +
                      float(mix_ring_[size_t(i1) * 2]) * frac;
            float r = float(mix_ring_[size_t(i0) * 2 + 1]) * (1.0f - frac) +
                      float(mix_ring_[size_t(i1) * 2 + 1]) * frac;
            if (have_cd) {
                const size_t cf = size_t(done + f);
                l += float(cd_in[cf * 2]) * cd_gain_l;
                r += float(cd_in[cf * 2 + 1]) * cd_gain_r;
            }
            out[size_t(done + f) * 2] = clamp_i16(l);
            out[size_t(done + f) * 2 + 1] = clamp_i16(r);
            mix_pos_ += ratio;
        }
        done += chunk;
    }
}

bool Awe64::emu_window_offset(u16 port, u16& offset) const {
    // LD1 decodes three independent four-port windows; each is a bank of the
    // single EMU8000 register file (EMU8000 guide: Data0/Data1/Data2 blocks).
    const PnpLogicalDevice& emu = pnp_ld_[1];
    if (!emu.active) return false;
    for (u32 bank = 0; bank < emu.io.size() && bank < 3; ++bank) {
        if (emu.io[bank] && port_in_range(port, emu.io[bank], 4)) {
            offset = u16((bank << 10) | (port - emu.io[bank]));
            return true;
        }
    }
    return false;
}

u8 Awe64::io_read8(u16 port) {
    ++io_reads_;
    const u8 value = io_read8_value(port);
    if (device_window(port)) sb_journal('R', port, value);
    return value;
}

u8 Awe64::io_read8_value(u16 port) {
    // ISA PnP ports.  ADDRESS/WRITE_DATA (279h/A79h) are write-only; the
    // READ_DATA port answers only while the configuration logic is in the
    // Isolation or Config state (section 4.1).
    if (port == 0x279 || port == 0xa79) return 0xff;
    if (pnp_read_base_ && port == pnp_read_base_) return pnp_read();

    u16 emu_off = 0;
    if (emu_window_offset(port, emu_off)) {
        // The EMU8000 accepts only word/doubleword transactions.
        return 0xff;
    }
    const PnpLogicalDevice& audio = pnp_ld_[0];
    if (audio.active && eff_sb_base_ && port_in_range(port, eff_sb_base_, 0x10)) {
        switch (port - eff_sb_base_) {
        case 0x0: return opl3_.read_status();  // FM status (IRQ/FT1/FT2)
        case 0x1: return 0xff;                 // FM data is write-only
        case 0x2: return 0x00;                 // secondary index (write-only)
        case 0x3: return 0xff;
        case 0x4: return 0x00;                 // mixer index, write-only
        case 0x5: return mixer_read(mixer_index_);
        case 0x6: return 0x00;                 // reset, write-only
        case 0x8: return opl3_.read_status();  // FM status alias
        case 0x9: return 0xff;
        case 0xa: return dsp_read();
        case 0xc: return (dsp_high_speed_ || reset_state_) ? 0xff : 0x7f;
        case 0xe: {
            const bool had = dsp_out_pos_ < dsp_out_.size();
            clear_irq(0x01);
            return had ? 0xff : 0x7f;
        }
        case 0xf:
            clear_irq(0x02);
            return 0x00;
        default:
            return 0xff;
        }
    }
    if (audio.active && eff_mpu_base_ && port_in_range(port, eff_mpu_base_, 2)) {
        if (port == eff_mpu_base_) {
            if (mpu_rx_pos_ >= mpu_rx_.size()) return 0xff;
            const u8 v = mpu_rx_[mpu_rx_pos_++];
            if (mpu_rx_pos_ >= mpu_rx_.size()) {
                mpu_rx_.clear();
                mpu_rx_pos_ = 0;
            }
            clear_irq(0x04);
            return v;
        }
        // SB16 documentation defines bit 7 as 0 = data available, 1 = none.
        return mpu_rx_pos_ < mpu_rx_.size() ? 0x00 : 0x80;
    }
    if (audio.active && eff_fm_base_ && port_in_range(port, eff_fm_base_, 4)) {
        return (port == eff_fm_base_ || port == u16(eff_fm_base_ + 2))
                   ? opl3_.read_status()
                   : 0xff;
    }
    if (pnp_ld_[2].active && eff_3d_base_ && port_in_range(port, eff_3d_base_, 1)) {
        // Creative 3D Stereo Enhancement (SoundField) port.  Its register
        // semantics are not part of the supplied documentation set; the
        // port floats high on reads like an undriven ISA location.
        return 0xff;
    }
    if (pnp_ld_[3].active && eff_game_base_ && port_in_range(port, eff_game_base_, 8)) {
        // Game port (NE558 paddle timers + button inputs).  With no
        // joystick attached the one-shot capacitors never charge through a
        // potentiometer, so all axis bits and the open button inputs read
        // high; writes (trigger at +1) cause no visible change.
        return 0xff;
    }
    // I/O range check: an inactive logical device with the check enabled
    // answers 55h/AAh across its programmed ranges (table A-2).  The ranges
    // mirror apply_decode()'s windows, including their lengths.
    static constexpr u8 kLdWindowLen[4][3] = {
        {0x10, 2, 4}, {4, 4, 4}, {1, 0, 0}, {8, 0, 0},
    };
    for (u32 l = 0; l < pnp_ld_.size(); ++l) {
        const PnpLogicalDevice& ld = pnp_ld_[l];
        if (ld.active || !ld.range_check) continue;
        for (u32 w = 0; w < 3; ++w) {
            if (ld.io[w] && kLdWindowLen[l][w] && port_in_range(port, ld.io[w], kLdWindowLen[l][w]))
                return ld.range_check_55 ? 0x55 : 0xaa;
        }
    }
    return 0xff;
}

void Awe64::io_write8(u16 port, u8 value) {
    ++io_writes_;
    if (port == 0x279 || port == 0xa79) ++pnp_writes_;
    if (device_window(port)) sb_journal('W', port, value);
    io_write8_value(port, value);
}

void Awe64::io_write8_value(u16 port, u8 value) {
    if (port == 0x279) {
        pnp_address_write(value);
        return;
    }
    if (port == 0xa79) {
        pnp_data_write(value);
        return;
    }
    u16 emu_off = 0;
    if (emu_window_offset(port, emu_off)) {
        return; // byte transactions are not defined for the EMU8000
    }
    const PnpLogicalDevice& audio = pnp_ld_[0];
    if (audio.active && eff_sb_base_ && port_in_range(port, eff_sb_base_, 0x10)) {
        switch (port - eff_sb_base_) {
        case 0x0: opl3_.write_index(false, value); break;
        case 0x1: opl3_.write_data(false, value); break;
        case 0x2: opl3_.write_index(true, value); break;
        case 0x3: opl3_.write_data(true, value); break;
        case 0x4: mixer_index_ = value; break;
        case 0x5: mixer_write(mixer_index_, value); break;
        case 0x6:
            if (value & 0x01) {
                reset_state_ = 1;
            } else if (reset_state_ != 0) {
                reset_state_ = 0;
                dsp_reset();
            }
            break;
        case 0x8: opl3_.write_index(false, value); break;
        case 0x9: opl3_.write_data(false, value); break;
        case 0xa: break;
        case 0xc: ++dsp_data_writes_; dsp_write(value); break;
        case 0xe: break;
        case 0xf: break;
        default: break;
        }
        return;
    }
    if (audio.active && eff_mpu_base_ && port_in_range(port, eff_mpu_base_, 2)) {
        if (port == eff_mpu_base_) {
            if (mpu_uart_) midi_feed(value);
            else mpu_tx_.push_back(value);
            return;
        }
        if (value == 0xff) {
            // Reset: leave UART mode and acknowledge with 0FEh.
            mpu_uart_ = false;
            mpu_cmd_ = 0;
            mpu_rx_.clear();
            mpu_rx_pos_ = 0;
            mpu_rx_.push_back(0xfe);
            clear_irq(0x04);
        } else if (value == 0x3f) {
            mpu_uart_ = true;
            mpu_rx_.clear();
            mpu_rx_pos_ = 0;
            mpu_rx_.push_back(0xfe);
            raise_irq(0x04);
        } else if (!mpu_uart_) {
            mpu_cmd_ = value;
        }
        return;
    }
    if (audio.active && eff_fm_base_ && port_in_range(port, eff_fm_base_, 4)) {
        if (port == eff_fm_base_) opl3_.write_index(false, value);
        else if (port == u16(eff_fm_base_ + 1)) opl3_.write_data(false, value);
        else if (port == u16(eff_fm_base_ + 2)) opl3_.write_index(true, value);
        else opl3_.write_data(true, value);
    }
    // 3D Stereo Enhancement and game-port writes have no modelled effect
    // (see io_read8); the DSP ignores writes to unclaimed locations.
}

u16 Awe64::io_read16(u16 port) {
    u16 emu_off = 0;
    if (emu_window_offset(port, emu_off)) {
        const u16 off = u16(emu_off & 0x3);
        const u16 bank = u16(emu_off & 0xc00);
        if (off == 0x0 || off == 0x2) return emu_.io_read16(u16(bank | off));
        return 0xffff;
    }
    return u16(io_read8(port)) | (u16(io_read8(u16(port + 1))) << 8);
}

void Awe64::io_write16(u16 port, u16 value) {
    u16 emu_off = 0;
    if (emu_window_offset(port, emu_off)) {
        const u16 off = u16(emu_off & 0x3);
        const u16 bank = u16(emu_off & 0xc00);
        if (off == 0x0 || off == 0x2) emu_.io_write16(u16(bank | off), value);
        return;
    }
    io_write8(port, u8(value));
    io_write8(u16(port + 1), u8(value >> 8));
}

u32 Awe64::io_read32(u16 port) {
    u16 emu_off = 0;
    if (emu_window_offset(port, emu_off) && (emu_off & 0x3) == 0x0) {
        return emu_.io_read32(u16(emu_off & 0xc00));
    }
    return u32(io_read16(port)) | (u32(io_read16(u16(port + 2))) << 16);
}

void Awe64::io_write32(u16 port, u32 value) {
    u16 emu_off = 0;
    if (emu_window_offset(port, emu_off) && (emu_off & 0x3) == 0x0) {
        emu_.io_write32(u16(emu_off & 0xc00), value);
        return;
    }
    io_write16(port, u16(value));
    io_write16(u16(port + 2), u16(value >> 16));
}

// ---------------------------------------------------------------------------
// ISA Plug and Play (spec "Plug and Play ISA Specification" 1.0a)
// ---------------------------------------------------------------------------

void Awe64::pnp_load_power_up() {
    // Power-up EEPROM image.  The AWE64 Gold powers up active at its
    // documented default resources (manual table B-1) so DOS software finds
    // the card before any Plug and Play software runs; the --sb-* options
    // act as the card's configuration straps.  Logical devices in order of
    // the resource data: 0 CTL0044 audio, 1 CTL0023 wavetable, 2 CTL0051
    // 3D Stereo Enhancement, 3 CTL7002 game port.
    auto set_ld = [&](u32 index, std::initializer_list<u16> io, u8 irq, u8 dma8, u8 dma16) {
        PnpLogicalDevice& ld = pnp_ld_[index];
        ld.active = true;
        ld.range_check = false;
        ld.range_check_55 = true;
        ld.io.fill(0);
        u32 i = 0;
        for (u16 base : io) ld.io[i++] = base;
        ld.irq = {irq, u8(0)};
        ld.irq_type = {0x01, u8(0)};  // high-true edge (ISA sound)
        ld.dma = {dma8, dma16};
    };
    set_ld(0, {cfg_.sb_base, cfg_.mpu_base, u16(0x388)}, cfg_.irq, cfg_.dma8, cfg_.dma16);
    set_ld(1, {u16(0x620), u16(0xa20), u16(0xe20)}, 0, 4, 4);
    set_ld(2, {u16(0x100)}, 0, 4, 4);
    set_ld(3, {u16(0x200)}, 0, 4, 4);
    eff_sb_base_ = pnp_ld_[0].io[0];
    eff_mpu_base_ = pnp_ld_[0].io[1];
    eff_fm_base_ = pnp_ld_[0].io[2];
    eff_3d_base_ = pnp_ld_[2].io[0];
    eff_game_base_ = pnp_ld_[3].io[0];
    eff_irq_ = cfg_.irq;
    eff_dma8_ = cfg_.dma8;
    eff_dma16_ = cfg_.dma16;
}

void Awe64::unmap_decode() {
    // Owner-aware unmap: a transiently programmed base (the BIOS writes the
    // two bytes of an I/O base pair in sequence, so the decode briefly
    // follows the half-updated value) must not disconnect the device that
    // normally owns those ports.
    for (const IoWindow& w : mapped_windows_) bus_.unmap_io_owned(w.base, w.size, this);
    mapped_windows_.clear();
}

void Awe64::apply_decode() {
    unmap_decode();
    const auto map = [&](u16 base, u16 size, const char* name) {
        bus_.map_io(base, size, this, name);
        mapped_windows_.push_back({base, size});
    };
    const PnpLogicalDevice& audio = pnp_ld_[0];
    const PnpLogicalDevice& emu = pnp_ld_[1];
    const PnpLogicalDevice& stereo = pnp_ld_[2];
    const PnpLogicalDevice& game = pnp_ld_[3];

    // Effective decode follows the logical-device registers; only active
    // devices respond on the bus (table A-2, Activate register).  An
    // inactive device with the I/O range check enabled must still be
    // reachable: it answers 55h/AAh across its programmed ranges.
    const auto live = [](const PnpLogicalDevice& ld) { return ld.active || ld.range_check; };
    eff_sb_base_ = audio.io[0];
    eff_mpu_base_ = audio.io[1];
    eff_fm_base_ = audio.io[2];
    eff_3d_base_ = stereo.io[0];
    eff_game_base_ = game.io[0];
    eff_irq_ = audio.irq[0];
    eff_dma8_ = audio.dma[0];
    eff_dma16_ = audio.dma[1];

    if (live(audio)) {
        if (eff_sb_base_) map(eff_sb_base_, 0x10, "Sound Blaster 16");
        if (eff_mpu_base_) map(eff_mpu_base_, 2, "MPU-401");
        if (eff_fm_base_) map(eff_fm_base_, 4, "OPL3");
    }
    if (live(emu)) {
        for (u32 bank = 0; bank < emu.io.size() && bank < 3; ++bank) {
            if (emu.io[bank]) map(emu.io[bank], 4, "EMU8000");
        }
    }
    if (live(stereo) && eff_3d_base_) map(eff_3d_base_, 1, "3D Stereo Enhancement");
    if (live(game) && eff_game_base_) map(eff_game_base_, 8, "Game port");
    if (pnp_read_base_) map(pnp_read_base_, 1, "ISA PnP READ_DATA");
    refresh_pnp_mixer_view();
}

void Awe64::refresh_pnp_mixer_view() {
    // The CT1745 interrupt/DMA view must agree with the current wiring; the
    // levels are untouched by reconfiguration.
    u8 irq_bits = 0;
    switch (eff_irq_) {
    case 2: irq_bits = 0x01; break;
    case 5: irq_bits = 0x02; break;
    case 7: irq_bits = 0x04; break;
    case 10: irq_bits = 0x08; break;
    default: irq_bits = 0x02; break;
    }
    const auto dma_bit = [](u8 ch) -> u8 {
        switch (ch) {
        case 0: return 0x01;
        case 1: return 0x02;
        case 3: return 0x08;
        case 5: return 0x20;
        case 6: return 0x40;
        case 7: return 0x80;
        default: return 0x02;
        }
    };
    mixer_[0x80] = irq_bits;
    mixer_[0x81] = u8(dma_bit(eff_dma8_) | dma_bit(eff_dma16_));
}

void Awe64::pnp_address_write(u8 value) {
    if (pnp_state_ != PnpState::wait_for_key) {
        pnp_index_ = value;
        return;
    }
    // Initiation-key decoder (appendix B.1): any byte that does not match
    // the current LFSR value resets the LFSR; the two 00h bytes software
    // sends first make this deterministic.  After 32 matching bytes the
    // auto-configuration ports wake up and the card enters Sleep.
    if (value == pnp_key_lfsr_) {
        ++pnp_key_bytes_;
        pnp_key_lfsr_ = lfsr_next(pnp_key_lfsr_);
        if (pnp_key_bytes_ == 32) {
            pnp_state_ = PnpState::sleep;
            pnp_key_bytes_ = 0;
            pnp_key_lfsr_ = 0x6a;
        }
    } else {
        pnp_key_bytes_ = 0;
        pnp_key_lfsr_ = 0x6a;
    }
}

void Awe64::pnp_data_write(u8 value) {
    switch (pnp_state_) {
    case PnpState::wait_for_key:
        // The auto-configuration ports are not enabled before the key
        // (section 3.2); WRITE_DATA writes are ignored.
        return;
    case PnpState::sleep:
    case PnpState::isolation:
    case PnpState::config:
        break;
    }
    pnp_journal('W', pnp_index_, value);
    switch (pnp_index_) {
    case 0x00:  // Set RD_DATA Port: Isolation state only (table A-1)
        if (pnp_state_ == PnpState::isolation) {
            const u16 base = u16((u16(value) << 2) | 3);
            if (base != pnp_read_base_) {
                pnp_read_base_ = base;
                apply_decode();
            }
        }
        return;
    case 0x02:  // Config Control
        pnp_config_control(value);
        return;
    case 0x03:  // WAKE[CSN]
        pnp_wake(value);
        return;
    case 0x06:  // Card Select Number: Set CSN (figure 8: Isolation/Config)
        if (pnp_state_ == PnpState::isolation || pnp_state_ == PnpState::config) {
            pnp_csn_ = value;
            pnp_state_ = PnpState::config;
        }
        return;
    case 0x07:  // Logical Device Number
        if (pnp_state_ == PnpState::config && value < pnp_ld_.size()) pnp_ld_number_ = value;
        return;
    default:
        if (pnp_state_ == PnpState::config && pnp_index_ >= 0x30)
            pnp_ld_register_write(pnp_index_, value);
        return;
    }
}

void Awe64::pnp_config_control(u8 value) {
    if (value & 0x01) {
        // Reset command: logical devices reload their power-up resources;
        // the READ_DATA port, CSN and state are preserved (table A-1).
        pnp_load_power_up();
        apply_decode();
    }
    if (value & 0x02) pnp_state_ = PnpState::wait_for_key;
    if (value & 0x04) pnp_csn_ = 0;
}

void Awe64::pnp_wake(u8 csn) {
    // Any WAKE resets the byte-serial device pointer and the isolation
    // shift registers (sections 4.3/4.5).
    pnp_serial_pos_ = 0;
    pnp_iso_bit_ = 0;
    pnp_iso_pair_ = false;
    pnp_iso_lfsr_ = 0x6a;
    if (csn == 0) {
        if (pnp_csn_ == 0) pnp_state_ = PnpState::isolation;
        else if (pnp_state_ != PnpState::wait_for_key && pnp_state_ != PnpState::sleep)
            pnp_state_ = PnpState::sleep;
    } else if (pnp_csn_ == csn) {
        pnp_state_ = PnpState::config;
    } else if (pnp_state_ == PnpState::isolation || pnp_state_ == PnpState::config) {
        pnp_state_ = PnpState::sleep;
    }
}

u8 Awe64::pnp_isolation_read() {
    // One serial-identifier bit per pair of reads: 55h on the first read
    // and AAh on the second when the bit is set, the bus floating high
    // otherwise (section 3.3.1).  A single-card system always wins the
    // arbitration, so the dropout sensing of a multi-card bus does not
    // apply here.
    if (pnp_iso_bit_ >= 72) return 0xff;
    const u8 data = pnp_id_[pnp_iso_bit_ / 8];
    const bool one = (data >> (pnp_iso_bit_ % 8)) & 1;
    const u8 value = pnp_iso_pair_ ? 0xaa : 0x55;
    if (pnp_iso_pair_) {
        // Conclude the pair: advance the identifier pointer and the
        // checksum LFSR, which accumulates over the first 64 pairs
        // (appendix B.2); pairs 65-72 transmit its final value.
        pnp_iso_pair_ = false;
        if (pnp_iso_bit_ < 64) pnp_iso_lfsr_ = lfsr_next(u8(pnp_iso_lfsr_ ^ (one ? 1 : 0)));
        ++pnp_iso_bit_;
        // The identifier and the resource data behave as one byte-serial
        // device (section 4.5): a card that ran the full isolation has
        // consumed the 9 identifier bytes, so Resource Data reads continue
        // with the resource structure.
        if (pnp_iso_bit_ == 72) pnp_serial_pos_ = 9;
    } else {
        pnp_iso_pair_ = true;
    }
    return one ? value : 0xff;
}

u8 Awe64::pnp_read() {
    const u8 value = pnp_read_value();
    // The serial identifier and the resource data are read hundreds of
    // bytes at a time; the journal keeps only the register reads.
    if (pnp_index_ != 0x01 && pnp_index_ != 0x04 && pnp_index_ != 0x05) pnp_journal('R', pnp_index_, value);
    return value;
}

u8 Awe64::pnp_read_value() {
    switch (pnp_state_) {
    case PnpState::wait_for_key:
    case PnpState::sleep:
        return 0xff;  // the card does not drive the READ_DATA port
    case PnpState::isolation:
        return pnp_index_ == 0x01 ? pnp_isolation_read() : 0xff;
    case PnpState::config:
        break;
    }
    switch (pnp_index_) {
    case 0x01: return 0xff;  // serial isolation is not active in Config
    case 0x04: {             // Resource Data, byte sequential (section 4.5)
        // The byte-serial device wraps: Windows 95 reads the resource
        // structure a second time to verify it, so data must come again
        // after the END tag instead of sticking at the end of the EEPROM.
        const u32 total = u32(pnp_id_.size() + pnp_resource_.size());
        if (total == 0) return 0xff;
        if (pnp_serial_pos_ >= total) pnp_serial_pos_ = 0;
        const u32 i = pnp_serial_pos_++;
        return i < pnp_id_.size() ? pnp_id_[i] : pnp_resource_[i - pnp_id_.size()];
    }
    case 0x05:  // Status: bit0 set while a resource byte is ready
        // The byte-serial device is circular (see case 0x04), so a next byte
        // is always available once the card is in the Config state.  A
        // status that sticks at 0 after the END tag leaves Windows 95's
        // verification loop polling forever (the GUI boot splash hang).
        return 0x01;
    case 0x06: return pnp_csn_;
    case 0x07: return pnp_ld_number_;
    default:
        if (pnp_index_ >= 0x30) return pnp_ld_register_read(pnp_index_);
        return 0x00;  // unimplemented card registers read as 0 (appendix A)
    }
}

u8 Awe64::pnp_ld_register_read(u8 reg) const {
    const PnpLogicalDevice& ld = pnp_ld_[pnp_ld_number_];
    if (reg == 0x30) return ld.active ? 0x01 : 0x00;
    if (reg == 0x31) return u8((ld.range_check ? 0x02 : 0x00) | (ld.range_check_55 ? 0x01 : 0x00));
    if (reg >= 0x60 && reg < 0x70) {
        const u32 i = u32(reg - 0x60) >> 1;
        return (reg & 1) ? u8(ld.io[i]) : u8(ld.io[i] >> 8);
    }
    if (reg == 0x70 || reg == 0x72) return ld.irq[(reg - 0x70) >> 1];
    if (reg == 0x71 || reg == 0x73) return ld.irq_type[(reg - 0x71) >> 1];
    if (reg == 0x74 || reg == 0x75) return ld.dma[reg - 0x74];
    return 0x00;  // memory ranges and vendor registers are unimplemented
}

void Awe64::pnp_ld_register_write(u8 reg, u8 value) {
    PnpLogicalDevice& ld = pnp_ld_[pnp_ld_number_];
    bool decode_dirty = false;
    if (reg == 0x30) {
        const bool active = (value & 0x01) != 0;
        if (active != ld.active) {
            ld.active = active;
            decode_dirty = true;
        }
    } else if (reg == 0x31) {
        ld.range_check = (value & 0x02) != 0;
        ld.range_check_55 = (value & 0x01) != 0;
        decode_dirty = true;  // the check answers through mapped windows
    } else if (reg >= 0x60 && reg < 0x70) {
        const u32 i = u32(reg - 0x60) >> 1;
        if (reg & 1) ld.io[i] = u16((ld.io[i] & 0xff00) | value);
        else ld.io[i] = u16((ld.io[i] & 0x00ff) | (u16(value) << 8));
        decode_dirty = true;
    } else if (reg == 0x70 || reg == 0x72) {
        ld.irq[(reg - 0x70) >> 1] = u8(value & 0x0f);
        decode_dirty = true;
    } else if (reg == 0x71 || reg == 0x73) {
        ld.irq_type[(reg - 0x71) >> 1] = value;
    } else if (reg == 0x74 || reg == 0x75) {
        ld.dma[reg - 0x74] = u8(value & 0x07);
        decode_dirty = true;
    }
    if (decode_dirty) apply_decode();
}

void Awe64::build_serial_identifier() {
    // Serial identifier (spec table 2): the compressed EISA vendor ID "CTL"
    // in bits[15:0] is sent high byte first, followed by the product number
    // 009D (AWE64 Gold) and a fixed serial number, both little-endian; the
    // ninth byte is the LFSR checksum over the 64 data bits (appendix B.2).
    pnp_id_ = {0x0e, 0x8c, 0x9d, 0x00, 0x78, 0x56, 0x34, 0x12, 0x00};
    u8 lfsr = 0x6a;
    for (u32 bit = 0; bit < 64; ++bit) {
        const u8 data = u8((pnp_id_[bit / 8] >> (bit % 8)) & 1);
        lfsr = lfsr_next(u8(lfsr ^ data));
    }
    pnp_id_[8] = lfsr;
}

void Awe64::build_resource_data() {
    // EEPROM resource data (spec section 6.2), laid out after the AWE64
    // Gold's driver INF (SBAWE64G.INF) and the manual's table B-1:
    //   LD0 CTL0044  16-bit audio (SB16 compatible), compat PNPB003/CTL8001
    //   LD1 CTL0023  AWE64 Gold wavetable (EMU8000), ports 620/A20/E20
    //   LD2 CTL0051  3D Stereo Enhancement, port 100h
    //   LD3 CTL7002  game port, ports 200h-207h
    // LD0 offers its documented defaults as a good configuration and the
    // remaining INF options (240-280, MPU 300/330, IRQ 5/7/9/10,
    // DMA 0/1/3 + 5/6/7) as an acceptable one; the other LDs are fixed.
    pnp_resource_.clear();
    const auto put = [&](std::initializer_list<u8> bytes) {
        pnp_resource_.insert(pnp_resource_.end(), bytes);
    };
    const auto put_io = [&](u16 min_base, u16 max_base, u8 align, u8 len) {
        put({0x47, 0x01, u8(min_base), u8(min_base >> 8),
             u8(max_base), u8(max_base >> 8), align, len});
    };
    const auto put_irq = [&](u16 mask, u8 info) { put({0x23, u8(mask), u8(mask >> 8), info}); };
    const auto put_dma = [&](u8 mask, u8 info) { put({0x2a, mask, info}); };
    const auto put_ld_id = [&](u8 product_lo, u8 product_hi) {
        // Small tag: type 2, length 5.  32-bit ID: vendor CTL bits[15:0],
        // product in bits[31:16], both little-endian.  Flags byte 0: none of
        // the card's functions is a boot device (the reference Award BIOS
        // waits for a boot-capable ISA PnP card to produce an option ROM at
        // POST 41-42 and hangs otherwise); the LDs still power up active
        // through the Activate register defaults.
        put({0x15, 0x8c, 0x0e, product_lo, product_hi, 0x00});
    };

    put({0x0a, 0x10, 0x00});  // PnP version 1.0, vendor version 0
    // Identifier string (ANSI), large tag 0x82.
    const char* const name = "Creative AWE64 Gold";
    put({0x82, u8(std::strlen(name)), 0x00});
    pnp_resource_.insert(pnp_resource_.end(), name, name + std::strlen(name));

    put_ld_id(0x44, 0x00);                  // LD0: CTL0044
    put({0x1c, 0xd0, 0x41, 0x03, 0xb0});    // compatible ID PNPB003
    put({0x1c, 0x8c, 0x0e, 0x01, 0x80});    // compatible ID CTL8001
    put({0x31, 0x00});                      // Start DF, priority good
    put_io(cfg_.sb_base, cfg_.sb_base, 0, 0x10);
    put_io(cfg_.mpu_base, cfg_.mpu_base, 0, 2);
    put_io(0x388, 0x388, 0, 4);
    put_irq(u16(1 << std::min(u32(cfg_.irq), u32(15))), 0x01);
    put_dma(u8(1 << cfg_.dma8), 0x08);      // byte mode, 8-bit only
    put_dma(u8(1 << cfg_.dma16), 0x12);     // word mode, 16-bit only
    put({0x31, 0x01});                      // Start DF, priority acceptable
    put_io(0x240, 0x280, 0x20, 0x10);
    put_io(0x300, 0x330, 0x30, 2);
    put_io(0x388, 0x388, 0, 4);
    put_irq(0x06a0, 0x01);                  // IRQ 5, 7, 9 or 10
    put_dma(0x0b, 0x08);                    // DMA 0, 1 or 3
    put_dma(0xe0, 0x12);                    // DMA 5, 6 or 7
    put({0x38});                            // End DF

    put_ld_id(0x23, 0x00);                  // LD1: CTL0023
    put_io(0x620, 0x620, 0, 4);
    put_io(0xa20, 0xa20, 0, 4);
    put_io(0xe20, 0xe20, 0, 4);

    put_ld_id(0x51, 0x00);                  // LD2: CTL0051
    put_io(0x100, 0x100, 0, 1);

    put_ld_id(0x02, 0x70);                  // LD3: CTL7002
    put_io(0x200, 0x200, 0, 8);

    // END tag: its checksum makes the byte sum of the whole resource data,
    // tag byte included, come out to zero (section 6.2.2.11).
    put({0x79, 0x00});
    u8 sum = 0;
    for (u8 b : pnp_resource_) sum = u8(sum + b);
    pnp_resource_.back() = u8(-sum);
}

std::string Awe64::status() const {
    std::string out = std::format(
        "AWE64 Gold SB={:03X} MPU={:03X} IRQ={} DMA8={} DMA16={} DSP {}.{:02} "
        "rate={}Hz mixer(master={}/{},voice={}/{},midi={}/{}) voices={} rom={}KiB "
        "dma={}{} irq={} pnp csn={} io r/w={}/{} pnp-w={} dsp-reset={} dsp-w={} dma-start={}",
        eff_sb_base_, eff_mpu_base_, unsigned(eff_irq_), unsigned(eff_dma8_),
        unsigned(eff_dma16_), unsigned(dsp_version_major_),
        unsigned(dsp_version_minor_), sample_rate_,
        unsigned(mixer_[0x30] >> 3), unsigned(mixer_[0x31] >> 3),
        unsigned(mixer_[0x32] >> 3), unsigned(mixer_[0x33] >> 3),
        unsigned(mixer_[0x34] >> 3), unsigned(mixer_[0x35] >> 3), emu_.active_voices(),
        emu_.rom().size() / 1024,
        dma_running_ ? (dma16_ ? "16" : "8") : "idle",
        dma_paused_ ? " paused" : "",
        irq_pending_ ? 1 : 0, unsigned(pnp_csn_),
        io_reads_, io_writes_, pnp_writes_, dsp_resets_, dsp_data_writes_, dma_starts_);
    // PnP logical-device state as the drivers left it (LD0 = audio).
    for (u32 l = 0; l < pnp_ld_.size(); ++l) {
        const PnpLogicalDevice& ld = pnp_ld_[l];
        out += std::format("  LD{} act={} io={:03X}/{:03X}/{:03X} irq={}/{} dma={}/{}",
                          l, ld.active ? 1 : 0, ld.io[0], ld.io[1], ld.io[2],
                          unsigned(ld.irq[0]), unsigned(ld.irq[1]), unsigned(ld.dma[0]), unsigned(ld.dma[1]));
    }
    // The last 96 PnP register accesses as ld:op index=value (oldest first).
    out += "  pnp:";
    {
        const u32 n = std::min<u32>(pnp_log_ring_, 96);
        for (u32 i = 0; i < n; ++i) {
            const auto& e = pnp_log_[(pnp_log_ring_ - n + i) % pnp_log_.size()];
            out += std::format(" {}:{}{:02X}={:02X}", unsigned(e[3]), char(e[0]), e[1], e[2]);
        }
    }
    // The last 16 DSP commands, oldest first.
    std::string cmds = "  dsp cmds:";
    for (u32 i = 0; i < 16 && i < cmd_ring_; ++i) {
        cmds += std::format(" {:02X}", last_cmds_[(cmd_ring_ - 1 - i) % 16]);
    }
    return out + cmds;
}

} // namespace oldbox
