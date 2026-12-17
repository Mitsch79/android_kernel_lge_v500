// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2013 Red Hat
 * Author: Rob Clark <robdclark@gmail.com>
 */

#include <linux/of.h>
#include <linux/soc/qcom/v500-fabric.h>
#include <linux/delay.h>
#include <linux/mfd/qcom_rpm.h>
#include <linux/reset.h>
#include <linux/soc/qcom/v500-krait.h>
#include <linux/suspend.h>

#include <linux/soc/qcom/v500-dvfs.h>
#include <drm/drm_atomic.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_vblank.h>

#include "msm_drv.h"
#include "msm_gem.h"
#include "msm_mmu.h"
#include "mdp4_kms.h"
#include "mdp4_v500_bw.h"

static int mdp4_hw_init(struct msm_kms *kms)
{
	struct mdp4_kms *mdp4_kms = to_mdp4_kms(to_mdp_kms(kms));
	struct drm_device *dev = mdp4_kms->dev;
	u32 dmap_cfg, vg_cfg;
	unsigned long clk;

	pm_runtime_get_sync(dev->dev);

	if (mdp4_kms->rev > 1) {
		mdp4_write(mdp4_kms, REG_MDP4_CS_CONTROLLER0, 0x0707ffff);
		mdp4_write(mdp4_kms, REG_MDP4_CS_CONTROLLER1, 0x03073f3f);
	}

	mdp4_write(mdp4_kms, REG_MDP4_PORTMAP_MODE, 0x3);

	/* max read pending cmd config, 3 pending requests: */
	mdp4_write(mdp4_kms, REG_MDP4_READ_CNFG, 0x02222);

	clk = clk_get_rate(mdp4_kms->clk);

	if ((mdp4_kms->rev >= 1) || (clk >= 90000000)) {
		dmap_cfg = 0x47;     /* 16 bytes-burst x 8 req */
		vg_cfg = 0x47;       /* 16 bytes-burs x 8 req */
	} else {
		dmap_cfg = 0x27;     /* 8 bytes-burst x 8 req */
		vg_cfg = 0x43;       /* 16 bytes-burst x 4 req */
	}

	DBG("fetch config: dmap=%02x, vg=%02x", dmap_cfg, vg_cfg);

	mdp4_write(mdp4_kms, REG_MDP4_DMA_FETCH_CONFIG(DMA_P), dmap_cfg);
	mdp4_write(mdp4_kms, REG_MDP4_DMA_FETCH_CONFIG(DMA_E), dmap_cfg);

	mdp4_write(mdp4_kms, REG_MDP4_PIPE_FETCH_CONFIG(VG1), vg_cfg);
	mdp4_write(mdp4_kms, REG_MDP4_PIPE_FETCH_CONFIG(VG2), vg_cfg);
	mdp4_write(mdp4_kms, REG_MDP4_PIPE_FETCH_CONFIG(RGB1), vg_cfg);
	mdp4_write(mdp4_kms, REG_MDP4_PIPE_FETCH_CONFIG(RGB2), vg_cfg);

	if (mdp4_kms->rev >= 2)
		mdp4_write(mdp4_kms, REG_MDP4_LAYERMIXER_IN_CFG_UPDATE_METHOD, 1);
	mdp4_write(mdp4_kms, REG_MDP4_LAYERMIXER_IN_CFG, 0);

	/* disable CSC matrix / YUV by default: */
	mdp4_write(mdp4_kms, REG_MDP4_PIPE_OP_MODE(VG1), 0);
	mdp4_write(mdp4_kms, REG_MDP4_PIPE_OP_MODE(VG2), 0);
	mdp4_write(mdp4_kms, REG_MDP4_DMA_P_OP_MODE, 0);
	mdp4_write(mdp4_kms, REG_MDP4_DMA_S_OP_MODE, 0);
	mdp4_write(mdp4_kms, REG_MDP4_OVLP_CSC_CONFIG(1), 0);
	mdp4_write(mdp4_kms, REG_MDP4_OVLP_CSC_CONFIG(2), 0);

	if (mdp4_kms->rev > 1)
		mdp4_write(mdp4_kms, REG_MDP4_RESET_STATUS, 1);

	pm_runtime_put_sync(dev->dev);

	return 0;
}

static void mdp4_enable_commit(struct msm_kms *kms)
{
	struct mdp4_kms *mdp4_kms = to_mdp4_kms(to_mdp_kms(kms));
	mdp4_enable(mdp4_kms);
}

static void mdp4_disable_commit(struct msm_kms *kms)
{
	struct mdp4_kms *mdp4_kms = to_mdp4_kms(to_mdp_kms(kms));
	mdp4_disable(mdp4_kms);
}

#define V500_MDP4_EBI1_HZ 533000000UL

struct mdp4_ebi1_vote {
	struct clk *clk;
	struct device *dev;
	bool enabled;
	bool system_released;
	struct mutex lock;
	struct work_struct recover;
	atomic_t underruns;
	u32 active, pending, commits, changes, errors, incomplete, unconfirmed;
	unsigned long floor, target;
	struct v500_bw bw;
	u64 port_ab[2];
	u32 route, voted[3];
	struct device_attribute attr;
	struct attribute *attrs[2];
	struct attribute_group group;
};

