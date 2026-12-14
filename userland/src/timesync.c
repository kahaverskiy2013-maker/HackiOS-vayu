/*
 * timesync: lightweight SNTPv4 daemon for HackiOS (libmini, static Mach-O).
 *
 * Queries well-known anycast NTP servers over UDP/123 (no DNS dependency)
 * and sets the system wall clock via settimeofday(2).
 *
 * When the clock is unset (< 2023-11-14), retries every 3 seconds until
 * network connectivity is up and a valid NTP reply is received.
 * Once synced, re-checks every 30 minutes and corrects drift >= 2 seconds.
 */
#include "mini.h"

#define AF_INET          2
#define SOCK_DGRAM       2
#define IPPROTO_UDP      17

#define SYS_recvfrom     29
#define SYS_settimeofday 122
#define SYS_sendto       133

#define NTP_PORT         123
#define NTP_EPOCH_DELTA  2208988800ULL   /* seconds between 1900-01-01 and 1970-01-01 */
#define MIN_VALID_UNIX   1700000000LL    /* 2023-11-14 22:13:20 UTC */

struct sockaddr_in {
	uint8_t  sin_len;
	uint8_t  sin_family;
	uint16_t sin_port;
	uint32_t sin_addr;
	uint8_t  sin_zero[8];
};

struct ntp_server {
	const char *name;
	uint8_t     ip[4];
};

static const struct ntp_server ntp_servers[] = {
	{ "162.159.200.1",  { 162, 159, 200,   1 } }, /* Cloudflare */
	{ "216.239.35.0",   { 216, 239,  35,   0 } }, /* Google time1 */
	{ "162.159.200.123",{ 162, 159, 200, 123 } }, /* Cloudflare */
	{ "216.239.35.4",   { 216, 239,  35,   4 } }, /* Google time2 */
	{ "17.253.34.125",  {  17, 253,  34, 125 } }, /* Apple */
	{ "194.190.168.1",  { 194, 190, 168,   1 } }, /* VNIIFTRI */
};

static uint16_t
htons16(uint16_t v)
{
	return (uint16_t)((v >> 8) | (v << 8));
}

static uint32_t
be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8)  |  (uint32_t)p[3];
}

static void
sleep_sec(int sec)
{
	struct timeval tv = { .tv_sec = sec, .tv_usec = 0 };
	mini_syscall(SYS_select, 0, 0, 0, 0, (long)&tv, 0);
}

static int
settimeofday_raw(const struct timeval *tv)
{
	return (int)mini_syscall(SYS_settimeofday, (long)tv, 0, 0, 0, 0, 0);
}

static int
query_ntp(const struct ntp_server *srv, struct timeval *out)
{
	int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
	if (fd < 0 || fd >= 1024) {
		if (fd >= 0) close(fd);
		return -1;
	}

	struct sockaddr_in addr;
	memset(&addr, 0, sizeof(addr));
	addr.sin_len = sizeof(addr);
	addr.sin_family = AF_INET;
	addr.sin_port = htons16(NTP_PORT);
	memcpy(&addr.sin_addr, srv->ip, 4);

	uint8_t pkt[48];
	memset(pkt, 0, sizeof(pkt));
	pkt[0] = 0x23; /* LI=0, VN=4, Mode=3 (Client) */

	ssize_t n = mini_syscall(SYS_sendto, fd, (long)pkt, sizeof(pkt), 0,
	                         (long)&addr, sizeof(addr));
	if (n != (ssize_t)sizeof(pkt)) {
		close(fd);
		return -1;
	}

	uint32_t rfds[32];
	memset(rfds, 0, sizeof(rfds));
	rfds[fd / 32] |= (1u << (fd % 32));
	struct timeval tv = { .tv_sec = 1, .tv_usec = 500000 };

	int ready = (int)mini_syscall(SYS_select, fd + 1, (long)rfds, 0, 0, (long)&tv, 0);
	if (ready <= 0) {
		close(fd);
		return -1;
	}

	uint8_t resp[48];
	n = mini_syscall(SYS_recvfrom, fd, (long)resp, sizeof(resp), 0, 0, 0);
	close(fd);
	if (n < 48) {
		return -1;
	}

	/* Verify Mode == 4 (Server), LI != 3 (unsync), Stratum != 0 */
	uint8_t li = (resp[0] >> 6) & 0x03;
	uint8_t mode = resp[0] & 0x07;
	uint8_t stratum = resp[1];
	if (mode != 4 || li == 3 || stratum == 0) {
		return -1;
	}

	uint32_t ntp_sec = be32(resp + 40);
	uint32_t ntp_frac = be32(resp + 44);
	if ((uint64_t)ntp_sec <= NTP_EPOCH_DELTA + (uint64_t)MIN_VALID_UNIX) {
		return -1;
	}

	out->tv_sec = (long)((uint64_t)ntp_sec - NTP_EPOCH_DELTA);
	out->tv_usec = (int)(((uint64_t)ntp_frac * 1000000ULL) >> 32);
	return 0;
}

static int
sync_once(void)
{
	size_t count = sizeof(ntp_servers) / sizeof(ntp_servers[0]);
	for (size_t i = 0; i < count; i++) {
		struct timeval ntp_tv;
		if (query_ntp(&ntp_servers[i], &ntp_tv) == 0) {
			struct timeval now = { 0, 0 };
			gettimeofday(&now, NULL);

			long diff = ntp_tv.tv_sec - now.tv_sec;
			if (diff < 0) diff = -diff;

			if (now.tv_sec < MIN_VALID_UNIX || diff >= 2) {
				if (settimeofday_raw(&ntp_tv) == 0) {
					printf("timesync: clock set to %ld from %s (was %ld)\n",
					       ntp_tv.tv_sec, ntp_servers[i].name, now.tv_sec);
					return 1;
				} else {
					printf("timesync: settimeofday failed: %s\n", strerror(errno));
					return 0;
				}
			}
			return 1;
		}
	}
	return 0;
}

int
main(int argc, char **argv, char **envp)
{
	(void)argc;
	(void)argv;
	(void)envp;

	printf("timesync: started\n");
	{
		struct timeval init_now = { 0, 0 };
		gettimeofday(&init_now, NULL);
		if (init_now.tv_sec < MIN_VALID_UNIX) {
#ifndef REDWOOD_BUILD_EPOCH
#define REDWOOD_BUILD_EPOCH 1796659500L
#endif
			struct timeval fb = { .tv_sec = (long)REDWOOD_BUILD_EPOCH, .tv_usec = 0 };
			if (settimeofday_raw(&fb) == 0) {
				printf("timesync: seeded baseline clock %ld (was %ld)\n",
				       fb.tv_sec, init_now.tv_sec);
			}
		}
	}
	sleep_sec(5);

	for (;;) {
		struct timeval now = { 0, 0 };
		gettimeofday(&now, NULL);

		int ok = sync_once();
		if (ok) {
			/* Re-check every 30 minutes (or sooner if clock resets) */
			for (int i = 0; i < 30; i++) {
				sleep_sec(60);
				gettimeofday(&now, NULL);
				if (now.tv_sec < MIN_VALID_UNIX) {
					break;
				}
			}
		} else {
			/* Not online yet or NTP unreachable: retry quickly if unsynced */
			gettimeofday(&now, NULL);
			sleep_sec(now.tv_sec < MIN_VALID_UNIX ? 3 : 60);
		}
	}
}
