// SPDX-License-Identifier: GPL-2.0-only
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/elf.h>
#include <linux/firmware.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/mfd/qcom_rpm.h>
#include <linux/module.h>
#include <linux/of_address.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/qcom_scm.h>
#include <linux/regulator/consumer.h>
#include <linux/remoteproc.h>
#include <linux/slab.h>
#include <linux/soc/qcom/mdt_loader.h>
#include <dt-bindings/mfd/qcom-rpm.h>

#include "qcom_common.h"

#define LPASS_FIRMWARE "q6.mdt"
#define LPASS_PAS_ID 1
#define LPASS_AXI_PORT BIT(4)
#define LPASS_DDR_BASE 0x8da00000
#define LPASS_DDR_SIZE 0x008c0000
#define LPASS_TCM_BASE 0x28400000
#define LPASS_TCM_SIZE 0x20000
#define LPASS_TCM_SEGMENT 2
#define LPASS_IMAGE_SEGMENTS 7
#define LPASS_CORE_START_UV 743750
#define LPASS_CORE_RUN_UV 1050000

struct apq8064_lpass {
	struct clk *xo;
	struct regulator *core;
	struct qcom_rpm *rpm;
	struct qcom_scm_pas_metadata metadata;
	struct qcom_rproc_subdev smd;
	void __iomem *ddr;
	void __iomem *tcm;
	int watchdog;
};

static int lpass_halt(struct apq8064_lpass *lpass, bool halt)
{
	u32 request[] = { halt ? LPASS_AXI_PORT : 0, LPASS_AXI_PORT };

	return qcom_rpm_write(lpass->rpm, QCOM_RPM_ACTIVE_STATE,
			      QCOM_RPM_SYS_FABRIC_HALT, request, ARRAY_SIZE(request));
}

static int lpass_check_image(const struct firmware *fw)
{
	const struct elf32_hdr *elf = (const void *)fw->data;
	const struct elf32_phdr *ph = (const void *)(elf + 1);
	size_t header_size = sizeof(*elf) + LPASS_IMAGE_SEGMENTS * sizeof(*ph);
	u32 end = LPASS_DDR_BASE;
	unsigned int i;

	if (fw->size < header_size || memcmp(elf->e_ident, ELFMAG, SELFMAG) ||
	    elf->e_ident[EI_CLASS] != ELFCLASS32 || elf->e_ident[EI_DATA] != ELFDATA2LSB ||
	    elf->e_machine != EM_HEXAGON || elf->e_type != ET_EXEC ||
	    elf->e_entry != LPASS_DDR_BASE || elf->e_phoff != sizeof(*elf) ||
	    elf->e_phentsize != sizeof(*ph) || elf->e_phnum != LPASS_IMAGE_SEGMENTS)
		return -EINVAL;

	if (ph[0].p_type != PT_NULL || ph[0].p_filesz != header_size ||
	    ph[1].p_type != PT_LOAD ||
	    (ph[1].p_flags & QCOM_MDT_TYPE_MASK) != QCOM_MDT_TYPE_HASH ||
	    !ph[1].p_filesz || ph[1].p_filesz != fw->size - header_size)
		return -EINVAL;

	if (ph[2].p_type != PT_LOAD || ph[2].p_paddr != LPASS_TCM_BASE ||
	    ph[2].p_filesz || ph[2].p_memsz != LPASS_TCM_SIZE ||
	    (ph[2].p_flags & (QCOM_MDT_TYPE_MASK | QCOM_MDT_RELOCATABLE)))
		return -EINVAL;

	for (i = LPASS_TCM_SEGMENT + 1; i < LPASS_IMAGE_SEGMENTS; ++i) {
		if (ph[i].p_type != PT_LOAD ||
		    (ph[i].p_flags & (QCOM_MDT_TYPE_MASK | QCOM_MDT_RELOCATABLE)) ||
		    !ph[i].p_filesz || ph[i].p_filesz > ph[i].p_memsz ||
		    ph[i].p_paddr < end || ph[i].p_paddr >= LPASS_DDR_BASE + LPASS_DDR_SIZE ||
		    ph[i].p_memsz > LPASS_DDR_BASE + LPASS_DDR_SIZE - ph[i].p_paddr)
			return -EINVAL;
		end = ph[i].p_paddr + ph[i].p_memsz;
	}
	return 0;
}

