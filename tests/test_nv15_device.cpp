#include "tests/test.hpp"
#include "i440bx.hpp"
#include "nv15.hpp"
#include <algorithm>
#include <bit>
#include <cmath>
#include <fstream>
#include <initializer_list>
#include <vector>

using namespace oldbox;

namespace {

constexpr u32 kRtHoriz = 0x200, kRtVert = 0x204, kRtFormat = 0x208, kRtPitch = 0x20c;
constexpr u32 kColorOffset = 0x210, kZetaOffset = 0x214;
constexpr u32 kTexOffset = 0x218, kTexFormat = 0x220, kTexEnable = 0x228, kTexFilter = 0x248;
constexpr u32 kRcInAlpha = 0x260, kRcInRgb = 0x268, kRcOutAlpha = 0x278, kRcOutRgb = 0x280;
constexpr u32 kRcFinal0 = 0x288, kRcFinal1 = 0x28c;
constexpr u32 kAlphaEnable = 0x300, kBlendEnable = 0x304, kDepthEnable = 0x30c;
constexpr u32 kAlphaFunc = 0x33c, kAlphaRef = 0x340;
constexpr u32 kBlendSrc = 0x344, kBlendDst = 0x348, kBlendColor = 0x34c, kBlendEquation = 0x350;
constexpr u32 kDepthFunc = 0x354, kColorMask = 0x358, kDepthWrite = 0x35c;
constexpr u32 kCullEnable = 0x308;
constexpr u32 kVertexPos = 0xc18, kVertexColor = 0xc50, kVertexTex = 0xca0;
constexpr u32 kVtxBufferBeginEnd = 0x13fc;

u32 fbits(float f) { return std::bit_cast<u32>(f); }

struct Pb {
    std::vector<u32> words;
    void begin() {
        words.clear();
        words.push_back(0x00040000u); // subchannel 0 bind
        words.push_back(0xbeef0001u);
    }
    void ring(u32 method, std::initializer_list<u32> values, bool ni = false) {
        words.push_back((ni ? 0x40000000u : 0u) | (u32(values.size()) << 18) | (method & 0x1fffu));
        words.insert(words.end(), values.begin(), values.end());
    }
    void submit(Nv15& nv15) {
        nv15.submit(words);
        words.clear();
    }
};

void combiner(Pb& pb, bool textured) {
    pb.ring(kRcInRgb, {textured ? 0x08200000u : 0x04200000u});
    pb.ring(kRcInAlpha, {textured ? 0x18300000u : 0x14300000u});
    pb.ring(kRcOutRgb, {0x000000c0u});
    pb.ring(kRcOutAlpha, {0x000000c0u});
    pb.ring(kRcOutRgb + 4, {0u});
    pb.ring(kRcOutAlpha + 4, {0u});
    pb.ring(kRcFinal0, {0x200c0000u});
    pb.ring(kRcFinal1, {0x00001c00u});
}

void surface(Pb& pb, u32 w, u32 h, u32 color = 8, u32 zeta = 0x100000u) {
    pb.ring(kRtHoriz, {(w << 16) | 0u});
    pb.ring(kRtVert, {(h << 16) | 0u});
    pb.ring(kRtFormat, {0x100u | color});
    pb.ring(kRtPitch, {(w * 4u) | ((w * 4u) << 16)});
    pb.ring(kColorOffset, {0u});
    pb.ring(kZetaOffset, {zeta});
    pb.ring(kColorMask, {0x01010101u});
}

void vertex(Pb& pb, float x, float y, float z, float r, float g, float b, float a,
            float s = 0.0f, float t = 0.0f) {
    pb.ring(kVertexPos, {fbits(x), fbits(y), fbits(z), fbits(1.0f)});
    pb.ring(kVertexColor, {fbits(r), fbits(g), fbits(b), fbits(a)});
    pb.ring(kVertexTex, {fbits(s), fbits(t), fbits(0.0f), fbits(1.0f)});
}

u32 pixel(const Nv15& nv15, int x, int y) {
    const VideoFrame f = nv15.frame();
    if (!f.valid() || x < 0 || y < 0 || x >= f.width || y >= f.height) return 0xffffffffu;
    return f.pixels[std::size_t(y) * std::size_t(f.stride) + std::size_t(x)] & 0x00ffffffu;
}

void rgb_bytes(u32 p, int& r, int& g, int& b) {
    r = int((p >> 16) & 255u); g = int((p >> 8) & 255u); b = int(p & 255u);
}

void check_rgb_near(u32 p, int r, int g, int b, int tol = 4) {
    int ar, ag, ab;
    rgb_bytes(p, ar, ag, ab);
    CHECK(std::abs(ar - r) <= tol);
    CHECK(std::abs(ag - g) <= tol);
    CHECK(std::abs(ab - b) <= tol);
}

} // namespace

