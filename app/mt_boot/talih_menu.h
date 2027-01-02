#ifndef TALIH_MENU_H
#define TALIH_MENU_H

#include "fastboot_ui.h"

/* 启动阶段只返回选模结果；USB 阶段只把最终动作交给 fastboot 线程。 */
enum menu_page {
	PAGE_USB, PAGE_BOOT, PAGE_ADVANCED, PAGE_DEBUG, PAGE_DEVICE, PAGE_PARTS,
	PAGE_SOURCES, PAGE_BANK_B, PAGE_BANK_A, PAGE_ENTRIES
};
struct menu_page_data {
	const char *en, *zh;
	const enum fb_ui_action *items;
	unsigned count;
};

static const enum fb_ui_action usb_items[] = {
	FB_UI_START, FB_UI_RECOVERY, FB_UI_RESTART, FB_UI_MANAGER, FB_UI_POWER_OFF
};
static const enum fb_ui_action boot_items[] = {
	FB_UI_START, FB_UI_RECOVERY, FB_UI_FASTBOOT, FB_UI_ADVANCED, FB_UI_POWER_OFF
};
static const enum fb_ui_action advanced_items[] = {
	FB_UI_ENTRIES, FB_UI_DEVICE, FB_UI_PARTITIONS, FB_UI_DEBUG, FB_UI_LANGUAGE, FB_UI_BACK
};
static const enum fb_ui_action source_items[] = {
	FB_UI_SOURCE_B, FB_UI_SOURCE_A, FB_UI_SOURCE_LP, FB_UI_BACK
};
static const enum fb_ui_action bank_items[] = {
	FB_UI_BANK_1, FB_UI_BANK_2, FB_UI_BANK_3, FB_UI_BANK_4, FB_UI_BACK
};
static const enum fb_ui_action entry_items[] = {
	FB_UI_ENTRY_1, FB_UI_ENTRY_2, FB_UI_ENTRY_3, FB_UI_ENTRY_4, FB_UI_BACK
};
static const enum fb_ui_action usb_advanced_items[] = {
	FB_UI_DEVICE, FB_UI_PARTITIONS, FB_UI_LANGUAGE, FB_UI_BACK
};
static const enum fb_ui_action debug_items[] = { FB_UI_FTRACE, FB_UI_KMEMLEAK, FB_UI_BACK };
static const enum fb_ui_action back_items[] = { FB_UI_BACK };

#define MENU_PAGE(en, zh, a) { en, zh, a, sizeof(a) / sizeof((a)[0]) }
static const struct menu_page_data pages[] = {
	[PAGE_USB] = MENU_PAGE("FASTBOOT", "FASTBOOT", usb_items),
	[PAGE_BOOT] = MENU_PAGE("BOOT MENU", "启动管理器", boot_items),
	[PAGE_ADVANCED] = MENU_PAGE("ADVANCED", "高级选项", advanced_items),
	[PAGE_SOURCES] = MENU_PAGE("SOURCES", "启动来源", source_items),
	[PAGE_BANK_B] = MENU_PAGE("BOOT BANK B", "Boot Bank B", bank_items),
	[PAGE_BANK_A] = MENU_PAGE("BOOT BANK A", "Boot Bank A", bank_items),
	[PAGE_ENTRIES] = MENU_PAGE("LP IMAGES", "逻辑分区 LP", entry_items),
	[PAGE_DEBUG] = MENU_PAGE("DEBUG", "调试选项", debug_items),
	[PAGE_DEVICE] = MENU_PAGE("DEVICE", "设备信息", back_items),
	[PAGE_PARTS] = MENU_PAGE("PARTITIONS", "分区信息", back_items),
};
static const struct menu_page_data usb_advanced = MENU_PAGE("ADVANCED", "高级选项", usb_advanced_items);
#undef MENU_PAGE

static const struct { const char *en, *zh; } captions[] = {
	[FB_UI_START] = { "Start Android", "启动系统" },
	[FB_UI_RECOVERY] = { "Recovery", "恢复模式" },
	[FB_UI_RESTART] = { "Restart LK", "重启 LK" },
	[FB_UI_POWER_OFF] = { "Power off", "关机" },
	[FB_UI_FASTBOOT] = { "Fastboot", "Fastboot" },
	[FB_UI_FTRACE] = { "Boot + ftrace", "启动 + ftrace" },
	[FB_UI_KMEMLEAK] = { "Boot + kmemleak", "启动 + kmemleak" },
	[FB_UI_MANAGER] = { "Boot menu", "启动管理器" },
	[FB_UI_ADVANCED] = { "Advanced", "高级选项" },
	[FB_UI_DEVICE] = { "Device info", "设备信息" },
	[FB_UI_PARTITIONS] = { "Partitions", "分区信息" },
	[FB_UI_DEBUG] = { "Debug options", "调试选项" },
	[FB_UI_LANGUAGE] = { "Language: 中文", "语言: English" },
	[FB_UI_BACK] = { "Back", "返回" },
	[FB_UI_ENTRIES] = { "Boot images", "其它启动项" },
	[FB_UI_SOURCE_B] = { "Boot Bank B", "Boot Bank B" },
	[FB_UI_SOURCE_A] = { "Boot Bank A", "Boot Bank A" },
	[FB_UI_SOURCE_LP] = { "LP partitions", "逻辑分区 LP" },
};

