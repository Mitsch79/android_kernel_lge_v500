// SPDX-License-Identifier: GPL-2.0-only
#include <linux/of.h>
#include <linux/soc/qcom/v500-fabric.h>
#include <linux/bitfield.h>
#include <linux/dma-mapping.h>
#include <linux/genalloc.h>
#include <linux/iopoll.h>
#include <linux/iommu.h>
#include <linux/mm.h>
#include <linux/msm_iommu_v500.h>
#include <linux/overflow.h>
#include <linux/platform_device.h>
#include <linux/pm_opp.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>
#include <media/videobuf2-dma-sg.h>

#include "s5p_mfc_common.h"
#include "s5p_mfc_ctrl.h"
#include "s5p_mfc_apq8064.h"
#include "regs-mfc.h"

#define APQ8064_MFC_AXI_OOO_READ 0x80004
#define APQ8064_MFC_AXI_OOO_WRITE 0x80008
#define APQ8064_MFC_AXI_CONTROL 0x80014
#define APQ8064_MFC_AXI_STATUS 0x80018
#define APQ8064_MFC_AXI_ERROR_A 0x8001c
#define APQ8064_MFC_AXI_ERROR_B 0x80020
#define APQ8064_MFC_AXI_ERROR_MID GENMASK(7, 4)
#define APQ8064_MFC_AXI_BURST 0x8003c
#define APQ8064_MFC_AXI_HALT BIT(0)
#define APQ8064_MFC_AXI_ACK GENMASK(1, 0)
#define APQ8064_MFC_AXI_RESET BIT(4)

#define APQ8064_MFC_720P_RATE 133330000UL
#define APQ8064_MFC_1080P_RATE 200000000UL
#define APQ8064_MFC_720P_MACROBLOCKS (80 * 45)

int s5p_mfc_apq8064_init_opp(struct device *dev)
{
	static const char * const clocks[] = { "core", NULL };
	static const char * const supplies[] = { "vdd", NULL };
	struct dev_pm_opp_config config = {
		.clk_names = clocks,
		.regulator_names = supplies,
	};
	int ret;

	ret = devm_pm_opp_set_config(dev, &config);
	if (ret < 0)
		return dev_err_probe(dev, ret, "cannot configure the VIDC clock and S3 supply\n");
	return devm_pm_opp_of_add_table(dev);
}

int s5p_mfc_apq8064_set_rate(struct s5p_mfc_dev *dev, unsigned long rate)
{
	struct device *device = &dev->plat_dev->dev;
	int ret;

	if (rate == dev->apq8064_rate)
		return 0;
	ret = v500_fabric_codec(max(rate, dev->apq8064_rate));
	if (ret)
		return ret;
	ret = dev_pm_opp_set_rate(device, rate);
	if (ret) {
		v500_fabric_codec(dev->apq8064_rate);
		return ret;
	}
	v500_fabric_codec(rate);
	dev->apq8064_rate = rate;
	if (rate)
		dev_dbg(device, "VIDC OPP %lu Hz\n", rate);
	return 0;
}

int s5p_mfc_apq8064_set_stream_rate(struct s5p_mfc_ctx *ctx)
{
	u64 macroblocks;
	unsigned long rate;

	if (!ctx->img_width || !ctx->img_height)
		return 0;
	macroblocks = (u64)DIV_ROUND_UP(ctx->img_width, 16) * DIV_ROUND_UP(ctx->img_height, 16);
	rate = macroblocks > APQ8064_MFC_720P_MACROBLOCKS ?
	       APQ8064_MFC_1080P_RATE : APQ8064_MFC_720P_RATE;
	/* Another stream can require the higher rate until the last open file closes. */
	if (rate <= ctx->dev->apq8064_rate)
		return 0;
	return s5p_mfc_apq8064_set_rate(ctx->dev, rate);
}

