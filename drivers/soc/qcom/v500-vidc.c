// SPDX-License-Identifier: GPL-2.0-only
#include <linux/bitfield.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/firmware.h>
#include <linux/io.h>
#include <linux/iommu.h>
#include <linux/iopoll.h>
#include <linux/mfd/qcom_rpm.h>
#include <linux/mfd/syscon.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/msm_iommu_v500.h>
#include <linux/mutex.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/pm_domain.h>
#include <linux/pm_runtime.h>
#include <linux/regmap.h>
#include <linux/reset.h>
#include <linux/sizes.h>
#include <dt-bindings/mfd/qcom-rpm.h>

#define VIDC_WRAP_VERSION 0x80030
#define VIDC_WRAP_REVISION GENMASK(19, 12)
#define VIDC_SW_RESET 0x0000
#define VIDC_INTERRUPT 0x0008
#define VIDC_HOST_COMMAND 0x0030
#define VIDC_HOST_ARG1 0x0034
#define VIDC_RISC_COMMAND 0x0044
#define VIDC_RISC_ARG1 0x0048
#define VIDC_RISC_ARG2 0x004c
#define VIDC_FW_VERSION 0x0058
#define VIDC_DRAM_BASE_A 0x0508
#define VIDC_DRAM_BASE_B 0x050c
#define VIDC_MEMORY_STATUS 0x0510
#define VIDC_RETURNED_INST_ID 0x2000
#define VIDC_CHANNEL0_INST_ID 0x2040
#define VIDC_CHANNEL1_INST_ID 0x2080
#define VIDC_AXI_OOO_READ 0x80004
#define VIDC_AXI_OOO_WRITE 0x80008
#define VIDC_AXI_CONTROL 0x80014
#define VIDC_AXI_STATUS 0x80018
#define VIDC_AXI_ERROR_A 0x8001c
#define VIDC_AXI_ERROR_B 0x80020
#define VIDC_AXI_ERROR_MID GENMASK(7, 4)
#define VIDC_AXI_BURST 0x8003c
#define VIDC_AXI_HALT BIT(0)
#define VIDC_AXI_RESET BIT(4)
#define VIDC_AXI_HALT_ACK GENMASK(1, 0)
#define VIDC_RST_RISC BIT(0)
#define VIDC_RST_CORE BIT(2)
#define VIDC_RST_VI BIT(3)
#define VIDC_RST_DMX BIT(4)
#define VIDC_RELEASE_RESET GENMASK(9, 0)
#define VIDC_COMMAND_MASK GENMASK(16, 0)
#define VIDC_OPEN_INSTANCE 1
#define VIDC_CLOSE_INSTANCE 2
#define VIDC_SYS_INIT 3
#define VIDC_OPEN_INSTANCE_RET 1
#define VIDC_CLOSE_INSTANCE_RET 2
#define VIDC_SYS_INIT_RET 8
#define VIDC_FW_STATUS_RET 9
#define VIDC_NO_INSTANCE U16_MAX
#define VIDC_FW_NAME "vidc_1080p.fw"
#define VIDC_FW_AREA SZ_1M
#define VIDC_FW_CONTEXT (800 * SZ_1K)
/* APQ8064's firmware pool starts at the first 128 KiB-aligned address. */
#define VIDC_FW_IOVA SZ_128K
#define VIDC_CONTEXT_IOVA SZ_16M
#define VIDC_CONTEXT_AREA SZ_1M
#define VIDC_CONTEXT_OFFSET_SHIFT 11
#define VIDC_OPEN_NONSECURE BIT(29)
#define VIDC_H264_DEC 0
#define VIDC_H264_ENC 16
#define VIDC_DISABLE_DEC_PIXCACHE 3
#define VIDC_ENABLE_ENC_PIXCACHE 0
#define VIDC_H264_DEC_CONTEXT (800 * SZ_1K)
#define VIDC_H264_ENC_CONTEXT (20 * SZ_1K)

