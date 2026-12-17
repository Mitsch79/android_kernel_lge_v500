// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2018, The Linux Foundation. All rights reserved.

#include <linux/soc/qcom/v500-dvfs.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/err.h>
#include <linux/io.h>
#include <linux/regmap.h>
#include <linux/of_platform.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/cpu.h>
#include <linux/cpufreq.h>
#include <linux/init.h>
#include <linux/mfd/qcom_rpm.h>
#include <linux/pm_qos.h>
#include <linux/soc/qcom/v500-krait.h>
#include <linux/soc/qcom/v500-pxo.h>
#include <linux/string.h>
#include <linux/suspend.h>
#include <linux/slab.h>
#include <linux/pm_opp.h>
#include <linux/delay.h>

#include <asm/krait-l2-accessors.h>

#include "clk-krait.h"
#include <linux/soc/qcom/v500-charger.h>
#include "v500-krait-power.h"

static unsigned int sec_mux_map[] = {
	2,
	0,
};

static unsigned int pri_mux_map[] = {
	1,
	2,
	0,
};

/*
 * Notifier function for switching the muxes to safe parent
 * while the hfpll is getting reprogrammed.
 */
static int krait_notifier_cb(struct notifier_block *nb,
			     unsigned long event,
			     void *data)
{
	int ret = 0;
	struct krait_mux_clk *mux = container_of(nb, struct krait_mux_clk,
						 clk_nb);
	/* Switch to safe parent */
	if (event == PRE_RATE_CHANGE) {
		mux->old_index = krait_mux_clk_ops.get_parent(&mux->hw);
		ret = krait_mux_clk_ops.set_parent(&mux->hw, mux->safe_sel);
		mux->reparent = false;
	/*
	 * By the time POST_RATE_CHANGE notifier is called,
	 * clk framework itself would have changed the parent for the new rate.
	 * Only otherwise, put back to the old parent.
	 */
	} else if (event == POST_RATE_CHANGE) {
		if (!mux->reparent)
			ret = krait_mux_clk_ops.set_parent(&mux->hw,
							   mux->old_index);
	}

	return notifier_from_errno(ret);
}

static int krait_notifier_register(struct device *dev, struct clk *clk,
				   struct krait_mux_clk *mux)
{
	int ret = 0;

	mux->clk_nb.notifier_call = krait_notifier_cb;
	ret = clk_notifier_register(clk, &mux->clk_nb);
	if (ret)
		dev_err(dev, "failed to register clock notifier: %d\n", ret);

	return ret;
}

static int
krait_add_div(struct device *dev, int id, const char *s, unsigned int offset)
{
	struct krait_div2_clk *div;
	struct clk_init_data init = {
		.num_parents = 1,
		.ops = &krait_div2_clk_ops,
		.flags = CLK_SET_RATE_PARENT,
	};
	const char *p_names[1];
	struct clk *clk;

	div = devm_kzalloc(dev, sizeof(*div), GFP_KERNEL);
	if (!div)
		return -ENOMEM;

	div->width = 2;
	div->shift = 6;
	div->lpl = id >= 0;
	div->offset = offset;
	div->hw.init = &init;

	init.name = kasprintf(GFP_KERNEL, "hfpll%s_div", s);
	if (!init.name)
		return -ENOMEM;

	init.parent_names = p_names;
	p_names[0] = kasprintf(GFP_KERNEL, "hfpll%s", s);
	if (!p_names[0]) {
		kfree(init.name);
		return -ENOMEM;
	}

	clk = devm_clk_register(dev, &div->hw);
	kfree(p_names[0]);
	kfree(init.name);

	return PTR_ERR_OR_ZERO(clk);
}

