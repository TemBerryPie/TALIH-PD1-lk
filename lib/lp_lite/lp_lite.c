/*
 * lp_lite.c - minimal liblp implementation for LK fastboot.
 *
 * Not reentrant: the working buffers are static, so only one thread may use
 * the metadata API at a time (fastboot is single-threaded per session).
 *
 * Follows AOSP system/core/fs_mgr/liblp semantics for what LK fastboot needs:
 * - Table descriptors are 12 bytes in both v10.0 (128B header) and v10.2
 *   (256B header); header/tables checksums cover header_size and tables_size.
 * - Metadata slots follow fastbootd: "_a" -> slot 0, "_b" -> slot 1, using
 *   primary metadata at 12KiB + max*slot and backup at 12KiB + max*(slots+slot).
 * - ResizePartition aligns size up to geometry.logical_block_size and keeps
 *   existing extents in place (ShrinkTo from tail / GrowPartition appending
 *   free space), so data already in the partition is never silently moved.
 */
#include <string.h>

#include "lp_lite.h"

#define LP_BLOB_MAX (256 + LP_MAX_PARTITIONS * LP_ENTRY_SIZE_PARTITION + \
		     LP_MAX_EXTENTS * LP_ENTRY_SIZE_EXTENT + \
		     LP_MAX_GROUPS * LP_ENTRY_SIZE_GROUP + \
		     LP_MAX_BLOCK_DEVICES * LP_ENTRY_SIZE_BLOCK_DEVICE)

/* One busy interval, as a sector range on block device 0. */
struct lp_interval {
	uint64_t start;
	uint64_t sectors;
};

static uint8_t lp_buf_new[LP_BLOB_MAX] __attribute__((aligned(8)));
static uint8_t lp_buf_old[LP_BLOB_MAX] __attribute__((aligned(8)));
static uint8_t lp_geom[LP_METADATA_GEOMETRY_SIZE] __attribute__((aligned(8)));
static uint8_t lp_scratch[256] __attribute__((aligned(8)));
static uint8_t lp_cmp[1024] __attribute__((aligned(8)));
static struct lp_interval lp_busy[LP_MAX_EXTENTS];
static struct lp_interval lp_plan[LP_MAX_EXTENTS];

const char *lp_strerror(int err)
{
	switch (err) {
	case LP_ERR_OK:
		return "ok";
	case LP_ERR_IO:
		return "i/o error";
	case LP_ERR_FORMAT:
		return "invalid metadata";
	case LP_ERR_CHECKSUM:
		return "metadata checksum mismatch";
	case LP_ERR_NOSPACE:
		return "not enough space in super";
	case LP_ERR_TOOBIG:
		return "metadata too large";
	case LP_ERR_NOTFOUND:
		return "partition does not exist";
	case LP_ERR_EXISTS:
		return "partition already exists";
	case LP_ERR_RANGE:
		return "offset out of range";
	case LP_ERR_GROUP_FULL:
		return "group has no space left";
	case LP_ERR_VERSION:
		return "unsupported metadata version";
	default:
		return "unknown error";
	}
}

/* liblp AlignTo(): smallest value >= v with (value - offset) % align == 0. */
static uint64_t lp_align_up(uint64_t v, uint64_t align, uint64_t offset)
{
	uint64_t r;

	if (align == 0)
		return v;
	if (v < offset)
		v = offset;
	r = v - offset;
	if (r > (uint64_t)-1 - (align - 1))
		return (uint64_t)-1;
	return ((r + align - 1) / align) * align + offset;
}

static int lp_valid_geometry(const struct lp_geometry *g)
{
	if (g->magic != LP_METADATA_GEOMETRY_MAGIC)
		return 0;
	if (g->struct_size < 52 || g->struct_size > LP_METADATA_GEOMETRY_SIZE)
		return 0;
	if (g->logical_block_size < LP_SECTOR_SIZE ||
	    (g->logical_block_size % LP_SECTOR_SIZE))
		return 0;
	if (g->metadata_max_size < 512 || (g->metadata_max_size % LP_SECTOR_SIZE))
		return 0;
	if (g->metadata_slot_count == 0 || g->metadata_slot_count > 16)
		return 0;
	return 1;
}

