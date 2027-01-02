#ifndef TALIH_BANK_H
#define TALIH_BANK_H

#include "talih_entries.h"

enum talih_bank_state {
	TALIH_BANK_UNAVAILABLE = 0,
	TALIH_BANK_BLANK,
	TALIH_BANK_VENDOR,
	TALIH_BANK_FOREIGN,
	TALIH_BANK_INVALID,
	TALIH_BANK_VALID
};

struct talih_bank_page {
	enum talih_bank_state state;
	enum talih_entry_state entries[TALIH_ENTRY_COUNT];
	char labels[TALIH_ENTRY_COUNT][17];
};

/* side 是物理载体，不是要切换的 Android 槽。ticket 绑定本次扫描的目录。 */
void talih_bank_scan(char side, struct talih_bank_page *out, uint8_t *ticket);
int talih_bank_read(char side, unsigned index, const uint8_t *ticket,
		    void *buffer, uint32_t capacity);
/* stage 仓库位于下载区开头，紧随其后还原一份 boot，不访问存储。 */
int talih_bank_staged(void *data, uint32_t size, uint32_t capacity,
		      unsigned index, uint8_t digest[32]);

#endif
