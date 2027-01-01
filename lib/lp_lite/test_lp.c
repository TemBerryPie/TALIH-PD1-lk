/*
 * Host-side tests for lp_lite, run against the first 1 MiB of a real super
 * partition (geometry + every metadata copy). Usage: test_lp <super_head.bin>
 *
 * Builds with the desktop compiler only; the LK build never sees this file.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lp_lite.h"

#define DISK_SIZE (1u << 20) /* real bytes: geometry + every metadata copy */

static unsigned char disk[DISK_SIZE];
static unsigned char orig[DISK_SIZE];
static int failures;
static int checks;

#define CHECK(cond, ...)                         \
	do {                                     \
		checks++;                        \
		if (!(cond)) {                   \
			failures++;              \
			printf("FAIL %s:%d: ", __FILE__, __LINE__); \
			printf(__VA_ARGS__);    \
			printf("\n");            \
		}                                \
	} while (0)

/*
 * The fixture only holds the first 1 MiB of super. Partition data lives much
 * further in, so reads and writes past the fixture go through a sparse set of
 * 4 KiB blocks; a block that was never written reads back as zeros.
 */
#define SPARSE_BLK 4096
#define SPARSE_COUNT 4096
struct sparse_block {
	unsigned char data[SPARSE_BLK];
	uint64_t no;
};
static struct sparse_block sparse[SPARSE_COUNT];
static unsigned char sparse_used[SPARSE_COUNT];

static unsigned char *block_for(uint64_t off, int create)
{
	uint64_t no = off / SPARSE_BLK;
	uint32_t h = (uint32_t)(no * 2654435761u) & (SPARSE_COUNT - 1);

	for (;;) {
		if (!sparse_used[h]) {
			if (!create)
				return NULL;
			sparse_used[h] = 1;
			sparse[h].no = no;
			memset(sparse[h].data, 0, SPARSE_BLK);
			return sparse[h].data;
		}
		if (sparse[h].no == no)
			return sparse[h].data;
		h = (h + 1) & (SPARSE_COUNT - 1);
	}
}

static int io_rw(uint64_t off, void *buf, uint64_t len, int wr)
{
	unsigned char *p = buf;

	while (len) {
		uint64_t n;

		if (off < DISK_SIZE) {
			n = DISK_SIZE - off;
			if (n > len)
				n = len;
			if (wr)
				memcpy(disk + off, p, n);
			else
				memcpy(p, disk + off, n);
		} else {
			unsigned char *b = block_for(off, wr);
			uint64_t in = off % SPARSE_BLK;

			n = SPARSE_BLK - in;
			if (n > len)
				n = len;
			if (wr)
				memcpy(b + in, p, n);
			else if (b)
				memcpy(p, b + in, n);
			else
				memset(p, 0, n);
		}
		p += n;
		off += n;
		len -= n;
	}
	return 0;
}

static int mem_read(void *ctx, uint64_t off, void *buf, uint64_t len)
{
	(void)ctx;
	return io_rw(off, buf, len, 0);
}

static int mem_write(void *ctx, uint64_t off, const void *buf, uint64_t len)
{
	(void)ctx;
	return io_rw(off, (void *)buf, len, 1);
}

static struct lp_io io = { NULL, mem_read, mem_write };

static void reset_disk(void)
{
	memcpy(disk, orig, DISK_SIZE);
	memset(sparse_used, 0, sizeof(sparse_used));
}

static void dump_md(const struct lp_metadata *md)
{
	uint32_t i;

	printf("  v10.%u hdr=%u parts=%u ext=%u groups=%u bd=%u\n", md->minor_version, md->header_size,
	       md->num_partitions, md->num_extents, md->num_groups, md->num_block_devices);
	for (i = 0; i < md->num_partitions; i++) {
		const struct lp_partition *p = &md->partitions[i];
		uint32_t j;

		printf("  %-16s attr=%#x grp=%u size=%llu ext=%u:", p->name, p->attributes, p->group_index,
		       (unsigned long long)lp_partition_size(md, p), p->num_extents);
		for (j = 0; j < p->num_extents; j++) {
			const struct lp_extent *e = &md->extents[p->first_extent_index + j];

			printf(" +%llu@%#llx", (unsigned long long)e->num_sectors,
			       (unsigned long long)e->target_data);
		}
		printf("\n");
	}
}

/*
 * Every LINEAR extent must sit inside the block device and overlap no other.
 * Alignment is deliberately not checked: OTA-written layouts only promise
 * 4 KiB granularity even when the block device advertises 512 KiB or 1 MiB.
 */
