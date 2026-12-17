// SPDX-License-Identifier: GPL-2.0
/* Copyright (c) 2010, Code Aurora Forum. All rights reserved. */

#include <linux/of.h>
#include <linux/soc/qcom/v500-fabric.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/usb/chipidea.h>
#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/irq.h>
#include <linux/hardirq.h>
#include <linux/mfd/qcom_rpm.h>
#include <linux/of_platform.h>
#include <linux/phy/phy.h>
#include <linux/pm_wakeup.h>
#include <linux/suspend.h>
#include <linux/reset.h>
#include <linux/mfd/syscon.h>
#include <linux/regmap.h>
#include <linux/io.h>
#include <linux/reset-controller.h>
#include <linux/extcon.h>
#include <linux/regulator/consumer.h>
#include <linux/regulator/v500-rpm-sleep.h>
#include <linux/of.h>
#include <linux/soc/qcom/v500-charger.h>

#include "ci.h"
#include "bits.h"

#define HS_PHY_AHB_MODE			0x0098

#define HS_PHY_GENCONFIG		0x009c
#define HS_PHY_TXFIFO_IDLE_FORCE_DIS	BIT(4)

#define HS_PHY_GENCONFIG_2		0x00a0
#define HS_PHY_SESS_VLD_CTRL_EN		BIT(7)
#define HS_PHY_ULPI_TX_PKT_EN_CLR_FIX	BIT(19)

#define HSPHY_SESS_VLD_CTRL		BIT(25)

/* Vendor base starts at 0x200 beyond CI base */
#define HS_PHY_CTRL			0x0040
#define HS_PHY_SEC_CTRL			0x0078
#define HS_PHY_DIG_CLAMP_N		BIT(16)
#define HS_PHY_POR_ASSERT		BIT(0)

struct ci_hdrc_msm {
	struct platform_device *ci;
	struct clk *core_clk;
	struct clk *iface_clk;
	struct clk *fs_clk;
	struct ci_hdrc_platform_data pdata;
	struct reset_controller_dev rcdev;
	bool secondary_phy;
	bool hsic;
	bool standby_clocks_off;
	bool usb_sleep_owner;
	spinlock_t usb_sleep_lock;
	u64 usb_vbus_generation;
	void __iomem *base;
};

static int
ci_hdrc_msm_por_reset(struct reset_controller_dev *r, unsigned long id)
{
	struct ci_hdrc_msm *ci_msm = container_of(r, struct ci_hdrc_msm, rcdev);
	void __iomem *addr = ci_msm->base;
	u32 val;

	if (READ_ONCE(ci_msm->standby_clocks_off))
		return -EIO;

	if (id)
		addr += HS_PHY_SEC_CTRL;
	else
		addr += HS_PHY_CTRL;

	val = readl_relaxed(addr);
	val |= HS_PHY_POR_ASSERT;
	writel(val, addr);
	/*
	 * wait for minimum 10 microseconds as suggested by manual.
	 * Use a slightly larger value since the exact value didn't
	 * work 100% of the time.
	 */
	udelay(12);
	val &= ~HS_PHY_POR_ASSERT;
	writel(val, addr);

	return 0;
}

static const struct reset_control_ops ci_hdrc_msm_reset_ops = {
	.reset = ci_hdrc_msm_por_reset,
};

static void ci_hdrc_msm_revoke_usb_sleep(struct device *dev)
{
	struct ci_hdrc_msm *msm = dev_get_drvdata(dev);
	unsigned long flags;

	if (!msm->usb_sleep_owner)
		return;

	spin_lock_irqsave(&msm->usb_sleep_lock, flags);
	msm->usb_vbus_generation++;
	qcom_rpm_v500_set_usb_sleep_ready(dev, false);
	spin_unlock_irqrestore(&msm->usb_sleep_lock, flags);
}

