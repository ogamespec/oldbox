#pragma once
#include "pci.hpp"
#include "video.hpp"
#include <array>
#include <span>
#include <vector>

namespace oldbox {

// NVIDIA NV15 (GeForce2 GTS/Pro/Ultra) hardware model, PCI 10de:0150.
//
// The first integration provides the AGP PCI function, the register apertures
// and a PGRAPH command/raster path sufficient for the host-side NV15 demo and
// unit tests.  The register names and offsets follow specs/nv15.md and
// specs/nv15-3d-registry.json (Mesa 7.11.2 NV10/NV11_3D and the NV15 BIOS
// register definitions).  T&L, shaders, texture tiling and most DMA/PFIFO
// channel management are not implemented yet; see the status text.
class Nv15 : public PciDevice, public MemoryDevice, public VideoSource, public IoDevice {
    friend class StateCodec;
public:
    static constexpr u32 kControlBarSize = 16u * 1024u * 1024u;
    static constexpr u32 kFramebufferBarSize = 128u * 1024u * 1024u;
    static constexpr u32 kPgraphMethodBytes = 0x2000u;
    struct Rgba {
        float r = 0.0f, g = 0.0f, b = 0.0f, a = 0.0f;
    };

    Nv15(Bus& bus, u32 memory_mb = 32);
    ~Nv15() override;

    void reset();
    void load_option_rom(std::span<const u8> rom);
    [[nodiscard]] std::span<const u8> video_memory() const { return vram_; }
    [[nodiscard]] std::span<u8> video_memory() { return vram_; }

    // VideoSource: the visible surface is the configured PGRAPH colour target.
    [[nodiscard]] VideoFrame frame() const override;
    [[nodiscard]] bool output_active() const override { return output_active_ || vga_text_ || vga_gfx_; }

    // PCI function and BAR windows.
    void on_bar_written(u8 index, u32 value, u32 size) override;
    u32 config_read32(u8 off) override;
    void config_write32(u8 off, u32 value) override;
    void pci_reset() override { reset(); }

    // Legacy VGA aperture (A0000h-BFFFFh) and I/O ports 3B0h-3DFh.
    u8 legacy_read8(u32 offset);
    void legacy_write8(u32 offset, u8 value);
    u8 io_read8(u16 port) override;
    void io_write8(u16 port, u8 value) override;

    // BAR0 control aperture (PMC/PBUS/PFIFO/PGRAPH/PFB/PEXTDEV).
    u8 read8(u32 offset) override;
    void write8(u32 offset, u8 value) override;
    u16 read16(u32 offset) override;
    void write16(u32 offset, u16 value) override;
    u32 read32(u32 offset) override;
    void write32(u32 offset, u32 value) override;

    // Host-visible method interface used by the demo and tests.  Guest method
    // writes through the PGRAPH MMIO aperture arrive at the same functions.
    void write_method(u32 offset, u32 value);
    [[nodiscard]] u32 read_method(u32 offset) const;
    // Decode an NV04-format push buffer (method 0 binds a subchannel object).
    // The first model accepts any bound subchannel as an NV11_3D object.
    void submit(std::span<const u32> words);

    [[nodiscard]] u64 triangles() const { return triangles_; }
    [[nodiscard]] u64 fragments() const { return fragments_; }
    [[nodiscard]] u32 width() const { return width_; }
    [[nodiscard]] u32 height() const { return height_; }
    [[nodiscard]] std::string status() const;