/* The legacy maximum is also the fail-safe vote. Never change CPU
 * regulator settings in the display driver. Only the V500 has a vote.
 */
static int mdp4_fabric_vote(struct mdp4_ebi1_vote *v, bool peak, bool raising)
{
	u32 req[3];
	int i, ret;

	for (i = 0; i < 2; i++)
		req[i] = min_t(u64, ALIGN(v->port_ab[i], 0x4000000ULL), 3080000000ULL);
	req[2] = peak ? 4264000000U : min_t(u64, v->bw.ib, 3080000000ULL);
	/* Cover old and new planes until the overlay flush completes. */
	if (raising)
		for (i = 0; i < 3; i++)
			req[i] = max(req[i], v->voted[i]);
	if (!memcmp(req, v->voted, sizeof(req)))
		return 0;
	ret = v500_fabric_display(req[0], req[1], req[2]);
	if (!ret)
		memcpy(v->voted, req, sizeof(req));
	return ret;
}

static void mdp4_bw_set(struct mdp4_ebi1_vote *vote, unsigned long hz)
{
#if IS_REACHABLE(CONFIG_KRAITCC) && IS_ENABLED(CONFIG_SUSPEND) && IS_ENABLED(CONFIG_CPU_FREQ)
	int ret;

	if (!vote->enabled)
		return;
	if (atomic_read(&vote->underruns) || vote->errors)
		hz = V500_MDP4_EBI1_HZ;
	if (hz == V500_MDP4_EBI1_HZ && mdp4_fabric_vote(vote, true, true))
		vote->errors++;
	if (hz == vote->floor)
		return;
	ret = v500_mdp4_floor(vote->dev, vote->clk, hz);
	if (ret == 1 && hz < vote->floor)
		return;
	if (ret) {
		vote->errors++;
		dev_err_ratelimited(vote->dev, "MDP4 EBI1 %lu failed (%d), restoring peak\n",
				    hz, ret);
		hz = V500_MDP4_EBI1_HZ;
		ret = v500_mdp4_floor(vote->dev, vote->clk, hz);
		if (ret) {
			vote->floor = 0;
			dev_err_ratelimited(vote->dev, "MDP4 peak restore failed (%d)\n", ret);
			return;
		}
	}
	vote->floor = hz;
	vote->changes++;
	if (vote->changes <= 6)
		dev_info(vote->dev, "MDP4 EBI1 floor=%lu ab=%llu ib=%llu pipes=%u fps=%u\n",
			 hz, vote->bw.ab, vote->bw.ib, vote->bw.pipes, vote->bw.fps);
#endif
}

static void mdp4_bw_recover(struct work_struct *work)
{
	struct mdp4_ebi1_vote *vote = container_of(work, struct mdp4_ebi1_vote, recover);

	mutex_lock(&vote->lock);
	mdp4_bw_set(vote, V500_MDP4_EBI1_HZ);
	mutex_unlock(&vote->lock);
}

void mdp4_bw_underrun(struct mdp4_kms *mdp4_kms)
{
	struct mdp4_ebi1_vote *vote = mdp4_kms->ebi1;

	if (vote && atomic_inc_return(&vote->underruns) == 1)
		schedule_work(&vote->recover);
}

static ssize_t v500_mdp_bw_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct mdp4_ebi1_vote *v = container_of(attr, struct mdp4_ebi1_vote, attr);
	ssize_t ret;

	mutex_lock(&v->lock);
	ret = sysfs_emit(buf, "%lu %lu %llu %llu %u %u %u %u %d %u %u %u\n",
			 v->floor / 1000, v->target / 1000, v->bw.ab, v->bw.ib,
			 v->bw.pipes, v->bw.fps, v->commits, v->changes,
			 atomic_read(&v->underruns), v->errors, v->incomplete, v->unconfirmed);
	mutex_unlock(&v->lock);
	return ret;
}

/* Evaluate only the submitted atomic snapshot. A partial update that
 * omits a still-active plane cannot prove a smaller bandwidth demand.
 * Never dereference another transaction's plane->state here.
 */
static unsigned long mdp4_bw_request(struct mdp4_ebi1_vote *v,
				     struct drm_atomic_state *state)
{
	struct drm_crtc *crtc, *panel = NULL;
	struct drm_crtc_state *cs;
	struct drm_plane_state *ps;
	struct drm_plane *plane;
	u32 mask = 0;
	int i;

	v->bw = (struct v500_bw){};
	v->port_ab[0] = v->port_ab[1] = 0;
	for_each_new_crtc_in_state(state, crtc, cs, i) {
		v->active &= ~drm_crtc_mask(crtc);
		if (!cs->active)
			continue;
		v->active |= drm_crtc_mask(crtc);
		if (drm_crtc_index(crtc) == DMA_P) {
			panel = crtc;
			mask = cs->plane_mask;
			v->bw.fps = drm_mode_vrefresh(&cs->adjusted_mode);
		}
	}
	/* Idle requests from the scanout engine are zero on LG. Keep the
	 * minimum awake rate until the existing system PM handoff.
	 */
	if (!v->active)
		return v500_bw_rate(&v->bw);
	if (!panel || v->active != BIT(DMA_P) || !mask)
		goto unknown;

