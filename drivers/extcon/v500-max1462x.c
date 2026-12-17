// SPDX-License-Identifier: GPL-2.0-only
#include <linux/delay.h>
#include <linux/extcon.h>
#include <linux/extcon-provider.h>
#include <linux/gpio/consumer.h>
#include <linux/input.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/workqueue.h>

#define MAX1462X_DEBOUNCE_MS 75
#define MAX1462X_MODE_SETTLE_MS 25

struct v500_headset {
	struct device *dev;
	struct extcon_dev *extcon;
	struct input_dev *input;
	struct gpio_desc *insert;
	struct gpio_desc *mode;
	struct gpio_desc *mic;
	struct delayed_work detect;
};

static const unsigned int v500_headset_cables[] = {
	EXTCON_JACK_HEADPHONE, EXTCON_JACK_MICROPHONE, EXTCON_NONE,
};

static void v500_headset_detect(struct work_struct *work)
{
	struct v500_headset *jack = container_of(to_delayed_work(work), struct v500_headset, detect);
	int inserted, microphone = 0;
	int ret;

	inserted = gpiod_get_value_cansleep(jack->insert);
	if (inserted < 0)
		goto error;

	if (inserted) {
		ret = gpiod_direction_output(jack->mode, 1);
		if (ret)
			goto error;
		msleep(MAX1462X_MODE_SETTLE_MS);
		inserted = gpiod_get_value_cansleep(jack->insert);
		microphone = gpiod_get_value_cansleep(jack->mic);
		if (inserted < 0 || microphone < 0) {
			gpiod_direction_input(jack->mode);
			goto error;
		}
	}

	if (!inserted || !microphone) {
		ret = gpiod_direction_input(jack->mode);
		if (ret)
			goto error;
	}

	extcon_set_state(jack->extcon, EXTCON_JACK_HEADPHONE, inserted);
	extcon_set_state(jack->extcon, EXTCON_JACK_MICROPHONE, inserted && microphone);
	extcon_sync(jack->extcon, EXTCON_JACK_HEADPHONE);
	extcon_sync(jack->extcon, EXTCON_JACK_MICROPHONE);
	input_report_switch(jack->input, SW_HEADPHONE_INSERT, inserted);
	input_report_switch(jack->input, SW_MICROPHONE_INSERT, inserted && microphone);
	input_sync(jack->input);
	return;

error:
	dev_warn_ratelimited(jack->dev, "cannot read headset switch\n");
}

static irqreturn_t v500_headset_irq(int irq, void *data)
{
	struct v500_headset *jack = data;
	mod_delayed_work(system_wq, &jack->detect, msecs_to_jiffies(MAX1462X_DEBOUNCE_MS));
	return IRQ_HANDLED;
}

static void v500_headset_cancel(void *data)
{
	struct v500_headset *jack = data;
	cancel_delayed_work_sync(&jack->detect);
	gpiod_direction_input(jack->mode);
}

static int v500_headset_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct v500_headset *jack;
	int irq, ret;

	jack = devm_kzalloc(dev, sizeof(*jack), GFP_KERNEL);
	if (!jack)
		return -ENOMEM;
	jack->dev = dev;
	jack->insert = devm_gpiod_get(dev, "insert", GPIOD_IN);
	if (IS_ERR(jack->insert))
		return dev_err_probe(dev, PTR_ERR(jack->insert), "headset insertion GPIO\n");
	jack->mode = devm_gpiod_get(dev, "mode", GPIOD_IN);
	if (IS_ERR(jack->mode))
		return dev_err_probe(dev, PTR_ERR(jack->mode), "headset mode GPIO\n");
	jack->mic = devm_gpiod_get(dev, "microphone", GPIOD_IN);
	if (IS_ERR(jack->mic))
		return dev_err_probe(dev, PTR_ERR(jack->mic), "headset microphone GPIO\n");

	jack->extcon = devm_extcon_dev_allocate(dev, v500_headset_cables);
	if (IS_ERR(jack->extcon))
		return PTR_ERR(jack->extcon);
	ret = devm_extcon_dev_register(dev, jack->extcon);
	if (ret)
		return dev_err_probe(dev, ret, "headset extcon registration\n");

	jack->input = devm_input_allocate_device(dev);
	if (!jack->input)
		return -ENOMEM;
	jack->input->name = "LG V500 headset jack";
	jack->input->id.bustype = BUS_HOST;
	input_set_capability(jack->input, EV_SW, SW_HEADPHONE_INSERT);
	input_set_capability(jack->input, EV_SW, SW_MICROPHONE_INSERT);
	ret = input_register_device(jack->input);
	if (ret)
		return dev_err_probe(dev, ret, "headset input registration\n");

	irq = gpiod_to_irq(jack->insert);
	if (irq < 0)
		return dev_err_probe(dev, irq, "headset insertion IRQ\n");
	INIT_DELAYED_WORK(&jack->detect, v500_headset_detect);
	ret = devm_add_action_or_reset(dev, v500_headset_cancel, jack);
	if (ret)
		return ret;
	ret = devm_request_threaded_irq(dev, irq, NULL, v500_headset_irq,
				       IRQF_ONESHOT | IRQF_TRIGGER_FALLING | IRQF_TRIGGER_RISING,
				       dev_name(dev), jack);
	if (ret)
		return dev_err_probe(dev, ret, "headset insertion IRQ request\n");
	platform_set_drvdata(pdev, jack);
	schedule_delayed_work(&jack->detect, 0);
	return 0;
}

static int v500_headset_resume(struct device *dev)
{
	struct v500_headset *jack = dev_get_drvdata(dev);
	mod_delayed_work(system_wq, &jack->detect, msecs_to_jiffies(MAX1462X_DEBOUNCE_MS));
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(v500_headset_pm, NULL, v500_headset_resume);

static const struct of_device_id v500_headset_of_match[] = {
	{ .compatible = "lge,v500-max1462x" },
	{}
};
MODULE_DEVICE_TABLE(of, v500_headset_of_match);

static struct platform_driver v500_headset_driver = {
	.probe = v500_headset_probe,
	.driver = {
		.name = "v500-max1462x",
		.of_match_table = v500_headset_of_match,
		.pm = pm_sleep_ptr(&v500_headset_pm),
	},
};
module_platform_driver(v500_headset_driver);

MODULE_DESCRIPTION("LG V500 MAX1462x headset detection");
MODULE_LICENSE("GPL");
