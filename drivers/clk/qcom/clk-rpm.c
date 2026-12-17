// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2016, Linaro Limited
 * Copyright (c) 2014, The Linux Foundation. All rights reserved.
 */

#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/err.h>
#include <linux/export.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/mfd/qcom_rpm.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/platform_device.h>
#include <linux/suspend.h>
#include <linux/soc/qcom/v500-xo.h>
#include <linux/soc/qcom/v500-pxo.h>

#include <dt-bindings/mfd/qcom-rpm.h>
#include <dt-bindings/clock/qcom,rpmcc.h>

#define QCOM_RPM_MISC_CLK_TYPE				0x306b6c63
#define QCOM_RPM_SCALING_ENABLE_ID			0x2
#define QCOM_RPM_XO_MODE_ON				0x2

static const struct clk_parent_data gcc_pxo[] = {
	{ .fw_name = "pxo", .name = "pxo_board" },
};

static const struct clk_parent_data gcc_cxo[] = {
	{ .fw_name = "cxo", .name = "cxo_board" },
};

#define DEFINE_CLK_RPM(_platform, _name, _active, r_id)			      \
	static struct clk_rpm _platform##_##_active;			      \
	static struct clk_rpm _platform##_##_name = {			      \
		.rpm_clk_id = (r_id),					      \
		.peer = &_platform##_##_active,				      \
		.rate = INT_MAX,					      \
		.hw.init = &(struct clk_init_data){			      \
			.ops = &clk_rpm_ops,				      \
			.name = #_name,					      \
			.parent_data = gcc_pxo,				      \
			.num_parents = ARRAY_SIZE(gcc_pxo),		      \
		},							      \
	};								      \
	static struct clk_rpm _platform##_##_active = {			      \
		.rpm_clk_id = (r_id),					      \
		.peer = &_platform##_##_name,				      \
		.active_only = true,					      \
		.rate = INT_MAX,					      \
		.hw.init = &(struct clk_init_data){			      \
			.ops = &clk_rpm_ops,				      \
			.name = #_active,				      \
			.parent_data = gcc_pxo,				      \
			.num_parents = ARRAY_SIZE(gcc_pxo),		      \
		},							      \
	}

#define DEFINE_CLK_RPM_XO_BUFFER(_platform, _name, _active, offset)	      \
	static struct clk_rpm _platform##_##_name = {			      \
		.rpm_clk_id = QCOM_RPM_CXO_BUFFERS,			      \
		.xo_offset = (offset),					      \
		.hw.init = &(struct clk_init_data){			      \
			.ops = &clk_rpm_xo_ops,			      \
			.name = #_name,					      \
			.parent_data = gcc_cxo,				      \
			.num_parents = ARRAY_SIZE(gcc_cxo),		      \
		},							      \
	}

#define DEFINE_CLK_RPM_FIXED(_platform, _name, _active, r_id, r)	      \
	static struct clk_rpm _platform##_##_name = {			      \
		.rpm_clk_id = (r_id),					      \
		.rate = (r),						      \
		.hw.init = &(struct clk_init_data){			      \
			.ops = &clk_rpm_fixed_ops,			      \
			.name = #_name,					      \
			.parent_data = gcc_pxo,				      \
			.num_parents = ARRAY_SIZE(gcc_pxo),		      \
		},							      \
	}

#define to_clk_rpm(_hw) container_of(_hw, struct clk_rpm, hw)

struct rpm_cc;

struct clk_rpm {
	const int rpm_clk_id;
	const int xo_offset;
	const bool active_only;
	unsigned long rate;
	bool enabled;
	bool branch;
	struct clk_rpm *peer;
	struct clk_hw hw;
	struct qcom_rpm *rpm;
	struct rpm_cc *rpm_cc;
};

enum v500_rpm_d0_vote {
	V500_RPM_D0_UNOBSERVED,
	V500_RPM_D0_OFF,
	V500_RPM_D0_ON,
	V500_RPM_D0_UNCERTAIN,
};

struct v500_xo_branch {
	struct clk_hw hw;
	struct qcom_rpm *rpm;
	unsigned int id;
};

struct rpm_cc {
	struct qcom_rpm *rpm;
	struct clk_rpm **clks;
	size_t num_clks;
	u32 xo_buffer_value;
	struct mutex xo_lock;
	struct clk *v500_pxo;
	struct clk *v500_cxo;
	enum v500_rpm_d0_vote v500_d0_vote;
	u64 v500_d0_generation;
	struct v500_xo_branch v500_xos[4];
	struct clk *v500_d0_cxo;
	bool v500_d0_holds_cxo;
};

struct rpm_clk_desc {
	struct clk_rpm **clks;
	size_t num_clks;
};

static DEFINE_MUTEX(rpm_clk_lock);
#include "v500-fabric.h"

static int clk_rpm_handoff(struct clk_rpm *r)
{
	int ret;
	u32 value = INT_MAX;
	int link = vf_link(r);

	if (link >= 0)
		return vf_handoff(r, link);

	/*
	 * The vendor tree simply reads the status for this
	 * RPM clock.
	 */
	if (r->rpm_clk_id == QCOM_RPM_PLL_4 ||
	    r->rpm_clk_id == QCOM_RPM_CXO_CLK ||
	    r->rpm_clk_id == QCOM_RPM_PXO_CLK ||
		r->rpm_clk_id == QCOM_RPM_CXO_BUFFERS)
		return 0;

	ret = qcom_rpm_write(r->rpm, QCOM_RPM_ACTIVE_STATE,
			     r->rpm_clk_id, &value, 1);
	if (ret)
		return ret;
	ret = qcom_rpm_write(r->rpm, QCOM_RPM_SLEEP_STATE,
			     r->rpm_clk_id, &value, 1);
	if (ret)
		return ret;

	return 0;
}

