/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright (c) 2011-2013,2015 The Linux Foundation. All rights reserved. */
#include <linux/clk.h>
#include <linux/devm-helpers.h>
#include <linux/interrupt.h>
#include <linux/completion.h>
#include <linux/pm_runtime.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>

#define WCD9310_REG(n)                 (0x800 + (n))
#define WCD9310_CDC_CTL                0x080
#define WCD9310_LEAKAGE_CTL            0x088
#define WCD9310_BANDGAP                0x101
#define WCD9310_CLK_BUF1               0x108
#define WCD9310_CLK_BUF2               0x109
#define WCD9310_LDO_H                  0x110
#define WCD9310_MICB4_CTL_V1           0x13a
#define WCD9310_MICB4_RBIAS_V1         0x13b
#define WCD9310_MICB4_CTL_V2           0x13d
#define WCD9310_MICB4_RBIAS_V2         0x13e
#define WCD9310_CFILT1_CTL             0x128
#define WCD9310_CFILT1_VAL             0x129
#define WCD9310_MICBIAS1               0x12b
#define WCD9310_MICBIAS1_RBIAS         0x12c
#define WCD9310_CFILT2_CTL             0x12e
#define WCD9310_CFILT2_VAL             0x12f
#define WCD9310_MICBIAS2               0x131
#define WCD9310_MICBIAS2_RBIAS         0x132
#define WCD9310_ADC12_EN               0x153
#define WCD9310_ADC12_TEST             0x158
#define WCD9310_CP_EN                  0x192
#define WCD9310_CP_STATIC              0x194
#define WCD9310_RX_BIAS                0x1a2
#define WCD9310_HPH_PA                 0x1ab
#define WCD9310_HPH_L_GAIN             0x1ae
#define WCD9310_HPH_L_DAC              0x1b1
#define WCD9310_HPH_R_GAIN             0x1b4
#define WCD9310_HPH_R_DAC              0x1b7
#define WCD9310_LINE_PA                0x1ca
#define WCD9310_LINE1_GAIN             0x1cd
#define WCD9310_LINE1_DAC              0x1cf
#define WCD9310_LINE2_GAIN             0x1d1
#define WCD9310_LINE2_DAC              0x1d3
#define WCD9310_LINE3_GAIN             0x1d5
#define WCD9310_LINE3_DAC              0x1d7
#define WCD9310_LINE4_GAIN             0x1d9
#define WCD9310_LINE4_DAC              0x1db
#define WCD9310_RX4_B6                 0x2cd
#define WCD9310_RX6_B6                 0x2dd
#define WCD9310_DSM_INV                BIT(4)
#define WCD9310_DSM_CLOCKS             (BIT(3) | BIT(5))
#define WCD9310_DEC6_GAIN              0x249
#define V500_DEC6_CAPTURE_GAIN         0x00 /* Tabla 2, mixer index 84 */
#define WCD9310_DEC6_VOLUME_CFG        0x24a
#define WCD9310_DEC6_MUX               0x24b
#define WCD9310_DEC6_RATE              0x24c
#define WCD9310_DEC8_GAIN              0x259
#define WCD9310_DEC8_VOLUME_CFG        0x25a
#define WCD9310_DEC8_MUX               0x25b
#define WCD9310_DEC8_RATE              0x25c
#define WCD9310_RX1_FILTER             0x2b4
#define WCD9310_RX1_GAIN               0x2b7
#define WCD9310_RX2_FILTER             0x2bc
#define WCD9310_RX2_GAIN               0x2bf
#define WCD9310_RX3_FILTER             0x2c4
#define WCD9310_RX3_GAIN               0x2c7
#define WCD9310_RX5_FILTER             0x2d4
#define WCD9310_RX5_GAIN               0x2d7
#define WCD9310_RX_RESET               0x301
#define WCD9310_TX_RESET               0x302
#define WCD9310_OTHER_RESET            0x307
#define WCD9310_TX_CLK                 0x308
#define WCD9310_OTHER_CLK              0x30a
#define WCD9310_RX_CLK                 0x30d
#define WCD9310_MCLK                   0x30f
#define WCD9310_CLASS_G                0x327
#define WCD9310_RX1_INPUT              0x380
#define WCD9310_RX2_INPUT              0x383
#define WCD9310_RX3_INPUT              0x386
#define WCD9310_RX5_INPUT              0x38b
#define WCD9310_DEC6_INPUT             0x394
#define WCD9310_DEC8_INPUT             0x395
#define WCD9310_SLIM_TX7_INPUT         0x3a9
#define WCD9310_SLIM_RX_FORMAT1        0x3ae
#define WCD9310_SLIM_RX_FORMAT2        0x3af
#define WCD9310_RX_SPEAKER_CLOCKS      (BIT(2) | BIT(4))
#define WCD9310_RX_HEADPHONE_CLOCKS    (BIT(0) | BIT(1))

#define WCD9310_RX_PORT_CFG            0x04a
#define WCD9310_RX_PORT_GROUP          0x1a8
#define WCD9310_TX_PORT_CFG            0x046
#define WCD9310_TX_PORT_GROUP          0x118
#define WCD9310_PORT_WATERMARK         5
#define WCD9310_ADC_CLOCKS             (BIT(1) | BIT(2))

/* AWIFI TLMM42, active high. The codec supplies the parent latch, and
 * the second SLIMbus endpoint owns the individual port sources.
 */
#define V500_RX_BITS (BIT(2) | BIT(3))
#define V500_INTR_MASK0   0x94
#define V500_INTR_STATUS0 0x98
#define V500_INTR_CLEAR0  0x9c
#define V500_INTR_LEVEL0  0xa0
struct v500_pgd_watch {
	struct completion detached;
	int irq;
	unsigned int interrupts, spurious;
	u8 disconnected;
	bool failed;
	struct slim_device *intf;
	struct slim_device *codec;
	bool running;
	u8 saved_en;
	unsigned int reads, errors, changes, under[2], over[2], disc[2];
};

static void v500_pgd_read(struct v500_pgd_watch *w, const char *phase)
{
	int status, source[2] = { -1, -1 }, i;
	u8 clear = 0;

	status = slim_readb(w->intf, WCD9310_REG(0x35));
	if (status < 0) {
		w->errors++;
		return;
	}
	w->reads++;
	for (i = 0; i < 2; i++) {
		u8 bit = BIT(i + 2);

		if (!(status & bit))
			continue;
		source[i] = slim_readb(w->intf, WCD9310_REG(0x6a + i));
		if (source[i] < 0) {
			w->errors++;
			continue;
		}
		w->over[i] += !!(source[i] & 1);
		w->under[i] += !!(source[i] & 2);
		w->disc[i] += !!(source[i] & 4);
		if (source[i] & BIT(2))
			w->disconnected |= bit;
		clear |= bit;
	}
	if (clear) {
		if (slim_writeb(w->intf, WCD9310_REG(0x39), clear) < 0)
			w->errors++;
		if (++w->changes <= 6 || !(w->changes % 20))
			pr_debug("v500audio PGD %s n=%u status=%#x src=%d,%d\n",
				phase, w->reads, status, source[0], source[1]);
	}
}

/* Runs in process context. Never take audio->lock here as hw_free
 * waits for both detach events while it holds that lock.
 */
static irqreturn_t v500_pgd_irq(int irq, void *data)
{
	struct v500_pgd_watch *w = data;
	int status, ret;
	unsigned int errors = w->errors;

	status = slim_readb(w->codec, WCD9310_REG(V500_INTR_STATUS0));
	if (status < 0)
		goto failed;
	if (status & BIT(0)) {
		w->interrupts++;
		w->spurious = 0;
		v500_pgd_read(w, "irq");
	} else if (++w->spurious >= 4) {
		goto failed;
	}
	ret = slim_writeb(w->codec, WCD9310_REG(V500_INTR_CLEAR0), BIT(0));
	if (ret < 0 || w->errors != errors)
		goto failed;
	if (w->disconnected == V500_RX_BITS)
		complete_all(&w->detached);
	return IRQ_HANDLED;
failed:
	/* A failed bus read must not leave the level IRQ retriggering. */
	WRITE_ONCE(w->failed, true);
	disable_irq_nosync(irq);
	dev_err(&w->codec->dev, "v500audio PGD IRQ disabled status=%d\n", status);
	complete_all(&w->detached);
	return IRQ_HANDLED;
}

static int v500_pgd_init(struct v500_pgd_watch *w)
{
	struct device *dev = &w->codec->dev;
	struct gpio_desc *gpio;
	int i, ret;

	gpio = devm_gpiod_get(dev, "irq", GPIOD_IN);
	if (IS_ERR(gpio))
		return PTR_ERR(gpio);
	w->irq = gpiod_to_irq(gpio);
	if (w->irq < 0)
		return w->irq;
	init_completion(&w->detached);
	/* External headset detection. Only the SLIM source is in use. */
	for (i = 0; i < 3; i++) {
		ret = slim_writeb(w->codec, WCD9310_REG(V500_INTR_MASK0 + i), 0xff);
		if (!ret)
			ret = slim_writeb(w->codec, WCD9310_REG(V500_INTR_LEVEL0 + i), i ? 0 : 1);
		if (ret)
			return ret;
	}
	ret = devm_request_threaded_irq(dev, w->irq, NULL, v500_pgd_irq,
					IRQF_TRIGGER_HIGH | IRQF_ONESHOT | IRQF_NO_AUTOEN,
					"v500-wcd9310", w);
	if (!ret)
		dev_dbg(dev, "v500audio codec IRQ=%d active high\n", w->irq);
	return ret;
}

