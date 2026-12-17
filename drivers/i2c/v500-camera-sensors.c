// SPDX-License-Identifier: GPL-2.0-only
#include <asm/unaligned.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of_device.h>
#include <linux/regulator/consumer.h>
#include <media/v4l2-async.h>
#include <media/v4l2-common.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-subdev.h>

#include "v500-camera-registers.h"

#define CAMERA_XCLK_RATE 24000000
#define CAMERA_MBUS_CODE MEDIA_BUS_FMT_SBGGR10_1X10
#define CAMERA_MODE_SELECT 0x0100
#define CAMERA_FRAME_LENGTH 0x0340
#define CAMERA_COARSE_EXPOSURE 0x0202
#define CAMERA_ANALOGUE_GAIN 0x0204
#define CAMERA_SMIA_FRAME_COUNT 0x0005
/* LGIT S5K4E5YA actuator profile selected by the V500 14.1 camera library. */
#define S5K4E5YA_ACTUATOR_ADDR 0x0c
#define S5K4E5YA_EEPROM_ADDR 0x14
#define S5K4E5YA_AF_CALIBRATION 0x0066
#define S5K4E5YA_DAC_MAX 1023
#define S5K4E5YA_DAC_SHIFT 4
#define S5K4E5YA_NEAR_STEP 255
#define S5K4E5YA_FAR_STEP 25
#define S5K4E5YA_FAR_DAMPING 7

struct camera_mode {
	u32 width;
	u32 height;
	u16 line_length;
	u16 frame_length;
	u32 pixel_rate;
	const struct camera_reg *regs;
	unsigned int num_regs;
};

struct camera_sensor_model {
	u16 id;
	unsigned int reset_delay_us;
	unsigned int clock_delay_us;
	u8 exposure_margin_lines;
	u16 min_gain;
	u16 max_gain;
	const char *name;
	const char *supplies[4];
	const struct camera_reg *init;
	unsigned int num_init;
	const struct camera_mode *modes;
	unsigned int num_modes;
};

struct camera_sensor {
	struct i2c_client *client;
	const struct camera_sensor_model *model;
	const struct camera_mode *mode;
	struct regulator *supplies[4];
	unsigned int num_supplies;
	struct gpio_desc *reset;
	struct clk *clock;
	struct mutex lock;
	bool powered;
	bool power_requested;
	bool streaming;
	int frame_count_start;
	struct i2c_client *lens;
	struct v4l2_ctrl_handler controls;
	struct v4l2_ctrl *exposure;
	struct v4l2_ctrl *gain;
	struct v4l2_ctrl *focus;
	u16 requested_frame_length;
	u16 active_frame_length;
	u16 focus_start;
	u16 focus_macro;
	u16 focus_position;
	bool focus_position_valid;
	bool exposure_requested;
	bool gain_requested;
	struct v4l2_subdev sd;
	struct media_pad pad;
};

static const struct camera_mode s5k4e5ya_modes[] = {
	{
		.width = 2608, .height = 1952,
		.line_length = 0x0b30, .frame_length = 0x07d5,
		.pixel_rate = 171200000,
		.regs = s5k4e5ya_full, .num_regs = ARRAY_SIZE(s5k4e5ya_full),
	}, {
		.width = 2560, .height = 1440,
		.line_length = 0x0b30, .frame_length = 0x07d5,
		.pixel_rate = 171200000,
		.regs = s5k4e5ya_video, .num_regs = ARRAY_SIZE(s5k4e5ya_video),
	},
};

static const struct camera_mode imx119_modes[] = {
	{
		.width = 1296, .height = 1040,
		.line_length = 0x0570, .frame_length = 0x062a,
		.pixel_rate = 64800000,
		.regs = imx119_full, .num_regs = ARRAY_SIZE(imx119_full),
	},
};

