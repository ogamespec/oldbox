// Headless mixed-audio capture: the WAV writer produces a valid PCM file
// whose sizes match the frames written (and whose sizes are patched on
// close, so an early reader sees a consistent header only after close).
#include "audio_wav.hpp"
#include "tests/test.hpp"

#include <cstdio>
#include <vector>

using namespace oldbox;

TEST(audio_wav_dump_writes_valid_pcm_file) {
    const char* path = "temp/audio-wav-test.wav";
    {
        WavDump dump;
        CHECK(dump.open(path));
        const std::vector<i16> chunk{0, 100, -100, 32767, -32768, 0};
        dump.write(chunk);  // 3 frames, interleaved stereo
        CHECK_EQ(dump.frames(), 3u);
    }  // close() patches the sizes

    std::FILE* f = std::fopen(path, "rb");
    CHECK(f != nullptr);
    auto rd8 = [&] { return std::fgetc(f); };
    auto rd32 = [&] {
        unsigned v = 0;
        for (int i = 0; i < 4; ++i) v |= unsigned(rd8()) << (8 * i);
        return v;
    };
    auto rd16 = [&] {
        unsigned v = 0;
        for (int i = 0; i < 2; ++i) v |= unsigned(rd8()) << (8 * i);
        return v;
    };
    CHECK(rd8() == 'R' && rd8() == 'I' && rd8() == 'F' && rd8() == 'F');
    CHECK_EQ(rd32(), 36u + 12u);          // riff size: 36 + data bytes (12)
    for (int i = 0; i < 4; ++i) (void)rd8();  // WAVE
    for (int i = 0; i < 4; ++i) (void)rd8();  // fmt
    CHECK_EQ(rd32(), 16u);                // fmt chunk size
    CHECK_EQ(rd16(), 1u);                 // PCM
    CHECK_EQ(rd16(), 2u);                 // channels
    CHECK_EQ(rd32(), 44100u);             // rate
    CHECK_EQ(rd32(), 44100u * 4u);        // byte rate
    CHECK_EQ(rd16(), 4u);                 // block align
    CHECK_EQ(rd16(), 16u);                // bits
    CHECK(rd8() == 'd' && rd8() == 'a' && rd8() == 't' && rd8() == 'a');
    CHECK_EQ(rd32(), 12u);                // 3 frames * 4 bytes
    std::fclose(f);
    std::remove(path);
}

TEST(audio_wav_dump_close_without_open_is_safe) {
    WavDump dump;
    const std::vector<i16> silence{0, 0};
    dump.write(silence);  // no file: a no-op, frames stay zero
    CHECK_EQ(dump.frames(), 0u);
    dump.close();
}
