/* SPDX-License-Identifier: GPL-2.0-only */
/* Lifox portable security core: AEAD, heteromorphic envelope, signatures,
 * integrity and stream/file/string adapters.  Freestanding friendly. */
#if !defined(LIFOX_FREESTANDING) && !defined(LIFOX_KERNEL) && !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L
#endif
#include "lifox_aead.h"

#define LFX_U64_MAX (~(uint64_t)0)
#define LFX_U32_MAX (~(uint32_t)0)

#if !defined(LIFOX_FREESTANDING) && !defined(LIFOX_KERNEL)
#include <stdio.h>
#ifdef _WIN32
#include <windows.h>
#include <io.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif
#endif

#define LFX_HETERO_MAGIC 0x4858464cu /* "LFXH" little endian */
static int lfx_size_add(size_t a, size_t b, size_t *out);

#define LFX_GENERIC_MAGIC 0x4758464cu /* "LFXG" little endian */
#define LFX_MAX_IO (16u * 1024u * 1024u)

static void s_copy(void *dst, const void *src, size_t n)
{
	uint8_t *d = (uint8_t *)dst;
	const uint8_t *s = (const uint8_t *)src;

	while (n--)
		*d++ = *s++;
}

static void s_zero(void *dst, size_t n)
{
	uint8_t *d = (uint8_t *)dst;

	while (n--)
		*d++ = 0;
}

static uint32_t s_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t s_le64(const uint8_t *p)
{
	return (uint64_t)s_le32(p) | ((uint64_t)s_le32(p + 4) << 32);
}

static void s_put32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
	p[2] = (uint8_t)(v >> 16);
	p[3] = (uint8_t)(v >> 24);
}

static void s_put64(uint8_t *p, uint64_t v)
{
	s_put32(p, (uint32_t)v);
	s_put32(p + 4, (uint32_t)(v >> 32));
}

/* ---------------- Allocator ---------------- */
#ifdef LIFOX_KERNEL
#include <linux/slab.h>
static void *default_alloc(size_t n) { return kmalloc(n ? n : 1, GFP_ATOMIC); }
static void default_free(void *p) { kfree(p); }
#elif !defined(LIFOX_FREESTANDING)
#include <stdlib.h>
static void *default_alloc(size_t n) { return malloc(n ? n : 1); }
static void default_free(void *p) { free(p); }
#else
static void *default_alloc(size_t n) { (void)n; return NULL; }
static void default_free(void *p) { (void)p; }
#endif
static lifox_alloc_fn lfx_alloc = default_alloc;
static lifox_free_fn lfx_free = default_free;

int lifox_security_set_allocator(lifox_alloc_fn a, lifox_free_fn f)
{
	if (!a != !f)
		return LIFOX_ERR_ARG;
	if (!a) {
		lfx_alloc = default_alloc;
		lfx_free = default_free;
	} else {
		lfx_alloc = a;
		lfx_free = f;
	}
	return LIFOX_OK;
}

void *lifox_alloc(size_t n)
{
	return lfx_alloc ? lfx_alloc(n) : NULL;
}

void lifox_free(void *p)
{
	if (lfx_free)
		lfx_free(p);
}

/* XChaCha20 construction: HChaCha20(key, nonce[0..15]) and
 * RFC 8439 nonce = zero32 || nonce[16..23]. */
static void xchacha_params(const uint8_t key[32], const uint8_t nonce[24],
			   uint8_t subkey[32], uint8_t out12[12])
{
	lifox_hchacha20(key, nonce, subkey);
	s_zero(out12, 12);
	s_copy(out12 + 4, nonce + 16, 8);
}

/* ---------------- Poly1305 ---------------- */
typedef struct {
	uint32_t r[5];
	uint32_t h[5];
	uint32_t pad[4];
	uint8_t buffer[16];
	size_t used;
} poly1305_state;

static void poly1305_init(poly1305_state *st, const uint8_t key[32])
{
	st->r[0] = (s_le32(key + 0)) & 0x3ffffffu;
	st->r[1] = (s_le32(key + 3) >> 2) & 0x3ffff03u;
	st->r[2] = (s_le32(key + 6) >> 4) & 0x3ffc0ffu;
	st->r[3] = (s_le32(key + 9) >> 6) & 0x3f03fffu;
	st->r[4] = (s_le32(key + 12) >> 8) & 0x00fffffu;
	st->h[0] = st->h[1] = st->h[2] = st->h[3] = st->h[4] = 0;
	st->pad[0] = s_le32(key + 16);
	st->pad[1] = s_le32(key + 20);
	st->pad[2] = s_le32(key + 24);
	st->pad[3] = s_le32(key + 28);
	st->used = 0;
}

static void poly1305_blocks(poly1305_state *st, const uint8_t *m, size_t bytes,
			    int add_one)
{
	uint32_t h0 = st->h[0], h1 = st->h[1], h2 = st->h[2];
	uint32_t h3 = st->h[3], h4 = st->h[4];
	uint32_t r0 = st->r[0], r1 = st->r[1], r2 = st->r[2];
	uint32_t r3 = st->r[3], r4 = st->r[4];

	while (bytes >= 16) {
		uint64_t d0, d1, d2, d3, d4;
		uint32_t c;

		h0 += (s_le32(m + 0)) & 0x3ffffffu;
		h1 += (s_le32(m + 3) >> 2) & 0x3ffffffu;
		h2 += (s_le32(m + 6) >> 4) & 0x3ffffffu;
		h3 += (s_le32(m + 9) >> 6) & 0x3ffffffu;
		h4 += (s_le32(m + 12) >> 8);
		if (add_one)
			h4 += 1u << 24;

		d0 = (uint64_t)h0 * r0 + (uint64_t)h1 * (r4 * 5) +
		     (uint64_t)h2 * (r3 * 5) + (uint64_t)h3 * (r2 * 5) +
		     (uint64_t)h4 * (r1 * 5);
		d1 = (uint64_t)h0 * r1 + (uint64_t)h1 * r0 +
		     (uint64_t)h2 * (r4 * 5) + (uint64_t)h3 * (r3 * 5) +
		     (uint64_t)h4 * (r2 * 5);
		d2 = (uint64_t)h0 * r2 + (uint64_t)h1 * r1 +
		     (uint64_t)h2 * r0 + (uint64_t)h3 * (r4 * 5) +
		     (uint64_t)h4 * (r3 * 5);
		d3 = (uint64_t)h0 * r3 + (uint64_t)h1 * r2 +
		     (uint64_t)h2 * r1 + (uint64_t)h3 * r0 +
		     (uint64_t)h4 * (r4 * 5);
		d4 = (uint64_t)h0 * r4 + (uint64_t)h1 * r3 +
		     (uint64_t)h2 * r2 + (uint64_t)h3 * r1 +
		     (uint64_t)h4 * r0;

		c = (uint32_t)(d0 >> 26); h0 = (uint32_t)d0 & 0x3ffffffu;
		d1 += c; c = (uint32_t)(d1 >> 26); h1 = (uint32_t)d1 & 0x3ffffffu;
		d2 += c; c = (uint32_t)(d2 >> 26); h2 = (uint32_t)d2 & 0x3ffffffu;
		d3 += c; c = (uint32_t)(d3 >> 26); h3 = (uint32_t)d3 & 0x3ffffffu;
		d4 += c; c = (uint32_t)(d4 >> 26); h4 = (uint32_t)d4 & 0x3ffffffu;
		h0 += c * 5; c = h0 >> 26; h0 &= 0x3ffffffu; h1 += c;

		m += 16;
		bytes -= 16;
	}
	st->h[0] = h0; st->h[1] = h1; st->h[2] = h2;
	st->h[3] = h3; st->h[4] = h4;
}

static void poly1305_mac(const uint8_t key[32], const uint8_t *msg,
			 size_t len, uint8_t tag[16])
{
	poly1305_state st;
	uint8_t block[16];
	uint32_t h0, h1, h2, h3, h4, c, g0, g1, g2, g3, g4, mask;
	uint32_t w0, w1, w2, w3;
	uint64_t f;

	poly1305_init(&st, key);
	poly1305_blocks(&st, msg, len & ~(size_t)15, 1);
	if (len & 15) {
		size_t rem = len & 15;

		s_zero(block, sizeof(block));
		s_copy(block, msg + (len & ~(size_t)15), rem);
		block[rem] = 1;
		poly1305_blocks(&st, block, 16, 0);
	}

	h0 = st.h[0]; h1 = st.h[1]; h2 = st.h[2]; h3 = st.h[3]; h4 = st.h[4];

	c = h1 >> 26; h1 &= 0x3ffffffu;
	h2 += c; c = h2 >> 26; h2 &= 0x3ffffffu;
	h3 += c; c = h3 >> 26; h3 &= 0x3ffffffu;
	h4 += c; c = h4 >> 26; h4 &= 0x3ffffffu;
	h0 += c * 5; c = h0 >> 26; h0 &= 0x3ffffffu; h1 += c;

	g0 = h0 + 5; c = g0 >> 26; g0 &= 0x3ffffffu;
	g1 = h1 + c; c = g1 >> 26; g1 &= 0x3ffffffu;
	g2 = h2 + c; c = g2 >> 26; g2 &= 0x3ffffffu;
	g3 = h3 + c; c = g3 >> 26; g3 &= 0x3ffffffu;
	g4 = h4 + c - (1u << 26);

	mask = (g4 >> 31) - 1u;
	g0 &= mask; g1 &= mask; g2 &= mask; g3 &= mask; g4 &= mask;
	mask = ~mask;
	h0 &= mask; h1 &= mask; h2 &= mask; h3 &= mask; h4 &= mask;
	h0 |= g0; h1 |= g1; h2 |= g2; h3 |= g3; h4 |= g4;

	w0 = (h0 | (h1 << 26)) & 0xffffffffu;
	w1 = ((h1 >> 6) | (h2 << 20)) & 0xffffffffu;
	w2 = ((h2 >> 12) | (h3 << 14)) & 0xffffffffu;
	w3 = ((h3 >> 18) | (h4 << 8)) & 0xffffffffu;
	f = (uint64_t)w0 + st.pad[0];
	s_put32(tag + 0, (uint32_t)f);
	f = (uint64_t)w1 + st.pad[1] + (f >> 32);
	s_put32(tag + 4, (uint32_t)f);
	f = (uint64_t)w2 + st.pad[2] + (f >> 32);
	s_put32(tag + 8, (uint32_t)f);
	f = (uint64_t)w3 + st.pad[3] + (f >> 32);
	s_put32(tag + 12, (uint32_t)f);

	lifox_secure_zero(&st, sizeof(st));
	lifox_secure_zero(block, sizeof(block));
}