static int lpass_load(struct rproc *rproc, const struct firmware *fw)
{
	struct apq8064_lpass *lpass = rproc->priv;
	struct device *dev = rproc->dev.parent;
	struct firmware ddr_fw = *fw;
	struct elf32_hdr *copy;
	struct elf32_phdr *ph;
	int ret;

	ret = lpass_check_image(fw);
	if (ret) {
		dev_err(dev, "LPASS firmware segment layout is invalid: %d\n", ret);
		return ret;
	}

	/* Keep the complete signed MDT for PAS. The regular loader maps one
	 * physical window, so mask out the separate TCM BSS for the DDR copy.
	 */
	copy = kmemdup(fw->data, fw->size, GFP_KERNEL);
	if (!copy)
		return -ENOMEM;
	ph = (void *)(copy + 1);
	ph[LPASS_TCM_SEGMENT].p_memsz = 0;
	ddr_fw.data = (void *)copy;

	ret = clk_prepare_enable(lpass->xo);
	if (ret)
		goto free_ddr_header;

	ret = qcom_mdt_pas_init(dev, fw, rproc->firmware, LPASS_PAS_ID,
				LPASS_DDR_BASE, &lpass->metadata);
	if (ret)
		goto disable_xo;

	memset_io(lpass->tcm, 0, LPASS_TCM_SIZE);
	ret = qcom_mdt_load_no_init(dev, &ddr_fw, rproc->firmware, LPASS_PAS_ID,
				     lpass->ddr, LPASS_DDR_BASE, LPASS_DDR_SIZE, NULL);
	if (ret)
		qcom_scm_pas_metadata_release(&lpass->metadata);
disable_xo:
	clk_disable_unprepare(lpass->xo);
free_ddr_header:
	kfree(copy);
	return ret;
}

static int lpass_start(struct rproc *rproc)
{
	struct apq8064_lpass *lpass = rproc->priv;
	struct device *dev = rproc->dev.parent;
	int ret;

	ret = clk_prepare_enable(lpass->xo);
	if (ret)
		goto release_metadata;

	ret = regulator_set_voltage(lpass->core, LPASS_CORE_START_UV, LPASS_CORE_START_UV);
	if (ret) {
		dev_err(dev, "LPASS core could not select initial voltage: %d\n", ret);
		goto disable_xo;
	}
	ret = regulator_enable(lpass->core);
	if (ret) {
		dev_err(dev, "LPASS core could not enable initial voltage: %d\n", ret);
		goto disable_xo;
	}
	udelay(100);
	ret = regulator_set_voltage(lpass->core, LPASS_CORE_RUN_UV, LPASS_CORE_RUN_UV);
	if (ret) {
		dev_err(dev, "LPASS core could not select operating voltage: %d\n", ret);
		goto disable_core;
	}

	ret = lpass_halt(lpass, false);
	if (ret) {
		dev_err(dev, "LPASS AXI port unhalt failed: %d\n", ret);
		goto disable_core;
	}

	wmb();
	ret = qcom_scm_pas_auth_and_reset(LPASS_PAS_ID);
	if (!ret) {
		enable_irq(lpass->watchdog);
		dev_info(dev, "LPASS PAS authentication and reset completed\n");
		goto release_metadata;
	}

	dev_err(dev, "LPASS PAS authentication or reset failed: %d\n", ret);
	if (lpass_halt(lpass, true))
		dev_err(dev, "could not halt LPASS AXI port after PAS failure\n");
disable_core:
	regulator_disable(lpass->core);
disable_xo:
	clk_disable_unprepare(lpass->xo);
release_metadata:
	qcom_scm_pas_metadata_release(&lpass->metadata);
	return ret;
}

static int lpass_stop(struct rproc *rproc)
{
	struct apq8064_lpass *lpass = rproc->priv;
	struct device *dev = rproc->dev.parent;
	int ret;

	disable_irq(lpass->watchdog);
	ret = lpass_halt(lpass, true);
	if (ret)
		goto update_irq;
	ret = qcom_scm_pas_shutdown(LPASS_PAS_ID);
	if (ret) {
		if (lpass_halt(lpass, false))
			dev_err(dev, "could not restore LPASS AXI port\n");
		goto update_irq;
	}
	ret = regulator_disable(lpass->core);
	if (ret)
		dev_warn(dev, "LPASS core regulator disable failed: %d\n", ret);
	clk_disable_unprepare(lpass->xo);
	return 0;

update_irq:
	enable_irq(lpass->watchdog);
	return ret;
}

static const struct rproc_ops lpass_ops = {
	.load = lpass_load,
	.start = lpass_start,
	.stop = lpass_stop,
};

static irqreturn_t lpass_watchdog(int irq, void *data)
{
	rproc_report_crash(data, RPROC_WATCHDOG);
	return IRQ_HANDLED;
}