	for_each_new_plane_in_state(state, plane, ps, i) {
		const struct drm_format_info *fmt;
		u32 cpp, bit;
		u64 old_ab;

		if (!(mask & drm_plane_mask(plane)))
			continue;
		if (ps->crtc != panel || !ps->fb || ps->fb->modifier != DRM_FORMAT_MOD_LINEAR)
			goto unknown;
		fmt = ps->fb->format;
		cpp = fmt->cpp[0];
		/* LG charges two bytes for 4:2:0 and 4:2:2 fetches. */
		if (fmt->is_yuv) {
			if (fmt->hsub != 2 || (fmt->vsub != 1 && fmt->vsub != 2) ||
			    cpp > 2)
				goto unknown;
			cpp = 2;
		} else if (fmt->num_planes != 1) {
			goto unknown;
		}
		/* LG MDP_AXI_RD_PORT, pipe selection per mdp4_overlay.c. */
		switch (mdp4_plane_pipe(plane)) {
		case VG1: bit = BIT(0); break;
		case VG2: bit = BIT(2); break;
		case RGB1: bit = BIT(4); break;
		case RGB2: bit = BIT(7); break;
		default: goto unknown;
		}
		old_ab = v->bw.ab;
		if (!v500_bw_add(&v->bw, DIV_ROUND_UP_ULL(ps->src_w, 65536),
				 DIV_ROUND_UP_ULL(ps->src_h, 65536), ps->crtc_h, cpp))
			goto unknown;
		v->port_ab[!!(v->route & bit)] += v->bw.ab - old_ab;
		mask &= ~drm_plane_mask(plane);
	}
	if (!mask && v->bw.pipes)
		return v500_bw_rate(&v->bw);
unknown:
	v->incomplete++;
	return V500_MDP4_EBI1_HZ;
}

static void mdp4_prepare_commit(struct msm_kms *kms, struct drm_atomic_state *state)
{
	struct mdp4_ebi1_vote *v = to_mdp4_kms(to_mdp_kms(kms))->ebi1;

	if (!v)
		return;
	mutex_lock(&v->lock);
	v->pending++;
	v->commits++;
	v->route = mdp4_read(to_mdp4_kms(to_mdp_kms(kms)), 0x404);
	v->target = mdp4_bw_request(v, state);
	if (v->pending > 1)
		v->target = V500_MDP4_EBI1_HZ;
	if (mdp4_fabric_vote(v, v->target == V500_MDP4_EBI1_HZ, true)) {
		v->errors++;
		v->target = V500_MDP4_EBI1_HZ;
	}
	if (v->target > v->floor)
		mdp4_bw_set(v, v->target);
	mutex_unlock(&v->lock);
}

static void mdp4_flush_commit(struct msm_kms *kms, unsigned crtc_mask)
{
	/* TODO */
}

static void mdp4_wait_flush(struct msm_kms *kms, unsigned crtc_mask)
{
	struct mdp4_kms *mdp4_kms = to_mdp4_kms(to_mdp_kms(kms));
	struct drm_crtc *crtc;

	for_each_crtc_mask(mdp4_kms->dev, crtc, crtc_mask)
		mdp4_crtc_wait_for_commit_done(crtc);
}

static void mdp4_complete_commit(struct msm_kms *kms, unsigned crtc_mask)
{
	struct mdp4_kms *mdp4 = to_mdp4_kms(to_mdp_kms(kms));
	struct mdp4_ebi1_vote *v = mdp4->ebi1;
	u32 dsi, other;

	if (!v)
		return;
	mutex_lock(&v->lock);
	if (!v->pending || --v->pending || v->target > v->floor)
		goto out;

	/* msm_atomic_commit_tail has waited for MDP4. Check the hardware
	 * again, as wait_flush() itself cannot report a timeout to us.
	 */
	dsi = mdp4_read(mdp4, REG_MDP4_DSI_ENABLE);
	other = mdp4_read(mdp4, REG_MDP4_DTV_ENABLE) |
		mdp4_read(mdp4, REG_MDP4_LCDC_ENABLE);
	if ((other & BIT(0)) || !!(dsi & BIT(0)) != !!v->active ||
	    (v->active && mdp4_read(mdp4, REG_MDP4_OVERLAY_FLUSH))) {
		v->unconfirmed++;
		mdp4_bw_set(v, V500_MDP4_EBI1_HZ);
	} else {
		mdp4_bw_set(v, v->target);
		if (!v->errors && !atomic_read(&v->underruns) && v->floor == v->target &&
		    mdp4_fabric_vote(v, v->target == V500_MDP4_EBI1_HZ, false)) {
			v->errors++;
			mdp4_bw_set(v, V500_MDP4_EBI1_HZ);
		}
	}
out:
	mutex_unlock(&v->lock);
}

