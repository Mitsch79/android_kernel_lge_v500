// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2011-2017, The Linux Foundation
 */

#include <linux/irq.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/slab.h>
#include <linux/io.h>
#include <linux/interrupt.h>
#include <linux/kfifo.h>
#include <linux/platform_device.h>
#include <linux/mfd/syscon.h>
#include <linux/regmap.h>
#include <linux/delay.h>
#include <linux/clk.h>
#include <linux/of.h>
#include <linux/pm_runtime.h>
#include "slimbus.h"

/* Manager registers */
#define	MGR_CFG		0x200
#define	MGR_STATUS	0x204
#define	MGR_INT_EN	0x210
#define	MGR_INT_STAT	0x214
#define	MGR_INT_CLR	0x218
#define	MGR_TX_MSG	0x230
#define	MGR_RX_MSG	0x270
#define	MGR_IE_STAT	0x2F0
#define	MGR_VE_STAT	0x300
#define	MGR_CFG_ENABLE	1

/* Framer registers */
#define	FRM_CFG		0x400
#define	FRM_STAT	0x404
#define	FRM_INT_EN	0x410
#define	FRM_INT_STAT	0x414
#define	FRM_INT_CLR	0x418
#define	FRM_WAKEUP	0x41C
#define	FRM_CLKCTL_DONE	0x420
#define	FRM_IE_STAT	0x430
#define	FRM_VE_STAT	0x440

/* Interface registers */
#define	INTF_CFG	0x600
#define	INTF_STAT	0x604
#define	INTF_INT_EN	0x610
#define	INTF_INT_STAT	0x614
#define	INTF_INT_CLR	0x618
#define	INTF_IE_STAT	0x630
#define	INTF_VE_STAT	0x640

/* Interrupt status bits */
#define	MGR_INT_TX_NACKED_2	BIT(25)
#define	MGR_INT_MSG_BUF_CONTE	BIT(26)
#define	MGR_INT_RX_MSG_RCVD	BIT(30)
#define	MGR_INT_TX_MSG_SENT	BIT(31)
#define MGR_INT_TX_DONE (MGR_INT_TX_MSG_SENT | MGR_INT_TX_NACKED_2 | \
			 MGR_INT_MSG_BUF_CONTE)

/* Framer config register settings */
#define	FRM_ACTIVE	1
#define	CLK_GEAR	7
#define	ROOT_FREQ	11
#define	REF_CLK_GEAR	15
#define	INTR_WAKE	19

#define SLIM_MSG_ASM_FIRST_WORD(l, mt, mc, dt, ad) \
		((l) | ((mt) << 5) | ((mc) << 8) | ((dt) << 15) | ((ad) << 16))

#define SLIM_ROOT_FREQ 24576000
#define QCOM_SLIM_AUTOSUSPEND 1000

/* MAX message size over control channel */
#define SLIM_MSGQ_BUF_LEN	40
#define QCOM_TX_TIMEOUT_MS 1000
#define QCOM_RX_MSGS	8

#define CFG_PORT(r, v) ((v) ? CFG_PORT_V2(r) : CFG_PORT_V1(r))

/* V2 Component registers */
#define CFG_PORT_V2(r) ((r ## _V2))
#define	COMP_CFG_V2		4
#define	COMP_TRUST_CFG_V2	0x3000

/* V1 Component registers */
#define CFG_PORT_V1(r) ((r ## _V1))
#define	COMP_CFG_V1		0
#define	COMP_TRUST_CFG_V1	0x14

/* Resource group info for manager, and non-ported generic device-components */
#define EE_MGR_RSC_GRP	(1 << 10)
#define EE_NGD_2	(2 << 6)
#define EE_NGD_1	0

struct qcom_slim_sat_message {
	u8 data[SLIM_MSGQ_BUF_LEN];
	u8 len;
};

struct qcom_slim_ctrl {
	struct slim_controller  ctrl;
	struct slim_framer	framer;
	struct device		*dev;
	void __iomem		*base;

