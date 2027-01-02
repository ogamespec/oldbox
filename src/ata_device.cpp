// ATA/ATAPI device on an IDE cable: hard disks and ATAPI CD-ROMs.
// Written from the PIIX4 datasheet (device-side register model) and the
// ATA/ATAPI register semantics; see specs/ata-ide.md for the reset contract.
#include "ata_device.hpp"
#include "perf.hpp"
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <sstream>

namespace oldbox {
constexpr u8 ST_BSY  = 0x80;
constexpr u8 ST_DRDY = 0x40;
constexpr u8 ST_DF   = 0x20;
constexpr u8 ST_DMRD = 0x20; // ATAPI status bit 5: DMA ready
constexpr u8 ST_DSC  = 0x10;
constexpr u8 ST_DRQ  = 0x08;
constexpr u8 ST_ERR  = 0x01;




void put_be32(std::vector<u8>& v, size_t off, u32 value) {
    if (v.size() < off + 4) v.resize(off + 4, 0);
    v[off] = u8(value >> 24);
    v[off + 1] = u8(value >> 16);
    v[off + 2] = u8(value >> 8);
    v[off + 3] = u8(value);
}
void put_ident_string(u16* id, int first_word, int words, std::string_view text) {
    // ATA-4 6.2.1: words 10..19 etc. store ASCII in big-endian order inside
    // each word (first character in the high byte), unlike the usual
    // little-endian numeric fields.
    std::string s(text);
    s.resize(size_t(words) * 2, ' ');
    for (int i = 0; i < words; ++i) {
        id[first_word + i] = u16(u16(u8(s[size_t(i) * 2])) << 8) | u16(u8(s[size_t(i) * 2 + 1]));
    }
}

std::string upper_ascii(std::string s) {
    for (char& c : s) c = char(std::toupper(static_cast<unsigned char>(c)));
    return s;
}

std::string trim_ascii(std::string s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.erase(s.begin());
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
    return s;
}

// CUE INDEX times are mm:ss:ff at 75 frames per second, counted from the
// start of the BINARY file.  LBA 0 is therefore 00:00:00 in the sheet.
bool parse_msf(std::string_view text, u32& frames) {
    unsigned mm = 0, ss = 0, ff = 0;
    const std::string s(text);
    if (std::sscanf(s.c_str(), "%u:%u:%u", &mm, &ss, &ff) != 3) return false;
    if (ss >= 60 || ff >= 75) return false;
    frames = (mm * 60 + ss) * 75 + ff;
    return true;
}

bool read_host_range(const std::string& path, u64 offset, u8* out, size_t bytes) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    f.seekg(std::streamoff(offset));
    if (!f) return false;
    f.read(reinterpret_cast<char*>(out), std::streamsize(bytes));
    return f.gcount() == std::streamsize(bytes);
}

struct CueTrackDesc {
    u32 number = 0;
    bool audio = false;
    bool mode2 = false;
    bool preemphasis = false;
    u32 sector_size = 2352;
    std::string file;
    u64 file_size = 0;
    u64 file_offset = 0;
    u32 index01 = 0;
    bool has_index01 = false;
    u32 start_lba = 0;
    u32 length = 0;
};

// Parses a CUE sheet into track descriptors.  Only the BINARY file form is
// accepted (the HoMM2 and WORLD9 sheets both use one raw 2352-byte BIN).
// FILE paths are resolved relative to the sheet, not the process CWD.
bool parse_cue_sheet(const std::string& cue_path, std::vector<CueTrackDesc>& tracks,
                     u64& total_bytes, std::string& error) {
    std::ifstream in(cue_path);
    if (!in) {
        error = "cannot open cue sheet";
        return false;
    }
    const std::filesystem::path base = std::filesystem::path(cue_path).parent_path();
    std::string current_file;
    u64 current_size = 0;
    std::size_t current_track = std::size_t(-1);
    std::string line;
    int line_no = 0;
    total_bytes = 0;
    while (std::getline(in, line)) {
        ++line_no;
        if (line_no == 1 && line.size() >= 3 &&
            static_cast<unsigned char>(line[0]) == 0xef &&
            static_cast<unsigned char>(line[1]) == 0xbb &&
            static_cast<unsigned char>(line[2]) == 0xbf) {
            line.erase(0, 3);
        }
        line = trim_ascii(line);
        if (line.empty() || line.rfind("REM", 0) == 0) continue;
        std::istringstream head(line);
        std::string keyword;
        head >> keyword;
        keyword = upper_ascii(keyword);

        if (keyword == "FILE") {
            std::string rest = trim_ascii(line.substr(4));
            std::string file;
            std::string type;
            if (!rest.empty() && rest.front() == '"') {
                const std::size_t close = rest.find('"', 1);
                if (close == std::string::npos) {
                    error = std::format("line {}: unterminated FILE name", line_no);
                    return false;
                }
                file = rest.substr(1, close - 1);
                type = trim_ascii(rest.substr(close + 1));
                std::istringstream ts(type);
                ts >> type;
            } else {
                std::istringstream fs(rest);
                fs >> file >> type;
            }
            if (file.empty()) {
                error = std::format("line {}: FILE without a name", line_no);
                return false;
            }
            if (upper_ascii(type) != "BINARY") {
                error = std::format("line {}: unsupported FILE type '{}' (BINARY required)",
                                    line_no, type);
                return false;
            }
            // Windows sheets use backslashes; both POSIX and Win32 accept the
            // forward-slash form, so normalise before resolving.
            std::replace(file.begin(), file.end(), '\\', '/');
            std::filesystem::path resolved(file);
            if (resolved.is_relative()) resolved = base / resolved;
            std::error_code ec;
            const u64 size = std::filesystem::file_size(resolved, ec);
            if (ec) {
                error = std::format("line {}: cannot stat '{}': {}", line_no,
                                    resolved.string(), ec.message());
                return false;
            }
            current_file = resolved.string();
            current_size = size;
            total_bytes += size;
            current_track = std::size_t(-1);
        } else if (keyword == "TRACK") {
            if (current_file.empty()) {
                error = std::format("line {}: TRACK before FILE", line_no);
                return false;
            }
            std::istringstream ts(line.substr(5));
            CueTrackDesc t;
            std::string type;
            if (!(ts >> t.number >> type)) {
                error = std::format("line {}: malformed TRACK", line_no);
                return false;
            }
            type = upper_ascii(type);
            t.file = current_file;
            t.file_size = current_size;
            if (type == "AUDIO") {
                t.audio = true;
                t.sector_size = 2352;
            } else if (type == "MODE1/2352") {
                t.sector_size = 2352;
            } else if (type == "MODE1/2048") {
                t.sector_size = 2048;
            } else if (type == "MODE2/2352") {
                t.mode2 = true;
                t.sector_size = 2352;
            } else if (type == "MODE2/2336") {
                t.mode2 = true;
                t.sector_size = 2336;
            } else if (type == "MODE2/2048") {
                t.mode2 = true;
                t.sector_size = 2048;
            } else {
                error = std::format("line {}: unsupported TRACK type '{}'", line_no, type);
                return false;
            }
            tracks.push_back(t);
            current_track = tracks.size() - 1;
        } else if (keyword == "INDEX") {
            if (current_track == std::size_t(-1)) {
                error = std::format("line {}: INDEX before TRACK", line_no);
                return false;
            }
            std::istringstream is(line.substr(5));
            unsigned number = 0;
            std::string time;
            if (!(is >> number >> time)) {
                error = std::format("line {}: malformed INDEX", line_no);
                return false;
            }
            u32 frames = 0;
            if (!parse_msf(time, frames)) {
                error = std::format("line {}: malformed INDEX time '{}'", line_no, time);
                return false;
            }
            if (number == 1) {
                tracks[current_track].index01 = frames;
                tracks[current_track].has_index01 = true;
            }
        } else if (keyword == "FLAGS") {
            if (current_track != std::size_t(-1)) {
                std::istringstream fs(line.substr(5));
                std::string flag;
                while (fs >> flag) {
                    if (upper_ascii(flag) == "PRE") tracks[current_track].preemphasis = true;
                }
            }
        }
    }
    if (tracks.empty()) {
        error = "no TRACK entries";
        return false;
    }
    // Derive each track's file offset and LBA extent.  Within one FILE a
    // track ends where the next INDEX 01 begins; the last track in a FILE
    // runs to the end of the file.  This also gives multi-FILE sheets a
    // contiguous disc address space.
    u32 disc_lba = 0;
    for (std::size_t i = 0; i < tracks.size(); ++i) {
        CueTrackDesc& t = tracks[i];
        if (!t.has_index01) {
            error = std::format("track {} has no INDEX 01", t.number);
            return false;
        }
        t.file_offset = u64(t.index01) * t.sector_size;
        if (t.file_offset > t.file_size) {
            error = std::format("track {} starts past the end of '{}'", t.number, t.file);
            return false;
        }
        u64 end_offset = t.file_size;
        if (i + 1 < tracks.size() && tracks[i + 1].file == t.file) {
            const CueTrackDesc& next = tracks[i + 1];
            if (!next.has_index01 || next.index01 <= t.index01) {
                error = std::format("track {} overlaps the next TRACK", t.number);
                return false;
            }
            end_offset = u64(next.index01) * next.sector_size;
        }
        if (end_offset > t.file_size || end_offset < t.file_offset) {
            error = std::format("track {} extends past the end of '{}'", t.number, t.file);
            return false;
        }
        const u64 length = (end_offset - t.file_offset) / t.sector_size;
        if (length == 0 || length > 0xFFFFFFFFull - disc_lba) {
            error = std::format("track {} has an invalid length", t.number);
            return false;
        }
        t.start_lba = disc_lba;
        t.length = u32(length);
        disc_lba += t.length;
    }
    return true;
}

} // namespace

