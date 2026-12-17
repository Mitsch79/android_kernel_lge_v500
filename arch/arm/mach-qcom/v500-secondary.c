// SPDX-License-Identifier: GPL-2.0-only
#define pr_fmt(fmt) "v500 secondary collapse: " fmt

#include <linux/cpu.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/qcom_scm.h>
#include <linux/suspend.h>
#include <linux/soc/qcom/smem.h>
#include <soc/qcom/spm.h>
#include <soc/qcom/v500-secondary.h>

#include <asm/barrier.h>
#include <asm/cacheflush.h>
#include <asm/cputype.h>
#include <asm/smp_plat.h>

/* APQ8064 ACC sleep status, as used by the LG CPU shutdown check. */
#define V500_ACC_SLEEP_STATUS		0x08
#define V500_ACC_POWER_COLLAPSED	BIT(13)
#define V500_SAW2_PMIC_DLY		0x24
#define V500_SAW2_ACK_PMIC_DLY		0x02020004
#define V500_SAW2_AWIFI_PMIC_DLY	0x03020004
#define V500_SMEM_BUILD_ID		137
#define V500_SOC_APQ8064		109

struct v500_secondary_context {
	u32 avsdscr;
	u32 avscsr;
	u32 pmic_delay;
	bool valid;
};

struct v500_secondary {
	struct spm_driver_data *spm;
	void __iomem *acc;
	struct v500_secondary_context context;
	bool parked;
};

extern void v500_secondary_warm_entry(void);
u32 v500_secondary_warm_state[V500_KRAIT_CORES] __cacheline_aligned;
static struct v500_secondary v500_secondaries[V500_KRAIT_CORES];
static unsigned int v500_secondary_mask __ro_after_init;
static bool v500_secondary_soc_confirmed;

static int __init v500_secondary_setup(char *arg)
{
	if (kstrtouint(arg, 0, &v500_secondary_mask) ||
	    (v500_secondary_mask & ~GENMASK(V500_KRAIT_CORES - 1, 1))) {
		pr_warn("invalid probe mask, expected CPU1-3 bits\n");
		v500_secondary_mask = 0;
	}
	return 1;
}
__setup("v500.secondary_collapse=", v500_secondary_setup);

static int v500_secondary_read_soc(u32 *id)
{
#if IS_BUILTIN(CONFIG_QCOM_SMEM)
	const __le32 *socinfo;
	size_t size;

	socinfo = qcom_smem_get(QCOM_SMEM_HOST_ANY, V500_SMEM_BUILD_ID, &size);
	if (IS_ERR(socinfo))
		return PTR_ERR(socinfo);
	/* SMEM build item begins with the format, SoC ID and revision. */
	if (size < 3 * sizeof(*socinfo) || !le32_to_cpu(socinfo[0]))
		return -EINVAL;
	*id = le32_to_cpu(socinfo[1]);
	return 0;
#else
	return -EOPNOTSUPP;
#endif
}

void *v500_secondary_warm_boot_addr(void *resume)
{
	u32 id = 0;
	int ret;

	if (!v500_secondary_mask || !of_machine_is_compatible("lg,v500"))
		return resume;

	ret = v500_secondary_read_soc(&id);
	if (ret == -EPROBE_DEFER)
		return ERR_PTR(ret);
	/* APQ8064AB uses a different APC power-down opcode in LG's SAW code. */
	if (ret || id != V500_SOC_APQ8064) {
		pr_warn("probe vetoed by SMEM SoC ID %u (%d)\n", id, ret);
		return resume;
	}

	v500_secondary_soc_confirmed = true;
	pr_info("SMEM SoC ID %u, using original APQ8064 SAW opcodes\n", id);
	return v500_secondary_warm_entry;
}

