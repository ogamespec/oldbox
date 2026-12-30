// I/O-port and MMIO register access tracing: Bus observation, range/direction
// filtering, output formatting, spec parsing and CLI wiring.
#include "tests/test.hpp"
#include "bus.hpp"
#include "config.hpp"
#include "piix_dma.hpp"
#include "piix_pic.hpp"
#include "trace.hpp"

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

using namespace oldbox;

namespace {

std::string access_name(const BusAccess& access) {
    return access.name ? access.name : std::string();
}

struct FakeIo : IoDevice {
    u8 io_read8(u16 port) override { return u8(0x10 + (port & 0x0f)); }
    void io_write8(u16, u8) override {}
    u16 io_read16(u16 port) override { return u16(0x1100 + (port & 0xff)); }
    void io_write16(u16, u16) override {}
    u32 io_read32(u16 port) override { return 0x12340000u + (port & 0xffff); }
    void io_write32(u16, u32) override {}
};

struct FakeMem : MemoryDevice {
    u8 bytes[0x20]{};
    u8 read8(u32 offset) override { return u8(0xa0 + (offset & 0x1f)); }
    void write8(u32 offset, u8 value) override { bytes[offset & 0x1f] = value; }
    u16 read16(u32 offset) override { return u16(0xbb00 + (offset & 0xff)); }
    void write16(u32 offset, u16 value) override { bytes[offset & 0x1f] = u8(value); }
    u32 read32(u32 offset) override { return 0xcc000000u + (offset & 0xffff); }
    void write32(u32 offset, u32 value) override { bytes[offset & 0x1f] = u8(value); }
};

template <typename F>
bool throws_error(F&& fn) {
    try {
        fn();
    } catch (const Error&) {
        return true;
    }
    return false;
}

AccessTraceConfig filtered_config() {
    AccessTraceConfig cfg;
    cfg.enabled = true;
    cfg.io.push_back(TraceRange{0x1f0, 0x1f7, true, false});   // reads only
    cfg.io.push_back(TraceRange{0x3f8, 0x3ff, false, true});   // writes only
    cfg.mmio.push_back(TraceRange{0xe0000000, 0xe0000fff, false, true});
    return cfg;
}

BusAccess make_access(BusAccess::Space space, bool write, u32 address, u32 value = 0,
                      u8 size = 1, const char* name = "dev") {
    BusAccess access;
    access.space = space;
    access.write = write;
    access.address = address;
    access.value = value;
    access.size = size;
    access.name = name;
    access.cs = 0x28;
    access.eip = 0x1234;
    return access;
}

} // namespace

