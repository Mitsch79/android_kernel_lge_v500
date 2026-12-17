/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __QCOM_RPM_H__
#define __QCOM_RPM_H__

#include <linux/errno.h>
#include <linux/types.h>

struct qcom_rpm;
struct v500_rpm_sleep_snapshot;

#define QCOM_RPM_ACTIVE_STATE	0
#define QCOM_RPM_SLEEP_STATE	1

#if IS_REACHABLE(CONFIG_MFD_QCOM_RPM)
int qcom_rpm_v500_mm_fabric_halt(u32 mask, bool halt);
#else
static inline int qcom_rpm_v500_mm_fabric_halt(u32 mask, bool halt) { return -ENODEV; }
#endif

int qcom_rpm_write(struct qcom_rpm *rpm, int state, int resource, u32 *buf, size_t count);

struct qcom_rpm_v500_write_attempt {
	u64 generation;
	int resource;
	int state;
	size_t count;
	u32 target;
	u32 selector;
	unsigned int cpu;
	unsigned long caller;
};

/* Counters and provenance are captured under one IRQ-safe software lock. */
struct qcom_rpm_v500_write_witness {
	u64 generation;
	u64 finished;
	u64 blocked_by_owner;
	u64 blocked_by_pending;
	struct qcom_rpm_v500_write_attempt last_attempt;
	struct qcom_rpm_v500_write_attempt last_blocked;
	int last_blocked_errno;
};

#if IS_REACHABLE(CONFIG_MFD_QCOM_RPM)
int qcom_rpm_v500_write_witness_snapshot(struct qcom_rpm *rpm,
					 struct qcom_rpm_v500_write_witness *snapshot);
#else
static inline int qcom_rpm_v500_write_witness_snapshot(struct qcom_rpm *rpm,
						       struct qcom_rpm_v500_write_witness *snapshot)
{
	return -EOPNOTSUPP;
}
#endif

struct qcom_rpm_v500_hsfs_votes {
	u32 pxo;
	u32 cxo;
	u32 dig[2];
	u32 mem[2];
	u32 stock_hold;
	/* CCF branch indices 0..3 are the RPMCC normal/active-only PXO/CXO IDs. */
	u32 xo_branches;
	u64 xo_generation;
};

/* An opaque receipt for one transaction, scoped to its RPM and lease. */
struct qcom_rpm_v500_hsfs_receipt {
	struct qcom_rpm *rpm;
	u64 generation;
	u64 cookie;
};

#if IS_REACHABLE(CONFIG_MFD_QCOM_RPM)
int qcom_rpm_v500_stock_baseline(struct qcom_rpm *rpm);
int qcom_rpm_v500_xo_branch(struct qcom_rpm *rpm, unsigned int id, bool enable);
int qcom_rpm_v500_stock_acquire_atomic(struct qcom_rpm *rpm);
void qcom_rpm_v500_stock_release_atomic(struct qcom_rpm *rpm);
int qcom_rpm_v500_stock_select(struct qcom_rpm *rpm, const struct v500_rpm_sleep_snapshot *snapshot,
			       const struct qcom_rpm_v500_hsfs_votes *baseline,
			       bool active_floors, bool all_wakes, bool gpio_wakes,
			       struct qcom_rpm_v500_hsfs_votes *votes, u32 *lg_row);
int qcom_rpm_v500_hsfs_baseline(struct qcom_rpm *rpm,
				struct qcom_rpm_v500_hsfs_votes *votes, u64 *generation);
int qcom_rpm_v500_noirq_prepare_hsfs(struct qcom_rpm *rpm,
				    const struct qcom_rpm_v500_hsfs_votes *votes,
				    u64 generation,
				    struct qcom_rpm_v500_hsfs_receipt *receipt);
bool qcom_rpm_v500_noirq_hsfs_ready(struct qcom_rpm *rpm,
				   const struct qcom_rpm_v500_hsfs_receipt *receipt);
int qcom_rpm_v500_noirq_restore_hsfs(struct qcom_rpm *rpm,
				    const struct qcom_rpm_v500_hsfs_receipt *receipt);
