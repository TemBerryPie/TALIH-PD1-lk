/*
 * Host-side end-to-end integration test for app/mt_boot/lp_fastboot.c.
 *
 * Mocks UFS storage_read/storage_write, GPT partition_get_* and USB, and
 * replicates LK fastboot.c's real fastboot_ack / fastboot_info state machine
 * and command loop tail. The host side speaks the fastboot wire protocol like
 * AOSP fastboot (RawCommand / RunAndReadBuffer).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <stdint.h>
#include <sys/types.h>

#include "fastboot.h"
#include "sparse_format.h"
#include "lp_fastboot.h"
#include "lp_lite.h"

#define SUPER_GPT_OFF   0x50000000ULL
#define SUPER_SIZE      0x3c0000000ULL /* 15 GiB */
#define EXPDB_GPT_OFF   0x900000000ULL /* > 4 GiB */
#define EXPDB_SIZE      0x1400000ULL   /* 20 MiB */

static uint64_t g_super_lun_off = SUPER_GPT_OFF;
static uint32_t g_super_region = 0;
static unsigned char *g_fixture;
static size_t g_fixture_sz;

static int failures, checks;
#define CHECK(cond, ...) do { \
	checks++; \
	if (!(cond)) { failures++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
		printf(__VA_ARGS__); printf("\n"); } \
} while (0)

/* ----------------------------- page store -------------------------------- */

struct page {
	struct page *next;
	uint64_t pno;
	unsigned char data[4096];
};

#define PH_BUCKETS 65536
static struct page *g_pages[PH_BUCKETS];

static struct page *page_get(uint64_t off, int create)
{
	uint64_t pno = off >> 12;
	uint32_t h = (uint32_t)((pno * 2654435761ULL) >> 16) & (PH_BUCKETS - 1);
	struct page *p;

	for (p = g_pages[h]; p; p = p->next)
		if (p->pno == pno)
			return p;
	if (!create)
		return NULL;
	p = (struct page *)calloc(1, sizeof(*p));
	if (!p) {
		fprintf(stderr, "OOM\n");
		exit(3);
	}
	p->pno = pno;
	p->next = g_pages[h];
	g_pages[h] = p;
	return p;
}

static void pages_clear(void)
{
	uint32_t i;

	for (i = 0; i < PH_BUCKETS; i++) {
		struct page *p = g_pages[i], *nx;
		for (; p; p = nx) {
			nx = p->next;
			free(p);
		}
		g_pages[i] = NULL;
	}
}

static void super_rw(uint64_t off, unsigned char *buf, uint64_t len, int wr)
{
	uint64_t done = 0;

	while (done < len) {
		uint64_t cur = off + done;
		uint64_t in = cur & 4095;
		uint64_t n = 4096 - in;
		struct page *p;

		if (n > len - done)
			n = len - done;
		p = page_get(cur, wr);
		if (wr)
			memcpy(p->data + in, buf + done, (size_t)n);
		else if (p)
			memcpy(buf + done, p->data + in, (size_t)n);
		else
			memset(buf + done, 0, (size_t)n);
		done += n;
	}
}

static unsigned char expdb_byte(uint64_t pos)
{
	uint64_t x = pos * 0x9E3779B97F4A7C15ULL + 0x123456789ULL;

	return (unsigned char)((x >> 32) ^ (x >> 11) ^ (pos >> 5));
}

ssize_t storage_read(uint32_t phys_part, uint64_t offset, uint8_t *buf, uint32_t size)
{
	if (phys_part == g_super_region && offset >= g_super_lun_off &&
	    offset - g_super_lun_off <= SUPER_SIZE && size <= SUPER_SIZE - (offset - g_super_lun_off)) {
		super_rw(offset - g_super_lun_off, buf, size, 0);
		return (ssize_t)size;
	}
	if (phys_part == 0 && offset >= EXPDB_GPT_OFF && offset - EXPDB_GPT_OFF <= EXPDB_SIZE &&
	    size <= EXPDB_SIZE - (offset - EXPDB_GPT_OFF)) {
		uint32_t i;
		uint64_t base = offset - EXPDB_GPT_OFF;

		for (i = 0; i < size; i++)
			buf[i] = expdb_byte(base + i);
		return (ssize_t)size;
	}
	printf("  [mock] out-of-range storage_read region=%u off=%#llx size=%u\n",
	       phys_part, (unsigned long long)offset, size);
	return -1;
}

ssize_t storage_write(uint32_t phys_part, uint64_t offset, uint8_t *buf, uint32_t size)
{
	if (phys_part == g_super_region && offset >= g_super_lun_off &&
	    offset - g_super_lun_off <= SUPER_SIZE && size <= SUPER_SIZE - (offset - g_super_lun_off)) {
		super_rw(offset - g_super_lun_off, buf, size, 1);
		return (ssize_t)size;
	}
	printf("  [mock] out-of-range storage_write region=%u off=%#llx size=%u\n",
	       phys_part, (unsigned long long)offset, size);
	return -1;
}

static int mock_io_read(void *ctx, uint64_t off, void *buf, uint64_t len)
{
	(void)ctx;
	while (len) {
		uint32_t n = len > 0x100000ULL ? 0x100000U : (uint32_t)len;

		if (storage_read(g_super_region, g_super_lun_off + off, (uint8_t *)buf, n) != (ssize_t)n)
			return -1;
		off += n;
		buf = (uint8_t *)buf + n;
		len -= n;
	}
	return 0;
}

static int mock_io_write(void *ctx, uint64_t off, const void *buf, uint64_t len)
{
	(void)ctx;
	while (len) {
		uint32_t n = len > 0x100000ULL ? 0x100000U : (uint32_t)len;

		if (storage_write(g_super_region, g_super_lun_off + off, (uint8_t *)buf, n) != (ssize_t)n)
			return -1;
		off += n;
		buf = (const uint8_t *)buf + n;
		len -= n;
	}
	return 0;
}

static struct lp_io mock_lp_io(void)
{
	struct lp_io io = { NULL, mock_io_read, mock_io_write };
	return io;
}

int partition_get_index(const char *name)
{
	if (!strcmp(name, "super"))
		return 0;
	if (!strcmp(name, "expdb"))
		return 1;
	if (!strcmp(name, "boot_a") || !strcmp(name, "boot"))
		return 2;
	return -1;
}

uint32_t partition_get_region(int index)
{
	(void)index;
	return 0;
}

uint64_t partition_get_offset(int index)
{
	switch (index) {
	case 0: return g_super_lun_off;
	case 1: return EXPDB_GPT_OFF;
	case 2: return 0x40000000ULL;
	default: return (uint64_t)-1;
	}
}

uint64_t partition_get_size(int index)
{
	switch (index) {
	case 0: return SUPER_SIZE;
	case 1: return EXPDB_SIZE;
	case 2: return 0x2000000ULL;
	default: return (uint64_t)-1;
	}
}

