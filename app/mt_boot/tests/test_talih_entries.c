/* Host: test_talih_entries <lp_lite stock_super_first1m.bin> [32 MiB boot v2]
 * Use tests/entries_stub and lib/lp_lite/tests/stub before platform headers,
 * -D__PAL_TYPEDEFS_H__ and the real bootimg.h. Only the RAM copy is mutated. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <bootimg.h>
#include <lp_lite.h>
#include <part_interface.h>
#include <platform/partition.h>
#include <storage_api.h>
#include "../talih_entries.h"

#define MIB (1024U * 1024)
#define BYTES (32U * MIB)
#define BASE 0x150000000ULL
#define EXTRA (15ULL << 30)
#define SUPER_SIZE (16ULL << 30)
#define REGION 3
#define SUPER_INDEX 76

static uint8_t disk[MIB], images[2][BYTES], output[BYTES + 1];
static struct lp_geometry geom;
static struct lp_metadata md;
static enum talih_entry_state states[TALIH_ENTRY_COUNT];
static unsigned slot, reads, writes, probes;
static uint64_t image_bytes[2], short_at = UINT64_MAX;
static uint64_t base = BASE, size = SUPER_SIZE;
static uint32_t region = REGION;
static int has_super = 1;

/* Physical order differs from logical order. Even the v2 header straddles
 * the first two extents. Simulated extra space leaves the stock LPs intact. */
static const struct segment {
	uint64_t off;
	unsigned image, pos, len;
} segments[] = {
	{ EXTRA + 96 * MIB, 0, 0, 512 },
	{ EXTRA + 64 * MIB, 0, 512, 8 * MIB - 512 },
	{ EXTRA +  8 * MIB, 0, 8 * MIB, 24 * MIB },
	{ EXTRA + 32 * MIB, 1, 0, BYTES }
};

int partition_get_name(int index, char **name)
{
	++probes;
	switch (index) {
	case 0: *name = "super_a"; return 0;
	case 1: *name = "boot_a"; return 0;
	case 2: *name = "lkboot_3"; return 0;
	case SUPER_INDEX: *name = has_super ? "super" : "super_b"; return 0;
	default: return -1;
	}
}

uint64_t partition_get_offset(int index) { assert(index == SUPER_INDEX); return base; }
uint64_t partition_get_size(int index) { assert(index == SUPER_INDEX); return size; }
uint32_t partition_get_region(int index) { assert(index == SUPER_INDEX); return region; }

ssize_t storage_write(uint32_t r, uint64_t off, uint8_t *data, uint32_t len)
{
	(void)r; (void)off; (void)data; (void)len;
	++writes;
	return -1;
}

ssize_t storage_read(uint32_t r, uint64_t off, uint8_t *data, uint32_t len)
{
	unsigned i;

	++reads;
	assert(r == REGION && off >= BASE && len && len <= MIB);
	off -= BASE;
	assert(off <= size && len <= size - off);
	if (off < sizeof(disk)) {
		assert(off + len <= sizeof(disk));
		if (off >= LP_METADATA_START) {
			uint64_t copy = (off - LP_METADATA_START) / geom.metadata_max_size;
			assert(copy == slot || copy == slot + geom.metadata_slot_count);
			assert((off - LP_METADATA_START) % geom.metadata_max_size + len <= geom.metadata_max_size);
		}
		memcpy(data, disk + off, len);
		return len;
	}
	for (i = 0; i < sizeof(segments) / sizeof(segments[0]); ++i) {
		const struct segment *s = &segments[i];

		if (off < s->off || off >= s->off + s->len)
			continue;
		assert(len <= s->off + s->len - off);
		image_bytes[s->image] += len;
		if (off <= short_at && short_at < off + len)
			return len - 1;
		memcpy(data, images[s->image] + s->pos + (off - s->off), len);
		return len;
	}
	assert(0 && "unexpected read of another partition or unallocated range");
	return -1;
}

static int fixture_read(void *ctx, uint64_t off, void *buf, uint64_t len)
{
	(void)ctx;
	assert(off <= sizeof(disk) && len <= sizeof(disk) - off);
	memcpy(buf, disk + off, len);
	return 0;
}

static void load(const char *path, void *buf, size_t bytes)
{
	FILE *f = fopen(path, "rb");

	assert(f && fread(buf, 1, bytes, f) == bytes);
	assert(!ferror(f) && fgetc(f) == EOF);
	fclose(f);
}

/* Repack fixture tables directly in RAM, including deliberately malformed
 * records with correct checksums. No writable lp_io, even in the harness. */