static int layout_is_sane(const struct lp_metadata *md)
{
	uint32_t i, j;
	const struct lp_block_device *bd = &md->block_devices[0];
	uint64_t end = bd->size / LP_SECTOR_SIZE;

	for (i = 0; i < md->num_extents; i++) {
		const struct lp_extent *a = &md->extents[i];

		if (a->target_type != LP_TARGET_TYPE_LINEAR || a->num_sectors == 0)
			continue;
		if (a->target_data < bd->first_logical_sector || a->target_data + a->num_sectors > end)
			return 0;
		for (j = 0; j < i; j++) {
			const struct lp_extent *b = &md->extents[j];

			if (b->target_type != LP_TARGET_TYPE_LINEAR || b->target_source != a->target_source)
				continue;
			if (a->target_data < b->target_data + b->num_sectors &&
			    b->target_data < a->target_data + a->num_sectors)
				return 0;
		}
	}
	return 1;
}

static void test_sha256(void)
{
	static const unsigned char expect[32] = {
		0xba, 0x78, 0x16, 0xbf, 0x8f, 0x01, 0xcf, 0xea, 0x41, 0x41, 0x40, 0xde, 0x5d, 0xae, 0x22, 0x23,
		0xb0, 0x03, 0x61, 0xa3, 0x96, 0x17, 0x7a, 0x9c, 0xb4, 0x10, 0xff, 0x61, 0xf2, 0x00, 0x15, 0xad,
	};
	unsigned char big[1000], out[32];
	uint32_t i;

	CHECK(lp_strerror(LP_ERR_NOSPACE) != NULL, "strerror");
	lp_sha256((const unsigned char *)"abc", 3, out);
	CHECK(!memcmp(out, expect, 32), "sha256(abc)");
	/* 1000 bytes = 15 full blocks + 40 bytes, crossing the padding boundary. */
	for (i = 0; i < sizeof(big); i++)
		big[i] = i;
	lp_sha256(big, sizeof(big), out);
	/* Cross-checked with python hashlib: see cross_check.py. */
	{
		FILE *f = fopen("sha256_1000.bin", "wb");

		CHECK(f != NULL, "open sha256_1000.bin");
		if (f) {
			fwrite(big, 1, sizeof(big), f);
			fclose(f);
		}
		f = fopen("sha256_1000.digest", "wb");
		CHECK(f != NULL, "open sha256_1000.digest");
		if (f) {
			fwrite(out, 1, 32, f);
			fclose(f);
		}
	}
}

static void test_read_stock(void)
{
	struct lp_geometry g;
	struct lp_metadata md;
	int r;

	r = lp_geometry_read(&io, &g);
	CHECK(r == LP_ERR_OK, "geometry read: %s", lp_strerror(r));
	CHECK(g.metadata_max_size == 65536, "max_size %u", g.metadata_max_size);
	CHECK(g.metadata_slot_count == 3, "slot_count %u", g.metadata_slot_count);
	CHECK(g.logical_block_size == 4096, "lbs %u", g.logical_block_size);
	CHECK(lp_slot_for_suffix(&g, "_a") == 0 && lp_slot_for_suffix(&g, "_b") == 1 &&
	      lp_slot_for_suffix(&g, "b") == 1, "fastbootd slot mapping");

	r = lp_metadata_read(&io, &g, 2, &md);
	CHECK(r == LP_ERR_OK, "read slot 2: %s", lp_strerror(r));
	CHECK(!md.from_backup, "slot 2 from primary");
	CHECK(md.minor_version == 2 && md.header_size == 256, "v10.2 header");
	CHECK(md.num_partitions == 6 && md.num_extents == 4 && md.num_groups == 3 && md.num_block_devices == 1,
	      "table counts");
	CHECK(md.block_devices[0].size == 16106127360ULL, "super size %llu",
	      (unsigned long long)md.block_devices[0].size);
	CHECK(md.block_devices[0].first_logical_sector == 2048, "first_logical_sector");

	{
		struct lp_partition *p = lp_find_partition(&md, "system_a");

		CHECK(p != NULL, "system_a found");
		if (p)
			CHECK(lp_partition_size(&md, p) == 2125596ULL * 1024, "system_a size %llu",
			      (unsigned long long)lp_partition_size(&md, p));
		p = lp_find_partition(&md, "product_b");
		CHECK(p && p->num_extents == 0, "product_b is zero-length");
	}
	{
		struct lp_group *grp = lp_find_group(&md, "main_a");

		CHECK(grp && grp->maximum_size == 16104030208ULL, "main_a max");
	}
	CHECK(layout_is_sane(&md), "stock slot 2 layout");

	/* Slot 0 is the post-OTA copy with cow partitions and multi-extent partitions. */
	r = lp_metadata_read(&io, &g, 0, &md);
	CHECK(r == LP_ERR_OK, "read slot 0: %s", lp_strerror(r));
	CHECK(md.num_extents == 18, "slot 0 extents %u", md.num_extents);
	CHECK(lp_find_partition(&md, "system_a-cow") != NULL, "cow partition present");
	CHECK(lp_find_partition(&md, "system_a") &&
	      lp_partition_size(&md, lp_find_partition(&md, "system_a")) == 7709960ULL * 1024,
	      "slot 0 system_a size cross-checked with python parser");
	CHECK(lp_partition_size(&md, lp_find_partition(&md, "product_a")) == 230036ULL * 1024,
	      "slot 0 product_a size");
	CHECK(layout_is_sane(&md), "stock slot 0 layout");

	/* Slot 1 is the _b table (main_b group, literal _b names). */
	r = lp_metadata_read(&io, &g, 1, &md);
	CHECK(r == LP_ERR_OK, "read slot 1: %s", lp_strerror(r));
	CHECK(lp_find_partition(&md, "system_b") != NULL &&
	      lp_find_partition(&md, "system_a") == NULL, "slot 1 has _b names only");
	CHECK(lp_partition_size(&md, lp_find_partition(&md, "system_b")) == 7232032ULL * 1024,
	      "slot 1 system_b size cross-checked with python parser");
	CHECK(layout_is_sane(&md), "stock slot 1 layout");
}

