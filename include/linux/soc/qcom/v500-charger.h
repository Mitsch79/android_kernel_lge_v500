/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __LINUX_SOC_QCOM_V500_CHARGER_H__
#define __LINUX_SOC_QCOM_V500_CHARGER_H__

#include <linux/types.h>

#ifdef CONFIG_OF_EARLY_FLATTREE
bool v500_is_charger_boot(void);
bool v500_charger_active(void);
#else
static inline bool v500_is_charger_boot(void)
{
	return false;
}

static inline bool v500_charger_active(void)
{
	return false;
}
#endif

#endif /* __LINUX_SOC_QCOM_V500_CHARGER_H__ */
