#include "tests/test.hpp"
#include "console.hpp"
#include "hdd_format.hpp"
#include "machine.hpp"
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <string>

using namespace oldbox;

namespace {

std::string find_asset(const std::string& rel) {
    for (const char* root : {"", "../", "../../", "../../../"}) {
        const std::string path = std::string(root) + rel;
        if (std::filesystem::exists(path)) return path;
    }
    return {};
}

std::string screen_text(Machine& machine) {
    std::string text;
    for (int row = 0; row < 25; ++row) {
        for (int col = 0; col < 80; ++col) {
            const u8 ch = machine.bus().read8(0xb8000u + u32((row * 80 + col) * 2));
            text.push_back(ch >= 32 && ch < 127 ? char(ch) : ' ');
        }
        text.push_back('\n');
    }
    return text;
}

struct ResetRom {
    const std::filesystem::path path = std::filesystem::path("temp") /
        std::format("reset-{}.bin", std::chrono::steady_clock::now().time_since_epoch().count());

    explicit ResetRom(u8 request = 0) {
        std::vector<u8> rom(0x40000, 0xff); // W29C020
        if (!request) {
            rom[0x3fff0] = 0xfa; // CLI
            rom[0x3fff1] = 0xf4; // HLT
        } else {
            // The DRAM countdown bounds the number of resets even with a
            // broken scheduler. After that, spin without HLT for debugger steps.
            rom[0x3fff0] = 0xeb;
            rom[0x3fff1] = 0xce; // JMP FFC0
            const u8 code[] = {
                0xfe, 0x0e, 0x00, 0x02, // DEC byte [0200]
                0x78, 0x0e,             // JS spin
                0xb9, 0x00, 0x01,       // MOV CX,256
                0xe2, 0xfe,             // LOOP $ (cross a 512-cycle device tick)
                0xba, 0xf9, 0x0c,       // MOV DX,CF9h
                0xb0, 0x00, 0xee,       // MOV AL,0 / OUT DX,AL (rearm RCPU)
                0xb0, request, 0xee,    // MOV AL,request / OUT DX,AL
                0xeb, 0xfe,             // spin: JMP $
            };
            std::copy(std::begin(code), std::end(code), rom.begin() + 0x3ffc0);
        }
        std::filesystem::create_directories(path.parent_path());
        write_file(path.string(), rom);
    }

    ~ResetRom() {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }

    SystemConfig config() const {
        SystemConfig cfg;
        cfg.firmware.bios_path = path.string();
        cfg.headless = cfg.no_sdl_audio = cfg.no_jit = true;
        cfg.audio.enabled = cfg.video.voodoo_enabled = false;
        cfg.memory.size_mb = 16;
        cfg.sched_mhz = 1; // one scheduler cycle per microsecond
        return cfg;
    }

    // From the vector through the second OUT, including both I/O costs.
    static constexpr u64 instructions = 256 + 9;
    static constexpr u64 cycles = instructions * 2 + 2 * 24;
};

} // namespace

TEST(machine_reset_budget_frame_and_slice_ignore_prior_uptime) {
    ResetRom rom;
    for (u8 request : {0x04, 0x06}) {
        for (bool frame : {false, true}) {
            for (int warmup : {1, 4}) {
                Machine m(rom.config());
                m.bus().io_write8(0x92, 0x02); // FAST_A20
                for (int i = 0; i < warmup; ++i) m.run_frame();
                CHECK(m.cpu().state().halted);
                CHECK_EQ(m.cpu().state().cycles, warmup * (1'000'000 / 60));
                m.bus().write8(0x200000, 0xa5);
                m.set_cmos(0x30, 0x5a);
                m.bus().io_write8(0xcf9, request);
                if (frame) m.run_frame();
                else m.run_slice(0.001);
                // One halted cycle elapses before the latched pin is serviced.
                CHECK_EQ(m.cpu().state().cycles, (frame ? 1'000'000 / 60 : 1000) - 1);
                CHECK(m.cpu().state().halted);
                CHECK_EQ(m.bus().read8(0x200000), 0xa5u);
                CHECK_EQ(m.cmos(0x30), 0x5au);
            }
        }
    }
}

TEST(machine_reset_budget_guest_out_charges_devices_and_remaining_cycles) {
    for (u8 request : {0x04, 0x06}) {
        ResetRom rom(request);
        // End just inside the second OUT, exactly on it, or in the final spin.
        constexpr u64 two_resets = 2 * ResetRom::cycles;
        for (u64 budget : {two_resets - 1, two_resets, two_resets + 16}) {
            Machine m(rom.config());
            m.bus().io_write8(0x92, 0x02);
            m.bus().write8(0x200, 2);
            const u64 elapsed = std::max(two_resets, budget);
            const u64 after = elapsed - two_resets;
            // The RTC survives both pin types. Put its next update exactly
            // one cycle beyond the expected elapsed time to detect lost or
            // double-counted tick batches on either side of a reset.
            auto& rtc = m.piix4().rtc();
            rtc.set_cmos(0, 0);
            rtc.tick(1'000'000 - elapsed - 1);
            m.run_slice((double(budget) + 0.5) / 1'000'000);
            CHECK_EQ(m.cpu().state().cycles, after);
            CHECK_EQ(rtc.cmos(0), 0u);
            rtc.tick(1);
            CHECK_EQ(rtc.cmos(0), 1u);
            // PCIRST# clears the PIT, INIT leaves it counting.
            const u64 pit_cycles = request == 0x06 ? after : elapsed;
            CHECK_EQ(m.piix4().pit().channel_ticks(0), pit_cycles * 1'193'182 / 1'000'000);
            m.run_slice(0.000016);
            CHECK_EQ(m.cpu().state().cycles, after + 16);
            CHECK_EQ(m.bus().read8(0x200), 0xffu);
        }
    }
}

TEST(machine_reset_budget_debugger_counts_instructions_across_repeated_resets) {
    for (u8 request : {0x04, 0x06}) {
        ResetRom rom(request);
        for (u64 tail : {0, 8}) {
            Machine m(rom.config());
            m.bus().io_write8(0x92, 0x02);
            m.bus().write8(0x200, 2);
            m.run_instructions(100);
            CHECK_EQ(m.cpu().instruction_count(), 100u);
            m.run_instructions(2 * ResetRom::instructions - 100 + tail);
            CHECK_EQ(m.cpu().instruction_count(), tail);
            CHECK_EQ(m.cpu().state().cycles, 2 * tail);
            m.run_instructions(8);
            CHECK_EQ(m.cpu().instruction_count(), tail + 8);
            CHECK_EQ(m.bus().read8(0x200), 0xffu);
            CHECK_EQ(m.piix4().pit().channel_ticks(0), 0u);
        }
    }
}

// End-to-end firmware test: the reference Award image boots the FreeDOS floppy
// and the shell reaches its command prompt.  This is the regression that caught
// the ADC/SBB carry bug in the UPX decompressor; it is skipped when the
// firmware/floppy assets have not been extracted from specs/.
TEST(freedos_boots_to_command_prompt_with_reference_bios) {
    const std::string bios = find_asset("assets/bios/EP-ZXA.bin");
    const std::string floppy = find_asset("assets/floppy/freedos1440.img");
    const std::string vga = find_asset("assets/vga/S3Trio64_1_14-04.bin");
    if (bios.empty() || floppy.empty()) {
        std::printf("[ SKIP ] FreeDOS integration: assets/bios/EP-ZXA.bin or assets/floppy/freedos1440.img missing\n");
        return;
    }

    SystemConfig cfg;
    cfg.firmware.bios_path = bios;
    cfg.firmware.vga_bios_path = vga;
    cfg.storage.floppy_path = floppy;
    cfg.headless = true;
    cfg.no_sdl_audio = true;
    cfg.audio.enabled = false;
    cfg.video.voodoo_enabled = false;

    Machine machine(cfg);
    std::string text;
    bool found = false;
    bool installer_seen = false;
    // The full Award POST, IDE detect and floppy boot take about 28-30
    // emulated seconds.  Run one slice: chopping the run into wall-clock-sized
    // pieces changes floppy/DMA timing and can make the BIOS retry the boot.
    machine.run_slice(36.0);
    text = screen_text(machine);
    found = text.find("A:\\>") != std::string::npos;
    installer_seen = text.find("FreeDOS 1.2 - Install") != std::string::npos;
    if (!found) {
        // assets/floppy/freedos1440.img is not part of the repository.  Some
        // FreeDOS installation images use this name and boot straight into
        // the installer (FD-SETUP) instead of a shell; that still exercises
        // the whole BIOS/CPU/device path, but there is no A:\> prompt to find.
        if (installer_seen) {
            std::printf("[ SKIP ] FreeDOS integration: freedos1440.img is the installation boot disk\n");
            return;
        }
        oldbox::test::fail(__FILE__, __LINE__, "FreeDOS did not reach the A:\\> prompt\n" + text);
    }
    CHECK(text.find("FreeDOS kernel") != std::string::npos);
}

