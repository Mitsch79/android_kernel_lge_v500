/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _V500_CAMERA_VFE_H
#define _V500_CAMERA_VFE_H

#include <linux/types.h>

struct device;

#define V500_FRONT_NV21_WIDTH		640
#define V500_FRONT_NV21_HEIGHT		480
#define V500_FRONT_NV21_HD_WIDTH	1280
#define V500_FRONT_NV21_HD_HEIGHT	720
#define V500_FRONT_SENSOR_WIDTH		1296
#define V500_FRONT_SENSOR_HEIGHT	1040

struct v500_vfe_frames {
	u32 stride;
	u32 completed;
	u32 written[2];
	u32 crc[2];
};

int v500_vfe_start_capture(struct device *dev, u32 width, u32 height, bool trace_sof);
int v500_vfe_start_nv21_capture(struct device *dev, u32 width, u32 height,
				u32 out_width, u32 out_height);
int v500_vfe_wait_capture(struct device *dev, bool trace_sof);
int v500_vfe_end_capture(struct device *dev, struct v500_vfe_frames *frames);
int v500_vfe_copy_frame(struct device *dev, void *data, size_t size, u64 *timestamp);

#endif