static long mdp4_round_pixclk(struct msm_kms *kms, unsigned long rate,
		struct drm_encoder *encoder)
{
	/* if we had >1 encoder, we'd need something more clever: */
	switch (encoder->encoder_type) {
	case DRM_MODE_ENCODER_TMDS:
		return mdp4_dtv_round_pixclk(encoder, rate);
	case DRM_MODE_ENCODER_LVDS:
	case DRM_MODE_ENCODER_DSI:
	default:
		return rate;
	}
}

static void mdp4_destroy(struct msm_kms *kms)
{
	struct mdp4_kms *mdp4_kms = to_mdp4_kms(to_mdp_kms(kms));
	struct device *dev = mdp4_kms->dev->dev;
	struct msm_gem_address_space *aspace = kms->aspace;

	if (mdp4_kms->blank_cursor_iova)
		msm_gem_unpin_iova(mdp4_kms->blank_cursor_bo, kms->aspace);
	drm_gem_object_put(mdp4_kms->blank_cursor_bo);

	if (aspace) {
		aspace->mmu->funcs->detach(aspace->mmu);
		msm_gem_address_space_put(aspace);
	}

	if (mdp4_kms->rpm_enabled)
		pm_runtime_disable(dev);

	mdp_kms_destroy(&mdp4_kms->base);

	kfree(mdp4_kms);
}

static const struct mdp_kms_funcs kms_funcs = {
	.base = {
		.hw_init         = mdp4_hw_init,
		.irq_preinstall  = mdp4_irq_preinstall,
		.irq_postinstall = mdp4_irq_postinstall,
		.irq_uninstall   = mdp4_irq_uninstall,
		.irq             = mdp4_irq,
		.enable_vblank   = mdp4_enable_vblank,
		.disable_vblank  = mdp4_disable_vblank,
		.enable_commit   = mdp4_enable_commit,
		.disable_commit  = mdp4_disable_commit,
		.prepare_commit  = mdp4_prepare_commit,
		.flush_commit    = mdp4_flush_commit,
		.wait_flush      = mdp4_wait_flush,
		.complete_commit = mdp4_complete_commit,
		.get_format      = mdp_get_format,
		.round_pixclk    = mdp4_round_pixclk,
		.destroy         = mdp4_destroy,
	},
	.set_irqmask         = mdp4_set_irqmask,
};

int mdp4_disable(struct mdp4_kms *mdp4_kms)
{
	DBG("");

	clk_disable_unprepare(mdp4_kms->clk);
	clk_disable_unprepare(mdp4_kms->pclk);
	clk_disable_unprepare(mdp4_kms->lut_clk);
	clk_disable_unprepare(mdp4_kms->axi_clk);

	return 0;
}

int mdp4_enable(struct mdp4_kms *mdp4_kms)
{
	DBG("");

	clk_prepare_enable(mdp4_kms->clk);
	clk_prepare_enable(mdp4_kms->pclk);
	clk_prepare_enable(mdp4_kms->lut_clk);
	clk_prepare_enable(mdp4_kms->axi_clk);

	return 0;
}


static int mdp4_modeset_init_intf(struct mdp4_kms *mdp4_kms,
				  int intf_type)
{
	struct drm_device *dev = mdp4_kms->dev;
	struct msm_drm_private *priv = dev->dev_private;
	struct drm_encoder *encoder;
	struct drm_connector *connector;
	struct device_node *panel_node;
	int dsi_id;
	int ret;

	switch (intf_type) {
	case DRM_MODE_ENCODER_LVDS:
		/*
		 * bail out early if there is no panel node (no need to
		 * initialize LCDC encoder and LVDS connector)
		 */
		panel_node = of_graph_get_remote_node(dev->dev->of_node, 0, 0);
		if (!panel_node)
			return 0;

		encoder = mdp4_lcdc_encoder_init(dev, panel_node);
		if (IS_ERR(encoder)) {
			DRM_DEV_ERROR(dev->dev, "failed to construct LCDC encoder\n");
			of_node_put(panel_node);
			return PTR_ERR(encoder);
		}

		/* LCDC can be hooked to DMA_P (TODO: Add DMA_S later?) */
		encoder->possible_crtcs = 1 << DMA_P;

		connector = mdp4_lvds_connector_init(dev, panel_node, encoder);
		if (IS_ERR(connector)) {
			DRM_DEV_ERROR(dev->dev, "failed to initialize LVDS connector\n");
			of_node_put(panel_node);
			return PTR_ERR(connector);
		}

		break;
	case DRM_MODE_ENCODER_TMDS:
		encoder = mdp4_dtv_encoder_init(dev);
		if (IS_ERR(encoder)) {
			DRM_DEV_ERROR(dev->dev, "failed to construct DTV encoder\n");
			return PTR_ERR(encoder);
		}

		/* DTV can be hooked to DMA_E: */
		encoder->possible_crtcs = 1 << 1;

		if (priv->hdmi) {
			/* Construct bridge/connector for HDMI: */
			ret = msm_hdmi_modeset_init(priv->hdmi, dev, encoder);
			if (ret) {
				DRM_DEV_ERROR(dev->dev, "failed to initialize HDMI: %d\n", ret);
				return ret;
			}
		}

		break;
	case DRM_MODE_ENCODER_DSI:
		/* only DSI1 supported for now */
		dsi_id = 0;

		if (!priv->dsi[dsi_id])
			break;

		encoder = mdp4_dsi_encoder_init(dev);
		if (IS_ERR(encoder)) {
			ret = PTR_ERR(encoder);
			DRM_DEV_ERROR(dev->dev,
				"failed to construct DSI encoder: %d\n", ret);
			return ret;
		}

		/* TODO: Add DMA_S later? */
		encoder->possible_crtcs = 1 << DMA_P;

		ret = msm_dsi_modeset_init(priv->dsi[dsi_id], dev, encoder);
		if (ret) {
			DRM_DEV_ERROR(dev->dev, "failed to initialize DSI: %d\n",
				ret);
			return ret;
		}

		break;
	default:
		DRM_DEV_ERROR(dev->dev, "Invalid or unsupported interface\n");
		return -EINVAL;
	}

	return 0;
}