static void v500_pgd_stop(struct v500_pgd_watch *w)
{
	int ret, en;

	if (!READ_ONCE(w->running))
		return;
	WRITE_ONCE(w->running, false);
	/* Serialize final counters with the threaded handler. On I/O failure
	 * the handler already disabled the line. Leave one disable outstanding.
	 */
	disable_irq(w->irq);
	if (w->failed)
		enable_irq(w->irq);
	if (slim_writeb(w->codec, WCD9310_REG(V500_INTR_MASK0), 0xff))
		w->errors++;
	pr_debug("v500audio PGD irq=%u failed=%d detached=%#x\n",
		w->interrupts, w->failed, w->disconnected);
	v500_pgd_read(w, "end");
	ret = slim_writeb(w->intf, WCD9310_REG(0x31), w->saved_en);
	en = slim_readb(w->intf, WCD9310_REG(0x31));
	if (ret < 0 || en != w->saved_en)
		w->errors++;
	pr_debug("v500audio PGD stop samples=%u err=%u over=%u,%u under=%u,%u disc=%u,%u en=%d/%d\n",
		w->reads, w->errors, w->over[0], w->over[1], w->under[0],
		w->under[1], w->disc[0], w->disc[1], w->saved_en, en);
}

static void v500_pgd_cleanup(void *data)
{
	v500_pgd_stop(data);
}

static int v500_pgd_start(struct v500_pgd_watch *w)
{
	int en, ret;
	unsigned int i;

	if (READ_ONCE(w->running))
		return -EBUSY;
	en = slim_readb(w->intf, WCD9310_REG(0x31));
	if (en < 0) {
		pr_err("v500audio PGD cannot read enable %d\n", en);
		return -EIO;
	}
	w->saved_en = en;
	w->reads = w->errors = w->changes = 0;
	for (i = 0; i < 2; i++)
		w->over[i] = w->under[i] = w->disc[i] = 0;
	/* Report pre-existing events separately. Never clear another port. */
	v500_pgd_read(w, "baseline");
	if (w->errors)
		return -EIO;
	reinit_completion(&w->detached);
	w->disconnected = w->interrupts = w->spurious = 0;
	w->failed = false;
	w->reads = w->changes = 0;
	for (i = 0; i < 2; i++)
		w->over[i] = w->under[i] = w->disc[i] = 0;
	ret = slim_writeb(w->intf, WCD9310_REG(0x31), en | V500_RX_BITS);
	if (ret < 0 || slim_readb(w->intf, WCD9310_REG(0x31)) != (en | V500_RX_BITS)) {
		ret = slim_writeb(w->intf, WCD9310_REG(0x31), en);
		pr_err("v500audio PGD enable failed restore=%d\n", ret);
		return -EIO;
	}
	WRITE_ONCE(w->running, true);
	v500_pgd_read(w, "open");
	/* Drop obsolete latches while the CPU line is still masked. */
	w->disconnected = 0;
	ret = slim_writeb(w->codec, WCD9310_REG(V500_INTR_CLEAR0), BIT(0));
	if (!ret)
		ret = slim_writeb(w->codec, WCD9310_REG(V500_INTR_MASK0), 0xfe);
	enable_irq(w->irq);
	if (ret || w->errors) {
		v500_pgd_stop(w);
		return -EIO;
	}
	return 0;
}

struct wcd9310_audio {
	struct v500_pgd_watch watch;
	struct slim_device *codec;
	struct slim_device *interface;
	struct clk *mclk;
	struct mutex lock;
	bool active[2];
	bool ports_connected[2];
	bool late_port_link;
	bool wired[2];
	bool tabla2;
	bool los14_selected;
};

struct wcd9310_channel {
	u8 port;
	u8 number;
};

static const struct wcd9310_channel wcd9310_rx_channels[] = {
	{ 10, 138 }, { 11, 139 },
};

static const struct wcd9310_channel wcd9310_tx_channels[] = {
	{ 6, 134 },
};

struct wcd9310_setting {
	u16 reg;
	u8 mask;
	u8 value;
	unsigned int delay_us;
	bool update;	/* Use read-modify-write even with a full mask. */
};

/*
 * LG awifi, f7fd12fc7942, drivers/mfd/wcd9xxx-core.c and
 * sound/soc/codecs/wcd9310.c. Power-up belongs to the physical reset.
 * Repeating it on stream open would discard codec state.
 */
static const struct wcd9310_setting wcd9310_bring_up[] = {
	{ WCD9310_LEAKAGE_CTL, 0xff, 4 },
	{ WCD9310_CDC_CTL, 0xff, 0, 5000 },
	{ WCD9310_CDC_CTL, 0xff, 3 },
	{ WCD9310_LEAKAGE_CTL, 0xff, 3 },
};

static const struct wcd9310_setting wcd9310_bring_down[] = {
	{ WCD9310_LEAKAGE_CTL, 0xff, 0x07 },
	{ WCD9310_LEAKAGE_CTL, 0xff, 0x06 },
	{ WCD9310_LEAKAGE_CTL, 0xff, 0x0e },
	{ WCD9310_LEAKAGE_CTL, 0xff, 0x08 },
};

