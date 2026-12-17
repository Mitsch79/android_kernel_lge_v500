// SPDX-License-Identifier: GPL-2.0-only
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/pinctrl/consumer.h>
#include <linux/regulator/consumer.h>
#include <linux/slab.h>

#include "slimbus.h"

#define WCD9310_CHIP_ID 0x804
#define WCD9310_CHIP_VERSION 0x808
#define WCD9310_VERSION_MASK GENMASK(4, 0)

static bool v500_skip_codec_power;
module_param(v500_skip_codec_power, bool, 0600);
MODULE_PARM_DESC(v500_skip_codec_power, "Keep the WCD9310 probe from enabling its supplies or reset GPIO");

static unsigned int v500_codec_probe_mode;
module_param(v500_codec_probe_mode, uint, 0600);
MODULE_PARM_DESC(v500_codec_probe_mode, "V500 codec test: 1 supplies only, 2 release reset without address query, 3 assert reset only");

struct wcd9310 {
	struct device *dev;
	struct gpio_desc *reset;
	struct regulator_bulk_data supplies[2];
};

#if IS_ENABLED(CONFIG_SND_SOC_V500_AUDIO)
#include "v500-wcd9310-audio.h"
#endif

static void wcd9310_disable_supplies(void *data)
{
	struct wcd9310 *codec = data;

	dev_dbg(codec->dev, "disabling WCD9310 supplies\n");
	regulator_bulk_disable(ARRAY_SIZE(codec->supplies), codec->supplies);
	dev_dbg(codec->dev, "WCD9310 supplies disabled\n");
}

static void wcd9310_assert_reset(void *data)
{
	struct wcd9310 *codec = data;

	dev_dbg(codec->dev, "asserting WCD9310 reset\n");
	gpiod_set_value_cansleep(codec->reset, 1);
}

static int wcd9310_enable_supplies(struct wcd9310 *codec)
{
	struct device *dev = codec->dev;
	int ret;

	codec->supplies[0].supply = "vdd-1p8";
	codec->supplies[1].supply = "vdd-1p25";
	ret = devm_regulator_bulk_get(dev, ARRAY_SIZE(codec->supplies),
				      codec->supplies);
	if (ret)
		return dev_err_probe(dev, ret, "cannot get codec supplies\n");

	dev_dbg(dev, "enabling WCD9310 supplies\n");
	ret = regulator_bulk_enable(ARRAY_SIZE(codec->supplies), codec->supplies);
	if (ret)
		return dev_err_probe(dev, ret, "cannot enable codec supplies\n");

	dev_dbg(dev, "WCD9310 supplies enabled\n");
	return devm_add_action_or_reset(dev, wcd9310_disable_supplies, codec);
}

static int wcd9310_prepare_reset(struct wcd9310 *codec)
{
	struct device *dev = codec->dev;
	struct pinctrl_state *state;
	struct pinctrl *pinctrl;
	int ret;

	dev_dbg(dev, "selecting WCD9310 reset pin state\n");
	pinctrl = devm_pinctrl_get(dev);
	if (IS_ERR(pinctrl))
		return dev_err_probe(dev, PTR_ERR(pinctrl), "cannot access codec pinctrl\n");
	state = pinctrl_lookup_state(pinctrl, "reset");
	if (IS_ERR(state))
		return dev_err_probe(dev, PTR_ERR(state), "cannot find codec reset pin state\n");
	ret = pinctrl_select_state(pinctrl, state);
	if (ret)
		return dev_err_probe(dev, ret, "cannot select codec reset pin state\n");

	dev_dbg(dev, "requesting WCD9310 reset GPIO\n");
	codec->reset = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(codec->reset))
		return dev_err_probe(dev, PTR_ERR(codec->reset), "cannot get reset GPIO\n");

	dev_dbg(dev, "WCD9310 reset GPIO asserted\n");
	return devm_add_action_or_reset(dev, wcd9310_assert_reset, codec);
}

static int wcd9310_get_logical_addr(struct slim_device *slim)
{
	int ret;

	dev_dbg(&slim->dev, "querying WCD9310 logical address\n");
	ret = slim_get_logical_addr(slim);
	dev_dbg(&slim->dev, "logical address query returned %d\n", ret);
	return ret;
}

