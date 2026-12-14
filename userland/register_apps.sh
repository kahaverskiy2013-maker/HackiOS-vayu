#!/var/jb/bin/sh
sleep 15
/redwood/TrollStore.app/TrollStore --repair-all >/dev/null 2>&1
for app in \
	/redwood/VayuPerformance.app \
	/redwood/VayuHaptic.app \
	/redwood/VayuTouch.app \
	/redwood/VayuVPN.app \
	/redwood/FakePass.app \
	/redwood/TrollStore.app \
	/redwood/Aemulo.app \
	/Applications/MobileSlideShow.app \
	/Applications/Files.app \
	/var/jb/Applications/*.app; do
	[ -d "$app" ] || continue
	[ "${app##*/}" = "Sileo.app" ] && continue
	/var/jb/usr/bin/uicache -p "$app" >/dev/null 2>&1
done
/var/jb/usr/bin/uicache -u /redwood/VayuPhone.app >/dev/null 2>&1
