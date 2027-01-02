#include "talih_trial.h"
#include "talih_boot_image.h"
#ifndef TALIH_TRIAL_HOST
#include <debug.h>
#include <target.h>
#include <bootctrl.h>
#include <bootargs.h>
#include <boot_info.h>
#include <load_vfy_boot.h>
#include <libfdt.h>
#include <printf.h>
#endif

/* 选择只存在于本次开机的内存中。USB 查询不设置、更改或消费它。 */
static char menu_slot;
static unsigned ready_mask;
static unsigned selected_entry = TALIH_ENTRY_COUNT;
static const char *entry_error;

static char scan(enum talih_entry_state states[TALIH_ENTRY_COUNT])
{
	char slot = bcab_entry_slot();
	unsigned i;

	for (i = 0; i < TALIH_ENTRY_COUNT; i++)
		states[i] = TALIH_ENTRY_UNAVAILABLE;
	if (slot == 'a' || slot == 'b')
		talih_entries_scan(slot, states);
	return slot;
}

void talih_menu_scan(enum talih_entry_state states[TALIH_ENTRY_COUNT])
{
	unsigned i;
	menu_slot = scan(states);
	ready_mask = 0;
	for (i = 0; i < TALIH_ENTRY_COUNT; i++)
		if (states[i] == TALIH_ENTRY_READY)
			ready_mask |= 1U << i;
}

static const char *state_name(enum talih_entry_state state)
{
	switch (state) {
	case TALIH_ENTRY_READY: return "ready";
	case TALIH_ENTRY_MISSING: return "missing";
	case TALIH_ENTRY_INVALID: return "invalid";
	default: return "unavailable";
	}
}

void talih_entry_summary(char *out, unsigned size)
{
	enum talih_entry_state states[TALIH_ENTRY_COUNT];
	scan(states);
	snprintf(out, size, "1:%s 2:%s 3:%s 4:%s", state_name(states[0]),
		state_name(states[1]), state_name(states[2]), state_name(states[3]));
}

int talih_select_entry(unsigned index)
{
	if (index >= TALIH_ENTRY_COUNT || !(ready_mask & (1U << index)))
		return -1;
	selected_entry = index;
	ready_mask = 0;
	return 0;
}

const char *talih_validate_preloaded(const void *data, uint32_t size)
{
	const void *fdt = NULL;
	const char *reason = talih_check_boot(data, size, get_dtbo_img_size(), &fdt);
	if (reason)
		return reason;
	if (!get_dtbo_load_addr() || fdt_check_header(fdt))
		return "Invalid device tree";
	return NULL;
}

const char *talih_trial_error(void)
{
	return entry_error ? entry_error : "none";
}

enum talih_trial_result talih_prepare_selected(void)
{
	unsigned index = selected_entry;
	char marker[56];
	void *data;
	const char *name;
	int size;

	if (index >= TALIH_ENTRY_COUNT)
		return TALIH_TRIAL_NONE;
	selected_entry = TALIH_ENTRY_COUNT;
	name = talih_entry_name(index);
	if (!menu_slot || bcab_entry_slot() != menu_slot || !name) {
		entry_error = "Slot or update state changed";
		return TALIH_TRIAL_FASTBOOT;
	}
	data = target_get_scratch_address();
	if (!data || target_get_max_flash_size() < TALIH_BOOT_CAPACITY) {
		entry_error = "Boot buffer unavailable";
		return TALIH_TRIAL_FASTBOOT;
	}
	dprintf(ALWAYS, "[ENTRY] loading %s on _%c\n", name, menu_slot);
	size = talih_entry_read(menu_slot, index, data, TALIH_BOOT_CAPACITY);
	if (size != TALIH_BOOT_CAPACITY) {
		entry_error = "Could not read boot entry";
		return TALIH_TRIAL_FASTBOOT;
	}
	entry_error = talih_validate_preloaded(data, size);
	if (entry_error)
		return TALIH_TRIAL_FASTBOOT;

	/* 预检后使用与 USB 一致的验证和设备树路径。开始准备后失败须重建 LK 上下文。 */
	snprintf(marker, sizeof(marker), "androidboot.talih_boot_source=%s", name);
	if (load_vfy_boot_ram(data, size) || !g_boot_info.img_loaded || !cmdline_append(marker)) {
		entry_error = "Boot entry preparation failed";
		return TALIH_TRIAL_RESET;
	}
	dprintf(ALWAYS, "[ENTRY] prepared %s, one boot only\n", name);
	return TALIH_TRIAL_PREPARED;
}
