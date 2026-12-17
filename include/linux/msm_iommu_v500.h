/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_MSM_IOMMU_V500_H
#define _LINUX_MSM_IOMMU_V500_H

#include <linux/types.h>

struct iommu_domain;

int msm_iommu_v500_check_mapping(struct iommu_domain *domain, dma_addr_t iova,
				  phys_addr_t expected);
int msm_iommu_v500_verify_routes(struct iommu_domain *domain, bool replay);
void msm_iommu_v500_log_faults(struct iommu_domain *domain, u8 mid_a, u8 mid_b);

#endif
