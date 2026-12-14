# Запуск iOS на POCO X3 Pro без компьютера: установка из TWRP

Это вариант RAM-запуска из [vayu-run.md](vayu-run.md), но без кабеля и без `xl`:
boot-образ один раз прошивается из TWRP, а `system.apfs` (2,4 GB) лежит в телефоне,
в свободном хвосте раздела `super`. Загрузчик `xnuloader` при старте сам читает образ
оттуда в оперативку и запускает iOS. Ядро и userland не меняются.

## Что куда пишется

| Что | Куда | Размер |
|---|---|---|
| UEFI + `xnuloader` + ядро + `root.apfs` | раздел `boot` | `HackiOS-vayu-iOS16.5-boot.img`, ~19 MB |
| `system.apfs` | `super`, блок 1310720 (5 GiB от начала раздела) | 2,4 GB |

На этом телефоне динамические разделы Android (`system`, `vendor`, `product`, `odm`,
`system_ext`) заканчиваются на 4,995 GiB раздела `super`, а сам `super` — 8,5 GiB.
Хвост с 5 GiB свободен, и образ туда влезает с запасом ~1,1 GiB.

`userdata`, `cust`, таблица разделов и все остальные разделы Android **не меняются**.
Если позже обновлять ROM и динамические разделы вырастут в этот хвост, образ нужно будет
записать заново (или обновиться на новую сборку HackiOS).

## Файлы

Собрать всё одной командой:

```sh
cd hackios
tools/mk-twrp-zip.sh
```

Получается:

```
out/HackiOS-vayu-Installer.zip          — прошивается в TWRP: boot + образ системы
out/HackiOS-vayu-Restore-Android.zip    — вернуть стоковый boot и Android
out/HackiOS-vayu-iOS16.5-boot.img       — boot-образ отдельно (для Install Image)
out/HackiOS-vayu-README.txt             — краткая инструкция
out/write-sysimg.sh                     — записать system.apfs в super вручную
```

На телефон скопировать `HackiOS-vayu-Installer.zip`, `system.apfs` и (на всякий случай)
`HackiOS-vayu-Restore-Android.zip`.

## Установка

### 1. Прошить zip

TWRP → **Install** → выбрать `HackiOS-vayu-Installer.zip` → провести ползунок.

Скрипт:

- проверит, что пишет именно в `boot`;
- прошьёт `HackiOS-vayu-iOS16.5-boot.img` и сверит прочитанное;
- если найдёт `system.apfs` (`/sdcard`, `/sdcard/HackiOS`, `/external_sd`, `/usb_otg`) —
  запишет его в свободный хвост `super` и сверит первый и последний блок;
- положит `write-sysimg.sh` и инструкцию в `/sdcard/HackiOS/`.

Если `system.apfs` на телефоне ещё нет, после установки скопируйте его и выполните в
TWRP → **Advanced → Terminal**:

```sh
sh /sdcard/HackiOS/write-sysimg.sh /sdcard/HackiOS/system.apfs
```

Можно и просто прошить boot-образ вручную: TWRP → **Install** → **Install Image** →
`HackiOS-vayu-iOS16.5-boot.img` → раздел **Boot**.

### 2. Загрузиться

Перезагрузка. Появятся UEFI и меню:

- **kernel: ready** — ядро внутри boot-образа;
- **root image (md0): 2421 MB on the phone (copied to RAM)** — образ найден в `super`;
- через 15 секунд iOS стартует сам, либо сразу по кнопке **Power**;
- **Volume +/-** — выбор пункта, **Power** — подтверждение.

В этот момент `xnuloader` читает 2,4 GB из `super` в оперативку (несколько секунд),
кладёт образ туда же, куда его раньше клал `xl ramdisk`, и запускает ядро.
Дальше всё как в обычном RAM-запуске.

## Возврат в Android

TWRP → **Install** → `HackiOS-vayu-Restore-Android.zip` → свайп. Скрипт вернёт стоковый
boot-образ и проверит запись. После перезагрузки — Android.

Альтернатива: TWRP → **Install Image** → `backup_boot.img` (из `~/vayu-build/backup/`) →
раздел **Boot**. Пункт **Reboot to Android** в меню `xnuloader` сработает только если
стоковый boot заранее положен в `cust` (`tools/make-cust.py` + прошивка `cust`).