TEST(nv15_pci_ids_bars_and_control_windows) {
    Bus bus(64u * megabyte);
    Nv15 nv15(bus, 32);
    CHECK_EQ(nv15.vendor_id(), 0x10deu);
    CHECK_EQ(nv15.device_id(), 0x0150u);
    CHECK_EQ(nv15.class_code(), 0x03u);
    CHECK_EQ(nv15.subclass(), 0x00u);
    CHECK_EQ(nv15.config_read32(0x00), 0x015010deu);
    CHECK_EQ(nv15.bar_size(0), Nv15::kControlBarSize);
    CHECK_EQ(nv15.bar_size(1), Nv15::kFramebufferBarSize);
    CHECK_EQ(nv15.read8(0x200 + 1), 0x11u); // PMEDIA/PFIFO/PGRAPH/PPMI/PFB/PCRTC bits
    CHECK_EQ(nv15.read32(0x10020c), 32u << 20); // PFB_CSTATUS.RAMAMOUNT

    // BAR sizing probes and independently mapped control/framebuffer windows.
    nv15.config_write32(0x10, 0xffffffffu);
    CHECK_EQ(nv15.config_read32(0x10), 0xff000000u); // 16 MiB aperture
    nv15.config_write32(0x10, 0xf0000000u);
    nv15.config_write32(0x14, 0xffffffffu);
    CHECK_EQ(nv15.config_read32(0x14), 0xf8000008u); // 128 MiB prefetchable aperture
    nv15.config_write32(0x14, 0xe8000000u);
    CHECK_EQ(nv15.config_read32(0x14), 0xe8000008u); // prefetch bit survives base write
    bus.write32(0xf0000000u + 0x400000u + kRtFormat, 0x00000108u);
    CHECK_EQ(nv15.read_method(kRtFormat), 0x00000108u);
    bus.write32(0xf0000000u + 0x400000u + kRtHoriz, (80u << 16) | 4u);
    CHECK_EQ(nv15.read_method(kRtHoriz), (80u << 16) | 4u);
    bus.write32(0xe8000000u + 0x104u, 0x11223344u);
    CHECK_EQ(nv15.video_memory()[0x104], 0x44u);
    CHECK_EQ(nv15.video_memory()[0x105], 0x33u);
    CHECK_EQ(bus.read32(0xe8000000u + 0x104u), 0x11223344u);
    CHECK_EQ(bus.read8(0xf0000000u + 0x400000u + kRtFormat), 0x08u);
}