/* ---------------- Incremental Poly1305 and AEAD ---------------- */
static void poly1305_update(poly1305_state *st, const uint8_t *m, size_t len)
{
	if (!len)
		return;
	if (st->used) {
		size_t take = 16 - st->used;

		if (take > len)
			take = len;
		s_copy(st->buffer + st->used, m, take);
		st->used += take;
		m += take;
		len -= take;
		if (st->used == 16) {
			poly1305_blocks(st, st->buffer, 16, 1);
			st->used = 0;
		}
	}
	if (len >= 16) {
		size_t blocks = len & ~(size_t)15;

		poly1305_blocks(st, m, blocks, 1);
		m += blocks;
		len -= blocks;
	}
	if (len) {
		s_copy(st->buffer, m, len);
		st->used = len;
	}
}

static void poly1305_final(poly1305_state *st, uint8_t tag[16])
{
	uint8_t block[16];
	uint32_t h0, h1, h2, h3, h4, c;
	uint32_t g0, g1, g2, g3, g4, mask;
	uint32_t w0, w1, w2, w3;
	uint64_t f;

	if (st->used) {
		s_zero(block, sizeof(block));
		s_copy(block, st->buffer, st->used);
		block[st->used] = 1;
		poly1305_blocks(st, block, 16, 0);
	}
	h0 = st->h[0]; h1 = st->h[1]; h2 = st->h[2];
	h3 = st->h[3]; h4 = st->h[4];
	c = h1 >> 26; h1 &= 0x3ffffffu;
	h2 += c; c = h2 >> 26; h2 &= 0x3ffffffu;
	h3 += c; c = h3 >> 26; h3 &= 0x3ffffffu;
	h4 += c; c = h4 >> 26; h4 &= 0x3ffffffu;
	h0 += c * 5; c = h0 >> 26; h0 &= 0x3ffffffu; h1 += c;
	g0 = h0 + 5; c = g0 >> 26; g0 &= 0x3ffffffu;
	g1 = h1 + c; c = g1 >> 26; g1 &= 0x3ffffffu;
	g2 = h2 + c; c = g2 >> 26; g2 &= 0x3ffffffu;
	g3 = h3 + c; c = g3 >> 26; g3 &= 0x3ffffffu;
	g4 = h4 + c - (1u << 26);
	mask = (g4 >> 31) - 1u;
	g0 &= mask; g1 &= mask; g2 &= mask; g3 &= mask; g4 &= mask;
	mask = ~mask;
	h0 &= mask; h1 &= mask; h2 &= mask; h3 &= mask; h4 &= mask;
	h0 |= g0; h1 |= g1; h2 |= g2; h3 |= g3; h4 |= g4;
	w0 = (h0 | (h1 << 26)) & 0xffffffffu;
	w1 = ((h1 >> 6) | (h2 << 20)) & 0xffffffffu;
	w2 = ((h2 >> 12) | (h3 << 14)) & 0xffffffffu;
	w3 = ((h3 >> 18) | (h4 << 8)) & 0xffffffffu;
	f = (uint64_t)w0 + st->pad[0];
	s_put32(tag, (uint32_t)f);
	f = (uint64_t)w1 + st->pad[1] + (f >> 32);
	s_put32(tag + 4, (uint32_t)f);
	f = (uint64_t)w2 + st->pad[2] + (f >> 32);
	s_put32(tag + 8, (uint32_t)f);
	f = (uint64_t)w3 + st->pad[3] + (f >> 32);
	s_put32(tag + 12, (uint32_t)f);
	lifox_secure_zero(block, sizeof(block));
	lifox_secure_zero(st, sizeof(*st));
}

int lifox_poly1305(const uint8_t key[32], const uint8_t *msg, size_t len,
		   uint8_t tag[16])
{
	poly1305_state st;

	if (!key || (!msg && len) || !tag)
		return LIFOX_ERR_ARG;
	poly1305_init(&st, key);
	poly1305_update(&st, msg, len);
	poly1305_final(&st, tag);
	return LIFOX_OK;
}

typedef struct {
	const uint8_t *data;
	size_t len;
} lfx_segment;

static int aead_tag(const uint8_t otk[32], const lfx_segment *ads,
		    size_t ad_count, const uint8_t *ct, size_t ctlen,
		    uint8_t tag[16])
{
	poly1305_state st;
	uint8_t zeros[16] = { 0 }, lengths[16];
	uint64_t adlen = 0;
	size_t i;

	if ((!ct && ctlen) || ad_count > 8)
		return LIFOX_ERR_ARG;
	for (i = 0; i < ad_count; i++) {
		if ((!ads[i].data && ads[i].len) ||
		    (uint64_t)ads[i].len > LFX_U64_MAX - adlen)
			return LIFOX_ERR_ARG;
		adlen += (uint64_t)ads[i].len;
	}
	poly1305_init(&st, otk);
	for (i = 0; i < ad_count; i++)
		poly1305_update(&st, ads[i].data, ads[i].len);
	poly1305_update(&st, zeros, (size_t)((16u - (adlen & 15u)) & 15u));
	poly1305_update(&st, ct, ctlen);
	poly1305_update(&st, zeros, (size_t)((16u - (ctlen & 15u)) & 15u));
	s_put64(lengths, adlen);
	s_put64(lengths + 8, (uint64_t)ctlen);
	poly1305_update(&st, lengths, sizeof(lengths));
	poly1305_final(&st, tag);
	return LIFOX_OK;
}

static int aead_crypt(const uint8_t key[32], const uint8_t nonce[24],
		      const lfx_segment *ads, size_t ad_count,
		      const uint8_t *in, size_t len, uint8_t *out,
		      uint8_t tag_out[16], const uint8_t tag_in[16], int decrypt)
{
	uint8_t subkey[32], n12[12], block[64], otk[32], expect[16];
	int rc;

	if (!key || !nonce || (!in && len) || (!out && len) ||
	    (decrypt && !tag_in) || (!decrypt && !tag_out))
		return LIFOX_ERR_ARG;
	xchacha_params(key, nonce, subkey, n12);
	lifox_chacha20_block(subkey, 0, n12, block);
	s_copy(otk, block, 32);
	if (decrypt) {
		rc = aead_tag(otk, ads, ad_count, in, len, expect);
		if (!rc && lifox_consttime_compare(expect, tag_in, 16))
			rc = LIFOX_ERR_AUTH;
		if (!rc && lifox_chacha20_xor(subkey, 1, n12, in, out, len))
			rc = LIFOX_ERR_LIMIT;
	} else {
		rc = aead_tag(otk, ads, ad_count, NULL, 0, expect);
		if (rc) {
			/* Validate AD lengths before modifying the output. */
		} else if (lifox_chacha20_xor(subkey, 1, n12, in, out, len)) {
			rc = LIFOX_ERR_LIMIT;
		} else {
			rc = aead_tag(otk, ads, ad_count, out, len, tag_out);
		}
	}
	lifox_secure_zero(subkey, sizeof(subkey));
	lifox_secure_zero(n12, sizeof(n12));
	lifox_secure_zero(block, sizeof(block));
	lifox_secure_zero(otk, sizeof(otk));
	lifox_secure_zero(expect, sizeof(expect));
	return rc;
}

int lifox_aead_encrypt(const uint8_t key[32], const uint8_t nonce[24],
		       const uint8_t *ad, size_t adlen,
		       const uint8_t *pt, size_t ptlen,
		       uint8_t *ct, uint8_t tag[16])
{
	lfx_segment seg = { ad, adlen };

	return aead_crypt(key, nonce, &seg, 1, pt, ptlen, ct, tag, NULL, 0);
}

int lifox_aead_decrypt(const uint8_t key[32], const uint8_t nonce[24],
		       const uint8_t *ad, size_t adlen,
		       const uint8_t *ct, size_t ctlen,
		       const uint8_t tag[16], uint8_t *pt)
{
	lfx_segment seg = { ad, adlen };

	return aead_crypt(key, nonce, &seg, 1, ct, ctlen, pt, NULL, tag, 1);
}

/* ---------------- HMAC-SHA256 ---------------- */
void lifox_hmac_sha256(const uint8_t *key, size_t keylen,
		       const uint8_t *data, size_t len, uint8_t out[32])
{
	uint8_t k[64], pad[64], inner[32], cat[64 + 32];
	lifox_sha256_ctx c;
	unsigned i;

	s_zero(k, sizeof(k));
	if (keylen > 64)
		lifox_sha256(key, keylen, k);
	else
		s_copy(k, key, keylen);

	for (i = 0; i < 64; i++)
		pad[i] = k[i] ^ 0x36;
	lifox_sha256_init(&c);
	lifox_sha256_update(&c, pad, 64);
	lifox_sha256_update(&c, data, len);
	lifox_sha256_final(&c, inner);

	for (i = 0; i < 64; i++)
		pad[i] = k[i] ^ 0x5c;
	s_copy(cat, pad, 64);
	s_copy(cat + 64, inner, 32);
	lifox_sha256(cat, 96, out);

	lifox_secure_zero(k, sizeof(k));
	lifox_secure_zero(pad, sizeof(pad));
	lifox_secure_zero(inner, sizeof(inner));
	lifox_secure_zero(cat, sizeof(cat));
}