#define VIDC_POWER_CONTROL 0x194
#define VIDC_AHB_CLOCK_CONTROL 0x008
#define VIDC_AXI_RETENTION 0x020
#define VIDC_AXI_PORT_CONTROL 0x114
#define VIDC_AXI_RETAIN BIT(28)
#define VIDC_AXI_PORT_RETAIN (BIT(21) | BIT(10))
#define VIDC_AXI_PORT_HW_GATE (BIT(24) | BIT(22))
#define VIDC_CLOCK_CONTROL 0x0f8
#define VIDC_CLOCK_NS 0x100
#define VIDC_CLOCK_FORCE_RETAIN GENMASK(31, 30)
#define VIDC_CLOCK_RETENTION_MODE BIT(29)
#define VIDC_CLOCK_GATE_DELAYS GENMASK(23, 16)
#define VIDC_CLOCK_FORCE_OFF BIT(4)
#define VIDC_POWER_DELAY GENMASK(4, 0)
#define VIDC_POWER_CLAMP BIT(5)
#define VIDC_POWER_ENABLE BIT(8)
#define VIDC_POWER_RETENTION BIT(9)
#define VIDC_BOOT_CLOCK_RATE 48000000
#define VIDC_MM_AXI_PORTS (BIT(10) | BIT(12))
#define VIDC_CLOCK_COUNT 6
#define VIDC_CORE_CLOCK (VIDC_CLOCK_COUNT - 1)
#define VIDC_RESET_COUNT 3

struct apq8064_vidc_domain {
	struct generic_pm_domain domain;
	struct clk_bulk_data clocks[VIDC_CLOCK_COUNT];
	struct clk *fabric;
	struct reset_control_bulk_data resets[VIDC_RESET_COUNT];
	struct qcom_rpm *rpm;
	struct regmap *mmcc;
	unsigned long initial_rate;
	u32 initial_control;
	u32 initial_axi_retention;
	u32 initial_axi_port_control;
	struct device *dev;
};

struct apq8064_vidc {
	void __iomem *base;
	struct mutex firmware_lock;
};

struct vidc_probe_area {
	struct page *pages;
	dma_addr_t dma;
	unsigned long iova;
	size_t size;
	bool identity;
};

static int vidc_bus_halt(struct apq8064_vidc_domain *power, bool halt)
{
	u32 request[] = { halt ? VIDC_MM_AXI_PORTS : 0, VIDC_MM_AXI_PORTS };

	return qcom_rpm_write(power->rpm, QCOM_RPM_ACTIVE_STATE,
			      QCOM_RPM_MM_FABRIC_HALT, request, ARRAY_SIZE(request));
}

static void vidc_restore_clock_rate(struct apq8064_vidc_domain *power)
{
	struct clk *core = power->clocks[VIDC_CORE_CLOCK].clk;
	int ret;

	if (!power->initial_rate || clk_get_rate(core) == power->initial_rate)
		return;
	ret = clk_set_rate(core, power->initial_rate);
	if (ret)
		dev_warn(power->dev, "cannot restore video clock rate: %d\n", ret);
}

static void vidc_restore_axi_clocks(struct apq8064_vidc_domain *power)
{
	regmap_update_bits(power->mmcc, VIDC_AXI_PORT_CONTROL,
			   VIDC_AXI_PORT_RETAIN | VIDC_AXI_PORT_HW_GATE,
			   power->initial_axi_port_control);
	regmap_update_bits(power->mmcc, VIDC_AXI_RETENTION, VIDC_AXI_RETAIN,
			   power->initial_axi_retention);
}

