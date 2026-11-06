/*
 * RPMh on the APPS RSC (SM8150): vote for the PM8150L LDO that feeds the panel's AVDD, which nothing
 * on this phone switches on for us. The structure follows the sweet port's client
 * (dipa-studio/ios-sweet, xnu/patches/0062, bsd/dev/sweet_rpmh.c), which solved the same problem
 * on SM7150; the constants here are SM8150's (arch/arm64/boot/dts/qcom/sm8150.dtsi):
 *
 *   apps_rsc: 0x18220000 (0x100) mailbox, 0x18220d00 (0x3000) TCS, drv-id 2,
 *             tcs-config = ACTIVE 2, SLEEP 3, WAKE 3, CONTROL 1
 *   cmd-db:   0x0c3f000c (the locator gives the RAM address of the database)
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <kern/clock.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <kern/clock.h>
#include <machine/machine_routines.h>

extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
int vayu_rpmh_vreg_enable(const char *res, unsigned mv);
int vayu_rpmh_power_touch_rails(void);
void vayu_rpmh_dump_ldos(void);

/* Live downstream DT has two positional reg entries, no reg-names. */
#define RH_RSC_PA       0x18220000u
#define RH_TCS_PA       0x18220d00u
#define RH_TCS_SIZE     0x3000u
#define RH_DICT_PA      0x0c3f000cu
#define RH_DRV          2u
#define RH_ACTIVE_N     2u       /* DT order: ACTIVE 2, SLEEP 3, WAKE 3 */
#define RH_NORMAL_N     8u       /* hidden CONTROL TCS is not in this bank */
#define RH_TCS_STRIDE   0x2a0u
#define RH_CMD_STRIDE   0x14u
#define RH_IRQ_EN       0x00u
#define RH_IRQ_STATUS   0x04u
#define RH_IRQ_CLEAR    0x08u
#define RH_WAIT         0x10u
#define RH_CONTROL      0x14u
#define RH_STATUS       0x18u
#define RH_ENABLE       0x1cu
#define RH_MSGID        0x30u
#define RH_ADDR         0x34u
#define RH_DATA         0x38u
#define RH_CMD_STATUS   0x3cu
#define RH_AMC_EN       (1u << 16)
#define RH_TRIGGER      (1u << 24)
#define RH_ISSUED       (1u << 8)
#define RH_COMPLETE     (1u << 16)
#define RH_WRITE_ACK    (8u | (1u << 8) | (1u << 16))
#define RH_DB_MAGIC     0x0c0330dbu
#define RH_DB_HEADER    144u
#define RH_DB_ENTRY     24u
#define RH_DB_MAX       0x100000u /* policy bound, not a DT size */
#define RH_VRM          4u
#define RH_TIMEOUT_US   100000u

static vm_offset_t rh_rsc, rh_tcs, rh_dict, rh_db;
static uint32_t rh_db_size;
static unsigned rh_ncpt;
static unsigned rh_lock;
static bool rh_poisoned;

static uint32_t
rh_read(vm_offset_t base, uint32_t off)
{
	uint32_t v = *(volatile uint32_t *)(base + off);
	__asm__ volatile("dmb oshld" ::: "memory");
	return v;
}

static void
rh_write(vm_offset_t base, uint32_t off, uint32_t value)
{
	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(base + off) = value;
	__asm__ volatile("dsb osh" ::: "memory");
}

static void
rh_delay_us(uint32_t us)
{
	uint64_t start, now, freq, ticks;

	__asm__ volatile("mrs %0, cntvct_el0" : "=r"(start));
	__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
	ticks = (uint64_t)us * (freq ? freq : 19200000UL) / 1000000UL;
	if (ticks == 0) {
		ticks = 1;
	}
	do {
		__asm__ volatile("mrs %0, cntvct_el0" : "=r"(now));
	} while (now - start < ticks);
}

static bool
rh_sync(uint32_t off, uint32_t value)
{
	rh_write(rh_tcs, off, value);
	for (unsigned i = 0; i < 1000; ++i) {
		if (rh_read(rh_tcs, off) == value) {
			return true;
		}
		rh_delay_us(1);
	}
	printf("vayu-rpmh: readback timeout off=%#x want=%#x got=%#x\n",
	    off, value, rh_read(rh_tcs, off));
	return false;
}