static void test_roundtrip(void)
{
	struct lp_geometry g;
	struct lp_metadata md;
	uint32_t slot, len;
	int r;

	lp_geometry_read(&io, &g);
	for (slot = 0; slot < 3; slot++) {
		uint64_t pri = lp_primary_metadata_offset(&g, slot);
		uint64_t bak = lp_backup_metadata_offset(&g, slot);

		r = lp_metadata_read(&io, &g, slot, &md);
		CHECK(r == LP_ERR_OK, "read slot %u", slot);
		/* How long is the stored blob: header + tables_size. */
		len = 256 + *(uint32_t *)(void *)(orig + pri + 44);
		r = lp_metadata_write(&io, &g, slot, &md);
		CHECK(r == LP_ERR_OK, "write slot %u: %s", slot, lp_strerror(r));
		CHECK(!memcmp(disk + pri, orig + pri, len), "slot %u primary byte-identical", slot);
		CHECK(!memcmp(disk + bak, orig + bak, len), "slot %u backup byte-identical", slot);
	}
}

static void test_resize(void)
{
	struct lp_geometry g;
	struct lp_metadata md;
	struct lp_partition *p;
	int r;

	reset_disk();
	lp_geometry_read(&io, &g);
	r = lp_metadata_read(&io, &g, 2, &md);
	CHECK(r == LP_ERR_OK, "read");
	printf("stock slot 2:\n");
	dump_md(&md);

	p = lp_find_partition(&md, "product_a");
	CHECK(p != NULL, "product_a");
	/* liblp rounds requested size up to geometry.logical_block_size (4096). */
	r = lp_resize_partition(&md, p, 300ULL * 1024 * 1024 + 1);
	CHECK(r == LP_ERR_OK, "grow product_a: %s", lp_strerror(r));
	CHECK(lp_partition_size(&md, p) == 300ULL * 1024 * 1024 + 4096ULL, "rounded to 4 KiB: %llu",
	      (unsigned long long)lp_partition_size(&md, p));
	CHECK(layout_is_sane(&md), "layout after grow");
	/* Other partitions keep their sizes. */
	CHECK(lp_partition_size(&md, lp_find_partition(&md, "vendor_a")) == 369040ULL * 1024, "vendor_a intact");
	CHECK(lp_partition_size(&md, lp_find_partition(&md, "system_a")) == 2125596ULL * 1024, "system_a intact");

	/* Grow into the hole between product_a and vendor_a: at least two extents. */
	p = lp_find_partition(&md, "vendor_a");
	r = lp_resize_partition(&md, p, 900ULL * 1024 * 1024);
	CHECK(r == LP_ERR_OK, "grow vendor_a to 900 MiB: %s", lp_strerror(r));
	CHECK(layout_is_sane(&md), "layout after vendor grow");
	printf("after grow:\n");
	dump_md(&md);

	/* Shrink to zero-length, like a never-flashed slot. */
	p = lp_find_partition(&md, "system_a");
	r = lp_resize_partition(&md, p, 0);
	CHECK(r == LP_ERR_OK, "shrink system_a to 0");
	CHECK(p->num_extents == 0 && lp_partition_size(&md, p) == 0, "system_a zero-length");
	CHECK(layout_is_sane(&md), "layout after shrink");

	/* New extents of this slot must respect the 1 MiB block device alignment. */
	{
		uint32_t j;

		for (j = 0; j < md.num_extents; j++) {
			if (md.extents[j].target_data % (md.block_devices[0].alignment / LP_SECTOR_SIZE)) {
				CHECK(0, "extent %u start %#llx not aligned", j,
				      (unsigned long long)md.extents[j].target_data);
			}
		}
	}

	/* 16 GiB does not fit: super is 15 GiB and so is the group cap. */
	p = lp_find_partition(&md, "system_b");
	r = lp_resize_partition(&md, p, 16ULL * 1024 * 1024 * 1024);
	CHECK(r == LP_ERR_GROUP_FULL, "16 GiB exceeds the group: %s", lp_strerror(r));
	CHECK(lp_partition_size(&md, p) == 802496ULL * 1024, "system_b unchanged after failure");

	/* Free space is 15 GiB minus product_a (301 MiB) and vendor_a (900 MiB). */
	r = lp_resize_partition(&md, p, 13ULL * 1024 * 1024 * 1024);
	CHECK(r == LP_ERR_OK, "system_b to 13 GiB: %s", lp_strerror(r));
	CHECK(lp_partition_size(&md, p) == 13ULL * 1024 * 1024 * 1024, "system_b is 13 GiB");
	CHECK(p->num_extents >= 2, "system_b is fragmented (%u extents)", p->num_extents);
	CHECK(layout_is_sane(&md), "layout at 13 GiB");

	r = lp_metadata_write(&io, &g, 2, &md);
	CHECK(r == LP_ERR_OK, "write resized: %s", lp_strerror(r));
	{
		FILE *f = fopen("out_super_resized.bin", "wb");

		CHECK(f != NULL, "open out_super_resized.bin");
		if (f) {
			fwrite(disk, 1, DISK_SIZE, f);
			fclose(f);
		}
	}

	/* Read it back and make sure the tables survived. */
	r = lp_metadata_read(&io, &g, 2, &md);
	CHECK(r == LP_ERR_OK, "re-read resized: %s", lp_strerror(r));
	CHECK(!md.from_backup, "resized read from primary");
	CHECK(lp_partition_size(&md, lp_find_partition(&md, "product_a")) == 300ULL * 1024 * 1024 + 4096ULL,
	      "re-read size");
	CHECK(layout_is_sane(&md), "re-read layout");
}

