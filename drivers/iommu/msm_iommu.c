// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2010-2011, Code Aurora Forum. All rights reserved.
 *
 * Author: Stepan Moskovchenko <stepanm@codeaurora.org>
 */

#define pr_fmt(fmt)	KBUILD_MODNAME ": " fmt
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/platform_device.h>
#include <linux/errno.h>
#include <linux/io.h>
#include <linux/io-pgtable.h>
#include <linux/interrupt.h>
#include <linux/list.h>
#include <linux/spinlock.h>
#include <linux/slab.h>
#include <linux/soc/qcom/v500-footswitch.h>
#include <linux/iommu.h>
#include <linux/msm_iommu_v500.h>
#include <linux/clk.h>
#include <linux/err.h>

#include <asm/cacheflush.h>
#include <linux/sizes.h>

#include "msm_iommu_hw-8xxx.h"
#include "msm_iommu.h"

#define MRC(reg, processor, op1, crn, crm, op2)				\
__asm__ __volatile__ (							\
"   mrc   "   #processor "," #op1 ", %0,"  #crn "," #crm "," #op2 "\n"  \
: "=r" (reg))

/* bitmap of the page sizes currently supported */
#define MSM_IOMMU_PGSIZES	(SZ_4K | SZ_64K | SZ_1M | SZ_16M)

static DEFINE_SPINLOCK(msm_iommu_lock);
static LIST_HEAD(qcom_iommu_devices);
static struct iommu_ops msm_iommu_ops;

struct msm_priv {
	bool v500_gfx_bound;
	struct mutex attach_lock;
	struct list_head list_attached;
	struct iommu_domain domain;
	struct io_pgtable_cfg	cfg;
	struct io_pgtable_ops	*iop;
	spinlock_t		pgtlock; /* pagetable lock */
};

static struct msm_priv *to_msm_priv(struct iommu_domain *dom)
{
	return container_of(dom, struct msm_priv, domain);
}

static int msm_iommu_enable_hw(struct msm_iommu_dev *iommu)
{
	int ret;

	ret = clk_enable(iommu->pclk);
	if (ret)
		goto fail;

	if (iommu->clk) {
		ret = clk_enable(iommu->clk);
		if (ret)
			clk_disable(iommu->pclk);
	}
fail:
	return ret;
}

static void msm_iommu_disable_hw(struct msm_iommu_dev *iommu)
{
	if (iommu->clk)
		clk_disable(iommu->clk);
	clk_disable(iommu->pclk);
}

static DEFINE_SPINLOCK(v500_gfx_mmio_lock);
static DECLARE_RWSEM(v500_gfx_lifetime);

static void v500_mmio_put(struct msm_iommu_dev *iommu)
{
	unsigned long flags;
	spin_lock_irqsave(&v500_gfx_mmio_lock, flags);
	iommu->v500_users--;
	spin_unlock_irqrestore(&v500_gfx_mmio_lock, flags);
}

static int __enable_clocks(struct msm_iommu_dev *iommu)
{
	unsigned long flags;
	int ret;
	if (!iommu->v500_port)
		return msm_iommu_enable_hw(iommu);
	spin_lock_irqsave(&v500_gfx_mmio_lock, flags);
	if (iommu->v500_blocked) {
		spin_unlock_irqrestore(&v500_gfx_mmio_lock, flags);
		return -EBUSY;
	}
	iommu->v500_users++;
	spin_unlock_irqrestore(&v500_gfx_mmio_lock, flags);
	ret = msm_iommu_enable_hw(iommu);
	if (ret)
		v500_mmio_put(iommu);
	return ret;
}

static void __disable_clocks(struct msm_iommu_dev *iommu)
{
	msm_iommu_disable_hw(iommu);
	if (iommu->v500_port)
		v500_mmio_put(iommu);
}

static void msm_iommu_reset(void __iomem *base, int ncb)
{
	int ctx;

	SET_RPUE(base, 0);
	SET_RPUEIE(base, 0);
	SET_ESRRESTORE(base, 0);
	SET_TBE(base, 0);
	SET_CR(base, 0);
	SET_SPDMBE(base, 0);
	SET_TESTBUSCR(base, 0);
	SET_TLBRSW(base, 0);
	SET_GLOBAL_TLBIALL(base, 0);
	SET_RPU_ACR(base, 0);
	SET_TLBLKCRWE(base, 1);

	for (ctx = 0; ctx < ncb; ctx++) {
		SET_BPRCOSH(base, ctx, 0);
		SET_BPRCISH(base, ctx, 0);
		SET_BPRCNSH(base, ctx, 0);
		SET_BPSHCFG(base, ctx, 0);
		SET_BPMTCFG(base, ctx, 0);
		SET_ACTLR(base, ctx, 0);
		SET_SCTLR(base, ctx, 0);
		SET_FSRRESTORE(base, ctx, 0);
		SET_TTBR0(base, ctx, 0);
		SET_TTBR1(base, ctx, 0);
		SET_TTBCR(base, ctx, 0);
		SET_BFBCR(base, ctx, 0);
		SET_PAR(base, ctx, 0);
		SET_FAR(base, ctx, 0);
		SET_CTX_TLBIALL(base, ctx, 0);
		SET_TLBFLPTER(base, ctx, 0);
		SET_TLBSLPTER(base, ctx, 0);
		SET_TLBLKCR(base, ctx, 0);
		SET_CONTEXTIDR(base, ctx, 0);
	}
}

static void __flush_iotlb(void *cookie)
{
	struct msm_priv *priv = cookie;
	struct msm_iommu_dev *iommu = NULL;
	struct msm_iommu_ctx_dev *master;
	int ret = 0;

	list_for_each_entry(iommu, &priv->list_attached, dom_node) {
		ret = __enable_clocks(iommu);
		if (ret)
			goto fail;

		list_for_each_entry(master, &iommu->ctx_list, list) {
			if (master->num >= 0)
				SET_CTX_TLBIALL(iommu->base, master->num, 0);
		}

		__disable_clocks(iommu);
	}
fail:
	return;
}

static void __flush_iotlb_range(unsigned long iova, size_t size,
				size_t granule, bool leaf, void *cookie)
{
	struct msm_priv *priv = cookie;
	struct msm_iommu_dev *iommu = NULL;
	struct msm_iommu_ctx_dev *master;
	int ret = 0;

	list_for_each_entry(iommu, &priv->list_attached, dom_node) {
		ret = __enable_clocks(iommu);
		if (ret)
			goto fail;

		list_for_each_entry(master, &iommu->ctx_list, list) {
			u32 asid;
			size_t offset;

			if (master->num < 0)
				continue;
			asid = GET_CONTEXTIDR_ASID(iommu->base, master->num);

			for (offset = 0; offset < size; offset += granule)
				SET_TLBIVA(iommu->base, master->num,
					   ((iova + offset) & TLBIVA_VA) | asid);
		}

		__disable_clocks(iommu);
	}

fail:
	return;
}

static void __flush_iotlb_walk(unsigned long iova, size_t size,
			       size_t granule, void *cookie)
{
	__flush_iotlb_range(iova, size, granule, false, cookie);
}

static void __flush_iotlb_page(struct iommu_iotlb_gather *gather,
			       unsigned long iova, size_t granule, void *cookie)
{
	__flush_iotlb_range(iova, granule, granule, true, cookie);
}

static const struct iommu_flush_ops msm_iommu_flush_ops = {
	.tlb_flush_all = __flush_iotlb,
	.tlb_flush_walk = __flush_iotlb_walk,
	.tlb_add_page = __flush_iotlb_page,
};

