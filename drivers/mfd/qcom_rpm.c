// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2014, Sony Mobile Communications AB.
 * Copyright (c) 2013, The Linux Foundation. All rights reserved.
 * Author: Bjorn Andersson <bjorn.andersson@sonymobile.com>
 */

#include <linux/soc/qcom/v500-dvfs.h>
#include <linux/cpumask.h>
#include <linux/delay.h>
#include <linux/smp.h>
#include <linux/instruction_pointer.h>
#include <linux/irq.h>
#include <linux/spinlock.h>
#include <linux/module.h>
#include <linux/of_address.h>
#include <linux/sizes.h>
#include <linux/platform_device.h>
#include <linux/of_platform.h>
#include <linux/io.h>
#include <linux/interrupt.h>
#include <linux/mfd/qcom_rpm.h>
#include <linux/mfd/syscon.h>
#include <linux/regulator/v500-rpm-sleep.h>
#include <linux/regulator/v500-pm8921-sleep-encode.h>
#include <linux/overflow.h>
#include <linux/regmap.h>
#include <linux/clk.h>
#include <linux/workqueue.h>

#include <dt-bindings/mfd/qcom-rpm.h>
#include <dt-bindings/clock/qcom,rpmcc.h>
#include <linux/soc/qcom/v500-xo.h>
#include <linux/soc/qcom/v500-pxo.h>
#include <linux/soc/qcom/v500-krait.h>
#include <linux/soc/qcom/v500-lcc.h>
#include <linux/soc/qcom/v500-mmcc.h>

/* Built from the same AWIFI table and selector as the standalone policy test. */
#include "v500-rpm-sleep-policy.c"

#define RPM_MAX_SEL_SIZE	7

struct qcom_rpm_resource {
	unsigned target_id;
	unsigned status_id;
	unsigned select_id;
	unsigned size;
};

struct qcom_rpm_data {
	u32 version;
	const struct qcom_rpm_resource *resource_table;
	unsigned int n_resources;
	unsigned int req_ctx_off;
	unsigned int req_sel_off;
	unsigned int ack_ctx_off;
	unsigned int ack_sel_off;
	unsigned int req_sel_size;
	unsigned int ack_sel_size;
};

enum v500_rpm_gdhs_vote_id {
	V500_GDHS_PXO,
	V500_GDHS_DIG,
	V500_GDHS_MEM,
	V500_GDHS_NUM_VOTES,
	V500_HSFS_CXO = V500_GDHS_NUM_VOTES,
	V500_HSFS_NUM_VOTES,
};

#define V500_GDHS_MASK GENMASK(V500_GDHS_NUM_VOTES - 1, 0)
#define V500_HSFS_MASK GENMASK(V500_HSFS_NUM_VOTES - 1, 0)

struct qcom_rpm {
	struct device *dev;
	struct regmap *ipc_regmap;
	unsigned ipc_offset;
	unsigned ipc_bit;
	struct clk *ramclk;

	struct completion ack;
	struct mutex lock;

	void __iomem *status_regs;
	void __iomem *ctrl_regs;
	void __iomem *req_regs;

	/* Exclusive APQ8064 suspend mailbox ownership, protected by lock. */
	struct task_struct *v500_noirq_owner;
	void __iomem *v500_ipc_reg;
	int irq_ack;
	int irq_err;
	bool v500_gfx_halt, v500_gfx_ack, v500_gfx_fault;
	bool v500_noirq_faulted;
	bool v500_noirq_pending;
	bool v500_stock_atomic;
	bool v500_stock_caps;
	bool v500_stock_deferred;
	bool v500_stock_stopping;
	unsigned int v500_stock_retries;
	struct delayed_work v500_stock_recovery;
	raw_spinlock_t v500_xo_lock;
	u64 v500_xo_generation;
	u64 v500_receipt_xo_generation;
	bool v500_receipt_released_cxo;
	bool v500_receipt_released_pxo;
	void __iomem *v500_master_stats;
	bool v500_buffer_sleep_written;
	u32 v500_vref_faults;
	u64 v500_vref_since;
	u32 v500_xo_branches;
	u32 v500_xo_changing;
	unsigned int v500_stock_irq_unmask;
	u32 v500_stock_hold;
	u32 v500_external_sleep;

	u32 v500_noirq_selection[RPM_MAX_SEL_SIZE];

	/* Raw per-context HLOS votes, never inferred from the STATUS page. */
	u32 v500_sleep_words[V500_HSFS_NUM_VOTES][2];
	bool v500_sleep_valid[V500_HSFS_NUM_VOTES];
	u64 v500_sleep_generation;
	u64 v500_hsfs_cookie;
	struct qcom_rpm_v500_hsfs_receipt v500_hsfs_receipt;
	bool v500_hsfs_applied;
	raw_spinlock_t v500_write_witness_lock;
	struct qcom_rpm_v500_write_witness v500_write_witness;
	bool v500_write_witness_enabled;
	const struct qcom_rpm_resource *v500_sleep_ack_res;
	u32 v500_sleep_ack_words[2];
	bool v500_sleep_ack_exact;
	bool v500_gdhs_restore;

	u32 ack_status;

	const struct qcom_rpm_data *data;
};

#define RPM_STATUS_REG(rpm, i)	((rpm)->status_regs + (i) * 4)
#define RPM_CTRL_REG(rpm, i)	((rpm)->ctrl_regs + (i) * 4)
#define RPM_REQ_REG(rpm, i)	((rpm)->req_regs + (i) * 4)
#define V500_RPM_ACK_REG(rpm, i)	((rpm)->status_regs + 0xa00 + (i) * 4)

#define RPM_REQUEST_TIMEOUT	(5 * HZ)

#define RPM_NOTIFICATION	BIT(30)
#define RPM_REJECTED		BIT(31)

#define V500_RPM_BASE			0x00108000
/* APQ8064 LG RPM protocol (rpm-8064.h and rpm_resources.c). */
#define V500_RPM_TRIGGER_TIMED_TO	16
#define V500_RPM_TRIGGER_TIMED_SCLK	17
#define V500_RPM_TRIGGER_TIMED_SEL	BIT(2)
#define V500_RPM_NOIRQ_POLL_US		10000

/* AWIFI RPMRS limits ON, GDHS, MAX, ACTIVE. MAX is the upper bound. */
#define V500_GDHS_DIG_MIN_UV		500000U
#define V500_GDHS_DIG_ACTIVE_UV		950000U
#define V500_GDHS_MEM_MIN_UV		750000U
#define V500_GDHS_MEM_ACTIVE_UV		1050000U
#define V500_GDHS_MAX_UV		1150000U
#define V500_GDHS_RAIL_UV_MASK		GENMASK(22, 0)
#define V500_GDHS_PXO_ON		1U

static bool v500_noirq;
module_param_named(v500_noirq, v500_noirq, bool, 0400);
MODULE_PARM_DESC(v500_noirq, "Enable the V500 polled RPM suspend capability");

static bool v500_hsfs;
module_param_named(v500_hsfs, v500_hsfs, bool, 0400);
MODULE_PARM_DESC(v500_hsfs, "Enable the V500 HSFS RPM transaction capability");

static bool v500_write_witness;
module_param_named(v500_write_witness, v500_write_witness, bool, 0400);
MODULE_PARM_DESC(v500_write_witness, "Observe V500 ordinary RPM writer activity");

/* RPM_CTL is private to the APQ8064 provider, not a DT binding. */
#define V500_APQ8064_RPM_CTL (QCOM_RPM_VOLTAGE_CORNER + 1)
static const struct qcom_rpm_resource apq8064_rpm_resource_table[] = {
	[V500_APQ8064_RPM_CTL] =		{ 18, 8, 3, 1 },
	[QCOM_RPM_CXO_CLK] =			{ 25, 9, 5, 1 },
	[QCOM_RPM_PXO_CLK] =			{ 26, 10, 6, 1 },
	[QCOM_RPM_APPS_FABRIC_CLK] =		{ 27, 11, 8, 1 },
	[QCOM_RPM_SYS_FABRIC_CLK] =		{ 28, 12, 9, 1 },
	[QCOM_RPM_MM_FABRIC_CLK] =		{ 29, 13, 10, 1 },
	[QCOM_RPM_DAYTONA_FABRIC_CLK] =		{ 30, 14, 11, 1 },
	[QCOM_RPM_SFPB_CLK] =			{ 31, 15, 12, 1 },
	[QCOM_RPM_CFPB_CLK] =			{ 32, 16, 13, 1 },
	[QCOM_RPM_MMFPB_CLK] =			{ 33, 17, 14, 1 },
	[QCOM_RPM_EBI1_CLK] =			{ 34, 18, 16, 1 },
	[QCOM_RPM_APPS_FABRIC_HALT] =		{ 35, 19, 18, 1 },
	[QCOM_RPM_APPS_FABRIC_MODE] =		{ 37, 20, 19, 1 },
	[QCOM_RPM_APPS_FABRIC_IOCTL] =		{ 40, 21, 20, 1 },
	[QCOM_RPM_APPS_FABRIC_ARB] =		{ 41, 22, 21, 12 },
	[QCOM_RPM_SYS_FABRIC_HALT] =		{ 53, 23, 22, 2 },
	[QCOM_RPM_SYS_FABRIC_MODE] =		{ 55, 24, 23, 1 },
	[QCOM_RPM_SYS_FABRIC_IOCTL] =		{ 58, 25, 24, 1 },
	[QCOM_RPM_SYS_FABRIC_ARB] =		{ 59, 26, 25, 30 },
	[QCOM_RPM_MM_FABRIC_HALT] =		{ 89, 27, 26, 2 },
	[QCOM_RPM_MM_FABRIC_MODE] =		{ 91, 28, 27, 1 },
	[QCOM_RPM_MM_FABRIC_IOCTL] =		{ 94, 29, 28, 1 },
	[QCOM_RPM_MM_FABRIC_ARB] =		{ 95, 30, 29, 21 },
	[QCOM_RPM_PM8921_SMPS1] =		{ 116, 31, 30, 2 },
	[QCOM_RPM_PM8921_SMPS2] =		{ 118, 33, 31, 2 },
	[QCOM_RPM_PM8921_SMPS3] =		{ 120, 35, 32, 2 },
	[QCOM_RPM_PM8921_SMPS4] =		{ 122, 37, 33, 2 },
	[QCOM_RPM_PM8921_SMPS5] =		{ 124, 39, 34, 2 },
	[QCOM_RPM_PM8921_SMPS6] =		{ 126, 41, 35, 2 },
	[QCOM_RPM_PM8921_SMPS7] =		{ 128, 43, 36, 2 },
	[QCOM_RPM_PM8921_SMPS8] =		{ 130, 45, 37, 2 },
	[QCOM_RPM_PM8921_LDO1] =		{ 132, 47, 38, 2 },
	[QCOM_RPM_PM8921_LDO2] =		{ 134, 49, 39, 2 },
	[QCOM_RPM_PM8921_LDO3] =		{ 136, 51, 40, 2 },
	[QCOM_RPM_PM8921_LDO4] =		{ 138, 53, 41, 2 },
	[QCOM_RPM_PM8921_LDO5] =		{ 140, 55, 42, 2 },
	[QCOM_RPM_PM8921_LDO6] =		{ 142, 57, 43, 2 },
	[QCOM_RPM_PM8921_LDO7] =		{ 144, 59, 44, 2 },
	[QCOM_RPM_PM8921_LDO8] =		{ 146, 61, 45, 2 },
	[QCOM_RPM_PM8921_LDO9] =		{ 148, 63, 46, 2 },
	[QCOM_RPM_PM8921_LDO10] =		{ 150, 65, 47, 2 },
	[QCOM_RPM_PM8921_LDO11] =		{ 152, 67, 48, 2 },
	[QCOM_RPM_PM8921_LDO12] =		{ 154, 69, 49, 2 },
	[QCOM_RPM_PM8921_LDO13] =		{ 156, 71, 50, 2 },
	[QCOM_RPM_PM8921_LDO14] =		{ 158, 73, 51, 2 },
	[QCOM_RPM_PM8921_LDO15] =		{ 160, 75, 52, 2 },
	[QCOM_RPM_PM8921_LDO16] =		{ 162, 77, 53, 2 },
	[QCOM_RPM_PM8921_LDO17] =		{ 164, 79, 54, 2 },
	[QCOM_RPM_PM8921_LDO18] =		{ 166, 81, 55, 2 },
	[QCOM_RPM_PM8921_LDO19] =		{ 168, 83, 56, 2 },
	[QCOM_RPM_PM8921_LDO20] =		{ 170, 85, 57, 2 },
	[QCOM_RPM_PM8921_LDO21] =		{ 172, 87, 58, 2 },
	[QCOM_RPM_PM8921_LDO22] =		{ 174, 89, 59, 2 },
	[QCOM_RPM_PM8921_LDO23] =		{ 176, 91, 60, 2 },
	[QCOM_RPM_PM8921_LDO24] =		{ 178, 93, 61, 2 },
	[QCOM_RPM_PM8921_LDO25] =		{ 180, 95, 62, 2 },
	[QCOM_RPM_PM8921_LDO26] =		{ 182, 97, 63, 2 },
	[QCOM_RPM_PM8921_LDO27] =		{ 184, 99, 64, 2 },
	[QCOM_RPM_PM8921_LDO28] =		{ 186, 101, 65, 2 },
	[QCOM_RPM_PM8921_LDO29] =		{ 188, 103, 66, 2 },
	[QCOM_RPM_PM8921_CLK1] =		{ 190, 105, 67, 2 },
	[QCOM_RPM_PM8921_CLK2] =		{ 192, 107, 68, 2 },
	[QCOM_RPM_PM8921_LVS1] =		{ 194, 109, 69, 1 },
	[QCOM_RPM_PM8921_LVS2] =		{ 195, 110, 70, 1 },
	[QCOM_RPM_PM8921_LVS3] =		{ 196, 111, 71, 1 },
	[QCOM_RPM_PM8921_LVS4] =		{ 197, 112, 72, 1 },
	[QCOM_RPM_PM8921_LVS5] =		{ 198, 113, 73, 1 },
	[QCOM_RPM_PM8921_LVS6] =		{ 199, 114, 74, 1 },
	[QCOM_RPM_PM8921_LVS7] =		{ 200, 115, 75, 1 },
	[QCOM_RPM_PM8821_SMPS1] =		{ 201, 116, 76, 2 },
	[QCOM_RPM_PM8821_SMPS2] =		{ 203, 118, 77, 2 },
	[QCOM_RPM_PM8821_LDO1] =		{ 205, 120, 78, 2 },
	[QCOM_RPM_PM8921_NCP] =			{ 207, 122, 80, 2 },
	[QCOM_RPM_CXO_BUFFERS] =		{ 209, 124, 81, 1 },
	[QCOM_RPM_USB_OTG_SWITCH] =		{ 210, 125, 82, 1 },
	[QCOM_RPM_HDMI_SWITCH] =		{ 211, 126, 83, 1 },
	[QCOM_RPM_DDR_DMM] =			{ 212, 127, 84, 2 },
	[QCOM_RPM_QDSS_CLK] =			{ 214, ~0, 7, 1 },
	[QCOM_RPM_VDDMIN_GPIO] =		{ 215, 131, 89, 1 },
};

