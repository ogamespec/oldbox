#pragma once
#include "common.hpp"
#include <array>
#include <string>
#include <utility>

namespace oldbox {

// IC WORKS W124 100MHz Spread Spectrum Motherboard Frequency Generator — the
// reference board's clock synthesizer (specs/icwos00079-1-*.pdf).  Two skew
// controlled copies of the CPU clock, seven PCI copies, the fixed 14.318 MHz
// IOAPIC/REF outputs and the 48 MHz USB clock all derive from its PLL; the
// SEL100/66# strap picks 100/33.3 or 66.8/33.4 MHz.
//
// The chip hangs off the SMBus as an I2C write-only slave: slave address
// 11010010b (7-bit 0x69, byte 0xD2), followed by a command code byte and a
// byte count byte (both ignored), then Data Bytes 0-6.  Bytes 3-6 hold the
// configuration map (datasheet Table 5); bytes 0-2 belong to the companion
// W40Sxx SDRAM driver chips on the same stream and are ignored here.
//
// The emulator does not re-pace its scheduler from the PLL — the board clock
// is nominal metadata (the CPUID/TSC MHz stays as configured) — so the model
// keeps the register state and the decoded frequencies observable.
class W124 {
    friend class StateCodec;
public:
    // SEL100/66# power-up strap (pin 16): 0 = 66.8/33.4 MHz, 1 = 100/33.3.
    explicit W124(bool sel100_66 = false);

    // Feeds the Data Bytes 0..N of one serial write transaction (the
    // SMBus block layer strips the slave address and the don't-care command
    // code / byte count bytes).  A short stream simply stops early; bytes
    // 0-2 belong to the W40Sxx SDRAM drivers and are not latched.
    void i2c_write(std::span<const u8> data_bytes);

    // --- decoded state (datasheet Tables 1/5/6/7) ---------------------------
    // Effective CPU/PCI frequency in kHz (Tables 1 and 6; PCI_F..PCI6 run
    // synchronously to the CPU clock: CPU/3 at 100-class settings, CPU/2 at
    // the 66-class ones).
    [[nodiscard]] u32 cpu_freq_khz() const;
    [[nodiscard]] u32 pci_freq_khz() const;
    [[nodiscard]] bool spread_spectrum() const;   // byte3 bits 1:0 = 10
    [[nodiscard]] bool test_mode() const;         // byte3 bits 1:0 = 01
    [[nodiscard]] bool outputs_tristated() const; // byte3 bits 1:0 = 11
    [[nodiscard]] bool frequency_by_register() const { return (byte3_ & 0x08) != 0; }
    [[nodiscard]] bool output_disabled(int output) const; // see Output enum

    enum Output {
        kCpu0, kCpu1, kPciF, kPci1, kPci2, kPci3, kPci4, kPci5, kPci6,
        kIoApic, kUsb48, kRef2x, kClock2448, kOutputCount
    };

    [[nodiscard]] std::string status() const;

    // Configuration bytes 3-6 (datasheet Table 5 defaults: all zero).
    [[nodiscard]] u8 byte3() const { return byte3_; }
    [[nodiscard]] u8 byte4() const { return byte4_; }
    [[nodiscard]] u8 byte5() const { return byte5_; }
    [[nodiscard]] u8 byte6() const { return byte6_; }

private:
    // Frequency decode of Data Byte 3 bits 6:4 (Table 6): {cpu, pci} kHz.
    [[nodiscard]] std::pair<u32, u32> sel_freq() const;
    [[nodiscard]] std::pair<u32, u32> strap_freq() const;

    bool sel100_66_ = false; // pin 16 strap, latched at power-up
    u8 byte3_ = 0x00;
    u8 byte4_ = 0x00;
    u8 byte5_ = 0x00;
    u8 byte6_ = 0x00;
};

} // namespace oldbox
