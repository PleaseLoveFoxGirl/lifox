/* SPDX-License-Identifier: GPL-2.0 */
/*
 * lifox_wide.c - 128-bit address arithmetic
 *
 * VFS offsets are 64 bit.  Lifox keeps a 128-bit logical address type so that
 * extent arithmetic and range registries can describe objects larger than
 * 2^64 bytes without overflow, and converts to 64 bit only when the value
 * actually fits.  Callers that exceed the 64 bit range get a false return from
 * lifox_waddr_fits_u64() instead of a silent wrap.
 */
#include <linux/lifox_math.h>
#include <linux/module.h>

struct lifox_waddr lifox_waddr_add(struct lifox_waddr a, struct lifox_waddr b)
{
	struct lifox_waddr r;

	r.lo = a.lo + b.lo;
	r.hi = a.hi + b.hi + (r.lo < a.lo);
	return r;
}
EXPORT_SYMBOL(lifox_waddr_add);

struct lifox_waddr lifox_waddr_from_u64(u64 v)
{
	struct lifox_waddr r = { v, 0 };

	return r;
}
EXPORT_SYMBOL(lifox_waddr_from_u64);

struct lifox_waddr lifox_waddr_mul_u64(struct lifox_waddr a, u64 m)
{
	u64 a0 = a.lo & 0xffffffffULL, a1 = a.lo >> 32;
	u64 b0 = m & 0xffffffffULL, b1 = m >> 32;
	u64 ll = a0 * b0, lh = a0 * b1, hl = a1 * b0, hh = a1 * b1;
	struct lifox_waddr r;

	r.lo = ll + (lh << 32) + (hl << 32);
	r.hi = a.hi * m + hh + (lh >> 32) + (hl >> 32) +
	       ((r.lo < ll) ? (1ULL << 32) : 0);
	return r;
}
EXPORT_SYMBOL(lifox_waddr_mul_u64);

struct lifox_waddr lifox_waddr_shift(struct lifox_waddr a, unsigned bits)
{
	struct lifox_waddr r;

	if (bits == 0)
		return a;
	if (bits >= 128)
		return (struct lifox_waddr){ 0, 0 };
	if (bits >= 64) {
		r.hi = 0;
		r.lo = a.hi << (bits - 64);
		return r;
	}
	r.lo = a.lo << bits;
	r.hi = (a.hi << bits) | (a.lo >> (64 - bits));
	return r;
}
EXPORT_SYMBOL(lifox_waddr_shift);

int lifox_waddr_cmp(struct lifox_waddr a, struct lifox_waddr b)
{
	if (a.hi != b.hi)
		return a.hi < b.hi ? -1 : 1;
	if (a.lo != b.lo)
		return a.lo < b.lo ? -1 : 1;
	return 0;
}
EXPORT_SYMBOL(lifox_waddr_cmp);

bool lifox_waddr_fits_u64(struct lifox_waddr a)
{
	return a.hi == 0;
}
EXPORT_SYMBOL(lifox_waddr_fits_u64);

u64 lifox_waddr_lo(struct lifox_waddr a)
{
	return a.lo;
}
EXPORT_SYMBOL(lifox_waddr_lo);

static int __init lifox_wide_init(void)
{
	struct lifox_waddr a = { 5, 1 };
	struct lifox_waddr b = { ~0ULL, 0 };
	struct lifox_waddr c = lifox_waddr_add(a, b);
	int ok = (c.hi == 2 && c.lo == 4);

	c = lifox_waddr_mul_u64(lifox_waddr_from_u64(1ULL << 40), 1ULL << 40);
	ok &= (c.hi == (1ULL << 16) && c.lo == 0);
	ok &= lifox_waddr_fits_u64(lifox_waddr_from_u64(42));
	ok &= !lifox_waddr_fits_u64(a);
	ok &= lifox_waddr_cmp(a, b) > 0;

	pr_info("lifox-math: wide address selftest %s\n", ok ? "passed" : "FAILED");
	return ok ? 0 : -ENODEV;
}
core_initcall(lifox_wide_init);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Lifox 128-bit address arithmetic");