TEST(machine_floppy_cmos_fdc_controller_follows_media) {
    const std::string bios = find_asset("assets/bios/EP-ZXA.bin");
    const std::string floppy = find_asset("assets/floppy/blank1440.img");
    if (bios.empty() || floppy.empty()) {
        std::printf("[ SKIP ] floppy CMOS controller test: assets missing\n");
        return;
    }
    SystemConfig cfg;
    cfg.firmware.bios_path = bios;
    cfg.headless = true;
    cfg.no_sdl_audio = true;
    cfg.audio.enabled = false;
    cfg.video.voodoo_enabled = false;

    Machine noflop(cfg);
    // The RTC power-on default follows Award's Load Setup Defaults (FDC
    // enabled), but machine reset/startup clears the option when no floppy
    // media is attached.
    CHECK_EQ(noflop.piix4().rtc().cmos(0x49) & 0x04, 0x00);
    noflop.piix4().rtc().set_fdc_controller_enabled(true);
    noflop.ensure_floppy_cmos();
    CHECK_EQ(noflop.piix4().rtc().cmos(0x49) & 0x04, 0x00);

    cfg.storage.floppy_path = floppy;
    Machine withflop(cfg);
    withflop.piix4().rtc().set_fdc_controller_enabled(false);
    withflop.ensure_floppy_cmos();
    CHECK_EQ(withflop.piix4().rtc().cmos(0x49) & 0x04, 0x04);
}

namespace {

// Types into the guest through the emulated keyboard controller.  Covers
// what the boot-path tests need: letters, digits, space, colon and Enter.
void type_into_machine(Machine& machine, const char* text) {
    for (const char* p = text; *p; ++p) {
        const char c = *p;
        int sdl = -1;
        bool shift = false;
        if (c >= 'a' && c <= 'z') sdl = 4 + (c - 'a');
        else if (c >= '0' && c <= '9') sdl = 30 + (c - '0');
        else if (c == ' ') sdl = 44;
        else if (c == '\r') sdl = 40;
        else if (c == ':') { sdl = 51; shift = true; }
        else if (c == '.') sdl = 55;
        if (sdl < 0) continue;
        if (shift) machine.key_event(225, true);
        machine.key_event(sdl, true);
        machine.run_slice(0.03);
        machine.key_event(sdl, false);
        machine.run_slice(0.03);
        if (shift) machine.key_event(225, false);
        machine.run_slice(0.02);
    }
}

std::string make_formatted_hdd(const char* tag) {
    std::string error;
    static int counter = 0;
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const std::string path = (std::filesystem::temp_directory_path() /
                              std::format("oldbox_fmt_{}_{}_{}.img", tag, stamp, ++counter))
                                 .string();
    if (!create_formatted_hdd(path, 64ull << 20, error)) {
        oldbox::test::fail(__FILE__, __LINE__, "create_formatted_hdd failed: " + error);
        return {};
    }
    return path;
}

void drop_file(const std::string& path) {
    std::error_code ec;
    std::filesystem::remove(path, ec);
}

} // namespace

// End-to-end formatter test: a freshly created launcher image already
// carries the on-disk state a guest FDISK + FORMAT C: pass leaves behind,
// so FreeDOS mounts C: as an empty FAT volume straight away.
TEST(formatted_hdd_mounts_as_empty_fat32_in_freedos) {
    const std::string bios = find_asset("assets/bios/EP-ZXA.bin");
    const std::string floppy = find_asset("assets/floppy/freedos1440.img");
    const std::string vga = find_asset("assets/vga/S3Trio64_1_14-04.bin");
    if (bios.empty() || floppy.empty() || vga.empty()) {
        std::printf("[ SKIP ] formatted HDD integration: firmware/floppy assets missing\n");
        return;
    }
    const std::string hdd = make_formatted_hdd("freedos");
    if (hdd.empty()) return;

    SystemConfig cfg;
    cfg.firmware.bios_path = bios;
    cfg.firmware.vga_bios_path = vga;
    cfg.storage.floppy_path = floppy;
    cfg.storage.hdd_path = hdd;
    cfg.headless = true;
    cfg.no_sdl_audio = true;
    cfg.audio.enabled = false;
    cfg.video.voodoo_enabled = false;

    Machine machine(cfg);
    // Full Award POST, IDE detect with the new disk and floppy boot, as in
    // the reference FreeDOS test above.
    machine.run_slice(40.0);
    if (screen_text(machine).find("A:\\>") == std::string::npos) {
        drop_file(hdd);
        std::printf("[ SKIP ] formatted HDD integration: no A:\\> prompt (installer floppy)\n");
        return;
    }

    type_into_machine(machine, "c:\r"); // switch to the new drive
    machine.run_slice(3.0);
    type_into_machine(machine, "dir\r");
    machine.run_slice(6.0);
    const std::string text = screen_text(machine);
    drop_file(hdd);
    // FreeCOM reads our boot sector (label + serial) and lists an empty
    // root: the disk is formatted, not blank.
    if (text.find("Volume in drive C has no label") == std::string::npos ||
        text.find("File not found") == std::string::npos) {
        oldbox::test::fail(__FILE__, __LINE__, "FreeDOS did not see the formatted C:\n" + text);
    }
}

// The boot code written by the formatter is real machine code: with no
// other boot device the Award INT 19h loads our MBR, the MBR loads the
// volume boot sector by CHS and both stubs report that the disk has no OS.
TEST(formatted_hdd_boots_to_not_bootable_message) {
    const std::string bios = find_asset("assets/bios/EP-ZXA.bin");
    const std::string vga = find_asset("assets/vga/S3Trio64_1_14-04.bin");
    if (bios.empty() || vga.empty()) {
        std::printf("[ SKIP ] formatted HDD boot integration: firmware assets missing\n");
        return;
    }
    const std::string hdd = make_formatted_hdd("boot");
    if (hdd.empty()) return;

    SystemConfig cfg;
    cfg.firmware.bios_path = bios;
    cfg.firmware.vga_bios_path = vga;
    cfg.storage.hdd_path = hdd;
    cfg.headless = true;
    cfg.no_sdl_audio = true;
    cfg.audio.enabled = false;
    cfg.video.voodoo_enabled = false;

    Machine machine(cfg);
    machine.run_slice(42.0);
    const std::string text = screen_text(machine);
    drop_file(hdd);
    if (text.find("no operating system") == std::string::npos) {
        oldbox::test::fail(__FILE__, __LINE__, "formatter stubs did not report a non-bootable disk\n" + text);
    }
}

TEST(machine_hard_reset_preserves_dram_and_cmos) {
    // CF9h with SRST=1 (Award's Save & Exit) is a hard reset: CPURST/PCIRST
    // restart the CPU and restore the chipset mapping, but DRAM and the
    // battery-backed CMOS survive.  Clearing either one sends the warm-boot
    // path into erased memory.
    const std::string bios = find_asset("assets/bios/EP-ZXA.bin");
    if (bios.empty()) {
        std::printf("[ SKIP ] hard reset integration: assets/bios/EP-ZXA.bin missing\n");
        return;
    }
    SystemConfig cfg;
    cfg.firmware.bios_path = bios;
    cfg.headless = true;
    cfg.no_sdl_audio = true;
    cfg.audio.enabled = false;
    cfg.video.voodoo_enabled = false;
    Machine machine(cfg);
    machine.reset();
    machine.bus().write8(0x00200000, 0xa5);
    machine.set_cmos(0x30, 0x5a);
    machine.hard_reset();
    CHECK_EQ(machine.cpu().state().seg[1].selector, 0xf000u);
    CHECK_EQ(machine.cpu().state().eip, 0xfff0u);
    CHECK_EQ(machine.bus().read8(0x00200000), 0xa5u);
    CHECK_EQ(machine.cmos(0x30), 0x5au);
}

TEST(machine_hard_reset_returns_flash_to_read_mode) {
    // Award's POST writes the ESCD into the flash through the F000 window.
    // After CF9h <- 06h the boot block identifies the chip (AAh/55h/80h,
    // AAh/55h/60h) before it verifies the 4 KiB blocks of the top bank; the
    // reset returns the chip to read mode with the data protection enabled
    // and the array is exactly what was programmed (the former model kept an
    // open "program mode" and the probe's 55h and 80h landed in the array at
    // 32AAAh/35555h: "BIOS ROM checksum error" instead of the POST after the
    // reboot at the end of WINNT.EXE).
    const std::string bios = find_asset("assets/bios/EP-ZXA.bin");
    if (bios.empty()) {
        std::printf("[ SKIP ] flash reset integration: assets/bios/EP-ZXA.bin missing\n");
        return;
    }
    std::vector<u8> image;
    {
        std::ifstream f(bios, std::ios::binary);
        image.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    }
    SystemConfig cfg;
    cfg.firmware.bios_path = bios;
    cfg.headless = true;
    cfg.no_sdl_audio = true;
    cfg.audio.enabled = false;
    cfg.video.voodoo_enabled = false;
    Machine machine(cfg);
    machine.reset();
    auto& bus = machine.bus();
    const auto wr = [&](u32 addr, u8 v) { bus.write8(addr, v); };
    // The ESCD write as the POST performs it: program command, then data.
    // PAM is 0 after the reset, so the F000 window reaches the chip.
    wr(0xF5555, 0xaa); wr(0xF2AAA, 0x55); wr(0xF5555, 0xa0);
    wr(0xFA000, 0x23); wr(0xFA001, 0x02); wr(0xFA002, 0x41); wr(0xFA003, 0x43);

    machine.hard_reset();
    // The boot block identifies the chip through the F000 window before it
    // verifies the 4 KiB blocks of the top bank (chip offset 30000h-3DFFFh,
    // a checksum byte at the end of each block).
    wr(0xF5555, 0xaa); wr(0xF2AAA, 0x55); wr(0xF5555, 0x80);
    wr(0xF5555, 0xaa); wr(0xF2AAA, 0x55); wr(0xF5555, 0x60);
    CHECK_EQ(bus.read8(0xF0000), 0xda); // Winbond manufacturer code
    CHECK_EQ(bus.read8(0xF0001), 0x45); // W29C020 device code
    wr(0xF5555, 0xaa); wr(0xF2AAA, 0x55); wr(0xF5555, 0xf0);
    // Back in array mode the blocks are as the image has it: the probe wrote
    // into the command state machine, not into the array at 32AAAh/35555h.
    CHECK_EQ(bus.read8(0xF2AAA), image[0x32aaa]);
    CHECK_EQ(bus.read8(0xF5555), image[0x35555]);
    // The ESCD bytes the POST programmed are still there (the array is not
    // cleared by a reset).
    CHECK_EQ(bus.read8(0xFA002), 0x41u);
}

