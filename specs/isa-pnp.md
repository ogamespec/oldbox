# ISA Plug and Play: the AWE64 card interface

The AWE64 Gold (CT4390 class) is an ISA Plug and Play card.  Its
configuration interface is part of the card silicon: an EEPROM-backed state
machine that answers the auto-configuration ports and a set of logical-device
registers that drive the card's I/O decode.  Windows 95 relies on this
interface to detect and bind the sound drivers; without it the BIOS and the
OS enumerate nothing and the installed SB16 driver reports Code 24.

Sources (all in `specs/`):

- `PNP-ISA-v1.0a.pdf` — protocol: ports, initiation key (appendix B.1),
  serial isolation (section 3.3), resource data (section 6.2), registers
  (appendix A);
- `awe64gld.pdf` — the card's default I/O map (manual table B-1) and its
  "Plug and Play ISA Specification version 1.0a compliance" statement;
- the AWE64 Gold driver CD (`AWE64G.iso`): `SBAWE64G.INF` names the logical
  devices the card exposes (CTL0044 audio, CTL0023 wavetable, CTL0051 3D
  Stereo Enhancement, CTL7002 game port) and their resource options;
- Windows 95 OSR2 on the reference `win95-hdd.img`: `WAVE.INF` binds
  `*PNPB003` to "Creative Labs Sound Blaster 16 или AWE-32", `MSJSTICK.INF`
  binds `*CTL7001` to the game-port joystick.

## Ports (spec table 1)

| Port  | Name       | Direction | Placement                  |
|-------|------------|-----------|----------------------------|
| 279h  | ADDRESS    | write     | fixed                      |
| A79h  | WRITE_DATA | write     | fixed                      |
| ?     | READ_DATA  | read      | `(SET_RD_DATA value << 2) \| 3`, set in the Isolation state |

`machine.cpp` wires the two fixed ports to the card.  The READ_DATA port is
mapped by the card itself when software issues SET_RD_DATA and follows
relocations (Windows tries several read ports to detect conflicts).

## State machine (spec figure 8)

- Power-up / RESET_DRV / Config Control `Wait for Key` bit: **Wait for
  Key**.  CSN = 0, the READ_DATA port is uninitialized, logical-device
  registers reload the power-up (EEPROM strap) values.
- **Initiation key** (appendix B.1): an 8-bit LFSR reset to 6Ah, feedback
  `LFSR[1] XOR LFSR[0]`, shifted right into bit 7.  Any ADDRESS write that
  does not match the current LFSR value resets the decoder; 32 matching
  bytes (6Ah B5h DAh EDh ...) put the card into **Sleep**.  The reference
  Award BIOS writes exactly this sequence during POST (traced at
  `e000:746eh` in `temp/win95-snd/boot-trace.log` before the fix).
- **Sleep**: listens for WAKE[CSN].  WAKE[0] sends every card with CSN 0 to
  **Isolation**; WAKE[n] sends the card with CSN = n to **Config**; a
  non-matching WAKE sends Isolation/Config cards back to Sleep.  Any WAKE
  resets the byte-serial resource pointer and the isolation shift register.
- **Isolation**: SET_RD_DATA and serial-isolation reads are honoured.  The
  72-bit serial identifier is transmitted one bit per read pair: 55h on the
  first and AAh on the second read for a `1` bit, the bus floating high
  (FFh in the model) otherwise; bit order is bit0 first.  After 72 pairs the
  byte-serial pointer sits past the identifier, so Config-state resource
  reads start with the resource structure (section 4.5).  A single-card
  system always wins the arbitration, so the multi-card dropout sensing is
  not observable and is not modelled.
- **Config**: the full register set responds.  Set CSN is accepted in
  Isolation (the winning card) and in Config.  Resource reads wrap around to
  the start of the byte-serial device (identifier, then resource data) once
  the END tag is past: Windows 95 re-reads the whole structure to verify it.
  The Status register keeps bit[0] set in the Config state — the circular
  EEPROM always has a next byte.  Two earlier behaviours hung the normal
  (non-safe) GUI boot of `win95-hdd`: a pointer that stuck at the end left
  Win95's verification loop polling the READ_DATA port forever (19.8M reads
  at 277h returning 0), and a Status register that returned 0 after the END
  tag did the same from the other side — Windows polls the Status register
  while it waits for the data register to catch up.

## Serial identifier (spec table 2, card = CTL009D)

Nine bytes transmitted bit-serially: the compressed EISA vendor ID `CTL`
(bits[15:0] = 0E8Ch, high byte first), the product number 009D (AWE64
Gold), a fixed serial number 12345678h, both little-endian, and the LFSR
checksum over the 64 data bits (appendix B.2; the spec's own example card
verifies as 18h and is covered by a unit test).

## Resource data (spec section 6.2)

Layout follows `SBAWE64G.INF` and manual table B-1:

- PnP version 1.0, identifier string "Creative AWE64 Gold";
- LD0 **CTL0044** (16-bit audio, SB16 compatible), compatible IDs **PNPB003**
  and CTL8001; two dependent-function groups: the documented defaults
  (220h/330h/388h, IRQ 5, DMA 1 + 5) as `good`, the INF option ranges
  (240h-280h step 20h, MPU 300h/330h, IRQ 5/7/9/10, DMA 0/1/3 + 5/6/7) as
  `acceptable`;
