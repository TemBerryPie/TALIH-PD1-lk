/* 选模阶段由平台线程绘制；启动 USB 后只允许 fastboot 线程绘制。 */
#include <stdint.h>
#include <string.h>
#include <video_font.h>
#include "talih_menu.h"
#include "talih_zh.h"

#ifdef FB_UI_HOST
#define TALIH_BUILD_TAG "Host preview"
#else
#include <bootctrl.h>
#include <part_interface.h>
#include <platform/partition.h>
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
#else
static unsigned presented_area;
#endif
static uint32_t *pixels;
static volatile int usb_configured;
static volatile unsigned usb_disconnects;
static int shown_usb, active, visible, percent, navigating;
/* One fetch can span many commands. Only a successful, gapless prefix
 * starting at zero can be promoted to a completed partition. */
static struct {
	enum { FETCH_NONE, FETCH_ACTIVE, FETCH_PARTIAL, FETCH_COMPLETE, FETCH_FAILED } state;
	char name[48]; /* full cmd_fetch name, never the truncated display text */
	uint64_t total, offset, end, pos;
	unsigned disconnects;
	int prefix, busy;
	char lines[2][32];
} fetch;
static uint32_t last_frame, last_command, pressed_at;
static unsigned previous_key, stable_key;
static int armed, holding, confirming;
static unsigned last_step;
static char operation[31];
#define TR(zh, en) (chinese ? (zh) : (en))
static const char *const part_names[] = { "boot_a", "boot_b", "super", "expdb" };
static uint64_t part_sizes[4];
static const char *early_slot;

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
	/* 限宽单位为半角字符；只接受 ASCII 和字表中的三字节 UTF-8。 */
	while (*s && max_chars > 0) {
		const unsigned char *p = (const unsigned char *)s;
		unsigned ch = *p;
		const uint16_t *wide = NULL;
		int i, j, cells;
		++s;
		if ((ch & 0xf0) == 0xe0 && (p[1] & 0xc0) == 0x80 && (p[2] & 0xc0) == 0x80) {
			wide = talih_zh_glyph(((ch & 15) << 12) | ((p[1] & 63) << 6) | (p[2] & 63));
			s += 2;
		}
		if (ch < 32 || ch > 126)
			ch = '?';
		cells = wide ? 2 : 1;
		if (cells > max_chars || x + cells * 8 * scale > screen_width())
			break;
		for (i = 0; i < 16; i++) {
			unsigned row = wide ? wide[i] : mtk_vdo_fntdata[ch * MTK_VFH + i] << 8;
			for (j = 0; j < 8 * cells; j++)
				if (row & (0x8000U >> j))
					box(x + j * scale, y + i * scale, scale, scale, color);
		}
		x += cells * 8 * scale;
		max_chars -= cells;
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
	(void)x; (void)y;
	presented_area += w * h;
#endif
}

static void connection(void)
{
	int x;
	if (early_menu) {
		text(screen_width() - 274, 49, 2, BLUE, "LITTLE KERNEL", 13);
		return;
	}
	shown_usb = usb_configured;
	x = screen_width() - (shown_usb ? 272 : 304);
	box(screen_width() - 344, 42, 280, 50, BG);
	box(x - 28, 59, 12, 12, shown_usb ? GREEN : AMBER);
	text(x, 49, 2, WHITE, shown_usb ? TR("USB 已连接", "USB connected") : TR("等待连接 USB", "Waiting for USB"), 15);
	present(screen_width() - 344, 42, 280, 50);
}

static void slot(void)
{
	const char *value = early_menu ? early_slot : fastboot_get_var("current-slot");
	if (!value)
		value = "";
	if (*value == '_')
		++value;
	box(64, 244, 462, 36, BG);
	text(64, 246, 2, MUTED, TR("当前槽位", "Active slot"), 11);
	text(268, 246, 2, GREEN, *value == 'b' ? "B" : *value == 'a' ? "A" : "-", 1);
	present(64, 244, 462, 36);
}

static int info_page(void)
{
	return page == PAGE_DEVICE || page == PAGE_PARTS;
}