static int
krait_add_sec_mux(struct device *dev, int id, const char *s,
		  unsigned int offset, bool unique_aux)
{
	int ret;
	struct krait_mux_clk *mux;
	static const char *sec_mux_list[] = {
		"acpu_aux",
		"qsb",
	};
	struct clk_init_data init = {
		.parent_names = sec_mux_list,
		.num_parents = ARRAY_SIZE(sec_mux_list),
		.ops = &krait_mux_clk_ops,
		.flags = CLK_SET_RATE_PARENT,
	};
	struct clk *clk;

	mux = devm_kzalloc(dev, sizeof(*mux), GFP_KERNEL);
	if (!mux)
		return -ENOMEM;

	mux->offset = offset;
	mux->lpl = id >= 0;
	mux->mask = 0x3;
	mux->shift = 2;
	mux->parent_map = sec_mux_map;
	mux->hw.init = &init;
	mux->safe_sel = 0;

	/* Checking for qcom,krait-cc-v1 or qcom,krait-cc-v2 is not
	 * enough to limit this to apq/ipq8064. Directly check machine
	 * compatible to correctly handle this errata.
	 */
	if (of_machine_is_compatible("qcom,ipq8064") ||
	    of_machine_is_compatible("qcom,apq8064"))
		mux->disable_sec_src_gating = true;

	init.name = kasprintf(GFP_KERNEL, "krait%s_sec_mux", s);
	if (!init.name)
		return -ENOMEM;

	if (unique_aux) {
		sec_mux_list[0] = kasprintf(GFP_KERNEL, "acpu%s_aux", s);
		if (!sec_mux_list[0]) {
			clk = ERR_PTR(-ENOMEM);
			goto err_aux;
		}
	}

	clk = devm_clk_register(dev, &mux->hw);

	ret = krait_notifier_register(dev, clk, mux);
	if (ret)
		goto unique_aux;

unique_aux:
	if (unique_aux)
		kfree(sec_mux_list[0]);
err_aux:
	kfree(init.name);
	return PTR_ERR_OR_ZERO(clk);
}

static struct clk *
krait_add_pri_mux(struct device *dev, int id, const char *s,
		  unsigned int offset)
{
	int ret;
	struct krait_mux_clk *mux;
	const char *p_names[3];
	struct clk_init_data init = {
		.parent_names = p_names,
		.num_parents = ARRAY_SIZE(p_names),
		.ops = &krait_mux_clk_ops,
		.flags = CLK_SET_RATE_PARENT,
	};
	struct clk *clk;

	mux = devm_kzalloc(dev, sizeof(*mux), GFP_KERNEL);
	if (!mux)
		return ERR_PTR(-ENOMEM);

	mux->mask = 0x3;
	mux->shift = 0;
	mux->offset = offset;
	mux->lpl = id >= 0;
	mux->parent_map = pri_mux_map;
	mux->hw.init = &init;
	mux->safe_sel = 2;

	init.name = kasprintf(GFP_KERNEL, "krait%s_pri_mux", s);
	if (!init.name)
		return ERR_PTR(-ENOMEM);

	p_names[0] = kasprintf(GFP_KERNEL, "hfpll%s", s);
	if (!p_names[0]) {
		clk = ERR_PTR(-ENOMEM);
		goto err_p0;
	}

	p_names[1] = kasprintf(GFP_KERNEL, "hfpll%s_div", s);
	if (!p_names[1]) {
		clk = ERR_PTR(-ENOMEM);
		goto err_p1;
	}

	p_names[2] = kasprintf(GFP_KERNEL, "krait%s_sec_mux", s);
	if (!p_names[2]) {
		clk = ERR_PTR(-ENOMEM);
		goto err_p2;
	}

	clk = devm_clk_register(dev, &mux->hw);

	ret = krait_notifier_register(dev, clk, mux);
	if (ret)
		goto err_p3;
err_p3:
	kfree(p_names[2]);
err_p2:
	kfree(p_names[1]);
err_p1:
	kfree(p_names[0]);
err_p0:
	kfree(init.name);
	return clk;
}

/* id < 0 for L2, otherwise id == physical CPU number */
static struct clk *krait_add_clks(struct device *dev, int id, bool unique_aux)
{
	int ret;
	unsigned int offset;
	void *p = NULL;
	const char *s;
	struct clk *clk;

	if (id >= 0) {
		offset = 0x4501 + (0x1000 * id);
		s = p = kasprintf(GFP_KERNEL, "%d", id);
		if (!s)
			return ERR_PTR(-ENOMEM);
	} else {
		offset = 0x500;
		s = "_l2";
	}

	ret = krait_add_div(dev, id, s, offset);
	if (ret) {
		clk = ERR_PTR(ret);
		goto err;
	}

	ret = krait_add_sec_mux(dev, id, s, offset, unique_aux);
	if (ret) {
		clk = ERR_PTR(ret);
		goto err;
	}

	clk = krait_add_pri_mux(dev, id, s, offset);
err:
	kfree(p);
	return clk;
}

static struct clk *krait_of_get(struct of_phandle_args *clkspec, void *data)
{
	unsigned int idx = clkspec->args[0];
	struct clk **clks = data;

	if (idx >= 5) {
		pr_err("%s: invalid clock index %d\n", __func__, idx);
		return ERR_PTR(-EINVAL);
	}

	return clks[idx] ? : ERR_PTR(-ENODEV);
}