static int modeset_init(struct mdp4_kms *mdp4_kms)
{
	struct drm_device *dev = mdp4_kms->dev;
	struct msm_drm_private *priv = dev->dev_private;
	struct drm_plane *plane;
	struct drm_crtc *crtc;
	int i, ret;
	static const enum mdp4_pipe rgb_planes[] = {
		RGB1, RGB2,
	};
	static const enum mdp4_pipe vg_planes[] = {
		VG1, VG2,
	};
	static const enum mdp4_dma mdp4_crtcs[] = {
		DMA_P, DMA_E,
	};
	static const char * const mdp4_crtc_names[] = {
		"DMA_P", "DMA_E",
	};
	static const int mdp4_intfs[] = {
		DRM_MODE_ENCODER_LVDS,
		DRM_MODE_ENCODER_DSI,
		DRM_MODE_ENCODER_TMDS,
	};

	/* construct non-private planes: */
	for (i = 0; i < ARRAY_SIZE(vg_planes); i++) {
		plane = mdp4_plane_init(dev, vg_planes[i], false);
		if (IS_ERR(plane)) {
			DRM_DEV_ERROR(dev->dev,
				"failed to construct plane for VG%d\n", i + 1);
			ret = PTR_ERR(plane);
			goto fail;
		}
	}

	for (i = 0; i < ARRAY_SIZE(mdp4_crtcs); i++) {
		plane = mdp4_plane_init(dev, rgb_planes[i], true);
		if (IS_ERR(plane)) {
			DRM_DEV_ERROR(dev->dev,
				"failed to construct plane for RGB%d\n", i + 1);
			ret = PTR_ERR(plane);
			goto fail;
		}

		crtc  = mdp4_crtc_init(dev, plane, priv->num_crtcs, i,
				mdp4_crtcs[i]);
		if (IS_ERR(crtc)) {
			DRM_DEV_ERROR(dev->dev, "failed to construct crtc for %s\n",
				mdp4_crtc_names[i]);
			ret = PTR_ERR(crtc);
			goto fail;
		}

		priv->crtcs[priv->num_crtcs++] = crtc;
	}

	/*
	 * we currently set up two relatively fixed paths:
	 *
	 * LCDC/LVDS path: RGB1 -> DMA_P -> LCDC -> LVDS
	 *			or
	 * DSI path: RGB1 -> DMA_P -> DSI1 -> DSI Panel
	 *
	 * DTV/HDMI path: RGB2 -> DMA_E -> DTV -> HDMI
	 */

	for (i = 0; i < ARRAY_SIZE(mdp4_intfs); i++) {
		ret = mdp4_modeset_init_intf(mdp4_kms, mdp4_intfs[i]);
		if (ret) {
			DRM_DEV_ERROR(dev->dev, "failed to initialize intf: %d, %d\n",
				i, ret);
			goto fail;
		}
	}

	return 0;

fail:
	return ret;
}

static void read_mdp_hw_revision(struct mdp4_kms *mdp4_kms,
				 u32 *major, u32 *minor)
{
	struct drm_device *dev = mdp4_kms->dev;
	u32 version;

	mdp4_enable(mdp4_kms);
	version = mdp4_read(mdp4_kms, REG_MDP4_VERSION);
	mdp4_disable(mdp4_kms);

	*major = FIELD(version, MDP4_VERSION_MAJOR);
	*minor = FIELD(version, MDP4_VERSION_MINOR);

	DRM_DEV_INFO(dev->dev, "MDP4 version v%d.%d", *major, *minor);
}

static void mdp4_put_ebi1_vote(void *data)
{
	struct mdp4_ebi1_vote *vote = data;

	if (vote->enabled) {
		clk_disable_unprepare(vote->clk);
		vote->enabled = false;
	}
}

