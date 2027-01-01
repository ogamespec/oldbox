// Headless mixed-audio capture: a minimal 44.1 kHz stereo PCM WAV writer
// fed from Machine::render_audio() slices, so a scripted run (DX-Ball from
// the Start menu, a DOS game, a driver IRQ test) can be reviewed as sound.
#pragma once
#include "common.hpp"

#include <cstdio>
#include <string>
#include <vector>

namespace oldbox {

class WavDump {
public:
    WavDump() = default;
    ~WavDump() { close(); }
    WavDump(const WavDump&) = delete;
    WavDump& operator=(const WavDump&) = delete;

    bool open(const std::string& path) {
        close();
        file_ = std::fopen(path.c_str(), "wb");
        if (!file_) return false;
        // Placeholder RIFF header; close() rewrites the real sizes.
        std::fputs("RIFF", file_);
        put32(36);
        std::fputs("WAVE", file_);
        std::fputs("fmt ", file_);
        put32(16);
        put16(1);                 // PCM
        put16(2);                 // stereo
        put32(44100);             // host rate: what render_audio() is given
        put32(44100 * 4);         // byte rate
        put16(4);                 // block align
        put16(16);                // bits per sample
        std::fputs("data", file_);
        put32(0);
        return true;
    }

    void write(std::span<const i16> interleaved) {
        if (!file_) return;
        frames_ += interleaved.size() / 2;
        std::fwrite(interleaved.data(), sizeof(i16), interleaved.size(), file_);
    }

    void close() {
        if (!file_) return;
        const u32 data_bytes = u32(frames_ * 4);
        std::fseek(file_, 4, SEEK_SET);
        put32(36 + data_bytes);
        std::fseek(file_, 40, SEEK_SET);
        put32(data_bytes);
        std::fclose(file_);
        file_ = nullptr;
    }

    [[nodiscard]] u64 frames() const { return frames_; }
    [[nodiscard]] bool is_open() const { return file_ != nullptr; }

private:
    void put32(u32 v) { std::fwrite(&v, 1, 4, file_); }
    void put16(u16 v) { std::fwrite(&v, 1, 2, file_); }

    std::FILE* file_ = nullptr;
    u64 frames_ = 0;
};

} // namespace oldbox
