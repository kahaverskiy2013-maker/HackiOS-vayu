/*
 * media_start: mediaserverd, started a little late.
 *
 * mediaserverd carries the flashlight (FigFlashlight -> the kernel's /dev/redwood-torch) and the
 * camera, but started with the rest of the daemons it costs the display: the window server never
 * gets past the boot overlays. Started once the interface is up, it does not.
 *
 * The first version exec'd mediaserverd directly.  That made the process run, but launchd did
 * not own its Mach services, so Camera could not look up capturesource/capturesession.  Load the
 * stock job after the UI is ready; launchd then registers all of the services before starting the
 * real daemon.  The plist lives in /redwood/etc so it is not scanned during the first launchd
 * batch.
 *
 * usage: media_start [SECONDS]      (default 60)
 */
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

int
main(int argc, char **argv)
{
	unsigned seconds = argc > 1 ? (unsigned)strtoul(argv[1], NULL, 10) : 60;

	sleep(seconds);
	/* /var/jb is grafted by init on the system image and carries Procursus launchctl. */
	pid_t child = fork();
	if (child == 0) {
		execl("/var/jb/usr/bin/launchctl", "launchctl", "bootstrap", "user/501",
		      "/redwood/etc/com.apple.mediaserverd.plist", (char *)NULL);
		_exit(127);
	}
	int status = 127;
	if (child > 0)
		waitpid(child, &status, 0);
	if (child > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0)
		return 0;
	/* Keep a useful fallback for a boot without the package-manager prefix. */
	execl("/usr/sbin/mediaserverd", "mediaserverd", (char *)NULL);
	perror("media_start: launchctl bootstrap and /usr/sbin/mediaserverd both failed");
	return 127;
}
