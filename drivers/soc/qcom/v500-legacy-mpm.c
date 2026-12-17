// SPDX-License-Identifier: GPL-2.0-only
#define pr_fmt(fmt) "v500 legacy MPM: " fmt

#include <linux/alarmtimer.h>
#include <linux/cpu.h>
#include <linux/delay.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/irq.h>
#include <linux/irqdomain.h>
#include <linux/irqdesc.h>
#include <linux/mfd/syscon.h>
#include <linux/of_address.h>
#include <linux/of_irq.h>
#include <linux/pm_wakeup.h>
#include <linux/regmap.h>
#include <linux/rtc.h>
#include <linux/suspend.h>
#include <linux/syscore_ops.h>
#include <linux/timekeeping.h>
#include <dt-bindings/interrupt-controller/arm-gic.h>
#include <soc/qcom/v500-legacy-mpm.h>
#include <trace/events/power.h>

/* APQ8064's RPM mailbox has two 32-bit banks and no vMPM timer words. */
#define MPM_RPM_PHYS		0x00108000
#define MPM_GCC_PHYS		0x02011000
#define MPM_REQ_BASE		0x9d8
#define MPM_STATUS_BASE		0xdd8
#define MPM_STATUS_PENDING	0xdf8
#define MPM_IPC_OFFSET		0x008
#define MPM_IPC_BIT		BIT(1)
#define MPM_BANKS		2
#define MPM_PINS		64
#define MPM_RTC_MARGIN_SEC	3

/* Values from the APQ8064 legacy wake map and the 6.1 V500 DT. */
#define MPM_PIN_PM8921		5	/* GPIO74, RTC, power and VBUS */
#define MPM_PIN_PM8821		7	/* GPIO76 */
#define MPM_PIN_HALL		11	/* GPIO7, cover */
#define MPM_PIN_TOUCH		55	/* GPIO6, maXTouch */
#define MPM_PIN_CODEC		41	/* GPIO42, WCD9xxx */
#define MPM_PIN_HEADSET		48	/* GPIO38, MAX1462x */
#define MPM_PIN_USB1		25	/* GIC SPI 100, HSUSB */
#define MPM_TLMM_SUMMARY_SPI	16
#define MPM_RPM_HIGH_SPI	19
#define MPM_RPM_MEDIUM_SPI	20	/* Legacy MPM-to-AP signal */
#define MPM_RPM_LOW_SPI		21
#define MPM_RPM_WAKE_SPI	22

#include "v500-mpm-hsfs-routes.h"
#include "v500-mpm-pending-retire.h"

enum mpm_word {
	MPM_ENABLE,
	MPM_DETECT,
	MPM_POLARITY,
	MPM_CLEAR,
};

enum mpm_mode {
	MPM_OFF,
	MPM_CHECK,
	MPM_ARM,
};

struct mpm_request {
	u32 words[MPM_CLEAR][MPM_BANKS];
};

struct mpm_plan {
	struct mpm_request request;
	unsigned int edge_irqs[MPM_PINS];
};

struct mpm_status_sample {
	struct mpm_request request;
	struct mpm_request mirror;
	u32 clear[MPM_BANKS];
	u32 pending[MPM_BANKS];
};

#include "v500-mpm-hsfs-rtc.h"

struct mpm_resume_witness {
	unsigned int pmic_irq, summary_irq;
	int audit;
	bool enabled, after_audit;
};

struct mpm_data {
	void __iomem *base;
	struct regmap *ipc;
	struct device_node *gic;
	struct device_node *tlmm;
	struct device_node *pm8921;
	struct device_node *pm8821;
	struct mpm_request previous;
	struct mpm_request target;
	struct mpm_pending_handoff handoff;
	struct mpm_plan plan;
	struct mpm_resume_witness witness;
	u32 pending[MPM_BANKS];
	u64 rtc_deadline;
	unsigned int rtc_irq;
	bool armed;
	bool failed;
	bool status_inspect;
	bool hsfs_preflight;
	bool hsfs_live;
	enum mpm_hsfs_pm8821_path hsfs_pm8821_path;
	unsigned int hsfs_pm8821_irq;
};

static enum mpm_mode configured_mode __ro_after_init;
static struct mpm_data mpm;

static int __init mpm_setup(char *arg)
{
	if (!strcmp(arg, "check"))
		configured_mode = MPM_CHECK;
	else if (!strcmp(arg, "arm"))
		configured_mode = MPM_ARM;
	else
		pr_warn("expected check or arm\n");
	return 1;
}
__setup("v500.legacy_mpm=", mpm_setup);

static void __iomem *mpm_request_word(enum mpm_word word, unsigned int bank)
{
	return mpm.base + MPM_REQ_BASE + (word * MPM_BANKS + bank) * sizeof(u32);
}

static u32 mpm_read_pending(unsigned int bank)
{
	return readl_relaxed(mpm.base + MPM_STATUS_PENDING + bank * sizeof(u32));
}

static void mpm_read_request(struct mpm_request *request)
{
	unsigned int word, bank;

	for (word = MPM_ENABLE; word < MPM_CLEAR; word++)
		for (bank = 0; bank < MPM_BANKS; bank++)
			request->words[word][bank] = readl_relaxed(mpm_request_word(word, bank));
}

/*
 * On the V500 RPM image pinned for this diagnostic, 0x39224 processes an
 * AP request bank and copies the three words to its shared status bank.
 * The firmware can copy a word even when the hardware pin is unavailable.
 * The mirror shows firmware bookkeeping, not the pin state.
 */
