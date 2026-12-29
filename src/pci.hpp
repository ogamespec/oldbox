#pragma once
#include "common.hpp"
#include "bus.hpp"
#include <array>
#include <vector>

namespace oldbox {

class PciBus;

class PciDevice {
    friend class StateCodec;
public:
    PciDevice(u16 vendor, u16 device, u8 class_code, u8 subclass, u8 prog_if = 0, u8 revision = 0);
    virtual ~PciDevice() = default;

    [[nodiscard]] u16 vendor_id() const { return vendor_id_; }
    [[nodiscard]] u16 device_id() const { return device_id_; }
    [[nodiscard]] u8 class_code() const { return class_code_; }
    [[nodiscard]] u8 subclass() const { return subclass_; }
    [[nodiscard]] u8 header_type() const { return header_type_; }
    [[nodiscard]] int bus_number() const { return bus_number_; }
    [[nodiscard]] int device_number() const { return device_number_; }
    [[nodiscard]] int function_number() const { return function_number_; }
    void attach(PciBus& bus, int dev, int fn, int bus_number = 0);

    virtual u8 config_read8(u8 off);
    virtual u16 config_read16(u8 off);
    virtual u32 config_read32(u8 off);
    virtual void config_write8(u8 off, u8 value);
    virtual void config_write16(u8 off, u16 value);
    virtual void config_write32(u8 off, u32 value);

    void set_bar(u8 index, u32 size, bool io = false);
    void set_expansion_rom(u32 size);
    void set_interrupt_pin(u8 pin) { interrupt_pin_ = pin; cfg_[0x3d] = u8(pin & 0x0f); }
    [[nodiscard]] u8 interrupt_pin() const { return interrupt_pin_; }
    [[nodiscard]] u8 interrupt_line() const { return interrupt_line_; }
    void set_interrupt_line(u8 line) { interrupt_line_ = line; }
    [[nodiscard]] u32 bar(u8 index) const { return bars_[index]; }
    [[nodiscard]] u32 bar_size(u8 index) const { return bar_sizes_[index]; }
    [[nodiscard]] bool bar_is_io(u8 index) const { return bar_io_[index]; }
    [[nodiscard]] std::string name() const { return name_; }
    void set_name(std::string n) { name_ = std::move(n); }
    void set_multifunction(bool v) { cfg_[14] = v ? 0x80 : 0x00; }

    virtual void pci_reset() {}
    virtual void on_bar_written(u8, u32, u32) {}
    // The 82443BX Device 1 configuration space disappears when PMCR[1]
    // (AGP_DIS, a strap) is set: reads return all ones and writes are ignored.
    [[nodiscard]] virtual bool config_space_enabled() const { return true; }
    // True when the device implements byte/word configuration writes with
    // their own W1C semantics and must not be reached through a dword
    // read-modify-write (which would clear unrelated status bits).
    [[nodiscard]] virtual bool config_partial_writes_are_native() const { return false; }
    // Called on the host bridge when a configuration cycle it generated is
    // master-aborted (no device owns the IDSEL), so PCISTS.RMAS can be set.
    virtual void on_config_master_abort() {}

protected:
    u8 cfg_[256]{};
    u16 vendor_id_, device_id_;
    u8 class_code_, subclass_, prog_if_, revision_, header_type_ = 0;
    int bus_number_ = -1, device_number_ = -1, function_number_ = -1;
    std::array<u32, 6> bars_{};
    std::array<u32, 6> bar_sizes_{};
    std::array<bool, 6> bar_io_{};
    std::array<bool, 6> bar_probe_{};
    u32 rom_bar_ = 0;
    u32 rom_size_ = 0;
    u8 interrupt_pin_ = 0;
    u8 interrupt_line_ = 0;
    std::string name_;
    // Unimplemented BAR and expansion-ROM base registers are hardwired to
    // zero (PCI local bus spec 2.2, §6.1): writes ignored, reads return 0.
    [[nodiscard]] bool unimplemented_bar_offset(u8 off) const;
    [[nodiscard]] bool unimplemented_rom_offset(u8 off) const;
};

class PciBus : public IoDevice {
    friend class StateCodec;
public:
    PciBus();
    void add_device(PciDevice* dev, int dev_num, int fn = 0, int bus_num = 0);
    [[nodiscard]] PciDevice* find(int bus, int dev, int fn) const;
    // Resolves a configuration cycle through the 82443BX Device 1 virtual
    // PCI-to-PCI bridge: bus 0 is the primary PCI bus, SBUSN..SUBUSN is AGP.
    [[nodiscard]] PciDevice* find_config_target(int bus, int dev, int fn) const;
    [[nodiscard]] PciDevice* find_vendor(u16 vendor, u16 device) const;
    [[nodiscard]] std::vector<PciDevice*> devices() const;
    [[nodiscard]] u32 config_address() const { return address_; }
    void set_config_address(u32 v) { address_ = v; }
    // Byte accesses to 0CF9h belong to the PIIX4 reset control register, not
    // to byte 1 of the 32-bit configuration address register (the address
    // register only responds to 32-bit cycles).  The PIIX4 is the device
    // behind 0CF9h on this chipset, so the bus forwards those byte accesses
    // to it while keeping the 0CF8h-0CFFh block under one owner (multi-byte
    // config cycles must not be split at 0CF9h).
    void set_reset_port(IoDevice* dev) { reset_port_ = dev; }
    void reset();

    u8 io_read8(u16 port) override;
    void io_write8(u16 port, u8 value) override;
    u16 io_read16(u16 port) override;
    void io_write16(u16 port, u16 value) override;
    u32 io_read32(u16 port) override;
    void io_write32(u16 port, u32 value) override;

    [[nodiscard]] std::string config_dump() const;

private:
    [[nodiscard]] bool enabled() const { return (address_ & 0x80000000u) != 0; }
    [[nodiscard]] u32 config_read(u32 reg);
    void config_write(u32 reg, u32 value);
    std::array<std::array<std::array<PciDevice*, 8>, 32>, 64> devs_{};
    u32 address_ = 0;
    bool mechanism2_ = false;
    u8 cse_ = 0;
    IoDevice* reset_port_ = nullptr;
};

} // namespace oldbox
