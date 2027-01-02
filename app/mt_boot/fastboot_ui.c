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

/* The native 1600 x 2176 panel uses two physical pixels per logical axis. */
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

/* Camera up is 90 degrees, independent of the boot logo. */
static int rotation = 90;
static char rotation_value[4] = "90";
static int portrait(void) { return rotation == 0 || rotation == 180; }
static int screen_width(void) { return portrait() ? HEIGHT : WIDTH; }
static int screen_height(void) { return portrait() ? WIDTH : HEIGHT; }
static int content_width(void) { return screen_width() - 128; }
static int panel_x(void) { return portrait() ? 64 : 508; }
static int panel_y(void) { return portrait() ? 696 : 334; }
static int panel_width(void) { return portrait() ? 672 : 516; }
static int panel_height(void) { return portrait() ? 252 : 297; }
static int bar_y(void) { return panel_y() + panel_height() - 58; }

struct rectangle { int x, y, w, h; };

/* Both drawing and cache maintenance must use the same physical rectangle. */
static struct rectangle transform(int x, int y, int w, int h)
{
	if (x < 0 || y < 0 || w <= 0 || h <= 0 ||
	    x > screen_width() - w || y > screen_height() - h)
		return (struct rectangle){ 0, 0, 0, 0 };
	switch (rotation) {
	case 0:   return (struct rectangle){ 2*x, 2*y, 2*w, 2*h };
	case 180: return (struct rectangle){ 2*(HEIGHT-x-w), 2*(WIDTH-y-h), 2*w, 2*h };
	case 270: return (struct rectangle){ 2*y, 2*(WIDTH-x-w), 2*h, 2*w };
	default:  return (struct rectangle){ 2*(HEIGHT-y-h), 2*x, 2*h, 2*w };
	}
}

static void box(int x, int y, int w, int h, uint32_t color)
{
	struct rectangle r = transform(x, y, w, h);
	int i, j;
	for (i = 0; i < r.h; ++i) {
		uint32_t *row = pixels + (r.y + i) * STRIDE + r.x;
		for (j = 0; j < r.w; ++j)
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
	struct rectangle r = transform(x, y, w, h);
	int i;
	for (i = 0; i < r.h; i++) {
		uint32_t *p = pixels + (r.y + i) * STRIDE + r.x;
		arch_clean_cache_range((addr_t)p, r.w * sizeof(*p));
	}
#else
	(void)x; (void)y; (void)w; (void)h;
#endif
}

static void connection(void)
{
	int x;
	shown_usb = usb_configured;
	x = screen_width() - (shown_usb ? 272 : 304);
	box(screen_width() - 344, 42, 280, 50, BG);
	box(x - 28, 59, 12, 12, shown_usb ? GREEN : AMBER);
	text(x, 49, 2, WHITE, shown_usb ? "USB connected" : "Waiting for USB", 15);
	present(screen_width() - 344, 42, 280, 50);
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
		box(64, y, portrait() ? 672 : 400, 66, focus ? (confirming ? AMBER : BLUE) : PANEL);
		text(88, y + 10, 3, focus ? BG : WHITE, actions[i], 14);
		if (focus)
			text(portrait() ? 688 : 416, y + 10, 3, BG, ">", 1);
	}
	present(64, 334, portrait() ? 672 : 400, 297);
}

static void footer(const char *hint, uint32_t color)
{
	int y = portrait() ? 985 : 684;
	box(64, y, content_width(), 68, BG);
	text(64, y + 22, 2, color, hint, content_width() / 16);
	present(64, y, content_width(), 68);
}

static void keys_hint(void)
{
	footer(portrait() ? "VOL +/-  Move    POWER  Hold 3s, release" :
	       "VOL +/-  Move       Hold POWER for 3s, release to select", MUTED);
}

static void progress_bar(unsigned value, uint32_t color)
{
	int x = panel_x() + 30, y = bar_y(), w = panel_width() - 62;
	box(x, y, w, 10, LINE);
	box(x, y, w * value / 100, 10, color);
	present(x, y, w, 10);
}

static void status(const char *label, uint32_t color, const char *detail)
{
	int x = panel_x(), y = panel_y();
	box(x, y, panel_width(), panel_height(), PANEL);
	box(x, y, 6, panel_height(), color);
	text(x + 30, y + 24, 3, color, label, 19);
	text(x + 30, y + 92, 2, WHITE, operation, 29);
	text(x + 30, y + 142, 2, MUTED, detail, 29);
	box(x + 30, bar_y(), panel_width() - 62, 10, LINE);
	present(x, y, panel_width(), panel_height());
}