TEST(bus_access_trace_records_io_cycles_and_splits) {
    Bus bus(1 * megabyte);
    FakeIo first, second;
    bus.map_io(0x200, 4, &first, "fake io");
    bus.map_io(0x300, 1, &first, "fake a");
    bus.map_io(0x301, 1, &second, "fake b");
    bus.set_watch_pc(0x28, 0x1234);

    std::vector<BusAccess> seen;
    bus.set_access_trace([&](const BusAccess& access) { seen.push_back(access); });

    bus.io_write8(0x200, 0x5a);
    CHECK_EQ(seen.size(), 1u);
    CHECK(seen[0].space == BusAccess::Space::io);
    CHECK(seen[0].write);
    CHECK_EQ(seen[0].address, 0x200u);
    CHECK_EQ(seen[0].value, 0x5au);
    CHECK_EQ(unsigned(seen[0].size), 1u);
    CHECK_EQ(access_name(seen[0]), std::string("fake io"));
    CHECK_EQ(seen[0].cs, 0x28u);
    CHECK_EQ(seen[0].eip, 0x1234u);

    // A 16-/32-bit cycle handled by one device is one record.
    CHECK_EQ(bus.io_read16(0x200), 0x1100u);
    CHECK_EQ(seen.size(), 2u);
    CHECK(!seen[1].write);
    CHECK_EQ(seen[1].value, 0x1100u);
    CHECK_EQ(unsigned(seen[1].size), 2u);
    CHECK_EQ(access_name(seen[1]), std::string("fake io"));

    CHECK_EQ(bus.io_read32(0x200), 0x12340200u);
    bus.io_write16(0x200, 0xabcd);
    bus.io_write32(0x200, 0xdeadbeef);
    CHECK_EQ(seen.size(), 5u);
    CHECK_EQ(unsigned(seen[2].size), 4u);
    CHECK_EQ(seen[2].value, 0x12340200u);
    CHECK(seen[3].write);
    CHECK_EQ(unsigned(seen[3].size), 2u);
    CHECK_EQ(seen[3].value, 0xabcdu);
    CHECK_EQ(unsigned(seen[4].size), 4u);
    CHECK_EQ(seen[4].value, 0xdeadbeefu);

    // A cycle crossing two device mappings is split by the bus and reported
    // as the two byte cycles that actually reached the devices.
    CHECK_EQ(bus.io_read16(0x300), 0x1110u);
    CHECK_EQ(seen.size(), 7u);
    CHECK_EQ(seen[5].address, 0x300u);
    CHECK_EQ(unsigned(seen[5].size), 1u);
    CHECK_EQ(seen[5].value, 0x10u);
    CHECK_EQ(access_name(seen[5]), std::string("fake a"));
    CHECK_EQ(seen[6].address, 0x301u);
    CHECK_EQ(seen[6].value, 0x11u);
    CHECK_EQ(access_name(seen[6]), std::string("fake b"));

    // Unmapped ports are visible with the value the guest actually reads.
    CHECK_EQ(bus.io_read8(0x100), 0xffu);
    bus.io_write8(0x100, 0x77);
    CHECK_EQ(seen.size(), 9u);
    CHECK_EQ(seen[7].value, 0xffu);
    CHECK(!seen[7].name);
    CHECK_EQ(seen[8].value, 0x77u);
    CHECK(!seen[8].name);

    // Removing the observer stops all overhead and all records.
    bus.set_access_trace({});
    (void)bus.io_read8(0x200);
    (void)bus.write8(0, 0);
    CHECK_EQ(seen.size(), 9u);
}

TEST(bus_access_trace_records_only_mmio_device_cycles) {
    Bus bus(1 * megabyte);
    FakeMem device;
    bus.map_mmio(0x1000, 0x20, &device, "mmio device");
    FakeMem one_byte;
    // Above the RAM region: a 16-bit access at this address cannot be served
    // by the full RAM mapping, so the bus splits it and only the device byte
    // cycle reaches the trace.
    bus.map_mmio(0x02000000, 1, &one_byte, "one byte");

    std::vector<BusAccess> seen;
    bus.set_access_trace([&](const BusAccess& access) { seen.push_back(access); });

    bus.write8(0x1000, 0x11);
    CHECK_EQ(seen.size(), 1u);
    CHECK(seen[0].space == BusAccess::Space::mmio);
    CHECK(seen[0].write);
    CHECK_EQ(seen[0].address, 0x1000u);
    CHECK_EQ(seen[0].value, 0x11u);
    CHECK_EQ(unsigned(seen[0].size), 1u);
    CHECK_EQ(access_name(seen[0]), std::string("mmio device"));
    CHECK_EQ(device.bytes[0], 0x11u);

    CHECK_EQ(bus.read16(0x1000), 0xbb00u);
    bus.write32(0x1010, 0xdeadbeef);
    CHECK_EQ(seen.size(), 3u);
    CHECK_EQ(unsigned(seen[1].size), 2u);
    CHECK_EQ(seen[1].value, 0xbb00u);
    CHECK(seen[2].write);
    CHECK_EQ(seen[2].address, 0x1010u);
    CHECK_EQ(unsigned(seen[2].size), 4u);
    CHECK_EQ(seen[2].value, 0xdeadbeefu);

    // Plain RAM is not MMIO and must not appear in the trace.
    bus.write8(0x1800, 0x55);
    (void)bus.read8(0x1800);
    (void)bus.read32(0x1800);
    CHECK_EQ(seen.size(), 3u);

    // A 16-bit access that only partly overlaps a one-byte device mapping is
    // split; only the device byte cycle is reported.
    CHECK_EQ(bus.read16(0x02000000), 0xffa0u);
    CHECK_EQ(seen.size(), 4u);
    CHECK_EQ(seen[3].address, 0x02000000u);
    CHECK_EQ(unsigned(seen[3].size), 1u);
    CHECK_EQ(seen[3].value, 0xa0u);
    CHECK_EQ(access_name(seen[3]), std::string("one byte"));
}