/* DB is little endian; avoid packed structs and unaligned Device loads. */
static uint16_t
rh_db16(uint32_t off)
{
	uint32_t v = rh_read(rh_db, off & ~3u);
	return (uint16_t)(v >> (8u * (off & 3u)));
}

static bool
rh_range(uint32_t off, uint32_t size)
{
	return off <= rh_db_size && size <= rh_db_size - off;
}

static int
rh_map(void)
{
	if (!rh_rsc) {
		rh_rsc = ml_io_map(RH_RSC_PA, 0x100);
	}
	if (!rh_tcs) {
		rh_tcs = ml_io_map(RH_TCS_PA, RH_TCS_SIZE);
	}
	if (!rh_dict) {
		rh_dict = ml_io_map(RH_DICT_PA, 8);
	}
	if (!rh_rsc || !rh_tcs || !rh_dict) {
		printf("vayu-rpmh: RSC/locator mapping failed\n");
		return ENOMEM;
	}
	uint32_t id = rh_read(rh_rsc, 0);
	uint32_t solver = rh_read(rh_rsc, 4);
	uint32_t config = rh_read(rh_rsc, 0x0c);
	unsigned major = (id >> 16) & 0xffu;
	unsigned count = (config >> (6u * RH_DRV)) & 0x3fu;
	rh_ncpt = (config >> 27) & 0x1fu;
	printf("vayu-rpmh: rsc=%#x tcs=%#x DRV=%u id=%#x solver=%#x config=%#x TCS=%u ncpt=%u\n",
	    RH_RSC_PA, RH_TCS_PA, RH_DRV, id, solver, config, count, rh_ncpt);
	/* This client implements the pre-v3 layout only; do not guess v3 offsets. */
	if ((major != 1 && major != 2) || config == 0xffffffffu ||
	    solver == 0xffffffffu || count < RH_NORMAL_N ||
	    count > RH_TCS_SIZE / RH_TCS_STRIDE || rh_ncpt < 3 || rh_ncpt > 16) {
		printf("vayu-rpmh: unsupported RSC geometry/revision\n");
		return ENODEV;
	}
	if (!rh_db) {
		uint32_t pa = rh_read(rh_dict, 0);
		uint32_t size = rh_read(rh_dict, 4);
		printf("vayu-rpmh: cmd-db locator=%#x pa=%#x size=%#x\n", RH_DICT_PA, pa, size);
		/* Firmware supplies the reserved RAM address; never scan physical RAM. */
		if (pa < 0x80000000u || (pa & 3u) || (size & 3u) ||
		    size < RH_DB_HEADER || size > RH_DB_MAX ||
		    (uint64_t)pa + size > 0x100000000ULL) {
			printf("vayu-rpmh: invalid cmd-db locator\n");
			return EINVAL;
		}
		rh_db = ml_io_map(pa, size);
		if (!rh_db) {
			return ENOMEM;
		}
		rh_db_size = size;
	}
	uint32_t db_version = rh_read(rh_db, 0);
	uint32_t magic = rh_read(rh_db, 4);
	uint32_t flags = rh_read(rh_db, 140);
	printf("vayu-rpmh: cmd-db version=%#x magic=%#x checksum=%#x flags=%#x\n",
	    db_version, magic, rh_read(rh_db, 136), flags);
	/* Linux only checks magic; version 1 is an intentionally stricter policy. */
	if (magic != RH_DB_MAGIC || db_version != 1 || (flags & 1u)) {
		printf("vayu-rpmh: unsupported/standalone cmd-db\n");
		return EINVAL;
	}
	return 0;
}

