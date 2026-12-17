/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __QCOM_V500_SUSPEND_CPU0_H
#define __QCOM_V500_SUSPEND_CPU0_H

struct device;

/* Saved on CPU0's suspend stack before the last all-level cache flush. */
struct v500_cpu0_handoff {
	u32 mux[5];
	u32 vctl;
	u32 data0;
	u32 data1;
};

int v500_cpu0_qsb_prepare(void __iomem *base, struct v500_cpu0_handoff *saved);
void v500_cpu0_qsb_restore(void __iomem *base, const struct v500_cpu0_handoff *saved);

void __iomem *v500_cpu0_saw_get(struct device *dev);
void v500_cpu0_saw_log(void __iomem *base);
int v500_cpu0_saw_arm(void __iomem *base);
int v500_cpu0_saw_restore(void __iomem *base);

#endif