int s5p_mfc_apq8064_reset(struct s5p_mfc_dev *dev)
{
	u32 state;
	int ret;

	state = mfc_read(dev, S5P_FIMV_SW_RESET) & ~BIT(3);
	mfc_write(dev, state, S5P_FIMV_SW_RESET);
	state &= ~BIT(0);
	mfc_write(dev, state, S5P_FIMV_SW_RESET);
	state &= ~(BIT(2) | BIT(4));
	mfc_write(dev, state, S5P_FIMV_SW_RESET);
	usleep_range(1000, 2000);
	mfc_write(dev, 0, S5P_FIMV_SW_RESET);
	mfc_write(dev, 0x3fe, S5P_FIMV_SW_RESET);
	/* The wrapper needs its memory bases before its AXI reset handshake. */
	mfc_write(dev, dev->dma_base[BANK_L_CTX], S5P_FIMV_MC_DRAMBASE_ADR_A);
	mfc_write(dev, dev->dma_base[BANK_R_CTX], S5P_FIMV_MC_DRAMBASE_ADR_B);
	mfc_write(dev, 0xffff, S5P_FIMV_SI_RTN_CHID);
	mfc_write(dev, 1, APQ8064_MFC_AXI_OOO_READ);
	mfc_write(dev, 1, APQ8064_MFC_AXI_OOO_WRITE);
	mfc_write(dev, APQ8064_MFC_AXI_HALT, APQ8064_MFC_AXI_CONTROL);
	ret = readl_poll_timeout(dev->regs_base + APQ8064_MFC_AXI_STATUS, state,
				 (state & APQ8064_MFC_AXI_ACK) == APQ8064_MFC_AXI_ACK,
				 100, 50000);
	if (ret)
		return ret;
	mfc_write(dev, APQ8064_MFC_AXI_RESET, APQ8064_MFC_AXI_CONTROL);
	mfc_write(dev, 0, APQ8064_MFC_AXI_CONTROL);
	mfc_write(dev, 0x0808, APQ8064_MFC_AXI_BURST);
	mfc_write(dev, 0, S5P_FIMV_RISC_HOST_INT);
	return 0;
}

void s5p_mfc_apq8064_log_startup_fault(struct s5p_mfc_dev *dev)
{
	u32 error_a = mfc_read(dev, APQ8064_MFC_AXI_ERROR_A);
	u32 error_b = mfc_read(dev, APQ8064_MFC_AXI_ERROR_B);

	dev_err(&dev->plat_dev->dev,
		"VIDC firmware start: mailbox=%#x irq=%#x reset=%#x mem=%#x axi=%#x A=%#x B=%#x dram=%#x/%#x version=%#x\n",
		mfc_read(dev, S5P_FIMV_RISC2HOST_CMD), mfc_read(dev, S5P_FIMV_RISC_HOST_INT),
		mfc_read(dev, S5P_FIMV_SW_RESET), mfc_read(dev, S5P_FIMV_MC_STATUS),
		mfc_read(dev, APQ8064_MFC_AXI_STATUS), error_a, error_b,
		mfc_read(dev, S5P_FIMV_MC_DRAMBASE_ADR_A), mfc_read(dev, S5P_FIMV_MC_DRAMBASE_ADR_B),
		mfc_read(dev, S5P_FIMV_FW_VERSION));
	if (IS_REACHABLE(CONFIG_MSM_IOMMU) && dev->apq8064_domain)
		msm_iommu_v500_log_faults(dev->apq8064_domain,
					 FIELD_GET(APQ8064_MFC_AXI_ERROR_MID, error_a),
					 FIELD_GET(APQ8064_MFC_AXI_ERROR_MID, error_b));
}

static int apq8064_mfc_map_sg(struct s5p_mfc_dev *dev, struct sg_table *table,
			     dma_addr_t *iova, size_t *size)
{
	struct genpool_data_align align = { .align = BIT(MFC_BANK1_ALIGN_ORDER) };
	struct scatterlist *sg;
	size_t length = 0;
	ssize_t mapped;
	unsigned int i;

	for_each_sgtable_sg(table, sg, i) {
		if (!PAGE_ALIGNED(sg_phys(sg)) || !PAGE_ALIGNED(sg->length) ||
		    check_add_overflow(length, (size_t)sg->length, &length))
			return -EINVAL;
	}
	if (!length)
		return -EINVAL;

	*iova = gen_pool_alloc_algo(dev->apq8064_iova, length, gen_pool_first_fit_align, &align);
	if (!*iova)
		return -ENOMEM;
	mapped = iommu_map_sg(dev->apq8064_domain, *iova, table->sgl, table->orig_nents,
			      IOMMU_READ | IOMMU_WRITE);
	if (mapped < 0 || mapped != length) {
		if (mapped > 0)
			iommu_unmap(dev->apq8064_domain, *iova, mapped);
		gen_pool_free(dev->apq8064_iova, *iova, length);
		*iova = 0;
		return mapped < 0 ? mapped : -EIO;
	}
	*size = length;
	return 0;
}