static const struct of_device_id krait_cc_match_table[] = {
	{ .compatible = "qcom,krait-cc-v1", (void *)1UL },
	{ .compatible = "qcom,krait-cc-v2" },
	{}
};
MODULE_DEVICE_TABLE(of, krait_cc_match_table);

#if IS_ENABLED(CONFIG_SUSPEND) && IS_ENABLED(CONFIG_CPU_FREQ)
#define V500_STANDBY_CPU_KHZ	384000
#define V500_STANDBY_EBI_HZ	133000000UL
#define V500_STANDBY_EBI_STATUS_HZ	133333000UL
#define V500_AWAKE_EBI_HZ	533000000UL
#define V500_STANDBY_L2_HZ	384000000UL
#define V500_STANDBY_L2_MUX	0x0500
#define V500_STANDBY_L2_SRC	GENMASK(3, 0)
#define V500_STANDBY_L2_PLL8	(2 << 2)
#define V500_STANDBY_L2_PRIMARY	GENMASK(1, 0)
#define V500_STANDBY_L2_HFPLL	1
#define V500_STANDBY_CPU_MUX(cpu)	(0x4501 + ((cpu) * 0x1000))
#define V500_STANDBY_CPU_SRC	0x0f0f
#define V500_STANDBY_CPU_PLL8	0x0808

/* The full Android handoff releases this state once per LG charger boot. */
bool v500_krait_standby_is_charger_boot(void)
{
	return v500_charger_active();
}
EXPORT_SYMBOL_GPL(v500_krait_standby_is_charger_boot);

struct v500_standby_policy {
	struct cpufreq_policy *policy;
	struct freq_qos_request cap;
};

#include "v500-active-plan.h"

struct v500_standby_ebi {
	struct device *dev;
	struct regulator *mem, *dig;
	enum v500_level level;
	unsigned int visits[3];
	bool verified, paused, disabled, blocked;
	struct clk **clks;
	struct clk *ebi;
	unsigned long awake_l2;
	struct v500_standby_policy cpu[4];
	bool hotplug_disabled;
	bool reduced;
	bool platform;
	unsigned long unverified_cpus;
	bool recovery_hold;
};

static bool v500_platform_low_clocks;

bool v500_krait_platform_clocks_requested(void)
{
	struct device_node *root;
	bool enabled;

	if (pm_suspend_target_state != PM_SUSPEND_MEM ||
	    !of_machine_is_compatible("lg,v500") || v500_krait_standby_is_charger_boot())
		return false;

	root = of_find_node_by_path("/");
	enabled = of_property_read_bool(root, "lge,v500-platform-standby-clocks");
	of_node_put(root);
	return enabled;
}
EXPORT_SYMBOL_GPL(v500_krait_platform_clocks_requested);

bool v500_krait_platform_clocks_ready(void)
{
	u32 cpu, l2;

	if (!READ_ONCE(v500_platform_low_clocks) || !irqs_disabled() ||
	    smp_processor_id() != 0 || num_online_cpus() != 1)
		return false;

	cpu = krait_get_l2_indirect_reg(V500_STANDBY_CPU_MUX(0));
	l2 = krait_get_l2_indirect_reg(V500_STANDBY_L2_MUX);
	return (cpu & V500_STANDBY_CPU_SRC) == V500_STANDBY_CPU_PLL8 &&
	       (l2 & V500_STANDBY_L2_SRC) == V500_STANDBY_L2_PLL8;
}
EXPORT_SYMBOL_GPL(v500_krait_platform_clocks_ready);

static void v500_standby_uncap(struct v500_standby_ebi *standby)
{
	unsigned int cpu;

	for (cpu = 0; cpu < ARRAY_SIZE(standby->cpu); cpu++) {
		struct v500_standby_policy *saved = &standby->cpu[cpu];

		if (!saved->policy)
			continue;
		freq_qos_remove_request(&saved->cap);
		cpufreq_cpu_put(saved->policy);
		saved->policy = NULL;
	}
	if (standby->hotplug_disabled) {
		cpu_hotplug_enable();
		standby->hotplug_disabled = false;
	}
}

static int v500_standby_finish(struct device *dev);

