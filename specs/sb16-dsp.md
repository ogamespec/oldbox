# Sound Blaster 16 DSP and CT1745 mixer of the AWE64 Gold

The `Awe64` card (`src/awe64.cpp`) answers on the Sound Blaster base window
(220h-22Fh) with a Sound Blaster 16 compatible DSP, on 224h/225h with the
CT1745 mixer, on 330h/331h with an MPU-401 UART and on 388h-38Bh with an
OPL3 (`yamaha_ymf262.md`).  This note records what the card must answer for
Creative's own Windows 95 driver to bind the sound devices, and where each
behaviour comes from.

Sources (all in `specs/` unless noted):

- `sbhwpg.pdf` — Creative *Sound Blaster Hardware Programming Guide*: DSP
  ports, reset, the documented command set (chapter "DSP Programming"), the
  CT1335/CT1345/CT1745 mixer registers (chapter 4, figure 4-3 and the text
  that follows it);
- the AWE64 Gold driver CD (`C:\Isos\AWE64G.iso`, supplied with the task):
  `SB16.VXD` 4.38 (107054 bytes), `SB16SND.DRV`, `SBAWE.VXD`, `SBAWE64G.INF`;
- traces of the driver on the reference `win95-hdd.img`
  (`OLDBOX_SB_JOURNAL=<file>`, see `docs/debugging.md`).

## Ports (guide, chapter "The DSP")

| Port | R/W | Name |
|------|-----|------|
| 2x0h | R/W | FM music (SB16: alias of the 388h-38Bh window) |
| 2x4h/2x5h | W/R | CT1745 mixer index / data |
| 2x6h | W | DSP reset (1 then 0) |
| 2x8h–2xBh | R | FM music |
| 2xAh | R | DSP read data |
| 2xCh | W | DSP write data / command (bit 7 = 1: busy) |
| 2xCh | R | DSP write-buffer status |
| 2xEh | R | DSP data-available status (bit 7) |
| 2xFh | R | 16-bit DMA-mode interrupt acknowledge |

## Documented commands (guide)

Implemented as the guide describes: reset (AAh in the read buffer), D0h/D4h
(pause/continue 8-bit DMA), D1h/D3h (speaker on/off), D5h/D6h/D9h/DAh (16-bit
pause/continue/exit), D8h, E0h, E1h (version 4.16), E2h, 10h, 14h, 1Ch,
20h, 24h, 2Ch, 30h–38h (MIDI), 40h, 41h/42h, 48h, 74h–77h, 7Dh, 80h,
90h–99h, B0h–CFh (mode byte, length; the count is in single-sample units:
DMX programs 8-bit stereo with count 256 and refills 256 bytes per
interrupt).

## Commands the Programming Guide does not list

Both were derived from Creative's driver, not from another emulator: the
driver on the supplied CD is the only software the reference installation
runs against the card, and its checks state exactly which bytes the chip
answers.  Disassembly is of the loaded VxD (its code object is contiguous
in RAM; the addresses below are linear addresses of that object on the
reference boot, where it starts at 0xC1017000).

### E3h — DSP copyright string