static void test_add_remove(void)
{
	struct lp_geometry g;
	struct lp_metadata md;
	struct lp_partition *p;
	uint32_t n;

	reset_disk();
	lp_geometry_read(&io, &g);
	CHECK(lp_metadata_read(&io, &g, 2, &md) == LP_ERR_OK, "read");
	n = md.num_partitions;

	p = lp_add_partition(&md, "odm_a", 1, LP_PARTITION_ATTR_READONLY | LP_PARTITION_ATTR_SLOT_SUFFIXED);
	CHECK(p != NULL && md.num_partitions == n + 1, "add odm_a");
	CHECK(lp_add_partition(&md, "odm_a", 1, 0) == NULL, "duplicate rejected");
	CHECK(lp_add_partition(&md, "this_name_is_way_too_long_for_the_table", 1, 0) == NULL, "long name rejected");
	CHECK(lp_resize_partition(&md, p, 64ULL * 1024 * 1024) == LP_ERR_OK, "size odm_a");
	CHECK(layout_is_sane(&md), "layout after add");

	CHECK(lp_remove_partition(&md, "odm_a") == LP_ERR_OK, "remove odm_a");
	CHECK(md.num_partitions == n, "count restored");
	CHECK(lp_remove_partition(&md, "odm_a") == LP_ERR_NOTFOUND, "remove twice");
	CHECK(layout_is_sane(&md), "layout after remove");
	/* Everything else is exactly as it was. */
	CHECK(lp_partition_size(&md, lp_find_partition(&md, "vendor_a")) == 369040ULL * 1024, "vendor_a intact");
	CHECK(lp_partition_size(&md, lp_find_partition(&md, "system_b")) == 802496ULL * 1024, "system_b intact");
}

