/* Host build: cc -std=c99 -idirafter include app/mt_boot/tests/test_fastboot_ui.c -o test_ui */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define FB_UI_HOST
#define TALIH_FASTBOOT_UI
static unsigned mock_keys;
static uint32_t now;
static const char *mock_slot = "a", *mock_ui;
static void fastboot_publish(const char *name, const char *value)
{
	if (!strcmp(name, "talih-ui"))
		mock_ui = value;
}
static uint32_t current_time(void) { return now; }
static void thread_sleep(unsigned ms) { now += ms; }
static const char *fastboot_get_var(const char *name)
{
	assert(!strcmp(name, "current-slot"));
	return mock_slot;
}
static unsigned char mock_id = 2, mock_ctrl = 1;
static int mock_read_error, writes, mock_xyz[3] = { 0, 0, 256 };
static int mxc_read(uint8_t reg, uint8_t *data, unsigned len)
{
	if (mock_read_error)
		return -1;
	if (reg == 0x0e && len == 1)
		*data = mock_id;
	else if (reg == 0x0d && len == 1)
		*data = mock_ctrl;
	else {
		assert(reg == 3 && len == 6);
		for (int i = 0; i < 3; i++) {
			uint16_t value = (uint16_t)(mock_xyz[i] * 16);
			data[i * 2] = value >> 8;
			data[i * 2 + 1] = value & 255;
		}
	}
	return 0;
}
static int mxc_ctrl(uint8_t value)
{
	writes++;
	mock_ctrl = value;
	return 0;
}
#include "../fastboot_rotation.c"
#include "../fastboot_ui.c"

static unsigned scans, bank_scans;
static int mock_scan_error, mock_bank_error;
static enum talih_entry_state mock_entries[TALIH_ENTRY_COUNT];
static struct talih_bank_page mock_bank;
static char scanned_side;
static unsigned menu_cancels;

void talih_menu_cancel(void)
{
	menu_cancels++;
}

void talih_bank_menu(char side, struct talih_bank_page *out)
{
	assert(page == PAGE_SOURCES && !active && !mock_keys);
	assert((side == 'b' && focused() == FB_UI_SOURCE_B) ||
	       (side == 'a' && focused() == FB_UI_SOURCE_A));
	bank_scans++;
	scanned_side = side;
	if (!mock_bank_error)
		*out = mock_bank;
}

void talih_menu_scan(enum talih_entry_state states[TALIH_ENTRY_COUNT])
{
	assert(page == PAGE_SOURCES && !active && focused() == FB_UI_SOURCE_LP && !mock_keys);
	scans++;
	if (!mock_scan_error)
		memcpy(states, mock_entries, sizeof(mock_entries));
}

const char *talih_entry_name(unsigned index)
{
	static const char *const names[] = { "lkboot_1", "lkboot_2", "lkboot_3", "lkboot_4" };
	assert(index < TALIH_ENTRY_COUNT);
	return names[index];
}

static uint32_t frame[WIDTH * HEIGHT * 4 + 2];
static enum fb_ui_action sample(unsigned keys, unsigned ms)
{
	mock_keys = keys;
	now += ms;
	return fb_ui_poll();
}

static void key(unsigned keys)
{
	assert(sample(keys, 50) == FB_UI_NONE);
	assert(sample(keys, 50) == FB_UI_NONE);
}

static void preview(const char *path)
{
	FILE *fp = fopen(path, "wb");
	assert(fp);
	assert(fwrite(pixels, 1, PAGE_BYTES, fp) == PAGE_BYTES);
	fclose(fp);
}

static void pose(int x, int y, int z, unsigned count)
{
	mock_xyz[0] = x;
	mock_xyz[1] = y;
	mock_xyz[2] = z;
	while (count--)
		assert(sample(0, 150) == FB_UI_NONE);
}

static void test_rotation(const char *prefix)
{
	static const int poses[][3] = {
		{ 0, 256, 0 }, { -256, 0, 270 }, { 0, -256, 180 }, { 256, 0, 90 }
	};
	char path[256];

	/* 34 and 36 degrees from flat, then the diagonal dead band. */
	assert(orientation(0, 143, 212) == -1);
	assert(orientation(0, 150, 207) == 0);
	assert(orientation(-150, 0, -207) == 270);
	assert(orientation(166, 195, 0) == 0);
	assert(orientation(175, 187, 0) == -1);
	assert(orientation(130, -34, -13) == 90);
	assert(orientation(33, -13, 45) == -1);
	pose(0, 0, 256, 5);
	pose(-176, 181, 0, 5);
	pose(0, -50, 0, 5);
	pose(0, -512, 0, 5);
	assert(rotation == 90);
	for (unsigned i = 0; i < sizeof(poses)/sizeof(poses[0]); i++) {
		int old = rotation;
		pose(poses[i][0], poses[i][1], 0, 3);
		assert(rotation == old);
		pose(poses[i][0], poses[i][1], 0, 1);
		assert(rotation == poses[i][2]);
		if (prefix) {
			snprintf(path, sizeof(path), "%s%d.raw", prefix, rotation);
			preview(path);
		}
		pose(0, 0, 256, 5);
		assert(rotation == poses[i][2]);
	}
	pose(-256, 0, 0, 4);
	assert(rotation == 270);
	mock_read_error = 1;
	pose(0, 0, 0, 2);
	assert(rotation == 270);
	pose(0, 0, 0, 1);
	assert(rotation == 90 && !enabled && mock_ctrl == 1);
	assert(!strcmp(fb_rotation_gravity(), "unavailable"));
	mock_read_error = 0;
	mock_id = 0xff;
	fb_rotation_init(now);
	assert(!enabled && writes == 2);
	mock_id = 2;
	fb_rotation_init(now);
	pose(0, 0, 256, 5);
	assert(!strcmp(fb_rotation_gravity(), "0,0,256"));
}