static void header(void)
{
	box(64, 126, content_width(), 154, BG);
	text(64, 136, portrait() ? 4 : 6, WHITE, "FASTBOOT", 8);
	text(portrait() ? 372 : 538, 164, 2, BLUE, "LITTLE KERNEL   /   M4", 29);
	text(portrait() ? 372 : 538, 206, 2, MUTED, "MT8788  /  UFS  /  VAB", 29);
	slot();
	present(64, 126, content_width(), 154);
}

/* Transient banner on the top layer. Only the numeral and the bar change
 * between frames; use elapsed time so a slow frame cannot extend the hold. */
static void countdown(enum fb_ui_action action, unsigned elapsed, int local)
{
	unsigned step, seconds;
	int width = content_width() - 188;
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
		box(64, 126, content_width(), 154, PANEL);
		box(64, 126, 8, 154, AMBER);
		text(218, 145, 3, WHITE, actions[action - FB_UI_START], 18);
		text(218, 201, 2, MUTED, local ?
		     (portrait() ? "Hold POWER / Release to cancel" : "Keep holding POWER   /   Release to cancel") :
		     "Reboot requested by USB", 47);
		present(64, 126, content_width(), 154);
	}
	seconds = (CONFIRM_MS - elapsed + 999) / 1000;
	digit[0] = '0' + seconds;
	digit[1] = 0;
	box(100, 134, 96, 128, PANEL);
	text(116, 134, 8, seconds ? AMBER : GREEN, digit, 1);
	box(218, 248, width, 10, LINE);
	box(218, 248, width * elapsed / CONFIRM_MS, 10, seconds ? AMBER : GREEN);
	present(100, 134, 96, 128);
	present(218, 248, width, 10);
	if (!seconds && local) {
		box(218, 201, width, 34, PANEL);
		text(218, 201, 2, GREEN, portrait() ? "Release POWER / VOL to cancel" :
		     "Release POWER to confirm   /   VOL to cancel", 47);
		present(218, 201, width, 34);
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
	box(0, 0, screen_width(), screen_height(), BG);
	for (i = 0; i < 34; ++i) {
		int dx = i < 17 ? i : 33 - i;
		box(64 + dx, 49 + i, 10, 1, BLUE);
		box(84 + dx, 49 + i, 10, 1, GREEN);
	}
	text(132, 49, 2, WHITE, portrait() ? "TALIH-PD1" : "TALIH-PD1   /   XPAD 2023", 28);
	box(64, 111, content_width(), 2, LINE);
	header();
	text(64, 290, 2, MUTED, "BOOT OPTIONS", 18);
	text(panel_x(), panel_y() - 44, 2, MUTED, "ACTIVITY", 20);
	box(64, portrait() ? 975 : 674, content_width(), 2, LINE);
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
	fb_rotation_init(last_command);
#ifndef FB_UI_HOST
	mt_disp_update(0, 0, STRIDE, WIDTH * 2);
	fastboot_publish("talih-ui", "M4");
	fastboot_publish("talih-rotation", rotation_value);
	fastboot_publish("talih-gravity", fb_rotation_gravity());
	dprintf(ALWAYS, "[FBUI] M4 ready: overlay=%p 1600x2176 rot=90\n", pixels);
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
	if (!key && !previous_key && !holding) {
		int next = fb_rotation_poll(now, rotation);
		if (rotation != next) {
			rotation = next;
			snprintf(rotation_value, sizeof(rotation_value), "%d", rotation);
			draw_screen();
			present(0, 0, screen_width(), screen_height());
		}
	}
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
	footer(portrait() ? "USB busy   /   Keep cable connected" :
	       "USB operation in progress   /   Keep cable connected", AMBER);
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
	box(panel_x() + 30, panel_y() + 142, 454, 40, PANEL);
	text(panel_x() + 30, panel_y() + 142, 2, WHITE, line, 28);
	present(panel_x() + 30, panel_y() + 142, 454, 40);
	progress_bar(value, BLUE);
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
	if (success)
		progress_bar(100, GREEN);
	if (!strncmp(operation, "set_active", 10))
		slot();
	keys_hint();
}
