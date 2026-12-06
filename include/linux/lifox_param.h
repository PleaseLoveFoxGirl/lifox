/* SPDX-License-Identifier: GPL-2.0 */
/*
 * lifox_param.h - boot time parameters shared between the security module and
 * the filesystem.  Values come from the kernel command line
 * (lifox.volume=..., lifox.password=..., lifox.cipher=..., lifox.enforce=...)
 * or from /sys/kernel/debug/lifox/control.
 */
#ifndef _LINUX_LIFOX_PARAM_H
#define _LINUX_LIFOX_PARAM_H

const char *lifox_get_volume(void);
const char *lifox_get_password(void);
const char *lifox_get_cipher(void);
bool lifox_get_enforce(void);

#endif /* _LINUX_LIFOX_PARAM_H */
