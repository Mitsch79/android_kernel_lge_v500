// SPDX-License-Identifier: GPL-2.0-only
/*
 * LG AWIFI CPU0 SAW2 v1.1 support. The APQ8064 (SoC ID 109) RPM-notifying sequence
 * comes from arch/arm/mach-msm/lge/awifi/board-awifi.c in LG's kernel.
 */
#include <linux/cpu.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_platform.h>
#include <linux/sizes.h>
#include <linux/soc/qcom/smem.h>
#include <linux/soc/qcom/v500-krait.h>
#include <soc/qcom/spm.h>
#include <soc/qcom/v500-secondary.h>

#include <asm/cputype.h>
#include <asm/krait-l2-accessors.h>

#include "v500-suspend-cpu0.h"

#define V500_CPU0_SAW_BASE	0x02089000
#define V500_CPU0_KRAIT_V3	0x511f06f0
#define V500_SOC_APQ8064		109
#define V500_SMEM_SOCINFO	137
#define V500_SAW_CFG		0x08
#define V500_SAW_AVS_CTL	0x18
#define V500_SAW_PMIC_DLY	0x24
#define V500_SAW_MAINLINE_DLY	0x02020004
#define V500_SAW_AWIFI_DLY	0x03020004
#define V500_SAW_SPM_CTL	0x20
#define V500_SAW_SPM_ENABLE	BIT(0)
#define V500_SAW_SPM_INDEX	GENMASK(10, 4)
#define V500_SAW_SEQ_ENTRY	0x80
/* ACK's WFI/SPC program occupies bytes 0–15 of the 64-byte RAM. */
#define V500_SAW_RPM_PC_INDEX	32

static const u32 v500_awifi_rpm_pc[] = {
	0x10542400, 0x0b010709, 0x0c305410, 0x000f3024,
};

static u32 v500_cpu0_previous_ctl;
static u32 v500_cpu0_previous_dly;
static u32 v500_cpu0_previous_seq[ARRAY_SIZE(v500_awifi_rpm_pc)];
static bool v500_cpu0_modified;

#define V500_SAW_PMIC_ID		0x04
#define V500_SAW_STS1			0x10
#define V500_SAW_VCTL			0x14
#define V500_SAW_PMIC_DATA0		0x28
#define V500_SAW_PMIC_DATA1		0x2c
#define V500_SAW_RST			0x30
#define V500_SAW_QSB_LEVEL		0x98

static const u32 v500_clock_muxes[] = { 0x4501, 0x5501, 0x6501, 0x7501, 0x0500 };

/* Match the PMIC register protocol used by the regular CPU0 SAW regulator.
 * syscore has stopped timekeeping: bound the polling by iteration count.
 * Check the PMIC feedback as well as all sequencer words before proceeding.
 */
static int v500_cpu0_set_voltage(void __iomem *base, u32 vctl, u32 data0, u32 data1)
{
	u32 level = vctl & 0xff;
	u32 old = readl(base + V500_SAW_STS1) & 0xff;
	unsigned int i;

	writel(1, base + V500_SAW_RST);
	writel(vctl, base + V500_SAW_VCTL);
	writel(data0, base + V500_SAW_PMIC_DATA0);
	writel(data1, base + V500_SAW_PMIC_DATA1);
	for (i = 0; i < 50; i++) {
		if ((readl(base + V500_SAW_STS1) & 0xff) == level)
			break;
		udelay(1);
	}
	if (i == 50)
		return -ETIMEDOUT;
	if (readl(base + V500_SAW_VCTL) != vctl ||
	    readl(base + V500_SAW_PMIC_DATA0) != data0 ||
	    readl(base + V500_SAW_PMIC_DATA1) != data1)
		return -EIO;
	if (old < 0x8c || old > 0xb0)
		udelay(500);
	else if (level > old)
		udelay((level - old) * 10);
	return 0;
}

static int v500_cpu0_set_qsb(void __iomem *base, const struct v500_cpu0_handoff *saved)
{
	/* LG requests the 1.0 V QSB point. Honor a higher active CPU vote. */
	u32 level = max_t(u32, saved->vctl & 0xff, V500_SAW_QSB_LEVEL);
	u32 data1 = (saved->data1 & ~0x003f003f) | (level & 0x3f) * 0x10001;

	return v500_cpu0_set_voltage(base, (saved->vctl & ~0xff) | level,
				     (saved->data0 & ~0xff) | level, data1);
}