TEST(nv15_agp_bridge_bus_and_memory_windows) {
    Bus bus(64u * megabyte);
    I440BX northbridge(bus, 64);
    AgpBridge agp(bus, &northbridge);
    northbridge.set_agp_bridge(&agp);
    PciBus pci;
    pci.add_device(&northbridge, 0, 0);
    pci.add_device(&agp, 1, 0);

    // Firmware setup used by Machine when NV15 is enabled: bus 1 behind the
    // 82443BX Device 1 bridge, non-prefetch window F0000000-F0FFFFFF and
    // prefetch window E8000000-EFFFFFFF.
    agp.config_write8(0x19, 1); // SBUSN
    agp.config_write8(0x1a, 1); // SUBUSN
    agp.config_write16(0x20, 0xf000u);
    agp.config_write16(0x22, 0xf0ffu);
    agp.config_write16(0x24, 0xe800u);
    agp.config_write16(0x26, 0xefffu);
    CHECK(agp.in_memory_window(0xf0000000u));
    CHECK(!agp.in_memory_window(0xf1000000u));
    CHECK(agp.in_prefetchable_window(0xe8000000u));
    CHECK(agp.in_prefetchable_window(0xefffffffu));
    CHECK(!agp.in_prefetchable_window(0xf0000000u));

    Nv15 nv15(bus, 32);
    pci.add_device(&nv15, 0, 0, 1);
    CHECK(pci.find_config_target(1, 0, 0) == &nv15);
    // Configuration cycle on bus 1 through the bridge reaches 10de:0150.
    pci.io_write32(0xcf8, 0x80000000u | (1u << 16));
    CHECK_EQ(pci.io_read32(0xcfc), 0x015010deu);

    nv15.config_write32(0x10, 0xf0000000u);
    nv15.config_write32(0x14, 0xe8000000u);
    for (u32 addr : {0xf0000000u, 0xf0800000u})
        CHECK(northbridge.decode_memory(addr).target == I440BX::MemoryTarget::agp);
    for (u32 addr : {0xe8000000u, 0xeff00000u})
        CHECK(northbridge.decode_memory(addr).target == I440BX::MemoryTarget::agp);
    CHECK(northbridge.decode_memory(0xf1000000u).target != I440BX::MemoryTarget::agp);
    CHECK(northbridge.decode_memory(0xe7000000u).target != I440BX::MemoryTarget::agp);

    bus.write32(0xf0000000u + 0x400000u + kRtVert, 480u << 16);
    CHECK_EQ(nv15.read_method(kRtVert), 480u << 16);
    bus.write32(0xe8000000u + 0x200u, 0x89abcdefu);
    CHECK_EQ(nv15.video_memory()[0x200], 0xefu);
}

TEST(nv15_fifo_dispatch_and_method_writes) {
    Bus bus(64u * megabyte);
    Nv15 nv15(bus, 32);
    Pb pb;
    pb.begin();
    pb.ring(kColorMask, {0x01010101u});
    pb.ring(kRtHoriz, {(320u << 16) | 7u, (200u << 16) | 3u});
    // Subchannel 0 is not bound: no bytes after begin+handle should modify the
    // register, while a bound subchannel decodes incrementing and NI packets.
    pb.submit(nv15);
    CHECK_EQ(nv15.read_method(kRtHoriz), (320u << 16) | 7u);
    CHECK_EQ(nv15.read_method(kRtVert), (200u << 16) | 3u);
    CHECK_EQ(nv15.read_method(kColorMask), 0x01010101u);

    std::vector<u32> raw = {0x00040000u, 0x12345678u, 0x00042008u, 0x11111111u};
    // A bare subchannel bind accepts any handle, then count=1/method 0x208.
    // Sanity: malformed/truncated words stop decoding without touching state.
    const u32 before = nv15.read_method(0x208);
    nv15.submit(std::span<const u32>(raw.data(), raw.size() - 1));
    CHECK_EQ(nv15.read_method(0x208), before);

    // NI packet: all data words target VERTEX_BEGIN_END = 0xDFC.  With the
    // value zero this ends a primitive; just verify the store.
    std::vector<u32> ni = {0x00040000u, 0xbeef0001u,
                           0x40000000u | (2u << 18) | 0xdfcu, 0u, 0u};
    nv15.submit(ni);
    CHECK_EQ(nv15.read_method(0xdfc), 0u);
}