static void apq8064_mfc_free_scratch_pages(struct sg_table *table)
{
	struct scatterlist *sg;
	unsigned int i;

	for_each_sgtable_sg(table, sg, i)
		if (sg_page(sg))
			__free_page(sg_page(sg));
	sg_free_table(table);
	kfree(table);
}

int s5p_mfc_apq8064_alloc_scratch(struct s5p_mfc_dev *dev,
				  struct s5p_mfc_priv_buf *buffer)
{
	struct device *dma_dev = &dev->plat_dev->dev;
	size_t size = PAGE_ALIGN(buffer->size);
	struct sg_table *table;
	struct scatterlist *sg;
	unsigned int i;
	int ret;

	if (!size)
		return -EINVAL;
	table = kzalloc(sizeof(*table), GFP_KERNEL);
	if (!table)
		return -ENOMEM;
	ret = sg_alloc_table(table, size >> PAGE_SHIFT, GFP_KERNEL);
	if (ret) {
		kfree(table);
		return ret;
	}

	/* The codec addresses these banks by IOVA and the CPU never maps them. */
	for_each_sgtable_sg(table, sg, i) {
		struct page *page = alloc_page(GFP_KERNEL | __GFP_ZERO);

		if (!page) {
			ret = -ENOMEM;
			goto free_pages;
		}
		sg_set_page(sg, page, PAGE_SIZE, 0);
	}
	ret = dma_map_sgtable(dma_dev, table, DMA_BIDIRECTIONAL, 0);
	if (ret)
		goto free_pages;
	ret = apq8064_mfc_map_sg(dev, table, &buffer->dma, &buffer->apq8064_mapped_size);
	if (ret) {
		dma_unmap_sgtable(dma_dev, table, DMA_BIDIRECTIONAL, 0);
		goto free_pages;
	}
	buffer->apq8064_scratch = table;
	dev_dbg(dma_dev, "VIDC scratch %zu bytes at IOVA %pad\n", size, &buffer->dma);
	return 0;

free_pages:
	apq8064_mfc_free_scratch_pages(table);
	return ret;
}

int s5p_mfc_apq8064_alloc_priv(struct s5p_mfc_dev *dev, struct s5p_mfc_priv_buf *buffer)
{
	struct device *dma_dev = &dev->plat_dev->dev;
	struct sg_table table;
	size_t size = PAGE_ALIGN(buffer->size);
	ssize_t mapped;
	int ret;

	if (!size)
		return -EINVAL;
	buffer->virt = dma_alloc_coherent(dma_dev, size, &buffer->apq8064_dma, GFP_KERNEL);
	if (!buffer->virt)
		return -ENOMEM;
	ret = dma_get_sgtable(dma_dev, &table, buffer->virt, buffer->apq8064_dma, size);
	if (ret)
		goto free_buffer;
	if (buffer == &dev->fw_buf) {
		buffer->dma = APQ8064_MFC_FIRMWARE_IOVA;
		mapped = iommu_map_sg(dev->apq8064_domain, buffer->dma, table.sgl,
				      table.orig_nents, IOMMU_READ | IOMMU_WRITE);
		if (mapped >= 0 && mapped != size) {
			if (mapped)
				iommu_unmap(dev->apq8064_domain, buffer->dma, mapped);
			mapped = -EIO;
		}
		ret = mapped < 0 ? mapped : 0;
		buffer->apq8064_mapped_size = ret ? 0 : size;
	} else {
		ret = apq8064_mfc_map_sg(dev, &table, &buffer->dma,
					 &buffer->apq8064_mapped_size);
	}
	sg_free_table(&table);
	if (!ret)
		return 0;

free_buffer:
	dma_free_coherent(dma_dev, size, buffer->virt, buffer->apq8064_dma);
	buffer->virt = NULL;
	buffer->dma = 0;
	return ret;
}

