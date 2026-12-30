#pragma once
#include "pci.hpp"
#include "piix4.hpp"
#include <array>
#include <functional>
#include <memory>

namespace oldbox {

class AgpBridge;

// Intel 82443BX Host Bridge / DRAM controller / AGP bridge (440BX AGPset).
//
// Device 0 is the Host-to-PCI bridge: PCI command/status, the graphics
// aperture base/size/translation registers, the complete DRAM configuration
// block (NBXCFG, DRAMC, DRAMT, PAM, DRB, FDHC, MBSC, SMRAM, ESMRAMC, RPS,
// SDRAMC, PGPOL), power management (PMCR/SCRR), error reporting
// (EAP/ERRCMD/ERRSTS + the AGP capability block) and the thermal throttling
// and buffer control registers.  Device 1 is the virtual Host-to-AGP
// PCI-to-PCI bridge.
//
// The class also owns the chip-set side of the system address map: DRAM row
// selection from DRB[7:0], the two FDHC holes, PAM attributes, compatible and
// extended SMRAM/TSEG, the AGP memory windows and the graphics aperture with
// its GART translation table.
class I440BX : public PciDevice, public IoDevice {
    friend class StateCodec;
public:
    enum class MemoryTarget { dram, pci, agp, smram, tseg, none };
    enum class AccessOrigin { host, pci, agp };
    enum class AccessKind { data, code };
    enum class IoDecode { internal, pci, agp };

    struct MemoryDecode {
        MemoryTarget target = MemoryTarget::pci;
        // DRAM address after TSEG/HI-SMRAM/AGP-aperture translation.
        u32 address = 0;
        // False when an enabled AGP aperture access hit an invalid GART entry;
        // the access then terminates without touching DRAM.
        bool valid_entry = true;
    };

    I440BX(Bus& bus, u32 memory_mb, bool agp_disabled = false, bool host_100mhz = false);
    ~I440BX() override;

    I440BX(const I440BX&) = delete;
    I440BX& operator=(const I440BX&) = delete;

    void set_memory_size(u32 mb) { memory_mb_ = mb; }

    u8 config_read8(u8 off) override;
    u16 config_read16(u8 off) override;
    u32 config_read32(u8 off) override;
    void config_write8(u8 off, u8 value) override;
    void config_write16(u8 off, u16 value) override;
    void config_write32(u8 off, u32 value) override;
    void pci_reset() override;
    void on_config_master_abort() override;
    [[nodiscard]] bool config_partial_writes_are_native() const override { return true; }

    // PM2_CTL at I/O 0022h (only decoded while PMCR.SCRE = 1).
    u8 io_read8(u16 port) override;
    void io_write8(u16 port, u8 value) override;

    // --- system address map -------------------------------------------------
    [[nodiscard]] u32 top_of_memory() const;
    [[nodiscard]] int dram_row(u32 addr) const;       // -1 when no row matches
    [[nodiscard]] u32 row_size_mb(int row) const;
    [[nodiscard]] bool dram_selected(u32 addr) const;
    [[nodiscard]] u8 pam_attributes(u32 addr) const;
    [[nodiscard]] MemoryDecode decode_memory(u32 addr, AccessOrigin origin = AccessOrigin::host,
                                             AccessKind kind = AccessKind::data, bool write = false);
    [[nodiscard]] IoDecode decode_io(u16 port) const;

    // --- SMRAM / TSEG -------------------------------------------------------
    [[nodiscard]] bool smram_global_enabled() const { return (cfg_[0x72] & 0x08) != 0; }
    [[nodiscard]] bool smram_locked() const { return d_lck_; }
    [[nodiscard]] bool smram_open() const { return !d_lck_ && (cfg_[0x72] & 0x40) != 0; }
    [[nodiscard]] bool smram_closed() const { return (cfg_[0x72] & 0x20) != 0; }
    [[nodiscard]] bool hi_smram_enabled() const { return (cfg_[0x73] & 0x80) != 0; }
    [[nodiscard]] bool tseg_enabled() const { return (cfg_[0x73] & 0x01) != 0; }
    [[nodiscard]] u32 tseg_size() const;
    // Table 4-4: D_OPEN (before D_LCK), SMM mode and D_CLS select visibility.
    [[nodiscard]] bool smram_visible(bool smm, bool code) const;

    // --- graphics aperture --------------------------------------------------
    [[nodiscard]] bool aperture_global_enabled() const { return (cfg_[0x51] & 0x02) != 0; }
    [[nodiscard]] bool aperture_pci_enabled() const { return (cfg_[0x51] & 0x04) == 0; }
    [[nodiscard]] u32 aperture_size() const;
    [[nodiscard]] u32 aperture_base() const;
    [[nodiscard]] bool in_aperture(u32 addr) const;
    // GART entry: bits 31:12 page frame, bit 0 valid, bits 11:1 reserved.
    [[nodiscard]] bool translate_aperture(u32 addr, u32& dram_addr, bool& invalid_entry);