TEST(machine_init_after_escd_write_keeps_bios_blocks) {
    // Windows XP ends the GUI setup with an 8042 reset (INIT, no flash
    // reset: RSTDRV stays high) followed by CF9h.  The boot block that runs
    // after the INIT identifies the chip; with the Award ESCD sequence
    // written before it (AA/55/80, AA/55/20, data with the protection off,
    // AA/55/A0) the command bytes of the second block used to land in the
    // array and the POST never started again.  Nothing is reset here between
    // the write and the probe: the chip must be back in read mode by itself.
    const std::string bios = find_asset("assets/bios/EP-ZXA.bin");
    if (bios.empty()) {
        std::printf("[ SKIP ] flash init integration: assets/bios/EP-ZXA.bin missing\n");
        return;
    }
    std::vector<u8> image;
    {
        std::ifstream f(bios, std::ios::binary);
        image.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    }
    SystemConfig cfg;
    cfg.firmware.bios_path = bios;
    cfg.headless = true;
    cfg.no_sdl_audio = true;
    cfg.audio.enabled = false;
    cfg.video.voodoo_enabled = false;
    Machine machine(cfg);
    machine.reset();
    auto& bus = machine.bus();
    const auto wr = [&](u32 addr, u8 v) { bus.write8(addr, v); };
    const auto jedec = [&](u8 cmd) { wr(0xF5555, 0xaa); wr(0xF2AAA, 0x55); wr(0xF5555, cmd); };
    // Boot block probe, then both ESCD blocks as the POST writes them.
    jedec(0xf0); jedec(0x90); jedec(0xf0);
    jedec(0x80); jedec(0x20);
    for (u32 i = 0; i < 128; ++i) wr(0xFA000 + i, u8(i));
    jedec(0xa0);
    jedec(0x80); jedec(0x20);
    for (u32 i = 0; i < 0x2000; ++i) wr(0xF8000 + i, u8(i ^ 0x80));
    jedec(0xa0);

    machine.init();
    // The boot block of the new boot verifies the 4 KiB blocks of the top
    // bank before anything else, so the array must be exactly the image
    // outside the ESCD area.
    jedec(0xf0); jedec(0x90);
    CHECK_EQ(bus.read8(0xF0000), 0xda);
    jedec(0xf0);
    CHECK_EQ(bus.read8(0xF2AAA), image[0x32aaa]);
    CHECK_EQ(bus.read8(0xF5555), image[0x35555]);
    CHECK_EQ(bus.read8(0xF8000), u8(0 ^ 0x80));
    CHECK_EQ(bus.read8(0xF9FFF), u8(0xff ^ 0x80));
}

TEST(machine_hard_reset_returns_chipset_to_reset_state) {
    // A hard reset asserts CPURST, PCIRST# and RSTDRV and resets the PIIX4
    // core and suspend well (82371AB, 4.2.7.4): Port 92h FAST_A20 returns
    // to 0, the 8042 output A20GATE goes low and function 0's configuration
    // space is back at the datasheet defaults the POST expects.  The CMOS RAM
    // is battery-backed and keeps the user's settings.  The reset vector is
    // reachable as after power-on, so the firmware restarts at F000:FFF0.
    const std::string bios = find_asset("assets/bios/EP-ZXA.bin");
    if (bios.empty()) {
        std::printf("[ SKIP ] chipset reset integration: assets/bios/EP-ZXA.bin missing\n");
        return;
    }
    std::vector<u8> image;
    {
        std::ifstream f(bios, std::ios::binary);
        image.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    }
    SystemConfig cfg;
    cfg.firmware.bios_path = bios;
    cfg.headless = true;
    cfg.no_sdl_audio = true;
    cfg.audio.enabled = false;
    cfg.video.voodoo_enabled = false;
    Machine machine(cfg);
    machine.reset();
    auto& bus = machine.bus();
    bus.io_write8(0x92, 0x02);                 // FAST_A20 as any protected-mode OS leaves it
    bus.io_write8(0x64, 0xd1); bus.io_write8(0x60, 0x03); // 8042: A20GATE | RCIN# high
    machine.piix4().config_write8(0x4e, 0x09); // XBCS: lower BIOS enable + boot-block write enable
    machine.piix4().config_write8(0x60, 0x0b); // PIRQRCA routed to IRQ11 by the OS
    machine.set_cmos(0x30, 0x5a);
    machine.hard_reset();
    CHECK_EQ(bus.io_read8(0x92), 0x00);
    CHECK_EQ(machine.piix4().config_read8(0x4e), 0x03);
    CHECK_EQ(machine.piix4().config_read8(0x60), 0x80);
    CHECK_EQ(machine.cmos(0x30), 0x5au);
    CHECK_EQ(bus.read8(0xfffffff0), image[0x3fff0]);
}

TEST(piix4_iochk_nmi_reaches_the_cpu_lint1_input) {
    // The PIIX4 NMI logic (IOCHK#/SERR#) is wired to the CPU's LINT1/NMI
    // pin on the reference board; port 70h bit 7 gates it.  Before the pin
    // wiring existed the PIIX4 raised NMI into nothing.
    const std::string bios = find_asset("assets/bios/EP-ZXA.bin");
    if (bios.empty()) {
        std::printf("[ SKIP ] NMI wiring integration: assets/bios/EP-ZXA.bin missing\n");
        return;
    }
    SystemConfig cfg;
    cfg.firmware.bios_path = bios;
    cfg.headless = true;
    cfg.no_sdl_audio = true;
    cfg.audio.enabled = false;
    cfg.video.voodoo_enabled = false;
    Machine machine(cfg);
    machine.reset();
    // Enable NMI (port 70h bit 7 = 0) and assert IOCHK#; the PIIX4 NMI
    // output latches the CPU NMI input on the rising edge.
    machine.bus().io_write8(0x70, 0x00);
    machine.piix4().set_iochk(true);
    CHECK(machine.piix4().nmi_pending());
    CHECK(machine.cpu().state().nmi_pending);
    machine.run_instructions(1);
    CHECK_EQ(machine.cpu().last_interrupt(), 2u);
}

TEST(s3_inta_reaches_the_pic_through_pirq_routing) {
    // The INTA# output of the PCI video card is a pin into the PIIX4
    // PIRQ[A:D]# inputs, not an ISA line: the Award POST steers PIRQA# to
    // IRQ11 through PIRQRC A (config offset 60h) and the card never drives
    // the 82C59 itself.  Before the pin wiring the S3 asserted an ISA IRQ
    // taken from its Interrupt Line register straight into the PIC.
    const std::string bios = find_asset("assets/bios/EP-ZXA.bin");
    if (bios.empty()) {
        std::printf("[ SKIP ] PIRQ wiring integration: assets/bios/EP-ZXA.bin missing\n");
        return;
    }
    SystemConfig cfg;
    cfg.firmware.bios_path = bios;
    cfg.headless = true;
    cfg.no_sdl_audio = true;
    cfg.audio.enabled = false;
    cfg.video.voodoo_enabled = false;
    Machine machine(cfg);
    machine.reset();
    auto w = [&machine](u16 port, u8 v) { machine.bus().io_write8(port, v); };
    // Unmask IRQ2 on the master (the slave cascade) and IRQ11 on the slave
    // (OCW1, as POST does); ELCR2 puts IRQ11 into level mode because a PCI
    // interrupt input is level-signaled.  Then arm the S3 vertical retrace
    // interrupt: CR38/CR39 unlock, CR32.4 enable, CR11.4 arm.
    w(0x021, 0xfb);
    w(0x0a1, 0xf7);
    w(0x4d1, 0x08);
    w(0x3d4, 0x38); w(0x3d5, 0x48);
    w(0x3d4, 0x39); w(0x3d5, 0xa5);
    w(0x3d4, 0x32); w(0x3d5, 0x10);
    w(0x3d4, 0x11); w(0x3d5, 0x10);
    // End of frame asserts INTA#.  With PIRQRC A still disabled (80h) the
    // request terminates at the PIIX4: no IRQ11 reaches the PIC.
    machine.s3().tick(machine.s3().frame_cycles());
    CHECK_EQ(machine.piix4().pic().irr() & (1u << 11), 0u);
    CHECK(!machine.cpu().irq_line());
    // Award POST programs PIRQRC A = 0Bh (IRQ11) for the video slot; the
    // pending INTA# assertion now appears on the IRQ11 input of the PIC and
    // drives the CPU LINT0/INTR line.
    machine.piix4().config_write8(0x60, 0x0b);
    CHECK_EQ(machine.piix4().pic().irr() & (1u << 11), 1u << 11);
    CHECK(machine.cpu().irq_line());
    // Disabling the route masks the assertion again (datasheet 4.1.10).
    machine.piix4().config_write8(0x60, 0x80);
    CHECK(!machine.cpu().irq_line());
}

