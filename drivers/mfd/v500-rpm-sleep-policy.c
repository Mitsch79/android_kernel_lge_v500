// SPDX-License-Identifier: GPL-2.0-only
#include "v500-rpm-sleep-policy.h"

#ifdef __KERNEL__
#include <linux/errno.h>
#include <linux/kernel.h>
#else
#include <errno.h>
#define ARRAY_SIZE(array) (sizeof(array) / sizeof((array)[0]))
#endif

#define V500_RAIL_UV_MASK 0x7fffffU

enum rail_level {
	RAIL_RET_LOW,
	RAIL_RET_HIGH,
	RAIL_ACTIVE,
	RAIL_MAX,
};

static const u32 dig_uv[] = { 500000, 750000, 950000, 1150000 };
static const u32 mem_uv[] = { 750000, 750000, 1050000, 1150000 };

struct awifi_sleep_row {
	u32 pxo;
	enum v500_sleep_l2 l2;
	enum rail_level upper;
	enum rail_level floor;
	u32 latency_us;
	u32 steady_power;
	u32 energy_overhead;
	u32 time_overhead_us;
};

/* LineageOS 14.1 AWIFI msm_rpmrs_levels, in original selection order. */
static const struct awifi_sleep_row awifi_rows[] = {
	{ 1, V500_SLEEP_L2_GDHS, RAIL_MAX, RAIL_ACTIVE,
	  2000, 138, 1208400, 3200 },
	{ 1, V500_SLEEP_L2_HSFS_OPEN, RAIL_ACTIVE, RAIL_RET_HIGH,
	  6000, 119, 1850300, 9000 },
	{ 0, V500_SLEEP_L2_GDHS, RAIL_MAX, RAIL_ACTIVE,
	  9200, 68, 2839200, 16400 },
	{ 0, V500_SLEEP_L2_HSFS_OPEN, RAIL_MAX, RAIL_ACTIVE,
	  10300, 63, 3128000, 18200 },
	{ 0, V500_SLEEP_L2_HSFS_OPEN, RAIL_ACTIVE, RAIL_RET_HIGH,
	  18000, 10, 4602600, 27000 },
	{ 0, V500_SLEEP_L2_HSFS_OPEN, RAIL_RET_HIGH, RAIL_RET_LOW,
	  20000, 2, 5752000, 32000 },
};

static u32 max_u32(u32 left, u32 right)
{
	return left > right ? left : right;
}

static int collect_votes(const struct v500_sleep_inputs *inputs, u32 *minimum)
{
	static const u32 mandatory[] = {
		[V500_SLEEP_PXO] = V500_SLEEP_OWNER_PXO,
		[V500_SLEEP_DIG] = V500_SLEEP_OWNER_KRAIT | V500_SLEEP_OWNER_USB,
		[V500_SLEEP_MEM] = V500_SLEEP_OWNER_KRAIT,
		[V500_SLEEP_CXO] = V500_SLEEP_OWNER_CXO,
	};
	static const u32 maximum[] = {
		[V500_SLEEP_PXO] = 1,
		[V500_SLEEP_DIG] = 1150000,
		[V500_SLEEP_MEM] = 1150000,
		[V500_SLEEP_CXO] = 1,
	};
	u32 seen[V500_SLEEP_RESOURCE_COUNT] = { 0 };
	size_t index;

	if (!inputs->ownership_complete || !inputs->dig.valid || !inputs->mem.valid)
		return -ENODATA;
	if (!inputs->votes)
		return -ENODATA;

	for (index = 0; index < inputs->vote_count; index++) {
		const struct v500_sleep_vote *vote = &inputs->votes[index];
		u32 resource = vote->resource;
		u32 owner = vote->owner;

		if (resource >= V500_SLEEP_RESOURCE_COUNT || !owner ||
		    (owner & (owner - 1)) || !(inputs->owners[resource] & owner) ||
		    (seen[resource] & owner) || vote->minimum > maximum[resource])
			return -EINVAL;

		seen[resource] |= owner;
		minimum[resource] = max_u32(minimum[resource], vote->minimum);
	}

	for (index = 0; index < V500_SLEEP_RESOURCE_COUNT; index++) {
		if (seen[index] != inputs->owners[index] ||
		    (seen[index] & mandatory[index]) != mandatory[index])
			return -ENODATA;
	}

	return 0;
}

