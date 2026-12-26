/*
 * lp_sha256.c - SHA-256 (FIPS 180-4) for the liblp metadata checksums.
 *
 * Small table-driven implementation; liblp only needs short one-shot hashes
 * (a 256-byte header and at most a few KiB of tables).
 */
#include <string.h>

#include "lp_lite.h"

struct lp_sha256_ctx {
	uint32_t h[8];
	uint64_t total;
	uint8_t buf[64];
	uint32_t buflen;
};

static const uint32_t lp_sha256_k[64] = {
	0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
	0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
	0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
	0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
	0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
	0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
	0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
	0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

static inline uint32_t lp_ror(uint32_t x, int n)
{
	return (x >> n) | (x << (32 - n));
}

static void lp_sha256_block(struct lp_sha256_ctx *c, const uint8_t *p)
{
	uint32_t w[64], a, b, cc, d, e, f, g, h;
	int i;

	for (i = 0; i < 16; i++)
		w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 |
		       (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
	for (; i < 64; i++) {
		uint32_t s0 = lp_ror(w[i - 15], 7) ^ lp_ror(w[i - 15], 18) ^ (w[i - 15] >> 3);
		uint32_t s1 = lp_ror(w[i - 2], 17) ^ lp_ror(w[i - 2], 19) ^ (w[i - 2] >> 10);

		w[i] = w[i - 16] + s0 + w[i - 7] + s1;
	}
	a = c->h[0];
	b = c->h[1];
	cc = c->h[2];
	d = c->h[3];
	e = c->h[4];
	f = c->h[5];
	g = c->h[6];
	h = c->h[7];
	for (i = 0; i < 64; i++) {
		uint32_t s1 = lp_ror(e, 6) ^ lp_ror(e, 11) ^ lp_ror(e, 25);
		uint32_t ch = (e & f) ^ (~e & g);
		uint32_t t1 = h + s1 + ch + lp_sha256_k[i] + w[i];
		uint32_t s0 = lp_ror(a, 2) ^ lp_ror(a, 13) ^ lp_ror(a, 22);
		uint32_t maj = (a & b) ^ (a & cc) ^ (b & cc);
		uint32_t t2 = s0 + maj;

		h = g;
		g = f;
		f = e;
		e = d + t1;
		d = cc;
		cc = b;
		b = a;
		a = t1 + t2;
	}
	c->h[0] += a;
	c->h[1] += b;
	c->h[2] += cc;
	c->h[3] += d;
	c->h[4] += e;
	c->h[5] += f;
	c->h[6] += g;
	c->h[7] += h;
}

static void lp_sha256_init(struct lp_sha256_ctx *c)
{
	c->h[0] = 0x6a09e667;
	c->h[1] = 0xbb67ae85;
	c->h[2] = 0x3c6ef372;
	c->h[3] = 0xa54ff53a;
	c->h[4] = 0x510e527f;
	c->h[5] = 0x9b05688c;
	c->h[6] = 0x1f83d9ab;
	c->h[7] = 0x5be0cd19;
	c->total = 0;
	c->buflen = 0;
}

static void lp_sha256_update(struct lp_sha256_ctx *c, const uint8_t *p, uint32_t len)
{
	c->total += len;
	while (len) {
		uint32_t n = 64 - c->buflen;

		if (n > len)
			n = len;
		memcpy(c->buf + c->buflen, p, n);
		c->buflen += n;
		p += n;
		len -= n;
		if (c->buflen == 64) {
			lp_sha256_block(c, c->buf);
			c->buflen = 0;
		}
	}
}

static void lp_sha256_final(struct lp_sha256_ctx *c, uint8_t out[32])
{
	uint64_t bits = c->total * 8;
	uint8_t pad = 0x80;
	uint8_t zero = 0;
	int i;

	lp_sha256_update(c, &pad, 1);
	while (c->buflen != 56)
		lp_sha256_update(c, &zero, 1);
	for (i = 7; i >= 0; i--) {
		uint8_t b = bits >> (8 * i);

		lp_sha256_update(c, &b, 1);
	}
	for (i = 0; i < 8; i++) {
		out[4 * i] = c->h[i] >> 24;
		out[4 * i + 1] = c->h[i] >> 16;
		out[4 * i + 2] = c->h[i] >> 8;
		out[4 * i + 3] = c->h[i];
	}
}

void lp_sha256(const uint8_t *data, uint32_t len, uint8_t out[32])
{
	struct lp_sha256_ctx ctx;

	lp_sha256_init(&ctx);
	lp_sha256_update(&ctx, data, len);
	lp_sha256_final(&ctx, out);
}