static const struct camera_sensor_model s5k4e5ya = {
	.id = 0x4e50,
	.reset_delay_us = 1000,
	.clock_delay_us = 1000,
	.exposure_margin_lines = 4,
	.min_gain = 0x20,
	.max_gain = 0x200,
	.name = "S5K4E5YA",
	.supplies = { "dvdd", "iovdd", "avdd" },
	.modes = s5k4e5ya_modes,
	.num_modes = ARRAY_SIZE(s5k4e5ya_modes),
};

static const struct camera_sensor_model imx119 = {
	.id = 0x0119,
	.reset_delay_us = 100,
	.max_gain = 0xf0,
	.name = "IMX119",
	.supplies = { "dvdd", "iovdd", "avdd", "i2c" },
	.init = imx119_init,
	.num_init = ARRAY_SIZE(imx119_init),
	.modes = imx119_modes,
	.num_modes = ARRAY_SIZE(imx119_modes),
};

static int camera_read(struct i2c_adapter *adapter, u16 addr, u16 reg,
		       u8 *value, u16 length)
{
	u8 addr_bytes[] = { reg >> 8, reg & 0xff };
	struct i2c_msg msg[] = {
		{ .addr = addr, .len = sizeof(addr_bytes), .buf = addr_bytes },
		{ .addr = addr, .flags = I2C_M_RD, .len = length, .buf = value },
	};
	int ret;

	ret = i2c_transfer(adapter, msg, ARRAY_SIZE(msg));
	if (ret < 0)
		return ret;
	return ret == ARRAY_SIZE(msg) ? 0 : -EIO;
}

static int camera_write(struct i2c_client *client, u16 addr, u16 value, bool wide)
{
	u8 bytes[4];
	size_t length = wide ? 4 : 3;
	int ret;

	put_unaligned_be16(addr, bytes);
	if (wide)
		put_unaligned_be16(value, bytes + 2);
	else
		bytes[2] = value;

	ret = i2c_master_send(client, bytes, length);
	if (ret < 0)
		return ret;
	return ret == length ? 0 : -EIO;
}

static int camera_write_table(struct i2c_client *client,
			      const struct camera_reg *regs, unsigned int count)
{
	unsigned int i;
	int ret;

	for (i = 0; i < count; i++) {
		ret = camera_write(client, regs[i].address, regs[i].value, false);
		if (ret)
			return ret;
	}
	return 0;
}

static int camera_focus_move(struct camera_sensor *sensor, u16 position)
{
	int dac = sensor->focus_position_valid ? sensor->focus_position : 0;
	int target, ret;
	u8 command[2];
	u16 damping;

	if (sensor->focus_position_valid && dac == position)
		return 0;
	do {
		if (position > dac) {
			target = min_t(int, position, dac + S5K4E5YA_NEAR_STEP);
			damping = 0;
		} else {
			target = max_t(int, position, dac - S5K4E5YA_FAR_STEP);
			damping = S5K4E5YA_FAR_DAMPING;
		}
		/* The LGIT rear lens accepts a raw big-endian DAC/damping word. */
		put_unaligned_be16((target << S5K4E5YA_DAC_SHIFT) | damping, command);
		ret = i2c_master_send(sensor->lens, command, sizeof(command));
		if (ret != sizeof(command))
			return ret < 0 ? ret : -EIO;
		dac = target;
		sensor->focus_position = target;
		sensor->focus_position_valid = true;
		if (damping)
			usleep_range(4500, 5000);
		else
			usleep_range(1500, 2000);
	} while (dac != position);
	return 0;
}

static int camera_set_focus_control(struct v4l2_ctrl *control)
{
	struct camera_sensor *sensor =
		container_of(control->handler, struct camera_sensor, controls);

	if (!sensor->powered)
		return 0;
	return camera_focus_move(sensor, control->val);
}

static const struct v4l2_ctrl_ops camera_focus_control_ops = {
	.s_ctrl = camera_set_focus_control,
};