static void mpm_read_status_sample(struct mpm_status_sample *sample)
{
	unsigned int word, bank;

	for (word = MPM_ENABLE; word < MPM_CLEAR; word++) {
		for (bank = 0; bank < MPM_BANKS; bank++) {
			unsigned int offset = (word * MPM_BANKS + bank) * sizeof(u32);

			sample->request.words[word][bank] =
				readl(mpm_request_word(word, bank));
			sample->mirror.words[word][bank] =
				readl(mpm.base + MPM_STATUS_BASE + offset);
		}
	}
	for (bank = 0; bank < MPM_BANKS; bank++) {
		sample->clear[bank] = readl(mpm_request_word(MPM_CLEAR, bank));
		sample->pending[bank] = readl(mpm.base + MPM_STATUS_PENDING +
					      bank * sizeof(u32));
	}
}

static void mpm_log_status_sample(unsigned int number,
				  const struct mpm_status_sample *sample)
{
	const struct mpm_request *req = &sample->request;
	const struct mpm_request *mirror = &sample->mirror;

	pr_info("status sample=%u req_enable=%08x/%08x req_detect=%08x/%08x "
		"req_polarity=%08x/%08x mirror_enable=%08x/%08x "
		"mirror_detect=%08x/%08x mirror_polarity=%08x/%08x "
		"clear=%08x/%08x pending=%08x/%08x\n", number,
		req->words[MPM_ENABLE][0], req->words[MPM_ENABLE][1],
		req->words[MPM_DETECT][0], req->words[MPM_DETECT][1],
		req->words[MPM_POLARITY][0], req->words[MPM_POLARITY][1],
		mirror->words[MPM_ENABLE][0], mirror->words[MPM_ENABLE][1],
		mirror->words[MPM_DETECT][0], mirror->words[MPM_DETECT][1],
		mirror->words[MPM_POLARITY][0], mirror->words[MPM_POLARITY][1],
		sample->clear[0], sample->clear[1],
		sample->pending[0], sample->pending[1]);
}

static int mpm_inspect_status(void)
{
	struct mpm_status_sample first, second;
	bool stable, quiet, exact;
	int ret = 0;

	mpm_read_status_sample(&first);
	mpm_read_status_sample(&second);
	stable = !memcmp(&first, &second, sizeof(first));
	quiet = !(first.request.words[MPM_ENABLE][0] ||
		  first.request.words[MPM_ENABLE][1] ||
		  first.mirror.words[MPM_ENABLE][0] ||
		  first.mirror.words[MPM_ENABLE][1] ||
		  first.clear[0] || first.clear[1] ||
		  first.pending[0] || first.pending[1]);
	exact = !memcmp(&first.request, &first.mirror, sizeof(first.request));
	if (!stable)
		ret = -EAGAIN;
	else if (!quiet)
		ret = -EBUSY;
	else if (!exact)
		ret = -EIO;
	mpm_log_status_sample(1, &first);
	mpm_log_status_sample(2, &second);
	pr_info("status inspection stable=%u first_quiet=%u first_exact=%u result=%d\n",
		stable, quiet, exact, ret);
	return ret;
}

static int mpm_read_native_state(unsigned int irq, enum irqchip_irq_state state)
{
	bool value;
	int ret;

	ret = irq_get_irqchip_state(irq, state, &value);
	return ret ? ret : value;
}

static bool mpm_witness_irq(unsigned int irq, struct device_node *node,
			     irq_hw_number_t hwirq, unsigned int type)
{
	struct irq_data *data = irq_get_irq_data(irq);

	return data && data->domain && irq_domain_get_of_node(data->domain) == node &&
	       irqd_to_hwirq(data) == hwirq && irqd_get_trigger_type(data) == type;
}

/*
 * syscore_resume traces its exit after all syscore operations and before the
 * generic suspend path enables local interrupts. A preceding V500 audit
 * marks the sole matching trace callback; the normal path registers none.
 */
static void mpm_trace_native_resume(void *unused, const char *action, int val, bool start)
{
	struct mpm_pending_handoff handoff = {0};
	struct mpm_pending_retirement retirement;
	struct mpm_status_sample mailbox;
	struct irq_data *gpio, *rtc;
	int pmic_pending, pmic_masked, pmic_level, gic_pending, gic_masked;
	unsigned int pmic = mpm.witness.pmic_irq, summary = mpm.witness.summary_irq;
	bool gpio_armed, rtc_armed, native_ready;
	int ret;

	if (start || val || !mpm.witness.after_audit || strcmp(action, "syscore_resume"))
		return;
	mpm.witness.after_audit = false;
	if (!irqs_disabled() || smp_processor_id() != 0 || num_online_cpus() != 1)
		return;
	if (!mpm_witness_irq(pmic, mpm.tlmm, 74, IRQ_TYPE_LEVEL_LOW) ||
	    !mpm_witness_irq(summary, mpm.gic, 32 + MPM_TLMM_SUMMARY_SPI, IRQ_TYPE_LEVEL_HIGH)) {
		pr_info("HSFS native post-syscore invalid native IRQ mapping pmic=%u summary=%u\n",
			pmic, summary);
		return;
	}

	pmic_pending = mpm_read_native_state(pmic, IRQCHIP_STATE_PENDING);
	pmic_masked = mpm_read_native_state(pmic, IRQCHIP_STATE_MASKED);
	pmic_level = mpm_read_native_state(pmic, IRQCHIP_STATE_LINE_LEVEL);
	gic_pending = mpm_read_native_state(summary, IRQCHIP_STATE_PENDING);
	gic_masked = mpm_read_native_state(summary, IRQCHIP_STATE_MASKED);
	gpio = irq_get_irq_data(pmic);
	rtc = irq_get_irq_data(mpm.rtc_irq);
	gpio_armed = gpio && irqd_is_wakeup_armed(gpio);
	rtc_armed = rtc && irqd_is_wakeup_armed(rtc);
	native_ready = gpio_armed && rtc_armed && pmic_masked == 0 && gic_masked == 0 &&
		       pmic_pending >= 0 && pmic_level >= 0 && gic_pending >= 0;
	mpm_read_status_sample(&mailbox);
	pr_info("HSFS native post-syscore cpu=0 irqs_disabled=1 online=1 audit=%d pmic_irq=%u pending=%d masked=%d level=%d armed=%u summary_irq=%u pending=%d masked=%d rtc_irq=%u armed=%u native_ready=%u\n",
		mpm.witness.audit, pmic, pmic_pending, pmic_masked, pmic_level, gpio_armed,
		summary, gic_pending, gic_masked, mpm.rtc_irq, rtc_armed, native_ready);
	mpm_log_status_sample(3, &mailbox);

	handoff.after_syscore = true;
	handoff.local_irqs_disabled = true;
	handoff.clear_empty = !(mailbox.clear[0] || mailbox.clear[1]);
	if (native_ready)
		handoff.native_ready[0] = BIT(MPM_PIN_PM8921);
	/* There was no arm or disarm in this read-only boot. */
	ret = mpm_pending_retire(&handoff, &retirement);
	pr_info("HSFS PENDING retirement shadow clear=%08x/%08x result=%d\n",
		retirement.clear[0], retirement.clear[1], ret);
}

