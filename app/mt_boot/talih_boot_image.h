#ifndef TALIH_BOOT_IMAGE_H
#define TALIH_BOOT_IMAGE_H

#include <stdint.h>
#include <string.h>
#include <bootimg.h>
#include <platform/memory_layout.h>

/* 仅支持本机的 Android boot v2、单个 ARM64 Image.gz、当前槽的外置 DTBO。 */
#define TALIH_BOOT_CAPACITY (32U * 1024 * 1024)
#define TALIH_DTB_LIMIT (512U * 1024)

static uint32_t talih_be32(const uint8_t *p)
{
	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

/* 扫描时仅读取头部，size 是镜像容器的实际容量。 */
static const char *talih_check_header(const struct bootimg_hdr *h, uint32_t size, uint32_t *dtb_offset)
{
	uint32_t page, off, i;
	const char *args;

	if (!h || size < sizeof(*h) || size > TALIH_BOOT_CAPACITY)
		return "Invalid boot image size";
	if (memcmp(h->magic, BOOTIMG_MAGIC, BOOTIMG_MAGIC_SZ) ||
	    h->header_version != BOOT_HEADER_VERSION_TWO || h->header_size != sizeof(*h))
		return "Expected Android boot v2";
	page = h->page_sz;
	if ((page != 2048 && page != 4096) || h->second_sz ||
	    h->recovery_dtbo_size || h->recovery_dtbo_offset)
		return "Unsupported boot layout";
	if (h->kernel_addr != LK_KERNEL_64_BASE || h->ramdisk_addr != LK_RAMDISK_BASE ||
	    h->tags_addr != LK_DT_BASE || (h->dtb_addr && h->dtb_addr != LK_DT_BASE))
		return "Boot addresses do not match TALIH";
	if (h->kernel_sz < 18 || h->kernel_sz > size || !h->ramdisk_sz ||
	    h->ramdisk_sz > LK_RAMDISK_MAX_SIZE || !h->dtb_size || h->dtb_size > TALIH_DTB_LIMIT)
		return "Invalid boot section size";

	/* 已将各分段限制在本板容量以内，页对齐求和不会溢出。 */
	off = page + ((h->kernel_sz + page - 1) & ~(page - 1)) +
	      ((h->ramdisk_sz + page - 1) & ~(page - 1));
	if (off > size || h->dtb_size > size - off)
		return "Incomplete boot image";
	args = (const char *)h->cmdline;
	for (i = 0; i < BOOTIMG_ARGS_SZ - 22 && args[i]; ++i)
		if (!strncmp(args + i, "bootopt=", 8))
			break;
	if (i >= BOOTIMG_ARGS_SZ - 22 || strncmp(args + i, "bootopt=64S3,32N2,64N2", 22) ||
	    args[BOOTIMG_ARGS_SZ - 1] || h->extra_cmdline[0])
		return "Expected TALIH ARM64 boot arguments";
	if (dtb_offset)
		*dtb_offset = off;
	return NULL;
}

static inline const char *talih_check_boot(const void *data, uint32_t size, uint32_t overlay_size,
				          const void **fdt)
{
	const struct bootimg_hdr *h = data;
	const uint8_t *base = data, *kernel, *tree;
	uint32_t off, bytes, total;
	const char *reason = talih_check_header(h, size, &off);
	if (reason)
		return reason;
	kernel = base + h->page_sz;
	if (kernel[0] != 0x1f || kernel[1] != 0x8b || kernel[2] != 8 || kernel[3] != 0)
		return "Expected plain gzip kernel";

	tree = base + off;
	bytes = h->dtb_size;
	if (bytes >= 64 && talih_be32(tree) == 0xd7b7ab1eU) {
		/* boot_info.c 按 32 字节表头和一条 32 字节记录定位第一个 FDT。 */
		total = talih_be32(tree + 4);
		if (total < 64 || total > bytes || talih_be32(tree + 8) != 32 ||
		    talih_be32(tree + 12) != 32 || talih_be32(tree + 16) != 1 ||
		    talih_be32(tree + 20) != 32 || talih_be32(tree + 36) != 64 ||
		    talih_be32(tree + 32) > total - 64)
			return "Unsupported DTB table";
		bytes = talih_be32(tree + 32);
		tree += 64;
	}
	if (bytes < 40 || talih_be32(tree) != 0xd00dfeedU)
		return "Missing kernel DTB";
	total = talih_be32(tree + 4);
	if (total < 40 || total > bytes || !overlay_size || overlay_size > TALIH_DTB_LIMIT - total ||
	    talih_be32(tree + 8) > total || talih_be32(tree + 12) > total ||
	    talih_be32(tree + 16) > total - 16 ||
	    talih_be32(tree + 36) > total - talih_be32(tree + 8) ||
	    talih_be32(tree + 32) > total - talih_be32(tree + 12))
		return "Invalid kernel DTB layout";
	*fdt = tree;
	return NULL;
}

#endif