int lp_geometry_read(struct lp_io *io, struct lp_geometry *g)
{
	uint8_t digest[32];
	uint64_t off;
	int ok = 0;

	for (off = LP_PARTITION_RESERVED_BYTES;
	     off <= LP_PARTITION_RESERVED_BYTES + LP_METADATA_GEOMETRY_SIZE;
	     off += LP_METADATA_GEOMETRY_SIZE) {
		if (io->read(io->ctx, off, lp_geom, LP_METADATA_GEOMETRY_SIZE))
			continue;
		memcpy(g, lp_geom, sizeof(*g));
		if (!lp_valid_geometry(g))
			continue;
		memset(lp_geom + 8, 0, 32);
		lp_sha256(lp_geom, g->struct_size, digest);
		if (!memcmp(digest, g->checksum, 32))
			ok = 1;
		if (ok)
			return LP_ERR_OK;
	}
	return LP_ERR_CHECKSUM;
}

uint32_t lp_slot_for_suffix(const struct lp_geometry *g, const char *suffix)
{
	/* Single-slot metadata always lives in slot 0. */
	if (g->metadata_slot_count <= 1)
		return 0;
	if (suffix && suffix[0] == '_' && suffix[1] == 'b' && suffix[2] == '\0')
		return 1;
	if (suffix && suffix[0] == 'b' && suffix[1] == '\0')
		return 1;
	return 0;
}

/* Old copies must pass the same mapping checks before being used for repair. */
static struct lp_metadata lp_old_md;

