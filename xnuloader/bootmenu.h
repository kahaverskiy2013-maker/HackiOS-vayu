/*
 * The screen the loader shows while it waits for the computer: what is loaded, what is missing,
 * and the three things one can do with the phone itself -- boot iOS, go back to Android, power
 * off. Volume up/down move, the power key chooses (see vayu_keys.h).
 *
 * The font is XNU's 8x16 console font, which is ASCII only: the screen speaks English.
 *
 * Everything here draws into the framebuffer the firmware reported (SCREEN) with the primitives
 * of ui.h, so there is one font table and one way of blending.
 */
#ifndef XNULOADER_BOOTMENU_H
#define XNULOADER_BOOTMENU_H

#include "../ui.h"
#include "vayu_keys.h"

#define MENU_BOOT       0
#define MENU_ANDROID    1
#define MENU_POWER_OFF  2
#define MENU_ITEMS      3

#define MENU_NO_ACTION  0
#define MENU_BOOT_NOW   1
#define MENU_TO_ANDROID 2
#define MENU_OFF        3

#define MENU_AUTOBOOT_SECONDS 15

#define UI_LINE_H2 (16 * 2)
#define UI_LINE_H3 (16 * 3)

static const char *const menu_labels[MENU_ITEMS] = {
	"Boot iOS",
	"Reboot to Android",
	"Power off",
};

static const char *const menu_subtitles[MENU_ITEMS] = {
	"Launch iOS 16.5 (XNU)",
	"Restore stock Android boot",
	"Shut down device safely",
};

static struct {
	int started;
	int selected;
	int prev_selected;
	int confirm_power;
	int confirm_android;
	int android_boot_stored;       /* the stock boot image is in cust, so Android can come back */
	int needs_redraw;
	int dirty_items;                /* partial redraw: only the menu items band */
	int dirty_countdown;            /* partial redraw: only the countdown band */
	int boot_present;               /* a payload is staged in memory (kernel + cmdline) */
	int root_present;               /* a root image is in RAM or on the phone */
	int root_on_flash;              /* ... on the phone (darwin): it is copied into RAM at boot */
	uint64_t root_size;
	uint64_t autoboot_polls;        /* polls left before iOS starts by itself, 0 = never */
	int bg_drawn;                   /* the background and the title are already on the panel */
} MENU;

/* ---- little helpers ------------------------------------------------------------------------ */

static uint32_t
menu_isqrt(uint32_t n)
{
	uint32_t x = 0, bit = 1u << 30;

	while (bit > n) {
		bit >>= 2;
	}
	while (bit != 0) {
		if (n >= x + bit) {
			n -= x + bit;
			x = (x >> 1) + bit;
		} else {
			x >>= 1;
		}
		bit >>= 2;
	}
	return x;
}

static uint32_t
menu_lerp_color(uint32_t c0, uint32_t c1, int32_t num, int32_t den)
{
	if (den <= 0 || num <= 0) {
		return c0;
	}
	if (num >= den) {
		return c1;
	}
	int32_t r0 = (int32_t)((c0 >> 16) & 0xff), g0 = (int32_t)((c0 >> 8) & 0xff), b0 = (int32_t)(c0 & 0xff);
	int32_t r1 = (int32_t)((c1 >> 16) & 0xff), g1 = (int32_t)((c1 >> 8) & 0xff), b1 = (int32_t)(c1 & 0xff);
	uint32_t r = (uint32_t)(r0 + (r1 - r0) * num / den);
	uint32_t g = (uint32_t)(g0 + (g1 - g0) * num / den);
	uint32_t b = (uint32_t)(b0 + (b1 - b0) * num / den);

	return UI_ARGB(255, r, g, b);
}

static void
menu_text_center(int32_t y, const char *text, uint32_t argb, int scale)
{
	int32_t w = ui_text_width(text, scale);

	ui_text((int32_t)(UI.width / 2) - w / 2, y, text, argb, scale);
}

/* "1 234" with no printf of this toolchain: megabytes, kilobytes, megabytes as they are asked. */
static void
menu_amount(char *out, uint64_t bytes, int megabytes)
{
	char digits[24];
	int n = 0;

	if (megabytes) {
		bytes = (bytes + (1u << 20) - 1) >> 20;
	}
	if (bytes == 0) {
		digits[n++] = '0';
	}
	while (bytes > 0 && n < (int)sizeof(digits)) {
		digits[n++] = (char)('0' + bytes % 10);
		bytes /= 10;
	}
	int o = 0;
	for (int i = n - 1; i >= 0; i--) {
		out[o++] = digits[i];
		if (i > 0 && i % 3 == 0) {
			out[o++] = ' ';
		}
	}
	out[o] = 0;
}

static void
menu_join(char *out, size_t size, const char *a, const char *b, const char *c)
{
	size_t o = 0;

	for (const char *parts[3] = { a, b, c }, **p = parts; p < parts + 3; p++) {
		for (const char *s = *p; s != NULL && *s != 0 && o + 1 < size; s++) {
			out[o++] = *s;
		}
	}
	out[o] = 0;
}