    // MemoryDevice for the legacy VGA aperture (A0000h-BFFFFh).
    class LegacyWindow : public MemoryDevice {
    public:
        explicit LegacyWindow(Nv15& owner) : owner_(owner) {}
        u8 read8(u32 offset) override { return owner_.legacy_read8(offset); }
        void write8(u32 offset, u8 value) override { owner_.legacy_write8(offset, value); }
        u16 read16(u32 offset) override {
            return u16(owner_.legacy_read8(offset)) | (u16(owner_.legacy_read8(offset + 1)) << 8);
        }
        void write16(u32 offset, u16 value) override {
            owner_.legacy_write8(offset, u8(value));
            owner_.legacy_write8(offset + 1, u8(value >> 8));
        }
        u32 read32(u32 offset) override {
            return u32(owner_.legacy_read8(offset)) | (u32(owner_.legacy_read8(offset + 1)) << 8) |
                   (u32(owner_.legacy_read8(offset + 2)) << 16) |
                   (u32(owner_.legacy_read8(offset + 3)) << 24);
        }
        void write32(u32 offset, u32 value) override {
            for (unsigned i = 0; i < 4; ++i) owner_.legacy_write8(offset + i, u8(value >> (i * 8)));
        }
    private:
        Nv15& owner_;
    };

private:
    struct Vertex {
        float x = 0.0f, y = 0.0f, z = 0.0f, w = 1.0f;
        float color[4] = {1.0f, 1.0f, 1.0f, 1.0f};
        float color1[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        float tex[2][4] = {{0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, 0.0f, 1.0f}};
        bool pos_set = false;
    };
    class FramebufferWindow : public MemoryDevice {
    public:
        explicit FramebufferWindow(Nv15& owner) : owner_(owner) {}
        u8 read8(u32 offset) override;
        void write8(u32 offset, u8 value) override;
        u16 read16(u32 offset) override;
        void write16(u32 offset, u16 value) override;
        u32 read32(u32 offset) override;
        void write32(u32 offset, u32 value) override;
    private:
        Nv15& owner_;
    };

    [[nodiscard]] u32 reg(u32 offset) const {
        return offset < kPgraphMethodBytes ? regs_[(offset >> 2) & 0x7ffu] : 0;
    }
    void set_reg(u32 offset, u32 value) {
        if (offset < kPgraphMethodBytes) regs_[(offset >> 2) & 0x7ffu] = value;
    }
    [[nodiscard]] u32 field(u32 offset, unsigned lo, unsigned hi) const {
        const u32 w = reg(offset);
        return (w >> lo) & ((1u << (hi - lo + 1)) - 1u);
    }

    // PCI/MMIO plumbing.
    void map_windows();
    void map_option_rom();
    [[nodiscard]] u32 control_read(u32 offset) const;
    void control_write(u32 offset, u32 value);
    [[nodiscard]] u8 vram_read8(u32 offset) const;
    void vram_write8(u32 offset, u8 value);
    [[nodiscard]] u32 vram_read32(u32 offset) const;
    void vram_write32(u32 offset, u32 value);

    // PGRAPH method dispatch and raster path.
    void method_vertex_attr(u32 offset, u32 value);
    void flush_vertices();
    void draw_triangle(const Vertex& a, const Vertex& b, const Vertex& c);
    void draw_line(const Vertex& a, const Vertex& b);
    void shade_pixel(int x, int y, const Vertex& v);
    void refresh_output();
    [[nodiscard]] bool surface_geometry(u32& w, u32& h, u32& bpp, u32& pitch) const;
    [[nodiscard]] u32 color_offset() const { return reg(0x210); }
    [[nodiscard]] u32 zeta_offset() const { return reg(0x214); }

    // Texture sampling and register combiners.
    [[nodiscard]] bool texture_enabled(unsigned unit) const;
    [[nodiscard]] Rgba sample_texture(unsigned unit, float s, float t) const;
    [[nodiscard]] Rgba sample_texel(unsigned unit, int x, int y) const;
    [[nodiscard]] Rgba evaluate_combiner(const Rgba& primary, const Rgba& secondary,
                                         const Rgba& texture0, const Rgba& texture1) const;
    [[nodiscard]] Rgba eval_rc_stage(u32 input, u32 output, std::array<Rgba, 16>& vars,
                                     bool rgb) const;

    Bus& bus_;
    u32 memory_mb_;
    std::vector<u8> vram_;
    std::array<u32, kPgraphMethodBytes / 4> regs_{};
    std::array<u32, 0x1000 / 4> pmc_{};
    std::array<u32, 0x1000 / 4> pbus_{};
    std::array<u32, 0x2000 / 4> pfifo_{};
    std::array<u32, 0x1000 / 4> pfb_{};
    std::array<u32, 0x1000 / 4> pextdev_{};