/* Tabla 2 register map. Only MICB4 moves on Tabla 1.x. */
static const struct wcd9310_setting wcd9310_lg_init[] = {
	/* tabla_1_1_reg_defaults */
	{ 0x12c, 0xff, 0x24 }, /* TABLA_A_MICB_1_INT_RBIAS */
	{ 0x132, 0xff, 0x24 }, /* TABLA_A_MICB_2_INT_RBIAS */
	{ 0x138, 0xff, 0x24 }, /* TABLA_A_MICB_3_INT_RBIAS */
	{ 0x1a6, 0xff, 0x57 }, /* TABLA_A_RX_HPH_BIAS_PA */
	{ 0x1a7, 0xff, 0x56 }, /* TABLA_A_RX_HPH_BIAS_LDO */
	{ 0x1ba, 0xff, 0xa6 }, /* TABLA_A_RX_EAR_BIAS_PA */
	{ 0x1bd, 0xff, 0x02 }, /* TABLA_A_RX_EAR_GAIN */
	{ 0x1c1, 0xff, 0x03 }, /* TABLA_A_RX_EAR_VCM */
	{ 0x1dd, 0xff, 0x10 }, /* TABLA_A_RX_LINE_5_GAIN */
	{ 0x2b4, 0xff, 0x78 }, /* TABLA_A_CDC_RX1_B5_CTL */
	{ 0x2bc, 0xff, 0x78 }, /* TABLA_A_CDC_RX2_B5_CTL */
	{ 0x2c4, 0xff, 0x78 }, /* TABLA_A_CDC_RX3_B5_CTL */
	{ 0x2cc, 0xff, 0x78 }, /* TABLA_A_CDC_RX4_B5_CTL */
	{ 0x2d4, 0xff, 0x78 }, /* TABLA_A_CDC_RX5_B5_CTL */
	{ 0x2dc, 0xff, 0x78 }, /* TABLA_A_CDC_RX6_B5_CTL */
	{ 0x2e4, 0xff, 0x78 }, /* TABLA_A_CDC_RX7_B5_CTL */
	{ 0x2b5, 0xff, 0xa0 }, /* TABLA_A_CDC_RX1_B6_CTL */
	{ 0x2bd, 0xff, 0xa0 }, /* TABLA_A_CDC_RX2_B6_CTL */
	{ 0x2c5, 0xff, 0x80 }, /* TABLA_A_CDC_RX3_B6_CTL */
	{ 0x2cd, 0xff, 0x80 }, /* TABLA_A_CDC_RX4_B6_CTL */
	{ 0x2d5, 0xff, 0x80 }, /* TABLA_A_CDC_RX5_B6_CTL */
	{ 0x2dd, 0xff, 0x80 }, /* TABLA_A_CDC_RX6_B6_CTL */
	{ 0x2e5, 0xff, 0x80 }, /* TABLA_A_CDC_RX7_B6_CTL */
	{ 0x320, 0xff, 0x02 }, /* TABLA_A_CDC_CLSG_FREQ_THRESH_B1_CTL */
	{ 0x321, 0xff, 0x05 }, /* TABLA_A_CDC_CLSG_FREQ_THRESH_B2_CTL */
	{ 0x322, 0xff, 0x06 }, /* TABLA_A_CDC_CLSG_FREQ_THRESH_B3_CTL */
	{ 0x323, 0xff, 0x0c }, /* TABLA_A_CDC_CLSG_FREQ_THRESH_B4_CTL */
	{ 0x324, 0xff, 0x0d }, /* TABLA_A_CDC_CLSG_GAIN_THRESH_CTL */
	/* tabla_2_0_reg_defaults */
	{ 0x133, 0xff, 0x02 }, /* TABLA_A_MICB_2_MBHC */
	/* tabla_2_only_reg_2_0_defaults */
	{ WCD9310_MICB4_RBIAS_V2, 0xff, 0x24 }, /* TABLA_2_A_MICB_4_INT_RBIAS */
	/* tabla_codec_reg_init_val */
	{ 0x1aa, 0xe0, 0x60 }, /* TABLA_A_RX_HPH_OCP_CTL */
	{ 0x1a0, 0xff, 0xff, .update = true }, /* TABLA_A_RX_COM_OCP_COUNT */
	{ 0x048, 0xff, 0x03, .update = true }, /* TABLA_A_QFUSE_CTL */
	{ 0x1ae, 0x10, 0x10 }, /* TABLA_A_RX_HPH_L_GAIN */
	{ 0x1b4, 0x10, 0x10 }, /* TABLA_A_RX_HPH_R_GAIN */
	{ 0x1cd, 0x10, 0x10 }, /* TABLA_A_RX_LINE_1_GAIN */
	{ 0x1d1, 0x10, 0x10 }, /* TABLA_A_RX_LINE_2_GAIN */
	{ 0x1d5, 0x10, 0x10 }, /* TABLA_A_RX_LINE_3_GAIN */
	{ 0x1d9, 0x10, 0x10 }, /* TABLA_A_RX_LINE_4_GAIN */
	{ 0x12b, 0x01, 0x01 }, /* TABLA_A_MICB_1_CTL */
	{ 0x131, 0x01, 0x01 }, /* TABLA_A_MICB_2_CTL */
	{ 0x137, 0x01, 0x01 }, /* TABLA_A_MICB_3_CTL */
	{ 0x12c, 0x24, 0x24 }, /* TABLA_A_MICB_1_INT_RBIAS */
	{ 0x132, 0x24, 0x24 }, /* TABLA_A_MICB_2_INT_RBIAS */
	{ 0x138, 0x24, 0x24 }, /* TABLA_A_MICB_3_INT_RBIAS */
	{ 0x3b0, 0x3c, 0x14 }, /* TABLA_A_CDC_CONN_CLSG_CTL */
	{ 0x3a3, 0x30, 0x20 }, /* TABLA_A_CDC_CONN_TX_SB_B1_CTL */
	{ 0x3a4, 0x30, 0x20 }, /* TABLA_A_CDC_CONN_TX_SB_B2_CTL */
	{ 0x3a5, 0x30, 0x20 }, /* TABLA_A_CDC_CONN_TX_SB_B3_CTL */
	{ 0x3a6, 0x30, 0x20 }, /* TABLA_A_CDC_CONN_TX_SB_B4_CTL */
	{ 0x3a7, 0x30, 0x20 }, /* TABLA_A_CDC_CONN_TX_SB_B5_CTL */
	{ 0x3a8, 0x30, 0x20 }, /* TABLA_A_CDC_CONN_TX_SB_B6_CTL */
	{ 0x3a9, 0x60, 0x40 }, /* TABLA_A_CDC_CONN_TX_SB_B7_CTL */
	{ 0x3aa, 0x60, 0x40 }, /* TABLA_A_CDC_CONN_TX_SB_B8_CTL */
	{ 0x3ab, 0x60, 0x40 }, /* TABLA_A_CDC_CONN_TX_SB_B9_CTL */
	{ 0x3ac, 0x60, 0x40 }, /* TABLA_A_CDC_CONN_TX_SB_B10_CTL */
	{ 0x3ae, 0xff, 0xaa, .update = true }, /* TABLA_A_CDC_CONN_RX_SB_B1_CTL */
	{ 0x3af, 0xff, 0xaa, .update = true }, /* TABLA_A_CDC_CONN_RX_SB_B2_CTL */
	{ 0x223, 0x08, 0x00 }, /* TABLA_A_CDC_TX1_MUX_CTL */
	{ 0x22b, 0x08, 0x00 }, /* TABLA_A_CDC_TX2_MUX_CTL */
	{ 0x233, 0x08, 0x00 }, /* TABLA_A_CDC_TX3_MUX_CTL */
	{ 0x23b, 0x08, 0x00 }, /* TABLA_A_CDC_TX4_MUX_CTL */
	{ 0x243, 0x08, 0x00 }, /* TABLA_A_CDC_TX5_MUX_CTL */
	{ 0x24b, 0x08, 0x00 }, /* TABLA_A_CDC_TX6_MUX_CTL */
	{ 0x253, 0x08, 0x00 }, /* TABLA_A_CDC_TX7_MUX_CTL */
	{ 0x25b, 0x08, 0x00 }, /* TABLA_A_CDC_TX8_MUX_CTL */
	{ 0x263, 0x08, 0x00 }, /* TABLA_A_CDC_TX9_MUX_CTL */
	{ 0x26b, 0x08, 0x00 }, /* TABLA_A_CDC_TX10_MUX_CTL */
	{ 0x225, 0x01, 0x01 }, /* TABLA_A_CDC_TX1_DMIC_CTL */
	{ 0x22d, 0x01, 0x01 }, /* TABLA_A_CDC_TX2_DMIC_CTL */
	{ 0x235, 0x01, 0x01 }, /* TABLA_A_CDC_TX3_DMIC_CTL */
	{ 0x23d, 0x01, 0x01 }, /* TABLA_A_CDC_TX4_DMIC_CTL */
	{ 0x245, 0x01, 0x01 }, /* TABLA_A_CDC_TX5_DMIC_CTL */
	{ 0x24d, 0x01, 0x01 }, /* TABLA_A_CDC_TX6_DMIC_CTL */
	{ 0x255, 0x01, 0x01 }, /* TABLA_A_CDC_TX7_DMIC_CTL */
	{ 0x25d, 0x01, 0x01 }, /* TABLA_A_CDC_TX8_DMIC_CTL */
	{ 0x265, 0x01, 0x01 }, /* TABLA_A_CDC_TX9_DMIC_CTL */
	{ 0x26d, 0x01, 0x01 }, /* TABLA_A_CDC_TX10_DMIC_CTL */
	{ 0x304, 0x2a, 0x2a }, /* TABLA_A_CDC_CLK_DMIC_CTL */
	/* tabla_2_higher_codec_reg_init_val */
	{ WCD9310_MICB4_CTL_V2, 0x01, 0x01 }, /* TABLA_2_A_MICB_4_CTL */
	{ WCD9310_MICB4_RBIAS_V2, 0x24, 0x24 }, /* TABLA_2_A_MICB_4_INT_RBIAS */
	/* tabla_handle_pdata */
	{ 0x110, 0x0c, 0x0c }, /* TABLA_A_LDO_H_MODE_1 */
	{ 0x129, 0xfc, 0x68 }, /* TABLA_A_MICB_CFILT_1_VAL */
	{ 0x12f, 0xfc, 0xa0 }, /* TABLA_A_MICB_CFILT_2_VAL */
	{ 0x135, 0xfc, 0x68 }, /* TABLA_A_MICB_CFILT_3_VAL */
	{ 0x12b, 0x60, 0x00 }, /* TABLA_A_MICB_1_CTL */
	{ 0x131, 0x60, 0x20 }, /* TABLA_A_MICB_2_CTL */
	{ 0x137, 0x60, 0x40 }, /* TABLA_A_MICB_3_CTL */
	{ WCD9310_MICB4_CTL_V2, 0x60, 0x40 }, /* TABLA_2_A_MICB_4_CTL */
	{ 0x100, 0xff, 0x1c }, /* TABLA_A_BIAS_REF_CTL */
};

/*
 * tabla_mclk_enable() without MBHC (V500 has external jack detection).
 * Disable the buffers even on the first start. CLK_BUF1 bit 2 can be
 * set at reset. Keep the two CLK_BUF2 transitions separate.
 */
static const struct wcd9310_setting wcd9310_gate_clock[] = {
	{ WCD9310_CLK_BUF2, 0x04, 0, 50 },
	{ WCD9310_CLK_BUF2, 0x02, 0x02 },
	{ WCD9310_CLK_BUF1, 0x05, 0, 50 },
};

static const struct wcd9310_setting wcd9310_start_clock[] = {
	{ WCD9310_BANDGAP, 0x80, 0x80 },
	{ WCD9310_BANDGAP, 0x04, 0x04 },
	{ WCD9310_BANDGAP, 0x01, 0x01, 1000 },
	{ WCD9310_BANDGAP, 0x80, 0 },
	{ WCD9310_CLK_BUF1, 0x08, 0 },
	{ WCD9310_CLK_BUF1, 0x01, 0x01 },
	{ WCD9310_CLK_BUF2, 0x02, 0 },
	{ WCD9310_CLK_BUF2, 0x04, 0x04 },
	{ WCD9310_MCLK, BIT(0), BIT(0), 50 },
};

/* After gating, LG drops the bandgap without clearing CDC_CLK_MCLK. */
static const struct wcd9310_setting wcd9310_stop_clock[] = {
	{ WCD9310_BANDGAP, 0xff, 0x50 },
};