static const struct qcom_rpm_data apq8064_template = {
	.version = 3,
	.resource_table = apq8064_rpm_resource_table,
	.n_resources = ARRAY_SIZE(apq8064_rpm_resource_table),
	.req_ctx_off = 3,
	.req_sel_off = 11,
	.ack_ctx_off = 15,
	.ack_sel_off = 23,
	.req_sel_size = 4,
	.ack_sel_size = 7,
};

static const struct qcom_rpm_resource msm8660_rpm_resource_table[] = {
	[QCOM_RPM_CXO_CLK] =			{ 32, 12, 5, 1 },
	[QCOM_RPM_PXO_CLK] =			{ 33, 13, 6, 1 },
	[QCOM_RPM_PLL_4] =			{ 34, 14, 7, 1 },
	[QCOM_RPM_APPS_FABRIC_CLK] =		{ 35, 15, 8, 1 },
	[QCOM_RPM_SYS_FABRIC_CLK] =		{ 36, 16, 9, 1 },
	[QCOM_RPM_MM_FABRIC_CLK] =		{ 37, 17, 10, 1 },
	[QCOM_RPM_DAYTONA_FABRIC_CLK] =		{ 38, 18, 11, 1 },
	[QCOM_RPM_SFPB_CLK] =			{ 39, 19, 12, 1 },
	[QCOM_RPM_CFPB_CLK] =			{ 40, 20, 13, 1 },
	[QCOM_RPM_MMFPB_CLK] =			{ 41, 21, 14, 1 },
	[QCOM_RPM_SMI_CLK] =			{ 42, 22, 15, 1 },
	[QCOM_RPM_EBI1_CLK] =			{ 43, 23, 16, 1 },
	[QCOM_RPM_APPS_L2_CACHE_CTL] =		{ 44, 24, 17, 1 },
	[QCOM_RPM_APPS_FABRIC_HALT] =		{ 45, 25, 18, 2 },
	[QCOM_RPM_APPS_FABRIC_MODE] =		{ 47, 26, 19, 3 },
	[QCOM_RPM_APPS_FABRIC_ARB] =		{ 51, 28, 21, 6 },
	[QCOM_RPM_SYS_FABRIC_HALT] =		{ 63, 29, 22, 2 },
	[QCOM_RPM_SYS_FABRIC_MODE] =		{ 65, 30, 23, 3 },
	[QCOM_RPM_SYS_FABRIC_ARB] =		{ 69, 32, 25, 22 },
	[QCOM_RPM_MM_FABRIC_HALT] =		{ 105, 33, 26, 2 },
	[QCOM_RPM_MM_FABRIC_MODE] =		{ 107, 34, 27, 3 },
	[QCOM_RPM_MM_FABRIC_ARB] =		{ 111, 36, 29, 23 },
	[QCOM_RPM_PM8901_SMPS0] =		{ 134, 37, 30, 2 },
	[QCOM_RPM_PM8901_SMPS1] =		{ 136, 39, 31, 2 },
	[QCOM_RPM_PM8901_SMPS2] =		{ 138, 41, 32, 2 },
	[QCOM_RPM_PM8901_SMPS3] =		{ 140, 43, 33, 2 },
	[QCOM_RPM_PM8901_SMPS4] =		{ 142, 45, 34, 2 },
	[QCOM_RPM_PM8901_LDO0] =		{ 144, 47, 35, 2 },
	[QCOM_RPM_PM8901_LDO1] =		{ 146, 49, 36, 2 },
	[QCOM_RPM_PM8901_LDO2] =		{ 148, 51, 37, 2 },
	[QCOM_RPM_PM8901_LDO3] =		{ 150, 53, 38, 2 },
	[QCOM_RPM_PM8901_LDO4] =		{ 152, 55, 39, 2 },
	[QCOM_RPM_PM8901_LDO5] =		{ 154, 57, 40, 2 },
	[QCOM_RPM_PM8901_LDO6] =		{ 156, 59, 41, 2 },
	[QCOM_RPM_PM8901_LVS0] =		{ 158, 61, 42, 1 },
	[QCOM_RPM_PM8901_LVS1] =		{ 159, 62, 43, 1 },
	[QCOM_RPM_PM8901_LVS2] =		{ 160, 63, 44, 1 },
	[QCOM_RPM_PM8901_LVS3] =		{ 161, 64, 45, 1 },
	[QCOM_RPM_PM8901_MVS] =			{ 162, 65, 46, 1 },
	[QCOM_RPM_PM8058_SMPS0] =		{ 163, 66, 47, 2 },
	[QCOM_RPM_PM8058_SMPS1] =		{ 165, 68, 48, 2 },
	[QCOM_RPM_PM8058_SMPS2] =		{ 167, 70, 49, 2 },
	[QCOM_RPM_PM8058_SMPS3] =		{ 169, 72, 50, 2 },
	[QCOM_RPM_PM8058_SMPS4] =		{ 171, 74, 51, 2 },
	[QCOM_RPM_PM8058_LDO0] =		{ 173, 76, 52, 2 },
	[QCOM_RPM_PM8058_LDO1] =		{ 175, 78, 53, 2 },
	[QCOM_RPM_PM8058_LDO2] =		{ 177, 80, 54, 2 },
	[QCOM_RPM_PM8058_LDO3] =		{ 179, 82, 55, 2 },
	[QCOM_RPM_PM8058_LDO4] =		{ 181, 84, 56, 2 },
	[QCOM_RPM_PM8058_LDO5] =		{ 183, 86, 57, 2 },
	[QCOM_RPM_PM8058_LDO6] =		{ 185, 88, 58, 2 },
	[QCOM_RPM_PM8058_LDO7] =		{ 187, 90, 59, 2 },
	[QCOM_RPM_PM8058_LDO8] =		{ 189, 92, 60, 2 },
	[QCOM_RPM_PM8058_LDO9] =		{ 191, 94, 61, 2 },
	[QCOM_RPM_PM8058_LDO10] =		{ 193, 96, 62, 2 },
	[QCOM_RPM_PM8058_LDO11] =		{ 195, 98, 63, 2 },
	[QCOM_RPM_PM8058_LDO12] =		{ 197, 100, 64, 2 },
	[QCOM_RPM_PM8058_LDO13] =		{ 199, 102, 65, 2 },
	[QCOM_RPM_PM8058_LDO14] =		{ 201, 104, 66, 2 },
	[QCOM_RPM_PM8058_LDO15] =		{ 203, 106, 67, 2 },
	[QCOM_RPM_PM8058_LDO16] =		{ 205, 108, 68, 2 },
	[QCOM_RPM_PM8058_LDO17] =		{ 207, 110, 69, 2 },
	[QCOM_RPM_PM8058_LDO18] =		{ 209, 112, 70, 2 },
	[QCOM_RPM_PM8058_LDO19] =		{ 211, 114, 71, 2 },
	[QCOM_RPM_PM8058_LDO20] =		{ 213, 116, 72, 2 },
	[QCOM_RPM_PM8058_LDO21] =		{ 215, 118, 73, 2 },
	[QCOM_RPM_PM8058_LDO22] =		{ 217, 120, 74, 2 },
	[QCOM_RPM_PM8058_LDO23] =		{ 219, 122, 75, 2 },
	[QCOM_RPM_PM8058_LDO24] =		{ 221, 124, 76, 2 },
	[QCOM_RPM_PM8058_LDO25] =		{ 223, 126, 77, 2 },
	[QCOM_RPM_PM8058_LVS0] =		{ 225, 128, 78, 1 },
	[QCOM_RPM_PM8058_LVS1] =		{ 226, 129, 79, 1 },
	[QCOM_RPM_PM8058_NCP] =			{ 227, 130, 80, 2 },
	[QCOM_RPM_CXO_BUFFERS] =		{ 229, 132, 81, 1 },
};

static const struct qcom_rpm_data msm8660_template = {
	.version = 2,
	.resource_table = msm8660_rpm_resource_table,
	.n_resources = ARRAY_SIZE(msm8660_rpm_resource_table),
	.req_ctx_off = 3,
	.req_sel_off = 11,
	.ack_ctx_off = 19,
	.ack_sel_off = 27,
	.req_sel_size = 7,
	.ack_sel_size = 7,
};

static const struct qcom_rpm_resource msm8960_rpm_resource_table[] = {
	[QCOM_RPM_CXO_CLK] =			{ 25, 9, 5, 1 },
	[QCOM_RPM_PXO_CLK] =			{ 26, 10, 6, 1 },
	[QCOM_RPM_APPS_FABRIC_CLK] =		{ 27, 11, 8, 1 },
	[QCOM_RPM_SYS_FABRIC_CLK] =		{ 28, 12, 9, 1 },
	[QCOM_RPM_MM_FABRIC_CLK] =		{ 29, 13, 10, 1 },
	[QCOM_RPM_DAYTONA_FABRIC_CLK] =		{ 30, 14, 11, 1 },
	[QCOM_RPM_SFPB_CLK] =			{ 31, 15, 12, 1 },
	[QCOM_RPM_CFPB_CLK] =			{ 32, 16, 13, 1 },
	[QCOM_RPM_MMFPB_CLK] =			{ 33, 17, 14, 1 },
	[QCOM_RPM_EBI1_CLK] =			{ 34, 18, 16, 1 },
	[QCOM_RPM_APPS_FABRIC_HALT] =		{ 35, 19, 18, 1 },
	[QCOM_RPM_APPS_FABRIC_MODE] =		{ 37, 20, 19, 1 },
	[QCOM_RPM_APPS_FABRIC_IOCTL] =		{ 40, 21, 20, 1 },
	[QCOM_RPM_APPS_FABRIC_ARB] =		{ 41, 22, 21, 12 },
	[QCOM_RPM_SYS_FABRIC_HALT] =		{ 53, 23, 22, 1 },
	[QCOM_RPM_SYS_FABRIC_MODE] =		{ 55, 24, 23, 1 },
	[QCOM_RPM_SYS_FABRIC_IOCTL] =		{ 58, 25, 24, 1 },
	[QCOM_RPM_SYS_FABRIC_ARB] =		{ 59, 26, 25, 29 },
	[QCOM_RPM_MM_FABRIC_HALT] =		{ 88, 27, 26, 1 },
	[QCOM_RPM_MM_FABRIC_MODE] =		{ 90, 28, 27, 1 },
	[QCOM_RPM_MM_FABRIC_IOCTL] =		{ 93, 29, 28, 1 },
	[QCOM_RPM_MM_FABRIC_ARB] =		{ 94, 30, 29, 23 },
	[QCOM_RPM_PM8921_SMPS1] =		{ 117, 31, 30, 2 },
	[QCOM_RPM_PM8921_SMPS2] =		{ 119, 33, 31, 2 },
	[QCOM_RPM_PM8921_SMPS3] =		{ 121, 35, 32, 2 },
	[QCOM_RPM_PM8921_SMPS4] =		{ 123, 37, 33, 2 },
	[QCOM_RPM_PM8921_SMPS5] =		{ 125, 39, 34, 2 },
	[QCOM_RPM_PM8921_SMPS6] =		{ 127, 41, 35, 2 },
	[QCOM_RPM_PM8921_SMPS7] =		{ 129, 43, 36, 2 },
	[QCOM_RPM_PM8921_SMPS8] =		{ 131, 45, 37, 2 },
	[QCOM_RPM_PM8921_LDO1] =		{ 133, 47, 38, 2 },
	[QCOM_RPM_PM8921_LDO2] =		{ 135, 49, 39, 2 },
	[QCOM_RPM_PM8921_LDO3] =		{ 137, 51, 40, 2 },
	[QCOM_RPM_PM8921_LDO4] =		{ 139, 53, 41, 2 },
	[QCOM_RPM_PM8921_LDO5] =		{ 141, 55, 42, 2 },
	[QCOM_RPM_PM8921_LDO6] =		{ 143, 57, 43, 2 },
	[QCOM_RPM_PM8921_LDO7] =		{ 145, 59, 44, 2 },
	[QCOM_RPM_PM8921_LDO8] =		{ 147, 61, 45, 2 },
	[QCOM_RPM_PM8921_LDO9] =		{ 149, 63, 46, 2 },
	[QCOM_RPM_PM8921_LDO10] =		{ 151, 65, 47, 2 },
	[QCOM_RPM_PM8921_LDO11] =		{ 153, 67, 48, 2 },
	[QCOM_RPM_PM8921_LDO12] =		{ 155, 69, 49, 2 },
	[QCOM_RPM_PM8921_LDO13] =		{ 157, 71, 50, 2 },
	[QCOM_RPM_PM8921_LDO14] =		{ 159, 73, 51, 2 },
	[QCOM_RPM_PM8921_LDO15] =		{ 161, 75, 52, 2 },
	[QCOM_RPM_PM8921_LDO16] =		{ 163, 77, 53, 2 },
	[QCOM_RPM_PM8921_LDO17] =		{ 165, 79, 54, 2 },
	[QCOM_RPM_PM8921_LDO18] =		{ 167, 81, 55, 2 },
	[QCOM_RPM_PM8921_LDO19] =		{ 169, 83, 56, 2 },
	[QCOM_RPM_PM8921_LDO20] =		{ 171, 85, 57, 2 },
	[QCOM_RPM_PM8921_LDO21] =		{ 173, 87, 58, 2 },
	[QCOM_RPM_PM8921_LDO22] =		{ 175, 89, 59, 2 },
	[QCOM_RPM_PM8921_LDO23] =		{ 177, 91, 60, 2 },
	[QCOM_RPM_PM8921_LDO24] =		{ 179, 93, 61, 2 },
	[QCOM_RPM_PM8921_LDO25] =		{ 181, 95, 62, 2 },
	[QCOM_RPM_PM8921_LDO26] =		{ 183, 97, 63, 2 },
	[QCOM_RPM_PM8921_LDO27] =		{ 185, 99, 64, 2 },
	[QCOM_RPM_PM8921_LDO28] =		{ 187, 101, 65, 2 },
	[QCOM_RPM_PM8921_LDO29] =		{ 189, 103, 66, 2 },
	[QCOM_RPM_PM8921_CLK1] =		{ 191, 105, 67, 2 },
	[QCOM_RPM_PM8921_CLK2] =		{ 193, 107, 68, 2 },
	[QCOM_RPM_PM8921_LVS1] =		{ 195, 109, 69, 1 },
	[QCOM_RPM_PM8921_LVS2] =		{ 196, 110, 70, 1 },
	[QCOM_RPM_PM8921_LVS3] =		{ 197, 111, 71, 1 },
	[QCOM_RPM_PM8921_LVS4] =		{ 198, 112, 72, 1 },
	[QCOM_RPM_PM8921_LVS5] =		{ 199, 113, 73, 1 },
	[QCOM_RPM_PM8921_LVS6] =		{ 200, 114, 74, 1 },
	[QCOM_RPM_PM8921_LVS7] =		{ 201, 115, 75, 1 },
	[QCOM_RPM_PM8921_NCP] =			{ 202, 116, 80, 2 },
	[QCOM_RPM_CXO_BUFFERS] =		{ 204, 118, 81, 1 },
	[QCOM_RPM_USB_OTG_SWITCH] =		{ 205, 119, 82, 1 },
	[QCOM_RPM_HDMI_SWITCH] =		{ 206, 120, 83, 1 },
	[QCOM_RPM_DDR_DMM] =			{ 207, 121, 84, 2 },
};