static int mpm_write_request(const struct mpm_request *request)
{
	struct mpm_request written;
	unsigned int word, bank;
	int ret;

	/* Match the legacy sequence including the two write-to-clear words. */
	for (bank = 0; bank < MPM_BANKS; bank++) {
		for (word = MPM_ENABLE; word < MPM_CLEAR; word++)
			writel_relaxed(request->words[word][bank], mpm_request_word(word, bank));
		writel_relaxed(U32_MAX, mpm_request_word(MPM_CLEAR, bank));
	}

	/* Stage the complete request before the RPM doorbell. */
	wmb();
	ret = regmap_write(mpm.ipc, MPM_IPC_OFFSET, MPM_IPC_BIT);
	mb();
	if (ret)
		return ret;

	/* Legacy MPM has no programming ACK. This checks the mailbox only. */
	mpm_read_request(&written);
	return memcmp(request, &written, sizeof(written)) ? -EIO : 0;
}

static irqreturn_t mpm_ipc_irq(int irq, void *data)
{
	return IRQ_HANDLED;
}

/*
 * The V500 RPM AP handler copies DETECT/POLARITY before ENABLE, then removes
 * just the requested CLEAR bits from AP PENDING and consumes the CLEAR word.
 * Only bank 0 belongs to this transaction. Arm and restore never write CLEAR.
 */
static int mpm_hsfs_commit(const struct mpm_request *target, u32 clear,
			   struct mpm_status_sample *sample)
{
	unsigned int word, poll;
	int ret;

	if (clear) {
		if (clear != BIT(MPM_PIN_PM8921))
			return -EINVAL;
		writel_relaxed(clear, mpm_request_word(MPM_CLEAR, 0));
	} else {
		for (word = MPM_DETECT; word <= MPM_POLARITY; word++)
			writel_relaxed(target->words[word][0], mpm_request_word(word, 0));
		writel_relaxed(target->words[MPM_ENABLE][0], mpm_request_word(MPM_ENABLE, 0));
	}
	wmb();
	ret = regmap_write(mpm.ipc, MPM_IPC_OFFSET, MPM_IPC_BIT);
	if (ret)
		return ret;
	for (poll = 0; poll < 2500; poll++) {
		mpm_read_status_sample(sample);
		if (mpm_hsfs_matches(sample, target))
			return 0;
		udelay(2);
	}
	return -ETIMEDOUT;
}

static int mpm_hsfs_apply(bool program)
{
	struct mpm_status_sample sample;
	struct mpm_pending_handoff *handoff = &mpm.handoff;
	int ret;

	mpm_read_status_sample(&sample);
	ret = mpm_hsfs_rtc_target(&sample, &mpm.plan.request, &mpm.target);
	pr_info("HSFS wake plan enable=%08x/%08x pending=%08x/%08x program=%u result=%d\n",
		mpm.plan.request.words[MPM_ENABLE][0], mpm.plan.request.words[MPM_ENABLE][1],
		sample.pending[0], sample.pending[1], program, ret);
	if (ret || !program)
		return ret;

	mpm.previous = sample.request;
	memset(handoff, 0, sizeof(*handoff));
	memcpy(handoff->initial, sample.pending, sizeof(handoff->initial));
	handoff->armed[0] = BIT(MPM_PIN_PM8921);
	handoff->qualified[0] = BIT(MPM_PIN_PM8921);
	/* Also unwind a partial arm whose firmware mirror never arrived. */
	mpm.armed = true;
	ret = mpm_hsfs_commit(&mpm.target, 0, &sample);
	if (ret) {
		mpm.failed = true;
		pr_err("HSFS arm confirmation failed: %d\n", ret);
		return ret;
	}
	handoff->arm_confirmed = true;
	return v500_legacy_mpm_hsfs_ready();
}