/* ---- the screen ---------------------------------------------------------------------------- */

/*
 * A fill that writes the framebuffer directly: ui_rect checks the bounds of every pixel, and a
 * full screen of that (2.6 million checks) takes long enough that a button tapped meanwhile is
 * missed. Every caller here has already clipped its rectangle.
 */
static void
menu_fill(int32_t x, int32_t y, int32_t w, int32_t h, uint32_t argb)
{
	if (w <= 0 || h <= 0) {
		return;
	}
	if (x < 0) {
		w += x;
		x = 0;
	}
	if (y < 0) {
		h += y;
		y = 0;
	}
	if (x + w > (int32_t)UI.width) {
		w = (int32_t)UI.width - x;
	}
	if (y + h > (int32_t)UI.height) {
		h = (int32_t)UI.height - y;
	}
	if (w <= 0 || h <= 0) {
		return;
	}
	for (int32_t j = 0; j < h; j++) {
		volatile uint32_t *p = (volatile uint32_t *)(UI.fb + (uint64_t)(y + j) * UI.stride + (uint64_t)x * 4);
		for (int32_t i = 0; i < w; i++) {
			p[i] = argb;
		}
	}
	if ((uint32_t)y < UI.dirty_y0) {
		UI.dirty_y0 = (uint32_t)y;
	}
	if ((uint32_t)(y + h) > UI.dirty_y1) {
		UI.dirty_y1 = (uint32_t)(y + h);
	}
}

static void
menu_round_rect(int32_t x, int32_t y, int32_t w, int32_t h, int32_t r, uint32_t argb)
{
	if (w <= 0 || h <= 0) {
		return;
	}
	if (r < 0) {
		r = 0;
	}
	if (r * 2 > w) {
		r = w / 2;
	}
	if (r * 2 > h) {
		r = h / 2;
	}
	if (h > 2 * r) {
		menu_fill(x, y + r, w, h - 2 * r, argb);
	}
	uint32_t r2 = (uint32_t)(r * r);
	for (int32_t dy = 0; dy < r; dy++) {
		int32_t d = r - 1 - dy;
		uint32_t dx = menu_isqrt(r2 - (uint32_t)(d * d));
		int32_t inset = r - (int32_t)dx;
		if (inset < 0) {
			inset = 0;
		}
		int32_t sw = w - 2 * inset;
		if (sw > 0) {
			menu_fill(x + inset, y + dy, sw, 1, argb);
			menu_fill(x + inset, y + h - 1 - dy, sw, 1, argb);
		}
	}
}

static void
menu_round_rect_grad(int32_t x, int32_t y, int32_t w, int32_t h, int32_t r, uint32_t c_top, uint32_t c_bot)
{
	if (w <= 0 || h <= 0) {
		return;
	}
	if (r * 2 > w) {
		r = w / 2;
	}
	if (r * 2 > h) {
		r = h / 2;
	}
	uint32_t r2 = (uint32_t)(r * r);
	for (int32_t row = 0; row < h; row++) {
		int32_t inset = 0;
		if (row < r) {
			int32_t d = r - 1 - row;
			inset = r - (int32_t)menu_isqrt(r2 - (uint32_t)(d * d));
		} else if (row >= h - r) {
			int32_t d = row - (h - r);
			inset = r - (int32_t)menu_isqrt(r2 - (uint32_t)(d * d));
		}
		if (inset < 0) {
			inset = 0;
		}
		int32_t sw = w - 2 * inset;
		if (sw > 0) {
			menu_fill(x + inset, y + row, sw, 1, menu_lerp_color(c_top, c_bot, row, h - 1));
		}
	}
}

static void
menu_round_outline(int32_t x, int32_t y, int32_t w, int32_t h, int32_t r, int32_t thick, uint32_t argb)
{
	if (w <= 0 || h <= 0 || thick <= 0) {
		return;
	}
	if (r * 2 > w) {
		r = w / 2;
	}
	if (r * 2 > h) {
		r = h / 2;
	}
	int32_t ri = r > thick ? r - thick : 0;
	uint32_t ro2 = (uint32_t)(r * r);
	uint32_t ri2 = (uint32_t)(ri * ri);

	/* vertical sides */
	if (h > 2 * r) {
		menu_fill(x, y + r, thick, h - 2 * r, argb);
		menu_fill(x + w - thick, y + r, thick, h - 2 * r, argb);
	}
	/* top and bottom curved caps */
	for (int32_t dy = 0; dy < r; dy++) {
		int32_t d = r - 1 - dy;
		int32_t out_inset = r - (int32_t)menu_isqrt(ro2 - (uint32_t)(d * d));
		if (out_inset < 0) {
			out_inset = 0;
		}
		if (dy < thick) {
			int32_t sw = w - 2 * out_inset;
			if (sw > 0) {
				menu_fill(x + out_inset, y + dy, sw, 1, argb);
				menu_fill(x + out_inset, y + h - 1 - dy, sw, 1, argb);
			}
		} else {
			int32_t di = ri - 1 - (dy - thick);
			int32_t in_inset = r;
			if (di >= 0 && (uint32_t)(di * di) <= ri2) {
				in_inset = thick + ri - (int32_t)menu_isqrt(ri2 - (uint32_t)(di * di));
			}
			int32_t seg = in_inset - out_inset;
			if (seg < thick) {
				seg = thick;
			}
			menu_fill(x + out_inset, y + dy, seg, 1, argb);
			menu_fill(x + w - out_inset - seg, y + dy, seg, 1, argb);
			menu_fill(x + out_inset, y + h - 1 - dy, seg, 1, argb);
			menu_fill(x + w - out_inset - seg, y + h - 1 - dy, seg, 1, argb);
		}
	}
}

