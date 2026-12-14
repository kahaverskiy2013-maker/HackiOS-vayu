#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

#define DIR_PATH "/var/mobile/Library/VayuVPN"
#define ENABLED_PATH DIR_PATH "/enabled"
#define RELOAD_PATH DIR_PATH "/reload"
#define CONFIG_PATH DIR_PATH "/config.json"
#define PID_PATH DIR_PATH "/xray.pid"
#define LOG_PATH DIR_PATH "/xray.log"
#define XRAY_BIN "/redwood/bin/xray"
#define PROXY_BIN "/redwood/bin/vayu_proxy"

static void dump_log(void) {
	int fd = open(LOG_PATH, O_RDONLY);
	if (fd < 0) { fprintf(stderr, "vayu_vpnd: no %s\n", LOG_PATH); return; }
	off_t end = lseek(fd, 0, SEEK_END);
	lseek(fd, end > 2048 ? end - 2048 : 0, SEEK_SET);
	char buf[2049]; ssize_t n = read(fd, buf, 2048);
	close(fd);
	if (n > 0) { buf[n] = 0; fprintf(stderr, "vayu_vpnd: xray.log tail:\n%s\n", buf); }
}

/* one request through xray's HTTP inbound, to see whether the tunnel carries anything */
static void tun_test(void) {
	int s = socket(AF_INET, SOCK_STREAM, 0);
	if (s < 0) return;
	struct timeval tv = { 15, 0 };
	setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
	struct sockaddr_in a = { 0 };
	a.sin_len = sizeof(a); a.sin_family = AF_INET; a.sin_port = htons(80);
	inet_pton(AF_INET, "1.1.1.1", &a.sin_addr);
	if (connect(s, (struct sockaddr *)&a, sizeof(a)) != 0) {
		fprintf(stderr, "vayu_vpnd: tun-test: connect 1.1.1.1:80 failed\n");
		close(s); return;
	}
	const char *req = "GET /cdn-cgi/trace HTTP/1.1\r\nHost: 1.1.1.1\r\nConnection: close\r\n\r\n";
	write(s, req, strlen(req));
	char buf[1024]; ssize_t n, tot = 0;
	while (tot < (ssize_t)sizeof(buf) - 1 && (n = read(s, buf + tot, sizeof(buf) - 1 - tot)) > 0) tot += n;
	close(s);
	buf[tot > 0 ? tot : 0] = 0;
	char *ip = strstr(buf, "ip="), *loc = strstr(buf, "loc=");
	if (ip) { char *e = strchr(ip, '\n'); if (e) *e = 0; }
	if (loc) { char *e = strchr(loc, '\n'); if (e) *e = 0; }
	fprintf(stderr, "vayu_vpnd: tun-test: %zd bytes, %s %s\n", tot, ip ? ip : "(no ip)", loc ? loc : "");
}

static void self_test(void) {
	int s = socket(AF_INET, SOCK_STREAM, 0);
	if (s < 0) return;
	struct timeval tv = { 15, 0 };
	setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
	struct sockaddr_in a = { 0 };
	a.sin_len = sizeof(a); a.sin_family = AF_INET; a.sin_port = htons(10809);
	a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (connect(s, (struct sockaddr *)&a, sizeof(a)) != 0) {
		fprintf(stderr, "vayu_vpnd: self-test: cannot connect to 127.0.0.1:10809\n");
		close(s); return;
	}
	const char *req = "GET http://ifconfig.me/ip HTTP/1.1\r\nHost: ifconfig.me\r\nUser-Agent: curl/8\r\nConnection: close\r\n\r\n";
	write(s, req, strlen(req));
	char buf[1024]; ssize_t n, tot = 0;
	while (tot < (ssize_t)sizeof(buf) - 1 && (n = read(s, buf + tot, sizeof(buf) - 1 - tot)) > 0) tot += n;
	close(s);
	buf[tot > 0 ? tot : 0] = 0;
	for (ssize_t i = 0; i < tot; i++) if (buf[i] == '\r') buf[i] = ' ';
	fprintf(stderr, "vayu_vpnd: self-test: %zd bytes: %.400s\n", tot, buf);
}

static void run_proxy(const char *mode) {
	pid_t p = 0;
	if (strcmp(mode, "on") == 0) {
		char *argv[] = { PROXY_BIN, "on", "127.0.0.1", "10809", "10808", NULL };
		if (posix_spawn(&p, PROXY_BIN, NULL, NULL, argv, environ) == 0 && p > 0) {
			int st = 0; waitpid(p, &st, 0);
			fprintf(stderr, "vayu_vpnd: vayu_proxy on -> status %d (euid %d)\n", st, (int)geteuid());
		} else fprintf(stderr, "vayu_vpnd: spawn vayu_proxy failed\n");
	} else {
		char *argv[] = { PROXY_BIN, "off", NULL };
		if (posix_spawn(&p, PROXY_BIN, NULL, NULL, argv, environ) == 0 && p > 0) {
			int st = 0; waitpid(p, &st, 0);
		}
	}
}

