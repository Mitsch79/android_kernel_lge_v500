// SPDX-License-Identifier: GPL-2.0-only
#include <linux/bitfield.h>
#include <linux/clk.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/kthread.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/regulator/consumer.h>
#include <linux/sched/task.h>
#include <media/v4l2-common.h>
#include <media/v4l2-subdev.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-device.h>
#include <media/v4l2-ioctl.h>
#include <media/videobuf2-v4l2.h>
#include <media/videobuf2-vmalloc.h>

#include "v500-camera-vfe.h"

#define CSID_VERSION			0x00
#define CSID_CONTROL			0x04
#define CSID_RESET			0x08
#define CSID_CID_LUT_VC0		0x0c
#define CSID_CID_CONFIG(n)		(0x1c + 4 * (n))
#define CSID_IRQ_CLEAR			0x5c
#define CSID_IRQ_MASK			0x60
#define CSID_IRQ_STATUS			0x64
#define CSID_CAPTURED_SHORT		0x70
#define CSID_CAPTURED_LONG		0x74
#define CSID_PACKETS			0x8c
#define CSID_ECC_ERRORS			0x90
#define CSID_CRC_ERRORS			0x94
#define CSID_TG_CTRL			0x9c
#define CSID_TG_VC_CONFIG		0xa0
#define CSID_TG_SIZE			0xa8
#define CSID_TG_DATA_TYPE		0xac
#define CSID_TG_PATTERN			0xb0
#define CSID_TG_START			0xa06437
#define CSID_TG_STOP			0xa06436
#define CSID_TG_RAW10_BYTES		800
#define CSID_TG_LINES			480
#define CSID_RESET_DONE			BIT(11)
#define CSID_RESET_ALL			GENMASK(14, 0)
#define CSID_DEBUG_IRQS			0x7f010800
#define CSID_LANE_COUNT			GENMASK(1, 0)
#define CSID_LANE_ASSIGN		GENMASK(9, 2)
#define CSID_LEGACY_PHY_ENABLE		GENMASK(13, 10)
#define CSID_RAW10_DATA_TYPE		0x2b
#define CSID_EMBEDDED_DATA_TYPE		0x12
#define CSID_RESERVED_DATA_TYPE		0x13
#define CSID_CID_ENABLE			3
#define CSID_DECODE_RAW8		(1 << 4)
#define CSID_DECODE_RAW10		(2 << 4)

#define PHY_LANE_CONFIG(n)		(0x04 + 0x40 * (n))
#define PHY_LANE_SETTLE(n)		(0x08 + 0x40 * (n))
#define PHY_CLOCK_CONFIG		0x104
#define PHY_CLOCK_SETTLE		0x108
#define PHY_RESET			0x140
#define PHY_POWER			0x144
#define PHY_VERSION			0x180
#define PHY_IRQ_STATUS(n)		(0x180 + 4 * (n))
#define PHY_IRQ_MASK(n)			(0x1a0 + 4 * (n))
#define PHY_IRQ_CLEAR(n)		(0x1c0 + 4 * (n))
#define PHY_CLOCK_IRQS			0x24
#define PHY_DATA_IRQS			0x6f
#define PHY_INIT_TIME			0x1e0
#define PHY_WAKEUP_TIME			0x1e8

#define CSI_CORE_RATE			177780000UL
#define CSI_TIMING_RATE			177780000UL
#define CSI_ANALOG_LOAD_UA		20000

#define ISPIF_RESET			0x000
#define ISPIF_INTF_CMD			0x004
#define ISPIF_CTRL			0x008
#define ISPIF_INPUT			0x00c
#define ISPIF_PIX0_CIDS			0x010
#define ISPIF_RDI0_CIDS			0x014
#define ISPIF_PIX0_STATUS		0x024
#define ISPIF_RDI0_STATUS		0x028
#define ISPIF_IRQ_MASK			0x100
#define ISPIF_IRQ_CLEAR			0x104
#define ISPIF_IRQ_STATUS		0x108
#define ISPIF_IRQ_GLOBAL_CLEAR		0x124
#define ISPIF_RESET_ALL			0xfe0f1fff
#define ISPIF_RESET_RDI0		(BIT(7) | BIT(6) | BIT(0))
#define ISPIF_RESET_PIX0		(BIT(4) | BIT(3) | BIT(0))
#define ISPIF_RESET_DONE		BIT(27)
#define ISPIF_RAW0_OVERFLOW		BIT(25)
#define ISPIF_RDI0_VC0_SOF		BIT(13)
#define ISPIF_PIX0_OVERFLOW		BIT(12)
#define ISPIF_PIX0_VC0_SOF		BIT(0)
#define ISPIF_ROUTE_IDLE		0xf
#define ISPIF_CMD_START			1
#define ISPIF_CMD_ABORT			2

struct v500_ispif {
	struct device *dev;
	void __iomem *base;
	struct clk_bulk_data *clocks;
	struct clk *rdi;
	struct clk *pix;
	int num_clocks;
};

struct v500_video {
	struct device *csi_dev;
	struct v4l2_subdev *sensor;
	struct v4l2_device v4l2;
	struct video_device vdev;
	struct vb2_queue queue;
	struct mutex lock;
	spinlock_t buffers_lock;
	struct list_head buffers;
	struct task_struct *thread;
	struct v4l2_pix_format format;
	bool supports_nv21;
	u32 sequence;
};

struct v500_video_buffer {
	struct vb2_v4l2_buffer vb;
	struct list_head queue;
};

struct v500_csi {
	void __iomem *csid;
	void __iomem *phy;
	struct completion reset_done;
	struct mutex lock;
	struct clk_bulk_data *clocks;
	struct clk *core;
	struct regulator *supply;
	struct v500_video *video;
	int num_clocks;
	int irq;
	u32 lane_mask;
	u32 lane_assign;
	u32 settle;
	u32 id;
};

struct csi_counters {
	u32 packets;
	u32 ecc;
	u32 crc;
};

enum v500_csi_exercise {
	V500_CSI_SENSOR_PACKETS,
	V500_CSI_SENSOR_FRAMES,
	V500_CSI_PATTERN_PACKETS,
	V500_CSI_PATTERN_FRAMES,
	V500_CSI_SENSOR_PIX0,
	V500_CSI_SENSOR_CAPTURE,
	V500_CSI_PATTERN_CAPTURE,
	V500_CSI_VIDEO_CAPTURE,
	V500_CSI_PIX0_RESET_ONLY,
};

static int v500_video_transfer(struct v500_video *video, struct device *vfe_dev);

struct v500_ispif_route {
	u32 cids;
	u32 status;
	u32 reset;
	u32 sof;
	u32 overflow;
	u8 csid_shift;
	u8 command_shift;
};

static const struct v500_ispif_route v500_route_rdi0 = {
	.cids = ISPIF_RDI0_CIDS,
	.status = ISPIF_RDI0_STATUS,
	.reset = ISPIF_RESET_RDI0,
	.sof = ISPIF_RDI0_VC0_SOF,
	.overflow = ISPIF_RAW0_OVERFLOW,
	.csid_shift = 4,
	.command_shift = 8,
};