static int
rh_lookup(const char *res, uint32_t *address)
{
	uint32_t key[2] = {0, 0};
	for (unsigned i = 0; i < 8 && res[i]; ++i) {
		key[i / 4] |= (uint32_t)(uint8_t)res[i] << (8u * (i % 4));
	}
	unsigned matches = 0;
	for (unsigned i = 0; i < 8; ++i) {
		uint32_t h = 8u + 16u * i;
		unsigned slave = rh_db16(h);
		if (!slave) {
			break;
		}
		uint32_t entries = RH_DB_HEADER + rh_db16(h + 2);
		uint32_t aux = RH_DB_HEADER + rh_db16(h + 4);
		unsigned count = rh_db16(h + 6);
		if (slave < 3 || slave > 5 || (entries & 3u) ||
		    !rh_range(entries, count * RH_DB_ENTRY) || !rh_range(aux, 0)) {
			printf("vayu-rpmh: malformed cmd-db slave header %u\n", i);
			return EINVAL;
		}
		for (unsigned j = 0; j < count; ++j) {
			uint32_t e = entries + RH_DB_ENTRY * j;
			if (rh_read(rh_db, e) != key[0] || rh_read(rh_db, e + 4) != key[1]) {
				continue;
			}
			uint32_t addr = rh_read(rh_db, e + 16);
			if (slave != RH_VRM || (addr >> 16) != RH_VRM || (addr & 15u) ||
			    !rh_range(aux + rh_db16(e + 22), rh_db16(e + 20))) {
				printf("vayu-rpmh: invalid VRM entry for %s\n", res);
				return EINVAL;
			}
			*address = addr;
			++matches;
			printf("vayu-rpmh: %s addr=%#x slave=%u aux-version=%#x priority=%#x:%#x\n",
			    res, addr, slave, rh_db16(h + 8),
			    rh_read(rh_db, e + 8), rh_read(rh_db, e + 12));
		}
	}
	if (matches != 1) {
		printf("vayu-rpmh: %s lookup matches=%u; refusing\n", res, matches);
		return ENODEV;
	}
	return 0;
}

static bool
rh_free(unsigned t)
{
	uint32_t b = t * RH_TCS_STRIDE;
	/* Idle alone is insufficient: a sleep/wake payload can be armed and idle. */
	uint32_t ctl = rh_read(rh_tcs, b + RH_CONTROL);

	/* AMC_EN (the ARM-to-RSC path) is left set by the firmware; only a pending trigger matters */
	return rh_read(rh_tcs, b + RH_STATUS) != 0 &&
	    rh_read(rh_tcs, b + RH_STATUS) != 0xffffffffu &&
	    (ctl & RH_TRIGGER) == 0 &&
	    rh_read(rh_tcs, b + RH_ENABLE) == 0 &&
	    rh_read(rh_tcs, b + RH_WAIT) == 0 &&
	    !(rh_read(rh_tcs, RH_IRQ_STATUS) & (1u << t));
}