static int camera_set_image_control(struct v4l2_ctrl *control)
{
	struct camera_sensor *sensor =
		container_of(control->handler, struct camera_sensor, controls);
	int ret = 0;

	if (control->id == V4L2_CID_EXPOSURE) {
		if (sensor->streaming) {
			ret = camera_write(sensor->client, CAMERA_COARSE_EXPOSURE, control->val, true);
			if (!ret && sensor->active_frame_length != sensor->requested_frame_length) {
				ret = camera_write(sensor->client, CAMERA_FRAME_LENGTH,
						   sensor->requested_frame_length, true);
				if (!ret)
					sensor->active_frame_length = sensor->requested_frame_length;
			}
		}
		if (!ret)
			sensor->exposure_requested = true;
	} else {
		if (sensor->streaming)
			ret = camera_write(sensor->client, CAMERA_ANALOGUE_GAIN, control->val, true);
		if (!ret)
			sensor->gain_requested = true;
	}
	return ret;
}

static const struct v4l2_ctrl_ops camera_image_control_ops = {
	.s_ctrl = camera_set_image_control,
};

static void camera_disable_supplies(struct camera_sensor *sensor, unsigned int count)
{
	while (count)
		regulator_disable(sensor->supplies[--count]);
}

static int camera_power_on(struct camera_sensor *sensor)
{
	const struct camera_sensor_model *model = sensor->model;
	unsigned int enabled = 0;
	int ret;

	if (sensor->powered)
		return 0;

	for (; enabled < sensor->num_supplies; enabled++) {
		ret = regulator_enable(sensor->supplies[enabled]);
		if (ret)
			goto power_down;
	}

	usleep_range(model->reset_delay_us, model->reset_delay_us + 200);
	gpiod_set_value_cansleep(sensor->reset, 0);
	if (model->clock_delay_us)
		usleep_range(model->clock_delay_us, model->clock_delay_us + 1000);

	ret = clk_prepare_enable(sensor->clock);
	if (ret) {
		gpiod_set_value_cansleep(sensor->reset, 1);
		goto power_down;
	}
	msleep(20);
	sensor->powered = true;
	return 0;

power_down:
	camera_disable_supplies(sensor, enabled);
	return ret;
}

static void camera_power_off(struct camera_sensor *sensor)
{
	int ret;

	if (!sensor->powered)
		return;
	if (sensor->focus_position_valid) {
		ret = camera_focus_move(sensor, sensor->focus_start);
		if (ret)
			dev_warn(&sensor->client->dev, "cannot park camera lens: %d\n", ret);
		sensor->focus_position_valid = false;
	}

	clk_disable_unprepare(sensor->clock);
	gpiod_set_value_cansleep(sensor->reset, 1);
	camera_disable_supplies(sensor, sensor->num_supplies);
	sensor->powered = false;
}

static void s5k4e5ya_read_focus_calibration(struct camera_sensor *sensor)
{
	struct i2c_client *client = sensor->client;
	u8 calibration[4];
	int ret;

	ret = camera_read(client->adapter, S5K4E5YA_EEPROM_ADDR,
			  S5K4E5YA_AF_CALIBRATION, calibration, sizeof(calibration));
	if (ret) {
		dev_warn(&client->dev, "S5K4E5YA focus EEPROM read failed: %d\n", ret);
		return;
	}
	sensor->focus_start = get_unaligned_be16(calibration);
	sensor->focus_macro = get_unaligned_be16(calibration + 2);
	dev_info(&client->dev, "S5K4E5YA focus EEPROM: start %u, macro %u\n",
		 sensor->focus_start, sensor->focus_macro);
}

static int camera_identify(struct camera_sensor *sensor)
{
	struct i2c_client *client = sensor->client;
	u8 value[2];
	u16 id;
	int ret;

	ret = camera_read(client->adapter, client->addr, 0, value, sizeof(value));
	if (ret)
		return dev_err_probe(&client->dev, ret, "%s ID read failed\n",
				      sensor->model->name);

	id = get_unaligned_be16(value);
	if (id != sensor->model->id)
		return dev_err_probe(&client->dev, -ENODEV, "%s ID %#06x, expected %#06x\n",
				      sensor->model->name, id, sensor->model->id);

	dev_info(&client->dev, "%s ID %#06x at %#04x, xclk %lu Hz\n",
		 sensor->model->name, id, client->addr, clk_get_rate(sensor->clock));
	if (sensor->model == &s5k4e5ya)
		s5k4e5ya_read_focus_calibration(sensor);
	return 0;
}