static int msm_iommu_alloc_ctx(unsigned long *map, int start, int end)
{
	int idx;

	do {
		idx = find_next_zero_bit(map, end, start);
		if (idx == end)
			return -ENOSPC;
	} while (test_and_set_bit(idx, map));

	return idx;
}

static void msm_iommu_free_ctx(unsigned long *map, int idx)
{
	clear_bit(idx, map);
}

static void config_mids(struct msm_iommu_dev *iommu,
			struct msm_iommu_ctx_dev *master)
{
	int mid, ctx, i;

	for (i = 0; i < master->num_mids; i++) {
		mid = master->mids[i];
		ctx = iommu->v500_guard ? mid / 16 : master->num;

		SET_M2VCBR_N(iommu->base, mid, 0);
		SET_CBACR_N(iommu->base, ctx, 0);

		/* Set VMID = 0 */
		SET_VMID(iommu->base, mid, 0);

		/* Set the context number for that MID to this context */
		SET_CBNDX(iommu->base, mid, ctx);

		/* Set MID associated with this context bank to 0*/
		SET_CBVMID(iommu->base, ctx, 0);

		/* Set the ASID for TLB tagging for this context */
		SET_CONTEXTIDR_ASID(iommu->base, ctx, ctx);

		/* Set security bit override to be Non-secure */
		SET_NSCFG(iommu->base, mid, 3);
	}
}

static void __reset_context(void __iomem *base, int ctx)
{
	SET_BPRCOSH(base, ctx, 0);
	SET_BPRCISH(base, ctx, 0);
	SET_BPRCNSH(base, ctx, 0);
	SET_BPSHCFG(base, ctx, 0);
	SET_BPMTCFG(base, ctx, 0);
	SET_ACTLR(base, ctx, 0);
	SET_SCTLR(base, ctx, 0);
	SET_FSRRESTORE(base, ctx, 0);
	SET_TTBR0(base, ctx, 0);
	SET_TTBR1(base, ctx, 0);
	SET_TTBCR(base, ctx, 0);
	SET_BFBCR(base, ctx, 0);
	SET_PAR(base, ctx, 0);
	SET_FAR(base, ctx, 0);
	SET_CTX_TLBIALL(base, ctx, 0);
	SET_TLBFLPTER(base, ctx, 0);
	SET_TLBSLPTER(base, ctx, 0);
	SET_TLBLKCR(base, ctx, 0);
}

static void __program_context(void __iomem *base, int ctx,
			      struct msm_priv *priv, unsigned int irq_index)
{
	__reset_context(base, ctx);

	/* Turn on TEX Remap */
	SET_TRE(base, ctx, 1);
	SET_AFE(base, ctx, 1);

	/* Set up HTW mode */
	/* TLB miss configuration: perform HTW on miss */
	SET_TLBMCFG(base, ctx, 0x3);

	/* V2P configuration: HTW for access */
	SET_V2PCFG(base, ctx, 0x3);

	SET_TTBCR(base, ctx, priv->cfg.arm_v7s_cfg.tcr);
	SET_TTBR0(base, ctx, priv->cfg.arm_v7s_cfg.ttbr);
	SET_TTBR1(base, ctx, 0);

	/* Set prrr and nmrr */
	SET_PRRR(base, ctx, priv->cfg.arm_v7s_cfg.prrr);
	SET_NMRR(base, ctx, priv->cfg.arm_v7s_cfg.nmrr);

	/* Invalidate the TLB for this context */
	SET_CTX_TLBIALL(base, ctx, 0);

	SET_IRPTNDX(base, ctx, irq_index);

	/* Enable context fault interrupt */
	SET_CFEIE(base, ctx, 1);

	/* Stall access on a context fault and let the handler deal with it */
	SET_CFCFG(base, ctx, 1);

	/* Redirect all cacheable requests to L2 slave port. */
	SET_RCISH(base, ctx, 1);
	SET_RCOSH(base, ctx, 1);
	SET_RCNSH(base, ctx, 1);

	/* Turn on BFB prefetch */
	SET_BFBDFE(base, ctx, 1);

	/* Enable the MMU */
	SET_M(base, ctx, 1);
}

struct v500_gfx_bank {
	struct msm_iommu_dev *iommu;
	struct msm_iommu_ctx_dev *master;
	u32 idr, cr, sctlr, actlr, bfbcr, contextidr, cbacr, routing[32];
};

static struct v500_gfx_bank v500_banks[2];
static struct msm_priv *v500_gfx_domain;
static unsigned long v500_ring_iova;
static phys_addr_t v500_ring_phys;

/* LG's two clocks are on here, the GPU is quiescent and both IOMMU IRQs
 * are masked. On this board the normal (nonsecure) global aperture reads
 * zero even across a successful KGSL rail cycle. Its two context banks,
 * page-table bases, faults and translation requests are directly visible.
 */
static int v500_lg_walkers(struct v500_gfx_bank *bank, bool restore)
{
	struct msm_iommu_dev *iommu = bank->iommu;
	struct msm_priv *domains[] = { v500_gfx_domain, iommu->v500_guard };
	void __iomem *base = iommu->base;
	int cb, i, ret;
	u32 par;
	phys_addr_t phys;
	const char *reason = "global aperture";

	ret = msm_iommu_enable_hw(iommu);
	if (ret)
		return ret;
	ret = -EIO;
	if (GET_IDR(base) || GET_CR(base) || GET_RPU_ACR(base) || GET_ESR(base) ||
	    GET_CBACR_N(base, 0) || GET_CBACR_N(base, 1) || iommu->v500_context_fault)
		goto out;
	for (i = 0; i < 32; i++)
		if (bank->master->mids[i] != i || GET_M2VCBR_N(base, i))
			goto out;
	reason = "unowned bank";
	if (GET_SCTLR(base, 2) || GET_FSR(base, 2) ||
	    GET_TTBR0(base, 2) || GET_TTBR1(base, 2))
		goto out;
	reason = "distinct page tables";
	if (domains[0]->cfg.arm_v7s_cfg.ttbr == domains[1]->cfg.arm_v7s_cfg.ttbr)
		goto out;
	for (cb = 0; cb < ARRAY_SIZE(domains); cb++) {
		struct io_pgtable_cfg *cfg = &domains[cb]->cfg;

		/* Check for a real fault before reinitializing any context. */
		reason = cb ? "guard fault" : "GPU fault";
		if (GET_FSR(base, cb))
			goto out;
		if (restore)
			__program_context(base, cb, domains[cb], 1);
		reason = cb ? "guard configuration" : "GPU configuration";
		if (!GET_M(base, cb) || GET_TTBR0(base, cb) != cfg->arm_v7s_cfg.ttbr ||
		    GET_TTBR1(base, cb) || GET_TTBCR(base, cb) != cfg->arm_v7s_cfg.tcr ||
		    GET_PRRR(base, cb) != cfg->arm_v7s_cfg.prrr ||
		    GET_NMRR(base, cb) != cfg->arm_v7s_cfg.nmrr ||
		    GET_V2PCFG(base, cb) != 3 || GET_TLBMCFG(base, cb) != 3)
			goto out;
		SET_CTX_TLBIALL(base, cb, 0);
		SET_V2PPR(base, cb, v500_ring_iova & V2Pxx_VA);
		par = GET_PAR(base, cb);
		if (cb == 0) {
			reason = "GPU ring translation";
			phys = par & PAR_NOFAULT_SS ?
				(par & 0xff000000) | (v500_ring_iova & 0xffffff) :
				(par & PAGE_MASK) | (v500_ring_iova & ~PAGE_MASK);
			if ((par & FAULT) || phys != v500_ring_phys)
				goto out;
		} else {
			/* The separately allocated, empty page table cannot translate
			 * any address. A failing context request only writes PAR.
			 */
			reason = "guard translation";
			if ((par & (FAULT | FAULT_TF)) != (FAULT | FAULT_TF) ||
			    GET_FSR(base, cb))
				goto out;
		}
	}
	dev_info(iommu->dev,
		 "V500 GFX LG %s cb0=ring cb1=blocked cb2=unused routes=LG-0/32\n",
		 restore ? "restore" : "capture");
	ret = 0;
out:
	if (ret)
		dev_info(iommu->dev, "V500 GFX LG %s failed: %s\n",
			 restore ? "restore" : "capture", reason);
	msm_iommu_disable_hw(iommu);
	return ret;
}