static u32 rail_demand(const u32 *uv, u32 minimum, u32 low_power)
{
	static const enum rail_level policy_floor[] = {
		RAIL_ACTIVE, RAIL_RET_HIGH, RAIL_RET_LOW,
	};

	return max_u32(minimum, uv[policy_floor[low_power < 2 ? low_power : 2]]);
}

static bool row_uses_mpm(const struct awifi_sleep_row *row)
{
	return !row->pxo || row->floor <= RAIL_RET_HIGH;
}

static bool row_available(const struct awifi_sleep_row *row,
			  const struct v500_sleep_inputs *inputs, u32 pxo,
			  u32 dig, u32 mem)
{
	if (pxo > row->pxo || inputs->l2_request > row->l2 ||
	    !(inputs->qualified_l2_modes & (1U << row->l2)) ||
	    dig > dig_uv[row->upper] || mem > mem_uv[row->upper] ||
	    inputs->latency_us < row->latency_us ||
	    inputs->duration_us <= row->time_overhead_us)
		return false;

	if (row_uses_mpm(row) && !inputs->mpm_ready)
		return false;
	if (dig_uv[row->upper] <= dig_uv[RAIL_RET_HIGH])
		return inputs->mpm_all_irqs;
	return row->pxo || inputs->mpm_gpio_irqs;
}

static u32 row_power(const struct awifi_sleep_row *row, u32 duration_us)
{
	u32 time_energy = row->time_overhead_us * row->steady_power;

	if ((duration_us >> 10) > row->time_overhead_us)
		return row->steady_power;
	return row->steady_power - time_energy / duration_us +
	       row->energy_overhead / duration_us;
}

static void encode_rail(u32 *words, const struct v500_sleep_rail_words *source,
			u32 floor)
{
	u32 buffered = source->words[0];

	words[0] = (buffered & ~V500_RAIL_UV_MASK) |
		   max_u32(buffered & V500_RAIL_UV_MASK, floor);
	words[1] = source->words[1];
}

int v500_awifi_sleep_select(const struct v500_sleep_inputs *inputs,
			   struct v500_sleep_result *result)
{
	u32 minimum[V500_SLEEP_RESOURCE_COUNT] = { 0 };
	struct v500_sleep_result selected = { 0 };
	const struct awifi_sleep_row *best = NULL;
	u32 best_power = 0;
	u32 index, pxo, dig, mem;
	int ret;

	if (!inputs || !result || (u32)inputs->l2_request > V500_SLEEP_L2_ACTIVE)
		return -EINVAL;
	if (!inputs->rpm_idle)
		return -EBUSY;

	ret = collect_votes(inputs, minimum);
	if (ret)
		return ret;
	/* Legacy RPMRS only raises the existing buffered voltage. */
	if ((inputs->dig.words[0] & V500_RAIL_UV_MASK) != minimum[V500_SLEEP_DIG] ||
	    (inputs->mem.words[0] & V500_RAIL_UV_MASK) != minimum[V500_SLEEP_MEM])
		return -ENODATA;

	pxo = !inputs->pxo_low_power || minimum[V500_SLEEP_PXO];
	dig = rail_demand(dig_uv, minimum[V500_SLEEP_DIG], inputs->dig_low_power);
	mem = rail_demand(mem_uv, minimum[V500_SLEEP_MEM], inputs->mem_low_power);

	for (index = 0; index < ARRAY_SIZE(awifi_rows); index++) {
		const struct awifi_sleep_row *row = &awifi_rows[index];
		u32 power;

		if (!row_available(row, inputs, pxo, dig, mem))
			continue;
		power = row_power(row, inputs->duration_us);
		if (!best || power <= best_power) {
			best = row;
			best_power = power;
			selected.row = index;
		}
	}
	if (!best)
		return -EOPNOTSUPP;

	selected.words[V500_SLEEP_PXO][0] = best->pxo;
	selected.words[V500_SLEEP_CXO][0] = minimum[V500_SLEEP_CXO];
	encode_rail(selected.words[V500_SLEEP_DIG], &inputs->dig,
		    dig_uv[best->floor]);
	encode_rail(selected.words[V500_SLEEP_MEM], &inputs->mem,
		    mem_uv[best->floor]);
	selected.l2_mode = best->l2;
	selected.arm_mpm = row_uses_mpm(best);
	selected.latency_us = best->latency_us;
	*result = selected;
	return 0;
}
