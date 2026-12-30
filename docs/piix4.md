# PIIX4 (82371AB/EB) — модель южного моста

Спецификация: [`specs/piix.md`](../specs/piix.md) (даташит Intel 82371AB,
order 290562-001).  Реализация: `src/piix4.cpp` и интегрированные функции
южного моста с общим префиксом `piix_`: `src/piix_pic.cpp` (82C59),
`src/piix_pit.cpp` (8254), `src/piix_rtc.cpp` (MC146818), `src/piix_dma.cpp`
(82C37), `src/piix_smbus.cpp`, `src/piix_usb.cpp` (UHCI); 8042 живёт в
`src/keyboard.cpp` (внешний чип на X-Bus), IDE-функция PIIX4 — в
`src/piix_ide.cpp` (BAR4/bus-master, IDETIM/SIDETIM/UDMATIM, декод
командных блоков); накопители на кабеле — отдельные устройства
`AtaDevice` в `src/ata_device.cpp` (регистры задачи, команды ATA/ATAPI,
образы дисков и CD-DA-транспорт живут в накопителе — 82371AB 9.2).  Тесты — `tests/test_chipset.cpp`, `tests/test_usb.cpp`,
`tests/test_keyboard.cpp`, `tests/test_io.cpp`.

## PCI-функции

| Функция | Устройство | Что моделируется |
|---|---|---|
| 0 | 8086:7110 | PCI-to-ISA bridge: config space, PIRQ-стеринг, NMI/APM, XBCS, alternate access, порт 92h/CF9h |
| 1 | 8086:7111 | IDE: PIO-регистры ATA, bus-master окно, IDETIM/SIDETIM/UDMACTL/UDMATIM |
| 2 | 8086:7112 | UHCI USB: config space, I/O-регистры, frame list/QH/TD, root hub |
| 3 | 8086:7113 | PM + SMBus: PMBA/PMREGMISC, SMBBA/SMBHSTCFG, CNTA/CNTB/DEVRESx/DEVACTx, PM I/O |

## Function 0 — регистры (4.1)

Реализованы все документированные регистры с масками чтения/записи и
side effects:

- `PCICMD` (04h): биты 2:0 читаются как 1 (I/O, memory, bus master
  hardwired), бит 3 (SCE) R/W, остальные 0.
- `PCISTS` (06h): `0280h`, `DEVT=01`, `FBC=1`; `SERRS/MAS/RTA/STA` — W1C.
- `IORT` (4Ch): полный байт. `DMAAC=0` (reset) включает алиасинг
  PCI I/O 90h–9Fh на страничные регистры DMA 80h–8Fh; `DMAAC=1` отключает
  алиасинг (порты считаются ISA-регистрами).
- `XBCS` (4Eh): биты 10:0.  Бит 6 (`LOWER_BIOS_EN`) управляет PAM-окном
  E0000–EFFFF; бит 3 включает алиас 61h на 63h/65h/67h; бит 2 — write
  protect BIOS (BIOSCS# для записей); бит 5 — coprocessor error (IRQ13),
  бит 4 — mouse IRQ12/M.  На reference board 8042 и внутренний RTC не
  гейтируются KBCCS#/RTCCS# — BIOS пишет `XBCS=0041h` и продолжает
  пользоваться ими (это проверено интеграционным тестом FreeDOS/DD2).
- `PIRQRC[A:D]` (60h–63h): каждое PIRQx# маршрутизируется на IRQ[3:7,
  9:12,14,15]; при включённом маршруте соответствующий ISA-вход маскируется
  (datasheet 4.1.10).  API: `Piix4::set_pirq(index, asserted)`.
- `SERIRQC` (64h): хранится (serial IRQ frame width/mode).
- `TOM` (69h): биты 7:1, бит 0 reserved.
- `MSTAT` (6Ah/6Bh): bit 15 (`SERR# time-out`) и bit 7 (host retry) R/W,
  bit 15 W1C.  SERR# также ставит PCISTS.SERRS.
- `MBDMA[1:0]` (76h/77h): `FAST` + `CHNL[2:0]`, bit 3 читается 0,
  reset `04h` (CHNL=100: type F выключен).
- `APICBASE` (80h): bits 6:0, bit 6 = A12 mask.
- `DLC` (82h): bits 3:0.
- `PDMACFG` (90h/91h): 16 бит, по 2 бита на каналы 0–7 (ISA/PC-PCI/DDMA).
- `DDMABP` (92h–95h): база DDMA, bits 15:6.
- `GENCFG` (B0h–B3h): все биты; `CONFIG1=1` (Pentium II strap),
  `CONFIG2=0`; бит 1 переключает class-code subclass 01h/80h; бит 5
  включает alternate access; биты конфигурации IDE/ISA/EIO хранятся.
- `RTCCFG` (CBh): банки RTC и write-once lock bits 3/4 (см. `rtc.cpp`).

## I/O (4.2, 8.4–8.9)