	DECLARE_KFIFO(rx, struct slim_eaddr, QCOM_RX_MSGS);
	DECLARE_KFIFO(sat_rx, struct qcom_slim_sat_message, QCOM_RX_MSGS);
	bool audio_satellite;
	u8 sat_la[2];
	u8 sat_defined;
	u8 sat_requested;
	u8 sat_active;
	struct mutex		tx_lock;
	spinlock_t		tx_irq_lock;
	struct completion	tx_done;
	int			tx_result;
	bool			tx_pending;
	bool			tx_faulted;
	bool			legacy_address_assign;

	int			irq;
	struct workqueue_struct *rxwq;
	struct work_struct	wd;
	struct clk		*rclk;
	struct clk		*hclk;
};

static void qcom_slim_queue_tx(struct qcom_slim_ctrl *ctrl, void *buf,
			       u8 len, u32 tx_reg)
{
	int count = (len + 3) >> 2;

	__iowrite32_copy(ctrl->base + tx_reg, buf, count);

	/* Ensure Oder of subsequent writes */
	mb();
}

static irqreturn_t qcom_slim_handle_tx_irq(struct qcom_slim_ctrl *ctrl)
{
	unsigned long flags;
	u32 status;

	spin_lock_irqsave(&ctrl->tx_irq_lock, flags);
	status = readl_relaxed(ctrl->base + MGR_INT_STAT) & MGR_INT_TX_DONE;
	if (!status) {
		spin_unlock_irqrestore(&ctrl->tx_irq_lock, flags);
		return IRQ_NONE;
	}

	writel(status, ctrl->base + MGR_INT_CLR);
	if (ctrl->tx_pending) {
		if (status & MGR_INT_TX_NACKED_2)
			ctrl->tx_result = -ENOTCONN;
		else if (status & MGR_INT_MSG_BUF_CONTE)
			ctrl->tx_result = -EBUSY;
		else
			ctrl->tx_result = 0;
		ctrl->tx_pending = false;
		complete(&ctrl->tx_done);
	}
	spin_unlock_irqrestore(&ctrl->tx_irq_lock, flags);
	return IRQ_HANDLED;
}

static irqreturn_t qcom_slim_handle_rx_irq(struct qcom_slim_ctrl *ctrl)
{
	u32 words[SLIM_MSGQ_BUF_LEN / sizeof(u32)];
	u8 *msg = (u8 *)words;
	u8 len, mt, mc;

	words[0] = readl_relaxed(ctrl->base + MGR_RX_MSG);
	len = SLIM_HEADER_GET_RL(words[0]);
	mt = SLIM_HEADER_GET_MT(words[0]);
	mc = SLIM_HEADER_GET_MC(words[0] >> 8);

	if (len >= 4)
		__ioread32_copy(words + 1, ctrl->base + MGR_RX_MSG + 4,
				DIV_ROUND_UP(len, sizeof(u32)) - 1);

	writel(MGR_INT_RX_MSG_RCVD, ctrl->base + MGR_INT_CLR);
	/* Flush the clear before unmasking the level-triggered interrupt. */
	readl_relaxed(ctrl->base + MGR_INT_STAT);

	if (len < 4)
		return IRQ_HANDLED;
	if (mt != SLIM_MSG_MT_CORE) {
		if (ctrl->audio_satellite && (mt == SLIM_MSG_MT_DEST_REFERRED_USER ||
					      mt == SLIM_MSG_MT_SRC_REFERRED_USER)) {
			struct qcom_slim_sat_message entry = { .len = len };

			dev_dbg_ratelimited(ctrl->dev, "SLIMbus satellite RX type %#x: %*ph\n",
					    mt, (int)len, msg);
			memcpy(entry.data, msg, len);
			if (kfifo_put(&ctrl->sat_rx, entry))
				queue_work(ctrl->rxwq, &ctrl->wd);
			else
				dev_warn_ratelimited(ctrl->dev, "SLIMbus satellite RX queue full\n");
		}
		return IRQ_HANDLED;
	}

	switch (mc) {
	case SLIM_MSG_MC_REPORT_PRESENT: {
		struct slim_eaddr eaddr;

		if (len < 8)
			break;
		eaddr.manf_id = (msg[2] << 8) | msg[3];
		eaddr.prod_code = (msg[4] << 8) | msg[5];
		eaddr.dev_index = msg[6];
		eaddr.instance = msg[7];
		if (kfifo_put(&ctrl->rx, eaddr))
			queue_work(ctrl->rxwq, &ctrl->wd);
		else
			dev_warn_ratelimited(ctrl->dev, "SLIMbus RX queue full\n");
		break;
	}
	case SLIM_MSG_MC_REPLY_INFORMATION:
	case SLIM_MSG_MC_REPLY_VALUE:
		if (len > 4 && len <= 20)
			slim_msg_response(&ctrl->ctrl, msg + 4, msg[3], len - 4);
		break;
	default:
		dev_dbg_ratelimited(ctrl->dev, "unhandled core message %#x\n", mc);
	}

	return IRQ_HANDLED;
}