static void mdp4_release_ebi1(void *data)
{
	struct mdp4_ebi1_vote *vote = data;

	cancel_work_sync(&vote->recover);
	mdp4_put_ebi1_vote(vote);
}

static int mdp4_enable_ebi1_vote(struct mdp4_ebi1_vote *vote)
{
	int ret;

	if (vote->enabled)
		return 0;
	ret = clk_set_min_rate(vote->clk, V500_MDP4_EBI1_HZ);
	if (ret)
		return ret;
	ret = clk_prepare_enable(vote->clk);
	if (ret) {
		clk_set_min_rate(vote->clk, 0);
		return ret;
	}
	vote->floor = V500_MDP4_EBI1_HZ;
	vote->enabled = true;
	return 0;
}

static int mdp4_v500_vote_ebi1(struct device *dev, struct mdp4_kms *mdp4_kms)
{
	struct mdp4_ebi1_vote *vote;
	int ret;

	vote = devm_kzalloc(dev, sizeof(*vote), GFP_KERNEL);
	if (!vote)
		return -ENOMEM;
	vote->dev = dev;
	mutex_init(&vote->lock);
	INIT_WORK(&vote->recover, mdp4_bw_recover);
	vote->target = V500_MDP4_EBI1_HZ;
	vote->clk = devm_clk_get(dev, "ebi1");
	if (IS_ERR(vote->clk))
		return PTR_ERR(vote->clk);

	ret = clk_set_rate(vote->clk, V500_MDP4_EBI1_HZ);
	if (ret)
		return ret;
	ret = mdp4_enable_ebi1_vote(vote);
	if (ret)
		return ret;
	mdp4_kms->ebi1 = vote;
	ret = devm_add_action_or_reset(dev, mdp4_release_ebi1, vote);
	if (ret)
		return ret;
	sysfs_attr_init(&vote->attr.attr);
	vote->attr.attr.name = "v500_mdp_bw";
	vote->attr.attr.mode = 0444;
	vote->attr.show = v500_mdp_bw_show;
	vote->attrs[0] = &vote->attr.attr;
	vote->group.attrs = vote->attrs;
	ret = devm_device_add_group(dev, &vote->group);
	if (!ret)
		dev_info(dev, "V500 EBI1 active vote: %lu Hz\n", clk_get_rate(vote->clk));
	return ret;
}