static int v500_standby_prepare(struct device *dev)
{
	struct v500_standby_ebi *standby = dev_get_drvdata(dev);
	bool platform = v500_krait_platform_clocks_requested();
	unsigned int cpu;
	int ret = -ENODEV;

	if (standby && standby->recovery_hold) {
		/* A later suspend may retry the verified awake-state recovery. */
		ret = v500_standby_finish(dev);
		if (ret)
			return ret;
	}
	if (!standby || v500_charger_active() ||
	    (!platform && pm_suspend_target_state != PM_SUSPEND_TO_IDLE))
		return 0;
	if (standby->reduced)
		return -EBUSY;
	if (!clk_rpm_v500_standby_ebi_l2_enabled()) {
		dev_info(dev, "V500 standby EBI1/L2: disabled for this suspend\n");
		return platform ? -EBUSY : 0;
	}
	standby->platform = platform;

	/*
	 * Cap each currently online policy before dpm_suspend() stops the
	 * governors. Keep the cap through wake until EBI1 is back at 533 MHz.
	 */
	cpu_hotplug_disable();
	standby->hotplug_disabled = true;
	for_each_online_cpu(cpu) {
		struct v500_standby_policy *saved;
		struct cpufreq_policy *policy;

		if (cpu >= ARRAY_SIZE(standby->cpu)) {
			ret = -ENODEV;
			goto fallback;
		}
		saved = &standby->cpu[cpu];
		policy = cpufreq_cpu_get(cpu);
		if (!policy) {
			ret = -ENODEV;
			goto fallback;
		}
		ret = freq_qos_add_request(&policy->constraints, &saved->cap,
					   FREQ_QOS_MAX, V500_STANDBY_CPU_KHZ);
		if (ret < 0) {
			cpufreq_cpu_put(policy);
			goto fallback;
		}
		saved->policy = policy;
		cpufreq_update_policy(cpu);
	}
	return 0;

fallback:
	dev_info(dev, "V500 standby EBI1: CPU cap unavailable (%d)\n", ret);
	v500_standby_uncap(standby);
	standby->platform = false;
	return platform ? ret : 0;
}

static int v500_standby_ebi_vote(struct device *dev, unsigned long rate)
{
	struct v500_standby_ebi *standby = dev_get_drvdata(dev);
	unsigned long status;
	int ret;

	ret = clk_set_min_rate(standby->ebi, rate);
	if (!ret)
		ret = clk_set_rate(standby->ebi, rate);
	if (ret)
		return ret;
	if (clk_get_rate(standby->ebi) != rate)
		return -EBUSY;

	/* CCF success alone does not establish that RPM accepted the write. */
	ret = clk_rpm_v500_ebi1_confirm(rate);
	if (ret)
		return ret;
	ret = qcom_rpm_v500_ebi1_rate(&status);
	if (ret) {
		dev_info(dev, "V500 standby EBI1: ACK vote %lu Hz, RPM status unavailable (%d)\n",
			 rate, ret);
		return standby->platform ? ret : 0;
	}
	dev_info(dev, "V500 standby EBI1: ACK vote %lu Hz, RPM status %lu Hz\n",
		 rate, status);
	if (standby->platform && rate == V500_STANDBY_EBI_HZ)
		return status == V500_STANDBY_EBI_STATUS_HZ ? 0 : -EIO;
	return status < rate ? -EIO : 0;
}

/* There is one L2 clock controller on the V500. */
static bool v500_standby_l2_ready = true;

bool v500_krait_standby_l2_is_ready(void)
{
	return READ_ONCE(v500_standby_l2_ready);
}
EXPORT_SYMBOL_GPL(v500_krait_standby_l2_is_ready);

/* Read a CPU's own mux while it is executing the callback. When the CCF
 * already describes PLL8 but the physical selector reset to QSB, replay the
 * secondary mux's APQ8064 gated transition. No HFPLL is reprogrammed.
 */
struct v500_mux_sync {
	struct clk_hw *secondary;
	u32 offset, mask, expected, before, after;
	bool recovery, written;
	int ret;
};

static void v500_sync_running_mux(void *arg)
{
	struct v500_mux_sync *sync = arg;
	struct krait_mux_clk *mux = to_krait_mux_clk(sync->secondary);

	sync->before = krait_get_l2_indirect_reg(sync->offset);
	sync->after = sync->before;
	if ((sync->before & sync->mask) == sync->expected)
		return;
	/* Only the observed QSB/QSB reset selection may be repaired. */
	if (((sync->before & sync->mask) &&
	     (!sync->recovery || (sync->before & sync->mask & ~sync->expected))) ||
	    mux->offset != sync->offset ||
	    mux->shift != 2 || mux->mask != 3 || mux->parent_map[0] != 2 ||
	    !mux->disable_sec_src_gating) {
		sync->ret = -EIO;
		return;
	}
	sync->written = true;
	sync->ret = krait_mux_clk_ops.set_parent(sync->secondary, 0);
	sync->after = krait_get_l2_indirect_reg(sync->offset);
	if ((sync->after & sync->mask) != sync->expected)
		sync->ret = -EIO;
}