| Порты | Устройство |
|---|---|
| 000–00F, 0C0–0DF | 8237 DMA (master/slave) |
| 020/021, 0A0/0A1, 4D0/4D1 | 8259 PIC + ELCR |
| 040–043 | 8254 PIT |
| 060–067 | PIIX4: 8042 forwarding, RIRQ (60h read clears IRQ1/IRQ12 latch), NMISC (61h), MCCS (62h/66h), 61h alias |
| 070–077 | RTC/CMOS (70h/71h и extended 72h/73h), NMI enable (70h bit 7) |
| 080–08F | DMA page registers |
| 090–09F | порт 92h + алиас страниц DMA (IORT.DMAAC) |
| 0B2/0B3 | APM control/status, SMI при `DEVACTB.APMC_EN` |
| 0CF9 | Reset Control: RCPU 0→1, SRST выбирает hard/INIT |
| 0F0 | CERR: IGNNE# при активном FERR#, снятие IRQ13 |

NMI: `SERR#` и `IOCHK#` ставят биты 7/6 NMISC; запись 1 в бит 2/3
сбрасывает и маскирует источник; NMI включается записью 0 в бит 7 порта 70h.
`Port 92h`: `FAST_A20` (бит 1) и `FAST_INIT` (бит 0, импульс INIT только по
0→1).  A20 = `FAST_A20 OR A20GATE` (A20GATE — выход 8042, после reset низкий),
поэтому запись 0 в порт 92h действительно выключает A20.

DMA: 8 каналов, 16-битные каналы 5–7 со сдвигом адреса, decrement,
autoinit, terminal count, software request (бит 2 request register),
single/all mask, master clear для каждого контроллера, приоритеты и
address compatibility.  Alternate access (GENCFG bit 5) меняет направления
чтения/записи base/current и даёт последовательность command/request/mode.

PIC: 82C59-совместимый, ELCR (IRQ0/1/2/8/13 всегда edge), каскад, EOI,
rotation, poll, special mask, read IRR/ISR; alternate access возвращает
ICW1–OCW3 обоих контроллеров.

PIT: три счётчика, все режимы 0–5, BCD, latch/read-back, refresh bit,
speaker gate; alternate access — status + CRL/CRM.

RTC: два банка по 128 байт, RTCCFG enable/lock, update cycle/UIP,
periodic/alarm/update interrupts, binary/12-hour режимы, VRT, checksum.

## Power management (7.2, 11.3–11.6)

I/O-блок 64 байта по PMBA:

- `PMSTS` (W1C: RSM/PWRBTNOR/RTC/PWRBTN/GBL/BM/TMROF),
  `PMEN` (RTC/PWRBTN/GBL/TMROF), `PMCNTRL` (SUS_TYP, write-only SUS_EN,
  GBL_RLS, SCI_EN), `PMTMR` (24 бита, 3.579545 МГц, overflow → TMROF/SCI).
- `GPSTS`/`GPEN`/`GLBSTS`/`GLBEN`/`GLBCTL`/`DEVSTS`/`DEVCTL`:
  иерархические composite-биты, W1C, EOS/SMI_EN арбитраж, SCI_EN выбирает
  SCI вместо SMI для PWRBTN/LID/GPI1/THRM, BIOS_RLS/GBL_RLS (global lock).
- `PCNTRL`, `PLVL2`, `PLVL3`: регистры clock control; чтение LVL2/LVL3
  входит в clock control состояние, burst/stop-break меняет `CC_STS`.
- `GPOREG` (reset `7FFFBFFFh`), `GPIREG`, `GPICTL`, внешние входы
  PWRBTN/LID/THRM/RI/EXTSMI/GPI1 с debounce 16 мс (PWRBTN override 4 с),
  thermal override через 2 с.
- Suspend: POS/STR/STD-SOftOff, сигналы таблицы 35
  (`SUS_STAT1/2#`, `SUSA/B/C#`), resume от PWRBTN/LID/RI/GPI1/EXTSMI/
  RTC alarm/SMBus/global standby/IRQ (POS)/USB; состояние видно через
  `Piix4::power_state()` и геттеры сигналов.
- Global standby timer: 7-битный счёт, 32 с/4 мин/4 мс/4 с, reload от IRQ,
  клавиатуры/мыши, device monitors, PCI bus master; SM_FREEZE.
- Device monitors 0–13: idle timers (CNTA/CNTB/CNTC/CNTD/SW_CNT), I/O
  trap, reload global/fast/slow burst; диапазоны IDE/FDC/LPT/COM/Audio/
  generic I/O/CardBus.  Device 3 может работать software SMI timer.