/* ---------------- Heteromorphic payload ---------------- */
size_t lifox_hetero_payload_size(uint32_t blocks)
{
	if (!blocks || blocks > LIFOX_HETERO_MAX_BLOCKS)
		return 0;
	return 40u + ((blocks + 7u) / 8u) + (size_t)blocks * 8u +
	       (size_t)blocks * 64u;
}

static void hetero_keystream(const uint8_t key[32], const uint8_t n12[12],
			     uint32_t block, uint8_t out[64])
{
	lifox_chacha20_block(key, 0x1000u + block, n12, out);
}

static int hetero_parse(const uint8_t *p, size_t len, uint32_t *blocks,
			uint32_t *orig_len, uint32_t *mask_count,
			const uint8_t **nonce, const uint8_t **dom,
			const uint8_t **r, const uint8_t **ct)
{
	uint32_t b, expected;
	size_t bitmap, total;

	if (!p || len < 40 || s_le32(p) != LFX_HETERO_MAGIC || p[4] != 1)
		return LIFOX_ERR_FORMAT;
	if ((p[5] & ~(LIFOX_HETERO_ADD_ALL | LIFOX_HETERO_XOR_ALL)) ||
	    ((p[5] & LIFOX_HETERO_ADD_ALL) && (p[5] & LIFOX_HETERO_XOR_ALL)))
		return LIFOX_ERR_FORMAT;
	b = (uint32_t)p[6] | ((uint32_t)p[7] << 8);
	if (!b || b > LIFOX_HETERO_MAX_BLOCKS)
		return LIFOX_ERR_FORMAT;
	*orig_len = s_le32(p + 8);
	*mask_count = s_le32(p + 12);
	expected = *orig_len / 64u + (*orig_len % 64u != 0 ? 1u : 0u);
	if (!expected)
		expected = 1;
	if (*orig_len > (size_t)b * 64u || !*mask_count || b != expected)
		return LIFOX_ERR_FORMAT;
	bitmap = (b + 7u) / 8u;
	total = 40u + bitmap + (size_t)b * 8u + (size_t)b * 64u;
	if (len != total)
		return LIFOX_ERR_FORMAT;
	*blocks = b;
	*nonce = p + 16;
	*dom = p + 40;
	*r = p + 40 + bitmap;
	*ct = p + 40 + bitmap + (size_t)b * 8u;
	return 0;
}

int lifox_hetero_encode(const uint8_t key[32], const uint8_t nonce[24],
			const uint8_t *pt, size_t ptlen, uint32_t flags,
			uint8_t *payload, size_t cap, size_t *outlen)
{
	uint32_t blocks;
	uint8_t subkey[32], n12[12], seed[32], ks[64];
	lifox_tiler tiler;
	size_t need;
	unsigned i, j;

	if (!outlen)
		return LIFOX_ERR_ARG;
	*outlen = 0;
	if (!key || !nonce || (!pt && ptlen) || !payload)
		return LIFOX_ERR_ARG;
	if (ptlen > (size_t)LIFOX_HETERO_MAX_BLOCKS * 64u)
		return LIFOX_ERR_LIMIT;
	if ((flags & ~(LIFOX_HETERO_ADD_ALL | LIFOX_HETERO_XOR_ALL)) ||
	    ((flags & LIFOX_HETERO_ADD_ALL) && (flags & LIFOX_HETERO_XOR_ALL)))
		return LIFOX_ERR_ARG;
	blocks = (uint32_t)(ptlen / 64u + (ptlen % 64u != 0));
	if (!blocks)
		blocks = 1;
	need = lifox_hetero_payload_size(blocks);
	if (need > cap)
		return LIFOX_ERR_SPACE;

	s_zero(payload, need);
	s_put32(payload, LFX_HETERO_MAGIC);
	payload[4] = 1;
	payload[5] = (uint8_t)flags;
	payload[6] = (uint8_t)blocks;
	payload[7] = (uint8_t)(blocks >> 8);
	s_put32(payload + 8, (uint32_t)ptlen);
	s_put32(payload + 12, 1);
	s_copy(payload + 16, nonce, 24);
	xchacha_params(key, nonce, subkey, n12);
	lifox_sha256(nonce, 24, seed);
	lifox_tiler_init(&tiler, seed);

	for (i = 0; i < blocks; i++) {
		uint32_t add = (flags & LIFOX_HETERO_ADD_ALL) ? 1u :
			       (flags & LIFOX_HETERO_XOR_ALL) ? 0u :
			       lifox_tiler_bit(&tiler, i);
		size_t have = ptlen > (size_t)i * 64u ?
			      ptlen - (size_t)i * 64u : 0;
		const uint8_t *in = have ? pt + (size_t)i * 64u : NULL;
		uint8_t plain[64];
		uint8_t *rp = payload + 40u + (size_t)((blocks + 7u) / 8u) +
			      (size_t)i * 8u;
		uint8_t *cp = payload + 40u + (size_t)((blocks + 7u) / 8u) +
			      (size_t)blocks * 8u + (size_t)i * 64u;

		if (have > 64)
			have = 64;
		s_zero(plain, sizeof(plain));
		if (have)
			s_copy(plain, in, have);
		hetero_keystream(subkey, n12, i, ks);
		if (add) {
			payload[40u + (i >> 3)] |= (uint8_t)(1u << (i & 7u));
			if (lifox_rng_bytes(rp, 8)) {
				lifox_secure_zero(payload, need);
				lifox_secure_zero(plain, sizeof(plain));
				lifox_secure_zero(ks, sizeof(ks));
				lifox_secure_zero(subkey, sizeof(subkey));
				lifox_secure_zero(seed, sizeof(seed));
				return LIFOX_ERR_RNG;
			}
			for (j = 0; j < 8; j++) {
				uint64_t m = s_le64(plain + j * 8);
				uint64_t k = s_le64(ks + j * 8);
				uint64_t rr = s_le64(rp);

				s_put64(cp + j * 8, m + k + rr);
			}
		} else {
			s_put64(rp, 1);
			for (j = 0; j < 64; j++)
				cp[j] = plain[j] ^ ks[j];
		}
		lifox_secure_zero(plain, sizeof(plain));
	}
	lifox_secure_zero(subkey, sizeof(subkey));
	lifox_secure_zero(n12, sizeof(n12));
	lifox_secure_zero(seed, sizeof(seed));
	lifox_secure_zero(ks, sizeof(ks));
	*outlen = need;
	return LIFOX_OK;
}

int lifox_hetero_decode(const uint8_t key[32], const uint8_t *payload,
			size_t len, uint8_t *pt, size_t cap, size_t *ptlen)
{
	uint32_t blocks, orig_len, mask_count, i, j;
	const uint8_t *nonce, *dom, *r, *ct;
	uint8_t subkey[32], n12[12], seed[32], ks[64];
	lifox_tiler tiler;
	int rc;

	if (!ptlen)
		return LIFOX_ERR_ARG;
	*ptlen = 0;
	if (!key)
		return LIFOX_ERR_ARG;
	rc = hetero_parse(payload, len, &blocks, &orig_len, &mask_count,
			  &nonce, &dom, &r, &ct);
	if (rc)
		return rc;
	if (orig_len > cap)
		return LIFOX_ERR_SPACE;
	if (!pt && orig_len)
		return LIFOX_ERR_ARG;
	xchacha_params(key, nonce, subkey, n12);
	lifox_sha256(nonce, 24, seed);
	lifox_tiler_init(&tiler, seed);

	for (i = 0; i < blocks; i++) {
		uint32_t add = (dom[i >> 3] >> (i & 7u)) & 1u;
		const uint8_t *rp = r + (size_t)i * 8u;
		const uint8_t *cp = ct + (size_t)i * 64u;
		uint8_t out[64];

		hetero_keystream(subkey, n12, i, ks);
		if (add) {
			for (j = 0; j < 8; j++) {
				uint64_t c = s_le64(cp + j * 8);
				uint64_t k = s_le64(ks + j * 8);
				uint64_t rr = s_le64(rp);

				s_put64(out + j * 8, c - (uint64_t)mask_count * k - rr);
			}
		} else {
			if (s_le64(rp) & 1u) {
				for (j = 0; j < 64; j++)
					out[j] = cp[j] ^ ks[j];
			} else {
				s_copy(out, cp, 64);
			}
		}
		if ((size_t)i * 64u < orig_len) {
			size_t have = orig_len - (size_t)i * 64u;

			if (have > 64)
				have = 64;
			s_copy(pt + (size_t)i * 64u, out, have);
		}
		lifox_secure_zero(out, sizeof(out));
	}
	lifox_secure_zero(subkey, sizeof(subkey));
	lifox_secure_zero(seed, sizeof(seed));
	lifox_secure_zero(ks, sizeof(ks));
	*ptlen = orig_len;
	return LIFOX_OK;
}

