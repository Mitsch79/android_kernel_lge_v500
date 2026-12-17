/* SPDX-License-Identifier: GPL-2.0-only */
#include <linux/of.h>
#include <linux/soc/qcom/v500-fabric.h>
/* LG pm8921-core.c: S3_CTRL and L24_CTRL. Only read their control
 * registers. Never select a test bank or write a PMIC register here.
 * On AWIFI both use 750 mV + 12.5 mV * code in the active range.
 * RPM status words 35/93 can be zero even while EBI1 status is valid.
 */
static int v500_pmic_read(unsigned int *dig, unsigned int *mem)
{
	struct device_node *node;
	struct platform_device *pdev;
	struct regmap *map;
	unsigned int s3, l24;
	int ret = -EAGAIN;

	node = of_find_compatible_node(NULL, NULL, "qcom,pm8921");
	if (!node)
		return -ENODEV;
	pdev = of_find_device_by_node(node);
	of_node_put(node);
	if (!pdev)
		return -ENODEV;
	if (!device_trylock(&pdev->dev))
		goto put;
	map = dev_get_regmap(&pdev->dev, NULL);
	if (!map || !pdev->dev.driver)
		goto unlock;
	ret = regmap_read(map, 0x1e0, &s3);
	if (!ret)
		ret = regmap_read(map, 0x0dc, &l24);
	if (!ret) {
		*dig = 750000 + 12500 * (s3 & 0x3f);
		*mem = 750000 + 12500 * (l24 & 0x3f);
		if ((s3 & 0xc0) != 0x80 || (l24 & 0xc0) != 0x80 ||
		    *mem > 1150000 || *dig > 1150000 ||
		    *mem < 1050000 || *dig < 1050000)
			ret = -ERANGE;
	}
unlock:
	device_unlock(&pdev->dev);
put:
	put_device(&pdev->dev);
	return ret;
}

/* V500 normal, active-state DVFS only. One lock for all four independent
 * cpufreq-dt policies. Never take another policy's rwsem here. The PM code
 * owns EBI and L2 exclusively between prepare and complete.
 */
static DEFINE_MUTEX(v500_rates_lock);
static struct v500_standby_ebi *v500_active;

static enum v500_level v500_observed(struct v500_standby_ebi *s)
{
	enum v500_level level = V500_LOW;
	unsigned int i;

	for (i = 0; i < 4; ++i) {
		unsigned long rate = clk_get_rate(s->clks[i]);

		level = max(level, v500_vote(rate));
	}
	return level;
}

static int v500_check_rails(unsigned int min_dig, unsigned int min_mem)
{
	unsigned int dig = 0, mem = 0;
	int i, ret = -EIO;

	for (i = 0; i < 5; i++) {
		ret = v500_pmic_read(&dig, &mem);
		if (!ret && mem >= dig && dig >= min_dig && mem >= min_mem)
			return 0;
		usleep_range(100, 160);
	}
	return ret ?: -ERANGE;
}

/* Always use regulator votes, including when another consumer requests
 * more. After an uncertain failure force the provider to replay the high
 * request. A cached regulator_get_voltage() cannot prove the hardware state.
 */
static int v500_set_rail(struct v500_standby_ebi *s, bool mem, int uv, bool replay)
{
	struct regulator *rail = mem ? s->mem : s->dig;
	int ret;

	ret = regulator_set_voltage(rail, uv, 1150000);
	if (!ret && replay)
		ret = v500_reassert_peak(s->dev, rail, mem);
	if (ret)
		return ret;
	if (mem && uv == 1150000)
		return v500_check_rails(1050000, 1150000);
	if (mem)
		return v500_check_rails(1050000, 1050000);
	return v500_check_rails(uv, 1150000);
}

/* CCF can coalesce identical requests. Explicitly confirm the active
 * bandwidth vote and allow higher effective rates from other masters.
 */