/* IRQs are still off here. A level PM8921 child remains latched at the PMIC. */
static void mpm_hsfs_native_resume(void)
{
	struct mpm_pending_handoff *handoff = &mpm.handoff;
	struct mpm_pending_retirement retire = {};
	struct mpm_status_sample sample;
	struct irq_data *pmic_data, *rtc_data;
	unsigned int pmic = mpm.witness.pmic_irq, summary = mpm.witness.summary_irq;
	int masked, pending, level, summary_masked, ret;

	if (!mpm.hsfs_live || !mpm.armed)
		return;

	mpm_read_status_sample(&sample);
	handoff->before_disarm[0] |= sample.pending[0];
	handoff->before_disarm[1] |= sample.pending[1];
	handoff->after_syscore = true; /* GIC syscore operations registered at boot. */
	handoff->local_irqs_disabled = irqs_disabled();
	pmic_data = irq_get_irq_data(pmic);
	rtc_data = irq_get_irq_data(mpm.rtc_irq);
	masked = mpm_read_native_state(pmic, IRQCHIP_STATE_MASKED);
	summary_masked = mpm_read_native_state(summary, IRQCHIP_STATE_MASKED);
	if (handoff->local_irqs_disabled && num_online_cpus() == 1 && smp_processor_id() == 0 &&
	    mpm_witness_irq(pmic, mpm.tlmm, 74, IRQ_TYPE_LEVEL_LOW) &&
	    mpm_witness_irq(summary, mpm.gic, 32 + MPM_TLMM_SUMMARY_SPI, IRQ_TYPE_LEVEL_HIGH) &&
	    pmic_data && irqd_is_wakeup_armed(pmic_data) &&
	    rtc_data && irqd_is_wakeup_armed(rtc_data) && !masked && !summary_masked)
		handoff->native_ready[0] = BIT(MPM_PIN_PM8921);

	/* Native TLMM capture is enabled before releasing the MPM route. */
	ret = mpm_hsfs_commit(&mpm.previous, 0, &sample);
	handoff->disarm_confirmed = !ret;
	mpm.armed = false;
	mpm_read_status_sample(&sample);
	memcpy(handoff->after_disarm, sample.pending, sizeof(handoff->after_disarm));
	handoff->clear_empty = !(sample.clear[0] || sample.clear[1]);
	pending = mpm_read_native_state(pmic, IRQCHIP_STATE_PENDING);
	level = mpm_read_native_state(pmic, IRQCHIP_STATE_LINE_LEVEL);
	if (handoff->native_ready[0] && (pending == 1 || level == 0))
		handoff->native_accepted[0] = BIT(MPM_PIN_PM8921);
	if (!ret)
		ret = mpm_pending_retire(handoff, &retire);
	if (!ret && retire.clear[0]) {
		/* One targeted request; never retry a bit that may have relatched. */
		ret = mpm_hsfs_commit(&mpm.previous, retire.clear[0], &sample);
		if (!ret)
			ret = mpm_pending_retire_confirm(&retire, sample.pending,
							 !(sample.clear[0] || sample.clear[1]));
	}
	if (ret) {
		mpm.failed = true;
		pm_system_wakeup();
	}
	pr_info("HSFS handoff arm=%u disarm=%u before=%08x/%08x after=%08x/%08x native_ready=%08x native_accepted=%08x tlmm_pending=%d level=%d clear=%08x final=%08x/%08x result=%d\n",
		handoff->arm_confirmed, handoff->disarm_confirmed,
		handoff->before_disarm[0], handoff->before_disarm[1],
		handoff->after_disarm[0], handoff->after_disarm[1],
		handoff->native_ready[0], handoff->native_accepted[0], pending, level,
		retire.clear[0], sample.pending[0], sample.pending[1], ret);
}

static struct syscore_ops mpm_hsfs_syscore = {
	.resume = mpm_hsfs_native_resume,
};

static int __init mpm_parse_ipc(struct device_node *rpm)
{
	struct of_phandle_args ipc;
	struct resource resource;
	int ret;

	ret = of_parse_phandle_with_fixed_args(rpm, "qcom,ipc", 2, 0, &ipc);
	if (ret)
		return ret;
	ret = of_address_to_resource(ipc.np, 0, &resource);
	if (!ret && (resource.start != MPM_GCC_PHYS ||
		     ipc.args[0] != MPM_IPC_OFFSET || ipc.args[1] != 2))
		ret = -EINVAL;
	if (!ret) {
		mpm.ipc = syscon_node_to_regmap(ipc.np);
		ret = PTR_ERR_OR_ZERO(mpm.ipc);
	}
	of_node_put(ipc.np);
	return ret;
}

static int __init mpm_validate_pmic(struct device_node *pmic, unsigned int gpio)
{
	struct of_phandle_args parent;
	int ret;

	ret = of_irq_parse_one(pmic, 0, &parent);
	if (ret)
		return ret;
	if (parent.np != mpm.tlmm || parent.args_count != 2 ||
	    parent.args[0] != gpio || parent.args[1] != IRQ_TYPE_LEVEL_LOW)
		ret = -EINVAL;
	of_node_put(parent.np);
	return ret;
}

static int __init mpm_identify_hsfs_pm8821(void)
{
	struct of_phandle_args parent;
	enum mpm_hsfs_domain domain = MPM_HSFS_UNKNOWN;
	unsigned int hwirq = 0, trigger = IRQ_TYPE_NONE;
	int ret;

	ret = of_irq_parse_one(mpm.pm8821, 0, &parent);
	if (ret)
		return ret;

	if (parent.np == mpm.gic && parent.args_count == 3 &&
	    parent.args[0] == GIC_SPI) {
		domain = MPM_HSFS_GIC;
		hwirq = 32 + parent.args[1];
		trigger = parent.args[2];
	} else if (parent.np == mpm.tlmm && parent.args_count == 2) {
		domain = MPM_HSFS_TLMM;
		hwirq = parent.args[0];
		trigger = parent.args[1];
	}
	mpm.hsfs_pm8821_path = mpm_hsfs_pm8821_path(domain, hwirq, trigger);
	pr_info("HSFS PM8821 parent=%pOF domain=%u hwirq=%u trigger=%#x path=%u (legacy GIC SPI15/high path=%u)\n",
		parent.np, domain, hwirq, trigger, mpm.hsfs_pm8821_path,
		MPM_HSFS_PM8821_GIC_SPI15_HIGH);
	of_node_put(parent.np);

	return mpm.hsfs_pm8821_path == MPM_HSFS_PM8821_UNKNOWN ? -EINVAL : 0;
}