static int clk_rpm_set_rate_active(struct clk_rpm *r, unsigned long rate)
{
	u32 value = DIV_ROUND_UP(rate, 1000); /* to kHz */
	int link = vf_link(r);

	if (link >= 0)
		return vf_ccf(QCOM_RPM_ACTIVE_STATE, link, value);

	return qcom_rpm_write(r->rpm, QCOM_RPM_ACTIVE_STATE,
			      r->rpm_clk_id, &value, 1);
}

static int clk_rpm_set_rate_sleep(struct clk_rpm *r, unsigned long rate)
{
	u32 value = DIV_ROUND_UP(rate, 1000); /* to kHz */
	int link = vf_link(r);

	if (link >= 0)
		return vf_ccf(QCOM_RPM_SLEEP_STATE, link, value);

	return qcom_rpm_write(r->rpm, QCOM_RPM_SLEEP_STATE,
			      r->rpm_clk_id, &value, 1);
}

static void to_active_sleep(struct clk_rpm *r, unsigned long rate,
			    unsigned long *active, unsigned long *sleep)
{
	*active = rate;

	/*
	 * Active-only clocks don't care what the rate is during sleep. So,
	 * they vote for zero.
	 */
	if (r->active_only)
		*sleep = 0;
	else
		*sleep = *active;
}

static int clk_rpm_prepare(struct clk_hw *hw)
{
	struct clk_rpm *r = to_clk_rpm(hw);
	struct clk_rpm *peer = r->peer;
	unsigned long this_rate = 0, this_sleep_rate = 0;
	unsigned long peer_rate = 0, peer_sleep_rate = 0;
	unsigned long active_rate, sleep_rate;
	int ret = 0;

	mutex_lock(&rpm_clk_lock);

	/* Don't send requests to the RPM if the rate has not been set. */
	if (!r->rate)
		goto out;

	to_active_sleep(r, r->rate, &this_rate, &this_sleep_rate);

	/* Take peer clock's rate into account only if it's enabled. */
	if (peer->enabled)
		to_active_sleep(peer, peer->rate,
				&peer_rate, &peer_sleep_rate);

	active_rate = max(this_rate, peer_rate);

	if (r->branch)
		active_rate = !!active_rate;

	ret = clk_rpm_set_rate_active(r, active_rate);
	if (ret)
		goto out;

	sleep_rate = max(this_sleep_rate, peer_sleep_rate);
	if (r->branch)
		sleep_rate = !!sleep_rate;

	ret = clk_rpm_set_rate_sleep(r, sleep_rate);
	if (ret)
		/* Undo the active set vote and restore it */
		ret = clk_rpm_set_rate_active(r, peer_rate);

out:
	if (!ret)
		r->enabled = true;

	mutex_unlock(&rpm_clk_lock);

	return ret;
}

static void clk_rpm_unprepare(struct clk_hw *hw)
{
	struct clk_rpm *r = to_clk_rpm(hw);
	struct clk_rpm *peer = r->peer;
	unsigned long peer_rate = 0, peer_sleep_rate = 0;
	unsigned long active_rate, sleep_rate;
	int ret;

	mutex_lock(&rpm_clk_lock);

	if (!r->rate)
		goto out;

	/* Take peer clock's rate into account only if it's enabled. */
	if (peer->enabled)
		to_active_sleep(peer, peer->rate, &peer_rate,
				&peer_sleep_rate);

	active_rate = r->branch ? !!peer_rate : peer_rate;
	ret = clk_rpm_set_rate_active(r, active_rate);
	if (ret)
		goto out;

	sleep_rate = r->branch ? !!peer_sleep_rate : peer_sleep_rate;
	ret = clk_rpm_set_rate_sleep(r, sleep_rate);
	if (ret)
		goto out;

	r->enabled = false;

out:
	mutex_unlock(&rpm_clk_lock);
}

/* Called under xo_lock after the existing ACTIVE buffer transaction. */
static void clk_rpm_v500_observe_d0(struct clk_rpm *r, int ret, u32 value)
{
	struct rpm_cc *rcc = r->rpm_cc;

	if (!rcc->v500_pxo || r->rpm_clk_id != QCOM_RPM_CXO_BUFFERS || r->xo_offset)
		return;

	rcc->v500_d0_generation++;
	if (ret)
		rcc->v500_d0_vote = V500_RPM_D0_UNCERTAIN;
	else if (value & QCOM_RPM_XO_MODE_ON)
		rcc->v500_d0_vote = V500_RPM_D0_ON;
	else
		rcc->v500_d0_vote = V500_RPM_D0_OFF;
}

static int clk_rpm_xo_prepare(struct clk_hw *hw)
{
	struct clk_rpm *r = to_clk_rpm(hw);
	struct rpm_cc *rcc = r->rpm_cc;
	int ret, clk_id = r->rpm_clk_id;
	u32 value;

	mutex_lock(&rcc->xo_lock);

	/* On this board the APQ8064 D0 buffer also needs the normal CXO.
	 * Keep the reference after an ambiguous transport failure until a
	 * later OFF is acknowledged or the provider is removed.
	 */
	if (!r->xo_offset && rcc->v500_d0_cxo && !rcc->v500_d0_holds_cxo) {
		ret = clk_prepare_enable(rcc->v500_d0_cxo);
		if (ret) {
			mutex_unlock(&rcc->xo_lock);
			return ret;
		}
		rcc->v500_d0_holds_cxo = true;
	}

	value = rcc->xo_buffer_value | (QCOM_RPM_XO_MODE_ON << r->xo_offset);
	ret = qcom_rpm_write(r->rpm, QCOM_RPM_ACTIVE_STATE, clk_id, &value, 1);
	clk_rpm_v500_observe_d0(r, ret, value);
	if (!ret) {
		r->enabled = true;
		rcc->xo_buffer_value = value;
	}

	mutex_unlock(&rcc->xo_lock);

	return ret;
}