static int camera_start_stream(struct camera_sensor *sensor)
{
	struct i2c_client *client = sensor->client;
	const struct camera_mode *mode = sensor->mode;
	const u16 settings[][2] = {
		{ 0x0342, mode->line_length },
		{ 0x034c, mode->width },
		{ 0x034e, mode->height },
	};
	unsigned int i;
	u32 frame_length = sensor->requested_frame_length;
	u8 exposure[2], frame_count;
	u8 selected;
	int ret;

	ret = camera_power_on(sensor);
	if (ret)
		return ret;
	ret = camera_write_table(client, sensor->model->init, sensor->model->num_init);
	if (ret)
		goto power_off;
	ret = camera_write_table(client, mode->regs, mode->num_regs);
	if (ret)
		goto power_off;

	for (i = 0; i < ARRAY_SIZE(settings); i++) {
		ret = camera_write(client, settings[i][0], settings[i][1], true);
		if (ret)
			goto power_off;
	}
	if (sensor->exposure_requested) {
		ret = camera_write(client, CAMERA_COARSE_EXPOSURE, sensor->exposure->cur.val, true);
		if (ret)
			goto power_off;
	} else if (sensor->model->exposure_margin_lines) {
		ret = camera_read(client->adapter, client->addr, CAMERA_COARSE_EXPOSURE,
				  exposure, sizeof(exposure));
		if (ret)
			goto power_off;
		frame_length = max(frame_length, (u32)get_unaligned_be16(exposure) +
				   sensor->model->exposure_margin_lines);
		if (frame_length > U16_MAX) {
			ret = -ERANGE;
			goto power_off;
		}
	}
	ret = camera_write(client, CAMERA_FRAME_LENGTH, frame_length, true);
	if (ret)
		goto power_off;
	sensor->active_frame_length = frame_length;
	if (sensor->gain_requested) {
		ret = camera_write(client, CAMERA_ANALOGUE_GAIN, sensor->gain->cur.val, true);
		if (ret)
			goto power_off;
	}
	if (sensor->focus) {
		ret = camera_focus_move(sensor, sensor->focus->cur.val);
		if (ret)
			dev_warn(&client->dev, "cannot set initial lens focus: %d\n", ret);
	}

	ret = camera_write(client, CAMERA_MODE_SELECT, 1, false);
	if (ret)
		goto power_off;
	ret = camera_read(client->adapter, client->addr, CAMERA_MODE_SELECT, &selected, 1);
	if (ret || selected != 1) {
		camera_write(client, CAMERA_MODE_SELECT, 0, false);
		if (!ret)
			ret = -EIO;
		goto power_off;
	}

	ret = camera_read(client->adapter, client->addr, CAMERA_SMIA_FRAME_COUNT,
			  &frame_count, sizeof(frame_count));
	sensor->frame_count_start = ret ? ret : frame_count;
	dev_info(&client->dev, "%s stream mode %u at %ux%u, frame length %u\n",
		 sensor->model->name, selected, mode->width, mode->height, frame_length);
	return 0;

power_off:
	if (!sensor->power_requested)
		camera_power_off(sensor);
	return ret;
}

static int camera_set_stream(struct v4l2_subdev *sd, int enable)
{
	struct camera_sensor *sensor = container_of(sd, struct camera_sensor, sd);
	struct i2c_client *client = sensor->client;
	u8 frame_count;
	int sample;
	int ret = 0;

	mutex_lock(&sensor->lock);
	if (sensor->streaming == !!enable)
		goto unlock;
	if (enable) {
		ret = camera_start_stream(sensor);
		if (!ret)
			sensor->streaming = true;
	} else {
		sample = camera_read(client->adapter, client->addr, CAMERA_SMIA_FRAME_COUNT,
				     &frame_count, sizeof(frame_count));
		dev_info(&client->dev, "%s stream mode register 0x0005: %d -> %d\n",
			 sensor->model->name, sensor->frame_count_start,
			 sample ? sample : frame_count);
		ret = camera_write(client, CAMERA_MODE_SELECT, 0, false);
		sensor->streaming = false;
		if (!sensor->power_requested)
			camera_power_off(sensor);
	}
unlock:
	mutex_unlock(&sensor->lock);
	return ret;
}

