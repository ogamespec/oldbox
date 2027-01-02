// ISA Plug and Play interface of the AWE64 card (specs/PNP-ISA-v1.0a.pdf):
// initiation key, serial isolation, resource data and logical-device
// configuration.  The protocol sequences follow the specification text; the
// serial-identifier checksum example comes from appendix B.2.
#include "awe64.hpp"
#include "config.hpp"
#include "piix_dma.hpp"
#include "piix4.hpp"
#include "tests/test.hpp"

#include <array>
#include <string>
#include <vector>

using namespace oldbox;

namespace {

struct PnpRig {
    Bus bus{1u << 20};
    Dma dma{bus};
    AudioConfig cfg;
    Awe64 card{bus, dma, cfg, 233, [](int, bool) {}};

    PnpRig() {
        // The board wires the fixed auto-configuration ports to the card
        // (machine.cpp); the READ_DATA port is placed by SET_RD_DATA.
        bus.map_io(0x279, 1, &card, "ISA PnP ADDRESS");
        bus.map_io(0xa79, 1, &card, "ISA PnP WRITE_DATA");
    }

    // Drives the two fixed auto-configuration ports (spec table 1).
    void address(u8 v) { bus.io_write8(0x279, v); }
    void write_data(u8 v) { bus.io_write8(0xa79, v); }
    u8 read_data() { return bus.io_read8(card.pnp_read_port()); }
};

// The 32-byte initiation key of appendix B.1; identical to the sequence the
// reference Award BIOS writes during POST (traced at e000:746eh).
constexpr std::array<u8, 32> kInitKey = {
    0x6a, 0xb5, 0xda, 0xed, 0xf6, 0xfb, 0x7d, 0xbe, 0xdf, 0x6f, 0x37, 0x1b,
    0x0d, 0x86, 0xc3, 0x61, 0xb0, 0x58, 0x2c, 0x16, 0x8b, 0x45, 0xa2, 0xd1,
    0xe8, 0x74, 0x3a, 0x9d, 0xce, 0xe7, 0x73, 0x39};

void send_init_key(PnpRig& rig) {
    // Two 00h writes reset the key LFSR deterministically, then the key.
    rig.address(0x00);
    rig.address(0x00);
    for (u8 b : kInitKey) rig.address(b);
}

// One isolation round: WAKE[0], SET_RD_DATA (unless already placed) and 72
// pairs of reads of the Serial Isolation register.  A pair is a "1" bit when
// both 0x55 and 0xAA are read back (section 3.3.2).
std::vector<u8> isolate(PnpRig& rig, bool place_read_port = true) {
    rig.address(0x03);  // WAKE[CSN] = 0
    rig.write_data(0x00);
    if (place_read_port) {
        rig.address(0x00);  // Set RD_DATA Port
        rig.write_data(0x82);
    }
    std::vector<u8> bits;
    for (u32 pair = 0; pair < 72; ++pair) {
        rig.address(0x01);  // Serial Isolation register
        const u8 first = rig.read_data();
        const u8 second = rig.read_data();
        bits.push_back(first == 0x55 && second == 0xaa ? 1 : 0);
    }
    return bits;
}

// Full discovery of the single card; leaves it in the Config state.
void discover(PnpRig& rig) {
    send_init_key(rig);
    (void)isolate(rig);
    rig.address(0x06);  // Set CSN = 1: the winning card enters Config
    rig.write_data(0x01);
}

std::vector<u8> bits_to_bytes(const std::vector<u8>& bits) {
    // Shift order is bit0 first (section 3.3, figure 5).
    std::vector<u8> bytes((bits.size() + 7) / 8, 0);
    for (u32 i = 0; i < bits.size(); ++i) {
        if (bits[i]) bytes[i / 8] = u8(bytes[i / 8] | (1 << (i % 8)));
    }
    return bytes;
}

// LFSR checksum of appendix B.2 over the 64 identifier data bits.
u8 checksum_lfsr(const std::vector<u8>& id8) {
    u8 lfsr = 0x6a;
    for (u32 bit = 0; bit < 64; ++bit) {
        const u8 data = u8((id8[bit / 8] >> (bit % 8)) & 1);
        lfsr = u8((lfsr >> 1) | ((((lfsr >> 1) ^ lfsr) & 1) ^ data) << 7);
    }
    return lfsr;
}

// A minimal bus device for the port-owner restore test.
class StubDevice : public IoDevice {
public:
    u8 io_read8(u16) override { return value; }
    void io_write8(u16, u8 v) override { value = v; }
    u8 value = 0;
};

} // namespace

