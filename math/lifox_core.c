/* SPDX-License-Identifier: GPL-2.0 */
/*
 * lifox_core.c - Lifox math core
 *
 * SHA-256, HMAC-SHA256, a salted iterated KDF and a ChaCha20 + HMAC-SHA256
 * AEAD.  The AEAD is encrypt-then-MAC: the ciphertext is produced with
 * ChaCha20 starting at block counter 1 and authenticated with HMAC-SHA256
 * keyed by the first half of block counter 0.  Tags are compared in constant
 * time.
 */
#include <linux/lifox_math.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/string.h>

/* --------------------------------------------------------------- SHA-256 */
static const u32 sha_k[64] = {
	0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1,
	0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
	0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786,
	0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
	0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
	0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
	0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
	0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
	0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a,
	0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
	0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2
};

static inline u32 lfx_ror32(u32 v, unsigned n)
{
	return (v >> n) | (v << (32 - n));
}

struct sha256_ctx {
	u32 h[8];
	u64 bytes;
	u8 buf[64];
	size_t fill;
};

static void sha256_compress(struct sha256_ctx *c, const u8 *p)
{
	u32 w[64], a, b, cc, d, e, f, g, h;
	int i;

	for (i = 0; i < 16; i++)
		w[i] = ((u32)p[i * 4] << 24) | ((u32)p[i * 4 + 1] << 16) |
		       ((u32)p[i * 4 + 2] << 8) | (u32)p[i * 4 + 3];
	for (i = 16; i < 64; i++) {
		u32 s0 = lfx_ror32(w[i - 15], 7) ^ lfx_ror32(w[i - 15], 18) ^ (w[i - 15] >> 3);
		u32 s1 = lfx_ror32(w[i - 2], 17) ^ lfx_ror32(w[i - 2], 19) ^ (w[i - 2] >> 10);

		w[i] = w[i - 16] + s0 + w[i - 7] + s1;
	}

	a = c->h[0]; b = c->h[1]; cc = c->h[2]; d = c->h[3];
	e = c->h[4]; f = c->h[5]; g = c->h[6]; h = c->h[7];

	for (i = 0; i < 64; i++) {
		u32 t1 = h + (lfx_ror32(e, 6) ^ lfx_ror32(e, 11) ^ lfx_ror32(e, 25)) +
			 ((e & f) ^ (~e & g)) + sha_k[i] + w[i];
		u32 t2 = (lfx_ror32(a, 2) ^ lfx_ror32(a, 13) ^ lfx_ror32(a, 22)) +
			 ((a & b) ^ (a & cc) ^ (b & cc));

		h = g; g = f; f = e; e = d + t1;
		d = cc; cc = b; b = a; a = t1 + t2;
	}

	c->h[0] += a; c->h[1] += b; c->h[2] += cc; c->h[3] += d;
	c->h[4] += e; c->h[5] += f; c->h[6] += g; c->h[7] += h;
}

static void sha256_init(struct sha256_ctx *c)
{
	static const u32 iv[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
				   0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };

	memcpy(c->h, iv, sizeof(iv));
	c->bytes = 0;
	c->fill = 0;
}

static void sha256_update(struct sha256_ctx *c, const u8 *p, size_t n)
{
	c->bytes += n;
	while (n) {
		size_t take = min_t(size_t, 64 - c->fill, n);

		memcpy(c->buf + c->fill, p, take);
		c->fill += take;
		p += take;
		n -= take;
		if (c->fill == 64) {
			sha256_compress(c, c->buf);
			c->fill = 0;
		}
	}
}

static void sha256_final(struct sha256_ctx *c, u8 out[32])
{
	u64 bits = c->bytes << 3;
	u8 pad[72];
	size_t padlen;
	int i;

	padlen = (c->fill < 56) ? (56 - c->fill) : (120 - c->fill);
	pad[0] = 0x80;
	memset(pad + 1, 0, padlen - 1);
	for (i = 0; i < 8; i++)
		pad[padlen + i] = (u8)(bits >> (56 - 8 * i));
	sha256_update(c, pad, padlen + 8);
	for (i = 0; i < 8; i++) {
		out[i * 4] = (u8)(c->h[i] >> 24);
		out[i * 4 + 1] = (u8)(c->h[i] >> 16);
		out[i * 4 + 2] = (u8)(c->h[i] >> 8);
		out[i * 4 + 3] = (u8)c->h[i];
	}
	memzero_explicit(c, sizeof(*c));
}

