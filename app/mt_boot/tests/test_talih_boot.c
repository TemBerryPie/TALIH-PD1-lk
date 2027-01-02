/* 在主机上使用真实 bootimg_hdr 布局；可选参数为本板可正常启动的 boot v2。 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#define __PAL_TYPEDEFS_H__
#include "../talih_boot_image.h"

static void be32(uint8_t *p, uint32_t n)
{
	p[0] = n >> 24;
	p[1] = n >> 16;
	p[2] = n >> 8;
	p[3] = n;
}

int main(int argc, char **argv)
{
	uint8_t *data = calloc(1, TALIH_BOOT_CAPACITY);
	struct bootimg_hdr *h = (struct bootimg_hdr *)data;
	uint8_t *table = data + 6144, *dt = table + 64;
	const void *fdt = NULL;
	uint32_t size = 6144 + 64 + 128;
	assert(data && sizeof(*h) == 1660);
	memcpy(h->magic, BOOTIMG_MAGIC, BOOTIMG_MAGIC_SZ);
	h->header_version = 2;
	h->header_size = sizeof(*h);
	h->page_sz = 2048;
	h->kernel_sz = h->ramdisk_sz = 1024;
	h->kernel_addr = LK_KERNEL_64_BASE;
	h->ramdisk_addr = LK_RAMDISK_BASE;
	h->tags_addr = h->dtb_addr = LK_DT_BASE;
	strcpy((char *)h->cmdline, "bootopt=64S3,32N2,64N2 buildvariant=user");
	memcpy(data + 2048, "\x1f\x8b\x08\x00", 4);
	h->dtb_size = 192;
	be32(table, 0xd7b7ab1eU);
	be32(table + 4, 192);
	be32(table + 8, 32);
	be32(table + 12, 32);
	be32(table + 16, 1);
	be32(table + 20, 32);
	be32(table + 32, 128);
	be32(table + 36, 64);
	be32(dt, 0xd00dfeedU);
	be32(dt + 4, 128);
	be32(dt + 8, 56);
	be32(dt + 12, 112);
	be32(dt + 16, 40);
	be32(dt + 32, 16);
	be32(dt + 36, 56);
	assert(!talih_check_boot(data, size, 100, &fdt) && fdt == dt);
	for (uint32_t n = 0; n < size; ++n)
		assert(talih_check_boot(data, n, 100, &fdt));
	assert(talih_check_boot(data, TALIH_BOOT_CAPACITY + 1, 100, &fdt));
	assert(talih_check_boot(data, size, 0, &fdt));
	assert(talih_check_boot(data, size, TALIH_DTB_LIMIT, &fdt));
#define REJECT(field, value) do { \
	uint64_t saved = field; field = value; \
	assert(talih_check_boot(data, size, 100, &fdt)); field = saved; \
} while (0)
	REJECT(h->magic[0], 0);
	REJECT(h->header_version, 3);
	REJECT(h->page_sz, 0);
	REJECT(h->kernel_sz, UINT32_MAX);
	REJECT(h->ramdisk_sz, LK_RAMDISK_MAX_SIZE + 1);
	REJECT(h->second_sz, 1);
	REJECT(h->kernel_addr, LK_DT_BASE);
	REJECT(h->tags_addr, 0);
	REJECT(h->ramdisk_addr, 0);
	REJECT(h->recovery_dtbo_offset, 2048);
	REJECT(h->cmdline[18], '3');
	REJECT(data[2048], 0);
	REJECT(table[19], 2);
	REJECT(table[39], 96);
	REJECT(dt[0], 0);
	REJECT(dt[7], 129);
	REJECT(dt[35], 17);
	memmove(table, dt, 128);
	h->dtb_size = 128;
	assert(!talih_check_boot(data, size - 64, 100, &fdt) && fdt == table);
	if (argc > 1) {
		FILE *file = fopen(argv[1], "rb");
		assert(file);
		size = fread(data, 1, TALIH_BOOT_CAPACITY, file);
		assert(fgetc(file) == EOF && !ferror(file));
		fclose(file);
		assert(!talih_check_boot(data, size, 51243, &fdt));
		printf("boot v2: %u bytes, FDT at 0x%lx\n", size,
		       (unsigned long)((const uint8_t *)fdt - data));
	}
	free(data);
	puts("PASS: boot v2 layout, bounds, addresses, gzip header and device tree");
	return 0;
}