static irqreturn_t qcom_slim_interrupt(int irq, void *d)
{
	struct qcom_slim_ctrl *ctrl = d;
	u32 stat = readl_relaxed(ctrl->base + MGR_INT_STAT);
	int ret = IRQ_NONE;

	if (stat & MGR_INT_TX_DONE)
		ret = qcom_slim_handle_tx_irq(ctrl);

	if (stat & MGR_INT_RX_MSG_RCVD)
		ret = qcom_slim_handle_rx_irq(ctrl);

	return ret;
}

static int qcom_clk_pause_wakeup(struct slim_controller *sctrl)
{
	struct qcom_slim_ctrl *ctrl = dev_get_drvdata(sctrl->dev);

	clk_prepare_enable(ctrl->hclk);
	clk_prepare_enable(ctrl->rclk);
	enable_irq(ctrl->irq);

	writel_relaxed(1, ctrl->base + FRM_WAKEUP);
	/* Make sure framer wakeup write goes through before ISR fires */
	mb();
	/*
	 * HW Workaround: Currently, slave is reporting lost-sync messages
	 * after SLIMbus comes out of clock pause.
	 * Transaction with slave fail before slave reports that message
	 * Give some time for that report to come
	 * SLIMbus wakes up in clock gear 10 at 24.576MHz. With each superframe
	 * being 250 usecs, we wait for 5-10 superframes here to ensure
	 * we get the message
	 */
	usleep_range(1250, 2500);
	return 0;
}

