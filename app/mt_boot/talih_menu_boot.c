/* 两个实体按键入口使用同一套启动选择；USB 阶段还必须处理传输和下载内存。 */
#include "fastboot_ui.h"
#include "boot_handoff.h"
#ifndef TALIH_MENU_HOST
#include <debug.h>
#include <dev/udc.h>
#include <kernel/timer.h>
#include <platform/timer.h>
#include <platform.h>
#include <platform/boot_mode.h>
#include <platform/mtk_wdt.h>
#include <platform/mt_rtc.h>
#include <log_store_lk.h>
#include "bootargs.h"
#include "fastboot.h"

extern bool boot_ftrace;
extern unsigned download_size;
extern timer_t wdt_timer;
extern void mt_power_off(void);
extern void talih_clear_boot_flags(bool stay_fastboot);
#endif

enum talih_menu_target talih_menu_choose(enum fb_ui_action action)
{
	if (action >= FB_UI_BANK_1 && action <= FB_UI_BANK_4)
		return talih_select_bank(action - FB_UI_BANK_1) ? TALIH_MENU_REJECT : TALIH_MENU_TRIAL;
	if (action >= FB_UI_ENTRY_1 && action <= FB_UI_ENTRY_4)
		return talih_select_entry(action - FB_UI_ENTRY_1) ? TALIH_MENU_REJECT : TALIH_MENU_TRIAL;
	if (action == FB_UI_FTRACE) {
		if (!cmdline_append("androidboot.boot_trace=1"))
			return TALIH_MENU_REJECT;
		boot_ftrace = true;
		return TALIH_MENU_STORAGE;
	}
	if (action == FB_UI_KMEMLEAK && cmdline_append("kmemleak=on"))
		return TALIH_MENU_STORAGE;
	return TALIH_MENU_REJECT;
}

/* fastboot 线程仅在空闲且已取消命令 RX 时执行；不对主机发送 ACK。 */
void fb_ui_execute(enum fb_ui_action action)
{
	enum talih_menu_target target;
	enum talih_trial_result result;

	if (action == FB_UI_NONE)
		return;
	if (action >= FB_UI_START && action <= FB_UI_POWER_OFF) {
		fastboot_state = STATE_OFFLINE;
		fb_ui_shutdown();
		udc_stop();
		mdelay(200);
		talih_clear_boot_flags(action == FB_UI_RESTART);
		Set_RTC_Recovery_Mode(action == FB_UI_RECOVERY);
		if (action == FB_UI_POWER_OFF)
			mt_power_off();
		else
			mtk_arch_reset(1);
		return;
	}

	target = talih_menu_choose(action);
	if (target == TALIH_MENU_REJECT) {
		fb_ui_menu_error("Boot selection unavailable");
		return;
	}
	/* 此后 scratch 可能被覆盖，失败也不可沿用上次 stage 的大小。 */
	download_size = 0;
	g_boot_mode = NORMAL_BOOT;
	boot_check_before_load();
	if (target == TALIH_MENU_TRIAL) {
		result = talih_prepare_selected();
		if (result == TALIH_TRIAL_RESET) {
			dprintf(CRITICAL, "[ENTRY] %s; restarting LK\n", talih_trial_error());
			save_pllk_log();
			fastboot_state = STATE_OFFLINE;
			fb_ui_shutdown();
			udc_stop();
			Set_Clr_RTC_PDN1_bit13(true);
			mtk_arch_reset(1);
			panic("LK reset failed\n");
			return;
		}
		if (result != TALIH_TRIAL_PREPARED) {
			g_boot_mode = FASTBOOT;
			fb_ui_menu_error(result == TALIH_TRIAL_NONE ? "No boot selection" : talih_trial_error());
			return;
		}
	}

	fastboot_state = STATE_OFFLINE;
	fb_ui_release_overlay();
	udc_stop();
	timer_cancel(&wdt_timer);
	mtk_wdt_restart();
	talih_clear_boot_flags(false);
	Set_RTC_Recovery_Mode(false);
	if (target == TALIH_MENU_TRIAL)
		boot_linux_prepared();
	else
		boot_linux_from_storage();
	panic("Menu boot returned\n");
}