static int lp_load_copy(struct lp_io *io, uint64_t off, uint8_t *buf, uint32_t cap,
			const struct lp_geometry *g, uint32_t *len, struct lp_metadata *md)
{
	uint32_t max_slot = g->metadata_max_size;
	uint64_t data_start = LP_METADATA_START + 2ULL * max_slot * g->metadata_slot_count;
	uint8_t used[LP_MAX_EXTENTS] = { 0 };
	struct lp_header hdr;
	struct lp_table_desc desc[4];
	const uint32_t entry_size[4] = {
		LP_ENTRY_SIZE_PARTITION, LP_ENTRY_SIZE_EXTENT,
		LP_ENTRY_SIZE_GROUP, LP_ENTRY_SIZE_BLOCK_DEVICE,
	};
	const uint32_t max_num[4] = {
		LP_MAX_PARTITIONS, LP_MAX_EXTENTS, LP_MAX_GROUPS, LP_MAX_BLOCK_DEVICES,
	};
	uint8_t digest[32];
	uint32_t hsz, tsz, i;

	if (cap < sizeof(hdr) || max_slot < sizeof(hdr))
		return LP_ERR_TOOBIG;
	if (io->read(io->ctx, off, buf, sizeof(hdr)))
		return LP_ERR_IO;
	memcpy(&hdr, buf, sizeof(hdr));
	if (hdr.magic != LP_METADATA_HEADER_MAGIC)
		return LP_ERR_FORMAT;
	if (hdr.major_version != LP_METADATA_MAJOR_VERSION)
		return LP_ERR_VERSION;
	if (hdr.minor_version > LP_METADATA_MINOR_VERSION_MAX)
		return LP_ERR_VERSION;

	hsz = hdr.header_size;
	if (hsz != (hdr.minor_version >= 2 ? 256 : 128))
		return LP_ERR_FORMAT;
	memcpy(lp_scratch, buf, hsz);
	memset(lp_scratch + 12, 0, 32);
	lp_sha256(lp_scratch, hsz, digest);
	if (memcmp(digest, hdr.header_checksum, 32))
		return LP_ERR_CHECKSUM;

	tsz = hdr.tables_size;
	if (tsz > cap - hsz || tsz > max_slot - hsz)
		return LP_ERR_TOOBIG;
	if (io->read(io->ctx, off + hsz, buf + hsz, tsz))
		return LP_ERR_IO;
	lp_sha256(buf + hsz, tsz, digest);
	if (memcmp(digest, hdr.tables_checksum, 32))
		return LP_ERR_CHECKSUM;

	memcpy(desc, &hdr.partitions, sizeof(desc));
	for (i = 0; i < 4; i++) {
		if (desc[i].entry_size != entry_size[i] || desc[i].num_entries > max_num[i])
			return LP_ERR_FORMAT;
		if ((uint64_t)desc[i].offset + (uint64_t)desc[i].num_entries * entry_size[i] > tsz)
			return LP_ERR_FORMAT;
	}
	*len = hsz + tsz;
	if (!md)
		md = &lp_old_md;

	md->minor_version = hdr.minor_version;
	md->header_size = hsz;
	md->flags = hdr.minor_version >= 2 ? hdr.flags : 0;
	md->num_partitions = desc[0].num_entries;
	md->num_extents = desc[1].num_entries;
	md->num_groups = desc[2].num_entries;
	md->num_block_devices = desc[3].num_entries;

	/* Populate block_devices first: extent bounds are checked against them. */
	for (i = 0; i < md->num_block_devices; i++) {
		memcpy(&md->block_devices[i], buf + hsz + desc[3].offset + i * LP_ENTRY_SIZE_BLOCK_DEVICE,
		       sizeof(md->block_devices[i]));
	}
	if (!md->num_block_devices ||
	    md->block_devices[0].first_logical_sector < data_start / LP_SECTOR_SIZE ||
	    md->block_devices[0].first_logical_sector > md->block_devices[0].size / LP_SECTOR_SIZE)
		return LP_ERR_FORMAT;
	for (i = 0; i < md->num_partitions; i++) {
		uint32_t j;
		struct lp_partition *dst = &md->partitions[i];
		const uint8_t *p = buf + hsz + desc[0].offset + i * LP_ENTRY_SIZE_PARTITION;

		memcpy(dst, p, sizeof(*dst));
		if ((uint64_t)dst->first_extent_index + dst->num_extents > md->num_extents)
			return LP_ERR_FORMAT;
		if (dst->group_index >= md->num_groups)
			return LP_ERR_FORMAT;
		for (j = 0; j < dst->num_extents; j++) {
			uint32_t idx = dst->first_extent_index + j;

			if (used[idx])
				return LP_ERR_FORMAT;
			used[idx] = 1;
		}
	}
	for (i = 0; i < md->num_extents; i++) {
		struct lp_extent *dst = &md->extents[i];
		const uint8_t *p = buf + hsz + desc[1].offset + i * LP_ENTRY_SIZE_EXTENT;

		memcpy(dst, p, sizeof(*dst));
		if (dst->target_type != LP_TARGET_TYPE_LINEAR && dst->target_type != LP_TARGET_TYPE_ZERO)
			return LP_ERR_FORMAT;
		if (dst->target_type == LP_TARGET_TYPE_LINEAR) {
			const struct lp_block_device *bd;
			uint64_t bd_sectors;

			if (dst->target_source >= md->num_block_devices)
				return LP_ERR_FORMAT;
			bd = &md->block_devices[dst->target_source];
			bd_sectors = bd->size / LP_SECTOR_SIZE;
			/* Overflow-safe range check plus lower bound: a linear extent must
			 * never point into the reserved/geometry/metadata area at the front
			 * of the block device. */
			if (dst->num_sectors == 0 || dst->num_sectors > bd_sectors ||
			    dst->target_data < bd->first_logical_sector ||
			    dst->target_data > bd_sectors - dst->num_sectors)
				return LP_ERR_FORMAT;
		}
	}
	/* Reject overlapping linear extents: metadata is trusted for mapping writes,
	 * so corrupt tables must not let one partition alias another's storage. */
	for (i = 0; i < md->num_extents; i++) {
		const struct lp_extent *e1 = &md->extents[i];
		uint32_t j;

		if (e1->target_type != LP_TARGET_TYPE_LINEAR)
			continue;
		for (j = i + 1; j < md->num_extents; j++) {
			const struct lp_extent *e2 = &md->extents[j];
			uint64_t e1_end, e2_end;

			if (e2->target_type != LP_TARGET_TYPE_LINEAR ||
			    e1->target_source != e2->target_source)
				continue;
			e1_end = e1->target_data + e1->num_sectors;
			e2_end = e2->target_data + e2->num_sectors;
			if (e1->target_data < e2_end && e2->target_data < e1_end)
				return LP_ERR_FORMAT;
		}
	}
	for (i = 0; i < md->num_groups; i++) {
		memcpy(&md->groups[i], buf + hsz + desc[2].offset + i * LP_ENTRY_SIZE_GROUP,
		       sizeof(md->groups[i]));
	}
	return LP_ERR_OK;
}

