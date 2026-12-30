#include "tests/test.hpp"
#include "piix_usb.hpp"

using namespace oldbox;

namespace {

struct TestUsbDevice : UsbDevice {
    std::vector<u8> received;
    std::vector<u8> next_in;
    std::array<u8, 8> last_setup{};
    int setups = 0;
    u8 address = 0;

    bool control_setup(u8 addr, const std::array<u8, 8>& setup, std::vector<u8>& data) override {
        (void)addr;
        last_setup = setup;
        ++setups;
        data = next_in;
        return true;
    }
    bool in(u8 addr, u8 endpoint, int max_len, std::vector<u8>& data) override {
        (void)addr;
        (void)endpoint;
        data = next_in;
        if (data.size() > std::size_t(max_len)) data.resize(std::size_t(max_len));
        return true;
    }
    bool out(u8 addr, u8 endpoint, const std::vector<u8>& data) override {
        (void)addr;
        (void)endpoint;
        received = data;
        return true;
    }
    void set_address(u8 a) override { address = a; }
};

// Build a one-entry frame list -> queue head -> one transfer descriptor.
void program_out_td(Bus& bus, u32 buffer, u8 pid, u8 endpoint, u8 max_len, u8 type) {
    const u32 frame_list = 0x1000;
    const u32 qh = 0x2000;
    const u32 td = 0x2100;
    bus.write32(frame_list, qh | 2u);       // queue head
    bus.write32(qh, 1u);                    // no next queue head
    bus.write32(qh + 4, td);                // first transfer descriptor
    bus.write32(td, 1u);                    // no next TD
    const u32 status = (1u << 23) | (1u << 16); // active, IOC
    bus.write32(td + 4, status);
    bus.write32(td + 8, u32(pid) | (0u << 8) | (u32(endpoint) << 15) |
                             ((u32(max_len ? max_len - 1 : 0) & 0x7ffu) << 21));
    bus.write32(td + 12, buffer);
    (void)type;
}

u32 td_status(Bus& bus) { return bus.read32(0x2100 + 4); }

} // namespace

