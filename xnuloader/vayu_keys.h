/*
 * The three buttons of the POCO X3 Pro (vayu) as the UEFI loader sees them: nothing here needs
 * XNU, a driver or an interrupt -- the PMIC arbiter and two registers on the SPMI bus.
 *
 * The hardware is the phone's and is described in xnu/files/bsd/dev/vayu_buttons.c, whose
 * constants these are, and whose readings on this phone are what they were taken from:
 *
 *   power        KPDPWR_N, bit 0 of the "real time status" of the PM8150's power-on block
 *   volume down  RESIN_N,  bit 1 of the same register
 *   volume up    GPIO6 of the PM8150, whose status bit 0 is the level of the pin (pulled up:
 *                the key pulls it low)
 *
 * All three live on the PM8150 at SPMI slave 0; the way to that bus is the SoC's PMIC arbiter
 * (version 5 on this phone: 0xc440000 "core", 0xc40a000 "cnfg", 0xe600000 "observer", and our
 * system number is 0). A read is one command word on the observer channel of the peripheral and
 * a status poll; the addresses below are the ones the kernel's driver found by asking the
 * arbiter itself (see the "buttons:" lines of a run with buttons=1).
 *
 * Only reads: nothing is written to the PMIC, which makes the phone's supplies.
 */
#ifndef XNULOADER_VAYU_KEYS_H
#define XNULOADER_VAYU_KEYS_H

#define VKEY_VOL_UP     0x01
#define VKEY_VOL_DOWN   0x02
#define VKEY_POWER      0x04
#define VKEY_ANY        (VKEY_VOL_UP | VKEY_VOL_DOWN | VKEY_POWER)

/* the arbiter, version 5 */
#define KE_ARB_CORE         0x0c440000UL
#define KE_ARB_CNFG         0x0c40a000UL
#define KE_ARB_OBSERVER     0x0e600000UL
#define KE_ARB_SYSTEM       0
#define KE_ARB_VERSION      0x000
#define KE_ARB_VERSION_5    0x50000000u
#define KE_ARB_FEATURES     0x004
#define KE_ARB_CHANNEL(n)   (0x900 + 4 * (n))
#define KE_ARB_MAX_CHANNELS 512

/* one transfer on the observer channel of a peripheral */
#define KE_OBS_COMMAND      0x00
#define KE_OBS_STATUS       0x08
#define KE_OBS_DATA0        0x18
#define KE_OBS_DATA1        0x1c
#define KE_OBS_DONE         0x01
#define KE_OBS_FAILURE      0x02
#define KE_OBS_DENIED       0x04
#define KE_OBS_DROPPED      0x08
#define KE_COMMAND_READ     (1u << 27)      /* register in [11:4], bytes - 1 in [2:0] */

/* what the arbiter's tables call the two peripherals: slave 0 and the register page */
#define KE_PON_ID           0x008           /* power-on@800 */
#define KE_GPIO_ID          0x0c5           /* pinctrl@c000, GPIO6's page (0xc500) */

#define KE_PON_STATUS       0x10            /* RT_STS, 0x810 */
#define KE_PON_KPDPWR       0x01
#define KE_PON_RESIN        0x02
#define KE_GPIO_STATUS      0x10            /* 0xc510 */
#define KE_GPIO_LEVEL       0x01

/* the debounce: a look every KE_POLL_US, and two looks in a row must agree */
#define KE_POLL_US          16000
#define KE_LOOKS            2

static struct {
	int ready;                      /* the arbiter answered and both peripherals were found */
	int failed;
	uint32_t channels;
	uint16_t pon_channel, gpio_channel;
	int raw[3];                     /* the last look, 1 = the key is down */
	int same[3];                    /* how many looks in a row have agreed */
	int held[3];                    /* what the keys say after the debounce */
	int armed[3];                   /* the key has been seen released at least once */
	const char *note;               /* what went wrong, for the screen */
} KEYS;

static inline uint32_t
ke_rd(uint64_t address)
{
	return *(volatile uint32_t *)(uintptr_t)address;
}

static inline void
ke_wr(uint64_t address, uint32_t value)
{
	*(volatile uint32_t *)(uintptr_t)address = value;
}

/* A wait of `us`, by the counter the loader already uses. */
static void
ke_delay(uint32_t us)
{
	uint64_t freq = READ_SYSREG(CNTFRQ_EL0);

	if (freq == 0) {
		for (volatile uint32_t i = 0; i < us * 8; i++) {
		}
		return;
	}
	uint64_t until = READ_SYSREG(CNTVCT_EL0) + freq * us / 1000000;
	while (READ_SYSREG(CNTVCT_EL0) < until) {
	}
}

