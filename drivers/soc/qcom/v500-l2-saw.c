// SPDX-License-Identifier: GPL-2.0-only
/*
 * LG V500 APQ8064 L2 SAW2 v1.1, using LG's AWIFI L2 programs.
 *
 * The legacy sequence data comes from arch/arm/mach-msm/lge/awifi/
 * board-awifi.c in the LG V500 kernel.
 */

#include <linux/bits.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/io.h>
#include <linux/ioport.h>
#include <linux/irqflags.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/smp.h>
#include <soc/qcom/v500_l2_saw.h>

#define V500_L2_SAW_BASE			0x02012000
#define V500_L2_SAW_ID				0x04
#define V500_L2_SAW_CFG				0x08
#define V500_L2_SAW_AVS_CTL			0x18
#define V500_L2_SAW_SPM_CTL			0x20
#define V500_L2_SAW_PMIC_DLY			0x24
#define V500_L2_SAW_PMIC_DATA_0			0x28
#define V500_L2_SAW_PMIC_DATA_1			0x2c
#define V500_L2_SAW_SEQ_ENTRY			0x80
#define V500_L2_SAW_ID_EXPECTED			0x1cb11001
/* Legacy SAW2 v1 ID capability, as checked by msm_spm_pmic_arb_present(). */
#define V500_L2_SAW_ID_PMIC_ARBITER		BIT(18)

#define V500_L2_SPM_EN				BIT(0)
#define V500_L2_SPM_INDEX			GENMASK(10, 4)
#define V500_L2_SPM_INDEX_SHIFT			4
#define V500_L2_GDHS_START			6
#define V500_L2_HSFS_START			20
#define AWIFI_GDHS_PMIC_FIRST			6

/*
 * Legacy APQ8064 MPM has two pending words at MSM_RPM_BASE + 0xdf8.
 * It uses a different mailbox from irq-qcom-mpm. PXO-on GDHS uses
 * existing wake IRQs and does not program that mailbox. A PXO-off or
 * DIG-retention mode would need legacy MPM IRQ routing, including pin
 * 5 for PM8921's summary IRQ on TLMM GPIO 74, proved separately.
 */
#define V500_LEGACY_MPM_PENDING			0x00108df8

struct v500_l2_saw_reg {
	u16 offset;
	u32 value;
};

static const struct v500_l2_saw_reg awifi_gdhs_setup[] = {
	/* Packed little-endian. The six-byte retention program is first. */
	{ V500_L2_SAW_SEQ_ENTRY + 0x00, 0x20032000 },
	{ V500_L2_SAW_SEQ_ENTRY + 0x04, 0x20000f00 },
	{ V500_L2_SAW_SEQ_ENTRY + 0x08, 0x07486434 },
	{ V500_L2_SAW_SEQ_ENTRY + 0x0c, 0x64502048 },
	{ V500_L2_SAW_SEQ_ENTRY + 0x10, 0x0f503404 },
	{ V500_L2_SAW_CFG, 0x00000000 },
	[AWIFI_GDHS_PMIC_FIRST] = { V500_L2_SAW_PMIC_DLY, 0x02020204 },
	{ V500_L2_SAW_PMIC_DATA_0, 0x00a000ae },
	{ V500_L2_SAW_PMIC_DATA_1, 0x00a00020 },
};

/* The AWIFI power-off program follows the 6-byte retention and 14-byte GDHS programs. */
static const struct v500_l2_saw_reg awifi_hsfs_setup[] = {
	{ V500_L2_SAW_SEQ_ENTRY + 0x14, 0x64341000 },
	{ V500_L2_SAW_SEQ_ENTRY + 0x18, 0x10480748 },
	{ V500_L2_SAW_SEQ_ENTRY + 0x1c, 0x34046450 },
	{ V500_L2_SAW_SEQ_ENTRY + 0x20, 0x00000f50 },
};