    // --- VGA / MDA routing (NBXCFG.MDAP + Device 1 BCTRL.VGA_EN) ------------
    [[nodiscard]] bool mda_present() const { return (cfg_[0x50] & 0x20) != 0; }
    [[nodiscard]] bool agp_disabled() const { return agp_disabled_; }
    [[nodiscard]] bool host_100mhz() const { return host_100mhz_; }
    [[nodiscard]] u8 pm2_ctl() const { return pm2_ctl_; }

    // --- error reporting ----------------------------------------------------
    void set_serr_callback(std::function<void(bool)> cb) { serr_cb_ = std::move(cb); }
    void set_smm_source(std::function<bool()> cb) { smm_source_ = std::move(cb); }
    void set_agp_bridge(AgpBridge* bridge) { agp_bridge_ = bridge; }
    [[nodiscard]] bool smm_active() const { return smm_source_ && smm_source_(); }

    // Hardware events.  Each takes the same path as the silicon: status bits
    // are set (write-1-to-clear), the ECC address is logged while the error
    // flags are clear, and SERR# is driven when the matching ERRCMD enable is
    // set and either SERRE (Device 0) or SERRE1 (Device 1) is enabled.
    void log_dram_ecc_error(bool multiple, u8 row, u32 addr);
    void log_aperture_error();
    void log_agp_outside_aperture();
    void log_invalid_agp_dram_read();
    void log_thermal(bool read);
    void report_target_abort(AccessOrigin origin);
    void report_master_abort(AccessOrigin origin);
    void report_parity_error(AccessOrigin origin);
    void log_extended_smram_error();
    // Re-evaluates the level-mode SERR# output after an enable/status change.
    void refresh_serr();

    // Maps/unmaps the chipset-owned windows (AGP aperture, HI-SMRAM, TSEG
    // alias) after a programming change or a state load.
    void refresh_mappings();

    [[nodiscard]] std::string describe() const;

private:
    // --- register plumbing --------------------------------------------------
    void init_registers();
    void write_register_byte(u8 off, u8 value);
    [[nodiscard]] u8 read_cfg8(u8 off) const;
    [[nodiscard]] u32 register_dword(u8 off) const;
    [[nodiscard]] bool serr_gate() const;
    void assert_serr();
    void refresh_serr_level();
    void set_errsts(u16 bits);
    [[nodiscard]] bool tseg_range(u32 addr, u32& start, u32& end) const;
    [[nodiscard]] bool hi_smram_range(u32 addr) const;

    friend class ApertureWindow;
    friend class SmramAliasWindow;
    friend class SmramWindow;

    Bus& bus_;
    u32 memory_mb_;
    bool d_lck_ = false;
    bool agp_disabled_ = false; // PMCR[1] strap
    bool host_100mhz_ = false;  // NBXCFG[13:12] strap
    bool svid_written_ = false;
    bool sid_written_ = false;
    u8 pm2_ctl_ = 0;
    bool serr_level_ = false;
    std::function<void(bool)> serr_cb_;
    std::function<bool()> smm_source_;
    AgpBridge* agp_bridge_ = nullptr;

    struct GartTlbEntry {
        u32 tag = 0xffffffffu;
        u32 page = 0;
        bool valid = false;
    };
    mutable std::array<GartTlbEntry, 16> gart_tlb_{};

    // Chipset-owned bus windows.  The A0000h compatible SMRAM window is built
    // by the machine (it has to wrap the VGA decoder).
    std::unique_ptr<MemoryDevice> aperture_window_;
    u32 aperture_map_base_ = 0;
    u32 aperture_map_size_ = 0;
    std::unique_ptr<MemoryDevice> hi_window_;
    u32 hi_map_base_ = 0;
    u32 hi_map_size_ = 0;
    std::unique_ptr<MemoryDevice> tseg_window_;
    u32 tseg_map_base_ = 0;
    u32 tseg_map_size_ = 0;
    // PCI holes carved out of DRAM: the two FDHC holes and the normal
    // (non-alias) TSEG range.  One stateless device serves all three.
    std::unique_ptr<MemoryDevice> pci_hole_;
    bool fdhc_low_mapped_ = false;
    bool fdhc_high_mapped_ = false;
    bool tseg_hole_mapped_ = false;
    u32 fdhc_low_base_ = 0;
    u32 fdhc_low_size_ = 0;
    u32 fdhc_high_base_ = 0;
    u32 fdhc_high_size_ = 0;
    u32 tseg_hole_base_ = 0;
    u32 tseg_hole_size_ = 0;