static void test_io_through_extents(void)
{
	struct lp_geometry g;
	struct lp_metadata md;
	struct lp_partition *p;
	/* Too big for a default 1 MiB host stack. */
	static unsigned char pattern[3 * 1024 * 1024], back[sizeof(pattern)];
	uint64_t off, len;
	uint32_t i;
	int r;

	reset_disk();
	lp_geometry_read(&io, &g);
	CHECK(lp_metadata_read(&io, &g, 2, &md) == LP_ERR_OK, "read");
	/*
	 * Force a fragmented partition: park vendor_a on 1 MiB, put another
	 * partition right behind it, then grow vendor_a past the blocker.
	 */
	p = lp_find_partition(&md, "vendor_a");
	CHECK(lp_resize_partition(&md, p, 1024 * 1024) == LP_ERR_OK, "shrink vendor_a");
	{
		struct lp_partition *blocker = lp_add_partition(&md, "odm_a", 1, 0);

		CHECK(blocker != NULL, "add blocker");
		CHECK(blocker && lp_resize_partition(&md, blocker, 1024 * 1024) == LP_ERR_OK, "size blocker");
	}
	CHECK(lp_resize_partition(&md, p, 4ULL * 1024 * 1024) == LP_ERR_OK, "grow vendor_a to 4 MiB");
	CHECK(p->num_extents == 2, "vendor_a is fragmented (%u extents)", p->num_extents);

	for (i = 0; i < sizeof(pattern); i++)
		pattern[i] = i * 7 + 3;
	r = lp_write_partition(&io, &md, p, 0, pattern, sizeof(pattern));
	CHECK(r == LP_ERR_OK, "write through extents: %s", lp_strerror(r));
	memset(back, 0, sizeof(back));
	r = lp_read_partition(&io, &md, p, 0, back, sizeof(pattern));
	CHECK(r == LP_ERR_OK, "read through extents");
	CHECK(!memcmp(pattern, back, sizeof(pattern)), "read back matches");
	/* The mapping must be a real scatter: a flat copy would land somewhere else. */
	CHECK(lp_map_extent(&md, p, 0, &off, &len) == 0 && off == 0x9300000, "first extent at vendor start");
	CHECK(len < sizeof(pattern), "first extent is smaller than the write (%llu)", (unsigned long long)len);
	CHECK(lp_map_extent(&md, p, lp_partition_size(&md, p), &off, &len) == LP_ERR_RANGE, "past end");
	CHECK(lp_write_partition(&io, &md, p, lp_partition_size(&md, p) - 4, pattern, 8) == LP_ERR_RANGE,
	      "write past end");
}

static void test_recovery(void)
{
	struct lp_geometry g;
	struct lp_metadata md;
	uint64_t pri, bak;
	int r;

	reset_disk();
	lp_geometry_read(&io, &g);
	pri = lp_primary_metadata_offset(&g, 2);
	bak = lp_backup_metadata_offset(&g, 2);

	/* Corrupt the primary copy: the backup must take over. */
	disk[pri + 100] ^= 0xff;
	r = lp_metadata_read(&io, &g, 2, &md);
	CHECK(r == LP_ERR_OK, "read with corrupt primary: %s", lp_strerror(r));
	CHECK(md.from_backup, "came from backup");

	/* Writing repairs the primary from the good backup before storing new data. */
	r = lp_metadata_write(&io, &g, 2, &md);
	CHECK(r == LP_ERR_OK, "repairing write");
	CHECK(!memcmp(disk + pri, orig + pri, 256 + 616), "primary repaired to match backup");

	/* Corrupt both: read must fail rather than return garbage. */
	disk[pri + 100] ^= 0xff;
	disk[bak + 40] ^= 0x5a;
	r = lp_metadata_read(&io, &g, 2, &md);
	CHECK(r != LP_ERR_OK, "both copies corrupt must fail");

	/* Stale backup (an interrupted update): a write brings it back in line. */
	reset_disk();
	memset(disk + bak, 0, 4096);
	r = lp_metadata_read(&io, &g, 2, &md);
	CHECK(r == LP_ERR_OK && !md.from_backup, "primary still good");
	r = lp_metadata_write(&io, &g, 2, &md);
	CHECK(r == LP_ERR_OK, "write over stale backup");
	CHECK(!memcmp(disk + bak, orig + bak, 256 + 616), "backup rewritten");

	/* Bad slot number. */
	CHECK(lp_metadata_read(&io, &g, 3, &md) == LP_ERR_RANGE, "slot out of range");
}