static void clk_rpm_xo_unprepare(struct clk_hw *hw)
{
	struct clk_rpm *r = to_clk_rpm(hw);
	struct rpm_cc *rcc = r->rpm_cc;
	int ret, clk_id = r->rpm_clk_id;
	u32 value;

	mutex_lock(&rcc->xo_lock);

	value = rcc->xo_buffer_value & ~(QCOM_RPM_XO_MODE_ON << r->xo_offset);
	ret = qcom_rpm_write(r->rpm, QCOM_RPM_ACTIVE_STATE, clk_id, &value, 1);
	clk_rpm_v500_observe_d0(r, ret, value);
	if (!ret) {
		r->enabled = false;
		rcc->xo_buffer_value = value;
		if (!r->xo_offset && rcc->v500_d0_holds_cxo) {
			clk_disable_unprepare(rcc->v500_d0_cxo);
			rcc->v500_d0_holds_cxo = false;
		}
	}

	mutex_unlock(&rcc->xo_lock);
}

static int clk_rpm_fixed_prepare(struct clk_hw *hw)
{
	struct clk_rpm *r = to_clk_rpm(hw);
	u32 value = 1;
	int ret;

	ret = qcom_rpm_write(r->rpm, QCOM_RPM_ACTIVE_STATE,
			     r->rpm_clk_id, &value, 1);
	if (!ret)
		r->enabled = true;

	return ret;
}

static void clk_rpm_fixed_unprepare(struct clk_hw *hw)
{
	struct clk_rpm *r = to_clk_rpm(hw);
	u32 value = 0;
	int ret;

	ret = qcom_rpm_write(r->rpm, QCOM_RPM_ACTIVE_STATE,
			     r->rpm_clk_id, &value, 1);
	if (!ret)
		r->enabled = false;
}

static int clk_rpm_set_rate(struct clk_hw *hw,
			    unsigned long rate, unsigned long parent_rate)
{
	struct clk_rpm *r = to_clk_rpm(hw);
	struct clk_rpm *peer = r->peer;
	unsigned long active_rate, sleep_rate;
	unsigned long this_rate = 0, this_sleep_rate = 0;
	unsigned long peer_rate = 0, peer_sleep_rate = 0;
	int ret = 0;

	mutex_lock(&rpm_clk_lock);

	if (!r->enabled) {
		r->rate = rate;
		goto out;
	}

	to_active_sleep(r, rate, &this_rate, &this_sleep_rate);

	/* Take peer clock's rate into account only if it's enabled. */
	if (peer->enabled)
		to_active_sleep(peer, peer->rate,
				&peer_rate, &peer_sleep_rate);

	active_rate = max(this_rate, peer_rate);
	ret = clk_rpm_set_rate_active(r, active_rate);
	if (ret)
		goto out;

	sleep_rate = max(this_sleep_rate, peer_sleep_rate);
	ret = clk_rpm_set_rate_sleep(r, sleep_rate);
	if (ret)
		goto out;

	r->rate = rate;

out:
	mutex_unlock(&rpm_clk_lock);

	return ret;
}

static long clk_rpm_round_rate(struct clk_hw *hw, unsigned long rate,
			       unsigned long *parent_rate)
{
	/*
	 * RPM handles rate rounding and we don't have a way to
	 * know what the rate will be, so just return whatever
	 * rate is requested.
	 */
	return rate;
}

static unsigned long clk_rpm_recalc_rate(struct clk_hw *hw,
					 unsigned long parent_rate)
{
	struct clk_rpm *r = to_clk_rpm(hw);

	/*
	 * RPM handles rate rounding and we don't have a way to
	 * know what the rate will be, so just return whatever
	 * rate was set.
	 */
	return r->rate;
}

static const struct clk_ops clk_rpm_xo_ops = {
	.prepare	= clk_rpm_xo_prepare,
	.unprepare	= clk_rpm_xo_unprepare,
};

static const struct clk_ops clk_rpm_fixed_ops = {
	.prepare	= clk_rpm_fixed_prepare,
	.unprepare	= clk_rpm_fixed_unprepare,
	.round_rate	= clk_rpm_round_rate,
	.recalc_rate	= clk_rpm_recalc_rate,
};

static const struct clk_ops clk_rpm_ops = {
	.prepare	= clk_rpm_prepare,
	.unprepare	= clk_rpm_unprepare,
	.set_rate	= clk_rpm_set_rate,
	.round_rate	= clk_rpm_round_rate,
	.recalc_rate	= clk_rpm_recalc_rate,
};

/* MSM8660/APQ8060 */
DEFINE_CLK_RPM(msm8660, afab_clk, afab_a_clk, QCOM_RPM_APPS_FABRIC_CLK);
DEFINE_CLK_RPM(msm8660, sfab_clk, sfab_a_clk, QCOM_RPM_SYS_FABRIC_CLK);
DEFINE_CLK_RPM(msm8660, mmfab_clk, mmfab_a_clk, QCOM_RPM_MM_FABRIC_CLK);
DEFINE_CLK_RPM(msm8660, daytona_clk, daytona_a_clk, QCOM_RPM_DAYTONA_FABRIC_CLK);
DEFINE_CLK_RPM(msm8660, sfpb_clk, sfpb_a_clk, QCOM_RPM_SFPB_CLK);
DEFINE_CLK_RPM(msm8660, cfpb_clk, cfpb_a_clk, QCOM_RPM_CFPB_CLK);
DEFINE_CLK_RPM(msm8660, mmfpb_clk, mmfpb_a_clk, QCOM_RPM_MMFPB_CLK);
DEFINE_CLK_RPM(msm8660, smi_clk, smi_a_clk, QCOM_RPM_SMI_CLK);
DEFINE_CLK_RPM(msm8660, ebi1_clk, ebi1_a_clk, QCOM_RPM_EBI1_CLK);
DEFINE_CLK_RPM_FIXED(msm8660, pll4_clk, pll4_a_clk, QCOM_RPM_PLL_4, 540672000);