static int lp_serialize(const struct lp_metadata *md, uint8_t *buf, uint32_t cap, uint32_t *len)
{
	struct lp_header h;
	uint8_t *tables = buf + md->header_size;
	const uint32_t entry_size[4] = {
		LP_ENTRY_SIZE_PARTITION, LP_ENTRY_SIZE_EXTENT,
		LP_ENTRY_SIZE_GROUP, LP_ENTRY_SIZE_BLOCK_DEVICE,
	};
	struct lp_table_desc *desc[4] = { &h.partitions, &h.extents, &h.groups, &h.block_devices };
	uint32_t np = md->num_partitions, ne = md->num_extents;
	uint32_t ng = md->num_groups, nb = md->num_block_devices;
	uint32_t tsz = np * LP_ENTRY_SIZE_PARTITION + ne * LP_ENTRY_SIZE_EXTENT +
		       ng * LP_ENTRY_SIZE_GROUP + nb * LP_ENTRY_SIZE_BLOCK_DEVICE;
	uint32_t off;

	if (np > LP_MAX_PARTITIONS || ne > LP_MAX_EXTENTS || ng > LP_MAX_GROUPS ||
	    nb > LP_MAX_BLOCK_DEVICES)
		return LP_ERR_TOOBIG;
	if (md->header_size != (md->minor_version >= 2 ? 256 : 128))
		return LP_ERR_FORMAT;
	*len = md->header_size + tsz;
	if (*len > cap)
		return LP_ERR_TOOBIG;

	memset(buf, 0, *len);
	memset(&h, 0, sizeof(h));
	h.magic = LP_METADATA_HEADER_MAGIC;
	h.major_version = LP_METADATA_MAJOR_VERSION;
	h.minor_version = md->minor_version;
	h.header_size = md->header_size;
	h.tables_size = tsz;
	h.flags = md->minor_version >= 2 ? md->flags : 0;

	/* Tables are contiguous and follow the header: partitions, extents, groups, block devices. */
	off = 0;
	desc[0]->num_entries = np;
	desc[0]->offset = off;
	desc[0]->entry_size = entry_size[0];
	off += np * LP_ENTRY_SIZE_PARTITION;
	desc[1]->num_entries = ne;
	desc[1]->offset = off;
	desc[1]->entry_size = entry_size[1];
	off += ne * LP_ENTRY_SIZE_EXTENT;
	desc[2]->num_entries = ng;
	desc[2]->offset = off;
	desc[2]->entry_size = entry_size[2];
	off += ng * LP_ENTRY_SIZE_GROUP;
	desc[3]->num_entries = nb;
	desc[3]->offset = off;
	desc[3]->entry_size = entry_size[3];

	memcpy(tables + desc[0]->offset, md->partitions, np * LP_ENTRY_SIZE_PARTITION);
	memcpy(tables + desc[1]->offset, md->extents, ne * LP_ENTRY_SIZE_EXTENT);
	memcpy(tables + desc[2]->offset, md->groups, ng * LP_ENTRY_SIZE_GROUP);
	memcpy(tables + desc[3]->offset, md->block_devices, nb * LP_ENTRY_SIZE_BLOCK_DEVICE);

	lp_sha256(tables, tsz, h.tables_checksum);
	memcpy(buf, &h, md->header_size);
	memcpy(lp_scratch, buf, md->header_size);
	memset(lp_scratch + 12, 0, 32);
	lp_sha256(lp_scratch, md->header_size, h.header_checksum);
	memcpy(buf + 12, h.header_checksum, 32);
	return LP_ERR_OK;
}

/* Is the metadata copy at off exactly this blob? */
static int lp_copy_equal(struct lp_io *io, uint64_t off, const uint8_t *buf, uint32_t len)
{
	uint32_t done = 0;

	while (done < len) {
		uint32_t n = len - done;

		if (n > sizeof(lp_cmp))
			n = sizeof(lp_cmp);
		if (io->read(io->ctx, off + done, lp_cmp, n))
			return 0;
		if (memcmp(lp_cmp, buf + done, n))
			return 0;
		done += n;
	}
	return 1;
}