/* GPU DMA is parked. Both IOMMU fault IRQs and all ordinary MMIO users
 * are excluded. Read back the exact live routes and both page-table walkers.
 */
static int v500_check_bank(struct v500_gfx_bank *bank, bool restore)
{
	struct msm_iommu_dev *iommu = bank->iommu;
	struct msm_iommu_ctx_dev *master = bank->master;
	struct io_pgtable_cfg *cfg = &v500_gfx_domain->cfg;
	struct v500_gfx_bank readback = { .iommu = iommu, .master = master };
	void __iomem *base = iommu->base;
	int c = master->num, i, ret;
	u32 par, pa, expected_route, valid_routes = 0;
	const char *phase = restore ? "restore" : "capture";

	/* Read each value only once. Report the exact first failed comparison,
	 * together with the visibility of the global aperture on this master.
	 */
#define V500_CHECK(reg, idx, actual, expected) do {			\
	u32 got_ = (actual), want_ = (expected);				\
	if (got_ != want_) {						\
		dev_info(iommu->dev,					\
			 "V500 GFX IOMMU %s cb=%d %s[%d]=%#x expected=%#x idr=%#x cr=%#x routes=%u/32\n", \
			 phase, c, reg, idx, got_, want_, readback.idr,	\
			 readback.cr, valid_routes);			\
		goto out;						\
	}								\
} while (0)

	if (iommu->v500_guard)
		return v500_lg_walkers(bank, restore);
	ret = msm_iommu_enable_hw(iommu);
	if (ret) {
		dev_info(iommu->dev, "V500 GFX IOMMU %s clocks=%d\n", phase, ret);
		return ret;
	}
	ret = -EIO;
	if (restore) {
		SET_CR(base, TLBLKCRWE);
		SET_GLOBAL_TLBIALL(base, 0);
		config_mids(iommu, master);
		__program_context(base, c, v500_gfx_domain, 0);
	}
	readback.idr = GET_IDR(base);
	readback.cr = GET_CR(base);
	readback.sctlr = GET_SCTLR(base, c);
	readback.actlr = GET_ACTLR(base, c);
	readback.bfbcr = GET_BFBCR(base, c);
	readback.contextidr = GET_CONTEXTIDR(base, c);
	readback.cbacr = GET_CBACR_N(base, c);
	expected_route = (c << CBNDX_SHIFT) | (3 << NSCFG_SHIFT);
	for (i = 0; i < ARRAY_SIZE(readback.routing); i++) {
		readback.routing[i] = GET_M2VCBR_N(base, i);
		if ((readback.routing[i] & (NSCFG | VMID | CBNDX)) == expected_route)
			valid_routes++;
	}

	/* A working context-bank page walk is independently observable even
	 * when the master does not expose the global stream routing window.
	 */
	V500_CHECK("ESR", 0, GET_ESR(base), 0);
	V500_CHECK("FSR", c, GET_FSR(base, c), 0);
	V500_CHECK("SCTLR.M", c, readback.sctlr & M, M);
	V500_CHECK("TTBR0", c, GET_TTBR0(base, c), cfg->arm_v7s_cfg.ttbr);
	V500_CHECK("TTBR1", c, GET_TTBR1(base, c), 0);
	V500_CHECK("TTBCR", c, GET_TTBCR(base, c), cfg->arm_v7s_cfg.tcr);
	V500_CHECK("PRRR", c, GET_PRRR(base, c), cfg->arm_v7s_cfg.prrr);
	V500_CHECK("NMRR", c, GET_NMRR(base, c), cfg->arm_v7s_cfg.nmrr);
	for (i = 0; i < iommu->ncb; i++) {
		if (i == c)
			continue;
		V500_CHECK("unused.SCTLR", i, GET_SCTLR(base, i), 0);
		V500_CHECK("unused.FSR", i, GET_FSR(base, i), 0);
		V500_CHECK("unused.TTBR0", i, GET_TTBR0(base, i), 0);
		V500_CHECK("unused.TTBR1", i, GET_TTBR1(base, i), 0);
	}
	SET_CTX_TLBIALL(base, c, 0);
	SET_V2PPR(base, c, v500_ring_iova & V2Pxx_VA);
	par = GET_PAR(base, c);
	V500_CHECK("PAR.fault", c, par & FAULT, 0);
	pa = (par & PAR_NOFAULT_SS) ?
		(par & 0xff000000) | (v500_ring_iova & 0xffffff) :
		(par & PAGE_MASK) | (v500_ring_iova & ~PAGE_MASK);
	V500_CHECK("ring.PA", c, pa, v500_ring_phys);
	dev_info(iommu->dev, "V500 GFX IOMMU %s cb=%d ring-translation=1 idr=%#x cr=%#x mid0=%#x routes=%u/32\n",
		 phase, c, readback.idr, readback.cr, readback.routing[0], valid_routes);

	V500_CHECK("CR", 0, readback.cr, TLBLKCRWE);
	V500_CHECK("RPU_ACR", 0, GET_RPU_ACR(base), 0);
	V500_CHECK("TESTBUSCR", 0, GET_TESTBUSCR(base), 0);
	for (i = 0; i < ARRAY_SIZE(readback.routing); i++) {
		V500_CHECK("DT.MID", i, master->mids[i], i);
		V500_CHECK("M2VCBR", i, readback.routing[i] & (NSCFG | VMID | CBNDX),
			   expected_route);
		if (restore)
			V500_CHECK("saved.M2VCBR", i, readback.routing[i], bank->routing[i]);
	}
	if (restore) {
		V500_CHECK("saved.IDR", 0, readback.idr, bank->idr);
		V500_CHECK("saved.SCTLR", c, readback.sctlr, bank->sctlr);
		V500_CHECK("saved.ACTLR", c, readback.actlr, bank->actlr);
		V500_CHECK("saved.BFBCR", c, readback.bfbcr, bank->bfbcr);
		V500_CHECK("saved.CONTEXTIDR", c, readback.contextidr, bank->contextidr);
		V500_CHECK("saved.CBACR", c, readback.cbacr, bank->cbacr);
	} else {
		*bank = readback;
	}
	ret = 0;
out:
	msm_iommu_disable_hw(iommu);
	return ret;
#undef V500_CHECK
}

static void v500_gfx_open(void)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(v500_banks); i++)
		enable_irq(v500_banks[i].iommu->irq);
	v500_gfx_domain = NULL;
	up_read_non_owner(&v500_gfx_lifetime);
}