    std::array<u8, 256> shadow_{}; // state-compat scratch; also saver of flags
};

// PCI-to-PCI bridge entity of the 82443BX (Device 1).
class AgpBridge : public PciDevice {
public:
    explicit AgpBridge(Bus& bus, I440BX* northbridge = nullptr);
    u8 config_read8(u8 off) override;
    u16 config_read16(u8 off) override;
    u32 config_read32(u8 off) override;
    void config_write8(u8 off, u8 value) override;
    void config_write16(u8 off, u16 value) override;
    void config_write32(u8 off, u32 value) override;
    [[nodiscard]] bool config_space_enabled() const override;
    [[nodiscard]] bool config_partial_writes_are_native() const override { return true; }
    void on_config_master_abort() override;

    [[nodiscard]] bool vga_enabled() const { return (cfg_[0x3e] & 0x08) != 0; }
    [[nodiscard]] bool isa_enabled() const { return (cfg_[0x3e] & 0x04) != 0; }
    [[nodiscard]] bool in_io_window(u16 port) const;
    [[nodiscard]] bool in_memory_window(u32 addr) const;
    [[nodiscard]] bool in_prefetchable_window(u32 addr) const;
    [[nodiscard]] bool in_vga_io_range(u16 port) const;
    [[nodiscard]] bool in_mda_io_range(u16 port) const;
    // Hardware error events on the AGP side (SSTS bits 15:12 are W1C).
    void set_ssts_status(u8 high_nibble) { cfg_[0x1f] |= u8(high_nibble & 0xf0); }

private:
    Bus& bus_;
    I440BX* northbridge_ = nullptr;
};

// Serves the 640 KiB-1 MiB BIOS area (C0000h-FFFFFh).  Reads with the PAM
// RE bit clear come from the system flash (C8000-FFFFF) or the VGA option
// ROM (C0000-C7FFF).  This mirrors the reference board, where the flash is
// decoded across C8000-FFFFF by board logic.
class PamWindow : public MemoryDevice {
public:
    PamWindow(I440BX& nb, u8* ram, const u8* rom, u32 rom_size,
              std::function<bool()> lower_bios_enabled = {}, MemoryDevice* flash = nullptr,
              const u8* vga_rom = nullptr, u32 vga_rom_size = 0)
        : nb_(nb), ram_(ram), rom_(rom), rom_size_(rom_size),
          lower_bios_enabled_(std::move(lower_bios_enabled)), flash_(flash),
          vga_rom_(vga_rom), vga_rom_size_(vga_rom_size) {}
    u8 read8(u32 offset) override;
    void write8(u32 offset, u8 value) override;
    u16 read16(u32 offset) override;
    void write16(u32 offset, u16 value) override;
    u32 read32(u32 offset) override;
    void write32(u32 offset, u32 value) override;
private:
    static constexpr u32 kBase = 0xc0000;
    [[nodiscard]] u8 pam_bits(u32 addr) const;
    [[nodiscard]] u8 rom_byte(u32 addr) const;
    [[nodiscard]] u32 flash_offset(u32 addr) const;
    I440BX& nb_;
    u8* ram_;
    const u8* rom_;
    u32 rom_size_;
    std::function<bool()> lower_bios_enabled_;
    MemoryDevice* flash_ = nullptr;
    const u8* vga_rom_ = nullptr;
    u32 vga_rom_size_ = 0;
};

// Compatible SMRAM (A0000h-BFFFFh).  When SMRAM decode is active for the
// current access the 128 KiB comes from DRAM, otherwise it is the legacy VGA
// window (S3 Trio64 planar memory on the reference board).
class SmramWindow : public MemoryDevice {
public:
    SmramWindow(I440BX& nb, Bus& bus, MemoryDevice* vga, std::function<bool()> smm)
        : nb_(nb), bus_(bus), vga_(vga), smm_(std::move(smm)) {}
    u8 read8(u32 offset) override;
    void write8(u32 offset, u8 value) override;
    u16 read16(u32 offset) override;
    void write16(u32 offset, u16 value) override;
    u32 read32(u32 offset) override;
    void write32(u32 offset, u32 value) override;
private:
    static constexpr u32 kBase = 0xa0000;
    static constexpr u32 kSize = 0x20000;
    [[nodiscard]] bool dram_visible() const;
    I440BX& nb_;
    Bus& bus_;
    MemoryDevice* vga_;
    std::function<bool()> smm_;
};

} // namespace oldbox
