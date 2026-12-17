// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2014, The Linux Foundation. All rights reserved.
 */

#include <linux/kernel.h>
#include <linux/bitops.h>
#include <linux/err.h>
#include <linux/platform_device.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/clk-provider.h>
#include <linux/regmap.h>
#include <linux/cpu.h>
#include <linux/pm_runtime.h>
#include <linux/sizes.h>
#include <linux/suspend.h>
#include <linux/soc/qcom/v500-lcc.h>

#include <dt-bindings/clock/qcom,lcc-msm8960.h>

#include "common.h"
#include "clk-regmap.h"
#include "clk-pll.h"
#include "clk-rcg.h"
#include "clk-branch.h"
#include "v500-syscore-poll.h"
#include "clk-regmap-divider.h"
#include "clk-regmap-mux.h"

static struct clk_pll pll4 = {
	.l_reg = 0x4,
	.m_reg = 0x8,
	.n_reg = 0xc,
	.config_reg = 0x14,
	.mode_reg = 0x0,
	.status_reg = 0x18,
	.status_bit = 16,
	.clkr.hw.init = &(struct clk_init_data){
		.name = "pll4",
		.parent_data = (const struct clk_parent_data[]){
			{ .fw_name = "pxo", .name = "pxo_board" },
		},
		.num_parents = 1,
		.ops = &clk_pll_ops,
	},
};

enum {
	P_PXO,
	P_PLL4,
};

static const struct parent_map lcc_pxo_pll4_map[] = {
	{ P_PXO, 0 },
	{ P_PLL4, 2 }
};

static const struct clk_parent_data lcc_pxo_pll4[] = {
	{ .fw_name = "pxo", .name = "pxo_board" },
	{ .fw_name = "pll4_vote", .name = "pll4_vote" },
};

static struct freq_tbl clk_tbl_aif_osr_492[] = {
	{   512000, P_PLL4, 4, 1, 240 },
	{   768000, P_PLL4, 4, 1, 160 },
	{  1024000, P_PLL4, 4, 1, 120 },
	{  1536000, P_PLL4, 4, 1,  80 },
	{  2048000, P_PLL4, 4, 1,  60 },
	{  3072000, P_PLL4, 4, 1,  40 },
	{  4096000, P_PLL4, 4, 1,  30 },
	{  6144000, P_PLL4, 4, 1,  20 },
	{  8192000, P_PLL4, 4, 1,  15 },
	{ 12288000, P_PLL4, 4, 1,  10 },
	{ 24576000, P_PLL4, 4, 1,   5 },
	{ 27000000, P_PXO,  1, 0,   0 },
	{ }
};

static struct freq_tbl clk_tbl_aif_osr_393[] = {
	{   512000, P_PLL4, 4, 1, 192 },
	{   768000, P_PLL4, 4, 1, 128 },
	{  1024000, P_PLL4, 4, 1,  96 },
	{  1536000, P_PLL4, 4, 1,  64 },
	{  2048000, P_PLL4, 4, 1,  48 },
	{  3072000, P_PLL4, 4, 1,  32 },
	{  4096000, P_PLL4, 4, 1,  24 },
	{  6144000, P_PLL4, 4, 1,  16 },
	{  8192000, P_PLL4, 4, 1,  12 },
	{ 12288000, P_PLL4, 4, 1,   8 },
	{ 24576000, P_PLL4, 4, 1,   4 },
	{ 27000000, P_PXO,  1, 0,   0 },
	{ }
};

#define CLK_AIF_OSR_SRC(prefix, _ns, _md)			\
static struct clk_rcg prefix##_osr_src = {			\
	.ns_reg = _ns,						\
	.md_reg = _md,						\
	.mn = {							\
		.mnctr_en_bit = 8,				\
		.mnctr_reset_bit = 7,				\
		.mnctr_mode_shift = 5,				\
		.n_val_shift = 24,				\
		.m_val_shift = 8,				\
		.width = 8,					\
	},							\
	.p = {							\
		.pre_div_shift = 3,				\
		.pre_div_width = 2,				\
	},							\
	.s = {							\
		.src_sel_shift = 0,				\
		.parent_map = lcc_pxo_pll4_map,			\
	},							\
	.freq_tbl = clk_tbl_aif_osr_393,			\
	.clkr = {						\
		.enable_reg = _ns,				\
		.enable_mask = BIT(9),				\
		.hw.init = &(struct clk_init_data){		\
			.name = #prefix "_osr_src",		\
			.parent_data = lcc_pxo_pll4,		\
			.num_parents = ARRAY_SIZE(lcc_pxo_pll4), \
			.ops = &clk_rcg_ops,			\
			.flags = CLK_SET_RATE_GATE,		\
		},						\
	},							\
};								\

#define CLK_AIF_OSR_CLK(prefix, _ns, hr, en_bit)		\
static struct clk_branch prefix##_osr_clk = {			\
	.halt_reg = hr,						\
	.halt_bit = 1,						\
	.halt_check = BRANCH_HALT_ENABLE,			\
	.clkr = {						\
		.enable_reg = _ns,				\
		.enable_mask = BIT(en_bit),			\
		.hw.init = &(struct clk_init_data){		\
			.name = #prefix "_osr_clk",		\
			.parent_hws = (const struct clk_hw*[]){	\
				&prefix##_osr_src.clkr.hw,	\
			},					\
			.num_parents = 1,			\
			.ops = &clk_branch_ops,			\
			.flags = CLK_SET_RATE_PARENT,		\
		},						\
	},							\
};								\

