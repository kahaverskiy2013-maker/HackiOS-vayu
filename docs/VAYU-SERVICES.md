# Сервисы vayu: почему «всё отключено» и что включено теперь

Это заметка про launchd-сервисы (фоновые демоны и launch angels) в образе vayu:
обои, Фото и всё остальное, что «не запускалось». Она дополняет
[VAYU-GRAPHICS.md](VAYU-GRAPHICS.md) и [vayu-twrp.md](vayu-twrp.md).

## Причина: `REST=1` молча не работал

В `userland/mkjobs.py` в цикле `--rest` была переменная с тем же именем, что и
имя plist-файла:

```python
for directory, name in rest_jobs:      # name — com.apple.assetsd.plist
    ...
    for name in ('RWA_PACKED16',):     # ← перекрывает name
        ...
    with open(f'{dest}/{name}', 'wb') as f:
```

`RWA_PACKED16` перекрывал `name`, и **каждый** из 378 «остальных» job'ов
записывался в один и тот же файл `LaunchDaemons/RWA_PACKED16` (без `.plist`),
а не в свой. Поэтому даже с `REST=1` в образе оставалось ~30 job'ов: те, что
перечислены явно в `IOS_JOBS`. Всё остальное — `assetsd`, `tccd`,
`mediaserverd`, `mediaremoted`, `medialibraryd` и т. д. — отсутствовало.

Исправлено: внутренняя переменная называется `setting`, и `REST=1` теперь
действительно кладёт в `root.apfs` все on-demand job'ы.

## Что добавлено явно

В безопасный набор `IOS_JOBS` (userland/build.sh) добавлены `com.apple.assetsd`
и `com.apple.tccd`: это реальные владельцы `com.apple.photos.service` и
`com.apple.tccd`, которые запрашивает `PhotosPosterProvider`. Также явно
добавлен `com.apple.PaperBoard` рядом с `com.apple.PosterBoard`: PosterBoard
рисует живые обои, PaperBoard — их статичную подложку/локскрин. Оба — launch
angels; `mkjobs.py` оставляет их demand-startable, снимая
`_ExperimentalNonLaunching` (но не включая тяжёлые фоновые демоны).

## Что теперь доступно на demand

Собран `root.apfs` с `REST=1`: 408 job'ов вместо 31. Среди них:

| Сервис | Зачем |
|---|---|
| `com.apple.assetsd` | `com.apple.photos.service`, библиотека Фото |
| `com.apple.tccd` | разрешения (TCC), которых PhotosPoster не находил |
| `com.apple.medialibraryd` | медиатека |
| `com.apple.cloudphotod` | iCloud-фото (сеть) |
| `com.apple.mediaserverd` | декодирование HEIC/видео для Photos и обоев |
| `com.apple.mediaremoted` | now playing / медиа-сервисы SpringBoard |
| `com.apple.nanoregistryd`, `com.apple.nanoprefsyncd` | NanoRegistry, на котором mediaserverd ждал в других портах |
| `com.apple.PaperBoard`, `com.apple.PosterBoard` | обои |

Все они стартуют **по запросу** (RunAtLoad/KeepAlive сняты), поэтому бoot
не должен становиться тяжелее от того, что их 408, а не 31.

## Что всё ещё отключено намеренно

`DENY` в `mkjobs.py` не даёт попасть в образ сервисам, которые на этом ядре
падают или зацикливаются:

`photoanalysisd` (анализ лиц/мест — не нужен для просмотра снимков),
`avconferenced` (FaceTime), `homed`, `routined`, `duetexpertd`, `syncdefaultsd`,
`CommCenter` (модем), `locationd`, `bluetooth`, `wifi` (кроме `wifid`),
`camera` (камера через отдельный драйвер) и т. п.

Один из них можно попробовать, не меняя `DENY`:

```sh
ALLOW="photoanalysisd" GL=1 REST=1 userland/build.sh
```

## Как проверить на телефоне

После установки нового boot-образа в логе должно появиться, что сервисы
находятся, а не «failed lookup»:

```
service stub created for com.apple.assetsd
service stub created for com.apple.tccd
```

Раньше для PhotosPoster было:

```
failed lookup: name = com.apple.tccd ... error = 3: No such process
failed lookup: name = com.apple.photos.service ... error = 3: No such process
```

