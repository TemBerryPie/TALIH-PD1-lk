/*
 * lp_fastboot.h - fastboot extensions for TALIH-PD1: super dynamic (logical)
 * partitions via lp_lite and standard `fetch` partition readback.
 *
 * All entry points are no-ops on builds without TALIH_PD1 so callers can call
 * them unconditionally.
 */
#ifndef __LP_FASTBOOT_H
#define __LP_FASTBOOT_H

#ifdef TALIH_PD1

/* Registers fetch: / resize-logical-partition: / create-logical-partition: /
 * delete-logical-partition:. Called from fastboot_init(). */
void lp_fastboot_register_commands(void);

/* Handles dynamic getvar variables (is-logical, super-partition-name,
 * dynamic-partitions, max-fetch-size, logical partition-size, and has-slot
 * for suffixed logical partitions). Returns 1 if answered (OKAY already sent),
 * 0 if the caller should fall back to its static variable list. */
int lp_fastboot_getvar(const char *arg);

/* Emits additional INFO lines for `getvar all` (call before final OKAY). */
void lp_fastboot_getvar_all_extra(void);

/* If `arg` names a logical partition, flashes `data` (`sz` bytes, raw or
 * Android sparse) into it, replies OKAY/FAIL, and returns 1. Otherwise leaves
 * the USB session untouched and returns 0 so physical flash runs. */
int lp_fastboot_flash_if_logical(const char *arg, void *data, unsigned sz);

/* Same for erase: zero-fills a logical partition's linear extents. */
int lp_fastboot_erase_if_logical(const char *arg);

#else

static inline void lp_fastboot_register_commands(void) {}
static inline int lp_fastboot_getvar(const char *arg) { return 0; }
static inline void lp_fastboot_getvar_all_extra(void) {}
static inline int lp_fastboot_flash_if_logical(const char *arg, void *data, unsigned sz)
{
	(void)arg; (void)data; (void)sz;
	return 0;
}
static inline int lp_fastboot_erase_if_logical(const char *arg)
{
	(void)arg;
	return 0;
}

#endif /* TALIH_PD1 */
#endif /* __LP_FASTBOOT_H */