void lifox_sha256(const u8 *data, size_t len, u8 out[32])
{
	struct sha256_ctx c;

	sha256_init(&c);
	sha256_update(&c, data, len);
	sha256_final(&c, out);
}
EXPORT_SYMBOL(lifox_sha256);

void lifox_hmac_sha256(const u8 *key, size_t key_len,
		       const u8 *data, size_t data_len, u8 out[32])
{
	u8 k[64], ipad[64], opad[64], inner[32];
	struct sha256_ctx c;
	int i;

	memset(k, 0, sizeof(k));
	if (key_len > sizeof(k))
		lifox_sha256(key, key_len, k);
	else
		memcpy(k, key, key_len);

	for (i = 0; i < 64; i++) {
		ipad[i] = k[i] ^ 0x36;
		opad[i] = k[i] ^ 0x5c;
	}

	sha256_init(&c);
	sha256_update(&c, ipad, 64);
	sha256_update(&c, data, data_len);
	sha256_final(&c, inner);

	sha256_init(&c);
	sha256_update(&c, opad, 64);
	sha256_update(&c, inner, 32);
	sha256_final(&c, out);

	memzero_explicit(k, sizeof(k));
	memzero_explicit(inner, sizeof(inner));
}
EXPORT_SYMBOL(lifox_hmac_sha256);

/* ------------------------------------------------------------------- KDF */
#define LIFOX_KDF_ROUNDS 4096

int lifox_kdf(const u8 *pass, size_t pass_len,
	      const u8 salt[LIFOX_SALT_SIZE], u8 key[LIFOX_KEY_SIZE])
{
	u8 u[32], t[32];
	int i, round;

	if (!pass || !salt || !key || !pass_len)
		return -EINVAL;

	lifox_hmac_sha256(pass, pass_len, salt, LIFOX_SALT_SIZE, t);
	memcpy(u, t, sizeof(u));
	for (round = 1; round < LIFOX_KDF_ROUNDS; round++) {
		lifox_hmac_sha256(pass, pass_len, u, sizeof(u), u);
		for (i = 0; i < 32; i++)
			t[i] ^= u[i];
	}
	memcpy(key, t, LIFOX_KEY_SIZE);
	memzero_explicit(u, sizeof(u));
	memzero_explicit(t, sizeof(t));
	return 0;
}
EXPORT_SYMBOL(lifox_kdf);

/* -------------------------------------------------------------- ChaCha20 */
static void chacha_quarter(u32 *a, u32 *b, u32 *c, u32 *d)
{
	*a += *b; *d ^= *a; *d = lfx_ror32(*d, 16);
	*c += *d; *b ^= *c; *b = lfx_ror32(*b, 12);
	*a += *b; *d ^= *a; *d = lfx_ror32(*d, 8);
	*c += *d; *b ^= *c; *b = lfx_ror32(*b, 7);
}

static void chacha_block(u32 out[16], const u8 key[32], const u8 nonce[12], u32 counter)
{
	static const char sigma[16] = "expand 32-byte k";
	u32 st[16], x[16];
	int i;

	for (i = 0; i < 4; i++)
		st[i] = ((u32)sigma[i * 4] << 24) | ((u32)sigma[i * 4 + 1] << 16) |
			((u32)sigma[i * 4 + 2] << 8) | (u32)sigma[i * 4 + 3];
	for (i = 0; i < 8; i++)
		st[4 + i] = ((u32)key[i * 4] << 24) | ((u32)key[i * 4 + 1] << 16) |
			    ((u32)key[i * 4 + 2] << 8) | (u32)key[i * 4 + 3];
	st[12] = counter;
	for (i = 0; i < 3; i++)
		st[13 + i] = ((u32)nonce[i * 4] << 24) | ((u32)nonce[i * 4 + 1] << 16) |
			      ((u32)nonce[i * 4 + 2] << 8) | (u32)nonce[i * 4 + 3];

	memcpy(x, st, sizeof(st));
	for (i = 0; i < 10; i++) {
		chacha_quarter(&x[0], &x[4], &x[8], &x[12]);
		chacha_quarter(&x[1], &x[5], &x[9], &x[13]);
		chacha_quarter(&x[2], &x[6], &x[10], &x[14]);
		chacha_quarter(&x[3], &x[7], &x[11], &x[15]);
		chacha_quarter(&x[0], &x[5], &x[10], &x[15]);
		chacha_quarter(&x[1], &x[6], &x[11], &x[12]);
		chacha_quarter(&x[2], &x[7], &x[8], &x[13]);
		chacha_quarter(&x[3], &x[4], &x[9], &x[14]);
	}
	for (i = 0; i < 16; i++)
		out[i] = x[i] + st[i];
	memzero_explicit(st, sizeof(st));
	memzero_explicit(x, sizeof(x));
}

