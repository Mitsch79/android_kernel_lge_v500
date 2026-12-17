// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2014, The Linux Foundation. All rights reserved.
 */
#include <linux/bits.h>
#include <linux/clk.h>
#include <linux/capability.h>
#include <linux/delay.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/watchdog.h>
#include <linux/timekeeping.h>
#include <linux/workqueue.h>
#include <linux/of_device.h>
#include <linux/of_address.h>
#include <linux/spinlock.h>
#include <soc/qcom/v500_recovery_watchdog.h>

enum wdt_reg {
	WDT_RST,
	WDT_EN,
	WDT_STS,
	WDT_BARK_TIME,
	WDT_BITE_TIME,
};

#define QCOM_WDT_ENABLE		BIT(0)

#define V500_TMR_LOCAL		0x0200a000
#define V500_TMR_GLOBAL		0x0208a000
#define V500_TMR_SIZE		0x100
#define V500_WDT_HZ		32768
#define V500_WDT_MIN_SECS	5
#define V500_WDT_MAX_SECS	120
#define V500_WDT_SETTLE_STEP_US	32
#define V500_WDT_SETTLE_MAX_US	2048
#define V500_WDT_RUNTIME_SECS	600
#define V500_WDT_RUNTIME_LATEST	300
#define V500_TLMM_BASE		0x00800000
#define V500_TLMM_GPIO3_CTL	0x1030
#define V500_IMEM_BASE		0x2a03f000
#define V500_IMEM_SIZE		0x1000
#define V500_IMEM_DLOAD0	0x00
#define V500_IMEM_DLOAD1	0x04
#define V500_IMEM_REASON	0x65c
#define V500_REASON_RECOVERY	0x77665502

static const u32 reg_offset_data_apcs_tmr[] = {
	[WDT_RST] = 0x38,
	[WDT_EN] = 0x40,
	[WDT_STS] = 0x44,
	[WDT_BARK_TIME] = 0x4C,
	[WDT_BITE_TIME] = 0x5C,
};

static const u32 reg_offset_data_kpss[] = {
	[WDT_RST] = 0x4,
	[WDT_EN] = 0x8,
	[WDT_STS] = 0xC,
	[WDT_BARK_TIME] = 0x10,
	[WDT_BITE_TIME] = 0x14,
};

struct qcom_wdt_match_data {
	const u32 *offset;
	bool pretimeout;
};

struct v500_recovery_state {
	u32 enable;
	u32 bark;
	u32 bite;
	u32 dload0;
	u32 dload1;
	u32 reason;
};

struct qcom_wdt {
	struct watchdog_device	wdd;
	unsigned long		rate;
	void __iomem		*base;
	const u32		*layout;
	void __iomem		*v500_imem;
	void __iomem		*v500_gpio3;
	bool			v500_runtime_attempted;
	bool			v500_armed;
	struct v500_recovery_state v500_saved;
};

static DEFINE_RAW_SPINLOCK(v500_recovery_lock);
static struct qcom_wdt *v500_recovery_wdt;

static void __iomem *wdt_addr(struct qcom_wdt *wdt, enum wdt_reg reg)
{
	return wdt->base + wdt->layout[reg];
}

static struct v500_recovery_state v500_recovery_read(struct qcom_wdt *wdt)
{
	return (struct v500_recovery_state) {
		.enable = readl(wdt_addr(wdt, WDT_EN)),
		.bark = readl(wdt_addr(wdt, WDT_BARK_TIME)),
		.bite = readl(wdt_addr(wdt, WDT_BITE_TIME)),
		.dload0 = readl(wdt->v500_imem + V500_IMEM_DLOAD0),
		.dload1 = readl(wdt->v500_imem + V500_IMEM_DLOAD1),
		.reason = readl(wdt->v500_imem + V500_IMEM_REASON),
	};
}