static const struct qcom_rpm_data msm8960_template = {
	.version = 3,
	.resource_table = msm8960_rpm_resource_table,
	.n_resources = ARRAY_SIZE(msm8960_rpm_resource_table),
	.req_ctx_off = 3,
	.req_sel_off = 11,
	.ack_ctx_off = 15,
	.ack_sel_off = 23,
	.req_sel_size = 4,
	.ack_sel_size = 7,
};

static const struct qcom_rpm_resource ipq806x_rpm_resource_table[] = {
	[QCOM_RPM_CXO_CLK] =			{ 25, 9, 5, 1 },
	[QCOM_RPM_PXO_CLK] =			{ 26, 10, 6, 1 },
	[QCOM_RPM_APPS_FABRIC_CLK] =		{ 27, 11, 8, 1 },
	[QCOM_RPM_SYS_FABRIC_CLK] =		{ 28, 12, 9, 1 },
	[QCOM_RPM_NSS_FABRIC_0_CLK] =		{ 29, 13, 10, 1 },
	[QCOM_RPM_DAYTONA_FABRIC_CLK] =		{ 30, 14, 11, 1 },
	[QCOM_RPM_SFPB_CLK] =			{ 31, 15, 12, 1 },
	[QCOM_RPM_CFPB_CLK] =			{ 32, 16, 13, 1 },
	[QCOM_RPM_NSS_FABRIC_1_CLK] =		{ 33, 17, 14, 1 },
	[QCOM_RPM_EBI1_CLK] =			{ 34, 18, 16, 1 },
	[QCOM_RPM_APPS_FABRIC_HALT] =		{ 35, 19, 18, 2 },
	[QCOM_RPM_APPS_FABRIC_MODE] =		{ 37, 20, 19, 3 },
	[QCOM_RPM_APPS_FABRIC_IOCTL] =		{ 40, 21, 20, 1 },
	[QCOM_RPM_APPS_FABRIC_ARB] =		{ 41, 22, 21, 12 },
	[QCOM_RPM_SYS_FABRIC_HALT] =		{ 53, 23, 22, 2 },
	[QCOM_RPM_SYS_FABRIC_MODE] =		{ 55, 24, 23, 3 },
	[QCOM_RPM_SYS_FABRIC_IOCTL] =		{ 58, 25, 24, 1 },
	[QCOM_RPM_SYS_FABRIC_ARB] =		{ 59, 26, 25, 30 },
	[QCOM_RPM_MM_FABRIC_HALT] =		{ 89, 27, 26, 2 },
	[QCOM_RPM_MM_FABRIC_MODE] =		{ 91, 28, 27, 3 },
	[QCOM_RPM_MM_FABRIC_IOCTL] =		{ 94, 29, 28, 1 },
	[QCOM_RPM_MM_FABRIC_ARB] =		{ 95, 30, 29, 2 },
	[QCOM_RPM_CXO_BUFFERS] =		{ 209, 33, 31, 1 },
	[QCOM_RPM_USB_OTG_SWITCH] =		{ 210, 34, 32, 1 },
	[QCOM_RPM_HDMI_SWITCH] =		{ 211, 35, 33, 1 },
	[QCOM_RPM_DDR_DMM] =			{ 212, 36, 34, 2 },
	[QCOM_RPM_VDDMIN_GPIO] =		{ 215, 40, 39, 1 },
	[QCOM_RPM_SMB208_S1a] =			{ 216, 41, 90, 2 },
	[QCOM_RPM_SMB208_S1b] =			{ 218, 43, 91, 2 },
	[QCOM_RPM_SMB208_S2a] =			{ 220, 45, 92, 2 },
	[QCOM_RPM_SMB208_S2b] =			{ 222, 47, 93, 2 },
};

static const struct qcom_rpm_data ipq806x_template = {
	.version = 3,
	.resource_table = ipq806x_rpm_resource_table,
	.n_resources = ARRAY_SIZE(ipq806x_rpm_resource_table),
	.req_ctx_off = 3,
	.req_sel_off = 11,
	.ack_ctx_off = 15,
	.ack_sel_off = 23,
	.req_sel_size = 4,
	.ack_sel_size = 7,
};

static const struct qcom_rpm_resource mdm9615_rpm_resource_table[] = {
	[QCOM_RPM_CXO_CLK] =			{ 25, 9, 5, 1 },
	[QCOM_RPM_SYS_FABRIC_CLK] =		{ 26, 10, 9, 1 },
	[QCOM_RPM_DAYTONA_FABRIC_CLK] =		{ 27, 11, 11, 1 },
	[QCOM_RPM_SFPB_CLK] =			{ 28, 12, 12, 1 },
	[QCOM_RPM_CFPB_CLK] =			{ 29, 13, 13, 1 },
	[QCOM_RPM_EBI1_CLK] =			{ 30, 14, 16, 1 },
	[QCOM_RPM_APPS_FABRIC_HALT] =		{ 31, 15, 22, 2 },
	[QCOM_RPM_APPS_FABRIC_MODE] =		{ 33, 16, 23, 3 },
	[QCOM_RPM_APPS_FABRIC_IOCTL] =		{ 36, 17, 24, 1 },
	[QCOM_RPM_APPS_FABRIC_ARB] =		{ 37, 18, 25, 27 },
	[QCOM_RPM_PM8018_SMPS1] =		{ 64, 19, 30, 2 },
	[QCOM_RPM_PM8018_SMPS2] =		{ 66, 21, 31, 2 },
	[QCOM_RPM_PM8018_SMPS3] =		{ 68, 23, 32, 2 },
	[QCOM_RPM_PM8018_SMPS4] =		{ 70, 25, 33, 2 },
	[QCOM_RPM_PM8018_SMPS5] =		{ 72, 27, 34, 2 },
	[QCOM_RPM_PM8018_LDO1] =		{ 74, 29, 35, 2 },
	[QCOM_RPM_PM8018_LDO2] =		{ 76, 31, 36, 2 },
	[QCOM_RPM_PM8018_LDO3] =		{ 78, 33, 37, 2 },
	[QCOM_RPM_PM8018_LDO4] =		{ 80, 35, 38, 2 },
	[QCOM_RPM_PM8018_LDO5] =		{ 82, 37, 39, 2 },
	[QCOM_RPM_PM8018_LDO6] =		{ 84, 39, 40, 2 },
	[QCOM_RPM_PM8018_LDO7] =		{ 86, 41, 41, 2 },
	[QCOM_RPM_PM8018_LDO8] =		{ 88, 43, 42, 2 },
	[QCOM_RPM_PM8018_LDO9] =		{ 90, 45, 43, 2 },
	[QCOM_RPM_PM8018_LDO10] =		{ 92, 47, 44, 2 },
	[QCOM_RPM_PM8018_LDO11] =		{ 94, 49, 45, 2 },
	[QCOM_RPM_PM8018_LDO12] =		{ 96, 51, 46, 2 },
	[QCOM_RPM_PM8018_LDO13] =		{ 98, 53, 47, 2 },
	[QCOM_RPM_PM8018_LDO14] =		{ 100, 55, 48, 2 },
	[QCOM_RPM_PM8018_LVS1] =		{ 102, 57, 49, 1 },
	[QCOM_RPM_PM8018_NCP] =			{ 103, 58, 80, 2 },
	[QCOM_RPM_CXO_BUFFERS] =		{ 105, 60, 81, 1 },
	[QCOM_RPM_USB_OTG_SWITCH] =		{ 106, 61, 82, 1 },
	[QCOM_RPM_HDMI_SWITCH] =		{ 107, 62, 83, 1 },
	[QCOM_RPM_VOLTAGE_CORNER] =		{ 109, 64, 87, 1 },
};

static const struct qcom_rpm_data mdm9615_template = {
	.version = 3,
	.resource_table = mdm9615_rpm_resource_table,
	.n_resources = ARRAY_SIZE(mdm9615_rpm_resource_table),
	.req_ctx_off = 3,
	.req_sel_off = 11,
	.ack_ctx_off = 15,
	.ack_sel_off = 23,
	.req_sel_size = 4,
	.ack_sel_size = 7,
};

static const struct of_device_id qcom_rpm_of_match[] = {
	{ .compatible = "qcom,rpm-apq8064", .data = &apq8064_template },
	{ .compatible = "qcom,rpm-msm8660", .data = &msm8660_template },
	{ .compatible = "qcom,rpm-msm8960", .data = &msm8960_template },
	{ .compatible = "qcom,rpm-ipq8064", .data = &ipq806x_template },
	{ .compatible = "qcom,rpm-mdm9615", .data = &mdm9615_template },
	{ }
};
MODULE_DEVICE_TABLE(of, qcom_rpm_of_match);

static const int v500_sleep_resources[] = {
	[V500_GDHS_PXO] = QCOM_RPM_PXO_CLK,
	[V500_GDHS_DIG] = QCOM_RPM_PM8921_SMPS3,
	[V500_GDHS_MEM] = QCOM_RPM_PM8921_LDO24,
	[V500_HSFS_CXO] = QCOM_RPM_CXO_CLK,
};

static int qcom_rpm_v500_sleep_index(struct qcom_rpm *rpm, int state,
				     const struct qcom_rpm_resource *res)
{
	int i;

	if (!rpm->v500_ipc_reg || state != QCOM_RPM_SLEEP_STATE)
		return -1;

	for (i = 0; i < ARRAY_SIZE(v500_sleep_resources); i++)
		if (res == &apq8064_rpm_resource_table[v500_sleep_resources[i]])
			return i;

	return -1;
}

static void qcom_rpm_v500_read_ack_words(struct qcom_rpm *rpm,
					 const struct qcom_rpm_resource *res,
					 u32 words[2])
{
	int i;

	for (i = 0; i < res->size; i++)
		words[i] = readl_relaxed(V500_RPM_ACK_REG(rpm, res->target_id + i));
}

enum qcom_rpm_v500_write_block {
	V500_WRITE_NOT_BLOCKED,
	V500_WRITE_BLOCK_OWNER,
	V500_WRITE_BLOCK_PENDING,
};

static void qcom_rpm_v500_witness_begin(struct qcom_rpm *rpm, int state,
				       int resource, size_t count, unsigned long caller,
				       struct qcom_rpm_v500_write_attempt *attempt)
{
	const struct qcom_rpm_data *data = rpm->data;
	unsigned long flags;

	*attempt = (struct qcom_rpm_v500_write_attempt) {
		.resource = resource,
		.state = state,
		.count = count,
		.target = ~0U,
		.selector = ~0U,
		.caller = caller,
	};
	if ((unsigned int)resource < data->n_resources) {
		const struct qcom_rpm_resource *res = &data->resource_table[resource];

		attempt->target = res->target_id;
		attempt->selector = res->select_id;
	}
	raw_spin_lock_irqsave(&rpm->v500_write_witness_lock, flags);
	attempt->cpu = smp_processor_id();
	attempt->generation = ++rpm->v500_write_witness.generation;
	rpm->v500_write_witness.last_attempt = *attempt;
	raw_spin_unlock_irqrestore(&rpm->v500_write_witness_lock, flags);
}

static void qcom_rpm_v500_witness_finish(struct qcom_rpm *rpm,
					const struct qcom_rpm_v500_write_attempt *attempt,
					enum qcom_rpm_v500_write_block blocked)
{
	struct qcom_rpm_v500_write_witness *witness = &rpm->v500_write_witness;
	unsigned long flags;

	raw_spin_lock_irqsave(&rpm->v500_write_witness_lock, flags);
	witness->finished++;
	if (blocked == V500_WRITE_BLOCK_OWNER)
		witness->blocked_by_owner++;
	if (blocked == V500_WRITE_BLOCK_PENDING)
		witness->blocked_by_pending++;
	if (blocked && attempt->generation > witness->last_blocked.generation) {
		witness->last_blocked = *attempt;
		witness->last_blocked_errno = blocked == V500_WRITE_BLOCK_OWNER ? -EBUSY : -EIO;
	}
	raw_spin_unlock_irqrestore(&rpm->v500_write_witness_lock, flags);
}

/**
 * qcom_rpm_v500_write_witness_snapshot() - read ordinary writer observations
 * @rpm: bound V500 RPM, with lifetime held by the platform consumer
 * @snapshot: receives a coherent software snapshot on success
 *
 * Valid with local IRQs enabled or disabled. A difference between generation
 * and finished counts calls still in progress. An invalid resource has no
 * target or selector, represented by all ones. No registers are accessed.
 */
int qcom_rpm_v500_write_witness_snapshot(struct qcom_rpm *rpm,
					 struct qcom_rpm_v500_write_witness *snapshot)
{
	unsigned long flags;

	if (!rpm || !snapshot)
		return -EINVAL;
	if (!rpm->v500_write_witness_enabled)
		return -EOPNOTSUPP;
	raw_spin_lock_irqsave(&rpm->v500_write_witness_lock, flags);
	*snapshot = rpm->v500_write_witness;
	raw_spin_unlock_irqrestore(&rpm->v500_write_witness_lock, flags);
	return 0;
}
EXPORT_SYMBOL_GPL(qcom_rpm_v500_write_witness_snapshot);

/* Any ordinary HLOS writer of an AWIFI VREF-sensitive rail keeps CXO until
 * a successful transaction to that rail plus the documented settling time.
 */
static u32 v500_vref_rail(int resource)
{
	switch (resource) {
	case QCOM_RPM_PM8921_LDO1: return BIT(0);
	case QCOM_RPM_PM8921_LDO2: return BIT(1);
	case QCOM_RPM_PM8921_LDO12: return BIT(2);
	case QCOM_RPM_PM8921_LDO18: return BIT(3);
	default: return 0;
	}
}

