/* SPDX-License-Identifier: GPL-2.0-only */
/* Included by clk-rpm.c. rpm_clk_lock serialises CCF and AWIFI masters.
 * Never call back into CCF, devfreq, regulators or runtime PM here.
 */
#include <linux/delay.h>
#include <linux/soc/qcom/v500-fabric.h>
#include "v500-fabric-calc.h"

static const u32 fabric_clk[] = {
	QCOM_RPM_APPS_FABRIC_CLK, QCOM_RPM_SYS_FABRIC_CLK,
	QCOM_RPM_MM_FABRIC_CLK, QCOM_RPM_EBI1_CLK
};
static const u32 fabric_arb[] = {
	QCOM_RPM_APPS_FABRIC_ARB, QCOM_RPM_SYS_FABRIC_ARB, QCOM_RPM_MM_FABRIC_ARB
};
static struct {
	struct qcom_rpm *rpm;
	struct v500_bus_demand clients;
	struct v500_bus_plan last, next;
	bool running, failed, applied, display;
	unsigned int updates, nclk, narb, errors;
} vf;

static int vf_confirm(const u32 target[4])
{
	u32 rate[4];
	int i, j;

	for (i = 0; i < 10; i++) {
		if (!qcom_rpm_v500_fabric_status(vf.rpm, rate, NULL, NULL)) {
			for (j = 0; j < FAB_LINKS; j++)
				if (rate[j] < target[j])
					break;
			if (j == FAB_LINKS)
				return 0;
		}
		usleep_range(50, 100);
	}
	pr_err("V500FAB status below %u/%u/%u/%u kHz\n",
	       target[0], target[1], target[2], target[3]);
	return -ERANGE;
}

static int vf_clock(int ctx, int link, u32 khz)
{
	int ret = qcom_rpm_write(vf.rpm, ctx, fabric_clk[link], &khz, 1);

	if (!ret) {
		vf.last.rate[ctx][link] = khz;
		vf.nclk++;
	}
	return ret;
}

/* Once a request has uncertain completion do not trust cached rates.
 * Retry every prerequisite, keep the full envelope for this boot.
 */
static int vf_peak(int cause)
{
	int c, i, rc, err = 0;

	vf.running = false;
	vf.failed = true;
	vf.errors++;
	for (c = 0; c < 2; c++)
		for (i = 0; i < FAB_LINKS; i++) {
			static const u8 seq[] = { FAB_EBI, FAB_APPS, FAB_SYS, FAB_MM };

			rc = vf_clock(c, seq[i], fabric_peak[seq[i]]);
			if (rc && !err)
				err = rc;
		}
	if (!err)
		err = vf_confirm(fabric_peak);
	pr_err_ratelimited("V500FAB fallback cause=%d peak=%d\n", cause, err);
	vf.applied = !err;
	return err;
}

