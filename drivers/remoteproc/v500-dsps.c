// SPDX-License-Identifier: GPL-2.0-only
#include <linux/delay.h>
#include <linux/elf.h>
#include <linux/firmware.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>
#include <linux/qcom_scm.h>
#include <linux/remoteproc.h>
#include <linux/soc/qcom/mdt_loader.h>

#include "qcom_common.h"

#define APQ8064_DSPS_PAS_ID 2
#define DSPS_FIRMWARE "dsps.mdt"

/* LG's split image uses fixed physical addresses in four different windows. */
static const struct dsps_segment {
	const char *resource;
	const char *firmware;
	phys_addr_t base;
	size_t size;
} dsps_segments[] = {
	{ "tcm-code", "dsps.b02", 0x12000000, 0x28000 },
	{ "ddr",      "dsps.b03", 0x8fe00000, 0x100000 },
	{ "tcm-data", "dsps.b04", 0x12040000, 0x4000 },
	{ "pipe",     "dsps.b05", 0x12800000, 0x4000 },
};

struct apq8064_dsps {
	struct qcom_rproc_subdev smd;
	struct qcom_scm_pas_metadata pas;
	void __iomem *window[ARRAY_SIZE(dsps_segments)];
	void __iomem *slow_clock;
	int watchdog;
};

/* The DSPS timestamp and APQ8064 MPM SCLK share the 32,768 Hz counter. */
static ssize_t clock_sync_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct rproc *rproc = dev_get_drvdata(dev);
	struct apq8064_dsps *dsps = rproc->priv;
	u64 before, after;
	u32 first, second;
	unsigned int attempt;

	for (attempt = 0; attempt < 10; attempt++) {
		before = ktime_get_boottime_ns();
		first = readl_relaxed(dsps->slow_clock);
		udelay(1);
		second = readl_relaxed(dsps->slow_clock);
		after = ktime_get_boottime_ns();
		if (first == second && after - before < 30000)
			return sysfs_emit(buf, "%u %llu\n", first, before + (after - before) / 2);
	}
	return -EAGAIN;
}
static DEVICE_ATTR_RO(clock_sync);

static struct attribute *dsps_attrs[] = {
	&dev_attr_clock_sync.attr,
	NULL,
};
ATTRIBUTE_GROUPS(dsps);

static int dsps_check_image(struct rproc *rproc, const struct firmware *fw)
{
	const struct elf32_hdr *elf = (const void *)fw->data;
	const struct elf32_phdr *ph = (const void *)(elf + 1);
	size_t header_size = sizeof(*elf) + (2 + ARRAY_SIZE(dsps_segments)) * sizeof(*ph);
	unsigned int i;

	if (fw->size < header_size || memcmp(elf->e_ident, ELFMAG, SELFMAG) ||
	    elf->e_ident[EI_CLASS] != ELFCLASS32 || elf->e_ident[EI_DATA] != ELFDATA2LSB ||
	    elf->e_machine != EM_ARM || elf->e_type != ET_EXEC || elf->e_entry ||
	    elf->e_phoff != sizeof(*elf) || elf->e_phentsize != sizeof(*ph) ||
	    elf->e_phnum != 2 + ARRAY_SIZE(dsps_segments))
		return -EINVAL;

	/* MDT contains exactly the signed ELF header followed by its hash segment. */
	if (ph[0].p_type != PT_NULL || ph[0].p_filesz != header_size ||
	    ph[1].p_type != PT_LOAD ||
	    (ph[1].p_flags & QCOM_MDT_TYPE_MASK) != QCOM_MDT_TYPE_HASH ||
	    !ph[1].p_filesz || ph[1].p_filesz != fw->size - header_size)
		return -EINVAL;

	ph += 2;
	for (i = 0; i < ARRAY_SIZE(dsps_segments); i++) {
		const struct dsps_segment *segment = &dsps_segments[i];

		if (ph[i].p_type != PT_LOAD || ph[i].p_paddr != segment->base ||
		    (ph[i].p_flags & (QCOM_MDT_TYPE_MASK | QCOM_MDT_RELOCATABLE)) ||
		    !ph[i].p_filesz || ph[i].p_filesz > ph[i].p_memsz ||
		    ph[i].p_memsz > segment->size)
			return -EINVAL;
	}
	return 0;
}

static int dsps_load(struct rproc *rproc, const struct firmware *mdt)
{
	const struct elf32_phdr *ph = (const void *)(mdt->data + sizeof(struct elf32_hdr));
	struct apq8064_dsps *dsps = rproc->priv;
	struct device *dev = rproc->dev.parent;
	const struct firmware *files[ARRAY_SIZE(dsps_segments)] = {};
	size_t metadata_size;
	void *metadata;
	unsigned int i;
	int ret;

	ph += 2;
	for (i = 0; i < ARRAY_SIZE(dsps_segments); i++) {
		ret = request_firmware(&files[i], dsps_segments[i].firmware, dev);
		if (ret)
			goto release;
		if (files[i]->size != ph[i].p_filesz) {
			ret = -EINVAL;
			goto release;
		}
	}

	metadata = qcom_mdt_read_metadata(mdt, &metadata_size, DSPS_FIRMWARE, dev);
	if (IS_ERR(metadata)) {
		ret = PTR_ERR(metadata);
		goto release;
	}
	ret = qcom_scm_pas_init_image(APQ8064_DSPS_PAS_ID, metadata, metadata_size, &dsps->pas);
	kfree(metadata);
	if (ret) {
		dev_err(dev, "DSPS PAS init failed: %d\n", ret);
		goto release;
	}

	for (i = 0; i < ARRAY_SIZE(dsps_segments); i++) {
		memcpy_toio(dsps->window[i], files[i]->data, ph[i].p_filesz);
		memset_io(dsps->window[i] + ph[i].p_filesz, 0, ph[i].p_memsz - ph[i].p_filesz);
	}
	wmb();
release:
	for (i = 0; i < ARRAY_SIZE(files); i++)
		release_firmware(files[i]);
	return ret;
}

