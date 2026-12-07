// SPDX-License-Identifier: GPL-2.0
/*
 * mkfs.lifoxfs - build a Lifox filesystem image
 *
 *   mkfs.lifoxfs [-s sizeMiB] [-n inodes] [-p password] image
 *
 * The on-disk layout is written with explicit little endian offsets so that
 * the tool never depends on the compiler's struct packing.
 */
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define BSIZE		4096
#define PAYLOAD		4080
#define INODE_SIZE	256
#define BITMAP_BITS	(BSIZE * 8)
#define SEALED		0x1u

/* ------------------------------------------------------------ sha256/hmac */
typedef struct {
	uint32_t h[8];
	uint64_t bytes;
	uint8_t buf[64];
	size_t fill;
} sha_t;

static const uint32_t K[64] = {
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

static uint32_t ror(uint32_t v, int n) { return (v >> n) | (v << (32 - n)); }

static void sha_init(sha_t *c)
{
	static const uint32_t iv[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
					0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };
	memcpy(c->h, iv, sizeof(iv));
	c->bytes = 0;
	c->fill = 0;
}

static void sha_compress(sha_t *c, const uint8_t *p)
{
	uint32_t w[64], a, b, cc, d, e, f, g, h;
	int i;

	for (i = 0; i < 16; i++)
		w[i] = (uint32_t)p[i * 4] << 24 | (uint32_t)p[i * 4 + 1] << 16 |
			(uint32_t)p[i * 4 + 2] << 8 | p[i * 4 + 3];
	for (i = 16; i < 64; i++) {
		uint32_t s0 = ror(w[i - 15], 7) ^ ror(w[i - 15], 18) ^ (w[i - 15] >> 3);
		uint32_t s1 = ror(w[i - 2], 17) ^ ror(w[i - 2], 19) ^ (w[i - 2] >> 10);

		w[i] = w[i - 16] + s0 + w[i - 7] + s1;
	}
	a = c->h[0]; b = c->h[1]; cc = c->h[2]; d = c->h[3];
	e = c->h[4]; f = c->h[5]; g = c->h[6]; h = c->h[7];
	for (i = 0; i < 64; i++) {
		uint32_t t1 = h + (ror(e, 6) ^ ror(e, 11) ^ ror(e, 25)) +
				((e & f) ^ (~e & g)) + K[i] + w[i];
		uint32_t t2 = (ror(a, 2) ^ ror(a, 13) ^ ror(a, 22)) +
				((a & b) ^ (a & cc) ^ (b & cc));

		h = g; g = f; f = e; e = d + t1;
		d = cc; cc = b; b = a; a = t1 + t2;
	}
	c->h[0] += a; c->h[1] += b; c->h[2] += cc; c->h[3] += d;
	c->h[4] += e; c->h[5] += f; c->h[6] += g; c->h[7] += h;
}

static void sha_update(sha_t *c, const uint8_t *p, size_t n)
{
	c->bytes += n;
	while (n) {
		size_t take = 64 - c->fill < n ? 64 - c->fill : n;

		memcpy(c->buf + c->fill, p, take);
		c->fill += take;
		p += take;
		n -= take;
		if (c->fill == 64) {
			sha_compress(c, c->buf);
			c->fill = 0;
		}
	}
}

static void sha_final(sha_t *c, uint8_t out[32])
{
	uint64_t bits = c->bytes << 3;
	uint8_t pad[72];
	size_t padlen = c->fill < 56 ? 56 - c->fill : 120 - c->fill;
	int i;

	pad[0] = 0x80;
	memset(pad + 1, 0, padlen - 1);
	for (i = 0; i < 8; i++)
		pad[padlen + i] = (uint8_t)(bits >> (56 - 8 * i));
	sha_update(c, pad, padlen + 8);
	for (i = 0; i < 8; i++) {
		out[i * 4] = c->h[i] >> 24;
		out[i * 4 + 1] = c->h[i] >> 16;
		out[i * 4 + 2] = c->h[i] >> 8;
		out[i * 4 + 3] = c->h[i];
	}
}

static void sha256(const uint8_t *d, size_t n, uint8_t out[32])
{
	sha_t c;

	sha_init(&c);
	sha_update(&c, d, n);
	sha_final(&c, out);
}

static void hmac_sha256(const uint8_t *key, size_t klen,
			const uint8_t *data, size_t dlen, uint8_t out[32])
{
	uint8_t k[64] = { 0 }, ipad[64], opad[64], inner[32];
	sha_t c;
	int i;

	if (klen > 64)
		sha256(key, klen, k);
	else
		memcpy(k, key, klen);
	for (i = 0; i < 64; i++) {
		ipad[i] = k[i] ^ 0x36;
		opad[i] = k[i] ^ 0x5c;
	}
	sha_init(&c);
	sha_update(&c, ipad, 64);
	sha_update(&c, data, dlen);
	sha_final(&c, inner);
	sha_init(&c);
	sha_update(&c, opad, 64);
	sha_update(&c, inner, 32);
	sha_final(&c, out);
}

static void kdf(const char *pass, const uint8_t salt[16], uint8_t key[32])
{
	uint8_t u[32], t[32], initial[20];
	int i, round;

	memcpy(initial, salt, 16);
	initial[16] = 0; initial[17] = 0; initial[18] = 0; initial[19] = 1;
	hmac_sha256((const uint8_t *)pass, strlen(pass), initial, sizeof(initial), t);
	memcpy(u, t, 32);
	for (round = 1; round < 4096; round++) {
		hmac_sha256((const uint8_t *)pass, strlen(pass), u, 32, u);
		for (i = 0; i < 32; i++)
			t[i] ^= u[i];
	}
	memcpy(key, t, 32);
}

/* --------------------------------------------------------------- helpers */
static void put32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = v >> (8 * i); }
static void put64(uint8_t *p, uint64_t v) { for (int i = 0; i < 8; i++) p[i] = v >> (8 * i); }

