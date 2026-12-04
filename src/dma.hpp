#pragma once
#include "bus.hpp"
#include <optional>

namespace oldbox {

class Dma : public IoDevice {
    friend class StateCodec;
public:
    explicit Dma(Bus& bus);
    void reset();
    void tick(u64 cycles);
    [[nodiscard]] bool masked(int channel) const;
    [[nodiscard]] bool terminal_count(int channel) const;
    [[nodiscard]] u32 address(int channel) const;
    [[nodiscard]] u32 count(int channel) const;
    [[nodiscard]] u8 page(int channel) const;
    [[nodiscard]] u8 mode(int channel) const { return channels_[channel & 7].mode; }
    void set_ff(int channel, bool high) { channels_[channel & 7].ff = high; }
    void set_mask(int channel, bool masked);
    void set_dreq(int channel, bool level);
    std::optional<u8> read_byte(int channel);
    bool write_byte(int channel, u8 value);
    // 16-bit ISA DMA channels transfer words: the address advances by two
    // bytes and the count decrements once per 16-bit transfer.
    std::optional<u16> read_word16(int channel);
    bool write_word16(int channel, u16 value);
    bool advance(int channel, u32 bytes);
    [[nodiscard]] bool active(int channel) const { return channels_[channel & 7].active; }
    // Observes each successful DMA transfer.  `write` is true for a memory
    // write (device -> memory) and false for a memory read (memory -> device);
    // `terminal` marks the cycle that hit terminal count.  The callback must
    // not perform bus I/O itself.
    using TraceCallback =
        std::function<void(int channel, bool write, u32 address, u32 value, u8 size, bool terminal)>;
    void set_trace_callback(TraceCallback cb) { trace_cb_ = std::move(cb); }
    [[nodiscard]] std::string status() const;
    void acknowledge(int channel);
    // Alternate access mode (PIIX4 GENCFG bit 5, datasheet table 51): reads
    // return the base registers, writes update the current registers, and the
    // command port returns command/request/mode bytes in sequence.
    void set_alt_access(bool enabled) { alt_access_ = enabled; alt_status_index_ = 0; }
    [[nodiscard]] bool alt_access() const { return alt_access_; }

    u8 io_read8(u16 port) override;
    void io_write8(u16 port, u8 value) override;

private:
    struct Channel {
        u16 base = 0, count = 0;
        u16 base_cur = 0, count_cur = 0;
        u8 page = 0;
        u8 mode = 0;
        bool ff = false;
        bool masked = true;
        bool active = false;
        bool tc = false;
        bool auto_init = false;
        bool direction = false; // true: memory -> device
        u8 request = 0;
    };
    Bus& bus_;
    Channel channels_[8];
    u8 command_ = 0;
    u8 status_ = 0;
    bool flip_flop_[2]{};
    bool dma_disabled_ = false;
    int current_ = -1;
    bool alt_access_ = false;
    int alt_status_index_ = 0;
    TraceCallback trace_cb_;

    [[nodiscard]] u32 physical(int channel) const;
    void update_line();
    void set_tc(int channel, bool v);
};

} // namespace oldbox
