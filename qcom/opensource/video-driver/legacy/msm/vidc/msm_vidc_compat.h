/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef MSM_VIDC_COMPAT_H
#define MSM_VIDC_COMPAT_H
struct file;
long msm_vidc_ioctl(struct file *file, unsigned int cmd, unsigned long arg);
#endif
