/*
 * The boot overlay, drawn by the kernel itself: a translucent block with the last lines of the
 * kernel log, and a progress bar flush with the bottom edge of the panel.
 *
 * The firmware (and the loader) leave the panel lit with whatever picture is already on it, and
 * the boot video memory is still the scanout buffer, so the kernel can write on top of that
 * picture: nothing here initialises a display. The pixels under the overlay are remembered once,
 * which is what lets every redraw start from the real picture instead of darkening it again.
 *
 * The thread that redraws runs once a second for as long as the system is up, so the log block
 * stays live after the boot; the bar is removed once the desktop is reported as started.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <vm/vm_kern.h>
#include <vm/vm_map.h>
#include <pexpert/pexpert.h>
#include <pexpert/boot.h>
#include <machine/machine_routines.h>

vm_offset_t ml_io_map_wcomb(vm_offset_t phys_addr, vm_size_t size);

extern unsigned char iso_font[256 * 16];
extern char loader_log[];
extern uint32_t loader_log_len;
void loader_log_window(char *out, uint32_t outsz);     /* loader_return.c */

#define UI_MARGIN       12
#define UI_BAR_H        12
#define UI_PANEL_H      236
#define UI_SCALE        2
#define UI_LINE_H       (16 * UI_SCALE)
#define UI_LOG_LINES    6

#define ARGB(a, r, g, b) ((uint32_t)(a) << 24 | (uint32_t)(r) << 16 | (uint32_t)(g) << 8 | (uint32_t)(b))

static uint8_t *ui_fb;
static uint32_t ui_w, ui_h, ui_stride;
static uint32_t ui_panel_x, ui_panel_y, ui_panel_w, ui_panel_h, ui_bar_y;
static uint32_t *ui_snap;
static int ui_ready, ui_painted, ui_bar_gone;
static uint32_t ui_last_permille = 0xffffffffu;
static uint32_t ui_last_log_hash;
static char ui_stage[64];
/* SpringBoard's unlock/fallback diagnostics can be tens of kilobytes behind
 * the tail once launchd and the system services start logging. */
static char ui_log[65536];
static thread_call_t ui_call;

static inline volatile uint32_t *
ui_at(int32_t x, int32_t y)
{
	return (volatile uint32_t *)(ui_fb + (uint64_t)y * ui_stride + (uint64_t)x * 4);
}

static void
ui_px(int32_t x, int32_t y, uint32_t argb)
{
	if (x < 0 || y < 0 || (uint32_t)x >= ui_w || (uint32_t)y >= ui_h) {
		return;
	}
	*ui_at(x, y) = argb;
}

static void
ui_rect(int32_t x, int32_t y, int32_t w, int32_t h, uint32_t argb)
{
	for (int32_t j = 0; j < h; j++) {
		for (int32_t i = 0; i < w; i++) {
			ui_px(x + i, y + j, argb);
		}
	}
}

static void
ui_blend(int32_t x, int32_t y, int32_t w, int32_t h, uint32_t argb, uint32_t alpha)
{
	uint32_t sa = (argb >> 24) * alpha / 255;
	uint32_t sr = (argb >> 16) & 0xff, sg = (argb >> 8) & 0xff, sb = argb & 0xff;

	for (int32_t j = 0; j < h; j++) {
		for (int32_t i = 0; i < w; i++) {
			int32_t px = x + i, py = y + j;
			volatile uint32_t *p;

			if (px < 0 || py < 0 || (uint32_t)px >= ui_w || (uint32_t)py >= ui_h || sa == 0) {
				continue;
			}
			p = ui_at(px, py);
			{
				uint32_t d = *p;
				uint32_t dr = (d >> 16) & 0xff, dg = (d >> 8) & 0xff, db = d & 0xff;
				uint32_t r = (sr * sa + dr * (255 - sa)) / 255;
				uint32_t g = (sg * sa + dg * (255 - sa)) / 255;
				uint32_t b = (sb * sa + db * (255 - sa)) / 255;

				*p = 0xff000000u | r << 16 | g << 8 | b;
			}
		}
	}
}

static void
ui_glyph(int32_t x, int32_t y, unsigned char c, uint32_t argb)
{
	const unsigned char *g = iso_font + (unsigned)c * 16;

	for (int row = 0; row < 16; row++) {
		unsigned bits = g[row];
		for (int col = 0; col < 8; col++) {
			if (bits & (1u << col)) {
				ui_rect(x + col * UI_SCALE, y + row * UI_SCALE, UI_SCALE, UI_SCALE, argb);
			}
		}
	}
}

static void
ui_text(int32_t x, int32_t y, const char *s, uint32_t argb)
{
	for (; s && *s; s++) {
		if (*s >= 32) {
			ui_glyph(x, y, (unsigned char)*s, argb);
		}
		x += 8 * UI_SCALE;
	}
}