static bool v500_recovery_verify(struct qcom_wdt *wdt,
				 const struct v500_recovery_state *expected,
				 const char *phase)
{
	struct v500_recovery_state actual;
	bool dload0_matches, dload1_matches, reason_matches, fields_match;
	unsigned int elapsed = 0;

	/*
	 * Require the counter to remain disabled while compare values settle.
	 * After the deliberate enable write, wait for EN only while the
	 * verified compare and recovery words remain exact.
	 */
	for (;;) {
		actual = v500_recovery_read(wdt);
		dload0_matches = actual.dload0 == expected->dload0;
		dload1_matches = actual.dload1 == expected->dload1;
		reason_matches = actual.reason == expected->reason;

		fields_match = actual.bark == expected->bark && actual.bite == expected->bite &&
			       dload0_matches && dload1_matches && reason_matches;

		if (actual.enable == expected->enable && fields_match) {
			pr_info("V500 recovery watchdog: %s exact readback delay_us=%u en=%#x\n",
				phase, elapsed, actual.enable);
			return true;
		}
		if (actual.enable || (expected->enable && !fields_match) ||
		    elapsed == V500_WDT_SETTLE_MAX_US)
			break;
		udelay(V500_WDT_SETTLE_STEP_US);
		elapsed += V500_WDT_SETTLE_STEP_US;
	}

	pr_err("V500 recovery watchdog: %s delay_us=%u got/expected en=%#x/%#x bark=%#x/%#x bite=%#x/%#x dload0_ok=%u dload1_ok=%u reason_ok=%u\n",
	       phase, elapsed, actual.enable, expected->enable, actual.bark, expected->bark,
	       actual.bite, expected->bite, dload0_matches, dload1_matches, reason_matches);
	return false;
}

static bool v500_recovery_disable(struct qcom_wdt *wdt)
{
	unsigned int elapsed;
	u32 enable;

	writel(0, wdt_addr(wdt, WDT_EN));
	for (elapsed = 0; ; elapsed += V500_WDT_SETTLE_STEP_US) {
		enable = readl(wdt_addr(wdt, WDT_EN));
		if (!enable)
			return true;
		if (elapsed == V500_WDT_SETTLE_MAX_US)
			break;
		udelay(V500_WDT_SETTLE_STEP_US);
	}

	pr_err("V500 recovery watchdog: rollback could not disable en=%#x\n", enable);
	return false;
}

static bool v500_recovery_restore_locked(struct qcom_wdt *wdt)
{
	const struct v500_recovery_state *saved = &wdt->v500_saved;

	if (!v500_recovery_disable(wdt))
		return false;
	writel(saved->dload0, wdt->v500_imem + V500_IMEM_DLOAD0);
	writel(saved->dload1, wdt->v500_imem + V500_IMEM_DLOAD1);
	writel(saved->reason, wdt->v500_imem + V500_IMEM_REASON);
	writel(1, wdt_addr(wdt, WDT_RST));
	writel(saved->bark, wdt_addr(wdt, WDT_BARK_TIME));
	writel(saved->bite, wdt_addr(wdt, WDT_BITE_TIME));
	if (!v500_recovery_verify(wdt, saved, "restore"))
		return false;

	/* Release ownership only after confirming the original disabled state. */
	wdt->v500_armed = false;
	return true;
}

