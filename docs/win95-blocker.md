# Windows 95 OSR2 setup: history of blockers

> Состояние на конец ноября 2026: описанные ниже блокеры DOSX устранены
> исправлениями CPU (LAR для дескрипторов с P=0, доставка #UD, RETF на
> not-present LDT-селектор с сохранением кадра, call gate с RPL=3 на ring-0
> цель).  Setup проходит лицензию, анализ конфигурации и полное копирование
> файлов; актуальный журнал — [docs/dosx-investigation.md](dosx-investigation.md).
> Отдельный блокер загрузки с IDE-диска (`DISK BOOT FAILURE`) исправлен в
> модели ATA: после сброса регистр Error содержит диагностический код 01h —
> см. [specs/ata-ide.md](../specs/ata-ide.md).
> Декабрь 2026: загрузка установленной Windows 95 в Normal режиме тоже
> исправлена — три дефекта эмулятора (область сохранения SMM, состояние
> SMI-логики PIIX4 после сброса, ширина обращений в окне A0000h-BFFFFh);
> итог и отмена прежних «корневых причин» — в финальном разделе
> [docs/dosx-investigation.md](dosx-investigation.md).

Этот файл сохраняет историю первоначального блокера (нулевой LDT-алиас
DOSX).  Все гостевые обходы (identity-перенос LDT, посев shadow, fallback
сырых селекторов, фрагментатор XMS, заранее заполненный C:) удалены;
остались только исправления CPU/эмулятора и диагностика только для чтения.

## Symptom

DOSX (the Windows 95 standard-mode DOS extender) builds an LDT alias for a
real-mode code segment and the monitor jumps into it:

```
lcall 0x0387:0x0B7E          ; alias CS base 0x0040DE20, limit 0x2ABF
```

The alias block is zero.  Execution walks through zero bytes until the limit
and faults:

```
EXC 13  csip=0387:2AC0  op=00...   Standard Mode: Fault outside of MS-DOS Extender
```

## What has been verified (emulator side)

* XMS `MoveExtendedMemoryBlock` (HIMEM) copies data correctly (dedicated COM
  test moves a pattern to an XMS block and back, buffers compare equal).
* Protected-mode `rep movsd` above 1 MB copies correctly
  (`mode_protected_rep_movsd_above_1mb`).
* `repe cmpsb` and `rep movsb` behave per specification.
* `LAR`/`LSL` and outer-ring `IRET` (IOPL/IF) were fixed; `FE /2../7` now
  raises `#UD`.
* A20-off alias (`0x00DE20`) does not contain the copy either.
* DOSX does **not** install an INT 21 hook in the IVT before the EXEC; the
  only IVT[0x21] write from its stub (`4DFA:0924`) restores the DOS vector
  during the fatal-error cleanup.
* The loader EXECs `C:\WININST0.400\krnl386.exe` (`INT 21 AX=4B00` from
  `4DFA:00EF`).  DOS loads it low (segment 0x387); the high block stays empty.
* The `INT 21 AX=3F` from `5EDB:1AD4` is a SYSTEM.INI read into the low
  bounce buffer `0x666F0`, not the kernel image.

## Where the missing copy must be

The block base `0x0040DE20` is installed by DOSX's internal DPMI Set Descriptor
(`0x37F:0x2B77`); it is not derived through the public INT 31 set-base path
(only selectors 0x277/0x33F get low bases through `INT 31 AX=0007/0008`, and
`INT 31 AX=000A` is used once for 0x307).  Therefore the transfer of the
real-mode segment into `0x0040DE20` is internal DOSX/KRNL386 loader logic.

The next step is to trace that internal loader (protected CS 0x53/0x307), find
the transfer and the condition that skips it.  No guest-state substitution is
acceptable as a fix.
