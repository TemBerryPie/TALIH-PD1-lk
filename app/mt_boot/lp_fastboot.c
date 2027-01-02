/*
 * lp_fastboot.c - TALIH-PD1 fastboot support for dynamic (logical) partitions
 * inside super and standard `fetch` partition readback, built on lib/lp_lite.
 *
 * Metadata layout on TALIH-PD1 super (geometry metadata_slot_count = 3):
 *   metadata slot 0 holds the _a table (literal names system_a/vendor_a/...),
 *   metadata slot 1 holds the _b table (system_b/...),
 *   metadata slot 2 is the factory template (never written here).
 * Unlike userspace fastbootd (UpdateAllPartitionMetadata writes one table to
 * every boot slot), each edit is written back ONLY to the metadata slot it
 * came from (primary + backup copies), so slot 0 names are never copied into
 * slot 1 and vice versa.
 */
#ifdef TALIH_PD1

#include <debug.h>
#include <printf.h>
#include <string.h>
#include <stdint.h>
#include <sys/types.h>

#include <part_interface.h>
#include <storage_api.h>
#include <dev/udc.h>
#ifdef MTK_AB_OTA_UPDATER
#include <bootctrl.h>
#endif

#include "fastboot.h"
#include "sparse_format.h"
#include "lp_fastboot.h"
#include "fastboot_ui.h"
#include <lp_lite.h>

/* Advertised max chunk per `fetch:` request. expdb (20 MiB) fits in one shot. */
#define LP_MAX_FETCH_SIZE        0x2000000ULL /* 32 MiB */
#define LP_IO_CHUNK_MAX          0x100000U   /* 1 MiB per storage_read/write */
#define LP_BUF_SIZE              65536U      /* 64 KiB bounce/fill buffer */
#define LP_USB_WRITE_CHUNK       16384U      /* match MAX_USBFS_BULK_SIZE (USB3 QMU < 63KB) */
/* AOSP RunAndReadBuffer writes to disk between 1 MiB reads. Give the
 * host extra time there, not on every in-flight 16 KiB transfer. */
#define LP_HOST_READ_SIZE        0x100000U
#define LP_FETCH_USB_TIMEOUT_MS  12UL
#define LP_FETCH_DISK_WAIT_MS    1500UL
#define LP_INFO_STEP             0x08000000ULL /* progress INFO every 128 MiB */

static struct lp_io s_lp_io;
static struct lp_geometry s_geom;
static struct lp_metadata s_md;
static int s_geom_valid;
static int s_md_valid;
static uint32_t s_md_slot;

static int s_super_ready;
static uint32_t s_super_region;      /* UFS region / part_id (LUN) of GPT super */
static uint64_t s_super_lun_offset;  /* GPT byte offset of super inside that LUN */
static uint64_t s_super_size;        /* byte size of GPT super */

static uint8_t s_io_buf[LP_BUF_SIZE] __attribute__((aligned(64)));
static uint8_t s_fill_buf[LP_BUF_SIZE] __attribute__((aligned(64)));

/* ------------------------------------------------------------------------- */
/* Small parsing / string helpers (no 32-bit strtoul truncation)              */
/* ------------------------------------------------------------------------- */

static int parse_u64(const char *s, uint64_t *out)
{
	uint64_t val = 0;
	unsigned base = 10;
	int digits = 0;

	if (!s || !out || s[0] == '-')
		return -1;
	if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
		base = 16;
		s += 2;
	}
	for (; *s; s++) {
		unsigned d;
		char c = *s;

		if (c >= '0' && c <= '9')
			d = (unsigned)(c - '0');
		else if (base == 16 && c >= 'a' && c <= 'f')
			d = (unsigned)(c - 'a') + 10U;
		else if (base == 16 && c >= 'A' && c <= 'F')
			d = (unsigned)(c - 'A') + 10U;
		else
			return -1;
		if (d >= base)
			return -1;
		if (val > ((uint64_t)-1 - d) / base)
			return -1;
		val = val * base + d;
		digits++;
	}
	if (!digits)
		return -1;
	*out = val;
	return 0;
}

static size_t bounded_name_len(const char *s, size_t cap)
{
	size_t i;

	for (i = 0; i < cap; i++) {
		if (s[i] == '\0')
			return i;
	}
	return cap;
}

/* Exact match of an on-disk (36-byte fixed field) name against C string query. */
static int fixed_name_equals(const char *field, const char *query)
{
	size_t l = bounded_name_len(field, LP_NAME_LEN);
	size_t ql = strlen(query);

	return ql == l && memcmp(field, query, l) == 0;
}

static int name_has_explicit_suffix(const char *name)
{
	size_t n = strlen(name);

	return n >= 2 && name[n - 2] == '_' &&
	       (name[n - 1] == 'a' || name[n - 1] == 'b');
}