int lifox_hetero_eval_add(const uint8_t *a, size_t alen,
			  const uint8_t *b, size_t blen,
			  uint8_t *out, size_t cap, size_t *outlen)
{
	uint32_t ba, bb, oa, ob, ma, mb, i, j;
	const uint8_t *na, *da, *ra, *ca;
	const uint8_t *nb, *db, *rb, *cb;
	uint8_t *tmp;
	int rc;

	if (!outlen)
		return LIFOX_ERR_ARG;
	*outlen = 0;
	rc = hetero_parse(a, alen, &ba, &oa, &ma, &na, &da, &ra, &ca);
	if (rc)
		return rc;
	rc = hetero_parse(b, blen, &bb, &ob, &mb, &nb, &db, &rb, &cb);
	if (rc)
		return rc;
	if (ba != bb || oa != ob || alen != blen ||
	    lifox_consttime_compare(na, nb, 24) ||
	    lifox_consttime_compare(da, db, (ba + 7) / 8))
		return LIFOX_ERR_ARG;
	if (!out)
		return LIFOX_ERR_ARG;
	if (alen > cap)
		return LIFOX_ERR_SPACE;
	if (ma > LFX_U32_MAX - mb)
		return LIFOX_ERR_LIMIT;
	tmp = (uint8_t *)lifox_alloc(alen);
	if (!tmp)
		return LIFOX_ERR_NOMEM;
	s_copy(tmp, a, alen);
	s_put32(tmp + 12, ma + mb);
	{
		size_t bitmap = (ba + 7u) / 8u;
		uint8_t *ro = tmp + 40u + bitmap;
		uint8_t *co = tmp + 40u + bitmap + (size_t)ba * 8u;

		for (i = 0; i < ba; i++) {
			uint32_t add = (da[i >> 3] >> (i & 7u)) & 1u;
			const uint8_t *rb_i = rb + (size_t)i * 8u;
			const uint8_t *ca_i = ca + (size_t)i * 64u;
			const uint8_t *cb_i = cb + (size_t)i * 64u;
			uint8_t *ro_i = ro + (size_t)i * 8u;
			uint8_t *co_i = co + (size_t)i * 64u;

			s_put64(ro_i, s_le64(ro_i) + s_le64(rb_i));
			if (add) {
				for (j = 0; j < 8; j++)
					s_put64(co_i + j * 8,
						s_le64(ca_i + j * 8) +
						s_le64(cb_i + j * 8));
			} else {
				for (j = 0; j < 64; j++)
					co_i[j] = ca_i[j] ^ cb_i[j];
			}
		}
	}
	s_copy(out, tmp, alen);
	lifox_secure_zero(tmp, alen);
	lifox_free(tmp);
	*outlen = alen;
	return LIFOX_OK;
}

int lifox_hetero_eval_scale(const uint8_t *a, size_t alen, uint64_t scalar,
			    uint8_t *out, size_t cap, size_t *outlen)
{
	uint32_t ba, oa, ma, i, j;
	const uint8_t *na, *da, *ra, *ca;
	uint8_t *tmp;
	int rc;

	if (!outlen)
		return LIFOX_ERR_ARG;
	*outlen = 0;
	rc = hetero_parse(a, alen, &ba, &oa, &ma, &na, &da, &ra, &ca);
	if (rc)
		return rc;
	if (!out || !scalar)
		return LIFOX_ERR_ARG;
	if (alen > cap)
		return LIFOX_ERR_SPACE;
	if (scalar > LFX_U32_MAX || (uint64_t)ma * scalar > LFX_U32_MAX)
		return LIFOX_ERR_LIMIT;
	if (scalar != 1) {
		for (i = 0; i < ba; i++)
			if (!((da[i >> 3] >> (i & 7u)) & 1u))
				return LIFOX_ERR_ARG;
	}
	tmp = (uint8_t *)lifox_alloc(alen);
	if (!tmp)
		return LIFOX_ERR_NOMEM;
	s_copy(tmp, a, alen);
	s_put32(tmp + 12, (uint32_t)((uint64_t)ma * scalar));
	{
		size_t bitmap = (ba + 7u) / 8u;
		uint8_t *ro = tmp + 40u + bitmap;
		uint8_t *co = tmp + 40u + bitmap + (size_t)ba * 8u;

		for (i = 0; i < ba; i++) {
			uint8_t *ro_i = ro + (size_t)i * 8u;
			uint8_t *co_i = co + (size_t)i * 64u;

			s_put64(ro_i, s_le64(ro_i) * scalar);
			for (j = 0; j < 8; j++)
				s_put64(co_i + j * 8,
					s_le64(co_i + j * 8) * scalar);
		}
	}
	s_copy(out, tmp, alen);
	lifox_secure_zero(tmp, alen);
	lifox_free(tmp);
	*outlen = alen;
	return LIFOX_OK;
}
int lifox_hetero_seal(const uint8_t key[32], const uint8_t nonce[24],
		      const uint8_t *ad, size_t adlen,
		      const uint8_t *payload, size_t plen,
		      uint8_t *out, size_t cap, size_t *outlen)
{
	uint8_t n2[24];
	size_t need;
	int rc;

	if (!outlen)
		return LIFOX_ERR_ARG;
	*outlen = 0;
	if (!key || !nonce || (!payload && plen) || !out)
		return LIFOX_ERR_ARG;
	if (lfx_size_add(plen, LIFOX_TAG_SIZE, &need))
		return LIFOX_ERR_LIMIT;
	if (need > cap)
		return LIFOX_ERR_SPACE;
	s_copy(n2, nonce, 24);
	n2[0] ^= 0x5a;
	n2[1] ^= 0xa5;
	rc = lifox_aead_encrypt(key, n2, ad, adlen, payload, plen, out,
				out + plen);
	if (!rc)
		*outlen = need;
	return rc;
}

int lifox_hetero_open(const uint8_t key[32], const uint8_t nonce[24],
		      const uint8_t *ad, size_t adlen,
		      const uint8_t *in, size_t inlen,
		      uint8_t *payload, size_t cap, size_t *plen)
{
	uint8_t n2[24];
	size_t body;
	int rc;

	if (!plen)
		return LIFOX_ERR_ARG;
	*plen = 0;
	if (!key || !nonce || !in || inlen < LIFOX_TAG_SIZE)
		return LIFOX_ERR_ARG;
	body = inlen - LIFOX_TAG_SIZE;
	if (body > cap)
		return LIFOX_ERR_SPACE;
	if (!payload && body)
		return LIFOX_ERR_ARG;
	s_copy(n2, nonce, 24);
	n2[0] ^= 0x5a;
	n2[1] ^= 0xa5;
	rc = lifox_aead_decrypt(key, n2, ad, adlen, in, body, in + body,
				payload);
	if (!rc)
		*plen = body;
	return rc;
}

int lifox_hetero_encrypt(const uint8_t key[32], const uint8_t nonce[24],
			 const uint8_t *ad, size_t adlen,
			 const uint8_t *pt, size_t ptlen,
			 uint8_t *out, size_t cap, size_t *outlen)
{
	uint8_t *payload;
	size_t need, plen = 0;
	int rc;

	if (ptlen > (size_t)LIFOX_HETERO_MAX_BLOCKS * 64u)
		return LIFOX_ERR_LIMIT;
	need = lifox_hetero_payload_size((uint32_t)(ptlen / 64u +
			(ptlen % 64u != 0) + (ptlen == 0)));
	payload = (uint8_t *)lifox_alloc(need);
	if (!payload)
		return LIFOX_ERR_NOMEM;
	rc = lifox_hetero_encode(key, nonce, pt, ptlen, 0, payload, need,
				 &plen);
	if (!rc)
		rc = lifox_hetero_seal(key, nonce, ad, adlen, payload, plen,
				       out, cap, outlen);
	lifox_secure_zero(payload, need);
	lifox_free(payload);
	return rc;
}

int lifox_hetero_decrypt(const uint8_t key[32], const uint8_t nonce[24],
			 const uint8_t *ad, size_t adlen,
			 const uint8_t *in, size_t inlen,
			 uint8_t *pt, size_t cap, size_t *ptlen)
{
	uint8_t *payload;
	size_t plen = 0, alloc_len;
	int rc;

	if (!in || inlen < LIFOX_TAG_SIZE)
		return LIFOX_ERR_ARG;
	alloc_len = inlen - LIFOX_TAG_SIZE;
	if (alloc_len > lifox_hetero_payload_size(LIFOX_HETERO_MAX_BLOCKS))
		return LIFOX_ERR_LIMIT;
	payload = (uint8_t *)lifox_alloc(alloc_len ? alloc_len : 1);
	if (!payload)
		return LIFOX_ERR_NOMEM;
	rc = lifox_hetero_open(key, nonce, ad, adlen, in, inlen, payload,
			       alloc_len, &plen);
	if (!rc)
		rc = lifox_hetero_decode(key, payload, plen, pt, cap, ptlen);
	lifox_secure_zero(payload, alloc_len);
	lifox_free(payload);
	return rc;
}

/* ---------------- Generic envelope v2 ---------------- */
static int lfx_size_add(size_t a, size_t b, size_t *out)
{
	if (a > (size_t)-1 - b)
		return LIFOX_ERR_LIMIT;
	*out = a + b;
	return LIFOX_OK;
}

static void generic_header(uint8_t *h, uint8_t alg, int with_fp,
			   const uint8_t nonce[24], uint64_t body_len,
			   const uint8_t fingerprint[8])
{
	s_zero(h, LIFOX_GENERIC_HEADER);
	s_put32(h, LFX_GENERIC_MAGIC);
	h[4] = 2;
	h[5] = alg;
	h[6] = with_fp ? LIFOX_FLAG_FINGERPRINT : 0;
	s_put64(h + 8, body_len);
	s_copy(h + 16, nonce, 24);
	if (with_fp)
		s_copy(h + 40, fingerprint, 8);
}

