/* SPDX-License-Identifier: GPL-2.0-only */
/* LG AWIFI normal acpuclock-8064.c tables: maximum of the four CPU votes.
 * Levels 0, 5 and 14/15. Units are Hz and microvolts. The active voltage
 * request is a floor, leaving USB, Riva and other consumers their own votes.
 */
enum v500_level { V500_LOW, V500_MID, V500_HIGH };

static enum v500_level v500_vote(unsigned long rate)
{
	if (rate == 384000000)
		return V500_LOW;
	if (rate >= 486000000 && rate <= 1026000000 &&
	    (rate - 486000000) % 108000000 == 0)
		return V500_MID;
	/* Unknown, intermediate or absent clock: retain all peak resources. */
	return V500_HIGH;
}

static unsigned long v500_l2_hz(enum v500_level level, unsigned long peak)
{
	return level == V500_LOW ? 384000000 :
	       level == V500_MID ? 648000000 : peak;
}

static unsigned long v500_ebi_hz(enum v500_level level)
{
	return level == V500_LOW ? 133000000 :
	       level == V500_MID ? 400000000 : 533000000;
}

static unsigned int v500_floor_uv(enum v500_level level)
{
	return level == V500_HIGH ? 1150000 : 1050000;
}