static int valid_partition_name(const char *name)
{
	const char *p;
	size_t n = strlen(name);

	if (n == 0 || n >= LP_NAME_LEN)
		return 0;
	for (p = name; *p; p++) {
		char c = *p;

		if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
		      (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.'))
			return 0;
	}
	return 1;
}

static void trim_arg_copy(char *dst, size_t cap, const char *src)
{
	size_t n;

	if (!src) {
		dst[0] = '\0';
		return;
	}
	n = strlen(src);
	while (n > 0 && (src[n - 1] == ':' || src[n - 1] == ' ' || src[n - 1] == '\t' || src[n - 1] == '\n'))
		n--;
	if (n >= cap)
		n = cap - 1;
	memcpy(dst, src, n);
	dst[n] = '\0';
}

/* Parse "<name>:<size>" from resize/create-logical-partition arguments. */
static int parse_name_and_size(const char *arg, char *name, size_t cap, uint64_t *size)
{
	const char *colon;

	if (!arg)
		return -1;
	colon = strchr(arg, ':');
	if (!colon)
		return -1;
	{
		size_t n = (size_t)(colon - arg);

		if (n == 0 || n >= cap)
			return -1;
		memcpy(name, arg, n);
		name[n] = '\0';
	}
	return parse_u64(colon + 1, size);
}

/* ------------------------------------------------------------------------- */
/* super I/O and metadata load/commit                                         */
/* ------------------------------------------------------------------------- */

static int ensure_super(void)
{
	int idx;
	uint64_t off, sz;

	if (s_super_ready)
		return 0;
	idx = partition_get_index("super");
	if (idx < 0)
		return -1;
	off = partition_get_offset(idx);
	sz = partition_get_size(idx);
	if (off == (uint64_t)-1 || sz == (uint64_t)-1 || sz == 0)
		return -1;
	s_super_region = partition_get_region(idx);
	s_super_lun_offset = off;
	s_super_size = sz;
	s_super_ready = 1;
	dprintf(ALWAYS, "[LP] super GPT index=%d region=%u off=0x%llx size=0x%llx\n",
		idx, s_super_region, (unsigned long long)s_super_lun_offset,
		(unsigned long long)s_super_size);
	return 0;
}

/* lp_io offsets are relative to the start of the GPT super partition. */
static int super_io_read(void *ctx, uint64_t offset, void *buf, uint64_t len)
{
	uint8_t *p = (uint8_t *)buf;

	(void)ctx;
	if (ensure_super() || offset > s_super_size || len > s_super_size - offset)
		return -1;
	while (len) {
		uint32_t n = len > LP_IO_CHUNK_MAX ? LP_IO_CHUNK_MAX : (uint32_t)len;

		if (storage_read(s_super_region, s_super_lun_offset + offset, p, n) != (ssize_t)n)
			return -1;
		offset += n;
		p += n;
		len -= n;
	}
	return 0;
}

static int super_io_write(void *ctx, uint64_t offset, const void *buf, uint64_t len)
{
	const uint8_t *p = (const uint8_t *)buf;

	(void)ctx;
	if (ensure_super() || offset > s_super_size || len > s_super_size - offset)
		return -1;
	while (len) {
		uint32_t n = len > LP_IO_CHUNK_MAX ? LP_IO_CHUNK_MAX : (uint32_t)len;

		if (storage_write(s_super_region, s_super_lun_offset + offset, (uint8_t *)p, n) != (ssize_t)n)
			return -1;
		offset += n;
		p += n;
		len -= n;
	}
	return 0;
}

static int ensure_geom(void)
{
	if (s_geom_valid)
		return LP_ERR_OK;
	if (ensure_super())
		return LP_ERR_IO;
	s_lp_io.ctx = NULL;
	s_lp_io.read = super_io_read;
	s_lp_io.write = super_io_write;
	if (lp_geometry_read(&s_lp_io, &s_geom) != LP_ERR_OK)
		return LP_ERR_FORMAT;
	s_geom_valid = 1;
	dprintf(ALWAYS, "[LP] geometry max_size=%u slots=%u lbs=%u\n",
		s_geom.metadata_max_size, s_geom.metadata_slot_count,
		s_geom.logical_block_size);
	return LP_ERR_OK;
}

static int load_md(uint32_t slot)
{
	int r;

	if (ensure_geom() != LP_ERR_OK)
		return LP_ERR_IO;
	if (slot >= s_geom.metadata_slot_count)
		return LP_ERR_RANGE;
	r = lp_metadata_read(&s_lp_io, &s_geom, slot, &s_md);
	if (r != LP_ERR_OK) {
		s_md_valid = 0;
		return r;
	}
	/* All I/O here targets a single physical GPT super. */
	if (s_md.num_block_devices != 1 ||
	    s_md.block_devices[0].size == 0 ||
	    s_md.block_devices[0].size > s_super_size) {
		s_md_valid = 0;
		return LP_ERR_FORMAT;
	}
	s_md_slot = slot;
	s_md_valid = 1;
	return LP_ERR_OK;
}

static int commit_md(uint32_t slot)
{
	int r;

	if (!s_md_valid || slot != s_md_slot)
		return LP_ERR_RANGE;
	r = lp_metadata_write(&s_lp_io, &s_geom, slot, &s_md);
	if (r != LP_ERR_OK) {
		/* Disk state uncertain; drop RAM copy so next op re-reads. */
		s_md_valid = 0;
	}
	return r;
}

/* ------------------------------------------------------------------------- */
/* Logical partition lookup                                                   */
/* ------------------------------------------------------------------------- */

static char current_slot_letter(void)
{
#ifdef MTK_AB_OTA_UPDATER
	const char *s = get_suffix();

	if (s && s[0] == '_')
		s = s + 1;
	if (s && (s[0] == 'b' || s[0] == 'B'))
		return 'b';
#endif
	return 'a';
}

static uint32_t md_slot_for_letter(char letter)
{
	if (ensure_geom() == LP_ERR_OK) {
		if (s_geom.metadata_slot_count <= 1)
			return 0;
		if (letter == 'b' && s_geom.metadata_slot_count > 1)
			return 1;
	}
	return 0;
}

static void part_effective_name(const struct lp_partition *p, char letter, char *out, size_t cap)
{
	size_t n = bounded_name_len(p->name, LP_NAME_LEN);

	if (n >= cap)
		n = cap - 1;
	memcpy(out, p->name, n);
	if ((p->attributes & LP_PARTITION_ATTR_SLOT_SUFFIXED) && n + 2 < cap) {
		out[n++] = '_';
		out[n++] = letter;
	}
	out[n] = '\0';
}

/* Search only the currently loaded s_md (whose metadata slot uses `letter`). */
static int find_part_idx_in_loaded_md(const char *name, char letter)
{
	char eff[LP_NAME_LEN + 4];
	uint32_t i;

	/* Pass 1: exact on-disk or effective (SLOT_SUFFIXED resolved) name. */
	for (i = 0; i < s_md.num_partitions; i++) {
		part_effective_name(&s_md.partitions[i], letter, eff, sizeof(eff));
		if (!strcmp(eff, name) || fixed_name_equals(s_md.partitions[i].name, name))
			return (int)i;
	}

	/* Pass 2: unsuffixed query like "system" matching literal "system_a". */
	if (!name_has_explicit_suffix(name) && letter != '\0') {
		char want[LP_NAME_LEN + 4];
		size_t nl = strlen(name);

		if (nl + 2 < sizeof(want)) {
			memcpy(want, name, nl);
			want[nl] = '_';
			want[nl + 1] = letter;
			want[nl + 2] = '\0';
			for (i = 0; i < s_md.num_partitions; i++) {
				if (fixed_name_equals(s_md.partitions[i].name, want))
					return (int)i;
			}
		}
	}
	return -1;
}

/*
 * Resolves `name` to a logical partition and leaves s_md loaded for that
 * metadata slot on success. Explicit _a/_b names pick metadata slot 0/1;
 * unsuffixed names always use the current boot slot's metadata slot (never
 * silently cross over to the inactive slot).
 */
static int find_logical(const char *name, uint32_t *slot_out, int *pidx_out)
{
	char letter = current_slot_letter();
	uint32_t ms;
	int pidx;

	if (!name || !name[0])
		return 0;
	if (ensure_geom() != LP_ERR_OK)
		return 0;
	if (name_has_explicit_suffix(name))
		letter = name[strlen(name) - 1];
	ms = md_slot_for_letter(letter);
	if (load_md(ms) != LP_ERR_OK)
		return 0;
	pidx = find_part_idx_in_loaded_md(name, letter);
	if (pidx < 0)
		return 0;
	*slot_out = ms;
	*pidx_out = pidx;
	return 1;
}

static int logical_has_slot_base(const char *base)
{
	char cand[LP_NAME_LEN + 4];
	char letter = current_slot_letter();
	size_t nl = strlen(base);
	uint32_t ms;

	/* A name that already has an explicit _a/_b suffix never has another slot suffix. */
	if (nl == 0 || name_has_explicit_suffix(base) || nl + 3 >= sizeof(cand))
		return 0;
	memcpy(cand, base, nl);
	cand[nl] = '_';
	cand[nl + 1] = letter;
	cand[nl + 2] = '\0';
	ms = md_slot_for_letter(letter);
	if (load_md(ms) != LP_ERR_OK)
		return 0;
	return find_part_idx_in_loaded_md(cand, letter) >= 0;
}

/* ------------------------------------------------------------------------- */
/* Logical extent write / wipe                                                */
/* ------------------------------------------------------------------------- */

/* Writes `len` bytes at logical partition offset `off` across its extents. */
static int write_logical_bytes(const struct lp_partition *p, uint64_t off,
			       const uint8_t *buf, uint64_t len,
			       uint64_t *prog_acc, uint64_t total)
{
	while (len) {
		uint64_t super_off = 0, span = 0;
		int r = lp_map_extent(&s_md, p, off, &super_off, &span);

		if (r < 0 || span == 0)
			return -1;
		if (span > len)
			span = len;
		if (span > LP_IO_CHUNK_MAX)
			span = LP_IO_CHUNK_MAX;
		/* ZERO extents have no backing storage; only LINEAR extents are written. */
		if (r == 0) {
			if (super_io_write(NULL, super_off, buf, span))
				return -1;
		}
		if (prog_acc) {
			*prog_acc += span;
			while (*prog_acc >= LP_INFO_STEP) {
				*prog_acc -= LP_INFO_STEP;
				dprintf(ALWAYS, "[LP] logical write progress (next 128MiB)\n");
				fastboot_info("flashing logical partition...");
			}
		}
		off += span;
		fb_ui_progress(off, total);
		buf += span;
		len -= span;
	}
	return 0;
}

static const char *resize_err_reason(int r)
{
	switch (r) {
	case LP_ERR_GROUP_FULL:
		return "partition group size limit exceeded";
	case LP_ERR_NOSPACE:
		return "not enough free space in super";
	case LP_ERR_TOOBIG:
		return "partition table capacity exceeded";
	case LP_ERR_FORMAT:
		return "invalid partition metadata";
	case LP_ERR_IO:
		return "super partition I/O error";
	default:
		return lp_strerror(r);
	}
}

/* ------------------------------------------------------------------------- */
/* Logical flash (raw + Android sparse across extents, multi-packet safe)      */
/* ------------------------------------------------------------------------- */

static const char *flash_sparse_logical(const struct lp_partition *p, uint64_t part_size,
					const uint8_t *data, uint32_t sz)
{
	sparse_header_t sh;
	uint64_t pos;
	uint64_t out_pos = 0;
	uint64_t total_bytes_cap;
	uint64_t prog_acc = 0;
	uint32_t chunk;

	if (sz < sizeof(sparse_header_t))
		return "sparse image too small for header";
	memcpy(&sh, data, sizeof(sh));
	if (sh.major_version != 1 ||
	    sh.file_hdr_sz < sizeof(sparse_header_t) || sh.file_hdr_sz > sz ||
	    sh.chunk_hdr_sz < sizeof(chunk_header_t) || sh.chunk_hdr_sz > 4096)
		return "invalid sparse header size fields";
	if (sh.blk_sz < 4 || sh.blk_sz > 0x1000000U || (sh.blk_sz & 3))
		return "invalid sparse block size";

	/* Chunks start after file_hdr_sz (which may exceed 28 bytes). */
	pos = sh.file_hdr_sz;
	total_bytes_cap = (uint64_t)sh.total_blks * sh.blk_sz;

	for (chunk = 0; chunk < sh.total_chunks; chunk++) {
		chunk_header_t ch;
		uint64_t chunk_bytes;

		if (pos + sh.chunk_hdr_sz > sz)
			return "sparse chunk header exceeds download";
		memcpy(&ch, data + (size_t)pos, sizeof(ch));
		if (ch.total_sz < sh.chunk_hdr_sz)
			return "invalid sparse chunk total_sz";
		if (pos + ch.total_sz > sz)
			return "sparse chunk exceeds download";

		chunk_bytes = (uint64_t)ch.chunk_sz * sh.blk_sz;

		switch (ch.chunk_type) {
		case CHUNK_TYPE_RAW:
			if (ch.total_sz != sh.chunk_hdr_sz + chunk_bytes)
				return "Bogus chunk size for raw chunk";
			if (out_pos + chunk_bytes > part_size || out_pos + chunk_bytes > total_bytes_cap)
				return "sparse raw chunk exceeds logical partition";
			if (p && write_logical_bytes(p, out_pos, data + (size_t)pos + sh.chunk_hdr_sz,
						chunk_bytes, &prog_acc, total_bytes_cap))
				return "logical partition raw write failed";
			break;

		case CHUNK_TYPE_FILL:
		{
			uint32_t fill_val;
			uint32_t i;
			uint64_t wpos = out_pos, rem = chunk_bytes;

			if (ch.total_sz != sh.chunk_hdr_sz + sizeof(uint32_t))
				return "Bogus chunk size for fill chunk";
			if (out_pos + chunk_bytes > part_size || out_pos + chunk_bytes > total_bytes_cap)
				return "sparse fill chunk exceeds logical partition";
			if (!p)
				break;
			memcpy(&fill_val, data + (size_t)pos + sh.chunk_hdr_sz, sizeof(fill_val));
			for (i = 0; i < LP_BUF_SIZE / sizeof(uint32_t); i++)
				((uint32_t *)s_fill_buf)[i] = fill_val;

			while (rem) {
				uint32_t piece = rem > LP_BUF_SIZE ? LP_BUF_SIZE : (uint32_t)rem;

				if (write_logical_bytes(p, wpos, s_fill_buf, piece, &prog_acc, total_bytes_cap))
					return "logical partition fill write failed";
				wpos += piece;
				rem -= piece;
			}
			break;
		}

		case CHUNK_TYPE_DONT_CARE:
			if (ch.total_sz != sh.chunk_hdr_sz)
				return "Bogus chunk size for dont-care chunk";
			/* Skip without writing: existing data in skipped blocks is kept. */
			if (out_pos + chunk_bytes > part_size || out_pos + chunk_bytes > total_bytes_cap)
				return "sparse dont-care chunk exceeds partition";
			break;

		case CHUNK_TYPE_CRC:
			/* Standard AOSP CRC chunk has 4-byte CRC32 payload (total_sz = 12 + 4);
			 * also tolerate bare 12-byte header for tools omitting payload. */
			if (ch.chunk_sz != 0 ||
			    (ch.total_sz != sh.chunk_hdr_sz &&
			     ch.total_sz != (uint32_t)sh.chunk_hdr_sz + 4U))
				return "Bogus chunk size for crc chunk";
			if (pos + ch.total_sz > sz)
				return "CRC chunk extends past end of download";
			break;

		default:
			return "unknown sparse chunk type";
		}

		pos += ch.total_sz;
		if (ch.chunk_type != CHUNK_TYPE_CRC)
			out_pos += chunk_bytes;
	}
	/* Resparse packets may omit trailing untouched blocks, not chunk bytes. */
	if (pos != sz)
		return "unexpected trailing sparse data";
	return NULL;
}

static int parse_sparse_hdr_checked(const uint8_t *data, uint32_t sz, sparse_header_t *out)
{
	if (sz < sizeof(sparse_header_t)) {
		uint32_t magic = 0;

		if (sz >= sizeof(magic))
			memcpy(&magic, data, sizeof(magic));
		return magic == SPARSE_HEADER_MAGIC ? -1 : 0;
	}
	memcpy(out, data, sizeof(sparse_header_t));
	if (out->magic != SPARSE_HEADER_MAGIC)
		return 0;
	if (out->major_version != 1 ||
	    out->file_hdr_sz < sizeof(sparse_header_t) || out->file_hdr_sz > sz ||
	    out->chunk_hdr_sz < sizeof(chunk_header_t) || out->chunk_hdr_sz > 4096 ||
	    out->blk_sz == 0 || (out->blk_sz & 3))
		return -1;
	return 1;
}

static void flash_logical_partition(void *data, uint32_t sz, uint32_t mslot, int pidx)
{
	struct lp_partition *p = &s_md.partitions[pidx];
	uint64_t part_size = lp_partition_size(&s_md, p);
	uint64_t image_size;
	uint32_t old_attrs = p->attributes;
	int meta_dirty = 0;
	const char *err = NULL;
	sparse_header_t sh;
	int is_sparse;

	if (sz == 0 || !data) {
		fastboot_fail("no download data");
		return;
	}

	is_sparse = parse_sparse_hdr_checked((const uint8_t *)data, sz, &sh);
	if (is_sparse < 0) {
		fastboot_fail("invalid sparse header");
		return;
	}
	image_size = is_sparse ? ((uint64_t)sh.total_blks * sh.blk_sz) : (uint64_t)sz;

	/* A NULL target checks every chunk before changing metadata or data. */
	if (is_sparse) {
		err = flash_sparse_logical(NULL, image_size, data, sz);
		if (err) {
			fastboot_fail(err);
			return;
		}
	}
	p->attributes = old_attrs & ~LP_PARTITION_ATTR_UPDATED;
	if (p->attributes != old_attrs)
		meta_dirty = 1;

	/* fastbootd grows logical partitions that are smaller than the image. */
	if (image_size > part_size) {
		int r;

		dprintf(ALWAYS, "[LP] flash %s grows from 0x%llx to 0x%llx bytes\n",
			p->name, (unsigned long long)part_size, (unsigned long long)image_size);
		r = lp_resize_partition(&s_md, &s_md.partitions[pidx], image_size);
		if (r != LP_ERR_OK) {
			load_md(mslot);
			dprintf(CRITICAL, "[LP] flash resize failed: %s\n", lp_strerror(r));
			fastboot_fail(resize_err_reason(r));
			return;
		}
		part_size = lp_partition_size(&s_md, &s_md.partitions[pidx]);
		p = &s_md.partitions[pidx];
		meta_dirty = 1;
	}

	if (meta_dirty && commit_md(mslot) != LP_ERR_OK) {
		load_md(mslot);
		fastboot_fail("Failed to write partition table");
		return;
	}

	dprintf(ALWAYS, "[LP] flashing logical %s (md slot %u) image_size=0x%llx part_size=0x%llx sparse=%d\n",
		p->name, mslot, (unsigned long long)image_size,
		(unsigned long long)part_size, is_sparse);

	if (is_sparse) {
		err = flash_sparse_logical(p, part_size, (const uint8_t *)data, sz);
	} else {
		uint64_t prog_acc = 0;

		if (image_size > part_size) {
			err = "image exceeds logical partition size";
		} else if (write_logical_bytes(p, 0, (const uint8_t *)data, sz, &prog_acc, sz) != 0) {
			err = "logical partition raw write failed";
		}
	}

	if (err) {
		dprintf(CRITICAL, "[LP] flash %s failed: %s\n", p->name, err);
		fastboot_fail(err);
		return;
	}
	dprintf(ALWAYS, "[LP] flash logical %s done\n", p->name);
	fastboot_okay("Flashing succeeded");
}

int lp_fastboot_flash_if_logical(const char *arg, void *data, unsigned sz)
{
	char name[LP_NAME_LEN + 8];
	uint32_t mslot;
	int pidx;

	trim_arg_copy(name, sizeof(name), arg);
	if (!find_logical(name, &mslot, &pidx))
		return 0;
	flash_logical_partition(data, sz, mslot, pidx);
	return 1;
}

int lp_fastboot_erase_if_logical(const char *arg)
{
	char name[LP_NAME_LEN + 8];
	uint32_t mslot;
	int pidx;
	struct lp_partition *p;
	uint64_t part_size, off = 0, prog_acc = 0;

	trim_arg_copy(name, sizeof(name), arg);
	if (!find_logical(name, &mslot, &pidx))
		return 0;

	p = &s_md.partitions[pidx];
	part_size = lp_partition_size(&s_md, p);
	dprintf(ALWAYS, "[LP] erasing logical %s (md slot %u) size=0x%llx\n",
		p->name, mslot, (unsigned long long)part_size);

	memset(s_fill_buf, 0, sizeof(s_fill_buf));
	while (off < part_size) {
		uint64_t super_off = 0, span = 0;
		int r = lp_map_extent(&s_md, p, off, &super_off, &span);
		uint64_t left;

		if (r < 0 || span == 0) {
			fastboot_fail("logical partition erase map failed");
			return 1;
		}
		if (span > part_size - off)
			span = part_size - off;
		left = span;
		while (left) {
			/* s_fill_buf is LP_BUF_SIZE (64 KiB): never pass LP_IO_CHUNK_MAX (1 MiB)
			 * or 960 KiB past the buffer would be read and written into flash. */
			uint32_t piece = left > LP_BUF_SIZE ? LP_BUF_SIZE : (uint32_t)left;

			if (r == 0 && super_io_write(NULL, super_off + (span - left), s_fill_buf, piece)) {
				fastboot_fail("logical partition erase failed");
				return 1;
			}
			left -= piece;
			fb_ui_progress(off + span - left, part_size);
			if (prog_acc + piece >= LP_INFO_STEP) {
				prog_acc = 0;
				fastboot_info("erasing logical partition...");
			} else {
				prog_acc += piece;
			}
		}
		off += span;
	}
	dprintf(ALWAYS, "[LP] erase logical %s done\n", p->name);
	fastboot_okay("");
	return 1;
}

/* ------------------------------------------------------------------------- */
/* resize / create / delete logical partition commands                        */
/* ------------------------------------------------------------------------- */

static void cmd_resize_logical(const char *arg, void *data, unsigned sz)
{
	char name[LP_NAME_LEN + 4];
	uint64_t size = 0, old_sz;
	uint32_t mslot;
	int pidx, r;

	(void)data; (void)sz;
	if (parse_name_and_size(arg, name, sizeof(name), &size) || size == 0) {
		fastboot_fail("Invalid partition name and size");
		return;
	}
	if (!find_logical(name, &mslot, &pidx)) {
		fastboot_fail("Partition does not exist");
		return;
	}
	old_sz = lp_partition_size(&s_md, &s_md.partitions[pidx]);
	s_md.partitions[pidx].attributes &= ~LP_PARTITION_ATTR_UPDATED;

	dprintf(ALWAYS, "[LP] resize-logical-partition %s (md slot %u): 0x%llx -> 0x%llx\n",
		s_md.partitions[pidx].name, mslot, (unsigned long long)old_sz, (unsigned long long)size);

	r = lp_resize_partition(&s_md, &s_md.partitions[pidx], size);
	if (r != LP_ERR_OK) {
		load_md(mslot);
		fastboot_fail(resize_err_reason(r));
		return;
	}
	if (commit_md(mslot) != LP_ERR_OK) {
		load_md(mslot);
		fastboot_fail("Failed to write partition table");
		return;
	}
	fastboot_okay("Partition resized");
}

static void cmd_create_logical(const char *arg, void *data, unsigned sz)
{
	char name[LP_NAME_LEN + 4];
	uint64_t size = 0;
	uint32_t mslot, gi = 0;
	struct lp_group *g;
	char letter;
	int r;

	(void)data; (void)sz;
	if (parse_name_and_size(arg, name, sizeof(name), &size) || size == 0 ||
	    !valid_partition_name(name)) {
		fastboot_fail("Invalid partition name and size");
		return;
	}
	if (partition_get_index(name) >= 0) {
		fastboot_fail("Name conflicts with a physical partition");
		return;
	}
	if (name_has_explicit_suffix(name)) {
		size_t n = strlen(name);
		char base[LP_NAME_LEN];

		memcpy(base, name, n - 2);
		base[n - 2] = '\0';
		if (!base[0] || partition_get_index(base) >= 0) {
			fastboot_fail("Invalid or reserved partition base name");
			return;
		}
		letter = name[n - 1];
	} else {
		letter = current_slot_letter();
	}
	mslot = md_slot_for_letter(letter);
	if (load_md(mslot) != LP_ERR_OK) {
		fastboot_fail("Could not open super partition");
		return;
	}
	if (find_part_idx_in_loaded_md(name, letter) >= 0) {
		fastboot_fail("Partition already exists");
		return;
	}
	g = lp_find_group(&s_md, "default");
	if (g)
		gi = (uint32_t)(g - s_md.groups);

	dprintf(ALWAYS, "[LP] create-logical-partition %s size=0x%llx group_index=%u md_slot=%u\n",
		name, (unsigned long long)size, gi, mslot);

	{
		struct lp_partition *np = lp_add_partition(&s_md, name, gi, 0);

		if (!np) {
			fastboot_fail("Failed to add partition");
			return;
		}
		r = lp_resize_partition(&s_md, np, size);
	}
	if (r != LP_ERR_OK) {
		/* Nothing written to flash yet: reload from disk to drop RAM edits. */
		load_md(mslot);
		fastboot_fail(resize_err_reason(r));
		return;
	}
	if (commit_md(mslot) != LP_ERR_OK) {
		load_md(mslot);
		fastboot_fail("Failed to write partition table");
		return;
	}
	fastboot_okay("Partition created");
}

static void cmd_delete_logical(const char *arg, void *data, unsigned sz)
{
	char name[LP_NAME_LEN + 8];
	char disk_name[LP_NAME_LEN + 1];
	uint32_t mslot;
	size_t n;
	int pidx;

	(void)data; (void)sz;
	trim_arg_copy(name, sizeof(name), arg);
	if (!find_logical(name, &mslot, &pidx)) {
		/* AOSP DeletePartitionHandler is idempotent. */
		dprintf(ALWAYS, "[LP] delete-logical-partition %s not found (ok)\n", name);
		fastboot_okay("Partition deleted");
		return;
	}
	n = bounded_name_len(s_md.partitions[pidx].name, LP_NAME_LEN);
	memcpy(disk_name, s_md.partitions[pidx].name, n);
	disk_name[n] = '\0';

	dprintf(ALWAYS, "[LP] delete-logical-partition %s (on-disk %s, md slot %u)\n",
		name, disk_name, mslot);

	if (lp_remove_partition(&s_md, disk_name) != LP_ERR_OK) {
		load_md(mslot);
		fastboot_fail("Failed to remove partition");
		return;
	}
	if (commit_md(mslot) != LP_ERR_OK) {
		load_md(mslot);
		fastboot_fail("Failed to write partition table");
		return;
	}
	fastboot_okay("Partition deleted");
}

/* ------------------------------------------------------------------------- */
/* fetch:<partition>[:<offset>[:<size>]]                                       */
/* ------------------------------------------------------------------------- */

/* Send one raw frame with a bounded timeout so a host that stops reading (Ctrl+C)
 * cannot hang the fetch loop forever on event_wait(). */
static int fetch_usb_write(const void *buf, uint32_t len, time_t timeout)
{
	int wr;

	if (fastboot_state == STATE_ERROR)
		return -1;
	if (mt_ssusb_fetch_rx_watch_aborted())
		return -1;
	wr = usb_write_with_timeout((void *)buf, len, timeout);
	return (wr == (int)len) ? 0 : -1;
}

static void fetch_end_session_clean(void)
{
	mt_ssusb_fetch_rx_watch_stop();
	/*
	 * End at STATE_COMPLETE and NEVER leave STATE_ERROR behind:
	 * - non-AYANEO fastboot_command_loop() exits to offline on STATE_ERROR and then
	 *   blocks on usb_online until USB re-enumeration (Ctrl+C used to force replug).
	 * - loop tail sends "FAIL unknown reason" if state is still STATE_COMMAND.
	 * On mid-stream abort this also guarantees no FAIL/OKAY text is appended to
	 * half-sent raw payload bytes.
	 */
	fastboot_session_recover();
	fastboot_no_reply();
}

static void cmd_fetch(const char *arg, void *data, unsigned sz)
{
	char name[LP_NAME_LEN + 8];
	char numbuf[32];
	const char *c1, *c2 = NULL;
	size_t nlen;
	uint64_t offset = 0, size = 0;
	int has_size = 0;
	int is_logical = 0;
	uint32_t mslot = 0;
	int pidx = -1;
	int phys_idx = -1;
	uint64_t part_size, phys_off = 0;
	uint32_t phys_region = 0;
	char dlen[16];
	uint64_t pos, remaining;

	(void)data; (void)sz;

	if (!arg) {
		fastboot_fail("Missing partition arg");
		return;
	}
	c1 = strchr(arg, ':');
	nlen = c1 ? (size_t)(c1 - arg) : strlen(arg);
	if (nlen == 0 || nlen >= sizeof(name)) {
		fastboot_fail("Invalid partition name");
		return;
	}
	memcpy(name, arg, nlen);
	name[nlen] = '\0';

	if (c1) {
		size_t ol;

		c2 = strchr(c1 + 1, ':');
		ol = c2 ? (size_t)(c2 - (c1 + 1)) : strlen(c1 + 1);
		if (ol == 0 || ol >= sizeof(numbuf)) {
			fastboot_fail("Invalid offset, must be integer");
			return;
		}
		memcpy(numbuf, c1 + 1, ol);
		numbuf[ol] = '\0';
		if (parse_u64(numbuf, &offset)) {
			fastboot_fail("Invalid offset, must be integer");
			return;
		}
		if (c2) {
			if (strlen(c2 + 1) == 0 || strlen(c2 + 1) >= sizeof(numbuf) ||
			    parse_u64(c2 + 1, &size)) {
				fastboot_fail("Invalid size, must be integer");
				return;
			}
			has_size = 1;
		}
	}

	/* Logical partition takes priority over physical, like fastbootd OpenPartition. */
	if (find_logical(name, &mslot, &pidx)) {
		is_logical = 1;
		part_size = lp_partition_size(&s_md, &s_md.partitions[pidx]);
	} else {
		phys_idx = partition_get_index(name);
		if (phys_idx < 0) {
			fastboot_fail("Partition does not exist");
			return;
		}
		part_size = partition_get_size(phys_idx);
		phys_off = partition_get_offset(phys_idx);
		phys_region = partition_get_region(phys_idx);
		if (part_size == (uint64_t)-1 || phys_off == (uint64_t)-1) {
			fastboot_fail("Cannot get partition size");
			return;
		}
	}

	if (offset > part_size) {
		fastboot_fail("Invalid offset");
		return;
	}
	if (!has_size) {
		size = part_size - offset;
		if (size > LP_MAX_FETCH_SIZE)
			size = LP_MAX_FETCH_SIZE;
	}
	if (size > LP_MAX_FETCH_SIZE || size > part_size - offset) {
		fastboot_fail("Invalid fetch size");
		return;
	}
	fb_ui_fetch_begin(name, part_size, offset, size);
	if (size == 0) {
		fastboot_okay("Read 0 bytes");
		return;
	}

	dprintf(ALWAYS, "[LP] fetch %s (%s) off=0x%llx size=0x%llx total=0x%llx\n",
		name, is_logical ? "logical" : "physical", (unsigned long long)offset,
		(unsigned long long)size, (unsigned long long)part_size);

	pos = offset;
	remaining = size;
	snprintf(dlen, sizeof(dlen), "DATA%08x", (unsigned int)size);
	mt_ssusb_fetch_rx_watch_start();
	if (fetch_usb_write(dlen, (uint32_t)strlen(dlen), LP_FETCH_USB_TIMEOUT_MS) != 0)
		goto fail_mid;
	while (remaining) {
		uint32_t n = remaining > LP_BUF_SIZE ? LP_BUF_SIZE : (uint32_t)remaining;
		uint32_t sent = 0;

		if (is_logical) {
			if (lp_read_partition(&s_lp_io, &s_md, &s_md.partitions[pidx], pos,
					      s_io_buf, n) != LP_ERR_OK)
				goto fail_mid;
		} else {
			if (storage_read(phys_region, phys_off + pos, s_io_buf, n) != (ssize_t)n)
				goto fail_mid;
		}

		while (sent < n) {
			uint32_t w = (n - sent) > LP_USB_WRITE_CHUNK ? LP_USB_WRITE_CHUNK : (n - sent);
			time_t timeout = (pos - offset + sent) % LP_HOST_READ_SIZE ?
				LP_FETCH_USB_TIMEOUT_MS : LP_FETCH_DISK_WAIT_MS;

			if (fetch_usb_write(s_io_buf + sent, w, timeout) != 0) {
				pos += sent;
				remaining -= sent;
				goto fail_mid;
			}
			sent += w;
		}
		pos += n;
		remaining -= n;
		/* Keep the host's MiB turnaround free of drawing. Sample halfway
		 * through a read; the exact final position is committed on ACK. */
		if (!remaining || (pos - offset) % LP_HOST_READ_SIZE == LP_HOST_READ_SIZE / 2)
			fb_ui_fetch_progress(pos, remaining != 0);
	}

	if (fastboot_state == STATE_ERROR)
		goto fail_mid;
	fastboot_okay("");
	fetch_end_session_clean();
	return;

fail_mid:
	fb_ui_fetch_progress(pos, 0);
	dprintf(ALWAYS, "[LP] fetch stream aborted at off=0x%llx rem=0x%llx (recovering session)\n",
		(unsigned long long)pos, (unsigned long long)remaining);
	fetch_end_session_clean();
}

/* ------------------------------------------------------------------------- */
/* Dynamic getvar & registration                                              */
/* ------------------------------------------------------------------------- */

int lp_fastboot_getvar(const char *arg)
{
	char buf[24];

	if (!arg || !strcmp(arg, "all"))
		return 0;

	if (!strncmp(arg, "is-logical:", 11)) {
		uint32_t ms;
		int pidx;
		const char *name = arg + 11;

		fastboot_okay(find_logical(name, &ms, &pidx) ? "yes" : "no");
		return 1;
	}
	if (!strcmp(arg, "super-partition-name")) {
		fastboot_okay("super");
		return 1;
	}
	if (!strcmp(arg, "dynamic-partitions")) {
		fastboot_okay("true");
		return 1;
	}
	if (!strcmp(arg, "max-fetch-size")) {
		fastboot_okay("0x2000000");
		return 1;
	}
	if (!strncmp(arg, "has-slot:", 9)) {
		const char *base = arg + 9;

		if (name_has_explicit_suffix(base)) {
			fastboot_okay("no");
			return 1;
		}
		if (logical_has_slot_base(base)) {
			fastboot_okay("yes");
			return 1;
		}
		return 0; /* fall back to static physical has-slot variables */
	}
	if (!strncmp(arg, "partition-size:", 15)) {
		const char *name = arg + 15;
		uint32_t ms;
		int pidx;

		if (find_logical(name, &ms, &pidx)) {
			uint64_t sz = lp_partition_size(&s_md, &s_md.partitions[pidx]);

			snprintf(buf, sizeof(buf), "0x%llx", (unsigned long long)sz);
			fastboot_okay(buf);
			return 1;
		}
		return 0;
	}
	if (!strncmp(arg, "partition-type:", 15)) {
		const char *name = arg + 15;
		uint32_t ms;
		int pidx;

		if (find_logical(name, &ms, &pidx)) {
			fastboot_okay("raw data");
			return 1;
		}
		return 0;
	}
	return 0;
}

void lp_fastboot_getvar_all_extra(void)
{
	char letter = current_slot_letter();
	uint32_t ms = md_slot_for_letter(letter);
	char line[96];
	uint32_t i;

	fastboot_info("super-partition-name: super");
	fastboot_info("dynamic-partitions: true");
	fastboot_info("max-fetch-size: 0x2000000");

	if (load_md(ms) != LP_ERR_OK)
		return;
	for (i = 0; i < s_md.num_partitions; i++) {
		char eff[LP_NAME_LEN + 4];

		part_effective_name(&s_md.partitions[i], letter, eff, sizeof(eff));
		snprintf(line, sizeof(line), "is-logical:%s: yes", eff);
		fastboot_info(line);
		snprintf(line, sizeof(line), "partition-size:%s: 0x%llx", eff,
			 (unsigned long long)lp_partition_size(&s_md, &s_md.partitions[i]));
		fastboot_info(line);
	}
}

void lp_fastboot_register_commands(void)
{
	fastboot_register("resize-logical-partition:", cmd_resize_logical, TRUE, TRUE);
	fastboot_register("create-logical-partition:", cmd_create_logical, TRUE, TRUE);
	fastboot_register("delete-logical-partition:", cmd_delete_logical, TRUE, TRUE);
	fastboot_register("fetch:", cmd_fetch, TRUE, FALSE);
}

#endif /* TALIH_PD1 */