namespace oldbox {
void AtaDevice::reset_registers() {
    AtaDevice& d = *this;

    // ATA spec (X3.221 "AT Attachment", diagnostics): after a power-on or
    // software (SRST) reset the Error register contains the diagnostic
    // code, 01h = "no error detected".  The Award BIOS asserts SRST via the
    // Device Control register and then polls the Error register for exactly
    // 01h; anything else makes INT 13h AH=00h report "reset failed"
    // (AH=05h), after which INT 19h skips the drive and prints
    // "DISK BOOT FAILURE".  See specs/ata-ide.md.
    d.error_ = 0x01;
    d.feature_ = 0;
    d.sector_count_ = 0;
    d.lba_low_ = 0;
    d.lba_mid_ = 0;
    d.lba_high_ = 0;
    d.sector_count_hi_ = 0;
    d.lba_low_hi_ = 0;
    d.lba_mid_hi_ = 0;
    d.lba_high_hi_ = 0;
    d.device_ = 0;
    d.command_ = 0;
    d.lba_mode_ = false;
    d.lba48_ = false;
    d.standby_ = false;
    d.drq_ = false;
    d.data_in_ = false;
    // A reset forgets the selected transfer modes along with everything else
    // volatile (ATA-6 8.13: the device reverts to its default PIO mode); the
    // host driver re-programs SET FEATURES 03h after the reset protocol.
    d.mwdma_mode_ = kNoDmaMode;
    d.udma_mode_ = kNoDmaMode;
    d.dma_cmd_ = false;
    d.dma_await_end_ = false;
    d.atapi_dma_cmd_ = false;
    d.dma_crc_ = kUdmaCrcInit;
    d.phase_ = Phase::idle;
    d.buffer_.clear();
    d.buf_pos_ = 0;
    d.transfer_remaining_ = 0;
    d.current_block_ = 0;
    d.transfer_lba_ = 0;
    d.packet_pos_ = 0;
    d.atapi_phase_cmd_ = false;
    d.atapi_phase_data_ = false;
    d.atapi_check_ = false;
    // The reset protocol ends with the PACKET signature on an ATAPI device.
    if (d.atapi_) present_packet_signature();
    // A device reset also stops the CD-DA transport.
    d.cd_play_ = CdPlayback{};
}

u64 AtaDevice::selected_lba() const {
    const AtaDevice& d = *this;

    if (d.lba48_) {
        return u64(d.lba_low_) | (u64(d.lba_mid_) << 8) | (u64(d.lba_high_) << 16) |
               (u64(d.lba_low_hi_) << 24) | (u64(d.lba_mid_hi_) << 32) |
               (u64(d.lba_high_hi_) << 40);
    }
    if (d.lba_mode_) {
        return u64(d.lba_low_) | (u64(d.lba_mid_) << 8) | (u64(d.lba_high_) << 16) |
               (u64(d.device_ & 0x0F) << 24);
    }
    const u32 cyl = (u32(d.lba_high_) << 8) | d.lba_mid_;
    const u32 hd = u32(d.device_ & 0x0F);
    const u32 sec = d.lba_low_;
    if (sec == 0 || d.spt_ == 0 || hd >= d.heads_ || sec > d.spt_) return ~u64(0);
    return (u64(cyl) * d.heads_ + hd) * d.spt_ + (sec - 1);
}

u32 AtaDevice::selected_count(bool lba48) const {
    const AtaDevice& d = *this;

    if (lba48) {
        const u32 c = (u32(d.sector_count_hi_) << 8) | d.sector_count_;
        return c ? c : 65536u;
    }
    return d.sector_count_ ? d.sector_count_ : 256u;
}

u8 AtaDevice::drive_status() const {
    const AtaDevice& d = *this;

    // An empty channel floats on real hardware and reads back 0xFF (busy).
    // Award checks for that pattern and reports "None" immediately, while a
    // clean 0x00 makes it wait out the full drive-ready timeout (~5 s per
    // position, four positions on every boot).
    if (!d.present_) return 0xFF;
    u8 s = ST_DRDY | ST_DSC;
    if (d.drq_) s |= ST_DRQ;
    // ATA-4 9.11 (PACKET DMA, figure 17): a DMA data block asserts DMRD and
    // DRQ together; the host uses DMRD to tell the DMA phase from PIO.  Bit
    // 5 is Device Fault for ATA commands, so only the PACKET device sets it.
    if (d.atapi_ && d.dma_cmd_ && d.phase_ == Phase::atapi_in && !d.dma_await_end_)
        s |= ST_DMRD;
    // The post-reset diagnostic code 01h lives in the Error register while
    // the Status ERR bit stays clear: ERR only reflects a failed command,
    // and every command failure in the model latches 04h/10h/1xh codes.
    if (d.error_ != 0x00 && d.error_ != 0x01) s |= ST_ERR;
    return s;
}

u64 AtaDevice::block_latency(u32 sectors) const {
    return u64(sectors) * (512 / 2) * kPioCycleNs * (clock_hz_ / 1'000'000ull) / 1000ull;
}

void AtaDevice::abort_command(u8 err) {
    AtaDevice& d = *this;

    d.error_ = err;
    d.drq_ = false;
    d.data_in_ = false;
    d.dma_cmd_ = false;
    d.dma_await_end_ = false;
    d.atapi_dma_cmd_ = false;
    d.phase_ = Phase::idle;
    d.buffer_.clear();
    d.buf_pos_ = 0;
    d.transfer_remaining_ = 0;
    d.current_block_ = 0;
    d.atapi_phase_cmd_ = false;
    d.atapi_phase_data_ = false;
    raise_intrq(kCommandLatency);
}

void AtaDevice::present_packet_signature() {
    AtaDevice& d = *this;

    // A PACKET device shows itself in the task file with the signature
    // 01h/01h/14h/EBh in Sector Count/Sector Number/Cylinder Low/Cylinder
    // High.  The last two registers are shared with the packet byte count,
    // so the signature lasts only until a PACKET command claims them.
    d.sector_count_ = 0x01;
    d.lba_low_ = 0x01;
    d.lba_mid_ = 0x14;
    d.lba_high_ = 0xEB;
}

void AtaDevice::abort_ata_command() {
    AtaDevice& d = *this;

    // A PACKET device does not implement the ATA command set.  An ATA-only
    // command is rejected with ABRT and the device presents its signature
    // again: that is how a host that has not issued IDENTIFY PACKET DEVICE
    // tells an ATAPI drive from a failed ATA drive.  OAKCDROM.SYS overwrites
    // Cylinder Low with 00h during its register test, issues IDENTIFY DEVICE
    // and requires EBh/14h on the aborted command before it registers the
    // unit; without the signature it reports "No drives found".
    abort_command();
    present_packet_signature();
}

bool AtaDevice::read_image_sector(u64 lba, u8* out) const {
    const AtaDevice& d = *this;

    std::memset(out, 0, 512);
    if (!d.present_ || lba >= d.sectors_ || d.sectors_ == 0) return false;
    const size_t off = size_t(lba) * size_t(d.sector_size_);
    if (off >= d.data_.size()) return false;
    const size_t n = std::min<size_t>(512, d.data_.size() - off);
    std::memcpy(out, d.data_.data() + off, n);
    return true;
}

void AtaDevice::write_image_bytes(u64 lba, const u8* in) {
    AtaDevice& d = *this;

    const size_t off = size_t(lba) * 512u;
    if (d.data_.size() < off + 512) d.data_.resize(off + 512, 0);
    std::memcpy(d.data_.data() + off, in, 512);
}

void AtaDevice::recompute_geometry() {
    AtaDevice& d = *this;

    if (d.sectors_ == 0) {
        d.heads_ = 16;
        d.spt_ = 63;
        d.cylinders_ = 0;
        return;
    }
    d.heads_ = 16;
    d.spt_ = 63;
    u64 cyl = (d.sectors_ + u64(d.heads_) * d.spt_ - 1) / (u64(d.heads_) * d.spt_);
    if (cyl == 0) cyl = 1;
    if (cyl > 16383) cyl = 16383;
    d.cylinders_ = u32(cyl);
}

void AtaDevice::build_identify(bool atapi) {
    AtaDevice& d = *this;

    std::memset(d.identify_, 0, sizeof(d.identify_));
    u16* id = d.identify_;

    if (atapi) {
        id[0] = 0x85C0; // ATAPI, device type 5 (CD-ROM), removable
        id[1] = 0;
        id[3] = 0;
        id[6] = 0;
        put_ident_string(id, 10, 10, "OLDBOX00000000000001");
        id[20] = 0x0003;
        put_ident_string(id, 23, 4, "OLDBOX1.");
        put_ident_string(id, 27, 20, "OLDBOX VIRTUAL CD-ROM");
        // Word 49 bit 8: DMA capable (SFF-8020i 6.2.1); bit 9: LBA.  Words
        // 63/88 advertise Multiword DMA 0-2 and Ultra DMA 0-2, the sets the
        // PIIX4 IDE function can run; the selected-mode bits follow the
        // SET FEATURES 03h state so a re-IDENTIFY mirrors the device.
        id[49] = 0x0300;
        id[50] = 0x0000;
        id[51] = 0x0000;
        id[52] = 0x0000;
        id[53] = 0x0007; // words 54-58, 64-70 and 88 valid
        id[62] = 0x0000;
        id[63] = u16(0x0007 | (d.mwdma_mode_ != kNoDmaMode ? 0x0100 << d.mwdma_mode_ : 0));
        id[64] = 0x0000;
        id[65] = 0x0078; // MW-DMA cycle times, 120 ns
        id[66] = 0x0078;
        id[67] = 0x0000;
        id[68] = 0x0000;
        id[80] = 0x0010; // ATA-4
        id[81] = 0x001F;
        id[82] = 0x0000;
        id[83] = 0x0000;
        id[84] = 0x0000;
        id[85] = 0x0000;
        id[86] = 0x0000;
        id[87] = 0x0000;
        id[88] = u16(0x8007 | (d.udma_mode_ != kNoDmaMode ? 0x0100 << d.udma_mode_ : 0));
        id[127] = 0x0000;
        id[128] = 0x0000;
    } else {
        const u64 lba28 = std::min<u64>(d.sectors_, 0x0FFFFFFFull);
        const u64 chs_capacity = std::min<u64>(u64(d.cylinders_) * d.heads_ * d.spt_, 0x0FFFFFFFull);

        id[0] = 0x0040; // fixed, non-removable, ATA
        id[1] = u16(d.cylinders_);
        id[3] = u16(d.heads_);
        id[6] = u16(d.spt_);
        put_ident_string(id, 10, 10, "OLDBOX00000000000001");
        id[20] = 0x0003;
        put_ident_string(id, 23, 4, "OLDBOX1.");
        put_ident_string(id, 27, 20, "OLDBOX VIRTUAL HDD");
        id[47] = u16(0x0110 | ((d.multiple_sectors_ & 0x1F) << 8));
        id[49] = 0x2F00; // LBA, DMA, IORDY, IORDY disable, standby timer
        id[50] = 0x0000;
        id[51] = u16(d.pio_mode_) << 8;
        id[52] = 0x0000;
        id[53] = 0x0007; // words 54-58, 64-70 and 88 valid
        id[54] = u16(d.cylinders_);
        id[55] = u16(d.heads_);
        id[56] = u16(d.spt_);
        id[57] = u16(chs_capacity & 0xFFFF);
        id[58] = u16((chs_capacity >> 16) & 0xFFFF);
        id[59] = u16(0x0010 | ((d.multiple_sectors_ & 0x0F) << 8));
        id[60] = u16(lba28 & 0xFFFF);
        id[61] = u16((lba28 >> 16) & 0xFFFF);
        id[62] = 0x0000;
        // Words 63/88: Multiword DMA 0-2 and Ultra DMA 0-2 supported (the
        // PIIX4 sets); the selected-mode byte follows SET FEATURES 03h.
        id[63] = u16(0x0007 | (d.mwdma_mode_ != kNoDmaMode ? 0x0100 << d.mwdma_mode_ : 0));
        id[64] = 0x0003; // advanced PIO modes 3 and 4
        id[65] = 0x0078;
        id[66] = 0x0078;
        id[67] = 0x0078;
        id[68] = 0x0078;
        id[80] = 0x000F; // ATA-1..ATA-4
        id[81] = 0x001F;
        id[82] = 0x4228; // NOP, device reset, write cache, power management
        id[83] = 0x3400; // FLUSH CACHE, FLUSH CACHE EXT, 48-bit LBA
        id[84] = 0x0000;
        id[85] = 0x4228;
        id[86] = 0x3400;
        id[87] = 0x0000;
        id[88] = u16(0x8007 | (d.udma_mode_ != kNoDmaMode ? 0x0100 << d.udma_mode_ : 0));
        id[89] = 0x0000;
        const u64 lba48 = d.sectors_ ? d.sectors_ - 1 : 0;
        id[100] = u16(lba48 & 0xFFFF);
        id[101] = u16((lba48 >> 16) & 0xFFFF);
        id[102] = u16((lba48 >> 32) & 0xFFFF);
        id[103] = u16((lba48 >> 48) & 0xFFFF);
        id[106] = 0x0000;
        id[107] = 0x0000;
        id[128] = 0x0000;
    }
    id[255] = 0;
    u32 sum = 0;
    for (int i = 0; i < 256; ++i) sum += id[i];
    id[255] = u16(0u - sum);
}

// ---------------------------------------------------------------------------
// Attach / ISO
// ---------------------------------------------------------------------------

bool AtaDevice::finish_cd_mount(std::vector<CdTrack> tracks, u64 bytes,
                                const std::string& path) {
    AtaDevice& d = *this;

    if (tracks.empty() || tracks.back().end_lba == 0) return false;
    d.path_ = path;
    d.data_.clear();
    d.data_.shrink_to_fit();
    d.cd_.tracks = std::move(tracks);
    d.cd_.leadout_lba = d.cd_.tracks.back().end_lba;
    d.cd_.bytes = bytes;
    d.present_ = true;
    d.atapi_ = true;
    d.removable_ = true;
    d.sector_size_ = kAtapiSector;
    d.atapi_block_size_ = kAtapiSector;
    d.sectors_ = d.cd_.leadout_lba;
    d.error_ = 0;
    d.drq_ = false;
    d.phase_ = Phase::idle;
    reset_registers();
    recompute_geometry();
    build_identify(true);
    logf(LogLevel::info, "atapi", "mounted {} ({} tracks, {} sectors, {} bytes)",
         path, d.cd_.tracks.size(), d.sectors_, bytes);
    return true;
}

bool AtaDevice::load_iso(const std::string& path) {
    AtaDevice& d = *this;

    std::error_code ec;
    const u64 bytes = std::filesystem::file_size(path, ec);
    if (ec || bytes == 0) return false;
    u32 end_lba = u32(bytes / kAtapiSector);
    if (end_lba == 0) return false;

    // ISO9660 primary volume descriptor lives in logical sector 16.
    u8 pvd[88]{};
    if (read_host_range(path, u64(16) * kAtapiSector, pvd, sizeof(pvd)) &&
        std::memcmp(pvd + 1, "CD001", 5) == 0) {
        const u32 volume = le32(pvd + 80);
        if (volume != 0 && volume < end_lba) end_lba = volume;
    }

    CdTrack t;
    t.number = 1;
    t.sector_size = kAtapiSector;
    t.start_lba = 0;
    t.end_lba = end_lba;
    t.path = path;
    std::vector<CdTrack> tracks{t};
    return finish_cd_mount(std::move(tracks), bytes, path);
}

// Without a sheet, a raw .bin can still be mounted if it is a single

bool AtaDevice::load_raw_bin(const std::string& path) {
    AtaDevice& d = *this;

    std::error_code ec;
    const u64 bytes = std::filesystem::file_size(path, ec);
    if (ec || bytes < u64(17) * 2352 || bytes % 2352 != 0) return false;
    u8 pvd[88]{};
    if (!read_host_range(path, u64(16) * 2352 + 16, pvd, sizeof(pvd))) return false;
    if (std::memcmp(pvd + 1, "CD001", 5) != 0) return false;

    CdTrack t;
    t.number = 1;
    t.sector_size = 2352;
    t.start_lba = 0;
    t.end_lba = u32(bytes / 2352);
    t.path = path;
    std::vector<CdTrack> tracks{t};
    return finish_cd_mount(std::move(tracks), bytes, path);
}

bool AtaDevice::load_cue(const std::string& path) {
    AtaDevice& d = *this;

    std::vector<CueTrackDesc> descs;
    u64 bytes = 0;
    std::string error;
    if (!parse_cue_sheet(path, descs, bytes, error)) {
        logf(LogLevel::warn, "atapi", "cannot parse cue sheet '{}': {}", path, error);
        return false;
    }
    std::vector<CdTrack> tracks;
    tracks.reserve(descs.size());
    for (const CueTrackDesc& desc : descs) {
        CdTrack t;
        t.number = desc.number;
        t.audio = desc.audio;
        t.mode2 = desc.mode2;
        t.preemphasis = desc.preemphasis;
        t.sector_size = desc.sector_size;
        t.start_lba = desc.start_lba;
        t.end_lba = desc.start_lba + desc.length;
        t.file_offset = desc.file_offset;
        t.path = desc.file;
        tracks.push_back(std::move(t));
    }
    return finish_cd_mount(std::move(tracks), bytes, path);
}

const AtaDevice::CdTrack* AtaDevice::cd_track_at(u32 lba) const {
    const AtaDevice& d = *this;

    for (const CdTrack& t : d.cd_.tracks) {
        if (lba >= t.start_lba && lba < t.end_lba) return &t;
    }
    return nullptr;
}

u32 AtaDevice::cd_track_index_at(u32 lba) const {
    const AtaDevice& d = *this;

    for (std::size_t i = 0; i < d.cd_.tracks.size(); ++i) {
        if (lba >= d.cd_.tracks[i].start_lba && lba < d.cd_.tracks[i].end_lba) return u32(i);
    }
    return ~u32(0);
}

bool AtaDevice::cd_read_raw(u32 lba, std::vector<u8>& out) const {
    const AtaDevice& d = *this;

    const CdTrack* t = cd_track_at(lba);
    if (!t) return false;
    out.assign(t->sector_size, 0);
    return read_host_range(t->path, t->file_offset + u64(lba - t->start_lba) * t->sector_size,
                           out.data(), out.size());
}

// Reads logical 2048-byte blocks from the data track(s).  MODE1/2352 has 16
// bytes of sync+header before the user data; MODE2/2352 has 24 bytes (sync+
// header+subheader) and MODE2/2336 has 8 (subheader).  One host file handle

bool AtaDevice::cd_read_user_range(u32 lba, u32 count, u8* out) const {
    const AtaDevice& d = *this;

    u32 done = 0;
    while (done < count) {
        const CdTrack* t = cd_track_at(lba);
        if (!t || t->audio || t->sector_size < kAtapiSector) return false;
        const u32 n = std::min<u32>(count - done, t->end_lba - lba);
        std::ifstream f(t->path, std::ios::binary);
        if (!f) return false;
        f.seekg(std::streamoff(t->file_offset + u64(lba - t->start_lba) * t->sector_size));
        if (!f) return false;
        std::vector<u8> sector(t->sector_size);
        u32 user_offset = 0;
        if (t->sector_size == 2352) user_offset = t->mode2 ? 24u : 16u;
        else if (t->sector_size == 2336) user_offset = t->mode2 ? 8u : 0u;
        if (user_offset + kAtapiSector > sector.size()) return false;
        for (u32 i = 0; i < n; ++i) {
            f.read(reinterpret_cast<char*>(sector.data()), std::streamsize(sector.size()));
            if (f.gcount() != std::streamsize(sector.size())) return false;
            std::memcpy(out + size_t(done) * kAtapiSector,
                        sector.data() + user_offset, kAtapiSector);
            ++done;
            ++lba;
        }
    }
    return true;
}

bool AtaDevice::cd_play(u32 start_lba, u32 length_lba) {
    AtaDevice& d = *this;

    // MMC: a play length of zero means no audio operation, not "play to the
    // end of the disc".  Leave an already-running transport untouched.
    if (length_lba == 0) return true;
    // FFFFFFFFh means "start at the current optical position".
    if (start_lba == 0xFFFFFFFFu) {
        if (!d.cd_play_.active) return false;
        start_lba = u32(d.cd_play_.pos / cd_sector_frames);
    }
    const CdTrack* t = cd_track_at(start_lba);
    if (!t || !t->audio) return false;
    const u64 end_lba = std::min<u64>(u64(start_lba) + length_lba, d.cd_.leadout_lba);
    if (end_lba <= start_lba) return false;
    d.cd_play_ = CdPlayback{};
    d.cd_play_.active = true;
    d.cd_play_.pos = u64(start_lba) * cd_sector_frames;
    d.cd_play_.end = end_lba * cd_sector_frames;
    d.cd_play_.start_lba = start_lba;
    d.cd_play_.end_lba = u32(end_lba);
    return true;
}

void AtaDevice::cd_stop(bool completed) {
    AtaDevice& d = *this;

    d.cd_play_.active = false;
    d.cd_play_.paused = false;
    d.cd_play_.completed = completed;
    d.cd_play_.clock_remainder = 0;
    if (!completed) clear_cd_output(cd_play_);
    d.cd_play_.cache.clear();
    d.cd_play_.cached_lba = ~u64(0);
}

void AtaDevice::clear_cd_output(CdPlayback& p) {

    p.samples.clear();
    p.mix_phase = 0;
    p.mix_rate = 0;
}

u8 AtaDevice::cd_audio_status(const CdPlayback& p) {

    if (p.active) return p.paused ? 0x12 : 0x11;
    return p.completed ? 0x13 : 0x15;
}

void AtaDevice::prepare_read_block(bool continuation) {
    AtaDevice& d = *this;

    // Copying a sector block out of the drive image happens in the guest's
    // data-port read path; the ATA node owns that time, not the CPU.
    PerfScope scope(PerfNode::Ata);
    const u32 n = std::min<u32>(d.block_sectors_, d.transfer_remaining_);
    d.current_block_ = n;
    d.buffer_.assign(size_t(n) * 512, 0);
    for (u32 i = 0; i < n; ++i) {
        if (!read_image_sector(d.transfer_lba_ + i, d.buffer_.data() + size_t(i) * 512)) {
            abort_command(kErrIdnf);
            return;
        }
    }
    perf().add_event(PerfNode::Ata, n);
    d.transfer_lba_ += n;
    d.buf_pos_ = 0;
    d.phase_ = Phase::ata_read;
    d.data_in_ = true;
    d.drq_ = true;
    d.atapi_phase_data_ = false;
    // The seek and command processing are over: once the first block has
    // been read the next ones stream out of the drive buffer, and a host
    // that waits for INTRQ on every block (the Award INT 13h handler, the
    // classic Linux IDE driver) gets them at the transfer rate rather than
    // one command latency per sector.
    raise_intrq(continuation ? block_latency(n) : kCommandLatency);
}

void AtaDevice::prepare_write_block(bool continuation) {
    AtaDevice& d = *this;

    const u32 n = std::min<u32>(d.block_sectors_, d.transfer_remaining_);
    d.current_block_ = n;
    d.buffer_.assign(size_t(n) * 512, 0);
    d.buf_pos_ = 0;
    d.phase_ = Phase::ata_write;
    d.data_in_ = false;
    d.drq_ = true;
    d.atapi_phase_data_ = false;
    // The write buffer takes the next block as soon as the previous one is
    // in; only the completion of the whole command is a full latency below.
    raise_intrq(continuation ? block_latency(n) : kCommandLatency);
}

void AtaDevice::finish_read_block() {
    AtaDevice& d = *this;

    if (d.current_block_ > d.transfer_remaining_) d.transfer_remaining_ = 0;
    else d.transfer_remaining_ -= d.current_block_;
    d.current_block_ = 0;
    d.buffer_.clear();
    d.buf_pos_ = 0;
    d.drq_ = false;
    if (d.transfer_remaining_ > 0) prepare_read_block(true);
    else d.phase_ = Phase::idle;
}

void AtaDevice::finish_write_block() {
    AtaDevice& d = *this;

    // Writes also flush the dirty image to the host file (write_sector), the
    // most expensive thing an IDE model can do.
    PerfScope scope(PerfNode::Ata);
    for (u32 i = 0; i < d.current_block_; ++i) {
        write_image_bytes(d.transfer_lba_ + i, d.buffer_.data() + size_t(i) * 512);
    }
    if (!persist_sectors(d.transfer_lba_, d.buffer_.data(), d.current_block_))
        d.dirty_ = true; // fall back to a full image flush on exit
    perf().add_event(PerfNode::Ata, d.current_block_);
    d.transfer_lba_ += d.current_block_;
    if (d.current_block_ > d.transfer_remaining_) d.transfer_remaining_ = 0;
    else d.transfer_remaining_ -= d.current_block_;
    d.current_block_ = 0;
    d.buffer_.clear();
    d.buf_pos_ = 0;
    d.drq_ = false;
    if (d.transfer_remaining_ > 0) prepare_write_block(true);
    else {
        d.phase_ = Phase::idle;
        raise_intrq(kCommandLatency);
    }
}

void AtaDevice::start_ata_read(bool lba48, bool multiple) {
    AtaDevice& d = *this;

    d.lba48_ = lba48;
    const u64 lba = selected_lba();
    const u32 count = selected_count(lba48);
    if (!d.present_ || d.sectors_ == 0 || lba == ~u64(0) ||
        lba > d.sectors_ || u64(count) > d.sectors_ - lba) {
        abort_command(kErrIdnf);
        return;
    }
    d.error_ = 0;
    d.data_in_ = true;
    d.multiple_ = multiple;
    d.block_sectors_ = multiple ? std::max<u32>(1, d.multiple_sectors_) : 1;
    d.transfer_remaining_ = count;
    d.transfer_lba_ = lba;
    d.current_block_ = 0;
    d.buf_pos_ = 0;
    prepare_read_block(false);
}

void AtaDevice::start_ata_write(bool lba48, bool multiple) {
    AtaDevice& d = *this;

    d.lba48_ = lba48;
    const u64 lba = selected_lba();
    const u32 count = selected_count(lba48);
    if (!d.present_ || d.sectors_ == 0 || lba == ~u64(0) ||
        lba > d.sectors_ || u64(count) > d.sectors_ - lba) {
        abort_command(kErrIdnf);
        return;
    }
    d.error_ = 0;
    d.data_in_ = false;
    d.multiple_ = multiple;
    d.block_sectors_ = multiple ? std::max<u32>(1, d.multiple_sectors_) : 1;
    d.transfer_remaining_ = count;
    d.transfer_lba_ = lba;
    d.current_block_ = 0;
    d.buf_pos_ = 0;
    prepare_write_block(false);
}

// READ/WRITE DMA (ATA-4 8.24/8.40).  The whole programmed count is staged in
// the drive buffer first — like a real drive filling its read-ahead cache —
// and then crosses the cable at the interface pace while DMARQ is asserted;
// the bus-master engine in piix_ide.cpp decides the actual byte flow.
void AtaDevice::start_ata_dma(bool read, bool lba48) {
    AtaDevice& d = *this;

    d.lba48_ = lba48;
    // A DMA command without a transfer mode selected ends in ABRT (ATA-4
    // 8.24.1: "if DMA is not enabled, the device shall return command
    // aborted").
    if (d.mwdma_mode_ == kNoDmaMode && d.udma_mode_ == kNoDmaMode) {
        abort_command();
        return;
    }
    const u64 lba = selected_lba();
    const u32 count = selected_count(lba48);
    if (!d.present_ || d.sectors_ == 0 || lba == ~u64(0) ||
        lba > d.sectors_ || u64(count) > d.sectors_ - lba) {
        abort_command(kErrIdnf);
        return;
    }
    d.error_ = 0;
    d.data_in_ = read;
    d.multiple_ = false;
    d.block_sectors_ = count;
    d.transfer_remaining_ = count;
    d.transfer_lba_ = lba;
    d.current_block_ = 0;
    d.buf_pos_ = 0;
    d.dma_cmd_ = true;
    d.dma_await_end_ = false;
    if (read) {
        // Reading the sectors out of the image is the drive's own time, the
        // same accounting the PIO path uses.
        PerfScope scope(PerfNode::Ata);
        d.buffer_.assign(size_t(count) * 512, 0);
        for (u32 i = 0; i < count; ++i) {
            if (!read_image_sector(d.transfer_lba_ + i, d.buffer_.data() + size_t(i) * 512)) {
                abort_command(kErrIdnf);
                return;
            }
        }
        perf().add_event(PerfNode::Ata, count);
    } else {
        d.buffer_.assign(size_t(count) * 512, 0);
    }
    d.phase_ = read ? Phase::ata_dma_read : Phase::ata_dma_write;
    d.drq_ = true;
    d.dma_crc_ = kUdmaCrcInit;
    d.dma_ready_at_ = d.now_ + kCommandLatency;
}

void AtaDevice::start_identify(bool atapi) {
    AtaDevice& d = *this;

    build_identify(atapi);
    d.buffer_.assign(512, 0);
    std::memcpy(d.buffer_.data(), d.identify_, 512);
    d.buf_pos_ = 0;
    d.error_ = 0;
    d.data_in_ = true;
    d.drq_ = true;
    d.phase_ = Phase::identify;
    d.atapi_phase_cmd_ = false;
    d.atapi_phase_data_ = false;
    raise_intrq(kCommandLatency);
}

u8 AtaDevice::read_data_byte() {
    AtaDevice& d = *this;

    if (d.dma_cmd_) return 0; // the data port is not the DMA window
    if (!d.drq_ || !d.data_in_) return 0;
    if (d.buf_pos_ >= d.buffer_.size()) {
        if (d.phase_ == Phase::ata_read) finish_read_block();
        else if (d.phase_ == Phase::atapi_in) atapi_complete();
        else {
            d.drq_ = false;
            d.phase_ = Phase::idle;
        }
        return 0;
    }
    const u8 value = d.buffer_[d.buf_pos_++];
    if (d.buf_pos_ >= d.buffer_.size()) {
        if (d.phase_ == Phase::identify) {
            d.drq_ = false;
            d.phase_ = Phase::idle;
        } else if (d.phase_ == Phase::ata_read) {
            finish_read_block();
        } else if (d.phase_ == Phase::atapi_in) {
            d.drq_ = false;
            atapi_complete();
        }
    }
    return value;
}

void AtaDevice::write_data_byte(u8 value) {
    AtaDevice& d = *this;

    if (d.phase_ == Phase::atapi_cmd) {
        if (d.packet_pos_ < d.packet_.size()) d.packet_[d.packet_pos_++] = value;
        if (d.packet_pos_ >= d.packet_.size()) {
            d.packet_pos_ = 0;
            d.atapi_phase_cmd_ = false;
            d.drq_ = false;
            atapi_execute();
        }
        return;
    }
    if (d.dma_cmd_) return; // the data port is not the DMA window
    if (d.phase_ != Phase::ata_write || !d.drq_ || d.data_in_) return;
    if (d.buf_pos_ < d.buffer_.size()) d.buffer_[d.buf_pos_++] = value;
    if (d.buf_pos_ >= d.buffer_.size()) finish_write_block();
}

// ---------------------------------------------------------------------------
// Cable: DMA.  DMARQ is a level the engine samples (82371AB 9.4: "The IDE
// device DMA request signal is sampled on same PCI clock that the IO strobe
// is negated"); DMACK# frames the UDMA burst segment, the data cycles move
// command-buffer bytes, and the burst ends with the controller CRC compare.
// ---------------------------------------------------------------------------

u16 AtaDevice::udma_crc_word(u16 crc, u16 word) {
    // ATA-5 "UltraDMA CRC": polynomial x^16 + x^15 + x^2 + 1 (8005h), the
    // register initialized to 4C49h, data words fed most significant bit
    // first.  Both ends of the cable run this exact function, so the value
    // the controller delivers at burst termination matches unless a byte was
    // lost on the way.
    for (int i = 15; i >= 0; --i) {
        const u16 bit = u16((word >> i) & 1);
        const u16 msb = u16((crc >> 15) & 1);
        crc = u16(crc << 1);
        if (msb != bit) crc ^= 0x8005;
    }
    return crc;
}

static void dma_crc_add(u16& crc, const u8* p, u32 n) {
    // Cable words cross low byte first; the CRC covers complete words only.
    while (n >= 2) {
        crc = AtaDevice::udma_crc_word(crc, u16(u16(p[0]) | (u16(p[1]) << 8)));
        p += 2;
        n -= 2;
    }
}

u32 AtaDevice::dma_read_data(u8* dst, u32 bytes) {
    AtaDevice& d = *this;

    if (!d.dma_cmd_ || d.dma_await_end_ || !d.data_in_) return 0;
    const u32 n = std::min<u32>(bytes, u32(d.buffer_.size()) - d.buf_pos_);
    if (n == 0) return 0;
    std::memcpy(dst, d.buffer_.data() + d.buf_pos_, n);
    if (d.udma_mode_ != kNoDmaMode) dma_crc_add(d.dma_crc_, d.buffer_.data() + d.buf_pos_, n);
    d.buf_pos_ += n;
    if (d.buf_pos_ >= d.buffer_.size()) d.dma_await_end_ = true;
    return n;
}

u32 AtaDevice::dma_write_data(const u8* src, u32 bytes) {
    AtaDevice& d = *this;

    if (!d.dma_cmd_ || d.dma_await_end_ || d.data_in_) return 0;
    const u32 n = std::min<u32>(bytes, u32(d.buffer_.size()) - d.buf_pos_);
    if (n == 0) return 0;
    std::memcpy(d.buffer_.data() + d.buf_pos_, src, n);
    if (d.udma_mode_ != kNoDmaMode) dma_crc_add(d.dma_crc_, d.buffer_.data() + d.buf_pos_, n);
    d.buf_pos_ += n;
    if (d.buf_pos_ >= d.buffer_.size()) d.dma_await_end_ = true;
    return n;
}

void AtaDevice::dma_ack(bool asserted, u16 host_crc) {
    AtaDevice& d = *this;

    if (asserted) {
        // DMACK# opens a burst segment; the CRC covers exactly this window.
        d.dma_crc_ = kUdmaCrcInit;
        return;
    }
    if (!d.dma_cmd_) return;
    // Burst termination (82371AB 9.5): the controller drives its CRC value
    // and negates DMACK#.  The device compares for UDMA bursts (ATA-4
    // 8.44.2.1: ICRC + ABRT on mismatch).  A burst that ends before the
    // programmed count has crossed the cable is the "PRD smaller than the
    // IDE transfer size" error condition of 82371AB table 15 — the data is
    // discarded.
    const bool truncated = !d.dma_await_end_;
    const bool crc_bad = d.udma_mode_ != kNoDmaMode && host_crc != d.dma_crc_;
    d.dma_cmd_ = false;
    d.dma_await_end_ = false;
    d.atapi_dma_cmd_ = false;
    if (truncated || crc_bad) {
        abort_command(u8(kErrAbort | (crc_bad ? kErrIcrc : 0)));
        return;
    }
    if (d.phase_ == Phase::ata_dma_write) {
        // Commit the whole burst to the image, the same write path as PIO.
        PerfScope scope(PerfNode::Ata);
        for (u32 i = 0; i < d.transfer_remaining_; ++i) {
            write_image_bytes(d.transfer_lba_ + i, d.buffer_.data() + size_t(i) * 512);
        }
        if (!persist_sectors(d.transfer_lba_, d.buffer_.data(), d.transfer_remaining_))
            d.dirty_ = true;
        perf().add_event(PerfNode::Ata, d.transfer_remaining_);
        d.transfer_remaining_ = 0;
        d.phase_ = Phase::idle;
        d.drq_ = false;
        raise_intrq(kCommandLatency);
    } else if (d.phase_ == Phase::ata_dma_read) {
        d.transfer_remaining_ = 0;
        d.phase_ = Phase::idle;
        d.drq_ = false;
        d.data_in_ = false;
        raise_intrq(kCommandLatency);
    } else if (d.phase_ == Phase::atapi_in) {
        atapi_complete();
    } else {
        d.phase_ = Phase::idle;
    }
}

// ---------------------------------------------------------------------------
// ATA command dispatch
// ---------------------------------------------------------------------------

u32 AtaDevice::cdb_lba(const std::array<u8, 12>& p, int off, int len) {

    u32 v = 0;
    for (int i = 0; i < len; ++i) v = (v << 8) | p[size_t(off + i)];
    return v;
}

void AtaDevice::atapi_set_sense(u8 key, u8 asc, u8 ascq) {
    AtaDevice& d = *this;

    d.sense_key_ = key;
    d.asc_ = asc;
    d.ascq_ = ascq;
}

void AtaDevice::atapi_command() {
    AtaDevice& d = *this;

    d.command_ = 0xA0;
    d.error_ = 0;
    d.packet_.fill(0);
    d.packet_pos_ = 0;
    d.buffer_.clear();
    d.buf_pos_ = 0;
    d.data_in_ = false;
    d.drq_ = true;
    d.phase_ = Phase::atapi_cmd;
    d.atapi_phase_cmd_ = true;
    d.atapi_phase_data_ = false;
    // Interrupt reason (Sector Count register) and byte count for the command
    // packet: CoD=1/IO=0, and the device transfers the 12-byte CDB.
    d.sector_count_ = 0x01;
    d.lba_mid_ = 0x0C;
    d.lba_high_ = 0x00;
    raise_intrq(kCommandLatency);
}

void AtaDevice::atapi_complete() {
    AtaDevice& d = *this;

    d.drq_ = false;
    d.data_in_ = false;
    d.phase_ = Phase::idle;
    d.atapi_phase_cmd_ = false;
    d.atapi_phase_data_ = false;
    // Interrupt reason at command completion: IO=1/CoD=1, byte count 0.
    d.sector_count_ = 0x03;
    d.lba_mid_ = 0x00;
    d.lba_high_ = 0x00;
    d.buffer_.clear();
    d.buf_pos_ = 0;
    d.error_ = 0;
    raise_intrq(kCommandLatency);
}

void AtaDevice::atapi_error(u8 key, u8 asc, u8 ascq) {
    AtaDevice& d = *this;

    atapi_set_sense(key, asc, ascq);
    d.error_ = u8(kErrAbort | ((key & 0x0F) << 4));
    d.drq_ = false;
    d.data_in_ = false;
    d.phase_ = Phase::idle;
    d.atapi_phase_cmd_ = false;
    d.atapi_phase_data_ = false;
    d.atapi_check_ = true;
    d.sector_count_ = 0x03;
    d.lba_mid_ = 0x00;
    d.lba_high_ = 0x00;
    d.buffer_.clear();
    d.buf_pos_ = 0;
    raise_intrq(kCommandLatency);
}

void AtaDevice::atapi_data_in(std::vector<u8> data) {
    AtaDevice& d = *this;

    d.buffer_ = std::move(data);
    d.buf_pos_ = 0;
    d.data_in_ = true;
    d.drq_ = true;
    d.phase_ = Phase::atapi_in;
    d.atapi_phase_cmd_ = false;
    d.atapi_phase_data_ = true;
    d.atapi_check_ = false;
    if (d.atapi_dma_cmd_) {
        // DMA protocol for the data phase (PACKET feature bit 0): the CDB
        // crossed the cable PIO, the payload goes over DMARQ/DMACK#.
        d.dma_cmd_ = true;
        d.dma_await_end_ = false;
        d.dma_crc_ = kUdmaCrcInit;
        d.dma_ready_at_ = d.now_ + kCommandLatency;
        d.sector_count_ = 0x02;
        // ATA-4 9.11 figure 17: for a DMA data phase the device reports
        // readiness through DMRD/DRQ and DMARQ, not through INTRQ.  INTRQ is
        // asserted only when the whole command completes, so an early
        // interrupt here would make the host treat the data phase as the end
        // of the command.
        return;
    }
    // Interrupt reason: IO=1/CoD=0 (data to the host).  The byte count
    // registers are answered dynamically in io_read8() so they always reflect
    // the rest of the current DRQ data block.
    d.sector_count_ = 0x02;
    raise_intrq(kCommandLatency);
}

u32 AtaDevice::atapi_batch_bytes() const {
    const AtaDevice& d = *this;

    const u32 remaining = u32(d.buffer_.size()) - d.buf_pos_;
    const u32 limit = d.atapi_bc_limit_ ? d.atapi_bc_limit_ : 0xFFFF;
    return std::min<u32>(remaining, limit);
}

void AtaDevice::atapi_execute() {
    AtaDevice& d = *this;

    // A packet can arrive between scheduler tick batches, so settle elapsed
    // CD time before status queries and any transport command changes state.
    settle_cd_audio();
    const auto& p = d.packet_;
    const u8 op = p[0];
    if (std::getenv("OLDBOX_ATAPI_TRACE")) {
        std::fprintf(stderr, "ATAPI cmd %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x\n",
                     p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7], p[8], p[9], p[10], p[11]);
    }

