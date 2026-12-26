#ifndef __STUB_STORAGE_API_H
#define __STUB_STORAGE_API_H
#include <stdint.h>
#include <sys/types.h>
ssize_t storage_read(uint32_t phys_part, uint64_t offset, uint8_t *buf, uint32_t size);
ssize_t storage_write(uint32_t phys_part, uint64_t offset, uint8_t *buf, uint32_t size);
#endif
