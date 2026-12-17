/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef V500_MPM_HSFS_RTC_H
#define V500_MPM_HSFS_RTC_H

/* The asynchronous RPM mirror includes ENABLE, DETECT and POLARITY. */
static bool mpm_hsfs_matches(const struct mpm_status_sample *sample,
			     const struct mpm_request *target)
{
	return !memcmp(&sample->request, target, sizeof(*target)) &&
	       !memcmp(&sample->mirror, target, sizeof(*target)) &&
	       !(sample->clear[0] || sample->clear[1]);
}

static int mpm_hsfs_rtc_target(const struct mpm_status_sample *sample,
			       const struct mpm_request *plan,
			       struct mpm_request *target)
{
	const u32 pmic = BIT(MPM_PIN_PM8921);

	if (plan->words[MPM_ENABLE][0] != pmic || plan->words[MPM_ENABLE][1] ||
	    ((plan->words[MPM_DETECT][0] | plan->words[MPM_POLARITY][0]) & pmic))
		return -EOPNOTSUPP;
	if (sample->request.words[MPM_ENABLE][0] || sample->request.words[MPM_ENABLE][1] ||
	    (sample->pending[0] & pmic) || !mpm_hsfs_matches(sample, &sample->request))
		return -EBUSY;

	*target = sample->request;
	target->words[MPM_ENABLE][0] |= pmic;
	target->words[MPM_DETECT][0] &= ~pmic;
	target->words[MPM_POLARITY][0] &= ~pmic;
	return 0;
}

#endif