int qcom_wdt_v500_recovery_arm(unsigned int seconds)
{
	struct v500_recovery_state requested = {
		.reason = V500_REASON_RECOVERY,
	};
	struct qcom_wdt *wdt;
	unsigned long flags;
	int ret = 0;

	if (seconds < V500_WDT_MIN_SECS || seconds > V500_WDT_MAX_SECS)
		return -EINVAL;

	raw_spin_lock_irqsave(&v500_recovery_lock, flags);
	wdt = v500_recovery_wdt;
	if (!wdt) {
		ret = -ENODEV;
		goto unlock;
	}
	if (wdt->v500_armed || watchdog_active(&wdt->wdd) ||
	    watchdog_hw_running(&wdt->wdd)) {
		ret = -EBUSY;
		goto unlock;
	}

	wdt->v500_saved = v500_recovery_read(wdt);
	if (wdt->v500_saved.enable || readl(wdt_addr(wdt, WDT_EN))) {
		ret = -EBUSY;
		goto unlock;
	}
	wdt->v500_armed = true;
	requested.bite = seconds * V500_WDT_HZ;
	/* Deliver the reset without running a Linux bark handler first. */
	requested.bark = 5 * requested.bite;

	/* LG's bootloader reads the IMEM reason after a WDT bite. */
	writel(requested.dload0, wdt->v500_imem + V500_IMEM_DLOAD0);
	writel(requested.dload1, wdt->v500_imem + V500_IMEM_DLOAD1);
	writel(requested.reason, wdt->v500_imem + V500_IMEM_REASON);
	writel(1, wdt_addr(wdt, WDT_RST));
	writel(requested.bark, wdt_addr(wdt, WDT_BARK_TIME));
	writel(requested.bite, wdt_addr(wdt, WDT_BITE_TIME));
	if (!v500_recovery_verify(wdt, &requested, "arm while disabled") ||
	    readl(wdt_addr(wdt, WDT_EN)))
		goto restore;

	requested.enable = QCOM_WDT_ENABLE;
	writel(requested.enable, wdt_addr(wdt, WDT_EN));
	if (!v500_recovery_verify(wdt, &requested, "arm after enable"))
		goto restore;

	goto unlock;

restore:
	v500_recovery_restore_locked(wdt);
	ret = -EIO;
unlock:
	raw_spin_unlock_irqrestore(&v500_recovery_lock, flags);
	return ret;
}
EXPORT_SYMBOL_GPL(qcom_wdt_v500_recovery_arm);

void qcom_wdt_v500_recovery_restore(void)
{
	struct qcom_wdt *wdt;
	unsigned long flags;
	u32 elapsed = 0;
	bool restored = false;

	raw_spin_lock_irqsave(&v500_recovery_lock, flags);
	wdt = v500_recovery_wdt;
	if (wdt && wdt->v500_armed) {
		elapsed = readl(wdt_addr(wdt, WDT_STS)) >> 3;
		restored = v500_recovery_restore_locked(wdt);
	}
	raw_spin_unlock_irqrestore(&v500_recovery_lock, flags);

	if (restored)
		pr_info("V500 recovery watchdog: restored elapsed_ticks=%u\n", elapsed);
}
EXPORT_SYMBOL_GPL(qcom_wdt_v500_recovery_restore);

static void v500_recovery_unregister(void *data)
{
	struct qcom_wdt *wdt = data;
	unsigned long flags;

	raw_spin_lock_irqsave(&v500_recovery_lock, flags);
	if (v500_recovery_wdt == wdt) {
		if (wdt->v500_armed)
			v500_recovery_restore_locked(wdt);
		v500_recovery_wdt = NULL;
	}
	raw_spin_unlock_irqrestore(&v500_recovery_lock, flags);
}

