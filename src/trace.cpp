#include "trace.hpp"

#include <charconv>
#include <cstdio>
#include <format>

namespace oldbox {
namespace {

std::string lower_ascii(std::string_view text) {
    std::string out(text);
    for (char& c : out)
        if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
    return out;
}

std::string_view trim(std::string_view text) {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) text.remove_prefix(1);
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t')) text.remove_suffix(1);
    return text;
}

u64 parse_trace_number(std::string_view text, TraceSpace space, std::string_view what) {
    text = trim(text);
    // Ports and physical MMIO addresses are naturally hexadecimal.  DMA
    // channels and IRQ lines are small decimal numbers ("10" means IRQ 10,
    // not 0x10); an explicit 0x prefix still selects hexadecimal.
    int base = (space == TraceSpace::dma || space == TraceSpace::irq) ? 10 : 16;
    if (text.size() > 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) {
        text.remove_prefix(2);
        base = 16;
    }
    if (text.empty()) throw Error("empty " + std::string(what));
    u64 value = 0;
    const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), value, base);
    if (ec != std::errc{} || end != text.data() + text.size())
        throw Error(std::format("invalid {} '{}'", what, text));
    return value;
}

} // namespace

const char* trace_space_name(TraceSpace space) {
    switch (space) {
    case TraceSpace::io: return "io";
    case TraceSpace::mmio: return "mmio";
    case TraceSpace::dma: return "dma";
    case TraceSpace::irq: return "irq";
    }
    return "?";
}

TraceSpec parse_trace_spec(TraceSpace space, std::string_view text) {
    text = trim(text);
    if (text.empty()) throw Error("empty trace range");

    TraceSpec spec;
    // The direction suffix is separated by '/', so it cannot be confused with
    // the ':' or '-' range separators.
    std::string_view body = text;
    if (const std::size_t slash = text.rfind('/'); slash != std::string_view::npos) {
        if (space == TraceSpace::irq)
            throw Error("IRQ trace targets have no read/write direction");
        const std::string flags = lower_ascii(text.substr(slash + 1));
        body = text.substr(0, slash);
        if (flags.empty() || flags.find_first_not_of("rw") != std::string::npos)
            throw Error(std::format("invalid trace direction '{}' (expected r, w or rw)", flags));
        spec.range.read = flags.find('r') != std::string_view::npos;
        spec.range.write = flags.find('w') != std::string_view::npos;
    }

    if (lower_ascii(trim(body)) == "all") {
        spec.all = true;
        return spec;
    }

    // Exactly one separator is allowed: '-'/':' for an inclusive end, '+' for
    // a byte count.
    std::size_t sep = std::string_view::npos;
    u8 kind = 0; // '-' or ':' = 1, '+' = 2
    for (std::size_t i = 0; i < body.size(); ++i) {
        const char c = body[i];
        if (c != '-' && c != ':' && c != '+') continue;
        if (sep != std::string_view::npos)
            throw Error(std::format("invalid trace range '{}' (too many separators)", text));
        sep = i;
        kind = c == '+' ? 2 : 1;
    }

    u64 max_value = 0xffffffffull;
    if (space == TraceSpace::io) max_value = 0xffff;
    else if (space == TraceSpace::dma) max_value = 7;
    else if (space == TraceSpace::irq) max_value = 15;
    u64 lo = 0;
    u64 hi = 0;
    if (sep == std::string_view::npos) {
        lo = hi = parse_trace_number(body, space, "trace address");
    } else {
        lo = parse_trace_number(body.substr(0, sep), space, "trace start address");
        const u64 second = parse_trace_number(body.substr(sep + 1), space,
                                              kind == 2 ? "trace size" : "trace end address");
        if (kind == 2) {
            if (second == 0) throw Error("trace size must be greater than zero");
            hi = lo + second - 1;
            if (hi < lo) throw Error("trace range overflows the address space");
        } else {
            hi = second;
        }
    }
    if (lo > max_value || hi > max_value)
        throw Error(std::format("{} trace range '{}-{}' is outside the {} limit",
                                trace_space_name(space), lo, hi, trace_space_name(space)));
    if (lo > hi)
        throw Error(std::format("trace range '{}' ends before it starts", text));

    spec.range.lo = u32(lo);
    spec.range.hi = u32(hi);
    return spec;
}

void add_trace_spec(AccessTraceConfig& config, TraceSpace space, std::string_view text) {
    const TraceSpec spec = parse_trace_spec(space, text);
    if (spec.all) {
        if (space == TraceSpace::io) {
            config.io_all = true;
            config.io_all_read = spec.range.read;
            config.io_all_write = spec.range.write;
        } else if (space == TraceSpace::mmio) {
            config.mmio_all = true;
            config.mmio_all_read = spec.range.read;
            config.mmio_all_write = spec.range.write;
        } else if (space == TraceSpace::dma) {
            config.dma_all = true;
            config.dma_all_read = spec.range.read;
            config.dma_all_write = spec.range.write;
        } else {
            config.irq_all = true;
        }
        return;
    }
    if (space == TraceSpace::io) {
        config.io.push_back(spec.range);
    } else if (space == TraceSpace::mmio) {
        config.mmio.push_back(spec.range);
    } else if (space == TraceSpace::dma) {
        config.dma.push_back(spec.range);
    } else {
        config.irq.push_back(spec.range);
    }
}

AccessTracer::AccessTracer(AccessTraceConfig config) { set_config(std::move(config)); }

AccessTracer::~AccessTracer() { flush(); }