int v500_cpu0_qsb_prepare(void __iomem *base, struct v500_cpu0_handoff *saved)
{
	u32 old, ctl;
	int ret, i;

	BUILD_BUG_ON(ARRAY_SIZE(saved->mux) != ARRAY_SIZE(v500_clock_muxes));
	if (!base || !v500_cpu0_modified || !v500_krait_platform_clocks_ready() ||
	    !v500_secondaries_powered_down())
		return -EBUSY;
	if (!(readl(base + V500_SAW_PMIC_ID) & BIT(18)) ||
	    readl(base + V500_SAW_AVS_CTL))
		return -EOPNOTSUPP;
	old = readl(base + V500_SAW_STS1) & 0xff;
	saved->vctl = readl(base + V500_SAW_VCTL);
	if (old < 0x8c || old > 0xb0 || old != (saved->vctl & 0xff))
		return -ERANGE;
	saved->data0 = readl(base + V500_SAW_PMIC_DATA0);
	saved->data1 = readl(base + V500_SAW_PMIC_DATA1);
	for (i = 0; i < ARRAY_SIZE(v500_clock_muxes); i++)
		saved->mux[i] = krait_get_l2_indirect_reg(v500_clock_muxes[i]);
	ctl = (v500_cpu0_previous_ctl & ~V500_SAW_SPM_INDEX) |
		(V500_SAW_RPM_PC_INDEX << 4);
	ret = v500_cpu0_set_qsb(base, saved);
	/* SAW2_RST returns the sequencer to idle. Its next start address and
	 * the RPM-notifying program must still be intact before entering SCM.
	 */
	if (!ret && (readl(base + V500_SAW_SPM_CTL) != ctl ||
		     readl(base + V500_SAW_PMIC_DLY) != V500_SAW_AWIFI_DLY))
		ret = -EIO;
	for (i = 0; !ret && i < ARRAY_SIZE(v500_awifi_rpm_pc); i++)
		if (readl(base + V500_SAW_SEQ_ENTRY + V500_SAW_RPM_PC_INDEX +
			  i * sizeof(u32)) != v500_awifi_rpm_pc[i])
			ret = -EIO;
	if (ret && v500_cpu0_set_voltage(base, saved->vctl, saved->data0, saved->data1))
		panic("V500 CPU0 QSB voltage rollback failed");
	return ret;
}

void v500_cpu0_qsb_restore(void __iomem *base, const struct v500_cpu0_handoff *saved)
{
	int i;

	/* On either exit the running CPU must support the reset mux rate.
	 * Re-establish the QSB handoff if the RPM sequencer changed the rail.
	 */
	if ((readl(base + V500_SAW_STS1) & 0xff) !=
	    max_t(u32, saved->vctl & 0xff, V500_SAW_QSB_LEVEL) &&
	    v500_cpu0_set_qsb(base, saved))
		panic("V500 CPU0 QSB voltage missing during resume");
	for (i = 0; i < ARRAY_SIZE(v500_clock_muxes); i++) {
		krait_set_l2_indirect_reg(v500_clock_muxes[i], saved->mux[i]);
		if (krait_get_l2_indirect_reg(v500_clock_muxes[i]) != saved->mux[i])
			panic("V500 Krait clock mux %#x restore failed", v500_clock_muxes[i]);
	}
	if (v500_cpu0_set_voltage(base, saved->vctl, saved->data0, saved->data1))
		panic("V500 CPU0 active voltage restore failed");
}

void __iomem *v500_cpu0_saw_get(struct device *dev)
{
	struct platform_device *pdev;
	struct device_link *link;
	struct spm_driver_data *spm;
	struct device_node *node;
	struct resource reg;
	const __le32 *info;
	size_t size;

	/* socinfo's first words are format and silicon ID. */
	info = qcom_smem_get(QCOM_SMEM_HOST_ANY, V500_SMEM_SOCINFO, &size);
	if (IS_ERR(info))
		return IOMEM_ERR_PTR(PTR_ERR(info));
	if (size < 2 * sizeof(*info) || le32_to_cpu(info[1]) != V500_SOC_APQ8064)
		return IOMEM_ERR_PTR(-ENODEV);

	for_each_compatible_node(node, NULL, "qcom,apq8064-saw2-v1.1-cpu") {
		if (!of_device_is_available(node) ||
		    of_address_to_resource(node, 0, &reg) ||
		    reg.start != V500_CPU0_SAW_BASE || resource_size(&reg) != SZ_4K)
			continue;
		pdev = of_find_device_by_node(node);
		of_node_put(node);
		if (!pdev)
			return IOMEM_ERR_PTR(-EPROBE_DEFER);
		if (!device_is_bound(&pdev->dev)) {
			put_device(&pdev->dev);
			return IOMEM_ERR_PTR(-EPROBE_DEFER);
		}

		spm = platform_get_drvdata(pdev);
		if (!spm || !pdev->dev.driver ||
		    strcmp(pdev->dev.driver->name, "qcom_spm")) {
			put_device(&pdev->dev);
			return IOMEM_ERR_PTR(-ENODEV);
		}
		link = device_link_add(dev, &pdev->dev, DL_FLAG_AUTOREMOVE_CONSUMER);
		put_device(&pdev->dev);
		return link ? spm->reg_base : IOMEM_ERR_PTR(-ENOMEM);
	}
	return IOMEM_ERR_PTR(-ENODEV);
}