static void ci_hdrc_msm_notify_vbus_change(struct ci_hdrc *ci)
{
	ci_hdrc_msm_revoke_usb_sleep(ci->dev->parent);
}

static int ci_hdrc_msm_notify_event(struct ci_hdrc *ci, unsigned event)
{
	struct device *dev = ci->dev->parent;
	struct ci_hdrc_msm *msm_ci = dev_get_drvdata(dev);
	int ret;

	switch (event) {
	case CI_HDRC_CONTROLLER_RESET_EVENT:
		ci_hdrc_msm_revoke_usb_sleep(dev);
		dev_dbg(dev, "CI_HDRC_CONTROLLER_RESET_EVENT received\n");

		hw_phymode_configure(ci);
		if (msm_ci->secondary_phy) {
			u32 val = readl_relaxed(msm_ci->base + HS_PHY_SEC_CTRL);
			val |= HS_PHY_DIG_CLAMP_N;
			writel_relaxed(val, msm_ci->base + HS_PHY_SEC_CTRL);
		}

		ret = phy_init(ci->phy);
		if (ret)
			return ret;

		ret = phy_power_on(ci->phy);
		if (ret) {
			phy_exit(ci->phy);
			return ret;
		}

		/* use AHB transactor, allow posted data writes */
		hw_write_id_reg(ci, HS_PHY_AHB_MODE, 0xffffffff, 0x8);

		/* workaround for rx buffer collision issue */
		hw_write_id_reg(ci, HS_PHY_GENCONFIG,
				HS_PHY_TXFIFO_IDLE_FORCE_DIS, 0);

		if (!msm_ci->hsic)
			hw_write_id_reg(ci, HS_PHY_GENCONFIG_2,
					HS_PHY_ULPI_TX_PKT_EN_CLR_FIX, 0);

		if (!IS_ERR(ci->platdata->vbus_extcon.edev) || ci->role_switch) {
			hw_write_id_reg(ci, HS_PHY_GENCONFIG_2,
					HS_PHY_SESS_VLD_CTRL_EN,
					HS_PHY_SESS_VLD_CTRL_EN);
			hw_write(ci, OP_USBCMD, HSPHY_SESS_VLD_CTRL,
				 HSPHY_SESS_VLD_CTRL);

		}
		break;
	case CI_HDRC_CONTROLLER_STOPPED_EVENT:
		ci_hdrc_msm_revoke_usb_sleep(dev);
		dev_dbg(dev, "CI_HDRC_CONTROLLER_STOPPED_EVENT received\n");
		phy_power_off(ci->phy);
		phy_exit(ci->phy);
		break;
	default:
		dev_dbg(dev, "unknown ci_hdrc event\n");
		break;
	}

	return 0;
}

static int ci_hdrc_msm_mux_phy(struct ci_hdrc_msm *ci,
			       struct platform_device *pdev)
{
	struct regmap *regmap;
	struct device *dev = &pdev->dev;
	struct of_phandle_args args;
	u32 val;
	int ret;

	ret = of_parse_phandle_with_fixed_args(dev->of_node, "phy-select", 2, 0,
					       &args);
	if (ret)
		return 0;

	regmap = syscon_node_to_regmap(args.np);
	of_node_put(args.np);
	if (IS_ERR(regmap))
		return PTR_ERR(regmap);

	ret = regmap_write(regmap, args.args[0], args.args[1]);
	if (ret)
		return ret;

	ci->secondary_phy = !!args.args[1];
	if (ci->secondary_phy) {
		val = readl_relaxed(ci->base + HS_PHY_SEC_CTRL);
		val |= HS_PHY_DIG_CLAMP_N;
		writel_relaxed(val, ci->base + HS_PHY_SEC_CTRL);
	}

	return 0;
}

static void ci_hdrc_msm_disable_vddcx(void *data)
{
	regulator_disable(data);
}

