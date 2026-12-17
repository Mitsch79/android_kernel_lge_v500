/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef V500_RPM_SLEEP_POLICY_H
#define V500_RPM_SLEEP_POLICY_H

#ifdef __KERNEL__
#include <linux/types.h>
#else
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
typedef uint32_t u32;
#endif

enum v500_sleep_resource {
	V500_SLEEP_PXO,
	V500_SLEEP_DIG,
	V500_SLEEP_MEM,
	V500_SLEEP_CXO,
	V500_SLEEP_RESOURCE_COUNT,
};

enum v500_sleep_owner {
	V500_SLEEP_OWNER_KRAIT = 1U << 0,
	V500_SLEEP_OWNER_USB = 1U << 1,
	V500_SLEEP_OWNER_PXO = 1U << 2,
	V500_SLEEP_OWNER_CXO = 1U << 3,
};

/* AWIFI RPMRS eligibility order, independent of the SAW mode numbers. */
enum v500_sleep_l2 {
	V500_SLEEP_L2_HSFS_OPEN,
	V500_SLEEP_L2_GDHS,
	V500_SLEEP_L2_RETENTION,
	V500_SLEEP_L2_ACTIVE,
};

struct v500_sleep_vote {
	enum v500_sleep_resource resource;
	u32 owner;
	/* Minimum in microvolts for rails, or a binary XO clock vote. */
	u32 minimum;
};

struct v500_sleep_rail_words {
	/* Complete provider shadow before the collapse row floors are applied. */
	bool valid;
	u32 words[2];
};

struct v500_sleep_inputs {
	/* Complete inventory and matching provider shadow captured by the caller. */
	bool ownership_complete;
	u32 owners[V500_SLEEP_RESOURCE_COUNT];
	const struct v500_sleep_vote *votes;
	size_t vote_count;
	struct v500_sleep_rail_words dig;
	struct v500_sleep_rail_words mem;
	u32 dig_low_power;
	u32 mem_low_power;
	bool pxo_low_power;
	enum v500_sleep_l2 l2_request;
	/* BIT(enum v500_sleep_l2) for proven entry and resume paths. */
	u32 qualified_l2_modes;
	bool mpm_ready;
	bool mpm_all_irqs;
	bool mpm_gpio_irqs;
	bool rpm_idle;
	u32 latency_us;
	u32 duration_us;
};

struct v500_sleep_result {
	/* Logical resource order. PXO and CXO use one word, rails use two. */
	u32 words[V500_SLEEP_RESOURCE_COUNT][2];
	enum v500_sleep_l2 l2_mode;
	bool arm_mpm;
	u32 row;
	u32 latency_us;
};

/* A pure calculation for AWIFI full system collapse rows. */
int v500_awifi_sleep_select(const struct v500_sleep_inputs *inputs,
			   struct v500_sleep_result *result);

#endif
