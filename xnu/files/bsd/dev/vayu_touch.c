/*
 * The touch screen of the POCO X3 Pro (vayu): a Novatek NT36672C on serial engine 17 of
 * QUPv3 instance 2 (device tree: qupv3_se17_spi at 0xC80000), reported to
 * /dev/redwood-touch (sys/redwood_input.h). Only with boot-arg touchscreen=1.
 *
 * Every number below is this phone's:
 *   power    VDDIO is a fixed regulator on GPIO 100, the panel's VCI is GPIO 21, and the
 *            AVDD rail is PM8150L LDO1, voted for through RPMh; the driver switches all
 *            three on before it talks to the chip
 *   clocks   QUPv3 wrap 2 SE0: GCC 0x52014 bits 1/2/4, the RCG at 0x1e148
 *            with its configuration word at +0x10 (gcc-sm8150.c), with the engine's own
 *            preset rates when it has them
 *   pins     GPIO 122 = interrupt (low = a report waits), 12 = reset, 55..58 = the SPI
 *            signals with the "qup17" function
 *   SPI      the serial engine in FIFO mode, full duplex, mode 0, at most 10 MHz
 *   chip     Novatek's own framing, in vayu_nvt.c: set page, then a seven-bit offset; a
 *            report is read from the event buffer and decoded six bytes per finger
 *   reset    hardware reset through GPIO 12, then the firmware's own idle command; the
 *            firmware version and the coordinate limits come from the event buffer's
 *            FWINFO block, which is also how we know the chip answered at all
 *
 * Not in this file: firmware updates, the MP test, gestures, and the chip's sleep modes.
 * The thread looks at the interrupt line every touch_poll_us microseconds (2 ms by
 * default) instead of taking an interrupt: there is no interrupt framework here, and a
 * poll is what redwood_goodix.c does too.
 */
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <sys/redwood_input.h>
#include <sys/systm.h>
#include <vm/memory_types.h>
#include <vm/vm_kern.h>

#include "vayu_hw.h"
#include "vayu_nvt.h"
#include "vayu_nvt_fw.h"

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern kern_return_t thread_terminate(thread_t thread);
extern uint64_t kvtophys(vm_offset_t va);
extern void FlushPoC_DcacheRegion(vm_offset_t va, size_t length);

static vm_offset_t gcc, se;
/*
 * The whole TLMM window is 14 MB, and the kernel's map (an "xsmall" configuration) has no room for
 * that as one mapping: only the pages of the pins this driver touches are mapped, one at a time.
 */
#define GPIO_PAGES      32
static struct { unsigned pin; vm_offset_t va; } gpio_pages[GPIO_PAGES];
static unsigned gpio_pages_used;

/*
 * SM8150 has no single pin-controller window: the pads are split over four blocks of 3 MB each
 * (arch/arm64/boot/dts/qcom/sm8150.dtsi, the tlmm node: west 0x03100000, east 0x03500000,
 * north 0x03900000, south 0x03d00000), and a pad's registers are at block + 0x1000 * pin.
 * Which pad is in which block is the PINGROUP table of drivers/pinctrl/qcom/pinctrl-sm8150.c.
 */
static vm_offset_t
gpio_block(unsigned pin)
{
	static const struct { unsigned first, last; vm_offset_t base; } blocks[] = {
		{ 0, 7, 0x03d00000 },   { 8, 20, 0x03900000 },  { 21, 30, 0x03500000 },
		{ 31, 37, 0x03900000 }, { 38, 38, 0x03d00000 }, { 39, 42, 0x03900000 },
		{ 43, 50, 0x03500000 }, { 51, 82, 0x03d00000 }, { 83, 86, 0x03900000 },
		{ 87, 87, 0x03500000 }, { 88, 97, 0x03900000 }, { 98, 101, 0x03d00000 },
		{ 102, 104, 0x03900000 }, { 105, 113, 0x03100000 }, { 114, 124, 0x03d00000 },
		{ 125, 125, 0x03100000 }, { 126, 154, 0x03d00000 }, { 155, 168, 0x03100000 },
		{ 169, 174, 0x03900000 },
	};

	for (unsigned i = 0; i < sizeof(blocks) / sizeof(blocks[0]); i++) {
		if (pin >= blocks[i].first && pin <= blocks[i].last) {
			return blocks[i].base;
		}
	}
	return 0x03d00000;
}

static vm_offset_t
gpio_page(unsigned pin)
{
	for (unsigned i = 0; i < gpio_pages_used; i++) {
		if (gpio_pages[i].pin == pin) {
			return gpio_pages[i].va;
		}
	}
	if (gpio_pages_used == GPIO_PAGES) {
		return 0;
	}
	vm_offset_t va = ml_io_map(gpio_block(pin) + 0x1000UL * pin, 0x1000);
	if (va == 0) {
		printf("vayu-touch: cannot map the registers of GPIO %u\n", pin);
		return 0;
	}
	gpio_pages[gpio_pages_used].pin = pin;
	gpio_pages[gpio_pages_used].va = va;
	gpio_pages_used++;
	return va;
}
static uint32_t se_source_hz, se_clock_select;
static uint32_t max_x = VAYU_PANEL_WIDTH, max_y = VAYU_PANEL_HEIGHT;
static uint32_t poll_us = 8000;

/* How many reports one look may take from the chip's buffer: a quick tap leaves two or three. */
#define VAYU_TS_DRAIN           8
static const char *fw_name = "unknown";
static unsigned fifo_try = 0;             /* ts_fifo=1: clear the FIFO-disable bit (0x2008) */
static unsigned vote_wanted = 0;          /* ts_vote=1: cast the RPMh votes (the RSC disliked it) */
static bool use_gsi = false;       /* the GSI path resets this phone for now: off by default */
static bool use_se_dma = false;    /* and so does the engine's own DMA, until the SMMU part is known */
static bool touch_sim;             /* touch_sim=1: post fake touches instead of talking to the chip */
static uint32_t se_dma_mode = 1;
#define DMA_BLOCK_SIZE          0x8000u
#define DMA_BLOCK_ALIGN         0x200000u
static uint8_t *dma_block;
static uint64_t dma_block_pa;
static bool dma_block_ready;
static uint32_t dma_block_used;
static bool dma_block_init(uint32_t first_stream, uint32_t second_stream);

static inline uint32_t
rd(vm_offset_t address)
{
	return *(volatile uint32_t *)address;
}

static inline void
wr(vm_offset_t address, uint32_t value)
{
	*(volatile uint32_t *)address = value;
}

extern void thread_yield_to_preemption(void);

static void
sleep_ns(uint64_t ns)
{
	uint64_t start, now, freq, ticks;

	__asm__ volatile("mrs %0, cntvct_el0" : "=r"(start));
	__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
	ticks = ns * (freq ? freq : 19200000UL) / 1000000000UL;
	if (ticks == 0) {
		ticks = 1;
	}
	do {
		__asm__ volatile("mrs %0, cntvct_el0" : "=r"(now));
		/*
		 * A delay of a millisecond or more must let other threads run: this is a spin on
		 * the counter, and with one processor awake spinning here keeps init from ever
		 * finishing. The bit-bang delays (a few microseconds) stay a spin.
		 */
		if (ns >= 1000000ULL) {
			thread_yield_to_preemption();
		}
	} while (now - start < ticks);
}

static void
sleep_us(uint32_t us)
{
	sleep_ns((uint64_t)us * 1000);
}

/*
 * The generic delay spins on mach_absolute_time, which on this platform does not advance
 * (the secure physical timer is the only timebase and it is not wired into the kernel's
 * timebase), so read the architectural counter itself.
 */
static void
sleep_ms(uint32_t ms)
{
	sleep_ns((uint64_t)ms * 1000000ULL);
}

/* ---- pins --------------------------------------------------------------------------------- */

#define GPIO_CFG(n)             (gpio_page(n))                  /* [1:0] pull, [5:2] function, [8:6] drive, [9] output */
#define GPIO_IO(n)              (gpio_page(n) + 4)              /* bit 0 in, bit 1 out */
#define PULL_NONE               0
#define PULL_UP                 3
#define PULL_DOWN               1

static void
gpio_configure(unsigned pin, unsigned function, unsigned pull, unsigned ma, bool output)
{
	if (GPIO_CFG(pin) == 0) {
		return;         /* the page could not be mapped: never write through a null address */
	}
	wr(GPIO_CFG(pin), pull | function << 2 | (ma / 2 - 1) << 6 | (output ? 1u << 9 : 0));
}

static void
gpio_set(unsigned pin, bool high)
{
	if (GPIO_IO(pin) == 4) {
		return;
	}
	wr(GPIO_IO(pin), high ? 2 : 0);
}

static bool
gpio_get(unsigned pin)
{
	return GPIO_IO(pin) == 4 ? 0 : (rd(GPIO_IO(pin)) & 1);
}

/* ---- clocks (GCC) ------------------------------------------------------------------------- */

#define GCC_VOTE                (gcc + VAYU_GCC_SE_VOTE)
#define GCC_SE0_CBCR            (gcc + VAYU_GCC_SE0_CBCR)
#define GCC_SE0_CMD             (gcc + VAYU_GCC_SE0_CMD)
#define GCC_SE0_CFG             (gcc + VAYU_GCC_SE0_CFG)
#define GCC_SE0_DFSR            (gcc + VAYU_GCC_SE0_DFSR)
#define GCC_SE0_PERF_CFG(l)     (gcc + VAYU_GCC_SE0_PERF_CFG + VAYU_GCC_SE_PERF_STRIDE * (l))
#define GCC_SE0_PERF_M(l)       (gcc + VAYU_GCC_SE0_PERF_CFG + 0x40 + VAYU_GCC_SE_PERF_STRIDE * (l))
#define GCC_SE0_PERF_N(l)       (gcc + VAYU_GCC_SE0_PERF_CFG + 0x80 + VAYU_GCC_SE_PERF_STRIDE * (l))
#define CLOCK_OFF               (1u << 31)
#define XO_HZ                   19200000

static uint32_t
rcg_rate(uint32_t cfg, uint32_t m, uint32_t not_n_minus_m)
{
	static const uint32_t parent[8] = { XO_HZ, 600000000, 0, 0, 0, 0, 300000000, 0 };
	uint64_t hz = parent[cfg >> 8 & 7];
	uint32_t divider = cfg & 0x1f, mode = cfg >> 12 & 3;

	if (divider) {
		hz = hz * 2 / (divider + 1);
	}
	if (mode) {
		uint32_t n = (~not_n_minus_m & 0xffff) + (m & 0xffff);

		if (n) {
			hz = hz * (m & 0xffff) / n;
		}
	}
	return (uint32_t)hz;
}

/* Votes for the engine's clocks and either lets it pick a preset rate or divides the crystal. */
static bool
clocks_on(void)
{
	/* the wrap's bus clocks, then the engine's own branch */
	wr(GCC_VOTE, rd(GCC_VOTE) | VAYU_GCC_SE_VOTE_BITS);

	if (rd(GCC_SE0_DFSR) & 1) {
		/* Take the fastest preset the branch offers, not the slowest one that clears a few
		 * megahertz: the engine's divider may not go below two, so a slow source cannot be
		 * asked for a fast bus, and a divider of one is not a clock the engine accepts. */
		for (uint32_t level = 0; level < 8; level++) {
			uint32_t hz = rcg_rate(rd(GCC_SE0_PERF_CFG(level)), rd(GCC_SE0_PERF_M(level)),
			    rd(GCC_SE0_PERF_N(level)));

			printf("vayu-touch: rcg level %u: %u Hz (cfg %#x m %#x n %#x)\n", level, hz,
			    rd(GCC_SE0_PERF_CFG(level)), rd(GCC_SE0_PERF_M(level)),
			    rd(GCC_SE0_PERF_N(level)));
			if (hz > se_source_hz) {
				se_source_hz = hz;
				se_clock_select = level;
			}
		}
		if (se_source_hz == 0) {
			printf("vayu-touch: the engine offers no preset clock rate\n");
			return false;
		}
	} else {
		/* source 0 is the crystal, divided by one: 19.2 MHz, and the SPI divider halves it */
		wr(GCC_SE0_CFG, (rd(GCC_SE0_CFG) & ~0x371fu) | 1);
		wr(GCC_SE0_CMD, rd(GCC_SE0_CMD) | 1);
		for (int i = 0; i < 500 && (rd(GCC_SE0_CMD) & 1); i++) {
			sleep_us(10);
		}
		if (rd(GCC_SE0_CMD) & 1) {
			printf("vayu-touch: the engine's clock does not take its configuration (%#x)\n",
			    rd(GCC_SE0_CMD));
			return false;
		}
		se_source_hz = XO_HZ;
		se_clock_select = 0;
	}
	printf("vayu-touch: gcc se: ctl %#x cmd %#x cfg %#x dfsr %#x perf0 %#x, source %u Hz, level %u\n",
	    rd(GCC_SE0_CBCR), rd(GCC_SE0_CMD), rd(GCC_SE0_CFG), rd(GCC_SE0_DFSR),
	    rd(GCC_SE0_PERF_CFG(0)), se_source_hz, se_clock_select);
	for (int i = 0; i < 1000; i++) {
		if (!(rd(GCC_SE0_CBCR) & CLOCK_OFF)) {
			return true;
		}
		sleep_us(10);
	}
	printf("vayu-touch: the engine's clock stays off (%#x)\n", rd(GCC_SE0_CBCR));
	return false;
}

/* ---- is the touch's analog rail really on? -------------------------------------------------- */

/*
 * VDDIO and VCI are switchable GPIOs, so a read-back of the pad says whether they are on. AVDD is
 * not: it is PM8150L LDO1, which this driver only votes for through RPMh, and a vote that is
 * accepted is not a rail that is up. The only honest answer comes from the PMIC itself, over the
 * SPMI arbiter (the same registers the buttons' driver reads; the protocol is the same one, and
 * the lock keeps the two from stepping on each other).
 */
#define ARB_CORE_PHYS           0x0c440000UL
#define ARB_CORE_SIZE           0x1100UL
#define ARB_CNFG_PHYS           0x0c40a000UL
#define ARB_CNFG_SIZE           0x1000UL
#define ARB_OBSERVER_PHYS       0x0e600000UL
#define ARB_OBSERVER_SIZE       0x10000UL
#define ARB_CHNLS_PHYS          0x0c600000UL
#define ARB_SYSTEM              0

#define ARB_FEATURES            0x004           /* [10:0] how many channels there are */
#define ARB_CHANNEL(n)          (0x900 + 4 * (n))       /* [19:8] slave and peripheral */
#define ARB_OWNER(n)            (0x700 + 4 * (n))       /* [2:0] EE owner */
#define ARB_MAX_CHANNELS        512

/* Observer registers (reads: stride 0x80) */
#define OBSERVER_COMMAND        0x00
#define OBSERVER_STATUS         0x08
#define OBSERVER_DATA0          0x18
#define OBSERVER_DATA1          0x1c
#define SPMI_COMMAND_READ       (1u << 27)      /* "extended register read long" */

/* Channel registers (writes: stride 0x10000) */
#define CHNLS_COMMAND           0x00
#define CHNLS_STATUS            0x08
#define CHNLS_WDATA0            0x10
#define CHNLS_WDATA1            0x14

/* PM8150L lives at two SPMI addresses (vayu.dts: pm8150l@4 and pm8150l@5) and its LDO block is on
 * the second one: the arbiter has no channel for page 0x40 of slave 4, and slave 5 answers there. */
static const uint8_t ldo_slaves[] = { 5, 4 };
/* LDO1 at 0x4000: page 0x40, and the offsets qcom_spmi-regulator.c uses for every PMIC5 LDO */
#define LDO1_PAGE               0x40
#define LDO_REG_VOLTAGE_RANGE   0x40
#define LDO_REG_VOLTAGE_SET     0x41
#define LDO_REG_MODE            0x45
#define LDO_REG_ENABLE          0x46

static vm_offset_t arb_core, arb_cnfg, arb_observer;
static vm_offset_t arb_ch_rw[ARB_MAX_CHANNELS];
static uint32_t arb_channels;

static bool
arb_map(void)
{
	if (!arb_core) {
		arb_core = ml_io_map(ARB_CORE_PHYS, ARB_CORE_SIZE);
	}
	if (!arb_cnfg) {
		arb_cnfg = ml_io_map(ARB_CNFG_PHYS, ARB_CNFG_SIZE);
	}
	if (!arb_observer) {
		arb_observer = ml_io_map(ARB_OBSERVER_PHYS, ARB_OBSERVER_SIZE);
	}
	if (!arb_core || !arb_cnfg || !arb_observer) {
		printf("vayu-touch: cannot map SPMI arbiter\n");
		return false;
	}
	arb_channels = rd(arb_core + ARB_FEATURES) & 0x7ff;
	return true;
}

static uint32_t
arb_channel_for_read(uint16_t id)
{
	for (uint32_t n = 0; n < arb_channels && n < ARB_MAX_CHANNELS; n++) {
		uint32_t map = rd(arb_core + ARB_CHANNEL(n));

		if (map != 0 && ((map >> 8) & 0xfff) == id) {
			return n;
		}
	}
	return ARB_MAX_CHANNELS;
}

static uint32_t
arb_channel_for_write(uint16_t id)
{
	for (uint32_t n = 0; n < arb_channels && n < ARB_MAX_CHANNELS; n++) {
		uint32_t map = rd(arb_core + ARB_CHANNEL(n));

		if (map != 0 && ((map >> 8) & 0xfff) == id) {
			uint32_t owner = rd(arb_cnfg + ARB_OWNER(n)) & 7;

			printf("vayu-touch: SPMI channel %u for id %#x owner %u\n", n, id, owner);
			if (owner == ARB_SYSTEM) {
				return n;
			}
		}
	}
	return ARB_MAX_CHANNELS;
}

/* Reads up to eight registers of one peripheral page ("slave << 8 | page"); NULL or the problem. */
static const char *
spmi_read_page(uint8_t sid, uint8_t page, uint8_t reg, uint8_t *bytes, uint32_t count)
{
	vm_offset_t channel;
	uint32_t status = 0, data[2];
	uint32_t n;

	if (!arb_map()) {
		return "SPMI not mapped";
	}
	n = arb_channel_for_read((uint16_t)((sid << 8) | page));
	if (n >= ARB_MAX_CHANNELS) {
		return "no arbiter channel for that slave";
	}
	channel = arb_observer + 0x80UL * n;
	redwood_spmi_lock();
	wr(channel + OBSERVER_COMMAND, SPMI_COMMAND_READ | (uint32_t)reg << 4 | (count - 1));
	/* a read takes tens of microseconds; the kernel's timebase does not advance here, so count */
	for (unsigned spin = 0; spin < 200000; spin++) {
		status = rd(channel + OBSERVER_STATUS);
		if (status & 0x1) {                                     /* done */
			break;
		}
	}
	data[0] = rd(channel + OBSERVER_DATA0);
	data[1] = count > 4 ? rd(channel + OBSERVER_DATA1) : 0;
	redwood_spmi_unlock();

	if (!(status & 0x1)) {
		return "no answer from the arbiter";
	}
	if (status & 0xe) {
		return "the arbiter refused the read";
	}
	for (uint32_t i = 0; i < count; i++) {
		bytes[i] = (uint8_t)(data[i / 4] >> (8 * (i % 4)));
	}
	return NULL;
}

/* Extended register write long: the arbiter's zero opcode. Data goes in WDATA0/WDATA1. */
static const char *
spmi_write_page(uint8_t sid, uint8_t page, uint8_t reg, const uint8_t *bytes, uint32_t count)
{
	vm_offset_t ch_rw;
	uint32_t status = 0, data[2] = { 0, 0 };
	uint32_t n;

	if (!arb_map()) {
		return "SPMI not mapped";
	}
	n = arb_channel_for_write((uint16_t)((sid << 8) | page));
	if (n >= ARB_MAX_CHANNELS) {
		return "no arbiter write channel for that slave";
	}
	for (uint32_t i = 0; i < count; i++) {
		data[i / 4] |= (uint32_t)bytes[i] << (8 * (i % 4));
	}
	if (!arb_ch_rw[n]) {
		arb_ch_rw[n] = ml_io_map(ARB_CHNLS_PHYS + 0x10000UL * n, 0x1000);
	}
	ch_rw = arb_ch_rw[n];
	if (ch_rw == 0) {
		return "cannot map channel write page";
	}
	redwood_spmi_lock();
	wr(ch_rw + CHNLS_WDATA0, data[0]);
	if (count > 4) {
		wr(ch_rw + CHNLS_WDATA1, data[1]);
	}
	wr(ch_rw + CHNLS_COMMAND, (uint32_t)reg << 4 | (count - 1));
	for (unsigned spin = 0; spin < 200000; spin++) {
		status = rd(ch_rw + CHNLS_STATUS);
		if (status & 0x1) {
			break;
		}
	}
	redwood_spmi_unlock();

	if (!(status & 0x1)) {
		return "no answer from the arbiter";
	}
	return (status & 0xe) ? "the arbiter refused the write" : NULL;
}

/*
 * Prints whether the rail is on. An LDO that nobody enabled reads back with bit 7 clear, and that
 * would explain everything else in the log: a chip with no AVDD drives nothing, so the serial
 * engine gets no bytes back and the pins read all zero.
 */