static int camera_set_power(struct v4l2_subdev *sd, int on)
{
	struct camera_sensor *sensor = container_of(sd, struct camera_sensor, sd);
	int ret = 0;

	mutex_lock(&sensor->lock);
	if (on)
		ret = camera_power_on(sensor);
	else if (!sensor->streaming)
		camera_power_off(sensor);
	if (!ret)
		sensor->power_requested = !!on;
	mutex_unlock(&sensor->lock);
	return ret;
}

static void camera_format(const struct camera_mode *mode,
			  struct v4l2_mbus_framefmt *format)
{
	*format = (struct v4l2_mbus_framefmt) {
		.width = mode->width,
		.height = mode->height,
		.code = CAMERA_MBUS_CODE,
		.field = V4L2_FIELD_NONE,
		.colorspace = V4L2_COLORSPACE_RAW,
		.quantization = V4L2_QUANTIZATION_FULL_RANGE,
		.xfer_func = V4L2_XFER_FUNC_NONE,
	};
}

static int camera_init_cfg(struct v4l2_subdev *sd, struct v4l2_subdev_state *state)
{
	struct camera_sensor *sensor = container_of(sd, struct camera_sensor, sd);

	camera_format(&sensor->model->modes[0], v4l2_subdev_get_try_format(sd, state, 0));
	return 0;
}

static int camera_enum_code(struct v4l2_subdev *sd, struct v4l2_subdev_state *state,
			    struct v4l2_subdev_mbus_code_enum *code)
{
	if (code->pad || code->index)
		return -EINVAL;
	code->code = CAMERA_MBUS_CODE;
	return 0;
}

static int camera_enum_size(struct v4l2_subdev *sd, struct v4l2_subdev_state *state,
			    struct v4l2_subdev_frame_size_enum *size)
{
	struct camera_sensor *sensor = container_of(sd, struct camera_sensor, sd);
	const struct camera_mode *mode;

	if (size->pad || size->code != CAMERA_MBUS_CODE ||
	    size->index >= sensor->model->num_modes)
		return -EINVAL;

	mode = &sensor->model->modes[size->index];
	size->min_width = mode->width;
	size->max_width = mode->width;
	size->min_height = mode->height;
	size->max_height = mode->height;
	return 0;
}

static int camera_get_format(struct v4l2_subdev *sd, struct v4l2_subdev_state *state,
			     struct v4l2_subdev_format *fmt)
{
	struct camera_sensor *sensor = container_of(sd, struct camera_sensor, sd);

	if (fmt->pad)
		return -EINVAL;
	if (fmt->which == V4L2_SUBDEV_FORMAT_TRY) {
		fmt->format = *v4l2_subdev_get_try_format(sd, state, 0);
		return 0;
	}

	mutex_lock(&sensor->lock);
	camera_format(sensor->mode, &fmt->format);
	mutex_unlock(&sensor->lock);
	return 0;
}

static int camera_set_format(struct v4l2_subdev *sd, struct v4l2_subdev_state *state,
			     struct v4l2_subdev_format *fmt)
{
	struct camera_sensor *sensor = container_of(sd, struct camera_sensor, sd);
	const struct camera_mode *mode;
	int ret = 0;

	if (fmt->pad)
		return -EINVAL;

	mode = v4l2_find_nearest_size(sensor->model->modes, sensor->model->num_modes,
				      width, height, fmt->format.width, fmt->format.height);
	if (fmt->which == V4L2_SUBDEV_FORMAT_TRY) {
		camera_format(mode, &fmt->format);
		*v4l2_subdev_get_try_format(sd, state, 0) = fmt->format;
		return 0;
	}