static int generic_ads(const uint8_t *ad, size_t adlen,
		       const uint8_t *extra, size_t extralen,
		       const uint8_t header[LIFOX_GENERIC_HEADER],
		       lfx_segment segs[4])
{
	static const uint8_t domain[5] = { 'L','F','X','G','2' };

	if ((!ad && adlen) || (!extra && extralen))
		return LIFOX_ERR_ARG;
	segs[0].data = ad; segs[0].len = adlen;
	segs[1].data = extra; segs[1].len = extralen;
	segs[2].data = domain; segs[2].len = sizeof(domain);
	segs[3].data = header; segs[3].len = LIFOX_GENERIC_HEADER;
	return LIFOX_OK;
}

static int generic_encrypt_ex(uint8_t alg, const uint8_t key[32],
			      const uint8_t nonce[24],
			      const uint8_t *ad, size_t adlen,
			      const uint8_t *extra, size_t extralen,
			      const uint8_t *pt, size_t ptlen,
			      uint8_t *out, size_t cap, size_t *outlen,
			      const uint8_t *fingerprint)
{
	lfx_segment segs[4];
	uint8_t *raw = NULL;
	size_t rawlen = 0, raw_alloc = 0, body, total;
	uint64_t body64;
	int with_fp = fingerprint != NULL;
	int rc;

	if (!outlen)
		return LIFOX_ERR_ARG;
	*outlen = 0;
	if (!key || !nonce || (!pt && ptlen) || !out ||
	    (alg != LIFOX_ALG_AEAD && alg != LIFOX_ALG_HETERO))
		return LIFOX_ERR_ARG;
	if (alg == LIFOX_ALG_AEAD) {
		rawlen = ptlen;
	} else {
		uint32_t blocks;

		if (ptlen > (size_t)LIFOX_HETERO_MAX_BLOCKS * 64u)
			return LIFOX_ERR_LIMIT;
		blocks = (uint32_t)(ptlen / 64u + (ptlen % 64u != 0));
		if (!blocks)
			blocks = 1;
		rawlen = lifox_hetero_payload_size(blocks);
		raw_alloc = rawlen;
		raw = (uint8_t *)lifox_alloc(rawlen);
		if (!raw)
			return LIFOX_ERR_NOMEM;
		rc = lifox_hetero_encode(key, nonce, pt, ptlen, 0, raw,
					 rawlen, &rawlen);
		if (rc)
			goto out;
	}
	rc = lfx_size_add(rawlen, LIFOX_TAG_SIZE, &body);
	if (!rc)
		rc = lfx_size_add(LIFOX_GENERIC_HEADER, body, &total);
	if (rc)
		goto out;
	if (total > cap) {
		rc = LIFOX_ERR_SPACE;
		goto out;
	}
	body64 = (uint64_t)body;
	generic_header(out, alg, with_fp, nonce, body64, fingerprint);
	rc = generic_ads(ad, adlen, extra, extralen, out, segs);
	if (rc)
		goto out;
	rc = aead_crypt(key, nonce, segs, 4,
			alg == LIFOX_ALG_AEAD ? pt : raw, rawlen,
			out + LIFOX_GENERIC_HEADER,
			out + LIFOX_GENERIC_HEADER + rawlen, NULL, 0);
	if (!rc)
		*outlen = total;
out:
	if (raw) {
		lifox_secure_zero(raw, raw_alloc);
		lifox_free(raw);
	}
	return rc;
}

static int generic_decrypt_ex(const uint8_t key[32],
			      const uint8_t *ad, size_t adlen,
			      const uint8_t *extra, size_t extralen,
			      const uint8_t *in, size_t inlen,
			      uint8_t *pt, size_t cap, size_t *ptlen,
			      uint8_t *fingerprint, uint8_t *alg_out)
{
	lfx_segment segs[4];
	uint8_t alg, flags, *raw = NULL;
	uint64_t body64;
	size_t body, rawlen, total;
	int rc;

	if (!ptlen)
		return LIFOX_ERR_ARG;
	*ptlen = 0;
	if (!key || !in || inlen < LIFOX_GENERIC_HEADER + LIFOX_TAG_SIZE)
		return LIFOX_ERR_ARG;
	if (s_le32(in) != LFX_GENERIC_MAGIC || in[4] != 2 || in[7] != 0)
		return LIFOX_ERR_FORMAT;
	alg = in[5]; flags = in[6];
	if ((alg != LIFOX_ALG_AEAD && alg != LIFOX_ALG_HETERO) ||
	    (flags & ~LIFOX_FLAG_FINGERPRINT))
		return LIFOX_ERR_FORMAT;
	if (!(flags & LIFOX_FLAG_FINGERPRINT)) {
		uint8_t zero[8] = { 0 };
		if (lifox_consttime_compare(in + 40, zero, 8))
			return LIFOX_ERR_FORMAT;
	}
	if (fingerprint && !(flags & LIFOX_FLAG_FINGERPRINT))
		return LIFOX_ERR_FORMAT;
	body64 = s_le64(in + 8);
	if (body64 < LIFOX_TAG_SIZE || body64 > (uint64_t)((size_t)-1))
		return LIFOX_ERR_LIMIT;
	body = (size_t)body64;
	if (lfx_size_add(LIFOX_GENERIC_HEADER, body, &total) || total != inlen)
		return LIFOX_ERR_FORMAT;
	rawlen = body - LIFOX_TAG_SIZE;
	if (alg == LIFOX_ALG_AEAD && rawlen > cap)
		return LIFOX_ERR_SPACE;
	if (alg == LIFOX_ALG_HETERO) {
		if (!rawlen || rawlen > lifox_hetero_payload_size(LIFOX_HETERO_MAX_BLOCKS))
			return LIFOX_ERR_LIMIT;
		raw = (uint8_t *)lifox_alloc(rawlen);
		if (!raw)
			return LIFOX_ERR_NOMEM;
	}
	rc = generic_ads(ad, adlen, extra, extralen, in, segs);
	if (!rc)
		rc = aead_crypt(key, in + 16, segs, 4,
				in + LIFOX_GENERIC_HEADER, rawlen,
				alg == LIFOX_ALG_AEAD ? pt : raw, NULL,
				in + LIFOX_GENERIC_HEADER + rawlen, 1);
	if (!rc && alg == LIFOX_ALG_HETERO)
		rc = lifox_hetero_decode(key, raw, rawlen, pt, cap, ptlen);
	if (!rc && alg == LIFOX_ALG_AEAD)
		*ptlen = rawlen;
	if (!rc && fingerprint)
		s_copy(fingerprint, in + 40, 8);
	if (!rc && alg_out)
		*alg_out = alg;
	if (raw) {
		lifox_secure_zero(raw, rawlen);
		lifox_free(raw);
	}
	return rc;
}

int lifox_generic_encrypt(uint8_t alg, const uint8_t key[32],
			  const uint8_t nonce[24],
			  const uint8_t *ad, size_t adlen,
			  const uint8_t *pt, size_t ptlen,
			  uint8_t *out, size_t cap, size_t *outlen,
			  const uint8_t *fingerprint)
{
	return generic_encrypt_ex(alg, key, nonce, ad, adlen, NULL, 0,
				  pt, ptlen, out, cap, outlen, fingerprint);
}

int lifox_generic_decrypt(const uint8_t key[32],
			  const uint8_t *ad, size_t adlen,
			  const uint8_t *in, size_t inlen,
			  uint8_t *pt, size_t cap, size_t *ptlen,
			  uint8_t *fingerprint)
{
	return generic_decrypt_ex(key, ad, adlen, NULL, 0, in, inlen,
				  pt, cap, ptlen, fingerprint, NULL);
}

/* ---------------- Stateful Merkle/Winternitz signature prototype ---------------- */
#define LFX_WOTS_CHAINS 66
#define LFX_WOTS_STEPS 15
#define LFX_WOTS_PK (LFX_WOTS_CHAINS * 32)
#define LFX_SIG_BASE (8u + 64u + LFX_WOTS_PK)

static void sig_hash_parts(uint8_t domain, const uint8_t *a, size_t alen,
			   const uint8_t *b, size_t blen, uint8_t out[32])
{
	lifox_sha256_ctx h;

	lifox_sha256_init(&h);
	lifox_sha256_update(&h, &domain, 1);
	if (alen)
		lifox_sha256_update(&h, a, alen);
	if (blen)
		lifox_sha256_update(&h, b, blen);
	lifox_sha256_final(&h, out);
}

static void wots_step(uint8_t v[32], uint8_t chain, uint8_t step)
{
	uint8_t meta[2] = { chain, step };

	sig_hash_parts(0x12, v, 32, meta, sizeof(meta), v);
}

static void wots_leaf_pk(const uint8_t seed[32], uint8_t pk[LFX_WOTS_PK])
{
	uint8_t in[32], chain;
	unsigned i, j;

	for (i = 0; i < LFX_WOTS_CHAINS; i++) {
		chain = (uint8_t)i;
		sig_hash_parts(0x11, seed, 32, &chain, 1, in);
		for (j = 0; j < LFX_WOTS_STEPS; j++)
			wots_step(in, chain, (uint8_t)j);
		s_copy(pk + i * 32, in, 32);
	}
	lifox_secure_zero(in, sizeof(in));
}

static unsigned wots_nibble(const uint8_t msg[32], unsigned i, unsigned csum)
{
	if (i < 64)
		return (i & 1u) ? (msg[i / 2] & 15u) : (msg[i / 2] >> 4);
	if (i == 64)
		return csum & 15u;
	return (csum >> 4) & 15u;
}

static unsigned wots_checksum(const uint8_t msg[32])
{
	unsigned i, csum = 0;

	for (i = 0; i < 64; i++)
		csum += wots_nibble(msg, i, 0);
	return csum;
}

