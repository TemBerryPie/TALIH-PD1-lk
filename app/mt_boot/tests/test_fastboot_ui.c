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

int main(int argc, char **argv)
{
	static const uint32_t guard = 0xabba1234;
	char long_command[4032];
	frame[0] = frame[sizeof(frame) / sizeof(*frame) - 1] = guard;
	pixels = frame + 1;
	fb_ui_init();
	assert(!armed && !shown_usb);
	assert(pixels[(2175 - 2 * 64) * STRIDE + 2 * 49] == BLUE);
	assert(pixels[0] == BG && pixels[PAGE_BYTES / 4 - 1] == BG);
	assert(sample(KEY_DOWN, 2100) == FB_UI_NONE);
	key(KEY_DOWN);
	assert(!armed && selected == 0);
	key(0);
	assert(armed);
	fb_ui_usb(1);
	key(0);
	assert(shown_usb);
	if (argc > 1)
		preview(argv[1]);
	assert(sample(KEY_DOWN, 50) == FB_UI_NONE);
	key(0);
	assert(selected == 0);
	key(KEY_UP);
	assert(selected == 3);
	key(KEY_UP);
	assert(selected == 3);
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
	assert(frame[0] == guard && frame[sizeof(frame) / sizeof(*frame) - 1] == guard);
	puts("PASS: rotation, bounds, USB, progress, debounce, menu interlock and release confirmation");
	return 0;
}