static int ci_hdrc_msm_get_vddcx(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct ci_hdrc_msm *msm = dev_get_drvdata(dev);
	struct regulator *vddcx;
	struct resource *resource;
	int ret;

	resource = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!IS_ENABLED(CONFIG_SUSPEND) || !of_machine_is_compatible("lg,v500") ||
	    !resource || resource->start != 0x12500000 ||
	    !of_property_read_bool(dev->of_node, "lge,v500-usb-mem-sleep-owner"))
		return devm_regulator_get_enable_optional(dev, "vddcx");

	vddcx = devm_regulator_get_optional(dev, "vddcx");
	if (IS_ERR(vddcx))
		return PTR_ERR(vddcx);

	ret = regulator_enable(vddcx);
	if (!ret)
		ret = devm_add_action_or_reset(dev, ci_hdrc_msm_disable_vddcx, vddcx);
	if (ret) {
		devm_regulator_put(vddcx);
		return ret;
	}

	spin_lock_init(&msm->usb_sleep_lock);
	ret = qcom_rpm_v500_register_usb_sleep_owner(dev, vddcx);
	if (ret) {
		dev_info(dev, "V500 MEM USB owner unavailable (%d)\n", ret);
		return 0;
	}

	msm->usb_sleep_owner = true;
	msm->pdata.notify_vbus_change = ci_hdrc_msm_notify_vbus_change;
	dev_info(dev, "V500 RPM sleep shadow owner=usb registered=1 policy=detached-only\n");
	return 0;
}

static void v500_usb_release(void *arg)
{
	v500_fabric_vote(V500_USB, 0, 0);
}

static int ci_hdrc_msm_probe(struct platform_device *pdev)
{
	struct ci_hdrc_msm *ci;
	struct platform_device *plat_ci;
	struct clk *clk;
	struct reset_control *reset;
	int ret;
	struct device_node *ulpi_node, *phy_node;

	dev_dbg(&pdev->dev, "ci_hdrc_msm_probe\n");

	ci = devm_kzalloc(&pdev->dev, sizeof(*ci), GFP_KERNEL);
	if (!ci)
		return -ENOMEM;
	platform_set_drvdata(pdev, ci);

	ci->pdata.name = "ci_hdrc_msm";
	ci->pdata.capoffset = DEF_CAPOFFSET;
	ci->pdata.flags	= CI_HDRC_REGS_SHARED | CI_HDRC_DISABLE_STREAMING |
			  CI_HDRC_OVERRIDE_AHB_BURST |
			  CI_HDRC_OVERRIDE_PHY_CONTROL;
	ci->pdata.notify_event = ci_hdrc_msm_notify_event;

	if (of_machine_is_compatible("lg,v500")) {
		ret = v500_fabric_vote(V500_USB, 60000000, 960000000);
		if (ret)
			return ret;
		ret = devm_add_action_or_reset(&pdev->dev, v500_usb_release, NULL);
		if (ret)
			return ret;
	}
	ret = ci_hdrc_msm_get_vddcx(pdev);
	if (ret && ret != -ENODEV)
		return dev_err_probe(&pdev->dev, ret, "Failed to enable VDDCX\n");

	reset = devm_reset_control_get(&pdev->dev, "core");
	if (IS_ERR(reset))
		return PTR_ERR(reset);

	ci->core_clk = clk = devm_clk_get(&pdev->dev, "core");
	if (IS_ERR(clk))
		return PTR_ERR(clk);

	ci->iface_clk = clk = devm_clk_get(&pdev->dev, "iface");
	if (IS_ERR(clk))
		return PTR_ERR(clk);

	ci->fs_clk = clk = devm_clk_get_optional(&pdev->dev, "fs");
	if (IS_ERR(clk))
		return PTR_ERR(clk);

	ci->base = devm_platform_ioremap_resource(pdev, 1);
	if (IS_ERR(ci->base))
		return PTR_ERR(ci->base);

	ci->rcdev.owner = THIS_MODULE;
	ci->rcdev.ops = &ci_hdrc_msm_reset_ops;
	ci->rcdev.of_node = pdev->dev.of_node;
	ci->rcdev.nr_resets = 2;
	ret = devm_reset_controller_register(&pdev->dev, &ci->rcdev);
	if (ret)
		return ret;

	ret = clk_prepare_enable(ci->fs_clk);
	if (ret)
		return ret;

	reset_control_assert(reset);
	usleep_range(10000, 12000);
	reset_control_deassert(reset);

	clk_disable_unprepare(ci->fs_clk);

	ret = clk_prepare_enable(ci->core_clk);
	if (ret)
		return ret;

	ret = clk_prepare_enable(ci->iface_clk);
	if (ret)
		goto err_iface;

	ret = ci_hdrc_msm_mux_phy(ci, pdev);
	if (ret)
		goto err_mux;

	ulpi_node = of_get_child_by_name(pdev->dev.of_node, "ulpi");
	if (ulpi_node) {
		phy_node = of_get_next_available_child(ulpi_node, NULL);
		ci->hsic = of_device_is_compatible(phy_node, "qcom,usb-hsic-phy");
		of_node_put(phy_node);
	}
	of_node_put(ulpi_node);

	plat_ci = ci_hdrc_add_device(&pdev->dev, pdev->resource,
				     pdev->num_resources, &ci->pdata);
	if (IS_ERR(plat_ci)) {
		ret = PTR_ERR(plat_ci);
		if (ret != -EPROBE_DEFER)
			dev_err(&pdev->dev, "ci_hdrc_add_device failed!\n");
		goto err_mux;
	}

	ci->ci = plat_ci;

	pm_runtime_set_active(&pdev->dev);
	pm_runtime_no_callbacks(&pdev->dev);
	pm_runtime_enable(&pdev->dev);

	return 0;

err_mux:
	clk_disable_unprepare(ci->iface_clk);
err_iface:
	clk_disable_unprepare(ci->core_clk);
	return ret;
}

