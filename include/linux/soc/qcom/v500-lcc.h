/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __LINUX_SOC_QCOM_V500_LCC_H__
#define __LINUX_SOC_QCOM_V500_LCC_H__

#include <linux/kconfig.h>
#include <linux/types.h>

#if IS_BUILTIN(CONFIG_MSM_LCC_8960)
struct clk_hw;
bool clk_v500_lcc_unused(struct clk_hw *hw);
/* CPU0/noirq, AP-facing audio clocks only. LPASS/Q6 and GCC PLL4 votes
 * require separate ownership accounting before lowering a SLEEP vote.
 */
bool v500_lcc_hsfs_pxo_ready(void);
#else
static inline bool v500_lcc_hsfs_pxo_ready(void) { return false; }
#endif
#endif