static const struct v500_ispif_route v500_route_pix0 = {
	.cids = ISPIF_PIX0_CIDS,
	.status = ISPIF_PIX0_STATUS,
	.reset = ISPIF_RESET_PIX0,
	.sof = ISPIF_PIX0_VC0_SOF,
	.overflow = ISPIF_PIX0_OVERFLOW,
};

static irqreturn_t v500_csid_irq(int irq, void *data)
{
	struct v500_csi *csi = data;
	u32 status = readl(csi->csid + CSID_IRQ_STATUS);

	writel(status, csi->csid + CSID_IRQ_CLEAR);
	if (status & CSID_RESET_DONE)
		complete(&csi->reset_done);

	return status ? IRQ_HANDLED : IRQ_NONE;
}

static int v500_csid_configure(struct v500_csi *csi)
{
	unsigned int lanes = hweight32(csi->lane_mask);
	u32 control = FIELD_PREP(CSID_LANE_COUNT, lanes - 1) |
		      FIELD_PREP(CSID_LANE_ASSIGN, csi->lane_assign) |
		      CSID_LEGACY_PHY_ENABLE;
	unsigned long done;
	u32 status;

	reinit_completion(&csi->reset_done);
	writel(CSID_RESET_DONE, csi->csid + CSID_IRQ_CLEAR);
	writel(CSID_RESET_DONE, csi->csid + CSID_IRQ_MASK);
	enable_irq(csi->irq);
	writel(CSID_RESET_ALL, csi->csid + CSID_RESET);
	done = wait_for_completion_timeout(&csi->reset_done, msecs_to_jiffies(100));
	disable_irq(csi->irq);
	if (!done) {
		status = readl(csi->csid + CSID_IRQ_STATUS);
		if (!(status & CSID_RESET_DONE))
			return -ETIMEDOUT;
		writel(status, csi->csid + CSID_IRQ_CLEAR);
	}
	writel(0, csi->csid + CSID_IRQ_MASK);

	writel(control, csi->csid + CSID_CONTROL);
	writel(CSID_RAW10_DATA_TYPE | (CSID_EMBEDDED_DATA_TYPE << 8) |
	       (CSID_RESERVED_DATA_TYPE << 16),
	       csi->csid + CSID_CID_LUT_VC0);
	writel(CSID_CID_ENABLE | CSID_DECODE_RAW10, csi->csid + CSID_CID_CONFIG(0));
	writel(CSID_CID_ENABLE | CSID_DECODE_RAW8, csi->csid + CSID_CID_CONFIG(1));
	writel(CSID_CID_ENABLE | CSID_DECODE_RAW8, csi->csid + CSID_CID_CONFIG(2));
	status = CSID_DEBUG_IRQS | (GENMASK(lanes - 1, 0) << 20);
	writel(status, csi->csid + CSID_IRQ_CLEAR);
	writel(status, csi->csid + CSID_IRQ_MASK);
	return 0;
}

static u32 v500_dphy_configure(struct v500_csi *csi)
{
	unsigned int lane;
	u32 version;

	writel(1, csi->phy + PHY_RESET);
	usleep_range(5000, 8000);
	writel(0, csi->phy + PHY_RESET);
	version = readl(csi->phy + PHY_VERSION);
	for (lane = 0; lane < 8; lane++)
		writel(0, csi->phy + PHY_IRQ_MASK(lane));

	writel(1, csi->phy + PHY_INIT_TIME);
	writel(1, csi->phy + PHY_WAKEUP_TIME);
	writel((csi->lane_mask << 2) | 3, csi->phy + PHY_POWER);
	writel(0x10, csi->phy + PHY_CLOCK_CONFIG);
	writel(csi->settle, csi->phy + PHY_CLOCK_SETTLE);
	writel(PHY_CLOCK_IRQS, csi->phy + PHY_IRQ_MASK(0));
	writel(PHY_CLOCK_IRQS, csi->phy + PHY_IRQ_CLEAR(0));
	for (lane = 0; lane < 4; lane++) {
		if (!(csi->lane_mask & BIT(lane)))
			continue;
		writel(0x10, csi->phy + PHY_LANE_CONFIG(lane));
		writel(csi->settle, csi->phy + PHY_LANE_SETTLE(lane));
		writel(PHY_DATA_IRQS, csi->phy + PHY_IRQ_MASK(lane + 1));
		writel(PHY_DATA_IRQS, csi->phy + PHY_IRQ_CLEAR(lane + 1));
	}
	msleep(20);
	return version;
}

static struct csi_counters v500_csi_read_counters(struct v500_csi *csi)
{
	return (struct csi_counters) {
		.packets = readl(csi->csid + CSID_PACKETS),
		.ecc = readl(csi->csid + CSID_ECC_ERRORS),
		.crc = readl(csi->csid + CSID_CRC_ERRORS),
	};
}

static void v500_csi_pattern_start(struct v500_csi *csi)
{
	/* VC0, one RAW10 data type, a 640-pixel payload and 480 lines. */
	writel((0x7f << 24) | (0x3ff << 13), csi->csid + CSID_TG_VC_CONFIG);
	writel((CSID_TG_RAW10_BYTES << 16) | CSID_TG_LINES, csi->csid + CSID_TG_SIZE);
	writel(CSID_RAW10_DATA_TYPE, csi->csid + CSID_TG_DATA_TYPE);
	writel(0, csi->csid + CSID_TG_PATTERN);
	writel(CSID_TG_START, csi->csid + CSID_TG_CTRL);
}

static void v500_ispif_clear(struct v500_ispif *ispif, u32 status)
{
	writel(status, ispif->base + ISPIF_IRQ_CLEAR);
	writel(1, ispif->base + ISPIF_IRQ_GLOBAL_CLEAR);
}

static int v500_ispif_reset(struct v500_ispif *ispif, u32 command)
{
	u32 status;
	int ret;

	v500_ispif_clear(ispif, ISPIF_RESET_DONE);
	writel(command, ispif->base + ISPIF_RESET);
	ret = readl_poll_timeout(ispif->base + ISPIF_IRQ_STATUS, status,
				 status & ISPIF_RESET_DONE, 40, 100000);
	if (ret)
		dev_err(ispif->dev, "reset %#x timeout, readback=%#x irq=%#x mask=%#x\n",
			command, readl(ispif->base + ISPIF_RESET), status,
			readl(ispif->base + ISPIF_IRQ_MASK));
	v500_ispif_clear(ispif, ISPIF_RESET_DONE);
	return ret;
}