static int write_bytes(int fd, const uint8_t *buf, size_t len, off_t offset)
{
	size_t done = 0;

	while (done < len) {
		ssize_t n = pwrite(fd, buf + done, len - done, offset + done);

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return -1;
		done += (size_t)n;
	}
	return 0;
}

static int write_block(int fd, uint64_t blk, const uint8_t *buf)
{
	if (blk > (uint64_t)INT64_MAX / BSIZE) {
		errno = EOVERFLOW;
		return -1;
	}
	return write_bytes(fd, buf, BSIZE, (off_t)(blk * BSIZE));
}

static int read_full(int fd, uint8_t *buf, size_t len)
{
	size_t done = 0;

	while (done < len) {
		ssize_t n = read(fd, buf + done, len - done);

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return -1;
		done += (size_t)n;
	}
	return 0;
}

static int parse_u64(const char *s, uint64_t *out)
{
	char *end;
	unsigned long long value;

	if (!s || !*s || *s == '-')
		return -1;
	errno = 0;
	value = strtoull(s, &end, 10);
	if (errno || *end)
		return -1;
	*out = (uint64_t)value;
	return 0;
}

static int zero_block(int fd, uint64_t blk)
{
	uint8_t z[BSIZE];

	memset(z, 0, sizeof(z));
	return write_block(fd, blk, z);
}

static void die(const char *msg)
{
	fprintf(stderr, "mkfs.lifoxfs: %s (%s)\n", msg, strerror(errno));
	exit(1);
}

