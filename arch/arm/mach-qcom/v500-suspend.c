// SPDX-License-Identifier: GPL-2.0-only
/*
 * V500 APQ8064 platform suspend bring-up.
 *
 * Check the generic platform suspend and CPU hotplug ordering before adding
 * the SoC entry sequence to this path.
 */
#define pr_fmt(fmt) "V500 platform suspend: " fmt

#include <linux/cpu.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/suspend.h>

#ifdef CONFIG_V500_PLATFORM_SUSPEND
#include <linux/io.h>
#include <linux/mfd/qcom_rpm.h>
#include <linux/of_platform.h>
#include <linux/qcom_scm.h>
#include <linux/regulator/v500-rpm-sleep.h>
#include <linux/rtc.h>
#include <linux/soc/qcom/v500-krait.h>
#include <linux/soc/qcom/v500-pxo.h>
#include <soc/qcom/v500_l2_saw.h>
#include <soc/qcom/v500_recovery_watchdog.h>
#include <soc/qcom/v500-legacy-mpm.h>
#include <soc/qcom/v500-secondary.h>

#include <asm/cacheflush.h>
#include <asm/outercache.h>
#include <asm/suspend.h>

#include "v500-suspend-cpu0.h"

static bool v500_stock_hsfs;
static bool v500_stock_ram;
static bool v500_stock_gdhs;
static bool v500_gdhs_qualified;
static struct qcom_rpm_v500_hsfs_votes v500_stock_baseline;
static u64 v500_stock_generation;
static bool v500_sequence;
static bool v500_hsfs_probe;
static bool v500_hsfs_cache_probe;
static bool v500_f5_preflight;
static struct v500_rpm_sleep_snapshot v500_f5_owner_snapshot;
static int v500_f5_owner_result;
static bool v500_gdhs;
static bool v500_wake_audit;
static bool v500_rpm_acquired;
static void __iomem *v500_cpu0;
static struct v500_l2_saw *v500_l2;
static struct qcom_rpm *v500_rpm;

static int v500_get_sequences(struct device *dev)
{
	struct platform_device *supplier;
	struct device_node *node;
	struct device_link *link;

	v500_cpu0 = v500_cpu0_saw_get(dev);
	if (IS_ERR(v500_cpu0))
		return dev_err_probe(dev, PTR_ERR(v500_cpu0), "CPU0 SAW unavailable\n");

	node = of_find_compatible_node(NULL, NULL, "qcom,rpm-apq8064");
	if (!node)
		return -ENODEV;
	supplier = of_find_device_by_node(node);
	of_node_put(node);
	if (!supplier)
		return dev_err_probe(dev, -EPROBE_DEFER, "RPM device unavailable\n");
	if (!device_is_bound(&supplier->dev)) {
		put_device(&supplier->dev);
		return dev_err_probe(dev, -EPROBE_DEFER, "RPM driver not ready\n");
	}

	link = device_link_add(dev, &supplier->dev, DL_FLAG_AUTOREMOVE_CONSUMER);
	v500_rpm = platform_get_drvdata(supplier);
	put_device(&supplier->dev);
	if (!link || !v500_rpm)
		return -ENODEV;

	v500_l2 = v500_l2_saw_get(dev);
	if (IS_ERR(v500_l2))
		return dev_err_probe(dev, PTR_ERR(v500_l2), "L2 SAW unavailable\n");
	return 0;
}

static int v500_check_alarm(void)
{
	struct rtc_wkalrm alarm;
	struct rtc_time now;
	struct rtc_device *rtc;
	time64_t delay;
	int ret;

	rtc = rtc_class_open("rtc0");
	if (!rtc)
		return -ENODEV;
	if (!rtc->dev.parent ||
	    !of_device_is_compatible(rtc->dev.parent->of_node, "qcom,pm8921-rtc") ||
	    !device_may_wakeup(rtc->dev.parent)) {
		rtc_class_close(rtc);
		return -EPERM;
	}
	ret = __rtc_read_alarm(rtc, &alarm);
	if (!ret)
		ret = rtc_read_time(rtc, &now);
	rtc_class_close(rtc);
	if (ret)
		return ret;
	delay = rtc_tm_to_time64(&alarm.time) - rtc_tm_to_time64(&now);
	if (!alarm.enabled || alarm.pending || delay < 8 || delay > 25)
		return -ERANGE;
	return 0;
}