static int v500_ispif_start(struct v500_ispif *ispif, struct v500_csi *csi,
			   const struct v500_ispif_route *route, bool reset_only)
{
	struct clk *clk = route == &v500_route_pix0 ? ispif->pix : ispif->rdi;
	u32 mask = route->sof | route->overflow;
	u32 input;
	int ret;

	ret = pm_runtime_resume_and_get(ispif->dev);
	if (ret)
		return ret;
	ret = clk_set_parent(clk, csi->core);
	if (ret)
		goto power_off;
	ret = clk_bulk_prepare_enable(ispif->num_clocks, ispif->clocks);
	if (ret)
		goto power_off;

	writel(ISPIF_RESET_DONE, ispif->base + ISPIF_IRQ_MASK);
	if (reset_only) {
		ret = v500_ispif_reset(ispif, route->reset);
		goto disable;
	}
	ret = v500_ispif_reset(ispif, ISPIF_RESET_ALL);
	if (ret)
		goto disable;
	input = readl(ispif->base + ISPIF_INPUT) & ~(3 << route->csid_shift);
	writel(input | (csi->id << route->csid_shift),
	       ispif->base + ISPIF_INPUT);
	writel(BIT(0), ispif->base + route->cids);
	writel(0x40, ispif->base + ISPIF_CTRL);
	ret = v500_ispif_reset(ispif, route->reset);
	if (ret)
		goto disable;
	writel(mask, ispif->base + ISPIF_IRQ_MASK);
	v500_ispif_clear(ispif, mask);
	writel((U32_MAX & ~(3 << route->command_shift)) |
	       (ISPIF_CMD_START << route->command_shift),
	       ispif->base + ISPIF_INTF_CMD);
	return 0;

disable:
	writel(0, ispif->base + ISPIF_IRQ_MASK);
	writel(0, ispif->base + route->cids);
	clk_bulk_disable_unprepare(ispif->num_clocks, ispif->clocks);
power_off:
	pm_runtime_put_sync(ispif->dev);
	return ret;
}

static void v500_ispif_stop(struct v500_ispif *ispif, const struct v500_ispif_route *route)
{
	u32 status;

	writel((U32_MAX & ~(3 << route->command_shift)) |
	       (ISPIF_CMD_ABORT << route->command_shift),
	       ispif->base + ISPIF_INTF_CMD);
	if (readl_poll_timeout(ispif->base + route->status, status,
			       (status & 0xf) == ISPIF_ROUTE_IDLE, 40, 100000))
		dev_warn(ispif->dev, "ISPIF route did not return idle: %#x\n", status);
	writel(0, ispif->base + ISPIF_IRQ_MASK);
	writel(0, ispif->base + route->cids);
	v500_ispif_clear(ispif, route->sof | route->overflow);
	clk_bulk_disable_unprepare(ispif->num_clocks, ispif->clocks);
	pm_runtime_put_sync(ispif->dev);
}

static unsigned int v500_ispif_count_frames(struct v500_ispif *ispif,
					  const struct v500_ispif_route *route,
					  unsigned int *overflows)
{
	ktime_t deadline = ktime_add_ms(ktime_get(), 300);
	unsigned int count = 0;
	u32 status;

	do {
		status = readl(ispif->base + ISPIF_IRQ_STATUS) &
			 (route->sof | route->overflow);
		if (status) {
			v500_ispif_clear(ispif, status);
			count += !!(status & route->sof);
			*overflows += !!(status & route->overflow);
		}
		usleep_range(1000, 1500);
	} while (ktime_before(ktime_get(), deadline));
	return count;
}

static struct platform_device *v500_find_platform(struct device *dev, const char *property)
{
	struct platform_device *pdev;
	struct device_node *node = of_parse_phandle(dev->of_node, property, 0);

	if (!node)
		return NULL;
	pdev = of_find_device_by_node(node);
	of_node_put(node);
	return pdev;
}

