/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __LINUX_SOC_QCOM_V500_FOOTSWITCH_H__
#define __LINUX_SOC_QCOM_V500_FOOTSWITCH_H__

#include <linux/errno.h>
#include <linux/kconfig.h>
#include <linux/types.h>

enum v500_footswitch_id {
	V500_FOOTSWITCH_GFX3D,
	V500_FOOTSWITCH_MDP,
};

#if IS_REACHABLE(CONFIG_MSM_MMCC_8960)
int v500_mmcc_footswitch(enum v500_footswitch_id id, bool enable);
#else
static inline int v500_mmcc_footswitch(enum v500_footswitch_id id, bool enable)
{
	return -EOPNOTSUPP;
}
#endif

struct device;
#if IS_REACHABLE(CONFIG_MSM_IOMMU)
int v500_gpu_iommu_park(struct device *dev, unsigned long ring_iova);
int v500_gpu_iommu_resume(void);
#else
static inline int v500_gpu_iommu_park(struct device *dev, unsigned long iova) { return -ENODEV; }
static inline int v500_gpu_iommu_resume(void) { return -ENODEV; }
#endif

#endif /* __LINUX_SOC_QCOM_V500_FOOTSWITCH_H__ */