	mutex_lock(&sensor->lock);
	if (sensor->streaming && sensor->mode != mode)
		ret = -EBUSY;
	else if (sensor->mode != mode) {
		sensor->mode = mode;
		sensor->requested_frame_length = mode->frame_length;
	}
	camera_format(sensor->mode, &fmt->format);
	mutex_unlock(&sensor->lock);
	return ret;
}

static int camera_get_interval(struct v4l2_subdev *sd,
			       struct v4l2_subdev_frame_interval *interval)
{
	struct camera_sensor *sensor = container_of(sd, struct camera_sensor, sd);

	if (interval->pad)
		return -EINVAL;
	mutex_lock(&sensor->lock);
	interval->interval.numerator = sensor->mode->line_length *
		(sensor->streaming ? sensor->active_frame_length : sensor->requested_frame_length);
	interval->interval.denominator = sensor->mode->pixel_rate;
	mutex_unlock(&sensor->lock);
	return 0;
}

static int camera_set_interval(struct v4l2_subdev *sd,
			       struct v4l2_subdev_frame_interval *interval)
{
	struct camera_sensor *sensor = container_of(sd, struct camera_sensor, sd);
	struct v4l2_fract *requested = &interval->interval;
	struct i2c_client *client = sensor->client;
	const struct camera_mode *mode;
	u64 numerator, denominator;
	u32 frame_length, active_length;
	u8 exposure[2];
	int ret = 0;

	if (interval->pad)
		return -EINVAL;
	mutex_lock(&sensor->lock);
	mode = sensor->mode;
	frame_length = mode->frame_length;
	if (requested->denominator && requested->numerator) {
		numerator = (u64)mode->pixel_rate * requested->numerator;
		denominator = (u64)mode->line_length * requested->denominator;
		frame_length = clamp_t(u64, div64_u64(numerator + denominator / 2, denominator),
				       mode->frame_length, U16_MAX);
	}
	active_length = frame_length;
	if (sensor->streaming) {
		ret = camera_read(client->adapter, client->addr, CAMERA_COARSE_EXPOSURE,
				  exposure, sizeof(exposure));
		if (ret)
			goto unlock;
		active_length = max(active_length, (u32)get_unaligned_be16(exposure) +
				    max_t(u8, sensor->model->exposure_margin_lines, 3));
		if (active_length > U16_MAX) {
			ret = -ERANGE;
			goto unlock;
		}
		ret = camera_write(client, CAMERA_FRAME_LENGTH, active_length, true);
		if (ret)
			goto unlock;
		sensor->active_frame_length = active_length;
	}
	sensor->requested_frame_length = frame_length;
	requested->numerator = mode->line_length * active_length;
	requested->denominator = mode->pixel_rate;
unlock:
	mutex_unlock(&sensor->lock);
	return ret;
}

static const struct v4l2_subdev_video_ops camera_video_ops = {
	.s_stream = camera_set_stream,
	.g_frame_interval = camera_get_interval,
	.s_frame_interval = camera_set_interval,
};

static const struct v4l2_subdev_core_ops camera_core_ops = {
	.s_power = camera_set_power,
};

static const struct v4l2_subdev_pad_ops camera_pad_ops = {
	.init_cfg = camera_init_cfg,
	.enum_mbus_code = camera_enum_code,
	.enum_frame_size = camera_enum_size,
	.get_fmt = camera_get_format,
	.set_fmt = camera_set_format,
};

static const struct v4l2_subdev_ops camera_ops = {
	.core = &camera_core_ops,
	.video = &camera_video_ops,
	.pad = &camera_pad_ops,
};