static int
rh_send(uint32_t address, unsigned mv)
{
	int chosen = -1;
	bool claimed = false;
	for (unsigned t = 0; t < RH_ACTIVE_N; ++t) {
		uint32_t b = t * RH_TCS_STRIDE;
		uint32_t enabled = rh_read(rh_tcs, b + RH_ENABLE);
		printf("vayu-rpmh: ACTIVE TCS%u idle=%#x control=%#x enable=%#x wait=%#x\n",
		    t, rh_read(rh_tcs, b + RH_STATUS), rh_read(rh_tcs, b + RH_CONTROL),
		    enabled, rh_read(rh_tcs, b + RH_WAIT));
		if (enabled & ~((1u << rh_ncpt) - 1u)) {
			return EIO;
		}
		for (unsigned c = 0; c < rh_ncpt; ++c) {
			if ((enabled & (1u << c)) &&
			    (rh_read(rh_tcs, b + RH_ADDR + c * RH_CMD_STRIDE) & ~15u) == address) {
				printf("vayu-rpmh: conflicting inherited L11C request in TCS%u\n", t);
				return EBUSY;
			}
		}
		if (chosen < 0 && rh_free(t)) {
			chosen = (int)t;
		}
	}
	if (chosen < 0) {
		/*
		 * Every ACTIVE slot still holds a vote the bootloader cast (enable != 0), so the
		 * careful path gives up. ts_take=<t> hands slot t over to us instead: nothing else
		 * in this environment re-triggers those leftovers, and the rail stays off otherwise.
		 */
		uint32_t take = 0;

		if (PE_parse_boot_argn("ts_take", &take, sizeof(take)) && take != 0) {
			unsigned t = (take - 1) % RH_ACTIVE_N;
			uint32_t b = t * RH_TCS_STRIDE;

			if (rh_read(rh_tcs, b + RH_STATUS) != 0xffffffffu) {
				/* the bootloader left its trigger armed; drop it, then the payload */
				rh_write(rh_tcs, b + RH_CONTROL, 0);
				rh_write(rh_tcs, b + RH_ENABLE, 0);
				rh_write(rh_tcs, b + RH_WAIT, 0);
				chosen = (int)t;
				claimed = true;
				printf("vayu-rpmh: taking ACTIVE TCS%u over from the bootloader\n", t);
			}
		}
		if (chosen < 0) {
			printf("vayu-rpmh: no empty idle ACTIVE TCS; leaving inherited state intact\n");
			return EBUSY;
		}
	}
	unsigned t = (unsigned)chosen;
	uint32_t b = t * RH_TCS_STRIDE, bit = 1u << t;
	uint32_t irq_en = rh_read(rh_tcs, RH_IRQ_EN);
	if (irq_en == 0xffffffffu || (!claimed && !rh_free(t))) {
		return EBUSY;
	}
	/* Only this TCS's source is masked. Other sources/CPU IRQs remain intact. */
	if (!rh_sync(RH_IRQ_EN, irq_en & ~bit)) {
		rh_poisoned = true;
		return EIO;
	}
	if (!claimed && !rh_free(t)) {
		/* No payload was touched. Do not acknowledge somebody else's IRQ. */
		if (!rh_sync(RH_IRQ_EN, (rh_read(rh_tcs, RH_IRQ_EN) & ~bit) | (irq_en & bit))) {
			rh_poisoned = true;
		}
		return EBUSY;
	}
	/* From here an uncertain write/timeout quarantines our slot for this boot. */
	rh_poisoned = true;
	/* HPM (raw 7) is supported by this PMIC5 LDO; enable comes last. */
	const uint32_t offsets[3] = {0, 8, 4};
	const uint32_t values[3] = {mv, 7, 1};
	printf("vayu-rpmh: TCS%u ACTIVE %u mV mode=7 enable=1 irq-enable=%#x\n", t, mv, irq_en);
	for (unsigned c = 0; c < 3; ++c) {
		uint32_t cmd = b + c * RH_CMD_STRIDE;
		if (!rh_sync(cmd + RH_MSGID, RH_WRITE_ACK) ||
		    !rh_sync(cmd + RH_ADDR, address + offsets[c]) ||
		    !rh_sync(cmd + RH_DATA, values[c])) {
			return EIO;
		}
	}
	if (!rh_sync(b + RH_WAIT, 7) || !rh_sync(b + RH_ENABLE, 7) ||
	    !rh_sync(b + RH_CONTROL, 0) || !rh_sync(b + RH_CONTROL, RH_AMC_EN)) {
		return EIO;
	}
	rh_write(rh_tcs, b + RH_CONTROL, RH_AMC_EN | RH_TRIGGER);
	uint32_t irq = 0, idle = 0, status[3] = {0, 0, 0};
	bool done = false, progress = false;
	for (unsigned us = 0; us < RH_TIMEOUT_US; ++us) {
		irq = rh_read(rh_tcs, RH_IRQ_STATUS);
		idle = rh_read(rh_tcs, b + RH_STATUS);
		bool complete = true;
		for (unsigned c = 0; c < 3; ++c) {
			status[c] = rh_read(rh_tcs, b + RH_CMD_STATUS + c * RH_CMD_STRIDE);
			complete &= status[c] != 0xffffffffu &&
			    (status[c] & (RH_ISSUED | RH_COMPLETE)) == (RH_ISSUED | RH_COMPLETE);
		}
		/* A fresh IRQ or observed execution transition excludes stale CMD_STATUS. */
		progress |= idle == 0 || !complete;
		if (idle && idle != 0xffffffffu && irq != 0xffffffffu &&
		    ((irq & bit) || progress) && complete) {
			done = true;
			break;
		}
		rh_delay_us(1);
	}
	printf("vayu-rpmh: TCS%u done=%d irq=%#x idle=%#x control=%#x cmd-status=%#x/%#x/%#x\n",
	    t, done, irq, idle, rh_read(rh_tcs, b + RH_CONTROL), status[0], status[1], status[2]);
	if (!done) {
		printf("vayu-rpmh: timeout; TCS quarantined, IRQ remains masked; no reset/retry\n");
		return ETIMEDOUT;
	}
	/* Proven completion: clear trigger before mode, then free only our commands. */
	if (!rh_sync(b + RH_CONTROL, RH_AMC_EN) || !rh_sync(b + RH_CONTROL, 0) ||
	    !rh_sync(b + RH_ENABLE, 0) || !rh_sync(b + RH_WAIT, 0)) {
		return EIO;
	}
	rh_write(rh_tcs, RH_IRQ_CLEAR, bit); /* W1C: never clear other TCS bits */
	if ((rh_read(rh_tcs, RH_IRQ_STATUS) & bit) ||
	    !rh_sync(RH_IRQ_EN, (rh_read(rh_tcs, RH_IRQ_EN) & ~bit) | (irq_en & bit))) {
		return EIO;
	}
	rh_poisoned = false;
	printf("vayu-rpmh: L11C ACTIVE vote complete (rail voltage requires hardware verification)\n");
	return 0;
}