static void test_v1_0_format(void)
{
	struct lp_geometry g;
	struct lp_metadata md;
	const struct lp_header *h;
	uint64_t pri;
	int r;

	reset_disk();
	lp_geometry_read(&io, &g);
	CHECK(lp_metadata_read(&io, &g, 2, &md) == LP_ERR_OK, "read");
	/* Downgrade to the compact header, as written by Android 10 tools. */
	md.minor_version = 0;
	md.header_size = 128;
	CHECK(lp_resize_partition(&md, lp_find_partition(&md, "product_b"), 64ULL * 1024 * 1024) == LP_ERR_OK,
	      "resize product_b");
	r = lp_metadata_write(&io, &g, 2, &md);
	CHECK(r == LP_ERR_OK, "write v1.0: %s", lp_strerror(r));

	pri = lp_primary_metadata_offset(&g, 2);
	h = (const struct lp_header *)(const void *)(disk + pri);
	CHECK(h->magic == LP_METADATA_HEADER_MAGIC && h->minor_version == 0 && h->header_size == 128,
	      "v1.0 header fields");
	CHECK(h->partitions.num_entries == 6 && h->partitions.entry_size == LP_ENTRY_SIZE_PARTITION, "v1.0 descriptors");
	/* Tables must start right after the 128-byte header, not at 256. */
	CHECK(!strncmp((const char *)(const void *)(disk + pri + 128), "product_a", 9),
	      "tables follow the compact header");

	r = lp_metadata_read(&io, &g, 2, &md);
	CHECK(r == LP_ERR_OK && md.minor_version == 0 && md.header_size == 128, "re-read v1.0: %s", lp_strerror(r));
	CHECK(lp_partition_size(&md, lp_find_partition(&md, "product_b")) == 64ULL * 1024 * 1024, "product_b size");
	CHECK(lp_partition_size(&md, lp_find_partition(&md, "system_a")) == 2125596ULL * 1024, "system_a intact");
	CHECK(layout_is_sane(&md), "v1.0 layout");
	{
		FILE *f = fopen("out_super_v10.bin", "wb");

		CHECK(f != NULL, "open out_super_v10.bin");
		if (f) {
			fwrite(disk, 1, DISK_SIZE, f);
			fclose(f);
		}
	}
	/* Upgrading back to v1.2 keeps the same tables. */
	md.minor_version = 2;
	md.header_size = 256;
	CHECK(lp_metadata_write(&io, &g, 2, &md) == LP_ERR_OK, "write back as v1.2");
	r = lp_metadata_read(&io, &g, 2, &md);
	CHECK(r == LP_ERR_OK && md.minor_version == 2 && md.num_extents == 5, "re-read v1.2");
}