static void pack(void)
{
	uint64_t pri = lp_primary_metadata_offset(&geom, slot);
	uint64_t bak = lp_backup_metadata_offset(&geom, slot);
	struct lp_header *h = (void *)(disk + pri);
	uint8_t *tables = disk + pri + sizeof(*h);
	uint32_t len = 0;

	assert(h->header_size == sizeof(*h) && bak + geom.metadata_max_size <= sizeof(disk));
#define TABLE(field) do { \
	uint32_t bytes = md.num_##field * sizeof(md.field[0]); \
	assert(sizeof(*h) + len + bytes <= geom.metadata_max_size); \
	h->field.offset = len; h->field.num_entries = md.num_##field; \
	memcpy(tables + len, md.field, bytes); len += bytes; \
} while (0)
	TABLE(partitions);
	TABLE(extents);
	TABLE(groups);
	TABLE(block_devices);
#undef TABLE
	h->flags = md.flags;
	h->tables_size = len;
	lp_sha256(tables, len, h->tables_checksum);
	memset(h->header_checksum, 0, 32);
	lp_sha256(disk + pri, sizeof(*h), h->header_checksum);
	memcpy(disk + bak, disk + pri, sizeof(*h) + len);
}

static struct lp_partition *add(const char *name, unsigned first, unsigned count)
{
	struct lp_group *group = lp_find_group(&md, "default");
	struct lp_partition *p;
	unsigned i;

	assert(group && md.num_extents + count <= LP_MAX_EXTENTS);
	p = lp_add_partition(&md, name, group - md.groups, 0);
	assert(p);
	for (i = first; i < first + count; ++i) {
		struct lp_extent *e = &md.extents[md.num_extents++];

		memset(e, 0, sizeof(*e));
		e->num_sectors = segments[i].len / LP_SECTOR_SIZE;
		e->target_data = segments[i].off / LP_SECTOR_SIZE;
		++p->num_extents;
	}
	return p;
}

static void scan(char letter)
{
	slot = letter == 'b';
	image_bytes[0] = image_bytes[1] = 0;
	talih_entries_scan(letter, states);
	assert(image_bytes[0] <= sizeof(struct bootimg_hdr) && image_bytes[1] <= sizeof(struct bootimg_hdr));
}

static void unavailable(char letter)
{
	unsigned i;

	scan(letter);
	for (i = 0; i < TALIH_ENTRY_COUNT; ++i)
		assert(states[i] == TALIH_ENTRY_UNAVAILABLE);
	assert(talih_entry_read(letter, 0, output, BYTES) < 0);
	assert(!image_bytes[0] && !image_bytes[1]);
}

static void check_read(char letter, unsigned index, unsigned image)
{
	image_bytes[0] = image_bytes[1] = 0;
	output[BYTES] = 0x5a;
	assert(talih_entry_read(letter, index, output, image ? BYTES : sizeof(output)) == BYTES);
	assert(image_bytes[image] == BYTES && !image_bytes[!image]);
	assert(!memcmp(output, images[image], BYTES) && output[BYTES] == 0x5a);
}

static void reject_mapping(enum talih_entry_state expected)
{
	pack();
	scan('a');
	assert(states[0] == expected);
	assert(talih_entry_read('a', 0, output, BYTES) < 0 && !image_bytes[0]);
}