static void tap(unsigned code)
{
	key(code);
	key(0);
}

static void check_launch(enum fb_ui_action expected)
{
	assert(focused() == expected);
	key(KEY_POWER);
	assert(sample(KEY_POWER, 2999) == FB_UI_NONE && !confirming);
	assert(sample(KEY_POWER, 1) == FB_UI_NONE && confirming);
	assert(sample(0, 50) == FB_UI_NONE);
	assert(sample(0, 50) == expected);
}

static void test_manager(const char *prefix)
{
	char path[256];
	int i;
	mock_xyz[0] = mock_xyz[1] = 0;
	mock_xyz[2] = 256;
	fb_ui_shutdown();
	early_slot = "_a";
	assert(start_ui(1) && page == PAGE_BOOT && chinese);
	key(KEY_UP | KEY_POWER);
	key(KEY_UP);
	assert(!armed && !holding && focused() == FB_UI_START);
	key(0);
	assert(armed);
	tap(KEY_POWER);
	assert(!holding && page == PAGE_BOOT);
	if (prefix) {
		snprintf(path, sizeof(path), "%sboot.raw", prefix);
		preview(path);
	}
	tap(KEY_UP);
	tap(KEY_UP);
	assert(focused() == FB_UI_ADVANCED);
	key(KEY_POWER);
	key(KEY_POWER | KEY_UP);
	key(0);
	assert(page == PAGE_BOOT);
	tap(KEY_POWER);
	assert(page == PAGE_ADVANCED && focused() == FB_UI_ENTRIES && !scans);
	tap(KEY_DOWN);
	assert(page == PAGE_ADVANCED && focused() == FB_UI_DEVICE);
	tap(KEY_POWER);
	assert(page == PAGE_DEVICE);
	tap(KEY_POWER);
	tap(KEY_DOWN);
	part_sizes[0] = part_sizes[1] = 32U << 20;
	part_sizes[2] = 15ULL << 30;
	part_sizes[3] = 20U << 20;
	tap(KEY_POWER);
	assert(page == PAGE_PARTS);
	pose(0, 256, 0, 4);
	assert(rotation == 0 && page == PAGE_PARTS);
	if (prefix) {
		snprintf(path, sizeof(path), "%sparts.raw", prefix);
		preview(path);
	}
	tap(KEY_POWER);
	tap(KEY_DOWN);
	assert(focused() == FB_UI_DEBUG);
	tap(KEY_DOWN);
	tap(KEY_POWER);
	assert(!chinese && page == PAGE_ADVANCED);
	if (prefix) {
		snprintf(path, sizeof(path), "%sen.raw", prefix);
		preview(path);
	}
	tap(KEY_POWER);
	tap(KEY_UP);
	tap(KEY_POWER);
	assert(page == PAGE_DEBUG && focused() == FB_UI_BACK);
	tap(KEY_DOWN);
	check_launch(FB_UI_FTRACE);
	for (i = 0; i < 3; i++) {
		fb_ui_shutdown();
		assert(start_ui(1));
		key(0);
		for (int j = 0; j < i; j++)
			tap(KEY_DOWN);
		check_launch(boot_items[i]);
	}
	fb_ui_shutdown();
	fb_ui_init();
	assert(!early_menu && page == PAGE_USB && !armed);
	now += 1600;
	key(0);
	tap(KEY_UP);
	tap(KEY_UP);
	assert(focused() == FB_UI_MANAGER);
	tap(KEY_POWER);
	assert(page == PAGE_BOOT && focused() == FB_UI_FASTBOOT);
	tap(KEY_POWER);
	assert(page == PAGE_USB && focused() == FB_UI_MANAGER);
	tap(KEY_POWER);
	tap(KEY_DOWN);
	tap(KEY_POWER);
	assert(page == PAGE_ADVANCED && current_page() == &pages[PAGE_ADVANCED]);
	assert(current_page()->count == 6);
	for (i = 0; i < 6; i++) {
		assert(focused() == advanced_items[i]);
		tap(KEY_DOWN);
	}
	assert(focused() == FB_UI_ENTRIES && !scans && !bank_scans);
	tap(KEY_UP);
	assert(focused() == FB_UI_BACK);
	tap(KEY_POWER);
	assert(page == PAGE_BOOT && focused() == FB_UI_ADVANCED);
	tap(KEY_POWER);
	assert(page == PAGE_ADVANCED && focused() == FB_UI_ENTRIES);
	key(KEY_POWER);
	fb_ui_begin("getvar:product");
	assert(page == PAGE_USB && !navigating && !armed && active);
	fb_ui_usb(0);
	fb_ui_end(1, "");
	assert(!shown_usb);
	key(0);
	assert(!armed);
	assert(talih_zh_glyph(0x542f) && !talih_zh_glyph(0xfffd));
	text(0, 0, 1, WHITE, "\xe4\xb8", 2);
	fb_ui_shutdown();
}

