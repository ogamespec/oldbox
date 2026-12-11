// Standalone CLI testbench for the z86 software model.
//
// Loads a memory image and an architectural start context, runs instructions
// one retirement at a time and reports the committed context after every
// instruction.  This is the reference "software model" consumer; the same
// z86sim::Model class is what the oldbox CPU backend drives.
//
// Usage (see --help):
//   ./sim/obj_dir/z86sim --bin code.bin:0x8000 --ip 0x8000 --instructions 10 --context
#include "z86_model.hpp"

#include <cctype>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

using z86sim::Context;
using z86sim::ContextRecord;
using z86sim::InitState;
using z86sim::Model;
using z86sim::Platform;

class FlatMemory final : public Platform {
public:
    explicit FlatMemory(std::size_t size) : ram_(size, 0xcc) {}

    std::uint8_t mem_read8(std::uint32_t addr) override {
        ++mem_reads;
        return ram_[addr % ram_.size()];
    }
    void mem_write8(std::uint32_t addr, std::uint8_t value) override {
        ++mem_writes;
        ram_[addr % ram_.size()] = value;
    }
    std::uint8_t* data() { return ram_.data(); }
    std::size_t size() const { return ram_.size(); }

    unsigned io_reads = 0;
    unsigned io_writes = 0;
    unsigned inta_cycles = 0;
    unsigned mem_reads = 0;
    unsigned mem_writes = 0;
    std::uint8_t inta_vector = 0x66;  // recognisable test vector

    std::uint8_t io_read8(std::uint16_t port) override {
        (void)port;
        ++io_reads;
        return 0xff;
    }
    void io_write8(std::uint16_t port, std::uint8_t value) override {
        (void)port;
        (void)value;
        ++io_writes;
    }
    std::uint8_t inta_read_vector(bool second) override {
        (void)second;
        ++inta_cycles;
        return inta_vector;
    }

private:
    std::vector<std::uint8_t> ram_;
};

void print_context(unsigned n, const Context& c, std::uint32_t retired_pc) {
    std::printf("%u pc=%08X next=%08X ", n, retired_pc, c.eip);
    const char* names[8] = {"eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi"};
    for (int i = 0; i < 8; ++i) std::printf("%s=%08X ", names[i], c.gpr[i]);
    std::printf("fl=%08X cs=%04X ds=%04X es=%04X ss=%04X fs=%04X gs=%04X cr0=%08X\n",
                c.eflags, c.seg[1], c.seg[3], c.seg[0], c.seg[2], c.seg[4], c.seg[5], c.cr0);
}

bool parse_u32(const std::string& s, std::uint32_t& out) {
    if (s.empty()) return false;
    try {
        std::size_t pos = 0;
        const unsigned long v = std::stoul(s, &pos, 0);
        if (pos != s.size() || v > 0xfffffffful) return false;
        out = static_cast<std::uint32_t>(v);
        return true;
    } catch (...) {
        return false;
    }
}

// FILE[:ADDR] — load a flat binary at ADDR (default 0x7c00, the boot sector
// convention), so `--bin boot.bin` without an address boots a disk image.
bool load_bin(Model& model, FlatMemory& mem, const std::string& spec) {
    const auto colon = spec.find(':');
    const std::string path = colon == std::string::npos ? spec : spec.substr(0, colon);
    std::uint32_t addr = 0x7c00;
    if (colon != std::string::npos && !parse_u32(spec.substr(colon + 1), addr)) return false;
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    std::uint8_t buf[4096];
    std::size_t n;
    while ((n = std::fread(buf, 1, sizeof(buf), f)) != 0) {
        if (addr + n > mem.size()) {
            std::fclose(f);
            return false;
        }
        std::memcpy(mem.data() + addr, buf, n);
        addr += static_cast<std::uint32_t>(n);
    }
    std::fclose(f);
    return true;
}

void usage();
int usage_fail() {
    usage();
    return 2;
}

