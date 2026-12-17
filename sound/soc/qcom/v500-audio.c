// SPDX-License-Identifier: GPL-2.0-only
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>
#include <dt-bindings/sound/qcom,q6dsp-lpass-ports.h>

#include "common.h"

static const struct snd_soc_dapm_route v500_audio_routes[] = {
	{ "SLIMBUS_0_RX", NULL, "MM_DL5" },
	{ "MM_UL5", NULL, "SLIMBUS_0_TX" },
};

static int v500_audio_init_be(struct snd_soc_pcm_runtime *rtd)
{
	unsigned int playback[] = { 138, 139 };
	unsigned int capture[] = { 134 };
	struct snd_soc_dai *cpu = asoc_rtd_to_cpu(rtd, 0);

	if (rtd->dai_link->id == SLIMBUS_0_RX)
		return snd_soc_dai_set_channel_map(cpu, 0, NULL,
						   ARRAY_SIZE(playback), playback);

	return snd_soc_dai_set_channel_map(cpu, ARRAY_SIZE(capture), capture, 0, NULL);
}

static int v500_audio_be_fixup(struct snd_soc_pcm_runtime *rtd,
			       struct snd_pcm_hw_params *params)
{
	struct snd_interval *rate = hw_param_interval(params, SNDRV_PCM_HW_PARAM_RATE);
	struct snd_interval *channels = hw_param_interval(params, SNDRV_PCM_HW_PARAM_CHANNELS);
	struct snd_mask *format = hw_param_mask(params, SNDRV_PCM_HW_PARAM_FORMAT);
	unsigned int count = rtd->dai_link->id == SLIMBUS_0_RX ? 2 : 1;

	rate->min = rate->max = 48000;
	channels->min = channels->max = count;
	snd_mask_none(format);
	snd_mask_set_format(format, SNDRV_PCM_FORMAT_S16_LE);
	return 0;
}

static int v500_audio_fe_startup(struct snd_pcm_substream *substream)
{
	struct snd_pcm_runtime *runtime = substream->runtime;
	unsigned int channels = substream->stream == SNDRV_PCM_STREAM_PLAYBACK ? 2 : 1;
	int ret;

	ret = snd_pcm_hw_constraint_single(runtime, SNDRV_PCM_HW_PARAM_RATE, 48000);
	if (ret < 0)
		return ret;
	ret = snd_pcm_hw_constraint_single(runtime, SNDRV_PCM_HW_PARAM_CHANNELS, channels);
	if (ret < 0)
		return ret;
	return snd_pcm_hw_constraint_mask64(runtime, SNDRV_PCM_HW_PARAM_FORMAT,
					     SNDRV_PCM_FMTBIT_S16_LE);
}

static const struct snd_soc_ops v500_audio_fe_ops = {
	.startup = v500_audio_fe_startup,
};

static int v500_audio_probe(struct platform_device *pdev)
{
	struct snd_soc_card *card;
	unsigned int i;
	int ret;

	card = devm_kzalloc(&pdev->dev, sizeof(*card), GFP_KERNEL);
	if (!card)
		return -ENOMEM;

	card->dev = &pdev->dev;
	card->owner = THIS_MODULE;
	card->dapm_routes = v500_audio_routes;
	card->num_dapm_routes = ARRAY_SIZE(v500_audio_routes);
	ret = qcom_snd_parse_of(card);
	if (ret)
		return ret;

	for (i = 0; i < card->num_links; i++) {
		struct snd_soc_dai_link *link = &card->dai_link[i];

		if (link->dynamic) {
			link->ops = &v500_audio_fe_ops;
			continue;
		}
		link->init = v500_audio_init_be;
		link->be_hw_params_fixup = v500_audio_be_fixup;
	}

	return devm_snd_soc_register_card(&pdev->dev, card);
}

static const struct of_device_id v500_audio_match[] = {
	{ .compatible = "lge,v500-audio" },
	{ }
};
MODULE_DEVICE_TABLE(of, v500_audio_match);

static struct platform_driver v500_audio_driver = {
	.probe = v500_audio_probe,
	.driver = {
		.name = "v500-audio",
		.of_match_table = v500_audio_match,
		.pm = &snd_soc_pm_ops,
	},
};
module_platform_driver(v500_audio_driver);

MODULE_DESCRIPTION("LG V500 QDSP6v4 and WCD9310 audio card");
MODULE_LICENSE("GPL");