TEST(isapnp_relocation_restores_displaced_port_owners) {
    // A transiently programmed I/O base (half-updated pair during BIOS
    // reconfiguration) briefly decodes ports owned by another device; the
    // owner must come back when the card's decode moves on.
    PnpRig rig;
    StubDevice pic_like;
    StubDevice other;
    rig.bus.map_io(0x20, 2, &pic_like, "PIC master");
    rig.bus.map_io(0x70, 2, &other, "CMOS");

    // LD0 IO0 <- 0020h: the card decodes 0x20-0x2F over the PIC owner.
    discover(rig);
    rig.address(0x07);
    rig.write_data(0x00);
    rig.address(0x60);
    rig.write_data(0x00);
    rig.address(0x61);
    rig.write_data(0x20);
    rig.bus.io_write8(0x20, 0x77);
    CHECK_EQ(pic_like.value, 0);  // the card swallowed the write, not the stub

    // Moving the window back must put the displaced owner back on 0x20.
    rig.address(0x60);
    rig.write_data(0x02);
    rig.address(0x61);
    rig.write_data(0x40);
    rig.bus.io_write8(0x20, 0x55);
    CHECK_EQ(pic_like.value, 0x55);
    CHECK_EQ(rig.bus.io_read8(0x21), 0x55);
    // Unrelated mappings are untouched.
    rig.bus.io_write8(0x70, 0x99);
    CHECK_EQ(other.value, 0x99);
}

TEST(isapnp_checksum_matches_appendix_b_example) {
    // The spec example card: vendor "PXQ" (bytes 43 11), product 0443,
    // serial 04000100; after 64 pairs the LFSR holds 0x18.
    const std::vector<u8> id8{0x43, 0x11, 0x43, 0x04, 0x00, 0x01, 0x00, 0x04};
    CHECK_EQ(checksum_lfsr(id8), 0x18);
}

TEST(isapnp_wait_for_key_ignores_configuration_commands) {
    PnpRig rig;
    // Before the key the card listens to nothing: SET_RD_DATA must not place
    // a READ_DATA port and WAKE[0] must not start isolation.
    rig.address(0x03);
    rig.write_data(0x00);
    rig.address(0x00);
    rig.write_data(0x82);
    CHECK_EQ(rig.card.pnp_read_port(), 0);
    // Without a placed read port the bus floats high.
    rig.address(0x05);
    rig.write_data(0x00);
    CHECK_EQ(rig.card.pnp_read_port(), 0);
}

TEST(isapnp_broken_key_resets_lfsr) {
    PnpRig rig;
    rig.address(0x00);
    rig.address(0x00);
    for (u32 i = 0; i < 5; ++i) rig.address(kInitKey[i]);
    // One wrong byte restarts the key decoder (appendix B.1).
    rig.address(u8(kInitKey[5] ^ 0xff));
    for (u8 b : kInitKey) rig.address(b);
    // The card still reached Sleep: WAKE[0] + SET_RD_DATA are accepted and
    // isolation delivers the identifier.
    const std::vector<u8> bits = isolate(rig);
    CHECK(bits != std::vector<u8>(72, 0));
}

TEST(isapnp_sleep_rejects_set_csn_until_configured) {
    PnpRig rig;
    send_init_key(rig);
    // Set CSN is a Config-state command (figure 8); in Sleep it is ignored.
    rig.address(0x06);
    rig.write_data(0x05);
    rig.address(0x03);
    rig.write_data(0x05);  // WAKE[5]: no card owns CSN 5
    // The card stayed in Sleep: reads through any address float high (the
    // READ_DATA port was never placed because isolation never ran).
    rig.address(0x05);
    rig.write_data(0x00);
    CHECK_EQ(rig.card.pnp_read_port(), 0);
}