static int qcom_xfer_msg(struct slim_controller *sctrl, struct slim_msg_txn *txn)
{
	struct qcom_slim_ctrl *ctrl = dev_get_drvdata(sctrl->dev);
	u32 packet[SLIM_MSGQ_BUF_LEN / sizeof(u32)] = { };
	u8 *start = (u8 *)packet, *payload;
	unsigned long flags;
	unsigned int length;
	bool logical = txn->dt == SLIM_MSG_DEST_LOGICALADDR;
	bool address_assign = ctrl->legacy_address_assign &&
			      txn->mc == SLIM_MSG_MC_ASSIGN_LOGICAL_ADDRESS;
	int ret;

	/* The controller length excludes one byte from the framework's count. */
	if (txn->rl < 3 || txn->rl > 32)
		return -EINVAL;
	length = txn->rl - 1;
	packet[0] = SLIM_MSG_ASM_FIRST_WORD(length, txn->mt, txn->mc,
					    !(logical || address_assign), txn->la);
	payload = start + (logical ? 3 : 2);
	if (slim_tid_txn(txn->mt, txn->mc))
		*payload++ = txn->tid;
	if (slim_ec_txn(txn->mt, txn->mc)) {
		*payload++ = txn->ec;
		*payload++ = txn->ec >> 8;
	}
	if (payload - start > length)
		return -EINVAL;
	if (txn->msg && txn->msg->wbuf) {
		if (txn->msg->num_bytes > length - (payload - start))
			return -EINVAL;
		memcpy(payload, txn->msg->wbuf, txn->msg->num_bytes);
	}

	mutex_lock(&ctrl->tx_lock);
	spin_lock_irqsave(&ctrl->tx_irq_lock, flags);
	if (ctrl->tx_faulted) {
		ret = -EIO;
		goto unlock;
	}

	writel(MGR_INT_TX_DONE, ctrl->base + MGR_INT_CLR);
	reinit_completion(&ctrl->tx_done);
	ctrl->tx_pending = true;
	qcom_slim_queue_tx(ctrl, packet, length, MGR_TX_MSG);
	spin_unlock_irqrestore(&ctrl->tx_irq_lock, flags);

	wait_for_completion_timeout(&ctrl->tx_done, msecs_to_jiffies(QCOM_TX_TIMEOUT_MS));
	spin_lock_irqsave(&ctrl->tx_irq_lock, flags);
	if (ctrl->tx_pending) {
		/* A delayed completion may still arrive for this hardware command. */
		ctrl->tx_pending = false;
		ctrl->tx_faulted = true;
		ret = -ETIMEDOUT;
	} else {
		ret = ctrl->tx_result;
	}
unlock:
	spin_unlock_irqrestore(&ctrl->tx_irq_lock, flags);
	mutex_unlock(&ctrl->tx_lock);
	return ret;
}

static int qcom_set_laddr(struct slim_controller *sctrl,
				struct slim_eaddr *ead, u8 laddr)
{
	struct qcom_slim_ctrl *ctrl = dev_get_drvdata(sctrl->dev);
	struct {
		__be16 manf_id;
		__be16 prod_code;
		u8 dev_index;
		u8 instance;
		u8 laddr;
	} __packed p;
	struct slim_val_inf msg = {0};
	DEFINE_SLIM_EDEST_TXN(txn, SLIM_MSG_MC_ASSIGN_LOGICAL_ADDRESS,
			      10, laddr, &msg);
	int ret;

	p.manf_id = cpu_to_be16(ead->manf_id);
	p.prod_code = cpu_to_be16(ead->prod_code);
	p.dev_index = ead->dev_index;
	p.instance = ead->instance;
	p.laddr = laddr;

	msg.wbuf = (void *)&p;
	msg.num_bytes = 7;
	ret = slim_do_transfer(&ctrl->ctrl, &txn);
	if (ret == -ENOTCONN || ret == -EBUSY) {
		usleep_range(1000, 2000);
		ret = slim_do_transfer(&ctrl->ctrl, &txn);
	}

	if (ret)
		dev_err_ratelimited(ctrl->dev, "cannot assign logical address %#x to %x:%x:%x:%x: %d\n",
				    laddr, ead->manf_id, ead->prod_code,
				    ead->dev_index, ead->instance, ret);
	return ret;
}

#include "v500-slim-sat.h"
#include "v500-slim-bam.h"

static void qcom_slim_rxwq(struct work_struct *work)
{
	struct qcom_slim_ctrl *ctrl = container_of(work, struct qcom_slim_ctrl, wd);
	struct qcom_slim_sat_message message;
	struct slim_eaddr eaddr;
	u8 laddr;
	int ret;

	while (kfifo_get(&ctrl->rx, &eaddr)) {
		ret = slim_device_report_present(&ctrl->ctrl, &eaddr, &laddr);
		if (ret && ret != -EAGAIN)
			dev_warn_ratelimited(ctrl->dev, "assign laddr failed: %d\n", ret);
		if (!ret && ctrl->audio_satellite) {
			dev_info(ctrl->dev, "SLIMbus presence %04x:%04x:%u:%u\n",
				 eaddr.manf_id, eaddr.prod_code, eaddr.dev_index, eaddr.instance);
			qcom_sat_present(ctrl, &eaddr);
		}
	}
	while (kfifo_get(&ctrl->sat_rx, &message))
		qcom_sat_process(ctrl, &message);
}