static int __init mpm_init(void)
{
	struct device_node *root, *rpm;
	struct of_phandle_args ack_irq;
	struct resource resource;
	unsigned int irq;
	int ret;

	if (!of_machine_is_compatible("lg,v500"))
		return 0;

	root = of_find_node_by_path("/");
	mpm.status_inspect = of_property_read_bool(root, "lge,v500-platform-mpm-status-inspect");
	mpm.hsfs_live = of_property_read_bool(root, "lge,v500-platform-hsfs-wake");
	mpm.hsfs_preflight = mpm.hsfs_live ||
			     of_property_read_bool(root, "lge,v500-platform-hsfs-wake-preflight");
	mpm.witness.enabled = of_property_read_bool(root, "lge,v500-platform-mpm-resume-witness");
	if (mpm.witness.enabled &&
	    (!mpm.hsfs_preflight || !of_property_read_bool(root, "lge,v500-platform-wake-audit") ||
	     of_property_read_bool(root, "lge,v500-platform-suspend-sequence") ||
	     of_property_read_bool(root, "lge,v500-platform-suspend-gdhs") ||
	     of_property_read_bool(root, "lge,v500-platform-hsfs-register-probe") ||
	     of_property_read_bool(root, "lge,v500-mpm-ram-mirror-test"))) {
		of_node_put(root);
		return -EINVAL;
	}
	of_node_put(root);
	if (mpm.hsfs_live && (configured_mode != MPM_ARM || mpm.witness.enabled))
		return -EINVAL;
	if (mpm.hsfs_preflight && !mpm.hsfs_live &&
	    (!mpm.status_inspect || configured_mode != MPM_CHECK))
		return -EINVAL;
	if (mpm.status_inspect && configured_mode != MPM_CHECK)
		return -EINVAL;
	if (!configured_mode)
		return 0;

	rpm = of_find_compatible_node(NULL, NULL, "qcom,rpm-apq8064");
	if (!rpm)
		return -ENODEV;

	ret = of_address_to_resource(rpm, 0, &resource);
	if (ret)
		goto put_rpm;
	if (resource.start != MPM_RPM_PHYS ||
	    resource_size(&resource) < MPM_STATUS_PENDING + MPM_BANKS * sizeof(u32)) {
		ret = -EINVAL;
		goto put_rpm;
	}

	ret = mpm_parse_ipc(rpm);
	if (ret)
		goto put_rpm;

	ret = of_irq_parse_one(rpm, 0, &ack_irq);
	if (ret)
		goto put_rpm;
	mpm.gic = ack_irq.np;
	if (!of_device_is_compatible(mpm.gic, "qcom,msm-qgic2") ||
	    ack_irq.args_count != 3 || ack_irq.args[0] != GIC_SPI ||
	    ack_irq.args[1] != MPM_RPM_HIGH_SPI) {
		ret = -EINVAL;
		goto cleanup;
	}

	mpm.tlmm = of_find_compatible_node(NULL, NULL, "qcom,apq8064-pinctrl");
	mpm.pm8921 = of_find_compatible_node(NULL, NULL, "qcom,pm8921");
	mpm.pm8821 = of_find_compatible_node(NULL, NULL, "qcom,pm8821");
	if (!mpm.tlmm || !mpm.pm8921 || !mpm.pm8821 ||
	    mpm_validate_pmic(mpm.pm8921, 74) ||
	    (mpm.hsfs_preflight ? mpm_identify_hsfs_pm8821() : mpm_validate_pmic(mpm.pm8821, 76))) {
		ret = -EINVAL;
		goto cleanup;
	}

	mpm.base = of_iomap(rpm, 0);
	if (!mpm.base) {
		ret = -ENOMEM;
		goto cleanup;
	}

	if (configured_mode == MPM_ARM) {
		ack_irq.args[1] = MPM_RPM_MEDIUM_SPI;
		ack_irq.args[2] = IRQ_TYPE_EDGE_RISING;
		irq = irq_create_of_mapping(&ack_irq);
		if (!irq) {
			ret = -ENXIO;
			goto cleanup;
		}
		ret = request_irq(irq, mpm_ipc_irq, IRQF_TRIGGER_RISING,
				  "v500-legacy-mpm", &mpm);
		if (ret)
			goto cleanup;
		ret = enable_irq_wake(irq);
		if (ret) {
			free_irq(irq, &mpm);
			goto cleanup;
		}
	}

	if (mpm.witness.enabled) {
		ret = register_trace_suspend_resume(mpm_trace_native_resume, NULL);
		if (ret)
			goto cleanup;
	}
	if (mpm.hsfs_live)
		register_syscore_ops(&mpm_hsfs_syscore);

	pr_info("legacy mailbox ready for %s\n",
		configured_mode == MPM_ARM ? "arming" : "read-only checks");
	of_node_put(rpm);
	return 0;

cleanup:
	if (mpm.base) {
		iounmap(mpm.base);
		mpm.base = NULL;
	}
	of_node_put(mpm.gic);
	of_node_put(mpm.tlmm);
	of_node_put(mpm.pm8921);
	of_node_put(mpm.pm8821);
put_rpm:
	of_node_put(rpm);
	return ret;
}
late_initcall(mpm_init);

/*
 * Call after dpm_suspend() has programmed the PM8921 hardware alarm, before
 * local IRQs are disabled. The old RPM timed trigger is a separate resource,
 * so this validates the actual always-on wake alarm without writing a timer.
 */