static ssize_t v500_csi_run(struct device *dev, enum v500_csi_exercise exercise, char *buf)
{
	struct v500_csi *csi = dev_get_drvdata(dev);
	bool reset_only = exercise == V500_CSI_PIX0_RESET_ONLY;
	bool pattern = exercise == V500_CSI_PATTERN_PACKETS ||
		       exercise == V500_CSI_PATTERN_FRAMES ||
		       exercise == V500_CSI_PATTERN_CAPTURE || reset_only;
	bool route = exercise != V500_CSI_SENSOR_PACKETS && exercise != V500_CSI_PATTERN_PACKETS;
	bool video = exercise == V500_CSI_VIDEO_CAPTURE;
	bool nv21 = video && csi->video->format.pixelformat == V4L2_PIX_FMT_NV21;
	bool capture = exercise == V500_CSI_SENSOR_CAPTURE || exercise == V500_CSI_PATTERN_CAPTURE || video;
	bool pixel = exercise == V500_CSI_SENSOR_PIX0 || capture || reset_only;
	const struct v500_ispif_route *ispif_route = pixel ? &v500_route_pix0 : &v500_route_rdi0;
	struct csi_counters idle_begin, start, streaming;
	struct platform_device *ispif_pdev = NULL;
	struct platform_device *vfe_pdev = NULL;
	struct v4l2_subdev_format fmt = { .which = V4L2_SUBDEV_FORMAT_ACTIVE };
	struct v500_vfe_frames captured = { };
	struct v500_ispif *ispif = NULL;
	struct device_node *sensor_node;
	struct i2c_client *client;
	struct v4l2_subdev *sensor;
	unsigned int frames = 0, overflows = 0;
	u32 version, phy_version = 0;
	u32 width = 640, height = 480;
	int voltage, ret, capture_ret = 0;

	sensor_node = of_parse_phandle(dev->of_node, "qcom,sensor", 0);
	if (!sensor_node)
		return -EINVAL;
	client = of_find_i2c_device_by_node(sensor_node);
	of_node_put(sensor_node);
	if (!client)
		return -ENODEV;

	if (!mutex_trylock(&csi->lock)) {
		put_device(&client->dev);
		return -EBUSY;
	}
	if (route) {
		ispif_pdev = v500_find_platform(dev, "qcom,ispif");
		if (!ispif_pdev) {
			ret = -ENODEV;
			goto unlock_csi;
		}
		/* The shared ISPIF routes one camera at a time. */
		if (!device_trylock(&ispif_pdev->dev)) {
			ret = -EBUSY;
			goto put_ispif;
		}
		if (ispif_pdev->dev.driver)
			ispif = platform_get_drvdata(ispif_pdev);
		if (!ispif) {
			ret = -ENODEV;
			goto unlock_ispif;
		}
	}
	if (capture) {
		vfe_pdev = v500_find_platform(dev, "qcom,vfe");
		if (!vfe_pdev) {
			ret = -ENODEV;
			goto unlock_ispif;
		}
		if (!device_trylock(&vfe_pdev->dev)) {
			ret = -EBUSY;
			goto put_vfe;
		}
		if (!vfe_pdev->dev.driver || !platform_get_drvdata(vfe_pdev)) {
			ret = -ENODEV;
			goto unlock_vfe;
		}
	}
	if (!video)
		device_lock(&client->dev);
	ret = -ENODEV;
	if (!client->dev.driver ||
	    strcmp(client->dev.driver->name, "v500-camera-sensors"))
		goto unlock;
	sensor = i2c_get_clientdata(client);
	if (capture && !pattern) {
		ret = v4l2_subdev_call(sensor, pad, get_fmt, NULL, &fmt);
		if (ret)
			goto unlock;
		width = fmt.format.width;
		height = fmt.format.height;
	}

	ret = regulator_set_load(csi->supply, CSI_ANALOG_LOAD_UA);
	if (ret)
		goto unlock;
	ret = regulator_enable(csi->supply);
	if (ret)
		goto release_load;
	voltage = regulator_get_voltage(csi->supply);
	if (voltage != 1200000) {
		dev_err(dev, "unexpected CSI analog voltage %d uV\n", voltage);
		ret = voltage < 0 ? voltage : -EINVAL;
		goto disable_supply;
	}
	ret = clk_bulk_prepare_enable(csi->num_clocks, csi->clocks);
	if (ret)
		goto disable_supply;

	if (!pattern) {
		ret = v4l2_subdev_call(sensor, core, s_power, 1);
		if (ret)
			goto disable_clocks;
	}

	version = readl(csi->csid + CSID_VERSION);
	if (version != 0x02000011) {
		dev_err(dev, "unexpected CSID version %#x\n", version);
		ret = -ENODEV;
		goto disable_sensor;
	}
	ret = v500_csid_configure(csi);
	if (ret) {
		dev_err(dev, "CSID reset did not complete, version=%#x reset=%#x mask=%#x status=%#x\n",
			version, readl(csi->csid + CSID_RESET),
			readl(csi->csid + CSID_IRQ_MASK), readl(csi->csid + CSID_IRQ_STATUS));
		goto disable_phy;
	}
	if (!pattern)
		phy_version = v500_dphy_configure(csi);
	idle_begin = v500_csi_read_counters(csi);
	msleep(100);
	start = v500_csi_read_counters(csi);

	if (ispif) {
		ret = v500_ispif_start(ispif, csi, ispif_route, reset_only);
		if (ret) {
			dev_err(dev, "cannot start ISPIF %s: %d\n", pixel ? "PIX0" : "RDI0", ret);
			goto disable_phy;
		}
		if (reset_only) {
			ret = sysfs_emit(buf, "csid=%#x source=%u pix0_reset=%#x acknowledged=1\n",
					 version, csi->id, ispif_route->reset);
			goto disable_phy;
		}
	}
	if (capture) {
		if (nv21)
			ret = v500_vfe_start_nv21_capture(&vfe_pdev->dev, width, height,
							 csi->video->format.width, csi->video->format.height);
		else
			ret = v500_vfe_start_capture(&vfe_pdev->dev, width, height, pattern);
		if (ret) {
			dev_err(dev, "cannot prepare VFE capture: %d\n", ret);
			goto disable_ispif;
		}
	}
	if (pattern) {
		v500_csi_pattern_start(csi);
	} else {
		ret = v4l2_subdev_call(sensor, video, s_stream, 1);
		if (ret)
			goto end_capture;
	}
	if (video)
		capture_ret = v500_video_transfer(csi->video, &vfe_pdev->dev);
	else if (capture)
		capture_ret = v500_vfe_wait_capture(&vfe_pdev->dev, pattern);
	else if (ispif)
		frames = v500_ispif_count_frames(ispif, ispif_route, &overflows);
	else
		msleep(300);
	streaming = v500_csi_read_counters(csi);
	if (pattern && capture) {
		u32 irq = readl(ispif->base + ISPIF_IRQ_STATUS);

		dev_info(dev, "PIX0 RAW10 pattern: ispif_sof=%u irq=%#x route=%#x cids=%#x input=%#x\n",
			 !!(irq & ispif_route->sof), irq, readl(ispif->base + ispif_route->status),
			 readl(ispif->base + ispif_route->cids), readl(ispif->base + ISPIF_INPUT));
	}
	if (!pattern)
		dev_info(dev, "CSI stream phy-status=%#x/%#x/%#x csid-status=%#x short=%#x long=%#x\n",
			 readl(csi->phy + PHY_IRQ_STATUS(0)), readl(csi->phy + PHY_IRQ_STATUS(1)),
			 readl(csi->phy + PHY_IRQ_STATUS(2)), readl(csi->csid + CSID_IRQ_STATUS),
			 readl(csi->csid + CSID_CAPTURED_SHORT), readl(csi->csid + CSID_CAPTURED_LONG));
	if (pattern) {
		writel(CSID_TG_STOP, csi->csid + CSID_TG_CTRL);
	} else {
		ret = v4l2_subdev_call(sensor, video, s_stream, 0);
	}

end_capture:
	if (capture) {
		int end_ret = v500_vfe_end_capture(&vfe_pdev->dev, video ? NULL : &captured);

		if (!ret)
			ret = capture_ret ? capture_ret : end_ret;
	}
	if (ret)
		goto disable_ispif;
	if (video) {
		ret = 0;
	} else if (capture) {
		ret = sysfs_emit(buf, "raw10=%ux%u stride=%u completed=%u written=%u,%u crc32=%08x,%08x\n",
				 width, height, captured.stride, captured.completed,
				 captured.written[0], captured.written[1], captured.crc[0], captured.crc[1]);
	} else if (pattern && !route) {
		ret = sysfs_emit(buf, "csid=%#x generator=640x480 stream_packets=%u status=%#x short=%#x long=%#x\n",
				 version, streaming.packets - start.packets,
				 readl(csi->csid + CSID_IRQ_STATUS),
				 readl(csi->csid + CSID_CAPTURED_SHORT), readl(csi->csid + CSID_CAPTURED_LONG));
	} else if (pattern) {
		ret = sysfs_emit(buf, "csid=%#x route=rdi0 generator=640x480 frame_starts=%u overflows=%u stream_packets=%u\n",
				 version, frames, overflows, streaming.packets - start.packets);
	} else if (ispif) {
		ret = sysfs_emit(buf, "csid=%#x route=%s source=%u frame_starts=%u overflows=%u stream_packets=%u\n",
				 version, pixel ? "pix0" : "rdi0", csi->id, frames, overflows,
				 streaming.packets - start.packets);
	} else {
		ret = sysfs_emit(buf, "csid=%#x phy=%#x lanes=%#x settle=%u idle_packets=%u stream_packets=%u ecc=%u crc=%u status=%#x vdda_uv=%d core_hz=%lu\n",
				 version, phy_version, csi->lane_mask, csi->settle,
				 start.packets - idle_begin.packets,
				 streaming.packets - start.packets,
				 streaming.ecc - start.ecc, streaming.crc - start.crc,
				 readl(csi->csid + CSID_IRQ_STATUS), voltage,
				 clk_get_rate(csi->core));
	}

disable_ispif:
	if (ispif)
		v500_ispif_stop(ispif, ispif_route);
disable_phy:
	writel(0, csi->csid + CSID_IRQ_MASK);
	if (!pattern)
		writel(0, csi->phy + PHY_POWER);
disable_sensor:
	if (!pattern)
		v4l2_subdev_call(sensor, core, s_power, 0);
disable_clocks:
	clk_bulk_disable_unprepare(csi->num_clocks, csi->clocks);
disable_supply:
	regulator_disable(csi->supply);
release_load:
	regulator_set_load(csi->supply, 0);
unlock:
	if (!video)
		device_unlock(&client->dev);
unlock_vfe:
	if (vfe_pdev)
		device_unlock(&vfe_pdev->dev);
	put_vfe:
	if (vfe_pdev)
		put_device(&vfe_pdev->dev);
unlock_ispif:
	if (ispif_pdev)
		device_unlock(&ispif_pdev->dev);
	put_ispif:
	if (ispif_pdev)
		put_device(&ispif_pdev->dev);
unlock_csi:
	mutex_unlock(&csi->lock);
	put_device(&client->dev);
	return ret;
}