static void
menu_circle(int32_t cx, int32_t cy, int32_t r, uint32_t argb)
{
	uint32_t r2 = (uint32_t)(r * r);

	for (int32_t dy = -r; dy <= r; dy++) {
		int32_t dx = (int32_t)menu_isqrt(r2 - (uint32_t)(dy * dy));
		menu_fill(cx - dx, cy + dy, 2 * dx + 1, 1, argb);
	}
}

static void
menu_icon_ios(int32_t cx, int32_t cy, uint32_t fg)
{
	/* sleek right-pointing play/launch triangle */
	int32_t half_h = 15;
	int32_t x0 = cx - 9;

	for (int32_t dy = -half_h; dy <= half_h; dy++) {
		int32_t ady = dy < 0 ? -dy : dy;
		int32_t len = (half_h - ady) * 24 / half_h;
		if (len > 0) {
			menu_fill(x0, cy + dy, len, 1, fg);
		}
	}
}

static void
menu_icon_android(int32_t cx, int32_t cy, uint32_t fg, uint32_t bg)
{
	/* recognizable stylized Android head dome + eyes + antennae */
	int32_t r = 17;
	uint32_t r2 = (uint32_t)(r * r);

	for (int32_t dy = -r; dy <= 2; dy++) {
		int32_t dx = (int32_t)menu_isqrt(r2 - (uint32_t)(dy * dy));
		menu_fill(cx - dx, cy + 5 + dy, 2 * dx + 1, 1, fg);
	}
	menu_fill(cx - r, cy + 7, 2 * r + 1, 4, fg);
	/* eyes */
	menu_circle(cx - 7, cy - 2, 2, bg);
	menu_circle(cx + 7, cy - 2, 2, bg);
	/* antennae */
	for (int32_t k = 0; k < 8; k++) {
		menu_fill(cx - 12 - k / 2, cy - 11 - k, 3, 2, fg);
		menu_fill(cx + 10 + k / 2, cy - 11 - k, 3, 2, fg);
	}
}

static void
menu_icon_power(int32_t cx, int32_t cy, uint32_t fg)
{
	/* classic IEC power ring with top gap + vertical stem */
	int32_t ro = 16, ri = 11;
	uint32_t ro2 = (uint32_t)(ro * ro);
	uint32_t ri2 = (uint32_t)(ri * ri);

	for (int32_t dy = -ro; dy <= ro; dy++) {
		int32_t x_out = (int32_t)menu_isqrt(ro2 - (uint32_t)(dy * dy));
		int32_t x_in = (dy * dy < (int32_t)ri2) ? (int32_t)menu_isqrt(ri2 - (uint32_t)(dy * dy)) : -1;
		if (dy < -7) {
			/* leave open gap at top for stem */
			int32_t gap = 7;
			if (x_out > gap) {
				menu_fill(cx - x_out, cy + dy, x_out - gap, 1, fg);
				menu_fill(cx + gap + 1, cy + dy, x_out - gap, 1, fg);
			}
		} else if (x_in >= 0) {
			menu_fill(cx - x_out, cy + dy, x_out - x_in + 1, 1, fg);
			menu_fill(cx + x_in, cy + dy, x_out - x_in + 1, 1, fg);
		} else {
			menu_fill(cx - x_out, cy + dy, 2 * x_out + 1, 1, fg);
		}
	}
	menu_round_rect(cx - 2, cy - 19, 5, 17, 2, fg);
}

static void
menu_draw_chevron(int32_t cx, int32_t cy, uint32_t argb)
{
	for (int32_t k = 0; k < 12; k++) {
		menu_fill(cx + k, cy - 12 + k, 4, 4, argb);
		menu_fill(cx + k, cy + 12 - k - 3, 4, 4, argb);
	}
}

