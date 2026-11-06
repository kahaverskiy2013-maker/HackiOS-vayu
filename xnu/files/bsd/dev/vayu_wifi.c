/*
 * vayu_wifi.c -- the Wi-Fi of the POCO X3 Pro (WCN3990), step by step.
 *
 * The radio is an ath10k SNOC part. Its firmware is handed to the chip by the *modem* image
 * (MPSS), which serves QMI's "WLFW" service over QRTR/GLINK; the AP must say it is up through
 * SMP2P before the modem is let out of reset (Linux's order), or the modem's firmware crashes
 * with the fatal-error bit set -- which is what the first attempt showed.
 *
 *   1  reads   what the image carries in fw/: wlanmdsp.mbn and bdwlan.*
 *   2  asks    TrustZone whether it can authenticate the modem image (PAS 4), no memory passed
 *   3  says    the AP is up (SMP2P out item 0x1b7, APCS bit 14), then INIT_IMAGE / MEM_SETUP /
 *              AUTH_AND_RESET for the modem image, copying its 34 segments into modem_region@8e000000
 *   4  talks   SMEM/SMP2P (vayu_smem.c), then GLINK/QRTR and QMI WLFW (service 0x45)
 *
 * wifi=1 does step 1; wifi=2 adds step 2; wifi=3 adds step 3. Nothing is touched otherwise.
 */

#include <libkern/libkern.h>
extern vm_offset_t ml_io_map_wcomb(vm_offset_t phys_addr, vm_size_t size);
#include <pexpert/pexpert.h>
#include <sys/systm.h>
#include <sys/types.h>

/* redwood_image.c: a file of the RAM disks, "fw/NAME" of md1, else md0 */
extern const uint8_t *redwood_image_file(const char *dir, const char *name, uint64_t *size, int *disk_out);
/* vayu_adreno.c: the SCM calls behind the GPU driver's own scm() */
extern int32_t vayu_adreno_pas_is_supported(uint32_t image, int fast, uint64_t *answer);
extern int32_t vayu_adreno_pas_init_image(uint32_t image, const void *header, uint64_t *answer);
extern int32_t vayu_adreno_pas_mem_setup(uint32_t image, uint64_t address, uint64_t size, uint64_t *answer);
extern int32_t vayu_adreno_pas_auth_and_reset(uint32_t image, uint64_t *answer);
extern int32_t vayu_adreno_pas_auth_and_reset_region(uint32_t image, uint64_t address, uint64_t size, uint64_t *answer);
/* vayu_smem.c: the modem's SMP2P pair */
extern int vayu_smem_up(void);
extern void vayu_smem_watch(uint32_t ms);

#define PAS_MODEM	4		/* dt mss@4080000: qcom,pas-id = <4> */
#define MODEM_PHYS	0x8e000000u	/* dt reserved-memory modem_region@8e000000 */
#define MODEM_SIZE	0x09600000u	/* 150 MB */

static const char *const fw_names[] = {
	"wlanmdsp.mbn", "bdwlan.bin", "bdwlan.b04", "bdwlan.b71", "bdwlan.ini", "wlan_mac.bin",
};

struct vayu_elf32_phdr {
	uint32_t p_type, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_flags, p_align;
};

static void
step_firmware(void)
{
	unsigned i, found = 0;

	printf("vayu-wifi: step 1: what the image carries in fw/\n");
	for (i = 0; i < sizeof(fw_names) / sizeof(fw_names[0]); i++) {
		uint64_t size = 0;
		int disk = -1;

		if (redwood_image_file("fw", fw_names[i], &size, &disk) == NULL) {
			printf("vayu-wifi:   fw/%s: not in the image\n", fw_names[i]);
			continue;
		}
		printf("vayu-wifi:   fw/%s: %llu bytes in md%d\n", fw_names[i],
		    (unsigned long long)size, disk);
		found++;
	}
	printf("vayu-wifi: step 1: %u of %u files present\n", found,
	    (unsigned)(sizeof(fw_names) / sizeof(fw_names[0])));
}

static void
step_pas(void)
{
	uint64_t answer = 0, fast_ok, slow_ok;
	int32_t ret;

	printf("vayu-wifi: step 2: TrustZone and the modem image (PAS %d), no memory passed\n", PAS_MODEM);
	ret = vayu_adreno_pas_is_supported(PAS_MODEM, 1, &answer);
	fast_ok = (ret == 0 && answer != 0);
	printf("vayu-wifi:   fast call: ret %d, answer %llu\n", (int)ret, (unsigned long long)answer);
	ret = vayu_adreno_pas_is_supported(PAS_MODEM, 0, &answer);
	slow_ok = (ret == 0 && answer != 0);
	printf("vayu-wifi:   slow call: ret %d, answer %llu\n", (int)ret, (unsigned long long)answer);
	printf("vayu-wifi: step 2: modem image %s\n", (fast_ok || slow_ok) ?
	    "CAN be authenticated (PAS 4 supported)" : "is NOT authenticated (PAS 4 unsupported)");
}

