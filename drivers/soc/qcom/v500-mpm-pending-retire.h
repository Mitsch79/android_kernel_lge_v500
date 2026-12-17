/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef V500_MPM_PENDING_RETIRE_H
#define V500_MPM_PENDING_RETIRE_H

#define MPM_HSFS_RETAIN_MASK0 0x020008a0U
#define MPM_HSFS_RETAIN_MASK1 0x00810200U

struct mpm_pending_handoff {
	u32 armed[MPM_BANKS];
	u32 qualified[MPM_BANKS];
	u32 initial[MPM_BANKS];
	u32 before_disarm[MPM_BANKS];
	u32 after_disarm[MPM_BANKS];
	u32 native_ready[MPM_BANKS];
	u32 native_accepted[MPM_BANKS];
	bool after_syscore, local_irqs_disabled;
	bool arm_confirmed, disarm_confirmed, clear_empty;
};

struct mpm_pending_retirement {
	u32 clear[MPM_BANKS];
	u32 preserve[MPM_BANKS];
};

/*
 * The disarm was staged without CLEAR after native ownership resumed and
 * confirmed by the RPM mirror before the final PENDING sample. IRQ capture
 * or a verified queued event is required for each AP-owned pending bit.
 * This computes a mask only. It never closes or updates the RPM mailbox.
 */
static int mpm_pending_retire(const struct mpm_pending_handoff *handoff,
			      struct mpm_pending_retirement *result)
{
	const u32 known[MPM_BANKS] = {MPM_HSFS_RETAIN_MASK0, MPM_HSFS_RETAIN_MASK1};
	struct mpm_pending_retirement plan = {0};
	unsigned int bank;

	*result = plan;
	if (!handoff->after_syscore || !handoff->local_irqs_disabled ||
	    !handoff->arm_confirmed || !handoff->disarm_confirmed || !handoff->clear_empty)
		return -EAGAIN;
	if (!(handoff->armed[0] & (1U << MPM_PIN_PM8921)))
		return -EINVAL;

	for (bank = 0; bank < MPM_BANKS; bank++) {
		u32 owned = handoff->armed[bank];
		u32 pending = handoff->after_disarm[bank];

		if (owned & ~(handoff->qualified[bank] & known[bank]))
			return -EINVAL;
		if (handoff->initial[bank] & owned)
			return -EBUSY;
		if ((handoff->before_disarm[bank] & owned) & ~pending)
			return -EUCLEAN;
		if ((owned & ~handoff->native_ready[bank]) ||
		    ((owned & pending) & ~handoff->native_accepted[bank]))
			return -EAGAIN;

		plan.clear[bank] = pending & owned;
		plan.preserve[bank] = pending & ~owned;
	}
	*result = plan;
	return 0;
}

/*
 * Call only on verified readback after a single targeted AP CLEAR request.
 * A remaining bit may be a fresh event; the caller must not clear it again.
 */
static inline int mpm_pending_retire_confirm(const struct mpm_pending_retirement *plan,
					     const u32 pending[MPM_BANKS], bool clear_empty)
{
	unsigned int bank;
	int ret = 0;

	if (!clear_empty)
		return -EIO;
	for (bank = 0; bank < MPM_BANKS; bank++) {
		if (plan->preserve[bank] & ~pending[bank])
			return -EUCLEAN;
		if (plan->clear[bank] & pending[bank])
			ret = -EAGAIN;
	}
	return ret;
}

#endif