static void screen_preview(const char *prefix, const char *name)
{
	char path[256];
	if (prefix) {
		snprintf(path, sizeof(path), "%s%s-%d.raw", prefix, name, rotation);
		preview(path);
	}
}

static void enter_advanced(void)
{
	unsigned before = scans;
	assert(start_ui(1) && page == PAGE_BOOT && focused() == FB_UI_START);
	key(0);
	tap(KEY_UP);
	tap(KEY_UP);
	tap(KEY_POWER);
	assert(page == PAGE_ADVANCED && focused() == FB_UI_ENTRIES && scans == before);
}

static void enter_sources(void)
{
	unsigned lp = scans, banks = bank_scans;
	assert(page == PAGE_ADVANCED && focused() == FB_UI_ENTRIES);
	tap(KEY_POWER);
	assert(page == PAGE_SOURCES && focused() == FB_UI_SOURCE_B && current_page()->count == 4);
	assert(scans == lp && bank_scans == banks);
}

static void choose_lp(void)
{
	enter_sources();
	tap(KEY_DOWN);
	assert(focused() == FB_UI_SOURCE_A);
	tap(KEY_DOWN);
	assert(focused() == FB_UI_SOURCE_LP);
}

static void check_disabled(unsigned index)
{
	struct rectangle row = transform(64, 334 + 63 * index, 1, 1);
	enum menu_page before = page;
	enum fb_ui_action action = focused();
	if (page == PAGE_ENTRIES) {
		assert(action == FB_UI_ENTRY_1 + index && entry_states[index] != TALIH_ENTRY_READY);
		assert(!strcmp(caption(action), talih_entry_name(index)));
	} else {
		assert((page == PAGE_BANK_B || page == PAGE_BANK_A) && action == FB_UI_BANK_1 + index);
	}
	assert(entry_disabled(action) && pixels[row.y * STRIDE + row.x] == LINE);
	key(KEY_POWER);
	assert(sample(KEY_POWER, CONFIRM_MS + 500) == FB_UI_NONE);
	assert(!holding && !confirming && !navigating);
	key(0);
	assert(page == before && focused() == action);
}

static void test_entries(const char *prefix)
{
	unsigned i;
	rotation = 90;
	mock_xyz[0] = mock_xyz[1] = 0;
	mock_xyz[2] = 256;
	enter_advanced();
	assert(chinese && !strcmp(caption(focused()), "其它启动项"));
	screen_preview(prefix, "advanced");
	choose_lp();
	assert(!strcmp(caption(focused()), "逻辑分区 LP"));
	screen_preview(prefix, "sources-lp");
	key(KEY_POWER);
	assert(!scans && !bank_scans);
	key(0);
	assert(scans == 1 && current_page()->count == TALIH_ENTRY_COUNT + 1);
	assert(!memcmp(entry_states, mock_entries, sizeof(mock_entries)));
	screen_preview(prefix, "empty");
	for (i = 0; i < TALIH_ENTRY_COUNT; ++i) {
		check_disabled(i);
		tap(KEY_DOWN);
	}
	assert(focused() == FB_UI_BACK);
	tap(KEY_POWER);
	assert(page == PAGE_SOURCES && focused() == FB_UI_SOURCE_LP && scans == 1);

	mock_entries[0] = TALIH_ENTRY_UNAVAILABLE;
	mock_entries[1] = TALIH_ENTRY_INVALID;
	mock_entries[2] = TALIH_ENTRY_READY;
	tap(KEY_POWER);
	assert(!memcmp(entry_states, mock_entries, sizeof(mock_entries)));
	check_disabled(0);
	screen_preview(prefix, "unavailable");
	tap(KEY_DOWN);
	check_disabled(1);
	screen_preview(prefix, "invalid");
	tap(KEY_DOWN);
	assert(focused() == FB_UI_ENTRY_3 && !entry_disabled(focused()));
	pose(0, 256, 0, 4);
	assert(rotation == 0 && focused() == FB_UI_ENTRY_3);
	screen_preview(prefix, "ready");
	pose(-256, 0, 0, 4);
	assert(rotation == 270 && focused() == FB_UI_ENTRY_3 && scans == 2);
	screen_preview(prefix, "ready");
	key(KEY_POWER);
	assert(sample(KEY_POWER, CONFIRM_MS - 1) == FB_UI_NONE && holding && !confirming);
	key(0);
	assert(!holding && !confirming);
	key(KEY_POWER);
	assert(sample(KEY_POWER, CONFIRM_MS) == FB_UI_NONE && confirming);
	screen_preview(prefix, "release");
	key(KEY_POWER | KEY_DOWN);
	key(0);
	assert(!holding && !confirming && focused() == FB_UI_ENTRY_3 && scans == 2);

	/* Re-enter in English: the old READY must not survive a failed scan. */
	tap(KEY_DOWN);
	tap(KEY_DOWN);
	tap(KEY_POWER);
	assert(page == PAGE_SOURCES && focused() == FB_UI_SOURCE_LP);
	tap(KEY_DOWN);
	assert(focused() == FB_UI_BACK);
	tap(KEY_POWER);
	assert(page == PAGE_ADVANCED && focused() == FB_UI_ENTRIES);
	tap(KEY_UP);
	tap(KEY_UP);
	assert(focused() == FB_UI_LANGUAGE);
	tap(KEY_POWER);
	tap(KEY_DOWN);
	tap(KEY_DOWN);
	assert(!chinese && !strcmp(caption(focused()), "Boot images") && scans == 2);
	mock_scan_error = 1;
	choose_lp();
	screen_preview(prefix, "sources-en");
	tap(KEY_POWER);
	mock_scan_error = 0;
	for (i = 0; i < TALIH_ENTRY_COUNT; ++i)
		assert(entry_states[i] == TALIH_ENTRY_UNAVAILABLE);
	tap(KEY_DOWN);
	tap(KEY_DOWN);
	check_disabled(2);
	assert(scans == 3);
	screen_preview(prefix, "unavailable-en");
	fb_ui_shutdown();

	for (i = 0; i < TALIH_ENTRY_COUNT; ++i) {
		mock_entries[i] = TALIH_ENTRY_READY;
		enter_advanced();
		choose_lp();
		tap(KEY_POWER);
		for (unsigned j = 0; j < i; ++j)
			tap(KEY_DOWN);
		if (i == 0) {
			pose(0, -256, 0, 4);
			assert(rotation == 180 && focused() == FB_UI_ENTRY_1);
			screen_preview(prefix, "ready-en");
		}
		check_launch(FB_UI_ENTRY_1 + i);
		fb_ui_shutdown();
	}
	/* Even a stale navigation request cannot scan or reuse READY after USB starts. */
	fb_ui_init();
	navigate(FB_UI_ENTRIES);
	assert(page == PAGE_USB && entry_disabled(FB_UI_ENTRY_4) && scans == 3 + TALIH_ENTRY_COUNT);
	assert(!bank_scans);
	fb_ui_shutdown();
	chinese = 1;
	puts("PASS: early boot images, lazy scans, disabled states, rotation, cancellation, four actions and USB isolation");
}

