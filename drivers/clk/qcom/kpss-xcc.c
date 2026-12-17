// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2018, The Linux Foundation. All rights reserved.

#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/err.h>
#include <linux/io.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/soc/qcom/v500-krait.h>
#include <linux/soc/qcom/v500-pxo.h>
#include <linux/suspend.h>
#include <soc/qcom/v500-secondary.h>

static const struct clk_parent_data aux_parents[] = {
	{ .fw_name = "pll8_vote", .name = "pll8_vote" },
	{ .fw_name = "pxo", .name = "pxo_board" },
};

static const u32 aux_parent_map[] = {
	3,
	0,
};

static const struct of_device_id kpss_xcc_match_table[] = {
	{ .compatible = "qcom,kpss-acc-v1", .data = (void *)1UL },
	{ .compatible = "qcom,kpss-gcc" },
	{}
};
MODULE_DEVICE_TABLE(of, kpss_xcc_match_table);

/* The slot lifetime ends before devres releases either the clock or MMIO. */
struct v500_kpss_mux {
	struct clk_hw *hw;
	void __iomem *sel;
	bool qualified;
};

static DEFINE_RAW_SPINLOCK(v500_mux_lock);
static struct v500_kpss_mux v500_muxes[5];

static void v500_kpss_forget(void *data)
{
	struct v500_kpss_mux *mux = data;
	unsigned long flags;

	raw_spin_lock_irqsave(&v500_mux_lock, flags);
	*mux = (struct v500_kpss_mux){};
	raw_spin_unlock_irqrestore(&v500_mux_lock, flags);
}

static int v500_kpss_track(struct platform_device *pdev, struct clk_hw *hw,
			   void __iomem *sel, const char *name)
{
	static const struct {
		resource_size_t base;
		const char *name;
	} expected[] = {
		{ 0x02088000, "acpu0_aux" }, { 0x02098000, "acpu1_aux" },
		{ 0x020a8000, "acpu2_aux" }, { 0x020b8000, "acpu3_aux" },
		{ 0x02011000, "acpu_l2_aux" },
	};
	struct resource *res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	struct device *dev = &pdev->dev;
	struct v500_kpss_mux *mux;
	unsigned long flags;
	unsigned int i;

	if (!of_machine_is_compatible("lg,v500") ||
	    !of_property_read_bool(dev->of_node, "lge,v500-kpss-pxo-owner"))
		return 0;
	BUILD_BUG_ON(ARRAY_SIZE(expected) != ARRAY_SIZE(v500_muxes));
	for (i = 0; i < ARRAY_SIZE(expected); i++)
		if (res && res->start == expected[i].base && !strcmp(name, expected[i].name))
			break;
	if (i == ARRAY_SIZE(expected) || resource_size(res) < 0x2c ||
	    !of_device_is_compatible(dev->of_node, i == 4 ? "qcom,kpss-gcc" :
							      "qcom,kpss-acc-v1"))
		return -EINVAL;
	mux = &v500_muxes[i];
	raw_spin_lock_irqsave(&v500_mux_lock, flags);
	if (mux->hw) {
		raw_spin_unlock_irqrestore(&v500_mux_lock, flags);
		return -EBUSY;
	}
	mux->hw = hw;
	mux->sel = sel;
	raw_spin_unlock_irqrestore(&v500_mux_lock, flags);
	dev_set_drvdata(dev, mux);
	return devm_add_action_or_reset(dev, v500_kpss_forget, mux);
}

/* Resolve the actual CCF parent objects after deferred providers have bound.
 * A legacy name fallback to pxo_board leaves this path unqualified.
 */
static int v500_kpss_suspend_late(struct device *dev)
{
	struct v500_kpss_mux *mux = dev_get_drvdata(dev);
	struct clk_hw *pll8, *pxo;
	const char *expected = of_property_read_bool(dev->of_node, "lge,v500-rpm-pll8-input") ? "pll8" : "pll8_vote";

	if (!mux || pm_suspend_target_state != PM_SUSPEND_MEM)
		return 0;
	pll8 = clk_hw_get_parent_by_index(mux->hw, 0);
	pxo = clk_hw_get_parent_by_index(mux->hw, 1);
	WRITE_ONCE(mux->qualified, pll8 && pxo &&
		   !strcmp(clk_hw_get_name(pll8), expected) &&
		   !strcmp(clk_hw_get_name(pxo), "v500_pxo"));
	return 0;
}

static void v500_kpss_complete(struct device *dev)
{
	struct v500_kpss_mux *mux = dev_get_drvdata(dev);

	if (mux)
		WRITE_ONCE(mux->qualified, false);
}

