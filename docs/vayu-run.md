# Запуск iOS на POCO X3 Pro (vayu)

Проверенная последовательность для текущей рабочей копии. Запуск временный: UEFI, ядро и
system.apfs загружаются в RAM телефона; Android-разделы не стираются и не прошиваются.

> Без компьютера и без `xl` то же самое делается через TWRP: boot-образ с UEFI + ядром
> прошивается один раз, а `system.apfs` кладётся в раздел `darwin`, откуда загрузчик сам
> копирует его в RAM. См. [vayu-twrp.md](vayu-twrp.md).

## Требования

- Разблокированный загрузчик, рабочие `adb`/`fastboot`, USB-отладка.
- Собранные `xnuloader/loader.efi`, `userland/system.apfs` и ядро. `xl` сначала берёт свежее
  `xnu-src/xnu-8796.121.2/BUILD/obj/DEVELOPMENT_ARM64_BCM2837/mach.development.bcm2837`, если оно
  есть, и только потом использует `prebuilt/mach.development.bcm2837`.
- Инструмент `xl` и библиотеки host-fastboot доступны через `PATH`/`LD_LIBRARY_PATH`.
- Телефон должен определяться как `xnuloader fastboot`, а не как Android fastboot.

## Запуск

Из каталога `hackios`:

```sh
export PATH="$HOME/.local/vayu-tools/usr/bin:$HOME/.local/platform-tools/platform-tools:$PATH"
export LD_LIBRARY_PATH="$HOME/.local/vayu-tools/usr/lib/x86_64-linux-gnu:$HOME/.local/platform-tools/platform-tools:$LD_LIBRARY_PATH"

./xl state
```

Если телефон в Android, `./xl enter` загружает loader через `fastboot boot` без прошивки. Если
loader уже загружен, после предыдущей сессии выполните `./xl reload`, затем проверьте `./xl state`
и `./xl log`. Убедитесь, что loader сообщает платформу `vayu` и показывает доступную RAM:

```sh
./xl memmap
```

Перед каждой новой сессией передайте system APFS в RAM (около 2,4 GB; во время `fastboot stage`
команда может долго ничего не печатать):

```sh
./xl ramdisk userland/system.apfs
```

Запустите актуальный собранный kernel для vayu:

```sh
XL_KERNEL="$PWD/xnu-src/xnu-8796.121.2/BUILD/obj/DEVELOPMENT_ARM64_BCM2837/mach.development.bcm2837" \
XL_SECS=900 XL_FOLLOW=10 XL_FOLLOW_KEEP=1 \
XL_CMDLINE='debug=0 cpus=8 rd=md0 touchscreen=1 ts_norst=1 ts_poll=1 touch_poll_us=8000 touch_log=0 bootcpu=7 buttons=1 cpufreq=1 cpufreq_profile=1 ddr=2 gpu=1 adreno_speed=4 battery=1 caenv=FD_MESA_DEBUG=sysmem ca_vbl=1 fbscale=3 fb_filter=2 fb_threads=6 fb_pri=92 fb_hz=120 fb_ca_hz=120 fb_queue=2 glwait=0 wallpaper_fallback=1 cam=5 cam_after=0' \
./xl run
```


Для vayu оба варианта панели J20S в device tree описаны как 1080×2400 при 120 Гц. `fb_hz=120` задаёт ритм предъявления кадров в MiniIOMobileFramebuffer, а `fb_ca_hz=120` публикует 120 Гц для CoreAnimation. Это не перепрограммирует DSI-контроллер: физическую частоту нужно подтвердить отдельно. Диагностический запуск может добавить `display_probe=1 fb_measure=1 fb_intf=0x0ae6b800`; сначала выполняется безопасная проверка и включение шинного такта display-регистров, затем `fb_measure` считает реальные обновления INTF1. Не добавляйте `cam_mode=4`, если проверяется экран, а не режим камеры 1080p120.

Сессия ограничена 900 секундами. `./xl run` печатает живой лог, а `XL_FOLLOW_KEEP=1` сохраняет
снимки лога в `logs/`. У vayu линия прерывания сенсора не работает, поэтому обычный профиль
проверяет touch event buffer каждые 8 ms и не печатает каждое касание. Прежние `touch_poll_us=2000`
и `touch_log=1` создавали 500 опросов/с и потоковый лог на каждое событие; эти значения теперь
оставлены для специальной диагностики сенсора.
Не запускайте старый `run_ios.sh`: для воспроизведения удачного запуска используйте актуальные
kernel/loader и команду выше.

## Проверка и возврат

Пока ядро отвечает, можно запросить экран и состояние:

```sh
./xl screenshot logs/vayu-screen.png
./xl state
./xl log
```

Признаки успешной загрузки: в логе запущен `SpringBoard`, идут новые `redwood-gl: frame N`, а
на экране появился SpringBoard. Одного запуска SpringBoard недостаточно, чтобы считать UI
полностью работоспособным.

Чтобы штатно завершить сессию, удерживайте пять касаний на экране 1,5 секунды (если сенсор
работает) либо дождитесь тайм-аута `XL_SECS`; затем загрузчик вернёт управление. Из loader можно
вернуться в Android командой `./xl reboot`. Не используйте `fastboot flash` для этого RAM-запуска.

## Если запуск остановился

- `no memory window` / `no free block`: перезагрузите loader (`./xl reload`), посмотрите `./xl memmap`
  и повторите передачу `./xl ramdisk userland/system.apfs`.
- `xl state` = `absent` во время работающего ядра не доказывает зависание loader: смотрите, растут ли
  heartbeat в live-логе и номер `redwood-gl: frame`.
- Если heartbeat перестал расти, сохраните свежий `logs/*run*.log.live` до перезапуска. Скриншот
  доступен только пока USB fastboot-интерфейс loader отвечает.
- Если экран чёрный/на логотипе, но `SpringBoard` запущен и кадры идут, зафиксируйте это как
  отдельную проблему display/overlay, а не как подтверждение успешного рабочего стола.

## Текущие ограничения дисплея и питания

- POCO X3 Pro использует PM8150L WLED для подсветки панели. В XNU пока нет драйвера, который
  меняет уровень WLED, поэтому ползунок яркости iOS не меняет физическую яркость.
- Настоящий suspend/resume на vayu пока не реализован. Idle timer экрана и sleepd здесь отсутствуют;
  кнопка питания пока не гарантирует гашение дисплея.
- Короткое нажатие кнопки питания передаётся iOS как lock/power HID event. Удержание кнопки 3 s
  вызывает полное выключение через PSCI; вернись в Android из loader.
- Масштаб интерфейса оставлен штатным 3x; программная композиция Mesa всё ещё может давать рывки.
- `glwait=0` не блокирует поток CoreAnimation до завершения команд Adreno: кадр передаётся дальше,
  а дисплейный поток ждёт готовность поверхности перед выводом. Вернуть синхронное ожидание можно
  через `GL_WAIT=1` в профиле устройства или `glwait=1` в командной строке.