static void
menu_draw_hero_emblem(int32_t cx, int32_t cy)
{
	/* iOS 16-inspired app squircle with sleek iPhone + Dynamic Island silhouette inside */
	int32_t sz = 116;
	int32_t x0 = cx - sz / 2;
	int32_t y0 = cy - sz / 2;

	/* subtle outer halo */
	menu_round_rect(x0 - 6, y0 - 6, sz + 12, sz + 12, 34, UI_ARGB(255, 16, 34, 66));
	/* gradient squircle */
	menu_round_rect_grad(x0, y0, sz, sz, 28, UI_ARGB(255, 30, 144, 255), UI_ARGB(255, 14, 72, 198));
	menu_round_outline(x0, y0, sz, sz, 28, 2, UI_ARGB(255, 118, 196, 255));

	/* minimalist phone silhouette inside */
	int32_t pw = 46, ph = 78;
	int32_t px = cx - pw / 2, py = cy - ph / 2;
	menu_round_rect(px, py, pw, ph, 12, UI_ARGB(255, 240, 248, 255));
	menu_round_rect(px + 4, py + 4, pw - 8, ph - 8, 9, UI_ARGB(255, 18, 60, 142));
	/* Dynamic Island pill at top of mini phone */
	menu_round_rect(cx - 9, py + 9, 18, 6, 3, UI_ARGB(255, 240, 248, 255));
	/* subtle home indicator bar at bottom of mini phone */
	menu_round_rect(cx - 8, py + ph - 10, 16, 3, 1, UI_ARGB(255, 160, 210, 255));
}

/* the colour of the background at that row: deep midnight blue with subtle mid-screen lift */
static uint32_t
menu_band(int32_t y)
{
	if (y < 0) {
		y = 0;
	}
	int32_t h = (int32_t)UI.height;
	int32_t mid = h * 30 / 100;

	if (y <= mid) {
		return menu_lerp_color(UI_ARGB(255, 6, 10, 20), UI_ARGB(255, 12, 20, 38), y, mid);
	}
	return menu_lerp_color(UI_ARGB(255, 12, 20, 38), UI_ARGB(255, 6, 10, 18), y - mid, h - mid);
}

static void
menu_background(void)
{
	for (int32_t y = 0; y < (int32_t)UI.height; y += 4) {
		menu_fill(0, y, (int32_t)UI.width, 4, menu_band(y));
	}
	/* smooth ambient radial glow behind the hero emblem */
	int32_t cx = (int32_t)(UI.width / 2);
	int32_t cy = (int32_t)(UI.height * 13 / 100);
	for (int32_t step = 0; step < 12; step++) {
		int32_t r = 200 - step * 11;
		uint32_t c = menu_lerp_color(UI_ARGB(255, 8, 14, 28), UI_ARGB(255, 18, 40, 82), step + 1, 12);
		menu_circle(cx, cy, r, c);
	}

	/* top Dynamic Island-style device pill */
	const char *dev = (PLAT->name != NULL && str_eq(PLAT->name, "vayu")) ?
	    "POCO X3 PRO  -  VAYU" : (PLAT->name ? PLAT->name : "VAYU");
	int32_t pill_w = ui_text_width(dev, 2) + 56;
	int32_t pill_h = 46;
	int32_t pill_x = cx - pill_w / 2;
	int32_t pill_y = (int32_t)(UI.height * 3 / 100);
	menu_round_rect(pill_x, pill_y, pill_w, pill_h, pill_h / 2, UI_ARGB(255, 14, 22, 38));
	menu_round_outline(pill_x, pill_y, pill_w, pill_h, pill_h / 2, 2, UI_ARGB(255, 38, 60, 96));
	ui_text(pill_x + 28, pill_y + (pill_h - UI_LINE_H2) / 2, dev, UI_ARGB(255, 130, 195, 255), 2);

	/* hero icon + title + subtitle */
	menu_draw_hero_emblem(cx, cy);
	menu_text_center((int32_t)(UI.height * 18 / 100), "HackiOS", UI_ARGB(255, 244, 248, 255), 6);
	menu_text_center((int32_t)(UI.height * 23 / 100), "iOS 16.5  |  XNU 8796.121.2",
	    UI_ARGB(255, 142, 166, 198), 2);
	/* refined center accent bar */
	menu_round_rect(cx - 48, (int32_t)(UI.height * 26 / 100), 96, 5, 2, UI_ARGB(255, 58, 158, 255));
}

/* Repaint just a horizontal band of the background gradient (aligned to 4px). */
static void
menu_bg_band(int32_t y0, int32_t y1)
{
	int32_t top = y0 & ~3;
	int32_t bot = y1;

	if (top < 0) {
		top = 0;
	}
	if (bot > (int32_t)UI.height) {
		bot = (int32_t)UI.height;
	}
	for (int32_t y = top; y < bot; y += 4) {
		int32_t h = (y + 4 <= bot) ? 4 : (bot - y);
		menu_fill(0, y, (int32_t)UI.width, h, menu_band(y));
	}
}

/* Repaint just the part of the screen that changes: the items, the status block, the hints. */
static void
menu_background_again(void)
{
	menu_bg_band((int32_t)(UI.height * 28 / 100), (int32_t)UI.height);
}

static void
menu_draw_keycap(int32_t x, int32_t y, const char *key_txt, const char *desc_txt)
{
	int32_t kw = ui_text_width(key_txt, 2) + 28;
	int32_t kh = 46;

	menu_round_rect(x, y, kw, kh, 14, UI_ARGB(255, 18, 28, 48));
	menu_round_outline(x, y, kw, kh, 14, 2, UI_ARGB(255, 56, 84, 128));
	ui_text(x + 14, y + (kh - UI_LINE_H2) / 2, key_txt, UI_ARGB(255, 232, 242, 255), 2);
	ui_text(x + kw + 16, y + (kh - UI_LINE_H2) / 2, desc_txt, UI_ARGB(255, 150, 174, 204), 2);
}

