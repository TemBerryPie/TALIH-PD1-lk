#ifndef __STUB_PART_INTERFACE_H
#define __STUB_PART_INTERFACE_H
#include <stdint.h>
#include <sys/types.h>
int partition_get_index(const char *name);
uint32_t partition_get_region(int index);
uint64_t partition_get_offset(int index);
uint64_t partition_get_size(int index);
#endif
