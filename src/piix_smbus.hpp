#pragma once
#include "bus.hpp"
#include "lm78.hpp"
#include <array>
#include <functional>

namespace oldbox {

// PIIX4 (82371AB) SMBus host controller, I/O base from the SMBBA register.
// Devices on the reference board's bus:
//   - SPD EEPROMs at 7-bit addresses 0x50-0x53 (slots 0-3),
//   - LM78 hardware monitor at 7-bit address 0x2D,
//   - ICS clock generator at 7-bit address 0x69 (programmed via block writes).
class Smbus : public IoDevice {
    friend class StateCodec;
public:
    explicit Smbus(Bus& bus);
    void reset();
    void set_base(u16 base) { base_ = base; }
    [[nodiscard]] u16 base() const { return base_; }
    void set_spd(int slot, std::span<const u8> spd);
    void generate_spd(u32 size_mb, int rank = 1);
    void set_lm78(Lm78* lm) { lm78_ = lm; }
    // IRQ9 (level) asserted on transaction completion when INTEREN is set, or
    // a slave event when the SMBus interrupt select is SMI# (the Piix4 maps
    // the level to whichever source SMBHSTCFG selects).
    void set_irq(std::function<void(bool)> irq) { irq_ = std::move(irq); }
    // SMBALERT# pin (active low asserted).  ALERT_EN gates the status bit.
    void set_alert(bool asserted);
    // SMBus slave configuration registers (function 3 D3h-D5h): the command
    // match value and the two shadow-port addresses.
    void set_slave_config(u8 slave_command, u8 shadow1, u8 shadow2);
    // An external SMBus master performs a Word Write to `addr7`.  The PIIX4
    // slave port is address 10h; the two shadow ports match their programmed
    // addresses.  Returns true when the cycle was claimed.
    bool slave_word_write(u8 addr7, u8 command, u16 data);
    [[nodiscard]] u8 read8(u32 reg);
    void write8(u32 reg, u8 v);

    u8 io_read8(u16 port) override;
    void io_write8(u16 port, u8 value) override;

private:
    Bus& bus_;
    u16 base_ = 0;
    std::function<void(bool)> irq_;
    std::array<std::array<u8, 256>, 4> spd_{};
    std::array<int, 4> spd_size_{};
    Lm78* lm78_ = nullptr;
    u8 host_status_ = 0;
    u8 host_control_ = 0;
    u8 host_command_ = 0;
    u8 host_address_ = 0;
    u8 host_data0_ = 0;
    u8 host_data1_ = 0;
    u8 slave_status_ = 0;   // SMBSLVSTS (01h): W1C bits 5:2, SLV_BSY bit 0
    u8 slave_cntl_ = 0;     // SMBSLVCNT (08h)
    u8 slave_shadow_cmd_ = 0; // SMBSHDWCMD (09h), RO
    u16 slave_event_ = 0;   // SMBSLVEVT (0Ah-0Bh), W1C
    u16 slave_data_ = 0;    // SMBSLVDAT (0Ch-0Dh), RO
    std::array<u8, 32> block_data_{};
    u8 block_count_ = 0;
    // ICS9248-95 configuration latches (byte 0..5).  Byte 0 bits [2,6:4] =
    // 1110 -> 66.8 MHz CPU clock, the 66 MHz Pentium II host bus.
    std::array<u8, 6> ics_{0x78, 0xff, 0xff, 0xff, 0xff, 0xff};
    u8 block_index_ = 0;
    bool busy_ = false;
    bool alert_in_ = false;
    u8 slave_cmd_ = 0;   // SMBSLVC
    u8 shadow1_ = 0;     // SMBSHDW1 (7-bit address in bits 7:1)
    u8 shadow2_ = 0;     // SMBSHDW2
    void slave_event(u8 command, u16 data, u8 status_bit);

    void start_transaction(u8 control);
};

} // namespace oldbox