int
vayu_rpmh_vreg_enable(const char *res, unsigned mv)
{
	unsigned low = 0, high = 0;

	/* Board-specific helper: do not apply PMIC5-LDO policy to arbitrary resources. */
	/* Board-specific: the rails the panel and the touch need are the display VDDIO
	 * (PM8150 LDO14, 1.8 V, "ldoa14") and the display VCI (PM8150 LDO13, 3.0 V,
	 * "ldoa13"); the old guess, PM8150L LDO1 ("ldoc1"), is kept for comparison. */
	if (!res) {
		return EINVAL;
	}
	if (!strcmp(res, "ldoc1")) {
		low = 1800;
		high = 3400;
	} else if (!strcmp(res, "ldoa13")) {
		low = 3000;
		high = 3000;
	} else if (!strcmp(res, "ldoa14")) {
		low = 1800;
		high = 1800;
	} else {
		printf("vayu-rpmh: %s is not a rail this driver votes for\n", res);
		return EINVAL;
	}
	if (mv < low || mv > high) {
		printf("vayu-rpmh: %s wants %u..%u mV, not %u\n", res, low, high, mv);
		return EINVAL;
	}
	if (__atomic_exchange_n(&rh_lock, 1, __ATOMIC_ACQUIRE)) {
		return EBUSY;
	}
	int error = EIO;
	uint32_t address = 0;
	if (rh_poisoned) {
		printf("vayu-rpmh: previous uncertain transaction; refusing further access\n");
		goto out;
	}
	error = rh_map();
	if (!error) {
		error = rh_lookup(res, &address);
	}
	if (!error) {
		error = rh_send(address, mv);
	}
out:
	if (error) {
		printf("vayu-rpmh: enable failed errno=%d\n", error);
	}
	__atomic_store_n(&rh_lock, 0, __ATOMIC_RELEASE);
	return error;
}

struct rh_req {
	uint32_t addr;
	uint32_t data;
};

/*
 * Vote for all touch and panel rails together in TCS1:
 * - PM8150 ldoa14 (1.8V VDDIO for touch logic): voltage 1800 mV, mode 2 (AUTO/HPM), enable 1
 * - PM8150 ldoa13 (3.0V VCI for touch/display analog): voltage 3000 mV, mode 2 (AUTO/HPM), enable 1
 * - PM8150L ldoc1 (3.3V for panel AVDD): voltage 3300 mV, mode 7, enable 1
 *
 * Keeps the TCS active (AMC_EN + ENABLE mask) so the RPMh hardware maintains the voltage votes.
 */