static int v500_watchdog_runtime_cycle(struct qcom_wdt *wdt, const char *order,
				       bool reset_after_enable)
{
	const struct v500_recovery_state initial = v500_recovery_read(wdt);
	struct v500_recovery_state requested = {
		.bark = 5 * V500_WDT_RUNTIME_SECS * V500_WDT_HZ,
		.bite = V500_WDT_RUNTIME_SECS * V500_WDT_HZ,
		.reason = V500_REASON_RECOVERY,
	};
	u32 before, staged, after, sample, enable, enable_sample;
	int ret = -EIO, rollback;

	before = readl(wdt_addr(wdt, WDT_STS));
	if (initial.enable || readl(wdt_addr(wdt, WDT_EN)) ||
	    initial.bite != requested.bite || initial.bark != requested.bark ||
	    (before >> 3) > V500_WDT_RUNTIME_LATEST * V500_WDT_HZ) {
		pr_info("V500 WDT runtime: guard order=%s en=%#x bark=%#x bite=%#x sts=%#x\n",
			order, initial.enable, initial.bark, initial.bite, before);
		return -EBUSY;
	}

	wdt->v500_saved = initial;
	wdt->v500_armed = true;
	writel(0, wdt_addr(wdt, WDT_EN));
	if (readl(wdt_addr(wdt, WDT_EN)))
		goto restore;

	writel(requested.dload0, wdt->v500_imem + V500_IMEM_DLOAD0);
	writel(requested.dload1, wdt->v500_imem + V500_IMEM_DLOAD1);
	writel(requested.reason, wdt->v500_imem + V500_IMEM_REASON);
	/* Linux starts with RST; LG's ordinary awake start issues it after EN. */
	if (!reset_after_enable)
		writel(1, wdt_addr(wdt, WDT_RST));
	writel(requested.bark, wdt_addr(wdt, WDT_BARK_TIME));
	writel(requested.bite, wdt_addr(wdt, WDT_BITE_TIME));
	if (!v500_recovery_verify(wdt, &requested, "runtime before enable") ||
	    readl(wdt_addr(wdt, WDT_EN)))
		goto restore;
	staged = readl(wdt_addr(wdt, WDT_STS));

	requested.enable = QCOM_WDT_ENABLE;
	writel(requested.enable, wdt_addr(wdt, WDT_EN));
	if (reset_after_enable)
		writel(1, wdt_addr(wdt, WDT_RST));
	if (v500_recovery_verify(wdt, &requested, "runtime after enable"))
		ret = 0;
	enable = readl(wdt_addr(wdt, WDT_EN));
	after = readl(wdt_addr(wdt, WDT_STS));
	udelay(256);
	enable_sample = readl(wdt_addr(wdt, WDT_EN));
	sample = readl(wdt_addr(wdt, WDT_STS));
	if (enable != QCOM_WDT_ENABLE || enable_sample != QCOM_WDT_ENABLE)
		ret = -EIO;
	pr_info("V500 WDT runtime: order=%s timeout_s=%u en=%#x en_256us=%#x sts_before=%#x sts_staged=%#x sts_enable=%#x sts_256us=%#x arm=%d\n",
		order, V500_WDT_RUNTIME_SECS, enable, enable_sample, before, staged, after, sample, ret);

restore:
	rollback = v500_recovery_restore_locked(wdt) ? 0 : -EUCLEAN;
	pr_info("V500 WDT runtime: order=%s arm=%d rollback=%d\n",
		order, ret, rollback);
	return rollback ?: ret;
}

static long v500_watchdog_runtime_cpu0(void *data)
{
	struct qcom_wdt *wdt = data;
	unsigned long flags;
	u32 gpio_cfg, gpio_io;
	int linux_order, lg_order;

	if (raw_smp_processor_id() != 0 || irqs_disabled() || system_state != SYSTEM_RUNNING)
		return -EBUSY;
	if (ktime_get_boottime_seconds() > V500_WDT_RUNTIME_LATEST)
		return -ETIME;

	raw_spin_lock_irqsave(&v500_recovery_lock, flags);
	if (wdt->v500_runtime_attempted || wdt->v500_armed ||
	    watchdog_active(&wdt->wdd) || watchdog_hw_running(&wdt->wdd)) {
		raw_spin_unlock_irqrestore(&v500_recovery_lock, flags);
		return -EBUSY;
	}
	wdt->v500_runtime_attempted = true;

	/* Same APQ8064 GPIO3 control and I/O words as the pinctrl readout. */
	gpio_cfg = readl(wdt->v500_gpio3);
	gpio_io = readl(wdt->v500_gpio3 + sizeof(u32));
	pr_info("V500 WDT runtime: cpu=0 context=awake gpio3_ctl=%#x gpio3_io=%#x mux=%u oe=%u in=%u\n",
		gpio_cfg, gpio_io, (gpio_cfg >> 2) & 7, !!(gpio_cfg & BIT(9)),
		!!(gpio_io & BIT(0)));

	linux_order = v500_watchdog_runtime_cycle(wdt, "linux", false);
	if (linux_order != 0 && linux_order != -EIO) {
		raw_spin_unlock_irqrestore(&v500_recovery_lock, flags);
		return linux_order;
	}
	lg_order = v500_watchdog_runtime_cycle(wdt, "lg", true);
	raw_spin_unlock_irqrestore(&v500_recovery_lock, flags);

	if (lg_order != 0 && lg_order != -EIO)
		return lg_order;
	return linux_order && lg_order ? -EIO : 0;
}