/* The matched DT is fixed and the bound GPU/device PM callbacks exclude
 * component teardown. Hold the driver/device context for the full sleep.
 */
int v500_gpu_iommu_park(struct device *dev, unsigned long ring_iova)
{
	struct iommu_domain *domain;
	struct msm_iommu_dev *iommu;
	struct msm_iommu_ctx_dev *master;
	struct msm_priv *priv;
	unsigned long flags;
	int slot, i, ret = -EBUSY;

	if (v500_gfx_domain || !ring_iova || !of_machine_is_compatible("lg,v500"))
		return -ENODEV;
	down_read_non_owner(&v500_gfx_lifetime);
	domain = iommu_get_domain_for_dev(dev);
	if (!domain || domain->ops != msm_iommu_ops.default_domain_ops ||
	    !to_msm_priv(domain)->v500_gfx_bound) {
		up_read_non_owner(&v500_gfx_lifetime);
		return -ENODEV;
	}
	priv = to_msm_priv(domain);
	memset(v500_banks, 0, sizeof(v500_banks));
	spin_lock_irqsave(&msm_iommu_lock, flags);
	list_for_each_entry(iommu, &priv->list_attached, dom_node) {
		slot = iommu->v500_port - 1;
		if (slot < 0 || slot >= ARRAY_SIZE(v500_banks) || v500_banks[slot].iommu ||
		    iommu->ncb != 3 || !list_is_singular(&iommu->ctx_list))
			goto unlock;
		master = list_first_entry(&iommu->ctx_list, struct msm_iommu_ctx_dev, list);
		if (master->of_node != dev->of_node || master->num != 0 ||
		    master->num_mids != 32 ||
		    bitmap_weight(iommu->context_map, iommu->ncb) != (iommu->v500_guard ? 2 : 1) ||
		    (iommu->v500_guard && !test_bit(1, iommu->context_map)) ||
		    !test_bit(master->num, iommu->context_map))
			goto unlock;
		v500_banks[slot].iommu = iommu;
		v500_banks[slot].master = master;
	}
	if (!v500_banks[0].iommu || !v500_banks[1].iommu)
		goto unlock;
	spin_lock(&v500_gfx_mmio_lock);
	if (!v500_banks[0].iommu->v500_users && !v500_banks[1].iommu->v500_users) {
		v500_banks[0].iommu->v500_blocked = true;
		v500_banks[1].iommu->v500_blocked = true;
		ret = 0;
	}
	spin_unlock(&v500_gfx_mmio_lock);
unlock:
	spin_unlock_irqrestore(&msm_iommu_lock, flags);
	if (ret) {
		up_read_non_owner(&v500_gfx_lifetime);
		return ret;
	}
	for (i = 0; i < ARRAY_SIZE(v500_banks); i++)
		disable_irq(v500_banks[i].iommu->irq);
	v500_gfx_domain = priv;
	v500_ring_iova = ring_iova;
	spin_lock_irqsave(&priv->pgtlock, flags);
	v500_ring_phys = priv->iop->iova_to_phys(priv->iop, ring_iova);
	spin_unlock_irqrestore(&priv->pgtlock, flags);
	ret = -EFAULT;
	if (v500_ring_phys) {
		ret = 0;
		for (i = 0; i < ARRAY_SIZE(v500_banks); i++) {
			int status = v500_check_bank(&v500_banks[i], false);

			if (status && !ret)
				ret = status;
		}
	}
	if (!ret) {
		/* Exercise the actual cold restore while the island is still on.
		 * Keep a failed restore isolated, without issuing an RPM bus halt.
		 */
		for (i = 0; i < ARRAY_SIZE(v500_banks); i++)
			if (v500_check_bank(&v500_banks[i], true))
				return -EUCLEAN;
	} else {
		/* A parallel page-table update may have deferred an invalidate. */
		spin_lock_irqsave(&priv->pgtlock, flags);
		for (i = 0; i < ARRAY_SIZE(v500_banks); i++) {
			iommu = v500_banks[i].iommu;
			if (msm_iommu_enable_hw(iommu)) {
				spin_unlock_irqrestore(&priv->pgtlock, flags);
				return -EUCLEAN;
			}
			SET_CTX_TLBIALL(iommu->base, v500_banks[i].master->num, 0);
			msm_iommu_disable_hw(iommu);
		}
		spin_lock(&v500_gfx_mmio_lock);
		for (i = 0; i < ARRAY_SIZE(v500_banks); i++)
			v500_banks[i].iommu->v500_blocked = false;
		spin_unlock(&v500_gfx_mmio_lock);
		spin_unlock_irqrestore(&priv->pgtlock, flags);
		v500_gfx_open();
	}
	return ret;
}
EXPORT_SYMBOL_GPL(v500_gpu_iommu_park);

int v500_gpu_iommu_resume(void)
{
	struct msm_priv *priv = v500_gfx_domain;
	unsigned long flags;
	int i, ret;

	if (!priv)
		return -EINVAL;
	/* All writes to this page table serialize with pgtlock. Resume every
	 * walker and flush the complete TLB before releasing the MMIO gate.
	 */
	spin_lock_irqsave(&priv->pgtlock, flags);
	for (i = 0; i < ARRAY_SIZE(v500_banks); i++) {
		ret = v500_check_bank(&v500_banks[i], true);
		if (ret)
			break;
	}
	if (!ret) {
		spin_lock(&v500_gfx_mmio_lock);
		for (i = 0; i < ARRAY_SIZE(v500_banks); i++)
			v500_banks[i].iommu->v500_blocked = false;
		spin_unlock(&v500_gfx_mmio_lock);
	}
	spin_unlock_irqrestore(&priv->pgtlock, flags);
	if (!ret)
		v500_gfx_open();
	return ret;
}
EXPORT_SYMBOL_GPL(v500_gpu_iommu_resume);


static struct iommu_domain *msm_iommu_domain_alloc(unsigned type)
{
	struct msm_priv *priv;

	if (type != IOMMU_DOMAIN_UNMANAGED)
		return NULL;

	priv = kzalloc(sizeof(*priv), GFP_KERNEL);
	if (!priv)
		goto fail_nomem;

	INIT_LIST_HEAD(&priv->list_attached);
	mutex_init(&priv->attach_lock);

	priv->domain.geometry.aperture_start = 0;
	priv->domain.geometry.aperture_end   = (1ULL << 32) - 1;
	priv->domain.geometry.force_aperture = true;

	return &priv->domain;

fail_nomem:
	kfree(priv);
	return NULL;
}

static void msm_iommu_free_unlocked(struct iommu_domain *domain)
{
	struct msm_priv *priv;
	unsigned long flags;

	spin_lock_irqsave(&msm_iommu_lock, flags);
	priv = to_msm_priv(domain);
	kfree(priv);
	spin_unlock_irqrestore(&msm_iommu_lock, flags);
}

static void msm_iommu_domain_free(struct iommu_domain *domain)
{
	bool linked = to_msm_priv(domain)->v500_gfx_bound;
	if (linked)
		down_write(&v500_gfx_lifetime);
	msm_iommu_free_unlocked(domain);
	if (linked)
		up_write(&v500_gfx_lifetime);
}

static int msm_iommu_domain_config(struct msm_priv *priv,
				   struct msm_iommu_dev *iommu)
{
	spin_lock_init(&priv->pgtlock);