static void wots_leaf_sign(const uint8_t seed[32], const uint8_t msg[32],
			   uint8_t sig[LFX_WOTS_PK])
{
	uint8_t v[32], chain;
	unsigned i, j, nib, csum = wots_checksum(msg);

	for (i = 0; i < LFX_WOTS_CHAINS; i++) {
		chain = (uint8_t)i;
		nib = wots_nibble(msg, i, csum);
		sig_hash_parts(0x11, seed, 32, &chain, 1, v);
		for (j = 0; j < nib; j++)
			wots_step(v, chain, (uint8_t)j);
		s_copy(sig + i * 32, v, 32);
	}
	lifox_secure_zero(v, sizeof(v));
}

static void wots_leaf_recover(const uint8_t msg[32],
			      const uint8_t sig[LFX_WOTS_PK],
			      uint8_t pk[LFX_WOTS_PK])
{
	unsigned i, j, nib, csum = wots_checksum(msg);

	for (i = 0; i < LFX_WOTS_CHAINS; i++) {
		nib = wots_nibble(msg, i, csum);
		s_copy(pk + i * 32, sig + i * 32, 32);
		for (j = nib; j < LFX_WOTS_STEPS; j++)
			wots_step(pk + i * 32, (uint8_t)i, (uint8_t)j);
	}
}

static void wots_leaf_hash(const uint8_t pk[LFX_WOTS_PK], uint8_t out[32])
{
	sig_hash_parts(0x13, pk, LFX_WOTS_PK, NULL, 0, out);
}

static void merkle_node(const uint8_t left[32], const uint8_t right[32],
			uint8_t out[32])
{
	uint8_t cat[64];

	s_copy(cat, left, 32);
	s_copy(cat + 32, right, 32);
	sig_hash_parts(0x14, cat, sizeof(cat), NULL, 0, out);
	lifox_secure_zero(cat, sizeof(cat));
}

static void merkle_root(uint8_t leaves[LIFOX_SIG_LEAVES][32],
			uint8_t root[32])
{
	uint8_t n01[32], n23[32];

	merkle_node(leaves[0], leaves[1], n01);
	merkle_node(leaves[2], leaves[3], n23);
	merkle_node(n01, n23, root);
	lifox_secure_zero(n01, sizeof(n01));
	lifox_secure_zero(n23, sizeof(n23));
}

static void sig_message_hash(const uint8_t pk[32], const uint8_t *msg,
			     size_t msglen, uint8_t out[32])
{
	sig_hash_parts(0x15, pk, 32, msg, msglen, out);
}

static void sig_leaf_seed(const uint8_t sk[32], uint8_t leaf, uint8_t out[32])
{
	uint8_t meta[5] = { 0, 0, 0, 0, leaf };

	sig_hash_parts(0x10, sk, 32, meta, sizeof(meta), out);
}

static int sig_leaves(const uint8_t sk[32],
		      uint8_t leaves[LIFOX_SIG_LEAVES][32])
{
	uint8_t seed[32], *wots;
	unsigned i;

	wots = (uint8_t *)lifox_alloc(LFX_WOTS_PK);
	if (!wots)
		return LIFOX_ERR_NOMEM;
	for (i = 0; i < LIFOX_SIG_LEAVES; i++) {
		sig_leaf_seed(sk, (uint8_t)i, seed);
		wots_leaf_pk(seed, wots);
		wots_leaf_hash(wots, leaves[i]);
	}
	lifox_secure_zero(seed, sizeof(seed));
	lifox_secure_zero(wots, LFX_WOTS_PK);
	lifox_free(wots);
	return LIFOX_OK;
}

size_t lifox_sig_size(int with_fingerprint)
{
	return LFX_SIG_BASE + (with_fingerprint ? 8u : 0u);
}

int lifox_signer_init(lifox_signer *s)
{
	uint8_t leaves[LIFOX_SIG_LEAVES][32];
	int rc;

	if (!s)
		return LIFOX_ERR_ARG;
	lifox_secure_zero(s, sizeof(*s));
	if (lifox_rng_bytes(s->sk, 32)) {
		lifox_signer_clear(s);
		return LIFOX_ERR_RNG;
	}
	rc = sig_leaves(s->sk, leaves);
	if (!rc)
		merkle_root(leaves, s->pk);
	lifox_secure_zero(leaves, sizeof(leaves));
	if (rc)
		lifox_signer_clear(s);
	return rc;
}

int lifox_signer_sign(lifox_signer *s, const uint8_t *msg, size_t msglen,
		      uint8_t *sig, size_t cap, size_t *siglen, int with_fp)
{
	uint8_t leaves[LIFOX_SIG_LEAVES][32], seed[32], msg_hash[32];
	uint8_t n23[32];
	uint8_t *wots = NULL;
	uint8_t leaf = 0;
	size_t need;
	int rc;

	if (!siglen)
		return LIFOX_ERR_ARG;
	*siglen = 0;
	if (!s || (!msg && msglen) || !sig)
		return LIFOX_ERR_ARG;
	if (s->used_mask == 0x0fu)
		return LIFOX_ERR_STATE;
	while (s->used_mask & (1u << leaf))
		leaf++;
	need = lifox_sig_size(with_fp);
	if (cap < need)
		return LIFOX_ERR_SPACE;
	rc = sig_leaves(s->sk, leaves);
	if (rc)
		goto out;
	wots = (uint8_t *)lifox_alloc(LFX_WOTS_PK);
	if (!wots) {
		rc = LIFOX_ERR_NOMEM;
		goto out;
	}
	sig_message_hash(s->pk, msg, msglen, msg_hash);
	s_put32(sig, 0x4c465832u);
	sig[4] = 2;
	sig[5] = leaf;
	sig[6] = with_fp ? 1u : 0u;
	sig[7] = 0;
	s_copy(sig + 8, leaves[leaf ^ 1u], 32);
	if (leaf < 2)
		merkle_node(leaves[2], leaves[3], n23);
	else
		merkle_node(leaves[0], leaves[1], n23);
	s_copy(sig + 40, n23, 32);
	sig_leaf_seed(s->sk, leaf, seed);
	wots_leaf_sign(seed, msg_hash, wots);
	s_copy(sig + 72, wots, LFX_WOTS_PK);
	if (with_fp) {
		uint8_t fp[32];
		lifox_sha256(s->pk, 32, fp);
		s_copy(sig + LFX_SIG_BASE, fp, 8);
		lifox_secure_zero(fp, sizeof(fp));
	}
	*siglen = need;
	s->used_mask |= 1u << leaf;
	rc = LIFOX_OK;
out:
	lifox_secure_zero(leaves, sizeof(leaves));
	lifox_secure_zero(seed, sizeof(seed));
	lifox_secure_zero(msg_hash, sizeof(msg_hash));
	lifox_secure_zero(n23, sizeof(n23));
	if (wots) {
		lifox_secure_zero(wots, LFX_WOTS_PK);
		lifox_free(wots);
	}
	return rc;
}

void lifox_signer_clear(lifox_signer *s)
{
	if (s)
		lifox_secure_zero(s, sizeof(*s));
}

int lifox_sig_verify(const uint8_t pk[32], const uint8_t *msg, size_t msglen,
		     const uint8_t *sig, size_t siglen, int *with_fp)
{
	uint8_t msg_hash[32], leaf[32], node[32], root[32], fp[32];
	uint8_t *wots;
	uint8_t index;
	int has_fp, rc;

	if (with_fp)
		*with_fp = 0;
	if (!pk || (!msg && msglen) || !sig || siglen < LFX_SIG_BASE)
		return LIFOX_ERR_ARG;
	if (s_le32(sig) != 0x4c465832u || sig[4] != 2 || sig[7] != 0 ||
	    (sig[6] & ~1u))
		return LIFOX_ERR_FORMAT;
	index = sig[5];
	has_fp = sig[6] & 1u;
	if (index >= LIFOX_SIG_LEAVES || siglen != lifox_sig_size(has_fp))
		return LIFOX_ERR_FORMAT;
	wots = (uint8_t *)lifox_alloc(LFX_WOTS_PK);
	if (!wots)
		return LIFOX_ERR_NOMEM;
	sig_message_hash(pk, msg, msglen, msg_hash);
	wots_leaf_recover(msg_hash, sig + 72, wots);
	wots_leaf_hash(wots, leaf);
	if (!(index & 1u))
		merkle_node(leaf, sig + 8, node);
	else
		merkle_node(sig + 8, leaf, node);
	if (index < 2)
		merkle_node(node, sig + 40, root);
	else
		merkle_node(sig + 40, node, root);
	rc = lifox_consttime_compare(root, pk, 32) ? LIFOX_ERR_AUTH : LIFOX_OK;
	if (!rc && has_fp) {
		lifox_sha256(pk, 32, fp);
		if (lifox_consttime_compare(fp, sig + LFX_SIG_BASE, 8))
			rc = LIFOX_ERR_AUTH;
	}
	if (!rc && with_fp)
		*with_fp = has_fp;
	lifox_secure_zero(msg_hash, sizeof(msg_hash));
	lifox_secure_zero(wots, LFX_WOTS_PK);
	lifox_free(wots);
	return rc;
}

/* ---------------- Integrity ---------------- */
int lifox_integrity_public_digest(const uint8_t *data, size_t len,
				  uint32_t chunk, lifox_regularity *d)
{
	return lifox_regularity_digest(data, len, chunk, d);
}

int lifox_integrity_public_verify(const uint8_t *data, size_t len,
				  const lifox_regularity *d,
				  size_t *damage_offset)
{
	return lifox_regularity_verify(data, len, d, damage_offset);
}

