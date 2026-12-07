// SPDX-License-Identifier: GPL-2.0-only
/* Legacy Lifox kernel APIs backed by the standard portable primitives. */
#include <linux/lifox_math.h>
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/init.h>
#include <linux/module.h>
#include <linux/string.h>

#define LIFOX_PBKDF2_ROUNDS 4096U

struct legacy_hmac {
	lifox_sha256_ctx inner;
	uint8_t opad[64];
};

static void legacy_hmac_init(struct legacy_hmac *h, const uint8_t *key,
			     size_t key_len)
{
	uint8_t k[64] = { 0 };
	uint8_t pad[64];
	size_t i;

	if (key_len > 64)
		lifox_sha256(key, key_len, k);
	else if (key_len)
		memcpy(k, key, key_len);
	for (i = 0; i < 64; i++) {
		pad[i] = k[i] ^ 0x36;
		h->opad[i] = k[i] ^ 0x5c;
	}
	lifox_sha256_init(&h->inner);
	lifox_sha256_update(&h->inner, pad, sizeof(pad));
	memzero_explicit(k, sizeof(k));
	memzero_explicit(pad, sizeof(pad));
}

static void legacy_hmac_update(struct legacy_hmac *h, const uint8_t *data,
			       size_t len)
{
	if (len)
		lifox_sha256_update(&h->inner, data, len);
}

static void legacy_hmac_final(struct legacy_hmac *h, uint8_t out[32])
{
	uint8_t inner[32];
	lifox_sha256_ctx outer;

	lifox_sha256_final(&h->inner, inner);
	lifox_sha256_init(&outer);
	lifox_sha256_update(&outer, h->opad, sizeof(h->opad));
	lifox_sha256_update(&outer, inner, sizeof(inner));
	lifox_sha256_final(&outer, out);
	memzero_explicit(inner, sizeof(inner));
	memzero_explicit(&outer, sizeof(outer));
	memzero_explicit(h, sizeof(*h));
}

int lifox_kdf(const uint8_t *pass, size_t pass_len,
	      const uint8_t salt[LIFOX_SALT_SIZE], uint8_t key[LIFOX_KEY_SIZE])
{
	uint8_t u[32];
	uint8_t initial[20];
	unsigned int i;

	if (!pass || !salt || !key)
		return -EINVAL;
	memcpy(initial, salt, LIFOX_SALT_SIZE);
	initial[16] = 0; initial[17] = 0; initial[18] = 0; initial[19] = 1;
	lifox_hmac_sha256(pass, pass_len, initial, sizeof(initial), u);
	memcpy(key, u, sizeof(u));
	for (i = 1; i < LIFOX_PBKDF2_ROUNDS; i++) {
		lifox_hmac_sha256(pass, pass_len, u, sizeof(u), u);
		key[0] ^= u[0]; key[1] ^= u[1]; key[2] ^= u[2];
		key[3] ^= u[3]; key[4] ^= u[4]; key[5] ^= u[5];
		key[6] ^= u[6]; key[7] ^= u[7]; key[8] ^= u[8];
		key[9] ^= u[9]; key[10] ^= u[10]; key[11] ^= u[11];
		key[12] ^= u[12]; key[13] ^= u[13]; key[14] ^= u[14];
		key[15] ^= u[15]; key[16] ^= u[16]; key[17] ^= u[17];
		key[18] ^= u[18]; key[19] ^= u[19]; key[20] ^= u[20];
		key[21] ^= u[21]; key[22] ^= u[22]; key[23] ^= u[23];
		key[24] ^= u[24]; key[25] ^= u[25]; key[26] ^= u[26];
		key[27] ^= u[27]; key[28] ^= u[28]; key[29] ^= u[29];
		key[30] ^= u[30]; key[31] ^= u[31];
	}
	memzero_explicit(u, sizeof(u));
	memzero_explicit(initial, sizeof(initial));
	return 0;
}
EXPORT_SYMBOL(lifox_kdf);