static int vidc_power_on(struct generic_pm_domain *domain)
{
	struct apq8064_vidc_domain *power =
		container_of(domain, struct apq8064_vidc_domain, domain);
	struct clk *core = power->clocks[VIDC_CORE_CLOCK].clk;
	bool already_on;
	u32 clock_control, clock_ns, ahb_clock, axi_retention, axi_ports;
	int ret;

	ret = regmap_read(power->mmcc, VIDC_POWER_CONTROL, &power->initial_control);
	if (ret)
		return ret;
	ret = regmap_read(power->mmcc, VIDC_AXI_RETENTION, &power->initial_axi_retention);
	if (ret)
		return ret;
	ret = regmap_read(power->mmcc, VIDC_AXI_PORT_CONTROL, &power->initial_axi_port_control);
	if (ret)
		return ret;
	already_on = (power->initial_control & (VIDC_POWER_ENABLE | VIDC_POWER_CLAMP)) ==
		     VIDC_POWER_ENABLE;
	power->initial_rate = clk_get_rate(core);
	/* Set the memory retention and transition delays before enabling it. */
	ret = regmap_update_bits(power->mmcc, VIDC_CLOCK_CONTROL,
				 VIDC_CLOCK_FORCE_RETAIN | VIDC_CLOCK_RETENTION_MODE |
				 VIDC_CLOCK_GATE_DELAYS | VIDC_CLOCK_FORCE_OFF,
				 VIDC_CLOCK_FORCE_RETAIN | VIDC_CLOCK_GATE_DELAYS);
	if (ret)
		return ret;
	if (power->initial_rate != VIDC_BOOT_CLOCK_RATE) {
		ret = clk_set_rate(core, VIDC_BOOT_CLOCK_RATE);
		if (ret)
			return ret;
	}
	/* Match the AXI branch retention and gating in the APQ8064 clock setup. */
	ret = regmap_update_bits(power->mmcc, VIDC_AXI_RETENTION,
				 VIDC_AXI_RETAIN, VIDC_AXI_RETAIN);
	if (ret)
		goto restore_rate;
	ret = regmap_update_bits(power->mmcc, VIDC_AXI_PORT_CONTROL,
				 VIDC_AXI_PORT_RETAIN | VIDC_AXI_PORT_HW_GATE,
				 VIDC_AXI_PORT_RETAIN);
	if (ret)
		goto restore_axi;
	ret = clk_prepare_enable(power->fabric);
	if (ret)
		goto restore_axi;
	ret = clk_bulk_prepare_enable(ARRAY_SIZE(power->clocks), power->clocks);
	if (ret)
		goto fabric_off;
	if (power->fabric)
		dev_info(power->dev, "VIDC active MM fabric clock %lu Hz\n",
			 clk_get_rate(power->fabric));
	if (!regmap_read(power->mmcc, VIDC_CLOCK_CONTROL, &clock_control) &&
	    !regmap_read(power->mmcc, VIDC_CLOCK_NS, &clock_ns))
		dev_dbg(power->dev, "vcodec clock %lu Hz CC=%#x NS=%#x\n",
			clk_get_rate(core), clock_control, clock_ns);
	if (!regmap_read(power->mmcc, VIDC_AHB_CLOCK_CONTROL, &ahb_clock) &&
	    !regmap_read(power->mmcc, VIDC_AXI_RETENTION, &axi_retention) &&
	    !regmap_read(power->mmcc, VIDC_AXI_PORT_CONTROL, &axi_ports))
		dev_dbg(power->dev, "VIDC bus clocks AHB_EN=%#x MAXI_EN2=%#x->%#x MAXI_EN4=%#x->%#x\n",
			ahb_clock, power->initial_axi_retention, axi_retention,
			power->initial_axi_port_control, axi_ports);

	ret = vidc_bus_halt(power, false);
	if (ret)
		goto clocks_off;
	if (already_on)
		return 0;

	ret = reset_control_bulk_assert(ARRAY_SIZE(power->resets), power->resets);
	if (ret)
		goto halt_bus;
	udelay(1);
	ret = regmap_update_bits(power->mmcc, VIDC_POWER_CONTROL,
				 VIDC_POWER_DELAY | VIDC_POWER_RETENTION | VIDC_POWER_ENABLE,
				 VIDC_POWER_DELAY | VIDC_POWER_ENABLE);
	if (ret)
		goto restore_power;
	udelay(1);
	ret = regmap_update_bits(power->mmcc, VIDC_POWER_CONTROL, VIDC_POWER_CLAMP, 0);
	if (ret)
		goto restore_power;

	ret = reset_control_bulk_deassert(ARRAY_SIZE(power->resets), power->resets);
	if (!ret)
		return 0;

restore_power:
	regmap_update_bits(power->mmcc, VIDC_POWER_CONTROL,
			   VIDC_POWER_CLAMP | VIDC_POWER_ENABLE |
			   VIDC_POWER_DELAY | VIDC_POWER_RETENTION,
			   power->initial_control);
halt_bus:
	vidc_bus_halt(power, true);
clocks_off:
	clk_bulk_disable_unprepare(ARRAY_SIZE(power->clocks), power->clocks);
fabric_off:
	clk_disable_unprepare(power->fabric);
restore_axi:
	vidc_restore_axi_clocks(power);
restore_rate:
	vidc_restore_clock_rate(power);
	return ret;
}

