// SPDX-License-Identifier: GPL-2.0-only
/*
 * APQ8064 VFE32 register layout from the V500 3.4 msm_vfe32 driver and
 * the Qualcomm ISP32 A-family path at 0dee0d1411e4ba837089a769a5bcce57a5a14df2.
 */
#include <linux/of.h>
#include <linux/soc/qcom/v500-fabric.h>
#include <linux/clk.h>
#include <linux/crc32.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/highmem.h>
#include <linux/io.h>
#include <linux/iommu.h>
#include <linux/interrupt.h>
#include <linux/kthread.h>
#include <linux/mm.h>
#include <linux/msm_iommu_v500.h>
#include <linux/iopoll.h>
#include <linux/mfd/qcom_rpm.h>
#include <linux/mfd/syscon.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/pm_domain.h>
#include <linux/pm_runtime.h>
#include <linux/regmap.h>
#include <linux/reset.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>
#include <linux/sizes.h>
#include <linux/vmalloc.h>
#include <linux/wait.h>
#include <dt-bindings/mfd/qcom-rpm.h>

#include "v500-camera-vfe.h"

#define VFE_GFS_CONTROL		0x198
#define VFE_GFS_CLAMP		BIT(5)
#define VFE_GFS_ENABLE		BIT(8)
#define VFE_MM_AXI_PORT		BIT(7)
#define VFE_CLOCK_RATE		228570000UL
#define VFE_MIN_FABRIC_RATE	103000000UL
#define VFE_CLOCK_CONTROL	0x104
#define VFE_CLOCK_CONTROL2	0x23c
#define VFE_CLOCK_CONTROL2_MASK	(GENMASK(31, 29) | GENMASK(7, 0))
#define VFE_CLOCK_CONTROL2_LG	(BIT(31) | GENMASK(7, 0))
#define VFE_AHB_CONFIG2		0x038
#define VFE_AHB_RETAIN		BIT(0)
#define VFE_CLOCK_HALT		0x1cc

enum v500_vfe_clock_reg {
	VFE_CLOCK_CC,
	VFE_CLOCK_MD,
	VFE_CLOCK_NS,
	VFE_CLOCK_REGS,
};

#define VFE_HW_VERSION		0x000
#define VFE_GLOBAL_RESET	0x004
#define VFE_CLOCK_OVERRIDE	0x00c
#define VFE_MODULE_CONFIG	0x010
#define VFE_INPUT_CONFIG	0x014
#define VFE_IRQ_COMMAND		0x018
#define VFE_IRQ_MASK_0		0x01c
#define VFE_IRQ_MASK_1		0x020
#define VFE_IRQ_CLEAR_0		0x024
#define VFE_IRQ_CLEAR_1		0x028
#define VFE_IRQ_STATUS_0	0x02c
#define VFE_IRQ_STATUS_1	0x030
#define VFE_WM_RELOAD		0x038
#define VFE_AXI_CONFIG		0x03c
#define VFE_WM_XBAR		0x040
#define VFE_WM0_ENABLE		0x04c
#define VFE_WM0_PING		0x050
#define VFE_WM0_PONG		0x054
#define VFE_WM0_UB		0x058
#define VFE_WM0_IMAGE_SIZE	0x05c
#define VFE_WM0_BUF_CONFIG	0x060
#define VFE_WM_PING_PONG	0x180
#define VFE_AXI_COMMAND		0x1d8
#define VFE_AXI_STATUS		0x1dc
#define VFE_CAMIF_COMMAND	0x1e0
#define VFE_CAMIF_CONFIG	0x1e4
#define VFE_CAMIF_SIZE		0x1ec
#define VFE_CAMIF_PIXELS	0x1f0
#define VFE_CAMIF_LINES	0x1f4
#define VFE_CAMIF_SKIP		0x1f8
#define VFE_CAMIF_STATUS	0x204
#define VFE_REG_UPDATE		0x260
#define VFE_FORMAT_CONFIG	0x6f8
#define VFE_PIXEL_INTERFACE	0x6fc
#define VFE32_HW_VERSION	0x3030b
#define VFE33_HW_VERSION	0x30408
#define VFE_RESET_ALL		0x3ff
#define VFE_RESET_ACK		BIT(23)
#define VFE_AXI_HALT		BIT(0)
#define VFE_AXI_IDLE		BIT(0)
#define VFE_CAMIF_RAW_XBAR	0x60
#define VFE_CAMIF_MIPI		3
#define VFE_CAMIF_BGGR		2
#define VFE_CAMIF_START		5
#define VFE_CAMIF_STOP		6
#define VFE_CAMIF_BUS_ENABLE	BIT(7)
#define VFE_CAMIF_RAW10		BIT(12)
#define VFE_CAMIF_SOF		BIT(0)
#define VFE_WM0_DONE		BIT(6)
#define VFE_WM_RELOAD_SIZE	0x7fff
#define VFE_WM_UB_WORDS		792
#define VFE_WM_BURST_LENGTH	2
#define VFE_AXI_ERRORS		GENMASK(21, 0)
#define VFE_CAPTURE_IOVA	SZ_256M
#define VFE_CAPTURE_GAP		SZ_16M
#define VFE_IOMMU_GRANULE	SZ_64K
#define VFE_FRONT_PIXEL_RATE	109710000UL
#define VFE_IRQ_COMP_MASK	0x034
#define VFE_AXI_CONTROL		0x600
#define VFE_AXI_CONTROL_START	BIT(31)
#define VFE_PIX0_UPDATE_ACK	BIT(5)
#define VFE_PIX0_COMPOSITE_DONE	BIT(21)
#define VFE_PIX0_UPDATE		BIT(0)
#define VFE_NV21_CAMIF_START	1
#define VFE_NV21_AXI_ERRORS	GENMASK(22, 0)
#define VFE_IRQ_VIOLATION	BIT(7)
#define VFE_VIOLATION_STATUS	0x7b4
#define VFE_EVENT_COUNT		16

struct v500_vfe_event {
	u32 irq0;
	u32 irq1;
	u32 ping_pong;
	u32 violation;
	u64 sof_ns;
};

struct v500_vfe_buffer {
	void *data;
	struct sg_table table;
	struct page **chunks;
	unsigned int num_chunks;
	dma_addr_t iova;
	size_t mapped;
	bool dma_mapped;
	u8 sentinel;
};

struct v500_vfe {
	void __iomem *base;
	struct clk *core;
	struct clk *fabric;
	struct mutex lock;
	struct iommu_domain *capture_domain;
	struct v500_vfe_buffer buffers[2];
	size_t capture_size;
	size_t capture_luma;
	u32 capture_stride;
	u32 completed;
	u32 slots;
	bool capture_broken;
	bool capture_nv21;
	int irq;
	spinlock_t irq_lock;
	wait_queue_head_t irq_wait;
	u64 nv21_sof_ns;
	u32 nv21_wm_done;
	u32 irq_errors;
	unsigned int irq_read;
	unsigned int irq_write;
	bool nv21_bad_frame;
	bool irq_lost;
	struct v500_vfe_event irq_queue[VFE_EVENT_COUNT];
};

struct v500_vfe_domain {
	struct generic_pm_domain domain;
	struct device *dev;
	struct clk_bulk_data access_clocks[3];
	struct clk_bulk_data image_clocks[2];
	struct clk *source;
	struct reset_control *resets;
	struct qcom_rpm *rpm;
	struct regmap *mmcc;
	u32 initial;
	u32 previous_ahb_config;
	u32 previous_control2;
	bool retain_memory;
	unsigned long old_rate;
	bool cycle_power;
};

static int v500_vfe_bus_halt(struct v500_vfe_domain *power, bool halt)
{
	u32 request[] = { halt ? VFE_MM_AXI_PORT : 0, VFE_MM_AXI_PORT };

	return qcom_rpm_write(power->rpm, QCOM_RPM_ACTIVE_STATE,
			      QCOM_RPM_MM_FABRIC_HALT, request, ARRAY_SIZE(request));
}