static const struct wcd9310_setting wcd9310_start_playback[] = {
	/* SLIM RX1 to RX3/LINEOUT1, SLIM RX2 to RX5/LINEOUT2. */
	{ WCD9310_RX3_INPUT, 0xff, 5 },
	{ WCD9310_RX5_INPUT, 0xff, 6 },
	{ WCD9310_RX_BIAS, BIT(7), BIT(7) },
	{ WCD9310_RX3_FILTER, 0xe0, 0x60 },
	{ WCD9310_RX5_FILTER, 0xe0, 0x60 },
	{ WCD9310_RX_RESET, BIT(2), BIT(2) },
	{ WCD9310_RX_RESET, BIT(2), 0 },
	{ WCD9310_RX_RESET, BIT(4), BIT(4) },
	{ WCD9310_RX_RESET, BIT(4), 0 },
	{ WCD9310_RX_CLK, WCD9310_RX_SPEAKER_CLOCKS, WCD9310_RX_SPEAKER_CLOCKS },
	{ WCD9310_RX3_GAIN, 0xff, 1 },
	{ WCD9310_RX5_GAIN, 0xff, 1 },
	{ WCD9310_LINE1_DAC, BIT(6), BIT(6) },
	{ WCD9310_LINE1_DAC, BIT(7), BIT(7) },
	{ WCD9310_LINE2_DAC, BIT(6), BIT(6) },
	{ WCD9310_LINE2_DAC, BIT(7), BIT(7) },
	{ WCD9310_LINE1_GAIN, 0x5f, 0x50 },
	{ WCD9310_LINE2_GAIN, 0x5f, 0x50 },
};

static const struct wcd9310_setting wcd9310_stop_playback[] = {
	{ WCD9310_LINE1_GAIN, BIT(6), 0 },
	{ WCD9310_LINE2_GAIN, BIT(6), 0 },
	{ WCD9310_LINE1_DAC, BIT(7), 0 },
	{ WCD9310_LINE1_DAC, BIT(6), 0 },
	{ WCD9310_LINE2_DAC, BIT(7), 0 },
	{ WCD9310_LINE2_DAC, BIT(6), 0 },
	{ WCD9310_RX_CLK, WCD9310_RX_SPEAKER_CLOCKS, 0 },
	{ WCD9310_RX3_INPUT, 0xff, 0 },
	{ WCD9310_RX5_INPUT, 0xff, 0 },
	{ WCD9310_RX_BIAS, BIT(7), 0 },
};

/*
 * V500 Tabla 2.x speaker. LOS 14.1 gpad83-common 45ca0cda, mixer_paths.xml.
 * The first control selects the two SLIM channels 138/139 already supplied
 * by the DAI. The two INP2 selectors are not extra active SLIM ports.
 * As in Tabla's nonvolatile register cache, the DSM selector updates the
 * initialized B6 byte (0x80), never a transient hardware status bit.
 */
static const struct wcd9310_setting los14_defaults[] = {
	{ WCD9310_LINE1_GAIN, 0x1f, 0x10 },
	{ WCD9310_LINE2_GAIN, 0x1f, 0x10 },
	{ WCD9310_LINE3_GAIN, 0x1f, 0x10 },
	{ WCD9310_LINE4_GAIN, 0x1f, 0x10 },
	{ WCD9310_RX3_GAIN, 0xff, 24 },
	{ 0x2cf, 0xff, 24 },
	{ WCD9310_RX5_GAIN, 0xff, 24 },
	{ 0x2df, 0xff, 24 },
};

static const struct wcd9310_setting los14_speaker[] = {
	{ WCD9310_RX3_INPUT, 0xff, 0x05 }, /* RX3 MIX1 INP1 = RX1 */
	{ WCD9310_RX3_INPUT, 0xff, 0xa5 }, /* RX3 MIX1 INP2 = RX6 */
	{ WCD9310_RX5_INPUT, 0xff, 0x06 }, /* RX5 MIX1 INP1 = RX2 */
	{ WCD9310_RX5_INPUT, 0xff, 0xb6 }, /* RX5 MIX1 INP2 = RX7 */
	{ WCD9310_RX4_B6, 0xff, 0x90 }, /* RX4 DSM MUX = DSM_INV */
	{ WCD9310_RX6_B6, 0xff, 0x90 }, /* RX6 DSM MUX = DSM_INV */
	{ WCD9310_RX3_GAIN, 0xff, 0x01 }, /* RX3 Digital Volume = 61 */
	{ WCD9310_RX5_GAIN, 0xff, 0x01 }, /* RX5 Digital Volume = 61 */
};

static const struct wcd9310_setting los14_idle[] = {
	{ WCD9310_RX5_INPUT, 0xff, 0x06 },
	{ WCD9310_RX5_INPUT, 0xff, 0x00 },
	{ WCD9310_RX3_INPUT, 0xff, 0x05 },
	{ WCD9310_RX3_INPUT, 0xff, 0x00 },
	{ WCD9310_RX6_B6, 0xff, 0x80 },
	{ WCD9310_RX4_B6, 0xff, 0x80 },
	{ WCD9310_RX3_GAIN, 0xff, 24 },
	{ WCD9310_RX5_GAIN, 0xff, 24 },
};

/*
 * LOS 14.1 sound/soc/soc-dapm.c orders mux (5), DAC (6), mixer (7),
 * then AIF/PGA (8). Match tabla_codec_reset_interpolator PRE_PMU,
 * coalescing both clock bits at each step. Only the mixers run POST_PMU.
 * The two writes per DAC are PRE_PMU bit 6 and the widget's bit 7.
 */
static const struct wcd9310_setting los14_power_up[] = {
	{ WCD9310_RX_BIAS, BIT(7), BIT(7) },
	{ WCD9310_RX_RESET, BIT(3), BIT(3) },
	{ WCD9310_RX_RESET, BIT(3), 0 },
	{ WCD9310_RX_RESET, BIT(5), BIT(5) },
	{ WCD9310_RX_RESET, BIT(5), 0 },
	{ WCD9310_RX_CLK, WCD9310_DSM_CLOCKS, WCD9310_DSM_CLOCKS },
	{ WCD9310_LINE1_DAC, BIT(6), BIT(6) },
	{ WCD9310_LINE1_DAC, BIT(7), BIT(7) },
	{ WCD9310_LINE2_DAC, BIT(6), BIT(6) },
	{ WCD9310_LINE2_DAC, BIT(7), BIT(7) },
	{ WCD9310_LINE3_DAC, BIT(6), BIT(6) },
	{ WCD9310_LINE3_DAC, BIT(7), BIT(7) },
	{ WCD9310_LINE4_DAC, BIT(6), BIT(6) },
	{ WCD9310_LINE4_DAC, BIT(7), BIT(7) },
	{ WCD9310_RX_RESET, BIT(2), BIT(2) },
	{ WCD9310_RX_RESET, BIT(2), 0 },
	{ WCD9310_RX_RESET, BIT(4), BIT(4) },
	{ WCD9310_RX_RESET, BIT(4), 0 },
	{ WCD9310_RX_CLK, WCD9310_RX_SPEAKER_CLOCKS, WCD9310_RX_SPEAKER_CLOCKS },
};

/* AIF has completed both CONNECT_SINKs and the second RECONFIGURE_NOW.
 * PRE_PMU order recorded on 3.4: LINEOUT3, 1, 4, 2. PA is one shared
 * update followed by the four tabla_codec_enable_lineout POST_PMU waits.
 */
static const struct wcd9310_setting los14_pa_up[] = {
	{ WCD9310_LINE3_GAIN, 0x40, 0x40 },
	{ WCD9310_LINE1_GAIN, 0x40, 0x40 },
	{ WCD9310_LINE4_GAIN, 0x40, 0x40 },
	{ WCD9310_LINE2_GAIN, 0x40, 0x40 },
	{ WCD9310_LINE_PA, 0x0f, 0x0f },
};

static const struct wcd9310_setting los14_power_down[] = {
	{ WCD9310_LINE_PA, 0x0f, 0 },
	{ WCD9310_LINE3_GAIN, 0x40, 0 },
	{ WCD9310_LINE1_GAIN, 0x40, 0 },
	{ WCD9310_LINE4_GAIN, 0x40, 0 },
	{ WCD9310_LINE2_GAIN, 0x40, 0 },
	{ WCD9310_RX_CLK, WCD9310_RX_SPEAKER_CLOCKS, 0 },
	{ WCD9310_LINE1_DAC, BIT(7), 0 },
	{ WCD9310_LINE1_DAC, BIT(6), 0 },
	{ WCD9310_LINE2_DAC, BIT(7), 0 },
	{ WCD9310_LINE2_DAC, BIT(6), 0 },
	{ WCD9310_LINE3_DAC, BIT(7), 0 },
	{ WCD9310_LINE3_DAC, BIT(6), 0 },
	{ WCD9310_LINE4_DAC, BIT(7), 0 },
	{ WCD9310_LINE4_DAC, BIT(6), 0 },
	{ WCD9310_RX_CLK, WCD9310_DSM_CLOCKS, 0 },
	{ WCD9310_RX_RESET, WCD9310_RX_SPEAKER_CLOCKS | WCD9310_DSM_CLOCKS, 0 },
	{ WCD9310_RX_BIAS, BIT(7), 0 },
};

