/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef LIFOX_MATH_H
#define LIFOX_MATH_H

#ifdef __KERNEL__
#include <linux/types.h>
#include <linux/stddef.h>
#else
#include <stddef.h>
#include <stdint.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ---------- SHA-256 ---------- */
typedef struct {
	uint32_t h[8];
	uint64_t len;
	uint8_t buf[64];
	uint32_t buflen;
} lifox_sha256_ctx;

void lifox_sha256_init(lifox_sha256_ctx *c);
void lifox_sha256_update(lifox_sha256_ctx *c, const void *data, size_t len);
void lifox_sha256_final(lifox_sha256_ctx *c, uint8_t out[32]);
void lifox_sha256(const void *data, size_t len, uint8_t out[32]);
void lifox_hmac_sha256(const uint8_t *key, size_t keylen,
		       const uint8_t *data, size_t len, uint8_t out[32]);

/* ---------- CSPRNG boundary ---------- */
typedef int (*lifox_rng_fn)(void *out, size_t len);

void lifox_math_set_rng(lifox_rng_fn fn);
int lifox_rng_bytes(void *out, size_t len);
uint32_t lifox_rng_below(uint32_t bound);

/* ---------- constant time / memory ---------- */
int lifox_consttime_compare(const void *a, const void *b, size_t len);
static inline int lifox_consttime_eq(const void *a, const void *b, size_t len)
{
	return lifox_consttime_compare(a, b, len) == 0;
}
void lifox_secure_zero(void *p, size_t len);

/* ---------- ChaCha20 / HChaCha20 (RFC 8439 building blocks) ---------- */
void lifox_chacha20_block(const uint8_t key[32], uint32_t counter,
			  const uint8_t nonce[12], uint8_t out[64]);
/* Returns -1 for invalid arguments or counter exhaustion.  Exact in-place
 * operation is supported; partially overlapping buffers are not. */
int lifox_chacha20_xor(const uint8_t key[32], uint32_t counter,
		       const uint8_t nonce[12], const uint8_t *in,
		       uint8_t *out, size_t len);
void lifox_hchacha20(const uint8_t key[32], const uint8_t nonce[16],
		     uint8_t out[32]);

/* ---------- [T1] GF(2) blocked linear layer ---------- */
typedef struct {
	uint64_t row[64];
} lifox_gf2m;

void lifox_gf2m_identity(lifox_gf2m *m);
int lifox_gf2m_random(lifox_gf2m *m);
int lifox_gf2m_mul(const lifox_gf2m *a, const lifox_gf2m *b, lifox_gf2m *out);
int lifox_gf2m_inv(const lifox_gf2m *m, lifox_gf2m *out);
uint64_t lifox_gf2m_apply(const lifox_gf2m *m, uint64_t x);
int lifox_gf2m_rank(const lifox_gf2m *m);

/* ---------- [T2] PFR additive-energy health ---------- */
/* Additive energy ratio in 8.24 fixed point (1.0 == 0x01000000). */
uint64_t lifox_pfr_energy(const uint8_t *data, size_t len);
int lifox_pfr_health(const uint8_t *data, size_t len);

/* ---------- [T3] aperiodic tiling schedule ---------- */
typedef struct {
	uint8_t seed[32];
	uint32_t counter;
} lifox_tiler;

void lifox_tiler_init(lifox_tiler *t, const uint8_t seed[32]);
uint32_t lifox_tiler_next(lifox_tiler *t, uint32_t bound);
uint32_t lifox_tiler_bit(lifox_tiler *t, uint32_t index);

/* ---------- [T6] cluster mutation schedule ---------- */
typedef struct {
	uint64_t y[4];
	uint32_t steps;
	uint8_t seed[32];
} lifox_cluster;

void lifox_cluster_init(lifox_cluster *c, const uint8_t seed[32]);
void lifox_cluster_mutate(lifox_cluster *c, uint32_t steps);
void lifox_cluster_derive(const lifox_cluster *c, uint8_t out[32]);