static struct talih_bank_page bank_page;
static enum talih_entry_state entry_states[TALIH_ENTRY_COUNT];
static enum menu_page page;
static int early_menu, selected, chinese = 1;

static const struct menu_page_data *current_page(void)
{
	return !early_menu && page == PAGE_ADVANCED ? &usb_advanced : &pages[page];
}

static enum fb_ui_action focused(void)
{
	return current_page()->items[selected];
}

static int is_entry(enum fb_ui_action action)
{
	return action >= FB_UI_ENTRY_1 && action <= FB_UI_ENTRY_4;
}

static int is_bank_entry(enum fb_ui_action action)
{
	return action >= FB_UI_BANK_1 && action <= FB_UI_BANK_4;
}

static int entry_disabled(enum fb_ui_action action)
{
	if (is_bank_entry(action))
		return !early_menu || (page != PAGE_BANK_B && page != PAGE_BANK_A) ||
		       bank_page.state != TALIH_BANK_VALID ||
		       bank_page.entries[action - FB_UI_BANK_1] != TALIH_ENTRY_READY;
	return is_entry(action) && (!early_menu || page != PAGE_ENTRIES ||
		entry_states[action - FB_UI_ENTRY_1] != TALIH_ENTRY_READY);
}

static const char *caption(enum fb_ui_action action)
{
	static const char ids[][TALIH_ENTRY_COUNT][3] = {
		{ "B1", "B2", "B3", "B4" }, { "A1", "A2", "A3", "A4" }
	};
	if (is_bank_entry(action))
		return ids[page == PAGE_BANK_A][action - FB_UI_BANK_1];
	if (is_entry(action))
		return talih_entry_name(action - FB_UI_ENTRY_1);
	return chinese ? captions[action].zh : captions[action].en;
}

static int is_navigation(enum fb_ui_action action)
{
	return (action >= FB_UI_MANAGER && action <= FB_UI_ENTRIES) ||
	       (action >= FB_UI_SOURCE_B && action <= FB_UI_SOURCE_LP) ||
	       (action == FB_UI_FASTBOOT && !early_menu);
}

static void open_page(enum menu_page next, enum fb_ui_action focus)
{
	const struct menu_page_data *data;
	unsigned i;
	page = next;
	selected = 0;
	data = current_page();
	for (i = 0; i < data->count; ++i)
		if (data->items[i] == focus)
			selected = i;
}

static void navigate(enum fb_ui_action action)
{
	switch (action) {
	case FB_UI_MANAGER: open_page(PAGE_BOOT, FB_UI_FASTBOOT); break;
	case FB_UI_FASTBOOT: open_page(PAGE_USB, FB_UI_MANAGER); break;
	case FB_UI_ADVANCED: open_page(PAGE_ADVANCED, early_menu ? FB_UI_ENTRIES : FB_UI_DEVICE); break;
	case FB_UI_ENTRIES:
		if (early_menu && page == PAGE_ADVANCED)
			open_page(PAGE_SOURCES, FB_UI_SOURCE_B);
		break;
	case FB_UI_SOURCE_B:
	case FB_UI_SOURCE_A:
		if (early_menu && page == PAGE_SOURCES) {
			int side_b = action == FB_UI_SOURCE_B;
			/* 只在打开具体来源时扫描；两侧共用动作，不能沿用上一侧的结果。 */
			bank_page = (struct talih_bank_page){ .state = TALIH_BANK_UNAVAILABLE };
			talih_bank_menu(side_b ? 'b' : 'a', &bank_page);
			open_page(side_b ? PAGE_BANK_B : PAGE_BANK_A, FB_UI_BANK_1);
		}
		break;
	case FB_UI_SOURCE_LP:
		if (early_menu && page == PAGE_SOURCES) {
			unsigned i;
			/* 每次进入只扫描一次；失败时不能沿用上次就绪的状态。 */
			for (i = 0; i < TALIH_ENTRY_COUNT; ++i)
				entry_states[i] = TALIH_ENTRY_UNAVAILABLE;
			talih_menu_scan(entry_states);
			open_page(PAGE_ENTRIES, FB_UI_ENTRY_1);
		}
		break;
	case FB_UI_DEVICE: open_page(PAGE_DEVICE, FB_UI_BACK); break;
	case FB_UI_PARTITIONS: open_page(PAGE_PARTS, FB_UI_BACK); break;
	case FB_UI_DEBUG: open_page(PAGE_DEBUG, FB_UI_BACK); break;
	case FB_UI_LANGUAGE: chinese = !chinese; break;
	case FB_UI_BACK:
		if (page == PAGE_ADVANCED)
			open_page(PAGE_BOOT, FB_UI_ADVANCED);
		else if (page == PAGE_SOURCES)
			open_page(PAGE_ADVANCED, FB_UI_ENTRIES);
		else if (page == PAGE_BANK_B || page == PAGE_BANK_A || page == PAGE_ENTRIES)
			open_page(PAGE_SOURCES, page == PAGE_BANK_B ? FB_UI_SOURCE_B :
				  page == PAGE_BANK_A ? FB_UI_SOURCE_A : FB_UI_SOURCE_LP);
		else
			open_page(PAGE_ADVANCED, page == PAGE_DEVICE ? FB_UI_DEVICE :
				  page == PAGE_PARTS ? FB_UI_PARTITIONS : FB_UI_DEBUG);
		break;
	default: break;
	}
}

#endif