/* Check all 16 cells in the actual details panel, including the last glyph. */
static void check_bank_label(const char *label)
{
	assert(strlen(label) == 16);
	for (unsigned i = 0; i < 16; i++) {
		for (int y = 0; y < 16; y++) {
			unsigned bits = mtk_vdo_fntdata[(unsigned char)label[i] * MTK_VFH + y];
			for (int x = 0; x < 8; x++) {
				struct rectangle r = transform(panel_x() + 24 + (3 + i) * 16 + 2*x,
				                               panel_y() + 24 + 2*y, 1, 1);
				assert(pixels[r.y * STRIDE + r.x] == (bits & (128U >> x) ? GREEN : PANEL));
			}
		}
	}
}

static void test_banks(const char *prefix)
{
	static const struct {
		enum talih_bank_state state;
		const char *zh, *en, *preview;
	} blocked[] = {
		{ TALIH_BANK_UNAVAILABLE, "载体不可用", "Carrier unavailable", "bank-unavailable" },
		{ TALIH_BANK_BLANK, "载体空白", "Blank carrier", "bank-blank" },
		{ TALIH_BANK_VENDOR, "载体非空: 标准 vendor", "Not empty: standard vendor", "bank-vendor" },
		{ TALIH_BANK_FOREIGN, "载体非空: 未知内容", "Not empty: unknown data", "bank-foreign" },
		{ TALIH_BANK_INVALID, "Boot Bank 损坏", "Damaged Boot Bank", "bank-damaged" }
	};
	unsigned lp = scans, banks = bank_scans;
	rotation = 90;
	mock_xyz[0] = mock_xyz[1] = 0;
	mock_xyz[2] = 256;
	mock_bank = (struct talih_bank_page){
		.state = TALIH_BANK_VALID,
		.entries = { TALIH_ENTRY_READY, TALIH_ENTRY_MISSING, TALIH_ENTRY_INVALID, TALIH_ENTRY_UNAVAILABLE },
		.labels = { "Talih_2027.01-r1", "", "Test-3", "Test-4" }
	};
	enter_advanced();
	enter_sources();
	assert(!strcmp(caption(focused()), "Boot Bank B"));
	screen_preview(prefix, "sources");
	key(KEY_POWER);
	key(KEY_POWER | KEY_UP);
	key(0);
	assert(page == PAGE_SOURCES && !bank_scans && scans == lp);
	tap(KEY_POWER);
	banks++;
	assert(page == PAGE_BANK_B && scanned_side == 'b' && current_page()->count == 5);
	assert(focused() == FB_UI_BANK_1 && !strcmp(caption(focused()), "B1"));
	assert(!entry_disabled(focused()) && entry_disabled(FB_UI_ENTRY_1));
	assert(!strcmp(bank_status(0), "就绪") && !strcmp(bank_status(1), "空白"));
	assert(!strcmp(bank_status(2), "无效") && !strcmp(bank_status(3), "不可用"));
	check_bank_label(mock_bank.labels[0]);
	screen_preview(prefix, "bank-b");
	pose(0, 256, 0, 4);
	assert(rotation == 0 && focused() == FB_UI_BANK_1);
	check_bank_label(mock_bank.labels[0]);
	screen_preview(prefix, "bank-b");
	key(KEY_POWER);
	assert(sample(KEY_POWER, CONFIRM_MS - 1) == FB_UI_NONE && holding && !confirming);
	key(0);
	assert(!holding && !confirming);
	key(KEY_POWER);
	assert(sample(KEY_POWER, CONFIRM_MS) == FB_UI_NONE && confirming);
	screen_preview(prefix, "bank-release");
	key(KEY_POWER | KEY_DOWN);
	key(0);
	assert(!holding && !confirming && focused() == FB_UI_BANK_1);
	for (unsigned i = 1; i < TALIH_ENTRY_COUNT; i++) {
		tap(KEY_DOWN);
		check_disabled(i);
	}
	tap(KEY_DOWN);
	assert(focused() == FB_UI_BACK);
	tap(KEY_POWER);
	assert(page == PAGE_SOURCES && focused() == FB_UI_SOURCE_B && entry_disabled(FB_UI_BANK_1));
	assert(bank_scans == banks && scans == lp);

	/* Neither a failed A scan nor a non-bank carrier may reuse B's READY entry. */
	tap(KEY_DOWN);
	assert(!strcmp(caption(focused()), "Boot Bank A"));
	pose(-256, 0, 0, 4);
	for (unsigned i = 0; i < sizeof(blocked) / sizeof(blocked[0]); i++) {
		mock_bank.state = blocked[i].state;
		mock_bank_error = mock_bank.state == TALIH_BANK_UNAVAILABLE;
		tap(KEY_POWER);
		banks++;
		assert(page == PAGE_BANK_A && scanned_side == 'a' && bank_scans == banks && scans == lp);
		assert(!strcmp(caption(focused()), "A1") && !strcmp(bank_status(0), blocked[i].zh));
		if (mock_bank_error)
			assert(!bank_page.labels[0][0]);
		check_disabled(0);
		screen_preview(prefix, blocked[i].preview);
		chinese = 0;
		assert(!strcmp(bank_status(0), blocked[i].en));
		chinese = 1;
		tap(KEY_UP);
		tap(KEY_POWER);
		assert(page == PAGE_SOURCES && focused() == FB_UI_SOURCE_A);
	}
	tap(KEY_DOWN);
	tap(KEY_POWER);
	lp++;
	assert(page == PAGE_ENTRIES && scans == lp && bank_scans == banks);
	assert(!entry_disabled(FB_UI_ENTRY_1) && entry_disabled(FB_UI_BANK_1));
	fb_ui_shutdown();

	/* Same four actions on both sides, never an LP action. */
	chinese = 0;
	mock_bank.state = TALIH_BANK_VALID;
	for (unsigned side = 0; side < 2; side++) {
		for (unsigned i = 0; i < TALIH_ENTRY_COUNT; i++) {
			char id[] = { side ? 'A' : 'B', '1' + i, 0 };
			mock_bank.entries[i] = TALIH_ENTRY_READY;
			enter_advanced();
			enter_sources();
			if (side)
				tap(KEY_DOWN);
			tap(KEY_POWER);
			banks++;
			assert(page == (side ? PAGE_BANK_A : PAGE_BANK_B));
			assert(scanned_side == (side ? 'a' : 'b') && bank_scans == banks && scans == lp);
			for (unsigned j = 0; j < i; j++)
				tap(KEY_DOWN);
			assert(!strcmp(caption(focused()), id) && entry_disabled(FB_UI_ENTRY_1 + i));
			if (side && !i) {
				pose(0, -256, 0, 4);
				assert(rotation == 180);
				check_bank_label(mock_bank.labels[i]);
				screen_preview(prefix, "bank-a-en");
			}
			check_launch(FB_UI_BANK_1 + i);
			fb_ui_shutdown();
		}
	}
	fb_ui_init();
	navigate(FB_UI_ENTRIES);
	navigate(FB_UI_SOURCE_B);
	navigate(FB_UI_SOURCE_A);
	navigate(FB_UI_SOURCE_LP);
	assert(page == PAGE_USB && entry_disabled(FB_UI_BANK_4) && entry_disabled(FB_UI_ENTRY_4));
	assert(scans == lp && bank_scans == banks);
	fb_ui_shutdown();
	chinese = 1;
	puts("PASS: lazy Boot Bank B/A and LP, carrier states, 16-cell labels, cancellation and USB isolation");
}