    auto respond = [&](std::vector<u8> data, size_t alloc) {
        if (alloc == 0) {
            atapi_complete();
            return;
        }
        if (data.size() > alloc) data.resize(alloc);
        else if (data.size() < alloc) data.resize(alloc, 0);
        atapi_data_in(std::move(data));
    };

    switch (op) {
    case 0x00: // TEST UNIT READY
        if (!d.present_ || d.sectors_ == 0)
            atapi_error(0x02, 0x3A, 0x00);
        else
            atapi_complete();
        break;

    case 0x03: { // REQUEST SENSE
        const size_t alloc = p[4];
        std::vector<u8> v(18, 0);
        v[0] = 0x70;
        v[2] = u8(d.sense_key_ & 0x0F);
        v[7] = 10;
        v[12] = d.asc_;
        v[13] = d.ascq_;
        d.sense_key_ = 0;
        d.asc_ = 0;
        d.ascq_ = 0;
        d.atapi_check_ = false;
        respond(std::move(v), alloc);
        break;
    }

    case 0x12: { // INQUIRY
        const bool evpd = (p[1] & 0x01) != 0;
        const size_t alloc = p[4];
        if (evpd) {
            const u8 page = p[2];
            std::vector<u8> v;
            if (page == 0x00) {
                v = {0x05, 0x00, 0x00, 0x03, 0x00, 0x80, 0x83};
            } else if (page == 0x80) {
                const std::string serial = "OLDBOX00000000000001";
                v = {0x05, 0x80, 0x00, u8(serial.size())};
                v.insert(v.end(), serial.begin(), serial.end());
            } else if (page == 0x83) {
                v = {0x05, 0x83, 0x00, 0x04, 0x01, 0x02, 0x00, 0x00};
            } else {
                atapi_error(0x05, 0x24, 0x00);
                break;
            }
            respond(std::move(v), alloc);
        } else {
            std::vector<u8> v(36, 0);
            v[0] = 0x05; // direct access, CD-ROM
            v[1] = 0x80; // removable
            v[2] = 0x02;
            v[3] = 0x02;
            v[4] = 31;
            std::memcpy(v.data() + 8, "OLDBOX  ", 8);
            std::memcpy(v.data() + 16, "VIRTUAL CD-ROM  ", 16);
            std::memcpy(v.data() + 32, "1.0 ", 4);
            respond(std::move(v), alloc);
        }
        break;
    }

    case 0x1A: { // MODE SENSE(6)
        const u8 page_code = u8(p[2] & 0x3F);
        const size_t alloc = p[4];
        std::vector<u8> pages;
        auto add_2a = [&] {
            // MMC-3 CD-ROM mechanical status: CD-DA support, audio play,
            // tray loading, 8X read and 256 volume levels.  DOS CD drivers
            // (QCDROM included) read this page to decide whether to offer
            // the MSCDEX audio functions, so the audio-play bit must be set.
            pages.insert(pages.end(), {0x2A, 0x0E, 0x07, 0x00, 0x71, 0xFF, 0x2F, 0x03,
                                       0x05, 0x80, 0x01, 0x00, 0x05, 0x80, 0x00, 0x00});
        };
        auto add_0e = [&] {
            // MMC-3 CD audio control: output port 0/1 map to channels 0/1
            // at 0 dB, ports 2/3 are unused.
            pages.insert(pages.end(), {0x0E, 0x0E, 0x04, 0x00, 0x00, 0x00, 0x00, 0x4B,
                                       0x01, 0xFF, 0x02, 0xFF, 0x00, 0x00, 0x00, 0x00});
        };
        auto add_01 = [&] {
            pages.insert(pages.end(), {0x01, 0x0A, 0x00, 0x00, 0x00, 0x00, 0x00,
                                       0x00, 0x00, 0x00, 0x00, 0x00});
        };
        if (page_code == 0x3F) { add_01(); add_0e(); add_2a(); }
        else if (page_code == 0x2A) add_2a();
        else if (page_code == 0x0E) add_0e();
        else if (page_code == 0x01) add_01();
        std::vector<u8> v(4, 0);
        v[0] = u8(3 + pages.size());
        v[1] = 0x00;
        v[2] = 0x00;
        v[3] = 0x00;
        v.insert(v.end(), pages.begin(), pages.end());
        respond(std::move(v), alloc);
        break;
    }

    case 0x5A: { // MODE SENSE(10)
        const u8 page_code = u8(p[2] & 0x3F);
        const size_t alloc = size_t(p[7]) << 8 | p[8];
        std::vector<u8> pages;
        auto add_2a = [&] {
            pages.insert(pages.end(), {0x2A, 0x0E, 0x07, 0x00, 0x71, 0xFF, 0x2F, 0x03,
                                       0x05, 0x80, 0x01, 0x00, 0x05, 0x80, 0x00, 0x00});
        };
        auto add_0e = [&] {
            pages.insert(pages.end(), {0x0E, 0x0E, 0x04, 0x00, 0x00, 0x00, 0x00, 0x4B,
                                       0x01, 0xFF, 0x02, 0xFF, 0x00, 0x00, 0x00, 0x00});
        };
        auto add_01 = [&] {
            pages.insert(pages.end(), {0x01, 0x0A, 0x00, 0x00, 0x00, 0x00, 0x00,
                                       0x00, 0x00, 0x00, 0x00, 0x00});
        };
        if (page_code == 0x3F) { add_01(); add_0e(); add_2a(); }
        else if (page_code == 0x2A) add_2a();
        else if (page_code == 0x0E) add_0e();
        else if (page_code == 0x01) add_01();
        std::vector<u8> v(8, 0);
        const u16 mlen = u16(6 + pages.size());
        v[0] = u8(mlen >> 8);
        v[1] = u8(mlen);
        v[2] = 0x00;
        v[3] = 0x00;
        v[6] = 0x00;
        v[7] = 0x00;
        v.insert(v.end(), pages.begin(), pages.end());
        respond(std::move(v), alloc);
        break;
    }

    case 0x25: { // READ CAPACITY
        if (!d.present_ || d.sectors_ == 0) {
            atapi_error(0x02, 0x3A, 0x00);
            break;
        }
        std::vector<u8> v(8, 0);
        put_be32(v, 0, u32(d.sectors_ - 1));
        put_be32(v, 4, kAtapiSector);
        atapi_data_in(std::move(v));
        break;
    }

    case 0x28:   // READ(10)
    case 0xA8:   // READ(12)
    case 0xBE: { // READ CD
        const u32 lba_ = cdb_lba(p, 2, 4);
        u32 count;
        if (op == 0x28) count = (u32(p[7]) << 8) | p[8];
        else if (op == 0xA8) count = (u32(p[6]) << 24) | (u32(p[7]) << 16) |
                                    (u32(p[8]) << 8) | p[9];
        else count = (u32(p[6]) << 16) | (u32(p[7]) << 8) | p[8];
        if (count == 0) {
            atapi_complete();
            break;
        }
        if (!d.present_ || d.sectors_ == 0 || u64(lba_) + count > d.sectors_) {
            atapi_error(0x05, 0x21, 0x00);
            break;
        }

        if (op != 0xBE) {
            // READ(10/12) returns logical 2048-byte blocks.  CD-DA tracks
            // have no logical blocks; a real drive answers ILLEGAL MODE.
            const CdTrack* first = cd_track_at(lba_);
            if (!first || first->audio) {
                atapi_error(0x05, 0x64, 0x00);
                break;
            }
            std::vector<u8> out(size_t(count) * kAtapiSector, 0);
            if (!cd_read_user_range(lba_, count, out.data())) {
                atapi_error(0x05, 0x11, 0x00);
                break;
            }
            atapi_data_in(std::move(out));
            break;
        }

        // READ CD (MMC-6 6.19).  CDB[1] bits 2..4 select the expected sector
        // type, CDB[9] the fields to return, CDB[10] the sub-channel data.
        const u8 expected = u8((p[1] >> 2) & 0x07);
        const bool want_sync = (p[9] & 0x80) != 0;
        const bool want_subheader = (p[9] & 0x40) != 0;
        const bool want_header = (p[9] & 0x20) != 0;
        const bool want_user = (p[9] & 0x10) != 0;
        const bool want_ecc = (p[9] & 0x08) != 0;
        const u8 c2_mode = u8((p[9] >> 1) & 0x03);
        const u8 subchannel = u8(p[10] & 0x07);
        bool failed = false;
        std::vector<u8> out;
        out.reserve(size_t(count) * 2352);
        auto append = [&](const u8* src, size_t n) {
            out.insert(out.end(), src, src + n);
        };
        auto fail = [&](u8 asc) {
            atapi_error(0x05, asc, 0x00);
            failed = true;
        };
        // Sequential 2352-byte reads keep one file handle per contiguous
        // track run; raw-mode QCDROM reads can span hundreds of sectors.
        const CdTrack* stream_track = nullptr;
        std::ifstream stream;
        u32 stream_lba = 0;
        std::vector<u8> raw;
        for (u32 i = 0; i < count && !failed; ++i) {
            const u32 cur = lba_ + i;
            const CdTrack* t = cd_track_at(cur);
            if (!t) {
                fail(0x21);
                break;
            }
            if (t != stream_track) {
                stream.close();
                stream.clear();
                stream.open(t->path, std::ios::binary);
                if (!stream) {
                    fail(0x11);
                    break;
                }
                stream_track = t;
                stream_lba = 0;
            }
            if (stream_lba != cur) {
                stream.seekg(std::streamoff(t->file_offset +
                                            u64(cur - t->start_lba) * t->sector_size));
                if (!stream) {
                    fail(0x11);
                    break;
                }
            }
            raw.assign(t->sector_size, 0);
            stream.read(reinterpret_cast<char*>(raw.data()), std::streamsize(raw.size()));
            if (stream.gcount() != std::streamsize(raw.size())) {
                fail(0x11);
                break;
            }
            stream_lba = cur + 1;
            const bool audio = t->audio;
            const bool raw2352 = t->sector_size == 2352;
            const bool raw2336 = t->sector_size == 2336;
            bool form2 = false;
            if (t->mode2) {
                if (raw2352 && raw.size() >= 19) form2 = (raw[18] & 0x20) != 0;
                else if (raw2336 && raw.size() >= 3) form2 = (raw[2] & 0x20) != 0;
            }
            const bool type_ok =
                expected == 0 ||
                (expected == 1 && audio) ||
                (expected == 2 && !audio && !t->mode2) ||
                (expected == 3 && !audio && t->mode2) ||
                (expected == 4 && !audio && t->mode2 && !form2) ||
                (expected == 5 && !audio && t->mode2 && form2);
            if (!type_ok) {
                fail(0x64); // illegal mode for this track
                break;
            }
            if (audio) {
                // CD-DA carries no sync/header/ECC structure: all 2352
                // bytes are the stereo S16 sample stream.
                if (raw.size() != 2352) {
                    fail(0x64);
                    break;
                }
                append(raw.data(), raw.size());
            } else {
                if (want_sync) {
                    if (!raw2352) { fail(0x64); break; }
                    append(raw.data(), 12);
                }
                if (want_header) {
                    if (!raw2352) { fail(0x64); break; }
                    append(raw.data() + 12, 4);
                }
                if (want_subheader && t->mode2) {
                    if (raw2352) append(raw.data() + 16, 8);
                    else if (raw2336) append(raw.data(), 8);
                }
                if (want_user) {
                    if (expected == 3 && t->mode2) {
                        if (raw2352) append(raw.data() + 16, 2336);
                        else if (raw2336) append(raw.data(), 2336);
                        else { fail(0x64); break; }
                    } else if (t->sector_size == 2048) {
                        append(raw.data(), 2048);
                    } else if (raw2352) {
                        if (t->mode2) append(raw.data() + 24, form2 ? 2324 : 2048);
                        else append(raw.data() + 16, 2048);
                    } else if (raw2336) {
                        if (t->mode2) append(raw.data() + 8, form2 ? 2324 : 2048);
                        else append(raw.data(), 2048);
                    }
                }
                if (want_ecc) {
                    if (raw2352) {
                        if (!t->mode2) append(raw.data() + 2064, 288);
                        else if (form2) append(raw.data() + 2348, 4);
                        else append(raw.data() + 2072, 280);
                    } else if (raw2336) {
                        if (form2) append(raw.data() + 2332, 4);
                        else append(raw.data() + 2056, 280);
                    }
                }
            }
            if (c2_mode) {
                const size_t c2 = c2_mode == 2 ? 296 : 294;
                out.insert(out.end(), c2, 0);
            }
            if (subchannel) {
                const size_t n = subchannel == 2 ? 16 : 96;
                out.insert(out.end(), n, 0);
            }
        }
        if (!failed) atapi_data_in(std::move(out));
        break;
    }

    case 0x43: { // READ TOC/PMA/ATIP
        const bool use_msf = (p[1] & 0x02) != 0;
        // SFF-8020i (ATAPI 1.2) carries the Format in bits 7:6 of byte 9 and
        // leaves byte 2 reserved; MMC moved it to the low nibble of byte 2 and
        // turned byte 9 into the Control byte.  OAKCDROM.SYS builds the ATAPI
        // 1.2 packet: 43h 02h 00h ... 0Ch 40h asks for the multi-session format
        // with a 12-byte allocation, and its transfer loop stops only when
        // TOC Data Length + 2 bytes have arrived.  Answered as format 0 that
        // reply claims 18 bytes, the loop reports a premature completion and
        // DOS ends up with "CDR101: Not Ready" on the first disc access.
        // MMC hosts leave bits 7:6 of the Control byte clear, so the ATAPI 1.2
        // field is consulted only when byte 2 asks for format 0.
        const u8 format = (p[2] & 0x0F) != 0 ? u8(p[2] & 0x0F) : u8((p[9] >> 6) & 0x03);
        const size_t alloc = size_t(p[7]) << 8 | p[8];
        const auto& tracks = d.cd_.tracks;
        const u8 first_track = tracks.empty() ? 1 : u8(tracks.front().number);
        const u8 last_track = tracks.empty() ? 1 : u8(tracks.back().number);
        const u8 start_track = p[6] ? p[6] : first_track;
        std::vector<u8> desc;
        auto address = [&](std::vector<u8>& out, u32 frames) {
            if (use_msf) {
                const u32 sec = (frames + 150) / 75;
                out.push_back(0x00); // zero field before M/S/F
                out.push_back(u8(sec / 60));
                out.push_back(u8(sec % 60));
                out.push_back(u8((frames + 150) % 75));
            } else {
                out.push_back(u8(frames >> 24));
                out.push_back(u8(frames >> 16));
                out.push_back(u8(frames >> 8));
                out.push_back(u8(frames));
            }
        };
        if (format == 1) {
            // MMC format 1 is multi-session info for the last closed
            // session, not a second copy of the format-0 track list.  QCDROM
            // and MSCDEX use it to find the first track of the session.
            const CdTrack* ft = tracks.empty() ? nullptr : &tracks.front();
            std::vector<u8> v = {0x00, 0x0A, 0x01, 0x01}; // length=10, sessions=1/1
            v.push_back(0x00); // reserved
            v.push_back(u8(0x10 | (ft ? (ft->audio ? (ft->preemphasis ? 0x01 : 0x00)
                                                       : 0x04) : 0x04)));
            v.push_back(ft ? u8(ft->number) : 1); // first track in last session
            v.push_back(0x00);
            address(v, ft ? ft->start_lba : 0);
            respond(std::move(v), alloc);
            break;
        }
        auto msf = [](u32 frames) {
            const u32 sec = (frames + 150) / 75;
            return std::array<u8, 3>{u8(sec / 60), u8(sec % 60),
                                     u8((frames + 150) % 75)};
        };
        auto add_desc = [&](u8 track, u32 frames, u8 control) {
            desc.push_back(0x00);
            desc.push_back(u8(0x10 | (control & 0x0F))); // ADR=1, CONTROL
            desc.push_back(track);
            desc.push_back(0x00);
            if (use_msf) {
                auto m = msf(frames);
                desc.push_back(0x00); // zero field before M/S/F
                desc.insert(desc.end(), m.begin(), m.end());
            } else {
                desc.push_back(u8(frames >> 24));
                desc.push_back(u8(frames >> 16));
                desc.push_back(u8(frames >> 8));
                desc.push_back(u8(frames));
            }
        };
        for (const CdTrack& t : tracks) {
            if (t.number < start_track) continue;
            add_desc(u8(t.number), t.start_lba,
                     t.audio ? (t.preemphasis ? 0x01 : 0x00) : 0x04);
        }
        const u8 leadout_control =
            tracks.empty() ? 0x04 : (tracks.back().audio ? 0x00 : 0x04);
        add_desc(0xAA, u32(d.sectors_), leadout_control);
        std::vector<u8> v;
        const u16 length = u16(2 + desc.size());
        v.push_back(u8(length >> 8));
        v.push_back(u8(length));
        v.push_back(first_track);
        v.push_back(last_track);
        v.insert(v.end(), desc.begin(), desc.end());
        respond(std::move(v), alloc);
        break;
    }

    case 0x42: { // READ SUB-CHANNEL
        if (!d.present_ || d.sectors_ == 0) {
            atapi_error(0x02, 0x3A, 0x00);
            break;
        }
        const size_t alloc = size_t(p[7]) << 8 | p[8];
        const u8 format = u8(p[3] & 0x0F);
        const u32 lba_ = u32(d.cd_play_.pos / cd_sector_frames);
        const u32 idx = cd_track_index_at(lba_);
        const CdTrack* t = idx == ~u32(0) ? nullptr : &d.cd_.tracks[idx];
        auto msf7 = [](u32 frames) {
            const u32 sec = frames / 75;
            return std::array<u8, 3>{u8(sec / 60), u8(sec % 60), u8(frames % 75)};
        };
        std::vector<u8> sub;
        if (format == 0 || format == 1) { // current position
            sub.assign(12, 0);
            sub[0] = 0x01;
            sub[1] = u8(0x10 | (t ? (t->audio ? (t->preemphasis ? 0x01 : 0x00) : 0x04) : 0));
            sub[2] = t ? u8(t->number) : 0;
            sub[3] = t ? 0x01 : 0x00;
            const u32 rel = t && lba_ >= t->start_lba ? lba_ - t->start_lba : 0;
            if (p[1] & 0x02) { // MSF address format
                const auto abs = msf7(lba_ + 150);
                sub[4] = 0x00;
                sub[5] = abs[0];
                sub[6] = abs[1];
                sub[7] = abs[2];
                const auto rel_msf = msf7(rel);
                sub[8] = 0x00;
                sub[9] = rel_msf[0];
                sub[10] = rel_msf[1];
                sub[11] = rel_msf[2];
            } else { // LBA address format
                sub[4] = u8(lba_ >> 24);
                sub[5] = u8(lba_ >> 16);
                sub[6] = u8(lba_ >> 8);
                sub[7] = u8(lba_);
                sub[8] = u8(rel >> 24);
                sub[9] = u8(rel >> 16);
                sub[10] = u8(rel >> 8);
                sub[11] = u8(rel);
            }
        } else if (format == 2) { // media catalog number (none present)
            sub.assign(12, 0);
            sub[0] = 0x02;
            sub[1] = 0x10;
        } else if (format == 3) { // ISRC (none present)
            sub.assign(12, 0);
            sub[0] = 0x03;
            sub[1] = 0x10;
        }
        std::vector<u8> v(4, 0);
        v[1] = cd_audio_status(d.cd_play_);
        v[2] = u8(sub.size() >> 8);
        v[3] = u8(sub.size());
        v.insert(v.end(), sub.begin(), sub.end());
        respond(std::move(v), alloc);
        break;
    }

    case 0x44: { // READ HEADER
        if (!d.present_ || d.sectors_ == 0) {
            atapi_error(0x02, 0x3A, 0x00);
            break;
        }
        const size_t alloc = size_t(p[7]) << 8 | p[8];
        const u32 lba_ = u32(d.cd_play_.pos / cd_sector_frames);
        std::vector<u8> v(8, 0);
        v[1] = 0x06;
        v[3] = cd_audio_status(d.cd_play_);
        const u32 sec = (lba_ + 150) / 75;
        v[5] = u8(sec / 60);
        v[6] = u8(sec % 60);
        v[7] = u8((lba_ + 150) % 75);
        respond(std::move(v), alloc);
        break;
    }

    case 0x46: { // GET CONFIGURATION
        const size_t alloc = size_t(p[7]) << 8 | p[8];
        std::vector<u8> features;
        auto add_feature = [&](u16 code, u8 version, const std::vector<u8>& extra) {
            features.push_back(u8(code >> 8));
            features.push_back(u8(code));
            features.push_back(version);
            features.push_back(u8(extra.size()));
            features.insert(features.end(), extra.begin(), extra.end());
        };
        // Profile list: one profile, 0x0008 (CD-ROM), big-endian.
        add_feature(0x0000, 0x03, {0x00, 0x08, 0x00, 0x00});
        add_feature(0x0001, 0x03, {0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00});
        add_feature(0x0003, 0x03, {0x01, 0x00, 0x00, 0x00});
        add_feature(0x0008, 0x03, {0x00, 0x00, 0x00, 0x00});
        std::vector<u8> v(8, 0);
        const u32 len = u32(4 + features.size());
        put_be32(v, 0, len);
        v[6] = 0x00;
        v[7] = u8(d.sectors_ ? 0x08 : 0x00);
        v.insert(v.end(), features.begin(), features.end());
        respond(std::move(v), alloc);
        break;
    }

    case 0xBB: // SET CD-ROM SPEED
        d.atapi_speed_ = p[2] ? p[2] : 1;
        atapi_complete();
        break;

    case 0x45: { // PLAY AUDIO(10)
        if (!d.present_ || d.sectors_ == 0) {
            atapi_error(0x02, 0x3A, 0x00);
            break;
        }
        const u32 start = cdb_lba(p, 2, 4);
        const u32 length = (u32(p[7]) << 8) | p[8];
        if (length != 0 && start != 0xFFFFFFFFu && start >= d.sectors_)
            atapi_error(0x05, 0x21, 0x00);
        else if (!cd_play(start, length))
            atapi_error(0x05, 0x64, 0x00);
        else
            atapi_complete();
        break;
    }

    case 0xA5: { // PLAY AUDIO(12)
        if (!d.present_ || d.sectors_ == 0) {
            atapi_error(0x02, 0x3A, 0x00);
            break;
        }
        const u32 start = cdb_lba(p, 2, 4);
        const u32 length = cdb_lba(p, 6, 4);
        if (length != 0 && start != 0xFFFFFFFFu && start >= d.sectors_)
            atapi_error(0x05, 0x21, 0x00);
        else if (!cd_play(start, length))
            atapi_error(0x05, 0x64, 0x00);
        else
            atapi_complete();
        break;
    }

    case 0x47: { // PLAY AUDIO MSF
        if (!d.present_ || d.sectors_ == 0) {
            atapi_error(0x02, 0x3A, 0x00);
            break;
        }
        auto to_lba = [](u8 m, u8 s, u8 f) -> u32 {
            const u32 frames = (u32(m) * 60 + s) * 75 + f;
            return frames > 150 ? frames - 150 : 0;
        };
        const bool start_current = p[3] == 0xFF && p[4] == 0xFF && p[5] == 0xFF;
        u32 start = start_current ? 0 : to_lba(p[3], p[4], p[5]);
        if (start_current) {
            if (!d.cd_play_.active) {
                atapi_error(0x05, 0x2C, 0x00);
                break;
            }
            start = u32(d.cd_play_.pos / cd_sector_frames);
        }
        const bool end_leadout = p[6] == 0xFF && p[7] == 0xFF && p[8] == 0xFF;
        const u32 end = end_leadout ? u32(d.sectors_) : to_lba(p[6], p[7], p[8]);
        const u32 length = end > start ? end - start : 0;
        if (!cd_play(start, length))
            atapi_error(0x05, 0x64, 0x00);
        else
            atapi_complete();
        break;
    }

    case 0x4B: // PAUSE/RESUME
        if (d.cd_play_.active) {
            d.cd_play_.paused = (p[8] & 0x01) == 0;
            if (d.cd_play_.paused) clear_cd_output(cd_play_);
            else d.cd_play_.completed = false;
            atapi_complete();
        } else {
            atapi_error(0x05, 0x2C, 0x00); // command sequence error
        }
        break;

    case 0x4E: // STOP PLAY/SCAN
        cd_stop(false);
        atapi_complete();
        break;

    case 0x1B: // START STOP UNIT
        if (!(p[4] & 0x01)) cd_stop(false);
        atapi_complete();
        break;

    case 0x1E: // PREVENT ALLOW MEDIUM REMOVAL
    case 0x0B: // SEEK(6)
    case 0x2B: // SEEK(10), used by QCDROM before CD-DA playback
    case 0x2F: // VERIFY(10)
    case 0x15: // MODE SELECT(6)
    case 0x55: // MODE SELECT(10)
    case 0x35: // SYNCHRONIZE CACHE
    case 0x4A: // GET EVENT STATUS NOTIFICATION
    case 0x51: // READ DISC INFORMATION
    case 0x52: // READ TRACK INFORMATION
        if (op == 0x4A) {
            std::vector<u8> v = {0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00};
            respond(std::move(v), size_t(p[7]) << 8 | p[8]);
        } else {
            atapi_complete();
        }
        break;

    default:
        atapi_error(0x05, 0x20, 0x00); // invalid command operation code
        break;
    }
}