#else
static inline int qcom_rpm_v500_stock_baseline(struct qcom_rpm *rpm)
{
	return -EOPNOTSUPP;
}
static inline int qcom_rpm_v500_xo_branch(struct qcom_rpm *rpm, unsigned int id, bool enable)
{
	return -EOPNOTSUPP;
}
static inline int qcom_rpm_v500_stock_acquire_atomic(struct qcom_rpm *rpm)
{
	return -EOPNOTSUPP;
}
static inline void qcom_rpm_v500_stock_release_atomic(struct qcom_rpm *rpm) {}
static inline int qcom_rpm_v500_stock_select(struct qcom_rpm *rpm,
		const struct v500_rpm_sleep_snapshot *snapshot,
		const struct qcom_rpm_v500_hsfs_votes *baseline,
		bool active_floors, bool all_wakes, bool gpio_wakes,
		struct qcom_rpm_v500_hsfs_votes *votes, u32 *lg_row)
{
	return -EOPNOTSUPP;
}
static inline int qcom_rpm_v500_hsfs_baseline(struct qcom_rpm *rpm,
					    struct qcom_rpm_v500_hsfs_votes *votes,
					    u64 *generation)
{
	return -EOPNOTSUPP;
}

static inline int qcom_rpm_v500_noirq_prepare_hsfs(struct qcom_rpm *rpm,
						  const struct qcom_rpm_v500_hsfs_votes *votes,
						  u64 generation,
						  struct qcom_rpm_v500_hsfs_receipt *receipt)
{
	return -EOPNOTSUPP;
}

static inline bool qcom_rpm_v500_noirq_hsfs_ready(struct qcom_rpm *rpm,
						 const struct qcom_rpm_v500_hsfs_receipt *receipt)
{
	return false;
}

static inline int qcom_rpm_v500_noirq_restore_hsfs(struct qcom_rpm *rpm,
						  const struct qcom_rpm_v500_hsfs_receipt *receipt)
{
	return -EOPNOTSUPP;
}
#endif

#if IS_REACHABLE(CONFIG_MFD_QCOM_RPM)
int qcom_rpm_v500_noirq_prepare_gdhs(struct qcom_rpm *rpm);
int qcom_rpm_v500_noirq_restore_gdhs(struct qcom_rpm *rpm);
int qcom_rpm_v500_noirq_acquire(struct qcom_rpm *rpm);
int qcom_rpm_v500_noirq_prepare_sleep(struct qcom_rpm *rpm);
void qcom_rpm_v500_noirq_release(struct qcom_rpm *rpm);
int qcom_rpm_v500_ebi1_rate(unsigned long *rate);
int qcom_rpm_v500_daytona_rate(unsigned long *rate);
#else
static inline int qcom_rpm_v500_noirq_prepare_gdhs(struct qcom_rpm *rpm)
{
	return -ENODEV;
}

static inline int qcom_rpm_v500_noirq_restore_gdhs(struct qcom_rpm *rpm)
{
	return -ENODEV;
}

static inline int qcom_rpm_v500_noirq_acquire(struct qcom_rpm *rpm)
{
	return -ENODEV;
}

static inline int qcom_rpm_v500_noirq_prepare_sleep(struct qcom_rpm *rpm)
{
	return -ENODEV;
}

static inline void qcom_rpm_v500_noirq_release(struct qcom_rpm *rpm)
{
}

static inline int qcom_rpm_v500_ebi1_rate(unsigned long *rate)
{
	return -ENODEV;
}

static inline int qcom_rpm_v500_daytona_rate(unsigned long *rate)
{
	return -ENODEV;
}
#endif

int qcom_rpm_v500_fabric_status(struct qcom_rpm *rpm, u32 rate[4],
				u32 *ctl, bool *interleaved);
int qcom_rpm_v500_fabric_mt(struct qcom_rpm *rpm);

#if IS_REACHABLE(CONFIG_QCOM_CLK_RPM)
int clk_rpm_v500_ebi1_confirm(unsigned long expected);
bool clk_rpm_v500_standby_ebi_l2_enabled(void);
#else
static inline int clk_rpm_v500_ebi1_confirm(unsigned long expected)
{
	return -ENODEV;
}
static inline bool clk_rpm_v500_standby_ebi_l2_enabled(void)
{
	return false;
}
#endif

#endif