static void
menu_draw_items(void)
{
	int32_t row_h = 152;
	int32_t gap = 26;
	int32_t x0 = 76;
	int32_t w = (int32_t)UI.width - 2 * x0;
	int32_t y = (int32_t)(UI.height * 30 / 100);

	for (int i = 0; i < MENU_ITEMS; i++) {
		int selected = (i == MENU.selected);
		int enabled = !(i == MENU_BOOT && !MENU.boot_present);
		const char *label = menu_labels[i];
		const char *sub = (i == MENU_BOOT && !MENU.boot_present) ? "No kernel staged" : menu_subtitles[i];

		uint32_t accent = (i == MENU_BOOT) ? UI_ARGB(255, 56, 162, 255) :
		    (i == MENU_ANDROID) ? UI_ARGB(255, 52, 211, 153) : UI_ARGB(255, 248, 113, 113);
		uint32_t badge_bg = (i == MENU_BOOT) ? UI_ARGB(255, 20, 62, 122) :
		    (i == MENU_ANDROID) ? UI_ARGB(255, 16, 74, 58) : UI_ARGB(255, 86, 26, 36);
		if (!enabled) {
			accent = UI_ARGB(255, 96, 110, 130);
			badge_bg = UI_ARGB(255, 28, 36, 50);
		}

		if (selected) {
			menu_round_rect_grad(x0, y, w, row_h, 28,
			    UI_ARGB(255, 24, 42, 74), UI_ARGB(255, 17, 30, 56));
			menu_round_outline(x0, y, w, row_h, 28, 2, accent);
			/* left glowing pill bar inside card */
			menu_round_rect(x0 + 14, y + 30, 8, row_h - 60, 4, accent);
		} else {
			menu_round_rect(x0, y, w, row_h, 28, UI_ARGB(255, 13, 21, 36));
			menu_round_outline(x0, y, w, row_h, 28, 2, UI_ARGB(255, 28, 42, 66));
		}

		/* icon tile */
		int32_t tile_sz = 80;
		int32_t tx = x0 + 40;
		int32_t ty = y + (row_h - tile_sz) / 2;
		uint32_t tbg = selected ? badge_bg : UI_ARGB(255, 18, 28, 46);
		uint32_t tfg = selected ? accent : (enabled ? UI_ARGB(255, 130, 152, 182) : UI_ARGB(255, 84, 96, 114));
		menu_round_rect(tx, ty, tile_sz, tile_sz, 22, tbg);
		if (selected) {
			menu_round_outline(tx, ty, tile_sz, tile_sz, 22, 1, accent);
		}

		int32_t icx = tx + tile_sz / 2;
		int32_t icy = ty + tile_sz / 2;
		if (i == MENU_BOOT) {
			menu_icon_ios(icx, icy, tfg);
		} else if (i == MENU_ANDROID) {
			menu_icon_android(icx, icy, tfg, tbg);
		} else {
			menu_icon_power(icx, icy, tfg);
		}

		/* title + subtitle */
		int32_t text_x = tx + tile_sz + 32;
		uint32_t title_col = !enabled ? UI_ARGB(255, 100, 114, 134) :
		    (selected ? UI_ARGB(255, 246, 250, 255) : UI_ARGB(255, 174, 194, 220));
		uint32_t sub_col = !enabled ? UI_ARGB(255, 186, 136, 90) :
		    (selected ? UI_ARGB(255, 148, 182, 224) : UI_ARGB(255, 102, 122, 148));

		ui_text(text_x, y + 34, label, title_col, 3);
		ui_text(text_x, y + 92, sub, sub_col, 2);

		/* right chevron on selected card */
		if (selected) {
			menu_draw_chevron(x0 + w - 48, y + row_h / 2, accent);
		}

		y += row_h + gap;
	}
}

static void
menu_draw_status_row(int32_t x, int32_t y, uint32_t dot_col, const char *key, const char *val, uint32_t val_col)
{
	menu_circle(x + 8, y + UI_LINE_H2 / 2, 7, dot_col);
	ui_text(x + 28, y, key, UI_ARGB(255, 138, 160, 190), 2);
	ui_text(x + 216, y, val, val_col, 2);
}