    FramebufferWindow framebuffer_window_{*this};
    LegacyWindow legacy_window_{*this};
    u32 bar0_base_ = 0;
    u32 bar1_base_ = 0;
    u32 bar0_map_base_ = 0;
    u32 bar1_map_base_ = 0;
    bool bar0_mapped_ = false;
    bool bar1_mapped_ = false;
    std::vector<u8> rom_;
    u32 rom_base_ = 0;
    u32 rom_map_base_ = 0;
    u32 rom_map_size_ = 0;
    bool rom_mapped_ = false;
    bool rom_probe_ = false;
    bool rom_enable_ = false;

    std::vector<u32> output_;
    u32 width_ = 0;
    u32 height_ = 0;
    bool output_active_ = false;
    bool surface_dirty_ = true;
    u64 scanout_revision_ = 0;
    u64 triangles_ = 0;
    u64 fragments_ = 0;

    u32 primitive_ = 0;
    Vertex current_;
    std::vector<Vertex> vertices_;

    // Minimal legacy VGA core (text modes) so the NV15 option ROM can run
    // Award POST as the sole display adapter.
    u8 misc_output_ = 0;
    u8 seq_index_ = 0;
    u8 crtc_index_ = 0;
    u8 gfx_index_ = 0;
    u8 attr_index_ = 0;
    bool attr_flipflop_ = false;
    std::array<u8, 0x20> seq_{};
    std::array<u8, 0x100> crtc_{};
    std::array<u8, 0x20> gfx_{};
    std::array<u8, 0x20> attr_{};
    std::array<u16, 256> dac_{};
    u8 dac_write_index_ = 0;
    u8 dac_read_index_ = 0;
    u8 dac_channel_ = 0;
    u8 pixel_mask_ = 0;
    bool retrace_toggle_ = false;
    u8 feature_control_ = 0;
    bool font_loaded_ = false;
    bool vga_text_ = false;
    bool vga_gfx_ = false;
    bool vga_chain4_ = false;
    bool vga_dirty_ = false;
    u32 rom_font_base_ = 0xffffffffu;
    u32 vga_frame_base_ = 0;
    u32 vga_width_ = 0;
    u32 vga_height_ = 0;
    u64 vga_revision_ = 0;
    std::vector<u32> vga_output_;

    // DDC/EDID I2C slave on the CRT connector: the ROM drives SCL/SDA
    // through CRTC 3Fh and senses SDA through CRTC 3Eh.
    struct DdcEdid {
        bool scl_ = true;     // last level written by the host (CRTC 3F bit5)
        bool sda_host_ = true; // host-driven SDA (CRTC 3F bit4)
        bool sda_slave_ = true; // monitor-driven SDA (released = 1)
        bool started_ = false;
        u8 shifter_ = 0;
        u8 bits_left_ = 0;
        bool is_read_ = false;
        bool addressed_ = false;
        bool ack_pending_ = false;
        u16 edid_pos_ = 0;
        std::array<u8, 128> edid_{};
        void host_write(u8 v);
        [[nodiscard]] u8 readback() const;
    } ddc_;

    u8 legacy_plane_byte(u32 offset) const;
    void legacy_plane_write(u32 offset, u8 value);
    [[nodiscard]] u32 dac_color(u8 index) const;
    [[nodiscard]] bool monitor_sense() const;
    [[nodiscard]] bool crtc_pair_active(u16 port) const;
    static u32 locate_rom_font(const std::vector<u8>& rom);
    void update_vga_mode();
    void render_vga_text();
    void render_vga_graphics();
};

// Synthetic demonstration scene built only from NV15 PGRAPH method writes and
// NV04 push-buffer packets.  It is a host-side test payload, not emulation.
void nv15_self_demo(Nv15& nv15, u32 width = 640, u32 height = 480);

} // namespace oldbox
