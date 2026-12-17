/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _V500_AWIFI_DVFS_H
#define _V500_AWIFI_DVFS_H
#include <linux/types.h>

struct regulator;
struct device;
struct clk;

int v500_mdp4_floor(struct device *dev, struct clk *ebi, unsigned long hz);

int v500_reassert_peak(struct device *dev, struct regulator *supply, bool mem);
int v500_krait_target(struct device *cpu, unsigned long hz);
int qcom_rpm_v500_krait_snapshot(u32 *dig, u32 *mem, u32 *khz);

#endif