TEST(access_trace_filters_ranges_directions_and_limits) {
    AccessTracer tracer(filtered_config());
    std::vector<std::string> lines;
    tracer.set_sink([&](std::string_view line) { lines.emplace_back(line); });

    tracer.on_access(make_access(BusAccess::Space::io, false, 0x1f0, 0x20), 1.0);
    tracer.on_access(make_access(BusAccess::Space::io, true, 0x1f0, 0x20), 1.0);
    tracer.on_access(make_access(BusAccess::Space::io, false, 0x1f8, 0x20), 1.0);
    tracer.on_access(make_access(BusAccess::Space::io, true, 0x3f8, 0x55), 1.0);
    tracer.on_access(make_access(BusAccess::Space::io, false, 0x3f8, 0x55), 1.0);
    tracer.on_access(make_access(BusAccess::Space::mmio, true, 0xe0000000, 0x77), 1.0);
    tracer.on_access(make_access(BusAccess::Space::mmio, false, 0xe0000000, 0x77), 1.0);
    CHECK_EQ(lines.size(), 3u);
    CHECK_EQ(tracer.records(), 3u);
    CHECK(lines[0].find("io read size=1 addr=000001f0 value=00000020 pc=0028:00001234 [dev]") !=
          std::string::npos);
    CHECK(lines[1].find("io write size=1 addr=000003f8 value=00000055") != std::string::npos);
    CHECK(lines[2].find("mmio write size=1 addr=e0000000 value=00000077") != std::string::npos);
    CHECK_EQ(tracer.recent().size(), 3u);

    // Start time delays the trace without consuming records.
    AccessTraceConfig delayed = filtered_config();
    delayed.start = 2.0;
    tracer.set_config(delayed);
    tracer.reset_counters();
    tracer.on_access(make_access(BusAccess::Space::io, false, 0x1f0), 1.0);
    CHECK_EQ(tracer.records(), 0u);
    tracer.on_access(make_access(BusAccess::Space::io, false, 0x1f0), 2.0);
    CHECK_EQ(tracer.records(), 1u);

    // The limit emits one notice and counts dropped accesses.
    AccessTraceConfig limited = filtered_config();
    limited.limit = 1;
    tracer.set_config(limited);
    tracer.reset_counters();
    lines.clear();
    tracer.on_access(make_access(BusAccess::Space::io, false, 0x1f0), 3.0);
    tracer.on_access(make_access(BusAccess::Space::io, false, 0x1f1), 3.0);
    tracer.on_access(make_access(BusAccess::Space::io, false, 0x1f2), 3.0);
    CHECK_EQ(tracer.records(), 1u);
    CHECK_EQ(tracer.dropped(), 2u);
    CHECK(tracer.limit_reached());
    CHECK_EQ(lines.size(), 2u); // one record + one notice
    CHECK(lines[1].find("limit reached") != std::string::npos);

    // Global direction filters apply to space-wide targets too.
    AccessTraceConfig reads_only;
    reads_only.enabled = true;
    reads_only.io_all = true;
    reads_only.writes = false;
    tracer.set_config(reads_only);
    tracer.reset_counters();
    lines.clear();
    tracer.on_access(make_access(BusAccess::Space::io, true, 0x60, 0x12), 4.0);
    tracer.on_access(make_access(BusAccess::Space::io, false, 0x60, 0x12), 4.0);
    CHECK_EQ(tracer.records(), 1u);
    CHECK(lines[0].find("io read") != std::string::npos);

    // Disabled tracing matches nothing.
    AccessTraceConfig disabled;
    disabled.io_all = true;
    tracer.set_config(disabled);
    tracer.reset_counters();
    tracer.on_access(make_access(BusAccess::Space::io, false, 0x60), 5.0);
    CHECK_EQ(tracer.records(), 0u);
}

