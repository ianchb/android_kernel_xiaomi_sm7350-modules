/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#ifndef __QSEECOM_PRIV_H_
#define __QSEECOM_PRIV_H_

#include <linux/types.h>

#if (!IS_ENABLED(CONFIG_QSEECOM) && !IS_ENABLED(CONFIG_ARCH_SA8155)) || \
	(IS_ENABLED(CONFIG_QSEECOM_COMPAT) && IS_ENABLED(CONFIG_QSEECOM_PROXY))
int get_qseecom_kernel_fun_ops(void);
#endif


#endif
