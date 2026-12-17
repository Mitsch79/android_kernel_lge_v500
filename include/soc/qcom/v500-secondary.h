// SPDX-License-Identifier: GPL-2.0-only
#ifndef __QCOM_V500_SECONDARY_H
#define __QCOM_V500_SECONDARY_H

/* Values read by the warm entry with the MMU off. */
#define V500_WARM_IDLE		0
#define V500_WARM_HOLD		1
#define V500_WARM_RELEASE	2
#define V500_KRAIT_CORES	4

#ifndef __ASSEMBLY__
#include <linux/types.h>

struct spm_driver_data;

#if defined(CONFIG_ARCH_QCOM) && defined(CONFIG_ARM_QCOM_SPM_CPUIDLE) && \
	defined(CONFIG_HOTPLUG_CPU)
void *v500_secondary_warm_boot_addr(void *resume);
void v500_secondary_register(unsigned int cpu, struct spm_driver_data *spm);
bool v500_secondary_collapse(unsigned int cpu);
bool v500_secondary_wait_powerdown(unsigned int cpu);
bool v500_secondaries_powered_down(void);
void v500_secondary_release(unsigned int cpu);
void v500_secondary_restarted(unsigned int cpu);
#else
static inline void *v500_secondary_warm_boot_addr(void *resume)
{
	return resume;
}

static inline void v500_secondary_register(unsigned int cpu,
					   struct spm_driver_data *spm)
{
}

static inline bool v500_secondary_collapse(unsigned int cpu)
{
	return false;
}

static inline bool v500_secondary_wait_powerdown(unsigned int cpu)
{
	return true;
}

static inline bool v500_secondaries_powered_down(void)
{
	return false;
}

static inline void v500_secondary_release(unsigned int cpu) {}
static inline void v500_secondary_restarted(unsigned int cpu) {}
#endif
#endif
#endif