	priv->cfg = (struct io_pgtable_cfg) {
		.pgsize_bitmap = msm_iommu_ops.pgsize_bitmap,
		.ias = 32,
		.oas = 32,
		.tlb = &msm_iommu_flush_ops,
		.iommu_dev = iommu->dev,
	};

	priv->iop = alloc_io_pgtable_ops(ARM_V7S, &priv->cfg, priv);
	if (!priv->iop) {
		dev_err(iommu->dev, "Failed to allocate pgtable\n");
		return -EINVAL;
	}

	/*
	 * V500 VFE noncacheable DMA is inner-shareable. ARMv7s uses
	 * TEX=1 and C=B=0 for this memory type (TEX remap class 4).
	 */
	if (of_property_read_bool(iommu->dev->of_node, "lge,vfe-nc-inner-shareable"))
		priv->cfg.arm_v7s_cfg.prrr |= BIT(24 + 4);

	msm_iommu_ops.pgsize_bitmap = priv->cfg.pgsize_bitmap;

	return 0;
}

/* Must be called under msm_iommu_lock */
static struct msm_iommu_dev *find_iommu_for_dev(struct device *dev)
{
	struct msm_iommu_dev *iommu, *ret = NULL;
	struct msm_iommu_ctx_dev *master;

	list_for_each_entry(iommu, &qcom_iommu_devices, dev_node) {
		master = list_first_entry_or_null(&iommu->ctx_list,
						  struct msm_iommu_ctx_dev,
						  list);
		if (master && master->of_node == dev->of_node) {
			ret = iommu;
			break;
		}
	}

	return ret;
}

static struct iommu_device *msm_iommu_probe_device(struct device *dev)
{
	struct msm_iommu_dev *iommu;
	unsigned long flags;

	spin_lock_irqsave(&msm_iommu_lock, flags);
	iommu = find_iommu_for_dev(dev);
	spin_unlock_irqrestore(&msm_iommu_lock, flags);

	if (!iommu)
		return ERR_PTR(-ENODEV);

	return &iommu->iommu;
}

static void msm_iommu_clear_contexts(struct msm_iommu_dev *iommu, bool clocked)
{
	struct msm_iommu_ctx_dev *master;

	list_for_each_entry(master, &iommu->ctx_list, list) {
		if (master->num < 0)
			continue;
		if (clocked)
			__reset_context(iommu->base, master->num);
		msm_iommu_free_ctx(iommu->context_map, master->num);
		master->num = -1;
	}
}

static void msm_iommu_release_contexts(struct list_head *attached)
{
	struct msm_iommu_dev *iommu, *next;

	list_for_each_entry_safe(iommu, next, attached, dom_node) {
		bool clocked = !__enable_clocks(iommu);

		if (!clocked)
			dev_err(iommu->dev, "failed to clock IOMMU while detaching\n");
		msm_iommu_clear_contexts(iommu, clocked);
		if (clocked)
			__disable_clocks(iommu);
		list_del_init(&iommu->dom_node);
	}
}

static int msm_iommu_program_contexts(struct msm_iommu_dev *iommu,
				    struct msm_priv *priv, struct list_head *added)
{
	struct msm_iommu_ctx_dev *master;
	int ret, start, end;

	ret = __enable_clocks(iommu);
	if (ret)
		return ret;

	list_for_each_entry(master, &iommu->ctx_list, list) {
		if (!master->num_mids)
			continue;
		start = master->requested_bank >= 0 ? master->requested_bank : 0;
		end = master->requested_bank >= 0 ? master->requested_bank + 1 : iommu->ncb;
		ret = msm_iommu_alloc_ctx(iommu->context_map, start, end);
		if (ret < 0)
			goto rollback;
		master->num = ret;
		if (iommu->v500_guard)
			__program_context(iommu->base, 1, iommu->v500_guard, 1);
		config_mids(iommu, master);
		__program_context(iommu->base, master->num, priv, iommu->v500_guard ? 1 : 0);
	}
	__disable_clocks(iommu);
	list_add(&iommu->dom_node, added);
	return 0;

rollback:
	msm_iommu_clear_contexts(iommu, true);
	__disable_clocks(iommu);
	return ret;
}

static bool msm_iommu_domain_contains(struct msm_priv *priv, struct msm_iommu_dev *target)
{
	struct msm_iommu_dev *iommu;

	list_for_each_entry(iommu, &priv->list_attached, dom_node)
		if (iommu == target)
			return true;
	return false;
}

static int msm_iommu_attach_unlocked(struct iommu_domain *domain, struct device *dev)
{
	struct msm_priv *priv = to_msm_priv(domain);
	struct msm_iommu_dev *iommu;
	struct msm_iommu_ctx_dev *master;
	unsigned long flags;
	bool first = !priv->iop;
	LIST_HEAD(added);
	int ret;

	spin_lock_irqsave(&msm_iommu_lock, flags);
	iommu = find_iommu_for_dev(dev);
	spin_unlock_irqrestore(&msm_iommu_lock, flags);
	if (!iommu)
		return -ENODEV;

	if (first) {
		ret = msm_iommu_domain_config(priv, iommu);
		if (ret)
			return ret;
	} else if (of_property_read_bool(iommu->dev->of_node, "lge,vfe-nc-inner-shareable") &&
		   !(priv->cfg.arm_v7s_cfg.prrr & BIT(28))) {
		return -EINVAL;
	}

	spin_lock_irqsave(&msm_iommu_lock, flags);
	list_for_each_entry(iommu, &qcom_iommu_devices, dev_node) {
		master = list_first_entry_or_null(&iommu->ctx_list,
						  struct msm_iommu_ctx_dev, list);
		if (!master || master->of_node != dev->of_node)
			continue;
		if (msm_iommu_domain_contains(priv, iommu))
			continue;
		if (!list_empty(&iommu->dom_node)) {
			ret = -EBUSY;
			goto rollback;
		}
		ret = msm_iommu_program_contexts(iommu, priv, &added);
		if (ret)
			goto rollback;
	}
	list_splice_tail_init(&added, &priv->list_attached);
	spin_unlock_irqrestore(&msm_iommu_lock, flags);
	return 0;

rollback:
	msm_iommu_release_contexts(&added);
	spin_unlock_irqrestore(&msm_iommu_lock, flags);
	if (first) {
		free_io_pgtable_ops(priv->iop);
		priv->iop = NULL;
	}
	return ret;
}

static int msm_iommu_attach_dev(struct iommu_domain *domain, struct device *dev)
{
	struct msm_priv *priv = to_msm_priv(domain);
	bool gfx = of_property_read_bool(dev->of_node, "lge,v500-active-gfx-sleep");
	int ret;

	if (gfx)
		down_write(&v500_gfx_lifetime);
	mutex_lock(&priv->attach_lock);
	ret = msm_iommu_attach_unlocked(domain, dev);
	if (!ret && gfx)
		WRITE_ONCE(priv->v500_gfx_bound, true);
	mutex_unlock(&priv->attach_lock);
	if (gfx)
		up_write(&v500_gfx_lifetime);
	return ret;
}

