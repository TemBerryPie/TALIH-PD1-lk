/* TALIH Boot Bank v1：只读物理分区，4 KiB 页去重，零页不占用介质。 */
#include <string.h>
#include <sys/types.h>
#include <part_interface.h>
#include <platform/partition.h>
#include <storage_api.h>
#include <lp_lite.h>
#include "talih_bank.h"
#include "talih_boot_image.h"

#define BLOCK_BYTES 4096U
#define BANK_BYTES (64U * 1024 * 1024)
#define IMAGE_BLOCKS (TALIH_BOOT_CAPACITY / BLOCK_BYTES)
#define DATA_FIRST 17U
#define READ_LIMIT (256U * 1024)

struct bank_record {
	char label[32];
	uint8_t digest[32];
};

/* 与主机打包工具一致，TALIH 的整数为小端。页号为载体内的绝对块号。 */
struct bank_index {
	char magic[8];
	uint32_t version, bytes, block, count, first, end;
	uint8_t digest[32];
	struct bank_record items[TALIH_ENTRY_COUNT];
	uint8_t reserved[BLOCK_BYTES - 64 - sizeof(struct bank_record) * TALIH_ENTRY_COUNT];
	uint16_t map[TALIH_ENTRY_COUNT][IMAGE_BLOCKS];
};

typedef char bank_index_size[(sizeof(struct bank_index) == DATA_FIRST * BLOCK_BYTES) ? 1 : -1];
struct bank_device {
	uint32_t region;
	uint64_t base;
	const uint8_t *staged;
};

/* 早期菜单与 fastboot 串行使用，不占线程栈，不覆盖 USB 下载区。 */
static struct bank_index directory __attribute__((aligned(64)));
static uint32_t scratch[READ_LIMIT / 4] __attribute__((aligned(64)));

static int open_bank(char side, struct bank_device *dev)
{
	const char *want;
	int i, index = -1;

#ifdef VENDOR_BOOT_SUPPORT
	/* 依赖标准 vendor_boot 的版本不得把该分区解释为镜像仓库。 */
	return -1;
#endif
	if (side != 'b' && side != 'a')
		return -1;
	want = side == 'b' ? "vendor_boot_b" : "vendor_boot_a";
	for (i = 0; i < PART_MAX_COUNT; i++) {
		char *name = NULL;
		if (partition_get_name(i, &name) || !name || strcmp(name, want))
			continue;
		if (index >= 0)
			return -1;
		index = i;
	}
	if (index < 0 || partition_get_size(index) != BANK_BYTES)
		return -1;
	dev->staged = NULL;
	dev->region = partition_get_region(index);
	dev->base = partition_get_offset(index);
	/* 仅支持已核实的 TALIH-PD1 物理布局，重分区后不猜测载体。 */
	if (dev->region == (uint32_t)-1 ||
	    dev->base != (side == 'b' ? 0x26000000ULL : 0x19500000ULL))
		return -1;
	return 0;
}

static int read_bank(const struct bank_device *dev, unsigned block, void *dst, uint32_t bytes)
{
	uint32_t off;
	if (block >= BANK_BYTES / BLOCK_BYTES || !bytes || bytes > READ_LIMIT)
		return -1;
	off = block * BLOCK_BYTES;
	if (bytes > BANK_BYTES - off)
		return -1;
	if (dev->staged) {
		memcpy(dst, dev->staged + off, bytes);
		return 0;
	}
	return storage_read(dev->region, dev->base + off, dst, bytes) == (ssize_t)bytes ? 0 : -1;
}

static int all_zero(const void *data, unsigned size)
{
	const uint8_t *p = data;
	while (size--)
		if (*p++)
			return 0;
	return 1;
}

static int valid_label(const char *s)
{
	unsigned i;
	for (i = 0; i < 16 && s[i]; ++i) {
		char c = s[i];
		if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
		    (c >= '0' && c <= '9') || (i && (c == '_' || c == '-' || c == '.')))
			continue;
		return 0;
	}
	return i && all_zero(s + i, 32 - i);
}

static int valid_index(void)
{
	struct bank_index *d = &directory;
	uint8_t expected[32], actual[32];
	unsigned i, j, next = DATA_FIRST;

	if (memcmp(d->magic, "TLBANK1", 8) || d->version != 1 || d->bytes != BANK_BYTES ||
	    d->block != BLOCK_BYTES || !d->count || d->count > TALIH_ENTRY_COUNT ||
	    d->first != DATA_FIRST || d->end <= DATA_FIRST || d->end > BANK_BYTES / BLOCK_BYTES ||
	    !all_zero(d->reserved, sizeof(d->reserved)))
		return 0;
	memcpy(expected, d->digest, sizeof(expected));
	memset(d->digest, 0, sizeof(d->digest));
	lp_sha256((const uint8_t *)d, sizeof(*d), actual);
	memcpy(d->digest, expected, sizeof(expected));
	if (memcmp(actual, expected, sizeof(actual)))
		return 0;
	for (i = 0; i < TALIH_ENTRY_COUNT; i++) {
		const struct bank_record *r = &d->items[i];
		if (i >= d->count) {
			if (!all_zero(r, sizeof(*r)) || !all_zero(d->map[i], sizeof(d->map[i])))
				return 0;
			continue;
		}
		if (!valid_label(r->label) || !d->map[i][0])
			return 0;
		for (j = 0; j < i; ++j)
			if (!strcmp(r->label, d->items[j].label) || !memcmp(r->digest, d->items[j].digest, 32))
				return 0;
		/* 首次出现的非零页只能顺序递增；共享页只能向前引用。 */
		for (j = 0; j < IMAGE_BLOCKS; ++j) {
			unsigned page = d->map[i][j];
			if (!page)
				continue;
			if (page < DATA_FIRST || page >= d->end || page > next)
				return 0;
			if (page == next)
				next++;
		}
	}
	return next == d->end;
}