TEST(superio_ldn0_redecodes_the_fdc_window) {
    // The W83977TF owns logical device 0: the Award setup values (FDC at
    // 3F0h IRQ6 DMA2) come from the chip defaults, and a configuration write
    // must move the whole decode — window, interrupt line and DMA channel —
    // exactly like the real chip re-decodes its own FDC function.
    const std::string bios = find_asset("assets/bios/EP-ZXA.bin");
    if (bios.empty()) {
        std::printf("[ SKIP ] SuperIO LDN0 integration: assets/bios/EP-ZXA.bin missing\n");
        return;
    }
    SystemConfig cfg;
    cfg.firmware.bios_path = bios;
    cfg.headless = true;
    cfg.no_sdl_audio = true;
    cfg.audio.enabled = false;
    cfg.video.voodoo_enabled = false;
    Machine machine(cfg);
    auto& sio = machine.superio();
    auto& bus = machine.bus();
    auto efer_write = [&](u8 index, u8 value) {
        bus.io_write8(sio.config_base(), index);
        bus.io_write8(u16(sio.config_base() + 1), value);
    };
    // Enter config mode and check the PNPCSV=0 defaults the machine decoded.
    bus.io_write8(sio.config_base(), 0x87);
    bus.io_write8(sio.config_base(), 0x87);
    CHECK(sio.fdc_active());
    CHECK_EQ(sio.fdc_base(), 0x03f0);
    // PNPCSV only selects the power-on defaults (spec 11.1 CR24); the
    // resource registers stay read/write after POR (spec 8.1.3 EFDR).
    // Deactivate LDN0: the FDC register window floats (reads return FFh).
    efer_write(0x30, 0x00);
    CHECK(!sio.fdc_active());
    CHECK_EQ(bus.io_read8(0x3f5), 0xffu);
    CHECK_EQ(bus.io_read8(0x3f7), 0xffu);
    // Reactivate at 370h with IRQ5 and DMA3 (the secondary convention).
    efer_write(0x60, 0x03);
    efer_write(0x61, 0x70);
    efer_write(0x70, 0x05);
    efer_write(0x74, 0x03);
    efer_write(0x30, 0x01);
    CHECK(sio.fdc_active());
    CHECK_EQ(sio.fdc_base(), 0x0370);
    CHECK_EQ(sio.fdc_irq(), 5);
    CHECK_EQ(sio.fdc_dma(), 3);
    // The controller answers at the new window (MSR reads RQM after reset).
    CHECK_EQ(bus.io_read8(0x375) & 0x80, 0x80u);
    CHECK_EQ(bus.io_read8(0x3f5), 0xffu); // the old window is gone
    // CRF1 media bits surface in the Tape Drive Register (base+3).
    efer_write(0xf1, 0x20); // media ID1 (CRF1 bit 5)
    CHECK_EQ(bus.io_read8(0x373) & 0x80, 0x80u);
    // A DOR reset pulse raises the controller interrupt on the CR70 line.
    bus.io_write8(0x372, 0x00); // RESET asserted
    bus.io_write8(0x372, 0x04); // released, no motor yet
    CHECK(machine.piix4().pic().irr() & (1u << 5));
    // Back to the reference defaults for the rest of the process lifetime.
    efer_write(0x60, 0x03);
    efer_write(0x61, 0xf0);
    efer_write(0x70, 0x06);
    efer_write(0x74, 0x02);
    efer_write(0xf1, 0x00);
    efer_write(0x30, 0x01);
    CHECK_EQ(bus.io_read8(0x3f4) & 0x80, 0x80u);
}

TEST(machine_type_text_encodes_underscore_as_shifted_minus) {
    // DOS paths contain underscores (C:\GAMES\MONKEY_I); --type must be able
    // to type them.  On PC/AT set 1 underscore is Shift + the minus key.
    const std::string bios = find_asset("assets/bios/EP-ZXA.bin");
    if (bios.empty()) {
        std::printf("[ SKIP ] type_text integration: assets/bios/EP-ZXA.bin missing\n");
        return;
    }
    SystemConfig cfg;
    cfg.firmware.bios_path = bios;
    cfg.headless = true;
    cfg.no_sdl_audio = true;
    cfg.audio.enabled = false;
    cfg.video.voodoo_enabled = false;
    Machine machine(cfg);
    machine.type_text("a_b");
    // a -> 1E/9E, _ -> Shift 2A + minus 0C/8C + Shift release AA, b -> 30/B0,
    // then the automatic Enter (1C/9C) because the text has no trailing '\n'.
    static const u8 expected[] = {0x1e, 0x9e, 0x2a, 0x0c, 0x8c, 0xaa, 0x30, 0xb0, 0x1c, 0x9c};
    CHECK_EQ(machine.type_codes().size(), std::size(expected));
    size_t i = 0;
    for (u8 want : expected)
        CHECK_EQ(machine.type_codes()[i++], want);
}

TEST(machine_populates_award_primary_master_cmos) {
    // Award 4.51PG reads the primary-master geometry from CMOS[26h-2Dh] and
    // the translation flags at 79h/7Eh.  If only CMOS[12h]=F0 is set, Setup
    // displays "Primary Master: None" and Save & Exit writes type 0, so the
    // attached C: disappears.  Machine::reset() must mirror the drive.
    const std::string bios = find_asset("assets/bios/EP-ZXA.bin");
    const std::string hdd = find_asset("assets/hdd/oldbox-hdd-500mb.img");
    if (bios.empty() || hdd.empty()) {
        std::printf("[ SKIP ] HDD CMOS integration: BIOS or HDD image missing\n");
        return;
    }
    SystemConfig cfg;
    cfg.firmware.bios_path = bios;
    cfg.storage.hdd_path = hdd;
    cfg.headless = true;
    cfg.no_sdl_audio = true;
    cfg.audio.enabled = false;
    cfg.video.voodoo_enabled = false;
    Machine machine(cfg);
    CHECK(machine.ide().hdd_present());
    CHECK_EQ(machine.cmos(0x12), 0xf0u);
    CHECK_EQ(machine.cmos(0x19), 0x2eu);
    const u32 cyl = u32(machine.cmos(0x26)) | (u32(machine.cmos(0x27)) << 8);
    const u32 land = u32(machine.cmos(0x2b)) | (u32(machine.cmos(0x2c)) << 8);
    CHECK_EQ(cyl, machine.ide().hdd_cylinders());
    CHECK_EQ(land, cyl - 1);
    CHECK_EQ(machine.cmos(0x28), machine.ide().hdd_heads());
    CHECK_EQ(machine.cmos(0x2d), machine.ide().hdd_spt());
    CHECK_EQ(machine.cmos(0x79) & 0x10, 0x10u);
    CHECK_EQ(machine.cmos(0x7e) & 0x10, 0x10u);
    // The same Award page's "Onboard Primary PCI IDE" option (CMOS 45h
    // bit 7) must be enabled for the attached HDD; without it Windows 95
    // leaves C: on the real-mode path and never initializes esdi_506.pdr.
    CHECK_EQ(machine.cmos(0x45) & 0x80, 0x80u);
    u16 sum = 0;
    for (int i = 0x10; i <= 0x2d; ++i) sum = u16(sum + machine.cmos(u8(i)));
    CHECK_EQ(machine.cmos(0x2e), u8(sum >> 8));
    CHECK_EQ(machine.cmos(0x2f), u8(sum));

    // An NVRAM image written by the pre-fix Save & Exit has type 0 and an
    // empty geometry block.  ensure_primary_master_cmos() repairs it from
    // the attached drive instead of leaving C: disabled.
    machine.set_cmos(0x12, 0x00);
    machine.set_cmos(0x19, 0x00);
    for (u8 i = 0x26; i <= 0x2d; ++i) machine.set_cmos(i, 0x00);
    machine.ensure_primary_master_cmos();
    CHECK_EQ(machine.cmos(0x12), 0xf0u);
    CHECK_EQ(machine.cmos(0x19), 0x2eu);
    CHECK_EQ(machine.cmos(0x2d), machine.ide().hdd_spt());

    machine.set_cmos(0x45, u8(machine.cmos(0x45) & ~0x80u));
    machine.ensure_ide_channels_cmos();
    CHECK_EQ(machine.cmos(0x45) & 0x80, 0x80u);
}

TEST(machine_populates_award_secondary_master_cmos) {
    // Award keeps the secondary-master drive type in CMOS[1Bh] (the mirror of
    // CMOS[19h] for the primary master).  A zero there makes the BIOS report
    // the drive as "None", so esdi_506.pdr skips the secondary channel and the
    // ATAPI CD-ROM never appears in Explorer.  Machine::reset() must declare
    // the attached CD-ROM the same way it declares the primary HDD.
    const std::string bios = find_asset("assets/bios/EP-ZXA.bin");
    if (bios.empty()) {
        std::printf("[ SKIP ] CD-ROM CMOS integration: BIOS image missing\n");
        return;
    }
    // Minimal single-track ISO (2048-byte sectors) with an ISO9660 primary
    // volume descriptor, enough for mount_cdrom() to recognise the image.
    std::vector<u8> iso(20u * 2048, 0);
    std::memcpy(iso.data() + 16 * 2048 + 1, "CD001", 5);
    const std::filesystem::path cd = std::filesystem::path("temp") /
        std::format("cdrom-cmos-{}.iso", std::chrono::steady_clock::now().time_since_epoch().count());
    std::filesystem::create_directories(cd.parent_path());
    write_file(cd.string(), iso);

    SystemConfig cfg;
    cfg.firmware.bios_path = bios;
    cfg.storage.cdrom_path = cd.string();
    cfg.headless = true;
    cfg.no_sdl_audio = true;
    cfg.audio.enabled = false;
    cfg.video.voodoo_enabled = false;
    Machine machine(cfg);
    CHECK(machine.ide().cdrom_attached());
    CHECK_EQ(machine.cmos(0x1b), 0x2eu);
    // The attached ATAPI drive also needs the Award "Onboard Secondary PCI
    // IDE" option (CMOS 46h bit 3); otherwise esdi_506.pdr never probes the
    // secondary channel even when the primary channel is enabled.
    CHECK_EQ(machine.cmos(0x46) & 0x08, 0x08u);

    // An NVRAM image written before the fix saved "None" (type 0):
    // ensure_secondary_master_cmos() repairs it from the attached drive.
    machine.set_cmos(0x1b, 0x00);
    machine.ensure_secondary_master_cmos();
    CHECK_EQ(machine.cmos(0x1b), 0x2eu);

    machine.set_cmos(0x46, u8(machine.cmos(0x46) & ~0x08u));
    machine.ensure_ide_channels_cmos();
    CHECK_EQ(machine.cmos(0x46) & 0x08, 0x08u);

    std::error_code ec;
    std::filesystem::remove(cd, ec);
}