static void msm_iommu_detach_dev(struct iommu_domain *domain, struct device *dev)
{
	struct msm_priv *priv = to_msm_priv(domain);
	struct msm_iommu_dev *iommu, *next;
	struct msm_iommu_ctx_dev *master;
	bool gfx = READ_ONCE(priv->v500_gfx_bound);
	unsigned long flags;
	LIST_HEAD(removed);

	if (gfx)
		down_write(&v500_gfx_lifetime);
	mutex_lock(&priv->attach_lock);
	spin_lock_irqsave(&msm_iommu_lock, flags);
	list_for_each_entry_safe(iommu, next, &priv->list_attached, dom_node) {
		master = list_first_entry_or_null(&iommu->ctx_list,
						 struct msm_iommu_ctx_dev, list);
		if (master && master->of_node == dev->of_node)
			list_move(&iommu->dom_node, &removed);
	}
	msm_iommu_release_contexts(&removed);
	spin_unlock_irqrestore(&msm_iommu_lock, flags);
	if (list_empty(&priv->list_attached) && priv->iop) {
		free_io_pgtable_ops(priv->iop);
		priv->iop = NULL;
	}
	mutex_unlock(&priv->attach_lock);
	if (gfx)
		up_write(&v500_gfx_lifetime);
}

static int msm_iommu_map(struct iommu_domain *domain, unsigned long iova,
			 phys_addr_t pa, size_t len, int prot, gfp_t gfp)
{
	struct msm_priv *priv = to_msm_priv(domain);
	unsigned long flags;
	int ret;

	spin_lock_irqsave(&priv->pgtlock, flags);
	ret = priv->iop->map(priv->iop, iova, pa, len, prot, GFP_ATOMIC);
	spin_unlock_irqrestore(&priv->pgtlock, flags);

	return ret;
}

static void msm_iommu_sync_map(struct iommu_domain *domain, unsigned long iova,
			       size_t size)
{
	struct msm_priv *priv = to_msm_priv(domain);

	__flush_iotlb_range(iova, size, SZ_4K, false, priv);
}

static size_t msm_iommu_unmap(struct iommu_domain *domain, unsigned long iova,
			      size_t len, struct iommu_iotlb_gather *gather)
{
	struct msm_priv *priv = to_msm_priv(domain);
	unsigned long flags;

	spin_lock_irqsave(&priv->pgtlock, flags);
	len = priv->iop->unmap(priv->iop, iova, len, gather);
	spin_unlock_irqrestore(&priv->pgtlock, flags);

	return len;
}

static phys_addr_t msm_iommu_iova_to_phys(struct iommu_domain *domain,
					  dma_addr_t va)
{
	struct msm_priv *priv;
	struct msm_iommu_dev *iommu;
	struct msm_iommu_ctx_dev *master;
	unsigned int par;
	unsigned long flags;
	phys_addr_t ret = 0;

	spin_lock_irqsave(&msm_iommu_lock, flags);

	priv = to_msm_priv(domain);
	iommu = list_first_entry_or_null(&priv->list_attached,
				 struct msm_iommu_dev, dom_node);

	if (!iommu || list_empty(&iommu->ctx_list))
		goto fail;

	master = list_first_entry(&iommu->ctx_list,
				  struct msm_iommu_ctx_dev, list);
	if (!master || master->num < 0)
		goto fail;

	if (__enable_clocks(iommu))
		goto fail;

	/* Invalidate context TLB */
	SET_CTX_TLBIALL(iommu->base, master->num, 0);
	SET_V2PPR(iommu->base, master->num, va & V2Pxx_VA);

	par = GET_PAR(iommu->base, master->num);

	/* We are dealing with a supersection */
	if (GET_NOFAULT_SS(iommu->base, master->num))
		ret = (par & 0xFF000000) | (va & 0x00FFFFFF);
	else	/* Upper 20 bits from PAR, lower 12 from VA */
		ret = (par & 0xFFFFF000) | (va & 0x00000FFF);

	if (GET_FAULT(iommu->base, master->num))
		ret = 0;

	__disable_clocks(iommu);
fail:
	spin_unlock_irqrestore(&msm_iommu_lock, flags);
	return ret;
}

/*
 * The codec uses one domain on both VIDC SMMUs. Check the hardware page
 * walker on each port before releasing its RISC or letting it fetch buffers.
 */
int msm_iommu_v500_check_mapping(struct iommu_domain *domain, dma_addr_t iova,
				  phys_addr_t expected)
{
	struct msm_iommu_dev *iommu;
	struct msm_iommu_ctx_dev *master;
	struct msm_priv *priv;
	unsigned long flags;
	phys_addr_t address;
	unsigned int par, fsr;
	int ret = -ENODEV;

	if (domain->ops != msm_iommu_ops.default_domain_ops)
		return -EINVAL;

	priv = to_msm_priv(domain);
	spin_lock_irqsave(&msm_iommu_lock, flags);
	list_for_each_entry(iommu, &priv->list_attached, dom_node) {
		ret = __enable_clocks(iommu);
		if (ret)
			break;
		list_for_each_entry(master, &iommu->ctx_list, list) {
			if (master->num < 0)
				continue;
			SET_CTX_TLBIALL(iommu->base, master->num, 0);
			SET_V2PPR(iommu->base, master->num, iova & V2Pxx_VA);
			par = GET_PAR(iommu->base, master->num);
			fsr = GET_FSR(iommu->base, master->num);
			address = (par & PAGE_MASK) | (iova & ~PAGE_MASK);
			if (GET_NOFAULT_SS(iommu->base, master->num))
				address = (par & 0xff000000) | (iova & 0xffffff);
			dev_dbg(iommu->dev, "VIDC ctx %d IOVA %pad PAR %#x PA %pa FSR %#x\n",
				master->num, &iova, par, &address, fsr);
			if (GET_FAULT(iommu->base, master->num) || address != expected) {
				ret = -EFAULT;
				break;
			}
		}
		__disable_clocks(iommu);
		if (ret)
			break;
	}
	spin_unlock_irqrestore(&msm_iommu_lock, flags);
	return ret;
}
EXPORT_SYMBOL_GPL(msm_iommu_v500_check_mapping);

int msm_iommu_v500_verify_routes(struct iommu_domain *domain, bool replay)
{
	struct msm_iommu_dev *iommu;
	struct msm_iommu_ctx_dev *master;
	struct msm_priv *priv;
	unsigned long flags;
	int ret = 0;

	if (domain->ops != msm_iommu_ops.default_domain_ops)
		return -EINVAL;

	priv = to_msm_priv(domain);
	spin_lock_irqsave(&msm_iommu_lock, flags);
	list_for_each_entry(iommu, &priv->list_attached, dom_node) {
		int clock_ret = __enable_clocks(iommu);

		if (clock_ret) {
			ret = clock_ret;
			continue;
		}
		list_for_each_entry(master, &iommu->ctx_list, list) {
			unsigned int i;

			if (master->num < 0)
				continue;
			dev_info(iommu->dev,
				 "VIDC route %s bank %d has %d MIDs, MID0=%#x\n",
				 replay ? "before replay" : "before reset", master->num,
				 master->num_mids, GET_M2VCBR_N(iommu->base, 0));
			if (!master->num_mids) {
				ret = -ENODEV;
				continue;
			}
			if (replay)
				config_mids(iommu, master);
			for (i = 0; i < master->num_mids; i++) {
				u32 mid = master->mids[i];
				u32 route = GET_M2VCBR_N(iommu->base, mid);

				if (GET_CBNDX(iommu->base, mid) != master->num ||
				    GET_NSCFG(iommu->base, mid) != 3) {
					dev_err(iommu->dev, "VIDC MID %u bank %d did not latch: %#x\n",
						mid, master->num, route);
					ret = -EIO;
				} else if (!i) {
					dev_dbg(iommu->dev, "VIDC MID %u verified: %#x\n", mid, route);
				}
			}
		}
		__disable_clocks(iommu);
	}
	spin_unlock_irqrestore(&msm_iommu_lock, flags);
	return ret;
}
EXPORT_SYMBOL_GPL(msm_iommu_v500_verify_routes);

