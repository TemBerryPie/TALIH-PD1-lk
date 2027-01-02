#ifndef TALIH_ENTRIES_H
#define TALIH_ENTRIES_H

#include <stdint.h>

#define TALIH_ENTRY_COUNT 4

enum talih_entry_state {
	TALIH_ENTRY_MISSING = 0,
	TALIH_ENTRY_READY,
	TALIH_ENTRY_INVALID,
	TALIH_ENTRY_UNAVAILABLE
};

/* Index 0..3; NULL for any other index. */
const char *talih_entry_name(unsigned index);

/* Caller supplies the verified current slot ('a' or 'b'). Like lp_lite, these
 * calls are serialized. READY is a header probe, not boot authorization. */
void talih_entries_scan(char slot, enum talih_entry_state states[TALIH_ENTRY_COUNT]);

/* Reloads the mapping. Returns 33554432 or a negative error; discard the
 * buffer on failure. The caller must validate the complete image before use. */
int talih_entry_read(char slot, unsigned index, void *buffer, uint32_t capacity);

#endif