TEST(access_trace_spec_parser) {
    const TraceSpec single = parse_trace_spec(TraceSpace::io, "1f0-1f7");
    CHECK(!single.all);
    CHECK_EQ(single.range.lo, 0x1f0u);
    CHECK_EQ(single.range.hi, 0x1f7u);
    CHECK(single.range.read);
    CHECK(single.range.write);

    const TraceSpec colon = parse_trace_spec(TraceSpace::io, "3f8:3ff/r");
    CHECK_EQ(colon.range.lo, 0x3f8u);
    CHECK_EQ(colon.range.hi, 0x3ffu);
    CHECK(colon.range.read);
    CHECK(!colon.range.write);

    const TraceSpec one = parse_trace_spec(TraceSpace::io, "60/w");
    CHECK_EQ(one.range.lo, 0x60u);
    CHECK_EQ(one.range.hi, 0x60u);
    CHECK(!one.range.read);
    CHECK(one.range.write);

    const TraceSpec count = parse_trace_spec(TraceSpace::mmio, "0xe0000000+10/rw");
    CHECK_EQ(count.range.lo, 0xe0000000u);
    CHECK_EQ(count.range.hi, 0xe000000fu);
    CHECK(count.range.read);
    CHECK(count.range.write);

    CHECK(parse_trace_spec(TraceSpace::mmio, "ALL").all);
    const TraceSpec all_write = parse_trace_spec(TraceSpace::io, "all/w");
    CHECK(all_write.all);
    CHECK(!all_write.range.read);
    CHECK(all_write.range.write);
    CHECK(throws_error([] { (void)parse_trace_spec(TraceSpace::io, ""); }));
    CHECK(throws_error([] { (void)parse_trace_spec(TraceSpace::io, "1f7-1f0"); }));
    CHECK(throws_error([] { (void)parse_trace_spec(TraceSpace::io, "1f0+0"); }));
    CHECK(throws_error([] { (void)parse_trace_spec(TraceSpace::io, "10000"); }));
    CHECK(throws_error([] { (void)parse_trace_spec(TraceSpace::mmio, "100000000"); }));
    CHECK(throws_error([] { (void)parse_trace_spec(TraceSpace::io, "1f0/x"); }));
    CHECK(throws_error([] { (void)parse_trace_spec(TraceSpace::mmio, "100-200-300"); }));
}