static void
menu_draw_status(void)
{
	char amount[32], val[128];
	int32_t x0 = 76;
	int32_t w = (int32_t)UI.width - 2 * x0;
	int32_t card_y = (int32_t)(UI.height * 66 / 100);
	int32_t card_h = (!MENU.root_present || !MENU.boot_present) ? 344 : 244;

	menu_round_rect(x0, card_y, w, card_h, 26, UI_ARGB(255, 11, 18, 32));
	menu_round_outline(x0, card_y, w, card_h, 26, 2, UI_ARGB(255, 28, 42, 66));

	int32_t rx = x0 + 34;
	int32_t ry = card_y + 28;
	ui_text(rx, ry, "SYSTEM STATUS", UI_ARGB(255, 98, 124, 158), 2);
	ry += UI_LINE_H2 + 16;

	if (MENU.boot_present) {
		menu_draw_status_row(rx, ry, UI_ARGB(255, 52, 211, 153), "Kernel", "Ready (TWRP boot.img)",
		    UI_ARGB(255, 214, 238, 224));
	} else {
		menu_draw_status_row(rx, ry, UI_ARGB(255, 248, 113, 113), "Kernel", "MISSING",
		    UI_ARGB(255, 255, 146, 146));
	}
	ry += UI_LINE_H2 + 14;

	if (MENU.root_present) {
		menu_amount(amount, MENU.root_size, 1);
		menu_join(val, sizeof(val), amount, MENU.root_on_flash ? " MB (flash -> RAM)" : " MB (RAM)", "");
		menu_draw_status_row(rx, ry, UI_ARGB(255, 52, 211, 153), "System", val,
		    UI_ARGB(255, 214, 238, 224));
	} else {
		menu_draw_status_row(rx, ry, UI_ARGB(255, 248, 113, 113), "System", "MISSING (cannot boot)",
		    UI_ARGB(255, 255, 146, 146));
	}
	ry += UI_LINE_H2 + 14;

	if (MENU.android_boot_stored) {
		menu_draw_status_row(rx, ry, UI_ARGB(255, 56, 162, 255), "Android", "Stock boot backed up",
		    UI_ARGB(255, 186, 218, 252));
	} else {
		menu_draw_status_row(rx, ry, UI_ARGB(255, 251, 191, 36), "Android", "No backup (use fastboot)",
		    UI_ARGB(255, 224, 202, 156));
	}

	/* warning banner inside card when something required is missing */
	if (!MENU.root_present || !MENU.boot_present) {
		ry += UI_LINE_H2 + 24;
		menu_fill(rx, ry - 10, w - 68, 2, UI_ARGB(255, 92, 62, 34));
		if (!MENU.root_present) {
			ui_text(rx, ry, "No system image: write system.apfs to darwin",
			    UI_ARGB(255, 255, 186, 92), 2);
		} else {
			ui_text(rx, ry, "No kernel: flash boot image with run-payload.bin",
			    UI_ARGB(255, 255, 186, 92), 2);
		}
	}
}

static void
menu_draw_confirm(void)
{
	int32_t x0 = 76;
	int32_t w = (int32_t)UI.width - 2 * x0;
	int32_t card_y = (int32_t)(UI.height * 36 / 100);
	int32_t card_h = 440;
	int32_t cx = (int32_t)(UI.width / 2);
	uint32_t accent = MENU.confirm_power ? UI_ARGB(255, 248, 113, 113) : UI_ARGB(255, 251, 191, 36);

	menu_round_rect_grad(x0, card_y, w, card_h, 30,
	    UI_ARGB(255, 22, 34, 58), UI_ARGB(255, 14, 22, 40));
	menu_round_outline(x0, card_y, w, card_h, 30, 2, accent);

	menu_circle(cx, card_y + 74, 34, MENU.confirm_power ? UI_ARGB(255, 86, 26, 36) : UI_ARGB(255, 78, 56, 18));
	if (MENU.confirm_power) {
		menu_icon_power(cx, card_y + 74, accent);
		menu_text_center(card_y + 132, "Power off?", UI_ARGB(255, 248, 250, 255), 4);
		menu_text_center(card_y + 216, "Nothing is written to flash.",
		    UI_ARGB(255, 166, 186, 212), 2);
		menu_text_center(card_y + 256, "Hold Power later to turn back on.",
		    UI_ARGB(255, 134, 156, 184), 2);
	} else {
		menu_icon_android(cx, card_y + 74, accent, UI_ARGB(255, 78, 56, 18));
		menu_text_center(card_y + 132, "Reboot to Android?", UI_ARGB(255, 248, 250, 255), 4);
		menu_text_center(card_y + 216, "Stock boot will be written to boot.",
		    UI_ARGB(255, 180, 198, 220), 2);
		menu_text_center(card_y + 256, "HackiOS will need fastboot flash again.",
		    UI_ARGB(255, 142, 164, 192), 2);
	}

	int32_t btn_y = card_y + 344;
	menu_draw_keycap(x0 + 84, btn_y, "POWER", "Confirm");
	menu_draw_keycap(cx + 36, btn_y, "VOL +/-", "Cancel");
}

static void
menu_flush_dirty(void)
{
	if (UI.dirty_y0 <= UI.dirty_y1) {
		uint32_t y1 = UI.dirty_y1 < UI.height ? UI.dirty_y1 : UI.height - 1;

		flush_dcache((uint64_t)(uintptr_t)UI.fb + (uint64_t)UI.dirty_y0 * UI.stride,
		    (uint64_t)(uintptr_t)UI.fb + (uint64_t)(y1 + 1) * UI.stride);
	}
	UI.dirty_y0 = 0xffffffffu;
	UI.dirty_y1 = 0;
}