static int v500_vfe_power_on(struct v500_vfe_domain *power)
{
	u32 gfs;
	int ret;

	ret = reset_control_assert(power->resets);
	if (ret)
		goto halt_bus;
	udelay(1);
	ret = regmap_set_bits(power->mmcc, VFE_GFS_CONTROL, VFE_GFS_ENABLE);
	if (ret)
		goto halt_bus;
	udelay(1);
	ret = regmap_clear_bits(power->mmcc, VFE_GFS_CONTROL, VFE_GFS_CLAMP);
	if (!ret)
		ret = regmap_read_poll_timeout(power->mmcc, VFE_GFS_CONTROL, gfs,
					      (gfs & (VFE_GFS_ENABLE | VFE_GFS_CLAMP)) ==
					      VFE_GFS_ENABLE, 1, 30);
	if (!ret) {
		ret = reset_control_deassert(power->resets);
		if (!ret)
			return 0;
	}
	regmap_update_bits(power->mmcc, VFE_GFS_CONTROL,
			   VFE_GFS_ENABLE | VFE_GFS_CLAMP, power->initial);
halt_bus:
	v500_vfe_bus_halt(power, true);
	return ret;
}

static int v500_vfe_power_off(struct v500_vfe_domain *power)
{
	int ret;

	ret = v500_vfe_bus_halt(power, true);
	if (ret)
		return ret;
	ret = reset_control_assert(power->resets);
	if (ret)
		goto unhalt_bus;
	udelay(1);
	ret = regmap_set_bits(power->mmcc, VFE_GFS_CONTROL, VFE_GFS_CLAMP);
	if (!ret) {
		ret = regmap_update_bits(power->mmcc, VFE_GFS_CONTROL,
					 VFE_GFS_ENABLE | VFE_GFS_CLAMP, power->initial);
		if (!ret)
			return 0;
		regmap_clear_bits(power->mmcc, VFE_GFS_CONTROL, VFE_GFS_CLAMP);
	}
	reset_control_deassert(power->resets);
unhalt_bus:
	v500_vfe_bus_halt(power, false);
	return ret;
}

static void v500_vfe_restore_rate(struct v500_vfe_domain *power)
{
	if (power->old_rate && clk_get_rate(power->source) != power->old_rate &&
	    clk_set_rate(power->source, power->old_rate))
		dev_warn(power->dev, "cannot restore VFE clock to %lu Hz\n", power->old_rate);
}

/* Keep the VFE memory powered between clock enable and CAMIF frame starts. */
static void v500_vfe_restore_retention(struct v500_vfe_domain *power)
{
	int core, ahb;

	core = regmap_update_bits(power->mmcc, VFE_CLOCK_CONTROL2, VFE_CLOCK_CONTROL2_MASK,
				  power->previous_control2);
	ahb = regmap_update_bits(power->mmcc, VFE_AHB_CONFIG2, VFE_AHB_RETAIN,
				 power->previous_ahb_config);
	if (core || ahb)
		dev_warn(power->dev, "cannot restore VFE retention: core=%d AHB=%d\n", core, ahb);
}

static int v500_vfe_retain(struct v500_vfe_domain *power)
{
	u32 ahb, core;
	int ret;

	ret = regmap_read(power->mmcc, VFE_AHB_CONFIG2, &power->previous_ahb_config);
	if (ret)
		return ret;
	ret = regmap_read(power->mmcc, VFE_CLOCK_CONTROL2, &power->previous_control2);
	if (ret)
		return ret;

	/* LG clock-8960.c reg_init() and vfe_p_clk retain_mask. */
	ret = regmap_set_bits(power->mmcc, VFE_AHB_CONFIG2, VFE_AHB_RETAIN);
	if (!ret)
		ret = regmap_update_bits(power->mmcc, VFE_CLOCK_CONTROL2,
					 VFE_CLOCK_CONTROL2_MASK, VFE_CLOCK_CONTROL2_LG);
	if (!ret)
		ret = regmap_read(power->mmcc, VFE_AHB_CONFIG2, &ahb);
	if (!ret)
		ret = regmap_read(power->mmcc, VFE_CLOCK_CONTROL2, &core);
	if (!ret && (!(ahb & VFE_AHB_RETAIN) ||
		     (core & VFE_CLOCK_CONTROL2_MASK) != VFE_CLOCK_CONTROL2_LG))
		ret = -EIO;
	if (ret) {
		v500_vfe_restore_retention(power);
		return ret;
	}
	dev_info_once(power->dev, "VFE LG retention: AHB2 %#x -> %#x CC2 %#x -> %#x\n",
		      power->previous_ahb_config, ahb, power->previous_control2, core);
	return 0;
}

static int v500_vfe_domain_on(struct generic_pm_domain *domain)
{
	struct v500_vfe_domain *power = container_of(domain, struct v500_vfe_domain, domain);
	u32 before[VFE_CLOCK_REGS], after[VFE_CLOCK_REGS];
	u32 gfs = 0, control = 0, halt = 0;
	bool have_before;
	int ret;

	ret = regmap_read(power->mmcc, VFE_GFS_CONTROL, &power->initial);
	if (ret)
		return ret;
	power->cycle_power = (power->initial & (VFE_GFS_ENABLE | VFE_GFS_CLAMP)) != VFE_GFS_ENABLE;
	power->old_rate = clk_get_rate(power->source);
	have_before = !regmap_bulk_read(power->mmcc, VFE_CLOCK_CONTROL, before, ARRAY_SIZE(before));
	ret = clk_set_rate(power->source, VFE_CLOCK_RATE);
	if (have_before &&
	    !regmap_bulk_read(power->mmcc, VFE_CLOCK_CONTROL, after, ARRAY_SIZE(after)))
		dev_info_once(power->dev,
			      "VFE source %lu -> %lu Hz (request %lu, rc %d), CC %#x -> %#x MD %#x -> %#x NS %#x -> %#x\n",
			      power->old_rate, clk_get_rate(power->source), VFE_CLOCK_RATE, ret,
			      before[VFE_CLOCK_CC], after[VFE_CLOCK_CC], before[VFE_CLOCK_MD],
			      after[VFE_CLOCK_MD], before[VFE_CLOCK_NS], after[VFE_CLOCK_NS]);
	if (ret)
		return ret;
	ret = clk_bulk_prepare_enable(ARRAY_SIZE(power->access_clocks), power->access_clocks);
	if (ret)
		goto restore_rate;
	if (power->retain_memory) {
		ret = v500_vfe_retain(power);
		if (ret)
			goto access_off;
	}
	ret = clk_prepare_enable(power->source);
	if (ret)
		goto restore_retention;
	ret = v500_vfe_bus_halt(power, false);
	if (ret)
		goto source_off;
	if (power->cycle_power) {
		ret = v500_vfe_power_on(power);
		if (ret)
			goto source_off;
	}

	/*
	 * LG's clock code continued after a halt timeout during footswitch
	 * enable. CCF returns -EBUSY, so check the powered branches here.
	 */
	ret = clk_bulk_prepare_enable(ARRAY_SIZE(power->image_clocks), power->image_clocks);
	if (!ret) {
		dev_info_once(power->dev, "VFE branches enabled with GFS initially %#x\n",
			      power->initial);
		return 0;
	}
	regmap_read(power->mmcc, VFE_GFS_CONTROL, &gfs);
	regmap_read(power->mmcc, VFE_CLOCK_CONTROL, &control);
	regmap_read(power->mmcc, VFE_CLOCK_HALT, &halt);
	dev_err_ratelimited(power->dev,
			    "VFE branches failed: %d, initial=%#x gfs=%#x control=%#x halt=%#x\n",
			    ret, power->initial, gfs, control, halt);
	if (power->cycle_power && v500_vfe_power_off(power))
		dev_warn_ratelimited(power->dev, "failed to restore VFE footswitch\n");
source_off:
	clk_disable_unprepare(power->source);
restore_retention:
	if (power->retain_memory)
		v500_vfe_restore_retention(power);
access_off:
	clk_bulk_disable_unprepare(ARRAY_SIZE(power->access_clocks), power->access_clocks);
restore_rate:
	v500_vfe_restore_rate(power);
	return ret;
}

static int v500_vfe_domain_off(struct generic_pm_domain *domain)
{
	struct v500_vfe_domain *power = container_of(domain, struct v500_vfe_domain, domain);
	int ret;

	clk_bulk_disable_unprepare(ARRAY_SIZE(power->image_clocks), power->image_clocks);
	if (power->cycle_power) {
		ret = v500_vfe_power_off(power);
		if (ret) {
			if (clk_bulk_prepare_enable(ARRAY_SIZE(power->image_clocks),
						    power->image_clocks))
				dev_err(power->dev, "cannot restore VFE branch clocks\n");
			return ret;
		}
	}
	clk_disable_unprepare(power->source);
	if (power->retain_memory)
		v500_vfe_restore_retention(power);
	clk_bulk_disable_unprepare(ARRAY_SIZE(power->access_clocks), power->access_clocks);
	v500_vfe_restore_rate(power);
	return 0;
}