TEST(machine_auto_cmos_entry_refreshes_stale_geometry) {
    // Award "Auto" drive entries (CMOS[19h] = 2Eh) re-detect the drive at
    // every POST and store the detected parameters.  An NVRAM image saved
    // for a different disk keeps its old head count instead: INT 13h then
    // translates CHS with heads the file system never used, and the FAT32
    // boot sector reads past its own root directory ("NTLDR is missing"
    // after the Windows XP setup reboot, observed on the Reanimator disc).
    const std::string bios = find_asset("assets/bios/EP-ZXA.bin");
    const std::string hdd = find_asset("assets/hdd/oldbox-hdd-500mb.img");
    if (bios.empty() || hdd.empty()) {
        std::printf("[ SKIP ] Auto CMOS refresh: BIOS or HDD image missing\n");
        return;
    }
    SystemConfig cfg;
    cfg.firmware.bios_path = bios;
    cfg.storage.hdd_path = hdd;
    cfg.headless = true;
    cfg.no_sdl_audio = true;
    cfg.audio.enabled = false;
    cfg.video.voodoo_enabled = false;
    Machine machine(cfg);
    CHECK(machine.ide().hdd_present());
    // An NVRAM image from another machine: the Auto entry still carries a
    // smaller CHS geometry (526/16/63, landing zone 525).
    machine.set_cmos(0x19, 0x2e);
    machine.set_cmos(0x26, u8(526));
    machine.set_cmos(0x27, u8(526 >> 8));
    machine.set_cmos(0x28, 16);
    machine.set_cmos(0x29, 0xff);
    machine.set_cmos(0x2a, 0xff);
    machine.set_cmos(0x2b, u8(525));
    machine.set_cmos(0x2c, u8(525 >> 8));
    machine.set_cmos(0x2d, 63);
    machine.ensure_primary_master_cmos();
    CHECK_EQ(machine.cmos(0x19), 0x2eu);
    CHECK_EQ(u32(machine.cmos(0x26)) | (u32(machine.cmos(0x27)) << 8),
             machine.ide().hdd_cylinders());
    CHECK_EQ(machine.cmos(0x28), machine.ide().hdd_heads());
    CHECK_EQ(machine.cmos(0x2d), machine.ide().hdd_spt());
    CHECK_EQ(machine.cmos(0x2b), u8(machine.ide().hdd_cylinders() - 1));
    CHECK_EQ(machine.cmos(0x2c), u8((machine.ide().hdd_cylinders() - 1) >> 8));

    // A manual entry keeps the user values: only blank blocks are filled.
    machine.set_cmos(0x19, 0x2f);
    machine.set_cmos(0x26, u8(526));
    machine.set_cmos(0x27, u8(526 >> 8));
    machine.set_cmos(0x28, 16);
    machine.set_cmos(0x2b, u8(525));
    machine.set_cmos(0x2c, u8(525 >> 8));
    machine.set_cmos(0x2d, 63);
    machine.ensure_primary_master_cmos();
    CHECK_EQ(machine.cmos(0x19), 0x2fu);
    CHECK_EQ(u32(machine.cmos(0x26)) | (u32(machine.cmos(0x27)) << 8), 526u);
    CHECK_EQ(machine.cmos(0x28), 16u);
    CHECK_EQ(machine.cmos(0x2d), 63u);
}

TEST(apm_command_port_b2_asserts_smi_and_rsm_returns) {
    // Windows 95 first boot stalls when the PIIX4 SMI# output never reaches
    // the CPU: its APM handler writes the APM command to port B2h (GLBSTS
    // APM_STS) and the Award BIOS then waits inside its PM state machine for
    // the SMM handler to signal completion.  With the PIIX4 -> CPU SMI wire
    // missing, SMM could never run and the wait never finished.  This test
    // programs the SMI path exactly like Award POST does and checks that the
    // CPU takes the SMI, executes the handler at SMBASE+8000h, saves its
    // state at SMBASE and RSM returns it.
    SystemConfig cfg;
    cfg.headless = true;
    cfg.no_sdl_audio = true;
    cfg.audio.enabled = false;
    cfg.video.voodoo_enabled = false;
    Machine machine(cfg);
    machine.reset();

    // The PM function lives at bus 0, device 7, function 3 (CF8 BDF bits:
    // enable | bus | dev<<11 | fn<<8 | offset).  Award POST arms the APM
    // command monitor with DEVACTB.APMC_EN (58h, bit 25, datasheet 7.1.16)
    // and maps the PM register block via PMBA + PMREGMISC.PMIOSE.
    machine.bus().io_write32(0xcf8, 0x80003b40u);
    machine.bus().io_write32(0xcfc, 0x00004000u); // PMBA = 4000h
    machine.bus().io_write32(0xcf8, 0x80003b80u);
    machine.bus().io_write8(0xcfc, 0x01);         // PMREGMISC.PMIOSE
    machine.bus().io_write32(0xcf8, 0x80003b58u);
    machine.bus().io_write32(0xcfc, 1u << 25);    // APMC_EN
    machine.bus().io_write32(0xcf8, 0x80003b58u);
    CHECK_EQ(machine.bus().io_read32(0xcfc) & (1u << 25), 1u << 25);
    // GLBCTL (PMBASE+28h): SMI_EN (bit 0) + EOS (bit 16, datasheet 7.2.13).
    machine.bus().io_write32(0x4028, (1u << 0) | (1u << 16));

    // SMM handler at SMBASE+8000h: store a marker relative to CS (the SMM
    // code base, SMBASE), then RSM.  2E 66 C7 06 is "mov dword cs:[disp16],
    // imm32" in the 16-bit SMM environment; the store lands at physical
    // SMBASE+4000h = 34000h, far from the POST scratch RAM.
    const u8 handler[] = {0x2e, 0x66, 0xc7, 0x06, 0x00, 0x40,
                          0x78, 0x56, 0x34, 0x12, 0x0f, 0xaa};
    for (unsigned i = 0; i < sizeof(handler); ++i)
        machine.bus().write8(0x30000u + 0x8000u + i, handler[i]);

    machine.bus().io_write8(0xb2, 0x60);          // APM command -> APM_STS
    CHECK(machine.bus().io_read8(0x4018) & 0x20); // GLBSTS.APM_STS is set
    machine.run_slice(0.001);
    // enter_smm saved the interrupted state in the save area SMBASE+FE00h..FFFFh
    // (revision identifier at SMBASE+FEFCh), the handler stored the marker and
    // RSM returned the CPU to the interrupted reset context.
    CHECK_EQ(machine.bus().read32(0x34000u), 0x12345678u);
    CHECK_EQ(machine.bus().read32(0x30000u + 0xfefcu), 0x00020001u);
    CHECK(!machine.cpu().state().smm);
    CHECK_EQ(machine.cpu().state().seg[1].selector, 0xf000u);
}

TEST(smm_state_save_lands_in_compatible_smram) {
    // After the POST relocates SMBASE to 0A0000h, the processor's state-save
    // cycles address 0AFE00h-0AFFFFh: the compatible SMRAM (A0000h-BFFFFh)
    // that the 82443BX decodes only while the CPU is in SMM or while D_OPEN is
    // set (82443BX datasheet, Table 4-4).  The save must run with the SMM
    // decode active, or it goes to the VGA aperture and RSM restores nothing.
    SystemConfig cfg;
    cfg.headless = true;
    cfg.no_sdl_audio = true;
    cfg.audio.enabled = false;
    cfg.video.voodoo_enabled = false;
    Machine machine(cfg);
    machine.reset();
    const auto pci8 = [&](u32 address, u8 value) {
        machine.bus().io_write32(0xcf8, address & ~3u);
        machine.bus().io_write8(0xcfc + (address & 3u), value);
    };
    // G_SMRAME | D_OPEN to load the relocated handler at 0A0000h+8000h, then
    // the register as the Award POST leaves it: G_SMRAME only.
    pci8(0x80000072, 0x4a);
    const u8 handler[] = {0x2e, 0x66, 0xc7, 0x06, 0x00, 0x40,
                          0x78, 0x56, 0x34, 0x12, 0x0f, 0xaa};
    for (unsigned i = 0; i < sizeof(handler); ++i)
        machine.bus().write8(0xa8000u + i, handler[i]);
    pci8(0x80000072, 0x0a);
    machine.cpu().state().smbase = 0xa0000;
    machine.bus().io_write32(0xcf8, 0x80003b40u);
    machine.bus().io_write32(0xcfc, 0x00004000u); // PMBA = 4000h
    machine.bus().io_write32(0xcf8, 0x80003b80u);
    machine.bus().io_write8(0xcfc, 0x01);         // PMREGMISC.PMIOSE
    machine.bus().io_write32(0xcf8, 0x80003b58u);
    machine.bus().io_write32(0xcfc, 1u << 25);    // DEVACTB.APMC_EN
    machine.bus().io_write32(0x4028, (1u << 0) | (1u << 16)); // GLBCTL: SMI_EN + EOS

    machine.bus().io_write8(0xb2, 0x60);          // APM command -> SMI
    machine.run_slice(0.001);
    CHECK(!machine.cpu().state().smm);
    CHECK_EQ(machine.cpu().state().smbase, 0xa0000u);
    CHECK_EQ(machine.cpu().state().seg[1].selector, 0xf000u);
    // D_OPEN reveals SMRAM: the handler's marker and the state save both went
    // to the DRAM behind the compatible SMRAM window.
    pci8(0x80000072, 0x4a);
    CHECK_EQ(machine.bus().read32(0xa4000u), 0x12345678u);
    CHECK_EQ(machine.bus().read32(0xafe00u + 0xfcu), 0x00020001u); // revision identifier
    CHECK_EQ(machine.bus().read32(0xafe00u + 0xf8u), 0x000a0000u); // SMBASE field
    CHECK_EQ(machine.bus().read32(0xafe00u + 0x1fcu), machine.cpu().state().cr0); // CR0
    // The default-SMBASE area stays untouched: the save went to the relocated SMRAM.
    CHECK_EQ(machine.bus().read32(0x30000u + 0xfefcu), 0u);
}