static const struct wcd9310_setting wcd9310_start_capture[] = {
	{ WCD9310_LDO_H, BIT(7), BIT(7), 1000 },
	/* Board reference: 2.85-V LDO H and 1.8-V MIC BIAS1. */
	{ WCD9310_CFILT1_VAL, 0xfc, 26 << 2 },
	{ WCD9310_CFILT1_CTL, BIT(7), BIT(7) },
	{ WCD9310_MICBIAS1_RBIAS, 0x24, 0x24 },
	{ WCD9310_MICBIAS1, 0xff, 0x9b, 20000 },
	/* AMIC1 -> ADC1 -> DEC6 -> SLIM TX7. */
	{ WCD9310_DEC6_VOLUME_CFG, BIT(0), BIT(0) },
	{ WCD9310_DEC6_MUX, 0x39, 0x10 },
	{ WCD9310_DEC6_INPUT, 0x0c, 2 << 2 },
	{ WCD9310_DEC6_RATE, 0x07, 0x03 },
	{ WCD9310_SLIM_TX7_INPUT, 0x1f, 13 },
	/* The ADC block and the decimator's CDC_CONN supply are separate gates. */
	{ WCD9310_OTHER_CLK, WCD9310_ADC_CLOCKS, WCD9310_ADC_CLOCKS },
	{ WCD9310_ADC12_TEST, BIT(7), BIT(7) },
	{ WCD9310_ADC12_EN, 0xe0, 0xe0, 1000 },
	{ WCD9310_ADC12_TEST, BIT(7), 0 },
	{ WCD9310_TX_RESET, BIT(5), BIT(5) },
	{ WCD9310_TX_RESET, BIT(5), 0 },
	{ WCD9310_TX_CLK, BIT(5), BIT(5) },
	/* Tabla 2 DEC6, mixer index 84 (signed zero), before S16 conversion. */
	{ WCD9310_DEC6_GAIN, 0xff, V500_DEC6_CAPTURE_GAIN },
	{ WCD9310_DEC6_VOLUME_CFG, BIT(0), 0 },
};

static const struct wcd9310_setting wcd9310_stop_capture[] = {
	{ WCD9310_DEC6_VOLUME_CFG, BIT(0), BIT(0) },
	{ WCD9310_SLIM_TX7_INPUT, 0x1f, 0 },
	{ WCD9310_TX_CLK, BIT(5), 0 },
	{ WCD9310_ADC12_EN, BIT(7), 0 },
	{ WCD9310_ADC12_TEST, BIT(7), 0 },
	{ WCD9310_OTHER_CLK, WCD9310_ADC_CLOCKS, 0 },
	{ WCD9310_MICBIAS1, BIT(7), 0 },
	{ WCD9310_CFILT1_CTL, BIT(7), 0 },
	{ WCD9310_LDO_H, BIT(7), 0, 1000 },
};

static const struct wcd9310_setting wcd9310_start_headphones[] = {
	/* SLIM RX1/RX2 -> RX1/RX2 -> HPHL/HPHR. Legacy gain index 8. */
	{ WCD9310_RX1_INPUT, 0xff, 5 },
	{ WCD9310_RX2_INPUT, 0xff, 6 },
	{ WCD9310_RX_BIAS, BIT(7), BIT(7) },
	{ WCD9310_RX1_FILTER, 0xe0, 0x60 },
	{ WCD9310_RX2_FILTER, 0xe0, 0x60 },
	{ WCD9310_RX_RESET, BIT(0), BIT(0) },
	{ WCD9310_RX_RESET, BIT(0), 0 },
	{ WCD9310_RX_RESET, BIT(1), BIT(1) },
	{ WCD9310_RX_RESET, BIT(1), 0 },
	{ WCD9310_RX_CLK, WCD9310_RX_HEADPHONE_CLOCKS, WCD9310_RX_HEADPHONE_CLOCKS },
	{ WCD9310_RX1_GAIN, 0xff, (u8)-24 },
	{ WCD9310_RX2_GAIN, 0xff, (u8)-24 },
	{ WCD9310_HPH_L_GAIN, 0x1f, 0x14 },
	{ WCD9310_HPH_R_GAIN, 0x1f, 0x14 },
	{ WCD9310_CP_EN, BIT(0), BIT(0), 15000 },
	{ WCD9310_OTHER_CLK, BIT(0), BIT(0) },
	{ WCD9310_CLASS_G, BIT(3), BIT(3), 200 },
	{ WCD9310_CP_STATIC, BIT(4), 0 },
	{ WCD9310_HPH_L_DAC, 0xc0, 0xc0 },
	{ WCD9310_HPH_R_DAC, 0xc0, 0xc0 },
	{ WCD9310_HPH_PA, 0x30, 0x30 },
};

static const struct wcd9310_setting wcd9310_stop_headphones[] = {
	{ WCD9310_HPH_PA, 0x30, 0, 10000 },
	{ WCD9310_HPH_L_DAC, 0xc0, 0 },
	{ WCD9310_HPH_R_DAC, 0xc0, 0 },
	{ WCD9310_OTHER_RESET, BIT(4), BIT(4), 20 },
	{ WCD9310_CP_STATIC, BIT(3) | BIT(4), BIT(3) | BIT(4) },
	{ WCD9310_CLASS_G, BIT(3), 0 },
	{ WCD9310_OTHER_CLK, BIT(0), 0 },
	{ WCD9310_OTHER_RESET, BIT(4), 0 },
	{ WCD9310_CP_STATIC, BIT(3), 0 },
	{ WCD9310_CP_EN, BIT(0), 0 },
	{ WCD9310_RX_CLK, WCD9310_RX_HEADPHONE_CLOCKS, 0 },
	{ WCD9310_RX_BIAS, BIT(7), 0 },
};

static const struct wcd9310_setting wcd9310_start_headset_mic[] = {
	{ WCD9310_LDO_H, BIT(7), BIT(7), 1000 },
	/* MIC BIAS2 uses the board's 2.7-V CFILT2. AMIC2 -> DEC8 -> TX7. */
	{ WCD9310_CFILT2_VAL, 0xfc, 40 << 2 },
	{ WCD9310_CFILT2_CTL, BIT(7), BIT(7) },
	{ WCD9310_MICBIAS2_RBIAS, 0x24, 0x24 },
	{ WCD9310_MICBIAS2, 0xff, 0xbb, 20000 },
	{ WCD9310_DEC8_VOLUME_CFG, BIT(0), BIT(0) },
	{ WCD9310_DEC8_MUX, 0x39, 0x10 },
	{ WCD9310_DEC8_INPUT, 0x07, 3 },
	{ WCD9310_DEC8_RATE, 0x07, 0x03 },
	{ WCD9310_SLIM_TX7_INPUT, 0x1f, 15 },
	{ WCD9310_OTHER_CLK, WCD9310_ADC_CLOCKS, WCD9310_ADC_CLOCKS },
	{ WCD9310_ADC12_TEST, BIT(6), BIT(6) },
	{ WCD9310_ADC12_EN, 0x0e, 0x0e, 1000 },
	{ WCD9310_ADC12_TEST, BIT(6), 0 },
	{ WCD9310_TX_RESET, BIT(7), BIT(7) },
	{ WCD9310_TX_RESET, BIT(7), 0 },
	{ WCD9310_TX_CLK, BIT(7), BIT(7) },
	{ WCD9310_DEC8_GAIN, 0xff, (u8)-24 },
	{ WCD9310_DEC8_VOLUME_CFG, BIT(0), 0 },
};

static const struct wcd9310_setting wcd9310_stop_headset_mic[] = {
	{ WCD9310_DEC8_VOLUME_CFG, BIT(0), BIT(0) },
	{ WCD9310_TX_CLK, BIT(7), 0 },
	{ WCD9310_ADC12_EN, BIT(3), 0 },
	{ WCD9310_ADC12_TEST, BIT(6), 0 },
	{ WCD9310_OTHER_CLK, WCD9310_ADC_CLOCKS, 0 },
	{ WCD9310_MICBIAS2, BIT(7), 0 },
	{ WCD9310_CFILT2_CTL, BIT(7), 0 },
	{ WCD9310_LDO_H, BIT(7), 0, 1000 },
};

static int wcd9310_apply_settings(struct slim_device *codec,
				  const struct wcd9310_setting *settings,
				  size_t count, bool cleanup)
{
	int ret, status = 0;
	size_t index;

	for (index = 0; index < count; index++) {
		const struct wcd9310_setting *setting = &settings[index];
		u16 reg = WCD9310_REG(setting->reg);
		u8 value = setting->value;

		if (setting->mask != 0xff || setting->update) {
			ret = slim_readb(codec, reg);
			if (ret < 0)
				goto failed;
			value = (value & setting->mask) | (ret & ~setting->mask);
			if (ret == value)
				goto settle;
		}
		ret = slim_writeb(codec, reg, value);
		if (ret < 0)
			goto failed;
settle:
		/* The hardware still needs the delay when no write was needed. */
		if (setting->delay_us)
			usleep_range(setting->delay_us, setting->delay_us + 100);
		continue;

failed:
		dev_err(&codec->dev, "WCD9310 register %#x failed: %d\n", reg, ret);
		if (!cleanup)
			return ret;
		if (!status)
			status = ret;
	}
	return status;
}