static int v500_rpm_write(struct qcom_rpm *rpm,
		   int state,
		   int resource,
		   u32 *buf, size_t count, bool gfx_halt)
{
	const struct qcom_rpm_resource *res;
	const struct qcom_rpm_data *data = rpm->data;
	u32 sel_mask[RPM_MAX_SEL_SIZE] = { 0 };
	struct qcom_rpm_v500_write_attempt attempt;
	enum qcom_rpm_v500_write_block blocked = V500_WRITE_NOT_BLOCKED;
	bool observe = rpm->v500_write_witness_enabled;
	int ipc_ret, left;
	int sleep_index;
	int ret = 0;
	int i;

	if (unlikely(observe))
		qcom_rpm_v500_witness_begin(rpm, state, resource, count, _RET_IP_, &attempt);

	if (WARN_ON(resource < 0 || resource >= data->n_resources)) {
		ret = -EINVAL;
		goto finish;
	}

	res = &data->resource_table[resource];
	if (WARN_ON(gfx_halt ? res->size != 1 || count != 2 : res->size != count)) {
		ret = -EINVAL;
		goto finish;
	}

	mutex_lock(&rpm->lock);
	if (READ_ONCE(rpm->v500_noirq_owner)) {
		blocked = V500_WRITE_BLOCK_OWNER;
		ret = -EBUSY;
		goto unlock;
	}
	if (READ_ONCE(rpm->v500_noirq_pending)) {
		blocked = V500_WRITE_BLOCK_PENDING;
		ret = -EIO;
		goto unlock;
	}
	/* This profile has no SLEEP buffer writer. Preserve any external
	 * SLEEP demand, including an incomplete or rejected transfer.
	 */
	if (state == QCOM_RPM_SLEEP_STATE && resource == QCOM_RPM_CXO_BUFFERS)
		rpm->v500_buffer_sleep_written = true;
	if (gfx_halt && (rpm->v500_noirq_faulted || rpm->v500_gfx_fault)) {
		ret = -EIO;
		goto unlock;
	}
	sleep_index = qcom_rpm_v500_sleep_index(rpm, state, res);
	if (sleep_index >= 0 && READ_ONCE(rpm->v500_stock_deferred)) {
		ret = -EIO;
		goto unlock;
	}

	for (i = 0; i < count; i++)
		writel_relaxed(buf[i], RPM_REQ_REG(rpm, res->target_id + i));

	bitmap_set((unsigned long *)sel_mask, res->select_id, 1);
	for (i = 0; i < rpm->data->req_sel_size; i++) {
		writel_relaxed(sel_mask[i],
			       RPM_CTRL_REG(rpm, rpm->data->req_sel_off + i));
	}

	writel_relaxed(BIT(state), RPM_CTRL_REG(rpm, rpm->data->req_ctx_off));

	reinit_completion(&rpm->ack);
	if (sleep_index >= 0) {
		rpm->v500_stock_hold &= ~BIT(sleep_index);
		rpm->v500_external_sleep |= BIT(sleep_index);
		rpm->v500_sleep_valid[sleep_index] = false;
		rpm->v500_sleep_generation++;
		rpm->v500_sleep_ack_exact = false;
		if (!rpm->v500_noirq_faulted)
			WRITE_ONCE(rpm->v500_sleep_ack_res, res);
	}
	if (gfx_halt) {
		rpm->v500_gfx_ack = false;
		WRITE_ONCE(rpm->v500_gfx_halt, true);
	}
	ipc_ret = regmap_write(rpm->ipc_regmap, rpm->ipc_offset, BIT(rpm->ipc_bit));
	if (rpm->v500_ipc_reg && ipc_ret)
		rpm->v500_noirq_faulted = true;

	left = wait_for_completion_timeout(&rpm->ack, RPM_REQUEST_TIMEOUT);
	if (!left) {
		if (rpm->v500_ipc_reg)
			rpm->v500_noirq_faulted = true;
		ret = -ETIMEDOUT;
	} else if (rpm->ack_status & RPM_REJECTED)
		ret = -EIO;

	if (gfx_halt) {
		WRITE_ONCE(rpm->v500_gfx_halt, false);
		if (ipc_ret || !rpm->v500_gfx_ack)
			ret = ret ?: -EIO;
		if (ret)
			rpm->v500_gfx_fault = true;
	}

	if (sleep_index >= 0) {
		WRITE_ONCE(rpm->v500_sleep_ack_res, NULL);
		if (!ret && !rpm->v500_noirq_faulted && rpm->v500_sleep_ack_exact &&
		    !memcmp(buf, rpm->v500_sleep_ack_words, count * sizeof(*buf))) {
			memcpy(rpm->v500_sleep_words[sleep_index], buf, count * sizeof(*buf));
			rpm->v500_sleep_valid[sleep_index] = true;
		}
	}

	if (rpm->v500_ipc_reg && state == QCOM_RPM_ACTIVE_STATE && v500_vref_rail(resource)) {
		if (ret || ipc_ret || rpm->v500_noirq_faulted)
			rpm->v500_vref_faults |= v500_vref_rail(resource);
		else {
			rpm->v500_vref_faults &= ~v500_vref_rail(resource);
			rpm->v500_vref_since = ktime_get_mono_fast_ns();
		}
	}
unlock:
	mutex_unlock(&rpm->lock);
finish:
	if (unlikely(observe))
		qcom_rpm_v500_witness_finish(rpm, &attempt, blocked);
	return ret;
}
int qcom_rpm_write(struct qcom_rpm *rpm, int state, int resource, u32 *buf, size_t count)
{
	return v500_rpm_write(rpm, state, resource, buf, count, false);
}
EXPORT_SYMBOL(qcom_rpm_write);

/* CCF aggregates all consumers of each normal and active-only branch.
 * Keep the active hardware request asserted after the last known consumer
 * releases it: several GCC/KPSS roots still bypass these branches.
 * The SLEEP subset is captured by the platform just before its batch.
 */
int qcom_rpm_v500_xo_branch(struct qcom_rpm *rpm, unsigned int id, bool enable)
{
	u32 word = 1;
	unsigned long flags;
	int resource, ret = 0;

	if (!rpm || rpm->data != &apq8064_template || id > RPM_CXO_A_CLK)
		return -EINVAL;
	resource = id <= RPM_PXO_A_CLK ? QCOM_RPM_PXO_CLK : QCOM_RPM_CXO_CLK;
	raw_spin_lock_irqsave(&rpm->v500_xo_lock, flags);
	if (rpm->v500_xo_changing & BIT(id)) {
		raw_spin_unlock_irqrestore(&rpm->v500_xo_lock, flags);
		return -EBUSY;
	}
	rpm->v500_xo_changing |= BIT(id);
	rpm->v500_xo_generation++;
	raw_spin_unlock_irqrestore(&rpm->v500_xo_lock, flags);

	if (enable)
		ret = qcom_rpm_write(rpm, QCOM_RPM_ACTIVE_STATE, resource, &word, 1);

	raw_spin_lock_irqsave(&rpm->v500_xo_lock, flags);
	if (!ret) {
		if (enable)
			rpm->v500_xo_branches |= BIT(id);
		else
			rpm->v500_xo_branches &= ~BIT(id);
	}
	rpm->v500_xo_changing &= ~BIT(id);
	rpm->v500_xo_generation++;
	raw_spin_unlock_irqrestore(&rpm->v500_xo_lock, flags);
	return ret;
}
EXPORT_SYMBOL_GPL(qcom_rpm_v500_xo_branch);

static int v500_xo_snapshot(struct qcom_rpm *rpm, u64 *generation, u32 *branches)
{
	unsigned long flags;
	int ret = 0;

	raw_spin_lock_irqsave(&rpm->v500_xo_lock, flags);
	if (rpm->v500_xo_changing)
		ret = -EBUSY;
	else {
		*generation = rpm->v500_xo_generation;
		*branches = rpm->v500_xo_branches;
	}
	raw_spin_unlock_irqrestore(&rpm->v500_xo_lock, flags);
	return ret;
}

static bool v500_xo_current(struct qcom_rpm *rpm, u64 expected)
{
	u64 generation;
	u32 branches;

	return !v500_xo_snapshot(rpm, &generation, &branches) && generation == expected;
}

static struct platform_device *qcom_rpm_v500_device(void)
{
	struct platform_device *pdev;
	struct device_node *node;

	if (!of_machine_is_compatible("lg,v500"))
		return ERR_PTR(-ENODEV);
	node = of_find_compatible_node(NULL, NULL, "qcom,rpm-apq8064");
	if (!node)
		return ERR_PTR(-ENODEV);
	pdev = of_find_device_by_node(node);
	of_node_put(node);

	return pdev ?: ERR_PTR(-EPROBE_DEFER);
}

/* Read all ACTIVE status words from the same APQ8064 firmware update.
 * On this firmware both rail words can be zero. Never use them as proof.
 */
int qcom_rpm_v500_krait_snapshot(u32 *dig, u32 *mem, u32 *khz)
{
	const struct qcom_rpm_resource *res = apq8064_rpm_resource_table;
	struct platform_device *pdev = qcom_rpm_v500_device();
	struct qcom_rpm *rpm;
	u32 seq, s3, l24, bus;
	int i, ret = -EAGAIN;

	if (IS_ERR(pdev))
		return PTR_ERR(pdev);
	if (!device_trylock(&pdev->dev))
		goto put;
	rpm = dev_get_drvdata(&pdev->dev);
	if (!pdev->dev.driver || !rpm || rpm->data != &apq8064_template) {
		ret = -ENODEV;
		goto unlock;
	}
	for (i = 0; i < 16; ++i) {
		seq = readl(RPM_STATUS_REG(rpm, 7));
		if (seq & 1)
			continue;
		s3 = readl(RPM_STATUS_REG(rpm, res[QCOM_RPM_PM8921_SMPS3].status_id));
		l24 = readl(RPM_STATUS_REG(rpm, res[QCOM_RPM_PM8921_LDO24].status_id));
		bus = readl(RPM_STATUS_REG(rpm, res[QCOM_RPM_EBI1_CLK].status_id));
		if (seq != readl(RPM_STATUS_REG(rpm, 7)))
			continue;
		*dig = s3 & V500_GDHS_RAIL_UV_MASK;
		*mem = l24 & V500_GDHS_RAIL_UV_MASK;
		*khz = bus;
		ret = 0;
		break;
	}
unlock:
	device_unlock(&pdev->dev);
put:
	put_device(&pdev->dev);
	return ret;
}
EXPORT_SYMBOL_GPL(qcom_rpm_v500_krait_snapshot);

/* APQ8064 RPM status IDs from LG rpm-8064.h. The sequence protects
 * all four clocks, the control word and the EBI channel ranges.
 */
int qcom_rpm_v500_fabric_status(struct qcom_rpm *rpm, u32 rate[4],
				u32 *ctl, bool *interleaved)
{
	static const u32 ids[] = { QCOM_RPM_APPS_FABRIC_CLK, QCOM_RPM_SYS_FABRIC_CLK,
				   QCOM_RPM_MM_FABRIC_CLK, QCOM_RPM_EBI1_CLK };
	u32 seq, i, j;

	if (!rpm || rpm->data != &apq8064_template)
		return -ENODEV;
	for (i = 0; i < 32; i++) {
		seq = readl(RPM_STATUS_REG(rpm, 7));
		if (seq & 1)
			continue;
		for (j = 0; j < ARRAY_SIZE(ids); j++)
			rate[j] = readl(RPM_STATUS_REG(rpm,
					apq8064_rpm_resource_table[ids[j]].status_id));
		if (ctl)
			*ctl = readl(RPM_STATUS_REG(rpm, 8));
		if (interleaved)
			*interleaved = !((readl(RPM_STATUS_REG(rpm, 129)) ^
					  readl(RPM_STATUS_REG(rpm, 130))) & 0xffff0000);
		if (seq == readl(RPM_STATUS_REG(rpm, 7)))
			return 0;
	}
	return -EAGAIN;
}
EXPORT_SYMBOL_GPL(qcom_rpm_v500_fabric_status);

int qcom_rpm_v500_fabric_mt(struct qcom_rpm *rpm)
{
	u32 ctl, rates[4];
	int ret = qcom_rpm_v500_fabric_status(rpm, rates, &ctl, NULL);

	if (ret || !of_machine_is_compatible("lg,v500"))
		return ret ?: -ENODEV;
	/* LG MSM_RPMRS_MASK_RPM_CTL_MULTI_TIER. Preserve CPU_HALT. */
	ctl |= BIT(1);
	return qcom_rpm_write(rpm, QCOM_RPM_ACTIVE_STATE, V500_APQ8064_RPM_CTL, &ctl, 1);
}
EXPORT_SYMBOL_GPL(qcom_rpm_v500_fabric_mt);

int qcom_rpm_v500_mm_fabric_halt(u32 mask, bool halt)
{
	struct platform_device *pdev;
	struct qcom_rpm *rpm;
	u32 words[] = { halt ? mask : 0, mask };
	int ret = -ENODEV;

	if (mask != (BIT(2) | BIT(4)))
		return -EINVAL;
	pdev = qcom_rpm_v500_device();
	if (IS_ERR(pdev))
		return PTR_ERR(pdev);
	device_lock(&pdev->dev);
	rpm = dev_get_drvdata(&pdev->dev);
	if (pdev->dev.driver && rpm && rpm->data == &apq8064_template)
		ret = v500_rpm_write(rpm, QCOM_RPM_ACTIVE_STATE, QCOM_RPM_MM_FABRIC_HALT,
				    words, ARRAY_SIZE(words), true);
	device_unlock(&pdev->dev);
	put_device(&pdev->dev);
	return ret;
}
EXPORT_SYMBOL_GPL(qcom_rpm_v500_mm_fabric_halt);

static int qcom_rpm_v500_clock_rate(unsigned int id, unsigned long *rate)
{
	const struct qcom_rpm_resource *res = &apq8064_rpm_resource_table[id];
	struct platform_device *pdev;
	struct qcom_rpm *rpm;
	u32 first, last, khz;
	unsigned long hz;
	int ret = -EPROBE_DEFER;
	int i;

	pdev = qcom_rpm_v500_device();
	if (IS_ERR(pdev))
		return PTR_ERR(pdev);
	device_lock(&pdev->dev);
	rpm = dev_get_drvdata(&pdev->dev);
	if (!pdev->dev.driver || !rpm || rpm->data != &apq8064_template)
		goto unlock;

	/* A stable even sequence is the APQ8064 RPM firmware snapshot. */
	ret = -EBUSY;
	for (i = 0; i < 3; i++) {
		first = readl(RPM_STATUS_REG(rpm, 7));
		khz = readl(RPM_STATUS_REG(rpm, res->status_id));
		last = readl(RPM_STATUS_REG(rpm, 7));
		if (first == last && !(first & 1)) {
			if (check_mul_overflow((unsigned long)khz, 1000UL, &hz)) {
				ret = -ERANGE;
				break;
			}
			*rate = hz;
			ret = 0;
			break;
		}
	}
unlock:
	device_unlock(&pdev->dev);
	put_device(&pdev->dev);
	return ret;
}

