/* Read-only, pre-USB discovery of TALIH boot images in the current LP table. */
#include "talih_entries.h"

#include <string.h>
#include <sys/types.h>
#include <bootimg.h>
#include <part_interface.h>
#include <platform/partition.h>
#include <storage_api.h>
#include <lp_lite.h>
#include "talih_boot_image.h"

#define ENTRY_BYTES TALIH_BOOT_CAPACITY
#define READ_CHUNK (1024U * 1024)
#define LP_VIRTUAL_AB_DEVICE 1U

static const char names[TALIH_ENTRY_COUNT][LP_NAME_LEN] = {
	"lkboot_1", "lkboot_2", "lkboot_3", "lkboot_4"
};
static const char super_name[LP_NAME_LEN] = "super";
static const char default_name[LP_NAME_LEN] = "default";

/* Off the early menu stack. Neither table nor header is cached across calls. */
static struct lp_metadata md;
static struct bootimg_hdr scan_header;

struct entry_source {
	struct lp_io io;
	uint64_t base, size;
	uint32_t region;
};

const char *talih_entry_name(unsigned index)
{
	return index < TALIH_ENTRY_COUNT ? names[index] : NULL;
}

static int super_read(void *ctx, uint64_t offset, void *buf, uint64_t len)
{
	const struct entry_source *src = ctx;
	uint8_t *dst = buf;

	if (offset > src->size || len > src->size - offset)
		return -1;
	while (len) {
		uint32_t n = len > READ_CHUNK ? READ_CHUNK : (uint32_t)len;

		if (storage_read(src->region, src->base + offset, dst, n) != (ssize_t)n)
			return -1;
		dst += n;
		offset += n;
		len -= n;
	}
	return 0;
}

static int open_slot(struct entry_source *src, char slot)
{
	struct lp_geometry g;
	const struct lp_block_device *bd;
	int i, index = -1;

	if (slot != 'a' && slot != 'b')
		return -1;
	/* GPT lookup by name may auto-repair slot data. Enumerate literally. */
	for (i = 0; i < PART_MAX_COUNT; ++i) {
		char *name = NULL;

		if (partition_get_name(i, &name) || !name || strcmp(name, super_name))
			continue;
		if (index >= 0)
			return -1;
		index = i;
	}
	if (index < 0)
		return -1;
	src->base = partition_get_offset(index);
	src->size = partition_get_size(index);
	src->region = partition_get_region(index);
	if (src->region == (uint32_t)-1 || !src->size || src->size == (uint64_t)-1 ||
	    src->base > (uint64_t)-1 - src->size)
		return -1;
	src->io.ctx = src;
	src->io.read = super_read;
	src->io.write = NULL;
	/* No suffix helper: it would silently clamp b to 0 on a one-slot disk.
	 * lp_metadata_read checks bounds, ownership and physical overlap of all
	 * LINEAR extents and only tries the backup of this same metadata slot. */
	if (lp_geometry_read(&src->io, &g) ||
	    LP_METADATA_START + 2ULL * g.metadata_max_size * g.metadata_slot_count > src->size ||
	    lp_metadata_read(&src->io, &g, slot == 'b' ? 1 : 0, &md))
		return -1;
	bd = &md.block_devices[0];
	if (md.num_block_devices != 1 || bd->flags || !bd->size || bd->size > src->size ||
	    memcmp(bd->partition_name, super_name, LP_NAME_LEN) || (md.flags & ~LP_VIRTUAL_AB_DEVICE))
		return -1;
	return 0;
}

static int valid_mapping(const struct lp_partition *p, const char *name)
{
	const struct lp_group *group = &md.groups[p->group_index];
	size_t n = strlen(name);
	uint32_t i;

	if (memcmp(p->name, name, LP_NAME_LEN) || (p->attributes & ~LP_PARTITION_ATTR_READONLY) ||
	    group->flags || memcmp(group->name, default_name, LP_NAME_LEN))
		return 0;
	for (i = 0; i < md.num_groups; ++i)
		if (i != p->group_index && !strncmp(md.groups[i].name, default_name, LP_NAME_LEN))
			return 0;
	/* VAB capability and unrelated system COWs are normal on this board.
	 * A duplicate or the entry's own snapshot makes a raw read ambiguous. */
	for (i = 0; i < md.num_partitions; ++i) {
		const struct lp_partition *q = &md.partitions[i];

		if (q == p || memcmp(q->name, name, n))
			continue;
		if (!q->name[n] || !strncmp(q->name + n, "-cow", sizeof("-cow")) ||
		    !strncmp(q->name + n, "-cow-img", sizeof("-cow-img")))
			return 0;
	}
	for (i = 0; i < p->num_extents; ++i) {
		const struct lp_extent *e = &md.extents[p->first_extent_index + i];

		if (e->target_type != LP_TARGET_TYPE_LINEAR || e->target_source != 0)
			return 0;
	}
	return lp_partition_size(&md, p) == ENTRY_BYTES;
}

/* 扫描与完整读取使用同一板级布局检查；交接前还要校验实际载荷。 */

static enum talih_entry_state read_entry(struct entry_source *src, unsigned index, void *buffer)
{
	const char *name = names[index];
	const struct lp_partition *p = lp_find_partition(&md, name);
	void *head = buffer ? buffer : &scan_header;
	uint32_t prefix = buffer ? 4096 : sizeof(scan_header);

	if (!p)
		return TALIH_ENTRY_MISSING;
	if (!valid_mapping(p, name))
		return TALIH_ENTRY_INVALID;
	if (lp_read_partition(&src->io, &md, p, 0, head, prefix))
		return TALIH_ENTRY_UNAVAILABLE;
	if (talih_check_header(head, ENTRY_BYTES, NULL))
		return TALIH_ENTRY_INVALID;
	if (buffer && lp_read_partition(&src->io, &md, p, prefix, (uint8_t *)buffer + prefix,
					ENTRY_BYTES - prefix))
		return TALIH_ENTRY_UNAVAILABLE;
	return TALIH_ENTRY_READY;
}

void talih_entries_scan(char slot, enum talih_entry_state states[TALIH_ENTRY_COUNT])
{
	struct entry_source src;
	unsigned i;
	int unavailable;

	if (!states)
		return;
	unavailable = open_slot(&src, slot);
	for (i = 0; i < TALIH_ENTRY_COUNT; ++i)
		states[i] = unavailable ? TALIH_ENTRY_UNAVAILABLE : read_entry(&src, i, NULL);
}

int talih_entry_read(char slot, unsigned index, void *buffer, uint32_t capacity)
{
	struct entry_source src;

	if (index >= TALIH_ENTRY_COUNT || !buffer || capacity < ENTRY_BYTES || open_slot(&src, slot))
		return -1;
	if (read_entry(&src, index, buffer) != TALIH_ENTRY_READY)
		return -1;
	return ENTRY_BYTES;
}