#define CLK_AIF_OSR_DIV_CLK(prefix, _ns, _width)		\
static struct clk_regmap_div prefix##_div_clk = {		\
	.reg = _ns,						\
	.shift = 10,						\
	.width = _width,					\
	.clkr = {						\
		.hw.init = &(struct clk_init_data){		\
			.name = #prefix "_div_clk",		\
			.parent_hws = (const struct clk_hw*[]){	\
				&prefix##_osr_src.clkr.hw,	\
			},					\
			.num_parents = 1,			\
			.ops = &clk_regmap_div_ops,		\
		},						\
	},							\
};								\

#define CLK_AIF_OSR_BIT_DIV_CLK(prefix, _ns, hr, en_bit)	\
static struct clk_branch prefix##_bit_div_clk = {		\
	.halt_reg = hr,						\
	.halt_bit = 0,						\
	.halt_check = BRANCH_HALT_ENABLE,			\
	.clkr = {						\
		.enable_reg = _ns,				\
		.enable_mask = BIT(en_bit),			\
		.hw.init = &(struct clk_init_data){		\
			.name = #prefix "_bit_div_clk",		\
			.parent_hws = (const struct clk_hw*[]){	\
				&prefix##_div_clk.clkr.hw,	\
			},					\
			.num_parents = 1,			\
			.ops = &clk_branch_ops,			\
			.flags = CLK_SET_RATE_PARENT,		\
		},						\
	},							\
};								\