TEST(isapnp_isolation_delivers_ctl009d_identifier) {
    PnpRig rig;
    send_init_key(rig);
    const std::vector<u8> id = bits_to_bytes(isolate(rig));
    CHECK_EQ(id.size(), 9u);
    // Vendor "CTL" high byte first (table 2), product 009D little-endian.
    CHECK_EQ(id[0], 0x0e);
    CHECK_EQ(id[1], 0x8c);
    CHECK_EQ(id[2], 0x9d);
    CHECK_EQ(id[3], 0x00);
    // Serial number 12345678h little-endian.
    CHECK_EQ(id[4], 0x78);
    CHECK_EQ(id[5], 0x56);
    CHECK_EQ(id[6], 0x34);
    CHECK_EQ(id[7], 0x12);
    // The transmitted checksum must equal the LFSR computed by software.
    CHECK_EQ(id[8], checksum_lfsr({id[0], id[1], id[2], id[3], id[4], id[5], id[6], id[7]}));
}

TEST(isapnp_isolation_reads_follow_55_aa_pattern) {
    PnpRig rig;
    send_init_key(rig);
    // Identifier byte 0 = 0x0e: bit0 clear, bit1 set.
    rig.address(0x03);
    rig.write_data(0x00);
    rig.address(0x00);
    rig.write_data(0x82);
    rig.address(0x01);
    CHECK_EQ(rig.read_data(), 0xff);  // bit0 pair, first read
    CHECK_EQ(rig.read_data(), 0xff);  // bit0 pair, second read
    CHECK_EQ(rig.read_data(), 0x55);  // bit1 pair, first read
    CHECK_EQ(rig.read_data(), 0xaa);  // bit1 pair, second read
}

TEST(isapnp_isolation_repeats_after_wake) {
    PnpRig rig;
    send_init_key(rig);
    const std::vector<u8> first = isolate(rig);
    const std::vector<u8> second = isolate(rig);
    CHECK(first == second);  // WAKE resets the shift registers
    // Reads past the 72 pairs float high.
    rig.address(0x01);
    CHECK_EQ(rig.read_data(), 0xff);
}

TEST(isapnp_resource_data_layout) {
    PnpRig rig;
    discover(rig);

    std::vector<u8> data;
    bool end_seen = false;
    for (u32 guard = 0; guard < 4096; ++guard) {
        rig.address(0x05);  // Status
        if (!(rig.read_data() & 0x01)) continue;  // should not happen mid-structure
        rig.address(0x04);  // Resource Data
        data.push_back(rig.read_data());
        if (data.size() >= 2 && data[data.size() - 2] == 0x79) {
            end_seen = true;  // END tag tag byte and its checksum are both in
            break;
        }
    }
    CHECK(end_seen);
    // The byte-serial device wraps: after the END tag data comes again, so
    // a verification re-read sees the same structure.
    rig.address(0x04);
    CHECK_EQ(rig.read_data(), 0x0e);  // identifier byte 0 again
    rig.address(0x05);
    CHECK_EQ(rig.read_data() & 0x01, 0x01);  // more wrapped bytes are ready
    CHECK(data.size() >= 6);
    // The card entered Config from Isolation, so resource data starts right
    // after the consumed identifier (section 4.5): version tag first.
    CHECK_EQ(data[0], 0x0a);
    CHECK_EQ(data[1], 0x10);
    CHECK_EQ(data[2], 0x00);
    // Identifier string: large tag 0x82 followed by "Creative AWE64 Gold".
    CHECK_EQ(data[3], 0x82);
    const std::string name(reinterpret_cast<const char*>(&data[6]), data[4]);
    CHECK_EQ(name, std::string("Creative AWE64 Gold"));

    // Collect the logical device IDs in resource order.
    std::vector<std::array<u8, 5>> ld_ids;
    bool end_tag = false;
    u32 sum = 0;
    for (u32 i = 0; i < data.size(); ++i) {
        sum += data[i];
        const u8 tag = data[i];
        if ((tag & 0x80) == 0 && ((tag >> 3) & 0x0f) == 0x02 && (tag & 7) == 5) {
            for (u32 k = 1; k <= 5; ++k) sum += data[i + k];
            ld_ids.push_back({data[i + 1], data[i + 2], data[i + 3], data[i + 4], data[i + 5]});
            i += 5;
        } else if (tag == 0x79) {
            end_tag = true;
            sum += data[i + 1];  // the END tag checksum byte
            break;
        }
    }
    CHECK(end_tag);
    // CTL0044 audio, CTL0023 wavetable, CTL0051 3D, CTL7002 game port: the
    // SBAWE64G.INF logical-device set, all booting active.  Collected ID
    // bytes are {bits[7:0], bits[15:8], product bits[7:0], bits[15:8],
    // flags}.
    CHECK_EQ(ld_ids.size(), 4u);
    CHECK_EQ(ld_ids[0][0], 0x8c);
    CHECK_EQ(ld_ids[0][2], 0x44);
    CHECK_EQ(ld_ids[1][2], 0x23);
    CHECK_EQ(ld_ids[2][2], 0x51);
    CHECK_EQ(ld_ids[3][2], 0x02);
    CHECK_EQ(ld_ids[3][3], 0x70);
    for (const auto& id : ld_ids) CHECK_EQ(id[4], 0x00);
    // END tag checksum: the byte sum of the resource data, tag byte
    // included, must be zero (section 6.2.2.11).
    CHECK_EQ(u8(sum), 0x00);
}