int qcom_rpm_v500_ebi1_rate(unsigned long *rate)
{
	return qcom_rpm_v500_clock_rate(QCOM_RPM_EBI1_CLK, rate);
}
EXPORT_SYMBOL_GPL(qcom_rpm_v500_ebi1_rate);

int qcom_rpm_v500_daytona_rate(unsigned long *rate)
{
	return qcom_rpm_v500_clock_rate(QCOM_RPM_DAYTONA_FABRIC_CLK, rate);
}
EXPORT_SYMBOL_GPL(qcom_rpm_v500_daytona_rate);

static bool qcom_rpm_v500_noirq_ack_matches(struct qcom_rpm *rpm, u32 ctx)
{
	int i;

	if ((ctx & ~RPM_REJECTED) != BIT(QCOM_RPM_SLEEP_STATE))
		return false;

	for (i = 0; i < rpm->data->ack_sel_size; i++) {
		u32 sel = readl_relaxed(RPM_CTRL_REG(rpm, rpm->data->ack_sel_off + i));

		if (sel != rpm->v500_noirq_selection[i])
			return false;
	}
	return true;
}

static void qcom_rpm_clear_ack(struct qcom_rpm *rpm)
{
	int i;

	for (i = 0; i < rpm->data->ack_sel_size; i++)
		writel_relaxed(0, RPM_CTRL_REG(rpm, rpm->data->ack_sel_off + i));
	writel(0, RPM_CTRL_REG(rpm, rpm->data->ack_ctx_off));
}

static void qcom_rpm_v500_record_sleep_ack(struct qcom_rpm *rpm, u32 ack)
{
	const struct qcom_rpm_resource *res = READ_ONCE(rpm->v500_sleep_ack_res);
	int i;

	if (!res || ack != BIT(QCOM_RPM_SLEEP_STATE))
		return;

	for (i = 0; i < rpm->data->ack_sel_size; i++) {
		u32 expected = i == res->select_id / 32 ? BIT(res->select_id % 32) : 0;

		if (readl_relaxed(RPM_CTRL_REG(rpm, rpm->data->ack_sel_off + i)) != expected)
			return;
	}
	qcom_rpm_v500_read_ack_words(rpm, res, rpm->v500_sleep_ack_words);
	rpm->v500_sleep_ack_exact = true;
}

static irqreturn_t qcom_rpm_ack_interrupt(int irq, void *dev)
{
	struct qcom_rpm *rpm = dev;
	u32 ack;

	if (unlikely(READ_ONCE(rpm->v500_noirq_pending))) {
		bool matched;

		ack = readl(RPM_CTRL_REG(rpm, rpm->data->ack_ctx_off));
		matched = qcom_rpm_v500_noirq_ack_matches(rpm, ack);
		qcom_rpm_clear_ack(rpm);
		/* A late noirq ACK must never complete an ordinary writer. */
		mb();
		if (matched) {
			WRITE_ONCE(rpm->v500_noirq_pending, false);
			if (READ_ONCE(rpm->v500_stock_deferred) &&
			    !READ_ONCE(rpm->v500_stock_stopping))
				mod_delayed_work(system_wq, &rpm->v500_stock_recovery, 0);
		}
		return IRQ_HANDLED;
	}

	ack = readl_relaxed(RPM_CTRL_REG(rpm, rpm->data->ack_ctx_off));
	if (rpm->v500_ipc_reg && !ack)
		return IRQ_HANDLED;
	if (READ_ONCE(rpm->v500_gfx_halt) && ack == BIT(QCOM_RPM_ACTIVE_STATE)) {
		int i;
		for (i = 0; i < rpm->data->ack_sel_size; i++)
			if (readl_relaxed(RPM_CTRL_REG(rpm, rpm->data->ack_sel_off + i)) !=
			    (i == 0 ? BIT(26) : 0))
				break;
		rpm->v500_gfx_ack = i == rpm->data->ack_sel_size;
	}
	qcom_rpm_v500_record_sleep_ack(rpm, ack);
	qcom_rpm_clear_ack(rpm);

	if (ack & RPM_NOTIFICATION) {
		dev_warn(rpm->dev, "ignoring notification!\n");
	} else {
		rpm->ack_status = ack;
		complete(&rpm->ack);
	}

	return IRQ_HANDLED;
}

static irqreturn_t qcom_rpm_err_interrupt(int irq, void *dev)
{
	struct qcom_rpm *rpm = dev;

	regmap_write(rpm->ipc_regmap, rpm->ipc_offset, BIT(rpm->ipc_bit));
	dev_err(rpm->dev, "RPM triggered fatal error\n");

	return IRQ_HANDLED;
}

/* Acknowledge only a transaction whose GIC edge and shared-memory ACK
 * both match. The RPM wire protocol has no transaction sequence number.
 */
static bool qcom_rpm_v500_batch_ack_words_match(struct qcom_rpm *rpm,
					       const u32 votes[][2])
{
	int i;

	for (i = 0; i < ARRAY_SIZE(v500_sleep_resources); i++) {
		const struct qcom_rpm_resource *res =
			&apq8064_rpm_resource_table[v500_sleep_resources[i]];
		u32 ack_words[2];
		u32 selected = rpm->v500_noirq_selection[res->select_id / 32];

		if (!(selected & BIT(res->select_id % 32)))
			continue;
		qcom_rpm_v500_read_ack_words(rpm, res, ack_words);
		if (memcmp(ack_words, votes[i], res->size * sizeof(u32)))
			return false;
	}
	return true;
}

static int qcom_rpm_v500_noirq_poll(struct qcom_rpm *rpm, const u32 votes[][2])
{
	int remaining;

	for (remaining = V500_RPM_NOIRQ_POLL_US; remaining > 0; remaining--) {
		bool pending, matched, payload_ok = true;
		u32 ctx;
		int ret;

		ret = irq_get_irqchip_state(rpm->irq_err, IRQCHIP_STATE_PENDING, &pending);
		if (ret)
			return ret;
		/* Let the existing error IRQ handler report and acknowledge this. */
		if (pending)
			return -EIO;

		ret = irq_get_irqchip_state(rpm->irq_ack, IRQCHIP_STATE_PENDING, &pending);
		if (ret)
			return ret;
		if (pending) {
			rmb(); /* Order GIC pending before the mailbox read. */
			ctx = readl(RPM_CTRL_REG(rpm, rpm->data->ack_ctx_off));
			matched = qcom_rpm_v500_noirq_ack_matches(rpm, ctx);
			if (matched && votes && !(ctx & RPM_REJECTED))
				payload_ok = qcom_rpm_v500_batch_ack_words_match(rpm, votes);
			qcom_rpm_clear_ack(rpm);
			/* Publish the mailbox clear before clearing the GIC edge. */
			mb();
			if (matched)
				WRITE_ONCE(rpm->v500_noirq_pending, false);
			ret = irq_set_irqchip_state(rpm->irq_ack, IRQCHIP_STATE_PENDING, false);
			if (ret)
				return ret;
			if (matched) {
				if (ctx & RPM_REJECTED)
					return -EIO;
				return payload_ok ? 0 : -EPROTO;
			}
		}

		/* timekeeping is suspended here, so use a finite delay loop. */
		udelay(1);
	}

	return -ETIMEDOUT;
}

static bool qcom_rpm_v500_noirq_quiet_irq(int irq)
{
	bool masked, pending;

	return !irq_get_irqchip_state(irq, IRQCHIP_STATE_MASKED, &masked) && masked &&
		!irq_get_irqchip_state(irq, IRQCHIP_STATE_PENDING, &pending) && !pending;
}

/* These two dedicated GIC SPIs have no bus lock and no threaded handlers.
 * CPU0 is the sole running CPU and local IRQs stay disabled until release.
 * Preserve the exact pre-entry hardware mask, including a wake-enabled SPI.
 */
static int v500_stock_restore_irq_masks(struct qcom_rpm *rpm)
{
	const int irqs[] = { rpm->irq_ack, rpm->irq_err };
	int i, ret = 0;

	for (i = 0; i < ARRAY_SIZE(irqs); i++) {
		int err;

		if (!(rpm->v500_stock_irq_unmask & BIT(i)))
			continue;
		err = irq_set_irqchip_state(irqs[i], IRQCHIP_STATE_MASKED, false);
		if (err) {
			ret = err;
			continue;
		}
		rpm->v500_stock_irq_unmask &= ~BIT(i);
	}
	return ret;
}

int qcom_rpm_v500_stock_acquire_atomic(struct qcom_rpm *rpm)
{
	struct qcom_rpm_v500_write_witness witness;
	int i, ret;

	if (!rpm || !rpm->v500_ipc_reg || !v500_hsfs)
		return -EOPNOTSUPP;
	if (!irqs_disabled() || smp_processor_id() || num_online_cpus() != 1)
		return -EPERM;
	if (rpm->v500_noirq_faulted || rpm->v500_noirq_pending)
		return -EIO;
	if (rpm->v500_noirq_owner || mutex_is_locked(&rpm->lock))
		return -EBUSY;
	ret = qcom_rpm_v500_write_witness_snapshot(rpm, &witness);
	if (ret)
		return ret;
	if (witness.generation != witness.finished || rpm->v500_hsfs_receipt.cookie ||
	    rpm->v500_gdhs_restore || readl(RPM_CTRL_REG(rpm, rpm->data->ack_ctx_off)))
		return -EBUSY;

	for (i = 0; i < 2; i++) {
		int irq = i ? rpm->irq_err : rpm->irq_ack;
		bool masked, active;

		ret = irq_get_irqchip_state(irq, IRQCHIP_STATE_ACTIVE, &active);
		if (ret || active) {
			ret = ret ?: -EBUSY;
			goto unwind;
		}
		ret = irq_get_irqchip_state(irq, IRQCHIP_STATE_MASKED, &masked);
		if (ret)
			goto unwind;
		if (!masked) {
			ret = irq_set_irqchip_state(irq, IRQCHIP_STATE_MASKED, true);
			if (ret)
				goto unwind;
			rpm->v500_stock_irq_unmask |= BIT(i);
		}
		if (!qcom_rpm_v500_noirq_quiet_irq(irq)) {
			ret = -EBUSY;
			goto unwind;
		}
	}
	WRITE_ONCE(rpm->v500_noirq_owner, current);
	rpm->v500_stock_atomic = true;
	return 0;

unwind:
	if (v500_stock_restore_irq_masks(rpm))
		rpm->v500_noirq_faulted = true;
	return ret;
}
EXPORT_SYMBOL_GPL(qcom_rpm_v500_stock_acquire_atomic);

/**
 * qcom_rpm_v500_noirq_acquire() - acquire the V500 mailbox after device noirq
 * @rpm: bound V500 RPM supplier, lifetime held by the platform consumer
 *
 * Run in PM process context with local IRQs enabled. An in-flight ordinary
 * transaction aborts this suspend attempt instead of waiting for its IRQ.
 * Every successful acquisition must be paired with release by this task.
 */
static int v500_rpm_acquire(struct qcom_rpm *rpm, bool recover)
{
	int ret = -EBUSY;

	if (!rpm || !rpm->v500_ipc_reg)
		return -ENODEV;
	if (WARN_ON_ONCE(irqs_disabled()))
		return -EINVAL;
	if (!mutex_trylock(&rpm->lock))
		return -EBUSY;

	if ((!recover && rpm->v500_noirq_faulted) || READ_ONCE(rpm->v500_noirq_pending)) {
		ret = -EIO;
		goto unlock;
	}
	if (rpm->v500_noirq_owner)
		goto unlock;

	/*
	 * Both lines are dedicated, unlazy GIC SPIs. Use nested IRQ core
	 * disables to preserve the suspend core's own nesting and wake flags.
	 */
	disable_irq_nosync(rpm->irq_ack);
	disable_irq_nosync(rpm->irq_err);
	if (!synchronize_hardirq(rpm->irq_ack) || !synchronize_hardirq(rpm->irq_err) ||
	    !qcom_rpm_v500_noirq_quiet_irq(rpm->irq_ack) ||
	    !qcom_rpm_v500_noirq_quiet_irq(rpm->irq_err) ||
	    readl(RPM_CTRL_REG(rpm, rpm->data->ack_ctx_off)))
		goto enable_irqs;

	WRITE_ONCE(rpm->v500_noirq_owner, current);
	ret = 0;
	goto unlock;

enable_irqs:
	enable_irq(rpm->irq_err);
	enable_irq(rpm->irq_ack);
unlock:
	mutex_unlock(&rpm->lock);
	return ret;
}

int qcom_rpm_v500_noirq_acquire(struct qcom_rpm *rpm)
{
	return v500_rpm_acquire(rpm, false);
}
EXPORT_SYMBOL_GPL(qcom_rpm_v500_noirq_acquire);

static int qcom_rpm_v500_noirq_check(struct qcom_rpm *rpm, bool restore)
{
	if (!rpm || READ_ONCE(rpm->v500_noirq_owner) != current)
		return -EPERM;
	if (WARN_ON_ONCE(!irqs_disabled()))
		return -EINVAL;
	if ((!restore && READ_ONCE(rpm->v500_noirq_faulted)) ||
	    READ_ONCE(rpm->v500_noirq_pending))
		return -EIO;
	if (!qcom_rpm_v500_noirq_quiet_irq(rpm->irq_ack) ||
	    !qcom_rpm_v500_noirq_quiet_irq(rpm->irq_err) ||
	    readl(RPM_CTRL_REG(rpm, rpm->data->ack_ctx_off)))
		return -EBUSY;

	return 0;
}

static int qcom_rpm_v500_noirq_send_sleep(struct qcom_rpm *rpm, bool timer,
					  const u32 votes[][2], u32 vote_mask)
{
	int i, j, ret;

	memset(rpm->v500_noirq_selection, 0, sizeof(rpm->v500_noirq_selection));
	if (timer) {
		writel_relaxed(0, RPM_REQ_REG(rpm, V500_RPM_TRIGGER_TIMED_TO));
		writel_relaxed(0, RPM_REQ_REG(rpm, V500_RPM_TRIGGER_TIMED_SCLK));
		rpm->v500_noirq_selection[0] = V500_RPM_TRIGGER_TIMED_SEL;
	}
	if (votes) {
		for (i = 0; i < ARRAY_SIZE(v500_sleep_resources); i++) {
			const struct qcom_rpm_resource *res =
				&apq8064_rpm_resource_table[v500_sleep_resources[i]];

			if (!(vote_mask & BIT(i)))
				continue;
			for (j = 0; j < res->size; j++)
				writel_relaxed(votes[i][j], RPM_REQ_REG(rpm, res->target_id + j));
			rpm->v500_noirq_selection[res->select_id / 32] |= BIT(res->select_id % 32);
		}
	}
	for (i = 0; i < rpm->data->req_sel_size; i++)
		writel_relaxed(rpm->v500_noirq_selection[i],
			       RPM_CTRL_REG(rpm, rpm->data->req_sel_off + i));
	writel_relaxed(BIT(QCOM_RPM_SLEEP_STATE),
		       RPM_CTRL_REG(rpm, rpm->data->req_ctx_off));

	WRITE_ONCE(rpm->v500_noirq_pending, true);
	/* The ordered IPC write publishes the preceding message RAM writes. */
	writel(BIT(rpm->ipc_bit), rpm->v500_ipc_reg);
	ret = qcom_rpm_v500_noirq_poll(rpm, votes);
	if (ret)
		WRITE_ONCE(rpm->v500_noirq_faulted, true);
	return ret;
}