static void test_errors(struct lp_partition *p, struct lp_partition *extra)
{
	struct lp_extent *last = &md.extents[p->first_extent_index + 2];
	struct bootimg_hdr *h = (void *)images[0];
	struct lp_group *group = &md.groups[p->group_index];
	struct lp_block_device *bd = &md.block_devices[0];
	unsigned before;

	/* A changed table must be rechecked even without another menu scan. */
	p->attributes = LP_PARTITION_ATTR_UPDATED;
	pack();
	image_bytes[0] = 0;
	assert(talih_entry_read('a', 0, output, BYTES) < 0 && !image_bytes[0]);
	p->attributes = 0;
#define REJECT(field, value, state) do { \
	uint64_t saved = (field); (field) = (value); \
	reject_mapping(state); (field) = saved; \
} while (0)
	REJECT(p->attributes, LP_PARTITION_ATTR_SLOT_SUFFIXED, TALIH_ENTRY_INVALID);
	REJECT(p->attributes, LP_PARTITION_ATTR_DISABLED, TALIH_ENTRY_INVALID);
	REJECT(p->attributes, LP_PARTITION_ATTR_UPDATED, TALIH_ENTRY_INVALID);
	REJECT(p->attributes, 0x80000000U, TALIH_ENTRY_INVALID);
	REJECT(p->group_index, 1, TALIH_ENTRY_INVALID);
	REJECT(group->flags, 1, TALIH_ENTRY_INVALID);
	REJECT(group->name[0], 'D', TALIH_ENTRY_INVALID);
	REJECT(p->name[10], 'x', TALIH_ENTRY_INVALID);
	REJECT(p->name[0], 'L', TALIH_ENTRY_MISSING);
	REJECT(last->num_sectors, last->num_sectors - 1, TALIH_ENTRY_INVALID);
	REJECT(md.extents[p->first_extent_index].num_sectors, 2, TALIH_ENTRY_INVALID);
	REJECT(last->target_type, LP_TARGET_TYPE_ZERO, TALIH_ENTRY_INVALID);
	REJECT(last->target_source, 1, TALIH_ENTRY_UNAVAILABLE);
	REJECT(last->target_data, 1, TALIH_ENTRY_UNAVAILABLE);
	REJECT(last->target_data, SUPER_SIZE / LP_SECTOR_SIZE - 1, TALIH_ENTRY_UNAVAILABLE);
	REJECT(last->target_data, md.extents[0].target_data, TALIH_ENTRY_UNAVAILABLE);
	REJECT(last->target_data, md.extents[p->first_extent_index].target_data, TALIH_ENTRY_UNAVAILABLE);
	REJECT(bd->size, SUPER_SIZE + 512, TALIH_ENTRY_UNAVAILABLE);
	REJECT(bd->flags, 1, TALIH_ENTRY_UNAVAILABLE);
	REJECT(bd->partition_name[0], 'S', TALIH_ENTRY_UNAVAILABLE);
	REJECT(md.flags, 3, TALIH_ENTRY_UNAVAILABLE);
	REJECT(md.num_block_devices, 2, TALIH_ENTRY_UNAVAILABLE);
#undef REJECT
	strcpy(extra->name, "lkboot_1-cow");
	extra->group_index = 2;
	reject_mapping(TALIH_ENTRY_INVALID);
	strcpy(extra->name, "lkboot_1-cow-img");
	reject_mapping(TALIH_ENTRY_INVALID);
	memset(extra->name, 0, LP_NAME_LEN);
	strcpy(extra->name, "lkboot_1");
	extra->group_index = 0;
	reject_mapping(TALIH_ENTRY_INVALID);
	--md.num_partitions;
	pack();
#define BAD_HEADER(field, value) do { \
	uint32_t saved = (field); (field) = (value); scan('a'); \
	assert(states[0] == TALIH_ENTRY_INVALID && states[1] == TALIH_ENTRY_READY); \
	assert(talih_entry_read('a', 0, output, BYTES) < 0); (field) = saved; \
} while (0)
	BAD_HEADER(h->magic[0], 0x3a);
	BAD_HEADER(h->header_version, 3);
	BAD_HEADER(h->header_size, 0);
	BAD_HEADER(h->page_sz, 0);
	BAD_HEADER(h->kernel_sz, UINT32_MAX);
	BAD_HEADER(h->kernel_addr, 0);
	BAD_HEADER(h->cmdline[18], '3');
	BAD_HEADER(h->ramdisk_sz, 0);
	BAD_HEADER(h->dtb_size, BYTES);
#undef BAD_HEADER
	short_at = segments[1].off;
	scan('a');
	assert(states[0] == TALIH_ENTRY_UNAVAILABLE && states[1] == TALIH_ENTRY_READY);
	short_at = segments[2].off + segments[2].len - 1;
	assert(talih_entry_read('a', 0, output, BYTES) < 0);
	short_at = UINT64_MAX;
	before = reads;
	has_super = 0; unavailable('a'); has_super = 1;
	base = UINT64_MAX - 4096; unavailable('a'); base = BASE;
	region = UINT32_MAX; unavailable('a'); region = REGION;
	size = 0; unavailable('a'); size = SUPER_SIZE;
	assert(reads == before);
	/* Only this slot's backup is allowed. No repair and no other-slot probe. */
	disk[lp_primary_metadata_offset(&geom, 0)] ^= 1;
	scan('a');
	assert(states[0] == TALIH_ENTRY_READY && !writes);
	disk[lp_backup_metadata_offset(&geom, 0)] ^= 1;
	unavailable('a');
}