static ssize_t packet_counts_show(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	return v500_csi_run(dev, V500_CSI_SENSOR_PACKETS, buf);
}
static DEVICE_ATTR_ADMIN_RO(packet_counts);

static ssize_t frame_starts_show(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	return v500_csi_run(dev, V500_CSI_SENSOR_FRAMES, buf);
}
static DEVICE_ATTR_ADMIN_RO(frame_starts);

static ssize_t test_pattern_show(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	return v500_csi_run(dev, V500_CSI_PATTERN_FRAMES, buf);
}
static DEVICE_ATTR_ADMIN_RO(test_pattern);

static ssize_t generator_packets_show(struct device *dev,
				       struct device_attribute *attr, char *buf)
{
	return v500_csi_run(dev, V500_CSI_PATTERN_PACKETS, buf);
}
static DEVICE_ATTR_ADMIN_RO(generator_packets);

static ssize_t pixel_frames_show(struct device *dev,
				  struct device_attribute *attr, char *buf)
{
	return v500_csi_run(dev, V500_CSI_SENSOR_PIX0, buf);
}
static DEVICE_ATTR_ADMIN_RO(pixel_frames);

static ssize_t raw_frames_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	return v500_csi_run(dev, V500_CSI_SENSOR_CAPTURE, buf);
}
static DEVICE_ATTR_ADMIN_RO(raw_frames);

static ssize_t raw_test_pattern_show(struct device *dev,
				     struct device_attribute *attr, char *buf)
{
	return v500_csi_run(dev, V500_CSI_PATTERN_CAPTURE, buf);
}
static DEVICE_ATTR_ADMIN_RO(raw_test_pattern);

static ssize_t pix0_reset_only_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return v500_csi_run(dev, V500_CSI_PIX0_RESET_ONLY, buf);
}
static DEVICE_ATTR_ADMIN_RO(pix0_reset_only);

static struct attribute *v500_csi_attrs[] = {
	&dev_attr_packet_counts.attr,
	&dev_attr_frame_starts.attr,
	&dev_attr_test_pattern.attr,
	&dev_attr_generator_packets.attr,
	&dev_attr_pixel_frames.attr,
	&dev_attr_raw_frames.attr,
	&dev_attr_raw_test_pattern.attr,
	&dev_attr_pix0_reset_only.attr,
	NULL
};
ATTRIBUTE_GROUPS(v500_csi);

static struct v500_video_buffer *v500_video_take_buffer(struct v500_video *video)
{
	struct v500_video_buffer *buffer;
	unsigned long flags;

	spin_lock_irqsave(&video->buffers_lock, flags);
	buffer = list_first_entry_or_null(&video->buffers, struct v500_video_buffer, queue);
	if (buffer)
		list_del(&buffer->queue);
	spin_unlock_irqrestore(&video->buffers_lock, flags);
	return buffer;
}

static void v500_video_finish_buffers(struct v500_video *video, enum vb2_buffer_state state)
{
	struct v500_video_buffer *buffer;

	while ((buffer = v500_video_take_buffer(video)))
		vb2_buffer_done(&buffer->vb.vb2_buf, state);
}

static int v500_video_transfer(struct v500_video *video, struct device *vfe_dev)
{
	struct v500_video_buffer *buffer;
	struct vb2_buffer *vb;
	u64 timestamp;
	int ret;

	while (!kthread_should_stop()) {
		buffer = v500_video_take_buffer(video);
		if (!buffer) {
			ret = v500_vfe_copy_frame(vfe_dev, NULL, 0, NULL);
			if (ret == -ECANCELED && kthread_should_stop())
				return 0;
			if (ret)
				return ret;
			video->sequence++;
			continue;
		}

		vb = &buffer->vb.vb2_buf;
		ret = v500_vfe_copy_frame(vfe_dev, vb2_plane_vaddr(vb, 0),
					 vb2_plane_size(vb, 0), &timestamp);
		buffer->vb.field = V4L2_FIELD_NONE;
		buffer->vb.sequence = video->sequence++;
		if (!ret) {
			vb->timestamp = timestamp;
			vb2_set_plane_payload(vb, 0, video->format.sizeimage);
			vb2_buffer_done(vb, VB2_BUF_STATE_DONE);
		} else {
			vb2_buffer_done(vb, VB2_BUF_STATE_ERROR);
			if (ret == -ECANCELED && kthread_should_stop())
				return 0;
			if (ret != -EAGAIN)
				return ret;
		}
	}
	return 0;
}

static int v500_video_thread(void *data)
{
	struct v500_video *video = data;
	ssize_t ret;

	ret = v500_csi_run(video->csi_dev, V500_CSI_VIDEO_CAPTURE, NULL);
	if (ret) {
		dev_err(video->csi_dev, "camera stream failed: %zd\n", ret);
		vb2_queue_error(&video->queue);
	}
	v500_video_finish_buffers(video, VB2_BUF_STATE_ERROR);
	return ret;
}

static int v500_video_queue_setup(struct vb2_queue *queue, unsigned int *buffers,
				  unsigned int *planes, unsigned int sizes[],
				  struct device *alloc_devs[])
{
	struct v500_video *video = vb2_get_drv_priv(queue);
	u32 image_size = video->format.sizeimage;

	if (*planes)
		return *planes == 1 && sizes[0] >= image_size ? 0 : -EINVAL;
	*planes = 1;
	sizes[0] = image_size;
	return 0;
}

static int v500_video_buf_prepare(struct vb2_buffer *vb)
{
	if (!vb2_plane_vaddr(vb, 0))
		return -ENOMEM;
	vb2_set_plane_payload(vb, 0, 0);
	return 0;
}

static void v500_video_buf_queue(struct vb2_buffer *vb)
{
	struct v500_video *video = vb2_get_drv_priv(vb->vb2_queue);
	struct v500_video_buffer *buffer = container_of(to_vb2_v4l2_buffer(vb),
						      struct v500_video_buffer, vb);
	unsigned long flags;

	spin_lock_irqsave(&video->buffers_lock, flags);
	list_add_tail(&buffer->queue, &video->buffers);
	spin_unlock_irqrestore(&video->buffers_lock, flags);
}

static int v500_video_start_streaming(struct vb2_queue *queue, unsigned int count)
{
	struct v500_video *video = vb2_get_drv_priv(queue);
	struct task_struct *thread;

	video->sequence = 0;
	thread = kthread_create(v500_video_thread, video, "%s", video->vdev.name);
	if (IS_ERR(thread)) {
		v500_video_finish_buffers(video, VB2_BUF_STATE_QUEUED);
		return PTR_ERR(thread);
	}
	get_task_struct(thread);
	video->thread = thread;
	wake_up_process(thread);
	return 0;
}

static void v500_video_stop_streaming(struct vb2_queue *queue)
{
	struct v500_video *video = vb2_get_drv_priv(queue);

	if (video->thread) {
		kthread_stop(video->thread);
		put_task_struct(video->thread);
		video->thread = NULL;
	}
	v500_video_finish_buffers(video, VB2_BUF_STATE_ERROR);
}