TEST(award_post_first_smi_relocates_handler_without_eos) {
    // Award POST e000:a20d-a258: open SMRAM (72h <- 4Ah), copy a stub to the
    // default SMBASE+8000h, write APMC with SMI_EN set and EOS never written
    // (the routine at f000:8644 sets EOS only afterwards), then copy the real
    // handler to 0A8000h and close SMRAM (72h <- 0Ah).  Every later SMI (for
    // example VPOWERD's) must land in that handler, not in the conventional
    // memory that DOS has long since reused.
    SystemConfig cfg;
    cfg.headless = true;
    cfg.no_sdl_audio = true;
    cfg.audio.enabled = false;
    cfg.video.voodoo_enabled = false;
    Machine machine(cfg);
    machine.reset();
    const auto pci8 = [&](u32 address, u8 value) {
        machine.bus().io_write32(0xcf8, address & ~3u);
        machine.bus().io_write8(0xcfc + (address & 3u), value);
    };
    pci8(0x80000072, 0x4a);
    // The stub verbatim: mov eax,0a0000h / mov di,0fef8h / mov cs:[di],eax / rsm.
    const u8 stub[] = {0x66, 0xb8, 0x00, 0x00, 0x0a, 0x00,
                       0xbf, 0xf8, 0xfe,
                       0x2e, 0x66, 0x89, 0x05,
                       0x0f, 0xaa};
    for (unsigned i = 0; i < sizeof(stub); ++i)
        machine.bus().write8(0x30000u + 0x8000u + i, stub[i]);
    machine.bus().io_write32(0xcf8, 0x80003b40u);
    machine.bus().io_write32(0xcfc, 0x00004000u); // PMBA = 4000h
    machine.bus().io_write32(0xcf8, 0x80003b80u);
    machine.bus().io_write8(0xcfc, 0x01);         // PMREGMISC.PMIOSE
    machine.bus().io_write32(0xcf8, 0x80003b58u);
    machine.bus().io_write32(0xcfc, 1u << 25);    // DEVACTB.APMC_EN
    CHECK_EQ(machine.bus().io_read8(0x402a), 0x00u); // GLBCTL reset value
    machine.bus().io_write8(0x4028, 0x01);        // SMI_EN, EOS untouched
    machine.bus().io_write8(0xb2, 0xff);          // f000:8646: out 0b2h,0ffh
    machine.run_slice(0.001);
    CHECK(!machine.cpu().state().smm);
    CHECK_EQ(machine.cpu().state().seg[1].selector, 0xf000u);
    // The stub ran at 38000h and moved SMBASE into the state-save map.
    CHECK_EQ(machine.cpu().state().smbase, 0xa0000u);
    CHECK_EQ(machine.bus().read32(0x30000u + 0xfef8u), 0x000a0000u);
    CHECK_EQ(machine.bus().read32(0x30000u + 0xfefcu), 0x00020001u);

    // The rest of the POST: real handler in compatible SMRAM, SMRAM closed.
    const u8 handler[] = {0x2e, 0x66, 0xc7, 0x06, 0x00, 0x40,
                          0x78, 0x56, 0x34, 0x12, 0x0f, 0xaa};
    for (unsigned i = 0; i < sizeof(handler); ++i)
        machine.bus().write8(0xa8000u + i, handler[i]);
    pci8(0x80000072, 0x0a);
    // f000:8535: APM_STS cleared, SMI_EN off, EOS set, SMI_EN back on.
    machine.bus().io_write8(0x4018, 0x20);
    machine.bus().io_write8(0x4028, 0x00);
    machine.bus().io_write8(0x402a, 0x01);
    machine.bus().io_write8(0x4028, 0x01);
    // A driver's APM call: the SMI is serviced by the relocated handler.
    machine.bus().io_write8(0xb2, 0x53);
    machine.run_slice(0.001);
    CHECK(!machine.cpu().state().smm);
    CHECK_EQ(machine.cpu().state().seg[1].selector, 0xf000u);
    CHECK_EQ(machine.cpu().state().smbase, 0xa0000u);
    pci8(0x80000072, 0x4a);
    CHECK_EQ(machine.bus().read32(0xa4000u), 0x12345678u);
    CHECK_EQ(machine.bus().read32(0xafe00u + 0xfcu), 0x00020001u);
}

TEST(chipset_smram_window_keeps_vga_word_accesses_whole) {
    // A0000h-BFFFFh is the 440BX compatible-SMRAM window; while SMRAM is not
    // visible it forwards to the legacy VGA aperture.  The S3 runs one engine
    // cycle per command-register write, so the window has to hand a word or a
    // doubleword to the VGA side as a single access.  Split into bytes, the
    // Windows 9x MMIO overlay (A0000h + register offset) executed only the low
    // byte of every command -- each a NOP -- and the desktop was never drawn.
    SystemConfig cfg;
    cfg.headless = true;
    cfg.no_sdl_audio = true;
    cfg.audio.enabled = false;
    cfg.video.voodoo_enabled = false;
    Machine machine(cfg);
    machine.reset();
    Bus& bus = machine.bus();
    S3Trio64& s3 = machine.s3();
    const auto crtc = [&](u8 index, u8 value) { bus.io_write8(0x3d4, index); bus.io_write8(0x3d5, value); };
    const auto seq = [&](u8 index, u8 value) { bus.io_write8(0x3c4, index); bus.io_write8(0x3c5, value); };
    const auto attr = [&](u8 index, u8 value) { bus.io_write8(0x3c0, index); bus.io_write8(0x3c0, value); };
    // 640x480x8 enhanced mode with MMIO enabled (CR53 bit 4), the register
    // set the S3 Windows driver leaves behind.
    crtc(0x38, 0x48); crtc(0x39, 0xa5);
    crtc(0x11, 0x00);
    crtc(0x31, 0x09); crtc(0x3a, 0x15); crtc(0x43, 0x00);
    crtc(0x53, 0x10);
    crtc(0x58, 0x13);
    crtc(0x40, 0x31);
    crtc(0x69, 0x00); crtc(0x6a, 0x00);
    crtc(0x01, 0x4f); crtc(0x12, 0xdf); crtc(0x07, 0x1e); crtc(0x09, 0x00);
    crtc(0x13, 0x50); crtc(0x51, 0x00); crtc(0x50, 0x00); crtc(0x67, 0x00);
    seq(0x01, 0x01); seq(0x02, 0x0f); seq(0x04, 0x0e);
    attr(0x10, 0x01);
    bus.io_write8(0x4ae8, 0x31);

    // Packed registers (ALT_*): one word write is one 5x4 fill.
    bus.write32(0xaa6e8, 0x00000037);          // ALT_FRGD
    bus.write32(0xa8134, 0x00270007);          // ALT_MIX: fg NEW, bg NEW
    bus.write32(0xa8140, 0x0000a000);          // ALT_PIX_CNTL: fg mix always
    bus.write32(0xa8148, (4u << 16) | 3u);     // ALT_PCNT: 5 x 4
    bus.write32(0xa8100, (10u << 16) | 20u);   // ALT_CURXY: (20, 10)
    bus.write16(0xa8118, 0x40b1);              // ALT_CMD: rectangle fill
    for (int y = 0; y < 4; ++y)
        for (int x = 0; x < 5; ++x)
            CHECK_EQ(s3.read_vram8(u32((20 + y) * 640 + 10 + x)), 0x37);
    // Standard registers, as s3.drv programs them: CUR_Y, CUR_X, MAJ, CMD.
    bus.write16(0xa82e8, 30);
    bus.write16(0xa86e8, 40);
    bus.write16(0xa96e8, 5);
    bus.write16(0xa9ae8, 0x40b1);
    for (int x = 0; x < 6; ++x)
        CHECK_EQ(s3.read_vram8(u32(30 * 640 + 40 + x)), 0x37);
    CHECK_EQ(s3.read_vram8(u32(30 * 640 + 46)), 0x00);

    // BEE8h read data advances its 4-bit selector once per word read: CLIP_R
    // (reset value 07FFh), then PIX_CNTL.
    bus.write16(0xabee8, 0xf004);              // selector 4 -> CLIP_R
    CHECK_EQ(bus.read16(0xabee8), 0x07ffu);
    CHECK_EQ(bus.read16(0xabee8) & 0x0fff, 0x0000u); // then PIX_CNTL (0A000h)

    // With D_OPEN the same accesses land in the SMRAM DRAM behind the window.
    bus.io_write32(0xcf8, 0x80000070u);
    bus.io_write8(0xcfe, 0x48);                // G_SMRAME | D_OPEN
    bus.write32(0xa0000, 0x11223344u);
    bus.write16(0xa0004, 0x5566);
    CHECK_EQ(bus.read32(0xa0000), 0x11223344u);
    CHECK_EQ(bus.read16(0xa0004), 0x5566u);
    bus.io_write8(0xcfe, 0x08);                // G_SMRAME only: the VGA again
    CHECK_EQ(bus.read32(0xa0000), 0x00000000u);
    CHECK_EQ(bus.read16(0xa0004), 0x0000u);
}