static void legacy_mac(const uint8_t mac_key[32], const uint8_t *aad,
		       size_t aad_len, const uint8_t *ciphertext, size_t len,
		       uint8_t out[16])
{
	struct legacy_hmac h;
	uint64_t aad_bits = (uint64_t)aad_len * 8;
	uint64_t data_bits = (uint64_t)len * 8;
	uint8_t digest[32];
	uint8_t header[16];
	unsigned int i;

	for (i = 0; i < 8; i++) {
		header[i] = (uint8_t)(aad_bits >> (8 * i));
		header[8 + i] = (uint8_t)(data_bits >> (8 * i));
	}
	legacy_hmac_init(&h, mac_key, 32);
	if (aad && aad_len)
		legacy_hmac_update(&h, aad, aad_len);
	legacy_hmac_update(&h, header, sizeof(header));
	if (len)
		legacy_hmac_update(&h, ciphertext, len);
	legacy_hmac_final(&h, digest);
	memcpy(out, digest, 16);
	memzero_explicit(digest, sizeof(digest));
	memzero_explicit(&h, sizeof(h));
}

void lifox_aead_seal(const uint8_t key[LIFOX_KEY_SIZE],
		     const uint8_t nonce[LIFOX_NONCE_SIZE],
		     const uint8_t *aad, size_t aad_len, uint8_t *buf, size_t len,
		     uint8_t tag[LIFOX_TAG_SIZE])
{
	uint8_t block[64];

	if (!key || !nonce || (!buf && len) || !tag)
		return;
	lifox_chacha20_block(key, 0, nonce, block);
	if (len && lifox_chacha20_xor(key, 1, nonce, buf, buf, len)) {
		memset(tag, 0, LIFOX_TAG_SIZE);
		goto out;
	}
	legacy_mac(block, aad, aad_len, buf, len, tag);
out:
	memzero_explicit(block, sizeof(block));
}
EXPORT_SYMBOL(lifox_aead_seal);

int lifox_aead_open(const uint8_t key[LIFOX_KEY_SIZE],
		    const uint8_t nonce[LIFOX_NONCE_SIZE],
		    const uint8_t *aad, size_t aad_len, uint8_t *buf, size_t len,
		    const uint8_t tag[LIFOX_TAG_SIZE])
{
	uint8_t block[64];
	uint8_t expected[16];
	int rc = 0;

	if (!key || !nonce || (!buf && len) || !tag)
		return -EINVAL;
	lifox_chacha20_block(key, 0, nonce, block);
	legacy_mac(block, aad, aad_len, buf, len, expected);
	if (!lifox_consttime_eq(expected, tag, sizeof(expected))) {
		rc = -EBADMSG;
		goto out;
	}
	if (len)
		rc = lifox_chacha20_xor(key, 1, nonce, buf, buf, len);
out:
	memzero_explicit(block, sizeof(block));
	memzero_explicit(expected, sizeof(expected));
	return rc;
}
EXPORT_SYMBOL(lifox_aead_open);

static int __init lifox_core_init(void)
{
	static const uint8_t salt[16] = { 0 };
	uint8_t a[32], b[32], nonce[12] = { 0 }, tag[16];
	uint8_t message[] = "lifox-legacy-test";
	int mask = lifox_math_selftest();

	if (lifox_kdf((const uint8_t *)"lifox", 5, salt, a) ||
	    lifox_kdf((const uint8_t *)"lifox", 5, salt, b) ||
	    !lifox_consttime_eq(a, b, sizeof(a)))
		mask |= 1;
	if (lifox_kdf((const uint8_t *)"lifox2", 6, salt, b) ||
	    lifox_consttime_eq(a, b, sizeof(a)))
		mask |= 2;
	lifox_aead_seal(a, nonce, NULL, 0, message, sizeof(message), tag);
	if (lifox_aead_open(a, nonce, NULL, 0, message, sizeof(message), tag))
		mask |= 4;
	tag[0] ^= 1;
	if (lifox_aead_open(a, nonce, NULL, 0, message, sizeof(message), tag) != -EBADMSG)
		mask |= 8;
	memzero_explicit(a, sizeof(a));
	memzero_explicit(b, sizeof(b));
	pr_info("lifox-math: standard primitive and legacy API selftest %s (mask=0x%x)\n",
		mask ? "FAILED" : "passed", mask);
	return mask ? -ENODEV : 0;
}
core_initcall(lifox_core_init);

EXPORT_SYMBOL(lifox_sha256);
EXPORT_SYMBOL(lifox_sha256_init);
EXPORT_SYMBOL(lifox_sha256_update);
EXPORT_SYMBOL(lifox_sha256_final);
EXPORT_SYMBOL(lifox_hmac_sha256);
EXPORT_SYMBOL(lifox_math_selftest);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Lifox standard math core and legacy authenticated-encryption API");
