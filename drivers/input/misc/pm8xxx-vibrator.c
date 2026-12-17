// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2010-2011, Code Aurora Forum. All rights reserved.
 */

#include <linux/delay.h>
#include <linux/errno.h>
#include <linux/input.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/platform_device.h>
#include <linux/reboot.h>
#include <linux/regmap.h>
#include <linux/slab.h>
#include <linux/spinlock.h>

#define VIB_MAX_LEVEL_mV	(3100)
#define VIB_MIN_LEVEL_mV	(1200)
#define VIB_PER_STEP_mV		(100)

#define MAX_FF_SPEED		0xff
#define V500_POWEROFF_PULSE_MS	500

struct pm8xxx_regs {
	unsigned int enable_addr;
	unsigned int enable_mask;

	unsigned int drv_addr;
	unsigned int drv_mask;
	unsigned int drv_shift;
	unsigned int drv_en_manual_mask;
};

static const struct pm8xxx_regs pm8058_regs = {
	.drv_addr = 0x4A,
	.drv_mask = 0xf8,
	.drv_shift = 3,
	.drv_en_manual_mask = 0xfc,
};

static struct pm8xxx_regs pm8916_regs = {
	.enable_addr = 0xc046,
	.enable_mask = BIT(7),
	.drv_addr = 0xc041,
	.drv_mask = 0x1F,
	.drv_shift = 0,
	.drv_en_manual_mask = 0,
};

/**
 * struct pm8xxx_vib - structure to hold vibrator data
 * @vib_input_dev: input device supporting force feedback
 * @work: work structure to set the vibration parameters
 * @regmap: regmap for register read/write
 * @regs: registers' info
 * @speed: speed of vibration set from userland
 * @max_mv: maximum board drive voltage in millivolts
 * @reboot_notifier: records the kernel shutdown action on V500
 * @effect_lock: serializes effect submission with shutdown
 * @powering_off: kernel selected power-off
 * @effects_blocked: no new force-feedback work may be queued
 */
struct pm8xxx_vib {
	struct input_dev *vib_input_dev;
	struct work_struct work;
	struct regmap *regmap;
	const struct pm8xxx_regs *regs;
	int speed;
	unsigned int max_mv;
	struct notifier_block reboot_notifier;
	spinlock_t effect_lock;
	bool powering_off;
	bool effects_blocked;
};

/**
 * pm8xxx_vib_set - handler to start/stop vibration
 * @vib: pointer to vibrator structure
 * @level: voltage selector, or zero to stop
 */
static int pm8xxx_vib_set(struct pm8xxx_vib *vib, unsigned int level)
{
	const struct pm8xxx_regs *regs = vib->regs;
	int rc;

	rc = regmap_update_bits(vib->regmap, regs->drv_addr, regs->drv_mask,
				level << regs->drv_shift);
	if (rc)
		return rc;

	if (regs->enable_mask)
		return regmap_update_bits(vib->regmap, regs->enable_addr,
					  regs->enable_mask,
					  level ? regs->enable_mask : 0);

	return 0;
}

/**
 * pm8xxx_work_handler - worker to set vibration level
 * @work: pointer to work_struct
 */
static void pm8xxx_work_handler(struct work_struct *work)
{
	struct pm8xxx_vib *vib = container_of(work, struct pm8xxx_vib, work);
	unsigned int speed = READ_ONCE(vib->speed);
	unsigned int level = 0;
	int rc;

	if (speed)
		level = (VIB_MIN_LEVEL_mV +
			 DIV_ROUND_CLOSEST((vib->max_mv - VIB_MIN_LEVEL_mV) * speed,
					   MAX_FF_SPEED)) / VIB_PER_STEP_mV;

	rc = pm8xxx_vib_set(vib, level);
	if (rc)
		dev_err_ratelimited(vib->vib_input_dev->dev.parent,
				    "failed to set vibrator level %u: %d\n",
				    level, rc);
	else
		dev_dbg(vib->vib_input_dev->dev.parent, "drive %u mV\n",
			level * VIB_PER_STEP_mV);
}

/**
 * pm8xxx_vib_close - callback of input close callback
 * @dev: input device pointer
 *
 * Turns off the vibrator.
 */
static void pm8xxx_vib_close(struct input_dev *dev)
{
	struct pm8xxx_vib *vib = input_get_drvdata(dev);

	cancel_work_sync(&vib->work);
	pm8xxx_vib_set(vib, 0);
}

/**
 * pm8xxx_vib_play_effect - function to handle vib effects.
 * @dev: input device pointer
 * @data: data of effect
 * @effect: effect to play
 *
 * Currently this driver supports only rumble effects.
 */
static int pm8xxx_vib_play_effect(struct input_dev *dev, void *data,
				  struct ff_effect *effect)
{
	struct pm8xxx_vib *vib = input_get_drvdata(dev);

	unsigned int speed = effect->u.rumble.strong_magnitude >> 8;
	unsigned long flags;

	if (!speed)
		speed = effect->u.rumble.weak_magnitude >> 9;
	spin_lock_irqsave(&vib->effect_lock, flags);
	if (!vib->effects_blocked) {
		WRITE_ONCE(vib->speed, speed);
		schedule_work(&vib->work);
	}
	spin_unlock_irqrestore(&vib->effect_lock, flags);

	return 0;
}

static int pm8xxx_vib_reboot_notify(struct notifier_block *nb,
				   unsigned long action, void *unused)
{
	struct pm8xxx_vib *vib = container_of(nb, struct pm8xxx_vib,
					       reboot_notifier);

	vib->powering_off = action == SYS_POWER_OFF;
	return NOTIFY_DONE;
}