static ssize_t v500_runtime_probe_store(struct device *dev,
				       struct device_attribute *attr,
				       const char *buf, size_t count)
{
	long ret;

	if (!capable(CAP_SYS_BOOT))
		return -EPERM;
	if (!sysfs_streq(buf, "qualify"))
		return -EINVAL;

	ret = work_on_cpu_safe(0, v500_watchdog_runtime_cpu0, dev_get_drvdata(dev));
	pr_info("V500 WDT runtime: finished status=%ld\n", ret);
	return ret < 0 ? ret : count;
}
static DEVICE_ATTR_WO(v500_runtime_probe);

static struct attribute *v500_watchdog_runtime_attrs[] = {
	&dev_attr_v500_runtime_probe.attr,
	NULL,
};

static const struct attribute_group v500_watchdog_runtime_group = {
	.attrs = v500_watchdog_runtime_attrs,
};

static int v500_watchdog_runtime_register(struct device *dev, struct qcom_wdt *wdt)
{
	struct device_node *np;
	struct resource tlmm;
	int ret;

	np = of_find_compatible_node(NULL, NULL, "qcom,apq8064-pinctrl");
	if (!np)
		return -ENODEV;
	ret = of_address_to_resource(np, 0, &tlmm);
	of_node_put(np);
	if (ret)
		return ret;
	if (tlmm.start != V500_TLMM_BASE || resource_size(&tlmm) != 0x4000)
		return -EINVAL;
	wdt->v500_gpio3 = devm_ioremap(dev, tlmm.start + V500_TLMM_GPIO3_CTL,
				      2 * sizeof(u32));
	if (!wdt->v500_gpio3)
		return -ENOMEM;

	return devm_device_add_group(dev, &v500_watchdog_runtime_group);
}

static int v500_recovery_register(struct device *dev, struct qcom_wdt *wdt,
				  const struct resource *wdt_res)
{
	struct device_node *np;
	struct resource timer, imem;
	unsigned long flags;
	bool recovery, runtime;
	int ret = 0;

	if (!of_machine_is_compatible("lg,v500") ||
	    !of_device_is_compatible(dev->of_node, "qcom,kpss-wdt-apq8064"))
		return 0;

	np = of_find_node_by_path("/");
	recovery = of_property_read_bool(np, "lge,v500-platform-suspend-watchdog");
	runtime = of_property_read_bool(np, "lge,v500-watchdog-runtime-probe");
	of_node_put(np);
	if (recovery && runtime)
		return -EINVAL;
	if (!recovery && !runtime)
		return 0;

	ret = of_address_to_resource(dev->of_node, 0, &timer);
	if (ret)
		return ret;
	if (timer.start != V500_TMR_LOCAL ||
	    resource_size(&timer) != V500_TMR_SIZE ||
	    wdt_res->start != V500_TMR_GLOBAL ||
	    resource_size(wdt_res) != V500_TMR_SIZE ||
	    wdt->rate != V500_WDT_HZ || wdt->layout != reg_offset_data_apcs_tmr)
		return -EINVAL;

	np = of_find_compatible_node(NULL, NULL, "qcom,apq8064-imem");
	if (!np)
		return -ENODEV;
	ret = of_address_to_resource(np, 0, &imem);
	of_node_put(np);
	if (ret)
		return ret;
	if (imem.start != V500_IMEM_BASE || resource_size(&imem) != V500_IMEM_SIZE)
		return -EINVAL;

	/* IMEM is already shared with syscon-reboot-mode. */
	wdt->v500_imem = devm_ioremap(dev, imem.start, resource_size(&imem));
	if (!wdt->v500_imem)
		return -ENOMEM;
	if (runtime)
		return v500_watchdog_runtime_register(dev, wdt);

	ret = devm_add_action_or_reset(dev, v500_recovery_unregister, wdt);
	if (ret)
		return ret;
	raw_spin_lock_irqsave(&v500_recovery_lock, flags);
	if (v500_recovery_wdt)
		ret = -EBUSY;
	else
		v500_recovery_wdt = wdt;
	raw_spin_unlock_irqrestore(&v500_recovery_lock, flags);
	return ret;
}