static int vf_commit(bool force_ebi)
{
	struct v500_bus_plan *p = &vf.next;
	int c, i, ret;
	bool dirty = false;

	lockdep_assert_held(&rpm_clk_lock);
	if (vf.failed)
		return vf.applied ? 0 : vf_peak(-EIO);
	if (!vf.running)
		return 0;
	v500_bus_plan(&vf.clients, p);
	/* Raise memory and the destination before any initiator. */
	for (c = 0; c < 2; c++) {
		static const int order[] = { FAB_EBI, FAB_APPS, FAB_SYS, FAB_MM };

		for (i = 0; i < FAB_LINKS; i++) {
			int l = order[i];
			u32 rate = p->rate[c][l], old = vf.last.rate[c][l];

			if (rate < old || (rate == old && !(force_ebi && !c && l == FAB_EBI)))
				continue;
			ret = vf_clock(c, l, rate);
			if (ret)
				return vf_peak(ret);
			dirty = true;
		}
	}
	/* LG multi-tier images contain only average throughput. Krait
	 * requests instantaneous bandwidth only, so both images agree.
	 */
	for (i = 0; i < 3; i++) {
		size_t len = fabric_words[i] * sizeof(u32);

		if (vf.applied && !memcmp(p->arb[i], vf.last.arb[i], len))
			continue;
		for (c = 0; c < 2; c++) {
			ret = qcom_rpm_write(vf.rpm, c, fabric_arb[i],
					     p->arb[i], fabric_words[i]);
			if (ret)
				return vf_peak(ret);
			vf.narb++;
		}
		memcpy(vf.last.arb[i], p->arb[i], len);
		dirty = true;
	}
	/* Release the initiator first. RPM may still select higher rates. */
	for (c = 0; c < 2; c++) {
		static const int order[] = { FAB_MM, FAB_SYS, FAB_APPS, FAB_EBI };

		for (i = 0; i < FAB_LINKS; i++) {
			int l = order[i];
			u32 rate = p->rate[c][l];

			if (rate >= vf.last.rate[c][l])
				continue;
			ret = vf_clock(c, l, rate);
			if (ret)
				return vf_peak(ret);
			dirty = true;
		}
	}
	if (dirty) {
		ret = vf_confirm(p->rate[0]);
		if (ret)
			return vf_peak(ret);
		vf.updates++;
	}
	vf.applied = true;
	return 0;
}

static void vf_release(void *arg)
{
	mutex_lock(&rpm_clk_lock);
	if (vf.rpm == arg)
		memset(&vf, 0, sizeof(vf));
	mutex_unlock(&rpm_clk_lock);
}

static int vf_probe(struct device *dev, struct qcom_rpm *rpm)
{
	u32 rates[4], ctl;
	bool interleaved;
	int ret;

	if (!of_machine_is_compatible("lg,v500") ||
	    !of_device_is_compatible(dev->of_node, "qcom,rpmcc-apq8064"))
		return 0;
	ret = qcom_rpm_v500_fabric_status(rpm, rates, &ctl, &interleaved);
	if (ret)
		return ret;
	dev_info(dev, "V500FAB handoff %u/%u/%u/%u ctl=%x interleaved=%d\n",
		 rates[0], rates[1], rates[2], rates[3], ctl, interleaved);
	mutex_lock(&rpm_clk_lock);
	vf.rpm = rpm;
	vf.clients.interleaved = interleaved;
	/* Preserve the incoming state until the 6.1 boot guard is
	 * installed. Never expose a low rate during driver registration.
	 */
	memcpy(vf.last.rate[0], rates, sizeof(rates));
	vf.clients.ccf[0][FAB_EBI] = fabric_peak[FAB_EBI];
	mutex_unlock(&rpm_clk_lock);
	return devm_add_action_or_reset(dev, vf_release, rpm);
}

static int vf_link(struct clk_rpm *r)
{
	int i;

	if (!vf.rpm || vf.rpm != r->rpm)
		return -1;
	for (i = 0; i < FAB_LINKS; i++)
		if (fabric_clk[i] == r->rpm_clk_id)
			return i;
	return -1;
}

static int vf_handoff(struct clk_rpm *r, int l)
{
	int ret = 0;

	/* The normal and active-only clocks name one physical resource. */
	if (r->active_only)
		return 0;
	mutex_lock(&rpm_clk_lock);
	ret = vf_clock(0, l, fabric_peak[l]);
	if (!ret)
		ret = vf_clock(1, l, fabric_peak[l]);
	mutex_unlock(&rpm_clk_lock);
	return ret;
}

static int vf_ccf(int ctx, int l, u32 khz)
{
	lockdep_assert_held(&rpm_clk_lock);
	vf.clients.ccf[ctx][l] = min(khz, fabric_peak[l]);
	if (!vf.running && !vf.failed)
		return l == FAB_EBI ? vf_clock(ctx, l, vf.clients.ccf[ctx][l]) : 0;
	return vf_commit(!ctx && l == FAB_EBI);
}

