/* SPDX-License-Identifier: GPL-2.0-only */
#include <linux/nvmem-consumer.h>
#include <linux/regulator/consumer.h>
#include <linux/regulator/v500-rpm-sleep.h>

/* Use the highest LG L2 row for this speed bin (PTE format A). */
static int v500_l2_rate(struct device *dev, unsigned long *rate)
{
	u32 pte, speed;
	int ret = nvmem_cell_read_u32(dev, "speedbin", &pte);

	if (ret)
		return ret;
	speed = pte & 0xf;
	if (speed == 0xf)
		speed = (pte >> 4) & 0xf;
	switch (speed) {
	case 1:
		*rate = 1188000000;
		return 0;
	case 0:
	case 2:
	case 14:
	case 15: /* Both speed fuses unset: LG defaults to speed 0. */
		*rate = 1134000000;
		return 0;
	default:
		return -ENODEV;
	}
}

/* LG's peak shared voltage and interconnect votes. The active controller
 * takes over only after PMIC verification. cpufreq-dt handles the core rails.
 */
static int v500_prepare_krait(struct device *dev, struct clk **ebi,
			      struct regulator **mem_out, struct regulator **dig_out)
{
	static const char * const parents[] = {
		"aux0", "aux1", "aux2", "aux3", "aux-l2",
		"pll0", "pll1", "pll2", "pll3", "pll-l2",
	};
	struct regulator *mem, *dig, *pll;
	struct clk *clk;
	int i, ret;

	for (i = 0; i < ARRAY_SIZE(parents); i++) {
		clk = devm_clk_get(dev, parents[i]);
		if (IS_ERR(clk))
			return PTR_ERR(clk);
	}
	mem = devm_regulator_get_optional(dev, "mem");
	if (IS_ERR(mem))
		return PTR_ERR(mem);
	dig = devm_regulator_get_optional(dev, "dig");
	if (IS_ERR(dig))
		return PTR_ERR(dig);
	pll = devm_regulator_get_optional(dev, "pll");
	if (IS_ERR(pll))
		return PTR_ERR(pll);
	clk = devm_clk_get(dev, "ebi");
	if (IS_ERR(clk))
		return PTR_ERR(clk);
	ret = regulator_set_voltage(mem, 1150000, 1150000);
	if (ret)
		return ret;
	ret = regulator_set_voltage(dig, 1150000, 1150000);
	if (ret)
		return ret;
	ret = regulator_enable(mem);
	if (ret)
		return ret;
	ret = regulator_enable(dig);
	if (ret)
		goto disable_mem;
	ret = regulator_enable(pll);
	if (ret)
		goto disable_dig;
	ret = clk_set_min_rate(clk, 533000000);
	if (!ret)
		ret = clk_prepare_enable(clk);
	if (!ret) {
		int owner_ret = qcom_rpm_v500_register_krait_sleep_owner(dev, mem, dig);

		if (!owner_ret)
			dev_info(dev, "V500 RPM sleep shadow owner=krait registered=1 policy=active-only\n");
		else if (owner_ret != -EOPNOTSUPP)
			dev_info(dev, "V500 RPM sleep shadow owner=krait registered=0 error=%d\n",
				 owner_ret);
		*mem_out = mem;
		*dig_out = dig;
		*ebi = clk;
		return 0;
	}
	regulator_disable(pll);
disable_dig:
	regulator_disable(dig);
disable_mem:
	regulator_disable(mem);
	return ret;
}