static const struct dev_pm_ops v500_kpss_pm = {
	.suspend_late = v500_kpss_suspend_late,
	.complete = v500_kpss_complete,
};

#if IS_BUILTIN(CONFIG_KPSS_XCC)
bool v500_krait_hsfs_pxo_ready(void)
{
	unsigned int i;
	bool ready = false;

	if (!irqs_disabled() || pm_suspend_target_state != PM_SUSPEND_MEM ||
	    !v500_krait_platform_clocks_ready() || !v500_secondaries_powered_down())
		return false;
	raw_spin_lock(&v500_mux_lock);
	for (i = 0; i < ARRAY_SIZE(v500_muxes); i++)
		if (!READ_ONCE(v500_muxes[i].qualified) || !v500_muxes[i].sel)
			goto out;
	/* CPU1-3 are physically collapsed. Only access CPU0 and live L2.
	 * 3 = PLL8, 0 = direct PXO. Reserved values cannot release PXO.
	 * The reference for PLL8 itself is a separate GCC demand.
	 */
	ready = (readl(v500_muxes[0].sel) & 3) == 3 &&
		(readl(v500_muxes[4].sel) & 3) == 3;
out:
	raw_spin_unlock(&v500_mux_lock);
	return ready;
}
EXPORT_SYMBOL_GPL(v500_krait_hsfs_pxo_ready);
#endif

static const struct clk_parent_data *v500_kpss_parents(struct device *dev)
{
	struct clk_parent_data *parents;
	const struct clk_hw *rpm_pll8;
	struct clk *vote;

	if (!of_machine_is_compatible("lg,v500") ||
	    !of_property_read_bool(dev->of_node, "lge,v500-kpss-pxo-owner") ||
	    !of_property_read_bool(dev->of_node, "lge,v500-rpm-pll8-input"))
		return aux_parents;
	vote = devm_clk_get(dev, "pll8_vote");
	if (IS_ERR(vote))
		return ERR_CAST(vote);
	rpm_pll8 = v500_gcc_kpss_pll8_parent(__clk_get_hw(vote));
	if (!rpm_pll8) {
		dev_info(dev, "V500 KPSS: keeping AP PLL8 vote; RPM handoff unavailable\n");
		return aux_parents;
	}
	parents = devm_kmemdup(dev, aux_parents, sizeof(aux_parents), GFP_KERNEL);
	if (!parents)
		return ERR_PTR(-ENOMEM);
	parents[0] = (struct clk_parent_data){ .hw = rpm_pll8 };
	dev_info(dev, "V500 KPSS: 384 MHz secondary parent backed by RPM PLL8 vote\n");
	return parents;
}

static int kpss_xcc_driver_probe(struct platform_device *pdev)
{
	const struct of_device_id *id;
	const struct clk_parent_data *parents;
	void __iomem *base;
	struct clk_hw *hw;
	const char *name;
	int ret;

	id = of_match_device(kpss_xcc_match_table, &pdev->dev);
	if (!id)
		return -ENODEV;

	base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(base))
		return PTR_ERR(base);

	if (id->data) {
		if (of_property_read_string_index(pdev->dev.of_node,
						  "clock-output-names",
						  0, &name))
			return -ENODEV;
		base += 0x14;
	} else {
		name = "acpu_l2_aux";
		base += 0x28;
	}

	parents = v500_kpss_parents(&pdev->dev);
	if (IS_ERR(parents))
		return PTR_ERR(parents);
	hw = devm_clk_hw_register_mux_parent_data_table(&pdev->dev, name, parents,
							ARRAY_SIZE(aux_parents), 0,
							base, 0, 0x3,
							0, aux_parent_map, NULL);

	if (IS_ERR(hw))
		return PTR_ERR(hw);
	ret = v500_kpss_track(pdev, hw, base, name);
	if (ret)
		return ret;
	if (of_find_property(pdev->dev.of_node, "#clock-cells", NULL))
		return devm_of_clk_add_hw_provider(&pdev->dev, of_clk_hw_simple_get, hw);
	return 0;
}

static struct platform_driver kpss_xcc_driver = {
	.probe = kpss_xcc_driver_probe,
	.driver = {
		.name = "kpss-xcc",
		.of_match_table = kpss_xcc_match_table,
		.pm = pm_sleep_ptr(&v500_kpss_pm),
	},
};
module_platform_driver(kpss_xcc_driver);

MODULE_DESCRIPTION("Krait Processor Sub System (KPSS) Clock Driver");
MODULE_LICENSE("GPL v2");
MODULE_ALIAS("platform:kpss-xcc");