static int v500_confirm_pll8(struct device *dev, struct clk *clock, int id, bool recovery,
			    bool *written)
{
	struct clk_hw *pri = __clk_get_hw(clock);
	struct clk_hw *sec = clk_hw_get_parent_by_index(pri, 2);
	static const char * const aux_names[] = {
		"acpu0_aux", "acpu1_aux", "acpu2_aux", "acpu3_aux", "acpu_l2_aux",
	};
	struct clk_hw *aux, *pll8;
	u32 raw;
	struct v500_mux_sync sync = {
		.offset = id < 0 ? V500_STANDBY_L2_MUX : V500_STANDBY_CPU_MUX(id),
		.mask = id < 0 ? V500_STANDBY_L2_SRC : V500_STANDBY_CPU_SRC,
		.expected = id < 0 ? V500_STANDBY_L2_PLL8 : V500_STANDBY_CPU_PLL8,
		.recovery = recovery,
	};
	int ret;

	if (!sec)
		return -ENODEV;
	aux = clk_hw_get_parent_by_index(sec, 0);
	pll8 = aux ? clk_hw_get_parent_by_index(aux, 0) : NULL;
	/* AUX is the KPSS ACC/GCC hardware mux. Index 0 decodes PLL8 vote (3).
	 * A CCF frequency by itself does not establish a physical clock path.
	 */
	if (!pll8 || strcmp(clk_hw_get_name(aux), aux_names[id < 0 ? 4 : id]) ||
	    (strcmp(clk_hw_get_name(pll8), "pll8_vote") && !v500_gcc_kpss_pll8_valid(pll8)) ||
	    clk_hw_get_parent(pri) != sec || clk_hw_get_parent(sec) != aux ||
	    clk_hw_get_parent(aux) != pll8 || clk_mux_ops.get_parent(aux) != 0 ||
	    clk_hw_get_rate(pll8) != V500_STANDBY_L2_HZ) {
		raw = krait_get_l2_indirect_reg(sync.offset);
		dev_info(dev, "V500 PLL8 path id=%d raw=%#x pri=%s sec=%s aux=%s pll=%s selected=%s/%s\n",
			 id, raw, clk_hw_get_name(pri), clk_hw_get_name(sec),
			 aux ? clk_hw_get_name(aux) : "none",
			 pll8 ? clk_hw_get_name(pll8) : "none",
			 clk_hw_get_parent(pri) ? clk_hw_get_name(clk_hw_get_parent(pri)) : "none",
			 clk_hw_get_parent(sec) ? clk_hw_get_name(clk_hw_get_parent(sec)) : "none");
		return -EIO;
	}
	/* Keep the verified PLL8 parent enabled through the on-CPU transition. */
	ret = clk_prepare_enable(clock);
	if (ret)
		return ret;
	sync.secondary = sec;
	if (!clk_hw_is_enabled(pll8))
		ret = -EIO;
	else
		ret = smp_call_function_single(id < 0 ? 0 : id, v500_sync_running_mux, &sync, 1);
	clk_disable_unprepare(clock);
	if (written)
		*written = sync.written;
	dev_info(dev, "V500 PLL8 id=%d mux=%#x/%#x status=%d\n", id,
		 sync.before, sync.after, ret ?: sync.ret);
	return ret ?: sync.ret;
}

static int v500_standby_l2_vote(struct device *dev, bool low)
{
	struct v500_standby_ebi *standby = dev_get_drvdata(dev);
	struct clk *l2 = standby->clks[4];
	unsigned long rate = low ? V500_STANDBY_L2_HZ : standby->awake_l2;
	u32 mask = low ? V500_STANDBY_L2_SRC : V500_STANDBY_L2_PRIMARY;
	u32 expected = low ? V500_STANDBY_L2_PLL8 : V500_STANDBY_L2_HFPLL;
	u32 mux;
	int ret;

	ret = clk_set_rate(l2, rate);
	if (ret)
		return ret;
	if (low && standby->platform &&
	    of_property_read_bool(of_root, "lge,v500-platform-stock-hsfs")) {
		ret = v500_confirm_pll8(dev, l2, -1, false, NULL);
		if (ret)
			return ret;
	}
	mux = krait_get_l2_indirect_reg(V500_STANDBY_L2_MUX);
	if (clk_get_rate(l2) != rate || (mux & mask) != expected)
		return -EIO;
	dev_info(dev, "V500 standby L2: %lu Hz, mux %#x\n", rate, mux);

	return 0;
}

