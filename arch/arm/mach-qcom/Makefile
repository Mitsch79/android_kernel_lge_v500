# SPDX-License-Identifier: GPL-2.0-only
obj-$(CONFIG_SMP)	+= platsmp.o
ifeq ($(CONFIG_ARM_QCOM_SPM_CPUIDLE)$(CONFIG_HOTPLUG_CPU),yy)
obj-y			+= v500-secondary.o v500-secondary-entry.o
endif
obj-$(CONFIG_SUSPEND)	+= v500-suspend.o
obj-$(CONFIG_V500_PLATFORM_SUSPEND) += v500-suspend-cpu0.o
obj-$(CONFIG_V500_PLATFORM_SUSPEND) += v500-cpu0-hsfs-entry.o