static int v500_stage_rpm(void)
{
	unsigned long flags;
	int ret;

	ret = qcom_rpm_v500_noirq_acquire(v500_rpm);
	if (ret)
		return ret;
	local_irq_save(flags);
	ret = qcom_rpm_v500_noirq_prepare_sleep(v500_rpm);
	local_irq_restore(flags);
	qcom_rpm_v500_noirq_release(v500_rpm);
	if (!ret)
		pr_info("RPM timed sleep acknowledged\n");
	return ret;
}

#define V500_HSFS_CACHE_WITNESS 2UL

static int v500_collapse(unsigned long flags)
{
	/* cpu_suspend() has saved the CPU context before calling this function. */
	if (flags == QCOM_SCM_CPU_PWR_DOWN_L2_OFF ||
	    ((v500_stock_gdhs || v500_gdhs_qualified) && flags == QCOM_SCM_CPU_PWR_DOWN_L2_ON))
		return qcom_scm_v500_cpu0_collapse(flags);
	if (flags != QCOM_SCM_CPU_PWR_DOWN_L2_ON) {
		flush_cache_all();
		outer_flush_all();
		dsb(sy);
	}
	if (flags == V500_HSFS_CACHE_WITNESS)
		return -ECANCELED;

	qcom_scm_cpu_power_down(flags);
	return -EAGAIN;
}

static int v500_power_down(unsigned long flags)
{
	struct v500_cpu0_handoff saved;
	u32 avscsr, avsdscr;
	int ret;

	/* LG AWIFI's Krait v3 AVS save and restore around collapse. */
	asm volatile("mrc p15, 7, %0, c15, c0, 6" : "=r" (avsdscr));
	asm volatile("mrc p15, 7, %0, c15, c1, 7" : "=r" (avscsr));
	asm volatile("mcr p15, 7, %0, c15, c1, 7" : : "r" (0));
	isb();
	if (flags == QCOM_SCM_CPU_PWR_DOWN_L2_OFF) {
		ret = v500_cpu0_qsb_prepare(v500_cpu0, &saved);
		if (!ret) {
			ret = pm_wakeup_pending() ? -EAGAIN : cpu_suspend(flags, v500_collapse);
			v500_cpu0_qsb_restore(v500_cpu0, &saved);
		}
	} else {
		ret = cpu_suspend(flags, v500_collapse);
	}
	asm volatile("mcr p15, 7, %0, c15, c0, 6" : : "r" (avsdscr));
	isb();
	asm volatile("mcr p15, 7, %0, c15, c1, 7" : : "r" (avscsr));
	isb();
	return ret;
}

/*
 * Exercise L2 instruction RAM and its start pointer with CPU0 still running.
 * This path never invokes the CPU0 SAW program, SCM or the RPM sleep handoff.
 */
static int v500_probe_hsfs(void)
{
	int ret, restored;
	u32 before, armed;

	if (!v500_secondaries_powered_down() || pm_wakeup_pending())
		return -EBUSY;

	before = v500_l2_saw_read_ctl(v500_l2);
	ret = v500_l2_saw_arm_hsfs(v500_l2);
	armed = v500_l2_saw_read_ctl(v500_l2);
	if (!ret && v500_hsfs_cache_probe) {
		int cache_result = v500_power_down(V500_HSFS_CACHE_WITNESS);

		pr_info("HSFS full-cache witness result=%d\n", cache_result);
		if (cache_result != -ECANCELED)
			ret = -EIO;
	}
	restored = v500_l2_saw_restore(v500_l2);
	if (restored || before != v500_l2_saw_read_ctl(v500_l2))
		panic("V500 HSFS SAW restore failed (%d)", restored);

	pr_info("HSFS register probe cpu0=active before=%#x armed=%#x restored=%#x result=%d\n",
		before, armed, v500_l2_saw_read_ctl(v500_l2), ret);
	return ret;
}