static const char *g_suffix = "_a";
const char *get_suffix(void)
{
	return g_suffix;
}

/* --------------------------- USB & fastboot mocks ------------------------- */

unsigned fastboot_state = STATE_COMMAND;
static long g_fail_usb_at_msg = -1;
static long g_timeout_usb_at_msg = -1;
static int g_reply_dropped = 0;

#define MAX_MSGS 65536
static uint8_t *g_usb_stream;
static uint32_t g_usb_len, g_usb_cap;
static uint32_t g_msg_end[MAX_MSGS];
static int g_nmsg;

static int record_usb_frame(const void *data, unsigned len)
{
	if (g_fail_usb_at_msg >= 0 && g_nmsg >= g_fail_usb_at_msg) {
		fastboot_state = STATE_ERROR;
		return -1;
	}
	if (g_usb_len + len > g_usb_cap) {
		fprintf(stderr, "USB stream overflow\n");
		exit(3);
	}
	memcpy(g_usb_stream + g_usb_len, data, len);
	g_usb_len += len;
	g_msg_end[g_nmsg++] = g_usb_len;
	return (int)len;
}

int usb_write(void *buf, unsigned len)
{
	return record_usb_frame(buf, len);
}

/* Mirrors fastboot.c usb_write_with_timeout: timeout cancels request and returns -1
 * without STATE_ERROR (host stopped reading), txn error sets STATE_ERROR. */
static int g_slow_frames, g_fast_frames;

int usb_write_with_timeout(void *buf, unsigned len, time_t timeout)
{
	if (len == 16384) {
		if (timeout == 1500)
			g_slow_frames++;
		if (timeout == 12)
			g_fast_frames++;
	}
	if (fastboot_state == STATE_ERROR)
		return -1;
	if (g_timeout_usb_at_msg >= 0 && g_nmsg >= g_timeout_usb_at_msg) {
		g_reply_dropped = 1;
		return -1;
	}
	return record_usb_frame(buf, len);
}

/* Fetch host-abort watcher (implemented in mt_ssusb.c on device): never aborts on the host. */
void mt_ssusb_fetch_rx_watch_start(void) {}
void mt_ssusb_fetch_rx_watch_stop(void) {}
int mt_ssusb_fetch_rx_watch_aborted(void) { return 0; }

void fastboot_no_reply(void)
{
	if (fastboot_state == STATE_COMMAND)
		fastboot_state = STATE_COMPLETE;
}

void fastboot_session_recover(void)
{
	if (fastboot_state == STATE_ERROR)
		fastboot_state = STATE_COMMAND;
}

/* Exact semantics of LK fastboot.c fastboot_ack / fastboot_info. */
void fastboot_ack(const char *code, const char *reason)
{
	char response[64];

	if (fastboot_state != STATE_COMMAND)
		return;
	if (reason == 0)
		reason = "";
	memset(response, 0, sizeof(response));
	snprintf(response, sizeof(response), "%s%s", code, reason);
	fastboot_state = STATE_COMPLETE;
	record_usb_frame(response, strlen(response));
}

void fastboot_info(const char *reason)
{
	char response[64];

	if (fastboot_state != STATE_COMMAND || !reason || g_reply_dropped)
		return;
	memset(response, 0, sizeof(response));
	snprintf(response, sizeof(response), "INFO%s", reason);
	record_usb_frame(response, strlen(response));
}

void fastboot_okay(const char *info)
{
	fastboot_ack("OKAY", info);
}

void fastboot_fail(const char *reason)
{
	fastboot_ack("FAIL", reason);
}

static struct fastboot_cmd *g_cmds[64];
static int g_ncmd;
static void *g_download_base;
static unsigned g_download_size;

void fastboot_register(const char *prefix, void (*handle)(const char *, void *, unsigned),
		       unsigned a, unsigned f)
{
	struct fastboot_cmd *c = (struct fastboot_cmd *)calloc(1, sizeof(*c));
	(void)a; (void)f;

	c->prefix = prefix;
	c->prefix_len = strlen(prefix);
	c->handle = handle;
	memmove(&g_cmds[1], &g_cmds[0], (size_t)g_ncmd * sizeof(g_cmds[0]));
	g_cmds[0] = c;
	g_ncmd++;
}

int stub_dprintf(int level, const char *fmt, ...)
{
	(void)level; (void)fmt;
	return 0;
}

static int getvar_fallback_called;
static void mock_cmd_getvar(const char *arg, void *data, unsigned sz)
{
	(void)data; (void)sz;
	if (!strcmp(arg, "all")) {
		fastboot_info("has-slot:expdb: no");
		fastboot_info("has-slot:boot: yes");
		fastboot_info("current-slot: a");
		lp_fastboot_getvar_all_extra();
		fastboot_okay("Done!!");
		return;
	}
	if (lp_fastboot_getvar(arg))
		return;
	if (!strcmp(arg, "has-slot:expdb")) {
		getvar_fallback_called = 1;
		fastboot_okay("no");
		return;
	}
	if (!strcmp(arg, "current-slot")) {
		fastboot_okay(g_suffix[1] == 'b' ? "b" : "a");
		return;
	}
	fastboot_fail("GetVar Variable Not found");
}

/* Mirrors dl_commands.c hooks: logical partition handled in lp_fastboot, else physical. */
static void mock_cmd_flash(const char *arg, void *data, unsigned sz)
{
	if (lp_fastboot_flash_if_logical(arg, data, sz))
		return;
	fastboot_fail("physical flash not mocked");
}

static void mock_cmd_erase(const char *arg, void *data, unsigned sz)
{
	(void)data; (void)sz;
	if (lp_fastboot_erase_if_logical(arg))
		return;
	fastboot_fail("Partition table doesn't exist");
}

static void host_run_raw(const char *wire_cmd)
{
	int i;

	fastboot_state = STATE_COMMAND;
	g_nmsg = 0;
	g_usb_len = 0;

	for (i = 0; i < g_ncmd; i++) {
		if (!memcmp(wire_cmd, g_cmds[i]->prefix, g_cmds[i]->prefix_len)) {
			g_cmds[i]->handle(wire_cmd + g_cmds[i]->prefix_len, g_download_base, g_download_size);
			if (fastboot_state == STATE_COMMAND)
				fastboot_fail("unknown reason"); /* exact fastboot.c loop tail */
			return;
		}
	}
	fastboot_fail("unknown command");
}

/* Faithful model of fastboot.c's command loop without external state reset:
 * returns 1 if the session stays in the command loop, 0 if it would exit to offline. */
