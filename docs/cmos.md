# CMOS/NVRAM: хранение настроек между запусками

## Как это устроено в PIIX4

По даташиту `82371AB.PDF` (раздел 8.9) RTC содержит **256 байт
battery-backed SRAM** в двух банках по 128 байт. Банки не являются
окнами одного массива: у каждого своя пара index/data.

| Банк | Порты | Содержимое |
|---|---|---|
| Standard | `70h` (index), `71h` (data) | `00h–09h` — время, дата и alarm; `0Ah` REGA; `0Bh` REGB; `0Ch` REGC; `0Dh` REGD; `0Eh–7Fh` — 114 байт general-purpose RAM |
| Extended | `72h` (index), `73h` (data) | 128 байт general-purpose RAM |

Доступ к банкам разрешает `RTCCFG` — PCI-конфигурационный регистр
function 0, offset `CBh`, reset value `21h`:

- бит 0 — standard bank enable (`70h/71h`);
- бит 2 — extended bank enable (`72h/73h`), по умолчанию **выключен**;
- биты 3/4 — lock для байтов `38h–3Fh` соответственно standard/extended
  банка; после установки снимаются только hardware reset (PCIRST#);
- бит 5 — positive decode RTC I/O.

Питание RTC идёт от батареи, поэтому 256 байт сохраняются, когда машина
выключена. `RTCCFG` — обычный регистр чипсета, а не battery-backed: при
сбросе он возвращается к `21h`, а lock-биты снимаются.

## Что делает oldbox

`Rtc` моделирует оба банка, порты `70h–73h`, `RTCCFG` и lock-биты.
Поверх этого `oldbox` хранит сырой образ 256 байт в
`assets/cmos/cmos.bin` (standard bank, затем extended).

- При старте, **после** `Machine::reset()`, образ загружается в RTC. Поэтому
  `Save & Exit Setup` из прошлого запуска виден BIOS как обычные сохранённые
  настройки, а не как fresh defaults.
- При штатном выходе (закрытие окна, конец `--seconds`, выход из SDL)
  текущие 256 байт записываются обратно. Каталог создаётся автоматически.
- В образ попадают и часы: при следующем запуске RTC продолжает с
  сохранённого момента. Оффлайн-время (сколько эмулятор был выключен) не
  добавляется — эмулятор не привязан к host clock.
- Время восстанавливается, если образ в BCD/24h (BIOS default, `REGB=02h`).
  Если гость переключил RTC в binary/12h, конфигурация всё равно
  восстанавливается, а часы остаются на reset-значении.
- Award-контрольная сумма `2E/2F` — часть образа; при загрузке она не
  пересчитывается. `cmos set` в консоли пересчитывает её, как и BIOS.
- `RTCCFG` и lock-биты не сохраняются: они не battery-backed и сбрасываются
  в `21h` при старте/PCIRST.

## Файл и опции

```text
assets/cmos/cmos.bin     256 байт: standard bank 00h–7Fh, extended 00h–7Fh
```

| Опция | Действие |
|---|---|
| `--cmos-image FILE` | другой файл NVRAM (по умолчанию `assets/cmos/cmos.bin`) |
| `--no-cmos-image` | не читать и не писать образ (детерминированные прогоны) |
| `--cmos FILE` | разово загрузить 128-байтовый CMOS-дамп до POST; образ всё равно сохраняется на выходе |

Образ читается и как 128-байтовый legacy-дамп: standard bank
восстанавливается, extended заполняется `FFh`. Файл можно смотреть любым
hex-редактором; формат не содержит заголовка.

`assets/cmos/` исключён из git: это пользовательские настройки конкретной
машины, а не часть репозитория. Для чистого старта удалите
`assets/cmos/cmos.bin` или запустите с `--no-cmos-image`.

## Virus Warning и запись boot sector

В Award BIOS 4.51PG опция **BIOS FEATURES SETUP → Virus Warning**
хранится в CMOS по адресу `3Ch`, бит 7, и активна по низкому уровню:

| CMOS[3Ch] | Состояние |
|---|---|
| `0x00` | Enabled — BIOS перехватывает INT 13h и требует подтверждения перед записью boot sector |
| `0x80` | Disabled |

При Enabled `FORMAT C:` и установщик Windows 95 получают запрос
«Disk boot sector is to be modified. Type "Y" to accept…». Если подтверждение
не проходит, boot sector остаётся старым/несогласованным, и FDISK может
показывать неверный тип файловой системы.

`Rtc::reset()` теперь инициализирует `CMOS[3Ch] = 0x80`, то есть **Virus
Warning выключен по умолчанию**, как и в образе `assets/cmos/cmos.bin`.
Если в конкретном образе опция включена, её можно выключить в Setup:
`BIOS FEATURES SETUP` → `Virus Warning` → `Disabled` (клавиша `-`/`Num -`),
затем `F10` → `Y`. Либо удалить `assets/cmos/cmos.bin`: при старте
применятся defaults с уже выключенной защитой.

## Диск C: и «Save & Exit Setup»

Параметры primary master Award 4.51PG хранит не в чипсете, а в CMOS:

| CMOS | Значение |
|---|---|
| `12h` | `F0h` — primary master есть (тип auto), slave отсутствует |
| `19h` | `2Eh` — запись user/auto типа |
| `26h–27h` | число цилиндров (word) |
| `28h` | число головок |
| `29h–2Ah` | write precomp (word, `FFFFh` — нет) |
| `2Bh–2Ch` | landing zone (word) |
| `2Dh` | секторов на дорожку |
| `79h`, `7Eh` | бит 4 — LBA-трансляция |

`Machine::reset()` заполняет этот блок из реально подключённого primary
master до запуска BIOS. После этого Setup видит диск, а `Save & Exit`
записывает те же параметры обратно; `hard_reset()` их не стирает, поэтому
C: не отваливается. Загруженный `assets/cmos/cmos.bin` применяется **после**
reset и перекрывает авто-геометрию — то есть сохраняются настройки
пользователя, а не заново вычисленные.

Если образ CMOS был создан старой версией (с нулевым блоком `26h–2Dh`),
`ensure_primary_master_cmos()` при старте заполнит его из подключённого
primary master: непустая пользовательская геометрия при этом не трогается.
При замене образа HDD на другой с другой геометрией обновите настройки
через `IDE HDD AUTO DETECTION` или удалите `assets/cmos/cmos.bin`.

## Onboard FDC Controller и первая загрузка Windows 98

Опция Award BIOS Setup → **Integrated Peripherals → Onboard FDC
Controller** хранится в CMOS `49h`, бит 2 (`0` — Disabled, `1` — Enabled).
На EP-ZXA BIOS обновляет вместе с ней расширенную контрольную сумму в
`7Eh/7Fh` (младший байт в `7Eh`): при включении опции `49h` меняется с `00h`
на `04h`, а `7Eh` — на ту же величину (в проверочном сохранении Setup
`10h → 14h`).  `Rtc::set_fdc_controller_enabled()` меняет бит и переносит
ту же дельту в `7Eh/7Fh`, не пересчитывая остальную область опций.

`Rtc::reset()` выставляет опцию Enabled, как Award **Load Setup Defaults**
(проверено клавишей F7: после загрузки defaults option показывает Enabled).
`Machine::ensure_floppy_cmos()` после загрузки образа/состояния приводит её
в соответствие с реально подключёнными дисководами: без флоппи-образа бит 2
`49h` сбрасывается, с образом A:/B: — ставится.

Раньше эта опция не влияла на W83977TF: модель при `PNPCSV=0` замораживала
ресурсы LDN и возвращала `FFh` на чтение EFDR, поэтому BIOS всегда видел
FDC и Windows 98 SE загружала `HSFLOP.PDR` даже без дисковода.  На первой
загрузке после Setup `cdrvs=0`; V86 API для HSFLOP не получает страницы,
аварийный путь пишет сегмент `001Dh` в вектор INT 1Ah, и V86-программа
попадает в незаполненную страницу V86 API — fatal exception 06 в
`001D:0005`.  С исправленной моделью BIOS действительно выключает LDN0,
Windows не загружает HSFLOP, и первая загрузка проходит; при подключённой
дискете контроллер снова включается.

## Onboard Primary/Secondary PCI IDE и защищённый IDE Windows 9x

Опции Award BIOS Setup → **Integrated Peripherals → Onboard Primary PCI IDE**
и **Onboard Secondary PCI IDE** хранятся в CMOS `45h` (бит 7) и `46h`
(бит 3): `0` — Disabled, `1` — Enabled.  Обе опции входят в расширенную
область `40h–7Dh`, контрольная сумма которой лежит в `7Eh/7Fh` (младший
байт — `7Eh`); основная сумма Award (`2Eh/2Fh`, область `10h–2Dh`) эти
байты не покрывает.  `Rtc::set_onboard_ide_channels_enabled()` меняет эти
биты и переносит ту же дельту в `7Eh/7Fh`, не затрагивая остальные биты
опций.

Наблюдение на одном и том же образе `win95-hdd.img.bak` одинаково
воспроизводится на `b551038` и на текущей сборке `c5d4384`, с CD WORLD9 и
без него, при загрузке `C only` и без флоппи:

- при `CMOS[45h] & 80h == 0` и `CMOS[46h] & 08h == 0` Windows 95 доходит до
  рабочего стола, но в `BOOTLOG.TXT` нет даже строки `Initing esdi_506.pdr`;
  в `IOS.LOG` unit 02 (C:) остаётся в списке real-mode.  BIOS при этом
  продолжает видеть и загружать C:.
- если включить обе опции, появляются `Initing esdi_506.pdr`,
  `Init Success esdi_506.pdr` и `INITCOMPLETESUCCESS = ESDI_506`, а PIIX4 IDE
  включает I/O decode (итоговый отчёт oldbox показывает
  `BAR4(BMIA)=f000 io-on`).
- сохранённый в образе `BOOTLOG.TXT` с `Init Success` относится к загрузке,
  в которой эти опции были включены; CMOS в самом образе диска нет.

Причина расхождения: Award BIOS связывает `Onboard ... PCI IDE` с битами
`IDETIM.IDE` PIIX4 (`40h/42h`, бит 15): трасса PCI configuration во время
POST показывает запись `80h` в байты `41h` и `43h` (при отсутствии привода
на канале BIOS позже сбрасывает соответствующий бит).  Текущая модель PIIX4
декодирует legacy-порты IDE безусловно, поэтому BIOS видит диск даже с
выключенными каналами, а Windows в такой конфигурации не загружает
порт-драйвер `esdi_506`.  Наличие C: в BIOS/DOS не доказывает, что каналы
включены.

`Machine::ensure_ide_channels_cmos()` приводит обе опции в соответствие с
подключёнными приводами: primary — при наличии HDD, secondary — при наличии
CD-ROM.  Он вызывается в `Machine::reset()` и в `main.cpp` после загрузки
NVRAM/состояния, поэтому старый `assets/cmos/cmos.bin` с выключенными
опциями исправляется при следующем запуске.  Тесты:
`award_cmos_onboard_ide_options_and_extended_checksum`,
`machine_populates_award_primary_master_cmos`,
`machine_populates_award_secondary_master_cmos`.

Если нужно исправить старую NVRAM вручную: BIOS Setup → Integrated
Peripherals → `Onboard Primary PCI IDE: Enabled`, `Onboard Secondary PCI IDE:
Enabled`, затем `Save & Exit Setup`.
