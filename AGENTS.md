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
