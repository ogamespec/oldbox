#!/usr/bin/env python3
"""Build the MS-DOS 7 boot floppy used by run.bat option [11].

Windows 95 Setup's standard-mode DOS extender (DOSX) is happiest when it runs
under the DOS it was built for.  This tool builds a 1.44M floppy with
Microsoft's IO.SYS / MSDOS.SYS / COMMAND.COM from the OSR2 ISO, HIMEM.SYS,
QCDROM and MSCDEX.  It boots to an A:\\> prompt with the CD as D: and starts
the graphical setup.

The files are laid out on the Windows 95 CD as follows:

    WIN95/FORMAT.COM          carries the MSWIN4.1 boot-sector templates
    WIN95/PRECOPY1.CAB        command.com, winboot.sys (= IO.SYS)
    WIN95/WIN95_02.CAB        himem.sys, format.com

Only FORMAT.COM is a loose file; the DOS kernel and HIMEM.SYS sit inside
Quantum-compressed cabinets.  The tool therefore searches the whole ISO9660
tree, and when a file is only available inside a cabinet it extracts it with
the host's cabinet tool: ``expand.exe`` on Windows, ``cabextract`` elsewhere.

The MSWIN4.1 boot sector is patched to the 1.44M BPB and the FAT12 filesystem
is rebuilt from scratch.

Usage:
    python3 tools/make_msdos7_floppy.py
    python3 tools/make_msdos7_floppy.py --iso "C:\\Isos\\Windows95OSR2.iso" \
        --zip "download/DOS Drivers.zip" --out assets/floppy/msdos7-win95.img
"""
from __future__ import annotations

import argparse
import os
import shutil
import struct
import subprocess
import tempfile
import zipfile
from pathlib import Path, PurePosixPath

SECTOR = 2048
FLOPPY_SIZE = 1474560
BPS, SPC, RESERVED, FATS, ROOT_ENTRIES = 512, 1, 1, 2, 224
TOTAL_SECTORS = 2880
MEDIA = 0xF0
FAT_SIZE = 9

MSDOS_SYS = (
    b"[Paths]\r\n"
    b"WinDir=C:\\WINDOWS\r\n"
    b"WinBootDir=C:\\WINDOWS\r\n"
    b"HostWinBootDrv=C\r\n"
    b"[Options]\r\n"
    b"BootGUI=0\r\n"
    b"BootMulti=0\r\n"
    b"BootMenu=0\r\n"
)

CONFIG_SYS = (
    b"DEVICE=HIMEM.SYS\r\n"
    b"DOS=HIGH\r\n"
    b"FILES=40\r\n"
    b"BUFFERS=20\r\n"
    b"DEVICE=QCDROM.SYS /D:OLDBOX /UX\r\n"
    b"LASTDRIVE=Z\r\n"
)

AUTOEXEC_BAT = (
    b"@ECHO OFF\r\n"
    b"PROMPT $P$G\r\n"
    b"MSCDEX.EXE /D:OLDBOX /L:D\r\n"
    b"ECHO.\r\n"
    b"ECHO MS-DOS 7 + QCDROM + MSCDEX ready; CD is D:.\r\n"
    b"ECHO Type  D:  and then  SETUP  to install Windows 95.\r\n"
    b"ECHO.\r\n"
)


def u16(buf: bytes | bytearray, off: int) -> int:
    return struct.unpack_from("<H", buf, off)[0]


def u32(buf: bytes | bytearray, off: int) -> int:
    return struct.unpack_from("<I", buf, off)[0]


def default_iso() -> Path:
    """Return the usual Windows 95 image path on Windows or under WSL."""
    for candidate in (Path(r"C:\Isos\Windows95OSR2.iso"),
                      Path("/mnt/c/Isos/Windows95OSR2.iso")):
        if candidate.exists():
            return candidate
    return Path(r"C:\Isos\Windows95OSR2.iso")


def default_zip() -> Path:
    for candidate in (Path("download/DOS Drivers.zip"), Path("DOS Drivers.zip")):
        if candidate.exists():
            return candidate
    return Path("download/DOS Drivers.zip")