static int ci_hdrc_msm_runtime_suspend(struct device *dev)
{
	struct ci_hdrc_msm *ci = dev_get_drvdata(dev);

	clk_disable_unprepare(ci->iface_clk);
	clk_disable_unprepare(ci->core_clk);
	v500_fabric_vote(V500_USB, 0, 0);

	return 0;
}

static int ci_hdrc_msm_runtime_resume(struct device *dev)
{
	struct ci_hdrc_msm *ci = dev_get_drvdata(dev);
	int ret;

	ret = v500_fabric_vote(V500_USB, 60000000, 960000000);
	if (ret)
		return ret;
	ret = clk_prepare_enable(ci->core_clk);
	if (ret)
		return ret;

	ret = v500_fabric_vote(V500_USB, 60000000, 960000000);
	if (ret)
		return ret;
	ret = clk_prepare_enable(ci->iface_clk);
	if (ret)
		clk_disable_unprepare(ci->core_clk);

	return ret;
}

static bool ci_hdrc_msm_standby_log(struct device *dev, bool off)
{
	struct ci_hdrc_msm *msm = dev_get_drvdata(dev);
	bool ahb_on = __clk_is_enabled(msm->iface_clk);
	unsigned long daytona;
	int ret;

	ret = qcom_rpm_v500_daytona_rate(&daytona);
	if (ret)
		dev_info(dev, "V500 standby USB: clock references %s, AHB gate enabled=%d, Daytona RPM status unavailable (%d)\n",
			 off ? "released" : "restored", ahb_on, ret);
	else
		dev_info(dev, "V500 standby USB: clock references %s, AHB gate enabled=%d, Daytona RPM %lu Hz\n",
			 off ? "released" : "restored", ahb_on, daytona);

	return !ret && !ahb_on && !daytona;
}

