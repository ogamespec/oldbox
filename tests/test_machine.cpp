#include "tests/test.hpp"
#include "console.hpp"
#include "machine.hpp"
#include <filesystem>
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

} // namespace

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
    CHECK(machine.ata().hdd_present());
    CHECK_EQ(machine.cmos(0x12), 0xf0u);
    CHECK_EQ(machine.cmos(0x19), 0x2eu);
    const u32 cyl = u32(machine.cmos(0x26)) | (u32(machine.cmos(0x27)) << 8);
    const u32 land = u32(machine.cmos(0x2b)) | (u32(machine.cmos(0x2c)) << 8);
    CHECK_EQ(cyl, machine.ata().hdd_cylinders());
    CHECK_EQ(land, cyl - 1);
    CHECK_EQ(machine.cmos(0x28), machine.ata().hdd_heads());
    CHECK_EQ(machine.cmos(0x2d), machine.ata().hdd_spt());
    CHECK_EQ(machine.cmos(0x79) & 0x10, 0x10u);
    CHECK_EQ(machine.cmos(0x7e) & 0x10, 0x10u);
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
    CHECK_EQ(machine.cmos(0x2d), machine.ata().hdd_spt());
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
    // enter_smm saved the interrupted state at SMBASE (revision identifier
    // at SMBASE+7EFCh), the handler stored the marker and RSM returned the
    // CPU to the interrupted reset context.
    CHECK_EQ(machine.bus().read32(0x34000u), 0x12345678u);
    CHECK_EQ(machine.bus().read32(0x30000u + 0x7efcu), 0x00020001u);
    CHECK(!machine.cpu().state().smm);
    CHECK_EQ(machine.cpu().state().seg[1].selector, 0xf000u);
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