TEST(uhci_register_reset_values_and_halt_state) {
    Bus bus(1 * megabyte);
    Uhci uhci(bus, 48);
    CHECK_EQ(uhci.io_read16(0x00), 0x0000u); // USBCMD
    CHECK_EQ(uhci.io_read16(0x02), 0x0020u); // USBSTS: HCHalted
    CHECK_EQ(uhci.io_read16(0x04), 0x0000u); // USBINTR
    CHECK_EQ(uhci.io_read16(0x06), 0x0000u); // FRNUM
    CHECK_EQ(uhci.io_read8(0x0c), 0x40u);    // SOFMOD default
    CHECK_EQ(uhci.io_read16(0x10) & 0x0080u, 0x0080u); // bit 7 reads 1
    // Run/Stop clears HCHalted; the frame number advances once per 1 ms.
    uhci.io_write16(0x00, 0x0001);
    CHECK_EQ(uhci.io_read16(0x02) & 0x0020u, 0x0000u);
    uhci.tick(48'000); // 1 ms at 48 MHz
    CHECK_EQ(uhci.io_read16(0x06), 0x0001u);
    uhci.tick(48'000 * 2);
    CHECK_EQ(uhci.io_read16(0x06), 0x0003u);
    // Stopping sets HCHalted again.
    uhci.io_write16(0x00, 0x0000);
    CHECK_EQ(uhci.io_read16(0x02) & 0x0020u, 0x0020u);
    // HCRESET is self-clearing and returns the register file to defaults.
    uhci.io_write16(0x00, 0x0002);
    CHECK_EQ(uhci.io_read16(0x00), 0x0000u);
    CHECK_EQ(uhci.io_read16(0x06), 0x0000u);
    CHECK_EQ(uhci.io_read16(0x02) & 0x0020u, 0x0020u);
}

TEST(uhci_status_w1c_and_interrupt_enable) {
    Bus bus(1 * megabyte);
    Uhci uhci(bus, 48);
    int irqs = 0;
    bool irq_level = false;
    uhci.set_irq_callback([&](bool level) { irq_level = level; ++irqs; });
    uhci.io_write16(0x04, 0x0001); // enable IOC interrupt
    uhci.io_write16(0x02, 0x0001); // W1C USBINT
    uhci.io_write16(0x02, 0x0001);
    CHECK_EQ(uhci.io_read16(0x02) & 0x0001u, 0x0000u);
    uhci.io_write16(0x02, 0x0002); // UEI W1C
    CHECK_EQ(uhci.io_read16(0x02) & 0x0002u, 0x0000u);
    // HCHalted is read-only: writing it has no effect while running.
    uhci.io_write16(0x00, 0x0001);
    uhci.io_write16(0x02, 0x0020);
    CHECK_EQ(uhci.io_read16(0x02) & 0x0020u, 0x0000u);
    (void)irqs;
    (void)irq_level;
}

TEST(uhci_root_hub_connect_reset_and_enable) {
    Bus bus(1 * megabyte);
    Uhci uhci(bus, 48);
    TestUsbDevice dev;
    uhci.attach(0, &dev);
    u16 p = uhci.io_read16(0x10);
    CHECK_EQ(p & 0x0001u, 0x0001u); // current connect
    CHECK_EQ(p & 0x0002u, 0x0002u); // connect status change
    CHECK_EQ(p & 0x0010u, 0x0010u); // full speed: D+ high
    // Clear the change bit; assert port reset then release it.
    uhci.io_write16(0x10, p); // W1C: write 1 to the change bit
    CHECK_EQ(uhci.io_read16(0x10) & 0x0002u, 0x0000u);
    uhci.io_write16(0x10, 0x0200);
    CHECK_EQ(uhci.io_read16(0x10) & 0x0200u, 0x0200u);
    CHECK_EQ(uhci.io_read16(0x10) & 0x0004u, 0x0000u);
    uhci.io_write16(0x10, 0x0004); // release reset, enable port
    p = uhci.io_read16(0x10);
    CHECK_EQ(p & 0x0200u, 0x0000u);
    CHECK_EQ(p & 0x0004u, 0x0004u);
    CHECK_EQ(p & 0x0008u, 0x0008u); // enable change latched
    uhci.detach(0);
    p = uhci.io_read16(0x10);
    CHECK_EQ(p & 0x0001u, 0x0000u);
    CHECK_EQ(p & 0x0002u, 0x0002u);
}

TEST(uhci_out_transfer_writes_device_and_completes_td) {
    Bus bus(1 * megabyte);
    Uhci uhci(bus, 48);
    TestUsbDevice dev;
    uhci.attach(0, &dev);
    uhci.io_write16(0x10, 0x0004); // enable port 0
    program_out_td(bus, 0x3000, 0xe1, 1, 8, 0);
    for (u32 i = 0; i < 8; ++i) bus.write8(0x3000 + i, u8(0x40 + i));
    uhci.io_write32(0x08, 0x1000); // frame list base
    uhci.io_write16(0x00, 0x0001); // run
    uhci.tick(48'000);
    CHECK_EQ(dev.received.size(), std::size_t(8));
    for (u32 i = 0; i < 8 && i < dev.received.size(); ++i)
        CHECK_EQ(int(dev.received[i]), int(0x40 + i));
    const u32 st = td_status(bus);
    CHECK_EQ(st & (1u << 23), 0u); // active cleared
    CHECK_EQ((st & 0x7ffu) + 1u, 8u); // actual length (encoded n-1)
    CHECK_EQ(uhci.io_read16(0x02) & 0x0001u, 0x0001u); // IOC -> USBINT
}

TEST(uhci_in_transfer_fills_guest_memory) {
    Bus bus(1 * megabyte);
    Uhci uhci(bus, 48);
    TestUsbDevice dev;
    dev.next_in = {0x11, 0x22, 0x33, 0x44};
    uhci.attach(0, &dev);
    uhci.io_write16(0x10, 0x0004);
    program_out_td(bus, 0x3100, 0x69, 2, 8, 0); // IN token, endpoint 2
    uhci.io_write32(0x08, 0x1000);
    uhci.io_write16(0x00, 0x0001);
    uhci.tick(48'000);
    CHECK_EQ(int(bus.read8(0x3100)), 0x11);
    CHECK_EQ(int(bus.read8(0x3101)), 0x22);
    CHECK_EQ(int(bus.read8(0x3102)), 0x33);
    CHECK_EQ(int(bus.read8(0x3103)), 0x44);
    const u32 st = td_status(bus);
    CHECK_EQ(st & (1u << 23), 0u);
    CHECK_EQ((st & 0x7ffu) + 1u, 4u);
}