The reply is the NUL-terminated string `COPYRIGHT (C) CREATIVE TECHNOLOGY
LTD, 1992.` (the string sits in the driver's read-only data).  SB16.VXD
reads it in two places:

- `CheckCopyright` (0xC101C3BC): polls 2xEh at most 512 times,
  reads until NUL and compares the first 45 bytes with the expected string.
  A mismatch makes the PnP configuration handler return CONFIGMG error 24h.
- the device init (0xC10245F1): compares the first 34 bytes, then
  *drains* everything the DSP still offers until a read times out (65535
  polls of 2xEh) — a reply without the NUL byte costs the driver one
  44 ms timeout but is otherwise harmless; a missing reply fails the check.

### 0Fh rr / 0Eh rr vv / F9h rr — register protocol and chip check

The driver ends every DSP reset (0xC101D6C2) with

```
0Fh 05h   read one byte b
0Eh 05h b|3
```

and ends its device init (0xC101EF8A, last call at 0xC101F6E9) with two
such resets, the E3h check above and a chip check (0xC1024668):

| Write | Read expected |
|-------|---------------|
| 0Fh 09h | F8h |
| F9h 0Eh | FFh |
| F9h 0Fh | 07h |
| F9h 0Bh, 23h, 24h, 2Bh, 2Ch, 2Dh | 00h each |
| F9h 37h | 38h |

Any wrong byte or timeout makes the init return 1; the PnP handler then
removes the device and returns CONFIGMG error 13h.  Windows 95 shows the
card in Device Manager, `BOOTLOG.TXT` still says `Dynamic init success
SB16`, but `sb16snd.drv`/`sbfm.drv` are never loaded and nothing ever
opens the wave device — exactly what the journal showed before the table
existed.  The same driver read-modify-writes registers 06h, 08h, 10h and 83h
through 0Fh/0Eh (speaker on for one card type is bit 1 of register 08h), so
the register file needs storage; its power-up value is 0 except register 09h
(F8h).  The F9h table is read-only.

## CT1745 mixer (guide, figure 4-3)

| Register | Bits | Meaning | Power-up value in the model |
|----------|------|---------|-----------------------------|
| 30h/31h | D7–D3 | Master volume L/R, 32 levels, 0 = −62 dB, 31 = 0 dB | F8h (0 dB) |
| 32h/33h | D7–D3 | Voice (wave) volume L/R | F8h |
| 34h/35h | D7–D3 | MIDI volume L/R | F8h |
| 36h/37h | D7–D3 | CD volume L/R | F8h |
| 38h/39h | D7–D3 | Line volume L/R | 00h |
| 3Ah | D7–D3 | Mic volume | 00h |
| 3Bh | D7–D6 | PC speaker volume, 4 levels | 00h |
| 3Ch | D4–D0 | Output switches: Line.L, Line.R, CD.L, CD.R, Mic | 1Fh |
| 3Dh | D6–D0 | Input mixer L: MIDI.L, MIDI.R, Line.L, Line.R, CD.L, CD.R, Mic | 15h |
| 3Eh | D6–D0 | Input mixer R, same order | 0Bh |
| 3Fh–42h | D7–D6 | Input gain L/R, output gain L/R: 0 to 18 dB in 6 dB steps | 00h |
| 43h | D0 | Mic AGC | 0 |
| 44h–47h | D7–D4 | Treble L/R, bass L/R | 80h |

04h/0Ah/22h/26h/28h/2Eh are views of the fine registers: the 4-bit level
is bits 7–4 of the 5-bit one, the 3-bit mic level is scaled.  The CT1745
resets the main paths to level 24 (−14 dB); the model boots at 0 dB so
DOS software that never programs the mixer is audible (real installations
leave the Creative mixer at full scale).

The Windows driver programs E0h into 30h–3Ah (level 28) and 40h into the
gain registers.  Storing the levels right-aligned (the model's first
attempt) turned E0h into 0 and muted every path: the device worked, the
capture stayed silent.

## What the Windows 95 driver does with the card (traced)

With the register protocol in place the sequence on `win95-hdd.img` is:

1. 86.5 s — `SB16.VXD` loads (`Dynamic load device sb16.vxd`): mixer probe
   (82h, FFh←20h read back, FEh), DSP reset, E1h, MPU-401 reset (FFh to 331h,
   status 00h, FEh to 330h), E3h, the 8Eh bit test, the 90h ramp, the
   reset/E3h/chip-check sequence above; the PnP handler then registers the
   device (`INITCOMPLETESUCCESS = VSB16`).
2. 93.8 s — mixer volumes E0h, switches 1Fh/15h/0Bh, gains 40h, AGC.
3. 96.0 s — `41h 56h 22h` (22050 Hz), `C6h 00h 5Fh 05h`: 8-bit mono
   auto-init DMA, 1375-frame blocks, the startup sound; 62 ms per block.
4. 99.1 s — `C6h 20h FFh 3Fh`: 8-bit stereo auto-init, 8191-frame blocks
   (DirectSound primary buffer of the game), 371 ms per block.

At every block boundary the driver writes 01h to mixer register 82h and
reads 2xEh once; on stop it sends DAh, resets the DSP and sets bit 1 of
register 08h through 0Fh/0Eh.
