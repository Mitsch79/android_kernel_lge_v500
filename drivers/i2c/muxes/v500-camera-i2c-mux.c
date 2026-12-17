// SPDX-License-Identifier: GPL-2.0-only
#include <linux/i2c-mux.h>
#include <linux/i2c.h>
#include <linux/mfd/syscon.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>

#define CAMERA_MUX_ENABLE_REG 0x03e0
#define CAMERA_MUX_SELECT_REG 0x20b8
#define CAMERA_MUX_ENABLE BIT(9)
#define CAMERA_MUX_SELECT_MASK GENMASK(1, 0)
#define CAMERA_MUX_SELECT_LEFT BIT(1)

struct apq8064_camera_i2c_mux {
	struct regmap *tlmm;
	u32 saved_enable;
	u32 saved_select;
	bool selected;
};

static int camera_mux_select(struct i2c_mux_core *mux, u32 channel)
{
	struct apq8064_camera_i2c_mux *camera = i2c_mux_priv(mux);
	int ret;

	ret = regmap_read(camera->tlmm, CAMERA_MUX_ENABLE_REG, &camera->saved_enable);
	if (ret)
		return ret;
	ret = regmap_read(camera->tlmm, CAMERA_MUX_SELECT_REG, &camera->saved_select);
	if (ret)
		return ret;

	ret = regmap_update_bits(camera->tlmm, CAMERA_MUX_ENABLE_REG,
				 CAMERA_MUX_ENABLE, CAMERA_MUX_ENABLE);
	if (ret)
		return ret;

	ret = regmap_update_bits(camera->tlmm, CAMERA_MUX_SELECT_REG,
				 CAMERA_MUX_SELECT_MASK, CAMERA_MUX_SELECT_LEFT);
	if (ret)
		regmap_update_bits(camera->tlmm, CAMERA_MUX_ENABLE_REG,
				   CAMERA_MUX_ENABLE, camera->saved_enable);
	else
		camera->selected = true;
	return ret;
}

static int camera_mux_deselect(struct i2c_mux_core *mux, u32 channel)
{
	struct apq8064_camera_i2c_mux *camera = i2c_mux_priv(mux);
	int ret, disable_ret;

	if (!camera->selected)
		return 0;
	camera->selected = false;
	ret = regmap_update_bits(camera->tlmm, CAMERA_MUX_SELECT_REG,
				 CAMERA_MUX_SELECT_MASK, camera->saved_select);
	disable_ret = regmap_update_bits(camera->tlmm, CAMERA_MUX_ENABLE_REG,
					CAMERA_MUX_ENABLE, camera->saved_enable);
	return ret ? ret : disable_ret;
}

static int camera_mux_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct i2c_adapter *parent;
	struct device_node *node;
	struct apq8064_camera_i2c_mux *camera;
	struct i2c_mux_core *mux;
	struct regmap *tlmm;
	int ret;

	tlmm = syscon_regmap_lookup_by_phandle(dev->of_node, "qcom,tlmm");
	if (IS_ERR(tlmm))
		return dev_err_probe(dev, PTR_ERR(tlmm), "cannot access camera mux registers\n");

	node = of_parse_phandle(dev->of_node, "i2c-parent", 0);
	if (!node)
		return -EINVAL;
	parent = of_get_i2c_adapter_by_node(node);
	of_node_put(node);
	if (!parent)
		return -EPROBE_DEFER;

	mux = i2c_mux_alloc(parent, dev, 1, sizeof(*camera), 0,
			    camera_mux_select, camera_mux_deselect);
	if (!mux) {
		ret = -ENOMEM;
		goto put_parent;
	}
	camera = i2c_mux_priv(mux);
	camera->tlmm = tlmm;
	platform_set_drvdata(pdev, mux);
	ret = i2c_mux_add_adapter(mux, 0, 0, 0);
	if (!ret)
		return 0;

put_parent:
	i2c_put_adapter(parent);
	return ret;
}

static void camera_mux_remove(struct platform_device *pdev)
{
	struct i2c_mux_core *mux = platform_get_drvdata(pdev);

	i2c_mux_del_adapters(mux);
	i2c_put_adapter(mux->parent);
}

static const struct of_device_id camera_mux_match[] = {
	{ .compatible = "qcom,apq8064-camera-i2c-mux" },
	{ }
};
MODULE_DEVICE_TABLE(of, camera_mux_match);

static struct platform_driver camera_mux_driver = {
	.driver = {
		.name = "apq8064-camera-i2c-mux",
		.of_match_table = camera_mux_match,
	},
	.probe = camera_mux_probe,
	.remove_new = camera_mux_remove,
};
module_platform_driver(camera_mux_driver);

MODULE_DESCRIPTION("APQ8064 camera I2C mux");
MODULE_LICENSE("GPL");
