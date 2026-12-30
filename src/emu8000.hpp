#pragma once
#include "common.hpp"
#include <array>
#include <span>
#include <string>
#include <vector>

namespace oldbox {

// Creative EMU8000 wavetable synthesis engine: the 32-voice chip of the
// AWE64 Gold.  The card around it (ISA I/O, DSP, mixer, MPU-401) lives in
// awe64.hpp.
class Emu8000 {
public:
    Emu8000();
    void reset();
    void write_pointer(u16 value);
    void write_data(u16 value);
    [[nodiscard]] u16 read_data();
    void render(i16* out, u32 frames, u32 host_rate);
    void set_rom(std::span<const u8> rom);
    // Load an SF2 SoundFont and lay its sample data out in sound ROM.  The
    // 1 MiB E-mu "1mgm" bank shipped in assets/audio is the AWE32-class GM
    // set; SF2 is used because the raw AWE64 ROM dump is not available.
    bool load_sf2(std::span<const u8> data);
    bool load_sf2_file(const std::string& path);
    [[nodiscard]] bool has_sf2_bank() const { return !sf2_presets_.empty(); }
    [[nodiscard]] std::size_t sf2_preset_count() const { return sf2_presets_.size(); }
    [[nodiscard]] std::span<const u8> rom() const { return rom_; }
    [[nodiscard]] u32 active_voices() const;

    // Extended register-level interface used by Awe64.  Offsets are relative
    // to the EMU8000 legacy block (base+0x400), matching the Programmer's
    // Guide: 0x000 Data0, 0x400 Data1, 0x402 Data2, 0x800 Data3,
    // 0x802 Pointer.  Byte accesses are not defined by the hardware.
    void io_write16(u16 offset, u16 value);
    [[nodiscard]] u16 io_read16(u16 offset);
    void io_write32(u16 offset, u32 value);
    [[nodiscard]] u32 io_read32(u16 offset);

    // Minimal MIDI front end so MPU-401 traffic is audible without a driver.
    void note_on(u32 midi_channel, u32 note, u32 velocity);
    void note_off(u32 midi_channel, u32 note);
    void control_change(u32 midi_channel, u32 controller, u32 value);
    void program_change(u32 midi_channel, u32 program);
    void pitch_bend(u32 midi_channel, i32 bend);
    void all_notes_off();
    void all_notes_off(u32 midi_channel);
    void set_master_volume(u32 volume);
    [[nodiscard]] u16 sample_counter() const { return u16(sample_counter_); }

private:
    enum EnvStage : u32 {
        env_delay = 0, env_attack = 1, env_hold = 2, env_decay = 3,
        env_sustain = 4, env_release = 5, env_off = 6
    };

    struct Voice {
        // Raw register images, kept so reads and read-modify-writes behave
        // like the real register file.
        u32 cpf = 0, ptrx = 0, cvcf = 0, vtft = 0;
        u32 psst = 0, csl = 0, ccca = 0;
        u16 envvol = 0, dcysusv = 0, envval = 0, dcysus = 0;
        u16 atkhldv = 0, lfo1val = 0, atkhld = 0, lfo2val = 0;
        u16 ip = 0, ifatn = 0, pefe = 0, fmmod = 0, tremfrq = 0, fm2frq2 = 0;

        float phase = 0.0f;      // fractional word address inside the sample
        float env = 0.0f;        // volume envelope, 0..1
        float mod_env = 0.0f;    // modulation envelope, 0..1
        float volume = 0.0f;     // current channel volume, 0..1
        float volume_target = 0.0f;
        float pitch = 1.0f;      // current oscillator increment in words
        float pitch_target = 1.0f;
        float filter = 1.0f;     // one-pole low-pass coefficient
        float filter_target = 1.0f;
        float filter_state = 0.0f;
        float pan_left = 0.70710678f, pan_right = 0.70710678f;
        float lfo1_phase = 0.0f, lfo2_phase = 0.0f;

        u32 address = 0;         // 24-bit sound memory word address
        u32 loop_start = 0, loop_end = 0;
        u32 sample_end = 0;      // one past the last word of a one-shot
        u32 env_stage = env_off, env_count = 0;
        u32 mod_stage = env_off, mod_count = 0;
        float env_coeff = 0.0f, mod_coeff = 0.0f;
        bool env_coeff_valid = false, mod_coeff_valid = false;
        u32 lfo1_delay = 0, lfo2_delay = 0;
        bool active = false;
        bool released = false;
        bool note_held = false;
        bool one_shot = false;
        int midi_note = -1;
        int midi_channel = -1;
        int program = 0;
    };