int main(int argc, char **argv)
{
	uint64_t size_mib = 64, inodes = 1024;
	const char *pass = NULL, *image = NULL;
	uint8_t sb[BSIZE], key[32], check[32], salt[16];
	uint64_t total, bitmap_blocks, itab_blocks, data_start, free_blocks;
	int fd, i, opt;
	bool force = false;

	while ((opt = getopt(argc, argv, "fs:n:p:")) != -1) {
		switch (opt) {
		case 'f': force = true; break;
		case 's': if (parse_u64(optarg, &size_mib)) return 2; break;
		case 'n': if (parse_u64(optarg, &inodes)) return 2; break;
		case 'p': pass = optarg; break;
		default:
			fprintf(stderr, "usage: %s [-f] [-s MiB] [-n inodes] [-p password] image\n", argv[0]);
			return 1;
		}
	}
	if (optind >= argc) {
		fprintf(stderr, "usage: %s [-f] [-s MiB] [-n inodes] [-p password] image\n", argv[0]);
		return 1;
	}
	image = argv[optind];
	if (size_mib < 8 || size_mib > 16777216 || inodes < 16 || inodes > 65536 ||
	    (pass && (!*pass || strlen(pass) > 127))) {
		fprintf(stderr, "mkfs.lifoxfs: 8..16777216 MiB, 16..65536 inodes and a nonempty password required\n");
		return 1;
	}

	total = size_mib << 20;
	if (total % BSIZE)
		total -= total % BSIZE;
	total /= BSIZE;				/* in blocks */

	bitmap_blocks = (total + BITMAP_BITS - 1) / BITMAP_BITS;
	itab_blocks = (inodes * INODE_SIZE + BSIZE - 1) / BSIZE;
	data_start = 1 + bitmap_blocks + itab_blocks;
	if (data_start >= total) {
		fprintf(stderr, "mkfs.lifoxfs: image too small for metadata\n");
		return 1;
	}
	free_blocks = total - data_start;

	fd = open(image, O_RDWR | O_CREAT | (force ? O_TRUNC : O_EXCL), 0644);
	if (fd < 0)
		die("cannot create image");
	if (ftruncate(fd, (off_t)(total * BSIZE)))
		die("cannot size image");

	/* superblock */
	memset(sb, 0, sizeof(sb));
	memcpy(sb, "LFXFS1", 6);
	put32(sb + 8, 2);
	put32(sb + 12, BSIZE);
	put64(sb + 16, total);
	put64(sb + 24, 1);
	put64(sb + 32, bitmap_blocks);
	put64(sb + 40, 1 + bitmap_blocks);
	put64(sb + 48, itab_blocks);
	put32(sb + 56, INODE_SIZE);
	put64(sb + 64, free_blocks);
	put64(sb + 72, inodes - 1);
	put64(sb + 80, 1);

	if (pass) {
		int ur = open("/dev/urandom", O_RDONLY);

		if (ur < 0)
			die("cannot open /dev/urandom");
		if (read_full(ur, salt, sizeof(salt)))
			die("cannot read salt");
		close(ur);
		kdf(pass, salt, key);
		sha256(key, 32, check);
		memcpy(sb + 88, salt, 16);
		memcpy(sb + 104, check, 16);
		put32(sb + 60, SEALED);
	}
	if (write_block(fd, 0, sb))
		die("cannot write superblock");

	/* bitmap: metadata blocks used, tail of the last bitmap block used */
	for (i = 0; i < (int)bitmap_blocks; i++) {
		uint8_t bm[BSIZE];
		uint64_t base = (uint64_t)i * BITMAP_BITS;
		int b;

		memset(bm, 0, sizeof(bm));
		for (b = 0; b < BITMAP_BITS; b++) {
			uint64_t blk = base + b;

			if (blk < data_start || blk >= total)
				bm[b / 8] |= 1u << (b % 8);
		}
		if (write_block(fd, 1 + i, bm))
			die("cannot write bitmap");
	}

	/* inode table */
	for (i = 0; i < (int)itab_blocks; i++)
		if (zero_block(fd, 1 + bitmap_blocks + i))
			die("cannot write inode table");

	/* root inode, number 1 */
	{
		uint8_t node[INODE_SIZE];
		uint8_t *p;

		memset(node, 0, sizeof(node));
		p = node;
		p[0] = 0xed; p[1] = 0x41;			/* S_IFDIR | 0755 */
		put32(p + 36, 2);				/* nlink = 2 */
		if (write_bytes(fd, node, INODE_SIZE,
				(off_t)((1 + bitmap_blocks) * BSIZE + INODE_SIZE)))
			die("cannot write root inode");
	}

	if (fsync(fd))
		die("cannot sync image");
	if (close(fd))
		die("cannot close image");
	printf("lifoxfs: %s: %llu blocks, %llu free, %llu inodes%s\n", image,
	       (unsigned long long)total, (unsigned long long)free_blocks,
	       (unsigned long long)inodes, pass ? ", sealed" : "");
	return 0;
}