static int wcd9310_init_codec(struct slim_device *codec, unsigned int version)
{
	struct device *bus = codec->ctrl->dev;
	unsigned int i;
	int ret;

	ret = pm_runtime_resume_and_get(bus);
	if (ret < 0)
		return ret;

	ret = wcd9310_apply_settings(codec, wcd9310_bring_up,
				     ARRAY_SIZE(wcd9310_bring_up), false);
	for (i = 0; !ret && i < ARRAY_SIZE(wcd9310_lg_init); i++) {
		struct wcd9310_setting setting = wcd9310_lg_init[i];

		if (version < 2) {
			if (setting.reg == WCD9310_MICB4_CTL_V2)
				setting.reg = WCD9310_MICB4_CTL_V1;
			else if (setting.reg == WCD9310_MICB4_RBIAS_V2)
				setting.reg = WCD9310_MICB4_RBIAS_V1;
		}
		ret = wcd9310_apply_settings(codec, &setting, 1, false);
	}
	if (!ret && version == 2)
		ret = wcd9310_apply_settings(codec, los14_defaults,
					     ARRAY_SIZE(los14_defaults), false);
	if (ret)
		wcd9310_apply_settings(codec, wcd9310_bring_down,
				       ARRAY_SIZE(wcd9310_bring_down), true);
	pm_runtime_mark_last_busy(bus);
	pm_runtime_put_autosuspend(bus);
	return ret;
}

static void wcd9310_power_down(void *data)
{
	struct slim_device *codec = data;
	struct device *bus = codec->ctrl->dev;

	if (pm_runtime_resume_and_get(bus) < 0)
		return;
	wcd9310_apply_settings(codec, wcd9310_bring_down,
			       ARRAY_SIZE(wcd9310_bring_down), true);
	pm_runtime_mark_last_busy(bus);
	pm_runtime_put_autosuspend(bus);
}

static int wcd9310_program_ports(struct wcd9310_audio *audio, bool playback,
				  bool enable)
{
	static const struct wcd9310_setting playback_ports[] = {
		{ WCD9310_RX_PORT_GROUP, 0xff, 3 },
		{ WCD9310_RX_PORT_CFG, 0xff, WCD9310_PORT_WATERMARK },
		{ WCD9310_RX_PORT_GROUP + 4, 0xff, 3 },
		{ WCD9310_RX_PORT_CFG + 1, 0xff, WCD9310_PORT_WATERMARK },
	};
	static const struct wcd9310_setting capture_ports[] = {
		{ WCD9310_TX_PORT_GROUP, 0xff, BIT(6) },
		{ WCD9310_TX_PORT_GROUP + 1, 0xff, 0 },
		{ WCD9310_TX_PORT_CFG, 0xff, WCD9310_PORT_WATERMARK },
	};
	static const struct wcd9310_setting playback_off[] = {
		{ WCD9310_RX_PORT_CFG, 0xff, 0 },
		{ WCD9310_RX_PORT_CFG + 1, 0xff, 0 },
	};
	static const struct wcd9310_setting capture_off[] = {
		{ WCD9310_TX_PORT_CFG, 0xff, 0 },
	};
	struct slim_device *interface = audio->interface;

	if (playback && enable)
		return wcd9310_apply_settings(interface, playback_ports,
					      ARRAY_SIZE(playback_ports), false);
	if (enable)
		return wcd9310_apply_settings(interface, capture_ports,
					      ARRAY_SIZE(capture_ports), false);
	if (playback)
		return wcd9310_apply_settings(interface, playback_off,
					      ARRAY_SIZE(playback_off), true);
	return wcd9310_apply_settings(interface, capture_off,
				      ARRAY_SIZE(capture_off), true);
}

struct wcd9310_path {
	const struct wcd9310_setting *on;
	const struct wcd9310_setting *off;
	size_t on_count;
	size_t off_count;
};

#define WCD9310_PATH(name) { \
	.on = wcd9310_start_##name, .on_count = ARRAY_SIZE(wcd9310_start_##name), \
	.off = wcd9310_stop_##name, .off_count = ARRAY_SIZE(wcd9310_stop_##name), \
}

/* 14.1 applies the speaker mixer before opening the PCM. No MCLK is
 * required for SLIM register access, as in wcd9310_init_codec().
 */
static int los14_select(struct wcd9310_audio *audio, bool on)
{
	struct slim_device *codec = audio->codec;
	struct device *bus = codec->ctrl->dev;
	int ret;

	if (audio->los14_selected == on)
		return 0;
	ret = pm_runtime_resume_and_get(bus);
	if (ret < 0)
		return ret;
	if (on)
		ret = wcd9310_apply_settings(codec, los14_speaker,
					     ARRAY_SIZE(los14_speaker), false);
	if (!on || ret) {
		int err = wcd9310_apply_settings(codec, los14_idle,
						ARRAY_SIZE(los14_idle), true);

		if (!ret)
			ret = err;
	}
	pm_runtime_mark_last_busy(bus);
	pm_runtime_put_autosuspend(bus);
	audio->los14_selected = !ret && on;
	return ret;
}

static int los14_interpolators(struct slim_device *codec)
{
	static const u16 gains[] = { WCD9310_RX3_GAIN, WCD9310_RX5_GAIN };
	int ret, i;

	ret = wcd9310_apply_settings(codec, los14_power_up,
				     ARRAY_SIZE(los14_power_up), false);
	if (ret)
		return ret;
	/* tabla_codec_reset_interpolator(): read and re-latch the actual
	 * gain after the clock switch. These two registers are volatile.
	 */
	for (i = 0; i < ARRAY_SIZE(gains); i++) {
		u16 reg = WCD9310_REG(gains[i]);

		ret = slim_readb(codec, reg);
		if (ret < 0)
			return ret;
		ret = slim_writeb(codec, reg, ret);
		if (ret)
			return ret;
	}
	return 0;
}

static int los14_lineout(struct slim_device *codec)
{
	int ret, i;

	ret = wcd9310_apply_settings(codec, los14_pa_up,
				     ARRAY_SIZE(los14_pa_up), false);
	if (ret)
		return ret;
	for (i = 0; i < 4; i++)
		usleep_range(16, 16);
	return 0;
}

static int wcd9310_route(struct wcd9310_audio *audio, int direction, bool wired,
			 bool enable)
{
	static const struct wcd9310_path paths[2][2] = {
		[SNDRV_PCM_STREAM_PLAYBACK] = {
			WCD9310_PATH(playback), WCD9310_PATH(headphones),
		},
		[SNDRV_PCM_STREAM_CAPTURE] = {
			WCD9310_PATH(capture), WCD9310_PATH(headset_mic),
		},
	};
	const struct wcd9310_path *path = &paths[direction][wired];

	struct slim_device *codec = audio->codec;
	bool speaker = direction == SNDRV_PCM_STREAM_PLAYBACK && !wired;
	u8 mask = audio->tabla2 ? 0x0f : 0x03;
	const struct wcd9310_setting pa = {
		WCD9310_LINE_PA, mask, enable ? mask : 0, enable ? 16 : 0,
	};
	int ret, first = 0;

	if (speaker && audio->tabla2) {
		if (!enable)
			return wcd9310_apply_settings(codec, los14_power_down,
						ARRAY_SIZE(los14_power_down), true);
		ret = los14_select(audio, true);
		if (ret)
			return ret;
		ret = los14_interpolators(codec);
		if (ret || !audio->ports_connected[direction])
			return ret;
		/* An already linked stream can switch from headphones. */
		return los14_lineout(codec);
	}
	if (enable) {
		ret = wcd9310_apply_settings(codec, path->on, path->on_count, false);
		if (ret || !speaker)
			return ret;
		return wcd9310_apply_settings(codec, &pa, 1, false);
	}
	if (speaker)
		first = wcd9310_apply_settings(codec, &pa, 1, true);
	ret = wcd9310_apply_settings(codec, path->off, path->off_count, true);
	return first ? first : ret;
}

static int wcd9310_port_message(struct slim_device *codec, u8 code, u8 *bytes, size_t size)
{
	struct slim_val_inf value = { .num_bytes = size, .wbuf = bytes };
	DEFINE_SLIM_LDEST_TXN(txn, code, size + 4, codec->laddr, &value);

	return slim_do_transfer(codec->ctrl, &txn);
}

void v500_playback_session(struct slim_controller *bus, bool active);
int v500_sat_group(struct slim_controller *bus, bool playback);
static int wcd9310_bus_stream(struct slim_device *codec, bool playback, bool enable)
{
	const struct wcd9310_channel *channels = playback ? wcd9310_rx_channels : wcd9310_tx_channels;
	size_t count = playback ? ARRAY_SIZE(wcd9310_rx_channels) : ARRAY_SIZE(wcd9310_tx_channels);
	u8 connect = playback ? SLIM_MSG_MC_CONNECT_SINK : SLIM_MSG_MC_CONNECT_SOURCE;
	struct slim_controller *ctrl = codec->ctrl;
	size_t index = 0;
	int ret = 0;

	mutex_lock(&ctrl->sched.m_reconf);
	if (enable) {
		for (; index < count; index++) {
			u8 port[] = { channels[index].port, channels[index].number };

			ret = wcd9310_port_message(codec, connect, port, sizeof(port));
			if (ret)
				goto disconnect;
		}
		mutex_unlock(&ctrl->sched.m_reconf);
		ret = v500_sat_group(ctrl, playback);
		if (!ret)
			return 0;
		mutex_lock(&ctrl->sched.m_reconf);
	}
	index = count;
disconnect:
	while (index) {
		u8 port = channels[--index].port;

		wcd9310_port_message(codec, SLIM_MSG_MC_DISCONNECT_PORT, &port, sizeof(port));
	}
	mutex_unlock(&ctrl->sched.m_reconf);
	return ret;
}