static int host_loop_step(const char *wire_cmd)
{
	int i;

	if (fastboot_state == STATE_ERROR)
		return 0;
	g_nmsg = 0;
	g_usb_len = 0;
	g_reply_dropped = 0; /* fastboot.c:474 */

	for (i = 0; i < g_ncmd; i++) {
		if (!memcmp(wire_cmd, g_cmds[i]->prefix, g_cmds[i]->prefix_len)) {
			fastboot_state = STATE_COMMAND;
			g_cmds[i]->handle(wire_cmd + g_cmds[i]->prefix_len, g_download_base, g_download_size);
			if (fastboot_state == STATE_COMMAND)
				fastboot_fail("unknown reason");
			return fastboot_state != STATE_ERROR;
		}
	}
	fastboot_fail("unknown command");
	return fastboot_state != STATE_ERROR;
}

static uint32_t frame_start(int idx)
{
	return idx == 0 ? 0 : g_msg_end[idx - 1];
}

static uint32_t frame_len(int idx)
{
	return g_msg_end[idx] - frame_start(idx);
}

static const char *status_kind(int idx, char *reason, size_t rlen)
{
	uint32_t len = frame_len(idx);
	const char *p = (const char *)(g_usb_stream + frame_start(idx));
	size_t rl;

	if (len < 4)
		return "SHORT";
	rl = len - 4;
	if (rl >= rlen)
		rl = rlen - 1;
	memcpy(reason, p + 4, rl);
	reason[rl] = '\0';
	if (!memcmp(p, "OKAY", 4)) return "OKAY";
	if (!memcmp(p, "FAIL", 4)) return "FAIL";
	if (!memcmp(p, "INFO", 4)) return "INFO";
	if (!memcmp(p, "DATA", 4)) return "DATA";
	return "OTHER";
}

static int host_expect_okay(const char *wire_cmd, char *reply_out, size_t cap)
{
	char reason[128];
	const char *st;
	int i;

	host_run_raw(wire_cmd);
	i = 0;
	while (i < g_nmsg) {
		st = status_kind(i, reason, sizeof(reason));
		if (!strcmp(st, "INFO")) {
			i++;
			continue;
		}
		if (!strcmp(st, "OKAY") || !strcmp(st, "FAIL")) {
			CHECK(i == g_nmsg - 1, "extra USB frames after final %s for [%s] (%d msgs total)",
			      st, wire_cmd, g_nmsg);
			CHECK(fastboot_state == STATE_COMPLETE, "state not STATE_COMPLETE after %s [%s]",
			      st, wire_cmd);
			if (reply_out)
				snprintf(reply_out, cap, "%s", reason);
			if (strcmp(st, "OKAY"))
				printf("  [FAIL reply] [%s] -> %s\n", wire_cmd, reason);
			return !strcmp(st, "OKAY");
		}
		CHECK(0, "unexpected frame '%s' len=%u for [%s]", reason, frame_len(i), wire_cmd);
		return 0;
	}
	CHECK(0, "no final status reply for [%s] (nmsg=%d)", wire_cmd, g_nmsg);
	return 0;
}

static int host_expect_fail(const char *wire_cmd)
{
	return !host_expect_okay(wire_cmd, NULL, 0);
}

/* AOSP RunAndReadBuffer model for fetch. */
static uint8_t *host_fetch_expect_okay(const char *wire_cmd, size_t *out_len, int *ok)
{
	char reason[128];
	const char *st;
	uint32_t dsize, seen;
	int i;
	uint8_t *out;

	host_run_raw(wire_cmd);
	i = 0;
	while (i < g_nmsg) {
		st = status_kind(i, reason, sizeof(reason));
		if (strcmp(st, "INFO"))
			break;
		i++;
	}
	if (i >= g_nmsg || strcmp(st, "DATA") || frame_len(i) != 12) {
		char r2[128];
		const char *s2 = i < g_nmsg ? status_kind(i, r2, sizeof(r2)) : "NONE";

		*ok = 0;
		*out_len = 0;
		CHECK(!strcmp(s2, "FAIL"), "fetch [%s] expected FAIL or DATA, got '%s' (%s)",
		      wire_cmd, s2, r2);
		return NULL;
	}
	dsize = (uint32_t)strtoul(reason, NULL, 16);
	*out_len = dsize;
	*ok = 1;
	out = (uint8_t *)malloc(dsize ? dsize : 1);
	seen = 0;
	i++;
	while (seen < dsize) {
		uint32_t want_f = (dsize - seen) > 16384 ? 16384 : (dsize - seen);

		if (i >= g_nmsg || frame_len(i) != want_f) {
			CHECK(0, "fetch [%s] bad raw frame at %u/%u: have frame %d len=%u want %u",
			      wire_cmd, seen, dsize, i, i < g_nmsg ? frame_len(i) : 0, want_f);
			*ok = 0;
			free(out);
			return NULL;
		}
		memcpy(out + seen, g_usb_stream + frame_start(i), want_f);
		seen += want_f;
		i++;
	}
	if (i >= g_nmsg || strcmp(status_kind(i, reason, sizeof(reason)), "OKAY") ||
	    i != g_nmsg - 1 || fastboot_state != STATE_COMPLETE) {
		CHECK(0, "fetch [%s] missing final OKAY: i=%d nmsg=%d state=%d",
		      wire_cmd, i, g_nmsg, fastboot_state);
		*ok = 0;
		free(out);
		return NULL;
	}
	return out;
}

/* ------------------------- command wire helpers --------------------------- */

static void wire_resize(const char *name, uint64_t size)
{
	char cmd[128];

	snprintf(cmd, sizeof(cmd), "resize-logical-partition:%s:%llu", name, (unsigned long long)size);
	CHECK(host_expect_okay(cmd, NULL, 0), "wire resize %s ok", cmd);
}

static void wire_create(const char *name, uint64_t size)
{
	char cmd[128];

	snprintf(cmd, sizeof(cmd), "create-logical-partition:%s:%llu", name, (unsigned long long)size);
	CHECK(host_expect_okay(cmd, NULL, 0), "wire create %s ok", cmd);
}

static void wire_delete(const char *name)
{
	char cmd[128];

	snprintf(cmd, sizeof(cmd), "delete-logical-partition:%s", name);
	host_expect_okay(cmd, NULL, 0);
}

static uint64_t getvar_partition_size(const char *name)
{
	char cmd[128], rep[128];

	snprintf(cmd, sizeof(cmd), "getvar:partition-size:%s", name);
	if (!host_expect_okay(cmd, rep, sizeof(rep))) {
		CHECK(0, "partition-size:%s failed", name);
		return 0;
	}
	return strtoull(rep, NULL, 0);
}

static int getvar_is_logical(const char *name)
{
	char cmd[128], rep[128];

	snprintf(cmd, sizeof(cmd), "getvar:is-logical:%s", name);
	CHECK(host_expect_okay(cmd, rep, sizeof(rep)), "is-logical:%s getvar ok", name);
	return !strcmp(rep, "yes");
}