static void
menu_draw_countdown(void)
{
	char line[160];
	int32_t bx = 76;
	int32_t bw = (int32_t)UI.width - 2 * bx;
	int32_t by = (int32_t)(UI.height * 58 / 100);
	int32_t bar_y = by + UI_LINE_H2 + 16;
	int32_t bar_h = 12;

	if (MENU.autoboot_polls == 0) {
		return;
	}
	uint64_t secs = MENU.autoboot_polls;
	char num[8];
	int n = 0;

	if (secs > 99) {
		secs = 99;
	}
	if (secs >= 10) {
		num[n++] = (char)('0' + secs / 10);
	}
	num[n++] = (char)('0' + secs % 10);
	num[n] = 0;

	menu_join(line, sizeof(line), "Auto-booting iOS in ", num, "s   (any key to cancel)");
	menu_text_center(by, line, UI_ARGB(255, 152, 180, 214), 2);

	int32_t fill_w = (int32_t)((uint64_t)bw * secs / MENU_AUTOBOOT_SECONDS);
	if (fill_w > bw) {
		fill_w = bw;
	}
	menu_round_rect(bx, bar_y, bw, bar_h, 6, UI_ARGB(255, 18, 30, 52));
	if (fill_w >= 12) {
		menu_round_rect(bx, bar_y, fill_w, bar_h, 6, UI_ARGB(255, 58, 166, 255));
	}
}

static void
menu_draw_items_band(int32_t pill_y)
{
	int32_t row_h = 152;
	int32_t gap = 26;
	int32_t x0 = 76;
	int32_t w = (int32_t)UI.width - 2 * x0;
	int32_t items_top = (int32_t)(UI.height * 30 / 100);
	int32_t items_bot = items_top + MENU_ITEMS * (row_h + gap);

	menu_bg_band(items_top - 8, items_bot + 8);
	menu_draw_items();
	if (pill_y >= 0) {
		uint32_t accent = (MENU.selected == MENU_BOOT) ? UI_ARGB(255, 56, 162, 255) :
		    (MENU.selected == MENU_ANDROID) ? UI_ARGB(255, 52, 211, 153) : UI_ARGB(255, 248, 113, 113);
		menu_round_outline(x0, pill_y, w, row_h, 28, 3, accent);
		menu_round_rect(x0 + 14, pill_y + 30, 8, row_h - 60, 4, accent);
	}
}

static void
menu_draw(void)
{
	int32_t hint_y = (int32_t)UI.height - 130;

	if (SCREEN.base == 0 || UI.fb == 0) {
		return;
	}
	UI.dirty_y0 = 0xffffffffu;
	UI.dirty_y1 = 0;

	/* Fast partial path: only countdown ticked */
	if (MENU.bg_drawn && !MENU.needs_redraw && MENU.dirty_countdown && !MENU.confirm_power && !MENU.confirm_android) {
		int32_t by = (int32_t)(UI.height * 58 / 100);
		menu_bg_band(by - 4, by + UI_LINE_H2 + 36);
		menu_draw_countdown();
		menu_flush_dirty();
		MENU.dirty_countdown = 0;
		return;
	}

	/* Fast partial path: smooth sliding selection highlight between menu cards */
	if (MENU.bg_drawn && !MENU.needs_redraw && MENU.dirty_items && !MENU.confirm_power && !MENU.confirm_android) {
		int32_t row_h = 152;
		int32_t gap = 26;
		int32_t items_top = (int32_t)(UI.height * 30 / 100);
		int32_t y_from = items_top + MENU.prev_selected * (row_h + gap);
		int32_t y_to = items_top + MENU.selected * (row_h + gap);
		int32_t steps = 6;

		for (int32_t s = 1; s < steps; s++) {
			/* ease-out quadratic: t * (2 - t) */
			int32_t num = s * (2 * steps - s);
			int32_t den = steps * steps;
			int32_t cur_y = y_from + (y_to - y_from) * num / den;
			menu_draw_items_band(cur_y);
			menu_flush_dirty();
			ke_delay(12000);
		}
		menu_draw_items_band(-1);
		if (MENU.autoboot_polls == 0) {
			int32_t by = (int32_t)(UI.height * 58 / 100);
			menu_bg_band(by - 4, by + UI_LINE_H2 + 36);
		}
		menu_flush_dirty();
		MENU.prev_selected = MENU.selected;
		MENU.dirty_items = 0;
		return;
	}

	if (MENU.bg_drawn) {
		menu_background_again();
	} else {
		menu_background();
		MENU.bg_drawn = 1;
	}

	if (MENU.confirm_power || MENU.confirm_android) {
		menu_draw_confirm();
	} else {
		menu_draw_items();
		menu_draw_countdown();
		menu_draw_status();
		menu_draw_keycap(140, hint_y, "VOL +/-", "Navigate");
		menu_draw_keycap((int32_t)(UI.width / 2) + 46, hint_y, "POWER", "Select");
	}
	menu_flush_dirty();
	MENU.prev_selected = MENU.selected;
	MENU.needs_redraw = 0;
	MENU.dirty_items = 0;
	MENU.dirty_countdown = 0;
}

