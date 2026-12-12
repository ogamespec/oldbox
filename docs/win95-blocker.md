# Windows 95 OSR2 setup: history of blockers

> Состояние на декабрь 2026: блокеры DOSX устранены (см. ниже), загрузка
> установленной Windows 95 в Normal режиме работает, **но CD-ROM в проводнике
> отсутствует** — полное расследование в конце этого файла
> («Blocker: CD-ROM не виден в проводнике»).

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

## Blocker: CD-ROM не виден в проводнике (декабрь 2026)

### Цепочка симптомов (все шаги подтверждены образами и трассами)

1. `C:\BOOTLOG.TXT` каждой загрузки: `Init Failure esdi_506.pdr` — **два
   экземпляра** (оба канала). `C:\WINDOWS\IOS.LOG`: «Unit 00/01/02 going
   through real mode drivers» — весь IDE работает в режиме совместимости
   MS-DOS через BIOS INT 13h; C: поэтому работает, а ATAPI-привод на
   вторичном мастере в защищённом режиме не опрашивается и CDFS не создаёт
   букву `D:`.
2. Реального запасного пути нет: `CONFIG.SYS`/`AUTOEXEC.BAT` на C: не
   содержат QCDROM/MSCDEX (setup их не сохранил; `DETLOG.TXT`:
   `SetVar: CDROM_Any=` пуст).
3. В `C:\CONFIG.SYS`-стиле реестра: **`HKLM\System\CurrentControlSet\Services\VxD\IOS` содержит
   значение `NoIDE = 1`** (найдено в SYSTEM.DAT, подтверждено Hex-дампом).
   Это документированный флаг «запретить защищённый IDE»: IOS с ним
   умышленно валит `esdi_506.pdr` на инициализации **до всякого обращения
   к портам** (трассы I/O: ноль обращений к 1F0h/170h/BMIA из защищённого
   режима; команды ATA в трассе — только от BIOS, `pc=f000`).
4. Реверс `esdi_506.pdr` (вытянут из образа, capstone): функция
   классификации диска по списку сигнатур {ёмкость, контрольная сумма
   первого сектора} (`call 0x43c2`) при бите `0x40` («NoIDE») в контексте
   IOS возвращает `al=1`, после чего инициализация прерывается; при снятом
   бите инициализация продолжается до чтения альтернативного статуса и
   ATAPI-сигнатуры (`in al,dx; cmp al,0x50/0xeb/0x14`).
5. Эксперимент: `NoIDE=0` в копии SYSTEM.DAT → Windows начинает
   переконфигурацию IDE, но **уходит в программное выключение** в первые
   ~90 секунд (экран «Теперь питание компьютера можно отключить», CPU
   в цикле `0f99`, BOOTLOG.TXT удалён при чистом shutdown). То есть под
   заглушкой NoIDE остаётся второй слой: собственная safe-проверка IOS/esdi
   всё ещё не проходит на исправленной сборке — при этом портами она также
   не касается (команды ATA в трассе только от BIOS до t≈40, дальше ноль).

### Причинно-следственная связь с фиктивными BAR

Модель PIIX4 IDE раньше рекламировала четыре перемещаемые BAR каналов
(10h–1Ch), которых у 82371AB нет (см. [../specs/ata-ide.md](../specs/ata-ide.md)).
Окно 4-байтового BAR при базовом 3F6h декодирует 3F4h–3F7h — диапазон
портов флоппи; PCI-арбитр Windows не может назначить такие ресурсы, функция
IDE целиком теряет конфигурацию, esdi_506 не проходит инициализацию. BAR
убраны (тест `ata_pci_config_compat_channels`), но штамп `NoIDE=1` в
реестре гостя остался с эпохи старой сборки, а его снятие показывает
следующий слой (п. 5) — точное место оставшейся safe-проверки не
локализовано.

### Быстрый обход для существующей установки (декабрь 2026, применён)

Пока второй слой не починен, CD доступен через real-mode путь: в образ
установленной системы инъекцией добавлены `C:\WINDOWS\COMMAND\QCDROM.SYS`
(из `assets/floppy/msdos7-win95.img`) и строки

    CONFIG.SYS:   DEVICE=C:\WINDOWS\COMMAND\QCDROM.SYS /D:OLDBOX /UX
    AUTOEXEC.BAT: C:\WINDOWS\COMMAND\MSCDEX.EXE /D:OLDBOX /L:D

(помечены `rem oldbox-cd:`). MSCDEX-диск Windows интегрирует в проводник
даже при мёртвом защищённом IDE. Откат: удалить две помеченные строки и
`QCDROM.SYS`.

### Что дальше

- **Переустановка Windows 95 на исправленной сборке** — самый надёжный путь
  (детекция setup пройдёт уже без конфликта ресурсов).
- Разовая регенерация в госте (удалить `NoIDE`, дать Windows пере-детектить
  IDE при мониторе и мыши — диалоги переконфигурации в headless не
  отработать) — может вскрыть и вциклится в тот же shutdown, пока не
  найдено место оставшейся safe-проверки.
- Для доступа к CD до починки — пункт 11 `run.bat` (MS-DOS 7 дискета с
  QCDROM+MSCDEX, CD виден как D: уже в DOS).

### Материалы расследования

`temp/` (восстановимо из образа): `esdi_506.pdr` (capstone-дизассемблер),
`w95-system.dat`, `w95-mshdc.inf`, выжимки DETLOG/BOOTLOG/SETUPLOG.
Ключевые адреса esdi_506: классификация `0x43c2` (список сигнатур из
`[ios+0x1374]+0x38`, записи 0xB байт), FDPT-чтение INT 41h/46h (`0x104`/
`0x118` → `0x4726`, валидатор всегда `clc`), проверка CMOS-суммы 10h–2Dh
(`0x4870`; на текущем образе сумма не совпадает — 0x7BE против 0xFE07),
ATAPI-сигнатура `0x422f`.
