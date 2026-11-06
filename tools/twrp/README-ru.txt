HackiOS на POCO X3 Pro (vayu)
=============================

Что это
-------
Телефон загружает ядро XNU и пользовательское окружение iOS 16.5. В boot-образе лежат
UEFI, загрузчик xnuloader и ядро; большой образ системы (system.apfs, ~2,4 ГБ) хранится
в свободном хвосте раздела super (динамические разделы Android кончаются ниже), и загрузчик
при каждом старте сам копирует его в RAM.

Android не стирается: userdata, cust и система остаются на месте. Заменяется только
раздел boot. Чтобы вернуться в Android, прошейте HackiOS-vayu-Restore-Android.zip.

Что положить на телефон
-----------------------
  HackiOS-vayu-Installer.zip
  system.apfs

Установка
---------
1. TWRP -> Install -> выбрать HackiOS-vayu-Installer.zip -> свайп.
   Скрипт прошьёт boot и, если найдёт system.apfs, запишет его в свободный хвост super.
2. Reboot. Появится меню xnuloader: через 15 секунд iOS запустится сам, либо нажмите
   Power. Громкость +/- переключает пункты.

Если system.apfs не лежал на телефоне, скопируйте его и выполните в TWRP -> Terminal:
   sh /sdcard/HackiOS/write-sysimg.sh /sdcard/system.apfs

Возврат в Android
-----------------
TWRP -> Install -> HackiOS-vayu-Restore-Android.zip -> свайп. Reboot.

Обновление
----------
- новый system.apfs: снова выполнить write-sysimg.sh (boot перепрошивать не нужно);
- новое ядро или root.apfs: снова прошить HackiOS-vayu-Installer.zip.

Проверка (если подключён компьютер)
-----------------------------------
   fastboot getvar product        # должно быть xnuloader
   fastboot oem sysimg           # размер образа и его блок в super
   fastboot get_staged log.txt   # лог загрузчика