TEST(nv15_pfifo_cache1_register_masks) {
    Bus bus(64u * megabyte);
    Nv15 nv15(bus, 32);
    // NV_PFIFO_CACHE1 register file: only the documented field bits are
    // readable/writable; STATE is read-only and reports idle.
    nv15.write32(0x3200, 0xffffffffu); // PUSH0 ACCESS
    CHECK_EQ(nv15.read32(0x3200), 0x1u);
    nv15.write32(0x3204, 0xffffffffu); // PUSH1 CHID 6:0
    CHECK_EQ(nv15.read32(0x3204), 0x7fu);
    nv15.write32(0x3220, 0xffffffffu); // DMA0 ACCESS + STATE
    CHECK_EQ(nv15.read32(0x3220), 0x1u);
    nv15.write32(0x3224, 0xffffffffu); // DMA1 LENGTH 23:2
    CHECK_EQ(nv15.read32(0x3224), 0x00fffffcu);
    nv15.write32(0x3228, 0xffffffffu); // DMA2 ADDRESS 23:2
    CHECK_EQ(nv15.read32(0x3228), 0x00fffffcu);
    nv15.write32(0x322c, 0xffffffffu); // DMA3 TARGET_NODE 1:0
    CHECK_EQ(nv15.read32(0x322c), 0x3u);
    const u32 dma_status_mask = (0x7ffu << 2) | (7u << 13) | (0x7ffu << 18) | (1u << 30);
    nv15.write32(0x3218, 0xffffffffu); // DMA_STATUS
    CHECK_EQ(nv15.read32(0x3218), dma_status_mask);
}