/**
 * qcom_rpm_v500_noirq_prepare_sleep() - stage the normal LG suspend timer
 * @rpm: V500 RPM supplier acquired by the current PM task
 *
 * Run with local IRQs off. This stages only the legacy timed-trigger request
 * with no override. Use the guarded GDHS operation for actual power collapse.
 */
int qcom_rpm_v500_noirq_prepare_sleep(struct qcom_rpm *rpm)
{
	int ret = qcom_rpm_v500_noirq_check(rpm, false);

	if (ret)
		return ret;
	if (rpm->v500_gdhs_restore || rpm->v500_hsfs_receipt.cookie)
		return -EBUSY;
	return qcom_rpm_v500_noirq_send_sleep(rpm, true, NULL, 0);
}
EXPORT_SYMBOL_GPL(qcom_rpm_v500_noirq_prepare_sleep);

static int qcom_rpm_v500_gdhs_floor(u32 *word, u32 min_uv, u32 floor_uv)
{
	u32 uv = *word & V500_GDHS_RAIL_UV_MASK;

	/* Require a restorable baseline within AWIFI's board limits. */
	if (uv < min_uv || uv > V500_GDHS_MAX_UV)
		return -ERANGE;

	*word = (*word & ~V500_GDHS_RAIL_UV_MASK) | max(uv, floor_uv);
	return 0;
}

/**
 * qcom_rpm_v500_noirq_prepare_gdhs() - request PXO-on GDHS sleep floors
 * @rpm: V500 RPM supplier acquired by the current PM task
 *
 * Run with local IRQs off. All three HLOS sleep votes must have a known
 * explicit baseline. Their acknowledged non-voltage fields are retained.
 * No transfer is attempted for a missing or out-of-range baseline.
 */
int qcom_rpm_v500_noirq_prepare_gdhs(struct qcom_rpm *rpm)
{
	u32 votes[V500_GDHS_NUM_VOTES][2];
	int i, ret;

	ret = qcom_rpm_v500_noirq_check(rpm, false);
	if (ret)
		return ret;
	if (rpm->v500_gdhs_restore || rpm->v500_hsfs_receipt.cookie)
		return -EBUSY;

	for (i = 0; i < V500_GDHS_NUM_VOTES; i++)
		if (!rpm->v500_sleep_valid[i])
			return -ENODATA;

	memcpy(votes, rpm->v500_sleep_words, sizeof(votes));
	if ((votes[V500_GDHS_MEM][0] & V500_GDHS_RAIL_UV_MASK) <
	    (votes[V500_GDHS_DIG][0] & V500_GDHS_RAIL_UV_MASK))
		return -ERANGE;
	if (votes[V500_GDHS_PXO][0] > V500_GDHS_PXO_ON)
		return -ERANGE;
	votes[V500_GDHS_PXO][0] = V500_GDHS_PXO_ON;

	ret = qcom_rpm_v500_gdhs_floor(&votes[V500_GDHS_DIG][0],
				      V500_GDHS_DIG_MIN_UV, V500_GDHS_DIG_ACTIVE_UV);
	if (!ret)
		ret = qcom_rpm_v500_gdhs_floor(&votes[V500_GDHS_MEM][0],
					      V500_GDHS_MEM_MIN_UV, V500_GDHS_MEM_ACTIVE_UV);
	if (ret)
		return ret;

	if ((votes[V500_GDHS_MEM][0] & V500_GDHS_RAIL_UV_MASK) <
	    (votes[V500_GDHS_DIG][0] & V500_GDHS_RAIL_UV_MASK))
		return -ERANGE;

	if (!memcmp(votes, rpm->v500_sleep_words, sizeof(votes)))
		return qcom_rpm_v500_noirq_send_sleep(rpm, true, NULL, 0);

	/* A failed ACK can still mean firmware applied the new words. */
	rpm->v500_gdhs_restore = true;
	return qcom_rpm_v500_noirq_send_sleep(rpm, true, votes, V500_GDHS_MASK);
}
EXPORT_SYMBOL_GPL(qcom_rpm_v500_noirq_prepare_gdhs);

/**
 * qcom_rpm_v500_noirq_restore_gdhs() - restore the acknowledged HLOS votes
 * @rpm: V500 RPM supplier acquired by the current PM task
 *
 * Run with local IRQs off after returning from or aborting the SAW entry.
 * The lease holder must still call release, which makes a final bounded
 * rollback attempt if an ACK arrived late.
 */
int qcom_rpm_v500_noirq_restore_gdhs(struct qcom_rpm *rpm)
{
	int ret;

	if (!rpm || READ_ONCE(rpm->v500_noirq_owner) != current)
		return -EPERM;
	if (!rpm->v500_gdhs_restore)
		return 0;

	ret = qcom_rpm_v500_noirq_check(rpm, true);
	if (ret)
		return ret;

	ret = qcom_rpm_v500_noirq_send_sleep(rpm, false, rpm->v500_sleep_words, V500_GDHS_MASK);
	if (!ret)
		rpm->v500_gdhs_restore = false;
	return ret;
}
EXPORT_SYMBOL_GPL(qcom_rpm_v500_noirq_restore_gdhs);

static int qcom_rpm_v500_hsfs_validate(const u32 votes[][2])
{
	u32 dig = votes[V500_GDHS_DIG][0] & V500_GDHS_RAIL_UV_MASK;
	u32 mem = votes[V500_GDHS_MEM][0] & V500_GDHS_RAIL_UV_MASK;

	if (votes[V500_GDHS_PXO][0] > 1 || votes[V500_HSFS_CXO][0] > 1)
		return -ERANGE;
	if (dig < V500_GDHS_DIG_MIN_UV || dig > V500_GDHS_MAX_UV ||
	    mem < V500_GDHS_MEM_MIN_UV || mem > V500_GDHS_MAX_UV || mem < dig ||
	    dig % 12500 || mem % 12500)
		return -ERANGE;
	return 0;
}

static int qcom_rpm_v500_hsfs_check_baseline(struct qcom_rpm *rpm)
{
	int i;

	for (i = 0; i < V500_HSFS_NUM_VOTES; i++)
		if (!rpm->v500_sleep_valid[i])
			return -ENODATA;
	return qcom_rpm_v500_hsfs_validate(rpm->v500_sleep_words);
}

/**
 * qcom_rpm_v500_hsfs_baseline() - read previously acknowledged HLOS SLEEP votes
 * @rpm: bound V500 RPM, held by the platform consumer
 * @votes: complete prior words on success
 * @generation: firmware vote generation to pass to the prepare operation
 *
 * Called in process context with IRQs enabled, before acquiring the polled
 * mailbox. These are ordinary exact ACKs, never derived from RPM STATUS.
 */
int qcom_rpm_v500_hsfs_baseline(struct qcom_rpm *rpm,
				struct qcom_rpm_v500_hsfs_votes *votes, u64 *generation)
{
	int ret = -EBUSY;

	if (!rpm || !votes || !generation)
		return -EINVAL;
	if (!v500_hsfs || !rpm->v500_ipc_reg)
		return -EOPNOTSUPP;
	if (WARN_ON_ONCE(irqs_disabled()))
		return -EINVAL;
	if (!mutex_trylock(&rpm->lock))
		return -EBUSY;
	if (rpm->v500_noirq_owner || READ_ONCE(rpm->v500_noirq_pending))
		goto unlock;
	if (rpm->v500_noirq_faulted) {
		ret = -EIO;
		goto unlock;
	}
	ret = qcom_rpm_v500_hsfs_check_baseline(rpm);
	if (!ret)
		ret = v500_xo_snapshot(rpm, &votes->xo_generation, &votes->xo_branches);
	if (!ret) {
		votes->pxo = rpm->v500_sleep_words[V500_GDHS_PXO][0];
		votes->cxo = rpm->v500_sleep_words[V500_HSFS_CXO][0];
		memcpy(votes->dig, rpm->v500_sleep_words[V500_GDHS_DIG], sizeof(votes->dig));
		memcpy(votes->mem, rpm->v500_sleep_words[V500_GDHS_MEM], sizeof(votes->mem));
		*generation = rpm->v500_sleep_generation;
		votes->stock_hold = rpm->v500_stock_hold;
	}
unlock:
	mutex_unlock(&rpm->lock);
	return ret;
}
EXPORT_SYMBOL_GPL(qcom_rpm_v500_hsfs_baseline);

static bool v500_stock_caps_match(struct qcom_rpm *rpm)
{
	const char * const names[] = { "s3", "l24" };
	struct device_node *bank, *rail;
	int i;

	bank = of_get_child_by_name(rpm->dev->of_node, "regulators");
	if (!bank)
		return false;
	for (i = 0; i < ARRAY_SIZE(names); i++) {
		u32 minimum, maximum;
		bool valid;

		rail = of_get_child_by_name(bank, names[i]);
		valid = rail && of_device_is_available(rail) &&
			!of_property_read_u32(rail, "regulator-min-microvolt", &minimum) &&
			!of_property_read_u32(rail, "regulator-max-microvolt", &maximum) &&
			minimum > 0 && minimum <= maximum && maximum == 1150000;
		of_node_put(rail);
		if (!valid)
			break;
	}
	of_node_put(bank);
	return i == ARRAY_SIZE(names) && !IS_ENABLED(CONFIG_OF_OVERLAY);
}

/* Establish this board's normal, conservative HLOS SLEEP requests. A
 * resource claimed by another provider can only enter via its exact ACK.
 * The high rail and oscillator votes are deliberate new requests, never
 * interpreted as a readback of firmware's preboot state.
 */
int qcom_rpm_v500_stock_baseline(struct qcom_rpm *rpm)
{
	struct v500_sleep_rail_words dig, mem;
	u32 words[V500_HSFS_NUM_VOTES][2] = {};
	unsigned long flags;
	u32 missing = 0;
	int i, ret;

	if (!rpm || !v500_hsfs || !rpm->v500_ipc_reg)
		return -EOPNOTSUPP;
	if (!v500_stock_caps_match(rpm))
		return -ERANGE;
	ret = v500_pm8921_encode_awifi_sleep(V500_SLEEP_DIG, 1150000, &dig);
	if (ret)
		return ret;
	ret = v500_pm8921_encode_awifi_sleep(V500_SLEEP_MEM, 1150000, &mem);
	if (ret)
		return ret;
	ret = qcom_rpm_v500_noirq_acquire(rpm);
	if (ret)
		return ret;
	for (i = 0; i < V500_HSFS_NUM_VOTES; i++)
		if (!rpm->v500_sleep_valid[i])
			missing |= BIT(i);
	if (missing & rpm->v500_external_sleep) {
		ret = -ENODATA;
		goto out;
	}
	if (!missing)
		goto validate;

	words[V500_GDHS_PXO][0] = words[V500_HSFS_CXO][0] = 1;
	memcpy(words[V500_GDHS_DIG], dig.words, sizeof(dig.words));
	memcpy(words[V500_GDHS_MEM], mem.words, sizeof(mem.words));
	local_irq_save(flags);
	ret = qcom_rpm_v500_noirq_check(rpm, false);
	if (!ret)
		ret = qcom_rpm_v500_noirq_send_sleep(rpm, false, words, missing);
	local_irq_restore(flags);
	if (ret)
		goto out;
	for (i = 0; i < V500_HSFS_NUM_VOTES; i++) {
		if (!(missing & BIT(i)))
			continue;
		memcpy(rpm->v500_sleep_words[i], words[i], sizeof(words[i]));
		rpm->v500_sleep_valid[i] = true;
	}
	rpm->v500_stock_hold |= missing;
	rpm->v500_sleep_generation++;
validate:
	ret = qcom_rpm_v500_hsfs_check_baseline(rpm);
	if (!ret)
		rpm->v500_stock_caps = true;
out:
	qcom_rpm_v500_noirq_release(rpm);
	return ret;
}
EXPORT_SYMBOL_GPL(qcom_rpm_v500_stock_baseline);

static const char *v500_cxo_veto(struct qcom_rpm *rpm)
{
	const char *reason;

	if (!irqs_disabled() || smp_processor_id() || num_online_cpus() != 1 ||
	    rpm->data != &apq8064_template || READ_ONCE(rpm->v500_noirq_owner) != current)
		return "rpm-noirq-owner";
	if (rpm->v500_buffer_sleep_written || !rpm->v500_sleep_valid[V500_HSFS_CXO] ||
	    (!(rpm->v500_stock_hold & BIT(V500_HSFS_CXO)) && rpm->v500_sleep_words[V500_HSFS_CXO][0]))
		return "external-sleep-floor";
	if (rpm->v500_vref_faults || (rpm->v500_vref_since &&
	    ktime_get_mono_fast_ns() - rpm->v500_vref_since < 4 * NSEC_PER_MSEC))
		return "pm8921-vref";
	if (rpm->v500_xo_branches & BIT(RPM_CXO_CLK))
		return "normal-cxo-branch";
	reason = v500_rpmcc_hsfs_cxo_veto(rpm);
	if (reason)
		return reason;
	if (!v500_gcc_hsfs_cxo_ready())
		return "gcc-gp";

	return NULL;
}

/* APQ8064 data sheet 10.9.1.2 and Documentation/arm/msm/rpm.txt:
 * RPM aggregates the independent votes of all masters. The AP's own
 * SLEEP vote does not duplicate a remote master's resource requests.
 * Preserve the observed master bitmaps and aggregate buffer status for
 * correlation with firmware XO-shutdown/vdd-min residency after resume.
 */
static void v500_trace_rpm_master_status(struct qcom_rpm *rpm)
{
	const struct qcom_rpm_resource *res = &rpm->data->resource_table[QCOM_RPM_CXO_BUFFERS];
	u32 before, after, status, master[5];
	unsigned int i;

	before = readl(RPM_STATUS_REG(rpm, 7));
	status = readl(RPM_STATUS_REG(rpm, res->status_id));
	after = readl(RPM_STATUS_REG(rpm, 7));
	dev_info(rpm->dev, "V500 RPM shared CXO buffers: value=%08x seq=%08x/%08x stable=%u\n",
		 status, before, after, !(before & 1) && before == after);
	if (!rpm->v500_master_stats)
		return;
	for (i = 0; i < ARRAY_SIZE(master); i++)
		master[i] = readl(rpm->v500_master_stats + 32 * i + 4);
	dev_info(rpm->dev, "V500 RPM active cores: kpss=%08x mpss=%08x lpass=%08x riva=%08x dsps=%08x\n",
		 master[0], master[1], master[2], master[3], master[4]);
}