struct v500_l2_saw {
	void __iomem *base;
	void __iomem *mpm_pending;
	const struct v500_l2_saw_reg *saved_setup;
	u32 saved_ctl;
	u32 saved[ARRAY_SIZE(awifi_gdhs_setup)];
	unsigned int saved_count;
};

struct v500_l2_saw *v500_l2_saw_get(struct device *dev)
{
	struct v500_l2_saw *saw;

	if (!of_machine_is_compatible("lg,v500") ||
	    !of_machine_is_compatible("qcom,apq8064"))
		return ERR_PTR(-ENODEV);

	saw = devm_kzalloc(dev, sizeof(*saw), GFP_KERNEL);
	if (!saw)
		return ERR_PTR(-ENOMEM);

	if (!devm_request_mem_region(dev, V500_L2_SAW_BASE, SZ_4K,
				     dev_name(dev)))
		return ERR_PTR(-EBUSY);

	saw->base = devm_ioremap(dev, V500_L2_SAW_BASE, SZ_4K);
	if (!saw->base)
		return ERR_PTR(-ENOMEM);

	if (readl(saw->base + V500_L2_SAW_ID) != V500_L2_SAW_ID_EXPECTED)
		return ERR_PTR(-ENODEV);

	saw->mpm_pending = devm_ioremap(dev, V500_LEGACY_MPM_PENDING,
					2 * sizeof(u32));
	return saw;
}
EXPORT_SYMBOL_GPL(v500_l2_saw_get);

void v500_l2_saw_log(struct v500_l2_saw *saw)
{
	pr_info("V500 L2 SAW: id=%#x cfg=%#x ctl=%#x avs=%#x pmic_delay=%#x\n",
		readl_relaxed(saw->base + V500_L2_SAW_ID),
		readl_relaxed(saw->base + V500_L2_SAW_CFG),
		readl_relaxed(saw->base + V500_L2_SAW_SPM_CTL),
		readl_relaxed(saw->base + V500_L2_SAW_AVS_CTL),
		readl_relaxed(saw->base + V500_L2_SAW_PMIC_DLY));
}

u32 v500_l2_saw_read_ctl(struct v500_l2_saw *saw)
{
	return readl(saw->base + V500_L2_SAW_SPM_CTL);
}
EXPORT_SYMBOL_GPL(v500_l2_saw_read_ctl);

int v500_l2_saw_read_mpm_pending(struct v500_l2_saw *saw, u32 pending[2])
{
	if (!saw->mpm_pending)
		return -ENODEV;

	pending[0] = readl(saw->mpm_pending);
	pending[1] = readl(saw->mpm_pending + sizeof(u32));
	return 0;
}
EXPORT_SYMBOL_GPL(v500_l2_saw_read_mpm_pending);

int v500_l2_saw_restore(struct v500_l2_saw *saw)
{
	int ret = 0;
	unsigned int i;

	if (!saw->saved_count)
		return 0;

	if (!irqs_disabled() || raw_smp_processor_id() != 0)
		return -EINVAL;

	/* Disable and drain the sequencer write before touching program RAM. */
	writel(saw->saved_ctl, saw->base + V500_L2_SAW_SPM_CTL);
	if (v500_l2_saw_read_ctl(saw) != saw->saved_ctl)
		return -EIO;

	for (i = 0; i < saw->saved_count; i++)
		writel(saw->saved[i], saw->base + saw->saved_setup[i].offset);

	for (i = 0; i < saw->saved_count; i++)
		if (readl(saw->base + saw->saved_setup[i].offset) != saw->saved[i])
			ret = -EIO;

	if (!ret)
		saw->saved_count = 0;
	return ret;
}
EXPORT_SYMBOL_GPL(v500_l2_saw_restore);