static int v500_vfe_reset(struct v500_vfe *vfe, u32 *status)
{
	int ret;

	writel(0, vfe->base + VFE_IRQ_MASK_0);
	writel(0, vfe->base + VFE_IRQ_MASK_1);
	writel(U32_MAX, vfe->base + VFE_IRQ_CLEAR_0);
	writel(U32_MAX, vfe->base + VFE_IRQ_CLEAR_1);
	writel(1, vfe->base + VFE_IRQ_COMMAND);
	writel(VFE_RESET_ACK, vfe->base + VFE_IRQ_MASK_1);
	writel(VFE_RESET_ALL, vfe->base + VFE_GLOBAL_RESET);
	ret = readl_poll_timeout(vfe->base + VFE_IRQ_STATUS_1, *status,
				 *status & VFE_RESET_ACK, 40, 100000);
	writel(0, vfe->base + VFE_IRQ_MASK_1);
	writel(VFE_RESET_ACK, vfe->base + VFE_IRQ_CLEAR_1);
	writel(1, vfe->base + VFE_IRQ_COMMAND);
	return ret;
}

static int v500_vfe_idle(struct v500_vfe *vfe, u32 *status)
{
	int ret;

	writel(VFE_AXI_HALT, vfe->base + VFE_AXI_COMMAND);
	ret = readl_poll_timeout(vfe->base + VFE_AXI_STATUS, *status,
				 *status & VFE_AXI_IDLE, 40, 100000);
	if (!ret)
		writel(0, vfe->base + VFE_AXI_COMMAND);
	return ret;
}

static void v500_vfe_release_buffer(struct device *dev, struct v500_vfe *vfe,
				    struct v500_vfe_buffer *buffer)
{
	if (buffer->mapped)
		iommu_unmap(vfe->capture_domain, buffer->iova, buffer->mapped);
	if (buffer->dma_mapped)
		dma_unmap_sg(dev, buffer->table.sgl, buffer->table.orig_nents, DMA_BIDIRECTIONAL);
	if (buffer->table.sgl)
		sg_free_table(&buffer->table);
	if (buffer->chunks) {
		vunmap(buffer->data);
		while (buffer->num_chunks)
			__free_pages(buffer->chunks[--buffer->num_chunks],
				     get_order(VFE_IOMMU_GRANULE));
		kfree(buffer->chunks);
	} else {
		vfree(buffer->data);
	}
	memset(buffer, 0, sizeof(*buffer));
}

static int v500_vfe_prepare_buffer(struct device *dev, struct v500_vfe *vfe,
				    unsigned int index)
{
	struct v500_vfe_buffer *buffer = &vfe->buffers[index];
	size_t mapped_size = PAGE_ALIGN(vfe->capture_size);
	unsigned int num_pages = mapped_size >> PAGE_SHIFT;
	struct page **pages;
	unsigned int i;
	phys_addr_t first, last;
	ssize_t mapped;
	int ret;

	buffer->data = vmalloc(mapped_size);
	if (!buffer->data)
		return -ENOMEM;
	buffer->sentinel = index ? 0x5a : 0xa5;
	memset(buffer->data, buffer->sentinel, mapped_size);
	flush_kernel_vmap_range(buffer->data, mapped_size);
	pages = kvmalloc_array(num_pages, sizeof(*pages), GFP_KERNEL);
	if (!pages)
		return -ENOMEM;
	for (i = 0; i < num_pages; i++)
		pages[i] = vmalloc_to_page(buffer->data + (i << PAGE_SHIFT));
	first = page_to_phys(pages[0]);
	last = page_to_phys(pages[num_pages - 1]) + PAGE_SIZE - 1;
	ret = sg_alloc_table_from_pages(&buffer->table, pages, num_pages, 0, mapped_size, GFP_KERNEL);
	kvfree(pages);
	if (ret) {
		buffer->table.sgl = NULL;
		return ret;
	}
	if (!dma_map_sg(dev, buffer->table.sgl, buffer->table.orig_nents, DMA_BIDIRECTIONAL))
		return -EIO;
	buffer->dma_mapped = true;
	buffer->iova = VFE_CAPTURE_IOVA + index * VFE_CAPTURE_GAP;
	mapped = iommu_map_sg(vfe->capture_domain, buffer->iova, buffer->table.sgl,
			    buffer->table.orig_nents, IOMMU_WRITE | IOMMU_READ);
	if (mapped < 0)
		return mapped;
	buffer->mapped = mapped;
	if (buffer->mapped != mapped_size ||
	    iommu_iova_to_phys(vfe->capture_domain, buffer->iova) != first ||
	    iommu_iova_to_phys(vfe->capture_domain, buffer->iova + mapped_size - 1) != last)
		return -EFAULT;
	return 0;
}

static int v500_vfe_prepare_nv21_buffer(struct device *dev, struct v500_vfe *vfe,
				    unsigned int index)
{
	struct v500_vfe_buffer *buffer = &vfe->buffers[index];
	size_t mapped_size = ALIGN(vfe->capture_size, VFE_IOMMU_GRANULE);
	unsigned int count = mapped_size / VFE_IOMMU_GRANULE;
	unsigned int pages_per_chunk = VFE_IOMMU_GRANULE / PAGE_SIZE;
	struct scatterlist *sg;
	struct page **pages;
	phys_addr_t first, last;
	unsigned int i;
	int ret;

	if (!(vfe->capture_domain->pgsize_bitmap & VFE_IOMMU_GRANULE) ||
	    mapped_size > VFE_CAPTURE_GAP)
		return -EINVAL;

	buffer->chunks = kcalloc(count, sizeof(*buffer->chunks), GFP_KERNEL);
	if (!buffer->chunks)
		return -ENOMEM;
	pages = kvmalloc_array(count * pages_per_chunk, sizeof(*pages), GFP_KERNEL);
	if (!pages)
		return -ENOMEM;

	ret = sg_alloc_table(&buffer->table, count, GFP_KERNEL);
	if (ret) {
		buffer->table.sgl = NULL;
		goto release_array;
	}
	for_each_sg(buffer->table.sgl, sg, count, i) {
		struct page *chunk;
		unsigned int page;

		chunk = alloc_pages(GFP_KERNEL | __GFP_NOWARN, get_order(VFE_IOMMU_GRANULE));
		if (!chunk) {
			dev_err(dev, "VFE 64 KiB allocation failed at slot %u chunk %u/%u\n",
				index, i, count);
			ret = -ENOMEM;
			goto release_array;
		}
		buffer->chunks[buffer->num_chunks++] = chunk;
		sg_set_page(sg, chunk, VFE_IOMMU_GRANULE, 0);
		for (page = 0; page < pages_per_chunk; page++)
			pages[i * pages_per_chunk + page] = nth_page(chunk, page);
	}
	buffer->data = vmap(pages, count * pages_per_chunk, VM_MAP, PAGE_KERNEL);
	ret = buffer->data ? 0 : -ENOMEM;
release_array:
	kvfree(pages);
	if (ret)
		return ret;

	memset(buffer->data, 0, mapped_size);
	flush_kernel_vmap_range(buffer->data, mapped_size);
	if (!dma_map_sg(dev, buffer->table.sgl, buffer->table.orig_nents, DMA_BIDIRECTIONAL))
		return -EIO;
	buffer->dma_mapped = true;
	buffer->iova = VFE_CAPTURE_IOVA + index * VFE_CAPTURE_GAP;
	for (i = 0; i < count; i++) {
		phys_addr_t physical = page_to_phys(buffer->chunks[i]);
		dma_addr_t iova = buffer->iova + buffer->mapped;

		if (!IS_ALIGNED(iova, VFE_IOMMU_GRANULE) ||
		    !IS_ALIGNED(physical, VFE_IOMMU_GRANULE))
			return -EINVAL;
		/*
		 * Each map is exactly one granule. The IOMMU cannot merge adjacent
		 * chunks into sections or replace an aligned chunk with small pages.
		 */
		ret = iommu_map(vfe->capture_domain, iova, physical, VFE_IOMMU_GRANULE,
				IOMMU_WRITE | IOMMU_READ);
		if (ret)
			return ret;
		buffer->mapped += VFE_IOMMU_GRANULE;
	}

	first = page_to_phys(buffer->chunks[0]);
	last = page_to_phys(buffer->chunks[count - 1]) + VFE_IOMMU_GRANULE - 1;
	if (iommu_iova_to_phys(vfe->capture_domain, buffer->iova) != first ||
	    iommu_iova_to_phys(vfe->capture_domain, buffer->iova + mapped_size - 1) != last)
		return -EFAULT;
	ret = msm_iommu_v500_check_mapping(vfe->capture_domain, buffer->iova, first);
	if (!ret)
		ret = msm_iommu_v500_check_mapping(vfe->capture_domain,
						  buffer->iova + mapped_size - 1, last);
	if (ret)
		msm_iommu_v500_log_faults(vfe->capture_domain, 2, 0);
	return ret;
}