static int32_t
ui_width(const char *s)
{
	int32_t n = 0;

	for (; s && *s; s++) {
		n++;
	}
	return n * 8 * UI_SCALE;
}

static void
ui_save(int32_t x, int32_t y, int32_t w, int32_t h, uint32_t *dst)
{
	for (int32_t j = 0; j < h; j++) {
		for (int32_t i = 0; i < w; i++) {
			*dst++ = *ui_at(x + i, y + j);
		}
	}
}

static void
ui_restore(int32_t x, int32_t y, int32_t w, int32_t h, const uint32_t *src)
{
	for (int32_t j = 0; j < h; j++) {
		for (int32_t i = 0; i < w; i++) {
			*ui_at(x + i, y + j) = *src++;
		}
	}
}

static int
ui_has(const char *hay, const char *needle)
{
	for (const char *p = hay; *p; p++) {
		const char *a = p, *b = needle;
		while (*a && *b && *a == *b) {
			a++;
			b++;
		}
		if (*b == 0) {
			return 1;
		}
	}
	return 0;
}

static uint32_t
ui_hash(const char *s)
{
	uint32_t h = 2166136261u;

	for (; s && *s; s++) {
		h = (h ^ (unsigned char)*s) * 16777619u;
	}
	return h;
}

/* Which stage the log says we are in, and how far the bar should be. */
static uint32_t
ui_progress(const char *s, const char **stage)
{
	static const struct { const char *word; uint32_t permille; const char *name; } marks[] = {
		{ "Darwin Kernel Version", 60,   "Starting the kernel" },
		{ "vm_page_bootstrap",     140,  "Bringing up memory" },
		{ "IOPlatformExpert",      260,  "Starting the platform" },
		{ "IOService",             380,  "Matching the drivers" },
		{ "BSD root",              560,  "Mounting the root filesystem" },
		{ "launchd",               760,  "Starting launchd" },
		{ "WindowServer",          900,  "Starting the window server" },
		/* The kernel log records the actual SpringBoard exec before the userland
		 * unlock marker is available.  Use it to remove the boot overlay at the
		 * first real desktop process; otherwise the stale launchd panel remains
		 * on screen and the display is powered down after three frames. */
		{ "SpringBoard.app/SpringBoard", 1000, "Desktop" },
		/* This line is written by our SpringBoard injection into the kernel log. The
		 * backboardd systemShellDidFinishLaunching os_log is not always present in the
		 * kernel's short log window, so using it can leave the overlay up forever. */
		{ "redwood: unlock:",       1000, "Desktop" },
	};
	uint32_t best = 40;

	*stage = "Starting the kernel";
	for (unsigned i = 0; i < sizeof(marks) / sizeof(marks[0]); i++) {
		if (ui_has(s, marks[i].word)) {
			best = marks[i].permille;
			*stage = marks[i].name;
		}
	}
	return best;
}

static void
ui_draw(uint32_t permille, const char *stage, const char *log)
{
	char pct[8];
	int32_t y = ui_panel_y + 12;

	ui_restore(ui_panel_x, ui_panel_y, ui_panel_w, ui_panel_h, ui_snap);
	if (!ui_bar_gone) {
		ui_restore(0, ui_bar_y, ui_w, UI_BAR_H, ui_snap + (uint64_t)ui_panel_w * ui_panel_h);
	}

	ui_blend(ui_panel_x, ui_panel_y, ui_panel_w, ui_panel_h, ARGB(255, 4, 6, 10), 175);
	ui_rect(ui_panel_x, ui_panel_y, ui_panel_w, 2, ARGB(255, 70, 90, 115));

	ui_text(ui_panel_x + 18, y, stage, ARGB(255, 235, 241, 248));
	pct[0] = (char)('0' + (permille / 100) / 10 % 10);
	pct[1] = (char)('0' + (permille / 100) % 10);
	pct[2] = '%';
	pct[3] = 0;
	if (pct[0] == '0') {
		pct[0] = ' ';
	}
	ui_text(ui_panel_x + (int32_t)ui_panel_w - 18 - ui_width(pct), y, pct, ARGB(255, 84, 180, 255));

	y += 40;
	if (log) {
		/* Keep every line inside the panel: the kernel's own lines are longer than it is. */
		const int maxch = (int)((ui_panel_w - 36) / (8 * UI_SCALE));

		for (int line = 0; line < UI_LOG_LINES && *log; line++) {
			char buf[128];
			int n = 0;

			while (*log && *log != '\n' && n < maxch) {
				char c = *log++;
				if (c != '\r') {
					buf[n++] = (c >= 0x20 && c < 0x7f) ? c : '.';
				}
			}
			if (*log == '\n') {
				log++;
			}
			buf[n] = 0;
			if (n == 0 && *log == 0) {
				break;
			}
			ui_text(ui_panel_x + 18, y, buf, line + 1 == UI_LOG_LINES ? ARGB(255, 225, 235, 245) :
			    ARGB(255, 150, 166, 186));
			y += UI_LINE_H;
		}
	}

	if (!ui_bar_gone) {
		int32_t fill = (int32_t)((uint64_t)ui_w * permille / 1000);

		ui_rect(0, ui_bar_y, ui_w, UI_BAR_H, ARGB(255, 20, 26, 34));
		if (fill > 0) {
			ui_rect(0, ui_bar_y, fill, UI_BAR_H, ARGB(255, 80, 175, 255));
		}
	}
}

