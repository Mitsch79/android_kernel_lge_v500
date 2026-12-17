/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __LINUX_SOC_QCOM_V500_MMCC_H__
#define __LINUX_SOC_QCOM_V500_MMCC_H__

#include <linux/kconfig.h>
#include <linux/types.h>

#if IS_BUILTIN(CONFIG_MSM_MMCC_8960)
/* APQ8064 HLOS multimedia roots, local PLLs and direct crystal branches. */
bool v500_mmcc_hsfs_pxo_ready(void);
#else
static inline bool v500_mmcc_hsfs_pxo_ready(void) { return false; }
#endif
#endif