static void chacha20_xor(const u8 key[32], const u8 nonce[12], u32 counter,
			 const u8 *in, u8 *out, size_t len)
{
	u32 blk[16];
	size_t off = 0;

	while (off < len) {
		size_t take = min_t(size_t, 64, len - off);
		int i;

		chacha_block(blk, key, nonce, counter++);
		for (i = 0; i < take; i++)
			out[off + i] = in[off + i] ^ ((const u8 *)blk)[i];
		off += take;
	}
	memzero_explicit(blk, sizeof(blk));
}

/* ------------------------------------------------------------------ AEAD */
static void aead_mac(const u8 mackey[32], const u8 *aad, size_t aad_len,
		     const u8 *buf, size_t len, u8 tag[LIFOX_TAG_SIZE])
{
	struct sha256_ctx c;
	u8 ipad[64], opad[64], inner[32], digest[32], hdr[16];
	int i;

	for (i = 0; i < 32; i++) {
		ipad[i] = mackey[i] ^ 0x36;
		opad[i] = mackey[i] ^ 0x5c;
	}
	for (; i < 64; i++) {
		ipad[i] = 0x36;
		opad[i] = 0x5c;
	}
	for (i = 0; i < 8; i++) {
		hdr[i] = (u8)(((u64)aad_len) >> (8 * i));
		hdr[8 + i] = (u8)(((u64)len) >> (8 * i));
	}

	sha256_init(&c);
	sha256_update(&c, ipad, 64);
	sha256_update(&c, aad, aad_len);
	sha256_update(&c, hdr, sizeof(hdr));
	sha256_update(&c, buf, len);
	sha256_final(&c, inner);

	sha256_init(&c);
	sha256_update(&c, opad, 64);
	sha256_update(&c, inner, 32);
	sha256_final(&c, digest);

	memcpy(tag, digest, LIFOX_TAG_SIZE);
	memzero_explicit(inner, sizeof(inner));
	memzero_explicit(digest, sizeof(digest));
}

static void aead_mac_key(const u8 key[32], const u8 nonce[12], u8 mackey[32])
{
	u32 blk[16];

	chacha_block(blk, key, nonce, 0);
	memcpy(mackey, blk, 32);
	memzero_explicit(blk, sizeof(blk));
}

static int ct_memcmp(const u8 *a, const u8 *b, size_t n)
{
	u8 d = 0;
	size_t i;

	for (i = 0; i < n; i++)
		d |= a[i] ^ b[i];
	return d;
}

void lifox_aead_seal(const u8 key[32], const u8 nonce[12],
		     const u8 *aad, size_t aad_len, u8 *buf, size_t len,
		     u8 tag[16])
{
	u8 mackey[32];

	aead_mac_key(key, nonce, mackey);
	chacha20_xor(key, nonce, 1, buf, buf, len);
	aead_mac(mackey, aad, aad_len, buf, len, tag);
	memzero_explicit(mackey, sizeof(mackey));
}
EXPORT_SYMBOL(lifox_aead_seal);

