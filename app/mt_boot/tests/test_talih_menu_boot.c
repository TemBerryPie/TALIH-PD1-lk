/* Host：直接执行 LK 的本地菜单分发，硬件操作与最终内核跳转使用计数桩。 */
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#define TALIH_FASTBOOT_UI
#define TALIH_MENU_HOST
#include "../fastboot_ui.h"
#include "../boot_handoff.h"

#define dprintf(level, ...) ((void)0)
#define panic(msg) do { assert(jump || resets); } while (0)
enum { FASTBOOT, NORMAL_BOOT, STATE_OFFLINE, STATE_COMPLETE };
static unsigned g_boot_mode, fastboot_state, download_size, wdt_timer;
static int boot_ftrace, rejected, bad_args, source, idx, prepares, checks, releases;
static int shutdowns, stops, cancels, kicks, save, resets, off, errors, jump, rtc, flags;
static enum talih_trial_result result;
static const char *args;

static void init(void)
{
	g_boot_mode = FASTBOOT;
	fastboot_state = STATE_COMPLETE;
	download_size = 65536;
	boot_ftrace = rejected = bad_args = source = idx = prepares = checks = releases = 0;
	shutdowns = stops = cancels = kicks = save = resets = off = errors = jump = 0;
	rtc = flags = -1;
	result = TALIH_TRIAL_PREPARED;
	args = NULL;
}

int talih_select_bank(unsigned i) { source = 1; idx = i; return rejected; }
int talih_select_entry(unsigned i) { source = 2; idx = i; return rejected; }
const char *talih_trial_error(void) { return "Boot failed"; }
void boot_check_before_load(void) { assert(g_boot_mode == NORMAL_BOOT && !download_size); checks++; }
enum talih_trial_result talih_prepare_selected(void)
{
	assert(source && checks == 1 && !stops && !download_size && g_boot_mode == NORMAL_BOOT);
	prepares++;
	return result;
}
static int cmdline_append(const char *text) { args = text; return !bad_args; }
static void save_pllk_log(void) { save++; }
void fb_ui_menu_error(const char *why) { assert(why && *why && !stops); errors++; }
void fb_ui_release_overlay(void) { releases++; }
void fb_ui_shutdown(void) { shutdowns++; }
static void udc_stop(void) { assert(fastboot_state == STATE_OFFLINE); stops++; }
static void timer_cancel(unsigned *timer) { assert(timer == &wdt_timer && stops); cancels++; }
static void mtk_wdt_restart(void) { assert(cancels); kicks++; }
static void talih_clear_boot_flags(int value) { flags = value; }
static void Set_RTC_Recovery_Mode(int value) { rtc = value; }
static void Set_Clr_RTC_PDN1_bit13(int value) { assert(value); flags = value; }
static void mdelay(unsigned long delay) { assert(delay == 200); }
static void mt_power_off(void) { off++; }
static void mtk_arch_reset(int bypass) { assert(bypass == 1); resets++; }
int boot_linux_prepared(void) { assert(prepares == 1); jump = 1; return 0; }
int boot_linux_from_storage(void) { assert(!prepares && args); jump = 2; return 0; }
#include "../talih_menu_boot.c"

static void check_handoff(int which)
{
	assert(checks == 1 && jump == which && !errors && !resets && !off && !save);
	assert(releases == 1 && !shutdowns && stops == 1 && cancels == 1 && kicks == 1);
	assert(flags == 0 && rtc == 0 && !download_size && g_boot_mode == NORMAL_BOOT);
}

int main(void)
{
	int i;
	for (i = 0; i < 4; i++) {
		init();
		fb_ui_execute(FB_UI_BANK_1 + i);
		assert(source == 1 && idx == i);
		check_handoff(1);
		init();
		fb_ui_execute(FB_UI_ENTRY_1 + i);
		assert(source == 2 && idx == i);
		check_handoff(1);
	}
	init();
	fb_ui_execute(FB_UI_FTRACE);
	assert(boot_ftrace && !strcmp(args, "androidboot.boot_trace=1"));
	check_handoff(2);
	init();
	fb_ui_execute(FB_UI_KMEMLEAK);
	assert(!boot_ftrace && !strcmp(args, "kmemleak=on"));
	check_handoff(2);
	init();
	bad_args = 1;
	fb_ui_execute(FB_UI_FTRACE);
	assert(!boot_ftrace && errors && !stops && download_size == 65536);
	init();
	rejected = 1;
	fb_ui_execute(FB_UI_BANK_1);
	assert(errors && !prepares && !stops && download_size == 65536);
	for (i = 0; i < 2; i++) {
		init();
		result = i ? TALIH_TRIAL_NONE : TALIH_TRIAL_FASTBOOT;
		fb_ui_execute(FB_UI_ENTRY_1);
		assert(errors == 1 && prepares && !jump && !stops && !resets && !shutdowns);
		assert(g_boot_mode == FASTBOOT && fastboot_state == STATE_COMPLETE && !download_size);
	}
	init();
	result = TALIH_TRIAL_RESET;
	fb_ui_execute(FB_UI_BANK_4);
	assert(save && resets && shutdowns && stops && flags == 1 && !jump && !errors);
	for (i = FB_UI_START; i <= FB_UI_POWER_OFF; i++) {
		init();
		fb_ui_execute(i);
		assert(stops && shutdowns && !jump && !prepares && !errors);
		assert(flags == (i == FB_UI_RESTART) && rtc == (i == FB_UI_RECOVERY));
		assert(off == (i == FB_UI_POWER_OFF) && resets == !off);
	}
	init();
	fb_ui_execute(FB_UI_NONE);
	assert(!errors && !stops && !jump && !checks);
	puts("PASS: USB menu dispatch, trial/debug handoff, download invalidation, recoverable errors and LK reset");
	return 0;
}