static void item_text(int x, int y, int scale, uint32_t color, enum fb_ui_action action, int cells)
{
	text(x, y, scale, color, caption(action), cells);
	if (is_bank_entry(action) && bank_page.state == TALIH_BANK_VALID) {
		/* Keep the side and number prominent; the narrow list still fits 16 ASCII cells at 2x. */
		int label_scale = cells < 3 + 16 ? 2 : scale;
		text(x + 3 * 8 * scale, y + 8 * (scale - label_scale), label_scale, color,
		     bank_page.labels[action - FB_UI_BANK_1], 16);
	}
}

static void menu(void)
{
	const struct menu_page_data *data = current_page();
	int compact = data->count > 5;
	int step = compact ? 52 : 63, height = compact ? 46 : 54;
	int i, width = portrait() ? 672 : 400;
	if (info_page()) {
		int y = portrait() ? 884 : 586;
		box(64, y, content_width(), 54, BLUE);
		text(84, y + 3, 3, BG, caption(FB_UI_BACK), 12);
		text(screen_width() - 100, y + 11, 2, BG, "<", 1);
		present(64, y, content_width(), 54);
		return;
	}
	box(64, 334, width, 306, BG);
	for (i = 0; i < (int)data->count; i++) {
		enum fb_ui_action action = data->items[i];
		int y = 334 + step * i, center = y + height / 2;
		int focus = selected == i, disabled = entry_disabled(action);
		int scale = compact || (!portrait() && action == FB_UI_KMEMLEAK && !chinese) ? 2 : 3;
		uint32_t fill = disabled ? LINE : confirming ? AMBER : BLUE;
		uint32_t ink = disabled ? MUTED : focus ? BG : WHITE;
		box(64, y, width, height, focus ? fill : PANEL);
		item_text(84, center - 8 * scale, scale, ink, action, (width - 60) / (8 * scale));
		if (focus)
			text(64 + width - 36, center - 16, 2, ink, ">", 1);
	}
	present(64, 334, width, 306);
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
	if (info_page())
		footer(TR("电源键返回上级", "POWER  Back"), MUTED);
	else if (entry_disabled(focused()))
		footer(TR("音量键选择", "VOL +/-  Move"), MUTED);
	else if (is_navigation(focused()))
		footer(TR("音量键选择    /    电源键确认", "VOL +/-  Move    POWER  Select"), MUTED);
	else if (chinese && portrait())
		footer("音量键选择  /  长按电源键三秒后松开确认", MUTED);
	else
		footer(TR("音量键选择    /    长按电源键三秒后松开确认",
		          "VOL +/-  Move    POWER  Hold 3s, release"), MUTED);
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
	text(x + 30, y + (fetch.state && portrait() ? 72 : 92), 2, WHITE, operation, 29);
	text(x + 30, y + 142, 2, MUTED, detail, 29);
	box(x + 30, bar_y(), panel_width() - 62, 10, LINE);
	present(x, y, panel_width(), panel_height());
}

/* floor(100 * pos / total), including very large partition byte counts. */
static unsigned progress_percent(uint64_t pos, uint64_t total)
{
	if (!total)
		return 0;
	if (pos <= (uint64_t)-1 / 100)
		return (unsigned)(pos * 100 / total);
	/* In this range the truncated divisor can overestimate by at most one. */
	uint64_t step = total / 100;
	unsigned p = (unsigned)(pos / step);
	return p - (pos - p * step < (p * (total % 100) + 99) / 100);
}

/* Only touch changed ASCII cells, not the whole status panel or footer. */
static void fetch_line(int row, const char *s)
{
	char *old = fetch.lines[row];
	int x = panel_x() + 30, y = panel_y() + (portrait() ? 112 : 138) + row * 40;
	int first = 0, n = strlen(s), end = strlen(old);
	while (first < n && s[first] == old[first])
		first++;
	if (n == end) {
		while (end > first && s[end - 1] == old[end - 1])
			end--;
	} else if (n > end) {
		end = n;
	}
	if (first == end)
		return;
	x += 16 * first;
	box(x, y, 16 * (end - first), 32, PANEL);
	text(x, y, 2, row ? MUTED : WHITE, s + first, end - first);
	present(x, y, 16 * (end - first), 32);
	memcpy(old, s, n + 1);
}

