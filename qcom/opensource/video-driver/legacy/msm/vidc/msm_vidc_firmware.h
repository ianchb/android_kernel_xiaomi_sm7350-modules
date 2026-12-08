/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _MSM_VIDC_FIRMWARE_H_
#define _MSM_VIDC_FIRMWARE_H_

struct device;

int msm_vidc_boot_firmware(struct device *dev, const char *name);
int msm_vidc_shutdown_firmware(void);

#endif