int lp_metadata_read(struct lp_io *io, const struct lp_geometry *g, uint32_t slot,
		     struct lp_metadata *md)
{
	uint32_t len;
	int r;

	if (slot >= g->metadata_slot_count)
		return LP_ERR_RANGE;
	memset(md, 0, sizeof(*md));
	md->from_backup = 0;
	r = lp_load_copy(io, lp_primary_metadata_offset(g, slot), lp_buf_new, sizeof(lp_buf_new),
			 g, &len, md);
	if (r != LP_ERR_OK) {
		md->from_backup = 1;
		r = lp_load_copy(io, lp_backup_metadata_offset(g, slot), lp_buf_new,
				 sizeof(lp_buf_new), g, &len, md);
	}
	if (r == LP_ERR_OK)
		md->logical_block_size = g->logical_block_size;
	return r;
}

int lp_metadata_write(struct lp_io *io, const struct lp_geometry *g, uint32_t slot,
		      struct lp_metadata *md)
{
	uint64_t pri, bak;
	uint32_t new_len, old_len;
	int r;

	if (slot >= g->metadata_slot_count)
		return LP_ERR_RANGE;
	r = lp_serialize(md, lp_buf_new, sizeof(lp_buf_new), &new_len);
	if (r)
		return r;
	if (new_len > g->metadata_max_size)
		return LP_ERR_TOOBIG;

	pri = lp_primary_metadata_offset(g, slot);
	bak = lp_backup_metadata_offset(g, slot);

	/*
	 * Sync the existing copies before writing anything new, so that a
	 * power cut can never take out both. If neither copy is valid we
	 * just overwrite: there is nothing left to protect.
	 */
	if (lp_load_copy(io, pri, lp_buf_old, sizeof(lp_buf_old), g,
			 &old_len, NULL) == LP_ERR_OK) {
		if (!lp_copy_equal(io, bak, lp_buf_old, old_len)) {
			if (io->write(io->ctx, bak, lp_buf_old, old_len))
				return LP_ERR_IO;
		}
	} else if (lp_load_copy(io, bak, lp_buf_old, sizeof(lp_buf_old), g,
				&old_len, NULL) == LP_ERR_OK) {
		if (io->write(io->ctx, pri, lp_buf_old, old_len))
			return LP_ERR_IO;
	}

	if (io->write(io->ctx, pri, lp_buf_new, new_len))
		return LP_ERR_IO;
	if (io->write(io->ctx, bak, lp_buf_new, new_len))
		return LP_ERR_IO;
	return LP_ERR_OK;
}

struct lp_partition *lp_find_partition(struct lp_metadata *md, const char *name)
{
	uint32_t i;

	if (!name)
		return NULL;
	{
		size_t ql = strlen(name);

		for (i = 0; i < md->num_partitions; i++) {
			const char *pn = md->partitions[i].name;

			if (ql <= LP_NAME_LEN && !memcmp(pn, name, ql) &&
			    (ql == LP_NAME_LEN || pn[ql] == '\0'))
				return &md->partitions[i];
		}
	}
	return NULL;
}

struct lp_group *lp_find_group(struct lp_metadata *md, const char *name)
{
	uint32_t i;

	if (!name)
		return NULL;
	{
		size_t ql = strlen(name);

		for (i = 0; i < md->num_groups; i++) {
			const char *gn = md->groups[i].name;

			if (ql <= LP_NAME_LEN && !memcmp(gn, name, ql) &&
			    (ql == LP_NAME_LEN || gn[ql] == '\0'))
				return &md->groups[i];
		}
	}
	return NULL;
}

uint64_t lp_partition_size(const struct lp_metadata *md, const struct lp_partition *p)
{
	uint64_t sectors = 0;
	uint32_t i;

	if (p->first_extent_index + p->num_extents > md->num_extents)
		return 0;
	for (i = 0; i < p->num_extents; i++)
		sectors += md->extents[p->first_extent_index + i].num_sectors;
	return sectors * LP_SECTOR_SIZE;
}