static void fetch_numbers(uint32_t color)
{
	char line[32], label[8];
	int x = panel_x() + 30, y = bar_y(), w = panel_width() - 62;
	unsigned shift = fetch.total < (1ULL << 20) ? 0 : (fetch.total >> 20) < 100000000 ? 20 : 40;
	int value = progress_percent(fetch.pos, fetch.total);
	/* A final payload is not a successful final acknowledgement. */
	if (fetch.prefix && value == 100 && fetch.state != FETCH_COMPLETE)
		value = 99;
	if (fetch.prefix)
		snprintf(label, sizeof(label), "%u%%", (unsigned)value);
	else
		snprintf(label, sizeof(label), "POS");
	/* Use exact seek positions when both byte counts fit in 28 cells. */
	if (!fetch.prefix && fetch.total < 100000000000ULL)
		snprintf(line, sizeof(line), "POS %llu/%lluB", (unsigned long long)fetch.pos,
			 (unsigned long long)fetch.total);
	else
		snprintf(line, sizeof(line), "%s %llu/%llu %s", label,
			 (unsigned long long)(fetch.pos >> shift), (unsigned long long)(fetch.total >> shift),
			 !shift ? "B" : shift == 20 ? "MiB" : "TiB");
	fetch_line(0, line);
	if (fetch.prefix)
		snprintf(line, sizeof(line), "READ %llu B", (unsigned long long)fetch.pos);
	else
		snprintf(line, sizeof(line), "READ %u/%u B", (unsigned)(fetch.pos - fetch.offset),
			 (unsigned)(fetch.end - fetch.offset)); /* bounded by max-fetch-size */
	fetch_line(1, line);
	if (fetch.prefix && percent == value)
		return;
	if (fetch.prefix) {
		int start = w * percent / 100;
		int width = w * value / 100 - start;
		box(x + start, y, width, 10, color);
		present(x + start, y, width, 10);
	} else {
		/* A seek is a position marker, never a filled partition bar. */
		int mark = (w - 6) * value / 100;
		box(x, y, w, 10, LINE);
		box(x + mark, y, 6, 10, color);
		present(x, y, w, 10);
	}
	percent = fetch.prefix ? value : -1;
}

static void fetch_panel(int full)
{
	const char *label = fetch.prefix ? TR("分区传输", "Partition fetch") : TR("本次传输", "Range fetch");
	uint32_t color = BLUE;
	if (fetch.state == FETCH_FAILED) {
		label = TR("失败", "Failed");
		color = RED;
	} else if (fetch.state == FETCH_COMPLETE) {
		label = TR("完成", "Complete");
		color = GREEN;
	} else if (!fetch.prefix && fetch.state == FETCH_PARTIAL) {
		label = TR("本次传输 OK", "Range OK");
	}
	if (full) {
		status(label, color, "");
		memset(fetch.lines, 0, sizeof(fetch.lines));
	} else {
		/* An abort may already have a getvar waiting. Repaint just the
		 * heading, accent and counters; leave the footer to idle polling. */
		int x = panel_x(), y = panel_y();
		box(x, y, 6, panel_height(), color);
		present(x, y, 6, panel_height());
		box(x + 30, y + 24, 15 * 24, 48, PANEL);
		text(x + 30, y + 24, 3, color, label, 15);
		present(x + 30, y + 24, 15 * 24, 48);
	}
	percent = 0;
	fetch_numbers(color);
}