static int v500_ebi_floor(struct device *dev, struct clk *ebi, unsigned long hz)
{
	unsigned long status = 0, effective;
	int ret, i;

	ret = clk_set_min_rate(ebi, hz);
	if (!ret)
		ret = clk_set_rate(ebi, hz);
	if (ret)
		return ret;
	/* MDP4 and Krait use the same active clock. The CCF floor is
	 * the highest minimum requested by any consumer. Confirm that
	 * aggregate with RPM, even if the CCF cached the last rate.
	 */
	effective = clk_get_rate(ebi);
	if (effective < hz || effective > v500_ebi_hz(V500_HIGH)) {
		dev_err(dev, "V500DV EBI rate=%lu min=%lu\n", effective, hz);
		return -ERANGE;
	}
	ret = clk_rpm_v500_ebi1_confirm(effective);
	if (ret)
		return ret;
	for (i = 0; i < 5; i++) {
		u32 dig, mem, khz;

		ret = qcom_rpm_v500_krait_snapshot(&dig, &mem, &khz);
		if (!ret) {
			status = khz;
			if (status >= effective / 1000)
				return 0;
		}
		usleep_range(100, 160);
	}
	return ret ?: -ERANGE;
}

static int v500_bus(struct v500_standby_ebi *s, unsigned long hz)
{
	return v500_ebi_floor(s->dev, s->ebi, hz);
}

/*
 * MDP4 has its own clk handle. Changing the floor and confirming the
 * aggregate must not straddle a CPU transition or a standby handoff.
 * RPM owns the CX/MX requirements of the memory clock itself.
 */