static void lpass_remove_smd(void *data)
{
	struct rproc *rproc = data;
	struct apq8064_lpass *lpass = rproc->priv;

	qcom_remove_smd_subdev(rproc, &lpass->smd);
}

static int lpass_find_rpm(struct device *dev, struct apq8064_lpass *lpass)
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

	lpass->rpm = platform_get_drvdata(supplier);
	link = lpass->rpm ? device_link_add(dev, &supplier->dev, DL_FLAG_AUTOREMOVE_CONSUMER) : NULL;
	put_device(&supplier->dev);
	return link ? 0 : -EPROBE_DEFER;
}

static void lpass_remove_dsp_link(void *data)
{
	struct device *dev = data;

	sysfs_remove_link(&dev->kobj, "dsp");
}

static int lpass_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *memory;
	struct apq8064_lpass *lpass;
	struct resource ddr, *tcm;
	struct rproc *rproc;
	int ret;

	if (!qcom_scm_is_available())
		return -EPROBE_DEFER;
	if (!qcom_scm_pas_supported(LPASS_PAS_ID))
		return dev_err_probe(dev, -ENXIO, "LPASS PAS unavailable\n");

	rproc = devm_rproc_alloc(dev, "apq8064-lpass", &lpass_ops, LPASS_FIRMWARE, sizeof(*lpass));
	if (!rproc)
		return -ENOMEM;
	lpass = rproc->priv;
	rproc->auto_boot = of_property_read_bool(dev->of_node, "qcom,auto-start");
	rproc->recovery_disabled = true;

	lpass->xo = devm_clk_get(dev, "xo");
	if (IS_ERR(lpass->xo))
		return dev_err_probe(dev, PTR_ERR(lpass->xo), "LPASS CXO unavailable\n");
	lpass->core = devm_regulator_get(dev, "core");
	if (IS_ERR(lpass->core))
		return dev_err_probe(dev, PTR_ERR(lpass->core), "LPASS core supply unavailable\n");

	ret = lpass_find_rpm(dev, lpass);
	if (ret)
		return dev_err_probe(dev, ret, "LPASS RPM unavailable\n");

	memory = of_parse_phandle(dev->of_node, "memory-region", 0);
	if (!memory)
		return -EINVAL;
	ret = of_address_to_resource(memory, 0, &ddr);
	of_node_put(memory);
	if (ret)
		return ret;
	if (ddr.start != LPASS_DDR_BASE || resource_size(&ddr) != LPASS_DDR_SIZE)
		return -EINVAL;
	lpass->ddr = devm_ioremap_wc(dev, ddr.start, resource_size(&ddr));
	if (!lpass->ddr)
		return -ENOMEM;

	tcm = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!tcm || tcm->start != LPASS_TCM_BASE || resource_size(tcm) != LPASS_TCM_SIZE)
		return -EINVAL;
	lpass->tcm = devm_ioremap_resource(dev, tcm);
	if (IS_ERR(lpass->tcm))
		return PTR_ERR(lpass->tcm);

	lpass->watchdog = platform_get_irq(pdev, 0);
	if (lpass->watchdog < 0)
		return lpass->watchdog;
	ret = devm_request_irq(dev, lpass->watchdog, lpass_watchdog, IRQF_NO_AUTOEN,
			       dev_name(dev), rproc);
	if (ret)
		return ret;

	qcom_add_smd_subdev(rproc, &lpass->smd);
	ret = devm_add_action_or_reset(dev, lpass_remove_smd, rproc);
	if (ret)
		return ret;
	ret = devm_rproc_add(dev, rproc);
	if (ret)
		return ret;
	/* Android starts the audio DSP after entering normal boot. Its Linux
	 * remoteproc number also depends on the radio and sensor probe order.
	 */
	ret = sysfs_create_link(&dev->kobj, &rproc->dev.kobj, "dsp");
	if (ret)
		return ret;
	return devm_add_action_or_reset(dev, lpass_remove_dsp_link, dev);
}

static const struct of_device_id lpass_of_match[] = {
	{ .compatible = "qcom,apq8064-lpass-pil" },
	{}
};
MODULE_DEVICE_TABLE(of, lpass_of_match);

static struct platform_driver lpass_driver = {
	.probe = lpass_probe,
	.driver = {
		.name = "apq8064-lpass",
		.of_match_table = lpass_of_match,
	},
};
module_platform_driver(lpass_driver);
MODULE_DESCRIPTION("Qualcomm APQ8064 QDSP6v4 LPASS subsystem");
MODULE_LICENSE("GPL");
