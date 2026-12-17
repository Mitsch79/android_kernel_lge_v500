// SPDX-License-Identifier: GPL-2.0-only
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/of.h>
#include <sound/soc.h>

#define TPA2028D_CONTROL 0x01
#define TPA2028D_AGC_ATTACK 0x02
#define TPA2028D_AGC_RELEASE 0x03
#define TPA2028D_AGC_HOLD 0x04
#define TPA2028D_AGC_GAIN 0x05
#define TPA2028D_AGC_LIMITER 0x06
#define TPA2028D_AGC_COMPRESSION 0x07
#define TPA2028D_CONTROL_ON 0xc3
#define TPA2028D_CONTROL_MUTE 0xe3

struct tpa2028d {
	struct i2c_client *client;
	struct gpio_desc *enable;
};

static void tpa2028d_set_off(void *data)
{
	struct tpa2028d *amp = data;

	gpiod_set_value_cansleep(amp->enable, 0);
}

static int tpa2028d_dapm_power(struct snd_soc_dapm_widget *widget,
			      struct snd_kcontrol *control, int event)
{
	static const u8 settings[][2] = {
		{ TPA2028D_CONTROL, TPA2028D_CONTROL_MUTE },
		{ TPA2028D_AGC_ATTACK, 0x05 },
		{ TPA2028D_AGC_RELEASE, 0x0b },
		{ TPA2028D_AGC_HOLD, 0x00 },
		{ TPA2028D_AGC_GAIN, 15 },
		{ TPA2028D_AGC_LIMITER, 0xba },
		{ TPA2028D_AGC_COMPRESSION, 0xc0 },
		{ TPA2028D_CONTROL, TPA2028D_CONTROL_ON },
	};
	struct snd_soc_component *component = snd_soc_dapm_to_component(widget->dapm);
	struct tpa2028d *amp = snd_soc_component_get_drvdata(component);
	unsigned int index;
	int ret;

	if (event == SND_SOC_DAPM_PRE_PMD) {
		/* AWIFI enable(2) and powerdown() are no-ops. Drop EN directly. */
		tpa2028d_set_off(amp);
		return 0;
	}

	/* LG awifi set_amp_gain(): avoid a muted start, then allow 10 ms
	 * for the chip before the original eight-register sequence.
	 */
	usleep_range(5000, 5500);
	gpiod_set_value_cansleep(amp->enable, 1);
	usleep_range(10000, 11000);
	for (index = 0; index < ARRAY_SIZE(settings); index++) {
		ret = i2c_smbus_write_byte_data(amp->client, settings[index][0],
					       settings[index][1]);
		if (ret < 0) {
			tpa2028d_set_off(amp);
			dev_err(&amp->client->dev, "TPA2028D register %#x failed: %d\n",
				settings[index][0], ret);
			return ret;
		}
	}
	return 0;
}

static const struct snd_soc_dapm_widget tpa2028d_widgets[] = {
	SND_SOC_DAPM_INPUT("Input"),
	SND_SOC_DAPM_PGA_E("Amplifier", SND_SOC_NOPM, 0, 0, NULL, 0,
			   tpa2028d_dapm_power,
			   SND_SOC_DAPM_POST_PMU | SND_SOC_DAPM_PRE_PMD),
	SND_SOC_DAPM_SPK("Speaker", NULL),
};

static const struct snd_soc_dapm_route tpa2028d_routes[] = {
	{ "Amplifier", NULL, "Input" },
	{ "Speaker", NULL, "Amplifier" },
};

static const struct snd_soc_component_driver tpa2028d_component = {
	.name = "tpa2028d",
	.dapm_widgets = tpa2028d_widgets,
	.num_dapm_widgets = ARRAY_SIZE(tpa2028d_widgets),
	.dapm_routes = tpa2028d_routes,
	.num_dapm_routes = ARRAY_SIZE(tpa2028d_routes),
};

static int tpa2028d_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct tpa2028d *amp;
	int ret;

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_SMBUS_WRITE_BYTE_DATA))
		return -EOPNOTSUPP;
	amp = devm_kzalloc(dev, sizeof(*amp), GFP_KERNEL);
	if (!amp)
		return -ENOMEM;
	amp->client = client;
	amp->enable = devm_gpiod_get(dev, "enable", GPIOD_OUT_LOW);
	if (IS_ERR(amp->enable))
		return dev_err_probe(dev, PTR_ERR(amp->enable), "cannot get enable GPIO\n");
	ret = devm_add_action_or_reset(dev, tpa2028d_set_off, amp);
	if (ret)
		return ret;
	i2c_set_clientdata(client, amp);
	return devm_snd_soc_register_component(dev, &tpa2028d_component, NULL, 0);
}

static const struct of_device_id tpa2028d_match[] = {
	{ .compatible = "ti,tpa2028d" },
	{ }
};
MODULE_DEVICE_TABLE(of, tpa2028d_match);

/* LOS 14.1 tpa2028d_amp_shutdown(): SPK_OFF for each I2C client. */
static void tpa2028d_amp_shutdown(struct i2c_client *client)
{
	tpa2028d_set_off(i2c_get_clientdata(client));
}

static struct i2c_driver tpa2028d_driver = {
	.driver = {
		.name = "tpa2028d",
		.of_match_table = tpa2028d_match,
	},
	.probe_new = tpa2028d_probe,
	.shutdown = tpa2028d_amp_shutdown,
};
module_i2c_driver(tpa2028d_driver);

MODULE_DESCRIPTION("TPA2028D audio amplifier");
MODULE_LICENSE("GPL");