TEST(isapnp_audio_ld0_defaults_and_relocation) {
    PnpRig rig;
    discover(rig);

    // Power-up: LD0 active at the default resources.
    rig.address(0x07);
    rig.write_data(0x00);  // select LD0
    rig.address(0x30);
    CHECK_EQ(rig.read_data(), 0x01);
    rig.address(0x60);
    CHECK_EQ(rig.read_data(), 0x02);  // IO0 = 0220h
    rig.address(0x61);
    CHECK_EQ(rig.read_data(), 0x20);
    rig.address(0x62);
    CHECK_EQ(rig.read_data(), 0x03);  // IO1 = 0330h
    rig.address(0x70);
    CHECK_EQ(rig.read_data(), 0x05);  // IRQ 5
    rig.address(0x74);
    CHECK_EQ(rig.read_data(), 0x01);  // DMA 1
    rig.address(0x75);
    CHECK_EQ(rig.read_data(), 0x05);  // DMA 5

    // The DSP answers at the default base.
    rig.bus.io_write8(0x226, 1);
    rig.bus.io_write8(0x226, 0);
    CHECK_EQ(rig.bus.io_read8(0x22a), 0xaa);

    // Relocate the audio LD to 240h/300h, IRQ 7, DMA 0/6 and deactivate it.
    rig.address(0x60);
    rig.write_data(0x02);
    rig.address(0x61);
    rig.write_data(0x40);
    rig.address(0x62);
    rig.write_data(0x03);
    rig.address(0x63);
    rig.write_data(0x00);
    rig.address(0x70);
    rig.write_data(0x07);
    rig.address(0x74);
    rig.write_data(0x00);
    rig.address(0x75);
    rig.write_data(0x06);
    rig.address(0x30);
    rig.write_data(0x00);  // deactivate

    // The old windows are gone; the DSP no longer answers at 220h or 240h.
    rig.bus.io_write8(0x226, 1);
    rig.bus.io_write8(0x226, 0);
    CHECK_EQ(rig.bus.io_read8(0x22a), 0xff);
    rig.bus.io_write8(0x246, 1);
    rig.bus.io_write8(0x246, 0);
    CHECK_EQ(rig.bus.io_read8(0x24a), 0xff);

    // Reactivate: the card decodes the new resources, and the CT1745
    // interrupt/DMA view follows the new wiring.
    rig.address(0x30);
    rig.write_data(0x01);
    rig.bus.io_write8(0x246, 1);
    rig.bus.io_write8(0x246, 0);
    CHECK_EQ(rig.bus.io_read8(0x24a), 0xaa);
    rig.bus.io_write8(0x244, 0x80);
    CHECK_EQ(rig.bus.io_read8(0x245), 0x04);  // IRQ 7 view
    rig.bus.io_write8(0x244, 0x81);
    CHECK_EQ(rig.bus.io_read8(0x245), 0x41);  // DMA 0 + DMA 6
}

