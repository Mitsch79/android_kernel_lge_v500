/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __LINUX_SOC_QCOM_V500_KRAIT_H__
#define __LINUX_SOC_QCOM_V500_KRAIT_H__

#include <linux/kconfig.h>
#include <linux/types.h>

#if IS_BUILTIN(CONFIG_KPSS_XCC)
/* Final CPU0/noirq check of the five direct KPSS PXO parents. */
bool v500_krait_hsfs_pxo_ready(void);
#else
static inline bool v500_krait_hsfs_pxo_ready(void) { return false; }
#endif

#if IS_REACHABLE(CONFIG_KRAITCC) && IS_ENABLED(CONFIG_SUSPEND) && IS_ENABLED(CONFIG_CPU_FREQ)
bool v500_krait_standby_l2_is_ready(void);
bool v500_krait_standby_is_charger_boot(void);
bool v500_krait_platform_clocks_requested(void);
bool v500_krait_platform_clocks_ready(void);
#else
static inline bool v500_krait_platform_clocks_requested(void)
{
	return false;
}

static inline bool v500_krait_platform_clocks_ready(void)
{
	return false;
}

static inline bool v500_krait_standby_l2_is_ready(void)
{
	return true;
}
static inline bool v500_krait_standby_is_charger_boot(void)
{
	return false;
}
#endif

#endif