static inline
struct qcom_wdt *to_qcom_wdt(struct watchdog_device *wdd)
{
	return container_of(wdd, struct qcom_wdt, wdd);
}

static irqreturn_t qcom_wdt_isr(int irq, void *arg)
{
	struct watchdog_device *wdd = arg;

	watchdog_notify_pretimeout(wdd);

	return IRQ_HANDLED;
}

static int qcom_wdt_start(struct watchdog_device *wdd)
{
	struct qcom_wdt *wdt = to_qcom_wdt(wdd);
	unsigned int bark = wdd->timeout - wdd->pretimeout;
	unsigned long flags;

	raw_spin_lock_irqsave(&v500_recovery_lock, flags);
	if (wdt->v500_armed) {
		raw_spin_unlock_irqrestore(&v500_recovery_lock, flags);
		return -EBUSY;
	}
	writel(0, wdt_addr(wdt, WDT_EN));
	writel(1, wdt_addr(wdt, WDT_RST));
	writel(bark * wdt->rate, wdt_addr(wdt, WDT_BARK_TIME));
	writel(wdd->timeout * wdt->rate, wdt_addr(wdt, WDT_BITE_TIME));
	writel(QCOM_WDT_ENABLE, wdt_addr(wdt, WDT_EN));
	raw_spin_unlock_irqrestore(&v500_recovery_lock, flags);
	return 0;
}

static int qcom_wdt_stop(struct watchdog_device *wdd)
{
	struct qcom_wdt *wdt = to_qcom_wdt(wdd);
	unsigned long flags;

	raw_spin_lock_irqsave(&v500_recovery_lock, flags);
	if (wdt->v500_armed) {
		raw_spin_unlock_irqrestore(&v500_recovery_lock, flags);
		return -EBUSY;
	}
	writel(0, wdt_addr(wdt, WDT_EN));
	raw_spin_unlock_irqrestore(&v500_recovery_lock, flags);
	return 0;
}

static int qcom_wdt_ping(struct watchdog_device *wdd)
{
	struct qcom_wdt *wdt = to_qcom_wdt(wdd);
	unsigned long flags;

	raw_spin_lock_irqsave(&v500_recovery_lock, flags);
	if (!wdt->v500_armed)
		writel(1, wdt_addr(wdt, WDT_RST));
	raw_spin_unlock_irqrestore(&v500_recovery_lock, flags);
	return 0;
}

static int qcom_wdt_set_timeout(struct watchdog_device *wdd,
				unsigned int timeout)
{
	wdd->timeout = timeout;
	return qcom_wdt_start(wdd);
}

static int qcom_wdt_set_pretimeout(struct watchdog_device *wdd,
				   unsigned int timeout)
{
	wdd->pretimeout = timeout;
	return qcom_wdt_start(wdd);
}

static int qcom_wdt_restart(struct watchdog_device *wdd, unsigned long action,
			    void *data)
{
	struct qcom_wdt *wdt = to_qcom_wdt(wdd);
	u32 timeout;

	/*
	 * Trigger watchdog bite:
	 *    Setup BITE_TIME to be 128ms, and enable WDT.
	 */
	timeout = 128 * wdt->rate / 1000;

	/* Restart can run with another CPU already stopped. */
	writel(0, wdt_addr(wdt, WDT_EN));
	writel(1, wdt_addr(wdt, WDT_RST));
	writel(timeout, wdt_addr(wdt, WDT_BARK_TIME));
	writel(timeout, wdt_addr(wdt, WDT_BITE_TIME));
	writel(QCOM_WDT_ENABLE, wdt_addr(wdt, WDT_EN));

	/*
	 * Actually make sure the above sequence hits hardware before sleeping.
	 */
	wmb();

	mdelay(150);
	return 0;
}

