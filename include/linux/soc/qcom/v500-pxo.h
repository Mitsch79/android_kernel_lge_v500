/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __LINUX_SOC_QCOM_V500_PXO_H__
#define __LINUX_SOC_QCOM_V500_PXO_H__
#include <linux/kconfig.h>
#include <linux/types.h>
struct clk_hw;
bool clk_v500_hw_sleep_unused(struct clk_hw *hw);
#if IS_BUILTIN(CONFIG_MSM_GCC_8960)
const struct clk_hw *v500_gcc_kpss_pll8_parent(struct clk_hw *vote);
bool v500_gcc_kpss_pll8_valid(struct clk_hw *source);
const char *v500_gcc_hsfs_pxo_veto(bool trace);
int v500_gcc_sdc3_park(u32 *saved_ns, bool *changed);
int v500_gcc_sdc3_restore(u32 saved_ns);
#else
static inline bool v500_gcc_kpss_pll8_valid(struct clk_hw *source) { return false; }
static inline const struct clk_hw *v500_gcc_kpss_pll8_parent(struct clk_hw *vote) { return NULL; }
static inline const char *v500_gcc_hsfs_pxo_veto(bool trace) { return "gcc-unavailable"; }
static inline int v500_gcc_sdc3_park(u32 *saved_ns, bool *changed) { *changed = false; return 0; }
static inline int v500_gcc_sdc3_restore(u32 saved_ns) { return 0; }
#endif
bool clk_v500_sdc3_unclaimed(struct clk_hw *root, struct clk_hw *apps, struct clk_hw *bus);
struct clk;
struct qcom_rpm;
const char *clk_v500_fixed_pxo_veto(struct clk *clk);
#if IS_BUILTIN(CONFIG_QCOM_CLK_RPM)
const char *v500_rpmcc_hsfs_pxo_veto(struct qcom_rpm *rpm);
#else
static inline const char *v500_rpmcc_hsfs_pxo_veto(struct qcom_rpm *rpm) { return "rpmcc-absent"; }
#endif
#endif
