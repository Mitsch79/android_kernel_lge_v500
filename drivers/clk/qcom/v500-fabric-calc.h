/* SPDX-License-Identifier: GPL-2.0-only */
/* LG V500 f7fd12fc, msm_bus_{arb,fabric,rpm,board_8064}.c.
 * Specialise the board graph to the paths to EBI1 used by AWIFI.
 * Rebuild from absolute client states instead of signed deltas, so
 * unvoting and repeated updates cannot accumulate rounding errors.
 */
enum v500_link { FAB_APPS, FAB_SYS, FAB_MM, FAB_EBI, FAB_LINKS };
struct v500_bw_path {
	u32 ab, ib;
};

struct v500_bus_demand {
	struct v500_bw_path v[V500_MASTERS];
	u32 ccf[2][FAB_LINKS];
	bool interleaved;
};

struct v500_bus_plan {
	u32 rate[2][FAB_LINKS];	/* kHz, indexed by RPM context */
	u32 arb[3][30];		/* one dual-context image, no active-only AB */
};

static const u32 fabric_peak[] = {533000, 177667, 222000, 533000};
static const u8 fabric_words[] = {12, 30, 21};
static const u8 fabric_masters[] = {6, 15, 13};
static const u8 fabric_slaves[] = {5, 15, 3};

/* LG multi-tier bandwidth encoding. The zero case avoids __fls(0). */
static u32 v500_bw_code(u64 bw)
{
	u32 mb = (bw + 1048575) >> 20;
	u32 s;

	if (!mb)
		return 0;
	if (mb >= 480)
		return 128 + (mb <= 512 ? 0 : min(127U, (mb - 512 + 47) / 48));
	s = max(4, fls(mb)) - 4;
	mb += (1U << s) - 1;
	s = max(4, fls(mb)) - 4;
	return (s << 4) | (mb >> s);
}

static void v500_halfword(u32 *dst, unsigned int i, u32 value)
{
	dst[i / 2] |= value << ((i & 1) * 16);
}

/* Both master tiers fit in one halfword. AWIFI assigns these paths to
 * tier 2. Interleaved gateways map one-to-one to the two EBI ports.
 */
static void v500_tier(struct v500_bus_plan *p, int link, int bank, int master, u64 bw)
{
	unsigned int i = fabric_slaves[link] + bank * fabric_masters[link] + master;

	v500_halfword(p->arb[link], i, v500_bw_code(bw) << 8);
}

static u32 v500_khz(u64 ab, u32 ib, u32 width)
{
	/* Two slave ports for each of the three routes on APQ8064. */
	u64 hz = max(div_u64(ab, width * 2), div_u64(ib, width));

	return div_u64(hz + 999, 1000);
}

static void v500_bus_plan(const struct v500_bus_demand *d, struct v500_bus_plan *p)
{
	static const u8 port[V500_MASTERS] = {
		[V500_MDP0] = 0, [V500_MDP1] = 1, [V500_GPU] = 2,
		[V500_VFE] = 7, [V500_VENC] = 12, [V500_VDEC] = 10
	};
	u64 ab[3] = {0};
	u32 ib[3] = {0};
	int n = d->interleaved ? 2 : 1;
	int k, i, l;

	memset(p, 0, sizeof(*p));
	for (i = 0; i < V500_MASTERS; i++) {
		const struct v500_bw_path *v = &d->v[i];

		l = i == V500_CODEC_CPU ? FAB_APPS : i >= V500_USB ? FAB_SYS : FAB_MM;
		ab[l] += v->ab;
		ib[l] = max(ib[l], v->ib);
		if (l == FAB_MM && v->ab)
			for (k = 0; k < n; k++)
				v500_tier(p, l, k + 1, port[i], v->ab / n);
	}
	for (k = 0; k < n; k++) {
		v500_tier(p, FAB_SYS, k, 1, div_u64(ab[FAB_SYS], n));
		v500_tier(p, FAB_APPS, k, 4 + k, div_u64(ab[FAB_SYS], n));
		v500_tier(p, FAB_APPS, k, 2 + k, div_u64(ab[FAB_MM], n));
		v500_tier(p, FAB_APPS, k, 0, div_u64(ab[FAB_APPS], n));
	}
	ab[FAB_APPS] += ab[FAB_SYS] + ab[FAB_MM];
	ib[FAB_APPS] = max(ib[FAB_APPS], max(ib[FAB_SYS], ib[FAB_MM]));
	for (l = 0; l < 3; l++)
		for (k = 0; k < n; k++)
			v500_halfword(p->arb[l], k + (l == FAB_MM),
				      ((ab[l] >> 1) + 1048575) >> 20);

	for (k = 0; k < 2; k++) {
		u32 *r = p->rate[k];

		for (l = 0; l < FAB_EBI; l++) {
			u32 demand = v500_khz(ab[l], ib[l], l == FAB_MM ? 16 : 8);

			r[l] = max(demand, d->ccf[k][l]);
		}
		/* The eight-byte EBI path carries the Krait and display
		 * floor supplied by CCF as well as the other bus clients.
		 */
		r[FAB_EBI] = max(d->ccf[k][FAB_EBI], v500_khz(ab[0], ib[0], 8));
		r[FAB_APPS] = max(r[FAB_APPS], r[FAB_EBI]);
		/* LG sfab_tmr_a_clk keeps Krait AHB at >= 27 MHz. */
		if (!k)
			r[FAB_SYS] = max(r[FAB_SYS], 54000U);
		for (l = 0; l < FAB_LINKS; l++)
			r[l] = min(r[l], fabric_peak[l]);
	}
}
