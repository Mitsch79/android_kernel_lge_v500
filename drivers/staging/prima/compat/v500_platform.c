// SPDX-License-Identifier: GPL-2.0-only
/* The LG HDD client expects a single WCNSS platform device. Linux 6.1
 * enumerates it below the WCNSS_CTRL endpoint after the NV transaction. */
#include <linux/dma-mapping.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>
#include <linux/remoteproc.h>
#include <linux/soc/qcom/smem_state.h>
#include <linux/thermal.h>
#include <linux/wcnss_wlan.h>
#include <mach/msm_smsm.h>
#include <mach/subsystem_restart.h>

int v500_prima_start(void);
void v500_prima_stop(void);

struct v500_vote {
	struct work_struct release;
	struct rproc *riva;
};

struct v500_radio {
	struct device *dev;
	struct resource mem;
	struct qcom_smem_state *smsm;
	struct rproc *riva;
	phandle phandle;
	int tx, rx;
	unsigned int serial;
	bool stopping;
	const struct dev_pm_ops *pm;
	void (*tm)(struct device *, int);
	struct thermal_cooling_device *cooling;
	unsigned long level;
	struct v500_vote *vote;
};

static struct v500_radio *radio;
static DEFINE_MUTEX(vote_lock);
static DEFINE_MUTEX(thermal_lock);

struct device *wcnss_wlan_get_device(void)
{
	return radio ? radio->dev : NULL;
}

struct resource *wcnss_wlan_get_memory_map(struct device *dev)
{
	return dev && dev == wcnss_wlan_get_device() ? &radio->mem : NULL;
}

int wcnss_wlan_get_dxe_tx_irq(struct device *dev)
{
	return wcnss_wlan_get_memory_map(dev) ? radio->tx : -ENODEV;
}

int wcnss_wlan_get_dxe_rx_irq(struct device *dev)
{
	return wcnss_wlan_get_memory_map(dev) ? radio->rx : -ENODEV;
}

int wcnss_device_ready(void)
{
	return radio && !READ_ONCE(radio->stopping);
}

int wcnss_device_is_shutdown(void)
{
	return !wcnss_device_ready();
}

unsigned int wcnss_get_serial_number(void)
{
	return radio ? radio->serial : 0;
}

int wcnss_wlan_iris_xo_mode(void)
{
	return wcnss_device_ready() ? WCNSS_XO_48MHZ : -ENODEV;
}

int smsm_change_state(unsigned int state, u32 clear, u32 set)
{
	if (!radio || state != SMSM_APPS_STATE || ((clear | set) & ~GENMASK(10, 9)))
		return -EINVAL;
	return qcom_smem_state_update_bits(radio->smsm, clear | set, set);
}

/* Never call rproc_shutdown under a remoteproc removal callback. The
 * worker holds its own reference until the matching power vote is gone. */
static void v500_release_vote(struct work_struct *work)
{
	struct v500_vote *v = container_of(work, struct v500_vote, release);

	rproc_shutdown(v->riva);
	rproc_put(v->riva);
	kfree(v);
}

int req_riva_power_on_lock(char *name)
{
	struct v500_vote *v;
	int ret = 0;

	if (!name || strcmp(name, "wlan"))
		return -EINVAL;
	mutex_lock(&vote_lock);
	if (!wcnss_device_ready() || radio->vote) {
		ret = -EBUSY;
		goto out;
	}
	v = kzalloc(sizeof(*v), GFP_KERNEL);
	if (!v) {
		ret = -ENOMEM;
		goto out;
	}
	v->riva = rproc_get_by_phandle(radio->phandle);
	if (!v->riva) {
		ret = -ENODEV;
		kfree(v);
		goto out;
	}
	ret = rproc_boot(v->riva);
	if (ret) {
		rproc_put(v->riva);
		kfree(v);
		goto out;
	}
	INIT_WORK(&v->release, v500_release_vote);
	radio->vote = v;
out:
	mutex_unlock(&vote_lock);
	return ret;
}

int free_riva_power_on_lock(char *name)
{
	int ret = -ENOENT;

	if (!name || strcmp(name, "wlan"))
		return -EINVAL;
	mutex_lock(&vote_lock);
	if (radio && radio->vote) {
		schedule_work(&radio->vote->release);
		radio->vote = NULL;
		ret = 0;
	}
	mutex_unlock(&vote_lock);
	return ret;
}

int subsystem_restart(const char *name)
{
	if (!name || strcmp(name, "wcnss") || !wcnss_device_ready())
		return -ENODEV;
	rproc_report_crash(radio->riva, RPROC_FATAL_ERROR);
	return 0;
}

void wcnss_reset_intr(void)
{
	subsystem_restart("wcnss");
}

void wcnss_wlan_register_pm_ops(struct device *dev, const struct dev_pm_ops *ops)
{
	if (dev == wcnss_wlan_get_device() && dev)
		WRITE_ONCE(radio->pm, ops);
}

void wcnss_wlan_unregister_pm_ops(struct device *dev, const struct dev_pm_ops *ops)
{
	if (dev == wcnss_wlan_get_device() && dev && radio->pm == ops)
		WRITE_ONCE(radio->pm, NULL);
}