static int camera_init_controls(struct camera_sensor *sensor)
{
	struct i2c_client *client = sensor->client;
	struct device *dev = &client->dev;
	bool calibrated;
	int ret;

	calibrated = sensor->model == &s5k4e5ya && sensor->focus_start < sensor->focus_macro &&
		     sensor->focus_macro <= S5K4E5YA_DAC_MAX;
	if (calibrated) {
		sensor->lens = devm_i2c_new_dummy_device(dev, client->adapter, S5K4E5YA_ACTUATOR_ADDR);
		if (IS_ERR(sensor->lens))
			return dev_err_probe(dev, PTR_ERR(sensor->lens), "cannot reserve rear lens address\n");
	}
	ret = v4l2_ctrl_handler_init(&sensor->controls, calibrated ? 3 : 2);
	if (ret)
		return ret;
	sensor->controls.lock = &sensor->lock;
	sensor->exposure = v4l2_ctrl_new_std(&sensor->controls, &camera_image_control_ops,
					    V4L2_CID_EXPOSURE, 1, sensor->mode->frame_length - 4, 1, 256);
	sensor->gain = v4l2_ctrl_new_std(&sensor->controls, &camera_image_control_ops,
					V4L2_CID_ANALOGUE_GAIN, sensor->model->min_gain,
					sensor->model->max_gain, 1, sensor->model->min_gain);
	if (calibrated)
		sensor->focus = v4l2_ctrl_new_std(&sensor->controls, &camera_focus_control_ops,
						 V4L2_CID_FOCUS_ABSOLUTE, sensor->focus_start,
						 sensor->focus_macro, 1, sensor->focus_start);
	if (sensor->controls.error) {
		ret = sensor->controls.error;
		v4l2_ctrl_handler_free(&sensor->controls);
		return ret;
	}
	sensor->exposure->flags |= V4L2_CTRL_FLAG_EXECUTE_ON_WRITE;
	sensor->gain->flags |= V4L2_CTRL_FLAG_EXECUTE_ON_WRITE;
	sensor->sd.ctrl_handler = &sensor->controls;
	return 0;
}

static ssize_t focus_sweep_show(struct device *dev, struct device_attribute *attr,
				char *buf)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct camera_sensor *sensor = container_of(sd, struct camera_sensor, sd);
	int ret;

	mutex_lock(&sensor->lock);
	if (sensor->powered || sensor->power_requested || sensor->streaming) {
		ret = -EBUSY;
		goto unlock;
	}
	ret = camera_power_on(sensor);
	if (ret)
		goto unlock;
	ret = camera_focus_move(sensor, sensor->focus_start);
	if (!ret)
		ret = camera_focus_move(sensor, sensor->focus_macro);
	if (!ret)
		ret = camera_focus_move(sensor, sensor->focus_start);
	camera_power_off(sensor);
	if (!ret)
		ret = sysfs_emit(buf, "address=0x%02x dac=%u,%u,%u\n",
				 sensor->lens->addr, sensor->focus_start, sensor->focus_macro,
				 sensor->focus_start);
unlock:
	mutex_unlock(&sensor->lock);
	return ret;
}
static DEVICE_ATTR_ADMIN_RO(focus_sweep);

static umode_t camera_focus_visible(struct kobject *kobj, struct attribute *attr, int index)
{
	struct v4l2_subdev *sd = dev_get_drvdata(kobj_to_dev(kobj));
	struct camera_sensor *sensor = container_of(sd, struct camera_sensor, sd);

	return sensor->focus ? attr->mode : 0;
}

static struct attribute *camera_focus_attrs[] = {
	&dev_attr_focus_sweep.attr,
	NULL
};

static const struct attribute_group camera_focus_group = {
	.attrs = camera_focus_attrs,
	.is_visible = camera_focus_visible,
};

static const struct attribute_group *camera_focus_groups[] = {
	&camera_focus_group,
	NULL
};