int v500_fabric_start(void)
{
	int ret = 0;

	mutex_lock(&rpm_clk_lock);
	if (!vf.rpm || vf.running || vf.failed || !vf.display ||
	    !vf.clients.ccf[0][FAB_EBI])
		goto out;
	ret = qcom_rpm_v500_fabric_mt(vf.rpm);
	if (ret) {
		ret = vf_peak(ret);
		goto out;
	}
	vf.running = true;
	ret = vf_commit(true);
	if (!ret && vf.running)
		pr_info("V500FAB active, multi-tier, timer floor 54000 kHz\n");
out:
	mutex_unlock(&rpm_clk_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(v500_fabric_start);

int v500_fabric_vote(enum v500_master master, u32 ab, u32 ib)
{
	int ret;

	if ((unsigned int)master >= V500_MASTERS)
		return -EINVAL;
	if (!of_machine_is_compatible("lg,v500"))
		return 0;
	mutex_lock(&rpm_clk_lock);
	vf.clients.v[master] = (struct v500_bw_path){ ab, max(ab, ib) };
	ret = vf_commit(false);
	mutex_unlock(&rpm_clk_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(v500_fabric_vote);

int v500_fabric_display(u32 ab0, u32 ab1, u32 ib)
{
	int ret;

	mutex_lock(&rpm_clk_lock);
	vf.clients.v[V500_MDP0] = (struct v500_bw_path){ ab0, max(ab0, ib) };
	vf.clients.v[V500_MDP1] = (struct v500_bw_path){ ab1, max(ab1, ib) };
	vf.display = true;
	ret = vf_commit(false);
	mutex_unlock(&rpm_clk_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(v500_fabric_display);

int v500_fabric_codec(unsigned long hz)
{
	/* devices-8064.c, APQ8064 VDEC uses the video and companion
	 * encoder ports plus two AP accesses. The port currently decodes.
	 */
	static const struct v500_bw_path decode[][3] = {
		{ {0, 0}, {0, 0}, {0, 0} },
		{ {40894464, 327155712}, {48234496, 192937984}, {1000000, 2000000} },
		{ {121634816, 973078528}, {155189248, 620756992}, {3500000, 7000000} },
		{ {222298112, 2560000000U}, {330301440, 2560000000U}, {5000000, 700000000} },
		{ {222298112, 3522000000U}, {330301440, 3522000000U}, {5000000, 700000000} },
	};
	int index = hz > 200000000 ? 4 : hz > 133330000 ? 3 :
		    hz > 48000000 ? 2 : !!hz;
	int ret;

	mutex_lock(&rpm_clk_lock);
	memcpy(&vf.clients.v[V500_VENC], decode[index], sizeof(decode[0]));
	ret = vf_commit(false);
	mutex_unlock(&rpm_clk_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(v500_fabric_codec);

static ssize_t v500_fabric_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	int i, c, len;

	mutex_lock(&rpm_clk_lock);
	len = sysfs_emit(buf, "%u %u %u %u %u %u", vf.running, vf.failed,
			 vf.updates, vf.nclk, vf.narb, vf.errors);
	for (c = 0; c < 2; c++)
		for (i = 0; i < FAB_LINKS; i++)
			len += sysfs_emit_at(buf, len, " %u", vf.last.rate[c][i]);
	for (i = 0; i < V500_MASTERS; i++)
		len += sysfs_emit_at(buf, len, " %u %u",
				     vf.clients.v[i].ab, vf.clients.v[i].ib);
	mutex_unlock(&rpm_clk_lock);
	return len + sysfs_emit_at(buf, len, "\n");
}
static DEVICE_ATTR_RO(v500_fabric);
static struct attribute *vf_attrs[] = { &dev_attr_v500_fabric.attr, NULL };
ATTRIBUTE_GROUPS(vf);