/* After a write with inconclusive readback the cap stays installed. Before
 * replaying an incomplete QSB/PLL8 selection, prove the actual SAW feedback
 * meets the CPU's speed-bin OPP at 384 MHz. The V500 regulator's get_voltage_sel
 * reads SAW2_STS1 directly. Never program a new voltage during this check.
 */
static int v500_recover_cpu_mux(struct device *dev, struct v500_standby_ebi *standby,
				unsigned int cpu)
{
	struct device *cpu_dev = get_cpu_device(cpu);
	struct regulator *supply;
	struct dev_pm_opp *opp;
	unsigned long required;
	int actual, ret;

	if (!cpu_dev || !cpu_online(cpu) || !standby->cpu[cpu].policy ||
	    clk_get_rate(standby->clks[cpu]) != V500_STANDBY_L2_HZ)
		return -EBUSY;
	opp = dev_pm_opp_find_freq_exact(cpu_dev, V500_STANDBY_L2_HZ, true);
	if (IS_ERR(opp))
		return PTR_ERR(opp);
	required = dev_pm_opp_get_voltage(opp);
	dev_pm_opp_put(opp);
	supply = regulator_get_optional(cpu_dev, "cpu");
	if (IS_ERR(supply))
		return PTR_ERR(supply);
	actual = regulator_get_voltage(supply);
	regulator_put(supply);
	if (actual < 0)
		return actual;
	if (!required || actual < required)
		return -ERANGE;
	ret = v500_confirm_pll8(dev, standby->clks[cpu], cpu, true, NULL);
	dev_info(dev, "V500 CPU%u mux recovery feedback=%d required=%lu result=%d\n",
		 cpu, actual, required, ret);
	return ret;
}

static int v500_standby_restore(struct device *dev)
{
	struct v500_standby_ebi *standby = dev_get_drvdata(dev);
	unsigned int cpu;
	int ret;

	if (!standby || !standby->reduced)
		return 0;
	if (standby->platform)
		WRITE_ONCE(v500_platform_low_clocks, false);
	ret = v500_standby_ebi_vote(dev, V500_AWAKE_EBI_HZ);
	if (!ret && !v500_krait_standby_l2_is_ready()) {
		ret = v500_standby_l2_vote(dev, false);
		if (!ret)
			WRITE_ONCE(v500_standby_l2_ready, true);
	}
	for_each_set_bit(cpu, &standby->unverified_cpus, ARRAY_SIZE(standby->cpu)) {
		if (ret)
			break;
		ret = v500_recover_cpu_mux(dev, standby, cpu);
		if (!ret)
			__clear_bit(cpu, &standby->unverified_cpus);
	}
	if (ret)
		dev_err(dev, "V500 standby EBI1: restore failed (%d), CPU cap retained\n", ret);
	else
		standby->reduced = false;
	return ret;
}

static int v500_standby_suspend_late(struct device *dev)
{
	struct v500_standby_ebi *standby = dev_get_drvdata(dev);
	unsigned int cpu;
	int ret;

	if (!standby || !standby->hotplug_disabled)
		return 0;

	/*
	 * The legacy CPU table uses the 133 MHz bus row at 384 MHz.
	 * CPUFreq governors and display scanout have been suspended.
	 * Any surviving 533 MHz consumer constraint prevents this change.
	 */
	for_each_online_cpu(cpu) {
		unsigned long rate = clk_get_rate(standby->clks[cpu]);

		if (rate != V500_STANDBY_CPU_KHZ * 1000UL) {
			dev_info(dev, "V500 standby EBI1: CPU%u clock %lu Hz, keeping awake vote\n",
				 cpu, rate);
			return standby->platform ? -EBUSY : 0;
		}
		if (standby->platform && of_property_read_bool(of_root, "lge,v500-platform-stock-hsfs")) {
			bool written = false;

			ret = v500_confirm_pll8(dev, standby->clks[cpu], cpu, false, &written);
			if (ret) {
				if (written) {
					__set_bit(cpu, &standby->unverified_cpus);
					standby->reduced = true;
					WRITE_ONCE(v500_standby_l2_ready, false);
				}
				return ret;
			}
		} else if (standby->platform) {
			u32 mux = krait_get_l2_indirect_reg(V500_STANDBY_CPU_MUX(cpu));

			if ((mux & V500_STANDBY_CPU_SRC) != V500_STANDBY_CPU_PLL8) {
				dev_info(dev, "V500 platform standby: CPU%u mux %#x is not PLL8\n",
					 cpu, mux);
				return -EIO;
			}
		}
	}
	standby->reduced = true;
	ret = v500_standby_ebi_vote(dev, V500_STANDBY_EBI_HZ);
	if (!ret) {
		/*
		 * The EBI1 transition already checked the MDP4 constraint and
		 * accepted the idle vote. Keep resume blocked on L2 readback.
		 */
		WRITE_ONCE(v500_standby_l2_ready, false);
		ret = v500_standby_l2_vote(dev, true);
	}
	if (!ret) {
		if (standby->platform)
			WRITE_ONCE(v500_platform_low_clocks, true);
		return 0;
	}
	dev_info(dev, "V500 standby EBI1: low vote skipped (%d)\n", ret);
	if (standby->platform) {
		int restore = v500_standby_restore(dev);

		return restore ? restore : ret;
	}
	return v500_standby_restore(dev);
}

