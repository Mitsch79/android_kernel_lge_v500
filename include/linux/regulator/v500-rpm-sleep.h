/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef LINUX_REGULATOR_V500_RPM_SLEEP_H
#define LINUX_REGULATOR_V500_RPM_SLEEP_H

#include <linux/errno.h>
#include <linux/kconfig.h>
#include <linux/types.h>

#include "v500-rpm-sleep-policy.h"

struct device;
struct regulator;

/* Local pre-floor data. Global owner inventory and physical entry are separate. */
struct v500_rpm_sleep_snapshot {
	u64 generation;
	struct v500_sleep_vote votes[3];
	struct v500_sleep_rail_words dig;
	struct v500_sleep_rail_words mem;
};

#if IS_REACHABLE(CONFIG_REGULATOR_QCOM_RPM)
int qcom_rpm_v500_register_krait_sleep_owner(struct device *dev,
					   struct regulator *mem,
					   struct regulator *dig);
int qcom_rpm_v500_register_usb_sleep_owner(struct device *dev,
					 struct regulator *vddcx);
int qcom_rpm_v500_set_usb_sleep_ready(struct device *dev, bool ready);
int qcom_rpm_v500_sleep_snapshot(struct v500_rpm_sleep_snapshot *snapshot);
bool qcom_rpm_v500_sleep_snapshot_current(u64 generation);
#else
static inline int qcom_rpm_v500_register_krait_sleep_owner(struct device *dev,
							 struct regulator *mem,
							 struct regulator *dig)
{
	return -EOPNOTSUPP;
}

static inline int qcom_rpm_v500_register_usb_sleep_owner(struct device *dev,
						       struct regulator *vddcx)
{
	return -EOPNOTSUPP;
}

static inline int qcom_rpm_v500_set_usb_sleep_ready(struct device *dev, bool ready)
{
	return -EOPNOTSUPP;
}

static inline int qcom_rpm_v500_sleep_snapshot(struct v500_rpm_sleep_snapshot *snapshot)
{
	return -EOPNOTSUPP;
}

static inline bool qcom_rpm_v500_sleep_snapshot_current(u64 generation)
{
	return false;
}
#endif

#endif