static int v500_suspend(struct device *dev)
{
	const struct dev_pm_ops *pm = READ_ONCE(radio->pm);

	return pm && pm->suspend ? pm->suspend(dev) : 0;
}

static int v500_resume(struct device *dev)
{
	const struct dev_pm_ops *pm = READ_ONCE(radio->pm);

	return pm && pm->resume ? pm->resume(dev) : 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(v500_pm, v500_suspend, v500_resume);

static int v500_max(struct thermal_cooling_device *c, unsigned long *level)
{
	*level = 4;
	return 0;
}

static int v500_get(struct thermal_cooling_device *c, unsigned long *level)
{
	struct v500_radio *r = c->devdata;

	*level = READ_ONCE(r->level);
	return 0;
}

static int v500_set(struct thermal_cooling_device *c, unsigned long level)
{
	struct v500_radio *r = c->devdata;

	if (level > 4)
		return -EINVAL;
	mutex_lock(&thermal_lock);
	WRITE_ONCE(r->level, level);
	if (r->tm)
		r->tm(r->dev, level);
	mutex_unlock(&thermal_lock);
	return 0;
}

static const struct thermal_cooling_device_ops v500_cooling_ops = {
	.get_max_state = v500_max,
	.get_cur_state = v500_get,
	.set_cur_state = v500_set,
};

void wcnss_register_thermal_mitigation(struct device *dev,
				       void (*notify)(struct device *, int))
{
	if (!dev || dev != wcnss_wlan_get_device())
		return;
	mutex_lock(&thermal_lock);
	radio->tm = notify;
	mutex_unlock(&thermal_lock);
}

void wcnss_unregister_thermal_mitigation(void (*notify)(struct device *, int))
{
	mutex_lock(&thermal_lock);
	if (radio && radio->tm == notify)
		radio->tm = NULL;
	mutex_unlock(&thermal_lock);
}

static int v500_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *np;
	struct v500_radio *r;
	struct qcom_smem_state *rings;
	struct resource ccu, dxe;
	unsigned int first, second;
	int ret;

	if (!dev->parent || !of_device_is_compatible(dev->parent->of_node,
						    "lge,v500-wcnss"))
		return -ENODEV;
	r = devm_kzalloc(dev, sizeof(*r), GFP_KERNEL);
	if (!r)
		return -ENOMEM;
	r->dev = dev;
	np = of_parse_phandle(dev->parent->of_node, "qcom,mmio", 0);
	if (!np)
		return -EINVAL;
	r->phandle = np->phandle;
	ret = of_address_to_resource(np, 0, &ccu);
	if (!ret)
		ret = of_address_to_resource(np, 1, &dxe);
	of_node_put(np);
	if (ret || ccu.start != 0x03200800 || dxe.start != 0x03202000)
		return -EINVAL;
	/* Prima uses absolute offsets relative to the AWIFI/riva base. */
	r->mem = (struct resource)DEFINE_RES_MEM(0x03000000, 0x00280000);
	r->tx = platform_get_irq_byname(pdev, "tx");
	if (r->tx < 0)
		return r->tx;
	r->rx = platform_get_irq_byname(pdev, "rx");
	if (r->rx < 0)
		return r->rx;
	r->smsm = devm_qcom_smem_state_get(dev, "tx-enable", &first);
	if (IS_ERR(r->smsm))
		return PTR_ERR(r->smsm);
	rings = devm_qcom_smem_state_get(dev, "tx-rings-empty", &second);
	if (IS_ERR(rings))
		return PTR_ERR(rings);
	if (first != 10 || second != 9 || rings != r->smsm)
		return -EINVAL;
	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;
	r->riva = rproc_get_by_phandle(r->phandle);
	if (!r->riva)
		return -EPROBE_DEFER;
	if (cmpxchg(&radio, NULL, r)) {
		ret = -EBUSY;
		goto put;
	}
	of_property_read_u32(dev->of_node, "lge,wlan-serial", &r->serial);
	r->cooling = thermal_cooling_device_register("v500-wlan", r, &v500_cooling_ops);
	if (IS_ERR(r->cooling)) {
		ret = PTR_ERR(r->cooling);
		goto clear;
	}
	ret = v500_prima_start();
	if (!ret) {
		dev_info(dev, "LG Prima 3.2.7.47 ready\n");
		return 0;
	}
	free_riva_power_on_lock("wlan");
	thermal_cooling_device_unregister(r->cooling);
clear:
	radio = NULL;
put:
	rproc_put(r->riva);
	return ret;
}

static int v500_remove(struct platform_device *pdev)
{
	struct v500_radio *r = radio;

	WRITE_ONCE(r->stopping, true);
	v500_prima_stop();
	free_riva_power_on_lock("wlan");
	thermal_cooling_device_unregister(r->cooling);
	radio = NULL;
	rproc_put(r->riva);
	return 0;
}

static const struct of_device_id v500_ids[] = {
	{ .compatible = "qcom,wcnss-wlan" },
	{}
};
static struct platform_driver v500_driver = {
	.probe = v500_probe,
	.remove = v500_remove,
	.driver = {
		.name = "v500-prima",
		.of_match_table = v500_ids,
		.pm = pm_sleep_ptr(&v500_pm),
		.probe_type = PROBE_PREFER_ASYNCHRONOUS,
	},
};
builtin_platform_driver(v500_driver);