static int vidc_power_off(struct generic_pm_domain *domain)
{
	struct apq8064_vidc_domain *power =
		container_of(domain, struct apq8064_vidc_domain, domain);
	int ret;

	ret = vidc_bus_halt(power, true);
	if (ret)
		return ret;
	ret = reset_control_bulk_assert(ARRAY_SIZE(power->resets), power->resets);
	if (ret)
		goto unhalt_bus;

	udelay(1);
	ret = regmap_update_bits(power->mmcc, VIDC_POWER_CONTROL,
				 VIDC_POWER_CLAMP, VIDC_POWER_CLAMP);
	if (ret)
		goto release_reset;
	ret = regmap_update_bits(power->mmcc, VIDC_POWER_CONTROL,
				 VIDC_POWER_ENABLE | VIDC_POWER_DELAY | VIDC_POWER_RETENTION,
				 power->initial_control & (VIDC_POWER_DELAY | VIDC_POWER_RETENTION));
	if (ret) {
		regmap_update_bits(power->mmcc, VIDC_POWER_CONTROL, VIDC_POWER_CLAMP, 0);
		goto release_reset;
	}

	clk_bulk_disable_unprepare(ARRAY_SIZE(power->clocks), power->clocks);
	clk_disable_unprepare(power->fabric);
	vidc_restore_axi_clocks(power);
	vidc_restore_clock_rate(power);
	return 0;

release_reset:
	reset_control_bulk_deassert(ARRAY_SIZE(power->resets), power->resets);
unhalt_bus:
	vidc_bus_halt(power, false);
	return ret;
}

static void vidc_remove_domain(void *data)
{
	struct apq8064_vidc_domain *power = data;

	of_genpd_del_provider(power->dev->of_node);
	pm_genpd_remove(&power->domain);
}

static int vidc_domain_probe(struct platform_device *pdev)
{
	static const char * const clock_names[] = { "bus-b", "bus-a", "bus", "iface", "smmu", "core" };
	static const char * const reset_names[] = { "bus", "iface", "core" };
	struct device *dev = &pdev->dev;
	struct apq8064_vidc_domain *power;
	struct platform_device *supplier;
	struct device_node *node;
	unsigned int i;
	int ret;

	power = devm_kzalloc(dev, sizeof(*power), GFP_KERNEL);
	if (!power)
		return -ENOMEM;
	power->dev = dev;

	power->mmcc = syscon_regmap_lookup_by_phandle(dev->of_node, "qcom,mmcc");
	if (IS_ERR(power->mmcc))
		return dev_err_probe(dev, PTR_ERR(power->mmcc), "cannot access MMCC\n");

	node = of_parse_phandle(dev->of_node, "qcom,rpm", 0);
	if (!node)
		return -EINVAL;
	supplier = of_find_device_by_node(node);
	of_node_put(node);
	if (!supplier)
		return -EPROBE_DEFER;
	power->rpm = platform_get_drvdata(supplier);
	if (power->rpm &&
	    !device_link_add(dev, &supplier->dev, DL_FLAG_AUTOREMOVE_CONSUMER))
		power->rpm = NULL;
	put_device(&supplier->dev);
	if (!power->rpm)
		return -EPROBE_DEFER;

	for (i = 0; i < ARRAY_SIZE(clock_names); i++)
		power->clocks[i].id = clock_names[i];
	for (i = 0; i < ARRAY_SIZE(reset_names); i++)
		power->resets[i].id = reset_names[i];
	ret = devm_clk_bulk_get(dev, ARRAY_SIZE(power->clocks), power->clocks);
	if (ret)
		return dev_err_probe(dev, ret, "cannot get video clocks\n");
	power->fabric = devm_clk_get_optional(dev, "fabric");
	if (IS_ERR(power->fabric))
		return dev_err_probe(dev, PTR_ERR(power->fabric), "cannot get multimedia fabric clock\n");
	ret = devm_reset_control_bulk_get_exclusive(dev, ARRAY_SIZE(power->resets), power->resets);
	if (ret)
		return dev_err_probe(dev, ret, "cannot get video resets\n");

	power->domain.name = dev_name(dev);
	power->domain.power_on = vidc_power_on;
	power->domain.power_off = vidc_power_off;
	ret = pm_genpd_init(&power->domain, NULL, true);
	if (ret)
		return ret;
	ret = of_genpd_add_provider_simple(dev->of_node, &power->domain);
	if (ret) {
		pm_genpd_remove(&power->domain);
		return ret;
	}
	return devm_add_action_or_reset(dev, vidc_remove_domain, power);
}