int lifox_integrity_mac(const uint8_t key[32], const uint8_t *data,
			size_t len, uint8_t mac[32])
{
	if (!key || (!data && len) || !mac)
		return -1;
	lifox_hmac_sha256(key, 32, data, len, mac);
	return 0;
}

int lifox_integrity_mac_verify(const uint8_t key[32], const uint8_t *data,
			       size_t len, const uint8_t mac[32])
{
	uint8_t expect[32];

	if (!key || (!data && len) || !mac)
		return -1;
	lifox_hmac_sha256(key, 32, data, len, expect);
	return lifox_consttime_compare(expect, mac, 32) ? -2 : 0;
}

/* ---------------- Bounded-memory authenticated stream v2 ---------------- */
#define LFX_FRAME_HEADER 8u
#define LFX_FRAME_FINAL 1u

static size_t stream_frame_cap(void)
{
	return LIFOX_GENERIC_HEADER + LIFOX_TAG_SIZE +
	       lifox_hetero_payload_size(LIFOX_STREAM_CHUNK / 64u);
}

static int stream_write_all(const lifox_stream *dst, const uint8_t *buf,
			    size_t len)
{
	size_t off = 0;

	if (!dst || !dst->write || (!buf && len))
		return LIFOX_ERR_ARG;
	while (off < len) {
		int w = dst->write(dst->ctx, buf + off, len - off);

		if (w <= 0 || (size_t)w > len - off)
			return LIFOX_ERR_IO;
		off += (size_t)w;
	}
	return LIFOX_OK;
}

static int stream_read_up_to(const lifox_stream *src, uint8_t *buf,
			     size_t len, size_t *got)
{
	size_t off = 0;

	if (!src || !src->read || (!buf && len) || !got)
		return LIFOX_ERR_ARG;
	while (off < len) {
		int r = src->read(src->ctx, buf + off, len - off);

		if (r < 0 || (size_t)r > len - off)
			return LIFOX_ERR_IO;
		if (!r)
			break;
		off += (size_t)r;
	}
	*got = off;
	return LIFOX_OK;
}

static int stream_read_exact(const lifox_stream *src, uint8_t *buf, size_t len)
{
	size_t got = 0;
	int rc = stream_read_up_to(src, buf, len, &got);

	if (rc)
		return rc;
	return got == len ? LIFOX_OK : LIFOX_ERR_FORMAT;
}

static void stream_nonce(uint8_t out[24], const uint8_t base[24], uint64_t index)
{
	uint64_t first;
	size_t i;

	s_copy(out, base, 24);
	if (!index)
		return;
	first = s_le64(base) ^ index;
	for (i = 0; i < 8; i++)
		out[i] = (uint8_t)(first >> (8u * i));
}

static void stream_meta(uint8_t meta[20], uint8_t alg, int final,
			uint64_t index)
{
	s_zero(meta, 20);
	s_copy(meta, "LFXSTRM2", 8);
	meta[8] = alg;
	meta[9] = final ? 1u : 0u;
	s_put64(meta + 12, index);
}

int lifox_stream_encrypt(const uint8_t key[32], const uint8_t nonce[24],
			 const uint8_t *ad, size_t adlen,
			 const lifox_stream *src, const lifox_stream *dst,
			 uint8_t alg, const uint8_t *fingerprint)
{
	uint8_t base[24], derived[24], meta[20], header[LFX_FRAME_HEADER];
	uint8_t *plain = NULL, *frame = NULL;
	size_t frame_cap = stream_frame_cap();
	uint64_t index = 0;
	int rc;

	if (!key || !src || !src->read || !dst || !dst->write ||
	    (alg != LIFOX_ALG_AEAD && alg != LIFOX_ALG_HETERO))
		return LIFOX_ERR_ARG;
	if (nonce)
		s_copy(base, nonce, 24);
	else if (lifox_rng_bytes(base, 24))
		return LIFOX_ERR_RNG;
	plain = (uint8_t *)lifox_alloc(LIFOX_STREAM_CHUNK);
	frame = (uint8_t *)lifox_alloc(frame_cap);
	if (!plain || !frame) {
		rc = LIFOX_ERR_NOMEM;
		goto out;
	}
	for (;;) {
		size_t got = 0, outlen = 0;
		int final;

		rc = stream_read_up_to(src, plain, LIFOX_STREAM_CHUNK, &got);
		if (rc)
			goto out;
		final = got < LIFOX_STREAM_CHUNK;
		stream_nonce(derived, base, index);
		stream_meta(meta, alg, final, index);
		rc = generic_encrypt_ex(alg, key, derived, ad, adlen,
					meta, sizeof(meta), plain, got,
					frame, frame_cap, &outlen, fingerprint);
		if (rc)
			goto out;
		s_zero(header, sizeof(header));
		s_put32(header, (uint32_t)outlen);
		header[4] = final ? LFX_FRAME_FINAL : 0;
		rc = stream_write_all(dst, header, sizeof(header));
		if (!rc)
			rc = stream_write_all(dst, frame, outlen);
		if (rc || final)
			goto out;
		if (index == LFX_U64_MAX) {
			rc = LIFOX_ERR_LIMIT;
			goto out;
		}
		index++;
	}
out:
	lifox_secure_zero(base, sizeof(base));
	if (plain) {
		lifox_secure_zero(plain, LIFOX_STREAM_CHUNK);
		lifox_free(plain);
	}
	if (frame) {
		lifox_secure_zero(frame, frame_cap);
		lifox_free(frame);
	}
	return rc;
}

int lifox_stream_decrypt(const uint8_t key[32], const uint8_t *ad,
			 size_t adlen, const lifox_stream *src,
			 const lifox_stream *dst)
{
	uint8_t base[24], expected[24], meta[20], header[LFX_FRAME_HEADER];
	uint8_t first_fp[8], fp[8], alg = 0, flags = 0;
	uint8_t *plain = NULL, *frame = NULL;
	size_t frame_cap = stream_frame_cap();
	uint64_t index = 0;
	int rc;

	if (!key || !src || !src->read || !dst || !dst->write)
		return LIFOX_ERR_ARG;
	plain = (uint8_t *)lifox_alloc(LIFOX_STREAM_CHUNK);
	frame = (uint8_t *)lifox_alloc(frame_cap);
	if (!plain || !frame) {
		rc = LIFOX_ERR_NOMEM;
		goto out;
	}
	s_zero(base, sizeof(base));
	for (;;) {
		size_t outlen = 0;
		uint32_t frame_len;
		int final;
		uint8_t parsed_alg = 0;

		rc = stream_read_exact(src, header, sizeof(header));
		if (rc)
			goto out;
		frame_len = s_le32(header);
		final = header[4] & LFX_FRAME_FINAL;
		if ((header[4] & ~LFX_FRAME_FINAL) || header[5] || header[6] ||
		    header[7] || frame_len < LIFOX_GENERIC_HEADER + LIFOX_TAG_SIZE ||
		    frame_len > frame_cap) {
			rc = LIFOX_ERR_FORMAT;
			goto out;
		}
		rc = stream_read_exact(src, frame, frame_len);
		if (rc)
			goto out;
		if (s_le32(frame) != LFX_GENERIC_MAGIC || frame[4] != 2) {
			rc = LIFOX_ERR_FORMAT;
			goto out;
		}
		if (!index) {
			alg = frame[5];
			flags = frame[6];
			s_copy(base, frame + 16, 24);
			s_copy(first_fp, frame + 40, 8);
		} else {
			stream_nonce(expected, base, index);
			if (frame[5] != alg || frame[6] != flags ||
			    lifox_consttime_compare(frame + 16, expected, 24) ||
			    lifox_consttime_compare(frame + 40, first_fp, 8)) {
				rc = LIFOX_ERR_FORMAT;
				goto out;
			}
		}
		stream_meta(meta, alg, final, index);
		rc = generic_decrypt_ex(key, ad, adlen, meta, sizeof(meta),
					frame, frame_len, plain, LIFOX_STREAM_CHUNK,
					&outlen, (flags & LIFOX_FLAG_FINGERPRINT) ? fp : NULL,
					&parsed_alg);
		if (rc)
			goto out;
		if (parsed_alg != alg || (!final && outlen != LIFOX_STREAM_CHUNK) ||
		    (final && outlen >= LIFOX_STREAM_CHUNK)) {
			rc = LIFOX_ERR_FORMAT;
			goto out;
		}
		rc = stream_write_all(dst, plain, outlen);
		if (rc)
			goto out;
		if (final) {
			uint8_t extra;
			int r = src->read(src->ctx, &extra, 1);

			if (r != 0)
				rc = r < 0 ? LIFOX_ERR_IO : LIFOX_ERR_FORMAT;
			goto out;
		}
		if (index == LFX_U64_MAX) {
			rc = LIFOX_ERR_LIMIT;
			goto out;
		}
		index++;
	}
out:
	lifox_secure_zero(base, sizeof(base));
	if (plain) {
		lifox_secure_zero(plain, LIFOX_STREAM_CHUNK);
		lifox_free(plain);
	}
	if (frame) {
		lifox_secure_zero(frame, frame_cap);
		lifox_free(frame);
	}
	return rc;
}

/* ---------------- File and string adapters ---------------- */
#if !defined(LIFOX_FREESTANDING) && !defined(LIFOX_KERNEL)
static int file_read(void *ctx, uint8_t *buf, size_t len)
{
	FILE *f = (FILE *)ctx;
	size_t n = fread(buf, 1, len, f);

	if (ferror(f))
		return -1;
	return (int)n;
}

static int file_write(void *ctx, const uint8_t *buf, size_t len)
{
	FILE *f = (FILE *)ctx;

	return fwrite(buf, 1, len, f) == len ? (int)len : -1;
}