static void host_flash_like_fastboot(const char *part, uint8_t *img, unsigned img_sz,
				     uint64_t uncompressed_size)
{
	char cmd[160], rep[64];

	snprintf(cmd, sizeof(cmd), "getvar:is-logical:%s", part);
	host_expect_okay(cmd, rep, sizeof(rep));
	if (!strcmp(rep, "yes")) {
		snprintf(cmd, sizeof(cmd), "resize-logical-partition:%s:%llu", part,
			 (unsigned long long)uncompressed_size);
		host_expect_okay(cmd, NULL, 0);
	}
	g_download_base = img;
	g_download_size = img_sz;
	snprintf(cmd, sizeof(cmd), "flash:%s", part);
	host_expect_okay(cmd, NULL, 0);
	g_download_base = NULL;
	g_download_size = 0;
}

static void direct_flash(const char *part, const uint8_t *img, uint32_t sz)
{
	char cmd[128];

	g_download_base = (void *)img;
	g_download_size = sz;
	snprintf(cmd, sizeof(cmd), "flash:%s", part);
	host_expect_okay(cmd, NULL, 0);
	g_download_base = NULL;
	g_download_size = 0;
}

/* Sparse writer */
struct sw {
	uint8_t *body;
	uint32_t blen, bcap;
	uint32_t nchunks;
	uint32_t blk_sz, total_blks;
	uint16_t file_hdr_sz;
};

static void sw_init(struct sw *w, uint32_t blk_sz, uint32_t total_blks, uint16_t file_hdr_sz)
{
	memset(w, 0, sizeof(*w));
	w->blk_sz = blk_sz;
	w->total_blks = total_blks;
	w->file_hdr_sz = file_hdr_sz;
}

static void sw_bytes(struct sw *w, const void *p, uint32_t n)
{
	if (w->blen + n > w->bcap) {
		w->bcap = (w->blen + n) * 2 + 4096;
		w->body = (uint8_t *)realloc(w->body, w->bcap);
	}
	if (p)
		memcpy(w->body + w->blen, p, n);
	w->blen += n;
}

static void sw_raw(struct sw *w, const uint8_t *data, uint32_t blocks)
{
	chunk_header_t ch;

	memset(&ch, 0, sizeof(ch));
	ch.chunk_type = CHUNK_TYPE_RAW;
	ch.chunk_sz = blocks;
	ch.total_sz = 12 + blocks * w->blk_sz;
	sw_bytes(w, &ch, sizeof(ch));
	sw_bytes(w, data, blocks * w->blk_sz);
	w->nchunks++;
}

static void sw_fill(struct sw *w, uint32_t val, uint32_t blocks)
{
	chunk_header_t ch;

	memset(&ch, 0, sizeof(ch));
	ch.chunk_type = CHUNK_TYPE_FILL;
	ch.chunk_sz = blocks;
	ch.total_sz = 12 + 4;
	sw_bytes(w, &ch, sizeof(ch));
	sw_bytes(w, &val, 4);
	w->nchunks++;
}

static void sw_skip(struct sw *w, uint32_t blocks)
{
	chunk_header_t ch;

	memset(&ch, 0, sizeof(ch));
	ch.chunk_type = CHUNK_TYPE_DONT_CARE;
	ch.chunk_sz = blocks;
	ch.total_sz = 12;
	sw_bytes(w, &ch, sizeof(ch));
	w->nchunks++;
}

static void sw_crc_ex(struct sw *w, uint32_t chunk_sz, uint32_t total_sz)
{
	chunk_header_t ch;
	uint8_t payload[16];

	memset(&ch, 0, sizeof(ch));
	memset(payload, 0x5A, sizeof(payload));
	ch.chunk_type = CHUNK_TYPE_CRC;
	ch.chunk_sz = (uint16_t)chunk_sz;
	ch.total_sz = total_sz;
	sw_bytes(w, &ch, sizeof(ch));
	if (total_sz > sizeof(ch)) {
		uint32_t plen = total_sz - sizeof(ch);
		if (plen > sizeof(payload)) plen = sizeof(payload);
		sw_bytes(w, payload, plen);
	}
	w->nchunks++;
}

static void sw_crc(struct sw *w, uint32_t total_sz)
{
	sw_crc_ex(w, 0, total_sz);
}

static uint8_t *sw_finish(struct sw *w, uint32_t *out_sz)
{
	sparse_header_t sh;
	uint32_t fhs = w->file_hdr_sz;
	uint32_t total = fhs + w->blen;
	uint8_t *out = (uint8_t *)calloc(1, total);

	memset(&sh, 0, sizeof(sh));
	sh.magic = SPARSE_HEADER_MAGIC;
	sh.major_version = 1;
	sh.file_hdr_sz = (uint16_t)fhs;
	sh.chunk_hdr_sz = 12;
	sh.blk_sz = w->blk_sz;
	sh.total_blks = w->total_blks;
	sh.total_chunks = w->nchunks;
	memcpy(out, &sh, sizeof(sh));
	if (fhs > sizeof(sh))
		memset(out + sizeof(sh), 0xA5, fhs - sizeof(sh));
	if (w->blen)
		memcpy(out + fhs, w->body, w->blen);
	free(w->body);
	w->body = NULL;
	w->blen = w->bcap = w->nchunks = 0;
	*out_sz = total;
	return out;
}

static uint8_t *fetch_bytes(const char *name, uint64_t off, uint64_t len)
{
	char cmd[160];
	size_t olen = 0;
	int ok = 0;
	uint8_t *p;

	snprintf(cmd, sizeof(cmd), "fetch:%s:0x%llx:0x%llx", name,
		 (unsigned long long)off, (unsigned long long)len);
	p = host_fetch_expect_okay(cmd, &olen, &ok);
	if (!ok || olen != len) {
		CHECK(0, "fetch_bytes(%s, 0x%llx, 0x%llx) failed ok=%d olen=%zu",
		      name, (unsigned long long)off, (unsigned long long)len, ok, olen);
		free(p);
		return NULL;
	}
	return p;
}

static void reset_env(void)
{
	pages_clear();
	super_rw(0, g_fixture, g_fixture_sz, 1);
}