static int
ui_init(void)
{
	uint64_t bytes, va = 0;
	kern_return_t kr;
	uint64_t base = PE_state.video.v_baseAddr;

	if (base == 0 || PE_state.video.v_width == 0 || PE_state.video.v_rowBytes == 0) {
		return 0;
	}
	ui_w = PE_state.video.v_width;
	ui_h = PE_state.video.v_height;
	ui_stride = PE_state.video.v_rowBytes;
	ui_panel_x = UI_MARGIN;
	ui_panel_w = ui_w - 2 * UI_MARGIN;
	ui_panel_h = UI_PANEL_H;
	ui_panel_y = ui_h - UI_BAR_H - UI_MARGIN - ui_panel_h;
	ui_bar_y = ui_h - UI_BAR_H;

	/*
	 * Only the rows the overlay covers are mapped. The IO submap the kernel keeps for device
	 * memory is 8 MB and the whole panel is 10 MB: mapping all of it does not come back.
	 */
	{
		vm_offset_t win = ml_io_map_wcomb((vm_offset_t)(base + (uint64_t)ui_panel_y * ui_stride),
		    (vm_size_t)(ui_h - ui_panel_y) * ui_stride);

		if (win == 0) {
			printf("vayu-bootui: cannot map the framebuffer\n");
			return 0;
		}
		ui_fb = (uint8_t *)(uintptr_t)(win - (uint64_t)ui_panel_y * ui_stride);
	}

	bytes = ((uint64_t)ui_panel_w * ui_panel_h + (uint64_t)ui_w * UI_BAR_H) * 4;
	kr = kernel_memory_allocate(kernel_map, &va, bytes, 0, KMA_ZERO, VM_KERN_MEMORY_BSD);
	if (kr != KERN_SUCCESS) {
		printf("vayu-bootui: no snapshot memory (%d)\n", kr);
		return 0;
	}
	ui_snap = (uint32_t *)(uintptr_t)va;
	ui_save(ui_panel_x, ui_panel_y, ui_panel_w, ui_panel_h, ui_snap);
	ui_save(0, ui_bar_y, ui_w, UI_BAR_H, ui_snap + (uint64_t)ui_panel_w * ui_panel_h);
	ui_ready = 1;
	ui_painted = 0;
	printf("vayu-bootui: the overlay is up (%ux%u)\n", ui_w, ui_h);
	return 1;
}

static void
ui_watch(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	uint64_t deadline;
	const char *stage = "Starting the kernel";
	uint32_t permille = 40, hash;

	if (ui_ready || ui_init()) {
		loader_log_window(ui_log, sizeof(ui_log));
		permille = ui_progress(ui_log, &stage);
		if (permille >= 1000) {
			/* Restore both areas we painted and stop polling.  Merely hiding the bar
			 * leaves the saved Apple-logo panel over SpringBoard forever. */
			printf("vayu-bootui: SpringBoard launched; restoring boot overlay\n");
			ui_restore(ui_panel_x, ui_panel_y, ui_panel_w, ui_panel_h, ui_snap);
			ui_restore(0, ui_bar_y, ui_w, UI_BAR_H, ui_snap + (uint64_t)ui_panel_w * ui_panel_h);
			__asm__ volatile("dsb sy" ::: "memory");
			ui_painted = 0;
			return;
		}
		hash = ui_hash(ui_log);
		if (permille >= 1000 && !ui_bar_gone) {
			ui_bar_gone = 1;
			ui_last_log_hash = 0;
			ui_last_permille = 0xffffffffu;
		}
		if (!ui_painted || hash != ui_last_log_hash || permille != ui_last_permille) {
			ui_draw(permille, stage, ui_log);
			ui_last_log_hash = hash;
			ui_last_permille = permille;
			ui_painted = 1;
		}
	}
	clock_interval_to_deadline(1, NSEC_PER_SEC, &deadline);
	thread_call_enter_delayed(ui_call, deadline);
}

void
redwood_bootui_start(void)
{
	if (ui_call != NULL) {
		return;
	}
	ui_call = thread_call_allocate(ui_watch, NULL);
	if (ui_call != NULL) {
		thread_call_enter(ui_call);
	}
}
