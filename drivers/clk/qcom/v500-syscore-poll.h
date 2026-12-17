/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __QCOM_CLK_V500_SYSCORE_POLL_H__
#define __QCOM_CLK_V500_SYSCORE_POLL_H__

#include <linux/delay.h>
#include <linux/regmap.h>

/* timekeeping is suspended around platform_suspend_ops.enter(). */
static inline int v500_syscore_poll(struct regmap *map, unsigned int reg,
                                    u32 mask, u32 expected, unsigned int retries)
{
	u32 value;
	int ret;

	for (;;) {
		ret = regmap_read(map, reg, &value);
		if (ret || (value & mask) == (expected & mask))
			return ret;
		if (!retries--)
			return -ETIMEDOUT;
		udelay(1);
	}
}

#endif