int main(int argc, char **argv)
{
	const char *fixture_path;
	FILE *f;
	char reply[128];

	setvbuf(stdout, NULL, _IONBF, 0);
	g_usb_cap = 128 * 1024 * 1024;
	g_usb_stream = (uint8_t *)malloc(g_usb_cap);
	fixture_path = argc > 1 ? argv[1] : "../super-meta/stock_super_first1m.bin";
	f = fopen(fixture_path, "rb");
	if (!f) { perror("open fixture"); return 2; }
	g_fixture = (unsigned char *)malloc(1 << 20);
	g_fixture_sz = fread(g_fixture, 1, 1 << 20, f);
	fclose(f);
	CHECK(g_fixture_sz == (1u << 20), "fixture loaded 1 MiB");

	fastboot_register("getvar:", mock_cmd_getvar, 1, 0);
	fastboot_register("flash:", mock_cmd_flash, 1, 1);
	fastboot_register("erase:", mock_cmd_erase, 1, 1);
	lp_fastboot_register_commands();
	reset_env();

	/* 1. getvar behavior */
	CHECK(getvar_is_logical("system") == 1, "is-logical:system yes");
	CHECK(getvar_is_logical("system_a") == 1, "is-logical:system_a yes");
	CHECK(getvar_is_logical("boot_a") == 0, "is-logical:boot_a no");
	CHECK(getvar_is_logical("nonexist") == 0, "is-logical:nonexist no");
	host_expect_okay("getvar:has-slot:system", reply, sizeof(reply));
	CHECK(!strcmp(reply, "yes"), "has-slot:system yes (%s)", reply);
	getvar_fallback_called = 0;
	host_expect_okay("getvar:has-slot:expdb", reply, sizeof(reply));
	CHECK(getvar_fallback_called && !strcmp(reply, "no"), "has-slot:expdb static fallback");
	CHECK(getvar_partition_size("system_a") == 7709960ULL * 1024, "partition-size:system_a");
	CHECK(getvar_partition_size("system") == 7709960ULL * 1024, "partition-size:system");
	host_expect_okay("getvar:super-partition-name", reply, sizeof(reply));
	CHECK(!strcmp(reply, "super"), "super-partition-name");
	host_expect_okay("getvar:max-fetch-size", reply, sizeof(reply));
	CHECK(!strcmp(reply, "0x2000000"), "max-fetch-size 0x2000000");
	host_expect_okay("getvar:all", reply, sizeof(reply));

	/* 2. fetch physical expdb: full 20MiB + partial + bare + bad ranges + mid-stream failure */
	{
		size_t olen = 0, i;
		uint8_t *p = fetch_bytes("expdb", 0, EXPDB_SIZE);
		int bad = 0;

		(void)olen;
		CHECK(p != NULL, "fetch full 20MiB expdb");
		CHECK(g_slow_frames == 20 && g_fast_frames == 20 * 63,
		      "one host write window per MiB, fast deadline for remaining frames");
		if (p) {
			for (i = 0; i < EXPDB_SIZE; i++) {
				if (p[i] != expdb_byte(i)) { bad = 1; break; }
			}
			CHECK(!bad, "20MiB expdb payload byte-exact across LUN offsets >4GB (mismatch at %llu)", (unsigned long long)i);
			free(p);
		}
	}
	{
		uint8_t *p = fetch_bytes("expdb", 0x123456, 0x789AB); /* unaligned odd offset/length */
		size_t i;
		int bad = 0;

		if (p) {
			for (i = 0; i < 0x789AB; i++)
				if (p[i] != expdb_byte(0x123456 + i)) { bad = 1; break; }
			free(p);
		}
		CHECK(p != NULL && !bad, "unaligned offset/size fetch expdb exact");
	}
	{
		size_t olen = 0;
		int ok = 0;
		uint8_t *p = host_fetch_expect_okay("fetch:expdb", &olen, &ok);

		CHECK(ok && olen == EXPDB_SIZE, "bare fetch:expdb defaults to full size");
		free(p);
	}
	CHECK(host_expect_fail("fetch:nonexist:0x0:0x1000"), "fetch nonexistent FAIL");
	CHECK(host_expect_fail("fetch:expdb:0x1400001:0x10"), "fetch offset past end FAIL");
	CHECK(host_expect_fail("fetch:expdb:0x0:0x2000001"), "fetch size > max-fetch-size FAIL");
	CHECK(host_expect_fail("fetch:expdb:0x0:0xffffffffffffffff"), "fetch overflowing size FAIL");
	{
		/* size 0 returns OKAY (not DATA) */
		host_expect_okay("fetch:expdb:0x0:0x0", reply, sizeof(reply));
	}
	CHECK(host_expect_fail("create-logical-partition:zero_c:0"),
	      "create-logical-partition size 0 rejected FAIL");
	CHECK(!getvar_is_logical("zero_c"), "zero-size create left no partition behind");
	{
		uint64_t sys_sz_before_zero = getvar_partition_size("system_a");
		CHECK(host_expect_fail("resize-logical-partition:system_a:0"),
		      "resize-logical-partition size 0 rejected FAIL");
		CHECK(getvar_partition_size("system_a") == sys_sz_before_zero && sys_sz_before_zero > 0,
		      "zero-size resize leaves partition size unchanged");
	}
	host_expect_okay("getvar:has-slot:system_a", reply, sizeof(reply));
	CHECK(!strcmp(reply, "no"), "has-slot:system_a is no (explicit suffix never has slot) (%s)", reply);
	host_expect_okay("getvar:has-slot:vendor_a", reply, sizeof(reply));
	CHECK(!strcmp(reply, "no"), "has-slot:vendor_a is no (%s)", reply);
	host_expect_okay("getvar:has-slot:system", reply, sizeof(reply));
	CHECK(!strcmp(reply, "yes"), "has-slot:system still yes (%s)", reply);

	/* 3. fetch logical partition */
	{
		struct lp_io io = mock_lp_io();
		struct lp_geometry g;
		struct lp_metadata md;
		uint8_t expected[65536];
		uint8_t *p;

		lp_geometry_read(&io, &g);
		lp_metadata_read(&io, &g, 0, &md);
		lp_read_partition(&io, &md, lp_find_partition(&md, "product_a"), 0, expected, sizeof(expected));
		p = fetch_bytes("product_a", 0, sizeof(expected));
		CHECK(p && !memcmp(p, expected, sizeof(expected)), "fetch logical product_a 64KiB via extents");
		free(p);
	}

	/* 4. Real packed slot 0 behavior: NOSPACE is clean & non-destructive. */
	reset_env();
	CHECK(host_expect_fail("create-logical-partition:odm_test:4194304"),
	      "4MiB create on packed slot 0 (only <512KiB gaps free) returns NOSPACE FAIL");
	CHECK(getvar_is_logical("system_a") == 1 &&
	      getvar_partition_size("system_a") == 7709960ULL * 1024,
	      "failed create left slot 0 metadata intact");

	/* Flash 256 KiB raw into existing logical partition product_a (shrink + write + fetch). */
	{
		uint8_t raw[256 * 1024];
		uint8_t *b1;
		uint32_t i;

		for (i = 0; i < sizeof(raw); i++) raw[i] = (uint8_t)(i * 37U + 11U);
		host_flash_like_fastboot("product_a", raw, sizeof(raw), sizeof(raw));
		CHECK(getvar_partition_size("product_a") == 256ULL * 1024, "product_a shrunk to 256KiB");
		b1 = fetch_bytes("product_a", 0, sizeof(raw));
		CHECK(b1 && !memcmp(b1, raw, sizeof(raw)), "logical flash+shrink+fetch data exact on packed slot 0");
		free(b1);
	}

	/* Deleting -cow partitions frees physical extents for create. */
	wire_delete("product_a-cow");
	wire_delete("vendor_a-cow");
	wire_delete("system_a-cow");
	wire_create("odm_after_cow", 64ULL * 1024 * 1024); /* 64 MiB now fits */
	CHECK(getvar_partition_size("odm_after_cow") == 64ULL * 1024 * 1024, "create succeeds after cow delete");
	wire_delete("odm_after_cow");
	CHECK(!getvar_is_logical("odm_after_cow"), "created partition deleted cleanly");

	/* 5. Clean multi-extent fragmentation + multi-packet sparse on slot 2 layout. */
	reset_env();
	/* Put factory slot 2 metadata (clean 12 GiB free layout) into mock metadata slot 0. */
	{
		uint32_t tsz;
		memcpy(&tsz, g_fixture + 0x23000 + 44, 4);
		super_rw(0x3000, g_fixture + 0x23000, 256 + tsz, 1);
		super_rw(0x33000, g_fixture + 0x23000, 256 + tsz, 1);
	}
	/* Verify slot 0 now resolves system_a from slot-2 layout (2,125,596 KiB). */
	CHECK(getvar_partition_size("system_a") == 2125596ULL * 1024, "mock slot 0 now uses clean layout");

	CHECK(host_expect_fail("create-logical-partition:super:4096"), "protect super");
	CHECK(host_expect_fail("create-logical-partition:expdb_a:4096"), "protect GPT base");
	CHECK(host_expect_fail("create-logical-partition:boot_a:4096"), "protect physical slot");
	CHECK(host_expect_fail("create-logical-partition:boot:4096"), "protect physical alias");
	{
		struct lp_io io = mock_lp_io();
		struct lp_geometry g;
		struct lp_metadata md;

		lp_geometry_read(&io, &g);
		CHECK(!lp_metadata_read(&io, &g, 2, &md) && !lp_metadata_write(&io, &g, 1, &md),
		      "prepare mock slot b");
		wire_create("probe_b", 4096);
		CHECK(getvar_partition_size("probe_b") == 4096 && !getvar_is_logical("probe"),
		      "explicit b visible only in b");
		CHECK(!lp_metadata_read(&io, &g, 0, &md) && !lp_find_partition(&md, "probe_b"),
		      "slot a unchanged by explicit b create");
		wire_delete("probe_b");
		CHECK(!getvar_is_logical("probe_b"), "explicit b deleted");
		CHECK(!lp_metadata_read(&io, &g, 1, &md), "reload slot b");
		md.num_block_devices = 2;
		md.block_devices[1] = md.block_devices[0];
		CHECK(!lp_metadata_write(&io, &g, 1, &md) && !getvar_is_logical("system_b"),
		      "reject multi-device super");
		CHECK(!lp_metadata_read(&io, &g, 2, &md) && !lp_metadata_write(&io, &g, 1, &md),
		      "restore single-device mock");
	}
	wire_create("frag", 2ULL * 1024 * 1024);
	wire_create("blocker", 6ULL * 1024 * 1024);
	wire_resize("frag", 10ULL * 1024 * 1024);
	{
		struct lp_io io = mock_lp_io();
		struct lp_geometry g;
		struct lp_metadata md;
		struct lp_partition *p;
		uint64_t e0_end, e1_start;

		lp_geometry_read(&io, &g);
		lp_metadata_read(&io, &g, 0, &md);
		p = lp_find_partition(&md, "frag");
		CHECK(p && p->num_extents >= 2, "frag genuinely multi-extent (%u)", p ? p->num_extents : 0);
		e0_end = md.extents[p->first_extent_index].num_sectors + md.extents[p->first_extent_index].target_data;
		e1_start = md.extents[p->first_extent_index + 1].target_data;
		printf("  frag extents: %u (ext0 end sec=%llu, ext1 start sec=%llu)\n",
		       p->num_extents, (unsigned long long)e0_end, (unsigned long long)e1_start);
		CHECK(e1_start > e0_end, "frag extents physically non-contiguous");

		/* Packet 1: RAW 768 blocks (3 MiB) crossing the 2 MiB first-extent boundary. */
		{
			struct sw w;
			uint8_t *blk = (uint8_t *)malloc(4096 * 768);
			uint8_t *pkt1;
			uint32_t i, out_sz;

			for (i = 0; i < 4096 * 768; i++)
				blk[i] = (uint8_t)((i >> 12) ^ (i & 0xff) ^ 0x33);
			sw_init(&w, 4096, 2560, 28);
			sw_raw(&w, blk, 768);
			pkt1 = sw_finish(&w, &out_sz);
			direct_flash("frag", pkt1, out_sz);
			free(pkt1);

			{
				uint8_t *b1 = fetch_bytes("frag", 0, 768 * 4096);
				CHECK(b1 && !memcmp(b1, blk, 768 * 4096),
				      "packet 1 RAW crossing non-contiguous extents exact");
				free(b1);
			}
			free(blk);
		}
		/* Packet 2: leading DONT_CARE 2048 blocks (8 MiB) + RAW 4 blocks at 8 MiB. */
		{
			struct sw w;
			uint8_t small[16384];
			uint8_t *pkt2;
			uint32_t out_sz;
			uint8_t *b0, *b8;

			memset(small, 0x7E, sizeof(small));
			sw_init(&w, 4096, 2560, 28);
			sw_skip(&w, 2048);
			sw_raw(&w, small, 4);
			pkt2 = sw_finish(&w, &out_sz);
			direct_flash("frag", pkt2, out_sz);
			free(pkt2);

			b8 = fetch_bytes("frag", 0x800000, 0x4000);
			CHECK(b8 && !memcmp(b8, small, 0x4000), "packet 2 RAW landed at absolute 8 MiB block offset");
			free(b8);
			b0 = fetch_bytes("frag", 0, 0x4000);
			if (b0) {
				uint32_t j, match0 = 1;
				for (j = 0; j < 0x4000; j++) {
					uint8_t want = (uint8_t)((j >> 12) ^ (j & 0xff) ^ 0x33);
					if (b0[j] != want) { match0 = 0; break; }
				}
				CHECK(match0, "offset 0 NOT overwritten by packet 2 (leading DONT_CARE worked)");
				free(b0);
			}
		}
	}
	wire_delete("blocker");
	wire_delete("frag");

	/* Malformed sparse must FAIL cleanly with logical partition target. */
	wire_create("sparse_err", 16ULL * 1024 * 1024);
	{
		struct sw w;
		uint32_t ssz = 0;
		uint8_t *sp;

		sw_init(&w, 4096, 64, 28);
		sw_skip(&w, 4);
		sp = sw_finish(&w, &ssz);
		{
			uint32_t bad_ts = 0x100000; /* claims 1 MiB chunk, file only ~40 bytes */
			memcpy(sp + 28 + 8, &bad_ts, 4);
		}
		g_download_base = sp; g_download_size = ssz;
		CHECK(host_expect_fail("flash:sparse_err"), "malformed sparse total_sz rejected FAIL");
		g_download_base = NULL; g_download_size = 0;
		free(sp);
	}
	{
		struct sw w;
		uint32_t ssz;
		uint8_t *sp, *before, *after;

		before = fetch_bytes("sparse_err", 0, 4096);
		sw_init(&w, 4096, 8192, 28);
		sw_fill(&w, 0xcafef00d, 1);
		sw_skip(&w, 8191);
		sp = sw_finish(&w, &ssz);
		g_download_base = sp;
		g_download_size = ssz - 1;
		CHECK(host_expect_fail("flash:sparse_err"), "late truncation rejected");
		g_download_size = 8;
		CHECK(host_expect_fail("flash:sparse_err"), "short header not treated as raw");
		g_download_base = NULL; g_download_size = 0;
		CHECK(getvar_partition_size("sparse_err") == 16ULL * 1024 * 1024, "no resize on invalid sparse");
		after = fetch_bytes("sparse_err", 0, 4096);
		CHECK(before && after && !memcmp(before, after, 4096), "no partial fill on invalid sparse");
		free(sp); free(before); free(after);
	}
	wire_delete("sparse_err");

	/* Mid-fetch failure (host stopped reading or USB error) must abort stream without
	 * trailing frames and keep the command loop listening (not STATE_ERROR offline). */
	{
		char r2[128];
		/* (a) host stops reading: write times out at frame 20 */
		fastboot_state = STATE_COMMAND;
		g_timeout_usb_at_msg = 20;
		g_fail_usb_at_msg = -1;
		int alive1 = host_loop_step("fetch:expdb:0x0:0x1000000");
		g_timeout_usb_at_msg = -1;
		CHECK(alive1 && fastboot_state == STATE_COMPLETE,
		      "mid-fetch host-timeout abort keeps session alive (state=%u)", fastboot_state);
		CHECK(g_nmsg <= 21, "timeout abort stops immediately at failed write with no extra frames (nmsg=%d)", g_nmsg);
		/* host sent next command: its reply is clean and starts at frame 0 */
		CHECK(host_loop_step("getvar:is-logical:system") == 1, "loop continues after timeout-aborted fetch");
		CHECK(g_nmsg >= 1 && !strcmp(status_kind(g_nmsg - 1, r2, sizeof(r2)), "OKAY") && !strcmp(r2, "yes"),
		      "next command after timeout-aborted fetch answered cleanly (last=%s %s)",
		      g_nmsg >= 1 ? "yes" : "none", r2);

		/* (b) hard USB transaction failure mid-fetch at frame 50 */
		fastboot_state = STATE_COMMAND;
		g_fail_usb_at_msg = 50;
		g_timeout_usb_at_msg = -1;
		int alive2 = host_loop_step("fetch:expdb:0x0:0x1000000");
		g_fail_usb_at_msg = -1;
		CHECK(alive2 && fastboot_state == STATE_COMPLETE,
		      "mid-fetch hard USB failure abort keeps session alive without STATE_ERROR (state=%u)",
		      fastboot_state);
		CHECK(g_nmsg <= 51, "hard-fail abort stops immediately with no trailing FAIL/OKAY (nmsg=%d)", g_nmsg);
		CHECK(host_loop_step("getvar:is-logical:system") == 1, "loop continues after hard-fail fetch");
		CHECK(g_nmsg >= 1 && !strcmp(status_kind(g_nmsg - 1, r2, sizeof(r2)), "OKAY") && !strcmp(r2, "yes"),
		      "next command after hard-fail fetch answered cleanly (last=%s)", r2);
	}

	/* Standard AOSP sparse CRC chunk (total_sz = 16) + bare CRC (12) compatibility. */
	wire_create("crc_p", 16ULL * 1024 * 1024);
	{
		struct sw w;
		uint8_t a[4 * 4096], b[4 * 4096];
		uint8_t *sp, *got, *want;
		uint32_t ssz = 0, i;

		for (i = 0; i < sizeof(a); i++) a[i] = (uint8_t)(i * 3 + 1);
		for (i = 0; i < sizeof(b); i++) b[i] = (uint8_t)(i * 7 + 2);

		sw_init(&w, 4096, 12, 28);
		sw_raw(&w, a, 4);
		sw_crc(&w, 16); /* standard AOSP 4-byte CRC32 payload */
		sw_fill(&w, 0xA1B2C3D4U, 4);
		sw_crc(&w, 12); /* bare 12-byte header */
		sw_raw(&w, b, 4);
		sp = sw_finish(&w, &ssz);
		direct_flash("crc_p", sp, ssz);
		free(sp);

		want = (uint8_t *)calloc(1, 12 * 4096);
		memcpy(want, a, sizeof(a));
		for (i = 0; i < 4 * 4096 / 4; i++)
			((uint32_t *)(want + 4 * 4096))[i] = 0xA1B2C3D4U;
		memcpy(want + 8 * 4096, b, sizeof(b));
		got = fetch_bytes("crc_p", 0, 12 * 4096);
		CHECK(got && !memcmp(got, want, 12 * 4096),
		      "sparse RAW + CRC(16) + FILL + CRC(12) + RAW places blocks accurately");
		free(got);
		free(want);

		/* Bogus CRC total_sz (20) and nonzero chunk_sz still rejected FAIL */
		sw_init(&w, 4096, 4, 28);
		sw_crc(&w, 20);
		sp = sw_finish(&w, &ssz);
		g_download_base = sp; g_download_size = ssz;
		CHECK(host_expect_fail("flash:crc_p"), "CRC total_sz=20 rejected FAIL");
		g_download_base = NULL; g_download_size = 0;
		free(sp);

		sw_init(&w, 4096, 4, 28);
		sw_crc_ex(&w, 1, 16);
		sp = sw_finish(&w, &ssz);
		g_download_base = sp; g_download_size = ssz;
		CHECK(host_expect_fail("flash:crc_p"), "CRC chunk_sz!=0 rejected FAIL");
		g_download_base = NULL; g_download_size = 0;
		free(sp);
	}
	wire_delete("crc_p");

	/* Logical erase must write exact zeros across every byte (multi-extent, non-64KiB tail). */
	{
		wire_create("er_a", 2ULL * 1024 * 1024);
		wire_create("er_gap", 6ULL * 1024 * 1024);
		wire_resize("er_a", 10ULL * 1024 * 1024 + 8192);
		{
			uint64_t esz = getvar_partition_size("er_a");
			uint32_t fill_sz = (uint32_t)esz;
			uint8_t *fill = (uint8_t *)malloc(fill_sz);
			uint8_t *back;

			memset(fill, 0xA5, fill_sz);
			direct_flash("er_a", fill, fill_sz);
			free(fill);
			host_expect_okay("erase:er_a", reply, sizeof(reply));
			back = fetch_bytes("er_a", 0, esz);
			int bad_nz = 0;
			if (back) {
				for (uint64_t i = 0; i < esz; i++) {
					if (back[i] != 0) { bad_nz = 1; break; }
				}
			}
			CHECK(back && !bad_nz, "logical erase zeroes all 0x%llx bytes (multi-extent exact)",
			      (unsigned long long)esz);
			free(back);
		}
		wire_delete("er_a");
		wire_delete("er_gap");
	}

	/* Custom sparse file_hdr_sz=64 RAW+FILL+SKIP verification on clean layout. */
	wire_create("sp64", 16ULL * 1024 * 1024);
	{
		struct sw w;
		uint32_t ssz = 0, total_blks = 128;
		uint8_t *sp, *got, *want, *pre;

		/* Snapshot before flash: DONT_CARE and uncovered tail blocks must stay unchanged. */
		pre = fetch_bytes("sp64", 0, (uint64_t)total_blks * 4096);
		CHECK(pre != NULL, "pre-flash snapshot of sp64");

		uint8_t *blk_a = (uint8_t *)malloc(16 * 4096);
		uint8_t *blk_b = (uint8_t *)malloc(32 * 4096);

		for (uint32_t i = 0; i < 16 * 4096; i++) blk_a[i] = (uint8_t)((i & 4095) ^ 0x5A);
		for (uint32_t i = 0; i < 32 * 4096; i++) blk_b[i] = (uint8_t)(255 - (i & 0xff));

		sw_init(&w, 4096, total_blks, 64);
		sw_raw(&w, blk_a, 16);
		sw_skip(&w, 8);
		sw_fill(&w, 0x11223344, 16);
		sw_raw(&w, blk_b, 32);
		sp = sw_finish(&w, &ssz);
		host_flash_like_fastboot("sp64", sp, ssz, (uint64_t)total_blks * 4096);
		free(sp);

		got = fetch_bytes("sp64", 0, (uint64_t)total_blks * 4096);
		want = pre ? pre : (uint8_t *)calloc(1, (size_t)total_blks * 4096);
		if (got && want) {
			uint32_t b;
			for (b = 0; b < 16; b++) memcpy(want + b * 4096, blk_a + b * 4096, 4096);
			for (b = 24; b < 40; b++) {
				uint32_t *p32 = (uint32_t *)(want + b * 4096);
				for (uint32_t i = 0; i < 1024; i++) p32[i] = 0x11223344;
			}
			for (b = 40; b < 72; b++) memcpy(want + b * 4096, blk_b + (b - 40) * 4096, 4096);
			CHECK(!memcmp(got, want, (size_t)total_blks * 4096),
			      "sparse RAW+DONT_CARE+FILL+RAW exact with file_hdr_sz=64 (DONT_CARE untouched)");
		}
		free(blk_a);
		free(blk_b);
		free(got);
		free(want);
	}
	wire_delete("sp64");

	/* 6. Raw image larger than logical partition -> auto-resize, unaligned tail. */
	wire_create("rawgrow", 1024 * 1024);
	{
		uint32_t rsz = 3 * 1024 * 1024 + 1234;
		uint8_t *raw = (uint8_t *)malloc(rsz);
		uint32_t i;
		uint8_t *b1, *b2;

		for (i = 0; i < rsz; i++) raw[i] = (uint8_t)(i * 13 + 7);
		host_flash_like_fastboot("rawgrow", raw, rsz, rsz);
		CHECK(getvar_partition_size("rawgrow") >= rsz, "raw flash auto-grew logical partition");
		b1 = fetch_bytes("rawgrow", 0, 0x4000);
		CHECK(b1 && !memcmp(b1, raw, 0x4000), "raw flash head matches");
		free(b1);
		b2 = fetch_bytes("rawgrow", rsz - 61, 61);
		CHECK(b2 && !memcmp(b2, raw + rsz - 61, 61), "raw flash unaligned tail matches");
		free(b2);
		free(raw);
	}
	wire_delete("rawgrow");

	/* 7. Slot _b resolution and isolation. */
	reset_env();
	g_suffix = "_b";
	CHECK(getvar_is_logical("system") == 1, "_b is-logical:system yes");
	CHECK(getvar_partition_size("system") == 7232032ULL * 1024, "_b partition-size:system = system_b in slot 1");
	CHECK(getvar_partition_size("system_a") == 7709960ULL * 1024, "explicit system_a -> slot 0 in _b mode");
	g_suffix = "_a";
	CHECK(getvar_partition_size("system") == 7709960ULL * 1024, "back to _a slot");

	/* 8. Group cap enforcement and slot isolation on disk. */
	CHECK(host_expect_fail("resize-logical-partition:system_a:20000000000"), "group cap resize rejected");
	CHECK(getvar_partition_size("system_a") == 7709960ULL * 1024, "failed resize leaves size unchanged");

	CHECK(host_expect_fail("create-logical-partition:persist_test:4194304"),
	      "packed slot 0 create persist_test NOSPACE fails cleanly");
	{
		/* Use mock clean slot 0 to verify persistent create & slot 1 untouched. */
		uint32_t tsz;
		memcpy(&tsz, g_fixture + 0x23000 + 44, 4);
		super_rw(0x3000, g_fixture + 0x23000, 256 + tsz, 1);
		super_rw(0x33000, g_fixture + 0x23000, 256 + tsz, 1);
		wire_create("persist_test", 8ULL * 1024 * 1024);
		{
			FILE *out = fopen("mock_super_first1m_after.bin", "wb");
			if (out) {
				unsigned char *head = (unsigned char *)malloc(1 << 20);
				super_rw(0, head, 1 << 20, 0);
				fwrite(head, 1, 1 << 20, out);
				free(head);
				fclose(out);
			}
		}
		{
			struct lp_io io = mock_lp_io();
			struct lp_geometry g;
			struct lp_metadata md;

			lp_geometry_read(&io, &g);
			CHECK(lp_metadata_read(&io, &g, 1, &md) == LP_ERR_OK &&
			      lp_find_partition(&md, "system_b") != NULL &&
			      lp_partition_size(&md, lp_find_partition(&md, "system_b")) == 7232032ULL * 1024,
			      "slot 1 system_b unchanged after slot 0 create");
			CHECK(lp_metadata_read(&io, &g, 0, &md) == LP_ERR_OK &&
			      lp_find_partition(&md, "persist_test") != NULL &&
			      lp_partition_size(&md, lp_find_partition(&md, "persist_test")) == 8ULL * 1024 * 1024,
			      "persist_test present and sized after reload from disk");
		}
	}

	printf("%d checks, %d failures\n", checks, failures);
	return failures ? 1 : 0;
}
