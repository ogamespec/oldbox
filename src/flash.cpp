#include "flash.hpp"
#include "common.hpp"
#include <cstdio>
#include <cstdlib>
#include <fstream>

namespace oldbox {
namespace {
constexpr u32 kSize = 0x40000;
constexpr u32 kCmd1 = 0x5555;
constexpr u32 kCmd2 = 0x2aaa;
constexpr u32 kCmd1s = 0x0555;
constexpr u32 kCmd2s = 0x02aa;
// The W29C020 command codes are decoded on A14-A0 only ("Address Format:
// A14-A0" in the datasheet); A17-A15 are don't-care.  Award reaches the
// chip through the F000 window, so e.g. 0x5555 arrives as 0x35555.
constexpr u32 kCmdMask = 0x7fffu;
constexpr u32 kPageSize = 128;
constexpr u8 kManuf = 0xda;   // Winbond
constexpr u8 kDevice = 0x45;  // W29C020(C)
}

Flash::Flash(std::vector<u8> image, std::string path) : path_(std::move(path)) {
    data_.assign(kSize, 0xff);
    const u32 n = std::min<u32>(u32(image.size()), kSize);
    std::copy_n(image.begin(), n, data_.begin());
}

Flash::~Flash() { save(); }

void Flash::reset_session() {
    id_mode_ = false;
    mode_ = 0;
    page_count_ = 0;
    unlock_ = 0;
    erase_unlock_ = 0;
}

bool Flash::save() {
    if (!dirty_ || path_.empty()) return false;
    std::ofstream f(path_, std::ios::binary | std::ios::trunc);
    if (!f) return false;
    f.write(reinterpret_cast<const char*>(data_.data()), std::streamsize(data_.size()));
    dirty_ = false;
    return bool(f);
}

void Flash::enter_id_mode() {
    id_mode_ = true;
    mode_ &= ~kModeLoad;
}

void Flash::exit_id_mode() {
    id_mode_ = false;
    mode_ &= ~kModeLoad;
    page_count_ = 0;
    unlock_ = 0;
    erase_unlock_ = 0;
}

void Flash::chip_erase() {
    std::fill(data_.begin(), data_.end(), u8(0xff));
    dirty_ = true;
    erase_unlock_ = 0;
}

void Flash::start_page_load(u32 offset, u8 value) {
    page_ = offset & ~(kPageSize - 1u);
    page_count_ = 1;
    mode_ |= kModeLoad;
    data_[offset] = value;
    dirty_ = true;
}

u8 Flash::read8(u32 offset) {
    offset &= kSize - 1u;
    if (id_mode_) {
        // Autoselect: A14-A0 = 0 reads the manufacturer code, A14-A0 = 1 the
        // device code; the upper address bits are ignored, so the Award can
        // read the ID through the F000 window (chip offset 0x30000).
        switch (offset & kCmdMask) {
        case 0x0000: return kManuf;
        case 0x0001: return kDevice;
        case 0x0002: return 0xfe; // boot block not locked out
        default: break;
        }
    }
    if (std::getenv("OLDBOX_FLASH_TRACE"))
        std::fprintf(stderr, "FLASH rd %05x id=%d -> %02x\n", offset, int(id_mode_), data_[offset]);
    return data_[offset];
}

void Flash::write8(u32 offset, u8 value) {
    offset &= kSize - 1u;
    if (std::getenv("OLDBOX_FLASH_TRACE"))
        std::fprintf(stderr, "FLASH wr %05x = %02x id=%d\n", offset, value, int(id_mode_));

    // The W29C020 command codes are decoded on A14-A0 only.
    const u32 a = offset & kCmdMask;
    const bool cmd1 = a == kCmd1 || a == kCmd1s;
    const bool cmd2 = a == kCmd2 || a == kCmd2s;
    const bool sdp_off = (mode_ & kModeSdpOff) != 0;

    // A page load in progress takes data for the page being programmed.  It
    // ends when the page is full (the program cycle starts, 10 ms) or when
    // an address outside the page is written; on a real chip the load also
    // ends 150 us (tLP) after the last byte.  Data written inside the page
    // stays data even at the command addresses: a 128-byte page holding
    // 5555h/2AAAh is programmed as a whole after the AA/55/A0 unlock.
    if (mode_ & kModeLoad) {
        if (page_count_ == 0) {
            // The program command has been issued and no data followed yet.
            // AA/5555 here is the start of the next command sequence (the
            // POST ends every ESCD block with AA/55/A0 and polls for 150 us
            // before the next erase), anything else is the first data byte.
            if (!(cmd1 && value == 0xaa)) { start_page_load(offset, value); return; }
            mode_ &= ~kModeLoad;
        } else if ((offset & ~(kPageSize - 1u)) == page_) {
            data_[offset] = value;
            dirty_ = true;
            if (++page_count_ >= int(kPageSize)) mode_ &= ~kModeLoad;
            return;
        } else {
            mode_ &= ~kModeLoad;
        }
    }

    // Erase / boot-block-lockout chain, started by AA/55/80: the following
    // AA/55 pair selects the operation (0x10 chip erase, 0x60 six-byte
    // product identification).  Award uses the 0x60 variant to read the
    // Winbond W29C020 ID (0xDA/0x45).  The POST's ESCD routine sends
    // AA/55/80, AA/55/20 before every block; the chip ignores a code it
    // does not implement and the bytes do not reach the array.
    if (erase_unlock_ > 0) {
        if (cmd1 && value == 0xaa) { erase_unlock_ = 2; return; }
        if (erase_unlock_ == 2 && cmd2 && value == 0x55) { erase_unlock_ = 3; return; }
        if (erase_unlock_ == 3 && cmd1) {
            if (value == 0x10) chip_erase();
            else if (value == 0x60) enter_id_mode();
            erase_unlock_ = 0;
            return;
        }
        erase_unlock_ = 0;
    }

    if (cmd1 && value == 0xaa) { unlock_ = 1; return; }
    if (unlock_ == 1 && cmd2 && value == 0x55) { unlock_ = 2; return; }

    if (unlock_ == 2 && cmd1) {
        unlock_ = 0;
        switch (value) {
        case 0x90: enter_id_mode(); return;
        case 0xf0:
            // Product-ID exit; with the ID mode already off it is the
            // software-data-protection disable: the following data writes
            // program the chip without the unlock sequence.
            exit_id_mode();
            mode_ |= kModeSdpOff;
            return;
        case 0xa0:
            // Byte/page program: the next data write starts a page load.
            // Without data (the POST ends every ESCD block with AA/55/A0)
            // the load timer expires and the chip is back in read mode.
            page_count_ = 0;
            mode_ |= kModeLoad;
            return;
        case 0x80: erase_unlock_ = 1; return;
        default: return;
        }
    }

    // Not a command byte.  With the data protection disabled a data write
    // starts a page load by itself (a write to another page starts a new
    // one); with it enabled the byte is ignored.
    unlock_ = 0;
    erase_unlock_ = 0;
    if (sdp_off) start_page_load(offset, value);
}

void Flash::write16(u32 offset, u16 value) {
    write8(offset, u8(value));
    write8(offset + 1, u8(value >> 8));
}

} // namespace oldbox