TEST(access_trace_cli_options_parse) {
    char a0[] = "oldbox";
    char a1[] = "--trace-io";
    char a2[] = "1f0-1f7/w,3f6";
    char a3[] = "--trace-mmio";
    char a4[] = "e0000000+1000/r";
    char a5[] = "--trace-access";
    char a6[] = "temp/access.log";
    char a7[] = "--trace-direction";
    char a8[] = "reads";
    char a9[] = "--trace-limit";
    char a10[] = "50";
    char a11[] = "--trace-start";
    char a12[] = "1.5";
    char* argv[] = {a0, a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11, a12};
    const CommandLine cli = parse_command_line(13, argv);
    CHECK(cli.config.access_trace.enabled);
    CHECK_EQ(cli.config.access_trace.io.size(), 2u);
    CHECK_EQ(cli.config.access_trace.io[0].lo, 0x1f0u);
    CHECK_EQ(cli.config.access_trace.io[0].hi, 0x1f7u);
    CHECK(!cli.config.access_trace.io[0].read);
    CHECK(cli.config.access_trace.io[0].write);
    CHECK_EQ(cli.config.access_trace.io[1].lo, 0x3f6u);
    CHECK_EQ(cli.config.access_trace.io[1].hi, 0x3f6u);
    CHECK_EQ(cli.config.access_trace.mmio.size(), 1u);
    CHECK_EQ(cli.config.access_trace.mmio[0].lo, 0xe0000000u);
    CHECK_EQ(cli.config.access_trace.mmio[0].hi, 0xe0000fffu);
    CHECK(cli.config.access_trace.mmio[0].read);
    CHECK(!cli.config.access_trace.mmio[0].write);
    CHECK_EQ(cli.config.access_trace.path, std::string("temp/access.log"));
    CHECK(cli.config.access_trace.reads);
    CHECK(!cli.config.access_trace.writes);
    CHECK_EQ(cli.config.access_trace.limit, 50u);
    CHECK_EQ(cli.config.access_trace.start, 1.5);

    // Multiple ranges can be supplied with repeated options, as well.
    char b1[] = "--trace-io";
    char b2[] = "60";
    char b3[] = "--trace-io";
    char b4[] = "64";
    char* repeated[] = {a0, b1, b2, b3, b4};
    const CommandLine two = parse_command_line(5, repeated);
    CHECK_EQ(two.config.access_trace.io.size(), 2u);
    CHECK(two.config.access_trace.io_all == false);

    // A bare option selects the whole space.
    char e1[] = "--trace-io";
    char e2[] = "--trace-mmio";
    char* bare[] = {a0, e1, e2};
    const CommandLine all = parse_command_line(3, bare);
    CHECK(all.config.access_trace.enabled);
    CHECK(all.config.access_trace.io_all);
    CHECK(all.config.access_trace.mmio_all);

    // Invalid ranges and directions are rejected by the command line.
    char c1[] = "--trace-io";
    char c2[] = "10000";
    char* bad_io[] = {a0, c1, c2};
    CHECK(throws_error([&] { (void)parse_command_line(3, bad_io); }));
    char d1[] = "--trace-direction";
    char d2[] = "sideways";
    char* bad_dir[] = {a0, d1, d2};
    CHECK(throws_error([&] { (void)parse_command_line(3, bad_dir); }));
}

TEST(access_trace_file_sink_and_reconfiguration) {
    std::error_code ec;
    std::filesystem::create_directories("temp", ec);
    const std::string first_path = "temp/oldbox_access_trace_test.log";
    const std::string second_path = "temp/oldbox_access_trace_test2.log";
    std::filesystem::remove(first_path, ec);
    std::filesystem::remove(second_path, ec);

    auto line_count = [](const std::string& path) {
        std::ifstream in(path);
        std::size_t n = 0;
        for (std::string line; std::getline(in, line);) ++n;
        return n;
    };

    AccessTraceConfig config;
    config.enabled = true;
    config.io_all = true;
    config.path = first_path;
    {
        AccessTracer tracer(config);
        tracer.on_access(make_access(BusAccess::Space::io, false, 0x60, 0x11), 1.0);

        // Reconfiguring with the same path must not truncate the records that
        // were already written (the console does this on every command).
        AccessTraceConfig same_path = config;
        same_path.limit = 10;
        tracer.set_config(same_path);
        tracer.on_access(make_access(BusAccess::Space::io, false, 0x61, 0x22), 2.0);
        tracer.flush();
    }
    CHECK_EQ(line_count(first_path), 2u);

    AccessTraceConfig second = config;
    second.path = second_path;
    {
        AccessTracer tracer(second);
        tracer.on_access(make_access(BusAccess::Space::io, false, 0x62, 0x33), 3.0);
        tracer.flush();
    }
    CHECK_EQ(line_count(second_path), 1u);
    std::filesystem::remove(first_path, ec);
    std::filesystem::remove(second_path, ec);
}

namespace {
struct DmaEvent {
    int channel = -1;
    bool write = false;
    u32 address = 0;
    u32 value = 0;
    u8 size = 0;
    bool terminal = false;
};

struct IrqLineEvent {
    int irq = -1;
    bool level = false;
};

struct IrqAckEvent {
    int irq = -1;
    int vector = -1;
    bool spurious = false;
};
} // namespace