    struct RomSample {
        u32 start = 0;           // first word of sample data in sound ROM
        u32 loop_start = 0;      // first word of the loop (actual address)
        u32 loop_end = 0;        // one past the last looped word
        u32 sample_end = 0;      // one past the last word for one-shots
        u32 root_note = 60;
        u32 sample_rate = 44100;
        i32 tune_cents = 0;
        u16 attenuation = 0;     // SoundFont centibels (0.1 dB)
        i16 pan = 0;             // SoundFont pan, -500..+500
        u16 program = 0;
        bool loop = false;
        bool one_shot = false;
    };

    // One selectable layer of an SF2 preset.
    struct Sf2Zone {
        RomSample sample;
        u8 key_lo = 0, key_hi = 127;
        u8 vel_lo = 0, vel_hi = 127;
    };
    struct Sf2Preset {
        u16 bank = 0, program = 0;
        std::vector<Sf2Zone> zones;
    };
    struct SampleChoice {
        const RomSample* sample = nullptr;
    };

    static constexpr int voice_count = 32;
    static constexpr u32 render_ring_size = 8192;

    std::array<Voice, voice_count> voices_{};
    std::vector<u8> rom_;
    std::vector<u16> dram_;
    std::array<RomSample, 16> bank_{};
    u32 bank_count_ = 0;
    std::vector<Sf2Preset> sf2_presets_;
    u32 zero_loop_start_ = 0;
    bool external_rom_ = false;

    u16 pointer_ = 0;
    u32 sample_counter_ = 0;
    float master_volume_ = 1.0f;
    u32 next_voice_ = 0;
    u32 midi_programs_[16]{};
    u8 midi_volume_[16]{};
    u8 midi_pan_[16]{};
    i16 midi_bend_[16]{};
    bool midi_sustain_[16]{};

    // Global registers implemented by the card.
    u32 hwcf4_ = 0, hwcf5_ = 0, hwcf6_ = 0;
    // Sound-memory DMA read addresses and prefetch registers are updated by
    // register reads, so they are mutable in the const register view.
    mutable u32 smalr_ = 0, smarr_ = 0;
    mutable bool smalr_empty_ = true, smarr_empty_ = true;
    u32 smalw_ = 0, smarw_ = 0;
    u16 smld_write_ = 0, smrd_write_ = 0;
    mutable u16 smld_read_ = 0, smrd_read_ = 0;
    u16 hwcf1_ = 0, hwcf2_ = 0, hwcf3_ = 0;
    bool hwcf3_written_ = false;
    bool convenience_output_ = false;
    // INIT1..INIT4 are 32-entry word arrays, one entry per channel.
    std::array<std::array<u16, voice_count>, 4> init_regs_{};

    std::array<float, render_ring_size * 2> ring_{};
    u64 generated_ = 0;
    double source_pos_ = 0.0;

    std::array<float, 2048> reverb_l_{}, reverb_r_{};
    std::array<float, 1024> chorus_l_{}, chorus_r_{};
    u32 reverb_pos_ = 0, chorus_pos_ = 0;
    float chorus_phase_ = 0.0f;

    void build_default_rom();
    void write_voice(unsigned port, unsigned reg, unsigned ch, u32 value);
    [[nodiscard]] u32 read_voice(unsigned port, unsigned reg, unsigned ch) const;
    void write_voice_word(unsigned port, unsigned reg, unsigned ch, u16 value);
    [[nodiscard]] u16 read_voice_word(unsigned port, unsigned reg, unsigned ch) const;
    void write_data0_word(unsigned ch, unsigned reg, bool high, u16 value);
    void refresh_voice(unsigned ch);
    void write_global(unsigned port, unsigned reg, unsigned ch, u32 value);
    [[nodiscard]] u32 read_global(unsigned port, unsigned reg, unsigned ch) const;
    void start_voice(unsigned ch);
    void release_voice(unsigned ch);
    void update_envelope(Voice& v, u32 samples);
    void update_mod_envelope(Voice& v, u32 samples);
    [[nodiscard]] float pitch_ratio(const Voice& v) const;
    [[nodiscard]] float volume_gain(const Voice& v) const;
    [[nodiscard]] float cutoff_hz(const Voice& v) const;
    [[nodiscard]] u16 word_at(u32 address) const;
    [[nodiscard]] float sample_at(u32 address) const;
    void render_internal(float& l, float& r);
    void generate_internal(u32 frames);
    [[nodiscard]] SampleChoice choose_sample(u32 midi_channel, u32 note, u32 velocity) const;
    [[nodiscard]] bool dma_stream_active(u8 mode) const;
    [[nodiscard]] int allocate_voice(u32 midi_channel, u32 note);
};

} // namespace oldbox
