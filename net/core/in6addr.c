// SPDX-License-Identifier: GPL-2.0
/*
 * The reference tree ships without net/ipv6 while several callers still
 * reference in6addr_any.  Provide the constant so the kernel links.
 */
#include <linux/in6.h>
#include <linux/module.h>

const struct in6_addr in6addr_any = IN6ADDR_ANY_INIT;
EXPORT_SYMBOL(in6addr_any);