// ---------------------------------------------------------------------------
// I/O
// ---------------------------------------------------------------------------

void AtaDevice::advance_cd_audio(u64 cpu_cycles) {
    CdPlayback& p = cd_play_;
    if (!p.active || p.paused || clock_hz_ == 0) return;

    // Split whole seconds from the remainder to keep even large tick batches
    // within the integer range. No floating-point rounding at sector edges.
    const u64 total = p.clock_remainder + (cpu_cycles % clock_hz_) * cd_sample_rate;
    u64 frames = (cpu_cycles / clock_hz_) * cd_sample_rate + total / clock_hz_;
    p.clock_remainder = total % clock_hz_;
    while (frames != 0 && p.pos < p.end) {
        const u64 lba = p.pos / cd_sector_frames;
        const u32 offset = u32(p.pos % cd_sector_frames);
        if (p.cached_lba != lba) {
            const CdTrack* t = cd_track_at(u32(lba));
            if (!t || !t->audio) {
                cd_stop(true);
                return;
            }
            if (!cd_read_raw(u32(lba), p.cache) || p.cache.size() != cd_sector_frames * 4) {
                cd_stop(false);
                return;
            }
            p.cached_lba = lba;
        }
        const u64 count = std::min({frames, u64(cd_sector_frames - offset), p.end - p.pos});
        for (u64 i = 0; i < count; ++i) {
            const size_t idx = size_t(offset + i) * 4;
            const i16 l = i16(u16(p.cache[idx]) | (u16(p.cache[idx + 1]) << 8));
            const i16 r = i16(u16(p.cache[idx + 2]) | (u16(p.cache[idx + 3]) << 8));
            if (p.samples.size() == cd_queue_frames) {
                // A missing/slow host consumer cannot accumulate an unlimited
                // history. Keep the most recent frames and restart resampling.
                p.samples.pop_front();
                p.mix_phase = 0;
            }
            p.samples.push_back({l, r});
        }
        p.pos += count;
        frames -= count;
        if (p.pos == p.end) break;
        if (p.pos % cd_sector_frames == 0) {
            const CdTrack* next = cd_track_at(u32(p.pos / cd_sector_frames));
            if (!next || !next->audio) {
                cd_stop(true);
                return;
            }
        }
    }
    // Completion is a drive event, including when the final sample is exactly
    // on this tick's boundary. Preserve that sample in the output queue.
    if (p.pos == p.end) cd_stop(true);
}