static int ci_hdrc_msm_standby_resume(struct device *dev)
{
	struct ci_hdrc_msm *msm = dev_get_drvdata(dev);
	struct ci_hdrc *ci;
	int ret;

	ci_hdrc_msm_revoke_usb_sleep(dev);
	if (!READ_ONCE(msm->standby_clocks_off))
		return 0;

	ret = ci_hdrc_msm_runtime_resume(dev);
	if (ret) {
		dev_err(dev, "V500 standby USB: clock restore failed (%d)\n", ret);
		return ret;
	}

	WRITE_ONCE(msm->standby_clocks_off, false);
	ci = platform_get_drvdata(msm->ci);
	if (ci)
		WRITE_ONCE(ci->v500_parent_clocks_off, false);
	ci_hdrc_msm_standby_log(dev, false);
	return 0;
}

#ifdef CONFIG_SUSPEND
static bool ci_hdrc_msm_v500_vbus_detached(struct device *dev, struct phy *phy)
{
	struct platform_device *vbus;
	struct device_node *node, *phy_extcon;
	bool present;
	int irq;
	bool detached = false;

	node = of_parse_phandle(dev->of_node, "extcon", 0);
	if (!node)
		return false;
	phy_extcon = of_parse_phandle(phy->dev.of_node, "extcon", 0);
	vbus = phy_extcon == node &&
	       of_device_is_compatible(node, "qcom,pm8921-usb-vbus") ?
		of_find_device_by_node(node) : NULL;
	of_node_put(phy_extcon);
	of_node_put(node);
	if (!vbus)
		return false;

	/*
	 * The PHY lock excludes new PHY users and the PHY's notifier has
	 * been unregistered. Drain the PMIC IRQ thread, which can still be
	 * walking the old raw notifier chain. Keep USBIN_VALID enabled.
	 */
	if (device_may_wakeup(&vbus->dev)) {
		irq = platform_get_irq(vbus, 0);
		if (irq >= 0) {
			synchronize_irq(irq);
			if (!irq_get_irqchip_state(irq, IRQCHIP_STATE_LINE_LEVEL, &present))
				detached = !present;
		}
	}
	put_device(&vbus->dev);
	return detached;
}

static int ci_hdrc_msm_publish_usb_sleep(struct device *dev, struct ci_hdrc *ci,
					u64 generation, bool clocks_off)
{
	struct ci_hdrc_msm *msm = dev_get_drvdata(dev);
	unsigned long flags;
	int ret = -EBUSY;

	if (!clocks_off || pm_wakeup_pending())
		return ret;

	/* Serialize publication with the VBUS notifier's revocation. */
	spin_lock_irqsave(&msm->usb_sleep_lock, flags);
	if (msm->usb_vbus_generation == generation &&
	    !READ_ONCE(ci->vbus_active) && !READ_ONCE(ci->wakeup_int))
		ret = qcom_rpm_v500_set_usb_sleep_ready(dev, true);
	spin_unlock_irqrestore(&msm->usb_sleep_lock, flags);

	return ret;
}