static void v500_vfe_release_capture(struct device *dev, struct v500_vfe *vfe)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(vfe->buffers); i++)
		v500_vfe_release_buffer(dev, vfe, &vfe->buffers[i]);
	iommu_detach_device(vfe->capture_domain, dev);
	iommu_domain_free(vfe->capture_domain);
	vfe->capture_domain = NULL;
}

/* IMX119 AWIFI Camera1 preview geometry measured on VFE33. */
#define VFE_NV21_WM_STRIDE		0x18
#define VFE_NV21_WMS			GENMASK(1, 0)
#define VFE_NV21_CAMIF_VFE_OUT		BIT(6)
#define VFE_NV21_MODULES		(BIT(2) | BIT(4) | BIT(10) | BIT(11) | \
					 BIT(12) | BIT(14) | BIT(18))

struct v500_vfe_nv21_mode {
	u32 width;
	u32 height;
	u32 crop_lines;
	u32 scaler[7];
	u32 image[2];
	u32 buffer[2];
};

static const struct v500_vfe_nv21_mode v500_vfe_front_nv21_modes[] = {
	{
		.width = V500_FRONT_NV21_WIDTH,
		.height = V500_FRONT_NV21_HEIGHT,
		.crop_lines = 0x000003bf,
		.scaler = { 3, 0x02800500, 0x00320000, 0, 0x01e003c0, 0x00320000, 0 },
		.image = { 0x002701df, 0x002700ef },
		.buffer = { 0x00501df3, 0x00500ef3 },
	},
	{
		.width = V500_FRONT_NV21_HD_WIDTH,
		.height = V500_FRONT_NV21_HD_HEIGHT,
		/* Lines 120 to 839 of the centered 1280x960 CAMIF window. */
		.crop_lines = 0x00780347,
		.scaler = { 3, 0x05000500, 0x00310000, 0, 0x02d002d0, 0x00310000, 0 },
		.image = { 0x004f02cf, 0x004f0167 },
		.buffer = { 0x00a02cf3, 0x00a01673 },
	},
};

static int v500_vfe_check_nv21_iova(struct device *dev, struct v500_vfe *vfe,
				   unsigned int index)
{
	const size_t offsets[] = { vfe->capture_luma - 1, vfe->capture_luma };
	const struct v500_vfe_buffer *buffer = &vfe->buffers[index];
	unsigned int i;

	/* The allocator checks each slot's outer endpoints. Also check both
	 * sides of the point where WM1 starts writing into the shared slot.
	 */
	for (i = 0; i < ARRAY_SIZE(offsets); i++) {
		size_t offset = offsets[i];
		dma_addr_t iova = buffer->iova + offset;
		phys_addr_t physical = page_to_phys(buffer->chunks[offset / VFE_IOMMU_GRANULE]) +
				       (offset % VFE_IOMMU_GRANULE);
		int ret;

		if (iommu_iova_to_phys(vfe->capture_domain, iova) != physical)
			return -EFAULT;
		ret = msm_iommu_v500_check_mapping(vfe->capture_domain, iova, physical);
		if (ret)
			return ret;
	}
	dev_dbg(dev, "VFE NV21 slot %u Y/VU boundary IOMMU walk passed at offset %#zx\n",
		 index, vfe->capture_luma);
	return 0;
}

#define VFE_NV21_WM1_DONE	BIT(7)

static void v500_vfe_program_nv21(struct device *dev, struct v500_vfe *vfe,
				 const struct v500_vfe_nv21_mode *mode)
{
	static const u32 demux[] = {
		0x00000001, 0x008d008d, 0x008d008d, 0x000000ca, 0x0000009c,
	};
	static const u32 demosaic[] = {
		0x008000c8, 0x00400080, 0x80002089, 0x0000105b,
		0x8100005b, 0x820003ff, 0x023ff39a, 0x8300205d,
		0x890000c3, 0x093ff063, 0x09001040, 0x8400013f,
		0x043ff0c5, 0x85002058, 0x86000054, 0x8700206d,
		0x88002097, 0x08001062, 0x8a000042, 0x8a06404c,
		0x00009a66, 0x0001a0a0,
	};
	static const u32 color_correction[] = {
		0x000000c9, 0x00000fd7, 0x00000fe0, 0x00000f90,
		0x000000e8, 0x00000008, 0x00000fa8, 0x00000003,
		0x000000d5, 0, 0, 0, 0,
	};
	static const u32 color_conversion[] = {
		/* IMX119 preview, plain effect, signed Q8 coefficients and offsets. */
		0x0000004d, 0x00000096, 0x0000001d, 0x00000000,
		0x00660071, 0x0fa70f9d, 0x0080008e, 0x0fdc0fd7,
		0x00800080,
	};
	static const u32 plane_ub[] = { 0x0000024f, 0x02500147 };
	void __iomem *base = vfe->base;
	unsigned int plane, i;

	/*
	 * Use the measured 1280x960 CAMIF window within the 1296x1040
	 * input, then crop/scale on the primary path. Keep statistics,
	 * LUTs, lens shading and auxiliary demosaic filters disabled.
	 */
	writel(0x07ffffff, base + VFE_CLOCK_OVERRIDE);
	writel(0, base + VFE_MODULE_CONFIG);
	writel(VFE_CAMIF_BGGR, base + VFE_INPUT_CONFIG);
	writel(VFE_NV21_CAMIF_VFE_OUT, base + VFE_CAMIF_CONFIG);
	writel(0, base + VFE_CAMIF_CONFIG + 4);
	writel(0x04100510, base + VFE_CAMIF_SIZE);
	writel(0x00080507, base + VFE_CAMIF_PIXELS);
	writel(0x002803e7, base + VFE_CAMIF_LINES);
	writel(U32_MAX, base + VFE_CAMIF_SKIP);
	writel(0, base + 0x1fc);
	writel(0x3fff3fff, base + 0x200);
	for (i = 0; i < ARRAY_SIZE(demux); i++)
		writel(demux[i], base + 0x284 + i * sizeof(u32));
	writel(0, base + 0x298);
	for (i = 0; i < ARRAY_SIZE(demosaic); i++)
		writel(demosaic[i], base + 0x61c + i * sizeof(u32));
	writel(0x000004ff, base + 0x360);
	writel(mode->crop_lines, base + 0x364);
	for (i = 0; i < ARRAY_SIZE(mode->scaler); i++)
		writel(mode->scaler[i], base + 0x368 + i * sizeof(u32));
	writel(0x03220080, base + 0x384);
	for (i = 0; i < ARRAY_SIZE(color_correction); i++)
		writel(color_correction[i], base + 0x388 + i * sizeof(u32));
	for (i = 0; i < ARRAY_SIZE(color_conversion); i++)
		writel(color_conversion[i], base + 0x3c4 + i * sizeof(u32));
	writel(0x30, base + 0x4f8);
	writel(0, base + 0x4fc);
	writel(0, base + 0x500);
	writel(0x00ffffff, base + 0x524);
	writel(0, base + 0x528);
	/*
	 * Working IMX119 preview has module bit 23 set with the same
	 * H/V subsample registers. Test that one bit independently.
	 * The exact VFE33 hardware field name remains unconfirmed.
	 */
	BUILD_BUG_ON(BIT(23) & (0x000903e0 | BIT(0) | BIT(1) |
			      BIT(4) | BIT(15) | BIT(17)));
	writel(VFE_NV21_MODULES | BIT(23), base + VFE_MODULE_CONFIG);

	/* vfe32_set_default_reg_values(): enable every frame on both encoder planes. */
	writel(0x1f, base + 0x504); /* VFE_FRAMEDROP_ENC_Y_CFG */
	writel(0x1f, base + 0x508); /* VFE_FRAMEDROP_ENC_CBCR_CFG */
	writel(U32_MAX, base + 0x50c); /* VFE_FRAMEDROP_ENC_Y_PATTERN */
	writel(U32_MAX, base + 0x510); /* VFE_FRAMEDROP_ENC_CBCR_PATTERN */

	/* Matched line-based Y and interleaved VU geometry and UB depths. */
	writel(0x02aaa771, base + VFE_AXI_CONFIG);
	writel(0x200, base + VFE_WM_XBAR);
	writel(0, base + VFE_WM_XBAR + 4);
	writel(0, base + VFE_WM_XBAR + 8);
	writel(0, base + VFE_FORMAT_CONFIG);
	writel(VFE_CAMIF_MIPI, base + VFE_PIXEL_INTERFACE);
	for (plane = 0; plane < ARRAY_SIZE(plane_ub); plane++) {
		u32 wm = plane * VFE_NV21_WM_STRIDE;
		size_t offset = plane * vfe->capture_luma;

		writel(lower_32_bits(vfe->buffers[0].iova + offset), base + VFE_WM0_PING + wm);
		writel(lower_32_bits(vfe->buffers[1].iova + offset), base + VFE_WM0_PONG + wm);
		writel(plane_ub[plane], base + VFE_WM0_UB + wm);
		writel(mode->image[plane], base + VFE_WM0_IMAGE_SIZE + wm);
		writel(mode->buffer[plane], base + VFE_WM0_BUF_CONFIG + wm);
	}
	writel(VFE_NV21_WMS, base + VFE_IRQ_COMP_MASK);
	writel(VFE_CAMIF_SOF | VFE_PIX0_UPDATE_ACK | VFE_PIX0_COMPOSITE_DONE |
	       VFE_WM0_DONE | VFE_NV21_WM1_DONE,
	       base + VFE_IRQ_MASK_0);
	writel(VFE_NV21_AXI_ERRORS, base + VFE_IRQ_MASK_1);
	writel(VFE_NV21_WMS, base + VFE_WM_RELOAD);
	writel(1, base + VFE_WM0_ENABLE);
	writel(1, base + VFE_WM0_ENABLE + VFE_NV21_WM_STRIDE);
	writel(VFE_PIX0_UPDATE, base + VFE_REG_UPDATE);
	writel(VFE_NV21_CAMIF_START, base + VFE_CAMIF_COMMAND);
	writel(VFE_AXI_CONTROL_START, base + VFE_AXI_CONTROL);
	dev_dbg(dev, "VFE33 IMX119 NV21 geometry %ux%u stride=%u size=%zu crop_lines=%#x scaler=%#x,%#x\n",
		 mode->width, mode->height, vfe->capture_stride, vfe->capture_size,
		 readl(base + 0x364), readl(base + 0x36c), readl(base + 0x378));
}

