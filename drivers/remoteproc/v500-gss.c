// SPDX-License-Identifier: GPL-2.0-only
#include <linux/clk.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/irq.h>
#include <linux/mfd/qcom_rpm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/qcom_scm.h>
#include <linux/remoteproc.h>
#include <linux/soc/qcom/mdt_loader.h>
#include <linux/soc/qcom/smem_state.h>
#include <linux/workqueue.h>
#include <dt-bindings/mfd/qcom-rpm.h>

#include "qcom_common.h"

#define GSS_FIRMWARE "gss.mdt"
#define GSS_PAS_ID 8
#define GSS_NAV_AXI_PORT BIT(5)
#define GSS_PROXY_VOTE_MS 10000
#define SMSM_INIT BIT(0)
#define SMSM_SMDINIT BIT(3)
#define SMSM_RPCINIT BIT(5)
#define SMSM_RUN BIT(8)
#define GSS_SMSM_READY (SMSM_INIT | SMSM_SMDINIT | SMSM_RPCINIT | SMSM_RUN)

struct apq8064_gss {
	struct clk *xo;
	struct qcom_rpm *rpm;
	struct qcom_scm_pas_metadata metadata;
	struct qcom_rproc_subdev smd;
	struct delayed_work proxy_unvote;
	struct qcom_smem_state *apps_state;
	struct mutex smsm_lock;
	void __iomem *memory;
	phys_addr_t memory_base;
	size_t memory_size;
	int watchdog;
	int smsm_init;
	int smsm_smdinit;
	bool smsm_active;
	bool retain_cxo_vote;
	bool cxo_vote_retained;
};

static int gss_sync_smsm(struct apq8064_gss *gss)
{
	bool remote_init, remote_smdinit;
	u32 ready = 0;
	int ret;

	if (gss->smsm_active) {
		ret = irq_get_irqchip_state(gss->smsm_init, IRQCHIP_STATE_LINE_LEVEL, &remote_init);
		if (ret)
			return ret;
		ret = irq_get_irqchip_state(gss->smsm_smdinit, IRQCHIP_STATE_LINE_LEVEL, &remote_smdinit);
		if (ret)
			return ret;

		/* Mirror the APPS readiness handshake on the legacy modem edge. */
		ready = SMSM_RPCINIT;
		if (remote_init)
			ready |= SMSM_INIT;
		if (remote_init && remote_smdinit)
			ready |= SMSM_SMDINIT | SMSM_RUN;
	}

	return qcom_smem_state_update_bits(gss->apps_state, GSS_SMSM_READY, ready);
}

static int gss_set_smsm_active(struct apq8064_gss *gss, bool active)
{
	int ret;

	mutex_lock(&gss->smsm_lock);
	gss->smsm_active = active;
	ret = gss_sync_smsm(gss);
	if (ret)
		gss->smsm_active = false;
	mutex_unlock(&gss->smsm_lock);
	return ret;
}

static irqreturn_t gss_smsm_irq(int irq, void *data)
{
	struct apq8064_gss *gss = data;

	mutex_lock(&gss->smsm_lock);
	if (gss->smsm_active)
		gss_sync_smsm(gss);
	mutex_unlock(&gss->smsm_lock);
	return IRQ_HANDLED;
}

static void gss_unvote_proxy(struct work_struct *work)
{
	struct apq8064_gss *gss = container_of(to_delayed_work(work),
					      struct apq8064_gss, proxy_unvote);

	clk_disable_unprepare(gss->xo);
}

static void gss_cancel_proxy_vote(void *data)
{
	struct apq8064_gss *gss = data;

	if (cancel_delayed_work_sync(&gss->proxy_unvote) || gss->cxo_vote_retained) {
		gss->cxo_vote_retained = false;
		clk_disable_unprepare(gss->xo);
	}
}

static int gss_set_port_halt(struct apq8064_gss *gss, bool halt)
{
	u32 request[] = { halt ? GSS_NAV_AXI_PORT : 0, GSS_NAV_AXI_PORT };

	return qcom_rpm_write(gss->rpm, QCOM_RPM_ACTIVE_STATE,
			      QCOM_RPM_SYS_FABRIC_HALT, request, ARRAY_SIZE(request));
}