void AtaDevice::write_command(u8 command) {
    AtaDevice& d = *this;

    if (std::getenv("OLDBOX_ATA_TRACE"))
        std::fprintf(stderr, "ATA cmd %02x present=%d\n", command, int(present_));
    d.command_ = command;
    d.error_ = 0;
    d.lba48_ = false;
    d.drq_ = false;
    d.atapi_phase_cmd_ = false;
    d.atapi_phase_data_ = false;
    d.phase_ = Phase::idle;
    d.buffer_.clear();
    d.buf_pos_ = 0;

    if (!d.present_) {
        // A missing drive does not assert DRQ or IRQ; status reads as 0.
        return;
    }

    const u8 f = d.feature_;
    switch (command) {
    case 0x00: // NOP
        raise_intrq(kCommandLatency);
        break;
    case 0x08: // DEVICE RESET
        reset_registers();
        raise_intrq(kCommandLatency);
        break;
    case 0x20: case 0x21: // READ SECTOR(S), with/without retry
        if (d.atapi_) abort_ata_command();
        else start_ata_read(false, false);
        break;
    case 0x24: // READ SECTOR(S) EXT
        if (d.atapi_) abort_ata_command();
        else start_ata_read(true, false);
        break;
    case 0x30: case 0x31: // WRITE SECTOR(S)
        if (d.atapi_) abort_ata_command();
        else start_ata_write(false, false);
        break;
    case 0x34: // WRITE SECTOR(S) EXT
        if (d.atapi_) abort_ata_command();
        else start_ata_write(true, false);
        break;
    case 0xC4: // READ MULTIPLE
        if (d.atapi_) abort_ata_command();
        else start_ata_read(false, true);
        break;
    case 0x29: // READ MULTIPLE EXT
        if (d.atapi_) abort_ata_command();
        else start_ata_read(true, true);
        break;
    case 0xC5: // WRITE MULTIPLE
        if (d.atapi_) abort_ata_command();
        else start_ata_write(false, true);
        break;
    case 0x39: // WRITE MULTIPLE EXT
        if (d.atapi_) abort_ata_command();
        else start_ata_write(true, true);
        break;
    case 0x40: case 0x41: { // READ VERIFY SECTOR(S)
        d.lba48_ = false;
        const u64 lba = selected_lba();
        const u32 count = selected_count(false);
        if (lba == ~u64(0) || lba > d.sectors_ || u64(count) > d.sectors_ - lba)
            abort_command(kErrIdnf);
        else
            raise_intrq(kCommandLatency);
        break;
    }
    case 0x42: { // READ VERIFY SECTOR(S) EXT
        d.lba48_ = true;
        const u64 lba = selected_lba();
        const u32 count = selected_count(true);
        if (lba == ~u64(0) || lba > d.sectors_ || u64(count) > d.sectors_ - lba)
            abort_command(kErrIdnf);
        else
            raise_intrq(kCommandLatency);
        break;
    }
    case 0x70: { // SEEK
        d.lba48_ = false;
        const u64 lba = selected_lba();
        if (lba == ~u64(0) || lba >= d.sectors_) abort_command(kErrIdnf);
        else raise_intrq(kCommandLatency);
        break;
    }
    case 0x90: { // EXECUTE DEVICE DIAGNOSTIC
        // The diagnostic ends with code 01h ("no error") in the Error
        // registers of both devices, exactly like a hardware reset.
        reset_registers();
        if (peer_) peer_->reset_registers();
        raise_intrq(kCommandLatency);
        break;
    }
    case 0x91: { // INITIALIZE DEVICE PARAMETERS
        const u32 spt = d.sector_count_ ? d.sector_count_ : 63;
        const u32 heads = (u32(d.device_ & 0x0F) + 1);
        if (spt < 1 || spt > 255 || heads < 1 || heads > 16) {
            abort_command();
            break;
        }
        d.spt_ = spt;
        d.heads_ = heads;
        if (d.sectors_) {
            u64 cyl = (d.sectors_ + u64(heads) * spt - 1) / (u64(heads) * spt);
            if (cyl == 0) cyl = 1;
            if (cyl > 16383) cyl = 16383;
            d.cylinders_ = u32(cyl);
        }
        build_identify(false);
        raise_intrq(kCommandLatency);
        break;
    }
    case 0xC6: { // SET MULTIPLE MODE
        const u32 m = d.sector_count_;
        if (m != 0 && (m == 1 || m == 2 || m == 4 || m == 8 || m == 16)) {
            d.multiple_sectors_ = m ? m : 1;
            d.identify_[47] = u16(0x0110 | ((d.multiple_sectors_ & 0x1F) << 8));
            d.identify_[59] = u16(0x0010 | ((d.multiple_sectors_ & 0x1F) << 8));
            raise_intrq(kCommandLatency);
        } else {
            abort_command();
        }
        break;
    }
    case 0xE7: // FLUSH CACHE
    case 0xEA: // FLUSH CACHE EXT
        flush();
        // The post-reset diagnostic code 01h is not a command failure.
        if (d.error_ != 0x00 && d.error_ != 0x01) abort_command();
        else raise_intrq(kCommandLatency);
        break;
    case 0xE0: // STANDBY IMMEDIATE
    case 0xE2: // STANDBY
        d.standby_ = true;
        raise_intrq(kCommandLatency);
        break;
    case 0xE1: // IDLE IMMEDIATE
    case 0xE3: // IDLE
    case 0xE6: // SLEEP
        d.standby_ = (command == 0xE6);
        raise_intrq(kCommandLatency);
        break;
    case 0xE5: // CHECK POWER MODE
        d.sector_count_ = d.standby_ ? 0xFF : 0x00;
        raise_intrq(kCommandLatency);
        break;
    case 0xEF: { // SET FEATURES
        switch (f) {
        case 0x01: case 0x81: // 8-bit transfer
        case 0x02: case 0x82: // write cache enable/disable
        case 0x55: case 0xAA: // read look-ahead
        case 0x05:            // advanced power management
        case 0x66: case 0xCC: // revert to defaults
            if (f == 0x02) {
                d.write_cache_ = true;
                d.identify_[85] |= 0x0020;
            }
            if (f == 0x82) {
                d.write_cache_ = false;
                d.identify_[85] &= u16(~0x0020);
            }
            raise_intrq(kCommandLatency);
            break;
        case 0x03: { // SET TRANSFER MODE (ATA-4 8.44.2)
            const u8 mode = d.sector_count_;
            if ((mode & 0xF8) == 0x08) {
                const u8 pio = mode & 0x07;
                if (pio > 4) {
                    abort_command();
                    break;
                }
                d.pio_mode_ = pio;
                build_identify(d.atapi_);
                raise_intrq(kCommandLatency);
            } else if ((mode & 0xF8) == 0x20) {
                // Multiword DMA modes 0-2, the set words 62/63 advertise; a
                // selected mode replaces a previously selected one.
                const u8 m = mode & 0x07;
                if (m > 2) {
                    abort_command();
                    break;
                }
                d.mwdma_mode_ = m;
                d.udma_mode_ = kNoDmaMode;
                build_identify(d.atapi_);
                raise_intrq(kCommandLatency);
            } else if ((mode & 0xF8) == 0x40) {
                // Ultra DMA modes 0-2 (60 ns strobe = 33 MB/s at mode 2),
                // the set word 88 advertises.
                const u8 m = mode & 0x07;
                if (m > 2) {
                    abort_command();
                    break;
                }
                d.udma_mode_ = m;
                d.mwdma_mode_ = kNoDmaMode;
                build_identify(d.atapi_);
                raise_intrq(kCommandLatency);
            } else {
                abort_command();
            }
            break;
        }
        default:
            abort_command();
            break;
        }
        break;
    }
    case 0xF8: { // READ NATIVE MAX ADDRESS
        const u64 last = d.sectors_ ? d.sectors_ - 1 : 0;
        d.lba_low_ = u8(last);
        d.lba_mid_ = u8(last >> 8);
        d.lba_high_ = u8(last >> 16);
        d.device_ = u8((d.device_ & 0xF0) | ((last >> 24) & 0x0F));
        raise_intrq(kCommandLatency);
        break;
    }
    case 0x27: { // READ NATIVE MAX ADDRESS EXT
        const u64 last = d.sectors_ ? d.sectors_ - 1 : 0;
        d.lba_low_ = u8(last);
        d.lba_low_hi_ = u8(last >> 24);
        d.lba_mid_ = u8(last >> 8);
        d.lba_mid_hi_ = u8(last >> 32);
        d.lba_high_ = u8(last >> 16);
        d.lba_high_hi_ = u8(last >> 40);
        raise_intrq(kCommandLatency);
        break;
    }
    case 0xEC: // IDENTIFY DEVICE
        if (d.atapi_) abort_ata_command();
        else start_identify(false);
        break;
    case 0xA1: // IDENTIFY PACKET DEVICE
        if (d.atapi_) start_identify(true);
        else abort_command();
        break;
    case 0xA0: { // PACKET
        if (!d.atapi_) {
            abort_command();
            break;
        }
        // The byte count the host wrote before the command is the largest
        // DRQ data block it accepts (0 decodes as 65536).  The device must
        // not transfer more per block; QCDROM, for example, sets 0x0800 and
        // validates the read-back value after the command packet.
        d.atapi_bc_limit_ = u16((u16(d.lba_high_) << 8) | d.lba_mid_);
        if (d.atapi_bc_limit_ == 0) d.atapi_bc_limit_ = 0xFFFF;
        // Feature bit 0 selects the DMA protocol for the data phase
        // (SFF-8090 8.1.4); the device aborts when no DMA transfer mode has
        // been selected (ATA-4 8.18.5).
        d.atapi_dma_cmd_ = (d.feature_ & 0x01) != 0;
        if (d.atapi_dma_cmd_ && d.mwdma_mode_ == kNoDmaMode && d.udma_mode_ == kNoDmaMode) {
            abort_command();
            break;
        }
        atapi_command();
        break;
    }
    case 0xC8: case 0xC9: // READ DMA (with/without retry)
        if (d.atapi_) abort_ata_command();
        else start_ata_dma(true, false);
        break;
    case 0xCA: case 0xCB: // WRITE DMA (with/without retry)
        if (d.atapi_) abort_ata_command();
        else start_ata_dma(false, false);
        break;
    case 0x25: // READ DMA EXT
        if (d.atapi_) abort_ata_command();
        else start_ata_dma(true, true);
        break;
    case 0x35: // WRITE DMA EXT
        if (d.atapi_) abort_ata_command();
        else start_ata_dma(false, true);
        break;
    default:
        if (d.atapi_) abort_ata_command();
        else abort_command();
        break;
    }
}