int main(int argc, char **argv)
{
	struct lp_io io = { NULL, fixture_read, NULL };
	struct lp_partition *p, *extra;
	struct bootimg_hdr *h = (void *)images[1];
	struct lp_geometry *one;
	unsigned i;

	assert(argc == 2 || argc == 3);
	assert(TALIH_ENTRY_COUNT == 4 && sizeof(*h) == 1660);
	for (i = 0; i < TALIH_ENTRY_COUNT; ++i) {
		char name[] = "lkboot_1";
		name[7] += i;
		assert(!strcmp(talih_entry_name(i), name));
	}
	assert(!talih_entry_name(4) && !talih_entry_name(UINT32_MAX));
	talih_entries_scan('a', NULL);
	unavailable('A'); unavailable(0);
	assert(talih_entry_read('a', 4, output, BYTES) < 0);
	assert(talih_entry_read('a', 0, NULL, BYTES) < 0);
	assert(talih_entry_read('b', 0, output, BYTES - 1) < 0);
	assert(!reads && !probes);

	load(argv[1], disk, sizeof(disk));
	assert(!lp_geometry_read(&io, &geom) && geom.metadata_slot_count == 3);
	assert(!lp_metadata_read(&io, &geom, 0, &md));
	assert(lp_find_partition(&md, "system_a-cow") && md.block_devices[0].size == EXTRA);
	scan('a');
	for (i = 0; i < TALIH_ENTRY_COUNT; ++i)
		assert(states[i] == TALIH_ENTRY_MISSING);
	assert(talih_entry_read('a', 2, output, BYTES) < 0);
	memset(images[1], 0x5c, BYTES);
	memset(h, 0, sizeof(*h));
	memcpy(h->magic, BOOTIMG_MAGIC, BOOTIMG_MAGIC_SZ);
	h->header_version = 2;
	h->header_size = sizeof(*h);
	h->page_sz = 2048;
	h->kernel_sz = h->ramdisk_sz = h->dtb_size = 1024;
	h->kernel_addr = 0x40080000;
	h->ramdisk_addr = 0x55000000;
	h->tags_addr = 0x54000000;
	strcpy((char *)h->cmdline, "bootopt=64S3,32N2,64N2");
	if (argc == 3) {
		load(argv[2], images[0], BYTES);
	} else {
		for (i = 0; i < BYTES; ++i)
			images[0][i] = (uint8_t)(i ^ (i >> 12) ^ (i >> 21));
		memcpy(images[0], h, sizeof(*h));
	}
	md.block_devices[0].size = SUPER_SIZE;
	p = add("lkboot_1", 0, 3);
	add("lkboot_2", 3, 1)->attributes = LP_PARTITION_ATTR_READONLY;
	extra = add("lkboot_3_a", 0, 0);
	pack();
	scan('a');
	assert(states[0] == TALIH_ENTRY_READY && states[1] == TALIH_ENTRY_READY);
	assert(states[2] == TALIH_ENTRY_MISSING && states[3] == TALIH_ENTRY_MISSING);
	assert(image_bytes[0] == sizeof(*h) && image_bytes[1] == sizeof(*h));
	printf("scan: two candidates, %u payload bytes each\n", (unsigned)sizeof(*h));
	check_read('a', 0, 0);
	check_read('a', 1, 1);
	scan('b');
	assert(states[0] == TALIH_ENTRY_MISSING && states[1] == TALIH_ENTRY_MISSING);
	assert(talih_entry_read('b', 0, output, BYTES) < 0);
	slot = 0;
	test_errors(p, extra);

	slot = 1;
	assert(!lp_metadata_read(&io, &geom, 1, &md));
	md.block_devices[0].size = SUPER_SIZE;
	add("lkboot_4", 3, 1);
	pack();
	scan('b');
	assert(states[3] == TALIH_ENTRY_READY && states[0] == TALIH_ENTRY_MISSING);
	check_read('b', 3, 1);
	one = (void *)(disk + LP_PARTITION_RESERVED_BYTES);
	one->metadata_slot_count = 1;
	memset(one->checksum, 0, 32);
	lp_sha256((uint8_t *)one, one->struct_size, one->checksum);
	unavailable('b');
	one->checksum[0] ^= 1;
	disk[LP_PARTITION_RESERVED_BYTES + LP_METADATA_GEOMETRY_SIZE] ^= 1;
	unavailable('b');
	assert(!writes);
	printf("PASS: 32 MiB byte comparisons, split header + 3 extents, slot isolation, invalid/failed I/O; %u writes\n", writes);
	return 0;
}
