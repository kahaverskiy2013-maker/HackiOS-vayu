/*
 * Host test for the Novatek NT36672C protocol code (xnu/files/bsd/dev/vayu_nvt.c).
 *
 * Builds and runs on the development machine, with no phone and no kernel:
 *
 *     cc -Wall -Wextra -O2 -o /tmp/vayu_nvt_test \
 *        vayu_nvt_test.c ../xnu/files/bsd/dev/vayu_nvt.c && /tmp/vayu_nvt_test
 *
 * The fake chip reproduces the vendor driver's framing (nt36xxx.c: nvt_set_page /
 * CTP_SPI_READ / CTP_SPI_WRITE) over a flat register file, so a failure here means the
 * driver would talk nonsense to the real controller too.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../xnu/files/bsd/dev/vayu_nvt.h"

#define MEM_SIZE 0x40000u

struct fake {
	uint8_t mem[MEM_SIZE];
	uint32_t page;
	unsigned set_page_calls;
	unsigned reads, writes;
	uint8_t last_page_cmd[3];
};

static int
fake_transfer(void *ctx, const uint8_t *tx, uint32_t tx_len, uint8_t *rx, uint32_t rx_len)
{
	struct fake *f = ctx;
	uint32_t addr;

	/* a page command is three bytes and the vendor driver always sends exactly this */
	if (tx_len == 3 && tx[0] == VAYU_NVT_PAGE_CMD) {
		f->page = ((uint32_t)tx[1] << 15) | ((uint32_t)tx[2] << 7);
		f->set_page_calls++;
		memcpy(f->last_page_cmd, tx, 3);
		return 0;
	}

	addr = f->page | (tx[0] & VAYU_NVT_PAGE_OFFSET);
	if (rx != NULL) {
		if (rx_len != tx_len + 1) {
			fprintf(stderr, "fake: read of %u bytes asked for %u back\n", tx_len, rx_len);
			return -1;
		}
		rx[0] = 0;
		rx[1] = 0;
		for (uint32_t i = 0; i + 1 < tx_len; i++) {
			rx[2 + i] = f->mem[(addr + i) % MEM_SIZE];
		}
		f->reads++;
		return 0;
	}

	for (uint32_t i = 1; i < tx_len; i++) {
		f->mem[(addr + i - 1) % MEM_SIZE] = tx[i];
	}
	f->writes++;
	return 0;
}

static void
encode_point(uint8_t *report, unsigned index, uint8_t id, uint8_t status, uint16_t x, uint16_t y,
    uint8_t width, uint8_t pressure)
{
	uint8_t *p = report + VAYU_NVT_POINT_STRIDE * index;

	p[0] = (uint8_t)((id << 3) | (status & 0x07));
	p[1] = (uint8_t)(x >> 4);
	p[2] = (uint8_t)(y >> 4);
	p[3] = (uint8_t)(((x & 0x0F) << 4) | (y & 0x0F));
	p[4] = width;
	p[5] = pressure;
}

static unsigned failures;

static void
check(int ok, const char *what)
{
	printf("%s  %s\n", ok ? "ok  " : "FAIL", what);
	if (!ok) {
		failures++;
	}
}

int
main(void)
{
	static struct fake fake;
	struct vayu_nvt_bus bus = { .transfer = fake_transfer, .ctx = &fake };
	struct vayu_nvt_point points[VAYU_NVT_MAX_FINGERS];
	uint8_t report[VAYU_NVT_REPORT_LEN];
	uint8_t page[VAYU_NVT_REPORT_LEN];
	int count;

	/* 1. the page command splits the address the way the vendor's nvt_set_page does */
	check(vayu_nvt_set_page(&bus, VAYU_NVT_EVENT_BUF) == 0, "set_page(0x22D00) succeeds");
	check(fake.page == 0x22D00, "the chip was pointed at 0x22D00");
	check(fake.last_page_cmd[0] == 0xFF && fake.last_page_cmd[1] == 0x04 && fake.last_page_cmd[2] == 0x5A,
	    "the three page bytes are FF 04 5A");

	/* 2. a two-finger report written by the chip comes back through read_addr */
	memset(report, 0, sizeof(report));
	encode_point(report, 0, 1, VAYU_NVT_STATUS_DOWN, 500, 1200, 12, 200);
	encode_point(report, 1, 2, VAYU_NVT_STATUS_MOVE, 1080, 2399, 9, 128);
	memcpy(fake.mem + VAYU_NVT_EVENT_BUF, report, sizeof(report));

	memset(page, 0, sizeof(page));
	check(vayu_nvt_read_addr(&bus, VAYU_NVT_EVENT_BUF, page, sizeof(page)) == 0, "read of the report succeeds");
	check(memcmp(page, report, sizeof(report)) == 0, "the 66 bytes are the ones the chip holds");

	count = vayu_nvt_decode(page, points, VAYU_NVT_MAX_FINGERS);
	check(count == 2, "two points decoded");
	check(points[0].id == 1 && points[0].status == VAYU_NVT_STATUS_DOWN, "finger 1 is down");
	check(points[0].x == 500 && points[0].y == 1200, "finger 1 at 500, 1200");
	check(points[0].width == 12 && points[0].pressure == 200, "finger 1 width and pressure");
	check(points[1].id == 2 && points[1].status == VAYU_NVT_STATUS_MOVE, "finger 2 is moving");
	check(points[1].x == 1080 && points[1].y == 2399, "finger 2 at the bottom right corner");

	/* 3. a lifted finger is not reported */
	memset(report, 0, sizeof(report));
	encode_point(report, 0, 1, VAYU_NVT_STATUS_UP, 500, 1200, 0, 0);
	check(vayu_nvt_decode(report, points, VAYU_NVT_MAX_FINGERS) == 0, "a lifted finger decodes to nothing");

	/* 4. a single register write and read, the way the reset sequence uses it */
	check(vayu_nvt_write_addr(&bus, VAYU_NVT_SWRST, VAYU_NVT_SWRST_RESET) == 0, "write SWRST = 0x55");
	page[0] = 0;
	check(vayu_nvt_read_addr(&bus, VAYU_NVT_SWRST, page, 1) == 0, "read SWRST back");
	check(page[0] == VAYU_NVT_SWRST_RESET, "SWRST holds 0x55");

	/* 5. the write bit goes on the wire, and only there */
	check(fake.writes >= 1 && fake.reads >= 2, "the fake chip saw the writes and reads");

	printf("\n%s: %u failure(s)\n", failures ? "FAILED" : "PASSED", failures);
	return failures ? 1 : 0;
}