static void v500_vfe_track_nv21(struct v500_vfe *vfe, struct v500_vfe_event *event,
			      u64 now)
{
	const u32 both = VFE_WM0_DONE | VFE_NV21_WM1_DONE;
	u32 done = event->irq0 & both;
	bool sof = event->irq0 & VFE_CAMIF_SOF;

	if (sof) {
		vfe->nv21_bad_frame = vfe->nv21_sof_ns != 0;
		vfe->nv21_sof_ns = now;
		vfe->nv21_wm_done = 0;
	}
	if (done & vfe->nv21_wm_done)
		vfe->nv21_bad_frame = true;
	vfe->nv21_wm_done |= done;
	if (event->irq0 & VFE_PIX0_COMPOSITE_DONE) {
		if (!sof && !vfe->nv21_bad_frame && vfe->nv21_wm_done == both)
			event->sof_ns = vfe->nv21_sof_ns;
		vfe->nv21_sof_ns = 0;
		vfe->nv21_wm_done = 0;
	}
}

static irqreturn_t v500_vfe_irq(int irq, void *data)
{
	struct v500_vfe *vfe = data;
	void __iomem *base = vfe->base;
	struct v500_vfe_event event = {};
	u32 errors;
	u64 now;
	bool notify;

	event.irq0 = readl_relaxed(base + VFE_IRQ_STATUS_0);
	event.irq1 = readl_relaxed(base + VFE_IRQ_STATUS_1);
	if (!(event.irq0 | event.irq1))
		return IRQ_NONE;
	event.ping_pong = readl_relaxed(base + VFE_WM_PING_PONG);
	now = ktime_get_ns();
	errors = event.irq1 & VFE_NV21_AXI_ERRORS;
	if (errors & VFE_IRQ_VIOLATION)
		event.violation = readl_relaxed(base + VFE_VIOLATION_STATUS);
	notify = (event.irq0 & VFE_PIX0_COMPOSITE_DONE) || errors;

	/* Keep the first error and prevent the active source from flooding the IRQ. */
	if (errors) {
		WRITE_ONCE(vfe->irq_errors, vfe->irq_errors | errors);
		writel_relaxed(0, base + VFE_IRQ_MASK_0);
		writel_relaxed(0, base + VFE_IRQ_MASK_1);
	}
	writel_relaxed(event.irq0, base + VFE_IRQ_CLEAR_0);
	writel_relaxed(event.irq1, base + VFE_IRQ_CLEAR_1);
	writel(1, base + VFE_IRQ_COMMAND);

	spin_lock(&vfe->irq_lock);
	v500_vfe_track_nv21(vfe, &event, now);
	if (notify) {
		if (vfe->irq_write - vfe->irq_read < ARRAY_SIZE(vfe->irq_queue)) {
			vfe->irq_queue[vfe->irq_write % VFE_EVENT_COUNT] = event;
			vfe->irq_write++;
		} else {
			vfe->irq_lost = true;
		}
	}
	spin_unlock(&vfe->irq_lock);
	if (notify)
		wake_up(&vfe->irq_wait);
	return IRQ_HANDLED;
}

static int v500_vfe_prepare_nv21_irq(struct device *dev, struct v500_vfe *vfe)
{
	void __iomem *base = vfe->base;
	u32 irq0, irq1, violation = 0, pending0, pending1;

	/* Reset has completed and no WM or CAMIF is armed. */
	writel(0, base + VFE_IRQ_MASK_0);
	writel(0, base + VFE_IRQ_MASK_1);
	irq0 = readl(base + VFE_IRQ_STATUS_0);
	irq1 = readl(base + VFE_IRQ_STATUS_1);
	if (irq1 & VFE_IRQ_VIOLATION)
		violation = readl(base + VFE_VIOLATION_STATUS);
	writel_relaxed(irq0, base + VFE_IRQ_CLEAR_0);
	writel_relaxed(irq1, base + VFE_IRQ_CLEAR_1);
	writel(1, base + VFE_IRQ_COMMAND);
	pending0 = readl(base + VFE_IRQ_STATUS_0);
	pending1 = readl(base + VFE_IRQ_STATUS_1);
	dev_dbg(dev, "VFE NV21 pre-arm IRQ raw=%#x,%#x violation=%#x after_clear=%#x,%#x\n",
		 irq0, irq1, violation, pending0, pending1);
	if (pending1 & VFE_NV21_AXI_ERRORS)
		return -EIO;

	return 0;
}

static void v500_vfe_start_irq(struct v500_vfe *vfe)
{
	vfe->irq_read = 0;
	vfe->irq_write = 0;
	vfe->nv21_sof_ns = 0;
	vfe->nv21_wm_done = 0;
	vfe->nv21_bad_frame = false;
	vfe->irq_errors = 0;
	vfe->irq_lost = false;
	enable_irq(vfe->irq);
}

static bool v500_vfe_irq_pending(struct v500_vfe *vfe)
{
	return READ_ONCE(vfe->irq_read) != READ_ONCE(vfe->irq_write) ||
	       READ_ONCE(vfe->irq_lost);
}

