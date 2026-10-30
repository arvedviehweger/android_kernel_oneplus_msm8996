/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Legacy (pre-4.12) ION userspace ABI, see ion_legacy.c.
 */
#ifndef _ION_LEGACY_H
#define _ION_LEGACY_H

#include <linux/fs.h>

#ifdef CONFIG_ION_LEGACY_ABI
int ion_legacy_open(struct inode *inode, struct file *filp);
int ion_legacy_release(struct inode *inode, struct file *filp);
long ion_legacy_ioctl(struct file *filp, unsigned int cmd, unsigned long arg);
#endif

#endif /* _ION_LEGACY_H */