Теперь `assetsd` и `tccd` в образе есть, и эти lookup'ы должны разрешаться.
Обои: PosterBoard/PaperBoard + mediaserverd/mediaremoted; в логе больше не
должно быть `scene-create watchdog transgression` у PosterBoard через 10 с.

Ограничение: на телефоне это ещё не проверено — телефон не был подключён
по adb/fastboot. Если Photos/обои всё ещё пустые, смотреть в логе:

- `PosterBoard` — есть ли `scene-create watchdog`;
- `PhotosPosterProvider` — какие `failed lookup` остались;
- `assetsd` — стартовал ли он после открытия Фото.

## Итог подбора (ноябрь 2026): рабочий набор — база + `assetsd` + `tccd`

Проверено на телефоне с `fb_filter=0 fb_pri=0 fb_hz=60`:

| Набор | Первый кадр | Что видно |
|---|---|---|
| 29 job'ов (эталон) | да, 42–58 fps | домашний экран, иконки, док, Настройки рисуются |
| + `assetsd` + `tccd` | да, 3380 кадров за 170 с | то же + Фото/скриншоты/выбор обоев |
| + `mediaserverd` (и `mediaremoted`/`medialibraryd`) | **нет** | SpringBoard ждёт `coremedia.*` и не доходит до `systemShellDidFinishLaunching` |
| + `configd` + `profiled` | **нет** | SpringBoard ждёт `SystemConfiguration.configd` на старте |
| 60 job'ов | нет | 88 процессов, кадр 1 и всё |
| 408 job'ов (`REST=1`) | да, но 6 fps | все виджеты поднимаются сразу; работает, но непригодно |

Вывод: `mediaserverd` и `configd` нельзя ставить в один набор с базой — они
регистрируют Mach-сервисы, которых SpringBoard ждёт синхронно, и подвешивают
первый кадр. При этом `assetsd`/`tccd` безопасны и дают Фото, сохранение
скриншотов и доступ к библиотеке для обоев.

Настройки (`Preferences`) с этим набором **полностью отрисовываются**
(Sign in, Airplane Mode, Wi-Fi, Bluetooth, Notifications, Sounds & Haptics,
Focus, Screen Time, General, Control Center, Display & Brightness, Home Screen),
но сетевые панели остаются пустыми без `configd` — это отдельная задача.

### Как снимать лог «зависшего» экрана

Если экран чёрный, а система жива (launchd пишет в лог), нужен
`loader_return_after=N` в boot-args: ядро само вернёт управление загрузчику
через N секунд, и `xl`/`fastboot oem log` снова работает. Без этого после
`usb_handover=1` лог не забрать.

```sh
RETURN_AFTER=150 STOCK_BOOT=$HOME/vayu-build/backup/infinity-boot.img \
    ./tools/mk-twrp-zip.sh
```

## USB-сеть (CDC-ECM) — интегрирована в исходники

Из бандла `hakios-vayu-usbnet-bundle` перенесены:

- `xnu/files/bsd/dev/vayu_usbnet.c`, `vayu_usbnet_ecm.c`;
- `xnu/files/bsd/sys/vayu_usbnet.h`;
- Ethernet-объекты для `configd`/SystemConfiguration — в конец
  `xnu/files/iokit/Kernel/RedwoodWLAN.cpp` (`VayuEthernetStart`);
- `vayu_usbnet_init()` вызывается из `redwood_net_init()`
  (`xnu/files/bsd/dev/redwood_net.c`);
- handover в `xnuloader/loader.c` (`usb_take`/`usb_given`, `usb_restart()`);
- поля и accessor'ы в `xnu/files/osfmk/arm64/loader_return.c`;
- `xnu/add-vayu.sh` добавляет `vayu_usbnet*.c` в `bsd/conf/files`.

Сборка: `USB_NET=1 USB_NET_DELAY=10` (добавляет
`vayu_usbnet=3 usb_handover=1 usbnet_delay=N`). Проверено: телефон
перечисляется на хосте как `18d1:d00e Google Inc. vayu usbnet`, создаётся
интерфейс `enx...` с MAC `02:a0:b0:c0:d0:02`. DHCP от iOS не приходит, пока в
образе нет `configd`; для статического адреса есть `usbnet_static=1`
(ядро ставит 10.11.0.2/24 и маршрут через 10.11.0.1).

Важно: с `usb_handover=1` загрузчик отдаёт USB ядру через `usbnet_delay`
секунд и перестаёт отвечать на fastboot до возврата ядра. Для отладки
графики собирать без `USB_NET`.