static void v500_vfe_program_capture(struct v500_vfe *vfe, u32 width, u32 height,
				     bool trace_sof)
{
	void __iomem *base = vfe->base;
	u32 irq_mask = VFE_WM0_DONE;
	u32 words = vfe->capture_stride / 8;

	writel(0x07ffffff, base + VFE_CLOCK_OVERRIDE);
	writel(0, base + VFE_MODULE_CONFIG);
	writel(VFE_CAMIF_BGGR, base + VFE_INPUT_CONFIG);
	writel(9, base + VFE_AXI_CONFIG);
	writel(VFE_CAMIF_RAW_XBAR, base + VFE_WM_XBAR);
	writel(VFE_CAMIF_RAW10, base + VFE_FORMAT_CONFIG);
	writel(VFE_CAMIF_MIPI, base + VFE_PIXEL_INTERFACE);
	writel((height << 16) | width, base + VFE_CAMIF_SIZE);
	writel(width - 1, base + VFE_CAMIF_PIXELS);
	writel(height - 1, base + VFE_CAMIF_LINES);
	writel(U32_MAX, base + VFE_CAMIF_SKIP);
	writel(lower_32_bits(vfe->buffers[0].iova), base + VFE_WM0_PING);
	writel(lower_32_bits(vfe->buffers[1].iova), base + VFE_WM0_PONG);
	writel(VFE_WM_UB_WORDS - 1, base + VFE_WM0_UB);
	writel(((DIV_ROUND_UP(words, 2) - 1) << 16) | (height - 1), base + VFE_WM0_IMAGE_SIZE);
	writel((words << 16) | ((height - 1) << 4) | VFE_WM_BURST_LENGTH, base + VFE_WM0_BUF_CONFIG);
	writel(VFE_WM_RELOAD_SIZE, base + VFE_WM_RELOAD);
	if (trace_sof)
		irq_mask |= VFE_CAMIF_SOF;
	writel(irq_mask, base + VFE_IRQ_MASK_0);
	writel(VFE_AXI_ERRORS, base + VFE_IRQ_MASK_1);
	writel(1, base + VFE_WM0_ENABLE);
	writel(VFE_CAMIF_BUS_ENABLE, base + VFE_CAMIF_CONFIG);
	writel(0xf, base + VFE_REG_UPDATE);
	writel(VFE_CAMIF_START, base + VFE_CAMIF_COMMAND);
}

static int v500_vfe_vote_fabric(struct device *dev, struct v500_vfe *vfe)
{
	unsigned long before = clk_get_rate(vfe->fabric);
	int ret;

	/* LG's snapshot peak is 1646542080 B/s on the 16-byte MMSS gateway. */
	if (before == INT_MAX) {
		ret = clk_set_rate(vfe->fabric, VFE_MIN_FABRIC_RATE);
		if (ret)
			return ret;
	}
	ret = clk_set_min_rate(vfe->fabric, VFE_MIN_FABRIC_RATE);
	if (ret)
		return ret;
	ret = clk_prepare_enable(vfe->fabric);
	if (ret) {
		clk_set_min_rate(vfe->fabric, 0);
		return ret;
	}
	ret = v500_fabric_vote(V500_VFE, 411635520U, 1646542080U);
	if (ret) {
		clk_disable_unprepare(vfe->fabric);
		clk_set_min_rate(vfe->fabric, 0);
		return ret;
	}
	dev_info_once(dev, "VFE active MM fabric rate %lu -> %lu Hz\n",
		      before, clk_get_rate(vfe->fabric));
	return 0;
}

static void v500_vfe_unvote_fabric(struct device *dev, struct v500_vfe *vfe)
{
	v500_fabric_vote(V500_VFE, 0, 0);
	clk_disable_unprepare(vfe->fabric);
	if (clk_set_min_rate(vfe->fabric, 0))
		dev_warn(dev, "failed to release the VFE MM fabric rate floor\n");
}

static void v500_vfe_restore_capture_rate(struct device *dev, struct v500_vfe *vfe)
{
	if (vfe->capture_nv21 && clk_set_rate(vfe->core, VFE_CLOCK_RATE))
		dev_warn(dev, "cannot restore nominal VFE rate %lu Hz\n", VFE_CLOCK_RATE);
}

static int v500_vfe_start_capture_mode(struct device *dev, u32 width, u32 height,
				       bool trace_sof, const struct v500_vfe_nv21_mode *nv21)
{
	struct v500_vfe *vfe = dev_get_drvdata(dev);
	u32 version, reset_status;
	unsigned int i;
	int ret;

	if (nv21 && !of_property_read_bool(dev->of_node, "lge,imx119-nv21"))
		return -EOPNOTSUPP;
	if (nv21 && (width != V500_FRONT_SENSOR_WIDTH || height != V500_FRONT_SENSOR_HEIGHT))
		return -EINVAL;
	if (width < 8 || width % 4 || width > 4096 || !height || height > 2160)
		return -EINVAL;
	mutex_lock(&vfe->lock);
	if (vfe->capture_broken) {
		ret = -EIO;
		goto unlock;
	}
	ret = pm_runtime_resume_and_get(dev);
	if (ret)
		goto unlock;
	vfe->capture_nv21 = !!nv21;
	if (nv21) {
		ret = clk_set_rate(vfe->core, VFE_FRONT_PIXEL_RATE);
		if (ret)
			goto power_off;
	}
	ret = v500_vfe_vote_fabric(dev, vfe);
	if (ret) {
		dev_err(dev, "VFE MM fabric vote failed: %d\n", ret);
		goto power_off;
	}
	version = readl(vfe->base + VFE_HW_VERSION);
	if (version != VFE33_HW_VERSION && (nv21 || version != VFE32_HW_VERSION)) {
		ret = -ENODEV;
		goto fabric_off;
	}
	ret = v500_vfe_reset(vfe, &reset_status);
	if (ret)
		goto fabric_off;
	vfe->capture_stride = nv21 ? nv21->width : ALIGN(width * 5 / 4, 16);
	vfe->capture_luma = nv21 ? (size_t)nv21->width * nv21->height : 0;
	vfe->capture_size = nv21 ? vfe->capture_luma + vfe->capture_luma / 2 :
				  (size_t)vfe->capture_stride * height;
	vfe->completed = 0;
	vfe->slots = 0;
	vfe->capture_domain = iommu_domain_alloc(dev->bus);
	if (!vfe->capture_domain) {
		ret = -ENODEV;
		goto fabric_off;
	}
	ret = iommu_attach_device(vfe->capture_domain, dev);
	if (ret) {
		iommu_domain_free(vfe->capture_domain);
		vfe->capture_domain = NULL;
		goto fabric_off;
	}
	for (i = 0; i < ARRAY_SIZE(vfe->buffers); i++) {
		ret = nv21 ? v500_vfe_prepare_nv21_buffer(dev, vfe, i) :
			      v500_vfe_prepare_buffer(dev, vfe, i);
		if (!ret && nv21)
			ret = v500_vfe_check_nv21_iova(dev, vfe, i);
		if (ret)
			goto release_buffers;
	}
	if (nv21) {
		ret = v500_vfe_prepare_nv21_irq(dev, vfe);
		if (ret)
			goto release_buffers;
		v500_vfe_start_irq(vfe);
		v500_vfe_program_nv21(dev, vfe, nv21);
	} else {
		v500_vfe_program_capture(vfe, width, height, trace_sof);
	}
	return 0;

release_buffers:
	v500_vfe_release_capture(dev, vfe);
fabric_off:
	v500_vfe_unvote_fabric(dev, vfe);
power_off:
	v500_vfe_restore_capture_rate(dev, vfe);
	pm_runtime_put_sync(dev);
unlock:
	mutex_unlock(&vfe->lock);
	return ret;
}

int v500_vfe_start_capture(struct device *dev, u32 width, u32 height, bool trace_sof)
{
	return v500_vfe_start_capture_mode(dev, width, height, trace_sof, NULL);
}
EXPORT_SYMBOL_GPL(v500_vfe_start_capture);

int v500_vfe_start_nv21_capture(struct device *dev, u32 width, u32 height,
				u32 out_width, u32 out_height)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(v500_vfe_front_nv21_modes); i++) {
		const struct v500_vfe_nv21_mode *mode = &v500_vfe_front_nv21_modes[i];

		if (mode->width == out_width && mode->height == out_height)
			return v500_vfe_start_capture_mode(dev, width, height, false, mode);
	}
	return -EINVAL;
}
EXPORT_SYMBOL_GPL(v500_vfe_start_nv21_capture);