/* One read of `count` (1 to 8) registers of the peripheral on that channel. 1 on success. */
static int
ke_spmi_read(uint16_t channel, uint8_t reg, uint8_t *bytes, uint32_t count)
{
	uint64_t base = (uint64_t)KE_ARB_OBSERVER + 0x10000UL * KE_ARB_SYSTEM + 0x80UL * channel;
	uint64_t freq = READ_SYSREG(CNTFRQ_EL0);
	uint64_t until = READ_SYSREG(CNTVCT_EL0) + (freq ? freq * 2000 / 1000000 : 1000);
	uint32_t status, data[2];

	ke_wr(base + KE_OBS_COMMAND, KE_COMMAND_READ | (uint32_t)reg << 4 | (count - 1));
	do {
		status = ke_rd(base + KE_OBS_STATUS);
	} while (!(status & KE_OBS_DONE) && READ_SYSREG(CNTVCT_EL0) < until);

	data[0] = ke_rd(base + KE_OBS_DATA0);
	data[1] = count > 4 ? ke_rd(base + KE_OBS_DATA1) : 0;
	if (!(status & KE_OBS_DONE) || (status & (KE_OBS_FAILURE | KE_OBS_DENIED | KE_OBS_DROPPED))) {
		return 0;
	}
	for (uint32_t i = 0; i < count; i++) {
		bytes[i] = (uint8_t)(data[i / 4] >> (8 * (i % 4)));
	}
	return 1;
}

/* The channel of the arbiter that carries that peripheral, preferring the one our system owns. */
static int
ke_find_channel(uint16_t id, uint16_t *out)
{
	int found = 0;

	for (uint32_t n = 0; n < KEYS.channels; n++) {
		uint32_t map = ke_rd((uint64_t)KE_ARB_CORE + KE_ARB_CHANNEL(n));
		uint32_t owner;

		if (map == 0 || ((map >> 8) & 0xfff) != id) {
			continue;
		}
		owner = ke_rd((uint64_t)KE_ARB_CNFG + 0x700 + 4 * n) & 7;
		if (!found || owner == KE_ARB_SYSTEM) {
			*out = (uint16_t)n;
			found = 1;
		}
	}
	return found;
}

/*
 * Bring the key reader up. 0 when this is not a platform whose buttons can be read: the menu
 * still works, it just waits for the host instead of the keys.
 */
static int
keys_init(void)
{
	uint32_t version, features;

	memset(&KEYS, 0, sizeof(KEYS));
	version = ke_rd(KE_ARB_CORE + KE_ARB_VERSION);
	if (version != KE_ARB_VERSION_5 && version != 0x70000000u) {
		KEYS.note = "no PMIC arbiter here";
		return 0;
	}
	features = ke_rd(KE_ARB_CORE + KE_ARB_FEATURES) & 0x7ff;
	KEYS.channels = features ? features : KE_ARB_MAX_CHANNELS;
	if (KEYS.channels > KE_ARB_MAX_CHANNELS) {
		KEYS.channels = KE_ARB_MAX_CHANNELS;
	}
	if (!ke_find_channel(KE_PON_ID, &KEYS.pon_channel)) {
		KEYS.note = "no power-on block on the SPMI bus";
		return 0;
	}
	if (!ke_find_channel(KE_GPIO_ID, &KEYS.gpio_channel)) {
		KEYS.note = "no GPIO6 on the SPMI bus";
		return 0;
	}
	KEYS.ready = 1;
	return 1;
}

/* The three keys as they are this instant; -1 where they cannot be read. */
static void
keys_look(int *power, int *vol_down, int *vol_up)
{
	uint8_t pon = 0, gpio = 0;

	*power = *vol_down = *vol_up = -1;
	if (!KEYS.ready) {
		return;
	}
	if (!ke_spmi_read(KEYS.pon_channel, KE_PON_STATUS, &pon, 1)) {
		KEYS.failed++;
		return;
	}
	*power = (pon & KE_PON_KPDPWR) != 0;
	*vol_down = (pon & KE_PON_RESIN) != 0;
	if (!ke_spmi_read(KEYS.gpio_channel, KE_GPIO_STATUS, &gpio, 1)) {
		KEYS.failed++;
		return;
	}
	*vol_up = !(gpio & KE_GPIO_LEVEL);      /* active low: the key pulls the pin down */
	KEYS.failed = 0;
}

/*
 * One look at the keys; returns the keys that went down since the last look. A key that reads
 * as held before it has ever been seen released is not believed (a pin that is not what it was
 * taken for must not turn into a key that is stuck down for the whole session).
 */
static int
keys_poll(void)
{
	int now[3], pressed = 0;

	keys_look(&now[0], &now[1], &now[2]);
	for (int i = 0; i < 3; i++) {
		if (now[i] < 0) {
			continue;       /* unreadable this time: keep what we had */
		}
		if (now[i] == KEYS.raw[i]) {
			if (KEYS.same[i] < 255) {
				KEYS.same[i]++;
			}
		} else {
			KEYS.raw[i] = now[i];
			KEYS.same[i] = 1;
		}
		if (KEYS.same[i] < KE_LOOKS || KEYS.raw[i] == KEYS.held[i]) {
			continue;
		}
		KEYS.held[i] = KEYS.raw[i];
		if (KEYS.held[i]) {
			if (!KEYS.armed[i]) {
				continue;
			}
			pressed |= 1 << i;
		} else {
			KEYS.armed[i] = 1;
		}
	}
	return pressed;
}

/* Forget where the keys are: the next press is a press even if a key was held over a run. */
static void
keys_forget(void)
{
	for (int i = 0; i < 3; i++) {
		KEYS.raw[i] = KEYS.held[i] = KEYS.armed[i] = 0;
		KEYS.same[i] = 0;
	}
}

#endif /* XNULOADER_VAYU_KEYS_H */
