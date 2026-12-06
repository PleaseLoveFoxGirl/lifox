/* SPDX-License-Identifier: GPL-2.0 */
/*
 * lifox_math.h - Lifox kernel math core (built-in, no configuration option)
 *
 * Every primitive is allocation free, re-entrant and safe to call from any
 * context with a kernel buffer.  Nothing here sleeps.
 */
#ifndef _LINUX_LIFOX_MATH_H
#define _LINUX_LIFOX_MATH_H

#include <linux/types.h>

#define LIFOX_KEY_SIZE		32
#define LIFOX_NONCE_SIZE	12
#define LIFOX_TAG_SIZE		16
#define LIFOX_SALT_SIZE		16
#define LIFOX_BLOCK_SIZE	4096
#define LIFOX_PAYLOAD_SIZE	(LIFOX_BLOCK_SIZE - LIFOX_TAG_SIZE)

/* 128-bit address used for logical offsets that do not fit in 64 bits */
struct lifox_waddr {
	u64 lo;
	u64 hi;
};

/* hashing */
struct lifox_sha256_state {
	u32 h[8];
	u64 bytes;
	u8 buf[64];
	size_t fill;
};

void lifox_sha256_init(struct lifox_sha256_state *s);
void lifox_sha256_update(struct lifox_sha256_state *s, const u8 *p, size_t n);
void lifox_sha256_final(struct lifox_sha256_state *s, u8 out[32]);

void lifox_sha256(const u8 *data, size_t len, u8 out[32]);
void lifox_hmac_sha256(const u8 *key, size_t key_len,
		       const u8 *data, size_t data_len, u8 out[32]);
int lifox_kdf(const u8 *pass, size_t pass_len,
	      const u8 salt[LIFOX_SALT_SIZE], u8 key[LIFOX_KEY_SIZE]);

/* authenticated encryption: ChaCha20 + HMAC-SHA256 (encrypt-then-MAC) */
void lifox_aead_seal(const u8 key[LIFOX_KEY_SIZE], const u8 nonce[LIFOX_NONCE_SIZE],
		     const u8 *aad, size_t aad_len, u8 *buf, size_t len,
		     u8 tag[LIFOX_TAG_SIZE]);
int lifox_aead_open(const u8 key[LIFOX_KEY_SIZE], const u8 nonce[LIFOX_NONCE_SIZE],
		    const u8 *aad, size_t aad_len, u8 *buf, size_t len,
		    const u8 tag[LIFOX_TAG_SIZE]);

/* 128-bit address arithmetic */
struct lifox_waddr lifox_waddr_add(struct lifox_waddr a, struct lifox_waddr b);
struct lifox_waddr lifox_waddr_mul_u64(struct lifox_waddr a, u64 m);
struct lifox_waddr lifox_waddr_shift(struct lifox_waddr a, unsigned bits);
int lifox_waddr_cmp(struct lifox_waddr a, struct lifox_waddr b);
bool lifox_waddr_fits_u64(struct lifox_waddr a);
u64 lifox_waddr_lo(struct lifox_waddr a);
struct lifox_waddr lifox_waddr_from_u64(u64 v);

int lifox_math_selftest(void);

#endif /* _LINUX_LIFOX_MATH_H */