TEST(nv15_vga_register_io) {
    Bus bus(64u * megabyte);
    Nv15 nv15(bus, 32);
    // MISC output write/readback.
    nv15.io_write8(0x3c2, 0x67);
    CHECK_EQ(nv15.io_read8(0x3cc), 0x07u); // bit0 = IOAS strap reads 1 (NV15 ROM convention)
    CHECK_EQ(nv15.io_read8(0x3d2), 0x07u); // 3D2 aliases the MISC readback
    CHECK_EQ(nv15.io_read8(0x3d3), 0x00u); // VGA feature control reads 0
    nv15.io_write8(0x3d2, 0x63);
    CHECK_EQ(nv15.io_read8(0x3cc), 0x03u); // (0x63 & 0x0E) | strap bit0
    // Sequencer and graphics-controller index/data pairs.
    nv15.io_write8(0x3c4, 0x01);
    nv15.io_write8(0x3c5, 0x09);
    CHECK_EQ(nv15.io_read8(0x3c5), 0x09u);
    nv15.io_write8(0x3ce, 0x06);
    nv15.io_write8(0x3cf, 0x0e);
    CHECK_EQ(nv15.io_read8(0x3cf), 0x0eu);
    // The mono CRTC pair (3B4/3B5) floats high: the NV15 IOAS strap routes
    // the CRTC permanently to 3D4/3D5, so the ROM's IsAdapterPresent probe
    // (word write 0AA0Dh to 3B4, word read back) sees AH=FFh -> "no MDA".
    nv15.io_write8(0x3d4, 0x0f);
    nv15.io_write8(0x3d5, 0xa5);
    CHECK_EQ(nv15.io_read8(0x3b5), 0xffu); // mono pair floats
    nv15.io_write16(0x3b4, 0x0daa);
    const u16 probe = nv15.io_read16(0x3b4);
    CHECK_EQ((probe >> 8) & 0xffu, 0xffu); // AH=FF -> not present
    // NV15 CRTC extension registers (flat panel): no aliasing onto 0x08/0x13.
    nv15.io_write8(0x3d4, 0x08);
    nv15.io_write8(0x3d5, 0x00);
    nv15.io_write8(0x3d4, 0x28);
    nv15.io_write8(0x3d5, 0x88);
    CHECK_EQ(nv15.io_read8(0x3d5), 0x88u);
    nv15.io_write8(0x3d4, 0x08);
    CHECK_EQ(nv15.io_read8(0x3d5), 0x00u); // CR08 untouched by the CR28 write
    nv15.io_write8(0x3d4, 0x33);
    nv15.io_write8(0x3d5, 0x03);
    nv15.io_write8(0x3d4, 0x33);
    CHECK_EQ(nv15.io_read8(0x3d5), 0x03u);
    // Attribute controller address/data flip-flop, reset by input status.
    nv15.io_write8(0x3c0, 0x10); // index
    nv15.io_write8(0x3c0, 0x0c); // data
    CHECK_EQ(nv15.io_read8(0x3c1), 0x0cu);
    nv15.io_read8(0x3da); // resets the flip-flop
    nv15.io_write8(0x3c0, 0x11); // now an index again
    nv15.io_write8(0x3c0, 0x00);
    CHECK_EQ(nv15.io_read8(0x3c1), 0x00u);
    // DAC writes: r=6-bit red, g, b packed into one entry.
    nv15.io_write8(0x3c8, 0x00);
    nv15.io_write8(0x3c9, 0x3f); // r
    nv15.io_write8(0x3c9, 0x00); // g
    nv15.io_write8(0x3c9, 0x3f); // b
    nv15.io_write8(0x3c7, 0x00);
    CHECK_EQ(nv15.io_read8(0x3c9), 0x3fu); // low byte of (r<<8 | g<<4 | b)
    // Monitor sense (3C2 bit 4) follows the DAC red level of entry 0:
    // above half scale -> sensed (colour CRT attached).
    nv15.io_write8(0x3c8, 0x00);
    nv15.io_write8(0x3c9, 0x3f); // r
    nv15.io_write8(0x3c9, 0x00); // g
    nv15.io_write8(0x3c9, 0x00); // b
    CHECK_EQ(nv15.io_read8(0x3c2) & 0x10u, 0x10u);
    nv15.io_write8(0x3c8, 0x00);
    nv15.io_write8(0x3c9, 0x10); // r below half scale
    nv15.io_write8(0x3c9, 0x00);
    nv15.io_write8(0x3c9, 0x00);
    CHECK_EQ(nv15.io_read8(0x3c2) & 0x10u, 0x00u);
    // DDC/EDID: the BIOS bit-bangs I2C through CRTC 3Fh (write) and 3Eh
    // (read) and finds an EDID monitor at 7-bit address 50h (A0h).
    auto ddc_bit = [&](u8 bit) { // clock one address/data bit in
        nv15.io_write8(0x3d4, 0x3f);
        nv15.io_write8(0x3d5, u8(0x01u | (bit ? 0x10u : 0u))); // SCL=0, SDA=bit
        nv15.io_write8(0x3d5, u8(0x01u | (bit ? 0x10u : 0u) | 0x20u)); // SCL=1
    };
    auto ddc_readbit = [&]() -> u8 { // readback of the SDA line
        nv15.io_write8(0x3d4, 0x3e);
        return nv15.io_read8(0x3d5) & 0x08u;
    };
    nv15.io_write8(0x3d4, 0x3f); nv15.io_write8(0x3d5, 0x31); // enable, SCL/SDA high
    nv15.io_write8(0x3d5, 0x21); // START: SDA low while SCL high
    for (u8 b : {1u, 0u, 1u, 0u, 0u, 0u, 0u, 1u}) ddc_bit(b); // 1010 0001 = A1 read
    nv15.io_write8(0x3d5, 0x11); // SCL low, SDA released
    nv15.io_write8(0x3d5, 0x31); // ACK clock: host releases SDA, SCL high
    CHECK_EQ(ddc_readbit(), 0x00u); // monitor pulls SDA low -> ACK
    // EDID byte 0 is 00h (all zero bits); byte 1 is FFh (all one bits).
    for (int i = 0; i < 8; ++i) ddc_bit(1); // clock out EDID[0]
    for (int i = 0; i < 8; ++i) { ddc_bit(1); CHECK_EQ(ddc_readbit(), 0x08u); } // EDID[1] = FFh
    // Probe a different address: 1010 0111 = A7 -> NACK (line stays high).
    nv15.io_write8(0x3d5, 0x21);
    for (u8 b : {1u, 0u, 1u, 0u, 0u, 1u, 1u, 1u}) ddc_bit(b);
    nv15.io_write8(0x3d5, 0x11); nv15.io_write8(0x3d5, 0x31);
    CHECK_EQ(ddc_readbit(), 0x08u); // no ACK from a non-EDID address
    nv15.io_write8(0x3d5, 0x01); nv15.io_write8(0x3d5, 0x21); nv15.io_write8(0x3d5, 0x31); // STOP
    // Port-1 DDC (panel, CRTC 37h/36h): no device -> SDA reads high.
    nv15.io_write8(0x3d4, 0x37); nv15.io_write8(0x3d5, 0x31); // SCL=1, SDA=1
    nv15.io_write8(0x3d4, 0x36);
    CHECK_EQ(nv15.io_read8(0x3d5) & 0x0cu, 0x0cu); // SDA=1 (no ACK), SCL=1
    // Legacy VGA aperture: text-mode odd/even plane addressing.
    nv15.io_write8(0x3c4, 0x02);
    nv15.io_write8(0x3c5, 0x03); // map mask: planes 0 and 1
    nv15.legacy_write8(0x18000, 'A'); // B8000 char plane (offset even)
    CHECK_EQ(nv15.legacy_read8(0x18000), 'A');
}