static void header(void)
{
	box(64, 126, content_width(), 154, BG);
	const struct menu_page_data *data = current_page();
	text(64, 136, portrait() ? 3 : 5, WHITE, chinese ? data->zh : data->en, 11);
	text(portrait() ? 348 : 538, 164, 2, BLUE, TALIH_BUILD_TAG, 24);
	text(portrait() ? 348 : 538, 206, 2, MUTED, "MT8788  /  UFS  /  VAB", 29);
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
		item_text(218, 145, 3, WHITE, action, width / 24);
		text(218, 201, 2, MUTED, local ? TR("长按电源键 / 松开取消", "Hold POWER / Release to cancel") :
		     TR("USB 重启", "Reboot requested by USB"), width / 16);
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
		text(218, 201, 2, GREEN, TR("松开确认 / 音量键取消", "Release POWER / VOL to cancel"), width / 16);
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
		open_page(PAGE_USB, action);
		menu();
		footer(TR("重启", "Restarting   /   Please wait"), AMBER);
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

static void read_sizes(void)
{
#ifndef FB_UI_HOST
	int i, j;
	/* 按索引只读枚举 GPT，不经可能调用 get_suffix() 的别名查找。 */
	memset(part_sizes, 0, sizeof(part_sizes));
	for (i = 0; i < PART_MAX_COUNT; ++i) {
		char *name = NULL;
		if (partition_get_name(i, &name) || !name)
			continue;
		for (j = 0; j < 4; ++j)
			if (!strcmp(name, part_names[j]))
				part_sizes[j] = partition_get_size(i);
	}
#endif
}

static void information(void)
{
	static const char *const keys[] = { "Model", "Platform", "Display", "Build" };
	static const char *const values[] = {
		"XPad 2023 / TALIH-PD1", "MT8788 / UFS / VAB", "HX83102P / 1600 x 2176", TALIH_BUILD_TAG
	};
	int i, step = portrait() ? 132 : 59;
	for (i = 0; i < 4; i++) {
		char size[24];
		int y = 334 + i * step;
		const char *label = keys[i], *value = values[i];
		if (page == PAGE_PARTS) {
			uint64_t n = part_sizes[i];
			label = part_names[i];
			value = "N/A";
			if (n && n != (uint64_t)-1) {
				snprintf(size, sizeof(size), "%u MiB", (unsigned)(n >> 20));
				value = size;
			}
		}
		box(64, y, content_width(), step - 6, PANEL);
		text(84, y + (portrait() ? 18 : 10), 2, MUTED, label, 16);
		text(portrait() ? 84 : 420, y + (portrait() ? 70 : 10), 2, WHITE, value, 30);
	}
	present(64, 334, content_width(), 4 * step);
}

static const char *entry_status(enum talih_entry_state state)
{
	switch (state) {
	case TALIH_ENTRY_MISSING: return TR("缺失", "Missing");
	case TALIH_ENTRY_READY: return TR("就绪", "Ready");
	case TALIH_ENTRY_INVALID: return TR("无效", "Invalid");
	default: return TR("不可用", "Unavailable");
	}
}

static const char *bank_status(unsigned index)
{
	switch (bank_page.state) {
	case TALIH_BANK_VALID:
		return bank_page.entries[index] == TALIH_ENTRY_MISSING ? TR("空白", "Empty") :
		       entry_status(bank_page.entries[index]);
	case TALIH_BANK_BLANK: return TR("载体空白", "Blank carrier");
	case TALIH_BANK_VENDOR: return TR("载体非空: 标准 vendor", "Not empty: standard vendor");
	case TALIH_BANK_FOREIGN: return TR("载体非空: 未知内容", "Not empty: unknown data");
	case TALIH_BANK_INVALID: return TR("Boot Bank 损坏", "Damaged Boot Bank");
	default: return TR("载体不可用", "Carrier unavailable");
	}
}

static void details(void)
{
	enum fb_ui_action action = focused();
	const char *line = early_menu ? TR("启动管理器", "Boot manager") : "LK Fastboot / USB";
	const char *extra = NULL, *hint;
	int disabled = entry_disabled(action);
	int x = panel_x(), y = panel_y();
	if (page == PAGE_USB)
		return;
	if (info_page()) {
		information();
		return;
	}
	switch (action) {
	case FB_UI_ENTRIES:
		line = "Boot Bank B / A  +  LP";
		extra = TR("仅本次启动", "This boot only");
		break;
	case FB_UI_SOURCE_B:
	case FB_UI_SOURCE_A:
		line = action == FB_UI_SOURCE_B ? "B1 - B4" : "A1 - A4";
		extra = TR("仅本次启动", "This boot only");
		break;
	case FB_UI_BANK_1:
	case FB_UI_BANK_2:
	case FB_UI_BANK_3:
	case FB_UI_BANK_4:
		line = bank_status(action - FB_UI_BANK_1);
		if (!disabled)
			extra = TR("仅本次启动", "This boot only");
		break;
	case FB_UI_SOURCE_LP:
		line = "4 x 32 MiB";
		extra = TR("仅本次启动", "This boot only");
		break;
	case FB_UI_ENTRY_1:
	case FB_UI_ENTRY_2:
	case FB_UI_ENTRY_3:
	case FB_UI_ENTRY_4:
		line = entry_status(entry_states[action - FB_UI_ENTRY_1]);
		extra = disabled ? "32 MiB" : TR("32 MiB  /  仅本次启动", "32 MiB  /  This boot only");
		break;
	case FB_UI_START:
		line = TR("默认启动", "Default boot");
		extra = "Android / VAB";
		break;
	case FB_UI_RECOVERY: line = "Android Recovery"; break;
	case FB_UI_FASTBOOT: line = "LK Fastboot / USB"; break;
	case FB_UI_DEVICE: line = "TALIH-PD1 / MT8788"; break;
	case FB_UI_PARTITIONS: line = "GPT / UFS"; break;
	case FB_UI_DEBUG: line = "ftrace / kmemleak"; break;
	case FB_UI_LANGUAGE: line = TR("仅本次有效", "This session only"); break;
	case FB_UI_FTRACE:
	case FB_UI_KMEMLEAK:
		line = TR("仅本次有效", "This boot only");
		extra = action == FB_UI_FTRACE ? "androidboot.boot_trace=1" : "kmemleak=on";
		break;
	case FB_UI_BACK:
		if (page == PAGE_SOURCES)
			line = caption(FB_UI_ADVANCED);
		else if (page == PAGE_ENTRIES || page == PAGE_BANK_B || page == PAGE_BANK_A)
			line = TR(pages[PAGE_SOURCES].zh, pages[PAGE_SOURCES].en);
		break;
	default: break;
	}
	if (disabled)
		hint = TR("不可启动", "Cannot boot");
	else if (is_navigation(action))
		hint = TR("电源键确认", "Press POWER");
	else
		hint = TR("长按电源键三秒后松开确认", "Hold POWER 3s, then release");
	box(x, y, panel_width(), panel_height(), PANEL);
	item_text(x + 24, y + 24, 2, disabled ? MUTED : GREEN, action, 29);
	text(x + 24, y + 80, 2, WHITE, line, 29);
	if (extra)
		text(x + 24, y + 130, 2, MUTED, extra, 29);
	text(x + 24, y + panel_height() - 62, 2, MUTED, hint, 29);
	present(x, y, panel_width(), panel_height());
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
	if (info_page()) {
		text(64, 290, 2, MUTED, page == PAGE_PARTS ? "GPT / UFS" : "TALIH-PD1", 16);
	} else {
		text(64, 290, 2, MUTED, TR("请选择", "BOOT OPTIONS"), 18);
		text(panel_x(), panel_y() - 44, 2, MUTED, page == PAGE_USB ?
		     TR("操作", "ACTIVITY") : TR("信息", "DETAILS"), 20);
	}
	box(64, portrait() ? 975 : 674, content_width(), 2, LINE);
	connection();
	menu();
	if (page == PAGE_USB) {
		if (fetch.state) {
			fetch_panel(1);
		} else {
			operation[0] = 0;
			status(TR("就绪", "Ready"), GREEN, TR("等待 USB 操作", "Waiting for a command"));
		}
	} else {
		details();
	}
	keys_hint();
	present(0, 0, screen_width(), screen_height());
}

static int start_ui(int early)
{
	early_menu = early;
	open_page(early ? PAGE_BOOT : PAGE_USB, FB_UI_START);
	armed = holding = confirming = navigating = active = visible = 0;
	memset(&fetch, 0, sizeof(fetch));
	previous_key = stable_key = 0;
#ifndef FB_UI_HOST
	uint32_t *base = mt_get_fb_addr();
	if (!base || mt_get_fb_size() != PAGE_BYTES || DISP_GetScreenWidth() != STRIDE ||
	    DISP_GetScreenHeight() != WIDTH * 2 || DISP_GetFBRamSize() < 2 * PAGE_BYTES) {
		dprintf(CRITICAL, "[FBUI] no compatible framebuffer, USB only\n");
		return 0;
	}
	if (early)
		early_slot = bcab_cached_suffix();
	/* BOOT_MENU_LAYER is the second page, above the boot logo. */
	pixels = base + PAGE_BYTES / sizeof(*base);
	owner = current_thread;
#endif
	last_command = current_time();
	snprintf(rotation_value, sizeof(rotation_value), "%d", rotation);
	draw_screen();
	fb_rotation_init(last_command);
#ifndef FB_UI_HOST
	mt_disp_update(0, 0, STRIDE, WIDTH * 2);
	dprintf(ALWAYS, "[FBUI] %s %s overlay=%p rot=%d\n", TALIH_BUILD_TAG,
		early ? "boot menu" : "fastboot", pixels, rotation);
#endif
	return 1;
}

void fb_ui_init(void)
{
	if (!start_ui(0))
		return;
	fastboot_publish("talih-ui", "M9");
	fastboot_publish("talih-rotation", rotation_value);
	fastboot_publish("talih-gravity", fb_rotation_gravity());
}

#ifndef FB_UI_HOST
enum fb_ui_action talih_boot_menu(void)
{
	enum fb_ui_action action;
	if (!start_ui(1))
		return FB_UI_FASTBOOT;
	do {
		thread_sleep(50);
		action = fb_ui_poll();
	} while (action == FB_UI_NONE);
	fb_ui_release_overlay();
	return action;
}

void fb_ui_release_overlay(void)
{
	fb_ui_shutdown();
	if (!pixels)
		return;
	/* 清掉独立的菜单层，恢复透明，不触碰第一页的 Logo。 */
	memset(pixels, 0, PAGE_BYTES);
	arch_clean_cache_range((addr_t)pixels, PAGE_BYTES);
	pixels = NULL;
	owner = NULL;
}
#endif

void fb_ui_usb(int online)
{
	/* May be called in USB interrupt context. Even a short disconnect
	 * between two polls must break the contiguous fetch chain. */
	if (!online)
		usb_disconnects++;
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
	if (!early_menu && usb_configured != shown_usb)
		connection();
	if (fetch.busy && (fetch.state != FETCH_PARTIAL || !fetch.prefix ||
	                   now - last_command >= 1500 || fetch.disconnects != usb_disconnects)) {
		fetch.busy = 0;
		keys_hint();
	}
	if (!early_menu && now - last_command < 1500)
		return FB_UI_NONE;
	key = keys();
	if (!key && !previous_key && !holding) {
		int next = fb_rotation_poll(now, rotation);
		if (rotation != next) {
			rotation = next;
			snprintf(rotation_value, sizeof(rotation_value), "%d", rotation);
			draw_screen();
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
			countdown(focused(), now - pressed_at, 1);
			if (now - pressed_at >= CONFIRM_MS) {
				confirming = 1;
				menu();
			}
		}
		return FB_UI_NONE;
	}
	stable_key = key;
	if (confirming && !key && !entry_disabled(focused())) {
		holding = confirming = armed = 0;
		return focused();
	}
	if (navigating && !key) {
		navigating = 0;
		navigate(focused());
		if (page == PAGE_PARTS)
			read_sizes();
		draw_screen();
		return FB_UI_NONE;
	}
	navigating = 0;
	cancel_hold();
	if (key && (key & (key - 1))) {
		armed = 0;
	} else if (key == KEY_UP || key == KEY_DOWN) {
		int count = current_page()->count;
		selected = (selected + (key == KEY_UP ? count - 1 : 1)) % count;
		menu();
		details();
		keys_hint();
	} else if (key == KEY_POWER && !entry_disabled(focused())) {
		if (is_navigation(focused())) {
			navigating = 1;
		} else {
			holding = 1;
			pressed_at = now;
			countdown(focused(), 0, 1);
			footer(TR("音量键取消", "Local selection   /   VOL to cancel"), AMBER);
		}
	}
	return FB_UI_NONE;
}

static void usb_busy(void)
{
	footer(chinese ? "USB 传输中" : portrait() ? "USB busy   /   Keep cable connected" :
	       "USB operation in progress   /   Keep cable connected", AMBER);
}

void fb_ui_menu_error(const char *reason)
{
	talih_menu_cancel();
	if (!pixels)
		return;
	armed = navigating = holding = confirming = 0;
	memset(&fetch, 0, sizeof(fetch));
	last_command = current_time();
	open_page(PAGE_USB, FB_UI_MANAGER);
	draw_screen();
	status(TR("失败", "Failed"), RED, reason);
}

void fb_ui_begin(const char *command)
{
	uint32_t now = current_time();
	if (!pixels)
		return;
	active = 1;
	armed = navigating = 0;
	cancel_hold();
	if (page != PAGE_USB) {
		talih_menu_cancel();
		open_page(PAGE_USB, FB_UI_START);
		draw_screen();
	}
	/* Keep automatic getvar probes from hiding the last transfer result. */
	visible = strncmp(command, "getvar:", 7) || (!fetch.state && now - last_command >= 1500);
	if (!visible)
		return;
	if (shown_usb != usb_configured)
		connection();
	/* Wait for cmd_fetch to resolve the real partition and validate bounds.
	 * A rejected request still gets a normal FAIL, without echoing its args. */
	if (!strncmp(command, "fetch:", 6)) {
		memcpy(operation, "fetch", sizeof("fetch"));
		return;
	}
	fetch.state = FETCH_NONE;
	fetch.busy = 0;
	/* Do not echo OEM arguments or arbitrary download contents to the screen. */
	snprintf(operation, sizeof(operation), "%s", !strncmp(command, "oem ", 4) ? "OEM command" : command);
	percent = -1;
	last_frame = now;
	status(TR("处理中", "Working"), BLUE, "");
	usb_busy();
}

void fb_ui_fetch_begin(const char *name, uint64_t total, uint64_t offset, uint64_t size)
{
	unsigned generation = usb_disconnects;
	int next;
	if (!active || !visible || offset > total || size > total - offset)
		return;
	next = fetch.state == FETCH_PARTIAL && fetch.prefix && fetch.disconnects == generation &&
	       fetch.pos == offset && fetch.total == total && size && !strcmp(fetch.name, name);
	fetch.state = FETCH_ACTIVE;
	fetch.prefix = next || (!offset && size);
	fetch.disconnects = generation;
	fetch.total = total;
	fetch.offset = fetch.pos = offset;
	fetch.end = offset + size;
	snprintf(operation, sizeof(operation), "fetch:%s", name);
	if (!next) {
		snprintf(fetch.name, sizeof(fetch.name), "%s", name);
		fetch_panel(1);
		last_frame = current_time();
	}
	if (!fetch.busy) {
		fetch.busy = 1;
		usb_busy();
	}
}

void fb_ui_fetch_progress(uint64_t position, int streaming)
{
	uint32_t now;
	/* Only cmd_fetch, on the fastboot thread, reports successful USB writes. */
	if (fetch.state != FETCH_ACTIVE || position < fetch.pos || position > fetch.end)
		return;
	fetch.pos = position;
	if (!streaming)
		return;
	now = current_time();
	if (now - last_frame < 250)
		return;
	last_frame = now;
	if (!fetch.prefix || progress_percent(position, fetch.total) != (unsigned)percent)
		fetch_numbers(BLUE);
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
	if (!active || !visible || fetch.state || !total || done > total)
		return;
	now = current_time();
	if (now - last_frame < 150)
		return;
	last_frame = now;
	value = progress_percent(done, total);
	if (value == percent)
		return;
	percent = value;
	snprintf(line, sizeof(line), "%u%%   %u / %u MiB", (unsigned)value,
		 (unsigned)(done >> 20), (unsigned)(total >> 20));
	box(panel_x() + 30, panel_y() + 142, panel_width() - 52, 40, PANEL);
	text(panel_x() + 30, panel_y() + 142, 2, WHITE, line, 28);
	present(panel_x() + 30, panel_y() + 142, panel_width() - 52, 40);
	progress_bar(value, BLUE);
}

void fb_ui_end(int success, const char *message)
{
	if (!active)
		return;
	active = 0;
	last_command = current_time();
	if (shown_usb != usb_configured)
		connection();
	if (!visible)
		return;
	if (fetch.state == FETCH_ACTIVE) {
		if (!success || fetch.pos != fetch.end || fetch.disconnects != usb_disconnects)
			fetch.state = FETCH_FAILED;
		else if (fetch.prefix && fetch.pos == fetch.total)
			fetch.state = FETCH_COMPLETE;
		else
			fetch.state = FETCH_PARTIAL;
		if (fetch.state == FETCH_PARTIAL && fetch.prefix) {
			/* The next command may be another slice. Keep the panel and
			 * footer in place; polling restores the key hint when idle. */
			fetch_numbers(BLUE);
			last_frame = last_command;
			return;
		}
		fetch_panel(0);
		return;
	}
	fetch.state = FETCH_NONE;
	fetch.busy = 0;
	status(success ? TR("完成", "Complete") : TR("失败", "Failed"), success ? GREEN : RED,
	       success ? TR("就绪", "Ready for next command") : message ? message : "Transfer stopped");
	if (success)
		progress_bar(100, GREEN);
	if (!strncmp(operation, "set_active", 10))
		slot();
	keys_hint();
}
