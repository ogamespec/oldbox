# Rules for changes in this repository

These rules are mandatory for every future change, including changes made
by automated agents.

## 1. No HLE

Do **not** add high-level emulation (HLE), game-specific patches, ROM
patches, hard-coded paths, hard-coded register values, or shortcuts that
replace guest code.  Every subsystem must be emulated at the hardware
level: the guest's own BIOS, drivers, file system, X86 programs, graphics and audio
must run unchanged.

Examples of forbidden additions:

- intercepting guest function addresses or patching guest instructions;
- special-casing a game, disc, file name, volume name or memory address;
- synthesising device replies from a table instead of modelling the
  device state machine;
- bypassing the i440BX, PIIX, SuperIO or other engine by feeding their outputs
  directly.

Existing HLE shims in the tree are temporary legacy work and must be
replaced with LLE, not extended.  Search for `HLE`, `shim`, `diagnostic`
and `boot:` in `src/` before adding anything near them.

## 2. No peeking at other emulators

Do not read, copy, diff or otherwise use the source code of other
emulators.  This includes emulator source trees on the local machine and
code found online.

Allowed sources of information:

- the specifications in `specs/`;
- the test patterns already in this repository;
- the user's own hardware notes and the files supplied with the task.

When a behaviour is unknown, derive it from the documentation and prove it
with a unit test; do not guess by copying another emulator.

## 3. Tests and specifications

Every new hardware behaviour must come with:

- a unit test in `tests/` that fails before the change and passes after it;
- an update to the relevant `specs/*.md` file if the documented behaviour
  was incomplete or wrong;
- a `Progress.md`/`Readme.md` status update when the user-visible state
  changes.

Do not disable or delete failing tests to make the suite green.

## 4. Temporary files

All temporary artifacts produced while debugging or testing must be written
under the repository's `temp/` directory, never into the repository root or
into source/spec/test directories.  This includes screenshots, RAM dumps,
trace/log files, extracted archives, downloaded fixtures and one-off test
images.

`temp/` is ignored by git (`.gitignore`).  Create it when needed and remove
stale files from it when they are no longer useful.

## 5. Module contracts: the API of a hardware module is its chip interface

Every hardware module's public API must mirror the external interface of the
physical chip or device it models, so the module map keeps matching the
board instead of drifting into convenience shapes that later need
project-wide refactors (`docs/stream1.md` and the `135-hw-api-refactoring`
work are the reference example of what such a cleanup costs).

- **One module per chip or chip function, named after it.**  `i440bx.hpp`,
  `piix4.hpp`, `piix_pic/pit/rtc/dma/smbus/usb/ide`, `w83977tf`, `w124`,
  `ata_device`, `floppy`.  Functions integrated into a south bridge or
  SuperIO chip share that chip's prefix (`piix_*`) instead of being merged
  into one file or left unprefixed.  A module that bundles several physical
  chips, or splits one chip across unrelated modules, is a design error
  unless the hardware itself forces it.
- **The public API is the chip's real interface.**  Pins and signals get
  methods or callbacks named after the signal: a PCI card's interrupt is a
  level output (`S3Trio64` INTA#: `IrqFn = void(bool)`), the PIIX4 interrupt
  inputs are `Piix4::set_irq` (ISA lines) and `Piix4::set_pirq` (PIRQ[A:D]#),
  an ATAPI device raises INTRQ through its own pin contract
  (`AtaDevice::raise_intrq`), SRST travels through the Device Control
  register (`AtaDevice::control_write`).  Register files are exposed as
  registers (task-file offsets, EFIR/EFDR pairs), not as scattered
  problem-oriented setters.  Software bookkeeping registers (PCI Interrupt
  Line) must never be modelled as wires.
- **Signals travel their printed paths.**  An ISA device's IRQ enters the
  interrupt collector through its line input, a PCI INTA# routes through
  PIRQ steering and the route registers — a device model never drives the
  82C59 directly and never invents bus transactions that the board does not
  have.  If a printed trace is unknown, establish it empirically (boot the
  reference BIOS and trace) before wiring.
- **Devices external to a chip are separate modules behind a cable-like
  contract.**  PIIX4 IDE function (`PiixIde`) vs the drives on the cable
  (`AtaDevice`); W83977TF LDN decode vs the 82077 core (`FloppyController`).
  Board decode belongs to the chip that owns it (LDN0 gates the FDC window);
  `machine.cpp` only wires modules together and must not implement device
  internals or resource decisions of its own.
- **Read behaviour matches silicon, including the unglamorous parts**:
  read-back values that float high, strap-frozen resource registers
  (PNPCSV), power-down visibility, W1C semantics.  When the reference BIOS
  depends on behaviour the spec does not state, prove it by tracing the
  real BIOS, implement it, and document the evidence in a comment next to
  the code.
- **Derive the contract before implementing.**  For a new device, write the
  module boundary (name, pins, register file, cables, who collects its
  signals) from the spec's pin/register chapters first; do not retrofit the
  interface onto an implementation afterwards.

## 6. Offline edits of guest disk images

The disk images under `assets/` hold irreplaceable guest state — an
installed Windows, its registry, installed games.  Offline edits have
already destroyed that state once: a `bytearray` slice-assignment bug
silently shrank `win95-hdd.img`, and a write to a cluster remembered from a
stale directory listing overwrote its `WINDOWS` directory.  Any script or
tool that rewrites an image must:

- work on a copy in `temp/`, never on the live `assets/` file, and only
  while no emulator run has the image open; keep the original as a dated
  backup in `temp/` until the patched image has booted successfully;
- assert that the file length is unchanged before writing the image back,
  and refuse to continue otherwise — a size-preserving edit pads the last
  cluster to the cluster size instead of using a shrinking slice
  assignment;
- look up every directory entry and cluster through the file system of the
  image it edits, and abort when the lookup fails — never write to a
  cluster number taken from memory or from a different image;
- update every FAT copy and the directory-entry size field in the same
  edit when a file's length changes;
- verify by reading back: re-read the patched region, compare it with the
  intended bytes, and diff the result against the backup sector by sector
  to prove that only the intended clusters changed;
- finish with a headless boot test of the patched image that reaches the
  expected guest state, before the change is called done.

Before starting a patch session, keep at least one known-good snapshot of
the image in `temp/`; that snapshot is what made the `win95-hdd.img`
damage above recoverable.
