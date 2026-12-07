# The Elder Scrolls: Arena в oldbox

Bethesda **The Elder Scrolls: Arena** (1994) — DOS-игра, установленная на
`C:\GAMES\ARENA` образа `assets/hdd/oldbox-hdd-500mb.img` (файлы игры
предоставляются пользователем; эмулятор ничего в них не патчит).

## Запуск

Пункт **5** в `run.bat` (загрузочная дискета
`assets/floppy/freedos-games.img`):

```
C:\> CD \GAMES\ARENA
C:\GAMES\ARENA> A
```

Загрузчик `A.EXE` проверяет память и печатает `Not enough EMS....`,
если EMS-драйвера нет или страниц мало. На дискете загружен
JEMM386 v5.87 (`DEVICE=JEMM386.EXE RAM` в `FDCONFIG.SYS`), поэтому
проверка проходит и `A.EXE` показывает главное меню игры
(«Load Saved Game / Start New Game / Exit», режим 320x200x256):

![Arena main menu](screens/arena-menu.png)

## EMS

Игра требует EMS-драйвер (INT 67h; `HELP.TXT` игры: «ADVISORY: No EMS
driver found» / «ADVISORY: Not enough EMS found»). EMS даёт гость сам:
HIMEMX отдаёт XMS, JEMM386 превращает его в EMS 3.2+ со страницей кадра
на D000 (предупреждение «System memory found at e000-efff, region might
be in use» — штатное; JEMM386 сам выбирает свободный блок верхней
памяти). Ни эмулятор, ни файлы игры при этом не трогаются — как и на
реальной машине, EMS-менеджер — обычный резидентный драйвер DOS.

До декабря 2026 года JEMM386 5.78 в oldbox падал («Jemm386: exception
3E», см. [megafortress.md](megafortress.md)); после исправлений CPU
(CPL в реальном режиме, очистка NT в обработчиках, IOPL в образе флагов
V86, call gate/RETF — [dosx-investigation.md](dosx-investigation.md))
JEMM386 v5.87 загружается и работает. Microsoft EMM386 4.44 тоже
работает — его прежний фейл `IDT gate 22 not present` оказался дефектом
самого эмулятора (доставка через пустой IDT-гейт делала shutdown вместо
`#GP/#NP(vector*8+2+EXT)` по i386 PRM, p. 11-219; разбор в
[dosx-investigation.md](dosx-investigation.md)), исправлен вместе с
регрессионными тестами. С EMM386 игре нужен размер пула:
`DEVICE=EMM386.EXE 3072 RAM` — голый `RAM` даёт 256 КиБ EMS, и
загрузчик Arena всё ещё печатает `Not enough EMS....`.

## Мышь и звук

Мышь — штатный Microsoft `MMOUSE.COM` (INT 33h) из AUTOEXEC.BAT.
Звук по умолчанию — Sound Blaster 220h/IRQ 5/DMA 1 (AWE64 в режиме SB);
файлы `.ADV` игры (SBFM, SBDIG, GENMIDI, MT32MPU и т.д.) выбираются
самим загрузчиком игры, отдельной настройки не требуется.

## Проверка (headless)

```
build/vs2026/Release/oldbox.exe --bios assets/bios/EP-ZXA.bin \
  --vga-bios assets/vga/S3Trio64_1_14-04.bin \
  --floppy assets/floppy/freedos-games.img \
  --hdd assets/hdd/oldbox-hdd-500mb.img --headless --seconds 45 \
  --type-delay 12 --type "c:" --type "cd games" --type "cd arena" \
  --type "a" --screenshot arena.ppm
```

Скриншот показывает главное меню Arena. До этого запуска тот же
сценарий печатал `Not enough EMS....` и возвращался в приглашение DOS.
