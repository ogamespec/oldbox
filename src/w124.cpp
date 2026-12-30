// IC WORKS W124 clock generator: register state and frequency decode.
// Written from specs/icwos00079-1-*.pdf (W124 datasheet, revision 1.0):
// the serial write sequence (Table 4), the configuration map (Table 5),
// the frequency tables (Table 1 and Table 6) and the select functions
// (Table 7).
#include "w124.hpp"
#include <format>

namespace oldbox {

W124::W124(bool sel100_66) : sel100_66_(sel100_66) {}

void W124::i2c_write(std::span<const u8> data_bytes) {
    // Data Bytes 3-6 carry the configuration map; bytes 0-2 belong to the
    // companion W40Sxx SDRAM driver chips on the same stream and are not
    // latched here.
    if (data_bytes.size() > 3) byte3_ = data_bytes[3];
    if (data_bytes.size() > 4) byte4_ = data_bytes[4];
    if (data_bytes.size() > 5) byte5_ = data_bytes[5];
    if (data_bytes.size() > 6) byte6_ = data_bytes[6];
}

std::pair<u32, u32> W124::sel_freq() const {
    // Table 6: SEL_2..SEL_0 (Data Byte 3 bits 6:4), BYT3SEL = 1.
    switch ((byte3_ >> 4) & 0x07) {
    case 0: return {124'000, 41'300};
    case 1: return {75'000, 37'500};
    case 2: return {83'300, 41'600};
    case 3: return {66'800, 33'400};
    case 4: return {103'000, 34'250};
    case 5: return {112'000, 37'300};
    case 6: return {133'300, 44'430};
    default: return {100'000, 33'300};
    }
}

std::pair<u32, u32> W124::strap_freq() const {
    // Table 1: the SEL100/66# pin.
    return sel100_66_ ? std::pair<u32, u32>{100'000, 33'300}
                      : std::pair<u32, u32>{66'800, 33'400};
}

u32 W124::cpu_freq_khz() const {
    return frequency_by_register() ? sel_freq().first : strap_freq().first;
}

u32 W124::pci_freq_khz() const {
    return frequency_by_register() ? sel_freq().second : strap_freq().second;
}

bool W124::spread_spectrum() const {
    // Table 7: Data Byte 3 bits 1:0 = 10 -> spread spectrum, +/-0.5%.
    return (byte3_ & 0x03) == 0x02;
}

bool W124::test_mode() const { return (byte3_ & 0x03) == 0x01; }

bool W124::outputs_tristated() const { return (byte3_ & 0x03) == 0x03; }

bool W124::output_disabled(int output) const {
    // Table 5: "Clock output disable" bits are low-active (1 = disabled).
    switch (output) {
    case kCpu0: return (byte4_ & 0x01) != 0;
    case kCpu1: return (byte4_ & 0x04) != 0;
    case kClock2448: return (byte4_ & 0x40) != 0;
    case kPciF: return (byte5_ & 0x80) != 0;
    case kPci1: return (byte5_ & 0x01) != 0;
    case kPci2: return (byte5_ & 0x02) != 0;
    case kPci3: return (byte5_ & 0x04) != 0;
    case kPci4: return (byte5_ & 0x08) != 0;
    case kPci5: return (byte5_ & 0x10) != 0;
    case kPci6: return (byte5_ & 0x20) != 0;
    case kIoApic: return (byte6_ & 0x20) != 0;
    case kRef2x: return (byte6_ & 0x03) != 0;
    default: return false;
    }
}

std::string W124::status() const {
    std::string s = std::format("IC Works W124 clock generator: CPU {} kHz, PCI {} kHz",
                                cpu_freq_khz(), pci_freq_khz());
    if (spread_spectrum()) s += ", spread spectrum +/-0.5%";
    if (test_mode()) s += ", TEST MODE";
    if (outputs_tristated()) s += ", outputs tristated";
    int disabled = 0;
    for (int i = 0; i < kOutputCount; ++i) {
        if (output_disabled(i)) ++disabled;
    }
    if (disabled) s += std::format(", {} outputs disabled", disabled);
    return s;
}

} // namespace oldbox