static struct clk_rpm *msm8660_clks[] = {
	[RPM_APPS_FABRIC_CLK] = &msm8660_afab_clk,
	[RPM_APPS_FABRIC_A_CLK] = &msm8660_afab_a_clk,
	[RPM_SYS_FABRIC_CLK] = &msm8660_sfab_clk,
	[RPM_SYS_FABRIC_A_CLK] = &msm8660_sfab_a_clk,
	[RPM_MM_FABRIC_CLK] = &msm8660_mmfab_clk,
	[RPM_MM_FABRIC_A_CLK] = &msm8660_mmfab_a_clk,
	[RPM_DAYTONA_FABRIC_CLK] = &msm8660_daytona_clk,
	[RPM_DAYTONA_FABRIC_A_CLK] = &msm8660_daytona_a_clk,
	[RPM_SFPB_CLK] = &msm8660_sfpb_clk,
	[RPM_SFPB_A_CLK] = &msm8660_sfpb_a_clk,
	[RPM_CFPB_CLK] = &msm8660_cfpb_clk,
	[RPM_CFPB_A_CLK] = &msm8660_cfpb_a_clk,
	[RPM_MMFPB_CLK] = &msm8660_mmfpb_clk,
	[RPM_MMFPB_A_CLK] = &msm8660_mmfpb_a_clk,
	[RPM_SMI_CLK] = &msm8660_smi_clk,
	[RPM_SMI_A_CLK] = &msm8660_smi_a_clk,
	[RPM_EBI1_CLK] = &msm8660_ebi1_clk,
	[RPM_EBI1_A_CLK] = &msm8660_ebi1_a_clk,
	[RPM_PLL4_CLK] = &msm8660_pll4_clk,
};

static const struct rpm_clk_desc rpm_clk_msm8660 = {
	.clks = msm8660_clks,
	.num_clks = ARRAY_SIZE(msm8660_clks),
};

/* apq8064 */
DEFINE_CLK_RPM(apq8064, afab_clk, afab_a_clk, QCOM_RPM_APPS_FABRIC_CLK);
DEFINE_CLK_RPM(apq8064, cfpb_clk, cfpb_a_clk, QCOM_RPM_CFPB_CLK);
DEFINE_CLK_RPM(apq8064, daytona_clk, daytona_a_clk, QCOM_RPM_DAYTONA_FABRIC_CLK);
DEFINE_CLK_RPM(apq8064, ebi1_clk, ebi1_a_clk, QCOM_RPM_EBI1_CLK);
DEFINE_CLK_RPM(apq8064, mmfab_clk, mmfab_a_clk, QCOM_RPM_MM_FABRIC_CLK);
DEFINE_CLK_RPM(apq8064, mmfpb_clk, mmfpb_a_clk, QCOM_RPM_MMFPB_CLK);
DEFINE_CLK_RPM(apq8064, sfab_clk, sfab_a_clk, QCOM_RPM_SYS_FABRIC_CLK);
DEFINE_CLK_RPM(apq8064, sfpb_clk, sfpb_a_clk, QCOM_RPM_SFPB_CLK);
DEFINE_CLK_RPM(apq8064, qdss_clk, qdss_a_clk, QCOM_RPM_QDSS_CLK);

static bool v500_standby_ebi_l2 = true;
module_param_named(v500_standby_ebi_l2, v500_standby_ebi_l2, bool, 0644);
MODULE_PARM_DESC(v500_standby_ebi_l2,
		 "Enable V500 Android s2idle CPU, EBI1 and L2 clock reductions");

bool clk_rpm_v500_standby_ebi_l2_enabled(void)
{
	return READ_ONCE(v500_standby_ebi_l2);
}
EXPORT_SYMBOL_GPL(clk_rpm_v500_standby_ebi_l2_enabled);

