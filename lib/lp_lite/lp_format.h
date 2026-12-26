/*
 * lp_format.h - Android dynamic partitions (liblp) on-disk format.
 *
 * Definitions follow AOSP system/core/fs_mgr/liblp/include/liblp/metadata_format.h
 * (Apache-2.0). Only the fields this LK needs are declared; every struct is
 * packed so the offsets can be used directly against bytes read from super.
 */
#ifndef __LP_FORMAT_H
#define __LP_FORMAT_H

#include <stdint.h>

#define LP_METADATA_GEOMETRY_MAGIC   0x616c4467
#define LP_METADATA_HEADER_MAGIC     0x414c5030
#define LP_METADATA_MAJOR_VERSION    10
#define LP_METADATA_MINOR_VERSION_MAX 2

#define LP_SECTOR_SIZE               512
#define LP_PARTITION_RESERVED_BYTES  4096
#define LP_METADATA_GEOMETRY_SIZE    4096

#define LP_PARTITION_ATTR_READONLY      (1U << 0)
#define LP_PARTITION_ATTR_SLOT_SUFFIXED (1U << 1)
#define LP_PARTITION_ATTR_UPDATED       (1U << 2)
#define LP_PARTITION_ATTR_DISABLED      (1U << 3)

#define LP_TARGET_TYPE_LINEAR 0
#define LP_TARGET_TYPE_ZERO   1

/*
 * Entry sizes are the packed struct sizes below. v1.0 headers carry them
 * implicitly; v1.2 headers repeat them in the table descriptors. (Verified
 * against a real super: 6*52 + 18*24 + 3*48 + 1*64 = 952 = tables_size.)
 */
#define LP_ENTRY_SIZE_PARTITION    52
#define LP_ENTRY_SIZE_EXTENT       24
#define LP_ENTRY_SIZE_GROUP        48
#define LP_ENTRY_SIZE_BLOCK_DEVICE 64

#define LP_NAME_LEN 36

struct lp_geometry {
	uint32_t magic;
	uint32_t struct_size;
	uint8_t checksum[32];
	uint32_t metadata_max_size;
	uint32_t metadata_slot_count;
	uint32_t logical_block_size;
} __attribute__((packed));

struct lp_table_desc {
	uint32_t offset;
	uint32_t num_entries;
	uint32_t entry_size; /* only present in v1.2 (expanded) headers */
} __attribute__((packed));

/*
 * The header is 128 bytes through v1.1 and 256 bytes from v1.2 (which added
 * flags + reserved). Descriptors were always 12 bytes, with entry_size.
 */
struct lp_header {
	uint32_t magic;
	uint16_t major_version;
	uint16_t minor_version;
	uint32_t header_size;
	uint8_t header_checksum[32];
	uint32_t tables_size;
	uint8_t tables_checksum[32];
	struct lp_table_desc partitions;
	struct lp_table_desc extents;
	struct lp_table_desc groups;
	struct lp_table_desc block_devices;
	/* v1.2 only */
	uint32_t flags;
	uint8_t reserved[124];
} __attribute__((packed));

struct lp_partition_entry {
	char name[LP_NAME_LEN];
	uint32_t attributes;
	uint32_t first_extent_index;
	uint32_t num_extents;
	uint32_t group_index;
} __attribute__((packed));

struct lp_extent_entry {
	uint64_t num_sectors;
	uint32_t target_type;
	uint64_t target_data;
	uint32_t target_source;
} __attribute__((packed));

struct lp_group_entry {
	char name[LP_NAME_LEN];
	uint32_t flags;
	uint64_t maximum_size;
} __attribute__((packed));

struct lp_block_device_entry {
	uint64_t first_logical_sector;
	uint32_t alignment;
	uint32_t alignment_offset;
	uint64_t size;
	char partition_name[LP_NAME_LEN];
	uint32_t flags;
} __attribute__((packed));

/*
 * On-disk layout of a super partition:
 *
 *   0        4 KiB   reserved (zero)
 *   4 KiB    4 KiB   geometry (primary)
 *   8 KiB    4 KiB   geometry (backup)
 *   12 KiB   ...     metadata slot 0..N-1 (primary copies), metadata_max_size each
 *   ...      ...     metadata slot 0..N-1 (backup copies)
 *   ...              logical partitions
 */
#define LP_METADATA_START (LP_PARTITION_RESERVED_BYTES + 2 * LP_METADATA_GEOMETRY_SIZE)

static inline uint64_t lp_primary_metadata_offset(const struct lp_geometry *g, uint32_t slot)
{
	return LP_METADATA_START + (uint64_t)g->metadata_max_size * slot;
}

static inline uint64_t lp_backup_metadata_offset(const struct lp_geometry *g, uint32_t slot)
{
	return LP_METADATA_START +
	       (uint64_t)g->metadata_max_size * (g->metadata_slot_count + slot);
}

#endif /* __LP_FORMAT_H */
