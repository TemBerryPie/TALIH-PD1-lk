/*
 * lp_lite.h - minimal Android dynamic partition (liblp) support for LK fastboot.
 *
 * Covers what fastbootd does with logical partitions: read/validate the super
 * metadata, flash through extents, resize/create/delete partitions, and write
 * the metadata back with the same primary/backup ordering as liblp.
 */
#ifndef __LP_LITE_H
#define __LP_LITE_H

#include "lp_format.h"

/* Static capacities; the tables live in BSS so they cost no image size. */
#define LP_MAX_PARTITIONS     64
#define LP_MAX_EXTENTS        256
#define LP_MAX_GROUPS         16
#define LP_MAX_BLOCK_DEVICES  4

#define LP_ERR_OK         0
#define LP_ERR_IO        (-1)
#define LP_ERR_FORMAT    (-2)
#define LP_ERR_CHECKSUM  (-3)
#define LP_ERR_NOSPACE   (-4)
#define LP_ERR_TOOBIG    (-5)
#define LP_ERR_NOTFOUND  (-6)
#define LP_ERR_EXISTS    (-7)
#define LP_ERR_RANGE     (-8)
#define LP_ERR_GROUP_FULL (-9)
#define LP_ERR_VERSION   (-10)

struct lp_io {
	void *ctx;
	int (*read)(void *ctx, uint64_t offset, void *buf, uint64_t len);
	int (*write)(void *ctx, uint64_t offset, const void *buf, uint64_t len);
};

/*
 * The in-memory tables are byte-identical to the on-disk entries, so copies
 * are plain memcpy. The asserts keep the struct layout from silently drifting.
 */
struct lp_partition {
	char name[LP_NAME_LEN];
	uint32_t attributes;
	uint32_t first_extent_index;
	uint32_t num_extents;
	uint32_t group_index;
} __attribute__((packed));

struct lp_extent {
	uint64_t num_sectors;
	uint32_t target_type;
	uint64_t target_data;
	uint32_t target_source;
} __attribute__((packed));

struct lp_group {
	char name[LP_NAME_LEN];
	uint32_t flags;
	uint64_t maximum_size;
} __attribute__((packed));

struct lp_block_device {
	uint64_t first_logical_sector;
	uint32_t alignment;
	uint32_t alignment_offset;
	uint64_t size;
	char partition_name[LP_NAME_LEN];
	uint32_t flags;
} __attribute__((packed));

typedef char lp_size_check_partition[(sizeof(struct lp_partition) == LP_ENTRY_SIZE_PARTITION) ? 1 : -1];
typedef char lp_size_check_extent[(sizeof(struct lp_extent) == LP_ENTRY_SIZE_EXTENT) ? 1 : -1];
typedef char lp_size_check_group[(sizeof(struct lp_group) == LP_ENTRY_SIZE_GROUP) ? 1 : -1];
typedef char lp_size_check_block_device[(sizeof(struct lp_block_device) == LP_ENTRY_SIZE_BLOCK_DEVICE) ? 1 : -1];

struct lp_metadata {
	uint16_t minor_version;
	uint32_t header_size;
	uint32_t flags;
	struct lp_partition partitions[LP_MAX_PARTITIONS];
	struct lp_extent extents[LP_MAX_EXTENTS];
	struct lp_group groups[LP_MAX_GROUPS];
	struct lp_block_device block_devices[LP_MAX_BLOCK_DEVICES];
	uint32_t num_partitions;
	uint32_t num_extents;
	uint32_t num_groups;
	uint32_t num_block_devices;
	int from_backup; /* the primary copy was unusable, this came from the backup */
	uint32_t logical_block_size; /* geometry.logical_block_size at load (0 -> 4 KiB fallback) */
};

/*
 * SHA-256 must be provided by the platform (one-shot over data).
 */
void lp_sha256(const uint8_t *data, uint32_t len, uint8_t out[32]);

const char *lp_strerror(int err);

/* Reads and validates the geometry, falling back to the backup copy. */
int lp_geometry_read(struct lp_io *io, struct lp_geometry *g);

/* Reads slot into md (backup copy used if the primary does not validate). */
int lp_metadata_read(struct lp_io *io, const struct lp_geometry *g, uint32_t slot,
		     struct lp_metadata *md);

/*
 * Serialises md and writes it to the primary and backup copies of slot. If the
 * two existing copies disagree, the good one is copied over the bad one first,
 * so a failure part-way always leaves one intact copy (liblp order).
 */
int lp_metadata_write(struct lp_io *io, const struct lp_geometry *g, uint32_t slot,
		      struct lp_metadata *md);

/* Metadata slot for a boot slot suffix, matching AOSP fastbootd
 * (SlotNumberForSlotSuffix: "_a"/"a" -> 0, "_b"/"b" -> 1, clamped to slot 0 if
 * only one metadata slot exists). */
uint32_t lp_slot_for_suffix(const struct lp_geometry *g, const char *suffix);

struct lp_partition *lp_find_partition(struct lp_metadata *md, const char *name);
struct lp_group *lp_find_group(struct lp_metadata *md, const char *name);
uint64_t lp_partition_size(const struct lp_metadata *md, const struct lp_partition *p);
uint64_t lp_group_size(const struct lp_metadata *md, const struct lp_group *group);

/*
 * Sets the partition size (rounded up to logical_block_size, like liblp
 * ResizePartition). Existing extents keep their physical locations: shrinking
 * trims from the tail (ShrinkTo) and growing appends newly allocated free
 * extents (never moves existing data). A no-op when the aligned size is
 * unchanged. The caller must lp_metadata_write() to persist.
 */
int lp_resize_partition(struct lp_metadata *md, struct lp_partition *p, uint64_t size);

/* Adds a zero-length partition to group_index (must be < num_groups). */
struct lp_partition *lp_add_partition(struct lp_metadata *md, const char *name,
				      uint32_t group_index, uint32_t attributes);
int lp_remove_partition(struct lp_metadata *md, const char *name);

/*
 * Maps a byte offset inside a logical partition to the super partition.
 * Returns LP_ERR_RANGE past the end. *length is clamped to the extent, and for
 * a ZERO extent *super_offset is 0 and the caller must write zeros.
 */
int lp_map_extent(const struct lp_metadata *md, const struct lp_partition *p, uint64_t offset,
		  uint64_t *super_offset, uint64_t *length);

/* Reads/writes a byte range of a logical partition through its extents. */
int lp_read_partition(struct lp_io *io, const struct lp_metadata *md,
		      const struct lp_partition *p, uint64_t offset, void *buf, uint64_t len);
int lp_write_partition(struct lp_io *io, const struct lp_metadata *md,
		       const struct lp_partition *p, uint64_t offset, const void *buf,
		       uint64_t len);

#endif /* __LP_LITE_H */