int clk_rpm_v500_ebi1_confirm(unsigned long expected)
{
	struct clk_rpm *r = &apq8064_ebi1_a_clk;
	unsigned long peer_rate, active_rate;
	int ret = -ENODEV;

	if (!of_machine_is_compatible("lg,v500"))
		return ret;

	mutex_lock(&rpm_clk_lock);
	if (r->rpm && r->enabled) {
		if (r->rate != expected) {
			ret = -ERANGE;
		} else {
			peer_rate = r->peer->enabled ? r->peer->rate : 0;
			active_rate = max(r->rate, peer_rate);
			ret = clk_rpm_set_rate_active(r, active_rate);
		}
	}
	mutex_unlock(&rpm_clk_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(clk_rpm_v500_ebi1_confirm);

DEFINE_CLK_RPM_XO_BUFFER(apq8064, xo_d0_clk, xo_d0_a_clk, 0);
DEFINE_CLK_RPM_XO_BUFFER(apq8064, xo_d1_clk, xo_d1_a_clk, 8);
DEFINE_CLK_RPM_XO_BUFFER(apq8064, xo_a0_clk, xo_a0_a_clk, 16);
DEFINE_CLK_RPM_XO_BUFFER(apq8064, xo_a1_clk, xo_a1_a_clk, 24);
DEFINE_CLK_RPM_XO_BUFFER(apq8064, xo_a2_clk, xo_a2_a_clk, 28);

static struct clk_rpm apq8064_cxo_a_clk = {
	.rpm_clk_id = QCOM_RPM_CXO_CLK,
	.rate = 19200000,
	.hw.init = &(struct clk_init_data) {
		.ops = &clk_rpm_fixed_ops,
		.name = "cxo_a_clk",
		.parent_data = gcc_cxo,
		.num_parents = ARRAY_SIZE(gcc_cxo),
	},
};

DEFINE_CLK_RPM_FIXED(apq8064, pxo_a_clk, pxo_clk, QCOM_RPM_PXO_CLK, 27000000);

static struct clk_rpm *apq8064_clks[] = {
	[RPM_CXO_A_CLK] = &apq8064_cxo_a_clk,
	[RPM_PXO_A_CLK] = &apq8064_pxo_a_clk,
	[RPM_APPS_FABRIC_CLK] = &apq8064_afab_clk,
	[RPM_APPS_FABRIC_A_CLK] = &apq8064_afab_a_clk,
	[RPM_CFPB_CLK] = &apq8064_cfpb_clk,
	[RPM_CFPB_A_CLK] = &apq8064_cfpb_a_clk,
	[RPM_DAYTONA_FABRIC_CLK] = &apq8064_daytona_clk,
	[RPM_DAYTONA_FABRIC_A_CLK] = &apq8064_daytona_a_clk,
	[RPM_EBI1_CLK] = &apq8064_ebi1_clk,
	[RPM_EBI1_A_CLK] = &apq8064_ebi1_a_clk,
	[RPM_MM_FABRIC_CLK] = &apq8064_mmfab_clk,
	[RPM_MM_FABRIC_A_CLK] = &apq8064_mmfab_a_clk,
	[RPM_MMFPB_CLK] = &apq8064_mmfpb_clk,
	[RPM_MMFPB_A_CLK] = &apq8064_mmfpb_a_clk,
	[RPM_SYS_FABRIC_CLK] = &apq8064_sfab_clk,
	[RPM_SYS_FABRIC_A_CLK] = &apq8064_sfab_a_clk,
	[RPM_SFPB_CLK] = &apq8064_sfpb_clk,
	[RPM_SFPB_A_CLK] = &apq8064_sfpb_a_clk,
	[RPM_QDSS_CLK] = &apq8064_qdss_clk,
	[RPM_QDSS_A_CLK] = &apq8064_qdss_a_clk,
	[RPM_XO_D0] = &apq8064_xo_d0_clk,
	[RPM_XO_D1] = &apq8064_xo_d1_clk,
	[RPM_XO_A0] = &apq8064_xo_a0_clk,
	[RPM_XO_A1] = &apq8064_xo_a1_clk,
	[RPM_XO_A2] = &apq8064_xo_a2_clk,
};

static const struct rpm_clk_desc rpm_clk_apq8064 = {
	.clks = apq8064_clks,
	.num_clks = ARRAY_SIZE(apq8064_clks),
};

/* ipq806x */
DEFINE_CLK_RPM(ipq806x, afab_clk, afab_a_clk, QCOM_RPM_APPS_FABRIC_CLK);
DEFINE_CLK_RPM(ipq806x, cfpb_clk, cfpb_a_clk, QCOM_RPM_CFPB_CLK);
DEFINE_CLK_RPM(ipq806x, daytona_clk, daytona_a_clk, QCOM_RPM_DAYTONA_FABRIC_CLK);
DEFINE_CLK_RPM(ipq806x, ebi1_clk, ebi1_a_clk, QCOM_RPM_EBI1_CLK);
DEFINE_CLK_RPM(ipq806x, sfab_clk, sfab_a_clk, QCOM_RPM_SYS_FABRIC_CLK);
DEFINE_CLK_RPM(ipq806x, sfpb_clk, sfpb_a_clk, QCOM_RPM_SFPB_CLK);
DEFINE_CLK_RPM(ipq806x, nss_fabric_0_clk, nss_fabric_0_a_clk, QCOM_RPM_NSS_FABRIC_0_CLK);
DEFINE_CLK_RPM(ipq806x, nss_fabric_1_clk, nss_fabric_1_a_clk, QCOM_RPM_NSS_FABRIC_1_CLK);

static struct clk_rpm *ipq806x_clks[] = {
	[RPM_APPS_FABRIC_CLK] = &ipq806x_afab_clk,
	[RPM_APPS_FABRIC_A_CLK] = &ipq806x_afab_a_clk,
	[RPM_CFPB_CLK] = &ipq806x_cfpb_clk,
	[RPM_CFPB_A_CLK] = &ipq806x_cfpb_a_clk,
	[RPM_DAYTONA_FABRIC_CLK] = &ipq806x_daytona_clk,
	[RPM_DAYTONA_FABRIC_A_CLK] = &ipq806x_daytona_a_clk,
	[RPM_EBI1_CLK] = &ipq806x_ebi1_clk,
	[RPM_EBI1_A_CLK] = &ipq806x_ebi1_a_clk,
	[RPM_SYS_FABRIC_CLK] = &ipq806x_sfab_clk,
	[RPM_SYS_FABRIC_A_CLK] = &ipq806x_sfab_a_clk,
	[RPM_SFPB_CLK] = &ipq806x_sfpb_clk,
	[RPM_SFPB_A_CLK] = &ipq806x_sfpb_a_clk,
	[RPM_NSS_FABRIC_0_CLK] = &ipq806x_nss_fabric_0_clk,
	[RPM_NSS_FABRIC_0_A_CLK] = &ipq806x_nss_fabric_0_a_clk,
	[RPM_NSS_FABRIC_1_CLK] = &ipq806x_nss_fabric_1_clk,
	[RPM_NSS_FABRIC_1_A_CLK] = &ipq806x_nss_fabric_1_a_clk,
};

static const struct rpm_clk_desc rpm_clk_ipq806x = {
	.clks = ipq806x_clks,
	.num_clks = ARRAY_SIZE(ipq806x_clks),
};

static const struct of_device_id rpm_clk_match_table[] = {
	{ .compatible = "qcom,rpmcc-msm8660", .data = &rpm_clk_msm8660 },
	{ .compatible = "qcom,rpmcc-apq8060", .data = &rpm_clk_msm8660 },
	{ .compatible = "qcom,rpmcc-apq8064", .data = &rpm_clk_apq8064 },
	{ .compatible = "qcom,rpmcc-ipq806x", .data = &rpm_clk_ipq806x },
	{ }
};
MODULE_DEVICE_TABLE(of, rpm_clk_match_table);

static struct clk_hw *qcom_rpm_clk_hw_get(struct of_phandle_args *clkspec,
					  void *data)
{
	struct rpm_cc *rcc = data;
	unsigned int idx = clkspec->args[0];

	if (idx < ARRAY_SIZE(rcc->v500_xos) && rcc->v500_d0_cxo)
		return &rcc->v500_xos[idx].hw;
	if (idx >= rcc->num_clks) {
		pr_err("%s: invalid index %u\n", __func__, idx);
		return ERR_PTR(-EINVAL);
	}

	return rcc->clks[idx] ? &rcc->clks[idx]->hw : ERR_PTR(-ENOENT);
}

static struct clk *clk_rpm_v500_get_root(struct device *dev, const char *name, u32 hz)
{
	struct of_phandle_args parent;
	u32 rate;
	int idx, ret;

	idx = of_property_match_string(dev->of_node, "clock-names", name);
	if (idx < 0)
		return ERR_PTR(idx);

	ret = of_parse_phandle_with_args(dev->of_node, "clocks", "#clock-cells",
					 idx, &parent);
	if (ret)
		return ERR_PTR(ret);

	ret = of_property_read_u32(parent.np, "clock-frequency", &rate);
	if (!ret && (rate != hz || parent.args_count ||
		     !of_device_is_compatible(parent.np, "fixed-clock")))
		ret = -EINVAL;
	of_node_put(parent.np);
	if (ret)
		return ERR_PTR(ret);

	return devm_clk_get(dev, name);
}

static void clk_rpm_v500_setup_xo(struct platform_device *pdev, struct rpm_cc *rcc)
{
	struct device *dev = &pdev->dev;
	struct clk *pxo, *cxo;

	if (!IS_ENABLED(CONFIG_PM_SLEEP) || !of_machine_is_compatible("lg,v500") ||
	    !of_device_is_compatible(dev->of_node, "qcom,rpmcc-apq8064") ||
	    (!of_property_read_bool(dev->of_node, "lge,v500-rpm-xo-owner-audit") &&
	     !of_property_read_bool(dev->of_node, "lge,v500-stock-xo-consumers")))
		return;

	pxo = clk_rpm_v500_get_root(dev, "pxo", 27000000);
	cxo = clk_rpm_v500_get_root(dev, "cxo", 19200000);
	if (IS_ERR(pxo) || IS_ERR(cxo)) {
		dev_info(dev, "V500 RPM XO owner audit unavailable\n");
		return;
	}

	rcc->v500_pxo = pxo;
	rcc->v500_cxo = cxo;
}

static int v500_xo_prepare(struct clk_hw *hw)
{
	struct v500_xo_branch *xo = container_of(hw, struct v500_xo_branch, hw);

	return qcom_rpm_v500_xo_branch(xo->rpm, xo->id, true);
}

static void v500_xo_unprepare(struct clk_hw *hw)
{
	struct v500_xo_branch *xo = container_of(hw, struct v500_xo_branch, hw);

	WARN_ON_ONCE(qcom_rpm_v500_xo_branch(xo->rpm, xo->id, false));
}

static const struct clk_ops v500_xo_ops = {
	.prepare = v500_xo_prepare,
	.unprepare = v500_xo_unprepare,
};

static void v500_xo_disable(void *data)
{
	clk_disable_unprepare(data);
}

static void v500_d0_release(void *data)
{
	struct rpm_cc *rcc = data;

	if (rcc->v500_d0_holds_cxo)
		clk_disable_unprepare(rcc->v500_d0_cxo);
}

static int clk_rpm_v500_register_xos(struct device *dev, struct rpm_cc *rcc,
				     struct qcom_rpm *rpm)
{
	static const char * const names[] = {
		[RPM_PXO_CLK] = "v500_pxo", [RPM_PXO_A_CLK] = "v500_pxo_active",
		[RPM_CXO_CLK] = "v500_cxo", [RPM_CXO_A_CLK] = "v500_cxo_active",
	};
	struct clk *apps;
	int i, ret;

	if (!of_property_read_bool(dev->of_node, "lge,v500-stock-xo-consumers"))
		return 0;
	if (!rcc->v500_pxo || !rcc->v500_cxo)
		return -ENODEV;
	for (i = 0; i < ARRAY_SIZE(names); i++) {
		struct v500_xo_branch *xo = &rcc->v500_xos[i];
		const struct clk_hw *root = __clk_get_hw(i <= RPM_PXO_A_CLK ?
							rcc->v500_pxo : rcc->v500_cxo);
		struct clk_init_data init = {
			.name = names[i], .ops = &v500_xo_ops,
			.parent_hws = &root, .num_parents = 1,
		};

		xo->id = i;
		xo->rpm = rpm;
		xo->hw.init = &init;
		ret = devm_clk_hw_register(dev, &xo->hw);
		if (ret)
			return ret;
	}
	rcc->v500_d0_cxo = devm_clk_hw_get_clk(dev, &rcc->v500_xos[RPM_CXO_CLK].hw, "v500-d0");
	if (IS_ERR(rcc->v500_d0_cxo))
		return PTR_ERR(rcc->v500_d0_cxo);
	ret = devm_add_action_or_reset(dev, v500_d0_release, rcc);
	if (ret)
		return ret;
	/* APPS is always an ACTIVE PXO consumer, including before suspend. */
	apps = devm_clk_hw_get_clk(dev, &rcc->v500_xos[RPM_PXO_A_CLK].hw, "v500-apps");
	if (IS_ERR(apps))
		return PTR_ERR(apps);
	ret = clk_prepare_enable(apps);
	if (ret)
		return ret;
	return devm_add_action_or_reset(dev, v500_xo_disable, apps);
}

static int clk_rpm_v500_log_xo(struct device *dev, const char *phase)
{
	struct rpm_cc *rcc = dev_get_drvdata(dev);
	enum v500_rpm_d0_vote vote;
	u64 generation;

	if (!rcc || !rcc->v500_pxo || pm_suspend_target_state != PM_SUSPEND_MEM ||
	    !of_property_read_bool(dev->of_node, "lge,v500-rpm-xo-owner-audit"))
		return 0;

	mutex_lock(&rcc->xo_lock);
	vote = rcc->v500_d0_vote;
	generation = rcc->v500_d0_generation;
	mutex_unlock(&rcc->xo_lock);

	dev_info(dev, "V500 RPM XO owners: phase=%s pxo_ccf_prepared=%d cxo_ccf_prepared=%d pxo_sleep=unclassified d0_generation=%llu\n",
		 phase, clk_hw_is_prepared(__clk_get_hw(rcc->v500_pxo)),
		 clk_hw_is_prepared(__clk_get_hw(rcc->v500_cxo)), generation);

	/* On APQ8064 a legacy D0 user also holds the normal CXO branch. */
	switch (vote) {
	case V500_RPM_D0_ON:
		dev_info(dev, "V500 RPM XO D0: active=1 cxo_active_min=1 cxo_sleep_min=1\n");
		break;
	case V500_RPM_D0_OFF:
		dev_info(dev, "V500 RPM XO D0: active=0 cxo_d0_contribution=0 cxo_sleep=unclassified\n");
		break;
	case V500_RPM_D0_UNCERTAIN:
	case V500_RPM_D0_UNOBSERVED:
		dev_info(dev, "V500 RPM XO D0: state=%s cxo_sleep=unclassified\n",
			 vote == V500_RPM_D0_UNCERTAIN ? "uncertain" : "unobserved");
		break;
	}

	return 0;
}

static int clk_rpm_v500_xo_suspend_late(struct device *dev)
{
	struct rpm_cc *rcc = dev_get_drvdata(dev);

	if (rcc && rcc->v500_pxo && rcc->v500_cxo &&
	    pm_suspend_target_state == PM_SUSPEND_MEM &&
	    of_property_read_bool(dev->of_node, "lge,v500-rpm-pxo-sleep-audit")) {
		clk_v500_xo_sleep_audit(dev, rcc->v500_pxo);
		clk_v500_xo_sleep_audit(dev, rcc->v500_cxo);
	}

	return clk_rpm_v500_log_xo(dev, "suspend-late");
}

static int clk_rpm_v500_xo_resume_early(struct device *dev)
{
	return clk_rpm_v500_log_xo(dev, "resume-early");
}

static const struct dev_pm_ops clk_rpm_v500_xo_pm = {
	LATE_SYSTEM_SLEEP_PM_OPS(clk_rpm_v500_xo_suspend_late, clk_rpm_v500_xo_resume_early)
};

static struct rpm_cc *v500_cxo_owner;
static struct rpm_cc *v500_pxo_owner;

/* Only GCC and RPMCC are wired straight to the crystal in the AWIFI M7
 * tree. A new active direct consumer requires its own sleep contract.
 */
static bool v500_fixed_topology(struct device_node *cc, const char *osc)
{
	struct of_phandle_args physical, entry;
	struct device_node *np, *parent;
	bool allowed = true;
	int index, count, i, ret;

	if (IS_ENABLED(CONFIG_OF_DYNAMIC) || IS_ENABLED(CONFIG_REMOTEPROC))
		return false;
	index = of_property_match_string(cc, "clock-names", osc);
	if (index < 0 || of_parse_phandle_with_args(cc, "clocks", "#clock-cells", index, &physical))
		return false;
	for_each_of_allnodes(np) {
		if (!of_find_property(np, "clocks", NULL))
			continue;
		for (parent = np; parent; parent = parent->parent)
			if (!of_device_is_available(parent))
				break;
		if (parent)
			continue;
		count = of_count_phandle_with_args(np, "clocks", "#clock-cells");
		if (count < 0)
			allowed = false;
		for (i = 0; allowed && i < count; i++) {
			ret = of_parse_phandle_with_args(np, "clocks", "#clock-cells", i, &entry);
			if (ret == -ENOENT)
				continue; /* an empty clock-list slot */
			if (ret) {
				allowed = false;
				break;
			}
			if (entry.np == physical.np)
				allowed = !entry.args_count && i == of_property_match_string(np, "clock-names", osc) &&
					  (np == cc || (of_node_name_eq(np, "clock-controller") &&
					   of_device_is_compatible(np, "qcom,gcc-apq8064") &&
					   of_property_read_bool(np, "lge,v500-gp-cxo-audit")));
			of_node_put(entry.np);
		}
		if (!allowed) {
			of_node_put(np);
			break;
		}
	}
	of_node_put(physical.np);
	return allowed;
}

static void v500_cxo_owner_remove(void *unused)
{
	WRITE_ONCE(v500_cxo_owner, NULL);
	WRITE_ONCE(v500_pxo_owner, NULL);
}

const char *v500_rpmcc_hsfs_cxo_veto(struct qcom_rpm *rpm)
{
	struct rpm_cc *rcc = READ_ONCE(v500_cxo_owner);

	if (!rcc)
		return "rpmcc-topology";
	if (rcc->rpm != rpm)
		return "rpmcc-device";
	if (!irqs_disabled() || smp_processor_id() || num_online_cpus() != 1 ||
	    mutex_is_locked(&rcc->xo_lock))
		return "rpmcc-busy";
	if (rcc->v500_d0_vote != V500_RPM_D0_OFF || rcc->v500_d0_holds_cxo ||
	    rcc->xo_buffer_value)
		return "rpmcc-buffers";
	return clk_v500_fixed_root_idle(rcc->v500_cxo) ? NULL : "fixed-root-busy";
}
EXPORT_SYMBOL_GPL(v500_rpmcc_hsfs_cxo_veto);

#if IS_BUILTIN(CONFIG_QCOM_CLK_RPM)
const char *v500_rpmcc_hsfs_pxo_veto(struct qcom_rpm *rpm)
{
	struct rpm_cc *rcc = READ_ONCE(v500_pxo_owner);

	if (!rcc || rcc->rpm != rpm)
		return "rpmcc-pxo-topology";
	return clk_v500_fixed_pxo_veto(rcc->v500_pxo);
}
EXPORT_SYMBOL_GPL(v500_rpmcc_hsfs_pxo_veto);
#endif

static int rpm_clk_probe(struct platform_device *pdev)
{
	struct rpm_cc *rcc;
	int ret;
	size_t num_clks, i;
	struct qcom_rpm *rpm;
	struct clk_rpm **rpm_clks;
	const struct rpm_clk_desc *desc;

	rpm = dev_get_drvdata(pdev->dev.parent);
	if (!rpm) {
		dev_err(&pdev->dev, "Unable to retrieve handle to RPM\n");
		return -ENODEV;
	}

	desc = of_device_get_match_data(&pdev->dev);
	if (!desc)
		return -EINVAL;

	rpm_clks = desc->clks;
	num_clks = desc->num_clks;

	rcc = devm_kzalloc(&pdev->dev, sizeof(*rcc), GFP_KERNEL);
	if (!rcc)
		return -ENOMEM;

	rcc->rpm = rpm;
	rcc->clks = rpm_clks;
	rcc->num_clks = num_clks;
	mutex_init(&rcc->xo_lock);
	ret = vf_probe(&pdev->dev, rpm);
	if (ret)
		return dev_err_probe(&pdev->dev, ret, "V500 fabric handoff\n");
	if (vf.rpm == rpm) {
		ret = devm_device_add_groups(&pdev->dev, vf_groups);
		if (ret)
			return ret;
	}
	clk_rpm_v500_setup_xo(pdev, rcc);
	ret = clk_rpm_v500_register_xos(&pdev->dev, rcc, rpm);
	if (ret)
		return dev_err_probe(&pdev->dev, ret, "V500 PXO/CXO branches\n");

	for (i = 0; i < num_clks; i++) {
		if (!rpm_clks[i])
			continue;

		rpm_clks[i]->rpm = rpm;
		rpm_clks[i]->rpm_cc = rcc;

		ret = clk_rpm_handoff(rpm_clks[i]);
		if (ret)
			goto err;
	}

	for (i = 0; i < num_clks; i++) {
		if (!rpm_clks[i])
			continue;

		ret = devm_clk_hw_register(&pdev->dev, &rpm_clks[i]->hw);
		if (ret)
			goto err;
	}

	ret = of_clk_add_hw_provider(pdev->dev.of_node, qcom_rpm_clk_hw_get,
				     rcc);
	if (ret)
		goto err;

	if (rcc->v500_d0_cxo && of_property_read_bool(pdev->dev.of_node, "lge,v500-stock-cxo-sleep-owner") &&
	    v500_fixed_topology(pdev->dev.of_node, "cxo")) {
		WRITE_ONCE(v500_cxo_owner, rcc);
		if (!ret && of_property_read_bool(pdev->dev.of_node, "lge,v500-stock-pxo-sleep-owner") &&
		    v500_fixed_topology(pdev->dev.of_node, "pxo"))
			WRITE_ONCE(v500_pxo_owner, rcc);
		ret = devm_add_action_or_reset(&pdev->dev, v500_cxo_owner_remove, NULL);
		if (ret)
			return ret;
	}
	platform_set_drvdata(pdev, rcc);
	return 0;
err:
	dev_err(&pdev->dev, "Error registering RPM Clock driver (%d)\n", ret);
	return ret;
}

static int rpm_clk_remove(struct platform_device *pdev)
{
	of_clk_del_provider(pdev->dev.of_node);
	return 0;
}

static struct platform_driver rpm_clk_driver = {
	.driver = {
		.name = "qcom-clk-rpm",
		.of_match_table = rpm_clk_match_table,
		.pm = pm_sleep_ptr(&clk_rpm_v500_xo_pm),
	},
	.probe = rpm_clk_probe,
	.remove = rpm_clk_remove,
};

static int __init rpm_clk_init(void)
{
	return platform_driver_register(&rpm_clk_driver);
}
core_initcall(rpm_clk_init);

static void __exit rpm_clk_exit(void)
{
	platform_driver_unregister(&rpm_clk_driver);
}
module_exit(rpm_clk_exit);

MODULE_DESCRIPTION("Qualcomm RPM Clock Controller Driver");
MODULE_LICENSE("GPL v2");
MODULE_ALIAS("platform:qcom-clk-rpm");
