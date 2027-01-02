#ifndef TALIH_ENTRIES_STUB_PARTITION_H
#define TALIH_ENTRIES_STUB_PARTITION_H

/* Index enumeration is the only GPT API missing from the lp_lite stubs. */
#define PART_MAX_COUNT 128
int partition_get_name(int index, char **name);

#endif
