/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __SOC_QCOM_V500_L2_SAW_H__
#define __SOC_QCOM_V500_L2_SAW_H__

#include <linux/types.h>

struct device;
struct v500_l2_saw;

/* One owner per V500. Acquisition validates the ID without writing hardware. */
struct v500_l2_saw *v500_l2_saw_get(struct device *dev);

/*
 * Caller must serialize the transaction. Physical GDHS requires the
 * secondary CPUs powered down and PXO and MEM/DIG sleep votes retained.
 * A CPU0-active diagnostic may omit PMIC registers on known L2 hardware
 * without a PMIC arbiter.
 * Both functions run on CPU0 with local IRQs disabled. Restore is
 * idempotent and must be called after both a failed and successful arm.
 */
int v500_l2_saw_arm_gdhs(struct v500_l2_saw *saw, bool allow_no_pmic_arbiter);
int v500_l2_saw_arm_stock_gdhs(struct v500_l2_saw *saw);
/* Prepare the legacy HSFS L2 program after CPU1-3 are physically off. */
int v500_l2_saw_arm_hsfs(struct v500_l2_saw *saw);
int v500_l2_saw_restore(struct v500_l2_saw *saw);

void v500_l2_saw_log(struct v500_l2_saw *saw);
u32 v500_l2_saw_read_ctl(struct v500_l2_saw *saw);

/* Read-only diagnostics. Failure does not affect the PXO-on GDHS path. */
int v500_l2_saw_read_mpm_pending(struct v500_l2_saw *saw, u32 pending[2]);

#endif
