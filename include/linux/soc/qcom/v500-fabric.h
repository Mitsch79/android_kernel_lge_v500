/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __QCOM_V500_FABRIC_H
#define __QCOM_V500_FABRIC_H
#include <linux/kconfig.h>
#include <linux/types.h>

/* Byte/s per path, except where a driver passes its hardware rate to
 * the profile helper. All callers must be sleepable. One instance of
 * each listed device exists on the AWIFI board.
 */
enum v500_master {
	V500_MDP0, V500_MDP1, V500_GPU, V500_VFE, V500_VENC, V500_VDEC,
	V500_CODEC_CPU, V500_USB, V500_SDCC, V500_MASTERS
};

#if IS_REACHABLE(CONFIG_QCOM_CLK_RPM)
int v500_fabric_vote(enum v500_master master, u32 ab, u32 ib);
int v500_fabric_display(u32 ab0, u32 ab1, u32 ib);
int v500_fabric_codec(unsigned long hz);
int v500_fabric_start(void);
#else
static inline int v500_fabric_vote(enum v500_master master, u32 ab, u32 ib) { return 0; }
static inline int v500_fabric_display(u32 a, u32 b, u32 i) { return 0; }
static inline int v500_fabric_codec(unsigned long hz) { return 0; }
static inline int v500_fabric_start(void) { return 0; }
#endif

static inline int v500_gpu_bus(unsigned long hz)
{
	/* LG board-awifi-gpu.c, KGSL_CONVERT_TO_MBPS is decimal. */
	u32 rate = hz > 320000000 ? 4264000000U : hz > 200000000 ? 2656000000U :
		   hz > 128000000 ? 2000000000U : hz > 27000000 ? 1000000000U : 0;

	return v500_fabric_vote(V500_GPU, 0, rate);
}
#endif
