/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef V500_PM8921_SLEEP_ENCODE_H
#define V500_PM8921_SLEEP_ENCODE_H

#ifdef __KERNEL__
#include <linux/errno.h>
#else
#include <errno.h>
#endif

#include "v500-rpm-sleep-policy.h"

/*
 * Encode an exact aggregate for the existing AWIFI S3/L24 SLEEP policy.
 * Zero is an explicit local release. The result is a local payload for the
 * policy to merge with its floors. Validity describes encoding only.
 */
static inline int v500_pm8921_encode_awifi_sleep(enum v500_sleep_resource rail,
					       u32 minimum_uv,
					       struct v500_sleep_rail_words *result)
{
	/* APQ8064 rpm8960_ldo_parts and rpm8960_smps_parts, word zero. */
	const u32 pull_down = 1U << 23;
	const u32 pin_function_none = 4U << 28;
	u32 board_minimum, word1;

	if (!result)
		return -EINVAL;

	/* Peak load is encoded in mA. Other AWIFI fields are zero. */
	switch (rail) {
	case V500_SLEEP_DIG:
		board_minimum = 500000;
		/* PWM bit and 4.80 MHz frequency selector. */
		word1 = 100U | (1U << 23) | (4U << 24);
		break;
	case V500_SLEEP_MEM:
		board_minimum = 750000;
		word1 = 10;
		break;
	default:
		return -EINVAL;
	}

	if (minimum_uv && (minimum_uv < board_minimum || minimum_uv > 1150000))
		return -ERANGE;
	if (minimum_uv % 12500)
		return -EINVAL;

	*result = (struct v500_sleep_rail_words) {
		.valid = true,
		.words = { pull_down | pin_function_none | minimum_uv, word1 },
	};
	return 0;
}

#endif