#define CLK_AIF_OSR_BIT_CLK(prefix, _ns, _shift)		\
static struct clk_regmap_mux prefix##_bit_clk = {		\
	.reg = _ns,						\
	.shift = _shift,					\
	.width = 1,						\
	.clkr = {						\
		.hw.init = &(struct clk_init_data){		\
			.name = #prefix "_bit_clk",		\
			.parent_data = (const struct clk_parent_data[]){ \
				{ .hw = &prefix##_bit_div_clk.clkr.hw, }, \
				{ .fw_name = #prefix "_codec_clk", \
				  .name = #prefix "_codec_clk", }, \
			},					\
			.num_parents = 2,			\
			.ops = &clk_regmap_mux_closest_ops,	\
			.flags = CLK_SET_RATE_PARENT,		\
		},						\
	},							\
};

CLK_AIF_OSR_SRC(mi2s, 0x48, 0x4c)
CLK_AIF_OSR_CLK(mi2s, 0x48, 0x50, 17)
CLK_AIF_OSR_DIV_CLK(mi2s, 0x48, 4)
CLK_AIF_OSR_BIT_DIV_CLK(mi2s, 0x48, 0x50, 15)
CLK_AIF_OSR_BIT_CLK(mi2s, 0x48, 14)

#define CLK_AIF_OSR_DIV(prefix, _ns, _md, hr)			\
	CLK_AIF_OSR_SRC(prefix, _ns, _md)			\
	CLK_AIF_OSR_CLK(prefix, _ns, hr, 21)			\
	CLK_AIF_OSR_DIV_CLK(prefix, _ns, 8)			\
	CLK_AIF_OSR_BIT_DIV_CLK(prefix, _ns, hr, 19)		\
	CLK_AIF_OSR_BIT_CLK(prefix, _ns, 18)

CLK_AIF_OSR_DIV(codec_i2s_mic, 0x60, 0x64, 0x68);
CLK_AIF_OSR_DIV(spare_i2s_mic, 0x78, 0x7c, 0x80);
CLK_AIF_OSR_DIV(codec_i2s_spkr, 0x6c, 0x70, 0x74);
CLK_AIF_OSR_DIV(spare_i2s_spkr, 0x84, 0x88, 0x8c);

static struct freq_tbl clk_tbl_pcm_492[] = {
	{   256000, P_PLL4, 4, 1, 480 },
	{   512000, P_PLL4, 4, 1, 240 },
	{   768000, P_PLL4, 4, 1, 160 },
	{  1024000, P_PLL4, 4, 1, 120 },
	{  1536000, P_PLL4, 4, 1,  80 },
	{  2048000, P_PLL4, 4, 1,  60 },
	{  3072000, P_PLL4, 4, 1,  40 },
	{  4096000, P_PLL4, 4, 1,  30 },
	{  6144000, P_PLL4, 4, 1,  20 },
	{  8192000, P_PLL4, 4, 1,  15 },
	{ 12288000, P_PLL4, 4, 1,  10 },
	{ 24576000, P_PLL4, 4, 1,   5 },
	{ 27000000, P_PXO,  1, 0,   0 },
	{ }
};

static struct freq_tbl clk_tbl_pcm_393[] = {
	{   256000, P_PLL4, 4, 1, 384 },
	{   512000, P_PLL4, 4, 1, 192 },
	{   768000, P_PLL4, 4, 1, 128 },
	{  1024000, P_PLL4, 4, 1,  96 },
	{  1536000, P_PLL4, 4, 1,  64 },
	{  2048000, P_PLL4, 4, 1,  48 },
	{  3072000, P_PLL4, 4, 1,  32 },
	{  4096000, P_PLL4, 4, 1,  24 },
	{  6144000, P_PLL4, 4, 1,  16 },
	{  8192000, P_PLL4, 4, 1,  12 },
	{ 12288000, P_PLL4, 4, 1,   8 },
	{ 24576000, P_PLL4, 4, 1,   4 },
	{ 27000000, P_PXO,  1, 0,   0 },
	{ }
};

static struct clk_rcg pcm_src = {
	.ns_reg = 0x54,
	.md_reg = 0x58,
	.mn = {
		.mnctr_en_bit = 8,
		.mnctr_reset_bit = 7,
		.mnctr_mode_shift = 5,
		.n_val_shift = 16,
		.m_val_shift = 16,
		.width = 16,
	},
	.p = {
		.pre_div_shift = 3,
		.pre_div_width = 2,
	},
	.s = {
		.src_sel_shift = 0,
		.parent_map = lcc_pxo_pll4_map,
	},
	.freq_tbl = clk_tbl_pcm_393,
	.clkr = {
		.enable_reg = 0x54,
		.enable_mask = BIT(9),
		.hw.init = &(struct clk_init_data){
			.name = "pcm_src",
			.parent_data = lcc_pxo_pll4,
			.num_parents = ARRAY_SIZE(lcc_pxo_pll4),
			.ops = &clk_rcg_ops,
			.flags = CLK_SET_RATE_GATE,
		},
	},
};

static struct clk_branch pcm_clk_out = {
	.halt_reg = 0x5c,
	.halt_bit = 0,
	.halt_check = BRANCH_HALT_ENABLE,
	.clkr = {
		.enable_reg = 0x54,
		.enable_mask = BIT(11),
		.hw.init = &(struct clk_init_data){
			.name = "pcm_clk_out",
			.parent_hws = (const struct clk_hw*[]){
				&pcm_src.clkr.hw
			},
			.num_parents = 1,
			.ops = &clk_branch_ops,
			.flags = CLK_SET_RATE_PARENT,
		},
	},
};

static struct clk_regmap_mux pcm_clk = {
	.reg = 0x54,
	.shift = 10,
	.width = 1,
	.clkr = {
		.hw.init = &(struct clk_init_data){
			.name = "pcm_clk",
			.parent_data = (const struct clk_parent_data[]){
				{ .hw = &pcm_clk_out.clkr.hw },
				{ .fw_name = "pcm_codec_clk", .name = "pcm_codec_clk" },
			},
			.num_parents = 2,
			.ops = &clk_regmap_mux_closest_ops,
			.flags = CLK_SET_RATE_PARENT,
		},
	},
};

static struct clk_rcg slimbus_src = {
	.ns_reg = 0xcc,
	.md_reg = 0xd0,
	.mn = {
		.mnctr_en_bit = 8,
		.mnctr_reset_bit = 7,
		.mnctr_mode_shift = 5,
		.n_val_shift = 24,
		.m_val_shift = 8,
		.width = 8,
	},
	.p = {
		.pre_div_shift = 3,
		.pre_div_width = 2,
	},
	.s = {
		.src_sel_shift = 0,
		.parent_map = lcc_pxo_pll4_map,
	},
	.freq_tbl = clk_tbl_aif_osr_393,
	.clkr = {
		.enable_reg = 0xcc,
		.enable_mask = BIT(9),
		.hw.init = &(struct clk_init_data){
			.name = "slimbus_src",
			.parent_data = lcc_pxo_pll4,
			.num_parents = ARRAY_SIZE(lcc_pxo_pll4),
			.ops = &clk_rcg_ops,
			.flags = CLK_SET_RATE_GATE,
		},
	},
};

static struct clk_branch audio_slimbus_clk = {
	.halt_reg = 0xd4,
	.halt_bit = 0,
	.halt_check = BRANCH_HALT_ENABLE,
	.clkr = {
		.enable_reg = 0xcc,
		.enable_mask = BIT(10),
		.hw.init = &(struct clk_init_data){
			.name = "audio_slimbus_clk",
			.parent_hws = (const struct clk_hw*[]){
				&slimbus_src.clkr.hw,
			},
			.num_parents = 1,
			.ops = &clk_branch_ops,
			.flags = CLK_SET_RATE_PARENT,
		},
	},
};

static struct clk_branch sps_slimbus_clk = {
	.halt_reg = 0xd4,
	.halt_bit = 1,
	.halt_check = BRANCH_HALT_ENABLE,
	.clkr = {
		.enable_reg = 0xcc,
		.enable_mask = BIT(12),
		.hw.init = &(struct clk_init_data){
			.name = "sps_slimbus_clk",
			.parent_hws = (const struct clk_hw*[]){
				&slimbus_src.clkr.hw,
			},
			.num_parents = 1,
			.ops = &clk_branch_ops,
			.flags = CLK_SET_RATE_PARENT,
		},
	},
};

static struct clk_regmap *lcc_msm8960_clks[] = {
	[PLL4] = &pll4.clkr,
	[MI2S_OSR_SRC] = &mi2s_osr_src.clkr,
	[MI2S_OSR_CLK] = &mi2s_osr_clk.clkr,
	[MI2S_DIV_CLK] = &mi2s_div_clk.clkr,
	[MI2S_BIT_DIV_CLK] = &mi2s_bit_div_clk.clkr,
	[MI2S_BIT_CLK] = &mi2s_bit_clk.clkr,
	[PCM_SRC] = &pcm_src.clkr,
	[PCM_CLK_OUT] = &pcm_clk_out.clkr,
	[PCM_CLK] = &pcm_clk.clkr,
	[SLIMBUS_SRC] = &slimbus_src.clkr,
	[AUDIO_SLIMBUS_CLK] = &audio_slimbus_clk.clkr,
	[SPS_SLIMBUS_CLK] = &sps_slimbus_clk.clkr,
	[CODEC_I2S_MIC_OSR_SRC] = &codec_i2s_mic_osr_src.clkr,
	[CODEC_I2S_MIC_OSR_CLK] = &codec_i2s_mic_osr_clk.clkr,
	[CODEC_I2S_MIC_DIV_CLK] = &codec_i2s_mic_div_clk.clkr,
	[CODEC_I2S_MIC_BIT_DIV_CLK] = &codec_i2s_mic_bit_div_clk.clkr,
	[CODEC_I2S_MIC_BIT_CLK] = &codec_i2s_mic_bit_clk.clkr,
	[SPARE_I2S_MIC_OSR_SRC] = &spare_i2s_mic_osr_src.clkr,
	[SPARE_I2S_MIC_OSR_CLK] = &spare_i2s_mic_osr_clk.clkr,
	[SPARE_I2S_MIC_DIV_CLK] = &spare_i2s_mic_div_clk.clkr,
	[SPARE_I2S_MIC_BIT_DIV_CLK] = &spare_i2s_mic_bit_div_clk.clkr,
	[SPARE_I2S_MIC_BIT_CLK] = &spare_i2s_mic_bit_clk.clkr,
	[CODEC_I2S_SPKR_OSR_SRC] = &codec_i2s_spkr_osr_src.clkr,
	[CODEC_I2S_SPKR_OSR_CLK] = &codec_i2s_spkr_osr_clk.clkr,
	[CODEC_I2S_SPKR_DIV_CLK] = &codec_i2s_spkr_div_clk.clkr,
	[CODEC_I2S_SPKR_BIT_DIV_CLK] = &codec_i2s_spkr_bit_div_clk.clkr,
	[CODEC_I2S_SPKR_BIT_CLK] = &codec_i2s_spkr_bit_clk.clkr,
	[SPARE_I2S_SPKR_OSR_SRC] = &spare_i2s_spkr_osr_src.clkr,
	[SPARE_I2S_SPKR_OSR_CLK] = &spare_i2s_spkr_osr_clk.clkr,
	[SPARE_I2S_SPKR_DIV_CLK] = &spare_i2s_spkr_div_clk.clkr,
	[SPARE_I2S_SPKR_BIT_DIV_CLK] = &spare_i2s_spkr_bit_div_clk.clkr,
	[SPARE_I2S_SPKR_BIT_CLK] = &spare_i2s_spkr_bit_clk.clkr,
};

static const struct regmap_config lcc_msm8960_regmap_config = {
	.reg_bits	= 32,
	.reg_stride	= 4,
	.val_bits	= 32,
	.max_register	= 0xfc,
	.fast_io	= true,
};

static const struct qcom_cc_desc lcc_msm8960_desc = {
	.config = &lcc_msm8960_regmap_config,
	.clks = lcc_msm8960_clks,
	.num_clks = ARRAY_SIZE(lcc_msm8960_clks),
};

static const struct of_device_id lcc_msm8960_match_table[] = {
	{ .compatible = "qcom,lcc-msm8960" },
	{ .compatible = "qcom,lcc-apq8064" },
	{ }
};
MODULE_DEVICE_TABLE(of, lcc_msm8960_match_table);

/* HLOS audio interfaces only. Q6SS is independently powered and can have
 * its own clock users. This certificate never reports the state of Q6SS.
 */
static const struct v500_lcc_interface {
	struct clk_rcg *src;
	struct clk_branch *first, *second;
} v500_audio[] = {
	{ &mi2s_osr_src, &mi2s_osr_clk, &mi2s_bit_div_clk },
	{ &codec_i2s_mic_osr_src, &codec_i2s_mic_osr_clk, &codec_i2s_mic_bit_div_clk },
	{ &spare_i2s_mic_osr_src, &spare_i2s_mic_osr_clk, &spare_i2s_mic_bit_div_clk },
	{ &codec_i2s_spkr_osr_src, &codec_i2s_spkr_osr_clk, &codec_i2s_spkr_bit_div_clk },
	{ &spare_i2s_spkr_osr_src, &spare_i2s_spkr_osr_clk, &spare_i2s_spkr_bit_div_clk },
	{ &pcm_src, &pcm_clk_out, NULL },
	{ &slimbus_src, &audio_slimbus_clk, &sps_slimbus_clk },
};

struct v500_lcc_sample {
	unsigned int l, primary, mode, status, reg, ns, branch_status;
};

static bool v500_lcc_idle(struct regmap *map, struct v500_lcc_sample *s)
{
	unsigned int i;

	/* A powered-off register window that reads as zero cannot pass.
	 * LCC_PLL0 is called PLL4 by HLOS. The board can use either plan.
	 */
	if (regmap_read(map, pll4.l_reg, &s->l) || (s->l != 0xe && s->l != 0x12) ||
	    regmap_read(map, 0xc4, &s->primary) || s->primary != 1 ||
	    regmap_read(map, pll4.mode_reg, &s->mode) ||
	    regmap_read(map, pll4.status_reg, &s->status))
		return false;
	/* FSM vote mode and programmed bias/lock delays can persist in idle.
	 * Output, bypass, reset release, FSM reset or unknown mode bits veto.
	 */
	if (s->mode & ~(PLL_VOTE_FSM_ENA | (PLL_BIAS_COUNT_MASK << PLL_BIAS_COUNT_SHIFT) |
					    (PLL_LOCK_COUNT_MASK << PLL_LOCK_COUNT_SHIFT)) ||
	    s->status & BIT(pll4.status_bit))
		return false;
	for (i = 0; i < ARRAY_SIZE(v500_audio); i++) {
		const struct v500_lcc_interface *a = &v500_audio[i];
		unsigned int enable = a->src->clkr.enable_mask | BIT(a->src->mn.mnctr_en_bit) |
				      a->first->clkr.enable_mask;
		unsigned int running = BIT(a->first->halt_bit);

		if (a->second) {
			enable |= a->second->clkr.enable_mask;
			running |= BIT(a->second->halt_bit);
		}
		s->reg = a->src->ns_reg;
		if (regmap_read(map, s->reg, &s->ns) ||
		    regmap_read(map, a->first->halt_reg, &s->branch_status) ||
		    ((s->ns & 7) != 0 && (s->ns & 7) != 2 && (s->ns & 7) != 6) ||
		    (s->ns & enable) || (s->branch_status & running))
			return false;
	}
	return true;
}

struct v500_audio_state {
	unsigned int ns, md, status;
};

struct v500_lcc_owner {
	struct regmap *map;
	void __iomem *slim, *bam;
	bool parents_valid;
	bool handoff, faulted, attempted;
	unsigned long changed;
	struct v500_audio_state boot[ARRAY_SIZE(v500_audio)];
	struct v500_audio_state saved[ARRAY_SIZE(v500_audio)];
};

/* V500 AP-facing SLIM v1 manager and legacy BAM. These same two windows
 * are used by the V500 audio driver. Claim them exclusively without
 * enabling a rail, clock, manager or DMA pipe. An audio-enabled build
 * leaves them to its actual driver and cannot use this handoff.
 */
static void v500_slim_claim(struct device *dev, struct v500_lcc_owner *o)
{
	struct resource ctrl = DEFINE_RES_MEM(0x28080000, SZ_8K);
	struct resource bam = DEFINE_RES_MEM(0x28084000, SZ_8K);

	if (IS_ENABLED(CONFIG_SLIMBUS) || IS_ENABLED(CONFIG_SND_SOC) ||
	    IS_ENABLED(CONFIG_REMOTEPROC) || IS_ENABLED(CONFIG_OF_DYNAMIC))
		return;
	o->slim = devm_ioremap_resource(dev, &ctrl);
	if (!IS_ERR(o->slim))
		o->bam = devm_ioremap_resource(dev, &bam);
}

/* Read only while the AP LCC reports BOTH clock enables and BOTH
 * positive run bits. Real APQ8064 BAM reads before Q6 firmware boot
 * return revision 0x12 and 31 pipes. Any EE's enabled pipe, manager,
 * framer or interface blocks the handoff. Never read Q6SS registers.
 */
static bool v500_slim_ap_idle(struct v500_lcc_owner *o)
{
	unsigned int ns, status, rev, pipes, i;
	u32 ctrl, comp, mgr, frm, intf, irq, active = 0, assigned = 0;

	if (IS_ERR_OR_NULL(o->slim) || IS_ERR_OR_NULL(o->bam) ||
	    regmap_read(o->map, 0xcc, &ns) || ns != 0x1600 ||
	    regmap_read(o->map, 0xd4, &status) || status != 3)
		return false;
	rev = readl(o->bam + 0xf84) & 0xff;
	pipes = readl(o->bam + 0xfbc) & 0xff;
	if (rev != 0x12 || pipes != 31) {
		pr_info("V500 LCC handoff SLIM BAM signature rev=%#x pipes=%u\n", rev, pipes);
		return false;
	}
	ctrl = readl(o->bam + 0xf80);
	for (i = 0; i < pipes; i++) {
		if (readl(o->bam + i * 0x80) & BIT(1))
			active |= BIT(i);
		/* A pipe assigned to another EE/VMID retains that owner's veto
		 * even before it begins transferring. The boot state is EE0/VMID0.
		 */
		if (readl(o->bam + i * 0x80 + 0x30) & (GENMASK(12, 8) | GENMASK(1, 0)))
			assigned |= BIT(i);
	}
	comp = readl(o->slim);
	mgr = readl(o->slim + 0x200);
	irq = readl(o->slim + 0x210);
	frm = readl(o->slim + 0x400);
	intf = readl(o->slim + 0x600);
	pr_info("V500 LCC handoff SLIM BAM=%#x rev=%#x pipes=%u active=%#x assigned=%#x comp=%#x mgr=%#x irq=%#x frm=%#x intf=%#x\n",
		ctrl, rev, pipes, active, assigned, comp, mgr, irq, frm, intf);
	return !ctrl && !active && !assigned && !comp && !mgr && !irq && !(frm & 3) && !intf;
}

static int v500_audio_read(struct regmap *map, unsigned int i, struct v500_audio_state *state)
{
	const struct v500_lcc_interface *a = &v500_audio[i];
	int ret;

	ret = regmap_read(map, a->src->ns_reg, &state->ns);
	if (!ret)
		ret = regmap_read(map, a->src->md_reg, &state->md);
	if (!ret)
		ret = regmap_read(map, a->first->halt_reg, &state->status);
	return ret;
}

/* Only the GCC PLL4 parent is wired to this provider on the M7 board.
 * Any sound, DMA or other client requires its own suspend contract.
 */
static bool v500_audio_unclaimed(struct device_node *lcc)
{
	struct device_node *np, *p;
	struct of_phandle_args entry;
	int n, i, ret;
	bool allowed;

	if (IS_ENABLED(CONFIG_OF_DYNAMIC) || IS_ENABLED(CONFIG_REMOTEPROC))
		return false;
	for_each_of_allnodes(np) {
		if (!of_find_property(np, "clocks", NULL))
			continue;
		for (p = np; p && of_device_is_available(p); p = p->parent)
			;
		if (p)
			continue;
		n = of_count_phandle_with_args(np, "clocks", "#clock-cells");
		if (n < 0)
			goto veto;
		for (i = 0; i < n; i++) {
			ret = of_parse_phandle_with_args(np, "clocks", "#clock-cells", i, &entry);
			if (ret == -ENOENT)
				continue;
			if (ret)
				goto veto;
			allowed = entry.np != lcc ||
				  (entry.args_count == 1 && entry.args[0] == PLL4 &&
				   of_device_is_compatible(np, "qcom,gcc-apq8064") &&
				   i == of_property_match_string(np, "clock-names", "pll4"));
			of_node_put(entry.np);
			if (!allowed)
				goto veto;
		}
	}
	return true;
veto:
	of_node_put(np);
	return false;
}

/* LG registers these gates with HLOS and adopts recognised boot rates in
 * clock_init(). Its clock_late_init() drops unclaimed handed-off clocks.
 * Restrict that operation to the unmodified bootloader 27 MHz bypass rate.
 * Codec MIC/SPKR keep their external bit-clock mux across the handoff.
 * SLIMbus needs a separate physical certificate for the AP manager/BAM.
 */
static int v500_audio_plan(unsigned int i, const struct v500_audio_state *boot,
			   const struct v500_audio_state *s, bool slim_idle)
{
	const struct v500_lcc_interface *a = &v500_audio[i];
	u32 first = a->first->clkr.enable_mask, second = a->second ? a->second->clkr.enable_mask : 0;
	u32 root = a->src->clkr.enable_mask, leaves = first | second;
	u32 status = (s->ns & first ? BIT(a->first->halt_bit) : 0);
	bool codec_ext = (a->src == &codec_i2s_mic_osr_src || a->src == &codec_i2s_spkr_osr_src) &&
			 s->ns == 0x2c0200 && !s->md && s->status == 3;

	if (s->ns & second)
		status |= BIT(a->second->halt_bit);
	if (status != s->status)
		return -EBUSY;
	if (!(s->ns & (root | leaves | BIT(8))) &&
	    (!(s->ns & 7) || (s->ns & 7) == 2 || (s->ns & 7) == 6))
		return 0;
	if (!(s->ns & root) || ((s->ns & ~(root | leaves)) && !codec_ext) ||
	    s->ns != boot->ns || s->md != boot->md || s->status != boot->status)
		return -EBUSY;
	if (a->src == &slimbus_src && (s->ns & leaves) &&
	    !(slim_idle && s->ns == 0x1600 && !s->md && s->status == 3))
		return -EBUSY;
	return 1;
}

static int v500_audio_branch(struct regmap *map, const struct clk_branch *branch, bool on)
{
	unsigned int mask = branch->clkr.enable_mask;
	int ret;

	ret = regmap_update_bits(map, branch->clkr.enable_reg, mask, on ? mask : 0);
	if (ret)
		return ret;
	return v500_syscore_poll(map, branch->halt_reg, BIT(branch->halt_bit),
				 on ? BIT(branch->halt_bit) : 0, 200);
}

static int v500_audio_switch(struct v500_lcc_owner *o, unsigned int i, bool restore)
{
	const struct v500_lcc_interface *a = &v500_audio[i];
	const struct v500_audio_state *saved = &o->saved[i];
	struct v500_audio_state now;
	u32 ns = a->src->ns_reg, root = a->src->clkr.enable_mask;
	u32 first = a->first->clkr.enable_mask, second = a->second ? a->second->clkr.enable_mask : 0;
	u32 mux = a->src == &pcm_src ? BIT(10) | 7 : 7;
	u32 park = a->src == &pcm_src ? BIT(10) : 6;
	int ret;

	if (restore) {
		ret = regmap_update_bits(o->map, ns, mux, saved->ns);
		if (!ret)
			ret = regmap_update_bits(o->map, ns, root, saved->ns);
		if (!ret && (saved->ns & first))
			ret = v500_audio_branch(o->map, a->first, true);
		if (!ret && (saved->ns & second))
			ret = v500_audio_branch(o->map, a->second, true);
	} else {
		ret = (saved->ns & second) ? v500_audio_branch(o->map, a->second, false) : 0;
		if (!ret && (saved->ns & first))
			ret = v500_audio_branch(o->map, a->first, false);
		if (!ret)
			ret = regmap_update_bits(o->map, ns, root, 0);
		if (!ret)
			ret = regmap_update_bits(o->map, ns, mux, park);
	}
	if (ret)
		return ret;
	ret = v500_audio_read(o->map, i, &now);
	if (ret)
		return ret;
	if (now.md != saved->md || now.status != (restore ? saved->status : 0) ||
	    now.ns != (restore ? saved->ns : ((saved->ns & ~(root | first | second | mux)) | park)))
		return -EIO;
	return 0;
}

static int v500_audio_restore(struct v500_lcc_owner *o)
{
	int i, ret = 0;

	for (i = ARRAY_SIZE(v500_audio) - 1; i >= 0; i--) {
		if (!(o->changed & BIT(i)))
			continue;
		if (v500_audio_switch(o, i, true)) {
			ret = -EIO;
			continue;
		}
		o->changed &= ~BIT(i);
	}
	o->faulted |= !!ret;
	return ret;
}

#if IS_BUILTIN(CONFIG_MSM_LCC_8960)
static bool v500_audio_handoff(struct v500_lcc_owner *o)
{
	const struct v500_lcc_interface *a;
	int i, action, ret;
	bool veto = false;
	unsigned long plan = 0;
	struct v500_lcc_sample sample = {};

	o->attempted = true;
	/* A blocker before the interface walk (PLL, lock or MMIO) always vetoes. */
	v500_lcc_idle(o->map, &sample);
	if (!sample.reg)
		return false;
	for (i = 0; i < ARRAY_SIZE(lcc_msm8960_clks); i++) {
		if (!lcc_msm8960_clks[i] || !clk_v500_lcc_unused(&lcc_msm8960_clks[i]->hw)) {
			pr_info("V500 LCC handoff CCF veto index=%d\n", i);
			return false;
		}
	}
	for (i = 0; i < ARRAY_SIZE(v500_audio); i++) {
		bool slim_idle = false;

		a = &v500_audio[i];
		ret = v500_audio_read(o->map, i, &o->saved[i]);
		if (ret)
			return false;
		if (a->src == &slimbus_src && o->saved[i].ns == 0x1600 &&
		    !o->saved[i].md && o->saved[i].status == 3 &&
		    o->boot[i].ns == 0x1600 && !o->boot[i].md && o->boot[i].status == 3)
			slim_idle = v500_slim_ap_idle(o);
		action = v500_audio_plan(i, &o->boot[i], &o->saved[i], slim_idle);
		pr_info("V500 LCC handoff NS@%#x=%#x md=%#x status=%#x boot=%#x/%#x/%#x action=%d\n",
			a->src->ns_reg, o->saved[i].ns, o->saved[i].md, o->saved[i].status,
			o->boot[i].ns, o->boot[i].md, o->boot[i].status, action);
		if (action < 0)
			veto = true;
		if (action > 0)
			plan |= BIT(i);
	}
	if (veto)
		return false;
	for_each_set_bit(i, &plan, ARRAY_SIZE(v500_audio)) {
		if (v500_audio[i].src == &slimbus_src && o->saved[i].status &&
		    !v500_slim_ap_idle(o)) {
			v500_audio_restore(o);
			return false;
		}
		o->changed |= BIT(i);
		ret = v500_audio_switch(o, i, false);
		if (ret) {
			pr_err("V500 LCC handoff failed NS@%#x error=%d\n", v500_audio[i].src->ns_reg, ret);
			v500_audio_restore(o);
			return false;
		}
	}
	pr_info("V500 LCC handoff parked=%#lx\n", o->changed);
	return true;
}
#endif

static DEFINE_RAW_SPINLOCK(v500_lcc_lock);
static struct v500_lcc_owner *v500_lcc_noirq;

static int v500_lcc_suspend_late(struct device *dev)
{
	struct v500_lcc_owner *owner = dev_get_drvdata(dev);
	struct clk_hw *pxo, *vote;
	unsigned int i;

	if (!owner)
		return 0;
	owner->parents_valid = false;
	if (pm_suspend_target_state != PM_SUSPEND_MEM || dev->pm_domain || pm_runtime_enabled(dev))
		return 0;
	pxo = clk_hw_get_parent_by_index(&pll4.clkr.hw, 0);
	if (!pxo || strcmp(clk_hw_get_name(pxo), "v500_pxo"))
		return 0;
	for (i = 0; i < ARRAY_SIZE(v500_audio); i++) {
		struct clk_hw *src = &v500_audio[i].src->clkr.hw;

		vote = clk_hw_get_parent_by_index(src, 1);
		if (!vote || strcmp(clk_hw_get_name(vote), "pll4_vote") ||
		    clk_hw_get_parent_by_index(src, 0) != pxo)
			return 0;
	}
	owner->parents_valid = true;
	return 0;
}

static void v500_lcc_close(void *data)
{
	unsigned long flags;

	raw_spin_lock_irqsave(&v500_lcc_lock, flags);
	if (v500_lcc_noirq == data)
		v500_lcc_noirq = NULL;
	raw_spin_unlock_irqrestore(&v500_lcc_lock, flags);
}

static int v500_lcc_suspend_noirq(struct device *dev)
{
	struct v500_lcc_owner *owner = dev_get_drvdata(dev);
	struct v500_lcc_sample sample = {};
	unsigned long flags;
	bool idle;

	if (!owner || !owner->parents_valid || pm_suspend_target_state != PM_SUSPEND_MEM)
		return 0;
	owner->attempted = false;
	idle = v500_lcc_idle(owner->map, &sample);
	dev_info(dev, "V500 HLOS LCC: idle=%u L=%#x primary=%#x mode=%#x PLL_status=%#x NS_reg=%#x NS=%#x branch_status=%#x\n",
		 idle, sample.l, sample.primary, sample.mode, sample.status, sample.reg,
		 sample.ns, sample.branch_status);
	raw_spin_lock_irqsave(&v500_lcc_lock, flags);
	v500_lcc_noirq = !owner->faulted && (idle || owner->handoff) ? owner : NULL;
	raw_spin_unlock_irqrestore(&v500_lcc_lock, flags);
	return 0;
}

static int v500_lcc_resume_noirq(struct device *dev)
{
	struct v500_lcc_owner *o = dev_get_drvdata(dev);
	unsigned long changed;
	int ret;

	v500_lcc_close(o);
	if (!o || !o->changed)
		return 0;
	changed = o->changed;
	ret = v500_audio_restore(o);
	dev_info(dev, "V500 LCC handoff restore=%d restored=%#lx pending=%#lx\n",
		 ret, changed & ~o->changed, o->changed);
	return ret;
}

#if IS_BUILTIN(CONFIG_MSM_LCC_8960)
bool v500_lcc_hsfs_pxo_ready(void)
{
	struct v500_lcc_sample sample = {};
	bool idle;

	if (IS_ENABLED(CONFIG_PREEMPT_RT) || !irqs_disabled() ||
	    pm_suspend_target_state != PM_SUSPEND_MEM || smp_processor_id() ||
	    num_online_cpus() != 1)
		return false;
	/* R3 uses the clockless, uncached, fast_io MMIO regmap of the AP
	 * clock controller. No Q6 power, bus, reset or firmware register.
	 */
	raw_spin_lock(&v500_lcc_lock);
	idle = v500_lcc_noirq && v500_lcc_idle(v500_lcc_noirq->map, &sample);
	if (!idle && v500_lcc_noirq && v500_lcc_noirq->handoff &&
	    !v500_lcc_noirq->attempted && v500_audio_handoff(v500_lcc_noirq))
		idle = v500_lcc_idle(v500_lcc_noirq->map, &sample);
	if (v500_lcc_noirq && v500_lcc_noirq->faulted)
		idle = false;
	raw_spin_unlock(&v500_lcc_lock);
	return idle;
}
EXPORT_SYMBOL_GPL(v500_lcc_hsfs_pxo_ready);
#endif

static const struct dev_pm_ops v500_lcc_pm = {
	.suspend_late = v500_lcc_suspend_late,
	.suspend_noirq = v500_lcc_suspend_noirq,
	.resume_noirq = v500_lcc_resume_noirq,
};

static int lcc_msm8960_probe(struct platform_device *pdev)
{
	u32 val;
	struct regmap *regmap;
	struct device *dev = &pdev->dev;
	struct v500_lcc_owner *owner;
	struct resource *res;
	int ret, i;

	regmap = qcom_cc_map(pdev, &lcc_msm8960_desc);
	if (IS_ERR(regmap))
		return PTR_ERR(regmap);

	/* Use the correct frequency plan depending on speed of PLL4 */
	regmap_read(regmap, 0x4, &val);
	if (val == 0x12) {
		slimbus_src.freq_tbl = clk_tbl_aif_osr_492;
		mi2s_osr_src.freq_tbl = clk_tbl_aif_osr_492;
		codec_i2s_mic_osr_src.freq_tbl = clk_tbl_aif_osr_492;
		spare_i2s_mic_osr_src.freq_tbl = clk_tbl_aif_osr_492;
		codec_i2s_spkr_osr_src.freq_tbl = clk_tbl_aif_osr_492;
		spare_i2s_spkr_osr_src.freq_tbl = clk_tbl_aif_osr_492;
		pcm_src.freq_tbl = clk_tbl_pcm_492;
	}
	/* Enable PLL4 source on the LPASS Primary PLL Mux */
	regmap_write(regmap, 0xc4, 0x1);

	ret = qcom_cc_really_probe(pdev, &lcc_msm8960_desc, regmap);
	if (ret || !of_machine_is_compatible("lg,v500") ||
	    !of_device_is_compatible(dev->of_node, "qcom,lcc-apq8064") ||
	    !of_property_read_bool(dev->of_node, "lge,v500-lcc-pxo-owner"))
		return ret;
	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res || res->start != 0x28000000 || resource_size(res) != SZ_4K ||
	    of_find_property(dev->of_node, "protected-clocks", NULL) ||
	    of_find_property(dev->of_node, "power-domains", NULL) ||
	    !dev->parent || !of_device_is_compatible(dev->parent->of_node, "simple-bus"))
		return 0;
	owner = devm_kzalloc(dev, sizeof(*owner), GFP_KERNEL);
	if (!owner)
		return -ENOMEM;
	owner->map = regmap;
	owner->handoff = of_property_read_bool(dev->of_node, "lge,v500-lcc-stock-handoff") &&
			 v500_audio_unclaimed(dev->of_node);
	if (owner->handoff)
		v500_slim_claim(dev, owner);
	for (i = 0; owner->handoff && i < ARRAY_SIZE(v500_audio); i++)
		if (v500_audio_read(regmap, i, &owner->boot[i]))
			owner->handoff = false;
	dev_info(dev, "V500 LCC firmware handoff available=%u\n", owner->handoff);
	dev_set_drvdata(dev, owner);
	return devm_add_action_or_reset(dev, v500_lcc_close, owner);
}

static struct platform_driver lcc_msm8960_driver = {
	.probe		= lcc_msm8960_probe,
	.driver		= {
		.name	= "lcc-msm8960",
		.of_match_table = lcc_msm8960_match_table,
		.pm = pm_sleep_ptr(&v500_lcc_pm),
	},
};
module_platform_driver(lcc_msm8960_driver);

MODULE_DESCRIPTION("QCOM LCC MSM8960 Driver");
MODULE_LICENSE("GPL v2");
MODULE_ALIAS("platform:lcc-msm8960");