void v500_secondary_register(unsigned int cpu, struct spm_driver_data *spm)
{
	struct device_node *cpu_node, *acc_node, *saw_node;
	struct v500_secondary *secondary;

	if (!cpu || cpu >= V500_KRAIT_CORES || !v500_secondary_soc_confirmed ||
	    !(v500_secondary_mask & BIT(cpu)) || cpu_logical_map(cpu) != cpu)
		return;

	secondary = &v500_secondaries[cpu];
	cpu_node = of_get_cpu_node(cpu, NULL);
	if (!cpu_node)
		return;
	saw_node = of_parse_phandle(cpu_node, "qcom,saw", 0);
	if (!of_device_is_compatible(saw_node, "qcom,apq8064-saw2-v1.1-cpu")) {
		of_node_put(saw_node);
		of_node_put(cpu_node);
		return;
	}
	of_node_put(saw_node);
	acc_node = of_parse_phandle(cpu_node, "qcom,acc", 0);
	of_node_put(cpu_node);
	if (of_device_is_compatible(acc_node, "qcom,kpss-acc-v1"))
		secondary->acc = of_iomap(acc_node, 0);
	of_node_put(acc_node);
	if (!secondary->acc) {
		pr_warn("CPU%u ACC unavailable\n", cpu);
		return;
	}

	smp_store_release(&secondary->spm, spm);
	pr_info("CPU%u enabled for core-only collapse probe\n", cpu);
}

static struct v500_secondary *v500_secondary_get(unsigned int cpu)
{
	if (!cpu || cpu >= V500_KRAIT_CORES ||
	    !smp_load_acquire(&v500_secondaries[cpu].spm))
		return NULL;
	return &v500_secondaries[cpu];
}

static void v500_secondary_write_state(unsigned int cpu, u32 state)
{
	WRITE_ONCE(v500_secondary_warm_state[cpu], state);
	sync_cache_w(&v500_secondary_warm_state[cpu]);
}

static int v500_secondary_write_delay(struct v500_secondary *secondary, u32 delay)
{
	void __iomem *address = secondary->spm->reg_base + V500_SAW2_PMIC_DLY;
	u32 raw;

	writel_relaxed(delay, address);
	return readl_relaxed_poll_timeout_atomic(address, raw, raw == delay, 1, 50);
}

static int v500_secondary_save_context(struct v500_secondary *secondary)
{
	struct v500_secondary_context *context = &secondary->context;

	/* CP15 AVS encodings from LG's Krait v3 implementation. */
	if ((read_cpuid_id() & ~1) != 0x511f06f0)
		return -ENODEV;
	context->pmic_delay = readl_relaxed(secondary->spm->reg_base + V500_SAW2_PMIC_DLY);
	if (context->pmic_delay != V500_SAW2_ACK_PMIC_DLY &&
	    context->pmic_delay != V500_SAW2_AWIFI_PMIC_DLY)
		return -EINVAL;

	asm volatile("mrc p15, 7, %0, c15, c0, 6" : "=r" (context->avsdscr));
	asm volatile("mrc p15, 7, %0, c15, c1, 7" : "=r" (context->avscsr));
	asm volatile("mcr p15, 7, %0, c15, c1, 7" : : "r" (0));
	isb();

	context->valid = true;
	sync_cache_w(context);
	return v500_secondary_write_delay(secondary, V500_SAW2_AWIFI_PMIC_DLY);
}

static int v500_secondary_restore_context(struct v500_secondary *secondary)
{
	struct v500_secondary_context *context = &secondary->context;
	int ret;

	if (!context->valid)
		return 0;

	ret = v500_secondary_write_delay(secondary, context->pmic_delay);
	if (ret)
		return ret;

	/* Restore the previous state on both a secure return and a warm reset. */
	asm volatile("mcr p15, 7, %0, c15, c0, 6" : : "r" (context->avsdscr));
	isb();
	asm volatile("mcr p15, 7, %0, c15, c1, 7" : : "r" (context->avscsr));
	isb();
	context->valid = false;
	return 0;
}