uint64_t lp_group_size(const struct lp_metadata *md, const struct lp_group *group)
{
	uint64_t total = 0;
	uint32_t idx = (uint32_t)(group - md->groups);
	uint32_t i;

	for (i = 0; i < md->num_partitions; i++) {
		if (md->partitions[i].group_index == idx)
			total += lp_partition_size(md, &md->partitions[i]);
	}
	return total;
}

/* Busy sector ranges on block device bd, except those of partition skip. */
static uint32_t lp_collect_busy(const struct lp_metadata *md, uint32_t bd, const struct lp_partition *skip)
{
	uint32_t n = 0, i;

	for (i = 0; i < md->num_extents; i++) {
		const struct lp_extent *e = &md->extents[i];

		if (skip && i >= skip->first_extent_index && i < skip->first_extent_index + skip->num_extents)
			continue;
		if (e->target_type != LP_TARGET_TYPE_LINEAR || e->target_source != bd)
			continue;
		if (e->num_sectors == 0)
			continue;
		lp_busy[n].start = e->target_data;
		lp_busy[n].sectors = e->num_sectors;
		n++;
	}
	/* Insertion sort by start; n is small and resize is rare. */
	for (i = 1; i < n; i++) {
		struct lp_interval key = lp_busy[i];
		uint32_t j = i;

		while (j > 0 && lp_busy[j - 1].start > key.start) {
			lp_busy[j] = lp_busy[j - 1];
			j--;
		}
		lp_busy[j] = key;
	}
	return n;
}

/*
 * Shrink keeping prefix extents: reduces/removes trailing extents of `p` and
 * closes the gap in the extent table, fixing other partitions' indices.
 */
static int lp_shrink_extents(struct lp_metadata *md, uint32_t p_idx, uint64_t want_sectors)
{
	struct lp_partition *p = &md->partitions[p_idx];
	uint32_t kept = 0, i;
	uint64_t acc = 0;
	uint32_t first = p->first_extent_index;
	uint32_t old_count = p->num_extents;
	uint32_t rem_start, rem_count;

	if (old_count && (uint64_t)first + old_count > md->num_extents)
		return LP_ERR_FORMAT;

	for (i = 0; i < old_count; i++) {
		uint64_t n = md->extents[first + i].num_sectors;

		if (acc >= want_sectors)
			break;
		if (n > want_sectors - acc) {
			md->extents[first + i].num_sectors = want_sectors - acc;
			acc = want_sectors;
			kept = i + 1;
			break;
		}
		acc += n;
		kept = i + 1;
	}
	if (want_sectors == 0)
		kept = 0;

	rem_start = first + kept;
	rem_count = old_count - kept;
	if (rem_count) {
		memmove(&md->extents[rem_start], &md->extents[rem_start + rem_count],
			(md->num_extents - rem_start - rem_count) * sizeof(md->extents[0]));
		md->num_extents -= rem_count;
	}
	for (i = 0; i < md->num_partitions; i++) {
		struct lp_partition *q = &md->partitions[i];

		if (i == p_idx)
			continue;
		if (q->first_extent_index >= rem_start + rem_count)
			q->first_extent_index -= rem_count;
		else if (q->first_extent_index > rem_start)
			q->first_extent_index = rem_start;
	}
	p->num_extents = kept;
	if (p->first_extent_index > md->num_extents)
		p->first_extent_index = md->num_extents;
	return LP_ERR_OK;
}

/*
 * Grow keeping all existing extents of `p` in place: allocates free space for
 * the delta and inserts the new extents right behind `p`'s existing extent
 * entries so `p`'s extents stay contiguous in md->extents.
 */