// ---------------------------------------------------------------------------
// ATAPI
// ---------------------------------------------------------------------------

bool AtaDevice::persist_sectors(u64 lba, const u8* data, u32 count) {
    AtaDevice& d = *this;

    // Write the completed block back to the image in place.  Keep the host
    // stream open for the lifetime of the controller: opening a 500 MiB
    // image and flushing it for every 512-byte PIO block turns Windows 95's
    // first boot into an I/O storm (the ATA profiler then shows ~100%).
    // The in-memory copy remains authoritative; a failed host write falls
    // back to flush().
    if (d.atapi_ || d.path_.empty() || count == 0) return false;
    std::fstream& io = host_file_;
    if (!io.is_open()) {
        io.open(d.path_, std::ios::binary | std::ios::in | std::ios::out);
        if (!io) return false;
    }
    io.seekp(std::streamoff(lba * 512ull));
    io.write(reinterpret_cast<const char*>(data), std::streamsize(count) * 512);
    io.flush();
    return bool(io);
}

// ---------------------------------------------------------------------------
// Construction, clocks, INTRQ
// ---------------------------------------------------------------------------

AtaDevice::AtaDevice() {
    pio_mode_ = 4;
    heads_ = 16;
    spt_ = 63;
    multiple_sectors_ = 1;
    sector_size_ = 512;
}