static void wcd9310_forget_addresses(struct slim_device *codec)
{
	struct device_node *node;
	struct slim_device *interface;

	slim_report_absent(codec);
	node = of_parse_phandle(codec->dev.of_node, "slim-ifc-dev", 0);
	if (!node)
		return;
	interface = of_slim_get_device(codec->ctrl, node);
	of_node_put(node);
	if (interface) {
		slim_report_absent(interface);
		put_device(&interface->dev);
	}
}

static int wcd9310_probe(struct slim_device *slim)
{
	static const u8 expected_id[] = { 0x02, 0x00, 0x00, 0x01 };
	struct device *dev = &slim->dev;
	struct wcd9310 *codec;
	unsigned int probe_mode = READ_ONCE(v500_codec_probe_mode);
	u8 id[ARRAY_SIZE(expected_id)];
	int ret, version;

	if (READ_ONCE(v500_skip_codec_power))
		return -ENODEV;

	codec = devm_kzalloc(dev, sizeof(*codec), GFP_KERNEL);
	if (!codec)
		return -ENOMEM;

	codec->dev = dev;
	if (probe_mode != 3) {
		ret = wcd9310_enable_supplies(codec);
		if (ret)
			return ret;
		usleep_range(5, 10);
	}

	if (probe_mode == 1) {
		msleep(150);
		dev_info(dev, "completed WCD9310 supply-only test\n");
		return -ENODEV;
	}

	ret = wcd9310_prepare_reset(codec);
	if (ret)
		return ret;
	if (probe_mode == 3) {
		msleep(150);
		dev_info(dev, "completed WCD9310 reset GPIO-only test\n");
		return -ENODEV;
	}

	msleep(20);
	wcd9310_forget_addresses(slim);
	dev_dbg(dev, "deasserting WCD9310 reset\n");
	gpiod_set_value_cansleep(codec->reset, 0);
	if (probe_mode == 2) {
		dev_info(dev, "holding WCD9310 out of reset without logical address query\n");
		msleep(150);
		dev_info(dev, "completed WCD9310 reset-only test\n");
		return -ENODEV;
	}
	msleep(20);

	dev_dbg(dev, "waiting for WCD9310 presence after reset\n");
	read_poll_timeout(wcd9310_get_logical_addr, ret, ret != -EINVAL,
			  5000, 100000, false, slim);
	dev_dbg(dev, "WCD9310 logical-address wait returned %d\n", ret);
	if (ret == -EINVAL)
		return dev_err_probe(dev, -EPROBE_DEFER, "waiting for SLIMbus presence\n");
	if (ret)
		return dev_err_probe(dev, ret, "cannot address codec on SLIMbus\n");

	ret = slim_read(slim, WCD9310_CHIP_ID, sizeof(id), id);
	if (ret)
		return dev_err_probe(dev, ret, "cannot read codec ID\n");
	if (memcmp(id, expected_id, sizeof(id)))
		return dev_err_probe(dev, -ENODEV, "unexpected codec ID %4ph\n", id);

	version = slim_readb(slim, WCD9310_CHIP_VERSION);
	if (version < 0)
		return dev_err_probe(dev, version, "cannot read codec version\n");

	dev_info(dev, "WCD9310 ID %4ph, version %u, logical address %#x\n",
		 id, (unsigned int)(version & WCD9310_VERSION_MASK), slim->laddr);
#if IS_ENABLED(CONFIG_SND_SOC_V500_AUDIO)
	return wcd9310_register_audio(slim, version & WCD9310_VERSION_MASK);
#else
	return 0;
#endif
}

static const struct slim_device_id wcd9310_ids[] = {
	{ .manf_id = 0x217, .prod_code = 0x60, .dev_index = 1, .instance = 0 },
	{ }
};
MODULE_DEVICE_TABLE(slim, wcd9310_ids);

static struct slim_driver wcd9310_driver = {
	.driver = {
		.name = "wcd9310",
		.probe_type = PROBE_PREFER_ASYNCHRONOUS,
	},
	.probe = wcd9310_probe,
	.id_table = wcd9310_ids,
};
module_slim_driver(wcd9310_driver);

MODULE_DESCRIPTION("WCD9310 SLIMbus codec control interface");
MODULE_LICENSE("GPL");
