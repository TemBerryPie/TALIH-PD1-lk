#ifndef TALIH_TRIAL_H
#define TALIH_TRIAL_H

#include "talih_entries.h"
#include "talih_bank.h"

void talih_menu_cancel(void);
void talih_bank_menu(char side, struct talih_bank_page *out);
int talih_select_bank(unsigned index);
void talih_bank_summary(char *out, unsigned size);

enum talih_trial_result {
	TALIH_TRIAL_NONE,
	TALIH_TRIAL_PREPARED,
	TALIH_TRIAL_FASTBOOT,
	TALIH_TRIAL_RESET,
};

void talih_menu_scan(enum talih_entry_state states[TALIH_ENTRY_COUNT]);
int talih_select_entry(unsigned index);
enum talih_trial_result talih_prepare_selected(void);
const char *talih_trial_error(void);
const char *talih_validate_preloaded(const void *data, uint32_t size);
void talih_entry_summary(char *out, unsigned size);

#endif