static ssize_t wrapper_version_show(struct device *dev, struct device_attribute *attr,
				    char *buf)
{
	struct apq8064_vidc *vidc = dev_get_drvdata(dev);
	unsigned long revision;
	u32 version;
	int ret;

	ret = pm_runtime_resume_and_get(dev);
	if (ret)
		return ret;
	version = readl(vidc->base + VIDC_WRAP_VERSION);
	pm_runtime_put_sync(dev);

	revision = FIELD_GET(VIDC_WRAP_REVISION, version);
	if (!revision || version == U32_MAX)
		return dev_err_probe(dev, -ENODEV, "invalid VIDC wrapper value %#x\n", version);
	return sysfs_emit(buf, "wrapper=0x%08x revision=0x%02lx\n", version, revision);
}
static DEVICE_ATTR_RO(wrapper_version);

static int vidc_wait_reply(struct device *dev, void __iomem *base, u32 expected, u32 *arg)
{
	u32 cmd, error;
	int ret;

	ret = readl_poll_timeout(base + VIDC_RISC_COMMAND, cmd,
				 cmd & VIDC_COMMAND_MASK, 1000, 500000);
	if (ret) {
		dev_err(dev, "VIDC mailbox=%#x reset=%#x mem=%#x AXI=%#x/%#x DRAM=%#x/%#x version=%#x\n",
			cmd, readl(base + VIDC_SW_RESET),
			readl(base + VIDC_MEMORY_STATUS),
			readl(base + VIDC_AXI_CONTROL), readl(base + VIDC_AXI_STATUS),
			readl(base + VIDC_DRAM_BASE_A), readl(base + VIDC_DRAM_BASE_B),
			readl(base + VIDC_FW_VERSION));
		return dev_err_probe(dev, ret, "waiting for firmware reply %u\n", expected);
	}

	if (arg)
		*arg = readl(base + VIDC_RISC_ARG1);
	error = readl(base + VIDC_RISC_ARG2);
	writel(0, base + VIDC_RISC_COMMAND);
	writel(0, base + VIDC_INTERRUPT);
	cmd &= VIDC_COMMAND_MASK;
	if (cmd != expected)
		return dev_err_probe(dev, -EPROTO, "unexpected firmware reply %u, expected %u\n",
				     cmd, expected);
	if (error && expected != VIDC_FW_STATUS_RET)
		return dev_err_probe(dev, -EIO, "firmware reply %u error %#x\n", expected, error);
	return 0;
}

static int vidc_send_command(struct device *dev, void __iomem *base, u32 command,
			     u32 arg1, u32 arg2, u32 arg3, u32 arg4)
{
	u32 pending;
	int ret;

	ret = readl_poll_timeout(base + VIDC_HOST_COMMAND, pending, !pending, 1000, 500000);
	if (ret)
		return dev_err_probe(dev, ret, "VIDC command mailbox busy: %#x\n", pending);
	writel(arg1, base + VIDC_HOST_ARG1);
	writel(arg2, base + VIDC_HOST_ARG1 + 4);
	writel(arg3, base + VIDC_HOST_ARG1 + 8);
	writel(arg4, base + VIDC_HOST_ARG1 + 12);
	writel(command, base + VIDC_HOST_COMMAND);
	return 0;
}

static int vidc_start_firmware(struct device *dev, void __iomem *base, unsigned long fw_iova,
			       struct iommu_domain *verify_domain, u32 *version)
{
	u32 state;
	int ret;

	dev_dbg(dev, "asserting firmware reset\n");
	state = readl(base + VIDC_SW_RESET) & ~VIDC_RST_VI;
	writel(state, base + VIDC_SW_RESET);
	state &= ~VIDC_RST_RISC;
	writel(state, base + VIDC_SW_RESET);
	state &= ~(VIDC_RST_CORE | VIDC_RST_DMX);
	writel(state, base + VIDC_SW_RESET);
	msleep(1);
	writel(0, base + VIDC_SW_RESET);
	writel(VIDC_RELEASE_RESET & ~VIDC_RST_RISC, base + VIDC_SW_RESET);
	writel(fw_iova, base + VIDC_DRAM_BASE_A);
	writel(fw_iova, base + VIDC_DRAM_BASE_B);
	writel(VIDC_NO_INSTANCE, base + VIDC_RETURNED_INST_ID);