class Iso:
    """Minimal read-only ISO9660 reader (primary volume descriptor only)."""

    def __init__(self, path: Path):
        self.path = path
        self._f = path.open("rb")
        self._f.seek(16 * SECTOR)
        pvd = self._f.read(SECTOR)
        if pvd[1:6] != b"CD001":
            raise SystemExit(f"{path} has no ISO9660 primary volume descriptor")
        self.root = (u32(pvd, 158), u32(pvd, 166))

    def close(self) -> None:
        self._f.close()

    def read(self, extent: int, size: int) -> bytes:
        self._f.seek(extent * SECTOR)
        return self._f.read(size)

    def entries(self, extent: int, size: int):
        directory = self.read(extent, size)
        i = 0
        while i < len(directory):
            length = directory[i]
            if length == 0:
                i = (i // SECTOR + 1) * SECTOR
                continue
            record = directory[i:i + length]
            name_len = record[32]
            name = record[33:33 + name_len].decode("latin1").split(";")[0]
            if name not in ("\x00", "\x01"):
                yield name, u32(record, 2), u32(record, 10), record[25]
            i += length

    def walk(self, extent: int | None = None, size: int | None = None,
             prefix: str = ""):
        """Yield (path, extent, size, is_dir) for every entry in the tree."""
        if extent is None:
            extent, size = self.root
        for name, entry_extent, entry_size, flags in self.entries(extent, size):
            is_dir = bool(flags & 2)
            yield prefix + "/" + name, entry_extent, entry_size, is_dir
            if is_dir:
                yield from self.walk(entry_extent, entry_size, prefix + "/" + name)

    def find(self, name: str):
        """Return (extent, size) of the first file with this basename."""
        for path, extent, size, is_dir in self.walk():
            if not is_dir and PurePosixPath(path).name.upper() == name.upper():
                return extent, size
        return None


def cab_members(data: bytes) -> list[str]:
    """List the file names stored in a Microsoft cabinet."""
    if data[:4] != b"MSCF":
        raise SystemExit("not a Microsoft cabinet")
    coff_files = u32(data, 16)
    c_folders, c_files, flags = struct.unpack_from("<HHH", data, 26)
    pos = 36
    cb_cffolder = 0
    if flags & 0x0004:                    # RESERVE_PRESENT
        _, cb_cffolder, _ = struct.unpack_from("<HBB", data, pos)
        pos += 4

    def skip_string(p: int) -> int:
        return data.index(b"\x00", p) + 1

    if flags & 0x0001:                    # previous cabinet + disk name
        pos = skip_string(skip_string(pos))
    if flags & 0x0002:                    # next cabinet + disk name
        pos = skip_string(skip_string(pos))
    pos += c_folders * (8 + cb_cffolder)
    names = []
    pos = coff_files
    for _ in range(c_files):
        pos += 16
        end = data.index(b"\x00", pos)
        names.append(data[pos:end].decode("latin1"))
        pos = end + 1
    return names


def cab_tool() -> list[str] | None:
    """Return the host command used to unpack a cabinet, if any."""
    if os.name == "nt":
        expand = shutil.which("expand")
        return [expand] if expand else None
    cabextract = shutil.which("cabextract")
    return [cabextract] if cabextract else None


def extract_member(cab: bytes, member: str, work: Path) -> bytes:
    """Unpack one member of a cabinet with the host tool."""
    tool = cab_tool()
    if tool is None:
        raise SystemExit(
            "cannot unpack a cabinet: install `cabextract` (POSIX) or run on "
            "Windows where expand.exe is available")
    work.mkdir(parents=True, exist_ok=True)
    cab_path = work / "member.cab"
    cab_path.write_bytes(cab)
    out_dir = work / "out"
    out_dir.mkdir(exist_ok=True)
    if os.name == "nt":
        cmd = [*tool, str(cab_path), f"-F:{member}", str(out_dir)]
    else:
        cmd = [*tool, "-q", "-d", str(out_dir), str(cab_path)]
    result = subprocess.run(cmd, capture_output=True, text=True)
    if result.returncode != 0:
        raise SystemExit(f"cabinet extraction failed: {result.stderr.strip()}")
    for path in out_dir.iterdir():
        if path.name.upper() == member.upper():
            return path.read_bytes()
    raise SystemExit(f"{member} not extracted from cabinet")


def media_files(iso: Iso, work: Path) -> dict[str, bytes]:
    """Return IO.SYS, COMMAND.COM, HIMEM.SYS and FORMAT.COM from the ISO."""
    wanted = {
        "IO.SYS": ("IO.SYS", "WINBOOT.SYS"),
        "COMMAND.COM": ("COMMAND.COM",),
        "HIMEM.SYS": ("HIMEM.SYS",),
        "FORMAT.COM": ("FORMAT.COM",),
    }
    found: dict[str, bytes] = {}
    for target, aliases in wanted.items():
        for alias in aliases:
            hit = iso.find(alias)
            if hit is not None:
                found[target] = iso.read(*hit)
                print(f"  {target:<11} {alias} (ISO file)")
                break

    missing = [name for name in wanted if name not in found]
    if not missing:
        return found
    for path, extent, size, is_dir in iso.walk():
        if is_dir or not path.upper().endswith(".CAB"):
            continue
        cab = iso.read(extent, size)
        members = cab_members(cab)
        upper = {member.upper(): member for member in members}
        for target in list(missing):
            alias = next((a for a in wanted[target] if a in upper), None)
            if alias is None:
                continue
            print(f"  {target:<11} {upper[alias]} (from {path})")
            found[target] = extract_member(
                cab, upper[alias], work / Path(path).stem.upper())
            missing.remove(target)
        if not missing:
            break
    if missing:
        raise SystemExit("not found in ISO or its cabinets: " + ", ".join(missing))
    return found


def fat12_get(fat: bytearray, n: int) -> int:
    off = n + n // 2
    v = fat[off] | (fat[off + 1] << 8)
    return (v >> 4) & 0xFFF if n & 1 else v & 0xFFF


def fat12_set(fat: bytearray, n: int, value: int) -> None:
    off = n + n // 2
    old = fat[off] | (fat[off + 1] << 8)
    new = (old & 0x000F) | ((value & 0xFFF) << 4) if n & 1 else (old & 0xF000) | (value & 0xFFF)
    fat[off] = new & 0xFF
    fat[off + 1] = (new >> 8) & 0xFF


def find_boot_template(format_com: bytes) -> bytearray:
    """Return the MSWIN4.x floppy-capable boot sector stored in FORMAT.COM."""
    for i in range(len(format_com) - 512):
        b = format_com[i:i + 512]
        if b[0] == 0xEB and b[2] == 0x90 and b[3:11].startswith(b"MSWIN4") and b[510:512] == b"\x55\xaa":
            bps = u16(b, 11)
            total = u16(b, 19)
            if bps == 512 and total:
                return bytearray(b)
    raise SystemExit("no MSWIN4.x boot-sector template found in FORMAT.COM")


def zip_member(archive: zipfile.ZipFile, name: str) -> bytes:
    for member in archive.namelist():
        if PurePosixPath(member).name.lower() == name.lower():
            return archive.read(member)
    raise SystemExit(f"{name} not found in {archive.filename}")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--iso", type=Path, default=None,
                    help="Windows 95 OSR2 ISO with FORMAT.COM, PRECOPY1.CAB and "
                         "WIN95_02.CAB (default: C:\\Isos\\Windows95OSR2.iso)")
    ap.add_argument("--zip", type=Path, default=None,
                    help="archive with qcdrom.sys and mscdex.exe "
                         "(default: download/DOS Drivers.zip)")
    ap.add_argument("--out", type=Path, default=Path("assets/floppy/msdos7-win95.img"))
    args = ap.parse_args()
    iso_path = args.iso if args.iso is not None else default_iso()
    zip_path = args.zip if args.zip is not None else default_zip()

    if not iso_path.exists():
        raise SystemExit(f"{iso_path} not found; pass --iso PATH")
    if not zip_path.exists():
        raise SystemExit(f"{zip_path} not found; pass --zip PATH")

    iso = Iso(iso_path)
    with tempfile.TemporaryDirectory(prefix="msdos7-floppy-") as tmp:
        work = Path(tmp)
        print(f"reading {iso_path}")
        dos = media_files(iso, work)
        with zipfile.ZipFile(zip_path) as archive:
            qcdrom = zip_member(archive, "qcdrom.sys")
            mscdex = zip_member(archive, "mscdex.exe")
    iso.close()

    boot = find_boot_template(dos["FORMAT.COM"])
    # Rewrite the BPB for a 1.44M floppy; the boot code itself is geometry
    # agnostic and reads everything from these fields.
    struct.pack_into("<H", boot, 11, BPS)
    boot[13] = SPC
    struct.pack_into("<H", boot, 14, RESERVED)
    boot[16] = FATS
    struct.pack_into("<H", boot, 17, ROOT_ENTRIES)
    struct.pack_into("<H", boot, 19, TOTAL_SECTORS)
    boot[21] = MEDIA
    struct.pack_into("<H", boot, 22, FAT_SIZE)
    struct.pack_into("<H", boot, 24, 18)   # sectors/track
    struct.pack_into("<H", boot, 26, 2)    # heads
    struct.pack_into("<I", boot, 28, 0)    # hidden sectors
    struct.pack_into("<I", boot, 32, 0)    # 32-bit total
    boot[36] = 0x00                        # BIOS drive number: floppy
    boot[38] = 0x29                        # extended boot signature

    files = [
        (b"IO      SYS", dos["IO.SYS"]),
        (b"MSDOS   SYS", MSDOS_SYS),
        (b"COMMAND COM", dos["COMMAND.COM"]),
        (b"HIMEM   SYS", dos["HIMEM.SYS"]),
        (b"QCDROM  SYS", qcdrom),
        (b"MSCDEX  EXE", mscdex),
        (b"CONFIG  SYS", CONFIG_SYS),
        (b"AUTOEXECBAT", AUTOEXEC_BAT),
    ]

    img = bytearray(TOTAL_SECTORS * BPS)
    img[:512] = boot
    fat = bytearray(FAT_SIZE * BPS)
    fat[0], fat[1], fat[2] = 0xF0, 0xFF, 0xFF
    root_start = (RESERVED + FATS * FAT_SIZE) * BPS
    data_start = root_start + ROOT_ENTRIES * 32
    cluster_bytes = BPS * SPC
    max_cluster = (TOTAL_SECTORS * BPS - data_start) // cluster_bytes + 1

    def alloc(data: bytes) -> int:
        need = (len(data) + cluster_bytes - 1) // cluster_bytes
        free = [c for c in range(3, max_cluster) if fat12_get(fat, c) == 0 and c < 0xFF8]
        if len(free) < need:
            raise SystemExit(f"not enough space: need {need} clusters")
        chain = free[:need]
        for i, cluster in enumerate(chain):
            fat12_set(fat, cluster, chain[i + 1] if i + 1 < len(chain) else 0xFFF)
            off = data_start + (cluster - 2) * cluster_bytes
            img[off:off + len(data[i * cluster_bytes:(i + 1) * cluster_bytes])] = \
                data[i * cluster_bytes:(i + 1) * cluster_bytes]
        return chain[0]

    for i, (name, data) in enumerate(files):
        first = alloc(data)
        e = root_start + i * 32
        img[e:e + 11] = name
        img[e + 11] = 0x20
        struct.pack_into("<H", img, e + 26, first)
        struct.pack_into("<I", img, e + 28, len(data))

    fat_off = RESERVED * BPS
    img[fat_off:fat_off + len(fat)] = fat
    img[fat_off + len(fat):fat_off + 2 * len(fat)] = fat
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_bytes(img)
    print(f"wrote {args.out} ({len(img)} bytes)")
    print(f"  boot sector: {bytes(boot[3:11]).decode('latin1')}, "
          f"IO.SYS {len(files[0][1])}, COMMAND.COM {len(files[2][1])}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