static int qcom_slim_prg_slew(struct platform_device *pdev)
{
	struct device_node *np = pdev->dev.of_node;
	void __iomem *slew;
	struct resource *res;
	struct regmap *tlmm;
	u32 offset;

	/* APQ8064 shares this register window with the TLMM pin controller. */
	if (of_property_present(np, "qcom,tlmm-slew")) {
		tlmm = syscon_regmap_lookup_by_phandle_args(np, "qcom,tlmm-slew",
						     1, &offset);
		if (IS_ERR(tlmm))
			return PTR_ERR(tlmm);
		return regmap_update_bits(tlmm, offset, BIT(0), BIT(0));
	}

	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "slew");
	if (!res)
		return 0;
	slew = devm_ioremap_resource(&pdev->dev, res);
	if (IS_ERR(slew))
		return PTR_ERR(slew);

	writel(1, slew);
	return 0;
}

static int qcom_slim_probe(struct platform_device *pdev)
{
	struct qcom_slim_ctrl *ctrl;
	struct slim_controller *sctrl;
	struct resource *slim_mem;
	int ret, ver;

	ctrl = devm_kzalloc(&pdev->dev, sizeof(*ctrl), GFP_KERNEL);
	if (!ctrl)
		return -ENOMEM;

	ctrl->hclk = devm_clk_get(&pdev->dev, "iface");
	if (IS_ERR(ctrl->hclk))
		return PTR_ERR(ctrl->hclk);

	ctrl->rclk = devm_clk_get(&pdev->dev, "core");
	if (IS_ERR(ctrl->rclk))
		return PTR_ERR(ctrl->rclk);

	ret = clk_set_rate(ctrl->rclk, SLIM_ROOT_FREQ);
	if (ret) {
		dev_err(&pdev->dev, "ref-clock set-rate failed:%d\n", ret);
		return ret;
	}

	ctrl->irq = platform_get_irq(pdev, 0);
	if (ctrl->irq < 0)
		return ctrl->irq;

	sctrl = &ctrl->ctrl;
	sctrl->dev = &pdev->dev;
	ctrl->dev = &pdev->dev;
	platform_set_drvdata(pdev, ctrl);
	dev_set_drvdata(ctrl->dev, ctrl);

	slim_mem = platform_get_resource_byname(pdev, IORESOURCE_MEM, "ctrl");
	ctrl->base = devm_ioremap_resource(ctrl->dev, slim_mem);
	if (IS_ERR(ctrl->base))
		return PTR_ERR(ctrl->base);

	sctrl->set_laddr = qcom_set_laddr;
	sctrl->xfer_msg = qcom_xfer_msg;
	sctrl->wakeup =  qcom_clk_pause_wakeup;
	INIT_KFIFO(ctrl->rx);
	INIT_KFIFO(ctrl->sat_rx);
	ctrl->audio_satellite = of_property_read_bool(pdev->dev.of_node,
						     "qcom,apq8064-audio-satellite");
	memset(ctrl->sat_la, SLIM_LA_MANAGER, sizeof(ctrl->sat_la));
	spin_lock_init(&ctrl->tx_irq_lock);
	mutex_init(&ctrl->tx_lock);
	init_completion(&ctrl->tx_done);
	INIT_WORK(&ctrl->wd, qcom_slim_rxwq);
	ctrl->rxwq = create_singlethread_workqueue("qcom_slim_rx");
	if (!ctrl->rxwq) {
		dev_err(ctrl->dev, "Failed to start Rx WQ\n");
		return -ENOMEM;
	}

	ctrl->framer.rootfreq = SLIM_ROOT_FREQ / 8;
	ctrl->framer.superfreq =
		ctrl->framer.rootfreq / SLIM_CL_PER_SUPERFRAME_DIV8;
	sctrl->a_framer = &ctrl->framer;
	sctrl->clkgear = SLIM_MAX_CLK_GEAR;

	ret = qcom_slim_prg_slew(pdev);
	if (ret) {
		dev_err_probe(ctrl->dev, ret, "cannot set SLIMbus slew rate\n");
		goto err_request_irq_failed;
	}

	ret = devm_request_irq(&pdev->dev, ctrl->irq, qcom_slim_interrupt,
				IRQF_TRIGGER_HIGH | IRQF_NO_AUTOEN,
				"qcom_slim_irq", ctrl);
	if (ret) {
		dev_err(&pdev->dev, "request IRQ failed\n");
		goto err_request_irq_failed;
	}

	ret = clk_prepare_enable(ctrl->hclk);
	if (ret)
		goto err_hclk_enable_failed;

	ret = clk_prepare_enable(ctrl->rclk);
	if (ret)
		goto err_rclk_enable_failed;

	ver = readl_relaxed(ctrl->base) >> 16;
	if (ver == U16_MAX || resource_size(slim_mem) <
	    CFG_PORT(COMP_TRUST_CFG, ver) + sizeof(u32)) {
		ret = dev_err_probe(ctrl->dev, -ENODEV,
				    "SLIMbus version %#x exceeds the controller resource\n", ver);
		goto err;
	}
	ctrl->legacy_address_assign = !ver;
	dev_dbg(ctrl->dev, "identified SLIMbus version %#x\n", ver);

	/* Register with framework before enabling frame, clock */
	ret = slim_register_controller(&ctrl->ctrl);
	if (ret) {
		dev_err(ctrl->dev, "error adding controller\n");
		goto err;
	}

	qcom_slim_apq8064_bam(pdev, ctrl, ver);

	/* Component register initialization */
	writel(1, ctrl->base + CFG_PORT(COMP_CFG, ver));
	writel((EE_MGR_RSC_GRP | EE_NGD_2 | EE_NGD_1),
				ctrl->base + CFG_PORT(COMP_TRUST_CFG, ver));

	/* Drop inherited TX events before enabling manager interrupts. */
	writel(MGR_INT_TX_DONE, ctrl->base + MGR_INT_CLR);
	writel(MGR_INT_TX_DONE | MGR_INT_RX_MSG_RCVD, ctrl->base + MGR_INT_EN);
	writel(1, ctrl->base + MGR_CFG);
	/* Framer register initialization */
	writel((1 << INTR_WAKE) | (0xA << REF_CLK_GEAR) |
		(0xA << CLK_GEAR) | (1 << ROOT_FREQ) | (1 << FRM_ACTIVE) | 1,
		ctrl->base + FRM_CFG);
	writel(MGR_CFG_ENABLE, ctrl->base + MGR_CFG);
	writel(1, ctrl->base + INTF_CFG);
	if (ctrl->audio_satellite && !ver) {
		/* APQ8064 legacy PGD and the six ports assigned to APPS EE1. */
		writel(1, ctrl->base + QCOM_PGD_CFG_V1);
		writel(GENMASK(22, 17), ctrl->base + QCOM_PGD_OWN_EE1_V1);
	}
	writel(1, ctrl->base + CFG_PORT(COMP_CFG, ver));

	pm_runtime_use_autosuspend(&pdev->dev);
	pm_runtime_set_autosuspend_delay(&pdev->dev, QCOM_SLIM_AUTOSUSPEND);
	pm_runtime_set_active(&pdev->dev);
	pm_runtime_mark_last_busy(&pdev->dev);
	pm_runtime_enable(&pdev->dev);

	/* The ISR needs active clocks and the controller queues. */
	enable_irq(ctrl->irq);
	/* The ADSP reports presence asynchronously when its firmware boots. */
	if (ctrl->audio_satellite)
		pm_runtime_forbid(&pdev->dev);

	dev_dbg(ctrl->dev, "QCOM SB controller is up:ver:0x%x!\n", ver);
	return 0;

err:
	clk_disable_unprepare(ctrl->rclk);
err_rclk_enable_failed:
	clk_disable_unprepare(ctrl->hclk);
err_hclk_enable_failed:
err_request_irq_failed:
	destroy_workqueue(ctrl->rxwq);
	return ret;
}