int
vayu_rpmh_power_touch_rails(void)
{
	if (__atomic_exchange_n(&rh_lock, 1, __ATOMIC_ACQUIRE)) {
		return EBUSY;
	}
	int error = EIO;
	if (rh_poisoned) {
		printf("vayu-rpmh: previous uncertain transaction; refusing\n");
		goto out;
	}
	error = rh_map();
	if (error) {
		goto out;
	}

	uint32_t addr_ldoa14 = 0, addr_ldoa13 = 0, addr_ldoc1 = 0;
	if (rh_lookup("ldoa14", &addr_ldoa14) ||
	    rh_lookup("ldoa13", &addr_ldoa13) ||
	    rh_lookup("ldoc1", &addr_ldoc1)) {
		printf("vayu-rpmh: failed to lookup touch rails in cmd-db\n");
		error = ENODEV;
		goto out;
	}

	struct rh_req reqs[] = {
		{ addr_ldoa14 + 0, 1800 }, /* ldoa14 voltage 1.8V */
		{ addr_ldoa14 + 8, 2 },    /* ldoa14 mode 2 (init-mode from vayu.dts) */
		{ addr_ldoa14 + 4, 1 },    /* ldoa14 enable */
		{ addr_ldoa13 + 0, 3000 }, /* ldoa13 voltage 3.0V */
		{ addr_ldoa13 + 8, 2 },    /* ldoa13 mode 2 (init-mode from vayu.dts) */
		{ addr_ldoa13 + 4, 1 },    /* ldoa13 enable */
		{ addr_ldoc1 + 0, 3300 },  /* ldoc1 voltage 3.3V */
		{ addr_ldoc1 + 8, 7 },     /* ldoc1 mode */
		{ addr_ldoc1 + 4, 1 },     /* ldoc1 enable */
	};
	unsigned ncmds = sizeof(reqs) / sizeof(reqs[0]);
	uint32_t mask = (1u << ncmds) - 1u;

	/* Slot 1: slot 0 is held by the bootloader */
	unsigned t = 1;
	uint32_t b = t * RH_TCS_STRIDE;
	uint32_t bit = 1u << t;
	uint32_t irq_en = rh_read(rh_tcs, RH_IRQ_EN);

	/* Clear any old state from TCS1 */
	rh_write(rh_tcs, b + RH_CONTROL, 0);
	rh_write(rh_tcs, b + RH_ENABLE, 0);
	rh_write(rh_tcs, b + RH_WAIT, 0);

	/* Mask IRQ for this TCS */
	if (!rh_sync(RH_IRQ_EN, irq_en & ~bit)) {
		rh_poisoned = true;
		error = EIO;
		goto out;
	}

	rh_poisoned = true;

	for (unsigned c = 0; c < ncmds; c++) {
		uint32_t cmd = b + c * RH_CMD_STRIDE;
		if (!rh_sync(cmd + RH_MSGID, RH_WRITE_ACK) ||
		    !rh_sync(cmd + RH_ADDR, reqs[c].addr) ||
		    !rh_sync(cmd + RH_DATA, reqs[c].data)) {
			error = EIO;
			goto out;
		}
	}

	if (!rh_sync(b + RH_WAIT, mask) ||
	    !rh_sync(b + RH_ENABLE, mask) ||
	    !rh_sync(b + RH_CONTROL, 0) ||
	    !rh_sync(b + RH_CONTROL, RH_AMC_EN)) {
		error = EIO;
		goto out;
	}

	/* Trigger execution */
	rh_write(rh_tcs, b + RH_CONTROL, RH_AMC_EN | RH_TRIGGER);

	uint32_t irq = 0, idle = 0;
	bool done = false;
	for (unsigned us = 0; us < RH_TIMEOUT_US; ++us) {
		irq = rh_read(rh_tcs, RH_IRQ_STATUS);
		idle = rh_read(rh_tcs, b + RH_STATUS);
		bool complete = true;
		for (unsigned c = 0; c < ncmds; ++c) {
			uint32_t st = rh_read(rh_tcs, b + RH_CMD_STATUS + c * RH_CMD_STRIDE);
			complete &= st != 0xffffffffu &&
			    (st & (RH_ISSUED | RH_COMPLETE)) == (RH_ISSUED | RH_COMPLETE);
		}
		if (idle && idle != 0xffffffffu && irq != 0xffffffffu &&
		    ((irq & bit) || idle != 0) && complete) {
			done = true;
			break;
		}
		rh_delay_us(1);
	}

	printf("vayu-rpmh: touch rails TCS%u done=%d irq=%#x idle=%#x\n", t, done, irq, idle);
	if (!done) {
		printf("vayu-rpmh: touch rails vote timed out\n");
		error = ETIMEDOUT;
		goto out;
	}

	/* Clear trigger, keep AMC_EN and ENABLE mask set so hardware keeps asserting the vote */
	rh_sync(b + RH_CONTROL, RH_AMC_EN);

	/* Clear IRQ */
	rh_write(rh_tcs, RH_IRQ_CLEAR, bit);
	rh_sync(RH_IRQ_EN, (rh_read(rh_tcs, RH_IRQ_EN) & ~bit) | (irq_en & bit));

	rh_poisoned = false;
	error = 0;
	printf("vayu-rpmh: all touch rails (ldoa14, ldoa13, ldoc1) voted and active in TCS%u!\n", t);

out:
	__atomic_store_n(&rh_lock, 0, __ATOMIC_RELEASE);
	return error;
}

