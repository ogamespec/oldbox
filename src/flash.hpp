#pragma once
#include "bus.hpp"
#include <string>
#include <vector>

namespace oldbox {

// Winbond W29C020(C) compatible 256 KiB (2 Mbit) 5V flash.  The model covers
// the subset of the datasheet command set used by AWDFLASH and the Award POST
// and boot block: three/six-byte product-ID entry and exit, software data
// protection (SDP) and its disable command, 128-byte page programming and
// chip erase.  Reads and writes are byte oriented; the chip is mapped
// through both the 4 GiB alias and the PIIX4 low-BIOS PAM window by Machine.
class Flash : public MemoryDevice {
    friend class StateCodec;
public:
    static constexpr u8 kModeSdpOff = 1; // AA/55/F0 disabled the data protection
    static constexpr u8 kModeLoad = 2;   // a page load is open

    Flash(std::vector<u8> image, std::string path);
    ~Flash() override;

    u8 read8(u32 offset) override;
    void write8(u32 offset, u8 value) override;
    void write16(u32 offset, u16 value) override;

    [[nodiscard]] u32 size() const { return u32(data_.size()); }
    [[nodiscard]] const u8* data() const { return data_.data(); }
    [[nodiscard]] u8* data() { return data_.data(); }
    [[nodiscard]] bool dirty() const { return dirty_; }
    [[nodiscard]] const std::string& path() const { return path_; }
    bool save();
    void reset_session();

private:
    void enter_id_mode();
    void exit_id_mode();
    void chip_erase();
    // Page load: after the program command (or, with the data protection
    // disabled, at a data write) up to 128 bytes of one page are data.
    void start_page_load(u32 offset, u8 value);

    std::vector<u8> data_;
    std::string path_;
    bool dirty_ = false;
    bool id_mode_ = false;
    u8 mode_ = 0;            // kModeSdpOff | kModeLoad; the power-on state is 0
    u32 page_ = 0;           // A17-A7 of the page being loaded (not saved)
    int page_count_ = 0;     // bytes loaded so far; a full page ends the load
    int unlock_ = 0;       // 0 idle, 1 after AA/5555, 2 after 55/2AAA
    int erase_unlock_ = 0; // 0 idle, 1 after 80/5555, 2 after AA/5555, 3 after 55/2AAA
};

} // namespace oldbox