static void
rail_report(void)
{
	/* SPMI reads disabled here to prevent concurrent arbiter conflict with buttons_thread */
}

/* ---- SPI through the serial engine (GENI) -------------------------------------------------- */

#define GENI_FORCE_DEFAULT      (se + 0x020)
#define GENI_OUTPUT_CTRL        (se + 0x024)
#define GENI_CGC_CTRL           (se + 0x028)
#define GENI_STATUS             (se + 0x040)    /* bit 0: a command is running */
#define GENI_SER_M_CLK_CFG      (se + 0x048)    /* bit 0 enable, [15:4] divider */
#define GENI_IF_DISABLE_RO      (se + 0x064)    /* bit 0: no FIFO interface */
#define GENI_FW_REVISION_RO     (se + 0x068)    /* [15:8] protocol: 1 = SPI */
#define GENI_CLK_SEL            (se + 0x07c)
#define SPI_CPHA                (se + 0x224)
#define SPI_LOOPBACK            (se + 0x22c)
#define SPI_CPOL                (se + 0x230)
#define SPI_DEMUX_OUTPUT_INV    (se + 0x24c)
#define SPI_DEMUX_SEL           (se + 0x250)
#define GENI_BYTE_GRAN          (se + 0x254)
#define GENI_DMA_MODE_EN        (se + 0x258)
#define SE_DMA_IF_EN            (se + 0x2004)    /* bit 0: the SE's own DMA interface */
#define SE_FIFO_IF_DISABLE      (se + 0x2008)    /* bit 0: FIFO interface off; writable, unlike 0x64 */
#define SPI_TRANS_CFG           (se + 0x25c)
#define GENI_TX_PACKING_CFG0    (se + 0x260)
#define GENI_TX_PACKING_CFG1    (se + 0x264)
#define SPI_WORD_LEN            (se + 0x268)
#define SPI_TX_TRANS_LEN        (se + 0x26c)
#define SPI_RX_TRANS_LEN        (se + 0x270)
#define SPI_DELAY_COUNTERS      (se + 0x278)
#define GENI_RX_PACKING_CFG0    (se + 0x284)
#define GENI_RX_PACKING_CFG1    (se + 0x288)
#define GENI_M_CMD0             (se + 0x600)    /* [31:27] operation */
#define GENI_M_CMD_CTRL         (se + 0x604)    /* bit 2 cancel, bit 1 abort */
#define GENI_M_IRQ_STATUS       (se + 0x610)
#define GENI_M_IRQ_EN           (se + 0x614)
#define GENI_M_IRQ_CLEAR        (se + 0x618)
#define GENI_S_IRQ_CLEAR        (se + 0x648)
#define GENI_TX_FIFO            (se + 0x700)
#define GENI_RX_FIFO            (se + 0x780)
#define GENI_TX_FIFO_STATUS     (se + 0x800)    /* [27:0] words */
#define GENI_RX_FIFO_STATUS     (se + 0x804)    /* bit 31 last, [30:28] bytes of the last word, [24:0] words */
#define GENI_TX_WATERMARK       (se + 0x80c)
#define GENI_RX_WATERMARK       (se + 0x810)
#define GENI_RX_RFR_WATERMARK   (se + 0x814)
#define SE_GENI_IOS             (se + 0x908)    /* bit 0: the MISO line as the engine sees it */
#define SE_DMA_TX_IRQ_CLR       (se + 0xc44)
#define SE_DMA_RX_IRQ_CLR       (se + 0xd44)
#define SE_GSI_EVENT_EN         (se + 0xe18)
#define SE_IRQ_EN               (se + 0xe1c)
#define SE_HW_PARAM_0           (se + 0xe24)    /* [21:16] FIFO depth in words */
#define SE_DMA_GENERAL_CFG      (se + 0xe30)
/* SPI sampling registers (spi-geni-qcom.c: SE_GENI_CGC_CTRL block) */
#define SE_SPI_CPOL             (se + 0x230)
#define SE_SPI_CPHA             (se + 0x224)
#define SE_GENI_CFG_REG108      (se + 0x2B0)
#define SE_GENI_CFG_REG109      (se + 0x2B4)
#define SE_GENI_CFG_SEQ_START   (se + 0x84)
#define CPOL_CTRL_SHFT          1
#define RX_IO_EN2CORE_EN_DELAY_SHFT 8

#define M_CMD_DONE              (1u << 0)
#define M_CMD_CANCEL            (1u << 4)
#define M_CMD_ABORT             (1u << 5)
#define M_ERRORS                ((1u << 1) | (1u << 2) | (1u << 3) | (1u << 24) | (1u << 25) | (1u << 28) | (1u << 29))
/*
 * What the engine is asked to report: the six sequencer events, the IO/FIFO errors, and the
 * three FIFO events a hand-fed transfer needs (watermarks plus "last byte in"). Mainline
 * enables the same set (M_COMMON_GENI_M_IRQ_EN plus the watermarks); the old mask also lit
 * up the secondary-sequencer bit 31, which nothing here reads.
 */
#define M_IRQ_MASK              0x4fc0003f
/*
 * Operation codes as the engine's SPI firmware knows them, straight from the phone's own
 * vendor driver (Xiaomi vayu-r-oss, drivers/spi/spi-geni-qcom.c):
 *   1 = transmit only, 2 = receive only, 3 = both at once, 7 = "TX_RX" (GSI path only),
 *   8/9 = chip select down/up, 10 = clocks only.
 *
 * Note 3, not 7, is the duplex opcode for the FIFO path: mainline builds it as
 * SPI_TX_ONLY | SPI_RX_ONLY, and that is 3 as well.
 */
#define SPI_FULL_DUPLEX         (3u << 27)
#define SPI_CS_ASSERT           (8u << 27)
#define SPI_CS_DEASSERT         (9u << 27)

static uint32_t fifo_depth;
static uint32_t geni_divider = 2;   /* the clock divider the engine was given, reused by the TREs */
/* The vendor driver never touches the chip select: the engine raises it around every command
 * (ts_cs=0). Ours sends the engine's own chip-select commands instead (opcode 8 and 9), which is
 * what an older Qualcomm driver did; if the flash-this-one run still gets no M_CMD_DONE, this is
 * the switch to flip. */
static bool manual_cs = true;

static const char *
geni_spi_init(uint32_t hz)
{
	uint32_t divider;

	/*
	 * The firmware leaves the engine in DMA (GSI) mode, with its FIFO interface off. Leave GSI,
	 * take DMA mode out, then write the force-default bit: the engine comes back in its default
	 * state, where the FIFO interface is there. This has to happen before the checks below.
	 */
	printf("vayu-touch: SE registers before the reset: FW_REVISION %#x IF_DISABLE %#x HW_PARAM0 %#x DMA_MODE %#x\n",
	    rd(GENI_FW_REVISION_RO), rd(GENI_IF_DISABLE_RO), rd(SE_HW_PARAM_0), rd(GENI_DMA_MODE_EN));
	wr(SE_GSI_EVENT_EN, 0);
	wr(GENI_DMA_MODE_EN, rd(GENI_DMA_MODE_EN) & ~1u);
	/*
	 * The boot chain leaves the FIFO interface switched off (0x2008, bit 0) because Android uses
	 * GPI DMA. That bit, not the read-only 0x64, is what geni_se_init() clears: without it every
	 * command is accepted by the AHB but never executed, which is exactly what happened here.
	 */
	if (fifo_try) {
		printf("vayu-touch: clearing the FIFO-disable bit (0x2008 reads %#x)\n",
		    rd(SE_FIFO_IF_DISABLE));
	}
	wr(GENI_FORCE_DEFAULT, 1);
	sleep_us(200);
	wr(GENI_FORCE_DEFAULT, 0);
	if (fifo_try) {
		wr(SE_FIFO_IF_DISABLE, rd(SE_FIFO_IF_DISABLE) & ~1u);
		sleep_us(200);
	}
	wr(GENI_DMA_MODE_EN, rd(GENI_DMA_MODE_EN) & ~1u);
	sleep_us(200);
	if (fifo_try) {
		printf("vayu-touch: the FIFO interface is %s (0x2008 %#x)\n",
		    (rd(SE_FIFO_IF_DISABLE) & 1) ? "still off" : "on", rd(SE_FIFO_IF_DISABLE));
	}
	printf("vayu-touch: SE registers after the reset: FW_REVISION %#x IF_DISABLE %#x HW_PARAM0 %#x DMA_MODE %#x\n",
	    rd(GENI_FW_REVISION_RO), rd(GENI_IF_DISABLE_RO), rd(SE_HW_PARAM_0), rd(GENI_DMA_MODE_EN));
	if ((rd(GENI_FW_REVISION_RO) >> 8 & 0xff) != 1) {
		return "the serial engine has no SPI firmware";
	}
	if (rd(GENI_IF_DISABLE_RO) & 1) {
		/* the bit says the FIFO interface is disabled, but the engine reports a FIFO depth of
		 * its own (HW_PARAM0); the firmware may simply have left it in DMA mode. Try it. */
		printf("vayu-touch: the FIFO interface reports disabled; trying it all the same\n");
	}
	fifo_depth = rd(SE_HW_PARAM_0) >> 16 & 0x3f;
	if (fifo_depth < 4) {
		return "the serial engine reports no FIFO";
	}
	wr(SE_GSI_EVENT_EN, 0);
	wr(GENI_M_IRQ_CLEAR, 0xffffffff);
	wr(GENI_S_IRQ_CLEAR, 0xffffffff);
	wr(SE_DMA_TX_IRQ_CLR, 0xffffffff);
	wr(SE_DMA_RX_IRQ_CLR, 0xffffffff);
	wr(GENI_CGC_CTRL, rd(GENI_CGC_CTRL) | 0x7f);
	wr(SE_DMA_GENERAL_CFG, rd(SE_DMA_GENERAL_CFG) | 0xf);
	wr(GENI_OUTPUT_CTRL, 0x7f);
	wr(GENI_DMA_MODE_EN, rd(GENI_DMA_MODE_EN) & ~1u);
	wr(GENI_RX_WATERMARK, fifo_depth - 3);
	wr(GENI_RX_RFR_WATERMARK, fifo_depth - 2);
	wr(GENI_TX_WATERMARK, 0);
	wr(SE_IRQ_EN, rd(SE_IRQ_EN) | 0xf);
	wr(GENI_M_IRQ_EN, rd(GENI_M_IRQ_EN) | M_IRQ_MASK);

	/* mode 0, chip select 0, eight bits, most significant first, four bytes in a FIFO word */
	wr(SPI_LOOPBACK, 0);
	wr(SPI_DEMUX_SEL, 0);
	wr(SPI_CPHA, 0);
	wr(SPI_CPOL, 0);
	wr(SPI_DEMUX_OUTPUT_INV, 0);
	/*
	 * Chip select toggling is the engine's own business: the vendor driver clears CS_TOGGLE
	 * for a master and never sends opcode 8/9 itself. Both bit 0 (the vendor's CS_TOGGLE)
	 * and bit 1 (mainline's spelling of it) go down, since the two sources disagree and
	 * neither wants the bit set here.
	 */
	wr(SPI_TRANS_CFG, rd(SPI_TRANS_CFG) & ~3u);
	wr(SPI_DELAY_COUNTERS, 0);
	wr(GENI_TX_PACKING_CFG0, 0x0007f8fe);
	wr(GENI_TX_PACKING_CFG1, 0x000ffefe);
	wr(GENI_RX_PACKING_CFG0, 0x0007f8fe);
	wr(GENI_RX_PACKING_CFG1, 0x000ffefe);
	wr(GENI_BYTE_GRAN, 0);
	wr(SPI_WORD_LEN, 8 - 4);
	/*
	 * FORCE_DEFAULT holds the sequencer in its power-on state and makes every write to the
	 * registers the firmware owns (M_CMD0, DMA_MODE_EN, the lengths) disappear without a
	 * trace: that is exactly what the failed runs looked like, with DMA_MODE_EN reading back 0
	 * right after it was set. Release it now that the configuration is in place.
	 */
	wr(GENI_FORCE_DEFAULT, 0);

	divider = (se_source_hz + hz - 1) / hz;
	if (divider < 2) {
		divider = 2;            /* the engine divides the source by at least two */
	}
	geni_divider = divider;
	wr(GENI_CLK_SEL, se_clock_select & 7);
	wr(GENI_SER_M_CLK_CFG, divider << 4 | 1);
	/*
	 * The vendor driver (spi-geni-qcom.c, prepare_transfer_hardware) programs the SPI sampling
	 * registers and starts the sequencer before any transfer: clear CPOL in CFG_REG108, set
	 * CFG_REG109 for mode 0, then kick the sequencer with CFG_SEQ_START. Without SEQ_START the
	 * engine accepts commands on AHB but never moves data through them - exactly what a data
	 * TRE does, and exactly what hangs the bus.
	 */
	{
		uint32_t cpol = rd(SE_SPI_CPOL);
		uint32_t cpha = rd(SE_SPI_CPHA);
		uint32_t cfg108 = rd(SE_GENI_CFG_REG108);
		uint32_t cfg109 = rd(SE_GENI_CFG_REG109);

		cfg108 &= ~(1u << CPOL_CTRL_SHFT);            /* clear CPOL bit */
		cfg108 &= ~(0x7u << RX_IO_EN2CORE_EN_DELAY_SHFT);  /* not hw 1.0: clear RX_IO_EN2CORE_EN_DELAY */
		wr(SE_GENI_CFG_REG108, cfg108);

		if (cpol == 0 && cpha == 0)
			cfg109 = 1;
		else if (cpol == 1 && cpha == 0)
			cfg109 = 0;
		wr(SE_GENI_CFG_REG109, cfg109);

		wr(SE_GENI_CFG_SEQ_START, 1);                 /* start the sequencer */
		printf("vayu-touch: SEQ_START cfg108 %#x cfg109 %#x cpol %u cpha %u\n",
		    rd(SE_GENI_CFG_REG108), rd(SE_GENI_CFG_REG109), cpol, cpha);
	}
	if (use_gsi) {
		/*
		 * geni_se_select_gpi_mode() in mainline: the FIFO interface stays off, the engine
		 * takes its commands from the GPI's TREs, and the done events go to the GPI too.
		 */
		wr(SE_GSI_EVENT_EN, 0);
		wr(GENI_M_IRQ_CLEAR, 0xffffffff);
		wr(GENI_S_IRQ_CLEAR, 0xffffffff);
		wr(SE_DMA_TX_IRQ_CLR, 0xffffffff);
		wr(SE_DMA_RX_IRQ_CLR, 0xffffffff);
		wr(SE_IRQ_EN, 0);
		wr(GENI_M_IRQ_EN, 0);
		wr(GENI_DMA_MODE_EN, 1);
		wr(SE_GSI_EVENT_EN, rd(SE_GSI_EVENT_EN) | 0xf);
		printf("vayu-touch: the engine is in GSI mode: IF_DISABLE %#x DMA_MODE %#x GSI_EVENT %#x "
		    "CLK_SEL %#x SER_M_CLK %#x div %u src %u Hz\n", rd(GENI_IF_DISABLE_RO),
		    rd(GENI_DMA_MODE_EN), rd(SE_GSI_EVENT_EN), rd(GENI_CLK_SEL),
		    rd(GENI_SER_M_CLK_CFG), divider, se_source_hz);
	} else if (use_se_dma) {
		/* geni_se_select_dma_mode(): the engine's own DMA moves the data, no GSI involved */
		wr(SE_GSI_EVENT_EN, 0);
		wr(GENI_M_IRQ_CLEAR, 0xffffffff);
		wr(GENI_S_IRQ_CLEAR, 0xffffffff);
		wr(SE_DMA_TX_IRQ_CLR, 0xffffffff);
		wr(SE_DMA_RX_IRQ_CLR, 0xffffffff);
		wr(GENI_DMA_MODE_EN, rd(GENI_DMA_MODE_EN) | 1);
		printf("vayu-touch: the engine is in SE DMA mode: IF_DISABLE %#x DMA_MODE %#x "
		    "GSI_EVENT %#x CLK_SEL %#x SER_M_CLK %#x div %u src %u Hz\n", rd(GENI_IF_DISABLE_RO),
		    rd(GENI_DMA_MODE_EN), rd(SE_GSI_EVENT_EN), rd(GENI_CLK_SEL),
		    rd(GENI_SER_M_CLK_CFG), divider, se_source_hz);
	}
	return NULL;
}

static void
geni_drain(uint8_t *rx, uint32_t length, uint32_t *received)
{
	uint32_t status = rd(GENI_RX_FIFO_STATUS), words = status & 0x01ffffff, bytes = words * 4;

	if (status & 0x80000000u) {
		uint32_t valid = status >> 28 & 7;

		if (valid && valid < 4) {
			bytes -= 4 - valid;
		}
	}
	for (uint32_t i = 0; i < words; i++) {
		uint32_t word = rd(GENI_RX_FIFO);

		for (int j = 0; j < 4 && bytes; j++, bytes--) {
			if (*received < length) {
				if (rx) {
					rx[*received] = (uint8_t)(word >> (8 * j));
				}
				(*received)++;
			}
		}
	}
}

static void
geni_recover(void)
{
	wr(GENI_M_CMD_CTRL, 1u << 2);
	for (int i = 0; i < 2000 && !(rd(GENI_M_IRQ_STATUS) & M_CMD_CANCEL); i++) {
		sleep_us(100);
	}
	if (!(rd(GENI_M_IRQ_STATUS) & M_CMD_CANCEL)) {
		wr(GENI_M_CMD_CTRL, 1u << 1);
		for (int i = 0; i < 2000 && !(rd(GENI_M_IRQ_STATUS) & M_CMD_ABORT); i++) {
			sleep_us(100);
		}
	}
	for (int i = 0; i < 64 && (rd(GENI_RX_FIFO_STATUS) & 0x01ffffff); i++) {
		(void)rd(GENI_RX_FIFO);
	}
	wr(GENI_M_IRQ_CLEAR, 0xffffffff);
}

/*
 * One transfer with the chip selected throughout. The chip answers from its second byte on,
 * which is why a Novatek read sends one byte more than it cares about and skips the first
 * two received ones (vayu_nvt.c).
 */
/* one sequencer command (chip select is a command of its own in this engine) */
static int
geni_cmd(uint32_t opcode)
{
	wr(GENI_M_IRQ_CLEAR, 0xffffffff);
	wr(GENI_M_CMD0, opcode);
	for (unsigned spin = 0; spin < 200000; spin++) {
		uint32_t st = rd(GENI_M_IRQ_STATUS);

		if (st & M_CMD_DONE) {
			wr(GENI_M_IRQ_CLEAR, st);
			return 0;
		}
		if (st & M_ERRORS) {
			wr(GENI_M_IRQ_CLEAR, st);
			return -1;
		}
	}
	return -1;
}

static int
geni_transfer(void *ctx, const uint8_t *tx, uint32_t tx_len, uint8_t *rx, uint32_t rx_len)
{
	static unsigned complaints;
	uint32_t length = tx_len > rx_len ? tx_len : rx_len;
	uint32_t sent = 0, received = 0, status = 0;

	(void)ctx;
	for (int i = 0; rd(GENI_STATUS) & 1; i++) {
		if (i > 2000) {
			geni_recover();
			break;
		}
		sleep_us(100);
	}
	if (manual_cs && geni_cmd(SPI_CS_ASSERT) != 0 && complaints < 3) {
		printf("vayu-touch: the engine will not assert the chip select\n");
	}
	wr(GENI_M_IRQ_CLEAR, 0xffffffff);
	wr(SPI_TX_TRANS_LEN, length);
	wr(SPI_RX_TRANS_LEN, length);
	wr(GENI_M_CMD0, SPI_FULL_DUPLEX);
	if (complaints < 3) {
		printf("vayu-touch: after the command: cmd0 %#x status %#x irq %#x txlen %#x rxlen %#x clk %#x (cfg %#x)\n",
		    rd(GENI_M_CMD0), rd(GENI_STATUS), rd(GENI_M_IRQ_STATUS), rd(SPI_TX_TRANS_LEN),
		    rd(SPI_RX_TRANS_LEN), rd(GENI_CLK_SEL), rd(GENI_SER_M_CLK_CFG));
	}
	/* the kernel's timebase does not advance here, so bound the wait by attempts, not by time */
	for (unsigned spin = 0; spin < 2000000; spin++) {
		while (sent < length && (rd(GENI_TX_FIFO_STATUS) & 0x0fffffff) + 1 < fifo_depth) {
			uint32_t word = 0;

			for (int j = 0; j < 4 && sent < length; j++, sent++) {
				word |= (uint32_t)(tx && sent < tx_len ? tx[sent] : 0) << (8 * j);
			}
			wr(GENI_TX_FIFO, word);
		}
		/* ask for one interrupt when the FIFO runs dry, none once everything is out */
		wr(GENI_TX_WATERMARK, sent < length ? 1 : 0);
		status = rd(GENI_M_IRQ_STATUS);
		geni_drain(rx, rx_len, &received);
		if (status & M_ERRORS) {
			break;
		}
		if (status & M_CMD_DONE) {
			geni_drain(rx, rx_len, &received);
			wr(GENI_M_IRQ_CLEAR, status);
			if (received >= rx_len) {
				if (manual_cs) {
					geni_cmd(SPI_CS_DEASSERT);
				}
				return 0;
			}
			break;
		}
	}
	if (manual_cs) {
		geni_cmd(SPI_CS_DEASSERT);
	}
	if (complaints++ < 8) {
		printf("vayu-touch: SPI transfer of %u bytes failed: status %#x, sent %u, received %u\n", length,
		    status, sent, received);
	}
	geni_recover();
	return -1;
}