int v500_legacy_mpm_prepare(void)
{
	struct rtc_device *rtc;
	struct rtc_wkalrm alarm = {};
	struct rtc_time now;
	time64_t delay;
	int irq, ret;

	if (!mpm.base || mpm.failed)
		return -EOPNOTSUPP;

	mpm.rtc_deadline = 0;
	mpm.rtc_irq = 0;
	mpm.witness.after_audit = false;
	if (mpm.witness.enabled || mpm.hsfs_live) {
		irq = of_irq_get(mpm.pm8921, 0);
		if (irq <= 0)
			return irq ? irq : -ENODEV;
		mpm.witness.pmic_irq = irq;
		irq = of_irq_get(mpm.tlmm, 0);
		if (irq <= 0)
			return irq ? irq : -ENODEV;
		mpm.witness.summary_irq = irq;
	}
	if (mpm.hsfs_preflight && mpm.hsfs_pm8821_path == MPM_HSFS_PM8821_GIC_SPI15_HIGH) {
		irq = of_irq_get(mpm.pm8821, 0);
		if (irq <= 0)
			return irq ? irq : -ENODEV;
		mpm.hsfs_pm8821_irq = irq;
	}
	rtc = alarmtimer_get_rtcdev();
	if (!rtc || !rtc->dev.parent ||
	    !of_device_is_compatible(rtc->dev.parent->of_node, "qcom,pm8921-rtc"))
		return -ENODEV;

	irq = of_irq_get(rtc->dev.parent->of_node, 0);
	if (irq <= 0)
		return irq ? irq : -ENXIO;
	ret = __rtc_read_alarm(rtc, &alarm);
	if (ret)
		return ret;
	ret = rtc_read_time(rtc, &now);
	if (ret)
		return ret;

	delay = rtc_tm_to_time64(&alarm.time) - rtc_tm_to_time64(&now);
	pr_info("PM8921 alarm irq=%d enabled=%u delay_s=%lld\n",
		irq, alarm.enabled, (long long)delay);
	if (!alarm.enabled || delay < MPM_RTC_MARGIN_SEC + 1)
		return -ETIME;

	mpm.rtc_irq = irq;
	mpm.rtc_deadline = ktime_get_boot_fast_ns() + (delay - 1) * NSEC_PER_SEC;
	return 0;
}

static int mpm_pin_for_gpio(irq_hw_number_t gpio)
{
	switch (gpio) {
	case 6:
		return MPM_PIN_TOUCH;
	case 7:
		return MPM_PIN_HALL;
	case 38:
		return MPM_PIN_HEADSET;
	case 42:
		return MPM_PIN_CODEC;
	case 74:
		return MPM_PIN_PM8921;
	case 76:
		return MPM_PIN_PM8821;
	default:
		return -ENOENT;
	}
}

static int mpm_pin_for_gic(irq_hw_number_t hwirq)
{
	/* GIC hardware numbers include the 32 SGI/PPI positions. */
	switch (hwirq) {
	case 32 + MPM_TLMM_SUMMARY_SPI:
	case 32 + MPM_RPM_HIGH_SPI:
	case 32 + MPM_RPM_MEDIUM_SPI:
	case 32 + MPM_RPM_LOW_SPI:
	case 32 + MPM_RPM_WAKE_SPI:
		return 0;
	case 32 + 100:
		return MPM_PIN_USB1;
	default:
		return -ENOENT;
	}
}

static int mpm_hsfs_check_irq(unsigned int pin, struct irq_data *data)
{
	unsigned int legacy_type = pin < MPM_PINS ? mpm_hsfs_routes[pin].trigger : 0;
	struct device_node *node = irq_domain_get_of_node(data->domain);
	enum mpm_hsfs_domain domain = MPM_HSFS_UNKNOWN;
	unsigned int type = irqd_get_trigger_type(data);
	bool level;
	int ret;

	if (node == mpm.tlmm)
		domain = MPM_HSFS_TLMM;
	else if (node == mpm.gic)
		domain = MPM_HSFS_GIC;

	ret = mpm_hsfs_validate_route(pin, domain, irqd_to_hwirq(data), type);
	pr_info("HSFS route pin=%u irq=%u domain=%u hwirq=%lu trigger=%#x legacy=%#x result=%d\n",
		pin, data->irq, domain, irqd_to_hwirq(data), type, legacy_type, ret);
	if (ret)
		return ret;

	/* Resolve the exact live Linux descriptor, not a nested child alias. */
	if (data != irq_get_irq_data(data->irq) || !irq_has_action(data->irq) ||
	    !irqd_is_wakeup_armed(data))
		return -EHOSTDOWN;
	if (type & IRQ_TYPE_EDGE_BOTH)
		return irq_pm_check_latched_wake(data->irq);
	if (domain != MPM_HSFS_TLMM)
		return -EOPNOTSUPP; /* No independent GIC pin-level witness. */

	ret = irq_get_irqchip_state(data->irq, IRQCHIP_STATE_LINE_LEVEL, &level);
	if (ret)
		return ret;
	if (level == (type == IRQ_TYPE_LEVEL_HIGH))
		return -EBUSY;
	return 0;
}

static int mpm_select_pin(struct mpm_plan *plan, unsigned int pin,
			  struct irq_data *data, int *pending_state)
{
	unsigned int bank = pin / 32;
	u32 mask = BIT(pin % 32);
	unsigned int irq = data->irq;
	unsigned int type = irqd_get_trigger_type(data);
	bool pending;
	int ret;

	if (mpm.hsfs_preflight) {
		ret = mpm_hsfs_check_irq(pin, data);
		if (ret)
			return ret;
	}

	/* The legacy detect/polarity pair encodes only one edge per pin. */
	switch (type) {
	case IRQ_TYPE_EDGE_RISING:
	case IRQ_TYPE_EDGE_FALLING:
		plan->request.words[MPM_DETECT][bank] |= mask;
		plan->edge_irqs[pin] = irq;
		break;
	case IRQ_TYPE_LEVEL_HIGH:
	case IRQ_TYPE_LEVEL_LOW:
		break;
	default:
		return -EINVAL;
	}

	ret = irq_get_irqchip_state(irq, IRQCHIP_STATE_PENDING, &pending);
	*pending_state = ret ? ret : pending;
	if (ret || pending)
		return ret ? ret : -EBUSY;

	if (type == IRQ_TYPE_EDGE_RISING || type == IRQ_TYPE_LEVEL_HIGH)
		plan->request.words[MPM_POLARITY][bank] |= mask;
	plan->request.words[MPM_ENABLE][bank] |= mask;
	return 0;
}