AtaDevice::~AtaDevice() {
    if (dirty_) flush();
    close_host_file();
}

void AtaDevice::tick(u64 now) { now_ = now; }

void AtaDevice::raise_intrq(u64 latency) {
    intrq_pending_ = true;
    if (intrq_due_at_ == 0) intrq_due_at_ = now_ + latency;
    if (intrq_listener_) intrq_listener_();
}

void AtaDevice::clear_intrq(bool notify) {
    intrq_pending_ = false;
    intrq_due_at_ = 0;
    if (notify && intrq_listener_) intrq_listener_();
}

void AtaDevice::set_cd_cycle_source(std::function<u64()> source) {
    cd_cycle_source_ = std::move(source);
    rebase_cd_source();
}

void AtaDevice::rebase_cd_source() {
    if (cd_cycle_source_) cd_last_cycle_ = cd_cycle_source_();
}

void AtaDevice::sync_cd_audio() {
    if (!cd_cycle_source_) return;
    const u64 now = cd_cycle_source_();
    const u64 elapsed = now >= cd_last_cycle_ ? now - cd_last_cycle_ : 0;
    cd_last_cycle_ = now;
    advance_cd_audio(elapsed);
}

void AtaDevice::rescale_cd_clock(u64 new_hz, u64 old_hz) {
    cd_play_.clock_remainder = cd_play_.clock_remainder * new_hz / old_hz;
    if (cd_play_.clock_remainder >= new_hz) cd_play_.clock_remainder %= new_hz;
}