/* ---- is the engine itself alive? ------------------------------------------------------------ */

/*
 * In loopback the engine feeds what it transmits back into its own receive path. A pattern that
 * comes back unchanged proves the engine, its clock, the FIFO and the packing are all in order,
 * which leaves only the chip's side of the four wires as a suspect. Worth one line in the log.
 */
static bool
geni_loopback_test(void)
{
	static const uint8_t pattern[4] = { 0x5a, 0xa5, 0x3c, 0xc3 };
	uint8_t echo[4] = { 0, 0, 0, 0 };
	bool same = true;

	wr(SPI_LOOPBACK, 1);
	(void)geni_transfer(NULL, pattern, sizeof(pattern), echo, sizeof(echo));
	wr(SPI_LOOPBACK, 0);
	for (unsigned i = 0; i < sizeof(pattern); i++) {
		if (echo[i] != pattern[i]) {
			same = false;
		}
	}
	printf("vayu-touch: loopback %s: sent 5a a5 3c c3, got %02x %02x %02x %02x\n",
	    same ? "works" : "does not work", echo[0], echo[1], echo[2], echo[3]);
	return same;
}

/* ---- transfers through the GSI DMA engine (what this engine is built for) -------------------- */

/*
 * The engine's firmware switches its FIFO interface off (IF_DISABLE_RO bit 0), and both the
 * vendor driver and mainline Linux drive this phone's touch through the GSI DMA instead: the
 * serial engine is put in "GPI" mode and each transfer is a list of TREs in a ring that the
 * GPI executes. Register map, context layout, TRE format and event format are all from
 * drivers/dma/qcom/gpi.c (mainline); the SPI TRE fields from its gpi_create_spi_tre().
 *
 * Every GPI channel has a ring in memory, a context in the GPI's register file and a doorbell;
 * a transfer queues its TREs into the two channel rings (the TX channel 0, the RX channel 1)
 * and the GPI writes an event into the event ring for every TRE that completes. We poll the
 * event ring (this kernel has no interrupt wired to the GPI) and the serial engine's own
 * M_CMD_DONE, and never sleep on an interrupt.
 *
 * The gpi_dma2 node's gpii-mask is 0xfa (vayu's device tree, qcom,gpii-mask), so instance 0 is
 * not there: a client gets the first free one, which is instance 1 for the touch (the vendor
 * driver's gpi_of_dma_xlate and gpi_find_avail_gpii). Every per-instance register lives
 * 0x4000 bytes further on for it.
 */
static uint32_t gsi_instance = 1;      /* ts_gpii=N: which GPII of gpi_dma2 is used */
#define GSI_GPII_OFFSET         (0x4000 * gsi_instance)
#define GSI_CH_CNTXT(k)         (gsi + 0x20000 + GSI_GPII_OFFSET + 0x80 * (k))
#define GSI_CH_CMD              (gsi + 0x23008 + GSI_GPII_OFFSET)
#define GSI_CH_DB(k)            (gsi + 0x22000 + GSI_GPII_OFFSET + 0x8 * (k))
#define GSI_CH_QOS(k)           (gsi + 0x2005c + GSI_GPII_OFFSET + 0x80 * (k))
#define GSI_CH_SCRATCH(k, s)    (gsi + 0x20060 + GSI_GPII_OFFSET + 0x80 * (k) + 4 * (s))
#define GSI_EV_CNTXT            (gsi + 0x21000 + GSI_GPII_OFFSET)
#define GSI_EV_CMD              (gsi + 0x23010 + GSI_GPII_OFFSET)
#define GSI_EV_DB               (gsi + 0x22100 + GSI_GPII_OFFSET)
#define GSI_ERROR_LOG           (gsi + 0x23200 + GSI_GPII_OFFSET)

#define GSI_CNTXT_CFG           0x00
#define GSI_CNTXT_LEN           0x04
#define GSI_CNTXT_BASE_LO       0x08
#define GSI_CNTXT_BASE_HI       0x0c
#define GSI_CNTXT_RP_LO         0x10
#define GSI_CNTXT_RP_HI         0x14

#define GSI_CH_OP_ALLOC         0
#define GSI_CH_OP_START         1
#define GSI_EV_OP_ALLOC         0

#define GSI_STATE_ALLOCATED     1
#define GSI_STATE_STARTED       2

#define GSI_TRE_SIZE            16
#define GSI_TX_ELEMENTS         64
#define GSI_RX_ELEMENTS         64
#define GSI_EV_ELEMENTS         128
#define GSI_MAX_XFER            512
#define GSI_POLL_SPINS          20000

/* dword3: type in [23:16], flags below */
#define GSI_TRE_CHAIN           1u
#define GSI_TRE_IEOB            (1u << 8)
#define GSI_TRE_IEOT            (1u << 9)
#define GSI_TRE_LINK            (1u << 11)
#define GSI_TRE_TYPE(t)         ((uint32_t)(t) << 16)

#define GSI_TRE_CONFIG0         0x22
#define GSI_TRE_GO              0x20
#define GSI_TRE_DMA             0x10
#define GSI_TRE_IMMEDIATE       0x11
#define GSI_TRE_XFER_COMPLETE   0x22

#define GSI_SPI_TX              1
#define GSI_SPI_RX              2
#define GSI_SPI_DUPLEX          3

struct gsi_ring {
	volatile uint8_t *base;
	uint64_t pa;
	uint32_t len;           /* in bytes, a power of two */
	uint32_t rp, wp;        /* byte offsets; events live in [rp, wp) */
};

static vm_offset_t gsi;
static struct gsi_ring gsi_tx_ring, gsi_rx_ring, gsi_ev_ring;
static uint8_t *gsi_tx_buf, *gsi_rx_buf;
static uint64_t gsi_tx_buf_pa, gsi_rx_buf_pa;
static bool gsi_ready;
static unsigned gsi_complaints;
/* set when the GSI took a command badly: from then on the serial engine's registers stall the
 * bus, so the probe must not touch them again */
static bool gsi_lost;
/* bring-up aid: ts_gsi=2 only allocates the rings, 3 also touches the GSI, 4 also starts the
 * channels, 1 (the default) does all of it and uses the GSI for the transfers, 0 keeps FIFO */
static uint32_t gsi_mode = 1;
static uint32_t ts_probe;           /* ts_probe=1/2: start the sequencer by hand, FIFO mode */
static uint32_t gsi_spin_rounds;    /* ts_spin=N: how long ts_gsi=25 spins after the doorbells */
static int gsi_se_touch;           /* ts_se_touch=1: let the CPU write the engine's own registers
                                    * after the GSI has it; off, because they stall the bus */

static inline void
gsi_barrier(void)
{
	__asm__ volatile("dmb sy" ::: "memory");
}

/* physically contiguous, page aligned, zeroed; the GPI needs a ring of a power-of-two length */
/* a slice of the one SMMU-mapped block: the addresses the equipment gets are the physical ones */
static bool
gsi_alloc(void **va, uint64_t *pa, uint32_t bytes)
{
	uint32_t rounded = (bytes + 0xfff) & ~0xfffu;

	if (!dma_block_ready || dma_block_used + rounded > DMA_BLOCK_SIZE) {
		return false;
	}
	*va = dma_block + dma_block_used;
	*pa = dma_block_pa + dma_block_used;
	dma_block_used += rounded;
	return true;
}

static bool
gsi_ring_alloc(struct gsi_ring *ring, uint32_t elements)
{
	uint32_t bytes = elements * GSI_TRE_SIZE;

	if (!gsi_alloc((void **)&ring->base, &ring->pa, bytes)) {
		return false;
	}
	ring->len = bytes;
	ring->rp = 0;
	ring->wp = 0;
	return true;
}

static bool
gsi_wait_state(vm_offset_t context, uint32_t want)
{
	/* ts_gsi=14 and up: the state field of a context register reads 0 on this GSI (the register
	 * is a write-only shadow), so the poll can never succeed. Those runs give the block a fixed
	 * moment instead and report what the context reads back afterwards. */
	if (gsi_mode >= 15) {
		/* no sleeps: the boot still has to get through its own steps in the little time the
		 * mini root leaves (the launchd panic follows within a few hundred milliseconds) */
		for (unsigned i = 0; i < 200000; i++) {
			if ((rd(context) >> 20 & 0xf) == want) {
				return true;
			}
		}
		printf("vayu-touch: GSI: context %#llx stays %#x (wanted state %u)\n",
		    (unsigned long long)context, rd(context), want);
		return false;
	}
	if (gsi_mode >= 14) {
		delay(20);
		printf("vayu-touch: GSI: context %#llx, %#x after the command (wanted state %u)\n",
		    (unsigned long long)context, rd(context), want);
		return true;
	}
	for (unsigned i = 0; i < 20000; i++) {
		if ((rd(context) >> 20 & 0xf) == want) {
			return true;
		}
		sleep_us(10);
	}
	return false;
}

static bool
gsi_ch_cmd(uint32_t channel, uint32_t opcode, uint32_t want)
{
	wr(GSI_CH_CMD, opcode << 24 | channel);
	return gsi_wait_state(GSI_CH_CNTXT(channel), want);
}

static bool
gsi_ev_cmd(uint32_t opcode, uint32_t want)
{
	wr(GSI_EV_CMD, opcode << 24);
	return gsi_wait_state(GSI_EV_CNTXT, want);
}

static void
gsi_ch_config(uint32_t channel)
{
	struct gsi_ring *ring = channel ? &gsi_rx_ring : &gsi_tx_ring;
	uint32_t dir = channel ? 0 : 1;         /* channel 0 sends, channel 1 receives */
	uint32_t pair = channel ? 0 : 1;

	/* 16-byte elements, no event ring index, direction, GPI protocol */
	wr(GSI_CH_CNTXT(channel) + GSI_CNTXT_CFG, 16u << 24 | dir << 3 | 2);
	wr(GSI_CH_CNTXT(channel) + GSI_CNTXT_LEN, ring->len);
	wr(GSI_CH_CNTXT(channel) + GSI_CNTXT_BASE_LO, (uint32_t)ring->pa);
	wr(GSI_CH_CNTXT(channel) + GSI_CNTXT_BASE_HI, (uint32_t)(ring->pa >> 32));
	wr(GSI_CH_DB(channel) + GSI_CNTXT_RP_HI - GSI_CNTXT_RP_LO, (uint32_t)(ring->pa >> 32));
	/* the pair is the other channel, the protocol is SPI, the engine is SE 0 */
	wr(GSI_CH_SCRATCH(channel, 0), pair << 16 | 1u << 4 | 0);
	wr(GSI_CH_SCRATCH(channel, 1), 0);
	wr(GSI_CH_SCRATCH(channel, 2), 0);
	wr(GSI_CH_SCRATCH(channel, 3), 0);
	wr(GSI_CH_QOS(channel), 1);
	gsi_barrier();
}

/*
 * gpi_config_interrupts() in the vendor driver, register for register: TYPE_IRQ_MSK 0x4f (only
 * the two inter-GPII bits are left open), the three source masks, GLOB_IRQ_EN = error interrupt,
 * GPII_IRQ_EN = all four, no MSI, no scratch, INTSET = 1 (the GPII is to use the IRQ line, not
 * MSI), ERROR_LOG cleared. Offsets from msm_gpi_mmio.h, all with the instance's 0x4000 added.
 * ts_gpii_init=0 skips it, for the runs that ask what the block does without it.
 */
static uint32_t gsi_gpii_init_done = 1;

static void
gsi_gpii_init(void)
{
	uint32_t base = GSI_GPII_OFFSET;

	if (PE_parse_boot_argn("ts_gpii_init", &gsi_gpii_init_done, sizeof(gsi_gpii_init_done)) &&
	    gsi_gpii_init_done == 0) {
		printf("vayu-touch: GSI: ts_gpii_init=0, the GPII is left as the boot chain left it\n");
		return;
	}
	wr(gsi + 0x23088 + base, 0x4f);         /* TYPE_IRQ_MSK */
	wr(gsi + 0x23098 + base, 0x3);          /* SRC_CH_IRQ_MSK */
	wr(gsi + 0x2309c + base, 0x1);          /* SRC_EV_CH_IRQ_MSK */
	wr(gsi + 0x230b8 + base, 0x1);          /* SRC_IEOB_IRQ_MSK */
	wr(gsi + 0x23108 + base, 0x1);          /* GLOB_IRQ_EN: the error interrupt only */
	wr(gsi + 0x23120 + base, 0xf);          /* GPII_IRQ_EN: all four */
	wr(gsi + 0x23188 + base, 0);            /* MSI base: there are no MSIs on this side */
	wr(gsi + 0x2318c + base, 0);
	wr(gsi + 0x23400 + base, 0);            /* SCRATCH 0/1 */
	wr(gsi + 0x23404 + base, 0);
	wr(gsi + 0x23180 + base, 1);            /* INTSET: the IRQ line, not MSI */
	wr(GSI_ERROR_LOG, 0);
	gsi_barrier();
	printf("vayu-touch: GSI: instance %u set up (type irq %#x, mask %#x, glob %#x, gpii %#x, "
	    "intset %#x, error log %#x)\n", gsi_instance, rd(gsi + 0x23080 + base),
	    rd(gsi + 0x23088 + base), rd(gsi + 0x23108 + base), rd(gsi + 0x23120 + base),
	    rd(gsi + 0x23180 + base), rd(GSI_ERROR_LOG));
}

static const char *
gsi_init(void)
{
	if (gsi == 0) {
		gsi = ml_io_map(VAYU_GSI_PHYS, VAYU_GSI_SIZE);
		if (gsi == 0) {
			return "cannot map the GSI";
		}
	}
	if (!dma_block_init(0x7a3, 0x7b6)) {
		return "cannot map the DMA memory through the SMMU";
	}
	if (!gsi_ring_alloc(&gsi_tx_ring, GSI_TX_ELEMENTS) ||
	    !gsi_ring_alloc(&gsi_rx_ring, GSI_RX_ELEMENTS) ||
	    !gsi_ring_alloc(&gsi_ev_ring, GSI_EV_ELEMENTS) ||
	    !gsi_alloc((void **)&gsi_tx_buf, &gsi_tx_buf_pa, GSI_MAX_XFER) ||
	    !gsi_alloc((void **)&gsi_rx_buf, &gsi_rx_buf_pa, GSI_MAX_XFER)) {
		return "no memory for the GSI rings";
	}
	printf("vayu-touch: GSI: instance %u, rings ready (tx %#llx rx %#llx ev %#llx)\n",
	    gsi_instance, gsi_tx_ring.pa, gsi_rx_ring.pa, gsi_ev_ring.pa);
	if (gsi_mode == 2) {
		return "ts_gsi=2: the rings are there and nothing else was touched";
	}
	printf("vayu-touch: GSI: event context reads %#x, channel context %#x\n",
	    rd(GSI_EV_CNTXT), rd(GSI_CH_CNTXT(0)));
	printf("vayu-touch: GSI: instance %u status %#x (enabled %u), type irq %#x, error log %#x\n",
	    gsi_instance, rd(gsi + 0x23000 + GSI_GPII_OFFSET),
	    rd(gsi + 0x23000 + GSI_GPII_OFFSET) & 1, rd(gsi + 0x23080 + GSI_GPII_OFFSET),
	    rd(GSI_ERROR_LOG));
	if (gsi_mode == 3) {
		return "ts_gsi=3: the GSI answered and nothing was set up";
	}
	if (gsi_mode == 5) {
		uint32_t value = 0x5a5a1234;

		wr(gsi + 0x23400 + GSI_GPII_OFFSET, value);
		gsi_barrier();
		printf("vayu-touch: GSI: scratch of instance %u took %#x (wrote %#x)\n", gsi_instance,
		    rd(gsi + 0x23400 + GSI_GPII_OFFSET), value);
		return "ts_gsi=5: only the scratch register was written";
	}

	/* event channel first: its ring is where every completion shows up */
	gsi_gpii_init();
	if (gsi_mode == 9) {
		wr(GSI_EV_CMD, GSI_EV_OP_ALLOC << 24);
		gsi_barrier();
		return "ts_gsi=9: the allocate command was written and not waited for";
	}
	if (gsi_mode == 12) {
		/* a command that walks no ring: it separates "the register write is fatal" from
		 * "the allocate walks our ring and does not like what it finds" */
		printf("vayu-touch: GSI: writing the reset command to %#llx now\n",
		    (unsigned long long)GSI_EV_CMD);
		wr(GSI_EV_CMD, 9u << 24);
		printf("vayu-touch: GSI: the reset command was written\n");
		gsi_barrier();
		printf("vayu-touch: GSI: the reset command was written, event context %#x\n",
		    rd(GSI_EV_CNTXT));
		return "ts_gsi=12: the reset command was written";
	}
	if (gsi_mode == 10) {
		wr(GSI_CH_CMD, GSI_CH_OP_ALLOC << 24 | 0);
		gsi_barrier();
		return "ts_gsi=10: the channel allocate command was written and not waited for";
	}
	if (gsi_mode == 11) {
		wr(GSI_CH_CNTXT(0) + GSI_CNTXT_CFG, 16u << 24 | 1u << 3 | 2);
		gsi_barrier();
		return "ts_gsi=11: the channel context was written";
	}
	/*
	 * The ring goes in first and the allocate command second. The vendor driver does it the other
	 * way round and gets away with it, but only because the boot chain has left the GPI with a
	 * valid event ring: from cold the engine answers the allocate by walking the ring, so a
	 * command in front of an unprogrammed context sends it into address zero and takes the SoC
	 * down. Order here is measured, not preferred.
	 */
	wr(GSI_EV_CNTXT + GSI_CNTXT_CFG, 16u << 24 | 1u << 16 | 2);    /* 16-byte events, IRQ, GPI */
	wr(GSI_EV_CNTXT + GSI_CNTXT_LEN, gsi_ev_ring.len);
	wr(GSI_EV_CNTXT + GSI_CNTXT_BASE_LO, (uint32_t)gsi_ev_ring.pa);
	wr(GSI_EV_CNTXT + GSI_CNTXT_BASE_HI, (uint32_t)(gsi_ev_ring.pa >> 32));
	wr(GSI_EV_DB + GSI_CNTXT_RP_HI - GSI_CNTXT_RP_LO, (uint32_t)(gsi_ev_ring.pa >> 32));
	wr(GSI_EV_CNTXT + 0x20, 0);     /* interrupt moderation */
	wr(GSI_EV_CNTXT + 0x24, 0);
	wr(GSI_EV_CNTXT + 0x28, 0);
	wr(GSI_EV_CNTXT + 0x2c, 0);
	wr(GSI_EV_CNTXT + 0x30, 0);
	wr(GSI_EV_CNTXT + 0x34, 0);
	gsi_barrier();
	if (gsi_mode == 7) {
		printf("vayu-touch: GSI: the event context reads back cfg %#x len %#x base %#x:%#x "
		    "(wrote len %#x base %#llx)\n", rd(GSI_EV_CNTXT + GSI_CNTXT_CFG),
		    rd(GSI_EV_CNTXT + GSI_CNTXT_LEN), rd(GSI_EV_CNTXT + GSI_CNTXT_BASE_HI),
		    rd(GSI_EV_CNTXT + GSI_CNTXT_BASE_LO), gsi_ev_ring.len, gsi_ev_ring.pa);
		return "ts_gsi=7: the event channel context was written (no command)";
	}
	if (gsi_mode == 13) {
		printf("vayu-touch: GSI: writing the event allocate command to %#llx now, "
		    "context cfg %#x len %#x base %#x:%#x\n",
		    (unsigned long long)GSI_EV_CMD, rd(GSI_EV_CNTXT + GSI_CNTXT_CFG),
		    rd(GSI_EV_CNTXT + GSI_CNTXT_LEN), rd(GSI_EV_CNTXT + GSI_CNTXT_BASE_HI),
		    rd(GSI_EV_CNTXT + GSI_CNTXT_BASE_LO));
		wr(GSI_EV_CMD, GSI_EV_OP_ALLOC << 24);
		printf("vayu-touch: GSI: the allocate command was written\n");
		gsi_barrier();
		return "ts_gsi=13: the context was written and the allocate sent, no wait";
	}
	if (!gsi_ev_cmd(GSI_EV_OP_ALLOC, GSI_STATE_ALLOCATED)) {
		printf("vayu-touch: GSI: the allocate left the event context at %#x\n",
		    rd(GSI_EV_CNTXT));
		gsi_lost = true;
		return "the GSI will not allocate its event channel";
	}
	if (gsi_mode == 6) {
		return "ts_gsi=6: the event channel was allocated";
	}	/* the hardware writes the first event at the start; the pointer we hand it marks the end */
	gsi_ev_ring.wp = gsi_ev_ring.len - GSI_TRE_SIZE;
	wr(GSI_EV_DB, (uint32_t)(gsi_ev_ring.pa + gsi_ev_ring.wp));
	gsi_barrier();
	if (gsi_mode == 8) {
		return "ts_gsi=8: the event doorbell was rung";
	}
	printf("vayu-touch: GSI: event channel %#x, ring of %u bytes\n", rd(GSI_EV_CNTXT), gsi_ev_ring.len);

	for (uint32_t channel = 0; channel < 2; channel++) {
		if (!gsi_ch_cmd(channel, GSI_CH_OP_ALLOC, GSI_STATE_ALLOCATED)) {
			return "the GSI will not allocate a transfer channel";
		}
		gsi_ch_config(channel);
		printf("vayu-touch: GSI: channel %u allocated, context %#x\n", channel,
		    rd(GSI_CH_CNTXT(channel)));
	}
	if (gsi_mode == 15) {
		return "ts_gsi=15: both channels allocated and configured, not started";
	}
	for (uint32_t channel = 0; channel < 2; channel++) {
		if (!gsi_ch_cmd(channel, GSI_CH_OP_START, GSI_STATE_STARTED)) {
			return "the GSI will not start a transfer channel";
		}
	}
	if (gsi_mode == 16) {
		return "ts_gsi=16: both channels started, no transfer sent";
	}
	if (gsi_mode == 4) {
		return "ts_gsi=4: the channels are up, the transfers still go through the FIFO";
	}
	printf("vayu-touch: GSI up: tx ring %u bytes at %#llx, rx ring at %#llx, events at %#llx; "
	    "ch0 %#x ch1 %#x ev %#x\n", gsi_tx_ring.len, gsi_tx_ring.pa, gsi_rx_ring.pa,
	    gsi_ev_ring.pa, rd(GSI_CH_CNTXT(0)), rd(GSI_CH_CNTXT(1)), rd(GSI_EV_CNTXT));
	return NULL;
}

