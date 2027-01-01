/* TALIH-PD1 fastboot console. Only the fastboot thread draws or reads keys. */
#include <stdint.h>
#include <string.h>
#include <video_font.h>
#include "fastboot_ui.h"

#ifndef FB_UI_HOST
#include <debug.h>
#include <printf.h>
#include <arch/ops.h>
#include <platform.h>
#include <kernel/thread.h>
#include <platform/mt_typedefs.h>
#include <platform/mt_disp_drv.h>
#include <platform/mtk_key.h>
#include <platform/mt_pmic.h>
#include <reg.h>
#include "fastboot.h"

extern unsigned int DISP_GetScreenWidth(void);
extern unsigned int DISP_GetScreenHeight(void);
extern unsigned int DISP_GetFBRamSize(void);
#endif

/* 1088 x 800 logical pixels, scaled 2x and rotated like the 270 degree logo. */
#define WIDTH 1088
#define HEIGHT 800
#define STRIDE (HEIGHT * 2)
#define PAGE_BYTES (WIDTH * HEIGHT * 4U * sizeof(uint32_t))
#define BG      0xff0b111bU
#define PANEL   0xff131e2eU
#define LINE    0xff29394eU
#define WHITE   0xffedf4fcU
#define MUTED   0xff9eb0c8U
#define BLUE    0xff69b9ffU
#define GREEN   0xff5ce1b8U
#define RED     0xffff837fU
#define AMBER   0xffffc36aU
#define KEY_UP 1
#define KEY_DOWN 2
#define KEY_POWER 4
#define CONFIRM_MS 3000U
#define FRAME_MS 100U

#ifndef FB_UI_HOST
static thread_t *owner;
#endif
static uint32_t *pixels;
static volatile int usb_configured;
static int shown_usb, selected, active, visible, percent;
static uint32_t last_frame, last_command, pressed_at;
static unsigned previous_key, stable_key;
static int armed, holding, confirming;
static unsigned last_step;
static char operation[31];
static const char *const actions[] = { "Start Android", "Recovery", "Restart LK", "Power off" };

static void box(int x, int y, int w, int h, uint32_t color)
{
	int i, j;

	if (x < 0 || y < 0 || w <= 0 || h <= 0 || x > WIDTH - w || y > HEIGHT - h)
		return;
	for (i = 0; i < 2 * w; ++i) {
		uint32_t *row = pixels + (2 * (WIDTH - x) - 1 - i) * STRIDE + 2 * y;
		for (j = 0; j < 2 * h; ++j)
			row[j] = color;
	}
}

static void text(int x, int y, int scale, uint32_t color, const char *s, int max_chars)
{
	while (*s && max_chars-- > 0) {
		unsigned ch = (unsigned char)*s++;
		const unsigned char *glyph;
		int i, j;

		if (ch < 32 || ch > 126)
			ch = '?';
		glyph = &mtk_vdo_fntdata[ch * MTK_VFH];
		for (i = 0; i < MTK_VFH; i++)
			for (j = 0; j < MTK_VFW; j++)
				if (glyph[i] & (0x80 >> j))
					box(x + j * scale, y + i * scale, scale, scale, color);
		x += MTK_VFW * scale;
	}
}

/* The video-mode panel continuously scans the overlay. Clean only dirty
 * rows instead of a full VRAM clean and blocking display trigger per frame. */
static void present(int x, int y, int w, int h)
{
#ifndef FB_UI_HOST
	int i;
	for (i = 0; i < 2 * w; i++) {
		uint32_t *p = pixels + (2 * (WIDTH - x) - 1 - i) * STRIDE + 2 * y;
		arch_clean_cache_range((addr_t)p, 2 * h * sizeof(*p));
	}
#else
	(void)x; (void)y; (void)w; (void)h;
#endif
}

static void connection(void)
{
	int x;
	shown_usb = usb_configured;
	x = shown_usb ? 816 : 784;
	box(744, 42, 280, 50, BG);
	box(x - 28, 59, 12, 12, shown_usb ? GREEN : AMBER);
	text(x, 49, 2, WHITE, shown_usb ? "USB connected" : "Waiting for USB", 15);
	present(744, 42, 280, 50);
}

static void slot(void)
{
	const char *value = fastboot_get_var("current-slot");
	box(64, 244, 462, 36, BG);
	text(64, 246, 2, MUTED, "Active slot", 11);
	text(268, 246, 2, GREEN, *value == 'b' ? "B" : *value == 'a' ? "A" : "-", 1);
	present(64, 244, 462, 36);
}

static void menu(void)
{
	int i;
	for (i = 0; i < 4; i++) {
		int y = 334 + 77 * i;
		int focus = selected == i;
		box(64, y, 400, 66, focus ? (confirming ? AMBER : BLUE) : PANEL);
		text(88, y + 10, 3, focus ? BG : WHITE, actions[i], 14);
		if (focus)
			text(416, y + 10, 3, BG, ">", 1);
	}
	present(64, 334, 400, 297);
}