static int mdp4_kms_init(struct drm_device *dev)
{
	struct platform_device *pdev = to_platform_device(dev->dev);
	struct msm_drm_private *priv = dev->dev_private;
	struct mdp4_kms *mdp4_kms;
	struct msm_kms *kms = NULL;
	struct iommu_domain *iommu;
	struct msm_gem_address_space *aspace;
	int irq, ret;
	u32 major, minor;
	unsigned long max_clk;
	bool v500 = of_machine_is_compatible("lg,v500");

	/* TODO: Chips that aren't apq8064 have a 200 Mhz max_clk */
	max_clk = 266667000;

	mdp4_kms = kzalloc(sizeof(*mdp4_kms), GFP_KERNEL);
	if (!mdp4_kms) {
		DRM_DEV_ERROR(dev->dev, "failed to allocate kms\n");
		return -ENOMEM;
	}

	ret = mdp_kms_init(&mdp4_kms->base, &kms_funcs);
	if (ret) {
		DRM_DEV_ERROR(dev->dev, "failed to init kms\n");
		goto fail;
	}

	priv->kms = &mdp4_kms->base.base;
	kms = priv->kms;

	mdp4_kms->dev = dev;
	if (v500) {
		mdp4_kms->reset = devm_reset_control_get_exclusive(&pdev->dev, NULL);
		if (IS_ERR(mdp4_kms->reset)) {
			ret = PTR_ERR(mdp4_kms->reset);
			goto fail;
		}
		ret = mdp4_v500_vote_ebi1(&pdev->dev, mdp4_kms);
		if (ret)
			goto fail;
	}

	mdp4_kms->mmio = msm_ioremap(pdev, NULL);
	if (IS_ERR(mdp4_kms->mmio)) {
		ret = PTR_ERR(mdp4_kms->mmio);
		goto fail;
	}

	irq = platform_get_irq(pdev, 0);
	if (irq < 0) {
		ret = irq;
		DRM_DEV_ERROR(dev->dev, "failed to get irq: %d\n", ret);
		goto fail;
	}

	kms->irq = irq;

	/* NOTE: driver for this regulator still missing upstream.. use
	 * _get_exclusive() and ignore the error if it does not exist
	 * (and hope that the bootloader left it on for us)
	 */
	mdp4_kms->vdd = devm_regulator_get_exclusive(&pdev->dev, "vdd");
	if (IS_ERR(mdp4_kms->vdd))
		mdp4_kms->vdd = NULL;

	if (mdp4_kms->vdd) {
		ret = regulator_enable(mdp4_kms->vdd);
		if (ret) {
			DRM_DEV_ERROR(dev->dev, "failed to enable regulator vdd: %d\n", ret);
			goto fail;
		}
	}

	mdp4_kms->clk = devm_clk_get(&pdev->dev, "core_clk");
	if (IS_ERR(mdp4_kms->clk)) {
		DRM_DEV_ERROR(dev->dev, "failed to get core_clk\n");
		ret = PTR_ERR(mdp4_kms->clk);
		goto fail;
	}

	mdp4_kms->pclk = devm_clk_get(&pdev->dev, "iface_clk");
	if (IS_ERR(mdp4_kms->pclk))
		mdp4_kms->pclk = NULL;

	mdp4_kms->axi_clk = devm_clk_get(&pdev->dev, "bus_clk");
	if (IS_ERR(mdp4_kms->axi_clk)) {
		DRM_DEV_ERROR(dev->dev, "failed to get axi_clk\n");
		ret = PTR_ERR(mdp4_kms->axi_clk);
		goto fail;
	}

	clk_set_rate(mdp4_kms->clk, max_clk);

	read_mdp_hw_revision(mdp4_kms, &major, &minor);

	if (major != 4) {
		DRM_DEV_ERROR(dev->dev, "unexpected MDP version: v%d.%d\n",
			      major, minor);
		ret = -ENXIO;
		goto fail;
	}

	mdp4_kms->rev = minor;

	if (mdp4_kms->rev >= 2) {
		mdp4_kms->lut_clk = devm_clk_get(&pdev->dev, "lut_clk");
		if (IS_ERR(mdp4_kms->lut_clk)) {
			DRM_DEV_ERROR(dev->dev, "failed to get lut_clk\n");
			ret = PTR_ERR(mdp4_kms->lut_clk);
			goto fail;
		}
		clk_set_rate(mdp4_kms->lut_clk, max_clk);
	}

	pm_runtime_enable(dev->dev);
	mdp4_kms->rpm_enabled = true;

	/* make sure things are off before attaching iommu (bootloader could
	 * have left things on, in which case we'll start getting faults if
	 * we don't disable):
	 */
	mdp4_enable(mdp4_kms);

	mdp4_write(mdp4_kms, REG_MDP4_DTV_ENABLE, 0);
	mdp4_write(mdp4_kms, REG_MDP4_LCDC_ENABLE, 0);
	mdp4_write(mdp4_kms, REG_MDP4_DSI_ENABLE, 0);

	if (v500) {
		/* Let the bootloader's last frame finish with the clocks running. */
		msleep(20);

	}
	/* Reinitialize the core after quiescing firmware scanout. */
	ret = reset_control_reset(mdp4_kms->reset);
	mdp4_disable(mdp4_kms);
	if (ret)
		goto fail;
	if (!v500)
		mdelay(16);

	iommu = iommu_domain_alloc(pdev->dev.bus);
	if (iommu) {
		struct msm_mmu *mmu = msm_iommu_new(&pdev->dev, iommu);

		aspace  = msm_gem_address_space_create(mmu,
			"mdp4", 0x1000, 0x100000000 - 0x1000);

		if (IS_ERR(aspace)) {
			if (!IS_ERR(mmu))
				mmu->funcs->destroy(mmu);
			ret = PTR_ERR(aspace);
			goto fail;
		}

		kms->aspace = aspace;
	} else {
		DRM_DEV_INFO(dev->dev, "no iommu, fallback to phys "
				"contig buffers for scanout\n");
		aspace = NULL;
	}

	ret = modeset_init(mdp4_kms);
	if (ret) {
		DRM_DEV_ERROR(dev->dev, "modeset_init failed: %d\n", ret);
		goto fail;
	}

	mdp4_kms->blank_cursor_bo = msm_gem_new(dev, SZ_16K, MSM_BO_WC | MSM_BO_SCANOUT);
	if (IS_ERR(mdp4_kms->blank_cursor_bo)) {
		ret = PTR_ERR(mdp4_kms->blank_cursor_bo);
		DRM_DEV_ERROR(dev->dev, "could not allocate blank-cursor bo: %d\n", ret);
		mdp4_kms->blank_cursor_bo = NULL;
		goto fail;
	}

	ret = msm_gem_get_and_pin_iova(mdp4_kms->blank_cursor_bo, kms->aspace,
			&mdp4_kms->blank_cursor_iova);
	if (ret) {
		DRM_DEV_ERROR(dev->dev, "could not pin blank-cursor bo: %d\n", ret);
		goto fail;
	}

	dev->mode_config.min_width = 0;
	dev->mode_config.min_height = 0;
	dev->mode_config.max_width = 2048;
	dev->mode_config.max_height = 2048;

	return 0;

fail:
	if (kms)
		mdp4_destroy(kms);

	return ret;
}

#if IS_REACHABLE(CONFIG_KRAITCC) && IS_ENABLED(CONFIG_SUSPEND) && IS_ENABLED(CONFIG_CPU_FREQ)
static struct mdp4_kms *mdp4_v500_standby_kms(struct device *dev)
{
	struct msm_drm_private *priv = dev_get_drvdata(dev);