/* Called on the last physical CPU, after hotplug and syscore_suspend(). */
static int v500_stock_enter(void)
{
	struct qcom_rpm_v500_hsfs_receipt receipt = {};
	struct qcom_rpm_v500_hsfs_votes votes;
	struct v500_rpm_sleep_snapshot snapshot;
	const struct v500_rpm_sleep_snapshot *owners = &snapshot;
	const char *stage = "prerequisites";
	u32 row = U32_MAX, previous_l2;
	int ret, cpu_restore, l2_restore, mpm_restore, rpm_restore = 0;
	u32 saved_sdc3 = 0;
	bool sdc3_parked = false;
	bool warm = false, use_gdhs;

	if (!v500_secondaries_powered_down() || !v500_krait_platform_clocks_ready() ||
	    pm_wakeup_pending())
		return -EBUSY;
	ret = v500_legacy_mpm_audit();
	if (ret) {
		pr_info("stock-hsfs wake audit result=%d\n", ret);
		return ret;
	}
	ret = qcom_rpm_v500_stock_acquire_atomic(v500_rpm);
	if (ret) {
		pr_info("stock-hsfs RPM acquire result=%d\n", ret);
		return ret;
	}

	previous_l2 = v500_l2_saw_read_ctl(v500_l2);
	stage = "sdc3";
	ret = v500_gcc_sdc3_park(&saved_sdc3, &sdc3_parked);
	if (ret)
		goto restore;
	stage = "owners";
	ret = qcom_rpm_v500_sleep_snapshot(&snapshot);
	/* The RAM control can retain both XOs and the full AP rail ceilings. */
	if (ret == -ENODATA && v500_stock_ram)
		owners = NULL;
	else if (ret)
		goto restore;
	stage = "selection";
	/* The audit above accounts for every armed GPIO and GIC wake route. */
	ret = qcom_rpm_v500_stock_select(v500_rpm, owners, &v500_stock_baseline,
					 v500_stock_ram, true, true, &votes, &row);
	if (ret)
		goto restore;
	use_gdhs = v500_stock_gdhs || (v500_gdhs_qualified && (row == 2 || row == 4));
	/* A new, unknown table row must never implicitly select the HSFS program. */
	if (!use_gdhs && row != U32_MAX && row != 3 && row != 5 && row != 6 && row != 7) {
		ret = -EOPNOTSUPP;
		goto restore;
	}
	stage = "rpm";
	ret = qcom_rpm_v500_noirq_prepare_hsfs(v500_rpm, &votes,
					       v500_stock_generation, &receipt);
	if (ret)
		goto restore;
	stage = "mpm";
	ret = v500_legacy_mpm_arm();
	if (ret)
		goto restore;
	stage = "l2-saw";
	if (use_gdhs)
		ret = v500_l2_saw_arm_stock_gdhs(v500_l2);
	else
		ret = v500_l2_saw_arm_hsfs(v500_l2);
	if (ret)
		goto restore;
	stage = "cpu0-saw";
	ret = v500_cpu0_saw_arm(v500_cpu0);
	if (ret)
		goto restore;

	stage = "final-check";
	ret = v500_legacy_mpm_hsfs_ready();
	if (ret)
		goto restore;
	if (!qcom_rpm_v500_noirq_hsfs_ready(v500_rpm, &receipt) ||
	    (owners && !qcom_rpm_v500_sleep_snapshot_current(owners->generation)) ||
	    pm_wakeup_pending()) {
		ret = -EAGAIN;
		goto restore;
	}
	pr_info("stock-hsfs enter row=%u pxo=%u cxo=%u dig=%08x/%08x mem=%08x/%08x l2=%#x\n",
		row, votes.pxo, votes.cxo, votes.dig[0], votes.dig[1],
		votes.mem[0], votes.mem[1], v500_l2_saw_read_ctl(v500_l2));
	if (v500_gdhs_qualified)
		pr_info("stock-l2 row=%u mode=%s scm=%u qsb=%u saved=%#x armed=%#x\n",
			row, use_gdhs ? "gdhs" : "hsfs",
			use_gdhs ? QCOM_SCM_CPU_PWR_DOWN_L2_ON : QCOM_SCM_CPU_PWR_DOWN_L2_OFF,
			!use_gdhs, previous_l2, v500_l2_saw_read_ctl(v500_l2));
	stage = "cpu0";
	ret = pm_wakeup_pending() ? -EAGAIN :
		v500_power_down(use_gdhs ? QCOM_SCM_CPU_PWR_DOWN_L2_ON :
				QCOM_SCM_CPU_PWR_DOWN_L2_OFF);
	warm = !ret;
restore:
	/* Restore even a partially programmed sequencer or a failed RPM receipt. */
	cpu_restore = v500_cpu0_saw_restore(v500_cpu0);
	l2_restore = v500_l2_saw_restore(v500_l2);
	mpm_restore = v500_legacy_mpm_disarm();
	if (receipt.cookie)
		rpm_restore = qcom_rpm_v500_noirq_restore_hsfs(v500_rpm, &receipt);
	qcom_rpm_v500_stock_release_atomic(v500_rpm);
	if (sdc3_parked && v500_gcc_sdc3_restore(saved_sdc3))
		ret = -EIO;
	if (cpu_restore || l2_restore || mpm_restore ||
	    previous_l2 != v500_l2_saw_read_ctl(v500_l2))
		panic("V500 stock-hsfs restore CPU=%d L2=%d MPM=%d RPM=%d",
		      cpu_restore, l2_restore, mpm_restore, rpm_restore);
	/* The transport fences new requests during deferred ACK recovery. */
	if (rpm_restore)
		ret = rpm_restore;
	if (warm && v500_gdhs_qualified)
		pr_info("stock-l2 restored row=%u saw=%#x cpu=%d l2=%d mpm=%d rpm=%d\n",
			row, v500_l2_saw_read_ctl(v500_l2), cpu_restore, l2_restore,
			mpm_restore, rpm_restore);
	pr_info("stock-hsfs exit row=%u warm=%u result=%d restore=%d stage=%s\n",
		row, warm, ret, rpm_restore, stage);
	return ret;
}

