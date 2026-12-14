/*
 * Host preview of the loader's boot menu: the real drawing code of ui.h and bootmenu.h, with the
 * few things they touch stubbed out, rendered to a PPM so the layout can be looked at without a
 * phone. Not part of the build.
 */
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>
#include <sys/mman.h>

typedef uint32_t efi_status;
#define EFI_ERROR(s) ((s) != 0)
#define AllocateAnyPages 0
#define EfiLoaderData 1

struct fake_bs {
	efi_status (*allocate_pages)(int, int, uint64_t, uint64_t *);
	void (*stall)(uint64_t);
};
struct fake_rt {
	void (*reset_system)(int, int, uint64_t, void *);
};
struct fake_st {
	struct fake_bs *bs;
	struct fake_rt *rt;
};
static void *BS_raw, *ST_raw;
#define BS ((struct fake_bs *)BS_raw)
#define ST ((struct fake_st *)ST_raw)

static uint64_t fake_counter = 1;
#define READ_SYSREG(x) (fake_counter++)

static void
flush_dcache(uint64_t start, uint64_t end)
{
	(void)start;
	(void)end;
}

static int
str_eq(const char *a, const char *b)
{
	return strcmp(a, b) == 0;
}

static void
print(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
}

/* the loader's own state, as much as the menu looks at */
struct payload_info {
	const void *kernel;
	void *ramdisk;
	uint32_t ramdisk_size;
	const char *cmdline;
	uint64_t checkpoint, forced_base, resident_rd;
	int usb_mode;
};
static uint64_t resident_rd_size;
static int run_called;
static void run_kernel(int a, uint64_t b) { (void)a; (void)b; run_called = 1; }
static void reboot(void) {}
static int64_t psci_call(uint64_t a, uint64_t b, uint64_t c, uint64_t d)
{ (void)a; (void)b; (void)c; (void)d; return 0; }
static int parse_payload(struct payload_info *pi, int verbose)
{
	(void)verbose;
	memset(pi, 0, sizeof(*pi));
	pi->kernel = (const void *)1;
	return 1;
}
struct platform { const char *name; };
static struct platform vayu_platform = { "vayu - POCO X3 Pro" };
#define PLAT (&vayu_platform)
static struct { uint64_t base; uint32_t width, height, stride; } SCREEN;

static struct { uint64_t image_size; } SYSIMG = { 2491183104ULL };
static int sysimg_open(void) { return 1; }
static const void *store_find(const char *name) { (void)name; return (const void *)1; }

#include "../ui.h"
#include "../xnuloader/bootmenu.h"

static void
write_ppm(const char *path)
{
	FILE *f = fopen(path, "wb");
	fprintf(f, "P6\n%u %u\n255\n", SCREEN.width, SCREEN.height);
	for (uint32_t y = 0; y < SCREEN.height; y++) {
		for (uint32_t x = 0; x < SCREEN.width; x++) {
			uint32_t p = *(uint32_t *)(uintptr_t)(SCREEN.base + (uint64_t)y * SCREEN.stride + (uint64_t)x * 4);
			unsigned char rgb[3] = { (unsigned char)((p >> 16) & 0xff), (unsigned char)((p >> 8) & 0xff),
						 (unsigned char)(p & 0xff) };
			fwrite(rgb, 1, 3, f);
		}
	}
	fclose(f);
}

int
main(int argc, char **argv)
{
	int root = argc > 1 ? atoi(argv[1]) : 1;
	int boot = argc > 2 ? atoi(argv[2]) : 1;
	int confirm = argc > 3 ? atoi(argv[3]) : 0;
	int selected = argc > 4 ? atoi(argv[4]) : 0;

	/* the key reader touches the PMIC arbiter's registers: give them a page that reads as zero */
	if (mmap((void *)0x0c400000, 0x400000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0)
	    == MAP_FAILED) {
		perror("mmap");
		return 1;
	}
	BS_raw = calloc(1, sizeof(struct fake_bs));
	ST_raw = calloc(1, sizeof(struct fake_st));
	SCREEN.width = 1080;
	SCREEN.height = 2400;
	SCREEN.stride = SCREEN.width * 4;
	SCREEN.base = (uint64_t)(uintptr_t)calloc((size_t)SCREEN.stride, SCREEN.height);

	menu_begin();
	MENU.boot_present = boot;
	MENU.root_present = root;
	MENU.root_size = root ? 2491183104ULL : 0;
	MENU.selected = selected;
	MENU.confirm_power = confirm;
	menu_draw();

	write_ppm("menu.ppm");
	printf("menu.ppm written: %ux%u\n", SCREEN.width, SCREEN.height);
	return 0;
}