	if (!priv || !priv->kms || !of_machine_is_compatible("lg,v500") ||
	    v500_krait_standby_is_charger_boot())
		return NULL;
	return to_mdp4_kms(to_mdp_kms(priv->kms));
}

static int mdp4_standby_clocks(struct mdp4_kms *mdp4_kms, bool enable)
{
	struct clk_bulk_data clocks[] = {
		{ .clk = mdp4_kms->clk },
		{ .clk = mdp4_kms->pclk },
		{ .clk = mdp4_kms->lut_clk },
		{ .clk = mdp4_kms->axi_clk },
	};

	if (enable)
		return clk_bulk_prepare_enable(ARRAY_SIZE(clocks), clocks);
	clk_bulk_disable_unprepare(ARRAY_SIZE(clocks), clocks);
	return 0;
}

static int mdp4_system_suspend(struct device *dev)
{
	struct mdp4_kms *mdp4_kms = mdp4_v500_standby_kms(dev);
	bool platform = v500_krait_platform_clocks_requested();
	struct mdp4_ebi1_vote *vote;
	u32 scanout;
	int ret;

	if (!mdp4_kms || (!platform && pm_suspend_target_state != PM_SUSPEND_TO_IDLE) ||
	    !clk_rpm_v500_standby_ebi_l2_enabled())
		return 0;
	if (!mdp4_kms->ebi1)
		return platform ? -ENODEV : 0;
	vote = mdp4_kms->ebi1;

	/* msm_pm_prepare() has already performed the blocking DRM disable. */
	ret = mdp4_standby_clocks(mdp4_kms, true);
	if (ret)
		return platform ? ret : 0;
	scanout = mdp4_read(mdp4_kms, REG_MDP4_DSI_ENABLE) |
		  mdp4_read(mdp4_kms, REG_MDP4_DTV_ENABLE) |
		  mdp4_read(mdp4_kms, REG_MDP4_LCDC_ENABLE);
	mdp4_standby_clocks(mdp4_kms, false);
	if (scanout & BIT(0)) {
		dev_info(dev, "V500 standby EBI1: MDP4 still scanning out\n");
		return platform ? -EBUSY : 0;
	}

	mutex_lock(&vote->lock);
	ret = clk_set_min_rate(vote->clk, 0);
	if (!ret) {
		mdp4_put_ebi1_vote(vote);
		vote->floor = 0;
		vote->system_released = true;
		dev_info(dev, "V500 standby EBI1: MDP4 vote released after scanout\n");
	}
	mutex_unlock(&vote->lock);
	return platform ? ret : 0;
}

static int mdp4_system_resume(struct device *dev)
{
	struct mdp4_kms *mdp4_kms = mdp4_v500_standby_kms(dev);
	struct mdp4_ebi1_vote *vote;
	int ret;

	if (!mdp4_kms || !mdp4_kms->ebi1)
		return 0;
	vote = mdp4_kms->ebi1;
	if (!vote->system_released)
		return 0;
	if (!v500_krait_standby_l2_is_ready())
		return -EBUSY;

	mutex_lock(&vote->lock);
	ret = mdp4_enable_ebi1_vote(vote);
	if (!ret)
		ret = clk_rpm_v500_ebi1_confirm(V500_MDP4_EBI1_HZ);
	if (ret)
		dev_err(dev, "V500 standby EBI1: MDP4 restore failed (%d)\n", ret);
	else
		vote->system_released = false;
	mutex_unlock(&vote->lock);
	return ret;
}

static void mdp4_pm_complete(struct device *dev)
{
	/* Never restart the hardware scanout before the high vote is ACKed. */
	if (!mdp4_system_resume(dev))
		msm_pm_complete(dev);
}

#define V500_MDP4_STANDBY_OPS \
	.suspend = mdp4_system_suspend, \
	.resume = mdp4_system_resume, \
	.complete = mdp4_pm_complete
#else
#define V500_MDP4_STANDBY_OPS .complete = msm_pm_complete
#endif

static const struct dev_pm_ops mdp4_pm_ops = {
	.prepare = msm_pm_prepare,
	V500_MDP4_STANDBY_OPS,
};

static int mdp4_probe(struct platform_device *pdev)
{
	return msm_drv_probe(&pdev->dev, mdp4_kms_init);
}

static int mdp4_remove(struct platform_device *pdev)
{
	component_master_del(&pdev->dev, &msm_drm_ops);

	return 0;
}

static const struct of_device_id mdp4_dt_match[] = {
	{ .compatible = "qcom,mdp4" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, mdp4_dt_match);

static struct platform_driver mdp4_platform_driver = {
	.probe      = mdp4_probe,
	.remove     = mdp4_remove,
	.shutdown   = msm_drv_shutdown,
	.driver     = {
		.name   = "mdp4",
		.of_match_table = mdp4_dt_match,
		.pm     = &mdp4_pm_ops,
	},
};

void __init msm_mdp4_register(void)
{
	platform_driver_register(&mdp4_platform_driver);
}

void __exit msm_mdp4_unregister(void)
{
	platform_driver_unregister(&mdp4_platform_driver);
}
