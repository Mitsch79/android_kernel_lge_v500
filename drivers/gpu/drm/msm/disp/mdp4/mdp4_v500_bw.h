/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __MDP4_V500_BW_H__
#define __MDP4_V500_BW_H__

/* LG AWIFI board-awifi-display.c and mdp4_overlay.c. Preserve LG's
 * truncation at each step. DRM supplies sizes in pixels, rates in Hz.
 * Limit the inputs before multiplication (including vertical scaling).
 */
struct v500_bw {
	u64 ab, ib;
	u32 pipes, fps;
};

static bool v500_bw_add(struct v500_bw *bw, u32 w, u32 h, u32 dst_h, u32 cpp)
{
	u64 quota;

	if (!w || !h || !dst_h || !cpp || !bw->fps ||
	    w > 8192 || h > 8192 || cpp > 4 || bw->fps > 240 || bw->pipes >= 8)
		return false;

	quota = ((u64)w * h * bw->fps * cpp) >> 16;
	quota = div_u64(quota * 160, 100);
	if (h > dst_h)
		quota = div_u64(quota * h, dst_h);
	bw->ab += quota << 16;
	bw->ib += div_u64(quota * 180, 100) << 16;
	bw->pipes++;
	return true;
}

static unsigned long v500_bw_rate(struct v500_bw *bw)
{
	u64 peak;

	/* LG applies the sum of the instantaneous quotas to both ports.
	 * The common EBI1 clock therefore sees their maximum, not twice
	 * the sum. No BLT, writeback or border fill on the DRM DSI path.
	 */
	bw->ab = ALIGN(bw->ab, 0x4000000ULL);
	bw->ib = ALIGN(bw->ib, 0x4000000ULL);
	peak = min(max(bw->ab, bw->ib), 3080000000ULL);

	/* 8-byte EBI channel. Round up to a supported active clock.
	 * Krait also needs at least 133 MHz while awake.
	 */
	if (peak <= 8ULL * 133000000)
		return 133000000;
	if (peak <= 8ULL * 200000000)
		return 200000000;
	return 400000000;
}

#endif