int v500_mdp4_floor(struct device *dev, struct clk *ebi, unsigned long hz)
{
	struct v500_standby_ebi *s;
	int ret = 1; /* No provider change during handoff. */

	mutex_lock(&v500_rates_lock);
	s = v500_active;
	if (hz == v500_ebi_hz(V500_HIGH) ||
	    (s && s->verified && !s->paused && !s->blocked && !s->disabled &&
	     system_state == SYSTEM_RUNNING && !v500_charger_active()))
		ret = v500_ebi_floor(dev, ebi, hz);
	mutex_unlock(&v500_rates_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(v500_mdp4_floor);

static int v500_cache(struct v500_standby_ebi *s, unsigned long hz)
{
	u32 mux;
	int ret = clk_set_rate(s->clks[4], hz);

	if (ret)
		return ret;
	mux = krait_get_l2_indirect_reg(V500_STANDBY_L2_MUX);
	if (clk_get_rate(s->clks[4]) != hz) {
		dev_err(s->dev, "V500DV L2 rate=%lu expected=%lu\n",
			clk_get_rate(s->clks[4]), hz);
		return -ERANGE;
	}
	if (hz == V500_STANDBY_L2_HZ)
		return (mux & V500_STANDBY_L2_SRC) == V500_STANDBY_L2_PLL8 ? 0 : -EIO;
	return (mux & V500_STANDBY_L2_PRIMARY) == V500_STANDBY_L2_HFPLL ? 0 : -EIO;
}

/* Raise prerequisites before cpufreq-dt may raise a core. On the way
 * down, reduce the shared clocks only after the actual core clocks have
 * fallen. Decrease DIG before MEM, and keep MEM high on a higher DIG vote.
 */
static int v500_transition(struct v500_standby_ebi *s, enum v500_level to,
			   bool replay)
{
	unsigned long ebi = v500_ebi_hz(to);
	unsigned long l2 = v500_l2_hz(to, s->awake_l2);
	unsigned int dig = 0, mem = 0;
	unsigned int uv = v500_floor_uv(to);
	bool up = to > s->level || replay;
	int ret;

	if (!replay && to == s->level)
		return 0;
	if (up && to == V500_HIGH) {
		ret = v500_set_rail(s, true, uv, replay);
		if (ret)
			return ret;
		ret = v500_set_rail(s, false, uv, replay);
		if (ret)
			return ret;
	}
	if (up) {
		ret = v500_bus(s, ebi);
		if (!ret)
			ret = v500_cache(s, l2);
	} else {
		ret = v500_cache(s, l2);
		if (!ret)
			ret = v500_bus(s, ebi);
	}
	if (ret)
		return ret;
	if (!up && s->level == V500_HIGH) {
		ret = v500_set_rail(s, false, uv, false);
		if (ret)
			return ret;
		ret = v500_pmic_read(&dig, &mem);
		if (ret)
			return ret;
		if (dig == uv) {
			ret = v500_set_rail(s, true, uv, false);
			if (ret)
				return ret;
		}
	}
	s->level = to;
	s->visits[to]++;
	return 0;
}

static int v500_peak_recovery(struct v500_standby_ebi *s, int cause)
{
	int ret;

	s->disabled = true;
	ret = v500_transition(s, V500_HIGH, true);
	s->blocked = !!ret;
	dev_err_ratelimited(s->dev, "V500DV transition %d, peak replay %d\n", cause, ret);
	return ret;
}

int v500_krait_target(struct device *cpu, unsigned long hz)
{
	struct v500_standby_ebi *s;
	enum v500_level before, need, after;
	int ret;

	mutex_lock(&v500_rates_lock);
	s = v500_active;
	if (!s || s->paused || v500_charger_active())
		goto ordinary;
	if (s->blocked) {
		ret = v500_peak_recovery(s, -EIO);
		if (ret)
			goto out;
	}
	if (s->disabled)
		goto ordinary;
	/* Start only after a stable stock peak readback on this PMIC. */
	if (!s->verified) {
		unsigned int dig, mem;

		if (system_state != SYSTEM_RUNNING ||
		    v500_pmic_read(&dig, &mem) || dig != 1150000 || mem != 1150000)
			goto ordinary;
		s->verified = true;
		dev_info(s->dev, "V500DV active on verified S3 and L24\n");
	}
	ret = v500_fabric_start();
	if (ret)
		goto out;
	before = v500_observed(s);
	need = max(before, v500_vote(hz));
	if (need > s->level) {
		ret = v500_transition(s, need, false);
		if (ret && v500_peak_recovery(s, ret))
			goto out;
	}

	ret = dev_pm_opp_set_rate(cpu, hz);
	if (ret || s->disabled)
		goto out;
	after = v500_observed(s);
	if (after < s->level) {
		int err = v500_transition(s, after, false);

		/* The requested CPU clock has already been applied. Do not
		 * report a fictitious failure and desynchronise cpufreq.
		 */
		if (err)
			v500_peak_recovery(s, err);
	}
	goto out;
ordinary:
	ret = dev_pm_opp_set_rate(cpu, hz);
out:
	mutex_unlock(&v500_rates_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(v500_krait_target);

static int v500_dvfs_prepare(struct device *dev)
{
	struct v500_standby_ebi *s = dev_get_drvdata(dev);
	int ret = 0;

	if (!s)
		return v500_standby_prepare(dev);
	/* Enter the original PM code with its original peak resources.
	 * Do not hold this lock across the CPU caps or hotplug operations.
	 */
	mutex_lock(&v500_rates_lock);
	if (!s->paused && (s->blocked || s->level != V500_HIGH)) {
		ret = v500_transition(s, V500_HIGH, s->blocked);
		if (ret)
			ret = v500_peak_recovery(s, ret);
		else
			s->blocked = false;
	}
	if (!ret)
		s->paused = true;
	mutex_unlock(&v500_rates_lock);
	if (ret)
		return ret;
	ret = v500_standby_prepare(dev);
	if (ret && !s->recovery_hold && !s->reduced) {
		mutex_lock(&v500_rates_lock);
		s->paused = false;
		mutex_unlock(&v500_rates_lock);
	}
	return ret;
}

static void v500_dvfs_complete(struct device *dev)
{
	struct v500_standby_ebi *s = dev_get_drvdata(dev);

	v500_standby_complete(dev);
	if (!s)
		return;
	mutex_lock(&v500_rates_lock);
	if (!s->recovery_hold && !s->reduced) {
		s->paused = false;
		s->verified = false;
	}
	mutex_unlock(&v500_rates_lock);
}

static void v500_detach(void *data)
{
	struct v500_standby_ebi *s = data;

	mutex_lock(&v500_rates_lock);
	if (v500_active == s) {
		if (!s->paused && (s->blocked || s->level != V500_HIGH))
			v500_peak_recovery(s, -ENODEV);
		v500_active = NULL;
	}
	mutex_unlock(&v500_rates_lock);
}