static int file_sync_close(FILE *f)
{
	int rc = 0;

	if (fflush(f))
		rc = -1;
#ifdef _WIN32
	if (_commit(_fileno(f)))
		rc = -1;
#else
	if (fsync(fileno(f)))
		rc = -1;
#endif
	if (fclose(f))
		rc = -1;
	return rc;
}

static int file_temp_open(const char *outpath, char **tmpname, FILE **out)
{
	size_t len = 0;

	while (outpath[len])
		len++;
#ifdef _WIN32
	{
		char *dir;
		size_t i = len, dir_len;
		UINT rc;

		if (len + MAX_PATH > MAX_PATH * 4u)
			return LIFOX_ERR_LIMIT;
		while (i && outpath[i - 1] != '\\' && outpath[i - 1] != '/')
			i--;
		dir_len = i ? i - 1u : 1u;
		if (i == 3u && outpath[1] == ':')
			dir_len = 3u;
		dir = (char *)lifox_alloc(dir_len + 2u);
		*tmpname = (char *)lifox_alloc(MAX_PATH + 1u);
		if (!dir || !*tmpname) {
			lifox_free(dir);
			lifox_free(*tmpname);
			*tmpname = NULL;
			return LIFOX_ERR_NOMEM;
		}
		if (i)
			s_copy(dir, outpath, dir_len);
		else
			dir[0] = '.';
		dir[dir_len] = 0;
		rc = GetTempFileNameA(dir, "lfx", 0, *tmpname);
		lifox_free(dir);
		if (!rc) {
			lifox_free(*tmpname);
			*tmpname = NULL;
			return LIFOX_ERR_IO;
		}
		*out = fopen(*tmpname, "wb");
	}
#else
	{
		int fd;

		*tmpname = (char *)lifox_alloc(len + 16u);
		if (!*tmpname)
			return LIFOX_ERR_NOMEM;
		s_copy(*tmpname, outpath, len);
		s_copy(*tmpname + len, ".lifox.XXXXXX", 14);
		fd = mkstemp(*tmpname);
		if (fd < 0) {
			lifox_free(*tmpname);
			*tmpname = NULL;
			return LIFOX_ERR_IO;
		}
		*out = fdopen(fd, "wb");
		if (!*out) {
			close(fd);
			unlink(*tmpname);
		}
	}
#endif
	if (!*out) {
		lifox_free(*tmpname);
		*tmpname = NULL;
		return LIFOX_ERR_IO;
	}
	return LIFOX_OK;
}

static int file_crypt(const uint8_t key[32], const uint8_t nonce[24],
		      const uint8_t *ad, size_t adlen,
		      const char *inpath, const char *outpath,
		      uint8_t alg, const uint8_t *fingerprint, int decrypt)
{
	FILE *in = NULL, *out = NULL;
	char *tmpname = NULL;
	lifox_stream src, dst;
	int rc;

	if (!inpath || !outpath)
		return LIFOX_ERR_ARG;
	in = fopen(inpath, "rb");
	if (!in)
		return LIFOX_ERR_IO;
	rc = file_temp_open(outpath, &tmpname, &out);
	if (rc)
		goto out;
	src.read = file_read; src.write = NULL; src.ctx = in;
	dst.read = NULL; dst.write = file_write; dst.ctx = out;
	if (decrypt)
		rc = lifox_stream_decrypt(key, ad, adlen, &src, &dst);
	else
		rc = lifox_stream_encrypt(key, nonce, ad, adlen, &src, &dst,
					  alg, fingerprint);
	if (fclose(in)) {
		in = NULL;
		if (!rc)
			rc = LIFOX_ERR_IO;
	} else {
		in = NULL;
	}
	if (file_sync_close(out)) {
		out = NULL;
		if (!rc)
			rc = LIFOX_ERR_IO;
	} else {
		out = NULL;
	}
	if (!rc) {
#ifdef _WIN32
		if (!MoveFileExA(tmpname, outpath,
				 MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
			rc = LIFOX_ERR_IO;
#else
		if (rename(tmpname, outpath))
			rc = LIFOX_ERR_IO;
#endif
	}
out:
	if (in)
		fclose(in);
	if (out)
		fclose(out);
	if (tmpname) {
		if (rc)
			remove(tmpname);
		lifox_free(tmpname);
	}
	return rc;
}

int lifox_file_encrypt(const uint8_t key[32], const uint8_t nonce[24],
		       const uint8_t *ad, size_t adlen,
		       const char *inpath, const char *outpath,
		       uint8_t alg, const uint8_t *fingerprint)
{
	return file_crypt(key, nonce, ad, adlen, inpath, outpath, alg,
			  fingerprint, 0);
}

int lifox_file_decrypt(const uint8_t key[32], const uint8_t *ad,
		       size_t adlen, const char *inpath,
		       const char *outpath)
{
	return file_crypt(key, NULL, ad, adlen, inpath, outpath, 0, NULL, 1);
}

int lifox_string_encrypt(const uint8_t key[32], const uint8_t nonce[24],
			 const uint8_t *ad, size_t adlen,
			 const char *str, uint8_t *out, size_t cap,
			 size_t *outlen, uint8_t alg)
{
	size_t n = 0;

	if (!str)
		return -1;
	while (str[n])
		n++;
	return lifox_generic_encrypt(alg, key, nonce, ad, adlen,
				     (const uint8_t *)str, n, out, cap,
				     outlen, NULL);
}

int lifox_string_decrypt(const uint8_t key[32], const uint8_t *ad,
			 size_t adlen, const uint8_t *in, size_t inlen,
			 char *out, size_t cap, size_t *outlen)
{
	size_t n = 0;
	int ret;

	if (!out || !outlen || !cap)
		return LIFOX_ERR_ARG;
	ret = lifox_generic_decrypt(key, ad, adlen, in, inlen,
				    (uint8_t *)out, cap - 1, &n, NULL);
	if (ret)
		return ret;
	out[n] = 0;
	*outlen = n;
	return 0;
}
#endif /* LIFOX_FREESTANDING */

/* ---------------- Self-test ---------------- */
int lifox_selftest(void)
{
	static const uint8_t sha_empty[32] = {
		0xe3, 0xb0, 0xc4, 0x42, 0x98, 0xfc, 0x1c, 0x14,
		0x9a, 0xfb, 0xf4, 0xc8, 0x99, 0x6f, 0xb9, 0x24,
		0x27, 0xae, 0x41, 0xe4, 0x64, 0x9b, 0x93, 0x4c,
		0xa4, 0x95, 0x99, 0x1b, 0x78, 0x52, 0xb8, 0x55
	};
	static const uint8_t poly_key[32] = {
		0x85, 0xd6, 0xbe, 0x78, 0x57, 0x55, 0x6d, 0x33,
		0x7f, 0x44, 0x52, 0xfe, 0x42, 0xd5, 0x06, 0xa8,
		0x01, 0x03, 0x80, 0x8a, 0xfb, 0x0d, 0xb2, 0xfd,
		0x4a, 0xbf, 0xf6, 0xaf, 0x41, 0x49, 0xf5, 0x1b
	};
	static const uint8_t poly_msg[] = "Cryptographic Forum Research Group";
	static const uint8_t poly_tag[16] = {
		0xa8, 0x06, 0x1d, 0xc1, 0x30, 0x51, 0x36, 0xc6,
		0xc2, 0x2b, 0x8b, 0xaf, 0x0c, 0x01, 0x27, 0xa9
	};
	uint8_t h[32], tag[16];
	lifox_sha256_ctx c;

	lifox_sha256_init(&c);
	lifox_sha256_final(&c, h);
	if (lifox_consttime_compare(h, sha_empty, 32))
		return -1;

	lifox_sha256("abc", 3, h);
	if (h[0] != 0xba || h[1] != 0x78 || h[2] != 0x16 || h[3] != 0xbf)
		return -2;

	poly1305_mac(poly_key, poly_msg, sizeof(poly_msg) - 1, tag);
	if (lifox_consttime_compare(tag, poly_tag, 16))
		return -3;

	{
		uint8_t key[32];
		static const uint8_t nonce[12] = {
			0x00, 0x00, 0x00, 0x09, 0x00, 0x00, 0x00, 0x4a,
			0x00, 0x00, 0x00, 0x00
		};
		uint8_t blk[64];

		for (unsigned i = 0; i < 32; i++)
			key[i] = (uint8_t)i;
		lifox_chacha20_block(key, 1, nonce, blk);
		if (blk[0] != 0x10 || blk[1] != 0xf1 || blk[2] != 0xe7 ||
		    blk[3] != 0xe4)
			return -4;
	}
	{
		uint8_t key[32], nonce[24], msg[37], ct[37], dec[37], tag[16];
		unsigned i;

		for (i = 0; i < 32; i++)
			key[i] = (uint8_t)(i * 7u + 3u);
		for (i = 0; i < 24; i++)
			nonce[i] = (uint8_t)(i * 5u + 1u);
		for (i = 0; i < sizeof(msg); i++)
			msg[i] = (uint8_t)(i * 11u);
		if (lifox_aead_encrypt(key, nonce, NULL, 0, msg, sizeof(msg), ct, tag) ||
		    lifox_aead_decrypt(key, nonce, NULL, 0, ct, sizeof(ct), tag, dec) ||
		    lifox_consttime_compare(msg, dec, sizeof(msg)))
			return -5;
		tag[0] ^= 1;
		if (lifox_aead_decrypt(key, nonce, NULL, 0, ct, sizeof(ct), tag, dec) !=
		    LIFOX_ERR_AUTH)
			return -6;
		lifox_secure_zero(key, sizeof(key));
		lifox_secure_zero(dec, sizeof(dec));
	}
	return 0;
}