static void enter_usb_advanced(void)
{
	unsigned lp = scans, banks = bank_scans;
	fb_ui_init();
	assert(!early_menu && page == PAGE_USB);
	now += 1600;
	key(0);
	tap(KEY_UP);
	tap(KEY_UP);
	assert(focused() == FB_UI_MANAGER);
	tap(KEY_POWER);
	assert(page == PAGE_BOOT && focused() == FB_UI_FASTBOOT);
	tap(KEY_DOWN);
	tap(KEY_POWER);
	assert(page == PAGE_ADVANCED && focused() == FB_UI_ENTRIES && !early_menu);
	assert(scans == lp && bank_scans == banks);
}

static void test_usb_manager(const char *prefix)
{
	static uint32_t early[PAGE_BYTES / sizeof(uint32_t)];
	unsigned i, j, side, cancels;
	mock_slot = "a";
	early_slot = "_a";
	mock_xyz[0] = mock_xyz[1] = 0;
	mock_xyz[2] = 256;
	fb_ui_usb(1);
	mock_bank.state = TALIH_BANK_VALID;
	for (i = 0; i < TALIH_ENTRY_COUNT; ++i)
		mock_bank.entries[i] = mock_entries[i] = TALIH_ENTRY_READY;
	/* 标题连接状态除外，同一焦点的来源页面在两个入口应逐像素一致。 */
	for (i = 0; i < 4; ++i) {
		struct rectangle area;
		chinese = i < 2;
		rotation = i * 90;
		enter_advanced();
		enter_sources();
		assert(rotation == (int)i * 90);
		memcpy(early, pixels, PAGE_BYTES);
		fb_ui_shutdown();
		enter_usb_advanced();
		screen_preview(prefix, "usb-advanced");
		enter_sources();
		assert(rotation == (int)i * 90);
		area = transform(0, 112, screen_width(), screen_height() - 112);
		assert(area.w > 0 && area.h > 0);
		for (int row = 0; row < area.h; ++row) {
			unsigned off = (area.y + row) * STRIDE + area.x;
			assert(!memcmp(early + off, pixels + off, area.w * sizeof(*pixels)));
		}
		screen_preview(prefix, "usb-sources");
		fb_ui_shutdown();
	}
	chinese = 1;
	rotation = 90;
	for (side = 0; side < 3; ++side) {
		for (i = 0; i < TALIH_ENTRY_COUNT; ++i) {
			enter_usb_advanced();
			enter_sources();
			for (j = 0; j < side; ++j)
				tap(KEY_DOWN);
			tap(KEY_POWER);
			if (side < 2) {
				assert(scanned_side == (side ? 'a' : 'b'));
				assert(page == (side ? PAGE_BANK_A : PAGE_BANK_B));
			} else {
				assert(page == PAGE_ENTRIES);
			}
			for (j = 0; j < i; ++j)
				tap(KEY_DOWN);
			check_launch((side < 2 ? FB_UI_BANK_1 : FB_UI_ENTRY_1) + i);
			fb_ui_shutdown();
		}
	}
	for (i = 0; i < 2; ++i) {
		enter_usb_advanced();
		for (j = 0; j < 3; ++j)
			tap(KEY_DOWN);
		tap(KEY_POWER);
		assert(page == PAGE_DEBUG);
		tap(KEY_DOWN);
		if (i)
			tap(KEY_DOWN);
		check_launch(i ? FB_UI_KMEMLEAK : FB_UI_FTRACE);
		fb_ui_shutdown();
	}
	enter_usb_advanced();
	enter_sources();
	mock_bank.state = TALIH_BANK_BLANK;
	tap(KEY_POWER);
	check_disabled(0);
	screen_preview(prefix, "usb-blank");
	tap(KEY_UP);
	tap(KEY_POWER);
	mock_bank.state = TALIH_BANK_VALID;
	tap(KEY_POWER);
	key(KEY_POWER);
	assert(sample(KEY_POWER, CONFIRM_MS) == FB_UI_NONE && confirming);
	cancels = menu_cancels;
	fb_ui_begin("getvar:product");
	assert(menu_cancels == cancels + 1 && !confirming && !armed && page == PAGE_USB);
	assert(sample(0, 50) == FB_UI_NONE);
	fb_ui_end(1, "");
	key(0);
	assert(!armed && entry_disabled(FB_UI_BANK_1));
	now += 1600;
	key(0);
	assert(armed);
	fb_ui_menu_error("Bank changed or read failed");
	assert(!armed && page == PAGE_USB && !active && focused() == FB_UI_MANAGER);
	fb_ui_shutdown();
	puts("PASS: USB manager identical sources at 4 rotations; 8 Bank + 4 LP + 2 debug actions, host priority and recovery");
}