void msm_iommu_v500_log_faults(struct iommu_domain *domain, u8 mid_a, u8 mid_b)
{
	struct msm_iommu_dev *iommu;
	struct msm_iommu_ctx_dev *master;
	struct msm_priv *priv;
	unsigned long flags;

	if (domain->ops != msm_iommu_ops.default_domain_ops || mid_a >= 16 || mid_b >= 16)
		return;

	priv = to_msm_priv(domain);
	spin_lock_irqsave(&msm_iommu_lock, flags);
	list_for_each_entry(iommu, &priv->list_attached, dom_node) {
		if (__enable_clocks(iommu))
			continue;

		list_for_each_entry(master, &iommu->ctx_list, list) {
			int ctx = master->num;

			if (ctx < 0)
				continue;
			dev_info(iommu->dev,
				 "VIDC ctx %u SCTLR %#x FSR %#x FAR %#x PAR %#x MID %u %#x MID %u %#x\n",
				 ctx, GET_SCTLR(iommu->base, ctx), GET_FSR(iommu->base, ctx),
				 GET_FAR(iommu->base, ctx), GET_PAR(iommu->base, ctx),
				 mid_a, GET_M2VCBR_N(iommu->base, mid_a),
				 mid_b, GET_M2VCBR_N(iommu->base, mid_b));
		}
		__disable_clocks(iommu);
	}
	spin_unlock_irqrestore(&msm_iommu_lock, flags);
}
EXPORT_SYMBOL_GPL(msm_iommu_v500_log_faults);

static void print_ctx_regs(void __iomem *base, int ctx)
{
	unsigned int fsr = GET_FSR(base, ctx);
	pr_err("FAR    = %08x    PAR    = %08x\n",
	       GET_FAR(base, ctx), GET_PAR(base, ctx));
	pr_err("FSR    = %08x [%s%s%s%s%s%s%s%s%s%s]\n", fsr,
			(fsr & 0x02) ? "TF " : "",
			(fsr & 0x04) ? "AFF " : "",
			(fsr & 0x08) ? "APF " : "",
			(fsr & 0x10) ? "TLBMF " : "",
			(fsr & 0x20) ? "HTWDEEF " : "",
			(fsr & 0x40) ? "HTWSEEF " : "",
			(fsr & 0x80) ? "MHF " : "",
			(fsr & 0x10000) ? "SL " : "",
			(fsr & 0x40000000) ? "SS " : "",
			(fsr & 0x80000000) ? "MULTI " : "");

	pr_err("FSYNR0 = %08x    FSYNR1 = %08x\n",
	       GET_FSYNR0(base, ctx), GET_FSYNR1(base, ctx));
	pr_err("TTBR0  = %08x    TTBR1  = %08x\n",
	       GET_TTBR0(base, ctx), GET_TTBR1(base, ctx));
	pr_err("SCTLR  = %08x    ACTLR  = %08x\n",
	       GET_SCTLR(base, ctx), GET_ACTLR(base, ctx));
}

/*
 * ->of_xlate() is replayed from scratch every time the client device's probe
 * is retried, so the stream IDs gathered by the previous attempt have to be
 * dropped before the new set is collected. dev_iommu_priv lives in dev->iommu,
 * which the IOMMU core frees whenever an attempt fails, so a NULL value marks
 * the first ->of_xlate() call of a pass. The device itself is stored as the
 * marker, its value is never used.
 */
static void start_of_xlate_pass(struct device *dev)
{
	struct msm_iommu_dev *iommu;
	struct msm_iommu_ctx_dev *master;

	if (dev_iommu_priv_get(dev))
		return;

	list_for_each_entry(iommu, &qcom_iommu_devices, dev_node)
		list_for_each_entry(master, &iommu->ctx_list, list)
			if (master->of_node == dev->of_node)
				master->num_mids = 0;

	dev_iommu_priv_set(dev, dev);
}

static int insert_iommu_master(struct device *dev,
				struct msm_iommu_dev **iommu,
				struct of_phandle_args *spec)
{
	struct msm_iommu_ctx_dev *master;
	int bank = -1;
	int sid;

	if (!spec->args_count || spec->args_count > 2)
		return -EINVAL;
	if (spec->args_count == 2) {
		if (spec->args[1] >= (*iommu)->ncb)
			return -EINVAL;
		bank = spec->args[1];
	}

	list_for_each_entry(master, &(*iommu)->ctx_list, list)
		if (master->of_node == dev->of_node && master->requested_bank == bank)
			goto add_sid;

	master = kzalloc(sizeof(*master), GFP_ATOMIC);
	if (!master) {
		dev_err(dev, "Failed to allocate iommu_master\n");
		return -ENOMEM;
	}
	master->of_node = dev->of_node;
	master->requested_bank = bank;
	master->num = -1;
	list_add(&master->list, &(*iommu)->ctx_list);

add_sid:
	for (sid = 0; sid < master->num_mids; sid++)
		if (master->mids[sid] == spec->args[0]) {
			dev_warn(dev, "Stream ID 0x%x repeated; ignoring\n",
				 sid);
			return 0;
		}

	if (master->num_mids >= ARRAY_SIZE(master->mids))
		return -ENOSPC;

	master->mids[master->num_mids++] = spec->args[0];
	return 0;
}

static int qcom_iommu_xlate_unlocked(struct device *dev,
			       struct of_phandle_args *spec)
{
	struct msm_iommu_dev *iommu = NULL, *iter;
	unsigned long flags;
	int ret = 0;

	spin_lock_irqsave(&msm_iommu_lock, flags);
	list_for_each_entry(iter, &qcom_iommu_devices, dev_node) {
		if (iter->dev->of_node == spec->np) {
			iommu = iter;
			break;
		}
	}

	if (!iommu) {
		ret = -ENODEV;
		goto fail;
	}

	start_of_xlate_pass(dev);

	ret = insert_iommu_master(dev, &iommu, spec);
fail:
	spin_unlock_irqrestore(&msm_iommu_lock, flags);

	return ret;
}

static int qcom_iommu_of_xlate(struct device *dev, struct of_phandle_args *spec)
{
	int ret;
	if (!of_property_read_bool(dev->of_node, "lge,v500-active-gfx-sleep"))
		return qcom_iommu_xlate_unlocked(dev, spec);
	down_write(&v500_gfx_lifetime);
	ret = qcom_iommu_xlate_unlocked(dev, spec);
	up_write(&v500_gfx_lifetime);
	return ret;
}

irqreturn_t msm_iommu_fault_handler(int irq, void *dev_id)
{
	struct msm_iommu_dev *iommu = dev_id;
	unsigned int fsr;
	int i, ret;

	spin_lock(&msm_iommu_lock);

	if (!iommu) {
		pr_err("Invalid device ID in context interrupt handler\n");
		goto fail;
	}

	pr_err("Unexpected IOMMU page fault!\n");
	pr_err("base = %08x\n", (unsigned int)iommu->base);

	ret = __enable_clocks(iommu);
	if (ret)
		goto fail;

	for (i = 0; i < iommu->ncb; i++) {
		fsr = GET_FSR(iommu->base, i);
		if (fsr) {
			if (iommu->v500_guard)
				iommu->v500_context_fault = true;
			pr_err("Fault occurred in context %d.\n", i);
			pr_err("Interesting registers:\n");
			print_ctx_regs(iommu->base, i);
			SET_FSR(iommu->base, i, 0x4000000F);
		}
	}
	__disable_clocks(iommu);
fail:
	spin_unlock(&msm_iommu_lock);
	return 0;
}

