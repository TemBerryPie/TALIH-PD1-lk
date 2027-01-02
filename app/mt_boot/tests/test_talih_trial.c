/* 主机集成测试：真实 LP 解析、双镜像与启动状态机，平台交接由计数桩代替。 */
#define main entries_test_main
#define scan fixture_scan
#include "test_talih_entries.c"
#undef scan
#undef main

#define TALIH_TRIAL_HOST
#define dprintf(level, ...) ((void)0)
static char active = 'a';
static int prepared, bad_verify;
static struct { int img_loaded; } g_boot_info;
static char marker[64];

static char bcab_entry_slot(void) { return active; }
static void *target_get_scratch_address(void) { return output; }
static uint32_t target_get_max_flash_size(void) { return BYTES; }
static uint32_t get_dtbo_img_size(void) { return 51243; }
static uint32_t get_dtbo_load_addr(void) { return 1; }
static int fdt_check_header(const void *dt) { return memcmp(dt, "\xd0\x0d\xfe\xed", 4); }
static int load_vfy_boot_ram(void *data, uint32_t len)
{
	assert(data == output && len == BYTES);
	prepared++;
	g_boot_info.img_loaded = !bad_verify;
	return bad_verify;
}
static int cmdline_append(const char *arg)
{
	assert(strlen(arg) < sizeof(marker));
	strcpy(marker, arg);
	return 1;
}
#include "../talih_trial.c"

int main(int argc, char **argv)
{
	struct lp_io io = { NULL, fixture_read, NULL };
	unsigned i, before;
	char summary[64];

	assert(argc == 4);
	assert(talih_prepare_selected() == TALIH_TRIAL_NONE && !reads && !probes);
	assert(talih_select_entry(0) && talih_select_entry(UINT32_MAX));
	load(argv[1], disk, sizeof(disk));
	load(argv[2], images[0], BYTES);
	load(argv[3], images[1], BYTES);
	assert(!lp_geometry_read(&io, &geom) && !lp_metadata_read(&io, &geom, 0, &md));
	talih_entry_summary(summary, sizeof(summary));
	assert(!strcmp(summary, "1:missing 2:missing 3:missing 4:missing"));
	md.block_devices[0].size = SUPER_SIZE;
	add("lkboot_1", 0, 3);
	add("lkboot_2", 3, 1);
	pack();
	talih_entry_summary(summary, sizeof(summary));
	assert(!strcmp(summary, "1:ready 2:ready 3:missing 4:missing"));
	assert(talih_select_entry(0)); /* USB 查询不授权选择 */
	for (i = 0; i < 2; ++i) {
		talih_menu_scan(states);
		assert(talih_select_entry(2) && !talih_select_entry(i));
		assert(talih_prepare_selected() == TALIH_TRIAL_PREPARED);
		assert(!memcmp(images[i], output, BYTES));
		assert(!strcmp(marker, i ? "androidboot.talih_boot_source=lkboot_2" :
				       "androidboot.talih_boot_source=lkboot_1"));
		before = reads;
		assert(talih_prepare_selected() == TALIH_TRIAL_NONE && before == reads);
	}
	assert(prepared == 2);
	talih_menu_scan(states);
	assert(!talih_select_entry(0));
	active = 'b';
	before = reads;
	assert(talih_prepare_selected() == TALIH_TRIAL_FASTBOOT && reads == before);
	active = 0;
	talih_menu_scan(states);
	assert(states[0] == TALIH_ENTRY_UNAVAILABLE && reads == before && talih_select_entry(0));
	active = 'a';
	talih_menu_scan(states);
	assert(!talih_select_entry(0));
	images[0][((struct bootimg_hdr *)images[0])->page_sz] ^= 1;
	assert(talih_prepare_selected() == TALIH_TRIAL_FASTBOOT && prepared == 2);
	assert(talih_prepare_selected() == TALIH_TRIAL_NONE);
	talih_menu_scan(states);
	assert(!talih_select_entry(1));
	bad_verify = 1;
	marker[0] = 0;
	assert(talih_prepare_selected() == TALIH_TRIAL_RESET && !marker[0]);
	assert(talih_prepare_selected() == TALIH_TRIAL_NONE && !writes);
	puts("PASS: two LP images, exact bytes, one-shot selection, slot guard, preflight and loader failures; 0 writes");
	return 0;
}