	dev_dbg(dev, "halting firmware AXI at IOVA %#lx\n", fw_iova);
	writel(1, base + VIDC_AXI_OOO_READ);
	writel(1, base + VIDC_AXI_OOO_WRITE);
	writel(VIDC_AXI_HALT, base + VIDC_AXI_CONTROL);
	ret = readl_poll_timeout(base + VIDC_AXI_STATUS, state,
				 (state & VIDC_AXI_HALT_ACK) == VIDC_AXI_HALT_ACK, 100, 50000);
	if (ret)
		return dev_err_probe(dev, ret, "VIDC AXI halt was not acknowledged\n");
	writel(VIDC_AXI_RESET, base + VIDC_AXI_CONTROL);
	writel(0, base + VIDC_AXI_CONTROL);
	writel(0x0808, base + VIDC_AXI_BURST);
	writel(VIDC_NO_INSTANCE, base + VIDC_CHANNEL0_INST_ID);
	writel(VIDC_NO_INSTANCE, base + VIDC_CHANNEL1_INST_ID);
	writel(0, base + VIDC_INTERRUPT);
	writel(0, base + VIDC_RISC_COMMAND);
	writel(0, base + VIDC_HOST_COMMAND);
	if (verify_domain) {
		ret = msm_iommu_v500_verify_routes(verify_domain, true);
		if (ret)
			return dev_err_probe(dev, ret, "VIDC SMMU MID route readback failed\n");
	}
	dev_dbg(dev, "releasing firmware RISC, AXI status %#x\n", state);
	writel(VIDC_RELEASE_RESET, base + VIDC_SW_RESET);
	dev_dbg(dev, "waiting for firmware ready mailbox\n");

	ret = vidc_wait_reply(dev, base, VIDC_FW_STATUS_RET, NULL);
	if (ret)
		return ret;

	dev_dbg(dev, "firmware ready, sending SYS_INIT\n");
	ret = vidc_send_command(dev, base, VIDC_SYS_INIT, VIDC_FW_CONTEXT, 0, 0, 0);
	if (ret)
		return ret;
	ret = vidc_wait_reply(dev, base, VIDC_SYS_INIT_RET, &state);
	if (ret)
		return ret;

	if (state > VIDC_FW_CONTEXT)
		return dev_err_probe(dev, -EOVERFLOW, "firmware requested %u context bytes\n", state);
	*version = readl(base + VIDC_FW_VERSION);
	if (!*version || *version == U32_MAX)
		return -ENODEV;
	return 0;
}

static int vidc_probe_instance(struct device *dev, void __iomem *base, u32 codec,
			       u32 pixcache, u32 size)
{
	u32 offset = (VIDC_CONTEXT_IOVA - VIDC_FW_IOVA) >> VIDC_CONTEXT_OFFSET_SHIFT;
	u32 instance;
	int ret;

	ret = vidc_send_command(dev, base, VIDC_OPEN_INSTANCE,
				VIDC_OPEN_NONSECURE | codec, pixcache, offset, size);
	if (ret)
		return ret;
	ret = vidc_wait_reply(dev, base, VIDC_OPEN_INSTANCE_RET, &instance);
	if (ret)
		return ret;
	if (instance >= VIDC_NO_INSTANCE)
		return dev_err_probe(dev, -EPROTO, "invalid H.264 instance %u\n", instance);
	ret = vidc_send_command(dev, base, VIDC_CLOSE_INSTANCE, instance, 0, 0, 0);
	if (ret)
		return ret;
	return vidc_wait_reply(dev, base, VIDC_CLOSE_INSTANCE_RET, NULL);
}

static int vidc_map_probe_area(struct device *dev, struct iommu_domain *domain,
			       struct vidc_probe_area *area, const struct firmware *fw)
{
	phys_addr_t physical;
	int ret;