static void begin_range(const char *name, uint64_t total, uint64_t off, uint64_t size)
{
	char cmd[96];
	snprintf(cmd, sizeof(cmd), "fetch:%s:0x%llx:0x%llx", name,
		 (unsigned long long)off, (unsigned long long)size);
	fb_ui_begin(cmd);
	fb_ui_fetch_begin(name, total, off, size);
	assert(active && fetch.state == FETCH_ACTIVE && fetch.pos == off && fetch.end == off + size);
}

static void ack_range(void)
{
	presented_area = 0;
	fb_ui_fetch_progress(fetch.end, 0);
	assert(!presented_area && percent < 100);
	fb_ui_end(1, "");
	fb_ui_end(0, "Transfer interrupted"); /* fetch_end_session_clean / no_reply */
	assert(!active && fetch.state != FETCH_FAILED && presented_area < 45000);
	assert(strlen(fetch.lines[0]) <= 28 && strlen(fetch.lines[1]) <= 28);
	if (fetch.state == FETCH_COMPLETE || !fetch.prefix)
		assert(sample(0, 50) == FB_UI_NONE && !fetch.busy);
}

static void test_fetch(const char *prefix)
{
	const uint64_t total = 3130347520ULL, chunk = 32ULL << 20, super = 15ULL << 30;
	unsigned frames = 0, max_area = 0;
	int last = 0;
	rotation = 90;
	fb_ui_usb(1);
	fb_ui_init();
	now = UINT32_MAX - 500;
	for (unsigned i = 0; i < 94; ++i) {
		uint64_t off = i * chunk, size = i == 93 ? 9785344 : chunk;
		presented_area = 0;
		begin_range("system_a", total, off, size);
		assert(fetch.prefix && percent == last && (i == 0 || !presented_area));
		if (i == 93)
			screen_preview(prefix, "tail");
		for (uint64_t n = 512 << 10; n < size; n += 1 << 20) {
			now += 31;
			presented_area = 0;
			fb_ui_fetch_progress(off + n, 1);
			assert(fetch.pos == off + n && percent >= last && percent < 100);
			assert(presented_area < 20000);
			if (presented_area) ++frames;
			if (presented_area > max_area) max_area = presented_area;
			last = percent;
		}
		ack_range();
		assert(fetch.pos == off + size && percent == (int)(fetch.pos * 100 / total));
		assert(i == 93 ? fetch.state == FETCH_COMPLETE :
		       fetch.state == FETCH_PARTIAL && presented_area < 20000 && fetch.busy);
		last = percent;
		if (i == 46) {
			screen_preview(prefix, "half");
			presented_area = 0;
			fb_ui_begin("getvar:partition-size:system_a");
			fb_ui_end(1, "0xba955000");
			assert(!visible && !presented_area && percent == last);
		}
	}
	assert(percent == 100 && fetch.pos == total && !fetch.busy && frames <= 99);
	screen_preview(prefix, "complete");
	printf("PASS: 94 system_a slices, %u in-stream updates, peak %u logical pixels\n", frames, max_area);

	/* Abort partway through a buffer, then handle a delayed probe and rotate. */
	begin_range("system_a", total, 0, chunk);
	ack_range();
	begin_range("system_a", total, chunk, chunk);
	presented_area = 0;
	fb_ui_fetch_progress(chunk + 16384, 0);
	fb_ui_end(0, "Transfer interrupted");
	assert(presented_area < 45000 && fetch.state == FETCH_FAILED && fetch.pos == chunk + 16384 && percent == 1);
	now += 3000;
	fb_ui_begin("getvar:product");
	fb_ui_end(1, "test");
	assert(!visible && fetch.state == FETCH_FAILED);
	now += 1600;
	pose(0, 256, 0, 4);
	assert(rotation == 0 && fetch.state == FETCH_FAILED && percent == 1);
	screen_preview(prefix, "failed");
	begin_range("system_a", total, chunk + 16384, 4096);
	assert(!fetch.prefix);
	ack_range();

	/* Jump over 4 GiB, including a stand-alone read ending exactly at EOF. */
	chinese = 0;
	draw_screen();
	begin_range("super", super, (5ULL << 30) + 123, 4096);
	ack_range();
	assert(!strcmp(fetch.lines[0], "POS 5368713339/16106127360B"));
	assert(!strcmp(fetch.lines[1], "READ 4096/4096 B"));
	screen_preview(prefix, "seek");
	begin_range("super", super, super - chunk, chunk);
	ack_range();
	assert(!fetch.prefix && fetch.state == FETCH_PARTIAL && percent < 100);
	screen_preview(prefix, "range-end");
	begin_range("super", super, super, 0);
	ack_range();
	assert(!fetch.prefix && fetch.state == FETCH_PARTIAL);
	assert(progress_percent(UINT64_MAX - 1, UINT64_MAX) == 99);
	assert(progress_percent(UINT64_MAX / 3, UINT64_MAX) == 33);
	assert(progress_percent(UINT64_MAX, UINT64_MAX) == 100);

	/* Neither a lost final ACK nor a disconnect can complete a partition. */
	begin_range("boot_a", chunk, 0, chunk);
	fb_ui_fetch_progress(chunk, 0);
	fb_ui_end(0, "USB disconnected");
	assert(fetch.state == FETCH_FAILED && percent == 99);
	begin_range("system_a", total, 0, chunk);
	ack_range();
	fb_ui_usb(0);
	fb_ui_usb(1);
	begin_range("system_a", total, chunk, chunk);
	assert(!fetch.prefix);
	ack_range();
	begin_range("system_a", total, 0, chunk);
	ack_range();
	begin_range("system_b", total, chunk, chunk);
	assert(!fetch.prefix);
	ack_range();
	begin_range("system_a", total, 0, chunk);
	ack_range();
	now += 1600;
	pose(256, 0, 0, 4);
	assert(rotation == 90 && !fetch.busy && percent == 1);
	begin_range("system_a", total, chunk, chunk);
	assert(fetch.prefix && percent == 1);
	ack_range();
	begin_range("system_a", total, total - 1024, 1024);
	ack_range();
	assert(fetch.state == FETCH_PARTIAL && !fetch.prefix);
	begin_range("boot_a", chunk, 0, chunk);
	fb_ui_fetch_progress(chunk, 0);
	fb_ui_usb(0);
	fb_ui_end(1, "");
	assert(fetch.state == FETCH_FAILED && percent == 99 && !shown_usb);
	fb_ui_usb(1);
	begin_range("expdb", 20 << 20, 0, 20 << 20);
	ack_range();
	assert(percent == 100 && fetch.state == FETCH_COMPLETE);
	fb_ui_begin("fetch:bad");
	fb_ui_end(0, "Invalid partition name");
	assert(fetch.state == FETCH_NONE);
	for (int i = 0; i < 2; ++i) {
		fb_ui_begin(i ? "flash:boot_a" : "download:02000000");
		now += 200;
		fb_ui_progress(18 << 20, chunk);
		assert(percent == 56 && fetch.state == FETCH_NONE);
		fb_ui_end(1, "");
	}
	fb_ui_shutdown();
}