TEST(dma_model_emits_transfer_trace_events) {
    Bus bus(1 * megabyte);
    Dma dma(bus);
    std::vector<DmaEvent> seen;
    dma.set_trace_callback([&](int channel, bool write, u32 address, u32 value, u8 size,
                               bool terminal) {
        seen.push_back(DmaEvent{channel, write, address, value, size, terminal});
    });

    // Channel 1, single transfer, no auto-init: count 1 means two bytes.
    dma.io_write8(0x0b, 0x45);
    dma.io_write8(0x0c, 0x00);
    dma.io_write8(0x02, 0x00);
    dma.io_write8(0x02, 0x10);
    dma.io_write8(0x83, 0x00);
    dma.io_write8(0x03, 0x01);
    dma.io_write8(0x03, 0x00);
    CHECK(dma.write_byte(1, 0x11));
    CHECK(dma.write_byte(1, 0x22));
    CHECK_EQ(seen.size(), 2u);
    CHECK_EQ(seen[0].channel, 1);
    CHECK(seen[0].write); // DMA memory write (device -> memory)
    CHECK_EQ(seen[0].address, 0x1000u);
    CHECK_EQ(seen[0].value, 0x11u);
    CHECK_EQ(unsigned(seen[0].size), 1u);
    CHECK(!seen[0].terminal);
    CHECK_EQ(seen[1].address, 0x1001u);
    CHECK_EQ(seen[1].value, 0x22u);
    CHECK(seen[1].terminal);
    CHECK_EQ(bus.read8(0x1000), 0x11u);
    CHECK_EQ(bus.read8(0x1001), 0x22u);

    // Memory-read direction and terminal count on a word transfer.
    dma.io_write8(0x0b, 0x45);
    dma.io_write8(0x0c, 0x00);
    dma.io_write8(0x02, 0x00);
    dma.io_write8(0x02, 0x30);
    dma.io_write8(0x83, 0x00);
    dma.io_write8(0x03, 0x00);
    dma.io_write8(0x03, 0x00);
    bus.write16(0x3000, 0xbeef);
    const auto word = dma.read_word16(1);
    CHECK(word.has_value());
    CHECK_EQ(*word, 0xbeefu);
    CHECK_EQ(seen.size(), 3u);
    CHECK(!seen[2].write); // DMA memory read (memory -> device)
    CHECK_EQ(seen[2].address, 0x3000u);
    CHECK_EQ(seen[2].value, 0xbeefu);
    CHECK_EQ(unsigned(seen[2].size), 2u);
    CHECK(seen[2].terminal);

    // A masked/failed transfer is not reported.
    dma.io_write8(0x0a, 0x02); // mask channel 1
    CHECK(!dma.write_byte(1, 0x33));
    CHECK_EQ(seen.size(), 3u);

    // Removing the observer keeps the model silent.
    dma.set_trace_callback({});
    dma.io_write8(0x0a, 0x01); // unmask channel 1
    CHECK(dma.write_byte(1, 0x44));
    CHECK_EQ(seen.size(), 3u);
}

TEST(pic_model_emits_irq_line_and_ack_events) {
    Bus bus(1 * megabyte);
    Pic pic(bus);
    std::vector<IrqLineEvent> lines;
    std::vector<IrqAckEvent> acks;
    pic.set_line_trace([&](int irq, bool level) { lines.push_back(IrqLineEvent{irq, level}); });
    pic.set_ack_trace([&](int irq, int vector, bool spurious) {
        acks.push_back(IrqAckEvent{irq, vector, spurious});
    });

    pic.io_write8(0x21, 0xfe); // unmask IRQ0
    pic.set_line(0, true);
    pic.set_line(0, true); // already asserted: not a new line event
    CHECK_EQ(lines.size(), 1u);
    CHECK_EQ(lines[0].irq, 0);
    CHECK(lines[0].level);
    CHECK(pic.pending());

    CHECK_EQ(pic.acknowledge(), 0x08);
    CHECK_EQ(acks.size(), 1u);
    CHECK_EQ(acks[0].irq, 0);
    CHECK_EQ(acks[0].vector, 0x08);
    CHECK(!acks[0].spurious);
    CHECK_EQ(pic.isr() & 0x01, 0x01u);

    pic.io_write8(0x20, 0x20); // non-specific EOI
    CHECK_EQ(pic.isr() & 0x01, 0x00u);
    pic.set_line(0, false);
    CHECK_EQ(lines.size(), 2u);
    CHECK(!lines[1].level);

    // No pending request: no acknowledge event.
    CHECK_EQ(pic.acknowledge(), -1);
    CHECK_EQ(acks.size(), 1u);

    pic.set_line_trace({});
    pic.set_ack_trace({});
    pic.set_line(0, true);
    CHECK_EQ(lines.size(), 2u);
    CHECK_EQ(pic.acknowledge(), 0x08);
    CHECK_EQ(acks.size(), 1u);
}