static int wcd9310_link_ports(struct wcd9310_audio *audio, int direction)
{
	bool playback = direction == SNDRV_PCM_STREAM_PLAYBACK;
	int ret;

	ret = wcd9310_program_ports(audio, playback, true);
	if (!ret)
		ret = wcd9310_bus_stream(audio->codec, playback, true);
	if (ret)
		wcd9310_program_ports(audio, playback, false);
	else
		audio->ports_connected[direction] = true;
	return ret;
}

static void wcd9310_unlink_ports(struct wcd9310_audio *audio, int direction)
{
	bool playback = direction == SNDRV_PCM_STREAM_PLAYBACK;

	if (!audio->ports_connected[direction])
		return;
	if (playback && audio->watch.running) {
		struct v500_pgd_watch *w = &audio->watch;
		bool done = wait_for_completion_timeout(&w->detached, msecs_to_jiffies(1000));

		v500_pgd_stop(w);
		if (!done || w->failed || w->disconnected != V500_RX_BITS) {
			dev_warn(&audio->codec->dev, "v500audio explicit disconnect mask=%#x\n",
				 w->disconnected);
			wcd9310_bus_stream(audio->codec, true, false);
		}
	} else {
		wcd9310_bus_stream(audio->codec, playback, false);
	}
	wcd9310_program_ports(audio, playback, false);
	audio->ports_connected[direction] = false;
}

static void wcd9310_audio_clock_off(struct wcd9310_audio *audio)
{
	wcd9310_apply_settings(audio->codec, wcd9310_gate_clock,
			       ARRAY_SIZE(wcd9310_gate_clock), true);
	wcd9310_apply_settings(audio->codec, wcd9310_stop_clock,
			       ARRAY_SIZE(wcd9310_stop_clock), true);
	clk_disable_unprepare(audio->mclk);
	pm_runtime_mark_last_busy(audio->codec->ctrl->dev);
	pm_runtime_put_autosuspend(audio->codec->ctrl->dev);
}

static int wcd9310_audio_clock_on(struct wcd9310_audio *audio)
{
	int ret;

	ret = pm_runtime_resume_and_get(audio->codec->ctrl->dev);
	if (ret < 0)
		return ret;
	ret = clk_set_rate(audio->mclk, 12288000);
	if (ret)
		goto put_runtime;
	ret = clk_prepare_enable(audio->mclk);
	if (ret)
		goto put_runtime;
	ret = wcd9310_apply_settings(audio->codec, wcd9310_gate_clock,
				     ARRAY_SIZE(wcd9310_gate_clock), false);
	if (!ret)
		ret = wcd9310_apply_settings(audio->codec, wcd9310_start_clock,
					     ARRAY_SIZE(wcd9310_start_clock), false);
	if (ret)
		wcd9310_audio_clock_off(audio);
	return ret;

put_runtime:
	pm_runtime_mark_last_busy(audio->codec->ctrl->dev);
	pm_runtime_put_autosuspend(audio->codec->ctrl->dev);
	return ret;
}

static int v500_mic_status(struct wcd9310_audio *audio, bool on)
{
	static const u16 reg[] = {
		WCD9310_MICBIAS1, WCD9310_ADC12_EN, WCD9310_OTHER_CLK, WCD9310_TX_CLK,
		WCD9310_DEC6_INPUT, WCD9310_SLIM_TX7_INPUT, WCD9310_DEC6_GAIN,
		WCD9310_DEC6_VOLUME_CFG, WCD9310_RX_CLK, WCD9310_DEC6_RATE,
		WCD9310_TX_PORT_GROUP, WCD9310_TX_PORT_CFG
	};
	u8 v[ARRAY_SIZE(reg)];
	int i, val;
	bool ok;

	for (i = 0; i < ARRAY_SIZE(reg); i++) {
		val = slim_readb(i < 10 ? audio->codec : audio->interface, WCD9310_REG(reg[i]));
		if (val < 0) {
			pr_warn("TX7 on=%d failed reg=%x err=%d\n", on, reg[i], val);
			return val;
		}
		v[i] = val;
	}
	if (on)
		ok = (v[0] & 0x80) && (v[1] & 0x80) && (v[2] & 6) == 6 &&
			(v[3] & 0x20) && (v[4] & 12) == 8 && (v[5] & 31) == 13 &&
			v[6] == V500_DEC6_CAPTURE_GAIN && !(v[7] & 1) && (v[9] & 7) == 3 &&
			v[10] == 64 && v[11] == WCD9310_PORT_WATERMARK;
	else
		ok = !(v[0] & 0x80) && !(v[1] & 0x80) && !(v[3] & 0x20) &&
			!(v[5] & 31) && !v[11];
	if (!ok)
		dev_warn_ratelimited(&audio->codec->dev, "TX7 register mismatch (on=%d)\n", on);
	return ok ? 0 : -EIO;
}

static int los14_startup(struct snd_pcm_substream *s, struct snd_soc_dai *dai)
{
	struct wcd9310_audio *audio = dev_get_drvdata(dai->dev);
	int ret = 0;

	if (s->stream == SNDRV_PCM_STREAM_CAPTURE)
		return 0;
	mutex_lock(&audio->lock);
	if (audio->tabla2 && !audio->wired[0])
		ret = los14_select(audio, true);
	mutex_unlock(&audio->lock);
	return ret;
}

static void los14_shutdown(struct snd_pcm_substream *s, struct snd_soc_dai *dai)
{
	struct wcd9310_audio *audio = dev_get_drvdata(dai->dev);

	if (s->stream != SNDRV_PCM_STREAM_PLAYBACK)
		return;
	mutex_lock(&audio->lock);
	los14_select(audio, false);
	mutex_unlock(&audio->lock);
}

static int wcd9310_audio_hw_params(struct snd_pcm_substream *substream,
				  struct snd_pcm_hw_params *params,
				  struct snd_soc_dai *dai)
{
	if (substream->stream == SNDRV_PCM_STREAM_CAPTURE)
		return params_rate(params) == 48000 && params_width(params) == 16 &&
			params_channels(params) == 1 ? 0 : -EINVAL;
	return params_rate(params) == 48000 && params_width(params) == 16 &&
		params_channels(params) == 2 ? 0 : -EINVAL;
}

static int wcd9310_audio_prepare(struct snd_pcm_substream *substream,
				  struct snd_soc_dai *dai)
{
	struct wcd9310_audio *audio = dev_get_drvdata(dai->dev);
	int dir = substream->stream;
	int ret = 0;

	if (!audio->late_port_link)
		return -ENODEV;
	mutex_lock(&audio->lock);
	if (audio->active[dir]) {
		if (dir == SNDRV_PCM_STREAM_PLAYBACK && READ_ONCE(audio->watch.failed))
			ret = -EIO;
		goto unlock;
	}
	/* Either direction may own the first reference to the shared MCLK. */
	if (!audio->active[!dir]) {
		ret = wcd9310_audio_clock_on(audio);
		if (ret)
			goto unlock;
	}
	ret = slim_get_logical_addr(audio->interface);
	if (ret)
		goto clock_off;
	ret = wcd9310_route(audio, dir, audio->wired[dir], true);
	if (ret)
		goto route_off;
	ret = wcd9310_link_ports(audio, dir);
	if (ret)
		goto route_off;
	if (dir == SNDRV_PCM_STREAM_PLAYBACK) {
		if (audio->tabla2 && !audio->wired[dir])
			ret = los14_lineout(audio->codec);
		if (!ret)
			ret = v500_pgd_start(&audio->watch);
		/* An active MM5 stream can change endpoints without reopening. */
		if (!ret && audio->tabla2)
			v500_playback_session(audio->codec->ctrl, true);
	} else if (audio->tabla2 && !audio->wired[dir]) {
		ret = v500_mic_status(audio, true);
	}
	if (ret) {
		wcd9310_unlink_ports(audio, dir);
		goto route_off;
	}
	audio->active[dir] = true;
	goto unlock;
route_off:
	wcd9310_route(audio, dir, audio->wired[dir], false);
clock_off:
	if (!audio->active[!dir])
		wcd9310_audio_clock_off(audio);
unlock:
	mutex_unlock(&audio->lock);
	return ret;
}

static int wcd9310_audio_hw_free(struct snd_pcm_substream *substream,
				struct snd_soc_dai *dai)
{
	struct wcd9310_audio *audio = dev_get_drvdata(dai->dev);
	int direction = substream->stream;