- SMI: EOS/SMI_EN, события APM/device idle/trap/BIOS/EXTSMI/GSTBY/P4MA/
  Legacy USB/SMBus; SCI — внутренний IRQ9 (`sci_` callback + PIC IRQ9).
  Логика генерации SMI (datasheet 11.5.1, Figure 31) выходит из сброса в
  состоянии Armed, хотя GLBCTL читает свои 00h: любое разрешённое событие
  её разряжает (SMI# активен, бит EOS сбрасывается сам), запись EOS=1
  взводит снова — и сразу генерирует отложенный SMI, если статус ещё не
  очищен.  Award POST ставит APMC_EN/SMI_EN и пишет порт B2h до всякой
  записи EOS; требование «сначала EOS» теряло первый SMI и обработчик
  никогда не переносился из `30000h` в compatible SMRAM.
- Alternate access (GENCFG bit 5): DMA/PIT/PIC/NMI shadow read-back.

## SMBus (7.3, 11.5.4)

Host: Quick/Byte/Byte Data/Word/Block протоколы, KILL, INTEREN,
W1C status, block FIFO с index pointer, START игнорируется пока не сброшены
W1C-биты, `SMB_INTRSEL` выбирает SMI# или IRQ9 (маршрутизируется внутрь
PIIX4), SMB_HST_EN + function-3 IOSE.  Устройства на шине: SPD EEPROM
(50h–53h), LM78 (2Dh), IC Works W124 (69h, slave-байт 11010010b; write-only, конфигурация — байты 3-6 блочной записи).

Slave: host slave port 10h (word write), два shadow-порта (SMBSHDW1/2),
SMBSLVC/SMBSLVEVT match, SMBSHDWCMD/SMBSLVDAT, ALERT_STS при
SMBALERT# (ALERT_EN), SLV_BSY.  API: `Smbus::slave_word_write()`,
`Smbus::set_alert()`.

## USB UHCI (6.2, 10.0)

`Uhci` (`src/piix_usb.cpp`) реализует регистровый файл USBCMD/USBSTS/USBINTR/
FRNUM/FLBASEADD/SOFMOD/PORTSC[0:1], reset/global reset/HC reset, halt и
frame timer (1 мс + SOFMOD), frame list → queue head → transfer descriptor,
control (SETUP/IN/OUT), bulk/interrupt, short packet/IOC, NAK/stall/CRC,
root hub с двумя портами (connect/reset/enable/suspend/resume, W1C change
bits, overcurrent bits), LEGSUP USBPIRQDEN (PIRQD) и USBSMIEN (legacy SMI),
USBIRQS.  Устройства подключаются через интерфейс `UsbDevice`
(control_setup/in/out, SET_ADDRESS); в `tests/test_usb.cpp` есть эталонное
echo-устройство.

## Ограничения модели

Не реализованы части, для которых на reference board нет агентов или
которые требуют отдельного оборудования:

- serial IRQ (SERIRQ) frame protocol: регистр SERIRQC хранится, но кадры
  не генерируются (на плате нет SERIRQ-устройств);
- PC/PCI DMA и distributed DMA: регистры PDMACFG/DDMABP моделируются,
  перенаправление циклов к PCI-периферии не выполняется;
- I/O APIC (APICCS#/APICBASE) — только конфигурация чипсета, сам I/O APIC
  не входит в PIIX4; локальный APIC CPU моделируется отдельно;
- clock control (STPCLK#/SLP#/CPU_STP#/ZZ) отражается в регистрах и
  PCNTRL.CC_STS, но реального останова тактов CPU в эмуляторе нет;
- device 11 video/PCI-utilization и device 12/13 memory-диапазоны:
  I/O-диапазоны и idle/trap работают, memory-мониторинг нет;
- SMBus HOST_BUSY завершается синхронно (транзакция не растянута во
  времени), UHCI не моделирует битовые тайминги/CRC на физическом уровне;
- suspend/resume не воспроизводит временные диаграммы питания (Figure 15–30),
  только состояние сигналов и переходы.

## Тесты

- `piix4_config_reset_values`, `piix4_function0_register_read_write_masks`,
  `piix4_port92_a20_and_fast_init`, `piix4_port_cf9_reset_control`,
  `piix4_cf9_is_reachable_next_to_pci_config_block`.
- `piix4_nmi_status_control_and_nmi_enable`,
  `piix4_pirq_routing_and_isa_input_masking`,
  `piix4_apm_control_status_and_smi`,
  `piix4_smi_logic_is_armed_after_reset`.
- `piix4_pm_base_on_function3_and_window`,
  `piix4_pm_timer_ticks_at_3579545_hz`,
  `piix4_pm_status_control_and_suspend_resume`,
  `piix4_device_idle_timer_and_io_trap`,
  `piix4_global_standby_timer_expiry`,
  `piix4_gpio_output_and_gpi_status`,
  `piix4_alternate_access_mode_reads_write_only_registers`.
- `piix4_smbus_function_config_space`,
  `piix4_smbus_interrupt_route_and_start_gate`,
  `piix4_smbus_slave_ports_and_alert`,
  `smbus_spd_byte_word_and_block_reads`, `smbus_irq9_and_block_index_reset`.
- `piix4_ide_function_timing_registers`.
- `uhci_*` в `tests/test_usb.cpp`.