TEST(nv15_vga_rom_font_renders_text) {
    Bus bus(64u * megabyte);
    Nv15 nv15(bus, 32);
    std::ifstream rom_file("assets/vga/NV15_GTS.rom", std::ios::binary);
    const std::vector<u8> rom((std::istreambuf_iterator<char>(rom_file)),
                              std::istreambuf_iterator<char>());
    CHECK(!rom.empty());
    nv15.load_option_rom(rom);
    // 80x25 colour text at B8000 with blink, white on black DAC entry 1.
    nv15.io_write8(0x3c0, 0x10); nv15.io_write8(0x3c0, 0x0c); // ATTR mode control
    nv15.io_write8(0x3ce, 0x06); nv15.io_write8(0x3cf, 0x0e); // GCR misc: B8000
    nv15.io_write8(0x3c8, 1); nv15.io_write8(0x3c9, 0x3f);
    nv15.io_write8(0x3c9, 0x3f); nv15.io_write8(0x3c9, 0x3f); // DAC[1] = white
    nv15.io_write8(0x3c0, 0x07); nv15.io_write8(0x3c0, 0x01); // ATTR[7] -> DAC 1
    nv15.legacy_write8(0x18000, 'A');  // B8000: character 'A'
    nv15.legacy_write8(0x18001, 0x07); // B8001: attribute light gray
    const VideoFrame f = nv15.frame();
    CHECK(f.valid());
    CHECK_EQ(f.width, 720);
    CHECK_EQ(f.height, 400);
    std::size_t lit = 0;
    for (int y = 0; y < f.height; ++y)
        for (int x = 0; x < f.width; ++x)
            if (f.pixels[std::size_t(y) * f.width + x] != 0xff000000u) ++lit;
    CHECK(lit > 20); // the 'A' glyph plus cursor
}