int lifox_aead_open(const u8 key[32], const u8 nonce[12],
		    const u8 *aad, size_t aad_len, u8 *buf, size_t len,
		    const u8 tag[16])
{
	u8 mackey[32], calc[16];
	int bad;

	aead_mac_key(key, nonce, mackey);
	aead_mac(mackey, aad, aad_len, buf, len, calc);
	bad = ct_memcmp(calc, tag, LIFOX_TAG_SIZE);
	memzero_explicit(mackey, sizeof(mackey));
	memzero_explicit(calc, sizeof(calc));
	if (bad)
		return -EBADMSG;
	chacha20_xor(key, nonce, 1, buf, buf, len);
	return 0;
}
EXPORT_SYMBOL(lifox_aead_open);

/* ------------------------------------------------------------- self test */
static int selftest_sha256(void)
{
	static const u8 expect[32] = {
		0xba, 0x78, 0x16, 0xbf, 0x8f, 0x01, 0xcf, 0xea,
		0x41, 0x41, 0x40, 0xde, 0x5d, 0xae, 0x22, 0x23,
		0xb0, 0x03, 0x61, 0xa3, 0x96, 0x17, 0x7a, 0x9c,
		0xb4, 0x10, 0xff, 0x61, 0xf2, 0x00, 0x15, 0xad
	};
	u8 out[32];

	lifox_sha256((const u8 *)"abc", 3, out);
	return memcmp(out, expect, 32) ? -1 : 0;
}

static int selftest_aead(void)
{
	u8 key[32], nonce[12], tag[16], buf[64];
	const u8 aad[4] = { 1, 2, 3, 4 };
	int i;

	for (i = 0; i < 32; i++)
		key[i] = (u8)i;
	for (i = 0; i < 12; i++)
		nonce[i] = (u8)(i + 1);
	for (i = 0; i < 64; i++)
		buf[i] = (u8)(i * 7);

	lifox_aead_seal(key, nonce, aad, sizeof(aad), buf, sizeof(buf), tag);
	if (lifox_aead_open(key, nonce, aad, sizeof(aad), buf, sizeof(buf), tag))
		return -1;
	for (i = 0; i < 64; i++)
		if (buf[i] != (u8)(i * 7))
			return -1;
	buf[10] ^= 1;
	if (!lifox_aead_open(key, nonce, aad, sizeof(aad), buf, sizeof(buf), tag))
		return -1;
	return 0;
}

static int selftest_kdf(void)
{
	const u8 salt[LIFOX_SALT_SIZE] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16 };
	u8 a[32], b[32];

	if (lifox_kdf((const u8 *)"lifox", 5, salt, a))
		return -1;
	if (lifox_kdf((const u8 *)"lifox", 5, salt, b))
		return -1;
	if (memcmp(a, b, 32))
		return -1;
	if (lifox_kdf((const u8 *)"lifox2", 6, salt, b))
		return -1;
	return memcmp(a, b, 32) ? 0 : -1;
}

int lifox_math_selftest(void)
{
	int rc = 0;

	if (selftest_sha256())
		rc |= 1;
	if (selftest_aead())
		rc |= 2;
	if (selftest_kdf())
		rc |= 4;
	return rc;
}
EXPORT_SYMBOL(lifox_math_selftest);

/* incremental API for callers that hash more than one buffer */
void lifox_sha256_init(struct lifox_sha256_state *s)
{
	sha256_init((struct sha256_ctx *)s);
}
EXPORT_SYMBOL(lifox_sha256_init);

void lifox_sha256_update(struct lifox_sha256_state *s, const u8 *p, size_t n)
{
	sha256_update((struct sha256_ctx *)s, p, n);
}
EXPORT_SYMBOL(lifox_sha256_update);

void lifox_sha256_final(struct lifox_sha256_state *s, u8 out[32])
{
	sha256_final((struct sha256_ctx *)s, out);
}
EXPORT_SYMBOL(lifox_sha256_final);

static int __init lifox_core_init(void)
{
	int rc = lifox_math_selftest();

	pr_info("lifox-math: core selftest %s (mask=0x%x)\n", rc ? "FAILED" : "passed", rc);
	return rc ? -ENODEV : 0;
}
core_initcall(lifox_core_init);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Lifox math core: SHA-256, KDF, ChaCha20/HMAC AEAD");
