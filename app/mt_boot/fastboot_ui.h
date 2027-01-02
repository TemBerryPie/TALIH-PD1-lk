#ifndef TALIH_FASTBOOT_UI_H
#define TALIH_FASTBOOT_UI_H

#include <stdint.h>

enum fb_ui_action {
	FB_UI_NONE,
	FB_UI_START,
	FB_UI_RECOVERY,
	FB_UI_RESTART,
	FB_UI_POWER_OFF,
	FB_UI_FASTBOOT,
	FB_UI_FTRACE,
	FB_UI_KMEMLEAK,
	FB_UI_MANAGER,
	FB_UI_ADVANCED,
	FB_UI_DEVICE,
	FB_UI_PARTITIONS,
	FB_UI_DEBUG,
	FB_UI_LANGUAGE,
	FB_UI_BACK,
	FB_UI_ENTRIES,
	/* 连续的逻辑分区动作，索引对应 talih_entry_name()。 */
	FB_UI_ENTRY_1,
	FB_UI_ENTRY_2,
	FB_UI_ENTRY_3,
	FB_UI_ENTRY_4,
	FB_UI_SOURCE_B,
	FB_UI_SOURCE_A,
	FB_UI_SOURCE_LP,
	/* Both banks use the same contiguous indices; the menu scan binds the side. */
	FB_UI_BANK_1,
	FB_UI_BANK_2,
	FB_UI_BANK_3,
	FB_UI_BANK_4,
};

#ifdef TALIH_FASTBOOT_UI
#include "talih_trial.h"

enum talih_menu_target {
	TALIH_MENU_REJECT,
	TALIH_MENU_STORAGE,
	TALIH_MENU_TRIAL,
};

enum talih_menu_target talih_menu_choose(enum fb_ui_action action);
void fb_ui_menu_error(const char *reason);
enum fb_ui_action talih_boot_menu(void);
void fb_ui_init(void);
void fb_rotation_init(uint32_t now);
int fb_rotation_poll(uint32_t now, int current);
const char *fb_rotation_gravity(void);
void fb_ui_shutdown(void);
void fb_ui_release_overlay(void);
void fb_ui_usb(int online);
enum fb_ui_action fb_ui_poll(void);
void fb_ui_execute(enum fb_ui_action action);
void fb_ui_reboot_countdown(enum fb_ui_action action);
void fb_ui_begin(const char *command);
void fb_ui_progress(uint64_t done, uint64_t total);
/* Validated partition-relative bytes, not USB frame or command counters. */
void fb_ui_fetch_begin(const char *name, uint64_t total, uint64_t offset, uint64_t size);
void fb_ui_fetch_progress(uint64_t position, int streaming);
void fb_ui_end(int success, const char *message);
#else
#define fb_ui_init() ((void)0)
#define fb_ui_shutdown() ((void)0)
#define fb_ui_release_overlay() ((void)0)
#define fb_ui_usb(online) ((void)0)
#define fb_ui_begin(command) ((void)0)
#define fb_ui_progress(done, total) ((void)0)
#define fb_ui_fetch_begin(name, total, offset, size) ((void)0)
#define fb_ui_fetch_progress(position, streaming) ((void)0)
#define fb_ui_end(success, message) ((void)0)
#endif

#endif