static void qcom_slim_remove(struct platform_device *pdev)
{
	struct qcom_slim_ctrl *ctrl = platform_get_drvdata(pdev);

	if (ctrl->audio_satellite)
		pm_runtime_allow(&pdev->dev);
	pm_runtime_disable(&pdev->dev);
	slim_unregister_controller(&ctrl->ctrl);
	clk_disable_unprepare(ctrl->rclk);
	clk_disable_unprepare(ctrl->hclk);
	destroy_workqueue(ctrl->rxwq);
}

/*
 * If PM_RUNTIME is not defined, these 2 functions become helper
 * functions to be called from system suspend/resume.
 */
#ifdef CONFIG_PM
static int qcom_slim_runtime_suspend(struct device *device)
{
	struct qcom_slim_ctrl *ctrl = dev_get_drvdata(device);
	int ret;

	dev_dbg(device, "pm_runtime: suspending...\n");
	ret = slim_ctrl_clk_pause(&ctrl->ctrl, false, SLIM_CLK_UNSPECIFIED);
	if (ret) {
		dev_err(device, "clk pause not entered:%d", ret);
	} else {
		disable_irq(ctrl->irq);
		clk_disable_unprepare(ctrl->hclk);
		clk_disable_unprepare(ctrl->rclk);
	}
	return ret;
}