static int camera_sensor_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	const struct camera_sensor_model *model = of_device_get_match_data(dev);
	struct camera_sensor *sensor;
	struct clk *source;
	unsigned int i;
	int ret;

	if (!model)
		return -ENODEV;
	sensor = devm_kzalloc(dev, sizeof(*sensor), GFP_KERNEL);
	if (!sensor)
		return -ENOMEM;
	sensor->client = client;
	sensor->model = model;
	sensor->mode = &model->modes[0];
	sensor->requested_frame_length = sensor->mode->frame_length;

	sensor->reset = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(sensor->reset))
		return dev_err_probe(dev, PTR_ERR(sensor->reset), "cannot get reset GPIO\n");
	sensor->clock = devm_clk_get(dev, "xclk");
	if (IS_ERR(sensor->clock))
		return dev_err_probe(dev, PTR_ERR(sensor->clock), "cannot get sensor clock\n");
	source = devm_clk_get(dev, "xclk-source");
	if (IS_ERR(source))
		return dev_err_probe(dev, PTR_ERR(source), "cannot get sensor clock source\n");
	ret = clk_set_rate(source, CAMERA_XCLK_RATE);
	if (ret)
		return dev_err_probe(dev, ret, "cannot set sensor clock\n");
	if (clk_get_rate(sensor->clock) != CAMERA_XCLK_RATE)
		return dev_err_probe(dev, -ERANGE, "unexpected sensor clock rate %lu\n",
				      clk_get_rate(sensor->clock));

	for (i = 0; i < ARRAY_SIZE(model->supplies) && model->supplies[i]; i++) {
		sensor->supplies[i] = devm_regulator_get(dev, model->supplies[i]);
		if (IS_ERR(sensor->supplies[i]))
			return dev_err_probe(dev, PTR_ERR(sensor->supplies[i]),
					      "cannot get %s supply\n", model->supplies[i]);
	}
	sensor->num_supplies = i;

	ret = camera_power_on(sensor);
	if (ret)
		return dev_err_probe(dev, ret, "cannot power sensor\n");
	ret = camera_identify(sensor);
	camera_power_off(sensor);
	if (ret)
		return ret;

	mutex_init(&sensor->lock);
	v4l2_i2c_subdev_init(&sensor->sd, client, &camera_ops);
	ret = camera_init_controls(sensor);
	if (ret)
		goto destroy_lock;
	sensor->sd.flags |= V4L2_SUBDEV_FL_HAS_DEVNODE;
	sensor->sd.entity.function = MEDIA_ENT_F_CAM_SENSOR;
	sensor->pad.flags = MEDIA_PAD_FL_SOURCE;
	ret = media_entity_pads_init(&sensor->sd.entity, 1, &sensor->pad);
	if (ret)
		goto free_controls;

	ret = v4l2_async_register_subdev_sensor(&sensor->sd);
	if (!ret)
		return 0;

	media_entity_cleanup(&sensor->sd.entity);
free_controls:
	v4l2_ctrl_handler_free(&sensor->controls);
destroy_lock:
	mutex_destroy(&sensor->lock);
	return ret;
}

static void camera_sensor_remove(struct i2c_client *client)
{
	struct v4l2_subdev *sd = i2c_get_clientdata(client);
	struct camera_sensor *sensor = container_of(sd, struct camera_sensor, sd);

	v4l2_async_unregister_subdev(sd);
	camera_set_stream(sd, 0);
	camera_set_power(sd, 0);
	media_entity_cleanup(&sd->entity);
	v4l2_ctrl_handler_free(&sensor->controls);
	mutex_destroy(&sensor->lock);
}

static const struct of_device_id camera_sensor_match[] = {
	{ .compatible = "samsung,s5k4e5ya", .data = &s5k4e5ya },
	{ .compatible = "sony,imx119", .data = &imx119 },
	{ }
};
MODULE_DEVICE_TABLE(of, camera_sensor_match);

static struct i2c_driver camera_sensor_driver = {
	.driver = {
		.name = "v500-camera-sensors",
		.of_match_table = camera_sensor_match,
		.dev_groups = camera_focus_groups,
	},
	.probe_new = camera_sensor_probe,
	.remove = camera_sensor_remove,
};
module_i2c_driver(camera_sensor_driver);

MODULE_DESCRIPTION("LG V500 RAW camera sensors");
MODULE_LICENSE("GPL");