static int dsps_start(struct rproc *rproc)
{
	struct apq8064_dsps *dsps = rproc->priv;
	int ret;

	ret = qcom_scm_pas_auth_and_reset(APQ8064_DSPS_PAS_ID);
	qcom_scm_pas_metadata_release(&dsps->pas);
	if (ret) {
		dev_err(&rproc->dev, "DSPS PAS authentication failed: %d\n", ret);
		qcom_scm_pas_shutdown(APQ8064_DSPS_PAS_ID);
		return ret;
	}
	enable_irq(dsps->watchdog);
	return 0;
}

static int dsps_stop(struct rproc *rproc)
{
	struct apq8064_dsps *dsps = rproc->priv;
	int ret;

	disable_irq(dsps->watchdog);
	ret = qcom_scm_pas_shutdown(APQ8064_DSPS_PAS_ID);
	if (ret)
		enable_irq(dsps->watchdog);
	return ret;
}

static const struct rproc_ops dsps_ops = {
	.sanity_check = dsps_check_image,
	.load = dsps_load,
	.start = dsps_start,
	.stop = dsps_stop,
};

static irqreturn_t dsps_watchdog(int irq, void *data)
{
	rproc_report_crash(data, RPROC_WATCHDOG);
	return IRQ_HANDLED;
}

static int dsps_map_windows(struct platform_device *pdev, struct apq8064_dsps *dsps)
{
	struct device *dev = &pdev->dev;
	struct device_node *memory;
	struct resource ddr;
	unsigned int i;
	int ret;

	memory = of_parse_phandle(dev->of_node, "memory-region", 0);
	if (!memory)
		return -EINVAL;
	ret = of_address_to_resource(memory, 0, &ddr);
	of_node_put(memory);
	if (ret)
		return ret;

	for (i = 0; i < ARRAY_SIZE(dsps_segments); i++) {
		const struct dsps_segment *segment = &dsps_segments[i];
		struct resource *res;

		res = platform_get_resource_byname(pdev, IORESOURCE_MEM, segment->resource);
		if (!strcmp(segment->resource, "ddr"))
			res = &ddr;
		if (!res || res->start != segment->base || resource_size(res) != segment->size)
			return -EINVAL;
		dsps->window[i] = devm_ioremap_resource(dev, res);
		if (IS_ERR(dsps->window[i]))
			return PTR_ERR(dsps->window[i]);
	}
	return 0;
}

static int dsps_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct apq8064_dsps *dsps;
	struct rproc *rproc;
	int ret;

	if (!qcom_scm_is_available())
		return -EPROBE_DEFER;
	if (!qcom_scm_pas_supported(APQ8064_DSPS_PAS_ID))
		return dev_err_probe(dev, -EOPNOTSUPP, "DSPS secure boot unavailable\n");

	rproc = devm_rproc_alloc(dev, "apq8064-dsps", &dsps_ops, DSPS_FIRMWARE, sizeof(*dsps));
	if (!rproc)
		return -ENOMEM;
	dsps = rproc->priv;
	rproc->auto_boot = of_property_read_bool(dev->of_node, "qcom,auto-start");

	ret = dsps_map_windows(pdev, dsps);
	if (ret)
		return dev_err_probe(dev, ret, "DSPS memory windows unavailable\n");
	dsps->slow_clock = devm_platform_ioremap_resource_byname(pdev, "slow-clock");
	if (IS_ERR(dsps->slow_clock))
		return PTR_ERR(dsps->slow_clock);
	dsps->watchdog = platform_get_irq(pdev, 0);
	if (dsps->watchdog < 0)
		return dsps->watchdog;
	ret = devm_request_irq(dev, dsps->watchdog, dsps_watchdog, IRQF_NO_AUTOEN,
			       "dsps-watchdog", rproc);
	if (ret)
		return ret;

	qcom_add_smd_subdev(rproc, &dsps->smd);
	ret = rproc_add(rproc);
	if (ret)
		qcom_remove_smd_subdev(rproc, &dsps->smd);
	else
		platform_set_drvdata(pdev, rproc);
	return ret;
}

static int dsps_remove(struct platform_device *pdev)
{
	struct rproc *rproc = platform_get_drvdata(pdev);
	struct apq8064_dsps *dsps = rproc->priv;

	rproc_del(rproc);
	qcom_remove_smd_subdev(rproc, &dsps->smd);
	return 0;
}

static const struct of_device_id dsps_of_match[] = {
	{ .compatible = "qcom,apq8064-dsps-pil" },
	{}
};
MODULE_DEVICE_TABLE(of, dsps_of_match);

static struct platform_driver dsps_driver = {
	.probe = dsps_probe,
	.remove = dsps_remove,
	.driver = {
		.name = "apq8064-dsps",
		.of_match_table = dsps_of_match,
		.dev_groups = dsps_groups,
	},
};
module_platform_driver(dsps_driver);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Qualcomm APQ8064 authenticated sensor DSP loader");
MODULE_FIRMWARE(DSPS_FIRMWARE);
MODULE_FIRMWARE("dsps.b02");
MODULE_FIRMWARE("dsps.b03");
MODULE_FIRMWARE("dsps.b04");
MODULE_FIRMWARE("dsps.b05");