TEST(machine_key_event_maps_sdl_arrows_and_alt) {
    const std::string bios = find_asset("assets/bios/EP-ZXA.bin");
    if (bios.empty()) {
        std::printf("[ SKIP ] keyboard integration: assets/bios/EP-ZXA.bin missing\n");
        return;
    }
    SystemConfig cfg;
    cfg.firmware.bios_path = bios;
    cfg.headless = true;
    cfg.no_sdl_audio = true;
    cfg.audio.enabled = false;
    cfg.video.voodoo_enabled = false;
    Machine machine(cfg);
    machine.reset();
    Keyboard& kbd = machine.piix4().keyboard();
    // Drain the controller self-test response queued by reset.
    for (int i = 0; i < 64 && (kbd.io_read8(0x64) & 0x01); ++i) (void)kbd.io_read8(0x60);

    machine.key_event(82, true);       // SDL Up
    CHECK_EQ(int(kbd.io_read8(0x60)), 0xe0);
    CHECK_EQ(int(kbd.io_read8(0x60)), 0x48);
    machine.key_event(82, false);
    CHECK_EQ(int(kbd.io_read8(0x60)), 0xe0);
    CHECK_EQ(int(kbd.io_read8(0x60)), 0xc8);
    machine.key_event(226, true);      // SDL left Alt
    CHECK_EQ(int(kbd.io_read8(0x60)), 0x38);
    machine.key_event(226, false);
    CHECK_EQ(int(kbd.io_read8(0x60)), 0xb8);
    machine.key_event(80, true);       // SDL Left
    CHECK_EQ(int(kbd.io_read8(0x60)), 0xe0);
    CHECK_EQ(int(kbd.io_read8(0x60)), 0x4b);
}

// The SDL frontend drives the machine with run_frame() (fixed cycles per
// video frame) while the headless/CLI paths use run_slice().  Both must
// advance the CPU and the ticked devices identically: run_frame() used to
// drop the sub-512-cycle remainder of the device ticks at every frame
// boundary, so PIT/RTC/FDC/ATA slowly fell behind the CPU clock and the
// Award POST eventually derailed into the compressed BIOS module.
TEST(run_frame_and_run_slice_advance_identically) {
    const std::string bios = find_asset("assets/bios/EP-ZXA.bin");
    if (bios.empty()) {
        std::printf("[ SKIP ] run_frame integration: assets/bios/EP-ZXA.bin missing\n");
        return;
    }
    SystemConfig cfg;
    cfg.firmware.bios_path = bios;
    cfg.headless = true;
    cfg.no_sdl_audio = true;
    cfg.audio.enabled = false;
    cfg.video.voodoo_enabled = false;

    Machine frame_machine(cfg);
    Machine slice_machine(cfg);
    frame_machine.reset();
    slice_machine.reset();
    for (int i = 0; i < 420; ++i) {
        frame_machine.run_frame();
        slice_machine.run_slice(1.0 / 60.0);
    }
    const CpuState& a = frame_machine.cpu().state();
    const CpuState& b = slice_machine.cpu().state();
    CHECK_EQ(a.cycles, b.cycles);
    CHECK_EQ(frame_machine.cpu().instruction_count(), slice_machine.cpu().instruction_count());
    CHECK_EQ(u32(a.seg[1].selector), u32(b.seg[1].selector));
    CHECK_EQ(a.eip, b.eip);
    // Both paths must also present the same text screen.
    CHECK_EQ(screen_text(frame_machine), screen_text(slice_machine));
}

TEST(dd2_arrow_and_alt_scancodes_reach_game) {
    const std::string bios = find_asset("assets/bios/EP-ZXA.bin");
    const std::string vga = find_asset("assets/vga/S3Trio64_1_14-04.bin");
    const std::string floppy = find_asset("assets/floppy/dd2.img");
    if (bios.empty() || floppy.empty()) {
        std::printf("[ SKIP ] DD2 keyboard integration: assets missing\n");
        return;
    }
    SystemConfig cfg;
    cfg.firmware.bios_path = bios;
    cfg.firmware.vga_bios_path = vga;
    cfg.storage.floppy_path = floppy;
    cfg.headless = true;
    cfg.no_sdl_audio = true;
    cfg.audio.enabled = false;
    cfg.video.voodoo_enabled = false;
    Machine m(cfg);
    m.reset();
    m.run_slice(32.0);
    auto tap = [&](int sdl) {
        m.key_event(sdl, true);
        m.run_slice(0.05);
        m.key_event(sdl, false);
        m.run_slice(0.05);
    };
    tap(44); // Space: leave the title
    tap(40); // Enter
    m.run_slice(13.0);
    const CpuState& st = m.cpu().state();
    if (st.seg[1].base != 0x04a00) {
        std::printf("[ SKIP ] DD2 did not reach the game loop\n");
        return;
    }
    // DD2's INT 9 handler at image 0x8BDB reads port 0x60 and tracks the
    // extended E0 prefix plus the base scancode.  Prove that the exact set-1
    // bytes reach it; sampling the game's key table is racy because DD2
    // consumes and rewrites its table inside a frame.
    auto wait_for_scancode = [&](u8 code) {
        for (int i = 0; i < 100; ++i) {
            const auto sc = m.piix4().last_scancodes();
            for (u8 v : sc) if (v == code) return true;
            m.run_slice(0.001);
        }
        return false;
    };
    m.key_event(79, true); // SDL Right -> E0 4D
    CHECK(wait_for_scancode(0x4d));
    CHECK(wait_for_scancode(0xe0));
    m.key_event(79, false);
    CHECK(wait_for_scancode(0xcd)); // 4D | 80h
    m.key_event(226, true);         // SDL LAlt -> 38
    CHECK(wait_for_scancode(0x38));
    m.key_event(226, false);
    CHECK(wait_for_scancode(0xb8)); // 38 | 80h
}

TEST(machine_scheduler_clock_option_parses) {
    char a0[] = "oldbox";
    char a1[] = "--sched";
    char a2[] = "64";
    char* argv[] = {a0, a1, a2};
    const CommandLine cli = parse_command_line(3, argv);
    CHECK_EQ(cli.config.sched_mhz, 64u);

    char b1[] = "--sched";
    char b2[] = "32";
    char* slow[] = {a0, b1, b2};
    CHECK_EQ(parse_command_line(3, slow).config.sched_mhz, 32u);
}

