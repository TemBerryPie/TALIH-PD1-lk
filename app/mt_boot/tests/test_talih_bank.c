/* 用法：test_talih_bank bank.img boot1.img [boot2.img ...]，所有修改只在内存副本内。 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <part_interface.h>
#include <platform/partition.h>
#include <storage_api.h>
#include <lp_lite.h>
#include "../talih_trial.h"

#define MIB (1024U * 1024)
#define CAP (32U * MIB)
#define BANK (64U * MIB)
#define INDEX (17U * 4096)
#define BASE_A 0x19500000U
#define BASE_B 0x26000000U

static uint8_t medium[BANK + CAP + 1], backup[INDEX], output[CAP + 1], original[CAP];
static char active = 'a', carrier = 'b';
static int duplicate, missing, bad_base, bad_size, bad_region;
static uint64_t total_a, total_b, short_at = UINT64_MAX;
static unsigned writes, reads, attempts, scans, load_fail;
static char marker[64];
static struct { int img_loaded; } g_boot_info;

int partition_get_name(int index, char **name)
{
	switch (index) {
	case 0: *name = "vendor_boot"; return 0;
	case 3: *name = "super"; return 0;
	case 17: *name = "vendor_boot_a"; return 0;
	case 31: *name = missing ? "vendor_boot_bak" : "vendor_boot_b"; return 0;
	case 38: *name = duplicate ? "vendor_boot_b" : "boot_b"; return 0;
	default: return -1;
	}
}

uint64_t partition_get_offset(int i) { assert(i == 17 || i == 31); return (i == 17 ? BASE_A : BASE_B) + bad_base; }
uint64_t partition_get_size(int i) { assert(i == 17 || i == 31); return BANK - bad_size; }
uint32_t partition_get_region(int i) { assert(i == 17 || i == 31); return bad_region ? (uint32_t)-1 : 3; }

ssize_t storage_read(uint32_t region, uint64_t off, uint8_t *dst, uint32_t len)
{
	char side = off >= BASE_B ? 'b' : 'a';
	unsigned base = side == 'b' ? BASE_B : BASE_A;
	assert(region == 3 && off >= base && off + len <= base + BANK);
	assert(len && len <= 256 * 1024 && !((off | len) & 4095));
	if (side == 'b')
		total_b += len;
	else
		total_a += len;
	reads++;
	off -= base;
	if (carrier == side)
		memcpy(dst, medium + off, len);
	else
		memset(dst, 0, len);
	return off <= short_at && short_at < off + len ? len - 1 : len;
}

ssize_t storage_write(uint32_t r, uint64_t off, uint8_t *p, uint32_t n)
{
	(void)r; (void)off; (void)p; (void)n;
	writes++;
	return -1;
}

void talih_entries_scan(char slot, enum talih_entry_state states[TALIH_ENTRY_COUNT])
{
	assert(slot == active);
	scans++;
	states[0] = TALIH_ENTRY_READY;
}
const char *talih_entry_name(unsigned n) { (void)n; return "lkboot_1"; }
int talih_entry_read(char slot, unsigned n, void *buf, uint32_t cap)
{
	(void)slot; (void)n; (void)buf; (void)cap;
	assert(0 && "must not use LP to boot a physical bank");
	return -1;
}

#define TALIH_TRIAL_HOST
#define dprintf(level, ...) ((void)0)
static char bcab_entry_slot(void) { return active; }
static void *target_get_scratch_address(void) { return output; }
static uint32_t target_get_max_flash_size(void) { return CAP; }
static uint32_t get_dtbo_img_size(void) { return 51243; }
static uint32_t get_dtbo_load_addr(void) { return 1; }
static int fdt_check_header(const void *dt) { return memcmp(dt, "\xd0\x0d\xfe\xed", 4); }
static int load_vfy_boot_ram(void *data, uint32_t len)
{
	assert(data == output && len == CAP && !memcmp(output, original, CAP));
	attempts++;
	g_boot_info.img_loaded = !load_fail;
	return load_fail;
}
static int cmdline_append(const char *arg)
{
	assert(strlen(arg) < sizeof(marker));
	strcpy(marker, arg);
	return 1;
}
#include "../talih_trial.c"

static void load(const char *path, void *buf, unsigned size)
{
	FILE *f = fopen(path, "rb");
	assert(f && fread(buf, 1, size, f) == size && fgetc(f) == EOF && !ferror(f));
	fclose(f);
}

static void unavailable(enum talih_bank_state state)
{
	struct talih_bank_page page;
	talih_bank_menu('b', &page);
	assert(page.state == state && talih_select_bank(0));
	assert(talih_prepare_selected() == TALIH_TRIAL_NONE);
}

static void probe_carrier(void)
{
	char text[64];
	assert(talih_select_bank(0) && !reads);
	talih_bank_summary(text, sizeof(text));
	assert(!strcmp(text, "b:blank a:blank") && total_a == BANK && total_b == BANK);
	medium[BANK - 1] = 1;
	unavailable(TALIH_BANK_FOREIGN);
	medium[BANK - 1] = 0;
	short_at = BANK - 1;
	unavailable(TALIH_BANK_UNAVAILABLE);
	short_at = UINT64_MAX;
	memcpy(medium, "VNDRBOOT", 8);
	unavailable(TALIH_BANK_VENDOR);
	memcpy(medium, "ANDROID!", 8);
	unavailable(TALIH_BANK_FOREIGN);
	memcpy(medium, "TLBANK1", 8);
	unavailable(TALIH_BANK_INVALID);
#define CHECK_GPT(field) do { unsigned r = reads; field = 1; unavailable(TALIH_BANK_UNAVAILABLE); \
	assert(reads == r); field = 0; } while (0)
	CHECK_GPT(duplicate);
	CHECK_GPT(missing);
	CHECK_GPT(bad_region);
	CHECK_GPT(bad_base);
	CHECK_GPT(bad_size);
#undef CHECK_GPT
}

static void rehash(void)
{
	uint8_t hash[32];
	memset(medium + 32, 0, 32);
	lp_sha256(medium, INDEX, hash);
	memcpy(medium + 32, hash, sizeof(hash));
}

static void test_failures(void)
{
	struct talih_bank_page page;
	uint8_t ticket[32];
	enum talih_entry_state lp[4];
	unsigned before, n;
	const unsigned bad[] = { 8, 12, 16, 20, 24, 28, 64, 81, 400, 4096, 4098 };

	memcpy(backup, medium, INDEX);
	for (n = 0; n < sizeof(bad) / sizeof(bad[0]); n++) {
		medium[bad[n]] = 255;
		rehash();
		unavailable(TALIH_BANK_INVALID);
		memcpy(medium, backup, INDEX);
	}
	medium[32] ^= 1;
	unavailable(TALIH_BANK_INVALID);
	memcpy(medium, backup, INDEX);
	short_at = INDEX;
	talih_bank_menu('b', &page);
	assert(page.entries[0] == TALIH_ENTRY_UNAVAILABLE && talih_select_bank(0));
	short_at = UINT64_MAX;
	medium[INDEX] ^= 1;
	talih_bank_menu('b', &page);
	assert(page.entries[0] == TALIH_ENTRY_INVALID && talih_select_bank(0));
	medium[INDEX] ^= 1;
	before = reads;
	active = 0;
	unavailable(TALIH_BANK_UNAVAILABLE);
	assert(before == reads);
	active = 'a';
	talih_bank_menu('b', &page);
	assert(!talih_select_bank(0));
	active = 'b';
	before = reads;
	assert(talih_prepare_selected() == TALIH_TRIAL_FASTBOOT && reads == before);
	active = 'a';
	talih_bank_menu('b', &page);
	assert(!talih_select_bank(0));
	medium[64] = medium[64] == 'X' ? 'Y' : 'X';
	rehash();
	assert(talih_prepare_selected() == TALIH_TRIAL_FASTBOOT);
	memcpy(medium, backup, INDEX);
	talih_bank_scan('b', &page, ticket);
	assert(talih_bank_read('b', 0, ticket, output, CAP - 1) < 0);
	assert(talih_bank_read('b', 4, ticket, output, CAP) < 0);
	assert(talih_bank_read('a', 0, ticket, output, CAP) < 0);
	short_at = INDEX + 4096;
	assert(talih_bank_read('b', 0, ticket, output, CAP) < 0);
	short_at = UINT64_MAX;
	talih_bank_menu('b', &page);
	assert(!talih_select_bank(0));
	medium[INDEX + 4096] ^= 1;
	assert(talih_prepare_selected() == TALIH_TRIAL_FASTBOOT && !attempts);
	assert(talih_prepare_selected() == TALIH_TRIAL_NONE);
	medium[INDEX + 4096] ^= 1;
	assert(!scans);
	talih_bank_menu('b', &page);
	talih_menu_cancel();
	assert(talih_select_bank(0) && talih_prepare_selected() == TALIH_TRIAL_NONE);
	talih_menu_scan(lp);
	assert(scans == 1 && talih_select_bank(0));
	talih_menu_cancel();
	assert(talih_select_entry(0) && talih_prepare_selected() == TALIH_TRIAL_NONE);
}

int main(int argc, char **argv)
{
	struct talih_bank_page page;
	unsigned i, n, before;
	char text[64];
	assert(argc >= 3 && argc <= 6);
	probe_carrier();
	load(argv[1], medium, BANK);
	n = argc - 2;
	assert(medium[20] == n);
	test_failures();
	for (i = 0; i < n; i++) {
		uint8_t digest[32];
		load(argv[2 + i], original, CAP);
		before = reads;
		medium[BANK + CAP] = 0x5a;
		assert(talih_bank_staged(medium, BANK, BANK + CAP - 1, i, digest) < 0);
		assert(talih_bank_staged(medium, BANK - 1, BANK + CAP, i, digest) < 0);
		assert(talih_bank_staged(medium, BANK, BANK + CAP, n, digest) < 0);
		assert(talih_bank_staged(medium, BANK, BANK + CAP, i, digest) == CAP);
		assert(!memcmp(digest, medium + 96 + 64 * i, 32));
		assert(!memcmp(medium + BANK, original, CAP) && medium[BANK + CAP] == 0x5a);
		assert(reads == before && talih_prepare_selected() == TALIH_TRIAL_NONE);
		total_a = total_b = 0;
		talih_bank_menu('b', &page);
		assert(!total_a && total_b == INDEX + n * 4096);
		assert(page.state == TALIH_BANK_VALID && page.entries[i] == TALIH_ENTRY_READY);
		assert(!strcmp(page.labels[i], (const char *)medium + 64 + 64 * i));
		assert(talih_select_entry(i) && talih_select_bank(n));
		assert(!talih_select_bank(i) && talih_select_bank(i));
		if (!i) {
			talih_bank_summary(text, sizeof(text));
			assert(!strcmp(text, "b:bank-v1 a:blank"));
		}
		output[CAP] = 0x5a;
		memset(output, 0xab, CAP);
		assert(talih_prepare_selected() == TALIH_TRIAL_PREPARED && output[CAP] == 0x5a);
		snprintf(text, sizeof(text), "androidboot.talih_boot_source=bank_b%u", i + 1);
		assert(!strcmp(marker, text));
		before = reads;
		assert(talih_prepare_selected() == TALIH_TRIAL_NONE && reads == before);
	}
	carrier = 'a';
	talih_bank_menu('a', &page);
	assert(!talih_select_bank(n - 1) && talih_prepare_selected() == TALIH_TRIAL_PREPARED);
	snprintf(text, sizeof(text), "androidboot.talih_boot_source=bank_a%u", n);
	assert(!strcmp(marker, text));
	load_fail = 1;
	marker[0] = 0;
	talih_bank_menu('a', &page);
	assert(!talih_select_bank(n - 1));
	assert(talih_prepare_selected() == TALIH_TRIAL_RESET && !marker[0]);
	assert(attempts == n + 2 && !writes && scans == 1);
	printf("PASS: %u full images, B/A, probe, changed index, short reads, corruption, one-shot; %u writes\n", n, writes);
	return 0;
}