static int v500_run_sequences(void)
{
	u32 previous_l2 = v500_l2_saw_read_ctl(v500_l2);
	int ret, cpu_restore, l2_restore;

	if (v500_gdhs &&
	    (!v500_secondaries_powered_down() || !qcom_scm_is_available() ||
	     !v500_krait_platform_clocks_ready() ||
	     pm_wakeup_pending()))
		return -EBUSY;

	if (v500_gdhs) {
		ret = qcom_rpm_v500_noirq_prepare_gdhs(v500_rpm);
		if (ret) {
			pr_info("GDHS RPM sleep prerequisites failed: %d\n", ret);
			return ret;
		}
	}

	ret = v500_l2_saw_arm_gdhs(v500_l2, !v500_gdhs);
	if (ret) {
		pr_info("L2 SAW arm failed: %d\n", ret);
	} else {
		ret = v500_cpu0_saw_arm(v500_cpu0);
		if (ret)
			pr_info("CPU0 SAW arm failed: %d\n", ret);
	}
	if (!ret) {
		pr_info("SAW sequences armed l2=%#x gdhs=%u\n",
			v500_l2_saw_read_ctl(v500_l2), v500_gdhs);
		if (v500_gdhs)
			ret = pm_wakeup_pending() ? -EAGAIN :
				v500_power_down(QCOM_SCM_CPU_PWR_DOWN_L2_ON);
	}

	cpu_restore = v500_cpu0_saw_restore(v500_cpu0);
	l2_restore = v500_l2_saw_restore(v500_l2);
	if (cpu_restore || l2_restore ||
	    previous_l2 != v500_l2_saw_read_ctl(v500_l2))
		panic("V500 standby SAW restore failed (%d, %d)", cpu_restore, l2_restore);

	if (v500_gdhs) {
		int rpm_restore = qcom_rpm_v500_noirq_restore_gdhs(v500_rpm);

		if (rpm_restore)
			panic("V500 standby RPM restore failed (%d)", rpm_restore);
	}
	pr_info("SAW sequences restored ret=%d l2=%#x\n", ret, previous_l2);
	if (!ret && v500_gdhs)
		pr_info("GDHS CPU0 warm boot returned\n");
	return ret;
}
#endif

static bool v500_platform_entered;
static bool v500_platform_watchdog;

