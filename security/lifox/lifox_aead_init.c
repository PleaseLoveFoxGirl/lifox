// SPDX-License-Identifier: GPL-2.0-only
#include <linux/init.h>
#include <linux/module.h>
#include <linux/random.h>
#include "lifox_aead.h"

static int lifox_kernel_random(void *out, size_t len)
{
	if (!out && len)
		return LIFOX_ERR_ARG;
	get_random_bytes(out, len);
	return LIFOX_OK;
}

static int __init lifox_aead_selftest_init(void)
{
	int rc;

	lifox_math_set_rng(lifox_kernel_random);
	rc = lifox_selftest();
	pr_info("lifox-security: standard AEAD selftest %s\n", rc ? "FAILED" : "passed");
	return rc ? -ENODEV : 0;
}
core_initcall(lifox_aead_selftest_init);

EXPORT_SYMBOL(lifox_aead_encrypt);
EXPORT_SYMBOL(lifox_aead_decrypt);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Lifox standard XChaCha20-Poly1305 kernel adapter");