	if (fw && (!fw->size || fw->size > area->size))
		return -EINVAL;
	area->pages = alloc_pages(GFP_KERNEL | __GFP_ZERO, get_order(area->size));
	if (!area->pages)
		return -ENOMEM;
	if (fw)
		memcpy(page_address(area->pages), fw->data, fw->size);
	physical = page_to_phys(area->pages);
	if (area->identity)
		area->iova = physical;
	ret = iommu_map(domain, area->iova, physical, area->size,
			IOMMU_READ | IOMMU_WRITE);
	if (ret)
		goto free_pages;
	ret = msm_iommu_v500_check_mapping(domain, area->iova, physical);
	if (!ret)
		ret = msm_iommu_v500_check_mapping(domain, area->iova + area->size - 1,
						   physical + area->size - 1);
	if (ret) {
		dev_err(dev, "cannot resolve VIDC IOVA %#lx on both ports: %d\n", area->iova, ret);
		goto unmap;
	}
	area->dma = dma_map_page(dev, area->pages, 0, area->size, DMA_BIDIRECTIONAL);
	if (!dma_mapping_error(dev, area->dma))
		return 0;
	ret = -EIO;
unmap:
	iommu_unmap(domain, area->iova, area->size);
free_pages:
	__free_pages(area->pages, get_order(area->size));
	return ret;
}

static void vidc_unmap_probe_area(struct device *dev, struct iommu_domain *domain,
				  const struct vidc_probe_area *area)
{
	dma_unmap_page(dev, area->dma, area->size, DMA_BIDIRECTIONAL);
	iommu_unmap(domain, area->iova, area->size);
	__free_pages(area->pages, get_order(area->size));
}

static int vidc_probe_h264(struct device *dev, void __iomem *base,
			   const struct vidc_probe_area *context)
{
	int ret;

	ret = vidc_probe_instance(dev, base, VIDC_H264_DEC, VIDC_DISABLE_DEC_PIXCACHE,
				  VIDC_H264_DEC_CONTEXT);
	if (ret)
		return ret;
	dma_sync_single_for_cpu(dev, context->dma, context->size, DMA_BIDIRECTIONAL);
	memset(page_address(context->pages), 0, context->size);
	dma_sync_single_for_device(dev, context->dma, context->size, DMA_BIDIRECTIONAL);
	return vidc_probe_instance(dev, base, VIDC_H264_ENC, VIDC_ENABLE_ENC_PIXCACHE,
				   VIDC_H264_ENC_CONTEXT);
}

static int vidc_probe_firmware(struct device *dev, struct apq8064_vidc *vidc,
			       const struct firmware *fw, bool exercise_h264, u32 *version)
{
	struct vidc_probe_area text = { .iova = VIDC_FW_IOVA, .size = VIDC_FW_AREA };
	struct vidc_probe_area context = { .iova = VIDC_CONTEXT_IOVA, .size = VIDC_CONTEXT_AREA };
	bool verify_routes = of_property_read_bool(dev->of_node, "qcom,verify-mid-routes");
	struct iommu_domain *domain;
	u32 error_a, error_b;
	int ret;

	text.identity = of_property_read_bool(dev->of_node, "qcom,diagnostic-identity-iova");
	if (text.identity && exercise_h264)
		return -EOPNOTSUPP;
	ret = pm_runtime_resume_and_get(dev);
	if (ret)
		return ret;

	dev_dbg(dev, "attaching firmware IOMMU domain\n");
	domain = iommu_domain_alloc(dev->bus);
	if (!domain) {
		ret = -ENODEV;
		goto power_down;
	}
	ret = iommu_attach_device(domain, dev);
	if (ret)
		goto free_domain;
	dev_dbg(dev, "mapping %zu firmware bytes\n", fw->size);
	ret = vidc_map_probe_area(dev, domain, &text, fw);
	if (ret)
		goto detach;
	if (exercise_h264) {
		ret = vidc_map_probe_area(dev, domain, &context, NULL);
		if (ret)
			goto unmap_text;
	}
	if (verify_routes)
		msm_iommu_v500_verify_routes(domain, false);
	ret = vidc_start_firmware(dev, vidc->base, text.iova, verify_routes ? domain : NULL, version);
	if (!ret && exercise_h264)
		ret = vidc_probe_h264(dev, vidc->base, &context);
	if (ret) {
		error_a = readl(vidc->base + VIDC_AXI_ERROR_A);
		error_b = readl(vidc->base + VIDC_AXI_ERROR_B);
		dev_err(dev, "VIDC AXI error details A=%#x B=%#x\n", error_a, error_b);
		msm_iommu_v500_log_faults(domain, FIELD_GET(VIDC_AXI_ERROR_MID, error_a),
					 FIELD_GET(VIDC_AXI_ERROR_MID, error_b));
	}
	writel(0, vidc->base + VIDC_SW_RESET);
	writel(VIDC_AXI_RESET, vidc->base + VIDC_AXI_CONTROL);
	writel(0, vidc->base + VIDC_AXI_CONTROL);
	readl(vidc->base + VIDC_AXI_CONTROL);
	if (exercise_h264)
		vidc_unmap_probe_area(dev, domain, &context);
unmap_text:
	vidc_unmap_probe_area(dev, domain, &text);
detach:
	iommu_detach_device(domain, dev);
free_domain:
	iommu_domain_free(domain);
power_down:
	pm_runtime_put_sync(dev);
	return ret;
}