static int gss_load(struct rproc *rproc, const struct firmware *fw)
{
	struct apq8064_gss *gss = rproc->priv;
	struct device *dev = rproc->dev.parent;
	phys_addr_t relocation;
	int ret;

	ret = qcom_mdt_pas_init(dev, fw, rproc->firmware, GSS_PAS_ID,
				gss->memory_base, &gss->metadata);
	if (ret) {
		qcom_scm_pas_metadata_release(&gss->metadata);
		return ret;
	}

	ret = qcom_mdt_load_no_init(dev, fw, rproc->firmware, GSS_PAS_ID,
				     gss->memory, gss->memory_base, gss->memory_size,
				     &relocation);
	if (ret)
		qcom_scm_pas_metadata_release(&gss->metadata);
	return ret;
}

static int gss_start(struct rproc *rproc)
{
	struct apq8064_gss *gss = rproc->priv;
	struct device *dev = rproc->dev.parent;
	int ret;

	ret = clk_prepare_enable(gss->xo);
	if (ret) {
		dev_err(dev, "GSS CXO vote failed: %d\n", ret);
		goto release_metadata;
	}

	ret = gss_set_smsm_active(gss, true);
	if (ret) {
		dev_err(dev, "GSS SMSM setup failed: %d\n", ret);
		goto disable_xo;
	}

	ret = gss_set_port_halt(gss, false);
	if (ret) {
		dev_err(dev, "GSS NAV AXI port unhalt failed: %d\n", ret);
		goto clear_smsm;
	}

	wmb();
	ret = qcom_scm_pas_auth_and_reset(GSS_PAS_ID);
	if (!ret) {
		enable_irq(gss->watchdog);
		/* The RFS-backed profile needs the vote beyond the boot proxy window. */
		if (gss->retain_cxo_vote)
			gss->cxo_vote_retained = true;
		else
			schedule_delayed_work(&gss->proxy_unvote, msecs_to_jiffies(GSS_PROXY_VOTE_MS));
		goto release_metadata;
	}

	dev_err(dev, "GSS PAS authentication failed: %d\n", ret);
	if (gss_set_port_halt(gss, true))
		dev_err(dev, "GSS NAV AXI port could not be halted\n");

clear_smsm:
	gss_set_smsm_active(gss, false);
disable_xo:
	clk_disable_unprepare(gss->xo);
release_metadata:
	qcom_scm_pas_metadata_release(&gss->metadata);
	return ret;
}

static int gss_stop(struct rproc *rproc)
{
	struct apq8064_gss *gss = rproc->priv;
	struct device *dev = rproc->dev.parent;
	int ret;

	ret = clk_prepare_enable(gss->xo);
	if (ret)
		return ret;

	if (!gss->retain_cxo_vote)
		gss_cancel_proxy_vote(gss);
	disable_irq(gss->watchdog);
	ret = gss_set_port_halt(gss, true);
	if (ret)
		goto restore_irq;

	ret = qcom_scm_pas_shutdown(GSS_PAS_ID);
	if (!ret) {
		if (gss->retain_cxo_vote)
			gss_cancel_proxy_vote(gss);
		gss_set_smsm_active(gss, false);
		goto disable_xo;
	}

	if (gss_set_port_halt(gss, false))
		dev_err(dev, "GSS NAV AXI port could not be unhalted\n");
restore_irq:
	enable_irq(gss->watchdog);
disable_xo:
	clk_disable_unprepare(gss->xo);
	return ret;
}

static const struct rproc_ops gss_ops = {
	.load = gss_load,
	.start = gss_start,
	.stop = gss_stop,
};

static irqreturn_t gss_watchdog(int irq, void *data)
{
	rproc_report_crash(data, RPROC_WATCHDOG);
	return IRQ_HANDLED;
}

static void gss_remove_smd(void *data)
{
	struct rproc *rproc = data;
	struct apq8064_gss *gss = rproc->priv;

	qcom_remove_smd_subdev(rproc, &gss->smd);
}

static int gss_find_rpm(struct device *dev, struct apq8064_gss *gss)
{
	struct platform_device *supplier;
	struct device_node *node;
	struct device_link *link;

	node = of_parse_phandle(dev->of_node, "qcom,rpm", 0);
	if (!node)
		return -EINVAL;

	supplier = of_find_device_by_node(node);
	of_node_put(node);
	if (!supplier)
		return -EPROBE_DEFER;

	gss->rpm = platform_get_drvdata(supplier);
	link = gss->rpm ? device_link_add(dev, &supplier->dev, DL_FLAG_AUTOREMOVE_CONSUMER) : NULL;
	put_device(&supplier->dev);
	return link ? 0 : -EPROBE_DEFER;
}