static void footer(const char *hint, uint32_t color)
{
	box(64, 684, 960, 68, BG);
	text(64, 706, 2, color, hint, 60);
	present(64, 684, 960, 68);
}

static void keys_hint(void)
{
	footer("VOL +/-  Move       Hold POWER for 3s, release to select", MUTED);
}

static void status(const char *label, uint32_t color, const char *detail)
{
	box(508, 334, 516, 297, PANEL);
	box(508, 334, 6, 297, color);
	text(538, 358, 3, color, label, 19);
	text(538, 426, 2, WHITE, operation, 29);
	text(538, 476, 2, MUTED, detail, 29);
	box(538, 573, 454, 10, LINE);
	present(508, 334, 516, 297);
}

static void header(void)
{
	box(64, 126, 960, 154, BG);
	text(64, 136, 6, WHITE, "FASTBOOT", 8);
	text(538, 164, 2, BLUE, "LITTLE KERNEL   /   M4", 29);
	text(538, 206, 2, MUTED, "MT8788  /  UFS  /  VAB", 29);
	slot();
	present(64, 126, 960, 154);
}

/* Transient banner on the top layer. Only the numeral and the bar change
 * between frames; use elapsed time so a slow frame cannot extend the hold. */
static void countdown(enum fb_ui_action action, unsigned elapsed, int local)
{
	unsigned step, seconds;
	char digit[2];

	if (!pixels)
		return;
	if (elapsed > CONFIRM_MS)
		elapsed = CONFIRM_MS;
	step = elapsed / FRAME_MS;
	if (elapsed && last_step == step)
		return;
	last_step = step;
	if (!elapsed) {
		box(64, 126, 960, 154, PANEL);
		box(64, 126, 8, 154, AMBER);
		text(218, 145, 3, WHITE, actions[action - FB_UI_START], 18);
		text(218, 201, 2, MUTED, local ? "Keep holding POWER   /   Release to cancel" :
		     "Reboot requested by USB", 47);
		present(64, 126, 960, 154);
	}
	seconds = (CONFIRM_MS - elapsed + 999) / 1000;
	digit[0] = '0' + seconds;
	digit[1] = 0;
	box(100, 134, 96, 128, PANEL);
	text(116, 134, 8, seconds ? AMBER : GREEN, digit, 1);
	box(218, 248, 772, 10, LINE);
	box(218, 248, 772 * elapsed / CONFIRM_MS, 10, seconds ? AMBER : GREEN);
	present(100, 134, 96, 128);
	present(218, 248, 772, 10);
	if (!seconds && local) {
		box(218, 201, 790, 34, PANEL);
		text(218, 201, 2, GREEN, "Release POWER to confirm   /   VOL to cancel", 47);
		present(218, 201, 790, 34);
	}
}

void fb_ui_reboot_countdown(enum fb_ui_action action)
{
	uint32_t start = current_time();
	unsigned elapsed = 0;
	if (action < FB_UI_START || action > FB_UI_RESTART)
		return;
	if (pixels) {
		selected = action - FB_UI_START;
		menu();
		footer("Restarting   /   Please wait", AMBER);
		connection();
	}
	do {
		countdown(action, elapsed, 0);
		thread_sleep(FRAME_MS);
		elapsed = current_time() - start;
	} while (elapsed < CONFIRM_MS);
	countdown(action, CONFIRM_MS, 0);
}

static void cancel_hold(void)
{
	if (!holding)
		return;
	holding = confirming = 0;
	header();
	menu();
	keys_hint();
}

static void draw_screen(void)
{
	int i;
	box(0, 0, WIDTH, HEIGHT, BG);
	for (i = 0; i < 34; ++i) {
		int dx = i < 17 ? i : 33 - i;
		box(64 + dx, 49 + i, 10, 1, BLUE);
		box(84 + dx, 49 + i, 10, 1, GREEN);
	}
	text(132, 49, 2, WHITE, "TALIH-PD1   /   XPAD 2023", 28);
	box(64, 111, 960, 2, LINE);
	header();
	text(64, 290, 2, MUTED, "BOOT OPTIONS", 18);
	text(508, 290, 2, MUTED, "ACTIVITY", 20);
	box(64, 674, 960, 2, LINE);
	connection();
	menu();
	status("Ready", GREEN, "Waiting for a command");
	keys_hint();
}

void fb_ui_init(void)
{
#ifndef FB_UI_HOST
	uint32_t *base = mt_get_fb_addr();
	if (!base || mt_get_fb_size() != PAGE_BYTES || DISP_GetScreenWidth() != STRIDE ||
	    DISP_GetScreenHeight() != WIDTH * 2 || DISP_GetFBRamSize() < 2 * PAGE_BYTES) {
		dprintf(CRITICAL, "[FBUI] no compatible framebuffer, USB only\n");
		return;
	}
	/* BOOT_MENU_LAYER is the second page, above the boot logo. */
	pixels = base + PAGE_BYTES / sizeof(*base);
	owner = current_thread;
#endif
	last_command = current_time();
	draw_screen();
#ifndef FB_UI_HOST
	mt_disp_update(0, 0, STRIDE, WIDTH * 2);
	fastboot_publish("talih-ui", "M4");
	dprintf(ALWAYS, "[FBUI] M4 ready: overlay=%p 1600x2176 rot=270\n", pixels);
#endif
}