int main(int argc, char **argv)
{
	const char *fetch_prefix = NULL, *entry_prefix = NULL;
	if (argc == 3 && !strcmp(argv[1], "--fetch")) {
		fetch_prefix = argv[2];
		argc = 1;
	} else if (argc == 3 && !strcmp(argv[1], "--entries")) {
		entry_prefix = argv[2];
		argc = 1;
	}
	static const uint32_t guard = 0xabba1234;
	char long_command[4032];
	frame[0] = frame[sizeof(frame) / sizeof(*frame) - 1] = guard;
	pixels = frame + 1;
	fb_ui_init();
	assert(mock_ui && !strcmp(mock_ui, "M9"));
	assert(!armed && !shown_usb);
	assert(rotation == 90 && mock_ctrl == 0x40);
	assert(pixels[(2 * 64) * STRIDE + STRIDE - 1 - 2 * 49] == BLUE);
	assert(pixels[0] == BG && pixels[PAGE_BYTES / 4 - 1] == BG);
	assert(sample(KEY_DOWN, 2100) == FB_UI_NONE);
	key(KEY_DOWN);
	assert(!armed && selected == 0);
	key(0);
	assert(armed);
	fb_ui_usb(1);
	key(0);
	assert(shown_usb);
	test_rotation(argc > 4 ? argv[4] : NULL);
	if (argc > 1)
		preview(argv[1]);
	assert(sample(KEY_DOWN, 50) == FB_UI_NONE);
	key(0);
	assert(selected == 0);
	key(KEY_UP);
	assert(focused() == FB_UI_POWER_OFF);
	key(KEY_UP);
	assert(focused() == FB_UI_POWER_OFF);
	key(0);
	key(KEY_DOWN);
	key(0);
	assert(selected == 0);
	key(KEY_POWER);
	assert(sample(KEY_POWER, 2999) == FB_UI_NONE && !confirming);
	assert(holding);
	key(0);
	key(KEY_POWER);
	assert(sample(KEY_POWER, 3000) == FB_UI_NONE && confirming);
	key(KEY_POWER | KEY_DOWN);
	key(0);
	assert(!confirming);
	key(KEY_DOWN);
	key(0);
	key(KEY_POWER);
	assert(sample(KEY_POWER, 1050) == FB_UI_NONE && holding && !confirming);
	fb_ui_begin("fetch:boot_a:0:0x2000000");
	fb_ui_fetch_begin("boot_a", 32 << 20, 0, 32 << 20);
	assert(active && !confirming && !holding && !armed);
	assert(sample(KEY_POWER, 2000) == FB_UI_NONE);
	fb_ui_fetch_progress(18 << 20, 1);
	assert(percent == 56);
	fb_ui_fetch_progress(20 << 20, 1);
	assert(percent == 56);
	if (argc > 2)
		preview(argv[2]);
	fb_ui_end(0, "Transfer interrupted");
	fb_ui_begin("getvar:product");
	assert(!visible && !strcmp(operation, "fetch:boot_a"));
	fb_ui_end(1, "");
	memset(long_command, 'x', sizeof(long_command) - 1);
	long_command[sizeof(long_command) - 1] = 0;
	fb_ui_begin(long_command);
	assert(strlen(operation) == sizeof(operation) - 1);
	fb_ui_end(0, long_command);
	fb_ui_begin("oem example private argument");
	assert(!strcmp(operation, "OEM command"));
	fb_ui_end(1, "");
	fb_ui_begin("set_active:b");
	mock_slot = "b";
	fb_ui_end(1, "");
	assert(sample(KEY_POWER, 2000) == FB_UI_NONE);
	key(KEY_POWER);
	assert(!armed);
	key(0);
	key(KEY_POWER);
	for (unsigned i = 0; i <= 30; i++) {
		char path[256];
		assert(sample(KEY_POWER, i ? 100 : 0) == FB_UI_NONE);
		assert(confirming == (i == 30));
		if (argc > 3) {
			snprintf(path, sizeof(path), "%s%02u.raw", argv[3], i);
			preview(path);
		}
	}
	assert(sample(0, 50) == FB_UI_NONE);
	assert(sample(0, 50) == FB_UI_RECOVERY);
	for (int action = FB_UI_START; action <= FB_UI_RESTART; ++action) {
		uint32_t start = now = UINT32_MAX - 1500;
		fb_ui_reboot_countdown(action);
		assert(now - start == 3000 && last_step == 30);
	}
	test_manager(argc > 5 ? argv[5] : NULL);
	test_entries(entry_prefix);
	test_banks(entry_prefix);
	test_usb_manager(entry_prefix);
	test_fetch(fetch_prefix);
	assert(frame[0] == guard && frame[sizeof(frame) / sizeof(*frame) - 1] == guard);
	puts("PASS: boot menu, USB navigation, Chinese, rotation, bounds, progress, debounce and hold/release");
	return 0;
}