bool v500_secondary_collapse(unsigned int cpu)
{
	struct v500_secondary *secondary = v500_secondary_get(cpu);
	int ret;

	if (!secondary)
		return false;

	v500_secondary_write_state(cpu, V500_WARM_HOLD);
	ret = v500_secondary_save_context(secondary);
	if (!ret) {
		if (secondary->spm->v500_secondary_rpm_pc &&
		    pm_suspend_target_state == PM_SUSPEND_MEM) {
			ret = spm_v500_arm_secondary_rpm(secondary->spm);
			pr_info("CPU%u RPM collapse row=hotplug ctl=%#x result=%d\n", cpu,
				readl(secondary->spm->reg_base + 0x20), ret);
		} else {
			ret = spm_set_low_power_mode_bounded(secondary->spm, PM_SLEEP_MODE_SPC);
		}
	}
	if (!ret) {
		flush_cache_louis();
		qcom_scm_cpu_power_down(QCOM_SCM_CPU_PWR_DOWN_L2_ON);
	}

	/* Only an aborted collapse continues on this stack. */
	WRITE_ONCE(secondary->parked, true);
	if (ret)
		pr_warn("CPU%u failed to select core collapse: %d\n", cpu, ret);
	while (READ_ONCE(v500_secondary_warm_state[cpu]) != V500_WARM_RELEASE)
		wfe();

	return true;
}

bool v500_secondary_wait_powerdown(unsigned int cpu)
{
	struct v500_secondary *secondary = v500_secondary_get(cpu);
	u32 status;
	int ret;

	if (!secondary)
		return true;

	ret = readl_poll_timeout_atomic(secondary->acc + V500_ACC_SLEEP_STATUS,
				       status, status & V500_ACC_POWER_COLLAPSED ||
				       READ_ONCE(secondary->parked), 50, 20000);
	if (ret || !(status & V500_ACC_POWER_COLLAPSED)) {
		pr_warn("CPU%u no hardware shutdown, ACC=%#x (%d)\n", cpu, status, ret);
		return false;
	}

	pr_info("CPU%u powered down, ACC=%#x\n", cpu, status);
	return true;
}

bool v500_secondaries_powered_down(void)
{
	struct v500_secondary *secondary;
	unsigned int cpu;

	if (num_present_cpus() != V500_KRAIT_CORES ||
	    num_online_cpus() != 1 || !cpu_online(0))
		return false;

	for_each_present_cpu(cpu) {
		if (!cpu)
			continue;
		secondary = v500_secondary_get(cpu);
		if (!secondary || READ_ONCE(secondary->parked) ||
		    READ_ONCE(v500_secondary_warm_state[cpu]) != V500_WARM_HOLD ||
		    !(readl_relaxed(secondary->acc + V500_ACC_SLEEP_STATUS) &
		      V500_ACC_POWER_COLLAPSED))
			return false;
	}
	return true;
}

void v500_secondary_release(unsigned int cpu)
{
	if (!v500_secondary_get(cpu) ||
	    READ_ONCE(v500_secondary_warm_state[cpu]) == V500_WARM_IDLE)
		return;

	v500_secondary_write_state(cpu, V500_WARM_RELEASE);
	dsb(sy);
	sev();
}

void v500_secondary_restarted(unsigned int cpu)
{
	struct v500_secondary *secondary = v500_secondary_get(cpu);
	int ret;

	if (!secondary ||
	    READ_ONCE(v500_secondary_warm_state[cpu]) != V500_WARM_RELEASE)
		return;

	ret = spm_set_low_power_mode_bounded(secondary->spm, PM_SLEEP_MODE_STBY);
	if (!ret)
		ret = v500_secondary_restore_context(secondary);
	if (ret)
		panic("v500 CPU%u cannot restore SAW/AVS context: %d", cpu, ret);

	pr_info("CPU%u restarted via %s\n", cpu,
		READ_ONCE(secondary->parked) ? "aborted collapse" : "warm reset");
	WRITE_ONCE(secondary->parked, false);
	v500_secondary_write_state(cpu, V500_WARM_IDLE);
}