static const char *v500_pxo_veto(struct qcom_rpm *rpm, bool trace)
{
	const char *ccf, *gcc;
	bool krait, mmcc, lcc;

	if (!irqs_disabled() || smp_processor_id() || num_online_cpus() != 1 ||
	    rpm->data != &apq8064_template || READ_ONCE(rpm->v500_noirq_owner) != current)
		return "rpm-noirq-owner";
	if (!rpm->v500_sleep_valid[V500_GDHS_PXO] ||
	    (!(rpm->v500_stock_hold & BIT(V500_GDHS_PXO)) && rpm->v500_sleep_words[V500_GDHS_PXO][0]) ||
	    (rpm->v500_xo_branches & BIT(RPM_PXO_CLK)))
		return "external-pxo-floor";
	ccf = v500_rpmcc_hsfs_pxo_veto(rpm);
	krait = v500_krait_hsfs_pxo_ready();
	mmcc = v500_mmcc_hsfs_pxo_ready();
	lcc = v500_lcc_hsfs_pxo_ready();
	gcc = v500_gcc_hsfs_pxo_veto(trace);
	if (trace) {
		v500_trace_rpm_master_status(rpm);
		dev_info(rpm->dev, "V500 PXO owners: ccf=%s krait=%u mmcc=%u lcc=%u gcc=%s\n",
			 ccf ?: "idle", krait, mmcc, lcc, gcc ?: "idle");
	}
	if (ccf)
		return ccf;
	if (!krait)
		return "krait";
	if (!mmcc)
		return "mmcc";
	if (!lcc)
		return "lcc";
	return gcc;
}

int qcom_rpm_v500_stock_select(struct qcom_rpm *rpm,
			       const struct v500_rpm_sleep_snapshot *snapshot,
			       const struct qcom_rpm_v500_hsfs_votes *baseline,
			       bool active_floors, bool all_wakes, bool gpio_wakes,
			       struct qcom_rpm_v500_hsfs_votes *votes, u32 *lg_row)
{
	const u32 board_owner = BIT(4);
	struct v500_sleep_vote demands[7];
	struct v500_sleep_result result;
	struct v500_sleep_inputs in = {
		.ownership_complete = true, .votes = demands, .vote_count = ARRAY_SIZE(demands),
		.owners = { V500_SLEEP_OWNER_PXO, V500_SLEEP_OWNER_KRAIT | V500_SLEEP_OWNER_USB | board_owner,
			    V500_SLEEP_OWNER_KRAIT | board_owner, V500_SLEEP_OWNER_CXO },
		.pxo_low_power = true, .dig_low_power = 1, .mem_low_power = 1,
		.qualified_l2_modes = BIT(V500_SLEEP_L2_HSFS_OPEN) |
			(of_property_read_bool(of_root, "lge,v500-stock-gdhs") ?
			 BIT(V500_SLEEP_L2_GDHS) : 0),
		.l2_request = V500_SLEEP_L2_HSFS_OPEN, .rpm_idle = true,
		.mpm_ready = all_wakes || gpio_wakes, .mpm_all_irqs = all_wakes, .mpm_gpio_irqs = gpio_wakes,
		.latency_us = U32_MAX, .duration_us = U32_MAX,
	};
	const char *cxo_veto, *pxo_veto;
	u32 dig_min, mem_min;
	int ret;

	if (!rpm || !baseline || !votes || !lg_row)
		return -EINVAL;
	*votes = *baseline;
	ret = v500_xo_snapshot(rpm, &votes->xo_generation, &votes->xo_branches);
	if (ret)
		return ret;
	if (!snapshot) {
		/* Transport-only warmstart control: every rail at the maximum
		 * allowed by the two regulator constraints, both clocks held.
		 * This is deliberately outside the stock energy table.
		 */
		if (!active_floors || !rpm->v500_stock_caps || !in.mpm_ready)
			return -ENODATA;
		votes->pxo = votes->cxo = 1;
		votes->dig[0] = (votes->dig[0] & ~V500_GDHS_RAIL_UV_MASK) | 1150000;
		votes->mem[0] = (votes->mem[0] & ~V500_GDHS_RAIL_UV_MASK) | 1150000;
		*lg_row = U32_MAX;
		return 0;
	}
	if (!snapshot->dig.valid || !snapshot->mem.valid)
		return -ENODATA;
	in.dig = snapshot->dig;
	in.mem = snapshot->mem;
	if (((in.dig.words[0] ^ baseline->dig[0]) & ~V500_GDHS_RAIL_UV_MASK) ||
	    ((in.mem.words[0] ^ baseline->mem[0]) & ~V500_GDHS_RAIL_UV_MASK) ||
	    in.dig.words[1] != baseline->dig[1] || in.mem.words[1] != baseline->mem[1])
		return -ENODATA;

	/* The board may replace its own baseline. Preserve independently
	 * submitted SLEEP minima and hold both oscillators for qualification.
	 */
	dig_min = baseline->stock_hold & BIT(V500_GDHS_DIG) ? 0 : baseline->dig[0] & V500_GDHS_RAIL_UV_MASK;
	mem_min = baseline->stock_hold & BIT(V500_GDHS_MEM) ? 0 : baseline->mem[0] & V500_GDHS_RAIL_UV_MASK;
	if (active_floors) {
		dig_min = max(dig_min, 950000U);
		mem_min = max(mem_min, 1050000U);
	}
	cxo_veto = active_floors ? "active-floors" : v500_cxo_veto(rpm);
	dev_info(rpm->dev, "V500 CXO sleep owner: decision=%s reason=%s\n",
		 cxo_veto ? "hold" : "release", cxo_veto ?: "qualified");
	pxo_veto = active_floors ? "active-floors" : v500_pxo_veto(rpm, true);
	dev_info(rpm->dev, "V500 PXO sleep owner: decision=%s reason=%s\n",
		 pxo_veto ? "hold" : "release", pxo_veto ?: "qualified");
	if (!pxo_veto && !cxo_veto) {
		in.dig_low_power = 2;
		in.mem_low_power = 2;
	}
	memcpy(demands, snapshot->votes, sizeof(snapshot->votes));
	demands[3] = (struct v500_sleep_vote) { V500_SLEEP_PXO, V500_SLEEP_OWNER_PXO, !!pxo_veto };
	demands[4] = (struct v500_sleep_vote) { V500_SLEEP_CXO, V500_SLEEP_OWNER_CXO,
						    !!cxo_veto };
	demands[5] = (struct v500_sleep_vote) { V500_SLEEP_DIG, board_owner, dig_min };
	demands[6] = (struct v500_sleep_vote) { V500_SLEEP_MEM, board_owner, mem_min };
	in.dig.words[0] = (in.dig.words[0] & ~V500_GDHS_RAIL_UV_MASK) | max(in.dig.words[0] & V500_GDHS_RAIL_UV_MASK, dig_min);
	in.mem.words[0] = (in.mem.words[0] & ~V500_GDHS_RAIL_UV_MASK) | max(in.mem.words[0] & V500_GDHS_RAIL_UV_MASK, mem_min);
	ret = v500_awifi_sleep_select(&in, &result);
	if (ret)
		return ret;
	votes->pxo = result.words[V500_SLEEP_PXO][0];
	votes->cxo = result.words[V500_SLEEP_CXO][0];
	memcpy(votes->dig, result.words[V500_SLEEP_DIG], sizeof(votes->dig));
	memcpy(votes->mem, result.words[V500_SLEEP_MEM], sizeof(votes->mem));
	votes->stock_hold = baseline->stock_hold;
	*lg_row = result.row + 2;
	return 0;
}
EXPORT_SYMBOL_GPL(qcom_rpm_v500_stock_select);

/**
 * qcom_rpm_v500_noirq_prepare_hsfs() - stage one qualified HSFS vote batch
 * @rpm: V500 RPM with an acquired noirq mailbox
 * @votes: fully qualified PXO, CXO, S3 and L24 words selected by the caller
 * @generation: generation from a previous baseline snapshot
 * @receipt: initially zero. A nonzero cookie requires restore even on error.
 *
 * The caller must prove the wake routes, clock and regulator owners and the
 * physical HSFS entry separately. This transaction does not trigger SAW.
 */
int qcom_rpm_v500_noirq_prepare_hsfs(struct qcom_rpm *rpm,
				    const struct qcom_rpm_v500_hsfs_votes *votes,
				    u64 generation,
				    struct qcom_rpm_v500_hsfs_receipt *receipt)
{
	u32 words[V500_HSFS_NUM_VOTES][2];
	int ret, i;

	if (!v500_hsfs)
		return -EOPNOTSUPP;
	if (!votes || !receipt || receipt->cookie)
		return -EINVAL;
	ret = qcom_rpm_v500_noirq_check(rpm, false);
	if (ret)
		return ret;
	if (smp_processor_id() != 0 || num_online_cpus() != 1)
		return -EBUSY;
	if (rpm->v500_gdhs_restore || rpm->v500_hsfs_receipt.cookie)
		return -EBUSY;
	if (generation != rpm->v500_sleep_generation)
		return -ESTALE;
	if ((!votes->pxo && v500_pxo_veto(rpm, false)) ||
	    (!votes->cxo && v500_cxo_veto(rpm)) ||
	    !v500_xo_current(rpm, votes->xo_generation))
		return -ESTALE;
	/* Only CPU0 runs, with IRQs off. Active-only users have no SLEEP
	 * floor. Normal branches must retain their oscillator until released.
	 */
	if ((!votes->pxo && (rpm->v500_xo_branches & BIT(RPM_PXO_CLK))) ||
	    (!votes->cxo && (rpm->v500_xo_branches & BIT(RPM_CXO_CLK))))
		return -EBUSY;
	ret = qcom_rpm_v500_hsfs_check_baseline(rpm);
	if (ret)
		return ret;

	memset(words, 0, sizeof(words));
	words[V500_GDHS_PXO][0] = votes->pxo;
	words[V500_HSFS_CXO][0] = votes->cxo;
	memcpy(words[V500_GDHS_DIG], votes->dig, sizeof(votes->dig));
	memcpy(words[V500_GDHS_MEM], votes->mem, sizeof(votes->mem));
	ret = qcom_rpm_v500_hsfs_validate(words);
	if (ret)
		return ret;
	for (i = V500_GDHS_DIG; i <= V500_GDHS_MEM; i++) {
		const u32 *prior = rpm->v500_sleep_words[i];

		if (((words[i][0] ^ prior[0]) & ~V500_GDHS_RAIL_UV_MASK) || words[i][1] != prior[1])
			return -EINVAL;
	}

	if (!++rpm->v500_hsfs_cookie)
		++rpm->v500_hsfs_cookie;
	rpm->v500_hsfs_receipt.rpm = rpm;
	rpm->v500_hsfs_receipt.generation = generation;
	rpm->v500_hsfs_receipt.cookie = rpm->v500_hsfs_cookie;
	rpm->v500_receipt_xo_generation = votes->xo_generation;
	rpm->v500_receipt_released_cxo = !votes->cxo;
	rpm->v500_receipt_released_pxo = !votes->pxo;
	*receipt = rpm->v500_hsfs_receipt;
	ret = qcom_rpm_v500_noirq_send_sleep(rpm, true, words, V500_HSFS_MASK);
	rpm->v500_hsfs_applied = !ret;
	return ret;
}
EXPORT_SYMBOL_GPL(qcom_rpm_v500_noirq_prepare_hsfs);

static bool qcom_rpm_v500_hsfs_receipt_matches(struct qcom_rpm *rpm,
					      const struct qcom_rpm_v500_hsfs_receipt *receipt)
{
	return rpm && READ_ONCE(rpm->v500_noirq_owner) == current && receipt &&
	       receipt->rpm == rpm &&
	       receipt->cookie && receipt->cookie == rpm->v500_hsfs_receipt.cookie &&
	       receipt->generation == rpm->v500_hsfs_receipt.generation &&
	       receipt->generation == rpm->v500_sleep_generation;
}

bool qcom_rpm_v500_noirq_hsfs_ready(struct qcom_rpm *rpm,
				   const struct qcom_rpm_v500_hsfs_receipt *receipt)
{
	return irqs_disabled() && smp_processor_id() == 0 && num_online_cpus() == 1 &&
	       qcom_rpm_v500_hsfs_receipt_matches(rpm, receipt) &&
	       v500_xo_current(rpm, rpm->v500_receipt_xo_generation) &&
	       (!rpm->v500_receipt_released_pxo || !v500_pxo_veto(rpm, false)) &&
	       (!rpm->v500_receipt_released_cxo || !v500_cxo_veto(rpm)) &&
	       rpm->v500_hsfs_applied && !READ_ONCE(rpm->v500_noirq_pending) &&
	       !READ_ONCE(rpm->v500_noirq_faulted);
}
EXPORT_SYMBOL_GPL(qcom_rpm_v500_noirq_hsfs_ready);

/**
 * qcom_rpm_v500_noirq_restore_hsfs() - restore the exact baseline for a receipt
 * @rpm: V500 RPM with the original acquired noirq mailbox
 * @receipt: receipt from this same transfer, even if its preparation failed
 */
int qcom_rpm_v500_noirq_restore_hsfs(struct qcom_rpm *rpm,
				    const struct qcom_rpm_v500_hsfs_receipt *receipt)
{
	int ret;

	if (!qcom_rpm_v500_hsfs_receipt_matches(rpm, receipt))
		return -ESTALE;
	if (!irqs_disabled())
		return -EPERM;
	if (READ_ONCE(rpm->v500_noirq_pending)) {
		/* Drain only the preceding transaction before reusing the selector. */
		ret = qcom_rpm_v500_noirq_poll(rpm, NULL);
		if (ret && READ_ONCE(rpm->v500_noirq_pending))
			return ret;
	}
	ret = qcom_rpm_v500_noirq_check(rpm, true);
	if (ret)
		return ret;
	rpm->v500_hsfs_applied = false;
	ret = qcom_rpm_v500_noirq_send_sleep(rpm, false, rpm->v500_sleep_words, V500_HSFS_MASK);
	if (!ret)
		rpm->v500_hsfs_receipt.cookie = 0;
	return ret;
}
EXPORT_SYMBOL_GPL(qcom_rpm_v500_noirq_restore_hsfs);