TEST(nv15_renders_gradient_triangle_through_methods) {
    Bus bus(64u * megabyte);
    Nv15 nv15(bus, 32);
    Pb pb;
    pb.begin();
    surface(pb, 64, 64);
    combiner(pb, false);
    pb.ring(kDepthEnable, {0u});
    pb.ring(kDepthWrite, {0u});
    pb.ring(kBlendEnable, {0u});
    pb.ring(kAlphaEnable, {0u});
    pb.ring(kCullEnable, {0u});
    pb.ring(kVtxBufferBeginEnd, {5u}); // TRIANGLES
    vertex(pb, 0, 0, 0, 1, 0, 0, 1);
    vertex(pb, 64, 0, 0, 0, 1, 0, 1);
    vertex(pb, 0, 64, 0, 0, 0, 1, 1);
    pb.ring(kVtxBufferBeginEnd, {0u});
    pb.submit(nv15);
    const VideoFrame f = nv15.frame();
    CHECK(f.valid());
    CHECK_EQ(f.width, 64);
    CHECK_EQ(f.height, 64);
    CHECK(nv15.output_active());
    CHECK_EQ(nv15.triangles(), 1u);
    int r, g, b;
    rgb_bytes(pixel(nv15, 8, 8), r, g, b);
    CHECK(r > g && r > b);
    rgb_bytes(pixel(nv15, 48, 8), r, g, b);
    CHECK(g > r && g > b);
    rgb_bytes(pixel(nv15, 8, 48), r, g, b);
    CHECK(b > r && b > g);
    CHECK_EQ(pixel(nv15, 60, 60), 0u); // outside the triangle
}

TEST(nv15_depth_test_and_alpha_blend) {
    Bus bus(64u * megabyte);
    Nv15 nv15(bus, 32);
    Pb pb;
    pb.begin();
    surface(pb, 32, 32);
    combiner(pb, false);
    pb.ring(kCullEnable, {0u});
    pb.ring(kAlphaEnable, {0u});
    pb.submit(nv15);
    // Clear depth buffer to 1.0.
    auto vram = nv15.video_memory();
    std::fill(vram.begin() + 0x100000, vram.begin() + 0x100000 + 32 * 32 * 4, u8(0xff));

    auto cover = [&](int method, float z, float r, float g, float b, float a) {
        pb.begin();
        pb.ring(kDepthEnable, {1u});
        pb.ring(kDepthWrite, {1u});
        pb.ring(kDepthFunc, {0x201u}); // LESS
        pb.ring(method, {5u});
        vertex(pb, 0, 0, z, r, g, b, a);
        vertex(pb, 32, 0, z, r, g, b, a);
        vertex(pb, 0, 32, z, r, g, b, a);
        vertex(pb, 32, 0, z, r, g, b, a);
        vertex(pb, 32, 32, z, r, g, b, a);
        vertex(pb, 0, 32, z, r, g, b, a);
        pb.ring(kVtxBufferBeginEnd, {0u});
        pb.submit(nv15);
    };
    cover(kVtxBufferBeginEnd, 0.8f, 1, 0, 0, 1); // far red
    CHECK_EQ(pixel(nv15, 8, 8), 0x00ff0000u);
    cover(kVtxBufferBeginEnd, 0.2f, 0, 0, 1, 1); // near blue passes
    CHECK_EQ(pixel(nv15, 8, 8), 0x000000ffu);
    cover(kVtxBufferBeginEnd, 0.7f, 0, 1, 0, 1); // farther green fails
    CHECK_EQ(pixel(nv15, 8, 8), 0x000000ffu);

    // Blend a 50% red source over the existing blue surface.
    pb.begin();
    pb.ring(kDepthEnable, {0u});
    pb.ring(kDepthWrite, {0u});
    pb.ring(kBlendEnable, {1u});
    pb.ring(kBlendSrc, {0x0302u}); // SRC_ALPHA
    pb.ring(kBlendDst, {0x0303u}); // ONE_MINUS_SRC_ALPHA
    pb.ring(kBlendEquation, {0x8006u}); // FUNC_ADD
    pb.ring(kVtxBufferBeginEnd, {5u});
    vertex(pb, 0, 0, 0, 0.5f, 0, 0, 0.5f);
    vertex(pb, 32, 0, 0, 0.5f, 0, 0, 0.5f);
    vertex(pb, 0, 32, 0, 0.5f, 0, 0, 0.5f);
    pb.ring(kVtxBufferBeginEnd, {0u});
    pb.submit(nv15);
    int r, g, b;
    rgb_bytes(pixel(nv15, 8, 8), r, g, b);
    CHECK(std::abs(r - 64) <= 3);
    CHECK(std::abs(b - 128) <= 3);
    CHECK_EQ(g, 0);
}