static int v500_vfe_next_slot(struct device *dev, struct v500_vfe *vfe, unsigned int *slot)
{
	u32 status, errors;
	int ret;

	ret = readl_poll_timeout(vfe->base + VFE_IRQ_STATUS_0, status,
				 status & VFE_WM0_DONE, 200, 300000);
	errors = readl(vfe->base + VFE_IRQ_STATUS_1) & VFE_AXI_ERRORS;
	if (ret || errors) {
		dev_err(dev, "camera DMA irq0=%#x irq1=%#x CAMIF=%#x completed=%u\n",
			status, errors, readl(vfe->base + VFE_CAMIF_STATUS), vfe->completed);
		dev_err(dev, "VFE DMA readback: irq1=%#x fabric=%lu axi=%#x cfg=%#x xbar=%#x ping=%#x pong=%#x ub=%#x size=%#x buffer=%#x\n",
			readl(vfe->base + VFE_IRQ_STATUS_1), clk_get_rate(vfe->fabric),
			readl(vfe->base + VFE_AXI_STATUS), readl(vfe->base + VFE_WM0_ENABLE),
			readl(vfe->base + VFE_WM_XBAR), readl(vfe->base + VFE_WM0_PING),
			readl(vfe->base + VFE_WM0_PONG), readl(vfe->base + VFE_WM0_UB),
			readl(vfe->base + VFE_WM0_IMAGE_SIZE), readl(vfe->base + VFE_WM0_BUF_CONFIG));
		return ret ? ret : -EIO;
	}
	*slot = ~readl(vfe->base + VFE_WM_PING_PONG) & 1;
	vfe->slots |= BIT(*slot);
	vfe->completed++;
	writel(VFE_WM0_DONE, vfe->base + VFE_IRQ_CLEAR_0);
	writel(1, vfe->base + VFE_IRQ_COMMAND);
	return 0;
}

static int v500_vfe_next_nv21_slot(struct device *dev, struct v500_vfe *vfe,
			     unsigned int *slot, u64 *timestamp)
{
	struct v500_vfe_event event;
	unsigned long flags;

	if (!wait_event_timeout(vfe->irq_wait, v500_vfe_irq_pending(vfe) ||
				kthread_should_stop(),
				msecs_to_jiffies(1600)))
		return -ETIMEDOUT;
	if (kthread_should_stop())
		return -ECANCELED;

	spin_lock_irqsave(&vfe->irq_lock, flags);
	if (vfe->irq_lost) {
		spin_unlock_irqrestore(&vfe->irq_lock, flags);
		return -EOVERFLOW;
	}
	event = vfe->irq_queue[vfe->irq_read++ % VFE_EVENT_COUNT];
	spin_unlock_irqrestore(&vfe->irq_lock, flags);

	if (event.irq1 & VFE_NV21_AXI_ERRORS) {
		msm_iommu_v500_log_faults(vfe->capture_domain, 2, 0);
		if (event.irq1 & VFE_IRQ_VIOLATION)
			dev_err(dev, "VFE NV21 active violation=%#x\n", event.violation);
		dev_err(dev, "VFE NV21 DMA error: irq0=%#x irq1=%#x pp=%#x\n",
			event.irq0, event.irq1, event.ping_pong);
		return -EIO;
	}
	if (!(event.irq0 & VFE_PIX0_COMPOSITE_DONE) ||
	    ((event.ping_pong ^ (event.ping_pong >> 1)) & 1)) {
		dev_err(dev, "VFE NV21 inconsistent plane completion: irq0=%#x pp=%#x\n",
			event.irq0, event.ping_pong);
		return -EIO;
	}
	if (!event.sof_ns) {
		dev_err(dev, "VFE NV21 composite lacked one SOF and one IRQ per plane: irq0=%#x pp=%#x\n",
			event.irq0, event.ping_pong);
		return -EIO;
	}
	if (timestamp)
		*timestamp = event.sof_ns;
	*slot = ~event.ping_pong & 1;
	vfe->slots |= BIT(*slot);
	vfe->completed++;
	return 0;
}

int v500_vfe_wait_capture(struct device *dev, bool trace_sof)
{
	struct v500_vfe *vfe = dev_get_drvdata(dev);
	unsigned int slot;
	int ret = 0;

	while (vfe->completed < ARRAY_SIZE(vfe->buffers)) {
		ret = v500_vfe_next_slot(dev, vfe, &slot);
		if (ret)
			break;
	}
	if (trace_sof) {
		u32 irq0 = readl(vfe->base + VFE_IRQ_STATUS_0);

		dev_info(dev, "PIX0 RAW10 pattern: camif_sof=%u wm0_completed=%u irq0=%#x irq1=%#x camif=%#x\n",
			 !!(irq0 & VFE_CAMIF_SOF), vfe->completed, irq0,
			 readl(vfe->base + VFE_IRQ_STATUS_1),
			 readl(vfe->base + VFE_CAMIF_STATUS));
	}
	if (ret)
		return ret;
	return vfe->slots == GENMASK(1, 0) ? 0 : -EIO;
}
EXPORT_SYMBOL_GPL(v500_vfe_wait_capture);

static bool v500_vfe_nv21_slot_busy(struct v500_vfe *vfe, unsigned int slot)
{
	u32 pp = readl(vfe->base + VFE_WM_PING_PONG);

	return (pp & 1) == slot || ((pp >> 1) & 1) == slot;
}

int v500_vfe_copy_frame(struct device *dev, void *data, size_t size, u64 *timestamp)
{
	struct v500_vfe *vfe = dev_get_drvdata(dev);
	struct v500_vfe_buffer *buffer;
	unsigned int slot;
	int ret;

	if (data && size < vfe->capture_size)
		return -EINVAL;
	ret = vfe->capture_nv21 ? v500_vfe_next_nv21_slot(dev, vfe, &slot, timestamp) :
				  v500_vfe_next_slot(dev, vfe, &slot);
	if (ret || !data)
		return ret;
	if (vfe->capture_nv21) {
		if (v500_vfe_nv21_slot_busy(vfe, slot))
			return -EAGAIN;
	} else {
		*timestamp = ktime_get_ns();
	}
	buffer = &vfe->buffers[slot];
	dma_sync_sg_for_cpu(dev, buffer->table.sgl, buffer->table.orig_nents, DMA_BIDIRECTIONAL);
	invalidate_kernel_vmap_range(buffer->data, buffer->mapped);
	memcpy(data, buffer->data, vfe->capture_size);
	dma_sync_sg_for_device(dev, buffer->table.sgl, buffer->table.orig_nents, DMA_BIDIRECTIONAL);

	/* Discard a copy that crossed a write-master completion or overflow. */
	if (vfe->capture_nv21) {
		if (READ_ONCE(vfe->irq_errors) ||
		    (readl(vfe->base + VFE_IRQ_STATUS_1) & VFE_NV21_AXI_ERRORS))
			return -EIO;
		if (v500_vfe_nv21_slot_busy(vfe, slot) || v500_vfe_irq_pending(vfe))
			return -EAGAIN;
	} else if ((readl(vfe->base + VFE_IRQ_STATUS_0) & VFE_WM0_DONE) ||
		   !(slot ^ (readl(vfe->base + VFE_WM_PING_PONG) & 1))) {
		return -EAGAIN;
	}
	return 0;
}
EXPORT_SYMBOL_GPL(v500_vfe_copy_frame);

int v500_vfe_end_capture(struct device *dev, struct v500_vfe_frames *frames)
{
	struct v500_vfe *vfe = dev_get_drvdata(dev);
	unsigned int i;
	u32 status;
	int ret;

	writel(VFE_CAMIF_STOP, vfe->base + VFE_CAMIF_COMMAND);
	writel(0, vfe->base + VFE_WM0_ENABLE);
	if (vfe->capture_nv21)
		writel(0, vfe->base + VFE_WM0_ENABLE + VFE_NV21_WM_STRIDE);
	writel(0, vfe->base + VFE_IRQ_MASK_0);
	writel(0, vfe->base + VFE_IRQ_MASK_1);
	if (vfe->capture_nv21)
		disable_irq(vfe->irq);
	ret = v500_vfe_idle(vfe, &status);
	if (ret) {
		/* Keep the IOMMU and backing pages alive while AXI may own them. */
		dev_err(dev, "VFE AXI halt timed out, retaining DMA buffers until reboot\n");
		vfe->capture_broken = true;
		goto unlock;
	}
	if (frames) {
		frames->stride = vfe->capture_stride;
		frames->completed = vfe->completed;
		for (i = 0; i < ARRAY_SIZE(vfe->buffers); i++) {
			struct v500_vfe_buffer *buffer = &vfe->buffers[i];
			const u8 *data = buffer->data;
			size_t offset;

			dma_sync_sg_for_cpu(dev, buffer->table.sgl, buffer->table.orig_nents,
					   DMA_BIDIRECTIONAL);
			invalidate_kernel_vmap_range(buffer->data, PAGE_ALIGN(vfe->capture_size));
			frames->crc[i] = crc32_le(~0, data, vfe->capture_size) ^ ~0;
			for (offset = 0; offset < vfe->capture_size; offset++)
				frames->written[i] += data[offset] != buffer->sentinel;
		}
	}
	v500_vfe_release_capture(dev, vfe);
	v500_vfe_unvote_fabric(dev, vfe);
	v500_vfe_restore_capture_rate(dev, vfe);
	pm_runtime_put_sync(dev);
unlock:
	mutex_unlock(&vfe->lock);
	return ret;
}
EXPORT_SYMBOL_GPL(v500_vfe_end_capture);