static const struct vb2_ops v500_video_queue_ops = {
	.queue_setup = v500_video_queue_setup,
	.buf_prepare = v500_video_buf_prepare,
	.buf_queue = v500_video_buf_queue,
	.start_streaming = v500_video_start_streaming,
	.stop_streaming = v500_video_stop_streaming,
	.wait_prepare = vb2_ops_wait_prepare,
	.wait_finish = vb2_ops_wait_finish,
};

static void v500_video_format(struct v4l2_pix_format *format, u32 width, u32 height)
{
	*format = (struct v4l2_pix_format) {
		.width = width,
		.height = height,
		.pixelformat = V4L2_PIX_FMT_SBGGR10P,
		.field = V4L2_FIELD_NONE,
		.bytesperline = ALIGN(width * 5 / 4, 16),
		.colorspace = V4L2_COLORSPACE_RAW,
		.quantization = V4L2_QUANTIZATION_FULL_RANGE,
		.xfer_func = V4L2_XFER_FUNC_NONE,
	};
	format->sizeimage = format->bytesperline * height;
}

static const struct v4l2_frmsize_discrete v500_front_nv21_sizes[] = {
	{ V500_FRONT_NV21_WIDTH, V500_FRONT_NV21_HEIGHT },
	{ V500_FRONT_NV21_HD_WIDTH, V500_FRONT_NV21_HD_HEIGHT },
};

static void v500_video_nv21_format(struct v4l2_pix_format *format,
				  const struct v4l2_frmsize_discrete *size)
{
	*format = (struct v4l2_pix_format) {
		.width = size->width,
		.height = size->height,
		.pixelformat = V4L2_PIX_FMT_NV21,
		.field = V4L2_FIELD_NONE,
		.bytesperline = size->width,
		.sizeimage = size->width * size->height * 3 / 2,
		.colorspace = V4L2_COLORSPACE_JPEG,
		.ycbcr_enc = V4L2_YCBCR_ENC_601,
		.quantization = V4L2_QUANTIZATION_FULL_RANGE,
		.xfer_func = V4L2_XFER_FUNC_SRGB,
	};
}

static int v500_video_querycap(struct file *file, void *priv, struct v4l2_capability *cap)
{
	struct v500_video *video = video_drvdata(file);

	strscpy(cap->driver, "apq8064-camera", sizeof(cap->driver));
	strscpy(cap->card, video->vdev.name, sizeof(cap->card));
	snprintf(cap->bus_info, sizeof(cap->bus_info), "platform:%s", dev_name(video->csi_dev));
	return 0;
}

static int v500_video_enum_format(struct file *file, void *priv, struct v4l2_fmtdesc *fmt)
{
	struct v500_video *video = video_drvdata(file);

	if (video->supports_nv21 && fmt->index == 0) {
		fmt->pixelformat = V4L2_PIX_FMT_NV21;
		return 0;
	}
	if (fmt->index != video->supports_nv21)
		return -EINVAL;
	fmt->pixelformat = V4L2_PIX_FMT_SBGGR10P;
	return 0;
}

static int v500_video_get_format(struct file *file, void *priv, struct v4l2_format *fmt)
{
	struct v500_video *video = video_drvdata(file);

	fmt->fmt.pix = video->format;
	return 0;
}

static int v500_video_enum_size(struct file *file, void *priv, struct v4l2_frmsizeenum *size)
{
	struct v500_video *video = video_drvdata(file);
	struct v4l2_subdev_frame_size_enum frame = {
		.which = V4L2_SUBDEV_FORMAT_ACTIVE,
		.index = size->index,
		.code = MEDIA_BUS_FMT_SBGGR10_1X10,
	};
	int ret;

	if (size->pixel_format == V4L2_PIX_FMT_NV21) {
		if (!video->supports_nv21 || size->index >= ARRAY_SIZE(v500_front_nv21_sizes))
			return -EINVAL;
		size->type = V4L2_FRMSIZE_TYPE_DISCRETE;
		size->discrete = v500_front_nv21_sizes[size->index];
		return 0;
	}
	if (size->pixel_format != V4L2_PIX_FMT_SBGGR10P)
		return -EINVAL;
	ret = v4l2_subdev_call(video->sensor, pad, enum_frame_size, NULL, &frame);
	if (ret)
		return ret;
	size->type = V4L2_FRMSIZE_TYPE_DISCRETE;
	size->discrete.width = frame.max_width;
	size->discrete.height = frame.max_height;
	return 0;
}

static int v500_video_try_format(struct file *file, void *priv, struct v4l2_format *fmt)
{
	struct v500_video *video = video_drvdata(file);
	struct v4l2_frmsizeenum size = { .pixel_format = V4L2_PIX_FMT_SBGGR10P };
	u32 width = min(fmt->fmt.pix.width, 4096U);
	u32 height = min(fmt->fmt.pix.height, 2160U);
	u32 best_width = 0, best_height = 0;
	int best_error = INT_MAX;
	int error;

	if (video->supports_nv21 && fmt->fmt.pix.pixelformat == V4L2_PIX_FMT_NV21) {
		const struct v4l2_frmsize_discrete *selected =
			v4l2_find_nearest_size(v500_front_nv21_sizes, ARRAY_SIZE(v500_front_nv21_sizes),
					       width, height, width, height);

		v500_video_nv21_format(&fmt->fmt.pix, selected);
		return 0;
	}
	while (!v500_video_enum_size(file, priv, &size)) {
		error = abs((int)width - (int)size.discrete.width) +
			abs((int)height - (int)size.discrete.height);
		if (error < best_error) {
			best_error = error;
			best_width = size.discrete.width;
			best_height = size.discrete.height;
		}
		size.index++;
	}
	if (!best_width)
		return -EINVAL;
	v500_video_format(&fmt->fmt.pix, best_width, best_height);
	return 0;
}

static int v500_video_set_format(struct file *file, void *priv, struct v4l2_format *fmt)
{
	struct v500_video *video = video_drvdata(file);
	struct v4l2_subdev_format format = { .which = V4L2_SUBDEV_FORMAT_ACTIVE };
	bool nv21;
	int ret;

	if (vb2_is_busy(&video->queue))
		return -EBUSY;
	ret = v500_video_try_format(file, priv, fmt);
	if (ret)
		return ret;
	nv21 = fmt->fmt.pix.pixelformat == V4L2_PIX_FMT_NV21;
	format.format.width = nv21 ? V500_FRONT_SENSOR_WIDTH : fmt->fmt.pix.width;
	format.format.height = nv21 ? V500_FRONT_SENSOR_HEIGHT : fmt->fmt.pix.height;
	format.format.code = MEDIA_BUS_FMT_SBGGR10_1X10;
	ret = v4l2_subdev_call(video->sensor, pad, set_fmt, NULL, &format);
	if (ret)
		return ret;
	if (nv21 && (format.format.width != V500_FRONT_SENSOR_WIDTH ||
		     format.format.height != V500_FRONT_SENSOR_HEIGHT ||
		     format.format.code != MEDIA_BUS_FMT_SBGGR10_1X10))
		return -EINVAL;
	video->format = fmt->fmt.pix;
	video->queue.timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC |
				      (nv21 ? V4L2_BUF_FLAG_TSTAMP_SRC_SOE : 0);
	return 0;
}