static int lp_grow_extents(struct lp_metadata *md, uint32_t p_idx, uint64_t delta_sectors)
{
	struct lp_partition *p = &md->partitions[p_idx];
	const struct lp_block_device *bd = &md->block_devices[0];
	uint64_t end_sec = bd->size / LP_SECTOR_SIZE;
	uint64_t cursor = bd->first_logical_sector;
	uint64_t need = delta_sectors;
	uint32_t busy, planned = 0, i;
	uint32_t ins, p_num_old = p->num_extents;
	uint64_t align_bytes = bd->alignment ? bd->alignment : LP_SECTOR_SIZE;

	if (align_bytes < LP_SECTOR_SIZE)
		align_bytes = LP_SECTOR_SIZE;
	/* Existing extents of p stay in place, so they count as occupied too. */
	busy = lp_collect_busy(md, 0, NULL);

	for (i = 0; i <= busy && need; i++) {
		uint64_t gap_end = i < busy ? lp_busy[i].start : end_sec;
		uint64_t start_sec;
		uint64_t n;

		if (gap_end <= cursor)
			goto advance_cursor;
		start_sec = lp_align_up(cursor * LP_SECTOR_SIZE, align_bytes, 0) / LP_SECTOR_SIZE;
		if (start_sec < gap_end) {
			n = need < (gap_end - start_sec) ? need : (gap_end - start_sec);
			if (planned >= LP_MAX_EXTENTS ||
			    md->num_extents - p_num_old + planned >= LP_MAX_EXTENTS)
				return LP_ERR_TOOBIG;
			lp_plan[planned].start = start_sec;
			lp_plan[planned].sectors = n;
			planned++;
			need -= n;
		}

advance_cursor:
		if (i < busy) {
			uint64_t tail = lp_busy[i].start + lp_busy[i].sectors;

			if (tail > cursor)
				cursor = tail;
		}
	}
	if (need)
		return LP_ERR_NOSPACE;
	if (!planned)
		return LP_ERR_OK;
	if (md->num_extents + planned > LP_MAX_EXTENTS)
		return LP_ERR_TOOBIG;

	/* An empty partition's saved index may be inside another extent list. */
	if (!p->num_extents)
		p->first_extent_index = md->num_extents;
	ins = p->first_extent_index + p->num_extents;
	if ((uint64_t)ins > md->num_extents)
		return LP_ERR_FORMAT;
	memmove(&md->extents[ins + planned], &md->extents[ins],
		(md->num_extents - ins) * sizeof(md->extents[0]));
	for (i = 0; i < planned; i++) {
		struct lp_extent *e = &md->extents[ins + i];

		e->num_sectors = lp_plan[i].sectors;
		e->target_type = LP_TARGET_TYPE_LINEAR;
		e->target_data = lp_plan[i].start;
		e->target_source = 0;
	}
	md->num_extents += planned;
	for (i = 0; i < md->num_partitions; i++) {
		struct lp_partition *q = &md->partitions[i];

		if (i == p_idx)
			continue;
		if (q->first_extent_index >= ins)
			q->first_extent_index += planned;
	}
	p->num_extents += planned;
	return LP_ERR_OK;
}

int lp_resize_partition(struct lp_metadata *md, struct lp_partition *p, uint64_t size)
{
	uint64_t old_size, want, lbs;
	uint32_t p_idx;

	if (md->num_block_devices == 0 || !p)
		return LP_ERR_FORMAT;
	if (p < md->partitions || p >= md->partitions + md->num_partitions)
		return LP_ERR_RANGE;
	p_idx = (uint32_t)(p - md->partitions);

	lbs = md->logical_block_size ? md->logical_block_size : 4096;
	if (lbs < LP_SECTOR_SIZE || (lbs % LP_SECTOR_SIZE))
		return LP_ERR_FORMAT;

	want = size ? lp_align_up(size, lbs, 0) : 0;
	if (want == (uint64_t)-1 || want % LP_SECTOR_SIZE)
		return LP_ERR_RANGE;
	old_size = lp_partition_size(md, p);

	/* liblp: unchanged size is a no-op (preserves extent layout). */
	if (want == old_size)
		return LP_ERR_OK;

	if (want > old_size) {
		struct lp_group *group = p->group_index < md->num_groups ? &md->groups[p->group_index] : NULL;
		uint64_t space_needed = want - old_size;

		if (group && group->maximum_size) {
			uint64_t used = lp_group_size(md, group);

			if (used >= group->maximum_size ||
			    group->maximum_size - used < space_needed)
				return LP_ERR_GROUP_FULL;
		}
	}

	if (want < old_size)
		return lp_shrink_extents(md, p_idx, want / LP_SECTOR_SIZE);
	return lp_grow_extents(md, p_idx, (want - old_size) / LP_SECTOR_SIZE);
}