static ssize_t hardware_state_show(struct device *dev,
				   struct device_attribute *attr, char *buf)
{
	struct v500_vfe *vfe = dev_get_drvdata(dev);
	u32 version, reset_status = 0, axi_status = 0;
	unsigned long rate;
	int ret, off_ret;

	mutex_lock(&vfe->lock);
	if (vfe->capture_broken) {
		ret = -EIO;
		goto unlock;
	}
	ret = pm_runtime_resume_and_get(dev);
	if (ret)
		goto unlock;

	version = readl(vfe->base + VFE_HW_VERSION);
	rate = clk_get_rate(vfe->core);
	if (version == VFE32_HW_VERSION || version == VFE33_HW_VERSION) {
		ret = v500_vfe_reset(vfe, &reset_status);
		if (!ret)
			ret = v500_vfe_idle(vfe, &axi_status);
	} else {
		ret = -ENODEV;
	}
	if (ret)
		dev_err(dev, "VFE %d: version=%#x reset=%#x axi=%#x clock=%lu\n",
			ret, version, reset_status, axi_status, rate);
	off_ret = pm_runtime_put_sync(dev);
	if (off_ret < 0 && !ret)
		ret = off_ret;
	if (!ret)
		ret = sysfs_emit(buf, "version=%#x reset_status=%#x axi_status=%#x core_hz=%lu\n",
				 version, reset_status, axi_status, rate);
unlock:
	mutex_unlock(&vfe->lock);
	return ret;
}
static DEVICE_ATTR_ADMIN_RO(hardware_state);

static struct attribute *v500_vfe_attrs[] = {
	&dev_attr_hardware_state.attr,
	NULL
};
ATTRIBUTE_GROUPS(v500_vfe);

static void v500_vfe_remove_domain(void *data)
{
	struct v500_vfe_domain *power = data;

	of_genpd_del_provider(power->dev->of_node);
	pm_genpd_remove(&power->domain);
}

static int v500_vfe_domain_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct platform_device *supplier;
	struct device_node *node;
	struct v500_vfe_domain *power;
	int ret;

	power = devm_kzalloc(dev, sizeof(*power), GFP_KERNEL);
	if (!power)
		return -ENOMEM;
	power->dev = dev;
	power->retain_memory = of_property_read_bool(dev->of_node, "lge,vfe-retain-memory");
	power->mmcc = syscon_regmap_lookup_by_phandle(dev->of_node, "qcom,mmcc");
	if (IS_ERR(power->mmcc))
		return dev_err_probe(dev, PTR_ERR(power->mmcc), "cannot access MMCC\n");
	node = of_parse_phandle(dev->of_node, "qcom,rpm", 0);
	if (!node)
		return -EINVAL;
	supplier = of_find_device_by_node(node);
	of_node_put(node);
	if (!supplier)
		return -EPROBE_DEFER;
	power->rpm = platform_get_drvdata(supplier);
	if (power->rpm && !device_link_add(dev, &supplier->dev, DL_FLAG_AUTOREMOVE_CONSUMER))
		power->rpm = NULL;
	put_device(&supplier->dev);
	if (!power->rpm)
		return -EPROBE_DEFER;

	power->access_clocks[0].id = "bus";
	power->access_clocks[1].id = "iface";
	power->access_clocks[2].id = "smmu";
	ret = devm_clk_bulk_get(dev, ARRAY_SIZE(power->access_clocks), power->access_clocks);
	if (ret)
		return dev_err_probe(dev, ret, "VFE access clocks unavailable\n");
	power->image_clocks[0].id = "core";
	power->image_clocks[1].id = "csi";
	ret = devm_clk_bulk_get(dev, ARRAY_SIZE(power->image_clocks), power->image_clocks);
	if (ret)
		return dev_err_probe(dev, ret, "VFE image clocks unavailable\n");
	power->source = devm_clk_get(dev, "source");
	if (IS_ERR(power->source))
		return dev_err_probe(dev, PTR_ERR(power->source), "VFE source clock unavailable\n");
	power->resets = devm_reset_control_array_get_exclusive(dev);
	if (IS_ERR(power->resets))
		return dev_err_probe(dev, PTR_ERR(power->resets), "VFE resets unavailable\n");

	power->domain.name = dev_name(dev);
	power->domain.power_on = v500_vfe_domain_on;
	power->domain.power_off = v500_vfe_domain_off;
	ret = pm_genpd_init(&power->domain, NULL, true);
	if (ret)
		return ret;
	ret = of_genpd_add_provider_simple(dev->of_node, &power->domain);
	if (ret) {
		pm_genpd_remove(&power->domain);
		return ret;
	}
	return devm_add_action_or_reset(dev, v500_vfe_remove_domain, power);
}

static int v500_vfe_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct v500_vfe *vfe;
	int ret;

	vfe = devm_kzalloc(dev, sizeof(*vfe), GFP_KERNEL);
	if (!vfe)
		return -ENOMEM;
	vfe->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(vfe->base))
		return PTR_ERR(vfe->base);
	vfe->core = devm_clk_get(dev, "core");
	if (IS_ERR(vfe->core))
		return dev_err_probe(dev, PTR_ERR(vfe->core), "VFE core clock unavailable\n");
	vfe->fabric = devm_clk_get(dev, "fabric");
	if (IS_ERR(vfe->fabric))
		return dev_err_probe(dev, PTR_ERR(vfe->fabric), "VFE MM fabric clock unavailable\n");
	mutex_init(&vfe->lock);
	if (of_property_read_bool(dev->of_node, "lge,imx119-nv21")) {
		vfe->irq = platform_get_irq(pdev, 0);
		if (vfe->irq < 0)
			return vfe->irq;
		spin_lock_init(&vfe->irq_lock);
		init_waitqueue_head(&vfe->irq_wait);
		ret = devm_request_irq(dev, vfe->irq, v500_vfe_irq, IRQF_NO_AUTOEN,
				       dev_name(dev), vfe);
		if (ret)
			return dev_err_probe(dev, ret, "VFE interrupt unavailable\n");
	}
	platform_set_drvdata(pdev, vfe);
	return devm_pm_runtime_enable(dev);
}

static const struct of_device_id v500_vfe_of_match[] = {
	{ .compatible = "qcom,apq8064-camera-vfe" },
	{ }
};
MODULE_DEVICE_TABLE(of, v500_vfe_of_match);

static struct platform_driver v500_vfe_driver = {
	.probe = v500_vfe_probe,
	.driver = {
		.name = "apq8064-camera-vfe",
		.of_match_table = v500_vfe_of_match,
		.dev_groups = v500_vfe_groups,
	},
};

static const struct of_device_id v500_vfe_domain_of_match[] = {
	{ .compatible = "qcom,apq8064-camera-power" },
	{ }
};
MODULE_DEVICE_TABLE(of, v500_vfe_domain_of_match);

static struct platform_driver v500_vfe_domain_driver = {
	.probe = v500_vfe_domain_probe,
	.driver = {
		.name = "apq8064-camera-power",
		.of_match_table = v500_vfe_domain_of_match,
	},
};

static struct platform_driver * const v500_vfe_drivers[] = {
	&v500_vfe_domain_driver,
	&v500_vfe_driver,
};

static int __init v500_vfe_init(void)
{
	return platform_register_drivers(v500_vfe_drivers, ARRAY_SIZE(v500_vfe_drivers));
}
module_init(v500_vfe_init);

static void __exit v500_vfe_exit(void)
{
	platform_unregister_drivers(v500_vfe_drivers, ARRAY_SIZE(v500_vfe_drivers));
}
module_exit(v500_vfe_exit);

MODULE_DESCRIPTION("Qualcomm APQ8064 camera video front end");
MODULE_LICENSE("GPL");