void fb_ui_usb(int online)
{
	/* May be called in USB interrupt context. */
	usb_configured = online;
}

static unsigned keys(void)
{
#ifdef FB_UI_HOST
	return mock_keys;
#else
	U32 state;
	/* MT6358 HOME and POWER are active low in the same register. An I/O
	 * error must cancel a pending selection, not look like a key release. */
	if (pmic_read_interface(MT6358_TOPSTATUS, &state, 0xffff, 0))
		return KEY_UP | KEY_DOWN;
	return ((state & (1U << PMIC_HOMEKEY_DEB_SHIFT)) ? 0 : KEY_UP) |
	       ((readw(KP_MEM1) & 1) ? 0 : KEY_DOWN) |
	       ((state & (1U << PMIC_PWRKEY_DEB_SHIFT)) ? 0 : KEY_POWER);
#endif
}

enum fb_ui_action fb_ui_poll(void)
{
	unsigned key;
	uint32_t now = current_time();
	if (!pixels || active)
		return FB_UI_NONE;
	if (usb_configured != shown_usb)
		connection();
	if (now - last_command < 1500)
		return FB_UI_NONE;
	key = keys();
	if (key != previous_key) {
		previous_key = key;
		return FB_UI_NONE;
	}
	if (!armed) {
		if (!key) {
			armed = 1;
			stable_key = 0;
		}
		return FB_UI_NONE;
	}
	if (key == stable_key) {
		if (holding && !confirming) {
			countdown(FB_UI_START + selected, now - pressed_at, 1);
			if (now - pressed_at >= CONFIRM_MS) {
				confirming = 1;
				menu();
			}
		}
		return FB_UI_NONE;
	}
	stable_key = key;
	if (confirming && !key)
		return (enum fb_ui_action)(FB_UI_START + selected);
	cancel_hold();
	if (key && (key & (key - 1))) {
		armed = 0;
	} else if (key == KEY_UP || key == KEY_DOWN) {
		selected = (selected + (key == KEY_UP ? 3 : 1)) % 4;
		menu();
	} else if (key == KEY_POWER) {
		holding = 1;
		pressed_at = now;
		countdown(FB_UI_START + selected, 0, 1);
		footer("Local selection   /   VOL to cancel", AMBER);
	}
	return FB_UI_NONE;
}

void fb_ui_begin(const char *command)
{
	uint32_t now = current_time();
	if (!pixels)
		return;
	active = 1;
	armed = 0;
	cancel_hold();
	/* Keep automatic getvar probes from hiding the last transfer result. */
	visible = strncmp(command, "getvar:", 7) || now - last_command >= 1500;
	if (!visible)
		return;
	if (shown_usb != usb_configured)
		connection();
	/* Do not echo OEM arguments or arbitrary download contents to the screen. */
	snprintf(operation, sizeof(operation), "%s", !strncmp(command, "oem ", 4) ? "OEM command" : command);
	percent = -1;
	last_frame = now;
	status("Working", BLUE, "");
	footer("USB operation in progress   /   Keep cable connected", AMBER);
}

void fb_ui_progress(uint64_t done, uint64_t total)
{
	char line[32];
	uint32_t now;
	int value;
#ifndef FB_UI_HOST
	if (current_thread != owner)
		return;
#endif
	if (!active || !visible || !total || done > total)
		return;
	now = current_time();
	if (now - last_frame < 150)
		return;
	last_frame = now;
	value = (int)(done * 100 / total);
	if (value == percent)
		return;
	percent = value;
	snprintf(line, sizeof(line), "%u%%   %u / %u MiB", (unsigned)value,
		 (unsigned)(done >> 20), (unsigned)(total >> 20));
	box(538, 476, 454, 40, PANEL);
	text(538, 476, 2, WHITE, line, 28);
	box(538, 573, 454, 10, LINE);
	box(538, 573, 454 * value / 100, 10, BLUE);
	present(538, 476, 454, 40);
	present(538, 573, 454, 10);
}

void fb_ui_end(int success, const char *message)
{
	if (!active)
		return;
	active = 0;
	last_command = current_time();
	if (!visible)
		return;
	status(success ? "Complete" : "Failed", success ? GREEN : RED,
	       success ? "Ready for next command" : message ? message : "Transfer stopped");
	if (success) {
		box(538, 573, 454, 10, GREEN);
		present(538, 573, 454, 10);
	}
	if (!strncmp(operation, "set_active", 10))
		slot();
	keys_hint();
}