static void mpm_report_veto(struct irq_data *leaf, int pin, int pending, int error)
{
	const struct irq_desc *desc = irq_to_desc(leaf->irq);
	const struct irq_chip *chip = irq_data_get_irq_chip(leaf);
	const char *action = desc && desc->action ? desc->action->name : NULL;

	pr_info("veto IRQ %u (%pOF:%lu), wake route error %d action=%s chip=%s type=%#x configured=%u armed=%u pin=%d pending=%d\n",
		leaf->irq, leaf->domain ? irq_domain_get_of_node(leaf->domain) : NULL,
		irqd_to_hwirq(leaf), error, action ?: "<none>",
		chip ? chip->name : "<none>", irqd_get_trigger_type(leaf),
		irqd_is_wakeup_set(leaf), irqd_is_wakeup_armed(leaf), pin, pending);
}

static int mpm_hsfs_check_pm8821_bypass(void)
{
	unsigned int irq = mpm.hsfs_pm8821_irq;
	struct irq_data *data;
	bool pending;
	int ret;

	if (mpm.hsfs_pm8821_path != MPM_HSFS_PM8821_GIC_SPI15_HIGH)
		return -EXDEV;
	data = irq_get_irq_data(irq);
	if (!data || !data->domain || irq_domain_get_of_node(data->domain) != mpm.gic ||
	    irqd_to_hwirq(data) != MPM_HSFS_PM8821_HWIRQ ||
	    irqd_get_trigger_type(data) != IRQ_TYPE_LEVEL_HIGH ||
	    !irq_has_action(irq))
		return -EHOSTDOWN;
	/* For an inactive direct input no PM8821 child may require wake. */
	if (mpm.hsfs_live && !irqd_is_wakeup_set(data))
		return 0;
	if (!irqd_is_wakeup_armed(data))
		return -EHOSTDOWN;

	ret = irq_get_irqchip_state(irq, IRQCHIP_STATE_PENDING, &pending);
	if (ret)
		return ret;
	return pending ? -EBUSY : 0;
}

static int mpm_collect_low_power_irqs(bool audit)
{
	unsigned int irq, pmic_pins = BIT(MPM_PIN_PM8921);
	struct mpm_plan *plan = &mpm.plan;
	struct irq_data *rtc = irq_get_irq_data(mpm.rtc_irq);
	int first_error = 0;
	unsigned int vetoes = 0;

	if (!rtc || !irqd_is_wakeup_armed(rtc)) {
		pr_info("PM8921 alarm IRQ %u lacks wake arming\n", mpm.rtc_irq);
		return -EHOSTDOWN;
	}

	if (mpm.hsfs_preflight) {
		first_error = mpm_hsfs_check_pm8821_bypass();
		pr_info("HSFS PM8821 direct bypass irq=%u result=%d\n",
			mpm.hsfs_pm8821_irq, first_error);
	}

	memset(plan, 0, sizeof(*plan));
	for_each_active_irq(irq) {
		struct irq_data *leaf = irq_get_irq_data(irq);
		struct irq_data *data;
		int pin = -ENOENT, pending = -ENODATA, ret;

		if (!leaf || !irqd_is_wakeup_set(leaf))
			continue;

		for (data = leaf; data; data = data->parent_data) {
			struct device_node *node;

			if (!data->domain)
				continue;
			node = irq_domain_get_of_node(data->domain);
			if (node == mpm.pm8921 || node == mpm.pm8821) {
				/* The legacy PM8821 direct parent bypasses MPM, not GPIO76. */
				if (node == mpm.pm8921)
					pmic_pins |= BIT(MPM_PIN_PM8921);
				else if (!mpm.hsfs_preflight)
					pmic_pins |= BIT(MPM_PIN_PM8821);
				pin = 0;
				if (mpm.hsfs_live && node == mpm.pm8821) {
					struct irq_data *parent = irq_get_irq_data(mpm.hsfs_pm8821_irq);

					if (!parent || !irqd_is_wakeup_armed(parent))
						pin = -EHOSTDOWN;
				}
				break;
			}
			if (node == mpm.tlmm) {
				pin = mpm_pin_for_gpio(irqd_to_hwirq(data));
				break;
			}
			if (node == mpm.gic) {
				if (mpm.hsfs_preflight && data->irq == mpm.hsfs_pm8821_irq &&
				    irqd_to_hwirq(data) == MPM_HSFS_PM8821_HWIRQ)
					pin = 0;
				else
					pin = mpm_pin_for_gic(irqd_to_hwirq(data));
				break;
			}
		}

		ret = pin < 0 ? pin : pin ? mpm_select_pin(plan, pin, data, &pending) : 0;
		if (!ret)
			continue;
		if (audit && pending == -ENODATA && leaf->domain &&
		    irq_domain_get_of_node(leaf->domain) == mpm.gic) {
			bool gic_pending;
			int status = irq_get_irqchip_state(irq, IRQCHIP_STATE_PENDING,
							    &gic_pending);

			pending = status ? status : gic_pending;
		}
		mpm_report_veto(leaf, pin, pending, ret);
		if (!audit)
			return ret;
		vetoes++;
		if (!first_error)
			first_error = ret;
	}

	if ((plan->request.words[MPM_ENABLE][0] & pmic_pins) != pmic_pins) {
		pr_info("PMIC wake enable actual=%08x required=%08x\n",
			plan->request.words[MPM_ENABLE][0], pmic_pins);
		if (!first_error)
			first_error = -EHOSTDOWN;
	}
	if (audit)
		pr_info("wake audit vetoes=%u, pending unknown=%d\n", vetoes, -ENODATA);
	return first_error;
}