void usage() {
    std::puts(
        "usage: z86sim [options]\n"
        "  --bin FILE[:ADDR]     load flat binary (default address 7c00h)\n"
        "  --set ADDR=HEXBYTES   patch memory bytes, e.g. --set 0x8000=90c3\n"
        "  --ip VAL --cs VAL     start CS:IP (real mode; base = cs<<4)\n"
        "  --esp VAL --flags VAL --cr0 VAL\n"
        "  --gpr N=VAL           initial GPR (0=eax .. 7=edi), repeatable\n"
        "  --seg N=VAL           initial segment selector (0=es .. 5=gs)\n"
        "  --instructions N      retire at most N instructions (default 100000)\n"
        "  --max-clocks N        per-instruction clock cap (default 20000)\n"
        "  --context             print the committed context after each instruction\n"
        "  --dump-context FILE   append a 64-byte record per instruction\n"
        "  --dump-mem FILE:ADDR:SIZE  dump memory after the run\n"
        "  --mem MiB             RAM size (default 16)\n"
        "  --help");
}

}  // namespace

int main(int argc, char** argv) {
    std::size_t mem_size = 16u << 20;
    InitState init;
    std::uint32_t instructions = 100000;
    std::uint64_t max_clocks = 20000;
    bool show_context = false;
    bool single_step = true;
    std::string dump_context;
    std::vector<std::string> bins, sets, memdumps;
    std::uint32_t gpr_set[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    bool gpr_given[8] = {};
    std::uint32_t seg_set[6] = {};
    bool seg_given[6] = {};

    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto need_value = [&](const char* name) -> std::string {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "z86sim: %s needs a value\n", name);
                std::exit(2);
            }
            return argv[++i];
        };
        if (a == "--help" || a == "-h") {
            usage();
            return 0;
        } else if (a == "--bin") {
            bins.push_back(need_value("--bin"));
        } else if (a == "--set") {
            sets.push_back(need_value("--set"));
        } else if (a == "--ip") {
            if (!parse_u32(need_value("--ip"), init.eip)) return usage_fail();
        } else if (a == "--cs") {
            std::uint32_t v = 0;
            if (!parse_u32(need_value("--cs"), v)) return usage_fail();
            init.seg[1] = static_cast<std::uint16_t>(v);
        } else if (a == "--esp") {
            if (!parse_u32(need_value("--esp"), init.gpr[4])) return usage_fail();
        } else if (a == "--flags") {
            if (!parse_u32(need_value("--flags"), init.eflags)) return usage_fail();
        } else if (a == "--cr0") {
            if (!parse_u32(need_value("--cr0"), init.cr0)) return usage_fail();
        } else if (a == "--gpr") {
            const std::string v = need_value("--gpr");
            const auto eq = v.find('=');
            std::uint32_t idx = 0, val = 0;
            if (eq == std::string::npos || !parse_u32(v.substr(0, eq), idx) || idx >= 8 ||
                !parse_u32(v.substr(eq + 1), val))
                return usage_fail();
            gpr_set[idx] = val;
            gpr_given[idx] = true;
        } else if (a == "--seg") {
            const std::string v = need_value("--seg");
            const auto eq = v.find('=');
            std::uint32_t idx = 0, val = 0;
            if (eq == std::string::npos || !parse_u32(v.substr(0, eq), idx) || idx >= 6 ||
                !parse_u32(v.substr(eq + 1), val))
                return usage_fail();
            seg_set[idx] = val;
            seg_given[idx] = true;
        } else if (a == "--instructions") {
            if (!parse_u32(need_value("--instructions"), instructions)) return usage_fail();
        } else if (a == "--max-clocks") {
            const std::string v = need_value("--max-clocks");
            std::uint32_t x = 0;
            if (!parse_u32(v, x)) return usage_fail();
            max_clocks = x;
        } else if (a == "--context") {
            show_context = true;
        } else if (a == "--no-single-step") {
            single_step = false;
        } else if (a == "--dump-context") {
            dump_context = need_value("--dump-context");
        } else if (a == "--dump-mem") {
            memdumps.push_back(need_value("--dump-mem"));
        } else if (a == "--mem") {
            std::uint32_t mib = 0;
            if (!parse_u32(need_value("--mem"), mib) || mib == 0 || mib > 4096) return usage_fail();
            mem_size = std::size_t(mib) << 20;
        } else {
            std::fprintf(stderr, "z86sim: unknown option %s\n", a.c_str());
            usage();
            return 2;
        }
    }

    FlatMemory mem(mem_size);
    Model model(mem, argc, argv);
    model.set_single_step(single_step);

    for (const auto& b : bins) {
        if (!load_bin(model, mem, b)) {
            std::fprintf(stderr, "z86sim: cannot load %s\n", b.c_str());
            return 2;
        }
    }
    for (const auto& s : sets) {
        const auto eq = s.find('=');
        if (eq == std::string::npos) return usage_fail();
        std::uint32_t addr = 0;
        if (!parse_u32(s.substr(0, eq), addr)) return usage_fail();
        std::size_t p = eq + 1;
        while (p + 1 < s.size()) {
            auto hex = [&](char c) -> int {
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                if (c >= '0' && c <= '9') return c - '0';
                if (c >= 'a' && c <= 'f') return c - 'a' + 10;
                return -1;
            };
            const int hi = hex(s[p]), lo = hex(s[p + 1]);
            if (hi < 0 || lo < 0) return usage_fail();
            mem.mem_write8(addr++, static_cast<std::uint8_t>((hi << 4) | lo));
            p += 2;
        }
    }
    for (int i = 0; i < 8; ++i)
        if (gpr_given[i]) init.gpr[i] = gpr_set[i];
    for (int i = 0; i < 6; ++i)
        if (seg_given[i]) init.seg[i] = static_cast<std::uint16_t>(seg_set[i]);

    model.reset_with_context(init);

    FILE* ctx_file = !dump_context.empty() ? std::fopen(dump_context.c_str(), "wb") : nullptr;
    if (!dump_context.empty() && !ctx_file) {
        std::fprintf(stderr, "z86sim: cannot write %s\n", dump_context.c_str());
        return 2;
    }

    unsigned n = 0;
    bool stopped = false;
    const char* why = "instruction budget";
    while (n < instructions) {
        if (!model.step_instruction(max_clocks)) {
            stopped = true;
            const Context c = model.context();
            if (c.triple_fault) why = "triple fault";
            else if (c.faulted) why = "faulted";
            else if (c.halted) why = "halted";
            else why = "clock cap";
            break;
        }
        ++n;
        const Context c = model.context();
        if (ctx_file) {
            const ContextRecord r = z86sim::record_of(c);
            if (std::fwrite(&r, sizeof(r), 1, ctx_file) != 1) {
                std::fprintf(stderr, "z86sim: context dump write failed\n");
                return 2;
            }
        }
        if (show_context) print_context(n, c, model.retire_pc());
    }
    if (ctx_file) std::fclose(ctx_file);

    const Context c = model.context();
    std::printf("retired=%u clocks=%llu stop=%s", n,
                static_cast<unsigned long long>(model.clocks()), why);
    if (c.triple_fault) std::printf(" vector=%02X", c.fault_vector);
    else if (c.faulted) std::printf(" vector=%02X", c.fault_vector);
    std::printf(" halted=%d faulted=%d", c.halted ? 1 : 0, c.faulted ? 1 : 0);
    std::printf("\n");
    print_context(n, c, model.retire_pc());
    std::printf("mem reads=%u writes=%u io reads=%u writes=%u inta=%u\n",
                mem.mem_reads, mem.mem_writes, mem.io_reads, mem.io_writes, mem.inta_cycles);
    std::printf("bus reads=%llu writes=%llu fetch_valid=%d fetch_pc=%08X\n",
                static_cast<unsigned long long>(model.bus_reads()),
                static_cast<unsigned long long>(model.bus_writes()),
                model.fetch_valid() ? 1 : 0, model.fetch_pc());

    for (const auto& d : memdumps) {
        const auto c1 = d.find(':'), c2 = d.find(':', c1 + 1);
        std::uint32_t addr = 0, size = 0;
        if (c1 == std::string::npos || c2 == std::string::npos ||
            !parse_u32(d.substr(c1 + 1, c2 - c1 - 1), addr) || !parse_u32(d.substr(c2 + 1), size)) {
            std::fprintf(stderr, "z86sim: bad --dump-mem %s\n", d.c_str());
            return 2;
        }
        FILE* f = std::fopen(d.substr(0, c1).c_str(), "wb");
        if (!f) {
            std::fprintf(stderr, "z86sim: cannot write %s\n", d.substr(0, c1).c_str());
            return 2;
        }
        for (std::uint32_t i = 0; i < size; ++i) {
            const std::uint8_t b = mem.mem_read8(addr + i);
            std::fwrite(&b, 1, 1, f);
        }
        std::fclose(f);
    }
    return 0;
}