void s5p_mfc_apq8064_free_priv(struct s5p_mfc_dev *dev, struct s5p_mfc_priv_buf *buffer)
{
	struct device *dma_dev = &dev->plat_dev->dev;

	if (!buffer->virt && !buffer->apq8064_scratch)
		return;
	iommu_unmap(dev->apq8064_domain, buffer->dma, buffer->apq8064_mapped_size);
	if (buffer != &dev->fw_buf)
		gen_pool_free(dev->apq8064_iova, buffer->dma, buffer->apq8064_mapped_size);
	if (buffer->apq8064_scratch) {
		dma_unmap_sgtable(dma_dev, buffer->apq8064_scratch, DMA_BIDIRECTIONAL, 0);
		apq8064_mfc_free_scratch_pages(buffer->apq8064_scratch);
		buffer->apq8064_scratch = NULL;
	} else {
		dma_free_coherent(dma_dev, PAGE_ALIGN(buffer->size), buffer->virt, buffer->apq8064_dma);
	}
	buffer->virt = NULL;
	buffer->dma = 0;
	buffer->size = 0;
	buffer->apq8064_mapped_size = 0;
}

int s5p_mfc_apq8064_begin(struct s5p_mfc_dev *dev)
{
	struct device *device = &dev->plat_dev->dev;
	struct iommu_domain *domain;
	struct gen_pool *pool;
	int ret;

	pool = gen_pool_create(PAGE_SHIFT, -1);
	if (!pool)
		return -ENOMEM;
	ret = gen_pool_add(pool, SZ_16M, SZ_256M - SZ_16M, -1);
	if (ret)
		goto destroy_pool;
	domain = iommu_domain_alloc(device->bus);
	if (!domain) {
		ret = -ENODEV;
		goto destroy_pool;
	}
	ret = iommu_attach_device(domain, device);
	if (ret)
		goto free_domain;
	dev->apq8064_domain = domain;
	dev->apq8064_iova = pool;
	ret = s5p_mfc_alloc_firmware(dev);
	if (!ret)
		return 0;
	dev->apq8064_domain = NULL;
	dev->apq8064_iova = NULL;
	iommu_detach_device(domain, device);

free_domain:
	iommu_domain_free(domain);
destroy_pool:
	gen_pool_destroy(pool);
	return ret;
}

void s5p_mfc_apq8064_end(struct s5p_mfc_dev *dev)
{
	struct device *device = &dev->plat_dev->dev;

	if (!dev->apq8064_domain)
		return;
	s5p_mfc_release_firmware(dev);
	dev->fw_get_done = false;
	iommu_detach_device(dev->apq8064_domain, device);
	iommu_domain_free(dev->apq8064_domain);
	gen_pool_destroy(dev->apq8064_iova);
	dev->apq8064_domain = NULL;
	dev->apq8064_iova = NULL;
}

void s5p_mfc_apq8064_unmap_buffer(struct vb2_buffer *vb)
{
	struct s5p_mfc_apq8064_buffer *buffer = to_apq8064_buffer(vb);
	struct s5p_mfc_ctx *ctx = fh_to_ctx(vb->vb2_queue->drv_priv);
	unsigned int i;

	for (i = 0; i < vb->num_planes; i++) {
		if (!buffer->size[i])
			continue;
		iommu_unmap(ctx->dev->apq8064_domain, buffer->iova[i], buffer->size[i]);
		gen_pool_free(ctx->dev->apq8064_iova, buffer->iova[i], buffer->size[i]);
		buffer->size[i] = 0;
		buffer->iova[i] = 0;
	}
}

int s5p_mfc_apq8064_map_buffer(struct vb2_buffer *vb)
{
	struct s5p_mfc_apq8064_buffer *buffer = to_apq8064_buffer(vb);
	struct s5p_mfc_ctx *ctx = fh_to_ctx(vb->vb2_queue->drv_priv);
	unsigned int i;
	int ret;

	for (i = 0; i < vb->num_planes; i++) {
		struct sg_table *table = vb2_dma_sg_plane_desc(vb, i);

		if (!table) {
			s5p_mfc_apq8064_unmap_buffer(vb);
			return -EINVAL;
		}

		ret = apq8064_mfc_map_sg(ctx->dev, table, &buffer->iova[i], &buffer->size[i]);
		if (ret) {
			s5p_mfc_apq8064_unmap_buffer(vb);
			return ret;
		}
	}
	return 0;
}