TEST(access_trace_filters_dma_and_irq_events) {
    AccessTraceConfig cfg;
    cfg.enabled = true;
    cfg.dma.push_back(TraceRange{1, 3, false, true}); // channels 1..3, writes only
    cfg.irq.push_back(TraceRange{6, 6, true, true});
    AccessTracer tracer(cfg);
    std::vector<std::string> lines;
    tracer.set_sink([&](std::string_view line) { lines.emplace_back(line); });
    CHECK(tracer.tracing_dma());
    CHECK(tracer.tracing_irq());

    tracer.on_dma(1, false, 0x1234, 0xaa, 1, false, 1.0); // read not selected
    tracer.on_dma(1, true, 0x1234, 0xab, 1, false, 1.0);
    tracer.on_dma(2, true, 0x2000, 0xbeef, 2, true, 1.0);
    tracer.on_dma(4, true, 0x3000, 0xcc, 1, false, 1.0); // channel outside range
    tracer.on_irq_line(6, true, 1.0);
    tracer.on_irq_ack(6, 0x0e, false, 1.0);
    tracer.on_irq_line(7, true, 1.0); // IRQ outside range
    CHECK_EQ(lines.size(), 4u);
    CHECK(lines[0].find("DMA t=1.000000 ch=1 write size=1 addr=00001234 value=000000ab tc=0") !=
          std::string::npos);
    CHECK(lines[1].find("DMA t=1.000000 ch=2 write size=2 addr=00002000 value=0000beef tc=1") !=
          std::string::npos);
    CHECK_EQ(lines[2], std::string("IRQ t=1.000000 line irq=6 level=1"));
    CHECK_EQ(lines[3], std::string("IRQ t=1.000000 ack irq=6 vector=0000000e spurious=0"));

    // The global direction filter applies to DMA but not to IRQ lines.
    AccessTraceConfig cfg2;
    cfg2.enabled = true;
    cfg2.dma_all = true;
    cfg2.irq_all = true;
    cfg2.reads = false;
    cfg2.writes = true;
    tracer.set_config(cfg2);
    tracer.reset_counters();
    lines.clear();
    tracer.on_dma(1, false, 0x1000, 0x11, 1, false, 2.0);
    tracer.on_dma(1, true, 0x1001, 0x22, 1, false, 2.0);
    tracer.on_irq_line(3, true, 2.0);
    CHECK_EQ(lines.size(), 2u);
    CHECK(lines[0].find("ch=1 write") != std::string::npos);
    CHECK(lines[1].find("line irq=3 level=1") != std::string::npos);

    // No DMA/IRQ target means the models should not even attach observers.
    AccessTraceConfig io_only;
    io_only.enabled = true;
    io_only.io_all = true;
    tracer.set_config(io_only);
    CHECK(tracer.tracing_bus());
    CHECK(!tracer.tracing_dma());
    CHECK(!tracer.tracing_irq());

    AccessTraceConfig events_only;
    events_only.enabled = true;
    events_only.dma_all = true;
    events_only.irq_all = true;
    tracer.set_config(events_only);
    CHECK(!tracer.tracing_bus());
    CHECK(tracer.tracing_dma());
    CHECK(tracer.tracing_irq());
}