void AccessTracer::set_config(AccessTraceConfig config) {
    // Open a new output file before committing, so a bad path leaves the old
    // trace working instead of silently detaching it.
    if (!sink_ && config.path != config_.path) {
        if (config.path.empty()) {
            file_.close();
        } else {
            std::ofstream next(config.path, std::ios::binary | std::ios::trunc);
            if (!next) throw Error("cannot create access trace file: " + config.path);
            file_ = std::move(next);
        }
    } else if (!sink_ && config.path.empty()) {
        file_.close();
    }
    config_ = std::move(config);
    if (!config_.enabled || config_.limit == 0) limit_notified_ = false;
}

void AccessTracer::open_sink() {
    file_.close();
    if (config_.path.empty()) return;
    file_.open(config_.path, std::ios::binary | std::ios::trunc);
    if (!file_) throw Error("cannot create access trace file: " + config_.path);
}

void AccessTracer::set_sink(Sink sink) {
    sink_ = std::move(sink);
    file_.close();
}

void AccessTracer::clear_sink() {
    sink_ = {};
    open_sink();
}

void AccessTracer::write_line(std::string_view line) {
    if (sink_) {
        sink_(line);
        return;
    }
    if (file_.is_open()) {
        file_ << line << '\n';
        return;
    }
    std::fprintf(stderr, "%.*s\n", int(line.size()), line.data());
}

bool AccessTracer::matches(const BusAccess& access, double now) const {
    if (!config_.enabled) return false;
    if (now < config_.start) return false;
    if (access.write ? !config_.writes : !config_.reads) return false;
    if (access.space == BusAccess::Space::io) {
        if (config_.io_all) return access.write ? config_.io_all_write : config_.io_all_read;
        for (const TraceRange& range : config_.io)
            if (range.matches(access.address, access.write)) return true;
        return false;
    }
    if (config_.mmio_all) return access.write ? config_.mmio_all_write : config_.mmio_all_read;
    for (const TraceRange& range : config_.mmio)
        if (range.matches(access.address, access.write)) return true;
    return false;
}

bool AccessTracer::matches_dma(int channel, bool write, double now) const {
    if (!config_.enabled) return false;
    if (now < config_.start) return false;
    if (write ? !config_.writes : !config_.reads) return false;
    if (config_.dma_all) return write ? config_.dma_all_write : config_.dma_all_read;
    for (const TraceRange& range : config_.dma)
        if (range.matches(u32(channel), write)) return true;
    return false;
}

bool AccessTracer::matches_irq(int irq, double now) const {
    if (!config_.enabled) return false;
    if (now < config_.start) return false;
    if (config_.irq_all) return true;
    for (const TraceRange& range : config_.irq)
        if (u32(irq) >= range.lo && u32(irq) <= range.hi) return true;
    return false;
}

bool AccessTracer::begin_record() {
    if (config_.limit == 0 || records_ < config_.limit) return true;
    ++dropped_;
    if (!limit_notified_) {
        limit_notified_ = true;
        const std::string notice = std::format(
            "# ACCESS trace limit reached ({} records); further events suppressed", config_.limit);
        write_line(notice);
        recent_.push_back(notice);
        while (recent_.size() > kRecentLimit) recent_.pop_front();
    }
    return false;
}

void AccessTracer::record_line(std::string line) {
    write_line(line);
    recent_.push_back(std::move(line));
    while (recent_.size() > kRecentLimit) recent_.pop_front();
    ++records_;
}

void AccessTracer::on_access(const BusAccess& access, double now) {
    if (!matches(access, now) || !begin_record()) return;
    record_line(format_access(access, now));
}

void AccessTracer::on_dma(int channel, bool write, u32 address, u32 value, u8 size,
                          bool terminal, double now) {
    if (!matches_dma(channel, write, now) || !begin_record()) return;
    record_line(format_dma(channel, write, address, value, size, terminal, now));
}

void AccessTracer::on_irq_line(int irq, bool level, double now) {
    if (!matches_irq(irq, now) || !begin_record()) return;
    record_line(format_irq_line(irq, level, now));
}

void AccessTracer::on_irq_ack(int irq, int vector, bool spurious, double now) {
    if (!matches_irq(irq, now) || !begin_record()) return;
    record_line(format_irq_ack(irq, vector, spurious, now));
}

void AccessTracer::reset_counters() {
    records_ = 0;
    dropped_ = 0;
    limit_notified_ = false;
    recent_.clear();
}

std::string AccessTracer::format_access(const BusAccess& access, double now) {
    const char* name = access.name && *access.name ? access.name : "unmapped";
    return std::format(
        "ACCESS t={:.6f} {} {} size={} addr={:08x} value={:08x} pc={:04x}:{:08x} [{}]",
        now, trace_space_name(access.space == BusAccess::Space::io ? TraceSpace::io : TraceSpace::mmio),
        access.write ? "write" : "read", unsigned(access.size), access.address, access.value,
        access.cs, access.eip, name);
}

std::string AccessTracer::format_dma(int channel, bool write, u32 address, u32 value,
                                     u8 size, bool terminal, double now) {
    return std::format("DMA t={:.6f} ch={} {} size={} addr={:08x} value={:08x} tc={}",
                       now, channel, write ? "write" : "read", unsigned(size), address, value,
                       terminal ? 1 : 0);
}

std::string AccessTracer::format_irq_line(int irq, bool level, double now) {
    return std::format("IRQ t={:.6f} line irq={} level={}", now, irq, level ? 1 : 0);
}

std::string AccessTracer::format_irq_ack(int irq, int vector, bool spurious, double now) {
    return std::format("IRQ t={:.6f} ack irq={} vector={:08x} spurious={}", now, irq, u32(vector),
                       spurious ? 1 : 0);
}

void AccessTracer::flush() const {
    if (file_.is_open()) file_.flush();
}

void AccessTracer::close() {
    if (file_.is_open()) {
        file_.flush();
        file_.close();
    }
}

} // namespace oldbox