static void test_data_preservation_and_isolation(void)
{
	static unsigned char pat[256 * 1024], back[256 * 1024];
	struct lp_geometry g;
	struct lp_metadata md;
	struct lp_partition *p;
	uint64_t phys_before = 0, phys_after = 0, span = 0;
	uint32_t i;
	int r;

	for (i = 0; i < sizeof(pat); i++)
		pat[i] = (unsigned char)((i * 31U) ^ (i >> 8) ^ 0x5A);

	/* 1. Shrink must keep prefix physical extents and their data intact. */
	reset_disk();
	lp_geometry_read(&io, &g);
	CHECK(lp_metadata_read(&io, &g, 2, &md) == LP_ERR_OK, "read slot 2");
	p = lp_find_partition(&md, "vendor_a");
	CHECK(p != NULL, "vendor_a");
	CHECK(lp_write_partition(&io, &md, p, 512 * 1024, pat, sizeof(pat)) == LP_ERR_OK, "seed vendor_a");
	CHECK(lp_map_extent(&md, p, 512 * 1024, &phys_before, &span) == 0, "map before shrink");

	r = lp_resize_partition(&md, p, 4ULL * 1024 * 1024);
	CHECK(r == LP_ERR_OK, "shrink vendor_a to 4 MiB: %s", lp_strerror(r));
	CHECK(lp_map_extent(&md, p, 512 * 1024, &phys_after, &span) == 0 && phys_after == phys_before,
	      "shrink keeps original physical extent (%#llx -> %#llx)",
	      (unsigned long long)phys_before, (unsigned long long)phys_after);
	memset(back, 0, sizeof(back));
	CHECK(lp_read_partition(&io, &md, p, 512 * 1024, back, sizeof(back)) == LP_ERR_OK &&
	      !memcmp(pat, back, sizeof(back)), "data after shrink matches");
	CHECK(lp_resize_partition(&md, p, 64ULL * 1024 * 1024) == LP_ERR_OK, "grow back to 64 MiB");
	memset(back, 0, sizeof(back));
	CHECK(lp_read_partition(&io, &md, p, 512 * 1024, back, sizeof(back)) == LP_ERR_OK &&
	      !memcmp(pat, back, sizeof(back)), "data after grow matches");
	CHECK(layout_is_sane(&md), "layout after shrink+grow");

	/* 2. Removing zero-extent partitions and mid-table partitions must not
	 * shift unrelated extent mappings or corrupt other partitions' data. */
	reset_disk();
	lp_geometry_read(&io, &g);
	CHECK(lp_metadata_read(&io, &g, 2, &md) == LP_ERR_OK, "re-read slot 2");
	p = lp_find_partition(&md, "system_b");
	CHECK(lp_write_partition(&io, &md, p, 0, pat, sizeof(pat)) == LP_ERR_OK, "seed system_b");
	CHECK(lp_remove_partition(&md, "product_b") == LP_ERR_OK, "remove 0-extent product_b");
	CHECK(lp_remove_partition(&md, "vendor_a") == LP_ERR_OK, "remove mid-table vendor_a");
	CHECK(layout_is_sane(&md), "layout after removals");
	CHECK(lp_partition_size(&md, lp_find_partition(&md, "system_a")) == 2125596ULL * 1024,
	      "system_a size after removals");
	p = lp_find_partition(&md, "system_b");
	memset(back, 0, sizeof(back));
	CHECK(lp_read_partition(&io, &md, p, 0, back, sizeof(back)) == LP_ERR_OK &&
	      !memcmp(pat, back, sizeof(back)), "system_b data intact after removing earlier partitions");

	/* Persist to slot 2 and verify reload from both primary and backup. */
	CHECK(lp_metadata_write(&io, &g, 2, &md) == LP_ERR_OK, "write slot 2 after removals");
	memset(&md, 0, sizeof(md));
	CHECK(lp_metadata_read(&io, &g, 2, &md) == LP_ERR_OK && !md.from_backup, "reload primary");
	p = lp_find_partition(&md, "system_b");
	memset(back, 0, sizeof(back));
	CHECK(p && lp_read_partition(&io, &md, p, 0, back, sizeof(back)) == LP_ERR_OK &&
	      !memcmp(pat, back, sizeof(back)), "reloaded system_b data intact");
	CHECK(layout_is_sane(&md), "reloaded layout sane");

	/* Extreme sizes must be rejected without zeroing partitions (lp_align_up overflow). */
	p = lp_find_partition(&md, "system_b");
	{
		uint64_t before_sz = lp_partition_size(&md, p);
		CHECK(lp_resize_partition(&md, p, (uint64_t)-1) != LP_ERR_OK &&
		      lp_partition_size(&md, p) == before_sz, "UINT64_MAX resize rejected, size unchanged");
	}

	/* 3. Writing metadata slot 0 must never touch slot 1's copies. */
	reset_disk();
	{
		struct lp_geometry gg;

		lp_geometry_read(&io, &gg);
		{
			static unsigned char s1_full[2 * 65536];
			uint64_t b0 = 0x13000, b1 = 0x43000;

			io_rw(b0, s1_full, 65536, 0);
			io_rw(b1, s1_full + 65536, 65536, 0);
			CHECK(lp_metadata_read(&io, &gg, 0, &md) == LP_ERR_OK, "read slot 0");
			p = lp_find_partition(&md, "vendor_a");
			CHECK(p && lp_resize_partition(&md, p, 100ULL * 1024 * 1024) == LP_ERR_OK,
			      "resize slot 0 vendor_a");
			CHECK(lp_metadata_write(&io, &gg, 0, &md) == LP_ERR_OK, "write slot 0");
			{
				unsigned char after[2 * 65536];
				uint32_t cmp_n = 4096; /* headers + tables live well within first 4 KiB */

				io_rw(b0, after, 65536, 0);
				io_rw(b1, after + 65536, 65536, 0);
				CHECK(!memcmp(s1_full, after, cmp_n) &&
				      !memcmp(s1_full + 65536, after + 65536, cmp_n),
				      "slot 1 primary+backup untouched by slot 0 write");
			}
		}
	}
}

