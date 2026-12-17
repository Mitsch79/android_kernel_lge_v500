/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __LINUX_SOC_QCOM_V500_XO_H
#define __LINUX_SOC_QCOM_V500_XO_H
#include <linux/kconfig.h>
#include <linux/types.h>
struct qcom_rpm;
#if IS_REACHABLE(CONFIG_MSM_GCC_8960)
bool v500_gcc_hsfs_cxo_ready(void);
#else
static inline bool v500_gcc_hsfs_cxo_ready(void) { return false; }
#endif
#if IS_REACHABLE(CONFIG_QCOM_CLK_RPM)
const char *v500_rpmcc_hsfs_cxo_veto(struct qcom_rpm *rpm);
#else
static inline const char *v500_rpmcc_hsfs_cxo_veto(struct qcom_rpm *rpm) { return "rpmcc-absent"; }
#endif
#endif