static int v500_platform_begin(suspend_state_t state)
{
	if (state != PM_SUSPEND_MEM ||
	    !cpumask_equal(cpu_online_mask, cpu_possible_mask) ||
	    num_online_cpus() != 4 || !cpu_online(0))
		return -EBUSY;

#ifdef CONFIG_V500_PLATFORM_SUSPEND
	if (v500_gdhs || v500_stock_ram) {
		int ret = v500_check_alarm();

		if (ret)
			return ret;
	}
#endif
	v500_platform_entered = false;
	pr_info("begin online=%u\n", num_online_cpus());
	return 0;
}

static int v500_platform_prepare(void)
{
#ifdef CONFIG_V500_PLATFORM_SUSPEND
	if (v500_stock_hsfs) {
		int ret = qcom_rpm_v500_stock_baseline(v500_rpm);

		if (!ret)
			ret = qcom_rpm_v500_hsfs_baseline(v500_rpm, &v500_stock_baseline,
							  &v500_stock_generation);
		if (ret)
			pr_info("stock-hsfs baseline result=%d\n", ret);
		return ret;
	}
	if (v500_wake_audit) {
		int ret = v500_legacy_mpm_prepare();

		if (ret)
			pr_info("Legacy MPM wake preparation failed: %d\n", ret);
		return ret;
	}
#endif
	return 0;
}

#ifdef CONFIG_V500_PLATFORM_SUSPEND
static void v500_platform_log_rpm_writer_attempt(const char *phase, const char *kind,
						const struct qcom_rpm_v500_write_attempt *attempt,
						int fenced_errno)
{
	if (!attempt->generation)
		return;

	pr_info("AWIFI RPM writer phase=%s %s=%llu resource=%d state=%d count=%zu target=%u selector=%u cpu=%u caller=%pS fenced_errno=%d\n",
		phase, kind, attempt->generation, attempt->resource, attempt->state,
		attempt->count, attempt->target, attempt->selector, attempt->cpu,
		(void *)attempt->caller, fenced_errno);
}

static void v500_platform_log_rpm_writers(const char *phase)
{
	struct qcom_rpm_v500_write_witness snapshot;
	int ret = qcom_rpm_v500_write_witness_snapshot(v500_rpm, &snapshot);

	if (ret) {
		pr_info("AWIFI RPM writer phase=%s result=%d online=%u irqs_disabled=%u\n",
			phase, ret, num_online_cpus(), irqs_disabled());
		return;
	}

	pr_info("AWIFI RPM writer phase=%s result=0 generation=%llu finished=%llu blocked_by_owner=%llu blocked_by_pending=%llu online=%u irqs_disabled=%u\n",
		phase, snapshot.generation, snapshot.finished, snapshot.blocked_by_owner,
		snapshot.blocked_by_pending, num_online_cpus(), irqs_disabled());
	v500_platform_log_rpm_writer_attempt(phase, "last_attempt", &snapshot.last_attempt, 0);
	v500_platform_log_rpm_writer_attempt(phase, "last_blocked", &snapshot.last_blocked,
					     snapshot.last_blocked_errno);
}
#endif

static int v500_platform_prepare_late(void)
{
	pr_info("prepare_late online=%u\n", num_online_cpus());
#ifdef CONFIG_V500_PLATFORM_SUSPEND
	if (v500_stock_hsfs) {
		int ret = v500_legacy_mpm_prepare();

		if (ret)
			pr_info("stock-hsfs wake preparation result=%d\n", ret);
		return ret;
	}
	if (v500_f5_preflight) {
		v500_f5_owner_result = qcom_rpm_v500_sleep_snapshot(&v500_f5_owner_snapshot);
		pr_info("AWIFI preflight owner_snapshot=%d\n", v500_f5_owner_result);
	}
	if (v500_platform_watchdog && (!v500_sequence || v500_gdhs)) {
		int ret = qcom_wdt_v500_recovery_arm(45);

		if (ret)
			return ret;
	}
	if (v500_gdhs) {
		int ret = qcom_rpm_v500_noirq_acquire(v500_rpm);

		v500_rpm_acquired = !ret;
		return ret;
	}
	if (v500_sequence && !v500_hsfs_probe)
		return v500_stage_rpm();
	if (v500_f5_preflight)
		v500_platform_log_rpm_writers("prepare_late");
#endif
	return 0;
}