static void test_empty_growth(void)
{
	struct lp_geometry g;
	struct lp_metadata md;
	struct lp_partition *p, *empty, *other;
	unsigned char pat[4096] = { 0x57 }, back[4096];

	reset_disk();
	lp_geometry_read(&io, &g);
	CHECK(!lp_metadata_read(&io, &g, 2, &md), "empty growth fixture");
	p = lp_add_partition(&md, "prefix", 0, 0);
	CHECK(p && !lp_resize_partition(&md, p, 4096), "seed prefix");
	empty = lp_add_partition(&md, "empty", 0, 0);
	other = lp_add_partition(&md, "other", 0, 0);
	CHECK(empty && other && !lp_resize_partition(&md, p, 8192), "grow across empty index");
	CHECK(!lp_write_partition(&io, &md, p, 4096, pat, sizeof(pat)), "seed second extent");
	CHECK(!lp_resize_partition(&md, empty, 12288), "grow first empty partition");
	CHECK(lp_partition_size(&md, p) == 8192, "empty growth keeps prefix size");
	/* An externally supplied empty partition can have an arbitrary in-range index. */
	other->first_extent_index = p->first_extent_index + 1;
	CHECK(!lp_resize_partition(&md, other, 4096), "grow second empty partition");
	CHECK(!lp_resize_partition(&md, empty, 0) && !lp_resize_partition(&md, empty, 4096),
	      "shrink to zero and regrow");
	CHECK(!lp_remove_partition(&md, "empty"), "remove middle partition");
	CHECK(!lp_read_partition(&io, &md, p, 4096, back, sizeof(back)) &&
	      !memcmp(back, pat, sizeof(pat)), "second extent data preserved");
	CHECK(!lp_metadata_write(&io, &g, 2, &md) && !lp_metadata_read(&io, &g, 2, &md) &&
	      layout_is_sane(&md), "independent mappings survive reload");
}

static void test_invalid_mappings(void)
{
	struct lp_geometry g;
	struct lp_metadata md;
	uint64_t pri, bak;
	unsigned int i;

	reset_disk();
	lp_geometry_read(&io, &g);
	pri = lp_primary_metadata_offset(&g, 2);
	bak = lp_backup_metadata_offset(&g, 2);
	for (i = 0; i < 7; i++) {
		reset_disk();
		CHECK(!lp_metadata_read(&io, &g, 2, &md), "load fixture %u", i);
		switch (i) {
		case 0: md.extents[0].target_data = md.block_devices[0].first_logical_sector - 1; break;
		case 1: md.extents[0].target_data = (uint64_t)-1; break;
		case 2: md.extents[0].num_sectors = 0; break;
		case 3: md.extents[1].target_data = md.extents[0].target_data; break;
		case 4: md.block_devices[0].first_logical_sector = (bak + g.metadata_max_size) / LP_SECTOR_SIZE - 1; break;
		case 5: md.partitions[1].first_extent_index = md.partitions[0].first_extent_index;
			md.partitions[1].num_extents = 1; break;
		case 6: md.num_block_devices = 0; break;
		}
		/* Serialize bad mappings with valid checksums on the mock disk. */
		CHECK(!lp_metadata_write(&io, &g, 2, &md), "build malformed fixture %u", i);
		CHECK(lp_metadata_read(&io, &g, 2, &md) == LP_ERR_FORMAT, "reject bad copies %u", i);
		memcpy(disk + bak, orig + bak, g.metadata_max_size);
		CHECK(!lp_metadata_read(&io, &g, 2, &md) && md.from_backup, "fallback %u", i);
		CHECK(!lp_metadata_write(&io, &g, 2, &md) && !memcmp(disk + pri, disk + bak, 872),
		      "repair bad primary %u", i);
	}
}

int main(int argc, char **argv)
{
	FILE *f;

	setvbuf(stdout, NULL, _IONBF, 0);
	if (argc != 2) {
		fprintf(stderr, "usage: %s <super_head.bin>\n", argv[0]);
		return 2;
	}
	f = fopen(argv[1], "rb");
	if (!f || fread(orig, 1, DISK_SIZE, f) != DISK_SIZE) {
		fprintf(stderr, "cannot read %s\n", argv[1]);
		return 2;
	}
	fclose(f);
	reset_disk();

	test_sha256();
	test_read_stock();
	test_roundtrip();
	test_resize();
	test_add_remove();
	test_io_through_extents();
	test_recovery();
	test_empty_growth();
	test_invalid_mappings();
	test_v1_0_format();
	test_data_preservation_and_isolation();

	printf("%d checks, %d failures\n", checks, failures);
	return failures ? 1 : 0;
}