TWRP при этом остаётся в recovery и доступен как обычно.

## Обновить систему или ядро

- **Новый `system.apfs`** — снова `write-sysimg.sh` (или перепрошить `Installer.zip`),
  boot трогать не нужно. Скрипт проверяет `vayu`, геометрию `super`, APFS-заголовок и то,
  что целевой диапазон уже содержит APFS-образ либо полностью нулевой; рост образа больше
  16 MiB требует отдельной проверки свободного места.
- **Новое ядро / `root.apfs` / аргументы** — `tools/mk-twrp-zip.sh` и снова
  `HackiOS-vayu-Installer.zip`. Если образ системы уже лежит в `super`, можно не
  переписывать 2,4 GB: TWRP → **Install** → **Install Image** →
  `HackiOS-vayu-iOS16.5-boot.img` → **Boot**.

## Графика и плавность

Boot-аргументы, с которыми образ собирается по умолчанию:

```
fbscale=3 fb_filter=2 fb_threads=6 fb_pri=92 fb_hz=60 fb_queue=2
ca_vbl=1 glwait=0
```

`fb_filter=2` — «ближайший сосед» пока картинка движется и билинейно один раз после
остановки; `fb_pri=92` поднимает приоритет потоков, которые кладут кадр в память
панели; `fb_hz=60` — родная частота панели vayu. Подробности и что ещё можно
включить (`fbscale=2`, `fb_beam`) — в [VAYU-GRAPHICS.md](VAYU-GRAPHICS.md).

Проверить частоту кадров и время драйвера можно по строке в логе:

```
MiniIOMobileFramebuffer: N frames in 5000 ms (NN a second), X us each in the driver ...
```

Для сборки альтернативного более холодного boot-образа, не меняя обычный профиль:

```sh
COOL=1 tools/mk-twrp.sh
```

Профиль оставляет экран на 60 Hz, Wi-Fi и динамическое управление частотами, но не запускает при
старте реальные камеры/автофокус, cellular/LTE-клиент, NFC, интерфейс torch и определение
наушников; убирает высокий DDR vote и `noubwc`, ставит `fb_queue=1` и снижает опрос сенсора до
125 Hz. Остаётся сбалансированный CPU governor с его touch-boost; thermal throttle начинается с
65 °C, жёсткий уровень остаётся 80 °C. Профиль не переключает дисплей на 120 Hz. Очередь в один кадр
может чаще пропускать кадры под нагрузкой.
Для теста камеры в этом профиле:

```sh
COOL=1 COOL_CAMERA=1 tools/mk-twrp.sh                 # 15 fps: меньше нагрузки на CPU
COOL=1 COOL_CAMERA=1 COOL_CAMERA_FPS=30 tools/mk-twrp.sh  # 30 fps: плавнее превью, но выше нагрузка
```

Профиль никогда не включает режим 120 Hz. Обычная сборка без `COOL=1` не меняет поведения.

## Сервисы: обои, Фото и остальное

Образ собирается с `REST=1` (это делает и `common/build.sh vayu`): в
`root.apfs` лежат не только 30 основных job'ов, а все on-demand сервисы iOS,
включая `assetsd` (`com.apple.photos.service`), `tccd`, `mediaserverd`,
`mediaremoted`, `medialibraryd`, `cloudphotod`, `PaperBoard` и `PosterBoard`.

Раньше `REST=1` молча не работал из-за ошибки в `userland/mkjobs.py`
(переменная цикла перекрывала имя plist-файла): все «остальные» job'ы
записывались в один файл `RWA_PACKED16`, и в образе оставалось ~30 сервисов.
Отсюда и пустые обои, и Фото без библиотеки. Подробности —
в [VAYU-SERVICES.md](VAYU-SERVICES.md).

## Если что-то не так

- В меню **root image: MISSING** — образ не найден. Проверьте, что `write-sysimg.sh`
  завершился словом `done` и что на телефоне есть раздел `super`
  (`/dev/block/by-name/super`).
- **`no super partition`** — телефон другой модели или раздел переименован.
- **`the image does not fit in super`** — образ больше свободного хвоста.
- Проверить, что видит загрузчик, можно по USB: `fastboot getvar product`
  (должно быть `xnuloader`), затем `fastboot oem sysimg` — в лог попадёт размер и блок
  найденного образа, `fastboot get_staged log.txt` его заберёт.