static enum talih_bank_state probe(const struct bank_device *dev)
{
	unsigned off, i;
	if (read_bank(dev, 0, &directory, sizeof(directory)))
		return TALIH_BANK_UNAVAILABLE;
	if (!memcmp(directory.magic, "VNDRBOOT", 8))
		return TALIH_BANK_VENDOR;
	if (!memcmp(directory.magic, "TLBANK1", 8))
		return valid_index() ? TALIH_BANK_VALID : TALIH_BANK_INVALID;
	if (!all_zero(&directory, sizeof(directory)))
		return TALIH_BANK_FOREIGN;
	/* 不能用空白头推断全盘空白，尤其要覆盖尾部的签名和遗留数据。 */
	for (off = sizeof(directory); off < BANK_BYTES; ) {
		unsigned bytes = BANK_BYTES - off;
		if (bytes > READ_LIMIT)
			bytes = READ_LIMIT;
		if (read_bank(dev, off / BLOCK_BYTES, scratch, bytes))
			return TALIH_BANK_UNAVAILABLE;
		for (i = 0; i < bytes / 4; i++)
			if (scratch[i])
				return TALIH_BANK_FOREIGN;
		off += bytes;
	}
	return TALIH_BANK_BLANK;
}

void talih_bank_scan(char side, struct talih_bank_page *out, uint8_t *ticket)
{
	struct bank_device dev;
	unsigned i;
	if (!out)
		return;
	memset(out, 0, sizeof(*out));
	if (ticket)
		memset(ticket, 0, 32);
	out->state = open_bank(side, &dev) ? TALIH_BANK_UNAVAILABLE : probe(&dev);
	if (out->state != TALIH_BANK_VALID) {
		for (i = 0; i < TALIH_ENTRY_COUNT; i++)
			out->entries[i] = out->state == TALIH_BANK_BLANK ? TALIH_ENTRY_MISSING : TALIH_ENTRY_UNAVAILABLE;
		return;
	}
	if (ticket)
		memcpy(ticket, directory.digest, 32);
	for (i = 0; i < directory.count; i++) {
		memcpy(out->labels[i], directory.items[i].label, 16);
		if (read_bank(&dev, directory.map[i][0], scratch, BLOCK_BYTES))
			out->entries[i] = TALIH_ENTRY_UNAVAILABLE;
		else if (talih_check_header((const void *)scratch, TALIH_BOOT_CAPACITY, NULL))
			out->entries[i] = TALIH_ENTRY_INVALID;
		else
			out->entries[i] = TALIH_ENTRY_READY;
	}
}

static int unpack(const struct bank_device *dev, unsigned index, void *buffer, uint8_t digest[32])
{
	const uint16_t *map = directory.map[index];
	uint8_t *dst = buffer;
	unsigned i = 0;
	while (i < IMAGE_BLOCKS) {
		unsigned n = 1, block = map[i];
		while (n < READ_LIMIT / BLOCK_BYTES && i + n < IMAGE_BLOCKS &&
		       map[i + n] == (block ? block + n : 0))
			n++;
		if (!block)
			memset(dst, 0, n * BLOCK_BYTES);
		else if (read_bank(dev, block, dst, n * BLOCK_BYTES))
			return -1;
		dst += n * BLOCK_BYTES;
		i += n;
	}
	/* 仅作内容完整性检查，不能替代后续板级预检与启动验证。 */
	lp_sha256(buffer, TALIH_BOOT_CAPACITY, digest);
	if (memcmp(digest, directory.items[index].digest, 32) ||
	    talih_check_header(buffer, TALIH_BOOT_CAPACITY, NULL))
		return -1;
	return TALIH_BOOT_CAPACITY;
}

int talih_bank_read(char side, unsigned index, const uint8_t *ticket,
		    void *buffer, uint32_t capacity)
{
	struct bank_device dev;
	uint8_t digest[32];
	if (!ticket || !buffer || capacity < TALIH_BOOT_CAPACITY || index >= TALIH_ENTRY_COUNT ||
	    open_bank(side, &dev) || read_bank(&dev, 0, &directory, sizeof(directory)) ||
	    !valid_index() || index >= directory.count || memcmp(ticket, directory.digest, 32))
		return -1;
	return unpack(&dev, index, buffer, digest);
}

int talih_bank_staged(void *data, uint32_t size, uint32_t capacity,
		      unsigned index, uint8_t digest[32])
{
	struct bank_device dev = { .staged = data };
	if (!data || !digest || size != BANK_BYTES || capacity < BANK_BYTES + TALIH_BOOT_CAPACITY ||
	    read_bank(&dev, 0, &directory, sizeof(directory)) || !valid_index() || index >= directory.count)
		return -1;
	return unpack(&dev, index, (uint8_t *)data + BANK_BYTES, digest);
}