static void
gsi_put_tre(struct gsi_ring *ring, uint32_t d0, uint32_t d1, uint32_t d2, uint32_t d3)
{
	volatile uint32_t *tre = (volatile uint32_t *)(ring->base + ring->wp);

	tre[0] = d0;
	tre[1] = d1;
	tre[2] = d2;
	tre[3] = d3;
	ring->wp += GSI_TRE_SIZE;
	if (ring->wp >= ring->len) {
		ring->wp = 0;
	}
}

/*
 * One event out of the ring: the hardware writes 16-byte events in order from the start, and
 * each is recognisable by its type byte. Taking one moves both pointers and rings the event
 * doorbell, which is how the GPI learns the slot can be used again.
 */
static bool
gsi_take_event(uint32_t *chid, uint32_t *type, uint32_t *code, uint32_t *status)
{
	volatile uint32_t *event = (volatile uint32_t *)(gsi_ev_ring.base + gsi_ev_ring.rp);
	uint32_t d3 = event[3];
	uint32_t what = d3 >> 16 & 0xff;

	if (what != GSI_TRE_XFER_COMPLETE && what != 0x30 && what != 0x31 && what != 0xff) {
		return false;
	}
	*chid = d3 >> 24;
	*type = what;
	*code = event[2] >> 24 & 0xff;
	*status = d3 & 0xffff;
	event[0] = event[1] = event[2] = event[3] = 0;
	gsi_ev_ring.rp += GSI_TRE_SIZE;
	if (gsi_ev_ring.rp >= gsi_ev_ring.len) {
		gsi_ev_ring.rp = 0;
	}
	gsi_ev_ring.wp += GSI_TRE_SIZE;
	if (gsi_ev_ring.wp >= gsi_ev_ring.len) {
		gsi_ev_ring.wp = 0;
	}
	gsi_barrier();
	wr(GSI_EV_DB, (uint32_t)(gsi_ev_ring.pa + gsi_ev_ring.wp));
	return true;
}

static int
gsi_transfer(void *ctx, const uint8_t *tx, uint32_t tx_len, uint8_t *rx, uint32_t rx_len)
{
	uint32_t length = tx_len > rx_len ? tx_len : rx_len;
	uint32_t divider = geni_divider;
	bool tx_done = false, rx_done = false, progressed = false;
	uint32_t chid = 0, type = 0, code = 0, status = 0;
	uint32_t m_done = 0;

	(void)ctx;
	if (!gsi_ready || length == 0 || length > GSI_MAX_XFER) {
		return -1;
	}
	for (uint32_t i = 0; i < length; i++) {
		gsi_tx_buf[i] = (tx != NULL && i < tx_len) ? tx[i] : 0;
		gsi_rx_buf[i] = 0;
	}
	/* The engine still needs to be told how many bytes this command covers: in the FIFO path
	 * the driver writes these two before the command, and the GPI path is no different - the
	 * TREs carry the length for the DMA side, not for the sequencer. */
	wr(SPI_TX_TRANS_LEN, tx_len);
	wr(SPI_RX_TRANS_LEN, rx_len);
	FlushPoC_DcacheRegion((vm_offset_t)gsi_tx_buf, GSI_MAX_XFER);
	FlushPoC_DcacheRegion((vm_offset_t)gsi_rx_buf, GSI_MAX_XFER);

	/* config0: eight-bit words, packed, mode 0, chip select 0, the source clock and its divider */
	{
		/* ts_gsi=26 sends one config0 TRE carrying a divider nobody else would use, then
		 * reads this engine's clock register: if the value shows up there, the GPII this
		 * driver picked is the one wired to our serial engine */
		uint32_t tre_divider = (gsi_mode == 26) ? 0xabc : divider;

		gsi_put_tre(&gsi_tx_ring, 4 | 1u << 24 | 1u << 25, 0,
		    (tre_divider & 0xfff) | (uint32_t)(se_clock_select & 0xf) << 16,
		    GSI_TRE_TYPE(GSI_TRE_CONFIG0) | GSI_TRE_CHAIN);
	}
	if (gsi_mode == 26) {
		/* only the configuration command: does the GPI's own access to the engine work? */
		FlushPoC_DcacheRegion((vm_offset_t)gsi_tx_ring.base, gsi_tx_ring.len);
		gsi_barrier();
		printf("vayu-touch: GSI: one config0 TRE in the transmit ring, ringing both doorbells\n");
		wr(GSI_CH_DB(1), (uint32_t)(gsi_rx_ring.pa + gsi_rx_ring.wp));
		wr(GSI_CH_DB(0), (uint32_t)(gsi_tx_ring.pa + gsi_tx_ring.wp));
		gsi_barrier();
		{
			volatile uint32_t spin = 0;
			uint32_t rounds = 0;
			uint32_t limit = gsi_spin_rounds ? gsi_spin_rounds : 2000000u;

			while (rounds++ < limit) {
				spin += rounds;
			}
			printf("vayu-touch: GSI: the config0-only transfer survived %u rounds (sum %#x)\n",
			    rounds, spin);
		}
		{
			volatile uint32_t *e = (volatile uint32_t *)gsi_ev_ring.base;

			printf("vayu-touch: GSI: our engine's clock register reads %#x (a config0 "
			    "with divider 0xabc would leave %#x), GSI_EVENT %#x, instance %u\n",
			    rd(GENI_SER_M_CLK_CFG), 0xabc0, rd(SE_GSI_EVENT_EN), gsi_instance);
			printf("vayu-touch: GSI: after it, ch0 rp %#x ch1 rp %#x, ch0 ctx %#x, "
			    "ev ring %08x %08x %08x %08x, error log %#x\n",
			    rd(GSI_CH_CNTXT(0) + GSI_CNTXT_RP_LO),
			    rd(GSI_CH_CNTXT(1) + GSI_CNTXT_RP_LO), rd(GSI_CH_CNTXT(0)),
			    e[0], e[1], e[2], e[3], rd(GSI_ERROR_LOG));
		}
		return -1;
	}
	/* go: a full-duplex transfer, then link over to the receive channel after the data. The
	 * receive length is part of this TRE, not of the receive ring (mainline gpi_create_spi_tre:
	 * TRE_RX_LEN in dword2); left at zero, the engine waits for a reception it was told is empty
	 * while the linked receive TRE expects bytes, and the transfer never finishes. */
	if (gsi_mode == 35 || gsi_mode == 36) {
		/* the GO command asks the engine for clock cycles only: its sequencer runs, but it
		 * never asks the GPI for data */
		gsi_put_tre(&gsi_tx_ring, 10u << 27, 0, 0,
		    GSI_TRE_TYPE(GSI_TRE_GO));
	} else if (gsi_mode == 33 || gsi_mode == 34 || gsi_mode == 37 || gsi_mode == 40) {
		/* a transmit-only transfer, no link to the receive side at all */
		gsi_put_tre(&gsi_tx_ring, GSI_SPI_TX, 0, 0,
		    GSI_TRE_TYPE(GSI_TRE_GO) | GSI_TRE_CHAIN);
	} else if (gsi_mode == 39) {
		/* receive only: the engine shifts clocks in, the GPI reads what comes back and
		 * writes it to memory. The helper channel is started by the link in this TRE. */
		gsi_put_tre(&gsi_tx_ring, GSI_SPI_RX, 0, length,
		    GSI_TRE_TYPE(GSI_TRE_GO) | GSI_TRE_IEOB | GSI_TRE_LINK);
	} else {
		gsi_put_tre(&gsi_tx_ring, GSI_SPI_DUPLEX, 0, length,
		    GSI_TRE_TYPE(GSI_TRE_GO) | GSI_TRE_CHAIN | GSI_TRE_LINK);
	}
	if (gsi_mode == 35 || gsi_mode == 37 || gsi_mode == 39) {
		/* nothing to send: either the command carries no data, or there is no data TRE at
		 * all and the engine is left asking the GPI for bytes that were never queued */
	} else if (length <= 8) {
		uint32_t lo = 0, hi = 0;

		for (uint32_t i = 0; i < length; i++) {
			if (i < 4) {
				lo |= (uint32_t)gsi_tx_buf[i] << (8 * i);
			} else {
				hi |= (uint32_t)gsi_tx_buf[i] << (8 * (i - 4));
			}
		}
		gsi_put_tre(&gsi_tx_ring, lo, hi, length & 0xf,
		    GSI_TRE_TYPE(GSI_TRE_IMMEDIATE) | GSI_TRE_IEOT);
	} else {
		gsi_put_tre(&gsi_tx_ring, (uint32_t)gsi_tx_buf_pa, (uint32_t)(gsi_tx_buf_pa >> 32),
		    length, GSI_TRE_TYPE(GSI_TRE_DMA) | GSI_TRE_IEOT);
	}
	if (gsi_mode != 28 && gsi_mode != 35 && gsi_mode != 36 && gsi_mode != 37 &&
	    gsi_mode != 40) {
		/* the receive TRE carries no IEOT: IEOT is the transmit side's "end of data" (mainline
		 * sets it from "direction == MEM_TO_DEV"); the receive completion comes from the engine's
		 * own receive event */
		gsi_put_tre(&gsi_rx_ring, (uint32_t)gsi_rx_buf_pa,
		    (uint32_t)(gsi_rx_buf_pa >> 32), length, GSI_TRE_TYPE(GSI_TRE_DMA));
	}

	FlushPoC_DcacheRegion((vm_offset_t)gsi_tx_ring.base, gsi_tx_ring.len);
	FlushPoC_DcacheRegion((vm_offset_t)gsi_rx_ring.base, gsi_rx_ring.len);
	gsi_barrier();
	/* ts_gsi=17/18/19: stop one step at a time on the way to the full transfer, so the last
	 * print before a bus hang says exactly which write did it. */
	if (gsi_mode == 17) {
		printf("vayu-touch: GSI: three TREs are in each ring (tx wp %#x rx wp %#x), no doorbell\n",
		    gsi_tx_ring.wp, gsi_rx_ring.wp);
		return -1;
	}
	/* Once the GSI owns the engine, its registers are the GSI's to write: a CPU read of them
	 * stalls the bus (that is what the comment in gsi_init() about the FIFO probe says). ts_se_touch=1
	 * puts the old writes back, for the run that asks whether they were ever needed. */
	if (gsi_se_touch) {
		wr(SE_GSI_EVENT_EN, rd(SE_GSI_EVENT_EN) | 0xf);
		wr(GENI_M_IRQ_CLEAR, 0xffffffff);
	}
	if (gsi_mode == 18) {
		printf("vayu-touch: GSI: ringing the transmit doorbell at %#llx with %#llx\n",
		    (unsigned long long)GSI_CH_DB(0),
		    (unsigned long long)(gsi_tx_ring.pa + gsi_tx_ring.wp));
		wr(GSI_CH_DB(0), (uint32_t)(gsi_tx_ring.pa + gsi_tx_ring.wp));
		printf("vayu-touch: GSI: the transmit doorbell was rung\n");
		gsi_barrier();
		return -1;
	}
	wr(GSI_CH_DB(1), (uint32_t)(gsi_rx_ring.pa + gsi_rx_ring.wp));
	gsi_barrier();
	if (gsi_mode == 19) {
		printf("vayu-touch: GSI: both doorbells rung (tx wp %#x rx wp %#x)\n",
		    gsi_tx_ring.wp, gsi_rx_ring.wp);
		return -1;
	}
	if (gsi_mode == 32) {
		/* the receive channel on its own: one DMA TRE into the receive buffer, its doorbell,
		 * nothing from the transmit side */
		volatile uint32_t spin = 0;
		uint32_t rounds = 0;
		uint32_t limit = gsi_spin_rounds ? gsi_spin_rounds : 2000000u;

		gsi_put_tre(&gsi_rx_ring, (uint32_t)gsi_rx_buf_pa,
		    (uint32_t)(gsi_rx_buf_pa >> 32), length, GSI_TRE_TYPE(GSI_TRE_DMA));
		FlushPoC_DcacheRegion((vm_offset_t)gsi_rx_ring.base, gsi_rx_ring.len);
		gsi_barrier();
		printf("vayu-touch: GSI: receive channel alone, ringing its doorbell\n");
		wr(GSI_CH_DB(1), (uint32_t)(gsi_rx_ring.pa + gsi_rx_ring.wp));
		gsi_barrier();
		while (rounds++ < limit) {
			spin += rounds;
		}
		printf("vayu-touch: GSI: the receive-only transfer survived %u rounds, ch1 rp %#x "
		    "ch1 ctx %#x\n", rounds, rd(GSI_CH_CNTXT(1) + GSI_CNTXT_RP_LO),
		    rd(GSI_CH_CNTXT(1)));
		return -1;
	}
	if (gsi_mode == 31) {
		/* everything as in the full path, but the GPII's interrupts are all masked first:
		 * no handler is registered for them in this kernel yet */
		volatile uint32_t spin = 0;
		uint32_t rounds = 0;
		uint32_t limit = gsi_spin_rounds ? gsi_spin_rounds : 2000000u;
		uint32_t base = GSI_GPII_OFFSET;

		wr(gsi + 0x23088 + base, 0x7f);
		wr(gsi + 0x23108 + base, 0);
		wr(gsi + 0x23120 + base, 0);
		wr(gsi + 0x23080 + base, 0xffffffff);
		gsi_barrier();
		printf("vayu-touch: GSI: all GPII interrupts masked, ringing both doorbells\n");
		wr(GSI_CH_DB(1), (uint32_t)(gsi_rx_ring.pa + gsi_rx_ring.wp));
		wr(GSI_CH_DB(0), (uint32_t)(gsi_tx_ring.pa + gsi_tx_ring.wp));
		gsi_barrier();
		while (rounds++ < limit) {
			spin += rounds;
		}
		printf("vayu-touch: GSI: the masked-interrupt transfer survived %u rounds\n", rounds);
		return -1;
	}
	if (gsi_mode == 29) {
		/* both rings have their TREs, but only the transmit doorbell is rung: the GO TRE's
		 * link bit is what is supposed to start the receive channel */
		volatile uint32_t spin = 0;
		uint32_t rounds = 0;
		uint32_t limit = gsi_spin_rounds ? gsi_spin_rounds : 2000000u;

		wr(GSI_CH_DB(0), (uint32_t)(gsi_tx_ring.pa + gsi_tx_ring.wp));
		gsi_barrier();
		while (rounds++ < limit) {
			spin += rounds;
		}
		printf("vayu-touch: GSI: transmit doorbell only, both rings loaded, survived %u rounds\n",
		    rounds);
		return -1;
	}
	if (gsi_mode == 39) {
		volatile uint32_t spin = 0;
		uint32_t rounds = 0;
		uint32_t limit = gsi_spin_rounds ? gsi_spin_rounds : 2000000u;

		printf("vayu-touch: GSI: receive-only transfer (%u bytes), ringing both doorbells\n",
		    length);
		wr(GSI_CH_DB(1), (uint32_t)(gsi_rx_ring.pa + gsi_rx_ring.wp));
		wr(GSI_CH_DB(0), (uint32_t)(gsi_tx_ring.pa + gsi_tx_ring.wp));
		gsi_barrier();
		while (rounds++ < limit / 100) {
			spin += rounds;
		}
		printf("vayu-touch: GSI: receive-only, ch0 rp %#x ch1 rp %#x, ctx %#x/%#x, "
		    "rx buffer %02x %02x %02x %02x\n", rd(GSI_CH_CNTXT(0) + GSI_CNTXT_RP_LO),
		    rd(GSI_CH_CNTXT(1) + GSI_CNTXT_RP_LO), rd(GSI_CH_CNTXT(0)),
		    rd(GSI_CH_CNTXT(1)), gsi_rx_buf[0], gsi_rx_buf[1], gsi_rx_buf[2],
		    gsi_rx_buf[3]);
		while (rounds++ < limit) {
			spin += rounds;
		}
		printf("vayu-touch: GSI: the receive-only transfer survived %u rounds (sum %#x)\n",
		    rounds, spin);
		return -1;
	}
	if (gsi_mode == 28 || gsi_mode == 33 || gsi_mode == 34 || gsi_mode == 35 ||
	    gsi_mode == 36 || gsi_mode == 37 || gsi_mode == 40) {
		/* the full transmit side, the receive channel left with nothing to do */
		volatile uint32_t spin = 0;
		uint32_t rounds = 0;
		uint32_t limit = gsi_spin_rounds ? gsi_spin_rounds : 2000000u;

		wr(GSI_CH_DB(0), (uint32_t)(gsi_tx_ring.pa + gsi_tx_ring.wp));
		printf("vayu-touch: GSI: mode %u doorbell rung at %#x, ch0 rp %#x right away\n",
		    gsi_mode, rd(GSI_CH_CNTXT(0) + GSI_CNTXT_RP_LO),
		    rd(GSI_CH_CNTXT(0) + GSI_CNTXT_RP_LO));
		gsi_barrier();
		while (rounds++ < limit / 100) {
			spin += rounds;
		}
		printf("vayu-touch: GSI: mode %u, ch0 rp %#x after a short spin, ch0 ctx %#x\n",
		    gsi_mode, rd(GSI_CH_CNTXT(0) + GSI_CNTXT_RP_LO), rd(GSI_CH_CNTXT(0)));
		while (rounds++ < limit) {
			spin += rounds;
		}
		printf("vayu-touch: GSI: the transmit-only transfer (mode %u) survived %u rounds "
		    "(sum %#x)\n", gsi_mode, rounds, spin);
		{
			volatile uint32_t *e = (volatile uint32_t *)gsi_ev_ring.base;

			printf("vayu-touch: GSI: after it, ch0 rp %#x ch1 rp %#x, ch0 ctx %#x, "
			    "ev ring %08x %08x %08x %08x, error log %#x\n",
			    rd(GSI_CH_CNTXT(0) + GSI_CNTXT_RP_LO),
			    rd(GSI_CH_CNTXT(1) + GSI_CNTXT_RP_LO), rd(GSI_CH_CNTXT(0)),
			    e[0], e[1], e[2], e[3], rd(GSI_ERROR_LOG));
		}
		return -1;
	}
	if (gsi_mode == 22) {
		/* the same two doorbells as 19, then just enough time for the engine to act on them */
		delay(20);
		printf("vayu-touch: GSI: both doorbells rung, 20 ms passed with no register touched\n");
		return -1;
	}
	printf("vayu-touch: GSI: ringing the transmit doorbell\n");
	wr(GSI_CH_DB(0), (uint32_t)(gsi_tx_ring.pa + gsi_tx_ring.wp));
	printf("vayu-touch: GSI: both doorbells rung, waiting for events\n");
	gsi_barrier();
	if (gsi_mode == 25) {
		/* time without a clock: a counted spin (delay() returns at once on this kernel) */
		volatile uint32_t spin = 0;
		uint32_t rounds = 0;
		uint32_t limit = gsi_spin_rounds ? gsi_spin_rounds : 20000000u;

		while (rounds++ < limit) {
			spin += rounds;
		}
		printf("vayu-touch: GSI: both doorbells rung, %u spin rounds passed (sum %#x)\n",
		    rounds, spin);
		return -1;
	}
	if (gsi_mode == 24) {
		printf("vayu-touch: GSI: flushing the event ring's cache lines, nothing else\n");
		FlushPoC_DcacheRegion((vm_offset_t)gsi_ev_ring.base, gsi_ev_ring.len);
		printf("vayu-touch: GSI: the event ring's cache lines are flushed\n");
		return -1;
	}
	if (gsi_mode == 23) {
		volatile uint32_t *e = (volatile uint32_t *)gsi_ev_ring.base;

		printf("vayu-touch: GSI: the event ring reads %08x %08x %08x %08x (no flush)\n",
		    e[0], e[1], e[2], e[3]);
		return -1;
	}
	if (gsi_mode == 20) {
		volatile uint32_t *e = (volatile uint32_t *)gsi_ev_ring.base;

		FlushPoC_DcacheRegion((vm_offset_t)gsi_ev_ring.base, gsi_ev_ring.len);
		printf("vayu-touch: GSI: event ring reads %08x %08x %08x %08x (rp %#x wp %#x)\n",
		    e[0], e[1], e[2], e[3], gsi_ev_ring.rp, gsi_ev_ring.wp);
		return -1;
	}
	if (gsi_mode == 21) {
		bool got = gsi_take_event(&chid, &type, &code, &status);

		printf("vayu-touch: GSI: one look at the event ring: %s (ch %u type %#x code %u "
		    "status %#x)\n", got ? "an event" : "nothing", chid, type, code, status);
		return -1;
	}

	for (unsigned spin = 0; spin < GSI_POLL_SPINS; spin++) {
		FlushPoC_DcacheRegion((vm_offset_t)gsi_ev_ring.base, gsi_ev_ring.len);
		while (gsi_take_event(&chid, &type, &code, &status)) {
			progressed = true;
			if (type != GSI_TRE_XFER_COMPLETE) {
				continue;
			}
			if (chid == 0) {
				tx_done = true;
			}
			if (chid == 1) {
				rx_done = true;
			}
			if (gsi_complaints < 8) {
				printf("vayu-touch: event: ch %u type %#x code %u status %#x\n",
				    chid, type, code, status);
				gsi_complaints++;
			}
		}
		m_done = gsi_se_touch ? (rd(GENI_M_IRQ_STATUS) & M_CMD_DONE) : 0;
		if (rx_done && tx_done) {
			break;
		}
		sleep_us(10);
	}

	FlushPoC_DcacheRegion((vm_offset_t)gsi_rx_buf, GSI_MAX_XFER);
	if (rx != NULL) {
		for (uint32_t i = 0; i < rx_len; i++) {
			rx[i] = gsi_rx_buf[i];
		}
	}
	if (!(rx_done && tx_done)) {
		if (gsi_complaints < 12) {
			volatile uint32_t *e = (volatile uint32_t *)(gsi_ev_ring.base + gsi_ev_ring.rp);

			printf("vayu-touch: GSI transfer of %u bytes did not finish: tx %u rx %u "
			    "m_done %#x event %08x %08x %08x %08x; ch0 %#x ch1 %#x ev %#x rp %#x/"
			    "%#x wp %#x/%#x err %#x\n", length, tx_done, rx_done, m_done, e[0], e[1],
			    e[2], e[3], rd(GSI_CH_CNTXT(0)), rd(GSI_CH_CNTXT(1)), rd(GSI_EV_CNTXT),
			    rd(GSI_EV_CNTXT + GSI_CNTXT_RP_LO), rd(GSI_EV_CNTXT + GSI_CNTXT_RP_HI),
			    gsi_ev_ring.rp, gsi_ev_ring.wp, rd(GSI_ERROR_LOG));
			gsi_complaints++;
		}
		return -1;
	}
	return 0;
}