static int v500_video_enum_interval(struct file *file, void *priv,
				    struct v4l2_frmivalenum *ival)
{
	struct v500_video *video = video_drvdata(file);
	struct v4l2_subdev_frame_interval interval = { };
	struct v4l2_format requested = {
		.type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
		.fmt.pix.width = ival->width,
		.fmt.pix.height = ival->height,
	};
	int ret;

	if (ival->pixel_format == V4L2_PIX_FMT_NV21) {
		size_t i;

		if (!video->supports_nv21 || ival->index)
			return -EINVAL;
		for (i = 0; i < ARRAY_SIZE(v500_front_nv21_sizes); i++)
			if (ival->width == v500_front_nv21_sizes[i].width &&
			    ival->height == v500_front_nv21_sizes[i].height)
				break;
		if (i == ARRAY_SIZE(v500_front_nv21_sizes))
			return -EINVAL;
		/* Native IMX119 mode is 1392 clocks by 1578 lines at 64.8 MHz. */
		ival->type = V4L2_FRMIVAL_TYPE_DISCRETE;
		ival->discrete.numerator = 1392 * 1578;
		ival->discrete.denominator = 64800000;
		return 0;
	}
	if (ival->index || ival->pixel_format != V4L2_PIX_FMT_SBGGR10P)
		return -EINVAL;
	ret = v500_video_try_format(file, priv, &requested);
	if (ret || requested.fmt.pix.width != ival->width || requested.fmt.pix.height != ival->height)
		return -EINVAL;
	ret = v4l2_subdev_call(video->sensor, video, g_frame_interval, &interval);
	if (ret)
		return ret;
	ival->type = V4L2_FRMIVAL_TYPE_DISCRETE;
	ival->discrete = interval.interval;
	return 0;
}

static int v500_video_get_parameters(struct file *file, void *priv, struct v4l2_streamparm *params)
{
	struct v500_video *video = video_drvdata(file);
	struct v4l2_subdev_frame_interval interval = { };
	int ret;

	if (params->type != V4L2_BUF_TYPE_VIDEO_CAPTURE)
		return -EINVAL;
	ret = v4l2_subdev_call(video->sensor, video, g_frame_interval, &interval);
	if (ret)
		return ret;
	params->parm.capture.capability = V4L2_CAP_TIMEPERFRAME;
	params->parm.capture.timeperframe = interval.interval;
	return 0;
}

static int v500_video_set_parameters(struct file *file, void *priv, struct v4l2_streamparm *params)
{
	struct v500_video *video = video_drvdata(file);
	struct v4l2_subdev_frame_interval interval = { .interval = params->parm.capture.timeperframe };
	int ret;

	if (params->type != V4L2_BUF_TYPE_VIDEO_CAPTURE)
		return -EINVAL;
	ret = v4l2_subdev_call(video->sensor, video, s_frame_interval, &interval);
	if (ret)
		return ret;
	params->parm.capture.capability = V4L2_CAP_TIMEPERFRAME;
	params->parm.capture.timeperframe = interval.interval;
	return 0;
}

static const struct v4l2_ioctl_ops v500_video_ioctl_ops = {
	.vidioc_querycap = v500_video_querycap,
	.vidioc_enum_fmt_vid_cap = v500_video_enum_format,
	.vidioc_g_fmt_vid_cap = v500_video_get_format,
	.vidioc_try_fmt_vid_cap = v500_video_try_format,
	.vidioc_s_fmt_vid_cap = v500_video_set_format,
	.vidioc_enum_framesizes = v500_video_enum_size,
	.vidioc_enum_frameintervals = v500_video_enum_interval,
	.vidioc_g_parm = v500_video_get_parameters,
	.vidioc_s_parm = v500_video_set_parameters,
	.vidioc_reqbufs = vb2_ioctl_reqbufs,
	.vidioc_create_bufs = vb2_ioctl_create_bufs,
	.vidioc_querybuf = vb2_ioctl_querybuf,
	.vidioc_prepare_buf = vb2_ioctl_prepare_buf,
	.vidioc_qbuf = vb2_ioctl_qbuf,
	.vidioc_dqbuf = vb2_ioctl_dqbuf,
	.vidioc_streamon = vb2_ioctl_streamon,
	.vidioc_streamoff = vb2_ioctl_streamoff,
};

static const struct v4l2_file_operations v500_video_fops = {
	.owner = THIS_MODULE,
	.open = v4l2_fh_open,
	.release = vb2_fop_release,
	.poll = vb2_fop_poll,
	.mmap = vb2_fop_mmap,
	.unlocked_ioctl = video_ioctl2,
};

static void v500_video_release(struct video_device *vdev)
{
	struct v500_video *video = video_get_drvdata(vdev);

	v4l2_device_unregister(&video->v4l2);
	mutex_destroy(&video->lock);
	kfree(video);
}

static int v500_video_register(struct device *dev, struct v500_csi *csi)
{
	struct v4l2_subdev_format format = { .which = V4L2_SUBDEV_FORMAT_ACTIVE };
	struct device_node *node = of_parse_phandle(dev->of_node, "qcom,sensor", 0);
	struct v500_video *video;
	struct i2c_client *client;
	struct vb2_queue *queue;
	bool supports_nv21;
	int ret = -EPROBE_DEFER;

	if (!node)
		return -EINVAL;
	supports_nv21 = csi->id == 1 && of_device_is_compatible(node, "sony,imx119") &&
			of_property_read_bool(dev->of_node, "lge,imx119-nv21");
	client = of_find_i2c_device_by_node(node);
	of_node_put(node);
	if (!client)
		return -EPROBE_DEFER;
	device_lock(&client->dev);
	if (!client->dev.driver || strcmp(client->dev.driver->name, "v500-camera-sensors"))
		goto unlock_sensor;
	if (!device_link_add(dev, &client->dev, DL_FLAG_AUTOREMOVE_CONSUMER)) {
		ret = -ENOMEM;
		goto unlock_sensor;
	}
	video = kzalloc(sizeof(*video), GFP_KERNEL);
	if (!video) {
		ret = -ENOMEM;
		goto unlock_sensor;
	}
	video->sensor = i2c_get_clientdata(client);
	video->csi_dev = dev;
	video->supports_nv21 = supports_nv21;
	mutex_init(&video->lock);
	spin_lock_init(&video->buffers_lock);
	INIT_LIST_HEAD(&video->buffers);
	ret = v4l2_subdev_call(video->sensor, pad, get_fmt, NULL, &format);
	if (ret)
		goto free_video;
	v500_video_format(&video->format, format.format.width, format.format.height);
	ret = v4l2_device_register(dev, &video->v4l2);
	if (ret)
		goto free_video;

	queue = &video->queue;
	queue->type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	queue->io_modes = VB2_MMAP;
	queue->drv_priv = video;
	queue->buf_struct_size = sizeof(struct v500_video_buffer);
	queue->ops = &v500_video_queue_ops;
	queue->mem_ops = &vb2_vmalloc_memops;
	queue->timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC;
	queue->lock = &video->lock;
	queue->dev = dev;
	queue->min_buffers_needed = 2;
	ret = vb2_queue_init(queue);
	if (ret)
		goto unregister_v4l2;

	strscpy(video->vdev.name, csi->id ? "v500-front" : "v500-rear", sizeof(video->vdev.name));
	video->vdev.v4l2_dev = &video->v4l2;
	video->vdev.fops = &v500_video_fops;
	video->vdev.ioctl_ops = &v500_video_ioctl_ops;
	video->vdev.release = v500_video_release;
	video->vdev.lock = &video->lock;
	video->vdev.queue = queue;
	video->vdev.ctrl_handler = video->sensor->ctrl_handler;
	video->vdev.device_caps = V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_STREAMING;
	video_set_drvdata(&video->vdev, video);
	csi->video = video;
	ret = video_register_device(&video->vdev, VFL_TYPE_VIDEO, -1);
	if (!ret)
		goto unlock_sensor;
	csi->video = NULL;
	vb2_queue_release(queue);
unregister_v4l2:
	v4l2_device_unregister(&video->v4l2);
free_video:
	mutex_destroy(&video->lock);
	kfree(video);
unlock_sensor:
	device_unlock(&client->dev);
	put_device(&client->dev);
	return ret;
}