static int qcom_wdt_is_running(struct watchdog_device *wdd)
{
	struct qcom_wdt *wdt = to_qcom_wdt(wdd);

	return (readl(wdt_addr(wdt, WDT_EN)) & QCOM_WDT_ENABLE);
}

static const struct watchdog_ops qcom_wdt_ops = {
	.start		= qcom_wdt_start,
	.stop		= qcom_wdt_stop,
	.ping		= qcom_wdt_ping,
	.set_timeout	= qcom_wdt_set_timeout,
	.set_pretimeout	= qcom_wdt_set_pretimeout,
	.restart        = qcom_wdt_restart,
	.owner		= THIS_MODULE,
};

static const struct watchdog_info qcom_wdt_info = {
	.options	= WDIOF_KEEPALIVEPING
			| WDIOF_MAGICCLOSE
			| WDIOF_SETTIMEOUT
			| WDIOF_CARDRESET,
	.identity	= KBUILD_MODNAME,
};

static const struct watchdog_info qcom_wdt_pt_info = {
	.options	= WDIOF_KEEPALIVEPING
			| WDIOF_MAGICCLOSE
			| WDIOF_SETTIMEOUT
			| WDIOF_PRETIMEOUT
			| WDIOF_CARDRESET,
	.identity	= KBUILD_MODNAME,
};

static void qcom_clk_disable_unprepare(void *data)
{
	clk_disable_unprepare(data);
}

static const struct qcom_wdt_match_data match_data_apcs_tmr = {
	.offset = reg_offset_data_apcs_tmr,
	.pretimeout = false,
};

static const struct qcom_wdt_match_data match_data_kpss = {
	.offset = reg_offset_data_kpss,
	.pretimeout = true,
};

