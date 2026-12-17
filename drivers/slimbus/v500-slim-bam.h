/* SPDX-License-Identifier: GPL-2.0-only */

/* APQ8064 LPASS SLIMbus uses the legacy (non-NDP) BAM register layout. */
#define QCOM_SLIM_BAM_CTRL		0x0f80
#define QCOM_SLIM_BAM_REVISION		0x0f84
#define QCOM_SLIM_BAM_THRESHOLD		0x0f88
#define QCOM_SLIM_BAM_NUM_PIPES		0x0fbc
#define QCOM_SLIM_BAM_CONFIG		0x0ffc
#define QCOM_SLIM_BAM_PIPE_CTRL(n)	(0x0080 * (n))
#define QCOM_SLIM_BAM_PIPE_TRUST(n)	(0x0030 + 0x0080 * (n))
#define QCOM_SLIM_BAM_RESET		BIT(0)
#define QCOM_SLIM_BAM_ENABLE		BIT(1)
#define QCOM_SLIM_BAM_PIPE_ENABLE	BIT(1)
#define QCOM_SLIM_BAM_PIPE_EE		GENMASK(1, 0)
#define QCOM_SLIM_BAM_PIPE_VMID		GENMASK(12, 8)
#define QCOM_SLIM_BAM_PIPE_OWNER	(QCOM_SLIM_BAM_PIPE_EE | QCOM_SLIM_BAM_PIPE_VMID)
#define QCOM_SLIM_BAM_LEGACY_THRESHOLD	0x8000
#define QCOM_SLIM_BAM_LEGACY_CONFIG	0xfffff7ff
#define QCOM_SLIM_BAM_OBSERVE		1
#define QCOM_SLIM_BAM_INIT		2

/* The stock SPS table assigns the same identifier to each EE and its VMID. */
static const u32 qcom_slim_bam_owners[] = { 0x00ffff98, 0x3f000007, 0x00000060 };

static u32 qcom_slim_bam_snapshot(struct device *dev, void __iomem *base,
				  unsigned int revision, unsigned int pipes,
				  const char *phase)
{
	u32 assigned[4] = { }, mismatched_vmid = 0, active = 0;
	unsigned int pipe;

	for (pipe = 0; pipe < pipes; pipe++) {
		if (readl(base + QCOM_SLIM_BAM_PIPE_CTRL(pipe)) & QCOM_SLIM_BAM_PIPE_ENABLE)
			active |= BIT(pipe);
		if (revision >= 3 && revision <= 0x1f) {
			u32 trust = readl(base + QCOM_SLIM_BAM_PIPE_TRUST(pipe));
			u32 ee = trust & QCOM_SLIM_BAM_PIPE_EE;

			assigned[ee] |= BIT(pipe);
			if (((trust & QCOM_SLIM_BAM_PIPE_VMID) >> 8) != ee)
				mismatched_vmid |= BIT(pipe);
		}
	}
	dev_info(dev, "SLIMbus BAM %s ctrl=%#x config=%#x threshold=%#x active=%#x ee_pipes=%#x/%#x/%#x/%#x vmid_mismatch=%#x\n",
		 phase, readl(base + QCOM_SLIM_BAM_CTRL), readl(base + QCOM_SLIM_BAM_CONFIG),
		 readl(base + QCOM_SLIM_BAM_THRESHOLD), active, assigned[0], assigned[1],
		 assigned[2], assigned[3], mismatched_vmid);
	return active;
}

static void qcom_slim_apq8064_bam(struct platform_device *pdev,
				  struct qcom_slim_ctrl *ctrl, u16 version)
{
	struct device *dev = &pdev->dev;
	unsigned int revision, pipes, pipe, ee;
	void __iomem *base;
	struct clk *clock;
	u32 mode, control;

	if (of_property_read_u32(dev->of_node, "qcom,apq8064-audio-bam", &mode))
		return;
	if (version || !ctrl->audio_satellite ||
	    (mode != QCOM_SLIM_BAM_OBSERVE && mode != QCOM_SLIM_BAM_INIT)) {
		dev_warn(dev, "SLIMbus BAM is limited to the APQ8064 audio manager\n");
		return;
	}
	base = devm_platform_ioremap_resource_byname(pdev, "bam");
	if (IS_ERR(base)) {
		dev_warn(dev, "SLIMbus BAM registers unavailable: %ld\n", PTR_ERR(base));
		return;
	}
	clock = devm_clk_get_enabled(dev, "bam");
	if (IS_ERR(clock)) {
		dev_warn(dev, "SLIMbus BAM clock unavailable: %ld\n", PTR_ERR(clock));
		return;
	}
	revision = readl(base + QCOM_SLIM_BAM_REVISION) & 0xff;
	pipes = readl(base + QCOM_SLIM_BAM_NUM_PIPES) & 0xff;
	dev_info(dev, "SLIMbus BAM mode=%u revision=%#x pipes=%u clock=%lu\n",
		 mode, revision, pipes, clk_get_rate(clock));
	if (revision < 2 || revision > 0x2f || !pipes || pipes > 31)
		return;
	if (qcom_slim_bam_snapshot(dev, base, revision, pipes, "before") ||
	    mode == QCOM_SLIM_BAM_OBSERVE)
		return;

	/* Never reset or reassign a pipe that is already in use. */
	control = readl(base + QCOM_SLIM_BAM_CTRL);
	if (!(control & QCOM_SLIM_BAM_ENABLE)) {
		control &= ~QCOM_SLIM_BAM_RESET;
		writel(control | QCOM_SLIM_BAM_RESET, base + QCOM_SLIM_BAM_CTRL);
		writel(control, base + QCOM_SLIM_BAM_CTRL);
		writel(control | QCOM_SLIM_BAM_ENABLE, base + QCOM_SLIM_BAM_CTRL);
		writel(QCOM_SLIM_BAM_LEGACY_THRESHOLD, base + QCOM_SLIM_BAM_THRESHOLD);
		writel(QCOM_SLIM_BAM_LEGACY_CONFIG, base + QCOM_SLIM_BAM_CONFIG);
	}
	if (revision >= 3 && revision <= 0x1f) {
		for (ee = 0; ee < ARRAY_SIZE(qcom_slim_bam_owners); ee++) {
			for (pipe = 0; pipe < pipes; pipe++) {
				void __iomem *reg = base + QCOM_SLIM_BAM_PIPE_TRUST(pipe);
				u32 before, owner = ee | (ee << 8);

				if (!(qcom_slim_bam_owners[ee] & BIT(pipe)))
					continue;
				before = readl(reg);
				if ((before & QCOM_SLIM_BAM_PIPE_OWNER) != owner)
					writel((before & ~QCOM_SLIM_BAM_PIPE_OWNER) | owner, reg);
			}
		}
	}
	/* The manager continues to use its register mailbox. */
	qcom_slim_bam_snapshot(dev, base, revision, pipes, "after");
}