static int qcom_slim_runtime_resume(struct device *device)
{
	struct qcom_slim_ctrl *ctrl = dev_get_drvdata(device);
	int ret = 0;

	dev_dbg(device, "pm_runtime: resuming...\n");
	ret = slim_ctrl_clk_pause(&ctrl->ctrl, true, 0);
	if (ret)
		dev_err(device, "clk pause not exited:%d", ret);
	return ret;
}
#endif

#ifdef CONFIG_PM_SLEEP
static int qcom_slim_suspend(struct device *dev)
{
	int ret = 0;

	if (!pm_runtime_enabled(dev) ||
		(!pm_runtime_suspended(dev))) {
		dev_dbg(dev, "system suspend");
		ret = qcom_slim_runtime_suspend(dev);
	}

	return ret;
}

static int qcom_slim_resume(struct device *dev)
{
	if (!pm_runtime_enabled(dev) || !pm_runtime_suspended(dev)) {
		int ret;

		dev_dbg(dev, "system resume");
		ret = qcom_slim_runtime_resume(dev);
		if (!ret) {
			pm_runtime_mark_last_busy(dev);
			pm_request_autosuspend(dev);
		}
		return ret;

	}
	return 0;
}
#endif /* CONFIG_PM_SLEEP */

static const struct dev_pm_ops qcom_slim_dev_pm_ops = {
	SET_SYSTEM_SLEEP_PM_OPS(qcom_slim_suspend, qcom_slim_resume)
	SET_RUNTIME_PM_OPS(
			   qcom_slim_runtime_suspend,
			   qcom_slim_runtime_resume,
			   NULL
	)
};

static const struct of_device_id qcom_slim_dt_match[] = {
	{ .compatible = "qcom,slim", },
	{ .compatible = "qcom,apq8064-slim", },
	{}
};

static struct platform_driver qcom_slim_driver = {
	.probe = qcom_slim_probe,
	.remove_new = qcom_slim_remove,
	.driver	= {
		.name = "qcom_slim_ctrl",
		.of_match_table = qcom_slim_dt_match,
		.pm = &qcom_slim_dev_pm_ops,
	},
};
module_platform_driver(qcom_slim_driver);

MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("Qualcomm SLIMbus Controller");
