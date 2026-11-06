/*
 * The Novatek NT36672C touch controller's wire protocol, with no hardware in it.
 *
 * Taken verbatim from the vendor's driver for this phone (MiCode/Xiaomi_Kernel_OpenSource,
 * branch vayu-r-oss, drivers/input/touchscreen/nt36672c/nt36xxx.c):
 *
 *   set page   three bytes out: 0xFF, (addr >> 15) & 0xFF, (addr >> 7) & 0xFF
 *              after it the chip talks about addresses addr & ~0x7F .. +0x7F
 *   read       out: the address's low seven bits (masked & 0x7F) followed by len - 1 bytes
 *              (the length field goes on the wire too, so a read of n bytes sends n bytes),
 *              in: n + 1 bytes; the answer is at rx[2] .. rx[n]
 *   write      out: (addr & 0x7F) | 0x80, then the data bytes
 *
 * A touch report is read from EVENT_BUF_ADDR: the first byte there is finger 0's record, and
 * finger i lives at report[6 * i] .. +5 (the vendor driver shifts by one because its read
 * buffer has the offset byte in front of the answer; ours does not).
 *
 * This file is compiled for the host as well (`tools/vayu_nvt_test.c`), so it must not use
 * anything kernel-specific.
 */
#ifndef _VAYU_NVT_H_
#define _VAYU_NVT_H_

#include <stdbool.h>
#include <stdint.h>

/* the serial engine's transfer, as the driver provides it */
struct vayu_nvt_bus {
	/* send tx_len bytes; for a read receive rx_len == tx_len + 1 bytes into rx */
	int (*transfer)(void *ctx, const uint8_t *tx, uint32_t tx_len, uint8_t *rx, uint32_t rx_len);
	void *ctx;
};

#define VAYU_NVT_PAGE_CMD       0xFF
#define VAYU_NVT_READ_MASK      0x7F
#define VAYU_NVT_WRITE_BIT      0x80
#define VAYU_NVT_PAGE_OFFSET    0x7F

/* the largest single read the protocol uses: one report (66) plus the extra length byte */
#define VAYU_NVT_MAX_XFER       128

/* the chip's registers (nt36xxx_mem_map.h, the table this phone's firmware uses) */
#define VAYU_NVT_EVENT_BUF      0x22D00
#define VAYU_NVT_ENG_RST        0x7FFF80   /* ENG_RST_ADDR: written while the reset line is low */
#define VAYU_NVT_RD_FAST        0x3F310    /* novatek,spi-rd-fast-addr, from the phone's device tree */
#define VAYU_NVT_SWRST          0x3F0FE    /* novatek,swrst-n8-addr, from the phone's device tree */
#define VAYU_NVT_SPI_RD_FAST    0x3F310    /* novatek,spi-rd-fast-addr */
#define VAYU_NVT_BOOT_RDY       0x3F10D

/* values written to SWRST */
#define VAYU_NVT_SWRST_RESET    0x55
#define VAYU_NVT_SWRST_IDLE     0xAA
#define VAYU_NVT_SWRST_BOOTLOADER 0x69

#define VAYU_NVT_REPORT_LEN     66
#define VAYU_NVT_MAX_FINGERS    10
#define VAYU_NVT_POINT_STRIDE   6

/* status nibble in a point record */
#define VAYU_NVT_STATUS_DOWN    1
#define VAYU_NVT_STATUS_MOVE    2
#define VAYU_NVT_STATUS_UP      3

struct vayu_nvt_point {
	uint8_t id;             /* the finger's tracking id, 1..max */
	uint8_t status;         /* VAYU_NVT_STATUS_* */
	uint16_t x, y;          /* raw panel coordinates */
	uint8_t width;          /* touch area, arbitrary units */
	uint8_t pressure;       /* 0..255 */
};

/* Point the chip's page register at `addr`. 0 on success. */
int vayu_nvt_set_page(struct vayu_nvt_bus *bus, uint32_t addr);

/* Read `len` bytes starting at the current page's low seven bits (buf[0] on entry).
 * Equivalent to the vendor's CTP_SPI_READ: buf[0] is the offset, the answer lands in
 * buf[1..len-1]. 0 on success. */
int vayu_nvt_read(struct vayu_nvt_bus *bus, uint8_t *buf, uint32_t len);

/* Write `len` bytes; buf[0] is the offset within the page and gets the write bit. 0 on success. */
int vayu_nvt_write(struct vayu_nvt_bus *bus, const uint8_t *buf, uint32_t len);

/* The two above with the page register handled for you. */
int vayu_nvt_read_addr(struct vayu_nvt_bus *bus, uint32_t addr, uint8_t *buf, uint32_t len);
int vayu_nvt_write_addr(struct vayu_nvt_bus *bus, uint32_t addr, uint8_t value);

/* Decode one 66-byte report into `points` (capacity max). Returns how many are down or moving;
 * ids that are 0 or above max are skipped, as the vendor driver does. */
int vayu_nvt_decode(const uint8_t *report, struct vayu_nvt_point *points, int max);

#endif /* _VAYU_NVT_H_ */