void qcom_rpm_v500_stock_release_atomic(struct qcom_rpm *rpm)
{
	int ret;

	if (WARN_ON_ONCE(!rpm || !irqs_disabled() || !rpm->v500_stock_atomic ||
			 rpm->v500_noirq_owner != current))
		return;
	if (rpm->v500_hsfs_receipt.cookie) {
		ret = qcom_rpm_v500_noirq_restore_hsfs(rpm, &rpm->v500_hsfs_receipt);
		if (ret) {
			WRITE_ONCE(rpm->v500_noirq_faulted, true);
			WRITE_ONCE(rpm->v500_stock_deferred, true);
			dev_err(rpm->dev, "cannot restore stock RPM SLEEP requests (%d)\n", ret);
		}
	}
	ret = v500_stock_restore_irq_masks(rpm);
	if (ret) {
		WRITE_ONCE(rpm->v500_noirq_faulted, true);
		dev_err(rpm->dev, "cannot restore stock RPM GIC masks (%d)\n", ret);
	}
	rpm->v500_stock_atomic = false;
	WRITE_ONCE(rpm->v500_noirq_owner, NULL);
	if (rpm->v500_stock_deferred)
		schedule_delayed_work(&rpm->v500_stock_recovery, msecs_to_jiffies(50));
}
EXPORT_SYMBOL_GPL(qcom_rpm_v500_stock_release_atomic);

/**
 * qcom_rpm_v500_noirq_release() - return the V500 mailbox to the IRQ path
 * @rpm: V500 RPM supplier acquired by the current PM task
 *
 * Restore HSFS in the IRQ-off entry path before returning to platform PM.
 * Release with local IRQs enabled before a CPU or driver can make an
 * ordinary RPM request. The generic platform wake callback is after
 * CPU thaw, so it requires no RPM writes during freeze or thaw. If the request
 * timed out, try to drain an exact late ACK. Leave IRQ recovery armed if
 * none arrived yet. Ordinary writes will refuse to overwrite an unresolved
 * mailbox, and ambiguous suspend handshaking prevents new noirq attempts.
 */
void qcom_rpm_v500_noirq_release(struct qcom_rpm *rpm)
{
	if (!rpm || READ_ONCE(rpm->v500_noirq_owner) != current)
		return;
	if (WARN_ON_ONCE(irqs_disabled()))
		return;

	if (READ_ONCE(rpm->v500_noirq_pending))
		qcom_rpm_v500_noirq_poll(rpm, NULL);
	if (rpm->v500_hsfs_receipt.cookie && !rpm->v500_stock_deferred) {
		struct qcom_rpm_v500_hsfs_receipt receipt = rpm->v500_hsfs_receipt;
		unsigned long flags;
		int ret;

		local_irq_save(flags);
		ret = qcom_rpm_v500_noirq_restore_hsfs(rpm, &receipt);
		local_irq_restore(flags);
		if (ret) {
			WRITE_ONCE(rpm->v500_noirq_faulted, true);
			memset(rpm->v500_sleep_valid, 0, sizeof(rpm->v500_sleep_valid));
			rpm->v500_sleep_generation++;
			rpm->v500_hsfs_receipt.cookie = 0;
			rpm->v500_hsfs_applied = false;
			dev_err(rpm->dev, "V500 RPM HSFS sleep vote restore failed: %d\n", ret);
		}
	}
	if (rpm->v500_gdhs_restore) {
		unsigned long flags;
		int ret;

		local_irq_save(flags);
		ret = qcom_rpm_v500_noirq_restore_gdhs(rpm);
		local_irq_restore(flags);
		if (ret) {
			WRITE_ONCE(rpm->v500_noirq_faulted, true);
			/* The accepted baseline no longer describes firmware. */
			memset(rpm->v500_sleep_valid, 0, sizeof(rpm->v500_sleep_valid));
			rpm->v500_sleep_generation++;
			dev_err(rpm->dev, "V500 RPM GDHS sleep vote restore failed: %d\n", ret);
		}
	}
	if (READ_ONCE(rpm->v500_noirq_pending))
		dev_err(rpm->dev, "V500 RPM suspend ACK unresolved\n");

	enable_irq(rpm->irq_err);
	enable_irq(rpm->irq_ack);
	mutex_lock(&rpm->lock);
	WRITE_ONCE(rpm->v500_noirq_owner, NULL);
	mutex_unlock(&rpm->lock);
}
EXPORT_SYMBOL_GPL(qcom_rpm_v500_noirq_release);

/* A late IRQ can arrive after the bounded IRQ-off unwind. Keep independent
 * SLEEP providers from changing the saved baseline while restoring it.
 * ACTIVE transfers remain usable as soon as the preceding ACK has drained.
 */
static void v500_stock_recover(struct work_struct *work)
{
	struct qcom_rpm *rpm = container_of(to_delayed_work(work), struct qcom_rpm,
					    v500_stock_recovery);
	unsigned long flags;
	int ret;

	if (!READ_ONCE(rpm->v500_stock_deferred) || READ_ONCE(rpm->v500_stock_stopping))
		return;
	ret = v500_rpm_acquire(rpm, true);
	if (!ret) {
		local_irq_save(flags);
		ret = qcom_rpm_v500_noirq_restore_hsfs(rpm, &rpm->v500_hsfs_receipt);
		local_irq_restore(flags);
		if (!ret)
			WRITE_ONCE(rpm->v500_stock_deferred, false);
		qcom_rpm_v500_noirq_release(rpm);
	}
	if (!ret) {
		dev_info(rpm->dev, "restored stock RPM SLEEP requests after delayed ACK\n");
	} else if (++rpm->v500_stock_retries < 8 && !READ_ONCE(rpm->v500_stock_stopping)) {
		schedule_delayed_work(&rpm->v500_stock_recovery, msecs_to_jiffies(250));
	} else {
		dev_err(rpm->dev, "stock RPM SLEEP restore pending (%d)\n", ret);
	}
}

static void v500_stock_cancel_recovery(void *data)
{
	struct qcom_rpm *rpm = data;

	WRITE_ONCE(rpm->v500_stock_stopping, true);
	synchronize_irq(rpm->irq_ack);
	cancel_delayed_work_sync(&rpm->v500_stock_recovery);
}

static irqreturn_t qcom_rpm_wakeup_interrupt(int irq, void *dev)
{
	return IRQ_HANDLED;
}

static void qcom_rpm_v500_noirq_clear_flags(void *data)
{
	struct qcom_rpm *rpm = data;

	irq_clear_status_flags(rpm->irq_ack, IRQ_DISABLE_UNLAZY);
	irq_clear_status_flags(rpm->irq_err, IRQ_DISABLE_UNLAZY);
}

static void qcom_rpm_v500_noirq_init(struct qcom_rpm *rpm, const struct resource *res)
{
	struct irq_data *ack, *err;
	struct device_node *ipc_node;
	struct resource ipc;
	int ret;

	if (!v500_noirq)
		return;

	ack = irq_get_irq_data(rpm->irq_ack);
	err = irq_get_irq_data(rpm->irq_err);
	if (rpm->data != &apq8064_template || !of_machine_is_compatible("lg,v500") ||
	    res->start != V500_RPM_BASE || resource_size(res) != SZ_4K ||
	    rpm->ipc_offset != 8 || rpm->ipc_bit != 2 ||
	    !ack || !err || irqd_to_hwirq(ack) != 51 || irqd_to_hwirq(err) != 53 ||
	    irqd_get_trigger_type(ack) != IRQ_TYPE_EDGE_RISING ||
	    irqd_get_trigger_type(err) != IRQ_TYPE_EDGE_RISING)
		return;

	ipc_node = of_parse_phandle(rpm->dev->of_node, "qcom,ipc", 0);
	if (!ipc_node)
		return;
	ret = of_address_to_resource(ipc_node, 0, &ipc);
	of_node_put(ipc_node);
	if (ret || ipc.start != 0x02011000 || resource_size(&ipc) != SZ_4K)
		return;

	/* The APQ8064 doorbell is a single write, with no regmap/clock lock. */
	rpm->v500_ipc_reg = devm_ioremap(rpm->dev, ipc.start + rpm->ipc_offset, sizeof(u32));
	if (!rpm->v500_ipc_reg)
		return;

	if (of_property_read_bool(rpm->dev->of_node, "lge,v500-stock-pxo-sleep-owner"))
		rpm->v500_master_stats = devm_ioremap(rpm->dev, 0x10bb00, 32 * 5);

	irq_set_status_flags(rpm->irq_ack, IRQ_DISABLE_UNLAZY);
	irq_set_status_flags(rpm->irq_err, IRQ_DISABLE_UNLAZY);
	if (devm_add_action_or_reset(rpm->dev, qcom_rpm_v500_noirq_clear_flags, rpm))
		rpm->v500_ipc_reg = NULL;
}

static int qcom_rpm_probe(struct platform_device *pdev)
{
	const struct of_device_id *match;
	struct device_node *syscon_np;
	struct resource *res;
	struct qcom_rpm *rpm;
	u32 fw_version[3];
	int irq_wakeup;
	int irq_ack;
	int irq_err;
	int ret;

	rpm = devm_kzalloc(&pdev->dev, sizeof(*rpm), GFP_KERNEL);
	if (!rpm)
		return -ENOMEM;

	rpm->dev = &pdev->dev;
	mutex_init(&rpm->lock);
	raw_spin_lock_init(&rpm->v500_xo_lock);
	init_completion(&rpm->ack);

	/* Enable message RAM clock */
	rpm->ramclk = devm_clk_get_enabled(&pdev->dev, "ram");
	if (IS_ERR(rpm->ramclk)) {
		ret = PTR_ERR(rpm->ramclk);
		if (ret == -EPROBE_DEFER)
			return ret;
		/*
		 * Fall through in all other cases, as the clock is
		 * optional. (Does not exist on all platforms.)
		 */
		rpm->ramclk = NULL;
	}

	irq_ack = platform_get_irq_byname(pdev, "ack");
	if (irq_ack < 0)
		return irq_ack;

	irq_err = platform_get_irq_byname(pdev, "err");
	if (irq_err < 0)
		return irq_err;

	irq_wakeup = platform_get_irq_byname(pdev, "wakeup");
	if (irq_wakeup < 0)
		return irq_wakeup;

	match = of_match_device(qcom_rpm_of_match, &pdev->dev);
	if (!match)
		return -ENODEV;
	rpm->data = match->data;

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	rpm->status_regs = devm_ioremap_resource(&pdev->dev, res);
	if (IS_ERR(rpm->status_regs))
		return PTR_ERR(rpm->status_regs);
	rpm->ctrl_regs = rpm->status_regs + 0x400;
	rpm->req_regs = rpm->status_regs + 0x600;
	if ((v500_write_witness || v500_hsfs) && rpm->data == &apq8064_template &&
	    of_machine_is_compatible("lg,v500") &&
	    res->start == V500_RPM_BASE && resource_size(res) == SZ_4K) {
		raw_spin_lock_init(&rpm->v500_write_witness_lock);
		rpm->v500_write_witness_enabled = true;
	}

	syscon_np = of_parse_phandle(pdev->dev.of_node, "qcom,ipc", 0);
	if (!syscon_np) {
		dev_err(&pdev->dev, "no qcom,ipc node\n");
		return -ENODEV;
	}

	rpm->ipc_regmap = syscon_node_to_regmap(syscon_np);
	of_node_put(syscon_np);
	if (IS_ERR(rpm->ipc_regmap))
		return PTR_ERR(rpm->ipc_regmap);

	ret = of_property_read_u32_index(pdev->dev.of_node, "qcom,ipc", 1,
					 &rpm->ipc_offset);
	if (ret < 0) {
		dev_err(&pdev->dev, "no offset in qcom,ipc\n");
		return -EINVAL;
	}

	ret = of_property_read_u32_index(pdev->dev.of_node, "qcom,ipc", 2,
					 &rpm->ipc_bit);
	if (ret < 0) {
		dev_err(&pdev->dev, "no bit in qcom,ipc\n");
		return -EINVAL;
	}

	dev_set_drvdata(&pdev->dev, rpm);

	fw_version[0] = readl(RPM_STATUS_REG(rpm, 0));
	fw_version[1] = readl(RPM_STATUS_REG(rpm, 1));
	fw_version[2] = readl(RPM_STATUS_REG(rpm, 2));
	if (fw_version[0] != rpm->data->version) {
		dev_err(&pdev->dev,
			"RPM version %u.%u.%u incompatible with driver version %u",
			fw_version[0],
			fw_version[1],
			fw_version[2],
			rpm->data->version);
		return -EFAULT;
	}

	writel(fw_version[0], RPM_CTRL_REG(rpm, 0));
	writel(fw_version[1], RPM_CTRL_REG(rpm, 1));
	writel(fw_version[2], RPM_CTRL_REG(rpm, 2));

	dev_info(&pdev->dev, "RPM firmware %u.%u.%u\n", fw_version[0],
							fw_version[1],
							fw_version[2]);

	ret = devm_request_irq(&pdev->dev,
			       irq_ack,
			       qcom_rpm_ack_interrupt,
			       IRQF_TRIGGER_RISING,
			       "qcom_rpm_ack",
			       rpm);
	if (ret) {
		dev_err(&pdev->dev, "failed to request ack interrupt\n");
		return ret;
	}

	ret = irq_set_irq_wake(irq_ack, 1);
	if (ret)
		dev_warn(&pdev->dev, "failed to mark ack irq as wakeup\n");

	ret = devm_request_irq(&pdev->dev,
			       irq_err,
			       qcom_rpm_err_interrupt,
			       IRQF_TRIGGER_RISING,
			       "qcom_rpm_err",
			       rpm);
	if (ret) {
		dev_err(&pdev->dev, "failed to request err interrupt\n");
		return ret;
	}

	ret = devm_request_irq(&pdev->dev,
			       irq_wakeup,
			       qcom_rpm_wakeup_interrupt,
			       IRQF_TRIGGER_RISING,
			       "qcom_rpm_wakeup",
			       rpm);
	if (ret) {
		dev_err(&pdev->dev, "failed to request wakeup interrupt\n");
		return ret;
	}

	ret = irq_set_irq_wake(irq_wakeup, 1);
	if (ret)
		dev_warn(&pdev->dev, "failed to mark wakeup irq as wakeup\n");

	rpm->irq_ack = irq_ack;
	rpm->irq_err = irq_err;
	INIT_DELAYED_WORK(&rpm->v500_stock_recovery, v500_stock_recover);
	ret = devm_add_action_or_reset(rpm->dev, v500_stock_cancel_recovery, rpm);
	if (ret)
		return ret;
	qcom_rpm_v500_noirq_init(rpm, res);

	return devm_of_platform_populate(&pdev->dev);
}

static struct platform_driver qcom_rpm_driver = {
	.probe = qcom_rpm_probe,
	.driver  = {
		.name  = "qcom_rpm",
		.of_match_table = qcom_rpm_of_match,
	},
};

static int __init qcom_rpm_init(void)
{
	return platform_driver_register(&qcom_rpm_driver);
}
arch_initcall(qcom_rpm_init);

static void __exit qcom_rpm_exit(void)
{
	platform_driver_unregister(&qcom_rpm_driver);
}
module_exit(qcom_rpm_exit)

MODULE_DESCRIPTION("Qualcomm Resource Power Manager driver");
MODULE_LICENSE("GPL v2");
MODULE_AUTHOR("Bjorn Andersson <bjorn.andersson@sonymobile.com>");