/* Call on CPU0 with local IRQs disabled and all other CPUs offline. */
static int v500_legacy_mpm_apply(bool program)
{
	const struct mpm_request *request = &mpm.plan.request;
	u32 pending0, pending1;
	int ret, restore;

	if (!mpm.base || mpm.failed || (mpm.hsfs_preflight && !mpm.hsfs_live && program))
		return -EOPNOTSUPP;
	if (mpm.armed || !irqs_disabled() ||
	    num_online_cpus() != 1 || smp_processor_id() != 0)
		return -EBUSY;
	if (!mpm.rtc_deadline ||
	    (ktime_get_boot_fast_ns() + (u64)MPM_RTC_MARGIN_SEC * NSEC_PER_SEC >=
	     mpm.rtc_deadline))
		return -ETIME;

	ret = mpm_collect_low_power_irqs(!program);
	if (ret)
		return ret;
	if (mpm.hsfs_live)
		return mpm_hsfs_apply(program);

	if (!program && mpm.status_inspect) {
		ret = mpm_inspect_status();
		if (ret)
			return ret;
	}
	mpm_read_request(&mpm.previous);
	pending0 = mpm_read_pending(0);
	pending1 = mpm_read_pending(1);
	if (mpm.previous.words[MPM_ENABLE][0] || mpm.previous.words[MPM_ENABLE][1] ||
	    pending0 || pending1) {
		pr_info("busy mailbox enable=%08x/%08x pending=%08x/%08x\n",
			mpm.previous.words[MPM_ENABLE][0], mpm.previous.words[MPM_ENABLE][1],
			pending0, pending1);
		return -EBUSY;
	}

	pr_info("wake enable=%08x/%08x detect=%08x/%08x polarity=%08x/%08x\n",
		request->words[MPM_ENABLE][0], request->words[MPM_ENABLE][1],
		request->words[MPM_DETECT][0], request->words[MPM_DETECT][1],
		request->words[MPM_POLARITY][0], request->words[MPM_POLARITY][1]);
	if (!program)
		return configured_mode == MPM_CHECK ? 0 : -EPERM;
	if (configured_mode != MPM_ARM)
		return -EACCES;

	mpm.armed = true;
	ret = mpm_write_request(request);
	if (!ret && (mpm_read_pending(0) || mpm_read_pending(1) || pm_wakeup_pending()))
		ret = -EBUSY;
	if (ret) {
		restore = v500_legacy_mpm_disarm();
		if (restore)
			return restore;
	}
	return ret;
}

int v500_legacy_mpm_audit(void)
{
	int ret = v500_legacy_mpm_apply(false);

	if (mpm.witness.enabled) {
		mpm.witness.audit = ret;
		mpm.witness.after_audit = true;
	}
	return ret;
}

int v500_legacy_mpm_arm(void)
{
	return v500_legacy_mpm_apply(true);
}

int v500_legacy_mpm_hsfs_ready(void)
{
	struct mpm_status_sample sample;
	unsigned int pmic = mpm.witness.pmic_irq;
	int ret;

	if (!mpm.hsfs_live || !mpm.armed || !mpm.handoff.arm_confirmed || mpm.failed)
		return -EOPNOTSUPP;
	if (!irqs_disabled() || num_online_cpus() != 1 || smp_processor_id() != 0)
		return -EBUSY;
	if (ktime_get_boot_fast_ns() + (u64)MPM_RTC_MARGIN_SEC * NSEC_PER_SEC >=
	    mpm.rtc_deadline)
		return -ETIME;
	ret = mpm_hsfs_check_pm8821_bypass();
	if (ret)
		return ret;
	mpm_read_status_sample(&sample);
	mpm.handoff.before_disarm[0] |= sample.pending[0];
	mpm.handoff.before_disarm[1] |= sample.pending[1];
	if (!mpm_hsfs_matches(&sample, &mpm.target))
		return -EIO;
	if ((sample.pending[0] & BIT(MPM_PIN_PM8921)) || pm_wakeup_pending() ||
	    mpm_read_native_state(pmic, IRQCHIP_STATE_PENDING) != 0 ||
	    mpm_read_native_state(pmic, IRQCHIP_STATE_LINE_LEVEL) != 1)
		return -EBUSY;
	return 0;
}

/* Call after return from the secure collapse, before removing the RPM votes. */
int v500_legacy_mpm_disarm(void)
{
	int ret;

	if (!mpm.armed)
		return 0;
	if (mpm.hsfs_live) {
		/* Native ownership starts when the boot CPU's GIC has resumed. */
		mpm.handoff.before_disarm[0] |= mpm_read_pending(0);
		mpm.handoff.before_disarm[1] |= mpm_read_pending(1);
		return 0;
	}

	mpm.pending[0] |= mpm_read_pending(0);
	mpm.pending[1] |= mpm_read_pending(1);
	ret = mpm_write_request(&mpm.previous);
	if (ret) {
		pr_err("could not restore mailbox (%d)\n", ret);
		mpm.failed = true;
		return ret;
	}
	mpm.armed = false;
	return 0;
}

/* Call in platform .wake, after syscore resume and before resume_device_irqs. */
void v500_legacy_mpm_resume(void)
{
	unsigned int pin;

	if (!mpm.base)
		return;
	if (mpm.hsfs_live) {
		if (WARN_ON_ONCE(mpm.armed)) {
			struct mpm_status_sample sample;
			int err;

			/* An unexpected missing syscore return cannot retire events. */
			err = mpm_hsfs_commit(&mpm.previous, 0, &sample);
			pr_err("HSFS missed native handoff: restore=%d\n", err);
			mpm.armed = false;
			mpm.failed = true;
		}
		mpm.rtc_deadline = 0;
		mpm.rtc_irq = 0;
		return;
	}

	v500_legacy_mpm_disarm();
	if (mpm.pending[0] || mpm.pending[1])
		pr_info("latched wake=%08x/%08x\n", mpm.pending[0], mpm.pending[1]);
	for (pin = 1; pin < MPM_PINS; pin++) {
		unsigned int irq = mpm.plan.edge_irqs[pin];
		int ret;

		/* Level signals are still asserted at the originating chip. */
		if (!irq || !(mpm.pending[pin / 32] & BIT(pin % 32)))
			continue;

		ret = irq_pm_replay_latched_wake(irq);
		if (ret)
			pr_err("could not preserve edge wake IRQ %u (%d)\n", irq, ret);
	}

	memset(mpm.pending, 0, sizeof(mpm.pending));
	mpm.rtc_deadline = 0;
	mpm.rtc_irq = 0;
}