static int v500_l2_saw_arm(struct v500_l2_saw *saw,
			   const struct v500_l2_saw_reg *setup,
			   unsigned int count, u32 start)
{
	u32 ctl, actual;
	unsigned int i;

	if (!irqs_disabled() || raw_smp_processor_id() != 0 ||
	    num_online_cpus() != 1)
		return -EINVAL;

	ctl = v500_l2_saw_read_ctl(saw);
	if (saw->saved_count || ctl & V500_L2_SPM_EN ||
	    readl(saw->base + V500_L2_SAW_AVS_CTL)) {
		v500_l2_saw_log(saw);
		return -EBUSY;
	}

	saw->saved_setup = setup;
	saw->saved_ctl = ctl;
	for (i = 0; i < count; i++)
		saw->saved[i] = readl(saw->base + setup[i].offset);
	saw->saved_count = count;

	for (i = 0; i < count; i++)
		writel(setup[i].value, saw->base + setup[i].offset);

	for (i = 0; i < count; i++) {
		actual = readl(saw->base + setup[i].offset);
		if (actual == setup[i].value)
			continue;
		pr_info("V500 L2 SAW: offset=%#x actual=%#x expected=%#x\n",
			setup[i].offset, actual, setup[i].value);
		goto restore;
	}

	ctl &= ~V500_L2_SPM_INDEX;
	ctl |= V500_L2_SPM_EN | (start << V500_L2_SPM_INDEX_SHIFT);
	writel(ctl, saw->base + V500_L2_SAW_SPM_CTL);
	actual = v500_l2_saw_read_ctl(saw);
	if (actual == ctl)
		return 0;
	pr_info("V500 L2 SAW: ctl actual=%#x expected=%#x\n", actual, ctl);

restore:
	v500_l2_saw_restore(saw);
	return -EIO;
}

int v500_l2_saw_arm_gdhs(struct v500_l2_saw *saw, bool allow_no_pmic_arbiter)
{
	unsigned int count = ARRAY_SIZE(awifi_gdhs_setup);
	u32 id = readl(saw->base + V500_L2_SAW_ID);

	if (allow_no_pmic_arbiter && id == V500_L2_SAW_ID_EXPECTED &&
	    !(id & V500_L2_SAW_ID_PMIC_ARBITER)) {
		count = AWIFI_GDHS_PMIC_FIRST;
		pr_info("V500 L2 SAW: id=%#x has no PMIC arbiter, dry run skipped PMIC offsets 0x24/0x28/0x2c\n",
			id);
	}
	return v500_l2_saw_arm(saw, awifi_gdhs_setup, count, V500_L2_GDHS_START);
}
EXPORT_SYMBOL_GPL(v500_l2_saw_arm_gdhs);

/* The LG GDHS program is shared by rows 2 and 4 and the R2 RAM control. */
int v500_l2_saw_arm_stock_gdhs(struct v500_l2_saw *saw)
{
	u32 id = readl(saw->base + V500_L2_SAW_ID);

	if (id != V500_L2_SAW_ID_EXPECTED || id & V500_L2_SAW_ID_PMIC_ARBITER ||
	    readl(saw->base + V500_L2_SAW_CFG))
		return -ENODEV;

	/* Byte 6..19 of LG's sequence occupies four words at offsets 4..16. */
	return v500_l2_saw_arm(saw, &awifi_gdhs_setup[1], 4, V500_L2_GDHS_START);
}

int v500_l2_saw_arm_hsfs(struct v500_l2_saw *saw)
{
	u32 id = readl(saw->base + V500_L2_SAW_ID);

	/* Match the observed APQ8064 SAW2 configuration without a PMIC arbiter. */
	if (id != V500_L2_SAW_ID_EXPECTED || id & V500_L2_SAW_ID_PMIC_ARBITER ||
	    readl(saw->base + V500_L2_SAW_CFG))
		return -ENODEV;

	return v500_l2_saw_arm(saw, awifi_hsfs_setup, ARRAY_SIZE(awifi_hsfs_setup),
			       V500_L2_HSFS_START);
}

MODULE_LICENSE("GPL");