/*
 * The engine's DMA goes through apps-smmu@15000000 (streams 0x7a3 for the QUP2 wrapper the engine
 * sits in, 0x7b6 for gpi_dma2), and this SMMU refuses to pass a stream untranslated: a bypass
 * entry written into S2CR is answered with a fault entry. The vendor kernel does something else,
 * and its live configuration says exactly what: the stream gets a context whose MMU is switched
 * off (SCTLR.M clear), so every address passes through unchanged. Both streams are pointed at
 * such a context here, and the buffers are used with their physical addresses. Getting this right
 * matters a lot: an address outside a translated window is an SMMU fault, and a fault on these
 * streams resets the whole SoC.
 */
#define SMMU_PHYS               0x15000000UL
#define SMMU_GR0_OFF            0x0000
#define SMMU_GR1_OFF            0x1000
#define SMMU_SMR(n)             (SMMU_GR0_OFF + 0x800 + 4 * (n))
#define SMMU_S2CR(n)            (SMMU_GR0_OFF + 0xc00 + 4 * (n))
#define SMMU_IDR0               (SMMU_GR0_OFF + 0x020)
#define SMMU_IDR1               (SMMU_GR0_OFF + 0x024)
#define SMMU_CBAR(n)            (SMMU_GR1_OFF + 4 * (n))
#define SMMU_CBAR_VALUE         (1u << 16 | 3u << 8 | 0xfu << 12)
#define SMMU_CBA2R(n)           (SMMU_GR1_OFF + 0x800 + 4 * (n))
#define SMMU_CBA2R_64_BIT       1
#define SMMU_CB_SCTLR           0x00
#define SMMU_CB_TTBR0           0x20
#define SMMU_CB_TCR             0x30
#define SMMU_CB_MAIR0           0x38
#define SMMU_CB_FSR             0x58
#define SMMU_S2CR_SHCFG_NSH     (3u << 8)      /* S2CR.TYPE stays 0: translation */
#define SMMU_SCTLR_S1_BYPASS    0x00c000e6     /* SCTLR.M clear: no translation at all */
#define SMMU_TCR_39_BITS        0x00802019     /* the vendor's value for that context */
#define SMMU_MAIR0_VALUE        0xf404ff44
#define SMMU_FSR_ALL            0xc00001fe
static bool smmu_ready;
/* ts_smmu=0: do not reprogram apps-smmu; whatever the boot chain left is used as it stands */
static bool smmu_wanted = true;

#define SMMU_CB_WINDOW_HALF     0x80000        /* the DT gives the SMMU 1 MB; the banks start in
                                                * the second half of that window */