TEST(isapnp_emu_ld1_relocation) {
    PnpRig rig;
    discover(rig);

    // LD1 (EMU8000) decodes three four-port windows at 620h/A20h/E20h out
    // of power-up.  Byte reads float high (EMU8000 guide); the pointer
    // register answers as a word at E20h+2.
    CHECK_EQ(rig.bus.io_read8(0x620), 0xff);
    const u16 pointer_before = rig.bus.io_read16(0xe22);

    // Relocate all three windows: 640h/A60h/E60h.
    rig.address(0x07);
    rig.write_data(0x01);  // select LD1
    rig.address(0x60);
    rig.write_data(0x06);
    rig.address(0x61);
    rig.write_data(0x40);
    rig.address(0x62);
    rig.write_data(0x0a);
    rig.address(0x63);
    rig.write_data(0x60);
    rig.address(0x64);
    rig.write_data(0x0e);
    rig.address(0x65);
    rig.write_data(0x60);
    // The windows moved with the register write: E22h is now unmapped bus
    // and the pointer window answers at the relocated E60h+2.
    CHECK_EQ(rig.bus.io_read16(0xe22), 0xffff);
    CHECK_EQ(rig.bus.io_read16(0xe62), pointer_before);
}

TEST(isapnp_config_control_and_csn_reset) {
    PnpRig rig;
    discover(rig);
    rig.address(0x06);
    CHECK_EQ(rig.read_data(), 0x01);  // CSN readable in Config

    // Config control 07h = reset + Wait for Key + Reset CSN: the state the
    // reference BIOS leaves all cards in after POST.  A new discovery round
    // must still find the card, with a cleared CSN.
    rig.address(0x02);
    rig.write_data(0x07);
    send_init_key(rig);
    const std::vector<u8> bits = isolate(rig);
    CHECK(bits != std::vector<u8>(72, 0));
    rig.address(0x06);
    rig.write_data(0x01);
    rig.address(0x06);
    CHECK_EQ(rig.read_data(), 0x01);
}

TEST(isapnp_io_range_check_answers_when_inactive) {
    PnpRig rig;
    discover(rig);

    // Select the game-port LD (LD3) and run the range check while inactive.
    rig.address(0x07);
    rig.write_data(0x03);
    rig.address(0x30);
    rig.write_data(0x00);  // deactivate
    rig.address(0x31);
    rig.write_data(0x03);  // range check enabled, drive 55h
    CHECK_EQ(rig.bus.io_read8(0x200), 0x55);
    rig.address(0x31);
    rig.write_data(0x02);  // range check enabled, drive AAh
    CHECK_EQ(rig.bus.io_read8(0x200), 0xaa);
    rig.address(0x31);
    rig.write_data(0x00);  // check disabled
    CHECK_EQ(rig.bus.io_read8(0x200), 0xff);
}

TEST(isapnp_wake_selects_card_by_csn) {
    PnpRig rig;
    discover(rig);

    // WAKE with a non-matching CSN sends a Config card back to Sleep;
    // WAKE with the assigned CSN re-enters Config with the byte-serial
    // pointer reset (section 4.5).
    rig.address(0x03);
    rig.write_data(0x02);
    rig.address(0x05);
    CHECK_EQ(rig.read_data(), 0xff);  // Sleep drives nothing
    rig.address(0x03);
    rig.write_data(0x01);
    rig.address(0x05);
    CHECK_EQ(rig.read_data(), 0x01);  // resource data available again
}

TEST(isapnp_config_from_sleep_serves_identifier_first) {
    // A card that enters Config directly from Sleep (WAKE[CSN]) must serve
    // the 9 identifier bytes before the resource data (section 4.5).
    PnpRig rig;
    discover(rig);
    rig.address(0x03);
    rig.write_data(0x01);  // WAKE[CSN] resets the byte-serial pointer
    rig.address(0x04);
    CHECK_EQ(rig.read_data(), 0x0e);  // vendor ID byte 0
    rig.address(0x04);
    CHECK_EQ(rig.read_data(), 0x8c);  // vendor ID byte 1
    rig.address(0x04);
    CHECK_EQ(rig.read_data(), 0x9d);  // product byte
}


