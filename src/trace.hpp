#pragma once
#include "bus.hpp"

#include <deque>
#include <fstream>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace oldbox {

// I/O-port, MMIO, DMA and IRQ tracing.  A trace target is an inclusive
// address range plus an access direction; the Bus observer records the cycles
// that actually reached a device model after the bus split multi-byte
// accesses, while Dma/Pic push their transfer and interrupt events.
enum class TraceSpace : u8 { io, mmio, dma, irq };

struct TraceRange {
    u32 lo = 0;
    u32 hi = 0;
    bool read = true;
    bool write = true;

    [[nodiscard]] bool matches(u32 address, bool is_write) const {
        return address >= lo && address <= hi && (is_write ? write : read);
    }
};

struct AccessTraceConfig {
    bool enabled = false;
    bool io_all = false;
    bool mmio_all = false;
    bool dma_all = false;
    bool irq_all = false;
    // Direction of a space-wide target.  Per-range targets carry their own
    // direction in TraceRange.  IRQ targets have no direction.
    bool io_all_read = true;
    bool io_all_write = true;
    bool mmio_all_read = true;
    bool mmio_all_write = true;
    bool dma_all_read = true;
    bool dma_all_write = true;
    std::vector<TraceRange> io;
    std::vector<TraceRange> mmio;
    std::vector<TraceRange> dma;  // channels 0..7
    std::vector<TraceRange> irq;  // IRQ lines 0..15
    bool reads = true;   // global direction filter (I/O, MMIO, DMA)
    bool writes = true;
    std::string path;    // empty: write to stderr
    u64 limit = 0;       // 0: unlimited; otherwise stop after N records
    double start = 0.0;  // ignore events before this emulated time (s)
};

// One parsed --trace-io/mmio/dma/irq or console `trace io/mmio/dma/irq` spec.
struct TraceSpec {
    bool all = false;
    TraceRange range;
};

// Parses "all", "1f0", "1f0-1f7", "1f0:1f7" (inclusive) or "e0000000+1000"
// (base plus size), with an optional "/r", "/w" or "/rw" suffix.
// I/O and MMIO numbers are hexadecimal; DMA channels and IRQ lines are
// decimal (an explicit 0x prefix switches to hexadecimal).  The direction
// suffix is accepted for I/O, MMIO and DMA, but rejected for IRQ.
[[nodiscard]] TraceSpec parse_trace_spec(TraceSpace space, std::string_view text);

// Adds one spec to a configuration; `all` sets the space-wide flag and the
// others append an inclusive range.
void add_trace_spec(AccessTraceConfig& config, TraceSpace space, std::string_view text);

[[nodiscard]] const char* trace_space_name(TraceSpace space);

class AccessTracer {
public:
    using Sink = std::function<void(std::string_view)>;

    AccessTracer() = default;
    explicit AccessTracer(AccessTraceConfig config);
    ~AccessTracer();

    AccessTracer(const AccessTracer&) = delete;
    AccessTracer& operator=(const AccessTracer&) = delete;

    // Replaces the configuration.  A changed output path opens a new file
    // (truncating it); counters and the recent-line ring are preserved.
    void set_config(AccessTraceConfig config);
    [[nodiscard]] const AccessTraceConfig& config() const { return config_; }
    [[nodiscard]] bool enabled() const { return config_.enabled; }

    // Overrides the file/stderr sink (used by tests).  The callback receives
    // a line without a trailing newline.
    void set_sink(Sink sink);
    void clear_sink();

    [[nodiscard]] bool matches(const BusAccess& access, double now) const;
    void on_access(const BusAccess& access, double now);

    // DMA transfers and PIC interrupt events are pushed by the Dma/Pic
    // models.  `write` means "the bus master writes guest memory" (device ->
    // memory); `terminal` marks the transfer that hit terminal count.
    [[nodiscard]] bool matches_dma(int channel, bool write, double now) const;
    [[nodiscard]] bool matches_irq(int irq, double now) const;
    [[nodiscard]] bool tracing_bus() const {
        return config_.enabled &&
               (config_.io_all || !config_.io.empty() || config_.mmio_all || !config_.mmio.empty());
    }
    [[nodiscard]] bool tracing_dma() const {
        return config_.enabled && (config_.dma_all || !config_.dma.empty());
    }
    [[nodiscard]] bool tracing_irq() const {
        return config_.enabled && (config_.irq_all || !config_.irq.empty());
    }
    void on_dma(int channel, bool write, u32 address, u32 value, u8 size, bool terminal,
                double now);
    void on_irq_line(int irq, bool level, double now);
    void on_irq_ack(int irq, int vector, bool spurious, double now);

    void reset_counters();

    [[nodiscard]] u64 records() const { return records_; }
    [[nodiscard]] u64 dropped() const { return dropped_; }
    [[nodiscard]] bool limit_reached() const { return limit_notified_; }
    [[nodiscard]] const std::deque<std::string>& recent() const { return recent_; }

    void flush() const;
    void close();

private:
    void open_sink();
    void write_line(std::string_view line);
    [[nodiscard]] bool begin_record();
    void record_line(std::string line);
    [[nodiscard]] static std::string format_access(const BusAccess& access, double now);
    [[nodiscard]] static std::string format_dma(int channel, bool write, u32 address, u32 value,
                                                u8 size, bool terminal, double now);
    [[nodiscard]] static std::string format_irq_line(int irq, bool level, double now);
    [[nodiscard]] static std::string format_irq_ack(int irq, int vector, bool spurious, double now);

    static constexpr std::size_t kRecentLimit = 512;

    AccessTraceConfig config_;
    Sink sink_;
    mutable std::ofstream file_;
    std::deque<std::string> recent_;
    u64 records_ = 0;
    u64 dropped_ = 0;
    bool limit_notified_ = false;
};

} // namespace oldbox