static void write_pid(pid_t pid) {
	int fd = open(PID_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd >= 0) {
		char buf[32];
		int n = snprintf(buf, sizeof(buf), "%d\n", (int)pid);
		if (n > 0) write(fd, buf, (size_t)n);
		close(fd);
		chown(PID_PATH, 501, 501);
	}
}

/* the config with loglevel raised to debug, and its outbounds printed with secrets blanked */
static int config_has_tun;

static void prepare_config(void) {
	int fd = open(CONFIG_PATH, O_RDWR);
	if (fd < 0) return;
	static char buf[65536];
	ssize_t n = read(fd, buf, sizeof(buf) - 1);
	if (n <= 0) { close(fd); return; }
	buf[n] = 0;
	config_has_tun = strstr(buf, "\"tun\"") != NULL;
	char *l = strstr(buf, "\"warning\"");
	if (l) { memcpy(l, "\"debug\"  ", 9); lseek(fd, 0, SEEK_SET); write(fd, buf, (size_t)n); }
	close(fd);
	static char red[65536];
	strcpy(red, buf);
	const char *keys[] = { "\"id\"", "\"password\"", "\"publicKey\"", "\"shortId\"", NULL };
	for (int k = 0; keys[k]; k++) {
		for (char *q = strstr(red, keys[k]); q; q = strstr(q + 1, keys[k])) {
			char *v = strchr(q + strlen(keys[k]), '"');
			if (!v) break;
			for (v++; *v && *v != '"'; v++) *v = '*';
		}
	}
	char *o = strstr(red, "\"outbounds\"");
	fprintf(stderr, "vayu_vpnd: config outbounds: %.900s\n", o ? o : red);
}

static pid_t start_xray(void) {
	prepare_config();
	posix_spawn_file_actions_t fa;
	posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_addopen(&fa, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
	posix_spawn_file_actions_addopen(&fa, STDOUT_FILENO, LOG_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	posix_spawn_file_actions_addopen(&fa, STDERR_FILENO, LOG_PATH, O_WRONLY | O_CREAT | O_APPEND, 0644);
	pid_t child = 0;
	char *argv[] = { XRAY_BIN, "run", "-c", CONFIG_PATH, NULL };
	int rc = posix_spawn(&child, XRAY_BIN, &fa, NULL, argv, environ);
	if (rc != 0) {
		fprintf(stderr, "vayu_vpnd: spawn xray failed: %s\n", strerror(rc));
		child = 0;
	} else fprintf(stderr, "vayu_vpnd: xray started pid %d (uid %d)\n", (int)child, (int)getuid());
	posix_spawn_file_actions_destroy(&fa);
	chown(LOG_PATH, 501, 501);
	if (child > 0) {
		write_pid(child);
		if (config_has_tun) { fprintf(stderr, "vayu_vpnd: tun mode, all traffic through utun9\n"); run_proxy("off"); }
		else run_proxy("on");
	}
	return child;
}

int main(void) {
	pid_t child = 0;
	int ticks = 0;
	setvbuf(stderr, NULL, _IONBF, 0);
	fprintf(stderr, "vayu_vpnd: up, uid %d euid %d\n", (int)getuid(), (int)geteuid());
	for (;;) {
		struct stat st;
		int want = (stat(ENABLED_PATH, &st) == 0 && stat(CONFIG_PATH, &st) == 0);
		int reload = (stat(RELOAD_PATH, &st) == 0);

		if (child > 0) {
			int wst = 0;
			pid_t r = waitpid(child, &wst, WNOHANG);
			if (r == child || (r < 0 && kill(child, 0) != 0)) {
				fprintf(stderr, "vayu_vpnd: xray exited, status %d\n", wst);
				dump_log();
				sleep(2);
				child = 0;
				unlink(PID_PATH);
			}
		}

		if ((!want || reload) && child > 0) {
			kill(child, SIGTERM);
			for (int i = 0; i < 10; i++) {
				int wst = 0;
				if (waitpid(child, &wst, WNOHANG) == child) break;
				usleep(100000);
			}
			kill(child, SIGKILL);
			waitpid(child, NULL, 0);
			child = 0;
			unlink(PID_PATH);
			if (!want) run_proxy("off");
		}
		if (reload) unlink(RELOAD_PATH);

		/* xray's init panics while the clock is still in 1970 (before timesync) */
		if (want && child == 0 && time(NULL) > 1700000000) {
			child = start_xray();
		}
		if (child > 0 && (++ticks % 100) == 20) { /* ~6 s after start, then every 30 s */
			self_test();
			if (config_has_tun) tun_test();
			dump_log();
		}
		if (child == 0) ticks = 0;
		usleep(300000);
	}
	return 0;
}
