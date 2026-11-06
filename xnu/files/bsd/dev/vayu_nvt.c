/*
 * The Novatek NT36672C wire protocol -- see vayu_nvt.h for where every constant comes from.
 */
#include "vayu_nvt.h"

#include <string.h>

int
vayu_nvt_set_page(struct vayu_nvt_bus *bus, uint32_t addr)
{
	uint8_t tx[3];

	tx[0] = VAYU_NVT_PAGE_CMD;
	tx[1] = (uint8_t)((addr >> 15) & 0xFF);
	tx[2] = (uint8_t)((addr >> 7) & 0xFF);
	return bus->transfer(bus->ctx, tx, sizeof(tx), NULL, 0);
}

int
vayu_nvt_read(struct vayu_nvt_bus *bus, uint8_t *buf, uint32_t len)
{
	uint8_t rx[VAYU_NVT_MAX_XFER + 1];
	int ret;

	if (len < 2 || len > VAYU_NVT_MAX_XFER) {
		return -1;
	}
	buf[0] = (uint8_t)(buf[0] & VAYU_NVT_READ_MASK);
	ret = bus->transfer(bus->ctx, buf, len, rx, len + 1);
	if (ret != 0) {
		return ret;
	}
	memcpy(buf + 1, rx + 2, len - 1);
	return 0;
}

int
vayu_nvt_write(struct vayu_nvt_bus *bus, const uint8_t *buf, uint32_t len)
{
	uint8_t tx[VAYU_NVT_MAX_XFER];
	int ret;

	if (len < 1 || len > VAYU_NVT_MAX_XFER) {
		return -1;
	}
	memcpy(tx, buf, len);
	tx[0] = (uint8_t)(tx[0] | VAYU_NVT_WRITE_BIT);
	ret = bus->transfer(bus->ctx, tx, len, NULL, 0);
	return ret;
}

int
vayu_nvt_read_addr(struct vayu_nvt_bus *bus, uint32_t addr, uint8_t *buf, uint32_t len)
{
	uint8_t tmp[VAYU_NVT_MAX_XFER];
	int ret;

	if (len == 0 || len + 1 > VAYU_NVT_MAX_XFER) {
		return -1;
	}
	memset(tmp, 0, sizeof(tmp));
	ret = vayu_nvt_set_page(bus, addr);
	if (ret != 0) {
		return ret;
	}
	tmp[0] = (uint8_t)(addr & VAYU_NVT_PAGE_OFFSET);
	ret = vayu_nvt_read(bus, tmp, len + 1);
	if (ret != 0) {
		return ret;
	}
	memcpy(buf, tmp + 1, len);
	return 0;
}

int
vayu_nvt_write_addr(struct vayu_nvt_bus *bus, uint32_t addr, uint8_t value)
{
	uint8_t buf[2];

	if (vayu_nvt_set_page(bus, addr) != 0) {
		return -1;
	}
	buf[0] = (uint8_t)(addr & VAYU_NVT_PAGE_OFFSET);
	buf[1] = value;
	return vayu_nvt_write(bus, buf, sizeof(buf));
}

int
vayu_nvt_decode(const uint8_t *report, struct vayu_nvt_point *points, int max)
{
	int found = 0;

	for (int i = 0; i < VAYU_NVT_MAX_FINGERS && found < max; i++) {
		uint32_t pos = VAYU_NVT_POINT_STRIDE * (uint32_t)i;
		uint8_t id = (uint8_t)(report[pos] >> 3);
		uint8_t status = (uint8_t)(report[pos] & 0x07);
		uint16_t x, y;

		if (id == 0 || id > VAYU_NVT_MAX_FINGERS) {
			continue;
		}
		if (status != VAYU_NVT_STATUS_DOWN && status != VAYU_NVT_STATUS_MOVE) {
			continue;
		}
		x = (uint16_t)(((uint16_t)report[pos + 1] << 4) | (report[pos + 3] >> 4));
		y = (uint16_t)(((uint16_t)report[pos + 2] << 4) | (report[pos + 3] & 0x0F));
		points[found].id = id;
		points[found].status = status;
		points[found].x = x;
		points[found].y = y;
		points[found].width = report[pos + 4];
		points[found].pressure = report[pos + 5];
		found++;
	}
	return found;
}