static int qcom_wdt_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct qcom_wdt *wdt;
	struct resource *res;
	struct device_node *np = dev->of_node;
	const struct qcom_wdt_match_data *data;
	u32 percpu_offset;
	int irq, ret;
	struct clk *clk;

	data = of_device_get_match_data(dev);
	if (!data) {
		dev_err(dev, "Unsupported QCOM WDT module\n");
		return -ENODEV;
	}

	wdt = devm_kzalloc(dev, sizeof(*wdt), GFP_KERNEL);
	if (!wdt)
		return -ENOMEM;

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res)
		return -ENOMEM;

	/* We use CPU0's DGT for the watchdog */
	if (of_property_read_u32(np, "cpu-offset", &percpu_offset))
		percpu_offset = 0;

	res->start += percpu_offset;
	res->end += percpu_offset;

	wdt->base = devm_ioremap_resource(dev, res);
	if (IS_ERR(wdt->base))
		return PTR_ERR(wdt->base);

	clk = devm_clk_get(dev, NULL);
	if (IS_ERR(clk)) {
		dev_err(dev, "failed to get input clock\n");
		return PTR_ERR(clk);
	}

	ret = clk_prepare_enable(clk);
	if (ret) {
		dev_err(dev, "failed to setup clock\n");
		return ret;
	}
	ret = devm_add_action_or_reset(dev, qcom_clk_disable_unprepare, clk);
	if (ret)
		return ret;

	/*
	 * We use the clock rate to calculate the max timeout, so ensure it's
	 * not zero to avoid a divide-by-zero exception.
	 *
	 * WATCHDOG_CORE assumes units of seconds, if the WDT is clocked such
	 * that it would bite before a second elapses it's usefulness is
	 * limited.  Bail if this is the case.
	 */
	wdt->rate = clk_get_rate(clk);
	if (wdt->rate == 0 ||
	    wdt->rate > 0x10000000U) {
		dev_err(dev, "invalid clock rate\n");
		return -EINVAL;
	}

	/* check if there is pretimeout support */
	irq = platform_get_irq_optional(pdev, 0);
	if (data->pretimeout && irq > 0) {
		ret = devm_request_irq(dev, irq, qcom_wdt_isr, 0,
				       "wdt_bark", &wdt->wdd);
		if (ret)
			return ret;

		wdt->wdd.info = &qcom_wdt_pt_info;
		wdt->wdd.pretimeout = 1;
	} else {
		if (irq == -EPROBE_DEFER)
			return -EPROBE_DEFER;

		wdt->wdd.info = &qcom_wdt_info;
	}

	wdt->wdd.ops = &qcom_wdt_ops;
	wdt->wdd.min_timeout = 1;
	wdt->wdd.max_timeout = 0x10000000U / wdt->rate;
	wdt->wdd.parent = dev;
	wdt->layout = data->offset;

	if (readl(wdt_addr(wdt, WDT_STS)) & 1)
		wdt->wdd.bootstatus = WDIOF_CARDRESET;

	/*
	 * If 'timeout-sec' unspecified in devicetree, assume a 30 second
	 * default, unless the max timeout is less than 30 seconds, then use
	 * the max instead.
	 */
	wdt->wdd.timeout = min(wdt->wdd.max_timeout, 30U);
	watchdog_init_timeout(&wdt->wdd, 0, dev);

	/*
	 * If WDT is already running, call WDT start which
	 * will stop the WDT, set timeouts as bootloader
	 * might use different ones and set running bit
	 * to inform the WDT subsystem to ping the WDT
	 */
	if (qcom_wdt_is_running(&wdt->wdd)) {
		qcom_wdt_start(&wdt->wdd);
		set_bit(WDOG_HW_RUNNING, &wdt->wdd.status);
	}

	ret = devm_watchdog_register_device(dev, &wdt->wdd);
	if (ret)
		return ret;

	platform_set_drvdata(pdev, wdt);
	ret = v500_recovery_register(dev, wdt, res);
	if (ret)
		dev_warn(dev, "V500 recovery watchdog unavailable: %d\n", ret);

	return 0;
}

static int __maybe_unused qcom_wdt_suspend(struct device *dev)
{
	struct qcom_wdt *wdt = dev_get_drvdata(dev);

	if (watchdog_active(&wdt->wdd))
		qcom_wdt_stop(&wdt->wdd);

	return 0;
}

static int __maybe_unused qcom_wdt_resume(struct device *dev)
{
	struct qcom_wdt *wdt = dev_get_drvdata(dev);

	if (watchdog_active(&wdt->wdd))
		qcom_wdt_start(&wdt->wdd);

	return 0;
}

static const struct dev_pm_ops qcom_wdt_pm_ops = {
	SET_LATE_SYSTEM_SLEEP_PM_OPS(qcom_wdt_suspend, qcom_wdt_resume)
};

static const struct of_device_id qcom_wdt_of_table[] = {
	{ .compatible = "qcom,kpss-timer", .data = &match_data_apcs_tmr },
	{ .compatible = "qcom,scss-timer", .data = &match_data_apcs_tmr },
	{ .compatible = "qcom,kpss-wdt", .data = &match_data_kpss },
	{ },
};
MODULE_DEVICE_TABLE(of, qcom_wdt_of_table);

static struct platform_driver qcom_watchdog_driver = {
	.probe	= qcom_wdt_probe,
	.driver	= {
		.name		= KBUILD_MODNAME,
		.of_match_table	= qcom_wdt_of_table,
		.pm		= &qcom_wdt_pm_ops,
	},
};
module_platform_driver(qcom_watchdog_driver);

MODULE_DESCRIPTION("QCOM KPSS Watchdog Driver");
MODULE_LICENSE("GPL v2");