TEST(isapnp_cmos_drive_types_follow_attached_media) {
    // Windows 95 enumerates floppy drives from the CMOS type nibbles; a
    // board without attached drives must not declare them, or the driver
    // wizard probes the empty A: forever.
    Bus bus{1u << 20};
    Piix4 piix4{bus, 233, 64};
    Rtc& rtc = piix4.rtc();
    rtc.reset();
    rtc.set_cmos(0x10, 0x43);  // A: 1.44M, B: 720K (reset defaults)
    rtc.set_cmos(0x14, 0x2d);
    rtc.refresh_checksum();

    rtc.set_floppy_drive_types(0x00);  // no drives attached
    CHECK_EQ(rtc.cmos(0x10), 0x00);
    CHECK_EQ(rtc.cmos(0x14) & 0x01, 0x00);
    // The Award checksum over 10h..2Dh (big-endian at 2Eh/2Fh) stays valid.
    u16 sum = 0;
    for (int i = 0x10; i <= 0x2d; ++i) sum = u16(sum + rtc.cmos(u8(i)));
    CHECK_EQ(rtc.cmos(0x2e), u8(sum >> 8));
    CHECK_EQ(rtc.cmos(0x2f), u8(sum));

    rtc.set_floppy_drive_types(0x40);  // 1.44M A: attached
    CHECK_EQ(rtc.cmos(0x10), 0x40);
    CHECK_EQ(rtc.cmos(0x14) & 0x01, 0x01);
}

TEST(award_cmos_fdc_controller_option_and_extended_checksum) {
    Bus bus{1u << 20};
    Piix4 piix4{bus, 233, 64};
    Rtc& rtc = piix4.rtc();
    rtc.reset();
    // Award's Load Setup Defaults enables Onboard FDC Controller: CMOS 49h
    // bit 2.  The extended option checksum at 7Eh/7Fh tracks the option
    // area 40h..7Dh, which contains 49h.
    CHECK_EQ(rtc.cmos(0x49) & 0x04, 0x04);
    u16 sum = 0;
    for (int i = 0x40; i <= 0x7d; ++i) sum = u16(sum + rtc.cmos(u8(i)));
    CHECK_EQ(rtc.cmos(0x7e), u8(sum));
    CHECK_EQ(rtc.cmos(0x7f), u8(sum >> 8));
    rtc.set_fdc_controller_enabled(false);
    CHECK_EQ(rtc.cmos(0x49) & 0x04, 0x00);
    CHECK_EQ(u16(rtc.cmos(0x7e)) | (u16(rtc.cmos(0x7f)) << 8), u16(sum - 4));
    rtc.set_fdc_controller_enabled(true);
    CHECK_EQ(rtc.cmos(0x49) & 0x04, 0x04);
    CHECK_EQ(u16(rtc.cmos(0x7e)) | (u16(rtc.cmos(0x7f)) << 8), sum);
}

TEST(award_cmos_onboard_ide_options_and_extended_checksum) {
    Bus bus{1u << 20};
    Piix4 piix4{bus, 233, 64};
    Rtc& rtc = piix4.rtc();
    rtc.reset();
    // Both channels start disabled while unrelated option bits survive.
    // 45h bit 7 is "Onboard Primary PCI IDE", 46h bit 3 is
    // "Onboard Secondary PCI IDE".
    rtc.set_cmos(0x45, 0x15);
    rtc.set_cmos(0x46, 0xf7);
    auto refresh_extended = [&] {
        u16 sum = 0;
        for (int i = 0x40; i <= 0x7d; ++i) sum = u16(sum + rtc.cmos(u8(i)));
        rtc.set_cmos(0x7e, u8(sum));
        rtc.set_cmos(0x7f, u8(sum >> 8));
    };
    refresh_extended();

    rtc.set_onboard_ide_channels_enabled(true, true);
    CHECK_EQ(rtc.cmos(0x45), 0x95u);
    CHECK_EQ(rtc.cmos(0x46), 0xffu);
    u16 sum = 0;
    for (int i = 0x40; i <= 0x7d; ++i) sum = u16(sum + rtc.cmos(u8(i)));
    CHECK_EQ(rtc.cmos(0x7e), u8(sum));
    CHECK_EQ(rtc.cmos(0x7f), u8(sum >> 8));

    // Clearing the enables restores the original option bytes and the
    // checksum of the option area.
    rtc.set_onboard_ide_channels_enabled(false, false);
    CHECK_EQ(rtc.cmos(0x45), 0x15u);
    CHECK_EQ(rtc.cmos(0x46), 0xf7u);
    sum = 0;
    for (int i = 0x40; i <= 0x7d; ++i) sum = u16(sum + rtc.cmos(u8(i)));
    CHECK_EQ(rtc.cmos(0x7e), u8(sum));
    CHECK_EQ(rtc.cmos(0x7f), u8(sum >> 8));
}