// ---------------------------------------------------------------------------
// Task file (the cable-facing register window)
// ---------------------------------------------------------------------------

u8 AtaDevice::task_read8(u16 reg, bool high) {
    switch (reg) {
    case 0:
        return data_read8();
    case 1:
        return present_ ? error_ : 0x00;
    case 2:
        return high ? sector_count_hi_ : sector_count_;
    case 3:
        return high ? lba_low_hi_ : lba_low_;
    case 4:
    case 5:
        // During an ATAPI data-in phase the byte count registers report the
        // rest of the current DRQ data block; the host driver reads them to
        // size its transfer loop.  ATA commands keep the plain register file
        // semantics (the same registers also store the LBA48 high halves).
        if (!high && atapi_ && phase_ == Phase::atapi_in && drq_) {
            const u16 bc = u16(std::min<u32>(atapi_batch_bytes(), 0xFFFF));
            return reg == 4 ? u8(bc & 0xff) : u8(bc >> 8);
        }
        return reg == 4 ? (high ? lba_mid_hi_ : lba_mid_)
                        : (high ? lba_high_hi_ : lba_high_);
    case 6: {
        const u64 l = selected_lba();
        const u8 head = lba_mode_ || lba48_ ? u8((l >> 24) & 0x0F) : u8(device_ & 0x0F);
        return u8(0xA0 | (unit_ ? 0x10 : 0x00) |
                  ((lba_mode_ || lba48_) ? 0x40 : 0x00) | head);
    }
    case 7:
        return status_read();
    default:
        return 0xFF;
    }
}

void AtaDevice::task_write8(u16 reg, u8 value, bool high) {
    switch (reg) {
    case 0:
        data_write8(value);
        break;
    case 1:
        feature_ = value;
        break;
    case 2:
        if (high) sector_count_hi_ = value;
        else sector_count_ = value;
        break;
    case 3:
        if (high) lba_low_hi_ = value;
        else lba_low_ = value;
        break;
    case 4:
        if (high) lba_mid_hi_ = value;
        else lba_mid_ = value;
        break;
    case 5:
        if (high) lba_high_hi_ = value;
        else lba_high_ = value;
        break;
    case 6:
        device_ = value;
        lba_mode_ = (value & 0x40) != 0;
        break;
    case 7:
        write_command(value);
        break;
    default:
        break;
    }
}

u8 AtaDevice::status_read() {
    const u8 s = drive_status();
    if ((s & ST_BSY) == 0) clear_intrq();
    return s;
}

// The Device Control register write reaches both devices on the cable;
// SRST resets the register file and negates INTRQ, nIEN is latched.
void AtaDevice::control_write(u8 value) {
    nien_ = (value & 0x02) != 0;
    if ((value & 0x04) != 0) {
        reset_registers();
        clear_intrq();
    }
}

// ---------------------------------------------------------------------------
// Data register window
// ---------------------------------------------------------------------------

u8 AtaDevice::data_read8() {
    if (!present_) return 0xFF;
    if (drq_ && data_in_) return read_data_byte();
    return 0x00;
}

u16 AtaDevice::data_read16() {
    if (!present_) return 0xFFFF;
    const u8 lo = read_data_byte();
    const u8 hi = read_data_byte();
    return u16(lo) | (u16(hi) << 8);
}

u32 AtaDevice::data_read32() {
    if (!present_) return 0xFFFFFFFFu;
    u32 v = 0;
    for (int i = 0; i < 4; ++i) v |= u32(read_data_byte()) << (i * 8);
    return v;
}

void AtaDevice::data_write8(u8 value) { write_data_byte(value); }

void AtaDevice::data_write16(u16 value) {
    write_data_byte(u8(value));
    write_data_byte(u8(value >> 8));
}

void AtaDevice::data_write32(u32 value) {
    for (int i = 0; i < 4; ++i) write_data_byte(u8(value >> (8 * i)));
}

// ---------------------------------------------------------------------------
// Media
// ---------------------------------------------------------------------------

bool AtaDevice::attach(const std::string& path, bool atapi) {
    std::vector<u8> data;
    try {
        data = read_file(path);
    } catch (const Error&) {
        return false;
    }
    path_ = path;
    data_ = std::move(data);
    present_ = true;
    atapi_ = atapi;
    removable_ = atapi;
    dirty_ = false;
    sector_size_ = 512;
    sectors_ = data_.size() / 512;
    lba_mode_ = false;
    lba48_ = false;
    error_ = 0;
    drq_ = false;
    phase_ = Phase::idle;
    reset_registers();
    recompute_geometry();
    build_identify(atapi);
    return true;
}

bool AtaDevice::mount_disc(const std::string& image_path) {
    std::string ext = std::filesystem::path(image_path).extension().string();
    ext = upper_ascii(std::move(ext));
    if (ext == ".CUE") return load_cue(image_path);
    if (ext == ".BIN") {
        // Prefer a sibling sheet: the raw .bin alone has no track table.
        std::filesystem::path cue = std::filesystem::path(image_path);
        cue.replace_extension(".cue");
        std::error_code ec;
        if (std::filesystem::exists(cue, ec) && load_cue(cue.string())) return true;
        cue.replace_extension(".CUE");
        if (std::filesystem::exists(cue, ec) && load_cue(cue.string())) return true;
        if (load_raw_bin(image_path)) return true;
        // Fall through: a .bin holding a plain 2048-byte ISO image.
    }
    return load_iso(image_path);
}

bool AtaDevice::eject_media() {
    if (!atapi_) return false;
    path_.clear();
    data_.clear();
    data_.shrink_to_fit();
    cd_.tracks.clear();
    cd_.leadout_lba = 0;
    cd_.bytes = 0;
    cd_play_ = CdPlayback{};
    sectors_ = 0;
    // The drive itself stays attached to the channel: only the medium is
    // gone, so IDENTIFY/INQUIRY keep working while TUR reports 02/3A/00.
    present_ = true;
    dirty_ = false;
    reset_registers();
    build_identify(true);
    return true;
}

void AtaDevice::flush() {
    if (!dirty_ || atapi_ || path_.empty()) return;
    try {
        write_file(path_, data_);
        dirty_ = false;
    } catch (const Error&) {
        error_ = kErrAbort;
    }
    close_host_file();
}

void AtaDevice::close_host_file() {
    if (host_file_.is_open()) {
        host_file_.flush();
        host_file_.close();
    }
}

bool AtaDevice::write_image_sector(u64 lba, const u8* in) {
    if (!present_ || atapi_ || lba >= sectors_) return false;
    write_image_bytes(lba, in);
    // Keep the host stream open for the lifetime of the device (see
    // persist_sectors); a failed host write falls back to flush().
    if (!persist_sectors(lba, in, 1)) {
        dirty_ = true;
        flush();
    }
    return true;
}

// ---------------------------------------------------------------------------
// CD-DA queries
// ---------------------------------------------------------------------------

u32 AtaDevice::track_number(u32 index) const {
    return index < cd_.tracks.size() ? cd_.tracks[index].number : 0;
}

bool AtaDevice::track_audio(u32 index) const {
    return index < cd_.tracks.size() && cd_.tracks[index].audio;
}

u32 AtaDevice::track_start(u32 index) const {
    return index < cd_.tracks.size() ? cd_.tracks[index].start_lba : 0;
}

u32 AtaDevice::track_length(u32 index) const {
    return index < cd_.tracks.size() ? cd_.tracks[index].end_lba - cd_.tracks[index].start_lba : 0;
}

bool AtaDevice::audio_playing() const { return cd_play_.active && !cd_play_.paused; }
bool AtaDevice::audio_paused() const { return cd_play_.active && cd_play_.paused; }
u32 AtaDevice::audio_lba() const { return u32(cd_play_.pos / cd_sector_frames); }

void AtaDevice::render_cd_audio(std::span<i16> out, u32 host_rate) {
    std::fill(out.begin(), out.end(), i16(0));
    if (out.size() < 2) return;
    CdPlayback& p = cd_play_;
    const u32 rate = host_rate ? host_rate : cd_sample_rate;
    if (p.mix_rate != rate) {
        if (p.mix_rate != 0) p.mix_phase = p.mix_phase * rate / p.mix_rate;
        p.mix_rate = rate;
    }
    const auto consume = [&]() {
        const size_t n = std::min(size_t(p.mix_phase / rate), p.samples.size());
        for (size_t i = 0; i < n; ++i) p.samples.pop_front();
        p.mix_phase -= u64(n) * rate;
    };
    consume();
    for (size_t i = 0; i + 1 < out.size() && !p.samples.empty(); i += 2) {
        const auto& frame = p.samples.front();
        out[i] = frame[0];
        out[i + 1] = frame[1];
        p.mix_phase += cd_sample_rate;
        consume();
    }
}

// ---------------------------------------------------------------------------
// Status summary
// ---------------------------------------------------------------------------

std::string AtaDevice::describe() const {
    if (!present_) return "empty";
    if (atapi_ && sectors_ == 0) return "ATAPI CD-ROM (tray empty)";
    std::string s = atapi_ ? "ATAPI CD-ROM " : "ATA ";
    s += atapi_ ? "OLDBOX VIRTUAL CD-ROM" : "OLDBOX VIRTUAL HDD";
    const u64 bytes = atapi_ ? cd_.bytes : data_.size();
    std::string dma;
    if (udma_mode_ != kNoDmaMode) dma = std::format(" UDMA{}", udma_mode_);
    else if (mwdma_mode_ != kNoDmaMode) dma = std::format(" MWDMA{}", mwdma_mode_);
    s += std::format(" {} ({} sectors, PIO{}{}, {:04x})",
                     format_bytes(bytes), sectors_, pio_mode_, dma, u32(identify_[0]));
    if (atapi_) {
        s += " CD-ROM";
        if (!cd_.tracks.empty()) {
            const u32 audio = u32(std::count_if(cd_.tracks.begin(), cd_.tracks.end(),
                [](const CdTrack& t) { return t.audio; }));
            s += std::format(" {} tracks/{} audio", cd_.tracks.size(), audio);
        }
        if (cd_play_.active) s += cd_play_.paused ? " (paused)" : " (playing)";
    }
    if (dirty_) s += " dirty";
    return s;
}

} // namespace oldbox
