/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __SOC_QCOM_V500_RECOVERY_WATCHDOG_H__
#define __SOC_QCOM_V500_RECOVERY_WATCHDOG_H__

#include <linux/errno.h>
#include <linux/kconfig.h>

/*
 * Suspend test only. Arm after device suspend-late and restore before
 * device resume-early, including on paths that skip platform enter.
 */
#if IS_REACHABLE(CONFIG_QCOM_WDT)
int qcom_wdt_v500_recovery_arm(unsigned int seconds);
void qcom_wdt_v500_recovery_restore(void);
#else
static inline int qcom_wdt_v500_recovery_arm(unsigned int seconds)
{
	return -ENODEV;
}

static inline void qcom_wdt_v500_recovery_restore(void) { }
#endif

#endif