static struct iommu_ops msm_iommu_ops = {
	.domain_alloc = msm_iommu_domain_alloc,
	.probe_device = msm_iommu_probe_device,
	.device_group = generic_device_group,
	.pgsize_bitmap = MSM_IOMMU_PGSIZES,
	.of_xlate = qcom_iommu_of_xlate,
	.default_domain_ops = &(const struct iommu_domain_ops) {
		.attach_dev	= msm_iommu_attach_dev,
		.detach_dev	= msm_iommu_detach_dev,
		.map		= msm_iommu_map,
		.unmap		= msm_iommu_unmap,
		/*
		 * Nothing is needed here, the barrier to guarantee
		 * completion of the tlb sync operation is implicitly
		 * taken care when the iommu client does a writel before
		 * kick starting the other master.
		 */
		.iotlb_sync	= NULL,
		.iotlb_sync_map	= msm_iommu_sync_map,
		.iova_to_phys	= msm_iommu_iova_to_phys,
		.free		= msm_iommu_domain_free,
	}
};

static void v500_free_guard(void *data)
{
	struct msm_priv *empty = data;

	free_io_pgtable_ops(empty->iop);
}

static int msm_iommu_probe(struct platform_device *pdev)
{
	struct resource *r;
	resource_size_t ioaddr;
	struct msm_iommu_dev *iommu;
	int ret, par, val;

	iommu = devm_kzalloc(&pdev->dev, sizeof(*iommu), GFP_KERNEL);
	if (!iommu)
		return -ENODEV;

	iommu->dev = &pdev->dev;
	INIT_LIST_HEAD(&iommu->ctx_list);
	INIT_LIST_HEAD(&iommu->dom_node);

	iommu->pclk = devm_clk_get(iommu->dev, "smmu_pclk");
	if (IS_ERR(iommu->pclk))
		return dev_err_probe(iommu->dev, PTR_ERR(iommu->pclk),
				     "could not get smmu_pclk\n");

	ret = clk_prepare(iommu->pclk);
	if (ret)
		return dev_err_probe(iommu->dev, ret,
				     "could not prepare smmu_pclk\n");

	iommu->clk = devm_clk_get(iommu->dev, "iommu_clk");
	if (IS_ERR(iommu->clk)) {
		clk_unprepare(iommu->pclk);
		return dev_err_probe(iommu->dev, PTR_ERR(iommu->clk),
				     "could not get iommu_clk\n");
	}

	ret = clk_prepare(iommu->clk);
	if (ret) {
		clk_unprepare(iommu->pclk);
		return dev_err_probe(iommu->dev, ret, "could not prepare iommu_clk\n");
	}

	r = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	iommu->base = devm_ioremap_resource(iommu->dev, r);
	if (IS_ERR(iommu->base)) {
		ret = dev_err_probe(iommu->dev, PTR_ERR(iommu->base), "could not get iommu base\n");
		goto fail;
	}
	if (of_machine_is_compatible("lg,v500") && !IS_ENABLED(CONFIG_OF_DYNAMIC) &&
	    of_property_read_bool(iommu->dev->of_node, "lge,v500-active-gfx-sleep")) {
		if (r->start == 0x07c00000)
			iommu->v500_port = 1;
		else if (r->start == 0x07d00000)
			iommu->v500_port = 2;
	}
	ioaddr = r->start;

	if (of_property_read_bool(iommu->dev->of_node, "lge,v500-lg-gfx-contexts")) {
		if (!iommu->v500_port || resource_size(r) != SZ_1M) {
			ret = -EINVAL;
			goto fail;
		}
		iommu->v500_guard = devm_kzalloc(iommu->dev,
						 sizeof(*iommu->v500_guard), GFP_KERNEL);
		if (!iommu->v500_guard) {
			ret = -ENOMEM;
			goto fail;
		}
		INIT_LIST_HEAD(&iommu->v500_guard->list_attached);
		ret = msm_iommu_domain_config(iommu->v500_guard, iommu);
		if (ret)
			goto fail;
		ret = devm_add_action_or_reset(iommu->dev, v500_free_guard,
					      iommu->v500_guard);
		if (ret)
			goto fail;
		set_bit(1, iommu->context_map);
	}
	iommu->irq = platform_get_irq(pdev, iommu->v500_guard ? 1 : 0);
	if (iommu->irq < 0) {
		ret = -ENODEV;
		goto fail;
	}

	ret = of_property_read_u32(iommu->dev->of_node, "qcom,ncb", &val);
	if (ret) {
		dev_err(iommu->dev, "could not get ncb\n");
		goto fail;
	}
	iommu->ncb = val;
	if (iommu->v500_guard && val != 3) {
		ret = -EINVAL;
		goto fail;
	}

	msm_iommu_reset(iommu->base, iommu->ncb);
	SET_M(iommu->base, 0, 1);
	SET_PAR(iommu->base, 0, 0);
	SET_V2PCFG(iommu->base, 0, 1);
	SET_V2PPR(iommu->base, 0, 0);
	par = GET_PAR(iommu->base, 0);
	SET_V2PCFG(iommu->base, 0, 0);
	SET_M(iommu->base, 0, 0);

	if (!par) {
		pr_err("Invalid PAR value detected\n");
		ret = -ENODEV;
		goto fail;
	}

	ret = devm_request_threaded_irq(iommu->dev, iommu->irq, NULL,
					msm_iommu_fault_handler,
					IRQF_ONESHOT | (iommu->v500_port ? 0 : IRQF_SHARED),
					"msm_iommu_secure_irpt_handler",
					iommu);
	if (ret) {
		pr_err("Request IRQ %d failed with ret=%d\n", iommu->irq, ret);
		goto fail;
	}

	list_add(&iommu->dev_node, &qcom_iommu_devices);

	ret = iommu_device_sysfs_add(&iommu->iommu, iommu->dev, NULL,
				     "msm-smmu.%pa", &ioaddr);
	if (ret) {
		pr_err("Could not add msm-smmu at %pa to sysfs\n", &ioaddr);
		goto fail;
	}

	ret = iommu_device_register(&iommu->iommu, &msm_iommu_ops, &pdev->dev);
	if (ret) {
		pr_err("Could not register msm-smmu at %pa\n", &ioaddr);
		goto fail;
	}

	pr_info("device mapped at %p, irq %d with %d ctx banks\n",
		iommu->base, iommu->irq, iommu->ncb);

	return ret;
fail:
	clk_unprepare(iommu->clk);
	clk_unprepare(iommu->pclk);
	return ret;
}

static const struct of_device_id msm_iommu_dt_match[] = {
	{ .compatible = "qcom,apq8064-iommu" },
	{}
};

static int msm_iommu_remove(struct platform_device *pdev)
{
	struct msm_iommu_dev *iommu = platform_get_drvdata(pdev);

	clk_unprepare(iommu->clk);
	clk_unprepare(iommu->pclk);
	return 0;
}

static struct platform_driver msm_iommu_driver = {
	.driver = {
		.name	= "msm_iommu",
		.of_match_table = msm_iommu_dt_match,
	},
	.probe		= msm_iommu_probe,
	.remove		= msm_iommu_remove,
};
builtin_platform_driver(msm_iommu_driver);