static int v500_platform_enter(suspend_state_t state)
{
	if (state != PM_SUSPEND_MEM || !irqs_disabled() ||
	    smp_processor_id() != 0 || num_online_cpus() != 1)
		return -EIO;

	v500_platform_entered = true;
	pr_info("enter checkpoint cpu=0 online=1 irqs_disabled=1\n");
#ifdef CONFIG_V500_PLATFORM_SUSPEND
	if (v500_stock_hsfs)
		return v500_stock_enter();
	if (v500_f5_preflight) {
		bool owner_current = !v500_f5_owner_result &&
			qcom_rpm_v500_sleep_snapshot_current(v500_f5_owner_snapshot.generation);

		v500_platform_log_rpm_writers("enter");
		pr_info("AWIFI preflight cpu0 owner_current=%u low_clocks=%u secondaries_off=%u\n",
			owner_current, v500_krait_platform_clocks_ready(),
			v500_secondaries_powered_down());
	}
	if (v500_wake_audit) {
		int ret;

		v500_cpu0_saw_log(v500_cpu0);
		v500_l2_saw_log(v500_l2);
		ret = v500_legacy_mpm_audit();
		if (ret) {
			pr_info("Legacy MPM wake audit failed: %d\n", ret);
			return ret;
		}
		pr_info("Legacy MPM wake mapping audited\n");
	}
	if (v500_hsfs_probe)
		return v500_probe_hsfs();
	if (v500_sequence)
		return v500_run_sequences();
#endif
	return 0;
}

static void v500_platform_wake(void)
{
#ifdef CONFIG_V500_PLATFORM_SUSPEND
	if (v500_stock_hsfs)
		v500_legacy_mpm_resume();
	if (v500_f5_preflight)
		v500_platform_log_rpm_writers("wake");
	if (v500_rpm_acquired) {
		qcom_rpm_v500_noirq_release(v500_rpm);
		v500_rpm_acquired = false;
	}
	if (v500_platform_watchdog) {
		if (v500_sequence && !v500_gdhs && v500_platform_entered) {
			int ret = qcom_wdt_v500_recovery_arm(45);

			/* Exercise the watchdog after the CPU0-active register test. */
			pr_info("recovery watchdog awake-check=%d\n", ret);
		}
		qcom_wdt_v500_recovery_restore();
	}
#endif
	pr_info("wake from checkpoint=%u online=%u\n",
		v500_platform_entered, num_online_cpus());
}

static void v500_platform_end(void)
{
	pr_info("end from checkpoint=%u online=%u\n",
		v500_platform_entered, num_online_cpus());
	v500_platform_entered = false;
}

static const struct platform_suspend_ops v500_platform_ops = {
	.valid = suspend_valid_only_mem,
	.begin = v500_platform_begin,
	.prepare = v500_platform_prepare,
	.prepare_late = v500_platform_prepare_late,
	.enter = v500_platform_enter,
	.wake = v500_platform_wake,
	.end = v500_platform_end,
};