static int ci_hdrc_msm_standby_suspend_late(struct device *dev)
{
	struct ci_hdrc_msm *msm = dev_get_drvdata(dev);
	struct ci_hdrc *ci = platform_get_drvdata(msm->ci);
	struct phy *phy;
	enum ci_hw_regs port;
	bool mem = pm_suspend_target_state == PM_SUSPEND_MEM;
	bool clocks_off;
	unsigned long flags;
	u64 generation = 0;
	int ret;

	if (!of_machine_is_compatible("lg,v500") || v500_charger_active() ||
	    (pm_suspend_target_state != PM_SUSPEND_TO_IDLE &&
	     !(mem && msm->usb_sleep_owner)) || !ci ||
	    READ_ONCE(msm->standby_clocks_off) || READ_ONCE(ci->vbus_active) ||
	    READ_ONCE(ci->role) != CI_ROLE_GADGET || !READ_ONCE(ci->in_lpm) ||
	    !ci->is_otg || IS_ERR_OR_NULL(ci->platdata->vbus_extcon.edev))
		return 0;

	phy = ci->phy;
	if (!phy ||
	    !of_device_is_compatible(phy->dev.of_node, "qcom,usb-hs-phy-apq8064"))
		return 0;

	mutex_lock(&phy->mutex);
	if (phy->power_count) {
		dev_info(dev, "V500 standby USB: powered PHY, keeping controller clocks\n");
		goto unlock_phy;
	}
	if (mem) {
		spin_lock_irqsave(&msm->usb_sleep_lock, flags);
		generation = msm->usb_vbus_generation;
		spin_unlock_irqrestore(&msm->usb_sleep_lock, flags);
	}
	if (!__clk_is_enabled(msm->iface_clk) ||
	    !__clk_is_enabled(msm->core_clk) ||
	    !ci_hdrc_msm_v500_vbus_detached(dev, phy))
		goto unlock_phy;

	port = ci->hw_bank.lpm ? OP_DEVLC : OP_PORTSC;
	if (!hw_read(ci, port, PORTSC_PHCD(ci->hw_bank.lpm))) {
		dev_info(dev, "V500 standby USB: PHCD clear, keeping controller clocks\n");
		goto unlock_phy;
	}

	/* A late PMIC attach wakes the system and is replayed by CI on resume. */
	WRITE_ONCE(ci->v500_parent_clocks_off, true);
	WRITE_ONCE(msm->standby_clocks_off, true);
	ci_hdrc_msm_runtime_suspend(dev);
	mutex_unlock(&phy->mutex);
	clocks_off = ci_hdrc_msm_standby_log(dev, true);
	if (mem) {
		ret = ci_hdrc_msm_publish_usb_sleep(dev, ci, generation, clocks_off);
		dev_info(dev, "V500 MEM USB owner: generation=%llu ready=%d result=%d\n",
			 generation, !ret, ret);
		if (ret)
			ci_hdrc_msm_standby_resume(dev);
	}
	return 0;

unlock_phy:
	mutex_unlock(&phy->mutex);
	return 0;
}
#endif

static const struct dev_pm_ops ci_hdrc_msm_pm_ops = {
#ifdef CONFIG_SUSPEND
	.suspend_late = ci_hdrc_msm_standby_suspend_late,
	.resume_early = ci_hdrc_msm_standby_resume,
	/* Retry a failed early restore before the CI child resumes. */
	.resume = ci_hdrc_msm_standby_resume,
#endif
};

static int ci_hdrc_msm_remove(struct platform_device *pdev)
{
	struct ci_hdrc_msm *ci = platform_get_drvdata(pdev);

	ci_hdrc_msm_standby_resume(&pdev->dev);
	pm_runtime_disable(&pdev->dev);
	ci_hdrc_remove_device(ci->ci);
	if (!READ_ONCE(ci->standby_clocks_off)) {
		clk_disable_unprepare(ci->iface_clk);
		clk_disable_unprepare(ci->core_clk);
	}

	return 0;
}

static const struct of_device_id msm_ci_dt_match[] = {
	{ .compatible = "qcom,ci-hdrc", },
	{ }
};
MODULE_DEVICE_TABLE(of, msm_ci_dt_match);

static struct platform_driver ci_hdrc_msm_driver = {
	.probe = ci_hdrc_msm_probe,
	.remove = ci_hdrc_msm_remove,
	.driver = {
		.name = "msm_hsusb",
		.of_match_table = msm_ci_dt_match,
		.pm = pm_ptr(&ci_hdrc_msm_pm_ops),
	},
};

module_platform_driver(ci_hdrc_msm_driver);

MODULE_ALIAS("platform:msm_hsusb");
MODULE_ALIAS("platform:ci13xxx_msm");
MODULE_LICENSE("GPL v2");