void v500_cpu0_saw_log(void __iomem *base)
{
	pr_info("V500 CPU0 SAW: cpuid=%#x cfg=%#x ctl=%#x avs=%#x pmic_delay=%#x\n",
		read_cpuid_id(), readl_relaxed(base + V500_SAW_CFG),
		readl_relaxed(base + V500_SAW_SPM_CTL),
		readl_relaxed(base + V500_SAW_AVS_CTL),
		readl_relaxed(base + V500_SAW_PMIC_DLY));
}

static int v500_cpu0_write(void __iomem *address, u32 value)
{
	unsigned int tries;

	writel_relaxed(value, address);
	/* syscore suspend has stopped timekeeping by this point. */
	for (tries = 0; tries < 50; tries++) {
		if (readl(address) == value)
			return 0;
		udelay(1);
	}
	return -ETIMEDOUT;
}

int v500_cpu0_saw_restore(void __iomem *base)
{
	void __iomem *sequence = base + V500_SAW_SEQ_ENTRY + V500_SAW_RPM_PC_INDEX;
	int ret, i;

	if (!v500_cpu0_modified)
		return 0;

	ret = v500_cpu0_write(base + V500_SAW_SPM_CTL,
			      v500_cpu0_previous_ctl & ~V500_SAW_SPM_ENABLE);
	if (ret)
		return ret;

	for (i = 0; i < ARRAY_SIZE(v500_cpu0_previous_seq); i++) {
		ret = v500_cpu0_write(sequence + i * sizeof(u32), v500_cpu0_previous_seq[i]);
		if (ret)
			return ret;
	}

	ret = v500_cpu0_write(base + V500_SAW_PMIC_DLY, v500_cpu0_previous_dly);
	if (ret)
		return ret;
	ret = v500_cpu0_write(base + V500_SAW_SPM_CTL, v500_cpu0_previous_ctl);
	if (!ret)
		v500_cpu0_modified = false;
	return ret;
}

int v500_cpu0_saw_arm(void __iomem *base)
{
	void __iomem *sequence = base + V500_SAW_SEQ_ENTRY + V500_SAW_RPM_PC_INDEX;
	u32 ctl;
	int ret, i;

	BUILD_BUG_ON(V500_SAW_RPM_PC_INDEX + sizeof(v500_awifi_rpm_pc) > MAX_SEQ_DATA);
	if (!base || !irqs_disabled() || smp_processor_id() != 0 ||
	    num_online_cpus() != 1 || read_cpuid_id() != V500_CPU0_KRAIT_V3)
		return -EINVAL;
	if (v500_cpu0_modified)
		return -EBUSY;

	ctl = readl_relaxed(base + V500_SAW_SPM_CTL);
	v500_cpu0_previous_dly = readl_relaxed(base + V500_SAW_PMIC_DLY);
	if ((ctl & V500_SAW_SPM_INDEX) || !(ctl & V500_SAW_SPM_ENABLE) ||
	    v500_cpu0_previous_dly != V500_SAW_MAINLINE_DLY ||
	    readl_relaxed(base + V500_SAW_CFG) != 0x1f ||
	    readl_relaxed(base + V500_SAW_AVS_CTL)) {
		v500_cpu0_saw_log(base);
		return -EIO;
	}

	v500_cpu0_previous_ctl = ctl;
	for (i = 0; i < ARRAY_SIZE(v500_cpu0_previous_seq); i++)
		v500_cpu0_previous_seq[i] = readl_relaxed(sequence + i * sizeof(u32));
	v500_cpu0_modified = true;

	/* Keep the live PMIC voltage codes from the regulator. */
	ret = v500_cpu0_write(base + V500_SAW_PMIC_DLY, V500_SAW_AWIFI_DLY);
	if (ret)
		return ret;
	for (i = 0; i < ARRAY_SIZE(v500_awifi_rpm_pc); i++) {
		ret = v500_cpu0_write(sequence + i * sizeof(u32), v500_awifi_rpm_pc[i]);
		if (ret)
			return ret;
	}
	ctl = (ctl & ~V500_SAW_SPM_INDEX) | (V500_SAW_RPM_PC_INDEX << 4);
	return v500_cpu0_write(base + V500_SAW_SPM_CTL, ctl);
}