	mutex_lock(&audio->lock);
	if (audio->active[direction]) {
		if (direction == SNDRV_PCM_STREAM_PLAYBACK)
			v500_playback_session(audio->codec->ctrl, false);
		wcd9310_unlink_ports(audio, direction);
		wcd9310_route(audio, direction, audio->wired[direction], false);
		if (direction == SNDRV_PCM_STREAM_CAPTURE &&
		    audio->tabla2 && !audio->wired[direction])
			v500_mic_status(audio, false);
		audio->active[direction] = false;
		if (!audio->active[!direction])
			wcd9310_audio_clock_off(audio);
	}
	mutex_unlock(&audio->lock);
	return 0;
}

static const struct snd_soc_dai_ops wcd9310_audio_dai_ops = {
	.startup = los14_startup,
	.shutdown = los14_shutdown,
	.hw_params = wcd9310_audio_hw_params,
	.prepare = wcd9310_audio_prepare,
	.hw_free = wcd9310_audio_hw_free,
};

static struct snd_soc_dai_driver wcd9310_audio_dais[] = {
	{
		.id = 0,
		.name = "wcd9310-playback",
		.playback = {
			.stream_name = "WCD9310 Playback",
			.channels_min = 2,
			.channels_max = 2,
			.rates = SNDRV_PCM_RATE_48000,
			.formats = SNDRV_PCM_FMTBIT_S16_LE,
		},
		.ops = &wcd9310_audio_dai_ops,
	}, {
		.id = 1,
		.name = "wcd9310-capture",
		.capture = {
			.stream_name = "WCD9310 Capture",
			.channels_min = 1,
			.channels_max = 1,
			.rates = SNDRV_PCM_RATE_48000,
			.formats = SNDRV_PCM_FMTBIT_S16_LE,
		},
		.ops = &wcd9310_audio_dai_ops,
	},
};

static const char * const wcd9310_output_names[] = { "Speaker", "Headphones" };
static const char * const wcd9310_input_names[] = { "Built-in Mic", "Headset Mic" };
static SOC_ENUM_SINGLE_EXT_DECL(wcd9310_output_path, wcd9310_output_names);
static SOC_ENUM_SINGLE_EXT_DECL(wcd9310_input_path, wcd9310_input_names);

static int wcd9310_control_direction(struct snd_kcontrol *control)
{
	return control->private_value == (unsigned long)&wcd9310_output_path ?
		SNDRV_PCM_STREAM_PLAYBACK : SNDRV_PCM_STREAM_CAPTURE;
}

static int wcd9310_audio_path_get(struct snd_kcontrol *control,
				  struct snd_ctl_elem_value *value)
{
	struct snd_soc_component *component = snd_soc_kcontrol_component(control);
	struct wcd9310_audio *audio = snd_soc_component_get_drvdata(component);
	int direction = wcd9310_control_direction(control);

	value->value.enumerated.item[0] = READ_ONCE(audio->wired[direction]);
	return 0;
}

static void wcd9310_set_speaker_pins(struct snd_soc_component *component, bool enable)
{
	struct snd_soc_dapm_context *dapm = &component->card->dapm;

	snd_soc_dapm_mutex_lock(dapm);
	if (enable) {
		snd_soc_dapm_enable_pin_unlocked(dapm, "Top Speaker");
		snd_soc_dapm_enable_pin_unlocked(dapm, "Bottom Speaker");
		snd_soc_dapm_disable_pin_unlocked(dapm, "Headphones");
	} else {
		snd_soc_dapm_enable_pin_unlocked(dapm, "Headphones");
		snd_soc_dapm_disable_pin_unlocked(dapm, "Top Speaker");
		snd_soc_dapm_disable_pin_unlocked(dapm, "Bottom Speaker");
	}
	snd_soc_dapm_sync_unlocked(dapm);
	snd_soc_dapm_mutex_unlock(dapm);
}

static int wcd9310_audio_path_put(struct snd_kcontrol *control,
				  struct snd_ctl_elem_value *value)
{
	struct snd_soc_component *component = snd_soc_kcontrol_component(control);
	struct wcd9310_audio *audio = snd_soc_component_get_drvdata(component);
	int direction = wcd9310_control_direction(control);
	bool playback = direction == SNDRV_PCM_STREAM_PLAYBACK;
	unsigned int new_path = value->value.enumerated.item[0];
	bool old_path;
	int ret = 0;

	if (new_path > 1)
		return -EINVAL;
	mutex_lock(&audio->lock);
	old_path = audio->wired[direction];
	if (new_path == old_path)
		goto unlock;
	if (playback && new_path)
		wcd9310_set_speaker_pins(component, false);
	if (audio->active[direction]) {
		ret = wcd9310_route(audio, direction, old_path, false);
		if (!ret)
			ret = wcd9310_route(audio, direction, new_path, true);
		if (ret) {
			wcd9310_route(audio, direction, new_path, false);
			wcd9310_route(audio, direction, old_path, true);
			if (playback && !old_path)
				wcd9310_set_speaker_pins(component, true);
			goto unlock;
		}
	}
	WRITE_ONCE(audio->wired[direction], new_path);
	if (playback && !new_path)
		wcd9310_set_speaker_pins(component, true);
	ret = 1;
unlock:
	mutex_unlock(&audio->lock);
	return ret;
}

static const struct snd_kcontrol_new wcd9310_audio_controls[] = {
	SOC_ENUM_EXT("Output Path", wcd9310_output_path,
		     wcd9310_audio_path_get, wcd9310_audio_path_put),
	SOC_ENUM_EXT("Input Path", wcd9310_input_path,
		     wcd9310_audio_path_get, wcd9310_audio_path_put),
};

static const struct snd_soc_dapm_widget wcd9310_audio_widgets[] = {
	SND_SOC_DAPM_OUTPUT("LINEOUT1"),
	SND_SOC_DAPM_OUTPUT("LINEOUT2"),
	SND_SOC_DAPM_OUTPUT("Headphones"),
	SND_SOC_DAPM_INPUT("Analog Mic"),
};

static const struct snd_soc_dapm_route wcd9310_audio_routes[] = {
	{ "LINEOUT1", NULL, "WCD9310 Playback" },
	{ "LINEOUT2", NULL, "WCD9310 Playback" },
	{ "Headphones", NULL, "WCD9310 Playback" },
	{ "WCD9310 Capture", NULL, "Analog Mic" },
};

static int wcd9310_audio_component_probe(struct snd_soc_component *component)
{
	return snd_soc_dapm_disable_pin(snd_soc_component_get_dapm(component), "Headphones");
}

static const struct snd_soc_component_driver wcd9310_audio_component = {
	.name = "wcd9310-audio",
	.probe = wcd9310_audio_component_probe,
	.controls = wcd9310_audio_controls,
	.num_controls = ARRAY_SIZE(wcd9310_audio_controls),
	.dapm_widgets = wcd9310_audio_widgets,
	.num_dapm_widgets = ARRAY_SIZE(wcd9310_audio_widgets),
	.dapm_routes = wcd9310_audio_routes,
	.num_dapm_routes = ARRAY_SIZE(wcd9310_audio_routes),
};

static void wcd9310_put_interface(void *data)
{
	put_device(data);
}

static int wcd9310_register_audio(struct slim_device *codec, unsigned int version)
{
	struct device_node *node;
	struct device *dev = &codec->dev;
	struct wcd9310_audio *audio;
	int ret;

	audio = devm_kzalloc(dev, sizeof(*audio), GFP_KERNEL);
	if (!audio)
		return -ENOMEM;
	audio->codec = codec;
	/* LINEOUT2 and LINEOUT3 exchange roles on Tabla 1.x. */
	audio->tabla2 = version == 2;
	audio->late_port_link = of_property_read_bool(dev->of_node, "qcom,slim-connect-after-afe");
	audio->mclk = devm_clk_get(dev, "mclk");
	if (IS_ERR(audio->mclk))
		return dev_err_probe(dev, PTR_ERR(audio->mclk), "cannot get audio MCLK\n");
	node = of_parse_phandle(dev->of_node, "slim-ifc-dev", 0);
	if (!node)
		return -EINVAL;
	audio->interface = of_slim_get_device(codec->ctrl, node);
	of_node_put(node);
	if (!audio->interface)
		return -EPROBE_DEFER;
	ret = devm_add_action_or_reset(dev, wcd9310_put_interface, &audio->interface->dev);
	if (ret)
		return ret;

	/* All dependencies have been acquired. Initialize before ASoC can open. */
	ret = wcd9310_init_codec(codec, version);
	if (ret)
		return dev_err_probe(dev, ret, "cannot initialize WCD9310\n");
	ret = devm_add_action_or_reset(dev, wcd9310_power_down, codec);
	if (ret)
		return ret;
	audio->watch.codec = codec;
	audio->watch.intf = audio->interface;
	ret = v500_pgd_init(&audio->watch);
	if (ret)
		return dev_err_probe(dev, ret, "cannot initialize SLIM interrupt\n");
	ret = devm_add_action_or_reset(dev, v500_pgd_cleanup, &audio->watch);
	if (ret)
		return ret;
	mutex_init(&audio->lock);
	dev_set_drvdata(dev, audio);

	return devm_snd_soc_register_component(dev, &wcd9310_audio_component,
					      wcd9310_audio_dais,
					      ARRAY_SIZE(wcd9310_audio_dais));
}