static int gss_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *memory;
	struct apq8064_gss *gss;
	struct resource resource;
	struct rproc *rproc;
	unsigned int ready_bit;
	int ret;

	if (!qcom_scm_is_available())
		return -EPROBE_DEFER;

	if (!qcom_scm_pas_supported(GSS_PAS_ID))
		return dev_err_probe(dev, -ENXIO, "PAS unavailable for GSS\n");

	rproc = devm_rproc_alloc(dev, "apq8064-gss", &gss_ops, GSS_FIRMWARE, sizeof(*gss));
	if (!rproc)
		return -ENOMEM;
	gss = rproc->priv;
	rproc->auto_boot = false;
	gss->retain_cxo_vote = of_property_read_bool(dev->of_node, "lge,retain-cxo-vote");

	gss->xo = devm_clk_get(dev, "xo");
	if (IS_ERR(gss->xo))
		return dev_err_probe(dev, PTR_ERR(gss->xo), "GSS CXO unavailable\n");
	INIT_DELAYED_WORK(&gss->proxy_unvote, gss_unvote_proxy);
	ret = devm_add_action_or_reset(dev, gss_cancel_proxy_vote, gss);
	if (ret)
		return ret;

	ret = gss_find_rpm(dev, gss);
	if (ret)
		return dev_err_probe(dev, ret, "GSS RPM unavailable\n");

	memory = of_parse_phandle(dev->of_node, "memory-region", 0);
	if (!memory)
		return -EINVAL;

	ret = of_address_to_resource(memory, 0, &resource);
	of_node_put(memory);
	if (ret)
		return ret;

	gss->memory_base = resource.start;
	gss->memory_size = resource_size(&resource);
	gss->memory = devm_ioremap_wc(dev, gss->memory_base, gss->memory_size);
	if (!gss->memory)
		return -ENOMEM;

	gss->watchdog = platform_get_irq_byname(pdev, "watchdog");
	if (gss->watchdog < 0)
		return gss->watchdog;

	ret = devm_request_irq(dev, gss->watchdog, gss_watchdog, IRQF_NO_AUTOEN, dev_name(dev), rproc);
	if (ret)
		return ret;

	mutex_init(&gss->smsm_lock);
	gss->apps_state = devm_qcom_smem_state_get(dev, "rpc-ready", &ready_bit);
	if (IS_ERR(gss->apps_state))
		return dev_err_probe(dev, PTR_ERR(gss->apps_state), "GSS APPS SMSM not available\n");
	if (ready_bit != __ffs(SMSM_RPCINIT))
		return -EINVAL;
	gss->smsm_init = platform_get_irq_byname(pdev, "smsm-init");
	if (gss->smsm_init < 0)
		return gss->smsm_init;
	gss->smsm_smdinit = platform_get_irq_byname(pdev, "smsm-smdinit");
	if (gss->smsm_smdinit < 0)
		return gss->smsm_smdinit;
	ret = devm_request_threaded_irq(dev, gss->smsm_init, NULL, gss_smsm_irq,
				       IRQF_ONESHOT, "gss-smsm-init", gss);
	if (ret)
		return ret;
	ret = devm_request_threaded_irq(dev, gss->smsm_smdinit, NULL, gss_smsm_irq,
				       IRQF_ONESHOT, "gss-smsm-smdinit", gss);
	if (ret)
		return ret;

	qcom_add_smd_subdev(rproc, &gss->smd);
	ret = devm_add_action_or_reset(dev, gss_remove_smd, rproc);
	if (ret)
		return ret;
	return devm_rproc_add(dev, rproc);
}

static const struct of_device_id gss_of_match[] = {
	{ .compatible = "qcom,apq8064-gss-pil" },
	{}
};
MODULE_DEVICE_TABLE(of, gss_of_match);

static struct platform_driver gss_driver = {
	.probe = gss_probe,
	.driver = {
		.name = "apq8064-gss",
		.of_match_table = gss_of_match,
	},
};
module_platform_driver(gss_driver);
MODULE_DESCRIPTION("Qualcomm APQ8064 GNSS subsystem");
MODULE_LICENSE("GPL");