struct lp_partition *lp_add_partition(struct lp_metadata *md, const char *name,
				      uint32_t group_index, uint32_t attributes)
{
	struct lp_partition *p;
	size_t len;

	if (!name || !name[0])
		return NULL;
	len = strlen(name);
	if (len >= LP_NAME_LEN)
		return NULL;
	if (lp_find_partition(md, name))
		return NULL;
	if (md->num_partitions >= LP_MAX_PARTITIONS || group_index >= md->num_groups)
		return NULL;
	p = &md->partitions[md->num_partitions++];
	memset(p, 0, sizeof(*p));
	memcpy(p->name, name, len);
	p->attributes = attributes;
	p->group_index = group_index;
	p->first_extent_index = md->num_extents;
	return p;
}

int lp_remove_partition(struct lp_metadata *md, const char *name)
{
	struct lp_partition *p = lp_find_partition(md, name);
	uint32_t first, count, end, idx;

	if (!p)
		return LP_ERR_NOTFOUND;
	idx = (uint32_t)(p - md->partitions);
	first = p->first_extent_index;
	count = p->num_extents;
	if ((uint64_t)first + count > md->num_extents)
		return LP_ERR_FORMAT;
	end = first + count;
	if (count) {
		memmove(&md->extents[first], &md->extents[end],
			(md->num_extents - end) * sizeof(md->extents[0]));
		md->num_extents -= count;
	}
	memmove(&md->partitions[idx], &md->partitions[idx + 1],
		(md->num_partitions - idx - 1) * sizeof(md->partitions[0]));
	md->num_partitions--;
	for (idx = 0; idx < md->num_partitions; idx++) {
		struct lp_partition *q = &md->partitions[idx];

		if (q->first_extent_index >= end)
			q->first_extent_index -= count;
		else if (q->first_extent_index > first)
			q->first_extent_index = first;
	}
	return LP_ERR_OK;
}

int lp_map_extent(const struct lp_metadata *md, const struct lp_partition *p, uint64_t offset,
		  uint64_t *super_offset, uint64_t *length)
{
	uint64_t cur = 0;
	uint32_t i;

	if (!md || !p || !super_offset || !length)
		return LP_ERR_RANGE;
	if (offset >= lp_partition_size(md, p) || p->num_extents == 0)
		return LP_ERR_RANGE;
	if (p->first_extent_index + p->num_extents > md->num_extents)
		return LP_ERR_FORMAT;
	for (i = 0; i < p->num_extents; i++) {
		const struct lp_extent *e = &md->extents[p->first_extent_index + i];
		uint64_t len = e->num_sectors * LP_SECTOR_SIZE;

		if (len == 0)
			continue;
		if (offset < cur + len) {
			*length = len - (offset - cur);
			if (e->target_type == LP_TARGET_TYPE_ZERO) {
				*super_offset = 0;
				return 1;
			}
			*super_offset = e->target_data * LP_SECTOR_SIZE + (offset - cur);
			return 0;
		}
		cur += len;
	}
	return LP_ERR_RANGE;
}

int lp_read_partition(struct lp_io *io, const struct lp_metadata *md, const struct lp_partition *p,
		      uint64_t offset, void *buf, uint64_t len)
{
	uint8_t *dst = buf;

	while (len) {
		uint64_t super_offset, n;
		int r = lp_map_extent(md, p, offset, &super_offset, &n);

		if (r < 0)
			return r;
		if (n > len)
			n = len;
		if (r == 1)
			memset(dst, 0, n);
		else if (io->read(io->ctx, super_offset, dst, n))
			return LP_ERR_IO;
		dst += n;
		offset += n;
		len -= n;
	}
	return LP_ERR_OK;
}

int lp_write_partition(struct lp_io *io, const struct lp_metadata *md, const struct lp_partition *p,
		       uint64_t offset, const void *buf, uint64_t len)
{
	const uint8_t *src = buf;

	while (len) {
		uint64_t super_offset, n;
		int r = lp_map_extent(md, p, offset, &super_offset, &n);

		if (r < 0)
			return r;
		if (n > len)
			n = len;
		/* ZERO extents are shared: there is nothing to write into. */
		if (r == 0 && io->write(io->ctx, super_offset, src, n))
			return LP_ERR_IO;
		src += n;
		offset += n;
		len -= n;
	}
	return LP_ERR_OK;
}