TEST(access_trace_dma_irq_spec_parser_and_cli) {
    const TraceSpec irq10 = parse_trace_spec(TraceSpace::irq, "10");
    CHECK_EQ(irq10.range.lo, 10u);
    CHECK_EQ(irq10.range.hi, 10u);
    const TraceSpec irq_hex = parse_trace_spec(TraceSpace::irq, "0x0a");
    CHECK_EQ(irq_hex.range.lo, 10u);
    const TraceSpec dma = parse_trace_spec(TraceSpace::dma, "0-3");
    CHECK_EQ(dma.range.lo, 0u);
    CHECK_EQ(dma.range.hi, 3u);
    const TraceSpec dma_write = parse_trace_spec(TraceSpace::dma, "2/w");
    CHECK(!dma_write.range.read);
    CHECK(dma_write.range.write);
    CHECK(throws_error([] { (void)parse_trace_spec(TraceSpace::dma, "8"); }));
    CHECK(throws_error([] { (void)parse_trace_spec(TraceSpace::irq, "16"); }));
    CHECK(throws_error([] { (void)parse_trace_spec(TraceSpace::irq, "6/r"); }));

    AccessTraceConfig cfg;
    add_trace_spec(cfg, TraceSpace::dma, "1-3/w");
    add_trace_spec(cfg, TraceSpace::irq, "6");
    add_trace_spec(cfg, TraceSpace::irq, "7");
    CHECK_EQ(cfg.dma.size(), 1u);
    CHECK_EQ(cfg.irq.size(), 2u);
    CHECK(!cfg.dma[0].read);
    CHECK(cfg.dma[0].write);
    CHECK_EQ(cfg.irq[0].lo, 6u);
    CHECK_EQ(cfg.irq[1].lo, 7u);
    add_trace_spec(cfg, TraceSpace::dma, "all/r");
    add_trace_spec(cfg, TraceSpace::irq, "all");
    CHECK(cfg.dma_all);
    CHECK(cfg.dma_all_read);
    CHECK(!cfg.dma_all_write); // /r: reads only
    CHECK(cfg.irq_all);

    char a0[] = "oldbox";
    char a1[] = "--trace-dma";
    char a2[] = "2/w";
    char a3[] = "--trace-irq";
    char a4[] = "6-7";
    char a5[] = "--trace-access";
    char a6[] = "temp/events.log";
    char a7[] = "--trace-direction";
    char a8[] = "writes";
    char* argv[] = {a0, a1, a2, a3, a4, a5, a6, a7, a8};
    const CommandLine cli = parse_command_line(9, argv);
    CHECK(cli.config.access_trace.enabled);
    CHECK_EQ(cli.config.access_trace.dma.size(), 1u);
    CHECK_EQ(cli.config.access_trace.dma[0].lo, 2u);
    CHECK_EQ(cli.config.access_trace.dma[0].hi, 2u);
    CHECK(!cli.config.access_trace.dma[0].read);
    CHECK(cli.config.access_trace.dma[0].write);
    CHECK_EQ(cli.config.access_trace.irq.size(), 1u);
    CHECK_EQ(cli.config.access_trace.irq[0].lo, 6u);
    CHECK_EQ(cli.config.access_trace.irq[0].hi, 7u);
    CHECK_EQ(cli.config.access_trace.path, std::string("temp/events.log"));
    CHECK(!cli.config.access_trace.reads);
    CHECK(cli.config.access_trace.writes);

    char b1[] = "--trace-dma";
    char b2[] = "--trace-irq";
    char* bare[] = {a0, b1, b2};
    const CommandLine all = parse_command_line(3, bare);
    CHECK(all.config.access_trace.dma_all);
    CHECK(all.config.access_trace.irq_all);

    char c1[] = "--trace-irq";
    char c2[] = "6/r";
    char* bad[] = {a0, c1, c2};
    CHECK(throws_error([&] { (void)parse_command_line(3, bad); }));
}
