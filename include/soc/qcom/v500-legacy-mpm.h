/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __QCOM_V500_LEGACY_MPM_H
#define __QCOM_V500_LEGACY_MPM_H

#include <linux/errno.h>

#if defined(CONFIG_ARCH_QCOM) && defined(CONFIG_ARM) && \
	defined(CONFIG_SUSPEND) && defined(CONFIG_RTC_CLASS)
int v500_legacy_mpm_prepare(void);
int v500_legacy_mpm_audit(void);
int v500_legacy_mpm_arm(void);
int v500_legacy_mpm_hsfs_ready(void);
int v500_legacy_mpm_disarm(void);
void v500_legacy_mpm_resume(void);
#else
static inline int v500_legacy_mpm_prepare(void) { return -EOPNOTSUPP; }
static inline int v500_legacy_mpm_audit(void) { return -EOPNOTSUPP; }
static inline int v500_legacy_mpm_arm(void) { return -EOPNOTSUPP; }
static inline int v500_legacy_mpm_hsfs_ready(void) { return -EOPNOTSUPP; }
static inline int v500_legacy_mpm_disarm(void) { return 0; }
static inline void v500_legacy_mpm_resume(void) {}
#endif

#endif