static void
step_pas_load(void)
{
	const uint8_t *mdt;
	uint64_t size = 0, answer = 0;
	uint16_t phnum = 0, phentsize = 0;
	uint32_t phoff = 0, i, copied = 0;
	vm_offset_t region;

	printf("vayu-wifi: step 3: the modem image (PAS %d) -- THIS STARTS MPSS\n", PAS_MODEM);
	mdt = redwood_image_file("fw", "modem.mdt", &size, NULL);
	if (mdt == NULL) {
		printf("vayu-wifi: step 3: no fw/modem.mdt in the image\n");
		return;
	}
	if (size < 52 || mdt[0] != 0x7f || mdt[1] != 'E' || mdt[2] != 'L' || mdt[3] != 'F') {
		printf("vayu-wifi: step 3: fw/modem.mdt is not an ELF (%llu bytes)\n", (unsigned long long)size);
		return;
	}
	memcpy(&phoff, mdt + 28, 4);
	memcpy(&phentsize, mdt + 42, 2);
	memcpy(&phnum, mdt + 44, 2);
	printf("vayu-wifi: step 3: header %llu bytes, %u program headers of %u\n",
	    (unsigned long long)size, phnum, phentsize);
	if (phentsize < sizeof(struct vayu_elf32_phdr) ||
	    (uint64_t)phoff + (uint64_t)phnum * phentsize > size) {
		printf("vayu-wifi: step 3: the program headers do not fit the file\n");
		return;
	}

	/* the AP is up before the modem is let out -- Linux's order */
	if (vayu_smem_up() != 0) {
		printf("vayu-wifi: step 3: SMP2P up failed, going on\n");
	}

	answer = 0;
	if (vayu_adreno_pas_init_image(PAS_MODEM, mdt, &answer) != 0 || answer != 0) {
		printf("vayu-wifi: step 3: TrustZone does not take the header (%#llx)\n", (unsigned long long)answer);
		return;
	}
	printf("vayu-wifi: step 3: TrustZone took the header\n");

	answer = 0;
	if (vayu_adreno_pas_mem_setup(PAS_MODEM, MODEM_PHYS, MODEM_SIZE, &answer) != 0 || answer != 0) {
		printf("vayu-wifi: step 3: TrustZone does not take the region (%#llx)\n", (unsigned long long)answer);
		return;
	}
	printf("vayu-wifi: step 3: TrustZone took the region %#x (%#x bytes)\n", MODEM_PHYS, MODEM_SIZE);

	region = ml_io_map_wcomb(MODEM_PHYS, MODEM_SIZE);
	if (region == 0) {
		printf("vayu-wifi: step 3: the region does not map\n");
		return;
	}
	for (i = 0; i < phnum; i++) {
		struct vayu_elf32_phdr ph;
		const uint8_t *seg;
		uint64_t ssize = 0;
		char name[16];

		memcpy(&ph, mdt + phoff + i * phentsize, sizeof(ph));
		if (ph.p_type != 1 || ph.p_filesz == 0) {
			continue;
		}
		snprintf(name, sizeof(name), "modem.b%02u", i);
		seg = redwood_image_file("fw", name, &ssize, NULL);
		if (seg == NULL || ssize != ph.p_filesz) {
			printf("vayu-wifi: step 3: fw/%s: %s (needs %u bytes)\n", name,
			    seg == NULL ? "not in the image" : "wrong size", ph.p_filesz);
			return;
		}
		memcpy((void *)(region + ph.p_paddr), seg, ph.p_filesz);
		copied++;
	}
	printf("vayu-wifi: step 3: %u segments copied into %#x\n", copied, MODEM_PHYS);

	answer = 0;
	if (vayu_adreno_pas_auth_and_reset(PAS_MODEM, &answer) != 0 || answer != 0) {
		printf("vayu-wifi: step 3: the one-argument auth failed (%#llx), trying with the region\n",
		    (unsigned long long)answer);
		answer = 0;
		if (vayu_adreno_pas_auth_and_reset_region(PAS_MODEM, MODEM_PHYS, MODEM_SIZE, &answer) != 0 || answer != 0) {
			printf("vayu-wifi: step 3: TrustZone does not start the modem (%#llx)\n",
			    (unsigned long long)answer);
			return;
		}
	}
	printf("vayu-wifi: step 3: THE MODEM IS STARTED (TrustZone authenticated it and let it out of reset)\n");
	vayu_smem_watch(3000);
}

void
vayu_wifi_init(void)
{
	uint32_t on = 0, step = 0;

	if (!PE_parse_boot_argn("wifi", &on, sizeof(on)) || on == 0) {
		return;
	}
	step = on;
	PE_parse_boot_argn("wifi_step", &step, sizeof(step));
	printf("vayu-wifi: WCN3990: wifi=%u, step=%u\n", on, step);
	step_firmware();
	if (step >= 2) {
		step_pas();
	}
	if (step >= 3) {
		step_pas_load();
	}
}