static int v500_standby_finish(struct device *dev)
{
	struct v500_standby_ebi *standby = dev_get_drvdata(dev);
	int ret = v500_standby_restore(dev);

	if (!ret) {
		v500_standby_uncap(standby);
		standby->platform = false;
		standby->recovery_hold = false;
	}
	return ret;
}

static void v500_standby_complete(struct device *dev)
{
	struct v500_standby_ebi *standby = dev_get_drvdata(dev);
	int tries, ret;

	if (!standby)
		return;
	/* Also unwind an abort which never reached resume_early. */
	if (!standby->platform || !of_property_read_bool(of_root, "lge,v500-platform-stock-hsfs")) {
		v500_standby_finish(dev);
		return;
	}
	for (tries = 0; tries < 3; tries++) {
		if (tries)
			msleep(20 * tries);
		ret = v500_standby_finish(dev);
		if (!ret)
			return;
	}
	/* A newly onlined CPU might not hold the cap. Releasing hotplug or
	 * QoS with an unknown mux/rail/fabric state is unsafe. A later
	 * prepare retries recovery; the timed test boot can return normally.
	 */
	standby->recovery_hold = true;
	dev_crit(dev, "V500 clock recovery blocked: caps/hotplug held, CPUs=%#lx error=%d\n",
		 standby->unverified_cpus, ret);
}

#include "v500-active.h"

static const struct dev_pm_ops v500_standby_ebi_pm_ops = {
	.prepare = v500_dvfs_prepare,
	.suspend_late = v500_standby_suspend_late,
	.resume_early = v500_standby_restore,
	.complete = v500_dvfs_complete,
};

#define V500_STANDBY_EBI_PM_OPS (&v500_standby_ebi_pm_ops)

static int v500_standby_ebi_register(struct device *dev, struct clk **clks,
				     struct clk *ebi, unsigned long l2_rate,
				     struct regulator *mem, struct regulator *dig)
{
	struct v500_standby_ebi *standby;

	standby = devm_kzalloc(dev, sizeof(*standby), GFP_KERNEL);
	if (!standby)
		return -ENOMEM;
	standby->clks = clks;
	standby->ebi = ebi;
	standby->awake_l2 = l2_rate;
	standby->level = V500_HIGH;
	standby->dev = dev;
	standby->mem = mem;
	standby->dig = dig;
	dev_set_drvdata(dev, standby);
	mutex_lock(&v500_rates_lock);
	v500_active = standby;
	mutex_unlock(&v500_rates_lock);
	return devm_add_action_or_reset(dev, v500_detach, standby);
}
#else
#define V500_STANDBY_EBI_PM_OPS NULL

static int v500_standby_ebi_register(struct device *dev, struct clk **clks,
				     struct clk *ebi, unsigned long l2_rate,
				     struct regulator *mem, struct regulator *dig)
{
	return 0;
}
#endif