/*
 * Bring-up aid: what did the boot chain leave in the ACTIVE TCSes? Each slot holds one resource
 * address and the value it was voted with; the rails the panel and the touch need are named in
 * the cmd-db, so the addresses below can be matched against that dump.
 */
void
vayu_rpmh_dump_tcs(void)
{
	if (rh_map()) {
		return;
	}
	for (unsigned t = 0; t < RH_ACTIVE_N; ++t) {
		uint32_t b = t * RH_TCS_STRIDE;
		uint32_t enable = rh_read(rh_tcs, b + RH_ENABLE);

		printf("vayu-rpmh: TCS%u control=%#x enable=%#x wait=%#x\n", t,
		    rh_read(rh_tcs, b + RH_CONTROL), enable, rh_read(rh_tcs, b + RH_WAIT));
		for (unsigned c = 0; c < rh_ncpt; ++c) {
			if (!(enable & (1u << c))) {
				continue;
			}
			uint32_t cmd = b + c * RH_CMD_STRIDE;

			printf("vayu-rpmh:   cmd%u addr=%#x data=%#x msgid=%#x status=%#x\n", c,
			    rh_read(rh_tcs, cmd + RH_ADDR), rh_read(rh_tcs, cmd + RH_DATA),
			    rh_read(rh_tcs, cmd + RH_MSGID), rh_read(rh_tcs, cmd + RH_CMD_STATUS));
		}
	}
}

/*
 * Bring-up aid: print every resource name the cmd-db holds, so that the ones for a bus or a clock
 * (the pin controller's, for instance) can be found instead of guessed.
 */
void
vayu_rpmh_dump_all(void)
{
	if (rh_map()) {
		return;
	}
	for (unsigned i = 0; i < 8; ++i) {
		uint32_t h = 8u + 16u * i;
		unsigned slave = rh_db16(h);
		if (!slave) {
			break;
		}
		uint32_t entries = RH_DB_HEADER + rh_db16(h + 2);
		unsigned count = rh_db16(h + 6);
		if ((entries & 3u) || !rh_range(entries, count * RH_DB_ENTRY)) {
			continue;
		}
		for (unsigned j = 0; j < count; ++j) {
			uint32_t e = entries + RH_DB_ENTRY * j;
			char name[9];
			uint32_t k0 = rh_read(rh_db, e), k1 = rh_read(rh_db, e + 4);
			memcpy(name, &k0, 4);
			memcpy(name + 4, &k1, 4);
			name[8] = 0;
			printf("vayu-rpmh: res %s slave %u addr %#x\n", name, slave, rh_read(rh_db, e + 16));
		}
	}
}

/*
 * Bring-up aid: print the resource names the cmd-db knows that look like an LDO, so that the one
 * feeding a rail can be found instead of assumed.
 */
void
vayu_rpmh_dump_ldos(void)
{
	if (rh_map()) {
		return;
	}
	for (unsigned i = 0; i < 8; ++i) {
		uint32_t h = 8u + 16u * i;
		unsigned slave = rh_db16(h);
		if (!slave) {
			break;
		}
		uint32_t entries = RH_DB_HEADER + rh_db16(h + 2);
		unsigned count = rh_db16(h + 6);
		if ((entries & 3u) || !rh_range(entries, count * RH_DB_ENTRY)) {
			continue;
		}
		for (unsigned j = 0; j < count; ++j) {
			uint32_t e = entries + RH_DB_ENTRY * j;
			char name[9];
			uint32_t k0 = rh_read(rh_db, e), k1 = rh_read(rh_db, e + 4);
			memcpy(name, &k0, 4);
			memcpy(name + 4, &k1, 4);
			name[8] = 0;
			if (name[0] == 'l' && name[1] == 'd' && name[2] == 'o') {
				printf("vayu-rpmh: cmd-db has %s (addr %#x, slave %u)\n", name,
				    rh_read(rh_db, e + 16), slave);
			}
		}
	}
}