static int v500_csi_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct v500_csi *csi;
	struct clk *clk;
	int ret;

	csi = devm_kzalloc(dev, sizeof(*csi), GFP_KERNEL);
	if (!csi)
		return -ENOMEM;

	csi->csid = devm_platform_ioremap_resource_byname(pdev, "csid");
	if (IS_ERR(csi->csid))
		return PTR_ERR(csi->csid);
	csi->phy = devm_platform_ioremap_resource_byname(pdev, "csiphy");
	if (IS_ERR(csi->phy))
		return PTR_ERR(csi->phy);

	if (of_property_read_u32(dev->of_node, "qcom,lane-mask", &csi->lane_mask) ||
	    !csi->lane_mask || csi->lane_mask > 0xf ||
	    of_property_read_u32(dev->of_node, "qcom,lane-assign", &csi->lane_assign) ||
	    csi->lane_assign > 0xff ||
	    of_property_read_u32(dev->of_node, "qcom,settle-count", &csi->settle) ||
	    csi->settle > 0xff ||
	    of_property_read_u32(dev->of_node, "qcom,csid-index", &csi->id) ||
	    csi->id > 1)
		return -EINVAL;

	csi->supply = devm_regulator_get(dev, "vdda");
	if (IS_ERR(csi->supply))
		return dev_err_probe(dev, PTR_ERR(csi->supply), "CSI supply unavailable\n");

	csi->num_clocks = devm_clk_bulk_get_all(dev, &csi->clocks);
	if (csi->num_clocks < 0)
		return dev_err_probe(dev, csi->num_clocks, "CSI clocks unavailable\n");
	csi->core = devm_clk_get(dev, "core");
	if (IS_ERR(csi->core))
		return dev_err_probe(dev, PTR_ERR(csi->core), "CSI core clock unavailable\n");

	clk = devm_clk_get(dev, "core-source");
	if (IS_ERR(clk))
		return dev_err_probe(dev, PTR_ERR(clk), "CSI core clock unavailable\n");
	ret = clk_set_rate(clk, CSI_CORE_RATE);
	if (ret)
		return dev_err_probe(dev, ret, "cannot set CSI core rate\n");
	clk = devm_clk_get(dev, "phy-source");
	if (IS_ERR(clk))
		return dev_err_probe(dev, PTR_ERR(clk), "D-PHY timer unavailable\n");
	ret = clk_set_rate(clk, CSI_TIMING_RATE);
	if (ret)
		return dev_err_probe(dev, ret, "cannot set D-PHY timer rate\n");

	csi->irq = platform_get_irq(pdev, 0);
	if (csi->irq < 0)
		return csi->irq;
	init_completion(&csi->reset_done);
	mutex_init(&csi->lock);
	ret = devm_request_irq(dev, csi->irq, v500_csid_irq, IRQF_NO_AUTOEN,
			       dev_name(dev), csi);
	if (ret)
		return ret;

	platform_set_drvdata(pdev, csi);
	return v500_video_register(dev, csi);
}

static void v500_csi_remove(struct platform_device *pdev)
{
	struct v500_csi *csi = platform_get_drvdata(pdev);

	vb2_video_unregister_device(&csi->video->vdev);
}

static const struct of_device_id v500_csi_match[] = {
	{ .compatible = "qcom,apq8064-camera-csi" },
	{ }
};
MODULE_DEVICE_TABLE(of, v500_csi_match);

static struct platform_driver v500_csi_driver = {
	.probe = v500_csi_probe,
	.remove_new = v500_csi_remove,
	.driver = {
		.name = "apq8064-camera-csi",
		.of_match_table = v500_csi_match,
		.dev_groups = v500_csi_groups,
	},
};

static int v500_ispif_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct v500_ispif *ispif;

	ispif = devm_kzalloc(dev, sizeof(*ispif), GFP_KERNEL);
	if (!ispif)
		return -ENOMEM;
	ispif->dev = dev;
	ispif->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(ispif->base))
		return PTR_ERR(ispif->base);
	ispif->num_clocks = devm_clk_bulk_get_all(dev, &ispif->clocks);
	if (ispif->num_clocks < 0)
		return dev_err_probe(dev, ispif->num_clocks, "ISPIF clocks unavailable\n");
	ispif->rdi = devm_clk_get(dev, "rdi0");
	if (IS_ERR(ispif->rdi))
		return dev_err_probe(dev, PTR_ERR(ispif->rdi), "RDI0 clock unavailable\n");
	ispif->pix = devm_clk_get(dev, "pix0");
	if (IS_ERR(ispif->pix))
		return dev_err_probe(dev, PTR_ERR(ispif->pix), "PIX0 clock unavailable\n");

	platform_set_drvdata(pdev, ispif);
	return devm_pm_runtime_enable(dev);
}

static const struct of_device_id v500_ispif_match[] = {
	{ .compatible = "qcom,apq8064-camera-ispif" },
	{ }
};
MODULE_DEVICE_TABLE(of, v500_ispif_match);

static struct platform_driver v500_ispif_driver = {
	.probe = v500_ispif_probe,
	.driver = {
		.name = "apq8064-camera-ispif",
		.of_match_table = v500_ispif_match,
	},
};

static struct platform_driver * const v500_camera_receivers[] = {
	&v500_ispif_driver,
	&v500_csi_driver,
};

static int __init v500_camera_receivers_init(void)
{
	return platform_register_drivers(v500_camera_receivers,
					 ARRAY_SIZE(v500_camera_receivers));
}
module_init(v500_camera_receivers_init);

static void __exit v500_camera_receivers_exit(void)
{
	platform_unregister_drivers(v500_camera_receivers,
				    ARRAY_SIZE(v500_camera_receivers));
}
module_exit(v500_camera_receivers_exit);

MODULE_DESCRIPTION("Qualcomm APQ8064 camera serial receiver");
MODULE_LICENSE("GPL");