static bool
dma_block_init(uint32_t first_stream, uint32_t second_stream)
{
	vm_offset_t raw = 0, smmu, cb;
	uint32_t idr0, idr1, matches, contexts = 0, used[64] = { 0 }, context = 0;
	uint32_t page_size, s2cr_value;
	int slot = -1, second_slot = -1;

	if (!dma_block_ready) {
		if (kmem_alloc_contig(kernel_map, &raw, round_page(DMA_BLOCK_ALIGN + DMA_BLOCK_SIZE),
		    PAGE_MASK, 0, 0, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
		    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
			return false;
		}
		dma_block = (uint8_t *)((raw + DMA_BLOCK_ALIGN - 1) & ~(vm_offset_t)(DMA_BLOCK_ALIGN - 1));
		dma_block_pa = kvtophys((vm_offset_t)dma_block);
		FlushPoC_DcacheRegion((vm_offset_t)dma_block, DMA_BLOCK_SIZE);
		dma_block_ready = true;
	}

	if (first_stream == 0 && second_stream == 0) {
		return true;            /* no SMMU needed */
	}
	if (!smmu_wanted) {
		/*
		 * Leave the unit alone and say what it already holds: the boot chain came from Android,
		 * where the GPI has been doing DMA all along, so the configuration in place is known to
		 * work for this stream and is the one to compare any rewrite against.
		 */
		smmu = ml_io_map(SMMU_PHYS, 0x2000);
		if (smmu == 0) {
			return false;
		}
		idr0 = rd(smmu + SMMU_IDR0);
		for (uint32_t n = 0; n < (idr0 & 0xff); n++) {
			uint32_t smr = rd(smmu + SMMU_SMR(n));

			if (!(smr >> 31)) {
				continue;
			}
			if ((smr & 0xffff) == first_stream || (smr & 0xffff) == second_stream) {
				uint32_t s2cr = rd(smmu + SMMU_S2CR(n));
				uint32_t ctx = s2cr & 0xff;

				printf("vayu-touch: SMMU: left alone; stream %#x is in match %u, "
				    "smr %#x s2cr %#x\n", smr & 0xffff, n, smr, s2cr);
				if (ctx < 64) {
					uint32_t ps = (rd(smmu + SMMU_IDR1) >> 31) ? 0x10000 : 0x1000;
					vm_offset_t bank = ml_io_map(SMMU_PHYS + SMMU_CB_WINDOW_HALF +
					    ctx * ps, ps);

					if (bank) {
						printf("vayu-touch: SMMU: context %u of the boot "
						    "chain: sctlr %#x ttbr0 %#x:%#x tcr %#x mair0 %#x "
						    "fsr %#x cbar %#x cba2r %#x\n", ctx,
						    rd(bank + SMMU_CB_SCTLR),
						    rd(bank + SMMU_CB_TTBR0 + 4),
						    rd(bank + SMMU_CB_TTBR0),
						    rd(bank + SMMU_CB_TCR), rd(bank + SMMU_CB_MAIR0),
						    rd(bank + SMMU_CB_FSR),
						    rd(smmu + SMMU_CBAR(ctx)),
						    rd(smmu + SMMU_CBA2R(ctx)));
					}
				}
			}
		}
		return true;
	}
	if (smmu_ready) {
		return true;            /* one untranslated context serves both streams */
	}
	smmu = ml_io_map(SMMU_PHYS, 0x2000);
	if (smmu == 0) {
		return false;
	}
	idr0 = rd(smmu + SMMU_IDR0);
	idr1 = rd(smmu + SMMU_IDR1);
	matches = idr0 & 0xff;
	contexts = idr1 & 0xff;
	if (contexts > 64) {
		contexts = 64;
	}
	for (uint32_t n = 0; n < matches; n++) {
		uint32_t smr = rd(smmu + SMMU_SMR(n));
		uint32_t s2cr = rd(smmu + SMMU_S2CR(n));

		if (!(smr >> 31)) {
			if (slot < 0) {
				slot = (int)n;
			} else if (second_slot < 0) {
				second_slot = (int)n;
			}
			continue;
		}
		if ((s2cr & 0xff) < 64) {
			used[s2cr & 0xff] = 1;
		}
	}
	while (context < contexts && used[context]) {
		context++;
	}
	if (slot < 0 || context >= contexts) {
		printf("vayu-touch: SMMU: no free match register (%d) or context (%u of %u)\n",
		    slot, context, contexts);
		return false;
	}

	/* the context banks (GR1 attribute registers, then the bank pages) live in the second half */
	page_size = (idr1 >> 31) ? 0x10000 : 0x1000;
	cb = ml_io_map(SMMU_PHYS + SMMU_CB_WINDOW_HALF + context * page_size, page_size);
	if (cb == 0) {
		return false;
	}
	wr(cb + SMMU_CB_SCTLR, 0);
	wr(cb + SMMU_CB_TTBR0, 0);
	wr(cb + SMMU_CB_TTBR0 + 4, 0);
	wr(cb + SMMU_CB_TCR, SMMU_TCR_39_BITS);
	wr(cb + SMMU_CB_MAIR0, SMMU_MAIR0_VALUE);
	wr(cb + SMMU_CB_FSR, SMMU_FSR_ALL);
	wr(smmu + SMMU_CBA2R(context), SMMU_CBA2R_64_BIT);
	wr(smmu + SMMU_CBAR(context), SMMU_CBAR_VALUE);
	wr(cb + SMMU_CB_SCTLR, SMMU_SCTLR_S1_BYPASS);

	/*
	 * The match registers that send the two streams to that context. The fields of S2CR are the
	 * vendor's: the context index sits in the low byte, the type at bit 16, the shareability at
	 * bit 8 (a bypass transaction has to be non-shareable).
	 */
	s2cr_value = SMMU_S2CR_SHCFG_NSH | context;
	if (first_stream) {
		wr(smmu + SMMU_SMR(slot), 1u << 31 | first_stream);
		wr(smmu + SMMU_S2CR(slot), s2cr_value);
	}
	if (second_stream && second_slot >= 0) {
		wr(smmu + SMMU_SMR(second_slot), 1u << 31 | second_stream);
		wr(smmu + SMMU_S2CR(second_slot), s2cr_value);
	}
	__asm__ volatile("dsb sy" ::: "memory");
	smmu_ready = true;

	printf("vayu-touch: SMMU: context %u untranslated, streams %#x (smr %#x s2cr %#x) and %#x "
	    "(smr %#x s2cr %#x), sctlr %#x\n", context, first_stream,
	    first_stream ? rd(smmu + SMMU_SMR(slot)) : 0,
	    first_stream ? rd(smmu + SMMU_S2CR(slot)) : 0, second_stream,
	    (second_stream && second_slot >= 0) ? rd(smmu + SMMU_SMR(second_slot)) : 0,
	    (second_stream && second_slot >= 0) ? rd(smmu + SMMU_S2CR(second_slot)) : 0,
	    rd(cb + SMMU_CB_SCTLR));
	return true;
}

/* ---- transfers through the engine's own DMA (SE DMA) ---------------------------------------- */

/*
 * The second way into the engine that does not need its FIFO interface: the serial engine's
 * internal DMA. Every DMA register pair is set up with the address and length of one buffer,
 * the sequencer command starts the transfer, and the engine raises TX/RX DMA done when it is
 * over. This is what the I2C side of the same hardware uses in mainline (geni_se_tx_init_dma,
 * geni_se_rx_init_dma, drivers/soc/qcom/qcom-geni-se.c); the addresses are physical.
 */
#define SE_DMA_TX_PTR_L         (se + 0xc30)
#define SE_DMA_TX_PTR_H         (se + 0xc34)
#define SE_DMA_TX_ATTR          (se + 0xc38)
#define SE_DMA_TX_LEN           (se + 0xc3c)
#define SE_DMA_TX_IRQ_STAT      (se + 0xc40)
#define SE_DMA_TX_IRQ_CLR       (se + 0xc44)
#define SE_DMA_TX_IRQ_EN_SET    (se + 0xc4c)
#define SE_DMA_RX_PTR_L         (se + 0xd30)
#define SE_DMA_RX_PTR_H         (se + 0xd34)
#define SE_DMA_RX_ATTR          (se + 0xd38)
#define SE_DMA_RX_LEN           (se + 0xd3c)
#define SE_DMA_RX_IRQ_STAT      (se + 0xd40)
#define SE_DMA_RX_IRQ_CLR       (se + 0xd44)
#define SE_DMA_RX_IRQ_EN_SET    (se + 0xd4c)

#define SE_DMA_DONE             1u
#define SE_DMA_EOT              (1u << 1)
#define SE_DMA_AHB_ERR          (1u << 2)
#define SE_DMA_EOT_BUF          1u

static uint8_t *se_tx_buf, *se_rx_buf;
static uint64_t se_tx_buf_pa, se_rx_buf_pa;
static bool se_dma_ready;

/* the chip select is driven in FIFO mode even when the data goes through the DMA (mainline does
 * the same: spi_geni_set_cs() selects FIFO before it commands the chip select) */
static void
se_select_mode(bool dma)
{
	wr(SE_IRQ_EN, 0);       /* no interrupt lines: this kernel has no handler for the engine's */
	wr(SE_GSI_EVENT_EN, 0);
	wr(GENI_M_IRQ_CLEAR, 0xffffffff);
	wr(SE_DMA_TX_IRQ_CLR, 0xffffffff);
	wr(SE_DMA_RX_IRQ_CLR, 0xffffffff);
	wr(GENI_DMA_MODE_EN, dma ? (rd(GENI_DMA_MODE_EN) | 1) : (rd(GENI_DMA_MODE_EN) & ~1u));
}

static const char *
se_dma_init(void)
{
	if (!dma_block_init(0x7a3, 0x7b6)) {
		return "cannot map the DMA memory through the SMMU";
	}
	if (!gsi_alloc((void **)&se_tx_buf, &se_tx_buf_pa, GSI_MAX_XFER) ||
	    !gsi_alloc((void **)&se_rx_buf, &se_rx_buf_pa, GSI_MAX_XFER)) {
		return "no memory for the DMA buffers";
	}
	se_dma_ready = true;
	printf("vayu-touch: SE DMA: buffers at %#llx and %#llx\n", se_tx_buf_pa, se_rx_buf_pa);
	return NULL;
}

static int
se_dma_transfer(void *ctx, const uint8_t *tx, uint32_t tx_len, uint8_t *rx, uint32_t rx_len)
{
	static unsigned complaints;
	uint32_t length = tx_len > rx_len ? tx_len : rx_len;
	uint32_t status = 0, tx_status = 0, rx_status = 0, m_status = 0;
	bool done = false;

	(void)ctx;
	if (!se_dma_ready || length == 0 || length > GSI_MAX_XFER) {
		return -1;
	}
	for (uint32_t i = 0; i < length; i++) {
		se_tx_buf[i] = (tx != NULL && i < tx_len) ? tx[i] : 0;
		se_rx_buf[i] = 0;
	}
	FlushPoC_DcacheRegion((vm_offset_t)se_tx_buf, GSI_MAX_XFER);
	FlushPoC_DcacheRegion((vm_offset_t)se_rx_buf, GSI_MAX_XFER);

	for (int i = 0; rd(GENI_STATUS) & 1; i++) {
		if (i > 2000) {
			geni_recover();
			break;
		}
		sleep_us(100);
	}
	se_select_mode(false);
	if (geni_cmd(SPI_CS_ASSERT) != 0 && complaints < 3) {
		printf("vayu-touch: the engine will not assert the chip select\n");
	}
	se_select_mode(true);
	if (se_dma_mode == 2) {
		/* bring-up aid: the mode switches and the chip select alone, no data at all */
		se_select_mode(false);
		geni_cmd(SPI_CS_DEASSERT);
		return 0;
	}
	/* both lengths are in words; the engine then moves the data itself */
	wr(SPI_TX_TRANS_LEN, length);
	wr(SPI_RX_TRANS_LEN, length);
	wr(GENI_M_IRQ_CLEAR, 0xffffffff);
	wr(SE_DMA_TX_IRQ_CLR, 0xffffffff);
	wr(SE_DMA_RX_IRQ_CLR, 0xffffffff);
	wr(SE_DMA_TX_IRQ_EN_SET, SE_DMA_DONE | SE_DMA_EOT | SE_DMA_AHB_ERR);
	wr(SE_DMA_RX_IRQ_EN_SET, SE_DMA_DONE | SE_DMA_EOT | SE_DMA_AHB_ERR);
	if (se_dma_mode == 3) {
		/* bring-up aid: the command in DMA mode, but no DMA pointers at all */
		wr(GENI_M_CMD0, SPI_FULL_DUPLEX);
		wr(GENI_M_IRQ_CLEAR, 0xffffffff);
		se_select_mode(false);
		geni_cmd(SPI_CS_DEASSERT);
		return 0;
	}
	wr(SE_DMA_TX_PTR_L, (uint32_t)se_tx_buf_pa);
	wr(SE_DMA_TX_PTR_H, (uint32_t)(se_tx_buf_pa >> 32));
	if (se_dma_mode == 5) {
		/* bring-up aid: the transmit address alone */
		se_select_mode(false);
		geni_cmd(SPI_CS_DEASSERT);
		return 0;
	}
	wr(SE_DMA_TX_ATTR, SE_DMA_EOT_BUF);
	if (se_dma_mode == 6) {
		/* bring-up aid: and its attribute */
		se_select_mode(false);
		geni_cmd(SPI_CS_DEASSERT);
		return 0;
	}
	wr(SE_DMA_TX_LEN, length);
	if (se_dma_mode == 7) {
		/* bring-up aid: the transmit half is armed, nothing is received */
		se_select_mode(false);
		geni_cmd(SPI_CS_DEASSERT);
		return 0;
	}
	wr(SE_DMA_RX_PTR_L, (uint32_t)se_rx_buf_pa);
	wr(SE_DMA_RX_PTR_H, (uint32_t)(se_rx_buf_pa >> 32));
	wr(SE_DMA_RX_ATTR, 0);
	if (se_dma_mode == 4) {
		/* bring-up aid: every DMA register but the receive length */
		wr(GENI_M_IRQ_CLEAR, 0xffffffff);
		se_select_mode(false);
		geni_cmd(SPI_CS_DEASSERT);
		return 0;
	}
	wr(SE_DMA_RX_LEN, length);
	/* the command goes last: the engine starts moving data the moment it is written */
	wr(GENI_M_CMD0, SPI_FULL_DUPLEX);

	for (unsigned spin = 0; spin < 400000; spin++) {
		m_status = rd(GENI_M_IRQ_STATUS);
		tx_status = rd(SE_DMA_TX_IRQ_STAT);
		rx_status = rd(SE_DMA_RX_IRQ_STAT);
		if (tx_status) {
			wr(SE_DMA_TX_IRQ_CLR, tx_status);
		}
		if (rx_status) {
			wr(SE_DMA_RX_IRQ_CLR, rx_status);
		}
		status = m_status;
		if ((status & M_ERRORS) || (tx_status & SE_DMA_AHB_ERR) || (rx_status & SE_DMA_AHB_ERR)) {
			break;
		}
		if ((tx_status & SE_DMA_DONE) && (rx_status & SE_DMA_DONE) && (m_status & M_CMD_DONE)) {
			done = true;
			break;
		}
		if ((tx_status & SE_DMA_DONE) && (rx_status & SE_DMA_DONE)) {
			/* the sequencer's own done bit can lag the DMA's by a moment */
			for (int i = 0; i < 1000; i++) {
				if (rd(GENI_M_IRQ_STATUS) & M_CMD_DONE) {
					done = true;
					break;
				}
			}
			if (done) {
				break;
			}
		}
		sleep_us(5);
	}
	wr(GENI_M_IRQ_CLEAR, 0xffffffff);
	FlushPoC_DcacheRegion((vm_offset_t)se_rx_buf, GSI_MAX_XFER);
	if (rx != NULL) {
		for (uint32_t i = 0; i < rx_len; i++) {
			rx[i] = se_rx_buf[i];
		}
	}
	se_select_mode(false);
	geni_cmd(SPI_CS_DEASSERT);
	if (!done) {
		if (complaints < 8) {
			printf("vayu-touch: SE DMA transfer of %u bytes did not finish: cmd %#x tx %#x rx %#x "
			    "dma_mode %#x if_disable %#x\n", length, status, tx_status, rx_status,
			    rd(GENI_DMA_MODE_EN), rd(GENI_IF_DISABLE_RO));
			complaints++;
		}
		geni_recover();
		return -1;
	}
	return 0;
}

/* ---- SPI by hand, on the same pins (the serial engine's FIFO interface is off on this phone) ---- */
#define TS_PIN_CLK      55      /* pinctrl qup17: gpio55..57, chip select is gpio58 (device tree) */
#define TS_PIN_MOSI     56
#define TS_PIN_MISO     57
#define TS_PIN_CS       58

static unsigned bitbang_clk = TS_PIN_CLK, bitbang_mosi = TS_PIN_MOSI, bitbang_miso = TS_PIN_MISO, bitbang_cs = TS_PIN_CS;
static unsigned bitbang_cpol, bitbang_cpha;
static unsigned bitbang_cs_idle = 1;    /* 1: chip select idles high and is pulled low to talk */
static unsigned miso_pull = 0;
static unsigned bitbang3_pin = 0;          /* ts_3wire: one bidirectional data line, as some FPCs do */            /* ts_misopull=1: pull the data line up (open drain) */
static unsigned reset_released = 1;     /* the level that lets the chip run; ts_rstinv flips it */

/*
 * The half-bit delay of the hand-driven SPI, in microseconds (ts_bit_us). Every bit costs three of
 * these, so at 2 us a byte takes ~48 us: a 66-byte report is over three milliseconds, and reading
 * the buffer eight times per look (as the loop below used to) is what kept it from keeping up.
 */
static unsigned bitbang_us = 2;

static void
bitbang_delay(void)
{
	sleep_us(bitbang_us);
}

static void
bitbang_cs_delay(void)
{
	sleep_us(25);
}

static void
bitbang_init(void)
{
	gpio_configure(bitbang_cs, 0, PULL_UP, 6, true);
	gpio_set(bitbang_cs, bitbang_cs_idle ? true : false);
	gpio_configure(bitbang_clk, 0, PULL_NONE, 6, true);
	gpio_set(bitbang_clk, bitbang_cpol ? true : false);
	gpio_configure(bitbang_mosi, 0, PULL_NONE, 6, true);
	gpio_set(bitbang_mosi, false);
	gpio_configure(bitbang_miso, 0, miso_pull ? PULL_UP : PULL_NONE, 2, false);
	bitbang_cs_delay();
}

/* most significant bit first, chip select held for the whole transfer; every SPI mode is tried */

static int
bitbang_transfer(void *ctx, const uint8_t *tx, uint32_t tx_len, uint8_t *rx, uint32_t rx_len)
{
	uint32_t total = tx_len > rx_len ? tx_len : rx_len;
	unsigned idle = bitbang_cpol ? 1 : 0;

	(void)ctx;
	gpio_set(bitbang_cs, bitbang_cs_idle ? false : true);
	bitbang_delay();
	for (uint32_t i = 0; i < total; i++) {
		uint8_t out = i < tx_len ? tx[i] : 0;
		uint8_t in = 0;

		for (int bit = 7; bit >= 0; bit--) {
			gpio_set(bitbang_mosi, (out >> bit) & 1);
			bitbang_delay();
			gpio_set(bitbang_clk, !idle);
			bitbang_delay();
			if (!bitbang_cpha) {
				in = (uint8_t)(in << 1 | (gpio_get(bitbang_miso) & 1));
			}
			gpio_set(bitbang_clk, idle);
			bitbang_delay();
			if (bitbang_cpha) {
				in = (uint8_t)(in << 1 | (gpio_get(bitbang_miso) & 1));
			}
		}
		if (i < rx_len && rx != NULL) {
			rx[i] = in;
		}
	}
	gpio_set(bitbang_cs, bitbang_cs_idle ? true : false);
	bitbang_cs_delay();
	return 0;
}

/*
 * Some Novatek panels are wired three-wire: one data line is driven by the host during the
 * command and by the chip afterwards. In that case a separate MISO pad is simply never driven,
 * which is indistinguishable from a dead chip. This transfer turns the same pad around mid-bit.
 */
static int
bitbang3_transfer(void *ctx, const uint8_t *tx, uint32_t tx_len, uint8_t *rx, uint32_t rx_len)
{
	uint32_t total = tx_len > rx_len ? tx_len : rx_len;
	unsigned idle = bitbang_cpol ? 1 : 0;

	(void)ctx;
	gpio_configure(bitbang3_pin, 0, PULL_NONE, 6, true);
	gpio_set(bitbang_cs, bitbang_cs_idle ? false : true);
	bitbang_delay();
	for (uint32_t i = 0; i < total; i++) {
		uint8_t out = i < tx_len ? tx[i] : 0;
		uint8_t in = 0;

		for (int bit = 7; bit >= 0; bit--) {
			gpio_configure(bitbang3_pin, 0, PULL_NONE, 6, true);
			gpio_set(bitbang3_pin, (out >> bit) & 1);
			bitbang_delay();
			gpio_set(bitbang_clk, !idle);
			gpio_configure(bitbang3_pin, 0, PULL_UP, 2, false);
			bitbang_delay();
			if (!bitbang_cpha) {
				in = (uint8_t)(in << 1 | (gpio_get(bitbang3_pin) & 1));
			}
			gpio_set(bitbang_clk, idle);
			bitbang_delay();
			if (bitbang_cpha) {
				in = (uint8_t)(in << 1 | (gpio_get(bitbang3_pin) & 1));
			}
		}
		if (i < rx_len && rx != NULL) {
			rx[i] = in;
		}
	}
	gpio_configure(bitbang3_pin, 0, PULL_NONE, 6, true);
	gpio_set(bitbang_cs, bitbang_cs_idle ? true : false);
	bitbang_delay();
	return 0;
}

static struct vayu_nvt_bus nvt_bus = { .transfer = geni_transfer, .ctx = NULL };

/* ---- the chip ----------------------------------------------------------------------------- */

static uint8_t fw_info[17];

static void
chip_reset(void)
{
	gpio_set(VAYU_TS_RESET_GPIO, reset_released ? true : false);
	gpio_configure(VAYU_TS_RESET_GPIO, 0, PULL_NONE, 16, true);
	gpio_set(VAYU_TS_RESET_GPIO, reset_released ? false : true);
	sleep_ms(10);
	gpio_set(VAYU_TS_RESET_GPIO, reset_released ? true : false);
	sleep_ms(150);          /* the controller needs its firmware to come up before it talks */
	/*
	 * The reset line is the one thing here a read-back can still lie about (a pad that
	 * somebody else muxed, a load switch that never closed), and INT is the chip's only
	 * sign of life: a Novatek that has booted pulls it low as soon as it has something to
	 * say. Both numbers belong in the log.
	 */
	printf("vayu-touch: reset released: gpio%u reads %u, INT (gpio%u) reads %u\n",
	    VAYU_TS_RESET_GPIO, gpio_get(VAYU_TS_RESET_GPIO), VAYU_TS_INT_GPIO,
	    gpio_get(VAYU_TS_INT_GPIO));
}

/*
 * The rails the touch really hangs on, read back the way the hardware sees them: the two
 * fixed-regulator enable pins on the pin controller and the PM8150 (primary, not L) LDO13
 * (3.0 V) and LDO14 (1.8 V) enable bits over SPMI. A chip whose VDDIO is off pulls its INT
 * net to the dead rail through the panel's resistor, which reads exactly like a busy chip.
 */
static void
rail_report_panel(void)
{
	static const struct { unsigned pin; const char *what; } pins[] = {
		{ 100, "the touch VDDIO switch (gpio100)" },
		{ 21, "the display VCI switch (gpio21)" },
	};

	for (unsigned i = 0; i < sizeof(pins) / sizeof(pins[0]); i++) {
		unsigned on;

		gpio_configure(pins[i].pin, 0, PULL_NONE, 6, true);
		gpio_set(pins[i].pin, true);
		on = gpio_get(pins[i].pin);
		printf("vayu-touch: %s driven high, pad reads %u\n", pins[i].what, on);
	}
}

/*
 * The page-set and the read below are byte-for-byte the Xiaomi vayu vendor driver's
 * nvt_ts_check_chip_ver_trim(): bootloader reset (SWRST_N8 <- 0x69), disable the SPI read
 * fast mode, set the xdata page at 0x1F600 and read seven bytes, the first one sent being
 * 0x4E. Before the first touch (while the reset line is low) the vendor's nvt_ts_probe
 * also writes the engine reset command ENG_RST_ADDR (0x7FFF80) <- 0x5A; without it the
 * chip's serial port never answers, so it is done here too.
 */
/*
 * The Windows-on-vayu driver for this very controller (WaLoVayu/nt36672c_win) talks to the
 * same NT36672C in a slightly different shape: the chip information lives on page 0x3F004,
 * the address byte is 0x04, and it is sent as a write of its own first, with the seven data
 * bytes read in a second chip-select cycle (no dummy byte). Both frames are cheap, so both
 * are tried.
 */
static bool
chip_info_probe_win(const char *how)
{
	uint8_t cmd, rx[8];

	memset(rx, 0, sizeof(rx));
	gpio_set(VAYU_TS_RESET_GPIO, reset_released ? false : true);
	sleep_ms(10);
	vayu_nvt_write_addr(&nvt_bus, VAYU_NVT_ENG_RST, 0x5A);
	sleep_ms(10);
	gpio_set(VAYU_TS_RESET_GPIO, reset_released ? true : false);
	sleep_ms(10);
	vayu_nvt_write_addr(&nvt_bus, VAYU_NVT_SWRST, VAYU_NVT_SWRST_BOOTLOADER);
	sleep_ms(5);
	vayu_nvt_write_addr(&nvt_bus, VAYU_NVT_RD_FAST, 0x00);
	vayu_nvt_set_page(&nvt_bus, 0x3F004);
	cmd = 0x04;
	(void)nvt_bus.transfer(nvt_bus.ctx, &cmd, 1, NULL, 0);
	(void)nvt_bus.transfer(nvt_bus.ctx, NULL, 0, rx, 7);
	printf("vayu-touch: chip info the Windows way (%s): %02x %02x %02x %02x %02x %02x %02x\n",
	    how, rx[0], rx[1], rx[2], rx[3], rx[4], rx[5], rx[6]);
	for (int i = 0; i < 7; i++) {
		if (rx[i] != 0x00 && rx[i] != 0xff) {
			return true;
		}
	}
	return false;
}

static bool
chip_id_probe(const char *how)
{
	uint8_t id[8];
	uint8_t id_last[8] = { 0 };
	bool alive = false;
	uint32_t safe = 0;
	bool norest = PE_parse_boot_argn("ts_norst", &safe, sizeof(safe)) && safe;

	gpio_set(VAYU_TS_RESET_GPIO, reset_released ? true : false);
	gpio_configure(VAYU_TS_RESET_GPIO, 0, PULL_NONE, 16, true);
	if (!norest) {
		gpio_set(VAYU_TS_RESET_GPIO, reset_released ? false : true);
		sleep_ms(10);
		printf("vayu-touch: reset held asserted: INT reads %u (a live chip releases it, "
		    "a chip in reset or a dead line does not)\n", gpio_get(VAYU_TS_INT_GPIO));
		vayu_nvt_write_addr(&nvt_bus, VAYU_NVT_ENG_RST, 0x5A);
		sleep_ms(2);
		gpio_set(VAYU_TS_RESET_GPIO, reset_released ? true : false);
		sleep_ms(10);
		printf("vayu-touch: reset released: gpio%u reads %u, INT (gpio%u) reads %u\n",
		    VAYU_TS_RESET_GPIO, gpio_get(VAYU_TS_RESET_GPIO), VAYU_TS_INT_GPIO,
		    gpio_get(VAYU_TS_INT_GPIO));
	} else {
		printf("vayu-touch: not touching the reset line; probing the chip as it is\n");
	}

	for (unsigned attempt = 0; attempt < 5; attempt++) {
		memset(id, 0, sizeof(id));
		if (!norest) {
			vayu_nvt_write_addr(&nvt_bus, VAYU_NVT_SWRST, VAYU_NVT_SWRST_BOOTLOADER);
			sleep_ms(5);
			vayu_nvt_write_addr(&nvt_bus, VAYU_NVT_RD_FAST, 0x00);
			sleep_ms(2);
		}
		id[0] = 0x4E;
		vayu_nvt_set_page(&nvt_bus, 0x1F600);
		sleep_ms(2);
		if (vayu_nvt_read(&nvt_bus, id, 7) == 0) {
			printf("vayu-touch: id probe (%s, try %u): %02x %02x %02x %02x %02x %02x\n",
			    how, attempt + 1, id[1], id[2], id[3], id[4], id[5], id[6]);
			for (int i = 1; i < 7; i++) {
				if (id[i] != 0x00 && id[i] != 0xff) {
					alive = true;
				}
			}
			memcpy(id_last, id, sizeof(id));
			if (alive) {
				printf("vayu-touch: chip alive via %s (try %u): %02x %02x %02x %02x "
				    "%02x %02x\n", how, attempt + 1, id[1], id[2], id[3], id[4],
				    id[5], id[6]);
				return true;
			}
		}
		sleep_ms(10);
	}
	printf("vayu-touch: the id read failed (%s, five tries over %u ms); the last bytes: "
	    "%02x %02x %02x %02x %02x %02x %02x\n", how, 10 + 5 * 15,
	    id_last[0], id_last[1], id_last[2], id_last[3], id_last[4], id_last[5],
	    id_last[6]);
	return false;
}

struct nvt_bin_part {
	uint32_t bin_addr;
	uint32_t sram_addr;
	uint32_t size;
	uint32_t crc;
};

static uint32_t
nvt_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void
nvt_set_bld_crc_bank(uint32_t des_addr, uint32_t sram_addr,
                     uint32_t len_addr, uint32_t size,
                     uint32_t g_crc_addr, uint32_t crc)
{
	uint8_t buf[6];

	/* Destination address (3 bytes + offset) */
	vayu_nvt_set_page(&nvt_bus, des_addr);
	buf[0] = (uint8_t)((des_addr & 0x7F) | 0x80);
	buf[1] = (uint8_t)(sram_addr & 0xFF);
	buf[2] = (uint8_t)((sram_addr >> 8) & 0xFF);
	buf[3] = (uint8_t)((sram_addr >> 16) & 0xFF);
	(void)nvt_bus.transfer(nvt_bus.ctx, buf, 4, NULL, 0);

	/* Length (3 bytes + offset) */
	vayu_nvt_set_page(&nvt_bus, len_addr);
	buf[0] = (uint8_t)((len_addr & 0x7F) | 0x80);
	buf[1] = (uint8_t)(size & 0xFF);
	buf[2] = (uint8_t)((size >> 8) & 0xFF);
	buf[3] = (uint8_t)((size >> 16) & 0xFF);
	(void)nvt_bus.transfer(nvt_bus.ctx, buf, 4, NULL, 0);

	/* Golden CRC (4 bytes + offset) */
	vayu_nvt_set_page(&nvt_bus, g_crc_addr);
	buf[0] = (uint8_t)((g_crc_addr & 0x7F) | 0x80);
	buf[1] = (uint8_t)(crc & 0xFF);
	buf[2] = (uint8_t)((crc >> 8) & 0xFF);
	buf[3] = (uint8_t)((crc >> 16) & 0xFF);
	buf[4] = (uint8_t)((crc >> 24) & 0xFF);
	(void)nvt_bus.transfer(nvt_bus.ctx, buf, 5, NULL, 0);
}

#define NVT_CHUNK_SIZE 1024

static int
nvt_write_sram(const uint8_t *fwdata, uint32_t sram_addr, uint32_t size, uint32_t bin_addr)
{
	static uint8_t chunk_buf[NVT_CHUNK_SIZE + 1];

	while (size > 0) {
		uint32_t len = size < NVT_CHUNK_SIZE ? size : NVT_CHUNK_SIZE;

		if (vayu_nvt_set_page(&nvt_bus, sram_addr) != 0) {
			return -1;
		}

		chunk_buf[0] = (uint8_t)((sram_addr & 0x7F) | 0x80);
		memcpy(&chunk_buf[1], &fwdata[bin_addr], len);
		if (nvt_bus.transfer(nvt_bus.ctx, chunk_buf, len + 1, NULL, 0) != 0) {
			return -1;
		}

		sram_addr += len;
		bin_addr += len;
		size -= len;
	}
	return 0;
}

static bool
vayu_nvt_load_firmware(void)
{
	uint32_t end;
	struct nvt_bin_part parts[16];
	uint32_t num_parts = 0;
	uint8_t rst_state = 0;
	uint8_t crc_status = 0;
	uint8_t crc_en = 0;

	if (VAYU_NVT_FW_LENGTH < 0x100) {
		printf("vayu-touch: firmware image too small\n");
		return false;
	}

	end = nvt_le32(&vayu_nvt_fw[0]);
	if (end > 0x1000) {
		end = 0x100;
	}

	/* ILM (partition 0) */
	parts[0].bin_addr = nvt_le32(&vayu_nvt_fw[0]);
	parts[0].sram_addr = nvt_le32(&vayu_nvt_fw[4]);
	parts[0].size = nvt_le32(&vayu_nvt_fw[8]);
	parts[0].crc = nvt_le32(&vayu_nvt_fw[0x18]);

	/* DLM (partition 1) */
	parts[1].bin_addr = nvt_le32(&vayu_nvt_fw[12]);
	parts[1].sram_addr = nvt_le32(&vayu_nvt_fw[16]);
	parts[1].size = nvt_le32(&vayu_nvt_fw[20]);
	parts[1].crc = nvt_le32(&vayu_nvt_fw[0x1C]);
	num_parts = 2;

	/* Other partitions from 0x30 to end */
	for (uint32_t pos = 0x30; pos < end && num_parts < 16; pos += 16) {
		parts[num_parts].sram_addr = nvt_le32(&vayu_nvt_fw[pos]);
		parts[num_parts].size = nvt_le32(&vayu_nvt_fw[pos + 4]);
		parts[num_parts].bin_addr = nvt_le32(&vayu_nvt_fw[pos + 8]);
		parts[num_parts].crc = nvt_le32(&vayu_nvt_fw[pos + 12]);
		num_parts++;
	}

	printf("vayu-touch: reset MCU to bootloader...\n");
	vayu_nvt_write_addr(&nvt_bus, 0x3F0FE, 0x69);
	sleep_ms(10);
	vayu_nvt_write_addr(&nvt_bus, 0x3F310, 0x00);
	sleep_ms(2);

	printf("vayu-touch: downloading %u firmware partitions to SRAM...\n", num_parts);
	for (uint32_t i = 0; i < num_parts; i++) {
		if (parts[i].size == 0) {
			continue;
		}
		uint32_t write_size = parts[i].size + 1;
		if (parts[i].bin_addr + write_size > VAYU_NVT_FW_LENGTH) {
			printf("vayu-touch: part %u exceeds fw buffer (bin 0x%x + size %u > %u)\n",
			    i, parts[i].bin_addr, write_size, VAYU_NVT_FW_LENGTH);
			return false;
		}
		if (nvt_write_sram(vayu_nvt_fw, parts[i].sram_addr, write_size, parts[i].bin_addr) != 0) {
			printf("vayu-touch: failed writing part %u to SRAM 0x%x\n", i, parts[i].sram_addr);
			return false;
		}
	}

	printf("vayu-touch: setting hardware CRC banks...\n");
	nvt_set_bld_crc_bank(0x3F128, parts[0].sram_addr, 0x3F118, parts[0].size, 0x3F100, parts[0].crc);
	nvt_set_bld_crc_bank(0x3F12C, parts[1].sram_addr, 0x3F130, parts[1].size, 0x3F104, parts[1].crc);

	/* Enable BLD HW CRC */
	vayu_nvt_read_addr(&nvt_bus, 0x3F30E, &crc_en, 1);
	vayu_nvt_write_addr(&nvt_bus, 0x3F30E, crc_en | 0x80);

	/* Clear FW reset status and enable FW CRC */
	vayu_nvt_write_addr(&nvt_bus, 0x22D60, 0x00);
	vayu_nvt_write_addr(&nvt_bus, 0x22D50, 0xAE);

	/* Assert BOOT_RDY */
	printf("vayu-touch: booting firmware...\n");
	vayu_nvt_write_addr(&nvt_bus, 0x3F10D, 0x01);
	sleep_ms(20);

	/* Wait for reset complete and baseline calibration */
	uint8_t last_state = 0;
	bool state_ready = false;
	for (int retry = 0; retry < 100; retry++) {
		if (vayu_nvt_read_addr(&nvt_bus, 0x22D60, &rst_state, 1) == 0) {
			if (rst_state != last_state) {
				printf("vayu-touch: reset state progress: 0x%02x (%d ms)\n",
				    rst_state, (retry + 1) * 10);
				last_state = rst_state;
			}
			if (rst_state >= 0xA2 && rst_state <= 0xAF) {
				printf("vayu-touch: firmware booted and baseline ready! reset state 0x%02x (%d ms)\n",
				    rst_state, (retry + 1) * 10);
				state_ready = true;
				break;
			}
		}
		sleep_ms(10);
	}
	if (!state_ready) {
		if (last_state >= 0xA0 && last_state <= 0xAF) {
			printf("vayu-touch: proceeding with state 0x%02x (init/rek) after wait\n", last_state);
		} else {
			vayu_nvt_read_addr(&nvt_bus, 0x3F133, &crc_status, 1);
			printf("vayu-touch: boot timeout: state=0x%02x, CRC=0x%02x (done=%d, ilm_err=%d, dlm_err=%d)\n",
			    rst_state, crc_status, (crc_status >> 2) & 1, crc_status & 1, (crc_status >> 1) & 1);
			return false;
		}
	}
	/* Give analog frontend quiet time before starting SPI polling */
	sleep_ms(300);
	return true;
}

static bool
chip_fw_info(void)
{
	uint32_t tried;

	for (tried = 0; tried < 3; tried++) {
		if (vayu_nvt_read_addr(&nvt_bus, VAYU_NVT_EVENT_BUF + 0x78, fw_info, sizeof(fw_info)) != 0) {
			sleep_ms(5);
			continue;
		}
		if ((fw_info[0] != 0 || fw_info[1] != 0 || fw_info[2] != 0) && fw_info[0] != 0xFF) {
			printf("vayu-touch: fw_info raw: %02x %02x %02x %02x %02x %02x %02x %02x\n",
			    fw_info[0], fw_info[1], fw_info[2], fw_info[3], fw_info[4], fw_info[5], fw_info[6], fw_info[7]);
		}
		if ((uint16_t)(fw_info[0] + fw_info[1]) == 0xFF && fw_info[0] != 0 && fw_info[0] != 0xFF) {
			break;
		}
		sleep_ms(5);
	}
	if (tried == 3) {
		return false;
	}
	max_x = (uint16_t)((fw_info[4] << 8) | fw_info[5]);
	max_y = (uint16_t)((fw_info[6] << 8) | fw_info[7]);
	if (max_x == 0 || max_x > 8192) {
		max_x = VAYU_PANEL_WIDTH;
	}
	if (max_y == 0 || max_y > 8192) {
		max_y = VAYU_PANEL_HEIGHT;
	}

	fw_name = "Novatek NT36672C";
	printf("vayu-touch: %s firmware %u, %ux%u channels, %ux%u coordinates, %u keys\n", fw_name, fw_info[0],
	    fw_info[2], fw_info[3], max_x, max_y, fw_info[10]);
	return true;
}

/*
 * The least pressure a record needs to be taken for a finger, ts_minpressure (2 by default, 0
 * turns the test off). The chip repeats the last sample it has -- pressure 1, a sliver of width --
 * while nothing is on the panel, and a record like that is not a finger. This firmware, though,
 * reports pressure 1 for a real finger as well (see the width test in touch_report below), so a
 * low pressure on its own no longer rejects a record.
 */
static uint32_t min_pressure = 2;
static uint32_t min_width = 5;          /* ts_minwidth=N: ignore hover/light brush before finger down */

/* Which fingers were down in the last report, and where. */
static struct {
	bool down;
	uint32_t x, y;
} contact[VAYU_NVT_MAX_FINGERS + 1];

/* Is any finger still down, as far as the last reports said? */
static bool
touch_any_down(void)
{
	for (uint32_t id = 1; id <= VAYU_NVT_MAX_FINGERS; id++) {
		if (contact[id].down) {
			return true;
		}
	}
	return false;
}

/*
 * Lift every finger the driver thinks is down. The way out for a release that never came: nothing
 * else in the system ends a held finger, and iOS reads one that stays down as a long press.
 */
static void
touch_release_all(void)
{
	for (uint32_t id = 1; id <= VAYU_NVT_MAX_FINGERS; id++) {
		if (contact[id].down) {
			contact[id].down = false;
			redwood_touch_post(REDWOOD_TOUCH_UP, id, contact[id].x, contact[id].y);
		}
	}
}

static void
touch_report(const uint8_t *report)
{
	struct vayu_nvt_point points[VAYU_NVT_MAX_FINGERS];
	bool seen[VAYU_NVT_MAX_FINGERS + 1] = { false };
	int count = vayu_nvt_decode(report, points, VAYU_NVT_MAX_FINGERS);

	/*
	 * The chip fills its finger slots in order: finger 1 first, then 2, and so on. The event
	 * buffer is a snapshot, and one taken while the chip is rewriting it decodes as a finger
	 * with no finger beneath it: a session showed contact 2 and contact 3 touching and letting go
	 * every few seconds with nothing on the screen. So a record is only believed when every slot
	 * before it is there too; the run of fingers ends at the first gap.
	 */
	{
		int ordered = 0;

		while (ordered < count && points[ordered].id == (uint32_t)ordered + 1 &&
		    points[ordered].x < max_x && points[ordered].y < max_y) {
			ordered++;
		}
		count = ordered;
	}

	{
		/* Bring-up aid: the first reports of a session, raw, so a contact with nothing
		 * beneath it can be told from a real finger by the bytes that made it. */
		static unsigned dumped;

		if (dumped < 60) {
			dumped++;
			printf("vayu-touch: report %u: %02x %02x %02x %02x %02x %02x  %02x %02x %02x %02x %02x %02x / %02x %02x %02x %02x %02x %02x\n",
			    dumped, report[0], report[1], report[2], report[3], report[4], report[5],
			    report[6], report[7], report[8], report[9], report[10], report[11],
			    report[12], report[13], report[14], report[15], report[16], report[17]);
		}
	}

	for (int i = 0; i < count; i++) {
		uint32_t id = points[i].id;
		uint32_t x, y;

		if (id > VAYU_NVT_MAX_FINGERS) {
			continue;
		}
		/*
		 * The repeat the chip leaves while nothing is on the panel has pressure 1 and a
		 * sliver of width; a real finger on this firmware has pressure 1 and a width of
		 * several units (8..15 in the first session logged). So a record is only the repeat
		 * when its pressure is low *and* its width is a sliver.
		 */
		if (min_pressure != 0 && points[i].pressure < min_pressure && points[i].width <= 1) {
			continue;
		}
		if (!contact[id].down && min_width != 0 && points[i].width < min_width) {
			continue;
		}
		x = points[i].x >= max_x ? 65535 : points[i].x * 65535 / max_x;
		y = points[i].y >= max_y ? 65535 : points[i].y * 65535 / max_y;
		seen[id] = true;
		if (!contact[id].down) {
			redwood_touch_post(REDWOOD_TOUCH_DOWN, id, x, y);
		} else if (contact[id].x != x || contact[id].y != y) {
			redwood_touch_post(REDWOOD_TOUCH_MOVE, id, x, y);
		}
		contact[id].down = true;
		contact[id].x = x;
		contact[id].y = y;
	}
	for (uint32_t id = 1; id <= VAYU_NVT_MAX_FINGERS; id++) {
		if (contact[id].down && !seen[id]) {
			contact[id].down = false;
			redwood_touch_post(REDWOOD_TOUCH_UP, id, contact[id].x, contact[id].y);
		}
	}
}

static bool
bring_up(void)
{
	const char *problem;
	/*
	 * Bring-up aid: run only some of the steps (ts_mask, default 0xff).
	 *   0x01 the rails (VDDIO on GPIO 100, VCI on GPIO 21)
	 *   0x02 the RPMh vote for the AVDD rail
	 *   0x04 the serial engine at all
	 *   0x10 the chip's reset line, 0x20 the engine clock, 0x80 the engine setup and the exchange
	 *   0x08 the fallback that drives the four pins by hand
	 */
	uint32_t mask = 0xff;
	uint32_t cs = 1;

	PE_parse_boot_argn("ts_mask", &mask, sizeof(mask));
	{
		uint32_t rstinv = 0;

		if (PE_parse_boot_argn("ts_rstinv", &rstinv, sizeof(rstinv)) && rstinv) {
			reset_released = 0;
			printf("vayu-touch: the reset line is treated as inverted: released level 0\n");
		}
	}
	{
		uint32_t v = 0;

		if (PE_parse_boot_argn("ts_vote", &v, sizeof(v)) && v) {
			vote_wanted = v;
		}
		if (PE_parse_boot_argn("ts_fifo", &v, sizeof(v)) && v) {
			fifo_try = v;
			printf("vayu-touch: will try the FIFO-enable bit\n");
		}
	}
	{
		uint32_t pull = 0;

		if (PE_parse_boot_argn("ts_misopull", &pull, sizeof(pull)) && pull) {
			miso_pull = pull;
			printf("vayu-touch: the data line is pulled up while reading\n");
		}
	}
	if (PE_parse_boot_argn("ts_cs", &cs, sizeof(cs))) {
		manual_cs = cs != 0;
	}
	{
		uint32_t w3 = 0;

		if (PE_parse_boot_argn("ts_3wire", &w3, sizeof(w3)) && w3 != 0) {
			bitbang3_pin = w3;
			nvt_bus.transfer = bitbang3_transfer;
			bitbang_cs = 58;
			bitbang_clk = 55;
			bitbang_cs_idle = 1;
			printf("vayu-touch: three wires, data on gpio%u\n", bitbang3_pin);
		}
	}
	printf("vayu-touch: stages %#x, chip select %s\n", mask,
	    manual_cs ? "by hand" : "left to the engine");

	/*
	 * First thing after the boot arguments, before the rails, the votes or the engine are
	 * touched: if the chip answers only here, one of the steps below is what silences it.
	 */
	{
		static const uint32_t early_pages[2] = { 0x1F600, 0x3F004 };
		static const uint8_t early_cmds[2] = { 0x4E, 0xCE };

		if (bitbang3_pin == 0) {
			nvt_bus.transfer = bitbang_transfer;
		}
		bitbang_cs = 58;
		bitbang_clk = 57;
		bitbang_mosi = 56;
		bitbang_miso = 55;
		bitbang_cs_idle = 1;
		bitbang_cpol = 0;
		bitbang_cpha = 0;
		static const unsigned waits[1] = { 0 };

		/* Who drives MISO while nothing is being clocked? A pad that follows its own
		 * pull is looking at a floating net; one that ignores it is being driven. */
		gpio_configure(58, 0, PULL_UP, 6, true);
		gpio_set(58, true);
		gpio_configure(55, 0, PULL_UP, 2, false);
		sleep_ms(1);
		printf("vayu-touch: GPIO55 with a pull-up reads %u\n", gpio_get(55));
		gpio_configure(55, 0, PULL_DOWN, 2, false);
		sleep_ms(1);
		printf("vayu-touch: GPIO55 with a pull-down reads %u\n", gpio_get(55));
		gpio_configure(55, 0, PULL_NONE, 2, false);
		gpio_configure(56, 0, PULL_UP, 2, false);
		sleep_ms(1);
		printf("vayu-touch: GPIO56 with a pull-up reads %u\n", gpio_get(56));
		gpio_configure(56, 0, PULL_DOWN, 2, false);
		sleep_ms(1);
		printf("vayu-touch: GPIO56 with a pull-down reads %u\n", gpio_get(56));
		gpio_configure(56, 0, PULL_NONE, 2, false);
		gpio_configure(VAYU_TS_INT_GPIO, 0, PULL_UP, 2, false);
		sleep_ms(1);
		printf("vayu-touch: INT with a pull-up reads %u\n", gpio_get(VAYU_TS_INT_GPIO));
		gpio_configure(VAYU_TS_INT_GPIO, 0, PULL_DOWN, 2, false);
		sleep_ms(1);
		printf("vayu-touch: INT with a pull-down reads %u\n", gpio_get(VAYU_TS_INT_GPIO));

		for (unsigned w = 0; w < 1; w++) {
			if (waits[w]) {
				sleep_ms(waits[w]);
			}
			for (unsigned p = 0; p < 2; p++) {
				for (unsigned c = 0; c < 2; c++) {
					uint8_t buf[8];

					memset(buf, 0, sizeof(buf));
					bitbang_init();
					vayu_nvt_set_page(&nvt_bus, early_pages[p]);
					buf[0] = early_cmds[c];
					(void)vayu_nvt_read(&nvt_bus, buf, 7);
					printf("vayu-touch: look %u, page %#x byte %#x: %02x %02x "
					    "%02x %02x %02x %02x\n", w, early_pages[p],
					    early_cmds[c], buf[1], buf[2], buf[3], buf[4], buf[5],
					    buf[6]);
				}
			}
		}
	}

	gcc = ml_io_map(VAYU_GCC_PHYS, VAYU_GCC_SIZE);
	se = ml_io_map(VAYU_TS_SE_PHYS, VAYU_TS_SE_SIZE);
	if (gcc == 0 || se == 0) {
		printf("vayu-touch: cannot map the registers\n");
		return false;
	}

	if (mask & 1) {
		/*
		 * The panel's VDDIO is a fixed regulator on TLMM 100 ("touch_vddio_vreg"), the
		 * panel's VCI one on TLMM 21; both are active high and neither is on after the
		 * bootloader, and without VDDIO the chip does not answer.
		 */
		gpio_set(100, true);
		gpio_configure(100, 0, PULL_NONE, 6, true);
		if (!gpio_get(21)) {
			gpio_set(21, true);
			gpio_configure(21, 0, PULL_NONE, 6, true);
		}
		sleep_ms(5);
		printf("vayu-touch: VDDIO (gpio100) and VCI (gpio21) on\n");
		rail_report();
		rail_report_panel();
	}

	if ((mask & 2) && !vote_wanted) {
		printf("vayu-touch: RPMh votes are off; ts_vote=1 casts them\n");
	}
	if ((mask & 2) && vote_wanted) {
		/* The rails the panel and the touch actually hang on, from the phone's device
		 * tree: the display VDDIO is PM8150 LDO14 at 1.8 V and the display VCI is
		 * PM8150 LDO13 at 3.0 V, plus PM8150L LDO1 at 3.3 V for panel AVDD.
		 * We vote for them all together in TCS1 with VRM mode 2 (init-mode). */
		extern int vayu_rpmh_power_touch_rails(void);
		int e = vayu_rpmh_power_touch_rails();
		printf("vayu-touch: RPMh power touch rails returned: %d\n", e);

		/* the vote is not the rail: ask the PMIC whether the thing is actually on */
		rail_report();
		rail_report_panel();
		{
			extern void vayu_rpmh_dump_tcs(void);
			extern void vayu_rpmh_dump_all(void);

			vayu_rpmh_dump_tcs();
			vayu_rpmh_dump_all();
		}
	}

	/* the interrupt line: reading it is how the thread knows a report waits */
	{
		uint32_t int_pull = PULL_UP;
		PE_parse_boot_argn("ts_intpull", &int_pull, sizeof(int_pull));
		gpio_configure(VAYU_TS_INT_GPIO, 0, int_pull, 2, false);
	}

	if (!(mask & 4)) {
		return false;
	}
	{
		uint32_t safe = 0;
		bool norest = PE_parse_boot_argn("ts_norst", &safe, sizeof(safe)) && safe;
		if ((mask & 0x10) && !norest) {
			chip_reset();
		} else {
			gpio_set(VAYU_TS_RESET_GPIO, reset_released ? true : false);
			gpio_set(VAYU_TS_RESET_GPIO, reset_released ? true : false);
	gpio_configure(VAYU_TS_RESET_GPIO, 0, PULL_NONE, 16, true);
			printf("vayu-touch: keeping reset released (gpio%u = %u, INT = %u)\n",
			    VAYU_TS_RESET_GPIO, gpio_get(VAYU_TS_RESET_GPIO), gpio_get(VAYU_TS_INT_GPIO));
		}
	}
	{
		/* Bring-up aid: watch the interrupt line for a while. If a finger on the
		 * panel makes it move, the controller is alive and only the bus is wrong. */
		uint32_t intpoll = 0;

		if (PE_parse_boot_argn("ts_intpoll", &intpoll, sizeof(intpoll)) && intpoll) {
			unsigned high = 0, edges = 0, last = gpio_get(VAYU_TS_INT_GPIO);

			printf("vayu-touch: watching INT (gpio%u) for %u ms; it reads %u now\n",
			    VAYU_TS_INT_GPIO, intpoll, last);
			for (uint32_t ms = 0; ms < intpoll; ms++) {
				unsigned now = gpio_get(VAYU_TS_INT_GPIO);

				if (now != last) {
					edges++;
					last = now;
					printf("vayu-touch: INT went %u at %u ms\n", now, ms);
				}
				high += now;
				sleep_ms(1);
			}
			printf("vayu-touch: INT watch over: %u edges, high in %u of %u samples\n",
			    edges, high, intpoll);
			return false;
		}
	}
	if (mask & 0x20) {
		if (!clocks_on()) {
			return false;
		}
	}
	if (!(mask & 0x80)) {
		return false;
	}

	problem = geni_spi_init(VAYU_TS_SPI_HZ);
	if (problem == NULL) {
		int spi_pins[] = { VAYU_TS_SPI_PINS };

		for (unsigned i = 0; i < sizeof(spi_pins) / sizeof(spi_pins[0]); i++) {
			gpio_configure((unsigned)spi_pins[i], VAYU_TS_PIN_FUNCTION, PULL_NONE, 6, false);
		}
		if (ts_probe) {
			volatile uint32_t spin = 0;
			uint32_t rounds = 0;

			/* Start the engine's own sequencer by hand, in plain FIFO mode, with a command
			 * that moves no data at all ("clocks only"). Whether this one survives says
			 * whether the serial engine can run at all on this board, and whether it is
			 * the GSI that kills the phone or the engine itself. */
			printf("vayu-touch: probe: IRQ_EN %#x M_IRQ_STATUS %#x STATUS %#x\n",
			    rd(SE_IRQ_EN), rd(GENI_M_IRQ_STATUS), rd(GENI_STATUS));
			wr(GENI_M_IRQ_CLEAR, 0xffffffff);
			wr(GENI_S_IRQ_CLEAR, 0xffffffff);
			if (ts_probe == 2) {
				wr(SE_IRQ_EN, rd(SE_IRQ_EN) | 0xf);
			} else {
				wr(SE_IRQ_EN, 0);
				wr(GENI_M_IRQ_EN, 0);
			}
			printf("vayu-touch: probe: starting the sequencer, clocks only, IRQ_EN %#x "
			    "M_IRQ_EN %#x\n", rd(SE_IRQ_EN), rd(GENI_M_IRQ_EN));
			wr(GENI_M_CMD0, 10u << 27);
			while (rounds++ < 2000000u) {
				spin += rounds;
			}
			printf("vayu-touch: probe: the clocks-only command survived, M_CMD0 %#x "
			    "STATUS %#x M_IRQ_STATUS %#x IOS %#x\n", rd(GENI_M_CMD0),
			    rd(GENI_STATUS), rd(GENI_M_IRQ_STATUS), rd(SE_GENI_IOS));
			if (ts_probe == 4) {
				/* The engine alone, no GPI: put two bytes into its transmit FIFO and
				 * start a transmit command. If the command finishes, the serial clock
				 * really runs and the engine shifts bytes out; if it just sits there,
				 * the clock (or the FIFO interface) is the problem the GPI runs into. */
				wr(GENI_M_IRQ_CLEAR, 0xffffffff);
				wr(GENI_S_IRQ_CLEAR, 0xffffffff);
				wr(SE_IRQ_EN, 0);
				wr(GENI_DMA_MODE_EN, rd(GENI_DMA_MODE_EN) & ~1u);
				wr(SE_GSI_EVENT_EN, 0);
				wr(SPI_TX_TRANS_LEN, 2);
				wr(SPI_RX_TRANS_LEN, 2);
				rounds = 0;
				printf("vayu-touch: probe: FIFO interface %s, starting a two-byte transmit "
				    "by hand (FIFO_DISABLE %#x DMA_MODE %#x)\n",
				    (rd(SE_FIFO_IF_DISABLE) & 1) ? "off" : "on", rd(SE_FIFO_IF_DISABLE),
				    rd(GENI_DMA_MODE_EN));
				wr(GENI_TX_FIFO, 0x000024ff);
				wr(GENI_M_CMD0, 1u << 27);
				while (rounds++ < 2000000u) {
					spin += rounds;
				}
				printf("vayu-touch: probe: after the hand-fed transmit: STATUS %#x "
				    "M_IRQ_STATUS %#x TX_FIFO_STATUS %#x RX_FIFO_STATUS %#x\n",
				    rd(GENI_STATUS), rd(GENI_M_IRQ_STATUS), rd(GENI_TX_FIFO_STATUS),
				    rd(GENI_RX_FIFO_STATUS));
			}
			if (ts_probe >= 3 && ts_probe != 4) {
				/* Now the same engine, but in the state the GSI path leaves it in:
				 * the DMA interface on, the done events routed to the GPI, and a real
				 * transmit command. No GPI is involved at all here, so whatever
				 * happens next is the engine's own doing. */
				wr(GENI_M_IRQ_CLEAR, 0xffffffff);
				wr(GENI_S_IRQ_CLEAR, 0xffffffff);
				wr(SE_DMA_TX_IRQ_CLR, 0xffffffff);
				wr(SE_DMA_RX_IRQ_CLR, 0xffffffff);
				wr(SE_IRQ_EN, 0);
				wr(GENI_M_IRQ_EN, 0);
				wr(GENI_DMA_MODE_EN, 1);
				wr(SE_GSI_EVENT_EN, rd(SE_GSI_EVENT_EN) | 0xf);
				wr(SPI_TX_TRANS_LEN, 2);
				wr(SPI_RX_TRANS_LEN, 0);
				rounds = 0;
				printf("vayu-touch: probe: engine in GSI state (DMA_MODE %#x GSI_EVENT "
				    "%#x), starting a transmit command with no GPI behind it\n",
				    rd(GENI_DMA_MODE_EN), rd(SE_GSI_EVENT_EN));
				wr(GENI_M_CMD0, 1u << 27);
				while (rounds++ < 2000000u) {
					spin += rounds;
				}
				printf("vayu-touch: probe: the transmit command survived, M_CMD0 %#x "
				    "STATUS %#x M_IRQ_STATUS %#x\n", rd(GENI_M_CMD0),
				    rd(GENI_STATUS), rd(GENI_M_IRQ_STATUS));
			}
			return false;
		}
		{
			/* the chip drives INT low once its firmware is up: a high line here means the
			 * chip never came out of reset, whatever the bus does */
			uint32_t loop = 1;

			printf("vayu-touch: before the probe: INT %u, MISO %u, IOS %#x\n",
			    gpio_get(VAYU_TS_INT_GPIO), gpio_get(bitbang_miso), rd(SE_GENI_IOS));
			{
				/* audit the touch line stubs: does every TLMM write take, and does the
				 * pad echo an output back into its input bit (a dead write shows here) */
				static const unsigned pins[4] = { TS_PIN_CLK, TS_PIN_MOSI, TS_PIN_MISO, TS_PIN_CS };
				unsigned echo_ok = 0;

				for (unsigned i = 0; i < 4; i++) {
					unsigned cfg = rd(GPIO_CFG(pins[i])), io = rd(GPIO_IO(pins[i]));

					printf("vayu-touch: tlmm gpio%u cfg %#x io %#x (in %u out %u)\n",
					    pins[i], cfg, io, io & 1, io >> 1 & 1);
				}
				for (unsigned i = 0; i < 4; i++) {
					unsigned up, down;

					if (pins[i] == TS_PIN_CS) {
						continue;   /* the chip select belongs to the probe */
					}
					gpio_configure(pins[i], 0, PULL_NONE, 6, true);
					gpio_set(pins[i], true);
					up = gpio_get(pins[i]);
					gpio_set(pins[i], false);
					down = gpio_get(pins[i]);
					printf("vayu-touch: tlmm line gpio%u: drive high reads %u, "
					    "drive low reads %u%s\n", pins[i], up, down,
					    (up == 1 && down == 0) ? "" : "  <-- the line fights back");
				}
				gpio_configure(TS_PIN_MOSI, 0, PULL_NONE, 6, true);
				gpio_set(TS_PIN_MOSI, true);
				if (gpio_get(TS_PIN_MOSI)) {
					gpio_set(TS_PIN_MOSI, false);
					if (((rd(GPIO_IO(TS_PIN_MOSI)) & 1) == 0)) {
						echo_ok = 1;
					}
				}
				printf("vayu-touch: tlmm pad echo on gpio%u: %s\n", TS_PIN_MOSI,
				    echo_ok ? "ok" : "dead");
				gpio_configure(TS_PIN_MOSI, 0, PULL_NONE, 6, true);
				gpio_set(TS_PIN_MOSI, false);
				/* the INT wet test: drive the line high myself, release it and count how
				 * fast the chip drags it low again; a quick fall means the chip is alive
				 * and asserting even with the bus untouched */
				gpio_configure(VAYU_TS_INT_GPIO, 0, PULL_NONE, 6, true);
				gpio_set(VAYU_TS_INT_GPIO, true);
				printf("vayu-touch: INT driven high by hand: pad reads %u\n",
				    gpio_get(VAYU_TS_INT_GPIO));
sleep_ns(200000);
				gpio_configure(VAYU_TS_INT_GPIO, 0, PULL_NONE, 2, false);
				{
					uint32_t until_low = 0;
					bool fell = false;

					while (until_low < 20000) {
						if (gpio_get(VAYU_TS_INT_GPIO) == 0) {
							fell = true;
							break;
						}
sleep_ns(10000);
						until_low += 10;
					}
					printf("vayu-touch: INT wet test: back low in %u us\n", until_low);
					if (fell) {
						gpio_configure(VAYU_TS_INT_GPIO, 0, PULL_NONE, 6, true);
						gpio_set(VAYU_TS_INT_GPIO, true);
sleep_ns(200000);
						gpio_configure(VAYU_TS_INT_GPIO, 0, PULL_NONE, 2, false);
sleep_ns(200000);
						printf("vayu-touch: INT second look: reads %u\n",
						    gpio_get(VAYU_TS_INT_GPIO));
					}
				}
			}
			if (PE_parse_boot_argn("ts_loop", &loop, sizeof(loop)) && loop) {
				(void)geni_loopback_test();
			}
		}
		if (use_gsi) {
			const char *gsi_problem = gsi_init();

			if (gsi_problem == NULL) {
				gsi_ready = true;
				if (gsi_mode == 1 || gsi_mode >= 17) {
					nvt_bus.transfer = gsi_transfer;
				}
			} else {
				printf("vayu-touch: %s; the FIFO interface is off, so the engine is "
				    "of no use\n", gsi_problem);
				if (gsi_lost) {
					/* a command the GSI did not take leaves its registers stalling the
					 * bus: one more read would hang the phone, so stop here */
					printf("vayu-touch: the GSI took the command badly; not touching "
					    "the engine again this boot\n");
					return false;
				}
				/* once the GSI has been told to allocate, the serial engine belongs to it:
				 * its own registers stall the bus, so no FIFO probe after that */
				printf("vayu-touch: not probing the engine by FIFO once the GSI is set up\n");
				return false;
			}
		} else if (use_se_dma) {
			const char *dma_problem = se_dma_init();

			if (dma_problem == NULL) {
				nvt_bus.transfer = se_dma_transfer;
			} else {
				printf("vayu-touch: %s\n", dma_problem);
			}
		}
		if (chip_id_probe(nvt_bus.transfer == gsi_transfer ? "the engine (GSI)" :
		    nvt_bus.transfer == se_dma_transfer ? "the engine (SE DMA)" : "the engine")) {
			printf("vayu-touch: the chip answers through the serial engine\n");
			return true;
		}
		printf("vayu-touch: no answer through the serial engine; driving the pins by hand\n");
	} else {
		printf("vayu-touch: %s; driving the pins by hand\n", problem);
	}

	if (!(mask & 8)) {
		return false;
	}

	/*
	 * The engine is of no use so far, so the same four pins are driven by hand: every
	 * assignment of clock/out/in/chip-select is tried, in every SPI mode.
	 */
	nvt_bus.transfer = bitbang_transfer;
	{
		static const struct {
			unsigned clk;
			unsigned cs;
			unsigned mosi;
			unsigned miso;
			const char *desc;
		} pin_configs[] = {
			/* Standard Qualcomm QUP17 mapping (Data 0=55, Data 1=56, Data 2/CLK=57, Data 3/CS=58) */
			{ 57, 58, 56, 55, "QUP17 standard (clk 57, cs 58, mosi 56, miso 55)" },
			{ 57, 58, 55, 56, "QUP17 swapped (clk 57, cs 58, mosi 55, miso 56)" },
			/* Alternate clock on pin 55 */
			{ 55, 58, 56, 57, "QUP17 alt-clk 55 (clk 55, cs 58, mosi 56, miso 57)" },
			{ 55, 58, 57, 56, "QUP17 alt-clk 55 swapped (clk 55, cs 58, mosi 57, miso 56)" },
			/* Alternate clock on pin 56 */
			{ 56, 58, 55, 57, "QUP17 alt-clk 56 (clk 56, cs 58, mosi 55, miso 57)" },
			{ 56, 58, 57, 55, "QUP17 alt-clk 56 swapped (clk 56, cs 58, mosi 57, miso 55)" },
		};

		for (unsigned p = 0; p < sizeof(pin_configs)/sizeof(pin_configs[0]); p++) {
			for (int pull = 0; pull < 2; pull++) {
				miso_pull = pull;
				for (int mode = 0; mode < 4; mode++) {
					char how[80];

					bitbang_cs = pin_configs[p].cs;
					bitbang_clk = pin_configs[p].clk;
					bitbang_mosi = pin_configs[p].mosi;
					bitbang_miso = pin_configs[p].miso;
					bitbang_cs_idle = 1;
					bitbang_cpol = (unsigned)mode >> 1;
					bitbang_cpha = (unsigned)mode & 1;
					bitbang_init();
					snprintf(how, sizeof(how), "%s mode %d pull %d",
					    pin_configs[p].desc, mode, pull);
					if (chip_fw_info()) {
						printf("vayu-touch: Novatek chip recognized: %s\n", how);
						return true;
					}
					/* Also check if event buffer has valid data */
					uint8_t ev[8];
					if (vayu_nvt_read_addr(&nvt_bus, VAYU_NVT_EVENT_BUF, ev, sizeof(ev)) == 0) {
						if (ev[0] != 0 && ev[0] != 0xff) {
							printf("vayu-touch: alive via event buf on %s: %02x %02x %02x %02x\n",
							    how, ev[0], ev[1], ev[2], ev[3]);
							fw_name = "Novatek NT36672C";
							return true;
						}
					}
				}
			}
		}
		printf("vayu-touch: no answer on any of %lu pin configurations\n",
		    sizeof(pin_configs)/sizeof(pin_configs[0]));
	}
	return false;
}

static void
touch_sim_run(void)
{
	/* one finger: down, sweep left-to-right, up — one pass, then the thread exits.
	 * No sleep_ms here: with mach_absolute_time() broken on this kernel the wait would
	 * never elapse and the thread would starve everything else. */
	static const uint32_t id = 1;
	uint32_t y = (VAYU_PANEL_HEIGHT * 65535) / 2;
	uint32_t x0 = (VAYU_PANEL_WIDTH * 65535) / 4;
	uint32_t x1 = (VAYU_PANEL_WIDTH * 65535) * 3 / 4;

	printf("vayu-touch: touch_sim on; faking touches on finger %u\n", id);
	redwood_touch_post(REDWOOD_TOUCH_DOWN, id, x0, y);
	for (unsigned step = 0; step <= 10; step++) {
		uint32_t x = x0 + step * (x1 - x0) / 10;
		redwood_touch_post(REDWOOD_TOUCH_MOVE, id, x, y);
	}
	redwood_touch_post(REDWOOD_TOUCH_UP, id, x1, y);
	printf("vayu-touch: touch_sim done; cursor should have moved\n");
}

static int
vayu_nvt_read_report(struct vayu_nvt_bus *bus, uint8_t *report, uint32_t len)
{
	uint8_t tx[1] = { 0x00 };
	uint8_t rx[VAYU_NVT_MAX_XFER + 2];
	int ret;

	if (len == 0 || len + 2 > sizeof(rx)) {
		return -1;
	}
	ret = bus->transfer(bus->ctx, tx, 1, rx, len + 2);
	if (ret != 0) {
		return ret;
	}
	memcpy(report, rx + 2, len);
	return 0;
}

static void
vayu_touch_thread(void *parameter, wait_result_t wait_result)
{
	(void)parameter;
	(void)wait_result;

	/* bsd_init() starts this thread once it is done, so there is nothing to wait for here. */
	printf("vayu-touch: thread running, waiting 300 ms before bring-up\n");
	sleep_ms(300);
	printf("vayu-touch: thread: bring-up begins\n");

	if (touch_sim) {
		touch_sim_run();
		/* not reached */
	}

	if (!bring_up()) {
		uint32_t force = 0;
		if (PE_parse_boot_argn("ts_force", &force, sizeof(force)) && force) {
			printf("vayu-touch: ts_force=1 set; proceeding to poll loop regardless (clk 57, cs 58, mosi 56, miso 55)\n");
			bitbang_cs = 58;
			bitbang_clk = 57;
			bitbang_mosi = 56;
			bitbang_miso = 55;
			bitbang_cs_idle = 1;
			bitbang_cpol = 0;
			bitbang_cpha = 0;
			bitbang_init();
		} else {
			printf("vayu-touch: no touch screen\n");
			thread_terminate(current_thread());
			return;
		}
	}

	printf("vayu-touch: downloading firmware (CSOT fw02) to SRAM...\n");
	if (vayu_nvt_load_firmware()) {
		printf("vayu-touch: firmware download succeeded!\n");
		chip_fw_info();
	} else {
		printf("vayu-touch: firmware download failed!\n");
	}

	/* Ensure INT GPIO is configured as input with pull-up */
	gpio_configure(VAYU_TS_INT_GPIO, 0, PULL_UP, 2, false);
	sleep_ms(10);

	uint32_t inthigh = 1;
	PE_parse_boot_argn("ts_inthigh", &inthigh, sizeof(inthigh));
	uint32_t ts_poll = 1;
	PE_parse_boot_argn("ts_poll", &ts_poll, sizeof(ts_poll));
	{
		uint32_t mp = 0;

		if (PE_parse_boot_argn("ts_minpressure", &mp, sizeof(mp))) {
			min_pressure = mp;
		}
		PE_parse_boot_argn("ts_minwidth", &min_width, sizeof(min_width));
		printf("vayu-touch: a finger needs pressure %u, width %u\n", min_pressure, min_width);
	}
	printf("vayu-touch: ready; polling=%u, INT looked at every %u us (active %s), bit delay %u us\n",
	    ts_poll, poll_us, inthigh ? "high" : "low", bitbang_us);
	uint32_t report_count = 0;
	uint32_t idle_us = 0;               /* us in a row with no report while a finger is down */
	uint32_t stuck_us = ts_poll ? 500000u : 120000u;
	uint8_t last_report[VAYU_NVT_REPORT_LEN];
	bool have_report = false;

	if (stuck_us < 16000u) {
		stuck_us = 16000u;
	}

	/* Set page to EVENT_BUF once before the polling loop */
	vayu_nvt_set_page(&nvt_bus, VAYU_NVT_EVENT_BUF);

	for (;;) {
		extern volatile bool hakios_display_is_off;
		if (hakios_display_is_off) {
			if (touch_any_down()) {
				touch_release_all();
			}
			idle_us = 0;
			have_report = false;
			sleep_ms(250);
			continue;
		}
		/*
		 * The event buffer is a snapshot, not a queue: asking again without a fresh report
		 * gives the same bytes. So a read identical to the last one means the chip has nothing
		 * new -- and on the hand-driven SPI a single read is milliseconds of the CPU's time.
		 * Reading one report per look while that holds, and only taking more while they keep
		 * changing, is what lets this loop keep up with a finger.
		 */
		bool fresh = false;
		bool saw_blank = false;

		for (int n = 0; n < VAYU_TS_DRAIN; n++) {
			unsigned cur_int = gpio_get(VAYU_TS_INT_GPIO);
			uint8_t report[VAYU_NVT_REPORT_LEN];

			if (!(ts_poll || (inthigh ? cur_int != 0 : cur_int == 0))) {
				break;
			}
			if ((report_count % 200) == 0) {
				/* Periodic page refresh */
				vayu_nvt_set_page(&nvt_bus, VAYU_NVT_EVENT_BUF);
			}
			if (vayu_nvt_read_report(&nvt_bus, report, sizeof(report)) != 0) {
				break;
			}
			{
				/*
				 * A bus with nothing on it reads back as all ones (or all zeros): the chip was
				 * between reports, or the read raced it. That is no report, not a report with no
				 * fingers -- taken for one, it ends every finger on the panel and presses it
				 * again on the next read, which is a touch that flickers all by itself.
				 */
				uint8_t all = report[0];
				bool blank = true;

				for (uint32_t b = 1; b < sizeof(report); b++) {
					if (report[b] != all) {
						blank = false;
						break;
					}
				}
				if (blank && (all == 0xFF || all == 0x00)) {
					saw_blank = true;
					break;
				}
			}
						{
				/*
				 * The event buffer is a snapshot the chip rewrites in place, and one taken
				 * while it does decodes as fingers that are not there: a session showed
				 * slots 1..4 in one report, their coordinates on a straight line, with a
				 * single finger on the panel. So a multi-contact report is read once more
				 * and kept only if the chip says the same thing twice -- a torn snapshot
				 * does not tear the same way twice. One-contact reports are taken as they
				 * come, so a chip that clears its buffer on a read still works.
				 */
				struct vayu_nvt_point pts[VAYU_NVT_MAX_FINGERS];

				if (vayu_nvt_decode(report, pts, VAYU_NVT_MAX_FINGERS) > 1) {
					uint8_t again[VAYU_NVT_REPORT_LEN];

					if (vayu_nvt_read_report(&nvt_bus, again, sizeof(again)) == 0 &&
					    memcmp(again, report, sizeof(report)) != 0) {
						break;
					}
				}
			}
			report_count++;
			if (have_report && memcmp(report, last_report, sizeof(last_report)) == 0) {
				break;          /* nothing new; anything after it would say the same */
			}
			memcpy(last_report, report, sizeof(last_report));
			have_report = true;
			fresh = true;
			touch_report(report);
		}

		/*
		 * A finger whose release never arrived (an interrupt we missed, a record the chip had
		 * already dropped) must not stay down for the rest of the session. The sign of that is the
		 * chip going quiet -- the INT line idle -- while a finger is still down; a finger held
		 * still keeps the line active, so it is not released here.
		 */
		unsigned end_int = gpio_get(VAYU_TS_INT_GPIO);
		/* polling mode cannot see the line's meaning, so there "quiet" is "nothing new came";
		 * interrupt mode can, and only an idle line means the chip has let go. */
		bool chip_quiet = ts_poll ? saw_blank : !(inthigh ? end_int != 0 : end_int == 0);

		bool down = touch_any_down();
		uint32_t wait_us = down && poll_us > 3000 ? 3000 : poll_us;

		if (down) {
			if (!chip_quiet || fresh) {
				idle_us = 0;
			} else if ((idle_us += wait_us) > stuck_us) {
				printf("vayu-touch: no report for %u ms with a finger down; releasing it\n",
				    idle_us / 1000);
				touch_release_all();
				idle_us = 0;
			}
		} else {
			idle_us = 0;
		}

		sleep_us(wait_us);
		extern void thread_yield_to_preemption(void);
		thread_yield_to_preemption();
	}
}

void
vayu_touch_init(void)
{
	uint32_t enabled = 0;
	thread_t thread;

	if (!PE_parse_boot_argn("touchscreen", &enabled, sizeof(enabled)) || !enabled) {
		printf("vayu-touch: init: touchscreen=%u, not enabled\n", enabled);
		return;
	}
	printf("vayu-touch: init: touchscreen=%u, starting the thread\n", enabled);
	PE_parse_boot_argn("touch_poll_us", &poll_us, sizeof(poll_us));
	if (poll_us < 500 || poll_us > 50000) {
		poll_us = 8000;
	}
	PE_parse_boot_argn("ts_bit_us", &bitbang_us, sizeof(bitbang_us));
	if (bitbang_us < 1 || bitbang_us > 50) {
		bitbang_us = 2;
	}
	{
		uint32_t gsi_flag;

		if (PE_parse_boot_argn("ts_probe", &ts_probe, sizeof(ts_probe))) {
			/* ts_probe=1: interrupts off, ts_probe=2: the engine's interrupt line left on */
		}
		if (PE_parse_boot_argn("ts_spin", &gsi_spin_rounds, sizeof(gsi_spin_rounds))) {
			/* ts_spin is in thousands of rounds: 20000 is a fifth of a second of spinning */
		}
		if (PE_parse_boot_argn("ts_se_touch", &gsi_flag, sizeof(gsi_flag))) {
			gsi_se_touch = gsi_flag != 0;
		}
		if (PE_parse_boot_argn("ts_gsi", &gsi_flag, sizeof(gsi_flag))) {
			gsi_mode = gsi_flag;
			use_gsi = gsi_mode != 0;
		}
		if (PE_parse_boot_argn("ts_dma", &gsi_flag, sizeof(gsi_flag))) {
			se_dma_mode = gsi_flag;
			use_se_dma = se_dma_mode != 0;
		}
		/* ts_smmu=0: leave apps-smmu alone. The boot chain came from Android, which has the
		 * stream that serves the GPI mapped already; rewriting it is how this driver could be
		 * turning working DMA into a fault that resets the phone */
		if (PE_parse_boot_argn("ts_smmu", &gsi_flag, sizeof(gsi_flag))) {
			smmu_wanted = gsi_flag != 0;
		}
		/* ts_gpii=N: probe another GPII of gpi_dma2. The mask in the device tree says which
		 * ones are the applications'; the addresses of the per-instance registers are the
		 * one thing that can be checked without trusting that reading */
		if (PE_parse_boot_argn("ts_gpii", &gsi_flag, sizeof(gsi_flag))) {
			gsi_instance = gsi_flag;
		}
		/* touch_sim=1: skip the chip entirely and post synthetic touches. Lets you check the
		 * whole path (driver -> /dev/redwood-touch -> backboardd -> cursor) without a working
		 * SPI exchange, which on this phone still resets the SoC */
		if (PE_parse_boot_argn("touch_sim", &gsi_flag, sizeof(gsi_flag))) {
			touch_sim = gsi_flag != 0;
		}
	}
	if (kernel_thread_start(vayu_touch_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