- LD1 **CTL0023** (AWE64 Gold wavetable, EMU8000): fixed 620h/A20h/E20h;
- LD2 **CTL0051** (3D Stereo Enhancement): fixed 100h;
- LD3 **CTL7002** (game port): fixed 200h-207h;
- END tag with a checksum that makes the byte sum of the whole structure
  zero (section 6.2.2.11).

All logical devices power up active at their defaults (Activate register
power-up values), which is what makes the card usable by DOS software before
any Plug and Play software runs.  The logical-device ID flags byte is 0:
none of the card's functions is a boot device.

## What the reference BIOS does with the card

Traced on `win95-hdd` (Award 4.51PG, "Award Plug and Play BIOS Extension
v1.0A"):

1. During POST it sends the initiation key, runs serial isolation and reads
   the full identifier; the READ_DATA port is placed at 20Bh
   (`SET_RD_DATA = 82h`).
2. It reads the whole resource structure several times (per-ESCD pass), then
   clears every logical-device register of the card to "unassigned" and
   deactivates all LDs.
3. It re-wakes the card and programs LD0 with the documented defaults:
   IO 220h/330h/388h, IRQ 5 (high-true edge), DMA 1 + 5, then activates it;
   LD1 at 620h/A20h/E20h, LD2 at 100h and LD3 at 200h-207h, each activated.
4. It returns the card to Sleep and continues POST.

Two more platform lessons, both hit by the driver wizard's drive search:

- The CMOS drive-type nibbles (10h) and the equipment byte (14h bit 0) must
  mirror the attached drives.  With no floppy image the reset defaults still
  declared a 1.44M A:, Windows enumerated it and the wizard's search page
  waited on A: forever; `Machine::ensure_floppy_cmos()` now clears the
  nibbles and the floppy equipment bit when drives are absent (and re-derives
  the 720K/1.44M types from the attached image geometry).
- The 82077AA answers SENSE INTERRUPT STATUS with no interrupt pending by a
  single-byte result, ST0 = 80h.  Serving a second PCN byte made FLOP.VXD's
  seek-wait loop spin forever (210k+ SIS commands in the capture).

Two platform lessons from the POST trace:

- The LD ID flags byte must be 0.  With a boot flag set the BIOS reaches
  POST 41-42, waits for the "boot-capable" card to produce an option ROM and
  never finishes POST.
- The BIOS writes the two bytes of each I/O base pair in sequence, so the
  card's decode transiently follows the half-updated value (LD0 at 20h-2Fh
  shadowing the 82C59 while the high byte of 0220h is in).  The bus
  therefore keeps the displaced port owner (`Bus::map_io` records it) and
  the card unmaps with `Bus::unmap_io_owned`, which puts the owner back —
  without this the PIC stays disconnected after the sweep and IRQ0 (the
  BIOS's configuration timeout clock) never fires.

## Win95 HDD image: how the "►/☻♣" POST garbage was made

The failure seen on run.bat item 13 — a row of ►, ☻ and ♣ glyphs below
"Verifying DMI Pool Data ....... Update Success", then an endless POST
loop — was not an emulator defect.  Its chain:

- Win95's IO.SYS checks the word at `CS:07FEh` of its relocated copy for
  the signature `4D 53` ("MS").  When the check fails it prints an error
  message through its `[skip][char]` string decoder with DS:SI pointing at
  the Award ESCD buffer the BIOS keeps at `F000:0000`, which is how the
  card's own ISA PnP resource data ends up on the screen one glyph at a
  time; it then waits on INT 16h and reboots through INT 19h.
- The signature check failed because every sector of the image after
  offset `0DDF580h` had been shifted by one byte: an offline tool built
  FAT directory entries from dotted names (`AWEMAN32.DLL`, 12 bytes)
  with `ljust(11)`, which does not truncate.  Assigning that to
  `ent[0:11]` grew the 32-byte entry to 33, and the following
  `data[slot:slot+32] = ent` inserted one byte into the image, so every
  file after it (IO.SYS included) read back with a stray byte in front.

Rules that follow, for any tool that edits the FAT16 image offline:

- A FAT directory name is 8 bytes of base + 3 of extension, no dot; build
  it from the two parts, never from the dotted name.
- Assert the image length before writing it back; an offline edit must
  never change it.
- Update every FAT copy (the Win95 image has two); a diverged copy 2
  makes ScanDisk stop at boot with "FAT copies differ".

The emulator takes a single `--cdrom` (the last one wins); run.bat item 13
therefore mounts the AWE64 driver CD only when no WORLD9 image was given,
instead of appending it after WORLD9.

## Logical-device registers (appendix A)

Standard per-LD registers are implemented: Activate (30h), I/O Range Check
(31h), eight I/O base pairs (60h-6Fh), two interrupt selects (70h-73h) and
two DMA selects (74h/75h).  Activation rebuilds the card's I/O decode: LD0
owns the SB/MPU/FM windows, LD1 the three EMU8000 windows, LD2 the 3D port,
LD3 the game port.  The CT1745 interrupt/DMA view (mixer registers 80h/81h)
follows LD0's programmed IRQ/DMA.

Unimplemented pieces, on purpose:

- the 3D Stereo Enhancement port decodes at 100h but its register semantics
  are not in the supplied documentation set; reads float high;
- the game port answers FFh with no joystick attached (open paddle one-shot
  timers and button pull-ups read high), writes have no modelled effect;
- memory-range descriptors (40h-5Fh) are not used by this card.
