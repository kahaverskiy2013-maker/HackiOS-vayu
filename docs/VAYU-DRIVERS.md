# Драйверы vayu: что уже написано, что проверено, что дальше

Этот файл — про код в `xnu/files/bsd/dev/vayu_*`. Общая карта адресов и шаги запуска —
в [VAYU.md](VAYU.md); разбор остальных подсистем (Wi-Fi, звук, камера, батарея) —
в [VAYU-SUBSYSTEMS.md](VAYU-SUBSYSTEMS.md).

## Состояние

| файл | что делает | проверено |
|---|---|---|
| `vayu_hw.h` | все адреса vayu с указанием источника | сверено с `mu/vayu.dts`, `mu/vayu-DSDT.dsl`, `mu/gcc-sm8150.c` |
| `vayu_nvt.h` / `vayu_nvt.c` | протокол Novatek NT36672C: страница, чтение, запись, разбор отчёта | **host-тест проходит** (см. ниже) |
| `vayu_touch.c` | тач: GENI SPI, GPIO, клоки GCC, сброс, FWINFO, опрос INT, `/dev/redwood-touch` | `cc -fsyntax-only` с заглушками; на железе не собран |
| `vayu_nvt_test.c` (`tools/`) | host-тест протокола на фейковом SPI | `cc -Wall -Wextra`, 15 проверок, 0 падений |

Компиляции под XNU нет: в этом окружении нет theos/iPhoneOS16.5.sdk и места на диске.
Всё, что ниже помечено «на железе не проверено», означает ровно это.

## Тач: откуда взято каждое число

| что | значение | источник |
|---|---|---|
| чип | Novatek **NT36672C**, `_HID = "NTTS36672C"` | `mu/vayu-DSDT.dsl`, устройство `TSC1` |
| шина | `SP18`, база **0x00C80000**, окно 0x4000, GSI **405** | `mu/vayu-DSDT.dsl`, `Device (SP18)` |
| режим SPI | mode 0, **10 МГц** (`0x989680`) | ACPI `SpiSerialBusV2` + `mu/vayu.dts`, `ts_novatek` |
| INT | GPIO **122**, active-low, pull-up | ACPI `GpioInt` + `ts_int_active` |
| RESET | GPIO **12** | ACPI `GpioIo` + `ts_reset_active` |
| CS | GPIO **58**, функция `qup17` | `mu/vayu.dts`, `ts_cs_active`; `pinctrl-sm8150.c`: у пина 58 `qup17` — это mux 1 |
| клоки | GCC **0x52014** биты 1/2/4; RCG **0x1e148** | `mu/gcc-sm8150.c`: `gcc_qupv3_wrap_2_s_ahb_clk`, `..._m_ahb_clk`, `gcc_qupv3_wrap2_s0_clk` |
| SWRST | **0x3F0FE**, значения 0x55/0xAA/0x69 | `novatek,swrst-n8-addr` в DT + `nt36xxx.c` |
| EVENT BUF | **0x22D00** | `nt36xxx_mem_map.h`, `.EVENT_BUF_ADDR` |
| FWINFO | EVENT_BUF + **0x78**, 17 байт | `nt36xxx.c`, `nvt_get_fw_info()` |

Протокол (проверен по коду вендорского драйвера, `nt36xxx.c`, и покрыт host-тестом):

- `set_page(addr)` → три байта: `0xFF, (addr>>15)&0xFF, (addr>>7)&0xFF`.
- чтение: отправить `{addr & 0x7F}` + еще `len-1` байт, принять `len+1`, данные лежат с `rx[2]`.
- запись: первый байт `| 0x80`, дальше данные.
- отчёт: читаем из EVENT_BUF; палец `i` — это байты `[6i .. 6i+5]`:
  `id = b[0]>>3`, `status = b[0]&7` (1 = down, 2 = move),
  `x = (b[1]<<4)|(b[3]>>4)`, `y = (b[2]<<4)|(b[3]&0xF)`, `width = b[4]`, `pressure = b[5]`.
- FWINFO: `fw, ~fw, x_num, y_num, x_max>>8, x_max, y_max>>8, y_max, ...`;
  живой чип — это `fw + ~fw == 0xFF`.

Host-тест:

```
cd hackios/tools
cc -Wall -Wextra -O2 -o /tmp/vayu_nvt_test vayu_nvt_test.c ../xnu/files/bsd/dev/vayu_nvt.c
/tmp/vayu_nvt_test        # PASSED: 0 failure(s)
```

Он проверяет ровно то, что легко испортить: три байта страницы, кадрирование чтения и записи,
разбор двух пальцев и «палец поднят».

## Как это включается в сборку

1. Файлы `vayu_nvt.c`, `vayu_touch.c` добавить в `bsd/conf/files` (рядом с `redwood_goodix.c`)
   и в список объектов — так же, как это сделано для redwood в `xnu/redwood.patch`.
2. В `xnu/files/bsd/dev/redwood_input.c`, в `redwood_input_init()`, вызвать `vayu_touch_init()`
   вместо `redwood_goodix_init()` (в форке под vayu — напрямую; если дерево должно собирать
   оба устройства, то под `#if VAYU_PORT`).
3. Загрузочные аргументы: `touchscreen=1` (обязательно), `touch_poll_us=2000` (необязательно).

## Что должно появиться в логе при первом запуске

```
vayu-touch: Novatek NT36672C firmware <N>, 18x36 channels, 1080x2400 coordinates, 0 keys
vayu-touch: engine at 0xc80000, 19200000 Hz source, SPI divider 2, FIFO <N> words, interrupt on GPIO 122
vayu-touch: ready; the interrupt line is looked at every 2000 us
```

Если вместо этого:

- `cannot map the registers` — неверная база/размер окна (сверить с ACPI `SP18`);
- `the serial engine has no SPI firmware` или `FIFO interface is disabled` — не тот serial
  engine: проверить `0xC80000` и что UEFI не оставил SE в GSI/DMA-режиме;
- `the engine's clock stays off` — не совпали биты vote в GCC 0x52014 (там же лежат
  `s_ahb`=бит 1, `m_ahb`=бит 2, SE0=бит 4);
- `the chip does not answer` — питание тача (рельс не описан в DT; см.
  `docs/VAYU-SUBSYSTEMS.md`), либо CS не переключён на `qup17` (mux 1);
- `firmware info is broken` — чип отвечает, но прошивка не загрузилась (нет `BOOT_RDY`):
  это уже работа для загрузчика прошивки Novatek, которого здесь нет.

## Чего в драйвере тача сознательно нет

Обновление прошивки, MP-тест, жесты, сон/пробуждение чипа, прерывания (только опрос линии
INT каждые `touch_poll_us`). Всё это есть в вендорском `nt36xxx.c` и переносится поверх
работающего чтения отчётов, а не вместо него.
