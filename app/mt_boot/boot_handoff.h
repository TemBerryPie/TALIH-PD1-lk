#ifndef MT_BOOT_HANDOFF_H
#define MT_BOOT_HANDOFF_H

int boot_linux_from_storage(void);
void boot_linux(void *kernel, unsigned *tags, unsigned machtype,
		void *ramdisk, unsigned ramdisk_sz);
int boot_linux_prepared(void);

#endif