static int krait_cc_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	const struct of_device_id *id;
	unsigned long cur_rate, aux_rate;
	int cpu;
	struct clk *clk;
	struct clk **clks;
	struct clk *l2_pri_mux_clk, *ebi;

	bool v500 = of_device_is_compatible(dev->of_node, "lg,v500-krait-cc");
	unsigned long l2_rate;
	struct regulator *mem, *dig;
	int ret;

	if (v500) {
		ret = v500_l2_rate(dev, &l2_rate);
		if (ret)
			return dev_err_probe(dev, ret, "Krait speed bin\n");
		ret = v500_prepare_krait(dev, &ebi, &mem, &dig);
		if (ret)
			return dev_err_probe(dev, ret, "Krait supplies and clock parents\n");
	}
	id = of_match_device(krait_cc_match_table, dev);
	if (!id)
		return -ENODEV;

	/* Rate is 1 because 0 causes problems for __clk_mux_determine_rate */
	clk = clk_register_fixed_rate(dev, "qsb", NULL, 0, 1);
	if (IS_ERR(clk))
		return PTR_ERR(clk);

	if (!id->data) {
		clk = clk_register_fixed_factor(dev, "acpu_aux",
						"gpll0_vote", 0, 1, 2);
		if (IS_ERR(clk))
			return PTR_ERR(clk);
	}

	/* Krait configurations have at most 4 CPUs and one L2 */
	clks = devm_kcalloc(dev, 5, sizeof(*clks), GFP_KERNEL);
	if (!clks)
		return -ENOMEM;

	for_each_possible_cpu(cpu) {
		clk = krait_add_clks(dev, cpu, id->data);
		if (IS_ERR(clk))
			return PTR_ERR(clk);
		clks[cpu] = clk;
	}

	l2_pri_mux_clk = krait_add_clks(dev, -1, id->data);
	if (IS_ERR(l2_pri_mux_clk))
		return PTR_ERR(l2_pri_mux_clk);
	clks[4] = l2_pri_mux_clk;

	/*
	 * We don't want the CPU or L2 clocks to be turned off at late init
	 * if CPUFREQ or HOTPLUG configs are disabled. So, bump up the
	 * refcount of these clocks. Any cpufreq/hotplug manager can assume
	 * that the clocks have already been prepared and enabled by the time
	 * they take over.
	 */
	for_each_online_cpu(cpu) {
		clk_prepare_enable(l2_pri_mux_clk);
		WARN(clk_prepare_enable(clks[cpu]),
		     "Unable to turn on CPU%d clock", cpu);
	}

	/*
	 * Force reinit of HFPLLs and muxes to overwrite any potential
	 * incorrect configuration of HFPLLs and muxes by the bootloader.
	 * While at it, also make sure the cores are running at known rates
	 * and print the current rate.
	 *
	 * The clocks are set to aux clock rate first to make sure the
	 * secondary mux is not sourcing off of QSB. The rate is then set to
	 * two different rates to force a HFPLL reinit under all
	 * circumstances.
	 */
	cur_rate = clk_get_rate(l2_pri_mux_clk);
	aux_rate = 384000000;
	if (cur_rate == 1) {
		pr_info("L2 @ QSB rate. Forcing new rate.\n");
		cur_rate = aux_rate;
	}
	clk_set_rate(l2_pri_mux_clk, aux_rate);
	clk_set_rate(l2_pri_mux_clk, 2);
	clk_set_rate(l2_pri_mux_clk, cur_rate);
	pr_info("L2 @ %lu KHz\n", clk_get_rate(l2_pri_mux_clk) / 1000);
	for_each_possible_cpu(cpu) {
		clk = clks[cpu];
		cur_rate = clk_get_rate(clk);
		if (cur_rate == 1) {
			pr_info("CPU%d @ QSB rate. Forcing new rate.\n", cpu);
			cur_rate = aux_rate;
		}

		clk_set_rate(clk, aux_rate);
		clk_set_rate(clk, 2);
		clk_set_rate(clk, cur_rate);
		pr_info("CPU%d @ %lu KHz\n", cpu, clk_get_rate(clk) / 1000);
	}

	if (v500) {
		ret = clk_set_rate(l2_pri_mux_clk, l2_rate);
		if (ret || clk_get_rate(l2_pri_mux_clk) != l2_rate)
			return dev_err_probe(dev, ret ?: -EIO, "L2 clock rate\n");
		ret = v500_standby_ebi_register(dev, clks, ebi, l2_rate, mem, dig);
		if (ret)
			dev_warn(dev, "V500 standby EBI1 setup failed: %d\n", ret);
	}
	return of_clk_add_provider(dev->of_node, krait_of_get, clks);
}

static struct platform_driver krait_cc_driver = {
	.probe = krait_cc_probe,
	.driver = {
		.name = "krait-cc",
		.pm = V500_STANDBY_EBI_PM_OPS,
		.of_match_table = krait_cc_match_table,
	},
};
module_platform_driver(krait_cc_driver);

MODULE_DESCRIPTION("Krait CPU Clock Driver");
MODULE_LICENSE("GPL v2");
MODULE_ALIAS("platform:krait-cc");
