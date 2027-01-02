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
};

#ifdef TALIH_FASTBOOT_UI
enum fb_ui_action talih_boot_menu(void);
void fb_ui_init(void);
void fb_rotation_init(uint32_t now);
int fb_rotation_poll(uint32_t now, int current);
const char *fb_rotation_gravity(void);
void fb_ui_shutdown(void);
void fb_ui_usb(int online);
enum fb_ui_action fb_ui_poll(void);
void fb_ui_execute(enum fb_ui_action action);
void fb_ui_reboot_countdown(enum fb_ui_action action);
void fb_ui_begin(const char *command);
void fb_ui_progress(uint64_t done, uint64_t total);
void fb_ui_end(int success, const char *message);
#else
#define fb_ui_init() ((void)0)
#define fb_ui_shutdown() ((void)0)
#define fb_ui_usb(online) ((void)0)
#define fb_ui_begin(command) ((void)0)
#define fb_ui_progress(done, total) ((void)0)
#define fb_ui_end(success, message) ((void)0)
#endif

#endif