/* ---- the state ----------------------------------------------------------------------------- */

/* What is in memory this moment; called before every redraw so the screen never lies. */
static void
menu_refresh_state(void)
{
	struct payload_info pi;
	int boot = 0;

	if (parse_payload(&pi, 0) && pi.kernel != NULL) {
		boot = 1;
	}
	MENU.boot_present = boot;
	/*
	 * The image is either already in RAM (staged over USB, or loaded by an earlier run) or on
	 * the phone in darwin, where run_kernel copies it from at boot. Both can start iOS.
	 */
	MENU.root_on_flash = resident_rd_size == 0 && sysimg_open();
	MENU.root_present = resident_rd_size != 0 || MENU.root_on_flash;
	MENU.root_size = resident_rd_size != 0 ? resident_rd_size : SYSIMG.image_size;
	MENU.android_boot_stored = store_find("boot") != NULL;
}

static void
menu_begin(void)
{
	/* only the first screen may start iOS by itself: after a run the phone waits for a key */
	static int begins;

	begins++;
	memset(&MENU, 0, sizeof(MENU));
	UI.fb = (uint8_t *)(uintptr_t)SCREEN.base;
	UI.width = SCREEN.width;
	UI.height = SCREEN.height;
	UI.stride = SCREEN.stride;
	UI.on = 1;
	UI.painted = 1;
	UI.hidden = 1;                  /* no progress bar here: this is not a boot in progress */
	if (keys_init()) {
		print("menu: buttons ready (power-on channel %d, GPIO6 channel %d)\n", (uint64_t)KEYS.pon_channel,
		    (uint64_t)KEYS.gpio_channel);
	} else {
		print("menu: buttons not readable (%s): the host decides\n", KEYS.note ? KEYS.note : "?");
	}
	keys_forget();
	menu_refresh_state();
	/* a run that has everything it needs may start by itself; anything missing waits for a key */
	MENU.autoboot_polls = (begins == 1 && MENU.boot_present && MENU.root_present) ? MENU_AUTOBOOT_SECONDS : 0;
	MENU.started = 1;
	MENU.needs_redraw = 1;
}

/*
 * A key was pressed: move, choose, or answer the question. Returns MENU_NO_ACTION while the menu
 * is still up, or what to do. The countdown stops on any key.
 */
static int
menu_key(int key)
{
	if (key & VKEY_VOL_UP) {
		print("menu: key volume up\n");
	}
	if (key & VKEY_VOL_DOWN) {
		print("menu: key volume down\n");
	}
	if (key & VKEY_POWER) {
		print("menu: key power\n");
	}
	if (key & (VKEY_VOL_UP | VKEY_VOL_DOWN)) {
		MENU.autoboot_polls = 0;
	}
	if (MENU.confirm_power || MENU.confirm_android) {
		if (key & VKEY_POWER) {
			return MENU.confirm_power ? MENU_OFF : MENU_TO_ANDROID;
		}
		if (key & (VKEY_VOL_UP | VKEY_VOL_DOWN)) {
			MENU.confirm_power = 0;
			MENU.confirm_android = 0;
			MENU.needs_redraw = 1;
		}
		return MENU_NO_ACTION;
	}
	if (key & VKEY_VOL_DOWN) {
		MENU.prev_selected = MENU.selected;
		MENU.selected = (MENU.selected + 1) % MENU_ITEMS;
		MENU.dirty_items = 1;
	}
	if (key & VKEY_VOL_UP) {
		MENU.prev_selected = MENU.selected;
		MENU.selected = (MENU.selected + MENU_ITEMS - 1) % MENU_ITEMS;
		MENU.dirty_items = 1;
	}
	if (key & VKEY_POWER) {
		MENU.autoboot_polls = 0;
		switch (MENU.selected) {
		case MENU_BOOT:
			if (MENU.boot_present) {
				return MENU_BOOT_NOW;
			}
			MENU.needs_redraw = 1;  /* nothing to run: say so by the item staying dim */
			break;
		case MENU_ANDROID:
			MENU.confirm_android = 1;
			MENU.needs_redraw = 1;
			break;
		default:
			MENU.confirm_power = 1;
			MENU.needs_redraw = 1;
			break;
		}
	}
	return MENU_NO_ACTION;
}

/* One second of the countdown, or 0. */
static int
menu_tick_second(void)
{
	if (MENU.autoboot_polls == 0) {
		return 0;
	}
	MENU.autoboot_polls--;
	if (MENU.bg_drawn && !MENU.confirm_power && !MENU.confirm_android) {
		MENU.dirty_countdown = 1;
	} else {
		MENU.needs_redraw = 1;
	}
	return MENU.autoboot_polls == 0 && MENU.boot_present && MENU.root_present ? MENU_BOOT_NOW : 0;
}

#endif /* XNULOADER_BOOTMENU_H */