static int vidc_read_firmware_status(struct device *dev, bool exercise_h264, u32 *version)
{
	struct apq8064_vidc *vidc = dev_get_drvdata(dev);
	const struct firmware *fw;
	int ret;

	ret = request_firmware(&fw, VIDC_FW_NAME, dev);
	if (ret)
		return ret;
	mutex_lock(&vidc->firmware_lock);
	ret = vidc_probe_firmware(dev, vidc, fw, exercise_h264, version);
	mutex_unlock(&vidc->firmware_lock);
	release_firmware(fw);
	return ret;
}

static ssize_t firmware_version_show(struct device *dev, struct device_attribute *attr,
				     char *buf)
{
	u32 version;
	int ret;

	ret = vidc_read_firmware_status(dev, false, &version);
	if (ret)
		return ret;
	return sysfs_emit(buf, "version=0x%08x fw_status=9 sys_init=8\n", version);
}
static DEVICE_ATTR_ADMIN_RO(firmware_version);

static ssize_t h264_instances_show(struct device *dev, struct device_attribute *attr,
				   char *buf)
{
	u32 version;
	int ret;

	ret = vidc_read_firmware_status(dev, true, &version);
	if (ret)
		return ret;
	return sysfs_emit(buf, "version=0x%08x h264_dec=open-close h264_enc=open-close\n",
			  version);
}
static DEVICE_ATTR_ADMIN_RO(h264_instances);
MODULE_FIRMWARE(VIDC_FW_NAME);

static struct attribute *vidc_attrs[] = {
	&dev_attr_wrapper_version.attr,
	&dev_attr_firmware_version.attr,
	&dev_attr_h264_instances.attr,
	NULL,
};
ATTRIBUTE_GROUPS(vidc);

static int vidc_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct apq8064_vidc *vidc;
	int ret;

	vidc = devm_kzalloc(dev, sizeof(*vidc), GFP_KERNEL);
	if (!vidc)
		return -ENOMEM;
	vidc->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(vidc->base))
		return PTR_ERR(vidc->base);
	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;
	mutex_init(&vidc->firmware_lock);
	platform_set_drvdata(pdev, vidc);
	return devm_pm_runtime_enable(dev);
}

static const struct of_device_id vidc_power_match[] = {
	{ .compatible = "qcom,apq8064-vidc-power" },
	{ }
};
MODULE_DEVICE_TABLE(of, vidc_power_match);

static struct platform_driver vidc_power_driver = {
	.probe = vidc_domain_probe,
	.driver = {
		.name = "apq8064-vidc-power",
		.of_match_table = vidc_power_match,
	},
};

static const struct of_device_id vidc_match[] = {
	{ .compatible = "qcom,apq8064-vidc" },
	{ }
};
MODULE_DEVICE_TABLE(of, vidc_match);

static struct platform_driver vidc_driver = {
	.probe = vidc_probe,
	.driver = {
		.name = "apq8064-vidc",
		.of_match_table = vidc_match,
		.dev_groups = vidc_groups,
	},
};

static struct platform_driver * const vidc_drivers[] = {
	&vidc_power_driver,
	&vidc_driver,
};

static int __init vidc_init(void)
{
	return platform_register_drivers(vidc_drivers, ARRAY_SIZE(vidc_drivers));
}
module_init(vidc_init);

static void __exit vidc_exit(void)
{
	platform_unregister_drivers(vidc_drivers, ARRAY_SIZE(vidc_drivers));
}
module_exit(vidc_exit);

MODULE_DESCRIPTION("APQ8064 VIDC power domain and wrapper access");
MODULE_LICENSE("GPL");
