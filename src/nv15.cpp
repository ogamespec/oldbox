#include "nv15.hpp"
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <format>
#include <limits>
#include <sstream>

namespace oldbox {

namespace {

constexpr u32 kDmaNotify = 0x180;
constexpr u32 kRtHoriz = 0x200;
constexpr u32 kRtVert = 0x204;
constexpr u32 kRtFormat = 0x208;
constexpr u32 kRtPitch = 0x20c;
constexpr u32 kColorOffset = 0x210;
constexpr u32 kZetaOffset = 0x214;
constexpr u32 kTexFormat = 0x220;
constexpr u32 kTexEnable = 0x228;
constexpr u32 kTexOffset = 0x218;
constexpr u32 kTexNpotPitch = 0x230;
constexpr u32 kTexNpotSize = 0x240;
constexpr u32 kTexFilter = 0x248;
constexpr u32 kRcInAlpha = 0x260;
constexpr u32 kRcInRgb = 0x268;
constexpr u32 kRcColor = 0x270;
constexpr u32 kRcOutAlpha = 0x278;
constexpr u32 kRcOutRgb = 0x280;
constexpr u32 kRcFinal0 = 0x288;
constexpr u32 kRcFinal1 = 0x28c;
constexpr u32 kAlphaFuncEnable = 0x300;
constexpr u32 kBlendEnable = 0x304;
constexpr u32 kCullEnable = 0x308;
constexpr u32 kDepthTestEnable = 0x30c;
constexpr u32 kLightingEnable = 0x314;
constexpr u32 kStencilEnable = 0x32c;
constexpr u32 kAlphaFunc = 0x33c;
constexpr u32 kAlphaRef = 0x340;
constexpr u32 kBlendSrc = 0x344;
constexpr u32 kBlendDst = 0x348;
constexpr u32 kBlendColor = 0x34c;
constexpr u32 kBlendEquation = 0x350;
constexpr u32 kDepthFunc = 0x354;
constexpr u32 kColorMask = 0x358;
constexpr u32 kDepthWrite = 0x35c;
constexpr u32 kStencilMask = 0x360;
constexpr u32 kStencilFunc = 0x364;
constexpr u32 kStencilRef = 0x368;
constexpr u32 kStencilFuncMask = 0x36c;
constexpr u32 kStencilFail = 0x370;
constexpr u32 kStencilZfail = 0x374;
constexpr u32 kStencilZpass = 0x378;
constexpr u32 kCullFace = 0x39c;
constexpr u32 kFrontFace = 0x3a0;
constexpr u32 kVertexPos3fX = 0xc00;
constexpr u32 kVertexPos4fX = 0xc18;
constexpr u32 kVertexColor4fR = 0xc50;
constexpr u32 kVertexColor1 = 0xc80;
constexpr u32 kVertexTex0 = 0xca0;
constexpr u32 kVertexTex1 = 0xcc8;
constexpr u32 kVertexFog = 0xce0;
constexpr u32 kVertexBeginEnd = 0xdfc;
constexpr u32 kVtxbufBeginEnd = 0x13fc;
constexpr u32 kNop = 0x100;
constexpr u32 kPfifoPush0 = 0x3200;
constexpr u32 kPfifoPush1 = 0x3204;
constexpr u32 kPfifoDmaStatus = 0x3218;
constexpr u32 kPfifoDma0 = 0x3220;
constexpr u32 kPfifoDma1 = 0x3224;
constexpr u32 kPfifoDma2 = 0x3228;
constexpr u32 kPfifoDma3 = 0x322c;

constexpr u32 kPrimStop = 0;
constexpr u32 kPrimTriangles = 5;
constexpr u32 kPrimTriangleStrip = 6;
constexpr u32 kPrimTriangleFan = 7;
constexpr u32 kPrimQuads = 8;
constexpr u32 kPrimQuadStrip = 9;

float clampf(float v, float lo, float hi) { return std::max(lo, std::min(hi, v)); }
float clamp01(float v) { return clampf(v, 0.0f, 1.0f); }

u32 bytes_per_pixel_for_rt(u32 color_format) {
    switch (color_format & 0x0fu) {
    case 3: return 2; // R5G6B5
    case 5: // X8R8G8B8
    case 8: // A8R8G8B8
    case 9: // B8
        return 4;
    default: return 4;
    }
}

bool compare_func(u32 func, float lhs, float rhs) {
    switch (func & 0xffu) {
    case 0x00: return false;          // NEVER 0x200
    case 0x01: return lhs < rhs;      // LESS
    case 0x02: return lhs == rhs;     // EQUAL
    case 0x03: return lhs <= rhs;     // LEQUAL
    case 0x04: return lhs > rhs;      // GREATER
    case 0x05: return lhs != rhs;     // NOTEQUAL
    case 0x06: return lhs >= rhs;     // GEQUAL
    case 0x07: return true;           // ALWAYS
    default: return false;
    }
}

float blend_factor(u32 factor, const float src[4], const float dst[4], const float constant[4],
                   int channel) {
    switch (factor) {
    case 0x0000: return 0.0f;
    case 0x0001: return 1.0f;
    case 0x0300: return src[channel];
    case 0x0301: return 1.0f - src[channel];
    case 0x0302: return src[3];
    case 0x0303: return 1.0f - src[3];
    case 0x0304: return dst[3];
    case 0x0305: return 1.0f - dst[3];
    case 0x0306: return dst[channel];
    case 0x0307: return 1.0f - dst[channel];
    case 0x0308: return channel < 3 ? std::min(src[3], 1.0f - dst[3]) : 1.0f;
    case 0x8001: return constant[channel];
    case 0x8002: return 1.0f - constant[channel];
    case 0x8003: return constant[3];
    case 0x8004: return 1.0f - constant[3];
    default: return 0.0f;
    }
}

u32 stencil_op(u32 op, u32 current, u32 ref) {
    switch (op) {
    case 0x0000: return 0;
    case 0x150a: return (~current) & 0xffu;
    case 0x1e00: return current & 0xffu;
    case 0x1e01: return ref & 0xffu;
    case 0x1e02: return std::min(current + 1u, 0xffu);
    case 0x1e03: return current ? current - 1u : 0u;
    case 0x8507: return (current + 1u) & 0xffu;
    case 0x8508: return (current - 1u) & 0xffu;
    default: return current & 0xffu;
    }
}

float expand5(u32 v) { return float((v << 3) | (v >> 2)); }
float expand6(u32 v) { return float((v << 2) | (v >> 4)); }

// The following helpers are small local casts so the pixel math stays readable.
Nv15::Rgba make_rgba(float r, float g, float b, float a) { return {clamp01(r), clamp01(g), clamp01(b), clamp01(a)}; }
Nv15::Rgba mul_rgba(const Nv15::Rgba& a, const Nv15::Rgba& b) {
    return {a.r * b.r, a.g * b.g, a.b * b.b, a.a * b.a};
}
Nv15::Rgba add_rgba(const Nv15::Rgba& a, const Nv15::Rgba& b) {
    return {a.r + b.r, a.g + b.g, a.b + b.b, a.a + b.a};
}

int wrap_coord(int mode, float coordinate, int size, bool& border) {
    border = false;
    if (size <= 0) return 0;
    const float xf = coordinate * float(size);
    const int x = int(std::floor(xf));
    switch (mode) {
    case 1: return ((x % size) + size) % size; // repeat
    case 2: { // mirrored repeat
        const int period = size * 2;
        int m = ((x % period) + period) % period;
        if (m >= size) m = period - 1 - m;
        return m;
    }
    case 4: { // clamp to border
        if (x < 0 || x >= size) { border = true; return 0; }
        return x;
    }
    case 5: // clamp (Mesa's NV10 CLAMP uses edge semantics in this path)
    case 3: // clamp to edge
    default:
        return std::max(0, std::min(size - 1, x));
    }
}

} // namespace

// ===========================================================================
// PCI / BAR / control aperture
// ===========================================================================

Nv15::Nv15(Bus& bus, u32 memory_mb)
    : PciDevice(0x10de, 0x0150, 0x03, 0x00, 0x00, 0xa3),
      bus_(bus),
      memory_mb_(std::max<u32>(memory_mb, 8)),
      vram_(std::size_t(std::max<u32>(memory_mb, 8)) * 1024u * 1024u, 0) {
    set_name("NVIDIA NV15 GeForce2 GTS (AGP)");
    set_bar(0, kControlBarSize);
    set_bar(1, kFramebufferBarSize);
    set_expansion_rom(0x10000);
    set_interrupt_pin(1);
    cfg_[0x0c] = 0x08; // cache line, informative
    cfg_[0x2c] = 0xde; // NVIDIA subsystem IDs (reference board)
    cfg_[0x2d] = 0x10;
    cfg_[0x2e] = 0x00;
    cfg_[0x2f] = 0x00;
    // EDID 1.3 for an analogue 1024x768 CRT on the VGA connector (I2C A0h).
    {
        u8* e = ddc_.edid_.data();
        const u8 head[64] = {
            0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00, // header
            0x82, 0x3e, 0xfd, 0x15, 0x01, 0x00, 0x00, 0x00, // "OLB" 0x15FD
            0x01, 0x0a, 0x01, 0x03, 0x6e, 0x22, 0x1b, 0x78, // week 1, 2010, v1.3, 34x27 cm
            0xea, 0x0a, 0x05, 0x8f, 0x55, 0x50, 0x99, 0x27, // DPMS, chromaticity
            0x27, 0x50, 0x54, 0x21, 0x08, 0x00, 0x81, 0x80, // established + standard timings
            0x81, 0x40, 0x81, 0x8f, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x64, 0x19, 0x00, 0x40, 0x41, 0x00, 0x26, 0x30, // DTD: 65.00 MHz 1024x768
        };
        std::memcpy(e, head, sizeof(head));
        const u8 dtd_tail[10] = {0x18, 0x88, 0x36, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x18};
        std::memcpy(e + 62, dtd_tail, sizeof(dtd_tail)); // DTD1 bytes 8..17
        u8 sum = 0;
        for (u32 i = 0; i < 127; ++i) sum = u8(sum + e[i]);
        e[127] = u8(0u - sum);
    }
    reset();
}

Nv15::~Nv15() = default;

void Nv15::reset() {
    std::fill(regs_.begin(), regs_.end(), 0u);
    std::fill(pmc_.begin(), pmc_.end(), 0u);
    std::fill(pbus_.begin(), pbus_.end(), 0u);
    std::fill(pfifo_.begin(), pfifo_.end(), 0u);
    std::fill(pfb_.begin(), pfb_.end(), 0u);
    std::fill(pextdev_.begin(), pextdev_.end(), 0u);
    pmc_[0x200 / 4] = 0x00111110u; // PMEDIA/PFIFO/PGRAPH/PPMI/PFB/PCRTC enabled
    pfb_[0x200 / 4] = 0;           // configured by BIOS/driver
    std::fill(vram_.begin(), vram_.end(), 0u);
    output_.clear();
    width_ = height_ = 0;
    output_active_ = false;
    ++scanout_revision_;
    triangles_ = 0;
    fragments_ = 0;
    primitive_ = 0;
    current_ = Vertex{};
    vertices_.clear();
    misc_output_ = 0;
    seq_index_ = crtc_index_ = gfx_index_ = attr_index_ = 0;
    attr_flipflop_ = false;
    std::fill(seq_.begin(), seq_.end(), 0u);
    std::fill(crtc_.begin(), crtc_.end(), 0u);
    std::fill(gfx_.begin(), gfx_.end(), 0u);
    std::fill(attr_.begin(), attr_.end(), 0u);
    std::fill(dac_.begin(), dac_.end(), 0u);
    dac_write_index_ = dac_read_index_ = dac_channel_ = 0;
    pixel_mask_ = 0;
    feature_control_ = 0;
    font_loaded_ = false;
    if (rom_font_base_ == 0xffffffffu && !rom_.empty()) rom_font_base_ = locate_rom_font(rom_);
    vga_text_ = false;
    vga_gfx_ = false;
    vga_chain4_ = false;
    vga_dirty_ = false;
    vga_frame_base_ = 0;
    vga_width_ = vga_height_ = 0;
    vga_output_.clear();
    ddc_.scl_ = ddc_.sda_host_ = ddc_.sda_slave_ = true;
    ddc_.started_ = ddc_.addressed_ = ddc_.is_read_ = ddc_.ack_pending_ = false;
    ddc_.shifter_ = ddc_.bits_left_ = 0;
    ddc_.edid_pos_ = 0;
    // Power-on VGA defaults: 80x25 colour text, 9-dot font, B8000h, blink.
    // MISC bit0 = IOAS: 0 selects the colour address set (3B4/3BA); the real
    // ROM reads 3CC before programming and treats bit0=1 as a monochrome
    // adapter, so the reset default must say "colour".
    misc_output_ = 0x63;
    seq_[0x01] = 0x09;
    gfx_[0x06] = 0x0e;
    attr_[0x10] = 0x0c;
    crtc_[0x0a] = 0x0d;
    crtc_[0x0b] = 0x0e;
    crtc_[0x14] = 0x0d;
    update_vga_mode();
}

void Nv15::load_option_rom(std::span<const u8> rom) {
    if (rom_map_base_ && rom_mapped_) {
        bus_.unmap_rom(rom_map_base_, rom_map_size_, rom_.data());
        rom_mapped_ = false;
    }
    rom_.assign(rom.begin(), rom.end());
    rom_font_base_ = locate_rom_font(rom_);
    u32 size = 0x10000;
    if (!rom_.empty()) {
        size = 1;
        while (size < rom_.size() && size < 0x100000u) size <<= 1;
        rom_.resize(std::max<std::size_t>(rom_.size(), size), 0xffu);
    }
    set_expansion_rom(size);
    map_option_rom();
}

u32 Nv15::locate_rom_font(const std::vector<u8>& rom) {
    // The ROM embeds the classic IBM 8x16 glyph set; find it by the 'A'
    // (0x41) bitmap, then the base is 0x41*16 bytes earlier.
    static constexpr u8 kGlyphA[16] = {
        0x00, 0x10, 0x38, 0x6c, 0xc6, 0xc6, 0xfe, 0xc6,
        0xc6, 0xc6, 0xc6, 0x00, 0x00, 0x00, 0x00, 0x00};
    for (std::size_t i = 0; i + 16 <= rom.size(); ++i) {
        if (std::memcmp(rom.data() + i, kGlyphA, 16) == 0) {
            const std::size_t base = i - 0x41u * 16u;
            if (i >= 0x41u * 16u && base + 256u * 16u <= rom.size()) return u32(base);
        }
    }
    return 0xffffffffu;
}

void Nv15::map_option_rom() {
    if (rom_mapped_) {
        bus_.unmap_rom(rom_map_base_, rom_map_size_, rom_.data());
        rom_mapped_ = false;
        rom_map_base_ = rom_map_size_ = 0;
    }
    if (rom_base_ && rom_enable_ && !rom_.empty()) {
        bus_.map_rom(rom_base_, u32(rom_.size()), rom_.data(), "NV15 option ROM");
        rom_mapped_ = true;
        rom_map_base_ = rom_base_;
        rom_map_size_ = u32(rom_.size());
    }
}

u32 Nv15::config_read32(u8 off) {
    if ((off & 0xfcu) == 0x14) {
        // BAR1 is the 128 MiB framebuffer aperture: it must advertise the
        // prefetchable attribute (bit 3) so the firmware/PCI arbiter place
        // it in the bridge's prefetchable window.  PciDevice only models the
        // I/O bit, so the attribute is exposed here.
        return PciDevice::config_read32(off) | 0x8u;
    }
    if ((off & 0xfcu) == 0x30) {
        if (rom_probe_ || rom_base_ == 0) {
            u32 mask = (~(rom_size_ - 1u)) & 0xfffff800u;
            return mask | 1u;
        }
        return (rom_base_ & 0xfffff800u) | (rom_enable_ ? 1u : 0u);
    }
    return PciDevice::config_read32(off);
}

void Nv15::config_write32(u8 off, u32 value) {
    const u8 aligned = u8(off & 0xfcu);
    if (aligned == 0x14) value &= ~0x8u; // prefetch bit is read-only
    if (aligned == 0x30) {
        if (value == 0xffffffffu) { rom_probe_ = true; return; }
        rom_probe_ = false;
        rom_enable_ = (value & 1u) != 0;
        rom_base_ = value & 0xfffff800u;
        map_option_rom();
        return;
    }
    PciDevice::config_write32(off, value);
}

void Nv15::on_bar_written(u8 index, u32 value, u32 /*size*/) {
    if (index == 0) bar0_base_ = value & ~(kControlBarSize - 1u);
    else if (index == 1) bar1_base_ = value & ~(kFramebufferBarSize - 1u);
    else return;
    map_windows();
}

void Nv15::map_windows() {
    if (bar0_mapped_ && bar0_base_ != bar0_map_base_) {
        bus_.unmap_device(bar0_map_base_, kControlBarSize, this);
        bar0_mapped_ = false;
    }
    if (bar1_mapped_ && bar1_base_ != bar1_map_base_) {
        bus_.unmap_device(bar1_map_base_, kFramebufferBarSize, &framebuffer_window_);
        bar1_mapped_ = false;
    }
    if (bar0_base_ && !bar0_mapped_) {
        bus_.map_mmio(bar0_base_, kControlBarSize, this, "NV15 control registers");
        bar0_mapped_ = true;
        bar0_map_base_ = bar0_base_;
    }
    if (bar1_base_ && !bar1_mapped_) {
        bus_.map_mmio(bar1_base_, kFramebufferBarSize, &framebuffer_window_, "NV15 framebuffer");
        bar1_mapped_ = true;
        bar1_map_base_ = bar1_base_;
    }
}

u32 Nv15::control_read(u32 offset) const {
    if ((offset & 3u) != 0) return 0;
    if (offset < 0x1000) return pmc_[offset >> 2];
    if (offset >= 0x1000 && offset < 0x2000) return pbus_[(offset - 0x1000) >> 2];
    if (offset >= 0x2000 && offset < 0x4000) {
        const u32 v = pfifo_[(offset - 0x2000) >> 2];
        switch (offset) {
        case kPfifoPush0: return v & 0x1u;                       // ACCESS
        case kPfifoPush1: return v & 0x7fu;                      // CHID 6:0
        case kPfifoDmaStatus:
            return v & ((0x7ffu << 2) | (7u << 13) | (0x7ffu << 18) | (1u << 30));
        case kPfifoDma0: return v & 0x1u;                        // STATE 4:4 reads idle
        case kPfifoDma1: case kPfifoDma2: return v & 0x00fffffcu; // LENGTH/ADDRESS 23:2
        case kPfifoDma3: return v & 0x3u;                        // TARGET_NODE 1:0
        default: return v;
        }
    }
    if (offset >= 0x100000 && offset < 0x101000) {
        if (offset == 0x10020c) return memory_mb_ << 20; // NV_PFB_CSTATUS RAMAMOUNT
        return pfb_[(offset - 0x100000) >> 2];
    }
    if (offset >= 0x101000 && offset < 0x102000) return pextdev_[(offset - 0x101000) >> 2];
    if (offset >= 0x400000 && offset < 0x402000) return read_method(offset - 0x400000);
    return 0;
}

void Nv15::control_write(u32 offset, u32 value) {
    if ((offset & 3u) != 0) return;
    if (offset < 0x1000) { pmc_[offset >> 2] = value; return; }
    if (offset >= 0x1000 && offset < 0x2000) { pbus_[(offset - 0x1000) >> 2] = value; return; }
    if (offset >= 0x2000 && offset < 0x4000) {
        switch (offset) {
        case kPfifoPush0: pfifo_[(offset - 0x2000) >> 2] = value & 0x1u; return;
        case kPfifoPush1: pfifo_[(offset - 0x2000) >> 2] = value & 0x7fu; return;
        case kPfifoDmaStatus:
            pfifo_[(offset - 0x2000) >> 2] =
                value & ((0x7ffu << 2) | (7u << 13) | (0x7ffu << 18) | (1u << 30));
            return;
        case kPfifoDma0: pfifo_[(offset - 0x2000) >> 2] = value & 0x1u; return; // STATE RO
        case kPfifoDma1: case kPfifoDma2:
            pfifo_[(offset - 0x2000) >> 2] = value & 0x00fffffcu;
            return;
        case kPfifoDma3: pfifo_[(offset - 0x2000) >> 2] = value & 0x3u; return;
        default: pfifo_[(offset - 0x2000) >> 2] = value; return;
        }
    }
    if (offset >= 0x100000 && offset < 0x101000) { pfb_[(offset - 0x100000) >> 2] = value; return; }
    if (offset >= 0x101000 && offset < 0x102000) { pextdev_[(offset - 0x101000) >> 2] = value; return; }
    if (offset >= 0x400000 && offset < 0x402000) {
        write_method(offset - 0x400000, value);
        return;
    }
}

u32 Nv15::read32(u32 offset) { return control_read(offset); }
void Nv15::write32(u32 offset, u32 value) { control_write(offset, value); }
u8 Nv15::read8(u32 offset) {
    const u32 word = control_read(offset & ~3u);
    return u8(word >> ((offset & 3u) * 8u));
}
u16 Nv15::read16(u32 offset) {
    const u32 word = control_read(offset & ~3u);
    return u16(word >> ((offset & 2u) * 8u));
}
void Nv15::write8(u32 offset, u8 value) {
    const u32 a = offset & ~3u;
    control_write(a, (control_read(a) & ~(0xffu << ((offset & 3u) * 8u))) |
                     (u32(value) << ((offset & 3u) * 8u)));
}
void Nv15::write16(u32 offset, u16 value) {
    const u32 a = offset & ~3u;
    control_write(a, (control_read(a) & ~(0xffffu << ((offset & 2u) * 8u))) |
                     (u32(value) << ((offset & 2u) * 8u)));
}

u8 Nv15::vram_read8(u32 offset) const {
    return offset < vram_.size() ? vram_[offset] : 0xffu;
}
void Nv15::vram_write8(u32 offset, u8 value) {
    if (offset < vram_.size()) vram_[offset] = value;
}
u32 Nv15::vram_read32(u32 offset) const {
    return u32(vram_read8(offset)) | (u32(vram_read8(offset + 1)) << 8) |
           (u32(vram_read8(offset + 2)) << 16) | (u32(vram_read8(offset + 3)) << 24);
}
void Nv15::vram_write32(u32 offset, u32 value) {
    for (unsigned i = 0; i < 4; ++i) vram_write8(offset + i, u8(value >> (i * 8)));
}

u8 Nv15::FramebufferWindow::read8(u32 offset) { return owner_.vram_read8(offset); }
void Nv15::FramebufferWindow::write8(u32 offset, u8 value) { owner_.vram_write8(offset, value); }
u16 Nv15::FramebufferWindow::read16(u32 offset) {
    return u16(owner_.vram_read8(offset)) | (u16(owner_.vram_read8(offset + 1)) << 8);
}
void Nv15::FramebufferWindow::write16(u32 offset, u16 value) {
    owner_.vram_write8(offset, u8(value));
    owner_.vram_write8(offset + 1, u8(value >> 8));
}
u32 Nv15::FramebufferWindow::read32(u32 offset) { return owner_.vram_read32(offset); }
void Nv15::FramebufferWindow::write32(u32 offset, u32 value) { owner_.vram_write32(offset, value); }

// ===========================================================================
// PGRAPH method dispatch and vertex collection
// ===========================================================================

u32 Nv15::read_method(u32 offset) const {
    if ((offset & 3u) != 0 || offset >= kPgraphMethodBytes) return 0;
    if (offset == 0x6b0 || offset == 0x6b4 || offset == 0x6b8 || offset == 0x6bc)
        return 0; // STATUS idle; trapped address/data/instruction
    return reg(offset);
}

void Nv15::write_method(u32 offset, u32 value) {
    if ((offset & 3u) != 0 || offset >= kPgraphMethodBytes) return;
    if (offset == 0x6b0 || offset == 0x6b4 || offset == 0x6b8 || offset == 0x6bc) return;
    set_reg(offset, value);
    if (offset >= kRtHoriz && offset <= kColorOffset) surface_dirty_ = true;

    if (offset == kVertexBeginEnd || offset == kVtxbufBeginEnd) {
        if (value == kPrimStop) {
            if (current_.pos_set) { vertices_.push_back(current_); current_ = Vertex{}; }
            flush_vertices();
            primitive_ = 0;
        } else {
            if (current_.pos_set) { vertices_.push_back(current_); current_ = Vertex{}; }
            flush_vertices();
            primitive_ = value;
            vertices_.clear();
        }
        return;
    }
    if (offset >= kVertexPos3fX && offset <= kVertexFog) method_vertex_attr(offset, value);
}

void Nv15::method_vertex_attr(u32 offset, u32 value) {
    const float f = std::bit_cast<float>(value);
    if (offset == kVertexPos4fX || offset == kVertexPos3fX) {
        if (current_.pos_set) {
            vertices_.push_back(current_);
            current_ = Vertex{};
        }
        current_.pos_set = true;
        current_.x = f;
        if (offset == kVertexPos3fX) current_.z = 0.0f, current_.w = 1.0f;
        return;
    }
    if (!current_.pos_set) return;
    if (offset >= kVertexPos4fX + 4 && offset <= kVertexPos4fX + 12) {
        const unsigned i = (offset - kVertexPos4fX) / 4;
        if (i == 1) current_.y = f;
        else if (i == 2) current_.z = f;
        else if (i == 3) current_.w = f;
        return;
    }
    if (offset >= kVertexPos3fX + 4 && offset <= kVertexPos3fX + 8) {
        if (offset == kVertexPos3fX + 4) current_.y = f;
        else current_.z = f;
        return;
    }
    if (offset >= kVertexColor4fR && offset <= kVertexColor4fR + 12) {
        current_.color[(offset - kVertexColor4fR) / 4] = f;
        return;
    }
    if (offset >= kVertexColor1 && offset <= kVertexColor1 + 8) {
        current_.color1[(offset - kVertexColor1) / 4] = f;
        return;
    }
    if (offset >= kVertexTex0 && offset <= kVertexTex0 + 12) {
        current_.tex[0][(offset - kVertexTex0) / 4] = f;
        return;
    }
    if (offset >= kVertexTex1 && offset <= kVertexTex1 + 12) {
        current_.tex[1][(offset - kVertexTex1) / 4] = f;
        return;
    }
    // Normal, weight and fog are recorded in the register file but are not
    // consumed by this first-stage fixed-function raster path.
}

void Nv15::submit(std::span<const u32> words) {
    std::array<bool, 8> bound{};
    std::size_t i = 0;
    while (i < words.size()) {
        const u32 header = words[i++];
        if (header & 0x80030000u) break;
        const u32 method = header & 0x1fffu;
        const u32 count = (header >> 18) & 0xfffu;
        const u32 subchannel = (header >> 13) & 7u;
        const bool non_incrementing = (header & 0x40000000u) != 0;
        if (count == 0 || i + count > words.size()) break;
        if (method == 0 && count == 1 && !non_incrementing) {
            bound[subchannel] = true;
            i += count;
            continue;
        }
        if (bound[subchannel]) {
            for (u32 j = 0; j < count; ++j) {
                const u32 m = (non_incrementing ? method : method + 4u * j) & 0x1fffu;
                if (m != kNop) write_method(m, words[i + j]);
            }
        }
        i += count;
    }
}

// ===========================================================================
// Texture access and register combiners
// ===========================================================================

bool Nv15::texture_enabled(unsigned unit) const {
    return (reg(kTexEnable + 4u * unit) & 0x40000000u) != 0;
}

namespace {

struct TexDesc {
    u32 format = 0;
    u32 width = 1, height = 1;
    u32 pitch = 4;
    u32 bpp = 4;
    u32 wrap_s = 1, wrap_t = 1;
    bool rect = false;
};

u32 tex_format_bpp(u32 f) {
    switch (f) {
    case 0: case 1: case 11: case 19: return 1;
    case 2: case 4: case 5: case 16: case 17: return 2;
    default: return 4;
    }
}

} // namespace

Nv15::Rgba Nv15::sample_texel(unsigned unit, int x, int y) const {
    const u32 word = reg(kTexFormat + 4u * unit);
    const u32 f = (word >> 7) & 0x1fu;
    const u32 off = reg(kTexOffset + 4u * unit);
    const bool rect = f >= 16 && f <= 19;
    TexDesc desc{};
    desc.format = f;
    desc.bpp = tex_format_bpp(f);
    if (rect) {
        desc.width = (field(kTexNpotSize + 4u * unit, 16, 31));
        desc.height = field(kTexNpotSize + 4u * unit, 0, 15);
        desc.pitch = field(kTexNpotPitch + 4u * unit, 16, 31);
    } else {
        desc.width = 1u << field(kTexFormat + 4u * unit, 16, 19);
        desc.height = 1u << field(kTexFormat + 4u * unit, 20, 23);
        desc.pitch = desc.width * desc.bpp;
    }
    if (desc.width == 0 || desc.height == 0 || desc.pitch < desc.width * desc.bpp) return {};
    x = ((x % int(desc.width)) + int(desc.width)) % int(desc.width);
    y = ((y % int(desc.height)) + int(desc.height)) % int(desc.height);
    const u32 a = off + u32(y) * desc.pitch + u32(x) * desc.bpp;
    switch (f) {
    case 0: { // L8
        const float l = float(vram_read8(a)) / 255.0f;
        return {l, l, l, 1.0f};
    }
    case 1: case 19: { // I8 / I8_RECT
        const float i = float(vram_read8(a)) / 255.0f;
        return {i, i, i, i};
    }
    case 2: case 16: { // A1R5G5B5
        const u32 v = vram_read8(a) | (u32(vram_read8(a + 1)) << 8);
        return {expand5((v >> 10) & 31u) / 255.0f, expand5((v >> 5) & 31u) / 255.0f,
                expand5(v & 31u) / 255.0f, (v & 0x8000u) ? 1.0f : 0.0f};
    }
    case 4: { // A4R4G4B4
        const u32 v = vram_read8(a) | (u32(vram_read8(a + 1)) << 8);
        return {float((v >> 8) & 15u) / 15.0f, float((v >> 4) & 15u) / 15.0f,
                float(v & 15u) / 15.0f, float((v >> 12) & 15u) / 15.0f};
    }
    case 5: case 17: { // R5G6B5
        const u32 v = vram_read8(a) | (u32(vram_read8(a + 1)) << 8);
        return {expand5((v >> 11) & 31u) / 255.0f, expand6((v >> 5) & 63u) / 255.0f,
                expand5(v & 31u) / 255.0f, 1.0f};
    }
    case 6: case 18: { // A8R8G8B8
        return {float(vram_read8(a + 2)) / 255.0f, float(vram_read8(a + 1)) / 255.0f,
                float(vram_read8(a)) / 255.0f, float(vram_read8(a + 3)) / 255.0f};
    }
    case 7: { // X8R8G8B8
        return {float(vram_read8(a + 2)) / 255.0f, float(vram_read8(a + 1)) / 255.0f,
                float(vram_read8(a)) / 255.0f, 1.0f};
    }
    default:
        return {1.0f, 0.0f, 1.0f, 1.0f};
    }
}

Nv15::Rgba Nv15::sample_texture(unsigned unit, float s, float t) const {
    if (!texture_enabled(unit)) return {};
    const u32 word = reg(kTexFormat + 4u * unit);
    const u32 f = (word >> 7) & 0x1fu;
    const bool rect = f >= 16 && f <= 19;
    u32 w = rect ? field(kTexNpotSize + 4u * unit, 16, 31)
                 : (1u << field(kTexFormat + 4u * unit, 16, 19));
    u32 h = rect ? field(kTexNpotSize + 4u * unit, 0, 15)
                 : (1u << field(kTexFormat + 4u * unit, 20, 23));
    if (w == 0 || h == 0) return {};
    const u32 mode_s = (word >> 24) & 0x0fu;
    const u32 mode_t = (word >> 28) & 0x0fu;
    const u32 filt = reg(kTexFilter + 4u * unit);
    const u32 minify = (filt >> 24) & 0x0fu;
    const u32 magnify = (filt >> 28) & 0x0fu;
    const bool linear = magnify == 2 || (texture_enabled(unit) && (minify == 2 || minify == 4 || minify == 6));
    auto wrap_i = [&](u32 mode, int ix, u32 size, bool& border) {
        return wrap_coord(int(mode), (float(ix) + 0.5f) / float(size), int(size), border);
    };
    if (!linear) {
        bool bs = false, bt = false;
        const int x = wrap_i(mode_s, int(std::floor(s * float(w))), w, bs);
        const int y = wrap_i(mode_t, int(std::floor(t * float(h))), h, bt);
        if (bs || bt) return {};
        return sample_texel(unit, x, y);
    }
    const float u = s * float(w) - 0.5f;
    const float v = t * float(h) - 0.5f;
    const int x0 = int(std::floor(u)), y0 = int(std::floor(v));
    const float fx = u - float(x0), fy = v - float(y0);
    Rgba out{};
    for (int dy = 0; dy < 2; ++dy) {
        for (int dx = 0; dx < 2; ++dx) {
            bool bs = false, bt = false;
            const int ix = wrap_i(mode_s, x0 + dx, w, bs);
            const int iy = wrap_i(mode_t, y0 + dy, h, bt);
            const float weight = (dx ? fx : 1.0f - fx) * (dy ? fy : 1.0f - fy);
            if (bs || bt) continue;
            const Rgba c = sample_texel(unit, ix, iy);
            out.r += c.r * weight; out.g += c.g * weight; out.b += c.b * weight; out.a += c.a * weight;
        }
    }
    return out;
}

namespace {

float rc_map(u32 mapping, float x) {
    switch (mapping & 7u) {
    case 0: return x;
    case 1: return 1.0f - x;
    case 2: return 2.0f * x - 1.0f;
    case 3: return 1.0f - 2.0f * x;
    case 4: return x - 0.5f;
    case 5: return 0.5f - x;
    case 6: return x;
    case 7: return -x;
    default: return x;
    }
}

Nv15::Rgba unpack_argb8(u32 w) {
    return {float((w >> 16) & 255u) / 255.0f, float((w >> 8) & 255u) / 255.0f,
            float(w & 255u) / 255.0f, float((w >> 24) & 255u) / 255.0f};
}

Nv15::Rgba unpack_abgr8(u32 w) {
    return {float(w & 255u) / 255.0f, float((w >> 8) & 255u) / 255.0f,
            float((w >> 16) & 255u) / 255.0f, float((w >> 24) & 255u) / 255.0f};
}

} // namespace

Nv15::Rgba Nv15::eval_rc_stage(u32 input, u32 output, std::array<Rgba, 16>& vars,
                               bool rgb) const {
    auto operand = [&](unsigned shift, unsigned channel) -> float {
        const u32 src = (input >> shift) & 15u;
        const bool alpha_usage = ((input >> (shift + 4)) & 1u) != 0;
        const u32 mapping = (input >> (shift + 5)) & 7u;
        const Rgba v = vars[src & 15u];
        float x;
        if (rgb) {
            if (alpha_usage) x = v.a;
            else x = channel == 0 ? v.r : channel == 1 ? v.g : v.b;
        } else {
            // NV10 alpha combiners use BLUE (0) or ALPHA (1), not red.
            x = alpha_usage ? v.a : v.b;
        }
        return rc_map(mapping, x);
    };
    std::array<float, 3> a{}, b{}, c{}, d{};
    for (unsigned ch = 0; ch < 3; ++ch) {
        a[ch] = operand(24, ch); b[ch] = operand(16, ch);
        c[ch] = operand(8, ch); d[ch] = operand(0, ch);
    }
    std::array<float, 3> ab{}, cd{}, sum{};
    if (rgb && (output & (1u << 13))) {
        const float dot = a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
        ab = {dot, dot, dot};
    } else {
        for (unsigned ch = 0; ch < 3; ++ch) ab[ch] = a[ch] * b[ch];
    }
    if (rgb && (output & (1u << 12))) {
        const float dot = c[0] * d[0] + c[1] * d[1] + c[2] * d[2];
        cd = {dot, dot, dot};
    } else {
        for (unsigned ch = 0; ch < 3; ++ch) cd[ch] = c[ch] * d[ch];
    }
    for (unsigned ch = 0; ch < 3; ++ch) sum[ch] = ab[ch] + cd[ch];
    const u32 ab_out = (output >> 4) & 15u;
    const u32 cd_out = output & 15u;
    const u32 sum_out = (output >> 8) & 15u;
    constexpr u32 kSpare0 = 12;
    float result[3]{};
    if (ab_out == kSpare0) {
        std::copy(ab.begin(), ab.end(), result);
    } else if (cd_out == kSpare0) {
        std::copy(cd.begin(), cd.end(), result);
    } else if (sum_out == kSpare0) {
        std::copy(sum.begin(), sum.end(), result);
    } else {
        return {};
    }
    if (output & (1u << 15)) { // BIAS_BY_NEGATIVE_ONE_HALF
        for (float& x : result) x -= 0.5f;
    }
    switch ((output >> 16) & 3u) {
    case 1: for (float& x : result) x *= 2.0f; break;
    case 2: for (float& x : result) x *= 4.0f; break;
    case 3: for (float& x : result) x *= 0.5f; break;
    default: break;
    }
    if (rgb) return {clamp01(result[0]), clamp01(result[1]), clamp01(result[2]), 0.0f};
    const float alpha = clamp01(result[0]);
    return {alpha, alpha, alpha, alpha};
}

Nv15::Rgba Nv15::evaluate_combiner(const Rgba& primary, const Rgba& secondary,
                                   const Rgba& texture0, const Rgba& texture1) const {
    std::array<Rgba, 16> vars{};
    vars[1] = unpack_argb8(reg(kRcColor));
    vars[2] = unpack_argb8(reg(kRcColor + 4));
    vars[3] = unpack_abgr8(reg(0x2a8)); // FOG_COLOR, ABGR8
    vars[4] = primary;
    vars[5] = secondary;
    vars[8] = texture0;
    vars[9] = texture1;
    vars[12] = primary; // PREVIOUS in stage 0 is PRIMARY_COLOR; hardware spare starts as zero
    for (unsigned unit = 0; unit < 2; ++unit) {
        const u32 rgb_out = reg(kRcOutRgb + 4u * unit);
        const u32 a_out = reg(kRcOutAlpha + 4u * unit);
        if ((rgb_out | a_out) == 0) continue;
        Rgba rgb{};
        if (rgb_out) rgb = eval_rc_stage(reg(kRcInRgb + 4u * unit), rgb_out, vars, true);
        else rgb = {vars[12].r, vars[12].g, vars[12].b, 0.0f};
        float alpha = vars[12].a;
        if (a_out) alpha = eval_rc_stage(reg(kRcInAlpha + 4u * unit), a_out, vars, false).a;
        vars[12] = {rgb.r, rgb.g, rgb.b, alpha};
        vars[14] = add_rgba(vars[12], secondary);
    }
    const u32 f0 = reg(kRcFinal0);
    const u32 f1 = reg(kRcFinal1);
    auto final_slot = [&](u32 word, unsigned shift, int channel) -> float {
        const u32 src = (word >> shift) & 15u;
        const bool alpha_usage = ((word >> (shift + 4)) & 1u) != 0;
        const u32 mapping = (word >> (shift + 5)) & 7u;
        const Rgba v = vars[src & 15u];
        float x;
        if (channel < 0) x = v.a;
        else if (alpha_usage) x = v.a;
        else x = channel == 0 ? v.r : channel == 1 ? v.g : v.b;
        return rc_map(mapping, x);
    };
    Rgba out{};
    const u32 d_src = f0 & 15u;
    float rgb[3]{};
    for (int ch = 0; ch < 3; ++ch) {
        const float a = final_slot(f0, 24, ch);
        const float b = final_slot(f0, 16, ch);
        const float c = final_slot(f0, 8, ch);
        const float d_direct = final_slot(f0, 0, ch);
        const float e = final_slot(f1, 24, ch);
        const float f = final_slot(f1, 16, ch);
        const float d = d_src == 15u ? e * f : d_direct;
        rgb[ch] = clamp01(a * b + (1.0f - a) * c + d);
    }
    out.r = rgb[0]; out.g = rgb[1]; out.b = rgb[2];
    out.a = clamp01(final_slot(f1, 8, -1));
    return out;
}

// ===========================================================================
// Rasterisation and output surface
// ===========================================================================

bool Nv15::surface_geometry(u32& w, u32& h, u32& bpp, u32& pitch) const {
    w = field(kRtHoriz, 16, 31);
    h = field(kRtVert, 16, 31);
    if (w == 0 || h == 0 || w > 4096 || h > 4096) return false;
    bpp = bytes_per_pixel_for_rt(reg(kRtFormat) & 0x0fu);
    pitch = reg(kRtPitch) & 0xffffu;
    if (pitch < w * bpp) pitch = w * bpp;
    return true;
}

void Nv15::refresh_output() {
    u32 w = 0, h = 0, bpp = 0, pitch = 0;
    if (!surface_geometry(w, h, bpp, pitch)) {
        surface_dirty_ = false;
        output_active_ = false;
        return;
    }
    width_ = w;
    height_ = h;
    output_.assign(std::size_t(w) * std::size_t(h), 0xff000000u);
    const u32 rt = reg(kRtFormat);
    const u32 cf = rt & 0x0fu;
    const u32 base = color_offset();
    for (u32 y = 0; y < h; ++y) {
        for (u32 x = 0; x < w; ++x) {
            const u32 a = base + y * pitch + x * bpp;
            u32 rgb = 0;
            if (cf == 3 && bpp == 2) {
                const u32 v = vram_read8(a) | (u32(vram_read8(a + 1)) << 8);
                rgb = (u32(std::lround(expand5((v >> 11) & 31u))) << 16) |
                      (u32(std::lround(expand6((v >> 5) & 63u))) << 8) |
                      u32(std::lround(expand5(v & 31u)));
            } else if ((cf == 5 || cf == 8) && bpp == 4) {
                const u32 v = vram_read32(a);
                rgb = v & 0x00ffffffu;
            }
            output_[std::size_t(y) * w + x] = 0xff000000u | rgb;
        }
    }
    surface_dirty_ = false;
    ++scanout_revision_;
}

VideoFrame Nv15::frame() const {
    if (output_active_ && width_ != 0 && height_ != 0 && !output_.empty()) {
        if (surface_dirty_) {
            const_cast<Nv15*>(this)->refresh_output();
            if (!output_active_) return {};
        }
        return {output_.data(), int(width_), int(height_), int(width_), scanout_revision_};
    }
    if (vga_gfx_) {
        if (vga_dirty_) {
            const_cast<Nv15*>(this)->render_vga_graphics();
            const_cast<Nv15*>(this)->vga_dirty_ = false;
        }
        return {vga_output_.data(), int(vga_width_), int(vga_height_), int(vga_width_), vga_revision_};
    }
    if (vga_text_) {
        if (vga_dirty_) {
            const_cast<Nv15*>(this)->render_vga_text();
            const_cast<Nv15*>(this)->vga_dirty_ = false;
        }
        return {vga_output_.data(), int(vga_width_), int(vga_height_), int(vga_width_), vga_revision_};
    }
    return {};
}

std::string Nv15::status() const {
    std::string txt;
    const u32 to = vga_frame_base_ >> 1;
    for (u32 i = 0; i < 40 && (to + i) < vram_.size(); ++i) {
        const u8 c = vram_[to + i];
        txt += (c >= 32u && c < 127u) ? char(c) : '.';
    }
    std::string txt8;
    for (u32 i = 0; i < 40 && (0xc000u + i) < vram_.size(); ++i) {
        const u8 c = vram_[0xc000u + i];
        txt8 += (c >= 32u && c < 127u) ? char(c) : '.';
    }
    if (std::getenv("OLDBOX_VGA_TEXT")) {
        std::fprintf(stderr, "--- B8000 char plane ---\n");
        for (u32 row = 0; row < 25; ++row) {
            std::string line;
            for (u32 col = 0; col < 80; ++col) {
                const u32 a = 0xc000u + (row * 80 + col) * 2;
                if (a >= vram_.size()) break;
                const u8 c = vram_[a];
                line.push_back(c >= 32 && c < 127 ? char(c) : ' ');
            }
            while (!line.empty() && line.back() == ' ') line.pop_back();
            std::fprintf(stderr, "%s\n", line.c_str());
        }
    }
    return std::format(
        "NV15 GeForce2 GTS (AGP) {}x{}, {} triangles, {} fragments, {} vga_text={} "
        "base={:x} seq1={:02x} gfx6={:02x} attr10={:02x} font={} p2={:02x}{:02x}{:02x}{:02x} "
        "cr3b={:02x} cr28={:02x} cr33={:02x} txt=\"{}\" b8=\"{}\"",
        width_, height_, triangles_, fragments_, output_active_ ? "active" : "idle",
        vga_text_ ? 1 : 0, vga_frame_base_, seq_[0x01], gfx_[0x06], attr_[0x10],
        font_loaded_ ? 1 : 0, vram_[0x20000u], vram_[0x20001u], vram_[0x20002u], vram_[0x20003u],
        crtc_[0x3b], crtc_[0x28], crtc_[0x33],
        txt, txt8);
}

void Nv15::flush_vertices() {
    if (current_.pos_set) {
        vertices_.push_back(current_);
        current_ = Vertex{};
    }
    if (vertices_.empty() || primitive_ == 0) {
        vertices_.clear();
        current_ = Vertex{};
        return;
    }
    auto tri = [&](std::size_t i, std::size_t j, std::size_t k) {
        if (k < vertices_.size()) draw_triangle(vertices_[i], vertices_[j], vertices_[k]);
    };
    switch (primitive_) {
    case kPrimTriangles:
        for (std::size_t i = 0; i + 2 < vertices_.size(); i += 3) tri(i, i + 1, i + 2);
        break;
    case kPrimTriangleStrip:
        for (std::size_t i = 0; i + 2 < vertices_.size(); ++i) {
            if (i & 1u) tri(i + 1, i, i + 2);
            else tri(i, i + 1, i + 2);
        }
        break;
    case kPrimTriangleFan:
        for (std::size_t i = 1; i + 1 < vertices_.size(); ++i) tri(0, i, i + 1);
        break;
    case kPrimQuads:
        for (std::size_t i = 0; i + 3 < vertices_.size(); i += 4) {
            tri(i, i + 1, i + 2);
            tri(i, i + 2, i + 3);
        }
        break;
    case kPrimQuadStrip:
        for (std::size_t i = 0; i + 3 < vertices_.size(); i += 2) {
            tri(i, i + 1, i + 3);
            tri(i, i + 3, i + 2);
        }
        break;
    case 2: // LINES
        for (std::size_t i = 0; i + 1 < vertices_.size(); i += 2) draw_line(vertices_[i], vertices_[i + 1]);
        break;
    case 4: // LINE_STRIP
        for (std::size_t i = 0; i + 1 < vertices_.size(); ++i) draw_line(vertices_[i], vertices_[i + 1]);
        break;
    case 3: // LINE_LOOP
        for (std::size_t i = 0; i + 1 < vertices_.size(); ++i) draw_line(vertices_[i], vertices_[i + 1]);
        if (vertices_.size() > 2) draw_line(vertices_.back(), vertices_.front());
        break;
    default:
        break;
    }
    vertices_.clear();
    u32 w = 0, h = 0, bpp = 0, pitch = 0;
    if (surface_geometry(w, h, bpp, pitch)) {
        output_active_ = true;
        refresh_output();
    }
}

void Nv15::draw_triangle(const Vertex& a, const Vertex& b, const Vertex& c) {
    u32 sw = 0, sh = 0, bpp = 0, spitch = 0;
    if (!surface_geometry(sw, sh, bpp, spitch)) return;
    const float area = (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
    if (std::fabs(area) < 1e-7f) return;
    if (reg(kCullEnable) & 1u) {
        const bool ccw = area > 0.0f;
        const bool front = ccw == ((reg(kFrontFace) & 0x1u) != 0u);
        const u32 mode = reg(kCullFace);
        const bool cull = (mode == 0x404u && front) || (mode == 0x405u && !front) ||
                          (mode == 0x408u);
        if (cull) return;
    }
    const float minxf = std::min({a.x, b.x, c.x});
    const float maxxf = std::max({a.x, b.x, c.x});
    const float minyf = std::min({a.y, b.y, c.y});
    const float maxyf = std::max({a.y, b.y, c.y});
    const int minx = std::max(0, int(std::floor(minxf)));
    const int maxx = std::min(int(sw) - 1, int(std::ceil(maxxf)));
    const int miny = std::max(0, int(std::floor(minyf)));
    const int maxy = std::min(int(sh) - 1, int(std::ceil(maxyf)));
    if (minx > maxx || miny > maxy) return;
    ++triangles_;
    for (int y = miny; y <= maxy; ++y) {
        for (int x = minx; x <= maxx; ++x) {
            const float px = float(x) + 0.5f, py = float(y) + 0.5f;
            const float w0 = ((b.y - c.y) * (px - c.x) + (c.x - b.x) * (py - c.y)) / area;
            const float w1 = ((c.y - a.y) * (px - c.x) + (a.x - c.x) * (py - c.y)) / area;
            const float w2 = 1.0f - w0 - w1;
            if (w0 < 0.0f || w1 < 0.0f || w2 < 0.0f) continue;
            Vertex v{};
            v.x = a.x * w0 + b.x * w1 + c.x * w2;
            v.y = a.y * w0 + b.y * w1 + c.y * w2;
            v.z = a.z * w0 + b.z * w1 + c.z * w2;
            v.w = a.w * w0 + b.w * w1 + c.w * w2;
            for (int k = 0; k < 4; ++k) {
                v.color[k] = a.color[k] * w0 + b.color[k] * w1 + c.color[k] * w2;
                v.color1[k] = a.color1[k] * w0 + b.color1[k] * w1 + c.color1[k] * w2;
            }
            for (int unit = 0; unit < 2; ++unit)
                for (int k = 0; k < 4; ++k)
                    v.tex[unit][k] = a.tex[unit][k] * w0 + b.tex[unit][k] * w1 + c.tex[unit][k] * w2;
            shade_pixel(x, y, v);
        }
    }
}

void Nv15::draw_line(const Vertex& a, const Vertex& b) {
    const int x0 = int(std::lround(a.x)), y0 = int(std::lround(a.y));
    const int x1 = int(std::lround(b.x)), y1 = int(std::lround(b.y));
    const int dx = std::abs(x1 - x0), dy = -std::abs(y1 - y0);
    const int sx = x0 < x1 ? 1 : -1, sy = y0 < y1 ? 1 : -1;
    int err = dx + dy, x = x0, y = y0;
    int steps = 0;
    while (steps++ < 65536) {
        const float t = (dx == 0 && dy == 0) ? 0.0f
            : float(std::abs(x - x0) + std::abs(y - y0)) /
              float(std::max(1, std::abs(x1 - x0) + std::abs(y1 - y0)));
        Vertex v = a;
        v.x = float(x); v.y = float(y);
        v.z = a.z + (b.z - a.z) * t; v.w = a.w + (b.w - a.w) * t;
        for (int k = 0; k < 4; ++k) {
            v.color[k] = a.color[k] + (b.color[k] - a.color[k]) * t;
            v.color1[k] = a.color1[k] + (b.color1[k] - a.color1[k]) * t;
        }
        for (int u = 0; u < 2; ++u)
            for (int k = 0; k < 4; ++k) v.tex[u][k] = a.tex[u][k] + (b.tex[u][k] - a.tex[u][k]) * t;
        shade_pixel(x, y, v);
        if (x == x1 && y == y1) break;
        const int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x += sx; }
        if (e2 <= dx) { err += dx; y += sy; }
    }
}

void Nv15::shade_pixel(int x, int y, const Vertex& v) {
    u32 sw = 0, sh = 0, bpp = 0, spitch = 0;
    if (!surface_geometry(sw, sh, bpp, spitch) || x < 0 || y < 0 || x >= int(sw) || y >= int(sh))
        return;
    const u32 rt = reg(kRtFormat);
    const u32 cf = rt & 0x0fu;
    const u32 base = color_offset();
    auto load_pixel = [&](u32 addr, float out[4]) {
        out[0] = out[1] = out[2] = 0.0f;
        out[3] = 1.0f;
        if (cf == 3 && bpp == 2) {
            const u32 r = vram_read8(addr) | (u32(vram_read8(addr + 1)) << 8);
            out[0] = expand5((r >> 11) & 31u) / 255.0f;
            out[1] = expand6((r >> 5) & 63u) / 255.0f;
            out[2] = expand5(r & 31u) / 255.0f;
        } else if (cf == 5 && bpp == 4) {
            const u32 r = vram_read32(addr);
            out[0] = float((r >> 16) & 255u) / 255.0f;
            out[1] = float((r >> 8) & 255u) / 255.0f;
            out[2] = float(r & 255u) / 255.0f;
        } else if (cf == 8 && bpp == 4) {
            const u32 r = vram_read32(addr);
            out[0] = float((r >> 16) & 255u) / 255.0f;
            out[1] = float((r >> 8) & 255u) / 255.0f;
            out[2] = float(r & 255u) / 255.0f;
            out[3] = float((r >> 24) & 255u) / 255.0f;
        }
    };
    const u32 pixel_addr = base + u32(y) * spitch + u32(x) * bpp;
    float dst[4]{};
    load_pixel(pixel_addr, dst);
    Rgba primary{clamp01(v.color[0]), clamp01(v.color[1]), clamp01(v.color[2]), clamp01(v.color[3])};
    Rgba secondary{clamp01(v.color1[0]), clamp01(v.color1[1]), clamp01(v.color1[2]), clamp01(v.color1[3])};
    auto tex_coord = [&](unsigned unit) {
        const float q = v.tex[unit][3];
        const float inv = std::fabs(q) > 1e-6f ? 1.0f / q : 1.0f;
        return std::pair<float, float>(v.tex[unit][0] * inv, v.tex[unit][1] * inv);
    };
    const auto [s0, t0] = tex_coord(0);
    const auto [s1, t1] = tex_coord(1);
    const Rgba tex0 = sample_texture(0, s0, t0);
    const Rgba tex1 = sample_texture(1, s1, t1);
    Rgba c = evaluate_combiner(primary, secondary, tex0, tex1);
    if ((reg(kAlphaFuncEnable) & 1u) &&
        !compare_func(reg(kAlphaFunc), c.a * 255.0f, float(reg(kAlphaRef) & 0xffu)))
        return;

    const bool z16 = ((rt >> 4) & 3u) == 1;
    const bool depth_on = (reg(kDepthTestEnable) & 1u) != 0;
    const bool depth_write = (reg(kDepthWrite) & 1u) != 0;
    const bool stencil_on = (reg(kStencilEnable) & 1u) != 0 && !z16;
    const u32 zbits = z16 ? 2u : 4u;
    u32 zp = (reg(kRtPitch) >> 16) & 0xffffu;
    if (zp < sw * zbits) zp = sw * zbits;
    const u32 zaddr = zeta_offset() + u32(y) * zp + u32(x) * zbits;
    float stored_z = 0.0f;
    u32 stencil = 0;
    if (depth_on || depth_write || stencil_on) {
        if (z16) stored_z = float(vram_read8(zaddr) | (u32(vram_read8(zaddr + 1)) << 8)) / 65535.0f;
        else {
            const u32 zw = vram_read32(zaddr);
            stored_z = float(zw >> 8) / 16777215.0f;
            stencil = zw & 0xffu;
        }
    }
    bool stencil_pass = true;
    u32 new_stencil = stencil;
    if (stencil_on) {
        const u32 mask = reg(kStencilFuncMask) & 0xffu;
        stencil_pass = compare_func(reg(kStencilFunc), float(reg(kStencilRef) & mask),
                                    float(stencil & mask));
        const bool depth_pass0 = !depth_on || compare_func(reg(kDepthFunc), clamp01(v.z), stored_z);
        const u32 op = stencil_pass ? (depth_pass0 ? reg(kStencilZpass) : reg(kStencilZfail))
                                    : reg(kStencilFail);
        const u32 wm = reg(kStencilMask) & 0xffu;
        new_stencil = (stencil_op(op, stencil, reg(kStencilRef)) & wm) | (stencil & ~wm & 0xffu);
    }
    const bool depth_pass = !depth_on || compare_func(reg(kDepthFunc), clamp01(v.z), stored_z);
    if (!stencil_pass || !depth_pass) {
        if (stencil_on && new_stencil != stencil)
            vram_write32(zaddr, (vram_read32(zaddr) & 0xffffff00u) | new_stencil);
        return;
    }
    if (stencil_on || depth_write) {
        if (z16) {
            if (depth_write) {
                const u32 z = u32(std::lround(clamp01(v.z) * 65535.0f));
                vram_write8(zaddr, u8(z));
                vram_write8(zaddr + 1, u8(z >> 8));
            }
        } else if (depth_write || stencil_on) {
            u32 zw = vram_read32(zaddr);
            if (depth_write) zw = (u32(std::lround(clamp01(v.z) * 16777215.0f)) << 8) | (zw & 0xffu);
            if (stencil_on) zw = (zw & 0xffffff00u) | new_stencil;
            vram_write32(zaddr, zw);
        }
    }

    float src[4] = {c.r, c.g, c.b, c.a};
    if (reg(kBlendEnable) & 1u) {
        const u32 bcw = reg(kBlendColor);
        const float constant[4] = {float((bcw >> 16) & 255u) / 255.0f,
                                   float((bcw >> 8) & 255u) / 255.0f,
                                   float(bcw & 255u) / 255.0f,
                                   float((bcw >> 24) & 255u) / 255.0f};
        const u32 eq = reg(kBlendEquation);
        const u32 sf = reg(kBlendSrc), df = reg(kBlendDst);
        for (int ch = 0; ch < 4; ++ch) {
            const float fs = blend_factor(sf, src, dst, constant, ch);
            const float fd = blend_factor(df, src, dst, constant, ch);
            const float s = src[ch] * fs, d = dst[ch] * fd;
            float r;
            switch (eq) {
            case 0x8007: r = std::min(src[ch], dst[ch]); break;
            case 0x8008: r = std::max(src[ch], dst[ch]); break;
            case 0x800a: r = s - d; break;
            case 0x800b: r = d - s; break;
            case 0x8006:
            default: r = s + d; break;
            }
            src[ch] = clamp01(r);
        }
    }
    const u32 mask = reg(kColorMask);
    float out[4];
    for (int ch = 0; ch < 4; ++ch) {
        const bool enabled = ch == 0 ? (mask & (1u << 16)) != 0 :
                             ch == 1 ? (mask & (1u << 8)) != 0 :
                             ch == 2 ? (mask & 1u) != 0 : (mask & (1u << 24)) != 0;
        out[ch] = enabled ? src[ch] : dst[ch];
    }
    if (cf == 3 && bpp == 2) {
        const u32 r = u32(std::lround(clamp01(out[0]) * 31.0f));
        const u32 g = u32(std::lround(clamp01(out[1]) * 63.0f));
        const u32 b = u32(std::lround(clamp01(out[2]) * 31.0f));
        const u32 px = (r << 11) | (g << 5) | b;
        vram_write8(pixel_addr, u8(px));
        vram_write8(pixel_addr + 1, u8(px >> 8));
    } else if ((cf == 5 || cf == 8) && bpp == 4) {
        u32 px = (u32(std::lround(clamp01(out[0]) * 255.0f)) << 16) |
                 (u32(std::lround(clamp01(out[1]) * 255.0f)) << 8) |
                 u32(std::lround(clamp01(out[2]) * 255.0f));
        if (cf == 8) px |= u32(std::lround(clamp01(out[3]) * 255.0f)) << 24;
        vram_write32(pixel_addr, px);
    }
    ++fragments_;
}

// ===========================================================================
// Host-side NV15 instance demo (push-buffer packets only)
// ===========================================================================

namespace {

u32 fbits(float f) { return std::bit_cast<u32>(f); }

struct DemoVertex {
    float x, y, z;
    float r, g, b, a;
    float s, t;
};

} // namespace

void nv15_self_demo(Nv15& nv15, u32 width, u32 height) {
    width = std::clamp(width, 64u, 2048u);
    height = std::clamp(height, 64u, 2048u);
    const u32 color_offset = 0x00000000u;
    const u32 zeta_offset = 0x00200000u;
    const u32 texture_offset = 0x00500000u;
    if (nv15.video_memory().size() < 0x00510000u + std::size_t(width) * height * 4u + 0x10000u)
        return;

    // Build a 64x64 ARGB8888 checker texture in video memory.  This is the
    // usual guest-side texture upload (the PCI BAR0 memory write path does not
    // have an upload engine in this stage).
    auto vram = nv15.video_memory();
    for (u32 y = 0; y < 64; ++y) {
        for (u32 x = 0; x < 64; ++x) {
            const bool cell = ((x / 16u) ^ (y / 16u)) & 1u;
            const bool border = (x % 16u) == 0 || (y % 16u) == 0;
            u8 r = cell ? 238 : 24;
            u8 g = cell ? 152 : 138;
            u8 b = cell ? 38 : 164;
            if (border) { r = u8(r / 2 + 35); g = u8(g / 2 + 35); b = u8(b / 2 + 45); }
            const u32 o = texture_offset + (y * 64u + x) * 4u;
            vram[o + 0] = b; vram[o + 1] = g; vram[o + 2] = r; vram[o + 3] = 0xff;
        }
    }

    std::vector<u32> pb;
    auto ring = [&](u32 method, std::initializer_list<u32> values, bool ni = false) {
        const u32 count = u32(values.size());
        pb.push_back(((ni ? 1u : 0u) << 30) | (count << 18) | (method & 0x1fffu));
        pb.insert(pb.end(), values.begin(), values.end());
    };
    auto begin = [&]() {
        pb.clear();
        pb.push_back(0x00040000u); // subchannel 0, method 0, count 1
        pb.push_back(0xbeef0001u); // bound NV11_3D (0x96) object handle
    };
    auto submit = [&]() {
        nv15.submit(pb);
        pb.clear();
    };
    auto combiner = [&](bool textured) {
        // RC_IN_RGB0: A=PRIMARY_COLOR (or TEXTURE0), B=ZERO with UNSIGNED_INVERT
        // (=1), AB_OUTPUT=SPARE0.  Alpha uses ALPHA source/usage bits.
        ring(kRcInRgb, {textured ? 0x08200000u : 0x04200000u});
        ring(kRcInAlpha, {textured ? 0x18300000u : 0x14300000u});
        ring(kRcOutRgb, {0x000000c0u});
        ring(kRcOutAlpha, {0x000000c0u});
        ring(kRcOutRgb + 4, {0u}); // unit 1 is unused in this scene
        ring(kRcOutAlpha + 4, {0u});
        ring(kRcFinal0, {0x200c0000u}); // A=1, B=SPARE0, C=D=0
        ring(kRcFinal1, {0x00001c00u}); // alpha = SPARE0.a
    };
    auto submit_triangles = [&](const std::vector<DemoVertex>& vertices, bool textured,
                                bool depth) {
        begin();
        combiner(textured);
        ring(kDepthTestEnable, {depth ? 1u : 0u});
        ring(kDepthWrite, {depth ? 1u : 0u});
        ring(kDepthFunc, {0x201u}); // LESS
        ring(kBlendEnable, {0u});
        ring(kCullEnable, {0u});
        ring(kAlphaFuncEnable, {0u});
        ring(kStencilEnable, {0u});
        ring(kColorMask, {0x01010101u});
        ring(kVtxbufBeginEnd, {kPrimTriangles});
        for (const DemoVertex& v : vertices) {
            ring(kVertexPos4fX, {fbits(v.x), fbits(v.y), fbits(v.z), fbits(1.0f)});
            ring(kVertexColor4fR, {fbits(v.r), fbits(v.g), fbits(v.b), fbits(v.a)});
            ring(kVertexTex0, {fbits(v.s), fbits(v.t), fbits(0.0f), fbits(1.0f)});
        }
        ring(kVtxbufBeginEnd, {kPrimStop});
        submit();
    };

    // Static surface, texture, and final combiner setup.
    begin();
    ring(kRtHoriz, {(width << 16) | 0u});
    ring(kRtVert, {(height << 16) | 0u});
    ring(kRtFormat, {0x00000108u}); // TYPE=LINEAR, DEPTH=Z24S8, COLOR=A8R8G8B8
    ring(kRtPitch, {(width * 4u) | ((width * 4u) << 16)});
    ring(kColorOffset, {color_offset});
    ring(kZetaOffset, {zeta_offset});
    ring(kColorMask, {0x01010101u});
    ring(kTexOffset, {texture_offset});
    ring(kTexFormat, {0x11660300u}); // A8R8G8B8, 64x64, repeat, no mipmap
    ring(kTexFilter, {0x22000000u}); // MAG=LINEAR, MIN=LINEAR
    ring(kTexEnable, {0x40000010u}); // ENABLE, anisotropy field=1
    ring(kTexNpotPitch, {0u});
    ring(kTexNpotSize, {0u});
    submit();

    // 1. Full-screen vertical blue gradient.
    std::vector<DemoVertex> tris;
    auto vtx = [&](float x, float y, float r, float g, float b, float s = 0.0f, float t = 0.0f,
                   float z = 0.0f) {
        tris.push_back({x, y, z, r, g, b, 1.0f, s, t});
    };
    vtx(0, 0, 9 / 255.0f, 15 / 255.0f, 42 / 255.0f);
    vtx(float(width), 0, 24 / 255.0f, 49 / 255.0f, 94 / 255.0f);
    vtx(0, float(height), 24 / 255.0f, 9 / 255.0f, 58 / 255.0f);
    vtx(float(width), 0, 24 / 255.0f, 49 / 255.0f, 94 / 255.0f);
    vtx(float(width), float(height), 5 / 255.0f, 17 / 255.0f, 42 / 255.0f);
    vtx(0, float(height), 24 / 255.0f, 9 / 255.0f, 58 / 255.0f);
    submit_triangles(tris, false, false);

    // 2. A perspective checkerboard floor.
    tris.clear();
    const float floor_y = float(height) * 0.50f;
    vtx(float(width) * 0.16f, floor_y, 1.0f, 1.0f, 1.0f, 0.0f, 0.0f);
    vtx(float(width) * 0.84f, floor_y, 1.0f, 1.0f, 1.0f, 3.0f, 0.0f);
    vtx(float(width) * 1.06f, float(height) * 1.03f, 1.0f, 1.0f, 1.0f, 3.0f, 5.0f);
    vtx(float(width) * 0.16f, floor_y, 1.0f, 1.0f, 1.0f, 0.0f, 0.0f);
    vtx(float(width) * 1.06f, float(height) * 1.03f, 1.0f, 1.0f, 1.0f, 3.0f, 5.0f);
    vtx(float(width) * -0.06f, float(height) * 1.03f, 1.0f, 1.0f, 1.0f, 0.0f, 5.0f);
    submit_triangles(tris, true, false);

    // 3. Depth-tested floating cube.  Face coordinates are transformed on the
    // host only to form a demonstration vertex stream; the GPU model computes
    // the interpolation, texture fetch, depth test and final pixel writes.
    std::fill(vram.begin() + zeta_offset,
              vram.begin() + std::min<std::size_t>(vram.size(), zeta_offset + std::size_t(width) * height * 4u),
              u8(0xff));
    struct V3 { float x, y, z; };
    const V3 cube[8] = {
        {-1,-1,-1}, {1,-1,-1}, {1,1,-1}, {-1,1,-1},
        {-1,-1,1}, {1,-1,1}, {1,1,1}, {-1,1,1},
    };
    const int faces[6][4] = {
        {4,5,6,7}, {1,0,3,2}, {0,4,7,3}, {5,1,2,6}, {3,7,6,2}, {0,1,5,4},
    };
    const float face_color[6][3] = {
        {1.0f, 0.82f, 0.32f}, {0.70f, 0.30f, 0.72f}, {0.36f, 0.50f, 1.0f},
        {0.30f, 0.92f, 0.85f}, {0.95f, 0.96f, 1.0f}, {0.35f, 0.55f, 0.32f},
    };
    const float yaw = 0.62f, pitch = 0.34f;
    const float cy = std::cos(yaw), sy = std::sin(yaw), cx = std::cos(pitch), sx = std::sin(pitch);
    const float aspect = float(width) / float(height);
    const float fcam = 2.35f, cam_dist = 4.8f, cube_scale = 1.08f, center_y = 0.10f;
    auto project = [&](const V3& p) {
        float x1 = p.x * cy + p.z * sy;
        float z1 = -p.x * sy + p.z * cy;
        float y2 = p.y * cx - z1 * sx;
        float z2 = p.y * sx + z1 * cx + center_y;
        const float d = cam_dist - z2;
        const float ndc_x = (fcam / aspect) * x1 / d;
        const float ndc_y = fcam * y2 / d;
        const float ndc_z = (d - 1.0f) / 12.0f;
        return DemoVertex{(ndc_x * 0.5f + 0.5f) * float(width),
                          (1.0f - (ndc_y * 0.5f + 0.5f)) * float(height),
                          clamp01(ndc_z), 0, 0, 0, 1, 0, 0};
    };
    tris.clear();
    for (int f = 0; f < 6; ++f) {
        DemoVertex q[4];
        for (int k = 0; k < 4; ++k) {
            const V3& p = cube[faces[f][k]];
            q[k] = project({p.x * cube_scale, p.y * cube_scale, p.z * cube_scale});
            q[k].r = face_color[f][0]; q[k].g = face_color[f][1]; q[k].b = face_color[f][2];
            q[k].a = 1.0f; q[k].s = float(k == 1 || k == 2); q[k].t = float(k >= 2);
        }
        tris.push_back(q[0]); tris.push_back(q[1]); tris.push_back(q[2]);
        tris.push_back(q[0]); tris.push_back(q[2]); tris.push_back(q[3]);
    }
    submit_triangles(tris, true, true);
}

// ===========================================================================
// Legacy VGA core (text modes)
// ===========================================================================

u32 Nv15::dac_color(u8 index) const {
    const auto expand = [](u8 v) -> u32 { return (u32(v) << 2) | (v >> 4); };
    const u16 v = dac_[index & 0x3fu];
    return 0xff000000u | (expand(u8((v >> 8) & 0x3fu)) << 16) |
           (expand(u8((v >> 4) & 0x3fu)) << 8) | expand(u8(v & 0x3fu));
}

bool Nv15::monitor_sense() const {
    // The ROM's DACDetect drives the DAC around half scale (1Ah..23h) and
    // reads 3C2 bit 4 (INPS0): on a connected colour CRT the sense line
    // reads 1 while the DAC output is at/above half scale.  The machine's
    // monitor is always attached, so reflect the DAC red channel of entry 0.
    return (dac_[0] >> 8) >= 0x20u;
}

bool Nv15::crtc_pair_active(u16 port) const {
    // The CRTC's index/data pair is routed by the written MISC bit0 (IOAS):
    // bit0=1 -> 3D4/3D5, bit0=0 -> 3B4/3B5.  Award's POST uses the mono
    // pair (bit0=0) for its mode-7 text, while the ROM's ForceCRTCIO(1)
    // moves the pair to 3D4 and its IsAdapterPresent then sees the mono
    // pair float high (no co-resident MDA).
    const bool ioas = (misc_output_ & 0x01u) != 0;
    const bool color_pair = (port & 0x00f0u) == 0x00d0u; // 3D4/3D5
    return color_pair ? ioas : !ioas;
}

// DDC (I2C) slave on the CRT connector.  The VGA BIOS bit-bangs the bus
// through CRTC 3Fh (write: bit0 enable, bit4 SDA, bit5 SCL) and senses SDA
// through CRTC 3Eh bit 3 (wired-AND of the host line and the monitor's
// line).  The monitor is a standard EDID 1.3 device at I2C address A0h
// advertising a 1024x768 CRT, so the BIOS's DDC probe finds it.
void Nv15::DdcEdid::host_write(u8 v) {
    const bool scl = (v & 0x20u) != 0;
    const bool sda = (v & 0x10u) != 0;
    const bool scl_rising = scl && !scl_;
    const bool sda_falling = !sda && sda_host_;
    if (std::getenv("OLDBOX_DDC_TRACE"))
        std::fprintf(stderr, "DDC wr %02x scl%d sda%d rising%d fall%d started%d bits%d\n",
                     v, scl, sda, scl_rising, sda_falling, started_, bits_left_);
    if (scl && sda_falling) { // START (or repeated START)
        started_ = true; bits_left_ = 8; shifter_ = 0;
        addressed_ = false; is_read_ = false; edid_pos_ = 0;
        ack_pending_ = false; sda_slave_ = true;
    } else if (scl_rising && started_) {
        if (ack_pending_) { // ACK clock for the address byte
            if (addressed_) { sda_slave_ = false; bits_left_ = 8; }
            else { sda_slave_ = true; started_ = false; } // NACK and park
            ack_pending_ = false;
        } else if (!addressed_) {
            if (bits_left_ > 0) {
                --bits_left_;
                shifter_ = u8((shifter_ << 1) | (sda ? 1u : 0u));
                if (bits_left_ == 0) {
                    const u8 addr = u8(shifter_ >> 1);
                    is_read_ = (shifter_ & 1u) != 0;
                    addressed_ = (addr == 0x50u); // EDID device at 7-bit 50h
                    ack_pending_ = true;
                }
            }
        } else if (is_read_) {
            if (bits_left_ > 0) { // drive one EDID bit while SCL rises
                const u8 byte = edid_[std::min<u16>(edid_pos_, u16(127))];
                sda_slave_ = ((byte >> (bits_left_ - 1u)) & 1u) != 0u;
                --bits_left_;
            } else { // host-ACK clock: release, then advance to the next byte
                sda_slave_ = true;
                bits_left_ = 8;
                ++edid_pos_;
            }
        } else { // host writes (EDID address): ACK every byte
            sda_slave_ = false;
        }
    } else if (scl_rising && !started_) {
        sda_slave_ = true;
    } else if (scl && !sda_falling && sda && !sda_host_) {
        // STOP condition: host raises SDA while SCL is high.
        started_ = false; addressed_ = false; sda_slave_ = true;
    }
    scl_ = scl; sda_host_ = sda;
}

u8 Nv15::DdcEdid::readback() const {
    // CRTC 3Eh: bit2 = SCL, bit3 = SDA (wired-AND of host and monitor lines).
    u8 v = 0;
    if (scl_) v |= 0x04u;
    if (sda_host_ && sda_slave_) v |= 0x08u;
    return v;
}

u8 Nv15::legacy_plane_byte(u32 offset) const {
    if (offset >= 0x20000u) return 0xffu;
    if (seq_[0x04] & 0x08u) { // chain4: linear bytes at A0000
        return offset < vram_.size() ? vram_[offset] : 0xffu;
    }
    int plane;
    const u8 map = gfx_[0x02];
    if (map == 0x01u) plane = 0;
    else if (map == 0x02u) plane = 1;
    else if (map == 0x04u) plane = 2;
    else if (map == 0x08u) plane = 3;
    else plane = int(offset & 1u); // odd/even text addressing
    const bool odd_even = (gfx_[0x06] & 0x02u) != 0;
    const u32 addr = u32(plane) * 0x10000u + (odd_even ? (offset >> 1) : offset);
    return addr < vram_.size() ? vram_[addr] : 0xffu;
}

void Nv15::legacy_plane_write(u32 offset, u8 value) {
    if (offset >= 0x20000u) return;
    if (seq_[0x04] & 0x08u) { // chain4: linear bytes at A0000
        if (offset < vram_.size()) vram_[offset] = value;
        return;
    }
    const u8 map = gfx_[0x02];
    const u32 planes = (map == 0x01u || map == 0x02u || map == 0x04u || map == 0x08u)
                           ? (map == 0x01u ? 1u : map == 0x02u ? 2u : map == 0x04u ? 4u : 8u)
                           : ((offset & 1u) ? 2u : 1u);
    for (int p = 0; p < 4; ++p) {
        if (!(planes & (1u << p))) continue;
        const bool odd_even = (gfx_[0x06] & 0x02u) != 0;
        const u32 addr = u32(p) * 0x10000u + (odd_even ? (offset >> 1) : offset);
        if (addr < vram_.size()) vram_[addr] = value;
        if (p == 2 && (odd_even ? (offset >> 1) : offset) < 0x10000u) font_loaded_ = true;
    }
}

u8 Nv15::legacy_read8(u32 offset) { return legacy_plane_byte(offset); }
void Nv15::legacy_write8(u32 offset, u8 value) {
    legacy_plane_write(offset, value);
    update_vga_mode();
}

u8 Nv15::io_read8(u16 port) {
    switch (port) {
    // The NV15 option ROM treats 3CC bit0 as its colour select: bit0=1
    // routes it to 3D4/3DA and GCR6=0Eh (mode 3); bit0=0 makes it use the
    // 3B4 pair and GCR6=0Ah (mono state).  The real card's IOAS strap
    // therefore reads 1.
    case 0x3c2: return (misc_output_ & 0x0eu) | 0x01u | (monitor_sense() ? 0x10u : 0x00u);
    case 0x3cc: return (misc_output_ & 0x0eu) | 0x01u;
    case 0x3c5: return seq_[seq_index_ & 0x1fu];
    case 0x3d5: case 0x3b5:
        // The NV15 CRTC decodes one index/data pair at a time, selected by
        // the MISC IOAS bit: bit0=1 routes it to 3D4/3D5, bit0=0 to 3B4/3B5.
        // The inactive pair floats high (0FFh), which is what the ROM's
        // IsAdapterPresent mono probe relies on.
        if (!crtc_pair_active(port)) { crtc_index_ = 0xff; return 0xffu; }
        if (crtc_index_ == 0x3e) { crtc_[0x3e] = ddc_.readback(); return crtc_[0x3e]; }
        if (crtc_index_ == 0x36) {
            // Port-1 DDC (panel I2C, CRTC 37h write / 36h read): no panel
            // is attached, so SDA floats high (no ACK) and the BIOS reads
            // "no EDID device" here.
            crtc_[0x36] = u8(0x08u | ((crtc_[0x37] & 0x20u) ? 0x04u : 0x00u));
            return crtc_[0x36];
        }
        return crtc_[crtc_index_];
    case 0x3cf: return gfx_[gfx_index_ & 0x1fu];
    case 0x3c1: {
        const u8 v = attr_[attr_index_ & 0x1fu];
        if (!attr_flipflop_) attr_index_ = 0;
        attr_flipflop_ = false;
        return v;
    }
    case 0x3c0: return attr_index_ & 0x1fu;
    case 0x3d0: return attr_index_ & 0x1fu; // ATTR address readback (mono alias)
    case 0x3d1: {
        const u8 v = attr_[attr_index_ & 0x1fu];
        attr_flipflop_ = false;
        return v;
    }
    case 0x3d2: return (misc_output_ & 0x0eu) | 0x01u; // same IOAS strap
    case 0x3d3: return feature_control_;
    case 0x3c7: return dac_read_index_;
    case 0x3c8: return dac_write_index_;
    case 0x3c9: {
        const u8 v = u8(dac_[dac_read_index_ & 0xffu]);
        dac_read_index_++;
        return v;
    }
    case 0x3da: case 0x3ba:
        attr_flipflop_ = false; // input status resets the ATTR address/data flip-flop
        // Bit0 = display enable (BIOS polls it on 3BA), bit3 = vertical
        // retrace (BIOS waits for both edges), toggled per read.
        retrace_toggle_ = !retrace_toggle_;
        return retrace_toggle_ ? 0x09u : 0x00u;
    default: return 0xffu;
    }
}

void Nv15::io_write8(u16 port, u8 value) {
    switch (port) {
    case 0x3c2:
        misc_output_ = value;
        update_vga_mode();
        return;
    case 0x3d2:
        misc_output_ = value; // mono alias of the MISC output register
        update_vga_mode();
        return;
    case 0x3d3: feature_control_ = value; return;
    case 0x3c4: seq_index_ = value; return;
    case 0x3c5:
        seq_[seq_index_ & 0x1fu] = value;
        update_vga_mode();
        return;
    case 0x3d4: case 0x3b4:
        if (!crtc_pair_active(port)) { crtc_index_ = 0xff; return; }
        crtc_index_ = value; return;
    case 0x3d5: case 0x3b5:
        if (!crtc_pair_active(port)) { crtc_index_ = 0xff; return; }
        if (crtc_index_ == 0x3f) { ddc_.host_write(value); crtc_[0x3f] = value; return; }
        crtc_[crtc_index_] = value;
        if (std::getenv("OLDBOX_CRTC_TRACE"))
            std::fprintf(stderr, "CRTC wr %02x = %02x\n", crtc_index_, value);
        update_vga_mode();
        return;
    case 0x3ce: gfx_index_ = value; return;
    case 0x3cf:
        gfx_[gfx_index_ & 0x1fu] = value;
        update_vga_mode();
        return;
    case 0x3c0:
        if (!attr_flipflop_) { attr_index_ = value & 0x1fu; }
        else {
            attr_[attr_index_ & 0x1fu] = value;
            update_vga_mode();
        }
        attr_flipflop_ = !attr_flipflop_;
        return;
    case 0x3c6: pixel_mask_ = value; return;
    case 0x3c7: dac_read_index_ = value; dac_channel_ = 0; return;
    case 0x3c8: dac_write_index_ = value; dac_channel_ = 0; return;
    case 0x3c9: {
        u16& entry = dac_[dac_write_index_ & 0xffu];
        switch (dac_channel_) {
        case 0: entry = u16((entry & 0x00ffu) | (u16(value & 0x3fu) << 8)); break;
        case 1: entry = u16((entry & 0xff0fu) | (u16(value & 0x3fu) << 4)); break;
        default: entry = u16((entry & 0xfff0u) | (value & 0x3fu)); break;
        }
        if (++dac_channel_ == 3) { dac_channel_ = 0; dac_write_index_++; }
        return;
    }
    default: return;
    }
}

void Nv15::update_vga_mode() {
    const bool text = (attr_[0x10] & 0x01u) == 0;
    if (!text) {
        const bool chain4 = (seq_[0x04] & 0x08u) != 0;
        vga_chain4_ = chain4;
        vga_width_ = chain4 ? 320u : 640u;
        vga_height_ = chain4 ? 200u : 480u;
        vga_gfx_ = true;
        vga_text_ = false;
        vga_dirty_ = true;
        return;
    }
    vga_gfx_ = false;
    switch (gfx_[0x06] & 0x0cu) {
    case 0x08u: vga_frame_base_ = 0x10000u; break; // GCR6 misc 10b: B0000h
    case 0x0cu: vga_frame_base_ = 0x18000u; break; // GCR6 misc 11b: B8000h
    default: vga_frame_base_ = 0x00000u; break;    // GCR6 misc 00b/01b: A0000h
    }
    const bool nine_dot = (seq_[0x01] & 0x01u) != 0;
    vga_width_ = nine_dot ? 720u : 640u;
    vga_height_ = 400u;
    vga_text_ = true;
    vga_dirty_ = true;
}

void Nv15::render_vga_text() {
    if (!vga_text_) return;
    const u32 width = vga_width_;
    const u32 height = vga_height_;
    const u32 cols = width == 720u ? 80u : 80u;
    const u32 rows = height / 16u;
    const u32 cell_w = width / cols;
    const u32 base = vga_frame_base_ >> 1;
    const u32 text_off_base = base;
    const bool blink_enabled = (attr_[0x10] & 0x08u) != 0;
    const u32 cursor = u32(crtc_[0x0e] & 0xffu) | (u32(crtc_[0x0f] & 0xffu) << 8);
    const u32 cursor_row = (cursor / cols);
    const u32 cursor_col = (cursor % cols);
    vga_output_.assign(std::size_t(width) * std::size_t(height), 0xff000000u);
    for (u32 row = 0; row < rows; ++row) {
        for (u32 col = 0; col < cols; ++col) {
            const u32 off = text_off_base + row * cols + col;
            const u8 ch = vram_[off];
            const u8 at = vram_[0x10000u + off];
            const bool blink_on = blink_enabled && (at & 0x80u);
            const bool blink_visible = !blink_on || ((row & 1u) == 0u);
            const u32 fg = dac_color(attr_[at & 0x0fu]);
            const u32 bg = dac_color(attr_[(at >> 4) & 0x0fu]);
            for (u32 sy = 0; sy < 16u; ++sy) {
                u8 glyph = 0;
                if (font_loaded_) {
                    const u32 sel = 0u;
                    const u32 addr = 0x20000u + (vga_frame_base_ >> 1) + sel * 8192u + u32(ch) * 32u + sy;
                    glyph = addr < vram_.size() ? vram_[addr] : 0u;
                } else if (rom_font_base_ != 0xffffffffu) {
                    const u32 addr = rom_font_base_ + u32(ch) * 16u + sy;
                    glyph = addr < rom_.size() ? rom_[addr] : 0u;
                }
                for (u32 sx = 0; sx < cell_w; ++sx) {
                    const bool on = (sx < 8u) && ((glyph & (0x80u >> sx)) != 0);
                    const bool is_cursor =
                        row == cursor_row && col == cursor_col &&
                        sy >= (crtc_[0x0a] & 0x1fu) && sy <= (crtc_[0x0b] & 0x1fu);
                    const u32 color = is_cursor ? fg : on ? fg : bg;
                    const u32 py = row * 16u + sy;
                    const u32 px = col * cell_w + sx;
                    vga_output_[std::size_t(py) * width + px] =
                        blink_visible ? color : bg;
                }
            }
        }
    }
    ++vga_revision_;
}

void Nv15::render_vga_graphics() {
    if (!vga_gfx_) return;
    const u32 width = vga_width_;
    const u32 height = vga_height_;
    vga_output_.assign(std::size_t(width) * std::size_t(height), 0xff000000u);
    if (vga_chain4_) {
        // Packed 256-colour chain4 (mode 13h): bytes from A0000.
        for (u32 y = 0; y < height; ++y) {
            for (u32 x = 0; x < width; ++x) {
                const u32 addr = y * width + x;
                vga_output_[std::size_t(y) * width + x] =
                    addr < vram_.size() ? dac_color(vram_[addr]) : 0xff000000u;
            }
        }
    } else {
        // Planar 16-colour 640x480 (mode 12h): four planes, bit planes.
        for (u32 y = 0; y < height; ++y) {
            const u32 off = y * (width / 8u);
            for (u32 x = 0; x < width; ++x) {
                const u32 byte = off + x / 8u;
                const u32 bit = 7u - (x & 7u);
                u32 idx = 0;
                for (u32 p = 0; p < 4; ++p) {
                    const u32 addr = p * 0x10000u + byte;
                    if (addr < vram_.size() && (vram_[addr] & (1u << bit))) idx |= 1u << p;
                }
                vga_output_[std::size_t(y) * width + x] = dac_color(u8(idx));
            }
        }
    }
    ++vga_revision_;
}

} // namespace oldbox
