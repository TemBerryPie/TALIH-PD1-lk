/* Host build: cc -std=c99 -idirafter include app/mt_boot/tests/test_fastboot_ui.c -o test_ui */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define FB_UI_HOST
#define TALIH_FASTBOOT_UI
static unsigned mock_keys;
static uint32_t now;
static const char *mock_slot = "a";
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
	assert(page == PAGE_ADVANCED && current_page()->count == 4);
	for (i = 0; i < 4; i++) {
		assert(focused() != FB_UI_DEBUG);
		tap(KEY_DOWN);
	}
	assert(focused() == FB_UI_DEVICE);
	tap(KEY_UP);
	assert(focused() == FB_UI_BACK);
	tap(KEY_POWER);
	assert(page == PAGE_BOOT && focused() == FB_UI_ADVANCED);
	tap(KEY_POWER);
	assert(page == PAGE_ADVANCED && focused() == FB_UI_DEVICE);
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

int main(int argc, char **argv)
{
	static const uint32_t guard = 0xabba1234;
	char long_command[4032];
	frame[0] = frame[sizeof(frame) / sizeof(*frame) - 1] = guard;
	pixels = frame + 1;
	fb_ui_init();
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
	fb_ui_begin("fetch:system_a:0:0x2000000");
	assert(active && !confirming && !holding && !armed);
	assert(sample(KEY_POWER, 2000) == FB_UI_NONE);
	fb_ui_progress(18 << 20, 32 << 20);
	assert(percent == 56);
	fb_ui_progress(20 << 20, 32 << 20);
	assert(percent == 56);
	if (argc > 2)
		preview(argv[2]);
	fb_ui_end(0, "Transfer interrupted");
	fb_ui_begin("getvar:product");
	assert(!visible && !strcmp(operation, "fetch:system_a:0:0x2000000"));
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
	assert(frame[0] == guard && frame[sizeof(frame) / sizeof(*frame) - 1] == guard);
	puts("PASS: boot menu, USB navigation, Chinese, rotation, bounds, progress, debounce and hold/release");
	return 0;
}