static int v500_platform_probe(struct platform_device *pdev)
{
	struct device_node *root;
	bool check;
#ifdef CONFIG_V500_PLATFORM_SUSPEND
	bool ram_watchdog;
	int ret;
#endif

	if (!of_machine_is_compatible("lg,v500"))
		return 0;

	root = of_find_node_by_path("/");
	check = of_property_read_bool(root, "lge,v500-platform-suspend-check");
	v500_platform_watchdog =
		of_property_read_bool(root, "lge,v500-platform-suspend-watchdog");
#ifdef CONFIG_V500_PLATFORM_SUSPEND
	v500_stock_hsfs = of_property_read_bool(root, "lge,v500-platform-stock-hsfs");
	v500_stock_ram = of_property_read_bool(root, "lge,v500-stock-hsfs-ram");
	ram_watchdog = of_property_read_bool(root, "lge,v500-s2idle-watchdog-witness");
	v500_gdhs_qualified = of_property_read_bool(root, "lge,v500-stock-gdhs");
	v500_stock_gdhs = of_property_read_bool(root, "lge,v500-stock-gdhs-ram");
	v500_sequence = of_property_read_bool(root, "lge,v500-platform-suspend-sequence");
	v500_hsfs_probe = of_property_read_bool(root, "lge,v500-platform-hsfs-register-probe");
	v500_hsfs_cache_probe = of_property_read_bool(root, "lge,v500-platform-hsfs-cache-probe");
	v500_f5_preflight = of_property_read_bool(root, "lge,v500-platform-awifi-preflight");
	v500_gdhs = of_property_read_bool(root, "lge,v500-platform-suspend-gdhs");
	v500_wake_audit = of_property_read_bool(root, "lge,v500-platform-wake-audit");
#endif
	of_node_put(root);
	if (!check)
		return 0;

	if (v500_platform_watchdog && !IS_ENABLED(CONFIG_V500_PLATFORM_SUSPEND))
		return -ENODEV;
#ifdef CONFIG_V500_PLATFORM_SUSPEND
	if (v500_stock_gdhs && (!v500_stock_ram || IS_ENABLED(CONFIG_MMC) || !ram_watchdog))
		return -EINVAL;
	if (v500_gdhs_qualified && (!v500_stock_hsfs || v500_stock_ram))
		return -EINVAL;
	if (v500_stock_ram && !v500_stock_hsfs)
		return -EINVAL;
	if (v500_stock_hsfs && (v500_sequence || v500_gdhs || v500_hsfs_probe ||
			       v500_f5_preflight || v500_platform_watchdog))
		return -EINVAL;
	/* Keep the AWIFI readiness audit separate from all physical-entry modes. */
	if (v500_f5_preflight && (!v500_wake_audit || v500_sequence || v500_gdhs ||
				  v500_platform_watchdog))
		return -EINVAL;
	if (v500_hsfs_cache_probe && !v500_hsfs_probe)
		return -EINVAL;
	/* Register readback alone keeps CPU0 active and needs no extra timer. */
	if (v500_hsfs_probe && (!v500_sequence || v500_gdhs || v500_platform_watchdog ||
			       v500_wake_audit))
		return -EINVAL;
	if (v500_gdhs && (!v500_sequence || !v500_platform_watchdog || v500_wake_audit))
		return -EINVAL;
	if (v500_sequence || v500_wake_audit || v500_stock_hsfs) {
		ret = v500_get_sequences(&pdev->dev);
		if (ret)
			return ret;
	}
	if (v500_gdhs || v500_stock_hsfs) {
		void *warm_entry;

		if (!qcom_scm_is_available())
			return -ENODEV;
		warm_entry = v500_secondary_warm_boot_addr(cpu_resume_arm);
		if (IS_ERR(warm_entry))
			return PTR_ERR(warm_entry);
		ret = qcom_scm_set_warm_boot_addr(warm_entry);
		if (ret)
			return ret;
	}
#endif
	suspend_set_ops(&v500_platform_ops);
	pr_info("registered checkpoint mode\n");
	return 0;
}
static int v500_platform_remove(struct platform_device *pdev)
{
	suspend_set_ops(NULL);
	return 0;
}

static struct platform_driver v500_platform_driver = {
	.probe = v500_platform_probe,
	.remove = v500_platform_remove,
	.driver = {
		.name = "v500-platform-suspend",
		.suppress_bind_attrs = true,
	},
};

static int __init v500_platform_init(void)
{
	struct platform_device *pdev;
	struct device_node *root;
	bool enabled;
	int ret;

	if (!of_machine_is_compatible("lg,v500"))
		return 0;

	root = of_find_node_by_path("/");
	enabled = of_property_read_bool(root, "lge,v500-platform-suspend-check");
	of_node_put(root);
	if (!enabled)
		return 0;

	ret = platform_driver_register(&v500_platform_driver);
	if (ret)
		return ret;
	pdev = platform_device_register_simple("v500-platform-suspend", -1, NULL, 0);
	if (IS_ERR(pdev)) {
		platform_driver_unregister(&v500_platform_driver);
		return PTR_ERR(pdev);
	}

	return 0;
}
late_initcall(v500_platform_init);