TEST(nv15_texture_and_combiner_smoke) {
    Bus bus(64u * megabyte);
    Nv15 nv15(bus, 32);
    constexpr u32 tex_off = 0x200000;
    auto vram = nv15.video_memory();
    // 2x2 A8R8G8B8: red, green / blue, white.
    const u32 pixels[4] = {0xffff0000u, 0xff00ff00u, 0xff0000ffu, 0xffffffffu};
    for (int i = 0; i < 4; ++i) {
        vram[tex_off + i * 4 + 0] = u8(pixels[i]);
        vram[tex_off + i * 4 + 1] = u8(pixels[i] >> 8);
        vram[tex_off + i * 4 + 2] = u8(pixels[i] >> 16);
        vram[tex_off + i * 4 + 3] = 0xff;
    }
    Pb pb;
    pb.begin();
    surface(pb, 16, 16, 8, 0x100000);
    pb.ring(kTexOffset, {tex_off});
    pb.ring(kTexFormat, {0x11110300u}); // A8R8G8B8, 2x2, repeat
    pb.ring(kTexFilter, {0x11000000u}); // nearest
    pb.ring(kTexEnable, {0x40000000u});
    combiner(pb, true);
    pb.ring(kDepthEnable, {0u});
    pb.ring(kDepthWrite, {0u});
    pb.ring(kBlendEnable, {0u});
    pb.ring(kAlphaEnable, {0u});
    pb.ring(kCullEnable, {0u});
    pb.ring(kVtxBufferBeginEnd, {8u}); // QUADS
    // Texture coordinate (0.25,0.25) = 1/2 pixel in the 2x2 texture: sample
    // the centre of the first texel at each screen corner.
    vertex(pb, 0, 0, 0, 1, 1, 1, 1, 0.25f, 0.25f);
    vertex(pb, 16, 0, 0, 1, 1, 1, 1, 0.75f, 0.25f);
    vertex(pb, 16, 16, 0, 1, 1, 1, 1, 0.75f, 0.75f);
    vertex(pb, 0, 16, 0, 1, 1, 1, 1, 0.25f, 0.75f);
    pb.ring(kVtxBufferBeginEnd, {0u});
    pb.submit(nv15);
    check_rgb_near(pixel(nv15, 4, 4), 255, 0, 0);
    check_rgb_near(pixel(nv15, 12, 4), 0, 255, 0);
    check_rgb_near(pixel(nv15, 4, 12), 0, 0, 255);
    check_rgb_near(pixel(nv15, 12, 12), 255, 255, 255);
}

TEST(nv15_self_demo_renders_a_frame) {
    Bus bus(64u * megabyte);
    Nv15 nv15(bus, 32);
    nv15_self_demo(nv15, 320, 240);
    const VideoFrame f = nv15.frame();
    CHECK(f.valid());
    CHECK_EQ(f.width, 320);
    CHECK_EQ(f.height, 240);
    CHECK(nv15.output_active());
    CHECK(nv15.triangles() >= 16u); // 2 background + 2 floor + 12 cube triangles
    CHECK(nv15.fragments() > 320u * 240u / 2u);
    // Background, checker floor and the textured cube all contribute distinct
    // colours; a uniform/black frame would mean the method path did nothing.
    const u32 top_left = pixel(nv15, 4, 4) & 0x00ffffffu;
    const u32 floor_pixel = pixel(nv15, 160, 225) & 0x00ffffffu;
    const u32 centre = pixel(nv15, 160, 120) & 0x00ffffffu;
    CHECK(top_left != 0u);
    CHECK(floor_pixel != top_left);
    CHECK(centre != top_left);
    CHECK(centre != floor_pixel);
    u32 unique = 0;
    for (int y = 0; y < 240; y += 7) for (int x = 0; x < 320; x += 7) {
        if ((pixel(nv15, x, y) & 0x00ffffffu) != top_left) ++unique;
    }
    CHECK(unique > 200u);
}