static void pm8xxx_vib_shutdown(struct platform_device *pdev)
{
	struct pm8xxx_vib *vib = platform_get_drvdata(pdev);
	unsigned long flags;
	int ret;

	if (!vib->powering_off)
		return;

	/* Finish before the parent PMIC goes away, without racing input close. */
	mutex_lock(&vib->vib_input_dev->mutex);
	spin_lock_irqsave(&vib->effect_lock, flags);
	vib->effects_blocked = true;
	spin_unlock_irqrestore(&vib->effect_lock, flags);
	cancel_work_sync(&vib->work);

	ret = pm8xxx_vib_set(vib, vib->max_mv / VIB_PER_STEP_mV);
	if (ret)
		dev_warn(&pdev->dev, "power-off pulse start failed: %d\n", ret);
	else {
		dev_info(&pdev->dev, "V500 power-off pulse: %u ms\n",
			 V500_POWEROFF_PULSE_MS);
		msleep(V500_POWEROFF_PULSE_MS);
	}

	ret = pm8xxx_vib_set(vib, 0);
	if (ret)
		dev_warn(&pdev->dev, "power-off pulse stop failed: %d\n", ret);
	mutex_unlock(&vib->vib_input_dev->mutex);
}

static int pm8xxx_vib_probe(struct platform_device *pdev)
{
	struct pm8xxx_vib *vib;
	struct input_dev *input_dev;
	int error;
	unsigned int val;
	const struct pm8xxx_regs *regs;
	u32 max_uv;

	vib = devm_kzalloc(&pdev->dev, sizeof(*vib), GFP_KERNEL);
	if (!vib)
		return -ENOMEM;

	vib->regmap = dev_get_regmap(pdev->dev.parent, NULL);
	if (!vib->regmap)
		return -ENODEV;

	input_dev = devm_input_allocate_device(&pdev->dev);
	if (!input_dev)
		return -ENOMEM;

	INIT_WORK(&vib->work, pm8xxx_work_handler);
	spin_lock_init(&vib->effect_lock);
	vib->vib_input_dev = input_dev;

	regs = of_device_get_match_data(&pdev->dev);
	vib->max_mv = VIB_MAX_LEVEL_mV;
	if (of_find_property(pdev->dev.of_node, "qcom,drive-max-microvolt", NULL)) {
		error = of_property_read_u32(pdev->dev.of_node, "qcom,drive-max-microvolt",
					     &max_uv);
		if (error || max_uv < VIB_MIN_LEVEL_mV * 1000 ||
		    max_uv > VIB_MAX_LEVEL_mV * 1000 || max_uv % (VIB_PER_STEP_mV * 1000))
			return dev_err_probe(&pdev->dev, -EINVAL, "invalid drive voltage limit\n");
		vib->max_mv = max_uv / 1000;
	}

	/* operate in manual mode */
	error = regmap_read(vib->regmap, regs->drv_addr, &val);
	if (error < 0)
		return error;

	val &= regs->drv_en_manual_mask & ~regs->drv_mask;
	error = regmap_write(vib->regmap, regs->drv_addr, val);
	if (error < 0)
		return error;

	vib->regs = regs;

	input_dev->name = "pm8xxx_vib_ffmemless";
	input_dev->id.version = 1;
	input_dev->close = pm8xxx_vib_close;
	input_set_drvdata(input_dev, vib);
	input_set_capability(vib->vib_input_dev, EV_FF, FF_RUMBLE);

	error = input_ff_create_memless(input_dev, NULL,
					pm8xxx_vib_play_effect);
	if (error) {
		dev_err(&pdev->dev,
			"couldn't register vibrator as FF device\n");
		return error;
	}

	error = input_register_device(input_dev);
	if (error) {
		dev_err(&pdev->dev, "couldn't register input device\n");
		return error;
	}

	platform_set_drvdata(pdev, vib);
	if (of_machine_is_compatible("lg,v500") &&
	    of_device_is_compatible(pdev->dev.of_node, "qcom,pm8921-vib")) {
		vib->reboot_notifier.notifier_call = pm8xxx_vib_reboot_notify;
		error = devm_register_reboot_notifier(&pdev->dev,
						     &vib->reboot_notifier);
		if (error)
			dev_warn(&pdev->dev, "power-off pulse unavailable: %d\n", error);
	}
	return 0;
}

static int __maybe_unused pm8xxx_vib_suspend(struct device *dev)
{
	struct pm8xxx_vib *vib = dev_get_drvdata(dev);

	cancel_work_sync(&vib->work);
	return pm8xxx_vib_set(vib, 0);
}

static SIMPLE_DEV_PM_OPS(pm8xxx_vib_pm_ops, pm8xxx_vib_suspend, NULL);

static const struct of_device_id pm8xxx_vib_id_table[] = {
	{ .compatible = "qcom,pm8058-vib", .data = &pm8058_regs },
	{ .compatible = "qcom,pm8921-vib", .data = &pm8058_regs },
	{ .compatible = "qcom,pm8916-vib", .data = &pm8916_regs },
	{ }
};
MODULE_DEVICE_TABLE(of, pm8xxx_vib_id_table);

static struct platform_driver pm8xxx_vib_driver = {
	.probe		= pm8xxx_vib_probe,
	.shutdown	= pm8xxx_vib_shutdown,
	.driver		= {
		.name	= "pm8xxx-vib",
		.pm	= &pm8xxx_vib_pm_ops,
		.of_match_table = pm8xxx_vib_id_table,
	},
};
module_platform_driver(pm8xxx_vib_driver);

MODULE_ALIAS("platform:pm8xxx_vib");
MODULE_DESCRIPTION("PMIC8xxx vibrator driver based on ff-memless framework");
MODULE_LICENSE("GPL v2");
MODULE_AUTHOR("Amy Maloche <amaloche@codeaurora.org>");