/* ---------- [T4] regularity digest ---------- */
typedef struct {
	uint32_t chunk;
	uint64_t len;
	uint32_t leaves;
	uint8_t root[32];
	uint32_t s0, s1, s2;
	uint32_t finalized;
	uint8_t leaf[4096];
	uint32_t leaf_len;
	uint8_t mmr[64][32];
	uint32_t mmr_h[64];
	uint32_t mmr_n;
	uint32_t idx;
} lifox_regularity;

int lifox_regularity_init(lifox_regularity *d, uint32_t chunk);
int lifox_regularity_update(lifox_regularity *d, const uint8_t *data, size_t len);
int lifox_regularity_final(lifox_regularity *d);
int lifox_regularity_digest(const uint8_t *data, size_t len, uint32_t chunk,
			    lifox_regularity *d);
int lifox_regularity_verify(const uint8_t *data, size_t len,
			    const lifox_regularity *d, size_t *damage_offset);

/* ---------- [T5] integrable subset sampling ---------- */
int lifox_sample_subset(uint32_t n, uint32_t k, const uint8_t seed[32],
			uint32_t *out, uint32_t cap);

/* ---------- [T7] TC-style cyclic trace combiner ---------- */
void lifox_tc_hash(const void *data, size_t len, const uint8_t domain[16],
		   uint8_t out[32]);

/* Known-answer tests for the math primitives; 0 means pass. */
int lifox_math_selftest(void);

/* Lifox kernel disk-format and legacy API compatibility. */
#define LIFOX_KEY_SIZE 32
#define LIFOX_NONCE_SIZE 12
#define LIFOX_XNONCE_SIZE 24
#define LIFOX_TAG_SIZE 16
#define LIFOX_SALT_SIZE 16
#define LIFOX_BLOCK_SIZE 4096
#define LIFOX_PLAIN_PAYLOAD_SIZE LIFOX_BLOCK_SIZE
#define LIFOX_PAYLOAD_SIZE (LIFOX_BLOCK_SIZE - LIFOX_TAG_SIZE - LIFOX_XNONCE_SIZE)

typedef lifox_sha256_ctx lifox_sha256_state;

int lifox_kdf(const uint8_t *pass, size_t pass_len,
	      const uint8_t salt[LIFOX_SALT_SIZE], uint8_t key[LIFOX_KEY_SIZE]);
void lifox_aead_seal(const uint8_t key[LIFOX_KEY_SIZE],
		     const uint8_t nonce[LIFOX_NONCE_SIZE],
		     const uint8_t *aad, size_t aad_len, uint8_t *buf, size_t len,
		     uint8_t tag[LIFOX_TAG_SIZE]);
int lifox_aead_open(const uint8_t key[LIFOX_KEY_SIZE],
		    const uint8_t nonce[LIFOX_NONCE_SIZE],
		    const uint8_t *aad, size_t aad_len, uint8_t *buf, size_t len,
		    const uint8_t tag[LIFOX_TAG_SIZE]);
int lifox_aead_encrypt(const uint8_t key[32], const uint8_t nonce[24],
		       const uint8_t *aad, size_t aad_len,
		       const uint8_t *in, size_t len, uint8_t *out,
		       uint8_t tag[16]);
int lifox_aead_decrypt(const uint8_t key[32], const uint8_t nonce[24],
		       const uint8_t *aad, size_t aad_len,
		       const uint8_t *in, size_t len, const uint8_t tag[16],
		       uint8_t *out);

struct lifox_waddr { uint64_t lo; uint64_t hi; };
struct lifox_waddr lifox_waddr_add(struct lifox_waddr a, struct lifox_waddr b);
struct lifox_waddr lifox_waddr_mul_u64(struct lifox_waddr a, uint64_t m);
struct lifox_waddr lifox_waddr_shift(struct lifox_waddr a, unsigned int bits);
int lifox_waddr_cmp(struct lifox_waddr a, struct lifox_waddr b);
bool lifox_waddr_fits_u64(struct lifox_waddr a);
uint64_t lifox_waddr_lo(struct lifox_waddr a);
struct lifox_waddr lifox_waddr_from_u64(uint64_t v);

#ifdef __cplusplus
}
#endif

#endif /* LIFOX_MATH_H */