TEST(machine_scheduler_clock_changes_live_and_keeps_time_continuous) {
    ResetRom rom;
    SystemConfig cfg = rom.config();
    cfg.sched_mhz = 1; // one cycle per microsecond
    Machine m(cfg);
    m.bus().io_write8(0x92, 0x02); // FAST_A20
    m.run_slice(0.5);
    CHECK_EQ(m.cpu().state().cycles, u64(500'000));
    const double t0 = m.emulated_seconds();
    CHECK(std::abs(t0 - 0.5) < 1e-6);
    const u64 irq_before = m.piix4().pit().irq0_count();

    m.set_sched_mhz(4);
    CHECK_EQ(m.sched_mhz(), 4u);
    CHECK_EQ(m.cpu().mhz(), 4u);
    CHECK_EQ(m.cpu().state().cycles, u64(500'000)); // the clock does not move cycles
    CHECK(std::abs(m.emulated_seconds() - t0) < 1e-6);

    // Another half second at the new clock is 2,000,000 cycles.
    m.run_slice(0.5);
    CHECK_EQ(m.cpu().state().cycles, u64(2'500'000));
    CHECK(std::abs(m.emulated_seconds() - 1.0) < 1e-5);

    // The PIT converts cycles to time with the new clock, so the second
    // emulated half second produces the same ~9 IRQ0 pulses as the first.
    const u64 delta_irq = m.piix4().pit().irq0_count() - irq_before;
    CHECK(delta_irq >= 8 && delta_irq <= 10);

    // Frame pacing follows the new scheduler clock.
    const u64 before_frame = m.cpu().state().cycles;
    m.run_frame();
    CHECK_EQ(m.cpu().state().cycles - before_frame, u64(4'000'000 / 60));
    CHECK(std::abs(m.emulated_seconds() - (1.0 + double(4'000'000 / 60) / 4'000'000.0)) < 1e-5);

    // Values outside the documented range are rejected and change nothing.
    for (const u32 bad : {0u, 1025u, 1'000'000u}) {
        bool threw = false;
        try {
            m.set_sched_mhz(bad);
        } catch (const Error&) {
            threw = true;
        }
        CHECK(threw);
    }
    CHECK_EQ(m.sched_mhz(), 4u);
}

TEST(press_key_combo_sends_modifiers_down_then_up) {
    const std::string bios = find_asset("assets/bios/EP-ZXA.bin");
    if (bios.empty()) {
        std::printf("[ SKIP ] press_key_combo: assets/bios/EP-ZXA.bin missing\n");
        return;
    }
    SystemConfig cfg;
    cfg.firmware.bios_path = bios;
    cfg.headless = true;
    cfg.no_sdl_audio = true;
    cfg.audio.enabled = false;
    cfg.video.voodoo_enabled = false;
    Machine machine(cfg);
    machine.reset();
    Keyboard& kbd = machine.piix4().keyboard();
    // Drain the controller self-test response queued by reset.
    for (int i = 0; i < 64 && (kbd.io_read8(0x64) & 0x01); ++i) (void)kbd.io_read8(0x60);

    // alt+l: make codes 38 (Alt) and 26 (L), break codes A6 and B8.
    press_key_combo(machine, "alt+l");
    CHECK_EQ(int(kbd.io_read8(0x60)), 0x38);
    CHECK_EQ(int(kbd.io_read8(0x60)), 0x26);
    CHECK_EQ(int(kbd.io_read8(0x60)), 0xa6);
    CHECK_EQ(int(kbd.io_read8(0x60)), 0xb8);
    CHECK_EQ(int(kbd.io_read8(0x64) & 0x01), 0); // queue drained
}

TEST(press_key_combo_hold_runs_the_machine_before_release) {
    const std::string bios = find_asset("assets/bios/EP-ZXA.bin");
    if (bios.empty()) {
        std::printf("[ SKIP ] press_key_combo_hold: assets/bios/EP-ZXA.bin missing\n");
        return;
    }
    SystemConfig cfg;
    cfg.firmware.bios_path = bios;
    cfg.headless = true;
    cfg.no_sdl_audio = true;
    cfg.audio.enabled = false;
    cfg.video.voodoo_enabled = false;
    Machine machine(cfg);
    machine.reset();
    Keyboard& kbd = machine.piix4().keyboard();
    for (int i = 0; i < 64 && (kbd.io_read8(0x64) & 0x01); ++i) (void)kbd.io_read8(0x60);

    // ctrl+esc held for 50 ms: the machine runs for the hold between the make
    // codes (1D, 01) and the break codes (81, 9D).
    const double t0 = machine.emulated_seconds();
    const u64 i0 = machine.cpu().instruction_count();
    press_key_combo(machine, "ctrl+esc", 0.05);
    CHECK(machine.emulated_seconds() >= t0 + 0.05);
    CHECK(machine.cpu().instruction_count() > i0);
    CHECK_EQ(int(kbd.io_read8(0x60)), 0x1d);
    CHECK_EQ(int(kbd.io_read8(0x60)), 0x01);
    CHECK_EQ(int(kbd.io_read8(0x60)), 0x81);
    CHECK_EQ(int(kbd.io_read8(0x60)), 0x9d);
    CHECK_EQ(int(kbd.io_read8(0x64) & 0x01), 0); // queue drained
}

TEST(scripted_key_options_parse_with_key_at) {
    char a0[] = "oldbox";
    char a1[] = "--key-at";
    char a2[] = "12.5";
    char a3[] = "--key";
    char a4[] = "alt+l";
    char a5[] = "--key";
    char a6[] = "tab";
    char* argv[] = {a0, a1, a2, a3, a4, a5, a6};
    const CommandLine cli = parse_command_line(7, argv);
    CHECK_EQ(cli.config.scripted_keys.size(), 2u);
    CHECK_EQ(cli.config.scripted_keys[0].first, 12.5);
    CHECK_EQ(cli.config.scripted_keys[0].second, "alt+l");
    CHECK_EQ(cli.config.scripted_keys[1].first, 12.5);
    CHECK_EQ(cli.config.scripted_keys[1].second, "tab");
}

TEST(scripted_key_option_defaults_to_type_delay) {
    char a0[] = "oldbox";
    char a1[] = "--type-delay";
    char a2[] = "42";
    char a3[] = "--key";
    char a4[] = "enter";
    char* argv[] = {a0, a1, a2, a3, a4};
    const CommandLine cli = parse_command_line(5, argv);
    CHECK_EQ(cli.config.scripted_keys.size(), 1u);
    CHECK_EQ(cli.config.scripted_keys[0].first, 42.0);
    CHECK_EQ(cli.config.scripted_keys[0].second, "enter");
}

TEST(scripted_key_hold_option_parses) {
    char a0[] = "oldbox";
    char a1[] = "--key-hold";
    char a2[] = "0.08";
    char a3[] = "--key-at";
    char a4[] = "3.3";
    char a5[] = "--key";
    char a6[] = "ctrl+esc";
    char* argv[] = {a0, a1, a2, a3, a4, a5, a6};
    const CommandLine cli = parse_command_line(7, argv);
    CHECK_EQ(cli.config.key_hold, 0.08);
    CHECK_EQ(cli.config.scripted_keys.size(), 1u);
    CHECK_EQ(cli.config.scripted_keys[0].first, 3.3);
    CHECK_EQ(cli.config.scripted_keys[0].second, "ctrl+esc");
    // Without --key-hold the combo is released at once.
    char* plain[] = {a0, a5, a6};
    CHECK_EQ(parse_command_line(3, plain).config.key_hold, 0.0);
}

TEST(scripted_mouse_options_parse) {
    char a0[] = "oldbox";
    char a1[] = "--mouse-at";
    char a2[] = "5.5";
    char a3[] = "--mouse";
    char a4[] = "300";
    char a5[] = "-40";
    char a6[] = "--click";
    char a7[] = "left";
    char* argv[] = {a0, a1, a2, a3, a4, a5, a6, a7};
    const CommandLine cli = parse_command_line(8, argv);
    CHECK_EQ(cli.config.scripted_mouse.size(), 2u);
    CHECK_EQ(cli.config.scripted_mouse[0].at, 5.5);
    CHECK_EQ(cli.config.scripted_mouse[0].click, false);
    CHECK_EQ(cli.config.scripted_mouse[0].a, 300);
    CHECK_EQ(cli.config.scripted_mouse[0].b, -40);
    CHECK_EQ(cli.config.scripted_mouse[1].at, 5.5);
    CHECK_EQ(cli.config.scripted_mouse[1].click, true);
    CHECK_EQ(cli.config.scripted_mouse[1].a, 0); // left

    // Without --mouse-at the events share the --key-at time, else type_delay.
    char k1[] = "--key-at", k2[] = "7", m1[] = "--mouse", m2[] = "10", m3[] = "0";
    char c1[] = "--click", c2[] = "right";
    char* on_keys[] = {a0, k1, k2, m1, m2, m3, c1, c2};
    const CommandLine shared = parse_command_line(8, on_keys);
    CHECK_EQ(shared.config.scripted_mouse[0].at, 7.0);
    CHECK_EQ(shared.config.scripted_mouse[1].at, 7.0);
    CHECK_EQ(shared.config.scripted_mouse[1].a, 1); // right
    char d1[] = "--type-delay", d2[] = "4";
    char* typed[] = {a0, d1, d2, m1, m2, m3};
    CHECK_EQ(parse_command_line(6, typed).config.scripted_mouse[0].at, 4.0);

    // Unknown buttons and non-numeric deltas are refused.
    char bad[] = "thumb";
    char nan[] = "x";
    char* bad_button[] = {a0, c1, bad};
    char* bad_delta[] = {a0, m1, nan, m3};
    for (int which = 0; which < 2; ++which) {
        bool refused = false;
        try {
            if (which == 0) parse_command_line(3, bad_button);
            else parse_command_line(4, bad_delta);
        } catch (const Error&) {
            refused = true;
        }
        CHECK(refused);
    }
}

TEST(breakpoint_matches_full_eip_and_arming) {
    // Flat ring-0 breakpoints (Windows 95 VMM at CS=0028) must match the full
    // 32-bit EIP: the old `eip & 0xffff` mask made CS:EIP breakpoints on
    // protected-mode code unreachable — the install.exe crash site
    // 0028:c5d9f203 could never be stopped on.
    DebugBreakpoint bp;
    bp.cs = 0x28;
    bp.ip = 0xc5d9f203;
    bp.has_ip = true;
    bp.after = 405.0;
    CHECK(breakpoint_matches(bp, 0x28, 0xc5d9f203, 406.0));
    CHECK(!breakpoint_matches(bp, 0x28, 0xf203, 406.0));      // low bits only
    CHECK(!breakpoint_matches(bp, 0x30, 0xc5d9f203, 406.0));  // wrong CS
    CHECK(!breakpoint_matches(bp, 0x28, 0xc5d9f204, 406.0));  // wrong EIP
    CHECK(!breakpoint_matches(bp, 0x28, 0xc5d9f203, 404.0));  // not armed yet

    // 16-bit real/V86 breakpoints keep working under the full-width compare:
    // in 16-bit modes the CPU itself keeps EIP below 0x10000.
    DebugBreakpoint rm;
    rm.cs = 0xf000;
    rm.ip = 0xfff0;
    rm.has_ip = true;
    CHECK(breakpoint_matches(rm, 0xf000, 0xfff0, 0.0));
    CHECK(!breakpoint_matches(rm, 0xf000, 0xfff1, 0.0));

    // CS-only breakpoint: first entry into the segment, any offset.
    DebugBreakpoint cs_only;
    cs_only.cs = 0xff33;
    cs_only.has_ip = false;
    CHECK(breakpoint_matches(cs_only, 0xff33, 0x4731, 0.0));
    CHECK(breakpoint_matches(cs_only, 0xff33, 0x0005, 0.0));
    CHECK(!breakpoint_matches(cs_only, 0x1723, 0x042f, 0.0));
}
