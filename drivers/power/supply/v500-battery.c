// SPDX-License-Identifier: GPL-2.0-only
/*
 * LG G Pad 8.3 (AWIFI), PM8921. Board data and register encodings from
 * LineageOS/android_kernel_lge_v500, 386aad263c38, board-awifi-pmic.c,
 * pm8921-{charger,bms}.c and pm8xxx-ccadc.c.
 */
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/iio/consumer.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/irqdomain.h>
#include <linux/jiffies.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_wakeup.h>
#include <linux/power/v500-battery.h>
#include <linux/power_supply.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/soc/qcom/smem.h>
#include <linux/soc/qcom/v500-charger.h>
#include <linux/suspend.h>
#include <linux/workqueue.h>
#include "v500-battery-data.h"
#include "v500-stock-bms.h"

#define CHG_BUCK_CLOCK 0x00d
#define CHG_CTRL 0x204
#define CHG_TEST 0x206
#define CHG_FSM_CAPTURE 0xc2
#define CHG_CTRL2 0x212
#define BAT_TEMP_DIS BIT(2)
#define CHG_CTRL3 0x216
#define CHG_FAILED_CLEAR BIT(0)
#define ATC_FAILED_CLEAR BIT(1)
#define USB_SUSPEND BIT(2)
#define AUTO_CHARGE BIT(7)
#define USB_LIMIT_REG 0x005
#define USB_LIMIT_MASK GENMASK(4, 2)
#define BMS_CTRL 0x224
#define BMS_S1_DELAY 0x225
#define BMS_OVERRIDE BIT(6)
#define BMS_ENABLE_VBAT BIT(5)
#define BMS_OVERRIDE_WAIT_MS 20
#define BMS_DELAY_DEFAULT 0x0b
#define BMS_TEST1 0x237
#define RESET_CC BIT(3)
#define LG_SHUTDOWN_IAVG 0x105
#define LG_SHUTDOWN_IAVG_MASK GENMASK(3, 0)
#define LG_SHUTDOWN_IAVG_BASE_MA 600
#define LG_SHUTDOWN_IAVG_STEP_MA 50
#define BMS_ALT_OUTPUT BIT(2)
#define BMS_TOLERANCES 0x232
#define BMS_IBAT_TOL GENMASK(3, 0)
#define BMS_PON_CNTRL_6 0x018
#define BMS_PON_WARM BIT(7)
#define AWIFI_SMEM_SBL_BATTERY 136
#define LG_SHUTDOWN_SOC 0x107
#define HOLD_DATA BIT(1)
#define OUTPUT_SEL GENMASK(4, 2)
#define PACK_UAH 4600000
#define STOCK_VDD_MAX_UV 4320000
#define STOCK_VDD_SAFE_UV 4500000
#define VDD_MAX_REG 0x220
#define VDD_LOOP BIT(3)
#define STOCK_RCONN_MOHM 18
#define VBATDET_REG 0x213
#define VBATDET_MASK 0x7f
#define STOCK_VBATDET_START 0x7f /* 5780 mV; comparator, not VDD_MAX */
#define STOCK_VBATDET_RESUME 0x33 /* 4260 mV, floor of 4320 - 50 mV */
#define STOCK_RESUME_PERCENT 99
#define BOOT_RESISTANCE_MOHM (102 + 18) /* AWIFI pack and connector */
#define BOOT_SAG_CHECK_MOHM 180 /* Conservative bound from AWIFI load steps */
#define BOOT_SAG_MIN_UV 3500000
#define POLL_MS 2000
#define USB_COLLAPSE_UV 4520000 /* AWIFI adaptive input threshold */
#define DCP_POLL_MS 1000
#define DCP_SETTLE_MS 100
#define DCP_RETRY_MS 300000
#define DCP_RETRY_MAX_GAP_MS 3000
#define DCP_MIN_MA 500
#define DCP_OFFMODE_MAX_MA 1300
#define DCP_NORMAL_MAX_MA 1500
#define STOCK_EOC_PERIOD_MS 10000
#define PM8921_USBIN_OV 14
#define PM8921_USBIN_VALID 15
#define PM8921_BATFET 44
#define CHARGER_INPUT_SETTLE_MS 30000
#define CHARGER_INPUT_QUIET_UA 300000
#define STOCK_TEMP_LOGO_MS 10000
#define STOCK_TEMP_ANDROID_MS 30000
#define STOCK_TEMP_REDUCED_MA 325
#define STOCK_HEARTBEAT_MS 60000
#define STOCK_LOW_SOC_HEARTBEAT_MS 20000

enum { USB, PRESENT, TEMP_OK, CHARGER_HOT, VBAT_OV, FAILED,
       FAST, TRICKLE, DONE, ATC_FAILED, VREG_OV, IRQ_COUNT };
static const char * const irq_names[] = {
	"usb", "present", "temp-ok", "charger-hot", "vbat-ov", "failed",
	"fast", "trickle", "done", "atc-failed", "vreg-ov"
};

enum v500_charge_end { EOC_NONE, EOC_DONE, EOC_TAPER };

enum v500_buck_clock_probe {
	V500_BUCK_CLOCK_OFF,
	V500_BUCK_CLOCK_WAIT_USB,
	V500_BUCK_CLOCK_WAIT_DETACH,
	V500_BUCK_CLOCK_WAIT_STEP,
	V500_BUCK_CLOCK_DONE,
};

enum v500_offmode_gate {
	OFFMODE_NONE, OFFMODE_DWELL, OFFMODE_USB_VOLTAGE, OFFMODE_VBAT_OV,
	OFFMODE_CELL_VOLTAGE, OFFMODE_CELL_DISCHARGE, OFFMODE_CELL_CHARGING,
	OFFMODE_QUIET_WAIT, OFFMODE_READY,
};

enum v500_dcp_phase { DCP_IDLE, DCP_POLL, DCP_SETTLE };

enum v500_cell_thermal { STOCK_TEMP_NORMAL, STOCK_TEMP_REDUCED, STOCK_TEMP_STOP };

struct v500_reading {
	enum v500_charge_end charge_end;
	enum v500_offmode_gate offmode_gate;
	bool lines[IRQ_COUNT];
	u16 ocv_code;
	s64 cc_discharge_uah, sample_ms;
	bool usbin_ov;
	int usbin_uv;
	unsigned long usbin_sampled;
	int cell_limit_ua;
	int board_temp;
	bool board_valid;
	bool thermal_restart;
	bool vcp, vbatdet_low;
	int bms_uv, bms_ua;
	bool bms_vi_attempted, bms_vi_valid, bms_batfet;
	bool bms_report_updated;
	int fcc_uah;
	int temp, uv, ua, uah, capacity, health, status, limit_ua, usb_type;
};

struct v500_battery {
	struct device *dev;
	struct clk *tcxo;
	bool tcxo_enabled, auto_clock;
	struct regmap *map;
	struct iio_channel *therm, *vbat, *usbin, *ref625, *ref1250;
	struct iio_channel *board_therm;
	struct regulator *therm_supply;
	struct power_supply *battery, *usb;
	struct wakeup_source *charge_monitor;
	struct delayed_work work;
	struct mutex lock;
	struct v500_reading sample;
	struct v500_stock_bms bms;
	int sbl_battery_uv;
	unsigned long charge_events;
	unsigned long stamp;
	int irq[IRQ_COUNT], gain_codes, ref_low, ref_high, error;
	int bms_batfet_irq, bms_amux_trim;
	int bms_ref_low_uv[2], bms_ref_high_uv, bms_usb_delta_uv;
	unsigned long bms_calibrated;
	int bms_calibrated_temp;
	bool bms_ref_usb;
	int saved_percent, ocv_base_uah;
	s64 initial_offset_uah;
	int usb_trim_base, programmed_ma;
	unsigned int full_input_ma;
	bool auto_charging, gauge_initialized;
	bool bl_t10;
	bool charge_fail_vbus_valid, charge_fail_vbus;
	unsigned long next_charge_heartbeat;
	bool cell_thermal_sampled;
	enum v500_cell_thermal cell_thermal;
	unsigned long next_cell_thermal;
	bool vbatdet_raised, full_gauge_pending;
	enum v500_charge_end charge_complete;
	int vcp_irq, vbatdet_irq;
	unsigned int taper_count;
	bool taper_scheduled;
	unsigned long next_taper_check;
	unsigned int board_level;
	bool test_sdp_edge, test_cdp_edge;
	enum power_supply_usb_type step_source;
	int usbin_ov_irq;
	unsigned long step_started;
	int collapse_limit_ma;
	unsigned long next_raise;
	unsigned int dcp_epoch;
	enum v500_dcp_phase dcp_phase;
	unsigned long dcp_due;
	int dcp_peak_ma;
	bool dcp_sag;
	int dcp_retry_ma;
	bool dcp_retry_probe;
	unsigned long dcp_retry_start, dcp_retry_sampled;
	bool usb_trim_table1;
	u16 last_ocv;
	bool active, stopped, voltage_fault, test_cdp_1500;
	bool hold_to_ten;
	enum v500_buck_clock_probe buck_clock_probe;
	bool trace_usb, usb_sample_valid, last_vbus;
	bool usb_suspended, vreg_level_valid, last_vreg_level;
	unsigned int usb_session;
};

/* ChipIdea can call vbus_draw from atomic context. Serialize registration
 * and scheduling only. All SSBI and IIO transactions run on the workqueue.
 */
static DEFINE_SPINLOCK(budget_lock);
static struct v500_battery *controller;
static unsigned int budget_ma;
static enum power_supply_usb_type detected_source;
static unsigned int detected_dcp_epoch;

void v500_usb_set_source(enum power_supply_usb_type source)
{
	unsigned long flags;

	spin_lock_irqsave(&budget_lock, flags);
	if (source == POWER_SUPPLY_USB_TYPE_DCP && detected_source != source)
		detected_dcp_epoch++;
	WRITE_ONCE(detected_source, source);
	if (controller && !controller->stopped)
		mod_delayed_work(system_wq, &controller->work, 0);
	spin_unlock_irqrestore(&budget_lock, flags);
}
EXPORT_SYMBOL_GPL(v500_usb_set_source);

int v500_usb_set_budget(unsigned int ma)
{
	unsigned long flags;

	spin_lock_irqsave(&budget_lock, flags);
	WRITE_ONCE(budget_ma, min(ma, 500U));
	if (controller && !controller->stopped)
		mod_delayed_work(system_wq, &controller->work, 0);
	spin_unlock_irqrestore(&budget_lock, flags);
	return 0;
}
EXPORT_SYMBOL_GPL(v500_usb_set_budget);

static int check_bits(struct regmap *map, unsigned int reg, u8 mask, u8 value)
{
	unsigned int actual;
	int ret = regmap_read(map, reg, &actual);
	if (!ret && (actual & mask) != value) {
		dev_err_ratelimited(regmap_get_device(map),
				    "register %#x readback: mask=%#x expected=%#x actual=%#x\n",
				    reg, mask, value, actual);
		ret = -EIO;
	}
	return ret;
}

static int write_checked_bits(struct regmap *map, unsigned int reg, u8 mask, u8 value,
			      bool force)
{
	int ret = regmap_update_bits_base(map, reg, mask, value, NULL, false, force);

	return ret ?: check_bits(map, reg, mask, value);
}

static int checked_bits(struct regmap *map, unsigned int reg, u8 mask, u8 value)
{
	return write_checked_bits(map, reg, mask, value, false);
}

static void stock_clear_charge_failures(struct v500_battery *b)
{
	int ret;

	/* AWIFI V20f/V30b issue two masked writes, in this order. The
	 * clear bits are commands, so force both writes without readback.
	 */
	ret = regmap_write_bits(b->map, CHG_CTRL3, ATC_FAILED_CLEAR, ATC_FAILED_CLEAR);
	ret |= regmap_write_bits(b->map, CHG_CTRL3, CHG_FAILED_CLEAR, CHG_FAILED_CLEAR);
	if (ret)
		dev_warn_ratelimited(b->dev, "PM8921 charge failure clear: %d\n", ret);
}

static void stock_dcp_retry_trace(struct v500_battery *b, const char *event,
				  const char *reason, int from_ma, int input_ma,
				  unsigned int held_ms, int usbin_uv)
{
	dev_info(b->dev,
		 "V500 stock DCP retry: event=%s session=%u boot_ns=%llu from_ma=%d input_ma=%d held_ms=%u usbin_uv=%d reason=%s\n",
		 event, b->dcp_epoch, ktime_get_boottime_ns(),
		 from_ma, input_ma, held_ms, usbin_uv, reason);
}

static void reset_dcp_retry(struct v500_battery *b, const char *reason, int usbin_uv)
{
	if (b->dcp_retry_ma || b->dcp_retry_probe)
		stock_dcp_retry_trace(b, "reset", reason, b->dcp_retry_ma,
				      b->programmed_ma, 0, usbin_uv);
	b->dcp_retry_ma = 0;
	b->dcp_retry_probe = false;
}

static int inhibit(struct v500_battery *b)
{
	reset_dcp_retry(b, "inhibit", 0);
	b->programmed_ma = 0;
	b->full_input_ma = 0;
	b->auto_charging = false;
	b->usb_suspended = true;
	b->dcp_phase = DCP_IDLE;
	b->taper_count = 0;
	b->next_taper_check = jiffies + msecs_to_jiffies(10000);
	return checked_bits(b->map, CHG_CTRL3, AUTO_CHARGE | USB_SUSPEND, USB_SUSPEND);
}

/* LG reads the factory calibration and selects one of two PM8921 trim
 * tables. The coarse current limit alone does not apply that calibration.
 */
static int read_usb_trim(struct v500_battery *b)
{
	unsigned int hi, lo, page, select;
	int ret, restore;

	ret = regmap_read(b->map, 0x09c, &hi);
	if (!ret)
		ret = regmap_read(b->map, 0x10a, &lo);
	if (!ret)
		ret = regmap_read(b->map, 0x04f, &page);
	if (ret)
		return ret;
	ret = regmap_write(b->map, 0x04f, 0x5e);
	if (!ret)
		ret = regmap_read(b->map, 0x339, &select);
	restore = regmap_write(b->map, 0x04f, page);
	if (ret || restore)
		return ret ?: restore;
	b->usb_trim_base = (hi >> 5) << 3 | (lo >> 5);
	b->usb_trim_table1 = select & BIT(6);
	return 0;
}

static const struct v500_usb_step {
	int ma;
	u8 coarse, trim1, trim2;
} usb_steps[] = {
	{ 100, 0, 0, 0 }, { 500, 1, 5, 2 }, { 700, 2, 7, 4 },
	{ 900, 4, 10, 5 }, { 1100, 5, 14, 6 }, { 1300, 6, 15, 6 },
	{ 1500, 7, 16, 6 },
};

static int usb_step_index(int ma)
{
	int i = ARRAY_SIZE(usb_steps) - 1;

	while (i && usb_steps[i].ma > ma)
		i--;
	return i;
}

static int read_vreg_level(struct v500_battery *b)
{
	bool level;
	int ret;

	ret = irq_get_irqchip_state(b->irq[VREG_OV], IRQCHIP_STATE_LINE_LEVEL, &level);
	return ret ? ret : level;
}

static void trace_vreg_level(struct v500_battery *b, const char *phase, int level)
{
	if (b->trace_usb)
		dev_info(b->dev, "V500 VREG_OV realtime: phase=%s level=%d boot_ns=%llu\n",
			 phase, level, ktime_get_boottime_ns());
}

static void v500_read_buck_clock(struct v500_battery *b, const char *phase)
{
	unsigned int value;
	int ret;

	ret = regmap_read(b->map, CHG_BUCK_CLOCK, &value);
	if (ret)
		dev_info(b->dev, "PM8921 buck clock: phase=%s reg=0x00d read_error=%d\n",
			 phase, ret);
	else
		dev_info(b->dev, "PM8921 buck clock: phase=%s reg=0x00d raw=0x%02x\n",
			 phase, value);
}

static int program_usb_step(struct v500_battery *b, const struct v500_usb_step *step,
			   int usbin_uv, enum power_supply_usb_type source, bool force)
{
	unsigned int page;
	int trim, ret, restore;

	if (b->buck_clock_probe == V500_BUCK_CLOCK_WAIT_STEP &&
	    b->programmed_ma <= 100 && step->ma > 100) {
		b->buck_clock_probe = V500_BUCK_CLOCK_DONE;
		v500_read_buck_clock(b, "before-usb-rise");
	}
	ret = force ? regmap_write_bits(b->map, USB_LIMIT_REG, USB_LIMIT_MASK, step->coarse << 2) :
		      checked_bits(b->map, USB_LIMIT_REG, USB_LIMIT_MASK, step->coarse << 2);
	if (!ret)
		ret = regmap_read(b->map, 0x04f, &page);
	if (ret)
		return ret;
	trim = max(0, b->usb_trim_base - (b->usb_trim_table1 ? step->trim1 : step->trim2));
	ret = regmap_write(b->map, 0x04f, page | 0x06);
	if (!ret)
		ret = write_checked_bits(b->map, 0x355, 0x3f, trim, force);
	restore = regmap_write(b->map, 0x04f, page);
	if (ret || restore)
		return ret ?: restore;
	if (force) {
		ret = check_bits(b->map, USB_LIMIT_REG, USB_LIMIT_MASK, step->coarse << 2);
		if (ret)
			return ret;
	}
	b->programmed_ma = step->ma;
	b->step_started = jiffies;
	b->next_raise = b->step_started + msecs_to_jiffies(POLL_MS);
	if (b->trace_usb)
		dev_info(b->dev, "USB programmed step: session=%u boot_ns=%llu source=%d mA=%d\n",
			 b->usb_session, ktime_get_boottime_ns(), source, step->ma);
	dev_info(b->dev, "USB input limit read back: %d mA (USBIN before change %d uV)\n",
		 step->ma, usbin_uv);
	if (source != POWER_SUPPLY_USB_TYPE_DCP || !b->bl_t10)
		schedule_delayed_work(&b->work, msecs_to_jiffies(100));
	return 0;
}

static int stock_usb_draw(struct v500_battery *b, struct v500_reading *r,
			  enum power_supply_usb_type source, unsigned int ma)
{
	bool suspend = ma <= 2;
	int i = usb_step_index(ma);
	int ret;

	if (b->programmed_ma == usb_steps[i].ma && b->usb_suspended == suspend &&
	    b->step_source == source) {
		r->limit_ua = suspend ? 0 : b->programmed_ma * 1000;
		return 0;
	}

	/* LG parks IUSB at code 0 before suspending. On release it opens the
	 * input first and writes the selected IUSB and factory trim separately.
	 * AUTO is controlled independently by the battery policy.
	 */
	if (b->trace_usb)
		trace_vreg_level(b, "before-usb-draw", read_vreg_level(b));
	if (!suspend) {
		ret = regmap_write_bits(b->map, CHG_CTRL3, USB_SUSPEND, 0);
		if (ret)
			return ret;
	}
	ret = program_usb_step(b, &usb_steps[i], r->usbin_uv, source, true);
	if (ret)
		return ret;
	if (suspend) {
		ret = regmap_write_bits(b->map, CHG_CTRL3, USB_SUSPEND, USB_SUSPEND);
		if (ret)
			return ret;
	}
	ret = check_bits(b->map, CHG_CTRL3, USB_SUSPEND, suspend ? USB_SUSPEND : 0);
	if (ret)
		return ret;
	b->usb_suspended = suspend;
	b->step_source = source;
	r->limit_ua = suspend ? 0 : b->programmed_ma * 1000;
	if (b->trace_usb) {
		trace_vreg_level(b, "after-usb-draw", read_vreg_level(b));
		dev_info(b->dev, "V500 stock USB current: source=%d requested_ma=%u programmed_ma=%d suspended=%u auto=%u\n",
			 source, ma, b->programmed_ma, suspend, b->auto_charging);
	}
	return 0;
}

static int set_input_limit(struct v500_battery *b, int ma, int usbin_uv,
			   enum power_supply_usb_type source)
{
	const struct v500_usb_step *step;
	int i = 0;

	/* Back off one calibrated step on sag. Retain the lower ceiling
	 * until VBUS removal, including across gadget budget changes.
	 */
	while (i + 1 < ARRAY_SIZE(usb_steps) && usb_steps[i + 1].ma <= b->programmed_ma)
		i++;
	/* At entry the input can still be suspended. At the lowest step
	 * there is no previous loaded step to fall back to: wait at 100 mA
	 * for a healthy sample without latching the startup reading.
	 */
	if (!i && usbin_uv < USB_COLLAPSE_UV)
		ma = min(ma, 100);
	else if (usbin_uv < USB_COLLAPSE_UV) {
		int ceiling = usb_steps[max(i - 1, 0)].ma;

		if (!b->collapse_limit_ma || ceiling < b->collapse_limit_ma) {
			b->collapse_limit_ma = ceiling;
			dev_info(b->dev, "USB input sag: %d uV, ceiling %d mA\n", usbin_uv, ceiling);
		}
	}
	if (b->collapse_limit_ma)
		ma = min(ma, b->collapse_limit_ma);
	while (i && usb_steps[i].ma > ma)
		i--;
	if (b->programmed_ma && time_after_eq(jiffies, b->next_raise) &&
	    i + 1 < ARRAY_SIZE(usb_steps) && usb_steps[i + 1].ma <= ma)
		i++;
	step = &usb_steps[i];
	if (b->programmed_ma == step->ma)
		return 0;
	return program_usb_step(b, step, usbin_uv, source, false);
}

static int stock_dcp_step(struct v500_battery *b, const struct v500_reading *r,
			  int i, int mode_cap_ma, const char *reason)
{
	int ret;

	ret = program_usb_step(b, &usb_steps[i], r->usbin_uv, POWER_SUPPLY_USB_TYPE_DCP, true);
	if (!ret)
		dev_info(b->dev,
			 "V500 stock DCP: %s session=%u cap_ma=%d input_ma=%d code=%u auto=%d usbin_before_uv=%d\n",
			 reason, b->dcp_epoch, mode_cap_ma, b->programmed_ma,
			 usb_steps[i].coarse, b->auto_charging, r->usbin_uv);
	return ret;
}

static void stock_dcp_sample(struct v500_battery *b, const struct v500_reading *r,
			     int mode_cap_ma, const char *phase)
{
	dev_info(b->dev,
		 "V500 stock DCP: %s session=%u cap_ma=%d input_ma=%d auto=%d fast=%d trickle=%d usbin_uv=%d cell_ua=%d\n",
		 phase, b->dcp_epoch, mode_cap_ma, b->programmed_ma, b->auto_charging,
		 r->lines[FAST], r->lines[TRICKLE], r->usbin_uv, r->ua);
}

static int stock_dcp_retry(struct v500_battery *b, const struct v500_reading *r,
			   int i, int cap, int mode_cap_ma, int sample_uv, bool eligible)
{
	unsigned long sampled = r->usbin_sampled;
	int ma = usb_steps[i].ma;
	unsigned int held_ms;
	int ret;

	if (!eligible || i >= cap) {
		reset_dcp_retry(b, "ineligible", sample_uv);
		return 0;
	}
	if (sample_uv < USB_COLLAPSE_UV) {
		reset_dcp_retry(b, "low-usbin", sample_uv);
		return 0;
	}

	/* Verify the old step under load on every sample used for the timer. */
	ret = check_bits(b->map, USB_LIMIT_REG, USB_LIMIT_MASK, usb_steps[i].coarse << 2);
	if (ret)
		return ret;
	if (b->dcp_retry_ma && (b->dcp_retry_ma != ma ||
	    time_after(sampled, b->dcp_retry_sampled + msecs_to_jiffies(DCP_RETRY_MAX_GAP_MS))))
		reset_dcp_retry(b, b->dcp_retry_ma != ma ? "input-step" : "sample-gap", sample_uv);
	if (!b->dcp_retry_ma) {
		b->dcp_retry_ma = ma;
		b->dcp_retry_start = sampled;
		stock_dcp_retry_trace(b, "armed", "healthy", ma, ma, 0, sample_uv);
	}
	b->dcp_retry_sampled = sampled;
	if (!time_after_eq(sampled, b->dcp_retry_start + msecs_to_jiffies(DCP_RETRY_MS)))
		return 0;

	held_ms = jiffies_to_msecs(sampled - b->dcp_retry_start);
	ret = stock_dcp_step(b, r, i + 1, mode_cap_ma, "retry");
	if (ret)
		return ret;
	b->dcp_retry_ma = 0;
	b->dcp_retry_probe = true;
	b->dcp_phase = DCP_SETTLE;
	b->dcp_due = b->step_started + msecs_to_jiffies(DCP_SETTLE_MS);
	stock_dcp_retry_trace(b, "probe", "healthy", ma, b->programmed_ma, held_ms, sample_uv);
	return 0;
}

static int stock_dcp_draw(struct v500_battery *b, const struct v500_reading *r,
			  int ma, int mode_cap_ma)
{
	bool charging = b->auto_charging && !b->charge_complete &&
			!r->lines[FAILED] && !r->lines[ATC_FAILED] &&
			(r->lines[FAST] || r->lines[TRICKLE]);
	bool input_only = b->full_input_ma || b->cell_thermal == STOCK_TEMP_STOP ||
			  r->thermal_restart;
	int i = usb_step_index(b->programmed_ma);
	int cap = usb_step_index(ma);
	int first = usb_step_index(DCP_MIN_MA);
	bool settled = b->dcp_phase == DCP_SETTLE;
	bool retry_eligible = charging && r->ua > 0 && r->board_valid && !b->board_level;
	bool retry_probe = settled && b->dcp_retry_probe;
	int sample_uv;
	int ret;

	if (!b->usbin)
		return -ENODATA;

	/* Qualify the loaded input at 100 mA before the adaptive ladder. */
	if (b->programmed_ma < DCP_MIN_MA) {
		b->dcp_phase = DCP_IDLE;
		if (!b->programmed_ma)
			return stock_dcp_step(b, r, 0, mode_cap_ma, "qualify");
		if (cap < first || r->usbin_uv < USB_COLLAPSE_UV ||
		    !time_after_eq(r->usbin_sampled, b->next_raise))
			return 0;
		return stock_dcp_step(b, r, first, mode_cap_ma, "start");
	}

	/* The board and charge-end caps are independent of adaptive search. */
	if (i > cap) {
		reset_dcp_retry(b, "limit", r->usbin_uv);
		ret = stock_dcp_step(b, r, cap, mode_cap_ma, "limit");
		if (!ret) {
			b->dcp_phase = DCP_SETTLE;
			b->dcp_due = b->step_started + msecs_to_jiffies(DCP_SETTLE_MS);
		}
		return ret;
	}
	if (b->dcp_retry_ma && (!retry_eligible || r->usbin_uv < USB_COLLAPSE_UV))
		reset_dcp_retry(b, retry_eligible ? "low-usbin" : "ineligible", r->usbin_uv);
	if (b->dcp_phase == DCP_IDLE) {
		if (!charging && !input_only)
			return 0;
		b->dcp_phase = DCP_POLL;
		b->dcp_due = jiffies + msecs_to_jiffies(2 * DCP_POLL_MS);
		if (charging)
			stock_dcp_sample(b, r, mode_cap_ma, "active");
		return 0;
	}
	if (!time_after_eq(r->usbin_sampled, b->dcp_due))
		return 0;
	if (!charging && !input_only && !settled) {
		b->dcp_phase = DCP_IDLE;
		return 0;
	}
	sample_uv = r->usbin_uv;

	/* AWIFI writes the next trim/code first, then waits for a new ADC
	 * conversion under load. A prior or early sample cannot decide sag.
	 */
	if (!settled && !b->dcp_sag && charging && !b->board_level && i < cap) {
		ret = stock_dcp_step(b, r, i + 1, mode_cap_ma, "raise");
		if (ret)
			return ret;
		b->dcp_phase = DCP_SETTLE;
		b->dcp_due = b->step_started + msecs_to_jiffies(DCP_SETTLE_MS);
		return 0;
	}

	b->dcp_phase = DCP_POLL;
	b->dcp_due = jiffies + msecs_to_jiffies(DCP_POLL_MS);
	if (sample_uv < USB_COLLAPSE_UV) {
		if (!b->dcp_sag || i > first)
			stock_dcp_sample(b, r, mode_cap_ma, "sag");
		b->dcp_sag = true;
		b->dcp_retry_probe = false;
		reset_dcp_retry(b, "sag", sample_uv);
		if (i > first) {
			ret = stock_dcp_step(b, r, i - 1, mode_cap_ma, "lower");
			if (!ret && retry_probe)
				stock_dcp_retry_trace(b, "rollback", "sag", usb_steps[i].ma,
						      b->programmed_ma, 0, sample_uv);
			return ret;
		}
		return 0;
	}
	if (retry_probe) {
		b->dcp_retry_probe = false;
		stock_dcp_retry_trace(b, "settled",
				      retry_eligible ?
					"healthy" : "hold",
				      usb_steps[i - 1].ma, b->programmed_ma, 0, sample_uv);
	}
	if (b->dcp_sag)
		return stock_dcp_retry(b, r, i, cap, mode_cap_ma, sample_uv, retry_eligible);

	if (settled)
		stock_dcp_sample(b, r, mode_cap_ma, "settled");
	else if (!b->dcp_sag && charging && b->programmed_ma == mode_cap_ma &&
		 b->dcp_peak_ma != mode_cap_ma) {
		/* A different ceiling is valid only after the actual boot-mode
		 * handoff. A measured sag remains sticky across that handoff.
		 */
		b->dcp_peak_ma = mode_cap_ma;
		stock_dcp_sample(b, r, mode_cap_ma, "ceiling");
	}
	return 0;
}

static int force_charger_clock(struct v500_battery *b)
{
	/* LG votes for TCXO D0 before switching the charger register clock. */
	static const struct reg_sequence clock_setup[] = {
		{ CHG_TEST, 0xd1 }, { CHG_TEST, 0xd3 }, { CHG_TEST, 0xd1 },
		{ CHG_TEST, 0xd5, 183 }, { CHG_TEST, 0xd1 }, { CHG_TEST, 0xd0, 32 },
		{ CHG_TEST, 0xd1 }, { CHG_TEST, 0xd3 }
	};

	msleep(4);
	return regmap_multi_reg_write(b->map, clock_setup, ARRAY_SIZE(clock_setup));
}

static int stock_vbatdet(struct v500_battery *b, bool start)
{
	int ret;

	ret = checked_bits(b->map, VBATDET_REG, VBATDET_MASK,
			   start ? STOCK_VBATDET_START : STOCK_VBATDET_RESUME);
	if (!ret)
		b->vbatdet_raised = start;
	return ret;
}

static void stock_read_shutdown_iavg(struct v500_battery *b)
{
	unsigned int stored = 0;

	if (b->saved_percent < 0)
		return;
	if (regmap_read(b->map, LG_SHUTDOWN_IAVG, &stored))
		stored = 0;
	stored &= LG_SHUTDOWN_IAVG_MASK;
	b->bms.shutdown_iavg_ma = LG_SHUTDOWN_IAVG_BASE_MA;
	if (stored)
		b->bms.shutdown_iavg_ma += LG_SHUTDOWN_IAVG_STEP_MA * (stored + 1);
}

static void stock_backup_soc_iavg(struct v500_battery *b,
				 const struct v500_reading *r)
{
	unsigned int stored = 0;

	if (b->bms.uuc_iavg_ma > LG_SHUTDOWN_IAVG_BASE_MA)
		stored = (b->bms.uuc_iavg_ma - LG_SHUTDOWN_IAVG_BASE_MA) /
			LG_SHUTDOWN_IAVG_STEP_MA;
	if (regmap_update_bits(b->map, LG_SHUTDOWN_IAVG, LG_SHUTDOWN_IAVG_MASK,
			       stored & LG_SHUTDOWN_IAVG_MASK))
		dev_warn_ratelimited(b->dev, "Could not save BMS average current\n");
	if (r->temp > 50 &&
	    regmap_write(b->map, LG_SHUTDOWN_SOC, b->bms.persist_soc ?: 0xff))
		dev_warn_ratelimited(b->dev, "Could not save BMS state of charge\n");
}

static int start_pmic(struct v500_battery *b)
{
	const unsigned int ibat_safe_ma = b->bl_t10 ? 1475 : 475;
	/*
	 * The AWIFI BL-T10 profile in LG's driver uses the 512-minute
	 * PM8921 limit based on the learned pack capacity.
	 */
	const unsigned int tchg_max = b->bl_t10 ? (512 - 1) / 4 : (180 - 1) / 4;
	const struct { u16 reg; u8 mask, value; } settings[] = {
		{ CHG_CTRL2, 0x07, b->bl_t10 ? BAT_TEMP_DIS | 0x02 : 0x02 },
		{ 0x221, 0x7f, ((b->bl_t10 ? STOCK_VDD_SAFE_UV : 4320000) - 3240000) / 20000 },
		{ VDD_MAX_REG, 0xff, ((b->bl_t10 ? STOCK_VDD_MAX_UV : 4200000) - 3240000) / 20000 },
		{ VBATDET_REG, VBATDET_MASK, b->bl_t10 ? STOCK_VBATDET_START : (4140 - 3240) / 20 },
		{ 0x210, 0x3f, (ibat_safe_ma - 225) / 50 }, /* battery safety current */
		{ 0x205, 0x3f, (475 - 225) / 50 }, /* fast-charge current */
		{ 0x215, 0x0f, (200 - 50) / 10 }, /* termination current */
		{ 0x217, 0x1f, (4400 - 3800) / 100 }, /* USB voltage regulation */
		{ 0x21b, 0x7f, tchg_max }, /* hardware safety timer */
	};
	unsigned int ctrl, stored;
	int i, ret;

	ret = force_charger_clock(b);
	if (!ret)
		ret = inhibit(b);
	/* LG's battery-backed scratch is valid across a warm restart with
	 * the same pack. VREF is cleared by hardware on battery removal.
	 */
	b->saved_percent = -1;
	if (!ret && !regmap_read(b->map, CHG_CTRL, &ctrl) && (ctrl & BIT(7)) &&
	    !regmap_read(b->map, LG_SHUTDOWN_SOC, &stored)) {
		if (stored == 0xff)
			b->saved_percent = 0;
		else if (stored > 0 && stored <= 100)
			b->saved_percent = stored;
	}
	if (!ret && b->bl_t10)
		stock_read_shutdown_iavg(b);
	if (!ret)
		ret = checked_bits(b->map, CHG_CTRL, BIT(7), BIT(7));
	if (!ret)
		ret = checked_bits(b->map, BMS_CTRL, BIT(7) | BIT(0), BIT(7) | BIT(0));
	/* Measurement-only boots leave the existing pack thresholds intact. */
	if (ret || !b->active)
		return ret;
	ret = checked_bits(b->map, USB_LIMIT_REG, USB_LIMIT_MASK, 0);
	if (!ret)
		ret = checked_bits(b->map, 0x007, BIT(6), BIT(6));
	for (i = 0; !ret && i < ARRAY_SIZE(settings); i++)
		ret = checked_bits(b->map, settings[i].reg, settings[i].mask, settings[i].value);
	if (!ret && b->bl_t10) {
		b->vbatdet_raised = true;
		ret = checked_bits(b->map, 0x214, 0xff, 0xf9); /* VTRKL 2800 mV, VWEAK 3000 mV */
		if (!ret)
			ret = checked_bits(b->map, 0x211, 0x0f, 0x0a); /* ITRKL 150 mA */
		if (!ret)
			dev_info(b->dev, "BL-T10 charge registers verified: VDD_MAX=4320 mV VDD_SAFE=4500 mV VBATDET=5780 mV VIN_MIN=4400 mV IBAT_SAFE=%u mA ITERM=200 mA TCHG_MAX=0x%02x\n",
				 ibat_safe_ma, tchg_max);
	}
	if (!ret)
		ret = read_usb_trim(b);
	return ret;
}

/* Full-scale and offset trims share the PMIC page selector. Restore the
 * original selector on every path after enabling the trim page.
 */
static int read_gain(struct v500_battery *b)
{
	unsigned int saved, v[4], trim;
	int i, ret, restore;

	ret = regmap_read(b->map, 0x04f, &saved);
	if (ret)
		return ret;
	ret = regmap_update_bits(b->map, 0x04f, 0x06, 0x06);
	for (i = 0; !ret && i < ARRAY_SIZE(v); i++)
		ret = regmap_read(b->map, 0x34a + i, &v[i]);
	if (!ret && b->bl_t10) {
		ret = regmap_read(b->map, 0x339, &trim); /* test program revision */
		if (!ret && (trim & 0x0f) < 9) {
			ret = regmap_read(b->map, 0x322, &trim); /* AMUX_TRIM_2 */
			if (!ret)
				b->bms_amux_trim = abs(0x49 - (int)trim);
		}
	}
	restore = regmap_update_bits(b->map, 0x04f, 0x06, saved & 0x06);
	if (ret || restore)
		return ret ?: restore;
	b->gain_codes = (v[2] * 256 + v[3]) - (v[0] * 256 + v[1]);
	/* Reference driver accepts 20 to 30 mV for the nominal 25 mV trim. */
	if (b->gain_codes * 542535LL < 20000LL * 100000 ||
	    b->gain_codes * 542535LL > 30000LL * 100000)
		return -ERANGE;
	return 0;
}

static int thermistor_temp(struct iio_channel *channel, const u16 *table,
			   size_t count, int *temp)
{
	int i, mv, ret = iio_read_channel_processed(channel, &mv);

	if (ret < 0)
		return ret;
	if (mv > table[0] || mv < table[count - 1])
		return -ERANGE;
	for (i = 1; i < count; i++) {
		if (mv >= table[i]) {
			*temp = (i - 31) * 10 + (table[i - 1] - mv) * 10 /
				(table[i - 1] - table[i]);
			return 0;
		}
	}
	return -ERANGE;
}

static int read_board_temp(struct v500_battery *b, int *temp)
{
	int ret, off;

	ret = regulator_enable(b->therm_supply);
	if (ret)
		return ret;
	ret = thermistor_temp(b->board_therm, board_thermistor_mv,
			      ARRAY_SIZE(board_thermistor_mv), temp);
	off = regulator_disable(b->therm_supply);
	return ret ?: off;
}

static int ocv_capacity(int mv, int temp)
{
	static const int temperatures[] = { -200, 0, 250, 400, 600 };
	int i, col = 1, prev = 0;

	temp = clamp(temp, -200, 600);
	while (col < ARRAY_SIZE(temperatures) - 1 && temp > temperatures[col])
		col++;
	for (i = 0; i < ARRAY_SIZE(ocv_table); i++) {
		const int *row = ocv_table[i].mv;
		int voltage = row[col - 1] + (row[col] - row[col - 1]) *
			(temp - temperatures[col - 1]) / (temperatures[col] - temperatures[col - 1]);
		if (mv >= voltage) {
			int pc = ocv_table[i].percent * 1000;
			if (!i)
				return pc;
			return pc + (mv - voltage) * (ocv_table[i - 1].percent * 1000 - pc) /
				(prev - voltage);
		}
		prev = voltage;
	}
	return 0;
}

static int read_word(struct v500_battery *b, unsigned int mux, u16 *word)
{
	unsigned int lo, hi;
	int ret = regmap_update_bits(b->map, BMS_CTRL, OUTPUT_SEL, mux << 2);

	if (!ret)
		ret = regmap_read(b->map, 0x230, &lo);
	if (!ret)
		ret = regmap_read(b->map, 0x231, &hi);
	if (!ret)
		*word = (hi << 8) | lo;
	return ret;
}

static int bms_xoadc_uv(unsigned int raw)
{
	return raw > 0x6000 ? (raw - 0x6000) * 97656 / 1000 : 0;
}

static int stock_bms_calibrate(struct v500_battery *b, const struct v500_reading *r)
{
	bool usb = r->lines[USB];
	int low, high, delta, ret;

	/* AWIFI recalibrates on a USB change, after 600 s or a >2 C swing. */
	if (b->bms_ref_high_uv && usb == b->bms_ref_usb &&
	    abs(r->temp - b->bms_calibrated_temp) <= 20 &&
	    time_before(jiffies, b->bms_calibrated + msecs_to_jiffies(600000)))
		return 0;
	ret = iio_read_channel_raw(b->ref1250, &high);
	if (ret < 0)
		return ret;
	ret = iio_read_channel_raw(b->ref625, &low);
	if (ret < 0)
		return ret;
	high = bms_xoadc_uv(high);
	low = bms_xoadc_uv(low);
	if (!low || high <= low)
		return -ERANGE;

	b->bms_ref_high_uv = high;
	b->bms_ref_low_uv[usb] = low;
	b->bms_ref_usb = usb;
	b->bms_calibrated = jiffies;
	b->bms_calibrated_temp = r->temp;
	if (b->bms_ref_low_uv[0] && b->bms_ref_low_uv[1]) {
		delta = b->bms_ref_low_uv[1] - b->bms_ref_low_uv[0];
		if (delta > 1000)
			b->bms_usb_delta_uv = delta;
	}
	return 0;
}

static int stock_bms_vbat_uv(struct v500_battery *b, u16 raw)
{
	int uv = bms_xoadc_uv(raw);
	int low = b->bms_ref_low_uv[b->bms_ref_usb];
	int delta = b->bms_ref_usb ? b->bms_usb_delta_uv : 0;
	int span = b->bms_ref_high_uv - low - delta;

	if (uv && span > 0)
		uv = 625000 + delta + div_s64((s64)(uv - low - delta) * 625000, span);

	return div_s64((s64)uv * 3000000, 1000000 + 410 * b->bms_amux_trim);
}

static int stock_bms_cell_ua(struct v500_battery *b, s16 raw)
{
	int uv = div_s64((s64)raw * 542535, 100000);
	int gain_uv = div_s64(b->gain_codes * 542535LL, 100000);

	/* Stock reports discharge positive. The 6.1 battery ABI is opposite. */
	return -div_s64((s64)uv * 25000, gain_uv) * 100;
}

static int read_bms_vi(struct v500_battery *b, struct v500_reading *r)
{
	const u8 override = BMS_OVERRIDE | BMS_ENABLE_VBAT;
	u16 sense, vbat;
	int ret, cleanup, delay;

	r->bms_vi_attempted = true;
	r->bms_vi_valid = false;
	ret = irq_get_irqchip_state(b->bms_batfet_irq, IRQCHIP_STATE_LINE_LEVEL, &r->bms_batfet);
	if (ret)
		return -EAGAIN;
	if (r->bms_batfet) {
		ret = stock_bms_calibrate(b, r);
		if (ret)
			return -EAGAIN;
		ret = checked_bits(b->map, BMS_S1_DELAY, 0xff, 0);
		if (!ret)
			ret = checked_bits(b->map, BMS_CTRL, override, override);
		if (!ret)
			msleep(BMS_OVERRIDE_WAIT_MS);
	} else {
		/* Stock uses a separate VBAT ADC when the BATFET is open. */
		ret = iio_read_channel_processed(b->vbat, &r->bms_uv);
		if (ret < 0)
			return -EAGAIN;
		ret = 0;
	}
	if (!ret)
		ret = checked_bits(b->map, BMS_CTRL, HOLD_DATA, HOLD_DATA);
	if (!ret)
		ret = read_word(b, 6, &sense); /* VSENSE_AVG */
	if (!ret && r->bms_batfet)
		ret = read_word(b, 7, &vbat); /* VBATT_AVG */
	cleanup = checked_bits(b->map, BMS_CTRL, HOLD_DATA | override, 0);
	delay = r->bms_batfet ?
		checked_bits(b->map, BMS_S1_DELAY, 0xff, BMS_DELAY_DEFAULT) : 0;
	/* A missing pair is retryable. An unknown PMIC mode is not safe to use. */
	if (cleanup || delay)
		return -EIO;
	if (ret)
		return -EAGAIN;

	if (r->bms_batfet)
		r->bms_uv = stock_bms_vbat_uv(b, vbat);
	if (r->bms_uv < 2500000 || r->bms_uv > 4500000)
		return -EAGAIN;
	r->bms_ua = stock_bms_cell_ua(b, sense);
	r->bms_vi_valid = true;
	return 0;
}

static int boot_ocv_mv(const struct v500_reading *r, int resistance_mohm)
{
	return div_s64((s64)r->uv * 1000 - (s64)r->ua * resistance_mohm,
		       1000000);
}

static int gauge_capacity(int uah, bool charger_boot)
{
	int scale = charger_boot ? 103 : 104;

	return min(100, DIV_ROUND_CLOSEST(uah, PACK_UAH / 100) * scale / 101);
}

static int read_captured_fsm(struct v500_battery *b);

static int v500_sbl_battery_uv(void)
{
	const __le32 *entry;
	size_t size;
	unsigned int mv;

	/* SMEM_ID_VENDOR2 in both AWIFI Stock binaries. The high half is a
	 * boot-loader status word and is not part of the voltage.
	 */
	entry = qcom_smem_get(QCOM_SMEM_HOST_ANY, AWIFI_SMEM_SBL_BATTERY, &size);
	if (IS_ERR(entry) || size < sizeof(*entry))
		return 0;
	mv = le32_to_cpu(READ_ONCE(*entry)) & 0xffff;
	return mv >= 2500 && mv <= 4500 ? mv * 1000 : 0;
}

static int v500_bms_reset_cc(struct v500_battery *b)
{
	int ret, release;

	ret = checked_bits(b->map, BMS_TEST1, RESET_CC, RESET_CC);
	if (!ret)
		udelay(100);
	release = checked_bits(b->map, BMS_TEST1, RESET_CC, 0);
	return ret ?: release;
}

static struct v500_bms_sample v500_bms_input(const struct v500_reading *r)
{
	return (struct v500_bms_sample) {
		.ocv_code = r->ocv_code, .cc_discharge_uah = r->cc_discharge_uah,
		.temp_dc = r->temp, .boot_s = div_s64(r->sample_ms, 1000),
		.monotonic_us = ktime_to_us(ktime_get()),
		.cell_uv = r->bms_vi_valid ? r->bms_uv : r->uv,
		.cell_ua = r->bms_vi_valid ? r->bms_ua : r->ua,
		.vi_valid = r->bms_vi_valid, .batfet = r->bms_batfet,
		.charger_boot = v500_charger_active(),
	};
}

static int v500_bms_pon(struct v500_battery *b, struct v500_reading *r,
			struct v500_bms_sample *s, s32 raw_cc)
{
	unsigned int pon;
	bool retry = b->bms.warm_pon_pending;
	bool warm;
	u16 sense;
	int ret, release, i, estimate_uv = 0;

	if (!b->bms.initialized)
		b->sbl_battery_uv = v500_sbl_battery_uv();
	warm = retry || (!regmap_read(b->map, BMS_PON_CNTRL_6, &pon) &&
			 (pon & BMS_PON_WARM));
	if (s->ocv_uv > 0) {
		ret = checked_bits(b->map, BMS_TEST1, BMS_ALT_OUTPUT, BMS_ALT_OUTPUT);
		if (!ret)
			ret = read_word(b, 6, &sense);
		release = checked_bits(b->map, BMS_TEST1, BMS_ALT_OUTPUT, 0);
		if (ret || release)
			return ret ?: release;
		/* First MBG result is 15 mV high before settling. MUX 6 in
		 * the alternative bank is the current sampled with this OCV.
		 */
		s->ocv_uv -= 15000;
		s->ocv_uv -= div_s64((s64)stock_bms_cell_ua(b, (s16)sense) *
				     (V500_BMS_RBATT_MOHM + V500_BMS_RCONN_MOHM), 1000);
	}
	if (warm || raw_cc > 0x00110000 || (s->ocv_uv < 2000000 && raw_cc > 0)) {
		for (i = 0; i < 3; i++) {
			int uv;

			msleep(100);
			ret = read_bms_vi(b, r);
			if (ret == -EAGAIN)
				break;
			if (ret)
				return ret;
			uv = r->bms_uv - div_s64((s64)r->bms_ua *
				(V500_BMS_RBATT_MOHM + V500_BMS_RCONN_MOHM), 1000);
			estimate_uv = i ? min(estimate_uv, uv) : uv;
		}
		if (i == 3 && estimate_uv > 0) {
			if (!retry && b->sbl_battery_uv) {
				if (estimate_uv > b->sbl_battery_uv + 70000)
					estimate_uv = b->sbl_battery_uv + 20000;
				else if (estimate_uv < b->sbl_battery_uv)
					estimate_uv = b->sbl_battery_uv;
			}
			ret = v500_bms_reset_cc(b);
			if (ret)
				return ret;
			*s = v500_bms_input(r);
			s->ocv_uv = estimate_uv;
			s->cc_discharge_uah = 0;
			r->cc_discharge_uah = 0;
			r->sample_ms = ktime_to_ms(ktime_get_boottime());
			b->bms.charge_cc_epoch_valid = false;
		}
	}
	if (s->ocv_uv <= 0)
		return -ERANGE;
	if (retry) {
		b->bms.ocv_uv = s->ocv_uv;
		b->bms.ocv_temp_dc = s->temp_dc;
		b->bms.last_cc_uah = 0;
		b->bms.warm_pon_pending = false;
	}
	return 0;
}

static int v500_stock_gauge(struct v500_battery *b, struct v500_reading *r,
			   s32 raw_cc)
{
	struct v500_bms_sample s = v500_bms_input(r);
	struct v500_stock_bms *m = &b->bms;
	bool calculated, reported;
	bool retry = m->warm_pon_pending;
	int ret;

	s.ocv_uv = stock_bms_vbat_uv(b, r->ocv_code);
	if (!m->initialized || retry) {
		ret = v500_bms_pon(b, r, &s, raw_cc);
		if (ret)
			return ret;
	} else if (s.ocv_uv <= 0) {
		return -ERANGE;
	}
	if (m->initialized && m->last_ocv_code != r->ocv_code && !r->bms_vi_valid) {
		ret = read_bms_vi(b, r);
		if (ret && ret != -EAGAIN)
			return ret;
		if (!ret) {
			s.vi_valid = true;
			s.batfet = r->bms_batfet;
			s.cell_uv = r->bms_uv;
			s.cell_ua = r->bms_ua;
		}
	}
	if (retry)
		m->warm_pon_pending = true;
	calculated = v500_bms_calculate(m, &s, b->saved_percent, b->sbl_battery_uv);
	m->warm_pon_pending = false;
	if (m->after_resume)
		m->recalc_on_resume = calculated;
	reported = v500_bms_report(m, s.monotonic_us);
	r->bms_report_updated = calculated || reported;
	r->fcc_uah = m->fcc_uah;
	r->uah = clamp_t(s64, (s64)v500_bms_rc(m) - s.cc_discharge_uah, 0, m->fcc_uah);
	if (r->bms_report_updated)
		m->display_soc = v500_bms_display_soc(m, r->uv, s.charger_boot);
	r->capacity = m->display_soc;
	b->gauge_initialized = true;
	return 0;
}

static void v500_stock_bms_charging(struct v500_battery *b,
				    struct v500_reading *r)
{
	struct v500_stock_bms *m = &b->bms;
	struct v500_bms_sample s = v500_bms_input(r);
	bool charging;
	int fsm, ret;

	if (!m->initialized)
		return;
	if (!r->lines[USB] || b->charge_complete) {
		charging = false;
	} else {
		fsm = regmap_write(b->map, CHG_TEST, CHG_FSM_CAPTURE);
		if (!fsm)
			fsm = read_captured_fsm(b);
		if (fsm < 0) {
			dev_warn_ratelimited(b->dev, "PM8921 charger FSM sample: %d\n", fsm);
			return;
		}
		/* AWIFI bms_notify_check(): ATC 2A/2B, ON_CHG+BAT, FAST, TRKL. */
		charging = fsm == 2 || fsm == 18 || fsm == 6 || fsm == 7 || fsm == 8;
	}
	if (charging == m->charging)
		return;
	ret = checked_bits(b->map, BMS_TOLERANCES, BMS_IBAT_TOL,
			   charging ? 0x03 : 0x0f);
	if (ret)
		dev_warn_ratelimited(b->dev, "BMS IBAT tolerance update: %d\n", ret);
	if (charging)
		v500_bms_charge_start(m, &s);
	else
		v500_bms_charge_end(m, &s, false);
}

static int read_gauge(struct v500_battery *b, struct v500_reading *r)
{
	u16 ocv, sense, hi, lo;
	int ocv_mv, ret, release;
	s32 raw_cc;
	s64 cc_uv, cc_uah, remaining;
	bool first = !b->gauge_initialized;

	ret = regmap_update_bits(b->map, BMS_CTRL, HOLD_DATA, HOLD_DATA);
	if (ret)
		return ret;
	ret = read_word(b, 5, &ocv);
	if (!ret)
		ret = read_word(b, 6, &sense);
	if (!ret)
		ret = read_word(b, 3, &hi);
	if (!ret)
		ret = read_word(b, 4, &lo);
	release = regmap_update_bits(b->map, BMS_CTRL, HOLD_DATA, 0);
	if (ret || release)
		return ret ?: release;
	ocv_mv = 1875 + div_s64(1875LL * (ocv - b->ref_low), b->ref_high - b->ref_low);
	if (!b->bl_t10 && (ocv_mv < 2500 || ocv_mv > 4400))
		return -ERANGE;
	/* Positive current and charge counter mean charge into the cell.
	 * The PM8921 itself counts discharge positive across the 10 mOhm shunt.
	 */
	r->ua = div_s64(-(s64)(s16)sense * 2500000, b->gain_codes);
	raw_cc = (s32)((u32)hi << 16 | lo);
	cc_uv = div_s64((s64)raw_cc * 868056, 10000);
	cc_uv = div_s64(cc_uv * 25000, div_s64(b->gain_codes * 542535LL, 100000));
	cc_uah = div_s64(cc_uv * 56 * 100, 32764 * 3600);
	r->ocv_code = ocv;
	r->cc_discharge_uah = cc_uah;
	r->sample_ms = ktime_to_ms(ktime_get_boottime());
	if (b->bl_t10)
		return v500_stock_gauge(b, r, raw_cc);
	r->fcc_uah = PACK_UAH;
	/* Keep the temperature associated with a given rest-voltage event.
	 * Cooling during a display-off interval is not a coulomb transfer.
	 */
	if (!b->gauge_initialized || b->last_ocv != ocv) {
		b->ocv_base_uah = div_s64((s64)ocv_capacity(ocv_mv, r->temp) * PACK_UAH, 100000);
		b->initial_offset_uah = 0;
		b->last_ocv = ocv;
	}
	remaining = b->ocv_base_uah - cc_uah;
	if (!b->gauge_initialized) {
		int live_mv = boot_ocv_mv(r, BOOT_RESISTANCE_MOHM);
		s64 start, live_uah, sag_uah = -1;
		bool use_live;

		if (live_mv < 2500 || live_mv > 4500)
			return -ERANGE;
		live_uah = div_s64((s64)ocv_capacity(live_mv, r->temp) * PACK_UAH, 100000);
		/* A warm reboot can retain the OCV from before a discharge.
		 * Re-anchor at the current counter without resetting the PMIC.
		 * Subsequent samples on this OCV then account only for net flow.
		 */
		use_live = abs(remaining - live_uah) > PACK_UAH / 4;
		start = use_live ? live_uah : remaining;
		if (b->saved_percent >= 0) {
			int saved = b->saved_percent * (PACK_UAH / 100);
			/* A retained high OCV can pass the fallback threshold while
			 * the live estimate still supports the saved lower SOC.
			 */
			bool live_supports_saved = !use_live && r->ua < 0 &&
				saved <= live_uah && live_uah < remaining &&
				live_uah - saved <= PACK_UAH / 4;

			/* An aged pack can sag more under boot load than the nominal
			 * model predicts. Use the higher resistance only to validate
			 * a higher saved SOC when the latched OCV was discarded.
			 */
			if (use_live && saved - start > PACK_UAH / 4 &&
			    r->ua < 0 && r->uv >= BOOT_SAG_MIN_UV) {
				int sag_mv = boot_ocv_mv(r, BOOT_SAG_CHECK_MOHM);

				sag_uah = div_s64((s64)ocv_capacity(sag_mv, r->temp) * PACK_UAH,
						  100000);
			}
			if (abs(saved - start) <= PACK_UAH / 4 || live_supports_saved ||
			    (sag_uah >= 0 && saved - sag_uah <= PACK_UAH / 4))
				start = saved;
		}
		b->initial_offset_uah = start - remaining;
		b->gauge_initialized = true;
		dev_info(b->dev, "boot gauge: LG saved=%d%% OCV=%d mV CC=%lld uAh estimate=%lld uAh live=%d mV start=%lld uAh sag_estimate=%lld uAh\n",
			 b->saved_percent, ocv_mv, cc_uah, remaining, live_mv, start, sag_uah);
	}
	remaining += b->initial_offset_uah;
	if (remaining < -PACK_UAH / 10 || remaining > PACK_UAH * 11 / 10)
		return -ERANGE;
	r->uah = clamp_t(s64, remaining, 0, PACK_UAH);
	r->capacity = gauge_capacity(r->uah, v500_charger_active());
	if (first)
		dev_info(b->dev, "first battery sample: %d%% %d uV %d uA %d uAh counter=%lld uAh\n",
			 r->capacity, r->uv, r->ua, r->uah, cc_uah);
	return 0;
}

static int anchor_full_gauge(struct v500_battery *b, struct v500_reading *r)
{
	struct v500_stock_bms *m = &b->bms;
	struct v500_bms_sample end = v500_bms_input(r);
	int ret;

	ret = v500_bms_reset_cc(b);
	if (ret)
		return ret;
	dev_info(b->dev, "BMS CC reset at PMIC full: OCV=%u old_cc=%lld uAh\n",
		 r->ocv_code, r->cc_discharge_uah);
	b->full_gauge_pending = false;
	v500_bms_charge_end(m, &end, true);
	ret = checked_bits(b->map, BMS_TOLERANCES, BMS_IBAT_TOL, 0x0f);
	if (ret)
		dev_warn_ratelimited(b->dev, "BMS IBAT tolerance at EOC: %d\n", ret);
	m->ocv_uv = STOCK_VDD_MAX_UV;
	m->ocv_temp_dc = r->temp;
	m->last_ocv_code = r->ocv_code;
	m->full_anchor = true;
	m->last_cc_uah = 0;
	m->calculated_soc = 100;
	m->reported_soc = 100;
	m->persist_soc = 100;
	m->display_soc = 100;
	ret = read_gauge(b, r);
	if (!ret) {
		r->bms_report_updated = true;
		r->capacity = 100;
	}
	return ret;
}

static enum v500_cell_thermal stock_cell_thermal(enum v500_cell_thermal state,
						int temp, int uv)
{
	bool normal = temp > -50 && temp < 420;

	/* AWIFI compares the ADC value after integer conversion to mV. */
	if (state == STOCK_TEMP_STOP)
		return normal ? STOCK_TEMP_NORMAL : STOCK_TEMP_STOP;
	if (temp > 550 || temp < -100 || (temp >= 450 && uv / 1000 > 4000))
		return STOCK_TEMP_STOP;
	if (temp >= 450)
		return STOCK_TEMP_REDUCED;
	return normal ? STOCK_TEMP_NORMAL : state;
}

static bool check_stock_cell_thermal(struct v500_battery *b,
				     struct v500_reading *r,
				     bool charger_boot)
{
	enum v500_cell_thermal old = b->cell_thermal;

	if (!b->bl_t10 || !b->active ||
	    (b->cell_thermal_sampled && time_before(jiffies, b->next_cell_thermal)))
		return false;

	b->cell_thermal_sampled = true;
	b->next_cell_thermal = jiffies + msecs_to_jiffies(charger_boot ?
							STOCK_TEMP_LOGO_MS : STOCK_TEMP_ANDROID_MS);
	b->cell_thermal = stock_cell_thermal(old, r->temp, r->uv);
	r->thermal_restart = old == STOCK_TEMP_STOP && b->cell_thermal == STOCK_TEMP_NORMAL;
	if (old != b->cell_thermal)
		dev_info(b->dev, "BL-T10 cell thermal: state=%d->%d temp=%d dC cell=%d uV\n",
			 old, b->cell_thermal, r->temp, r->uv);
	return true;
}

static int stock_thermal_health(const struct v500_battery *b,
				const struct v500_reading *r)
{
	bool stopped = b->cell_thermal == STOCK_TEMP_STOP;

	if (r->temp > 550 || (stopped && r->temp >= 420))
		return POWER_SUPPLY_HEALTH_OVERHEAT;
	if (r->temp < -100 || (stopped && r->temp <= -50))
		return POWER_SUPPLY_HEALTH_COLD;
	return POWER_SUPPLY_HEALTH_GOOD;
}

/* PM8921 VBAT_OV tracks the programmed recharge threshold. BL-T10 uses
 * the stock hardware VDD_SAFE and the independent USBIN_OV comparator.
 */
static int pack_health(const struct v500_battery *b, const struct v500_reading *r)
{
	bool stock_temp = b->bl_t10 && b->active;

	if (r->usbin_ov || (!b->bl_t10 && r->uv >= 4320000))
		return POWER_SUPPLY_HEALTH_OVERVOLTAGE;
	if (r->lines[CHARGER_HOT] || (!stock_temp && r->temp >= 420))
		return POWER_SUPPLY_HEALTH_OVERHEAT;
	if (!stock_temp && r->temp < 100)
		return POWER_SUPPLY_HEALTH_COLD;
	if ((!b->bl_t10 && (r->lines[FAILED] || r->lines[ATC_FAILED])) ||
	    (!stock_temp && !r->lines[TEMP_OK]))
		return POWER_SUPPLY_HEALTH_UNSPEC_FAILURE;
	return POWER_SUPPLY_HEALTH_GOOD;
}

/* LG's pm_chg_get_fsm_state(): capture once before inhibiting. Only
 * read the captured banks after the input shutdown has been issued.
 */
static int read_captured_fsm(struct v500_battery *b)
{
	unsigned int low, high;
	int ret;

	ret = regmap_write(b->map, CHG_TEST, 0x70);
	if (!ret)
		ret = regmap_read(b->map, CHG_TEST, &low);
	if (!ret)
		ret = regmap_write(b->map, CHG_TEST, 0x40);
	if (!ret)
		ret = regmap_read(b->map, CHG_TEST, &high);
	return ret ? ret : (int)((low & 0xf) | ((high & 1) << 4));
}

static int sample_pack(struct v500_battery *b, struct v500_reading *r)
{
	int i, ret, vreg;

	ret = irq_get_irqchip_state(b->irq[USB], IRQCHIP_STATE_LINE_LEVEL, &r->lines[USB]);
	if (ret)
		return ret;
	if (b->bl_t10) {
		/* The USB PHY owns USBIN_VALID. Use its physical level, not
		 * USB configuration changes, to detect insertion and removal.
		 */
		if (b->charge_fail_vbus_valid && b->charge_fail_vbus != r->lines[USB])
			stock_clear_charge_failures(b);
		b->charge_fail_vbus_valid = true;
		b->charge_fail_vbus = r->lines[USB];
	}
	for (i = PRESENT; i < IRQ_COUNT; i++) {
		if (i == VREG_OV)
			continue;
		ret = irq_get_irqchip_state(b->irq[i], IRQCHIP_STATE_LINE_LEVEL, &r->lines[i]);
		if (ret)
			return ret;
	}
	if (!r->lines[PRESENT])
		return -ENODEV;
	if (r->lines[USB]) {
		ret = irq_get_irqchip_state(b->usbin_ov_irq, IRQCHIP_STATE_LINE_LEVEL, &r->usbin_ov);
		if (ret)
			return ret;
	}
	vreg = read_vreg_level(b);
	if (vreg >= 0) {
		r->lines[VREG_OV] = vreg;
		if (!b->vreg_level_valid || vreg != b->last_vreg_level)
			trace_vreg_level(b, "sample", vreg);
		b->vreg_level_valid = true;
		b->last_vreg_level = vreg;
	}
	if (b->bl_t10) {
		ret = irq_get_irqchip_state(b->vcp_irq, IRQCHIP_STATE_LINE_LEVEL, &r->vcp);
		if (!ret)
			ret = irq_get_irqchip_state(b->vbatdet_irq, IRQCHIP_STATE_LINE_LEVEL,
						    &r->vbatdet_low);
		if (ret)
			return ret;
	}
	ret = thermistor_temp(b->therm, thermistor_mv, ARRAY_SIZE(thermistor_mv), &r->temp);
	if (ret)
		return ret;
	ret = iio_read_channel_processed(b->vbat, &r->uv);
	if (ret < 0)
		return ret;
	if (r->uv < 2500000 || r->uv > 4500000)
		return -ERANGE;
	if (r->lines[USB] && b->usbin) {
		r->usbin_sampled = jiffies;
		ret = iio_read_channel_processed(b->usbin, &r->usbin_uv);
		if (ret < 0)
			return ret;
		if (r->usbin_uv < 0)
			return -ERANGE;
	}
	if (b->bl_t10 && b->active) {
		s64 now_s = div_s64(ktime_to_ms(ktime_get_boottime()), 1000);
		bool eoc_due = r->lines[USB] && r->lines[FAST] && b->auto_charging &&
			       b->taper_scheduled && time_after_eq(jiffies, b->next_taper_check);

		ret = stock_bms_calibrate(b, r);
		if (ret)
			return ret;
		if (eoc_due || v500_bms_sample_due(&b->bms, r->uv, now_s)) {
			ret = read_bms_vi(b, r);
			if (ret && ret != -EAGAIN)
				return ret;
		}
	}
	ret = read_gauge(b, r);
	if (ret)
		return ret;
	r->health = pack_health(b, r);
	if (b->board_therm) {
		ret = read_board_temp(b, &r->board_temp);
		r->board_valid = !ret;
		if (ret && r->health == POWER_SUPPLY_HEALTH_GOOD && b->active)
			r->health = POWER_SUPPLY_HEALTH_UNSPEC_FAILURE;
	}
	return 0;
}

static bool eoc_pack_healthy(const struct v500_battery *b,
			     const struct v500_reading *r)
{
	return b->active && r->health == POWER_SUPPLY_HEALTH_GOOD &&
	       r->board_valid && !r->lines[FAILED] && !r->lines[ATC_FAILED] &&
	       !b->voltage_fault &&
	       b->cell_thermal != STOCK_TEMP_STOP;
}

static int stock_write_vdd_max(struct v500_battery *b, int mv)
{
	u8 code = (mv - 3240) / 20;

	if (mv % 20 >= 10)
		code |= BIT(7);
	return write_checked_bits(b->map, VDD_MAX_REG, 0xff, code, true);
}

static int stock_compensate_vdd(struct v500_battery *b, const struct v500_reading *r,
				unsigned int loop, int programmed_mv, int terminal_uv)
{
	const int nominal_mv = STOCK_VDD_MAX_UV / 1000;
	int target_mv, delta_mv, step, mv, ret;

	if (!(loop & VDD_LOOP) || !r->bms_batfet)
		return 0;
	delta_mv = nominal_mv - terminal_uv / 1000;
	if (delta_mv > 0 && delta_mv < 13)
		return 0;
	target_mv = programmed_mv + delta_mv;
	if (target_mv < nominal_mv)
		return 0;
	/* AWIFI rounds down first, then caps against its 400 mV allowance.
	 * The PM8921 setter separately rejects requests above 4500 mV.
	 */
	target_mv = min(target_mv / 10 * 10, nominal_mv + 400);
	if (target_mv > STOCK_VDD_SAFE_UV / 1000 || target_mv == programmed_mv)
		return 0;

	/* The caller has powered USB. Stock moves in 20 mV increments, with
	 * the final 10 mV selection encoded in bit 7 when necessary.
	 */
	step = target_mv > programmed_mv ? 20 : -20;
	for (mv = programmed_mv; abs(target_mv - mv) >= 20; ) {
		mv += step;
		ret = stock_write_vdd_max(b, mv);
		if (ret)
			return ret;
	}
	ret = stock_write_vdd_max(b, target_mv);
	if (!ret)
		dev_info(b->dev, "V500 stock VDD_MAX: %d->%d mV terminal=%d uV net=%d uA loop=%x\n",
			 programmed_mv, target_mv, terminal_uv, r->bms_ua, loop);
	return ret;
}

/* The LG kernel disables the autonomous EOC FSM before a warm boot.
 * Follow its PMIC-based taper checks as well as handling the real DONE IRQ.
 */
static int check_taper(struct v500_battery *b, const struct v500_reading *r)
{
	unsigned int loop, iterm, vmax;
	int ret, target_mv, terminal_uv;
	int discharge_ma = div_s64(-(s64)r->bms_ua, 1000);

	if (!b->auto_charging || b->charge_complete || b->vbatdet_raised ||
	    !eoc_pack_healthy(b, r) || !r->lines[USB] || !r->lines[FAST]) {
		b->taper_count = 0;
		b->taper_scheduled = false;
		return 0;
	}
	if (!b->taper_scheduled) {
		/* Stock arms its first EOC work item when FAST is asserted. */
		b->taper_scheduled = true;
		b->next_taper_check = jiffies + msecs_to_jiffies(STOCK_EOC_PERIOD_MS);
		return 0;
	}
	if (time_before(jiffies, b->next_taper_check))
		return 0;
	/* The deadline may have arrived after sample_pack chose its inputs. */
	if (!r->bms_vi_attempted)
		return 0;
	b->next_taper_check = jiffies + msecs_to_jiffies(STOCK_EOC_PERIOD_MS);
	if (!r->bms_vi_valid) {
		b->taper_count = 0;
		return 0;
	}
	ret = regmap_write(b->map, CHG_TEST, 0x60); /* LG READ_BANK_6 */
	if (!ret)
		ret = regmap_read(b->map, CHG_TEST, &loop);
	if (!ret)
		ret = regmap_read(b->map, 0x215, &iterm);
	if (!ret)
		ret = regmap_read(b->map, VDD_MAX_REG, &vmax);
	if (ret) {
		b->taper_count = 0;
		return ret;
	}
	loop &= 0xf;
	target_mv = 3240 + (vmax & 0x7f) * 20 + (vmax & BIT(7) ? 10 : 0);
	terminal_uv = r->bms_uv + discharge_ma * STOCK_RCONN_MOHM;
	/* AWIFI reads VDD_MAX but only uses the loop and current for EOC. */
	if (!r->lines[TEMP_OK] || r->vcp || r->vbatdet_low || discharge_ma > 0 ||
	    (loop && loop != VDD_LOOP) || -discharge_ma > 50 + (iterm & 0xf) * 10) {
		b->taper_count = 0;
	} else if (++b->taper_count == 3) {
		b->charge_complete = EOC_TAPER;
		b->taper_scheduled = false;
		dev_info(b->dev, "charge end by PMIC taper: loop=%x terminal=%d uV net=%d uA iterm=%u mA target=%d uV\n",
			 loop, terminal_uv, r->bms_ua, 50 + (iterm & 0xf) * 10, target_mv * 1000);
		return 0;
	}
	return stock_compensate_vdd(b, r, loop, target_mv, terminal_uv);
}

/* PM8921 has no supported step between 100 and 500 mA on AWIFI.
 * Keep the battery FET open while the charger-mode startup load settles.
 */
static bool charger_input_ready(struct v500_battery *b, struct v500_reading *r)
{
	if (r->usbin_uv < USB_COLLAPSE_UV || r->usbin_uv > 5250000)
		r->offmode_gate = OFFMODE_USB_VOLTAGE;
	else if (r->ua < -CHARGER_INPUT_QUIET_UA)
		r->offmode_gate = OFFMODE_CELL_DISCHARGE;
	else if (r->ua > 0)
		r->offmode_gate = OFFMODE_CELL_CHARGING;
	else
		r->offmode_gate = OFFMODE_READY;

	if (r->offmode_gate != OFFMODE_READY) {
		b->next_raise = jiffies + msecs_to_jiffies(2 * POLL_MS);
		return false;
	}
	if (!time_after_eq(jiffies, b->step_started + msecs_to_jiffies(CHARGER_INPUT_SETTLE_MS)))
		r->offmode_gate = OFFMODE_DWELL;
	else if (!time_after_eq(jiffies, b->next_raise))
		r->offmode_gate = OFFMODE_QUIET_WAIT;
	return r->offmode_gate == OFFMODE_READY;
}

static int apply_stock_usb_budget(struct v500_battery *b, struct v500_reading *r,
				  enum power_supply_usb_type source, unsigned int ma)
{
	bool enable = !b->charge_complete && b->cell_thermal != STOCK_TEMP_STOP;
	int ret;

	if (!r->lines[USB])
		return stock_usb_draw(b, r, source, 0);

	if (b->step_source != source && b->programmed_ma > ma && ma > 2) {
		ret = stock_usb_draw(b, r, source, 0);
		if (ret)
			return ret;
	}
	if (enable != b->auto_charging) {
		ret = write_checked_bits(b->map, CHG_CTRL3, AUTO_CHARGE,
					 enable ? AUTO_CHARGE : 0, true);
		if (ret)
			return ret;
		b->auto_charging = enable;
		dev_info(b->dev, "USB cell charging %s, AUTO read back\n",
			 enable ? "enabled" : "disabled");
	}
	return stock_usb_draw(b, r, source, ma);
}

static int apply_budget(struct v500_battery *b, struct v500_reading *r)
{
	/* Board-temperature hysteresis from thermald-8064.conf. */
	static const int reduce[] = { 440, 470, 500, 600 };
	static const int release[] = { 400, 450, 480, 580 };
	static const int input_ma[] = { 1500, 1300, 1100, 900, 500 };
	static const int cell_ma[] = { 1975, 1075, 675, 575, 325 };
	enum power_supply_usb_type source;
	enum v500_charge_end was_complete = b->charge_complete;
	bool charger_boot = v500_charger_active();
	bool thermal_stop = b->cell_thermal == STOCK_TEMP_STOP;
	bool stock_usb, stock_dcp, new_dcp, resume_input;
	unsigned int epoch, gadget_ma, ma, request_ma;
	unsigned long flags;
	int dcp_cap_ma = charger_boot ? DCP_OFFMODE_MAX_MA : DCP_NORMAL_MAX_MA;
	int previous_limit = b->programmed_ma;
	int ret;

	spin_lock_irqsave(&budget_lock, flags);
	source = detected_source;
	epoch = detected_dcp_epoch;
	gadget_ma = budget_ma;
	spin_unlock_irqrestore(&budget_lock, flags);
	ma = gadget_ma;
	stock_usb = !charger_boot && source != POWER_SUPPLY_USB_TYPE_DCP;
	stock_dcp = b->bl_t10 && source == POWER_SUPPLY_USB_TYPE_DCP;
	new_dcp = stock_dcp && b->dcp_epoch != epoch;
	if (!r->lines[USB] || !stock_dcp || new_dcp) {
		reset_dcp_retry(b, "source", r->usbin_uv);
		b->dcp_phase = DCP_IDLE;
		b->dcp_sag = false;
		b->dcp_peak_ma = 0;
	}
	b->dcp_epoch = epoch;

	if (b->buck_clock_probe == V500_BUCK_CLOCK_WAIT_USB && r->lines[USB])
		b->buck_clock_probe = V500_BUCK_CLOCK_WAIT_DETACH;
	else if (b->buck_clock_probe == V500_BUCK_CLOCK_WAIT_DETACH && !r->lines[USB])
		b->buck_clock_probe = V500_BUCK_CLOCK_WAIT_STEP;

	/* A confirmed CDP has its own PHY grant. SDP uses the gadget budget. */
	if (source == POWER_SUPPLY_USB_TYPE_DCP)
		ma = stock_dcp ? dcp_cap_ma : DCP_MIN_MA;
	else if (stock_usb && source == POWER_SUPPLY_USB_TYPE_CDP)
		ma = 1500;
	else if (source == POWER_SUPPLY_USB_TYPE_CDP && ma >= 500)
		ma = (b->bl_t10 || b->test_cdp_1500) ? 1500 : 500;
	if (thermal_stop && r->lines[USB] && b->auto_charging) {
		/* Stock temperature shutdown affects AUTO, not USB_SUSPEND. */
		ret = checked_bits(b->map, CHG_CTRL3, AUTO_CHARGE, 0);
		if (ret)
			return ret;
		b->auto_charging = false;
	}
	if (b->bl_t10) {
		bool done_event = test_and_clear_bit(DONE, &b->charge_events);

		if (!r->lines[USB]) {
			b->full_gauge_pending = false;
		} else {
			if (eoc_pack_healthy(b, r)) {
				if (b->charge_complete) {
					if (!b->full_gauge_pending && r->vbatdet_low) {
						b->charge_complete = EOC_NONE;
					} else if (!b->full_gauge_pending && !b->vbatdet_raised &&
						   r->capacity <= STOCK_RESUME_PERCENT) {
						ret = stock_vbatdet(b, true);
						if (ret)
							return ret;
					}
				} else if (b->auto_charging &&
					   (r->lines[DONE] || done_event)) {
					b->charge_complete = EOC_DONE;
					dev_info(b->dev, "charge end by PMIC DONE: level=%d event=%d\n",
						 r->lines[DONE], done_event);
				}
			}
		}
		ret = check_taper(b, r);
		if (ret)
			return ret;
		if (!b->charge_complete && b->auto_charging && r->lines[FAST] &&
		    b->vbatdet_raised && eoc_pack_healthy(b, r)) {
			ret = stock_vbatdet(b, false);
			if (ret)
				return ret;
		}
		if (was_complete != b->charge_complete)
			dev_info(b->dev, "charge state: end=%d fault=%d events=%lx VBATDET_LOW=%d cell=%d uV\n",
				 b->charge_complete, r->lines[FAILED] || r->lines[ATC_FAILED],
				 done_event ? BIT(DONE) : 0UL, r->vbatdet_low, r->uv);
		if (!r->board_valid && r->health == POWER_SUPPLY_HEALTH_GOOD)
			r->health = POWER_SUPPLY_HEALTH_UNSPEC_FAILURE;
		if (r->board_valid) {
			while (b->board_level < ARRAY_SIZE(reduce) &&
			       r->board_temp >= reduce[b->board_level])
				b->board_level++;
			while (b->board_level && r->board_temp <= release[b->board_level - 1])
				b->board_level--;
			ma = min_t(unsigned int, ma, input_ma[b->board_level]);
		}
	}
	r->usb_type = r->lines[USB] ? source : POWER_SUPPLY_USB_TYPE_UNKNOWN;
	if (r->lines[USB] && r->usb_type == POWER_SUPPLY_USB_TYPE_UNKNOWN && ma >= 100)
		r->usb_type = POWER_SUPPLY_USB_TYPE_SDP;
	if (b->trace_usb && (!b->usb_sample_valid || r->lines[USB] != b->last_vbus)) {
		b->usb_sample_valid = true;
		b->last_vbus = r->lines[USB];
		if (b->last_vbus)
			b->usb_session++;
		dev_info(b->dev, "USB sampled session=%u vbus=%d source=%d type=%d gadget=%u mA voltage_fault=%d\n",
			 b->usb_session, b->last_vbus, source, r->usb_type, gadget_ma,
			 b->voltage_fault);
	}
	/* Clear the independent voltage interlock on physical VBUS removal. */
	if (!r->lines[USB]) {
		b->voltage_fault = false;
		b->collapse_limit_ma = 0;
	} else if (b->active && !b->voltage_fault && r->health == POWER_SUPPLY_HEALTH_OVERVOLTAGE) {
		int limit = b->programmed_ma;
		bool charging = b->auto_charging;
		int fsm = regmap_write(b->map, CHG_TEST, CHG_FSM_CAPTURE);

		b->voltage_fault = true;
		ret = inhibit(b);
		dev_warn(b->dev, "USB overvoltage context: source=%d step_source=%d budget=%u mA USBIN=%d uV step_age=%u ms fast=%d trickle=%d\n",
			 source, b->step_source, ma, r->usbin_uv,
			 jiffies_to_msecs(jiffies - b->step_started), r->lines[FAST], r->lines[TRICKLE]);
		if (!ret && !fsm)
			fsm = read_captured_fsm(b);
		dev_warn(b->dev, "USB charge inhibited: USBIN_OV=%d VBAT_OV=%d cell=%d uV net=%d uA temp=%d deciC input_limit=%d mA auto=%d fsm=%d inhibit_rc=%d\n",
			 r->usbin_ov, r->lines[VBAT_OV],
			 r->uv, r->ua, r->temp, limit, charging, ret ? -ENODATA : fsm, ret);
		return ret;
	}
	if (b->active && b->voltage_fault && r->health == POWER_SUPPLY_HEALTH_GOOD)
		r->health = POWER_SUPPLY_HEALTH_OVERVOLTAGE;
	if (b->hold_to_ten) {
		if (r->capacity > 10 || r->health != POWER_SUPPLY_HEALTH_GOOD)
			return inhibit(b);
		b->hold_to_ten = false;
		dev_info(b->dev, "one-shot charge hold released at %d%%, cell %d uV\n",
			 r->capacity, r->uv);
	}
	if (!b->active || (!stock_usb && (ma < 100 || !r->lines[USB])) ||
	    r->health != POWER_SUPPLY_HEALTH_GOOD || (!b->bl_t10 && r->uv < 3200000))
		return inhibit(b);
	if (b->bl_t10 && r->lines[USB]) {
		int limit = cell_ma[b->board_level];

		/* Preserve the conservative SDP cell limit. The IBAT register
		 * is independent of IUSB; both controls must be effective.
		 */
		if (source != POWER_SUPPLY_USB_TYPE_DCP && source != POWER_SUPPLY_USB_TYPE_CDP)
			limit = min(limit, 475);
		if (b->cell_thermal == STOCK_TEMP_REDUCED)
			limit = min(limit, STOCK_TEMP_REDUCED_MA);
		else if (thermal_stop && b->sample.cell_limit_ua)
			limit = min(limit, b->sample.cell_limit_ua / 1000);
		ret = checked_bits(b->map, 0x205, 0x3f, (limit - 225) / 50);
		if (ret)
			return ret;
		r->cell_limit_ua = limit * 1000;
		if (r->cell_limit_ua != b->sample.cell_limit_ua)
			dev_info(b->dev, "cell limit read back: %d mA, port=%d board=%d deciC stage=%u\n",
				 limit, source, r->board_temp, b->board_level);
	} else {
		r->cell_limit_ua = 475000;
	}
	if (stock_usb)
		return apply_stock_usb_budget(b, r, source, ma);
	if ((stock_dcp && (new_dcp || b->step_source != source) && b->programmed_ma) ||
	    (source == POWER_SUPPLY_USB_TYPE_DCP && b->step_source != source && b->auto_charging)) {
		ret = inhibit(b);
		if (ret)
			return ret;
		previous_limit = 0;
	}
	/* Remember the proven input step at EOC. It can supply the system
	 * while cell charging is off, including after thermal backoff.
	 * Sag, input and thermal limits still apply on every sample.
	 * inhibit() drops this budget on suspend, disconnect and faults.
	 */
	if (source != b->step_source || (!was_complete && !b->charge_complete))
		b->full_input_ma = 0;
	if (!was_complete && b->charge_complete && b->auto_charging &&
	    source == b->step_source &&
	    (source == POWER_SUPPLY_USB_TYPE_DCP || source == POWER_SUPPLY_USB_TYPE_CDP))
		b->full_input_ma = previous_limit;
	resume_input = r->thermal_restart && stock_dcp && !new_dcp &&
		       source == b->step_source && b->programmed_ma >= DCP_MIN_MA;
	request_ma = b->auto_charging ? ma : min(ma, 500U);
	if (b->full_input_ma)
		request_ma = min(ma, b->full_input_ma);
	else if ((thermal_stop || resume_input) && b->programmed_ma >= DCP_MIN_MA)
		request_ma = min_t(unsigned int, ma, b->programmed_ma);
	if (stock_dcp && charger_boot && !b->auto_charging &&
	    b->programmed_ma == 100 && !charger_input_ready(b, r))
		request_ma = 100;
	if (stock_dcp)
		ret = stock_dcp_draw(b, r, request_ma, dcp_cap_ma);
	else
		ret = set_input_limit(b, request_ma, r->usbin_uv, source);
	if (!ret && b->programmed_ma != previous_limit)
		b->step_source = source;
	if (!ret) {
		/* LG programs IUSB and its trim before enabling the cell
		 * charger at startup. Let the input settle on its own first.
		 * A genuinely small gadget budget can also finish settling.
		 */
		bool enable = b->auto_charging || time_after_eq(jiffies, b->next_raise);

		if (resume_input && b->programmed_ma == previous_limit)
			enable = r->usbin_uv >= USB_COLLAPSE_UV;
		enable = enable && !b->charge_complete && !thermal_stop &&
			 (!stock_dcp || b->programmed_ma >= DCP_MIN_MA);
		ret = checked_bits(b->map, CHG_CTRL3, AUTO_CHARGE | USB_SUSPEND,
				   enable ? AUTO_CHARGE : 0);
		if (!ret)
			b->usb_suspended = false;
		if (!ret && enable != b->auto_charging) {
			b->auto_charging = enable;
			if (stock_dcp && enable) {
				b->dcp_phase = DCP_POLL;
				b->dcp_due = jiffies + msecs_to_jiffies(2 * DCP_POLL_MS);
			}
			dev_info(b->dev, "USB cell charging %s at %d mA input, USBIN %d uV\n",
				 enable ? "enabled" : "disabled", b->programmed_ma, r->usbin_uv);
		}
	}
	if (!ret)
		r->limit_ua = b->programmed_ma * 1000;
	return ret;
}

static void sample_work(struct work_struct *work)
{
	struct v500_battery *b = container_of(to_delayed_work(work), struct v500_battery, work);
	struct v500_reading r = {};
	enum v500_charge_end was_complete = b->charge_complete;
	bool charger_boot = v500_charger_active();
	unsigned long delay = msecs_to_jiffies(POLL_MS);
	unsigned long now;
	int ret;

	if (b->bl_t10 && test_and_clear_bit(FAILED, &b->charge_events)) {
		dev_info(b->dev, "PM8921 CHGFAIL interrupt\n");
		stock_clear_charge_failures(b);
	}
	if (charger_boot && READ_ONCE(detected_source) != POWER_SUPPLY_USB_TYPE_DCP &&
	    READ_ONCE(budget_ma) < 100)
		inhibit(b);
	ret = sample_pack(b, &r);
	/* While powered externally the temperature governor needs fresh
	 * samples even with the display off. Expire after removal or a stall.
	 */
	if (!ret && b->charge_monitor && r.lines[USB])
		__pm_wakeup_event(b->charge_monitor, 3 * POLL_MS);
	if (!ret) {
		bool thermal_checked, heartbeat_due = b->bl_t10 &&
			time_after_eq(jiffies, b->next_charge_heartbeat);

		/* Establish a thermal state before allowing the first AUTO write. */
		thermal_checked = check_stock_cell_thermal(b, &r, charger_boot);
		ret = apply_budget(b, &r);
		if (!ret && (thermal_checked || heartbeat_due))
			stock_clear_charge_failures(b);
		if (!ret && heartbeat_due)
			b->next_charge_heartbeat = jiffies + msecs_to_jiffies(r.capacity <= 20 ?
						STOCK_LOW_SOC_HEARTBEAT_MS : STOCK_HEARTBEAT_MS);
	}
	if (ret) {
		b->charge_complete = was_complete;
		if (ret == -ENODEV && b->gauge_initialized) {
			/* A detached battery invalidates both retained baselines. */
			b->charge_complete = EOC_NONE;
			b->full_gauge_pending = false;
			b->gauge_initialized = false;
			b->saved_percent = -1;
			b->cell_thermal_sampled = false;
			b->cell_thermal = STOCK_TEMP_NORMAL;
			b->bms = (struct v500_stock_bms) {};
		}
	} else if (!was_complete && b->charge_complete && !b->auto_charging) {
		b->full_gauge_pending = true;
	}
	if (!ret && r.lines[USB] && b->full_gauge_pending && eoc_pack_healthy(b, &r)) {
		ret = stock_vbatdet(b, false);
		if (!ret)
			ret = anchor_full_gauge(b, &r);
	}
	if (!ret && b->bl_t10) {
		v500_stock_bms_charging(b, &r);
		if (b->bms.low_voltage && b->charge_monitor)
			__pm_wakeup_event(b->charge_monitor, 3 * POLL_MS);
	}
	if (ret) {
		b->taper_count = 0;
		b->taper_scheduled = false;
		if (inhibit(b))
			dev_err_ratelimited(b->dev, "Cannot confirm charger inhibited\n");
		dev_warn_ratelimited(b->dev, "PM8921 battery sample/control: %d\n", ret);
	} else if (!r.lines[USB]) {
		r.status = POWER_SUPPLY_STATUS_DISCHARGING;
	} else if (b->cell_thermal == STOCK_TEMP_STOP || r.lines[FAILED] || r.lines[ATC_FAILED]) {
		r.status = POWER_SUPPLY_STATUS_NOT_CHARGING;
	} else if (r.limit_ua && (b->charge_complete || (b->auto_charging && r.lines[DONE]))) {
		r.status = POWER_SUPPLY_STATUS_FULL;
	} else if (b->auto_charging && r.limit_ua && (r.lines[FAST] || r.lines[TRICKLE]) && r.ua > 0) {
		r.status = POWER_SUPPLY_STATUS_CHARGING;
	} else {
		r.status = POWER_SUPPLY_STATUS_NOT_CHARGING;
	}
	if (!ret && b->bl_t10 && b->active && r.health == POWER_SUPPLY_HEALTH_GOOD)
		r.health = stock_thermal_health(b, &r);
	if (!ret && b->test_cdp_1500)
		dev_info(b->dev, "CDP test sample: VBAT_OV=%d VREG_OV=%d cell_uV=%d temp_deciC=%d net_uA=%d input_limit_uA=%d\n",
			 r.lines[VBAT_OV], r.lines[VREG_OV],
			 r.uv, r.temp, r.ua, r.limit_ua);
	if (!ret && b->bl_t10 && r.bms_report_updated)
		stock_backup_soc_iavg(b, &r);
	mutex_lock(&b->lock);
	b->error = ret;
	r.charge_end = r.status == POWER_SUPPLY_STATUS_FULL ? b->charge_complete : EOC_NONE;
	b->sample = r;
	b->stamp = jiffies;
	mutex_unlock(&b->lock);
	power_supply_changed(b->battery);
	power_supply_changed(b->usb);
	if (b->dcp_phase != DCP_IDLE) {
		now = jiffies;
		delay = time_after(b->dcp_due, now) ? b->dcp_due - now : 1;
	}
	now = jiffies;
	if (b->taper_scheduled)
		delay = min(delay, time_after(b->next_taper_check, now) ?
			    b->next_taper_check - now : 1);
	if (b->cell_thermal_sampled && time_after(b->next_cell_thermal, now))
		delay = min(delay, b->next_cell_thermal - now);
	if (b->bl_t10 && time_after(b->next_charge_heartbeat, now))
		delay = min(delay, b->next_charge_heartbeat - now);
	if (b->bl_t10 && b->bms.low_voltage)
		delay = min(delay, msecs_to_jiffies(1000));
	schedule_delayed_work(&b->work, delay);
}

static enum power_supply_property battery_props[] = {
	POWER_SUPPLY_PROP_PRESENT, POWER_SUPPLY_PROP_STATUS, POWER_SUPPLY_PROP_HEALTH,
	POWER_SUPPLY_PROP_TEMP, POWER_SUPPLY_PROP_VOLTAGE_NOW, POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_CAPACITY, POWER_SUPPLY_PROP_CHARGE_COUNTER,
	POWER_SUPPLY_PROP_CHARGE_FULL, POWER_SUPPLY_PROP_TECHNOLOGY,
	POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN, POWER_SUPPLY_PROP_TEMP_AMBIENT,
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT,
};

/* An atomic, read-only BMS snapshot for coulomb measurements across suspend.
 * CC uses the PMIC discharge-positive convention. Include the rest-voltage
 * code so a measurement crossing a new OCV reference can be identified.
 */
static ssize_t gauge_sample_show(struct device *dev, struct device_attribute *attr,
				 char *buf)
{
	struct v500_battery *b = dev_get_drvdata(dev);
	struct v500_reading r;
	int ret;

	mutex_lock(&b->lock);
	ret = b->error;
	r = b->sample;
	mutex_unlock(&b->lock);
	if (ret || ktime_to_ms(ktime_get_boottime()) - r.sample_ms > 3 * POLL_MS)
		return -ENODATA;
	return sysfs_emit(buf, "%lld %u %lld %d\n", r.cc_discharge_uah, r.ocv_code,
			  r.sample_ms, r.lines[USB]);
}
static DEVICE_ATTR_RO(gauge_sample);

static ssize_t vreg_ov_realtime_show(struct device *dev, struct device_attribute *attr,
				    char *buf)
{
	struct v500_battery *b = dev_get_drvdata(dev);
	int level = read_vreg_level(b);

	return level < 0 ? level : sysfs_emit(buf, "%d\n", level);
}
static DEVICE_ATTR_RO(vreg_ov_realtime);

static ssize_t charge_termination_show(struct device *dev, struct device_attribute *attr,
				       char *buf)
{
	static const char * const reasons[] = { [EOC_NONE] = "none", [EOC_DONE] = "pmic-done",
					       [EOC_TAPER] = "pmic-taper" };
	struct v500_battery *b = dev_get_drvdata(dev);
	struct v500_reading r;
	int ret;

	mutex_lock(&b->lock);
	r = b->sample;
	ret = b->error;
	mutex_unlock(&b->lock);
	if (ret || ktime_to_ms(ktime_get_boottime()) - r.sample_ms > 3 * POLL_MS)
		return -ENODATA;
	return sysfs_emit(buf, "%s\n", reasons[r.charge_end]);
}
static DEVICE_ATTR_RO(charge_termination);

static ssize_t offmode_input_gate_show(struct device *dev, struct device_attribute *attr,
				      char *buf)
{
	static const char * const reasons[] = {
		[OFFMODE_NONE] = "not-evaluated",
		[OFFMODE_DWELL] = "initial-dwell",
		[OFFMODE_USB_VOLTAGE] = "usb-voltage",
		[OFFMODE_VBAT_OV] = "vbat-ov",
		[OFFMODE_CELL_VOLTAGE] = "cell-voltage",
		[OFFMODE_CELL_DISCHARGE] = "cell-discharge",
		[OFFMODE_CELL_CHARGING] = "cell-charging",
		[OFFMODE_QUIET_WAIT] = "quiet-wait",
		[OFFMODE_READY] = "ready",
	};
	struct v500_battery *b = dev_get_drvdata(dev);
	struct v500_reading r;
	int ret;

	mutex_lock(&b->lock);
	r = b->sample;
	ret = b->error;
	mutex_unlock(&b->lock);
	if (ret || ktime_to_ms(ktime_get_boottime()) - r.sample_ms > 3 * POLL_MS)
		return -ENODATA;
	return sysfs_emit(buf, "%s\n", reasons[r.offmode_gate]);
}
static DEVICE_ATTR_RO(offmode_input_gate);

static struct attribute *v500_gauge_attrs[] = {
	&dev_attr_gauge_sample.attr, &dev_attr_charge_termination.attr,
	&dev_attr_offmode_input_gate.attr, &dev_attr_vreg_ov_realtime.attr, NULL,
};
ATTRIBUTE_GROUPS(v500_gauge);

static enum power_supply_property usb_props[] = {
	POWER_SUPPLY_PROP_ONLINE, POWER_SUPPLY_PROP_CURRENT_MAX, POWER_SUPPLY_PROP_VOLTAGE_MAX,
	POWER_SUPPLY_PROP_USB_TYPE, POWER_SUPPLY_PROP_VOLTAGE_NOW,
};
static enum power_supply_usb_type usb_types[] = {
	POWER_SUPPLY_USB_TYPE_UNKNOWN, POWER_SUPPLY_USB_TYPE_SDP, POWER_SUPPLY_USB_TYPE_DCP,
	POWER_SUPPLY_USB_TYPE_CDP,
};

static int get_property(struct power_supply *psy, enum power_supply_property prop,
			union power_supply_propval *val)
{
	struct v500_battery *b = power_supply_get_drvdata(psy);
	struct v500_reading r;
	int ret;

	mutex_lock(&b->lock);
	r = b->sample;
	ret = b->error;
	if (time_after(jiffies, b->stamp + msecs_to_jiffies(3 * POLL_MS)))
		ret = -ENODATA;
	mutex_unlock(&b->lock);
	if (ret) {
		if (ret == -ENODEV && prop == POWER_SUPPLY_PROP_PRESENT) {
			val->intval = 0;
			return 0;
		}
		return -ENODATA;
	}
	switch (prop) {
	case POWER_SUPPLY_PROP_PRESENT: val->intval = r.lines[PRESENT]; break;
	case POWER_SUPPLY_PROP_ONLINE: val->intval = r.lines[USB]; break;
	case POWER_SUPPLY_PROP_USB_TYPE: val->intval = r.usb_type; break;
	case POWER_SUPPLY_PROP_CURRENT_MAX: val->intval = r.limit_ua; break;
	case POWER_SUPPLY_PROP_VOLTAGE_MAX: val->intval = 5000000; break;
	case POWER_SUPPLY_PROP_STATUS: val->intval = r.status; break;
	case POWER_SUPPLY_PROP_HEALTH: val->intval = r.health; break;
	case POWER_SUPPLY_PROP_TEMP: val->intval = r.temp; break;
	case POWER_SUPPLY_PROP_TEMP_AMBIENT:
		if (!r.board_valid)
			return -ENODATA;
		val->intval = r.board_temp;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		if (psy->desc->type == POWER_SUPPLY_TYPE_USB && (!b->usbin || !r.lines[USB]))
			return -ENODATA;
		val->intval = psy->desc->type == POWER_SUPPLY_TYPE_USB ? r.usbin_uv : r.uv;
		break;
	case POWER_SUPPLY_PROP_CURRENT_NOW: val->intval = r.ua; break;
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT: val->intval = r.cell_limit_ua; break;
	case POWER_SUPPLY_PROP_CAPACITY: val->intval = r.capacity; break;
	case POWER_SUPPLY_PROP_CHARGE_COUNTER: val->intval = r.uah; break;
	case POWER_SUPPLY_PROP_CHARGE_FULL: val->intval = r.fcc_uah; break;
	case POWER_SUPPLY_PROP_TECHNOLOGY: val->intval = POWER_SUPPLY_TECHNOLOGY_LIPO; break;
	case POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN: val->intval = PACK_UAH; break;
	default: return -EINVAL;
	}
	return 0;
}

static const struct power_supply_desc battery_desc = {
	.name = "battery", .type = POWER_SUPPLY_TYPE_BATTERY, .properties = battery_props,
	.num_properties = ARRAY_SIZE(battery_props), .get_property = get_property,
};
static const struct power_supply_desc usb_desc = {
	.name = "usb", .type = POWER_SUPPLY_TYPE_USB, .properties = usb_props,
	.usb_types = usb_types, .num_usb_types = ARRAY_SIZE(usb_types),
	.num_properties = ARRAY_SIZE(usb_props), .get_property = get_property,
};

static int pause_charger(struct device *dev)
{
	struct v500_battery *b = dev_get_drvdata(dev);
	unsigned long flags;

	spin_lock_irqsave(&budget_lock, flags);
	b->stopped = true;
	spin_unlock_irqrestore(&budget_lock, flags);
	cancel_delayed_work_sync(&b->work);
	if (b->bl_t10 && b->bms.initialized)
		b->bms.suspend_soc = b->bms.reported_soc;
	mutex_lock(&b->lock);
	b->error = -ENODATA;
	mutex_unlock(&b->lock);
	return inhibit(b);
}

static void v500_release_charger_tcxo(void *data)
{
	struct v500_battery *b = data;

	if (b->tcxo_enabled) {
		clk_disable_unprepare(b->tcxo);
		b->tcxo_enabled = false;
	}
}

static int v500_enable_charger_tcxo(struct v500_battery *b)
{
	int ret;

	if (b->tcxo_enabled)
		return 0;

	ret = clk_prepare_enable(b->tcxo);
	if (!ret)
		b->tcxo_enabled = true;
	return ret;
}

static int v500_restore_charger_clock(struct v500_battery *b)
{
	int ret;

	if (!b->auto_clock)
		return 0;

	ret = v500_enable_charger_tcxo(b);
	if (!ret)
		ret = force_charger_clock(b);
	if (ret)
		return ret;
	b->auto_clock = false;
	dev_info(b->dev, "V500 MEM charger: forced clock restored\n");
	return 0;
}

static int resume_charger(struct device *dev)
{
	struct v500_battery *b = dev_get_drvdata(dev);
	unsigned long flags;
	int ret;

	ret = v500_restore_charger_clock(b);
	if (ret) {
		dev_err(dev, "V500 MEM charger: clock restore failed (%d)\n", ret);
		return ret;
	}

	spin_lock_irqsave(&budget_lock, flags);
	b->stopped = false;
	if (b->bl_t10 && b->bms.initialized)
		b->bms.after_resume = true;
	mod_delayed_work(system_wq, &b->work, 0);
	spin_unlock_irqrestore(&budget_lock, flags);
	return 0;
}

#ifdef CONFIG_SUSPEND
static bool v500_charger_detached_inhibited(struct v500_battery *b)
{
	bool vbus;
	unsigned int input;

	return !irq_get_irqchip_state(b->irq[USB], IRQCHIP_STATE_LINE_LEVEL, &vbus) && !vbus &&
	       !regmap_read(b->map, CHG_CTRL3, &input) &&
	       (input & (AUTO_CHARGE | USB_SUSPEND)) == USB_SUSPEND;
}

static int suspend_charger(struct device *dev)
{
	static const struct reg_sequence auto_clock[] = {
		{ CHG_TEST, 0xd1 }, { CHG_TEST, 0xd0 }
	};
	struct v500_battery *b = dev_get_drvdata(dev);
	int ret, restore;

	if (!b->tcxo || v500_charger_active() || pm_suspend_target_state != PM_SUSPEND_MEM)
		return pause_charger(dev);

	ret = pause_charger(dev);
	if (ret) {
		resume_charger(dev);
		return ret;
	}
	if (!v500_charger_detached_inhibited(b))
		return 0;

	/* Stop SSBI work before returning the PMIC to its autonomous clock. */
	b->auto_clock = true;
	msleep(4);
	ret = regmap_multi_reg_write(b->map, auto_clock, ARRAY_SIZE(auto_clock));
	if (!ret && v500_charger_detached_inhibited(b)) {
		v500_release_charger_tcxo(b);
		dev_info(dev, "V500 MEM charger: automatic clock, D0 reference released\n");
		return 0;
	}

	restore = v500_restore_charger_clock(b);
	if (restore)
		return restore;
	if (ret)
		dev_warn(dev, "V500 MEM charger: automatic clock unavailable (%d)\n", ret);
	return 0;
}
#else
#define suspend_charger pause_charger
#endif

static void complete_charger(struct device *dev)
{
	struct v500_battery *b = dev_get_drvdata(dev);

	if (b->auto_clock)
		resume_charger(dev);
}

static irqreturn_t v500_charge_irq(int irq, void *data)
{
	struct v500_battery *b = data;
	unsigned long flags;

	if (irq == b->irq[DONE])
		set_bit(DONE, &b->charge_events);
	else if (irq == b->irq[FAILED])
		set_bit(FAILED, &b->charge_events);
	else
		return IRQ_NONE;
	spin_lock_irqsave(&budget_lock, flags);
	if (controller == b && !b->stopped)
		mod_delayed_work(system_wq, &b->work, 0);
	spin_unlock_irqrestore(&budget_lock, flags);
	return IRQ_HANDLED;
}

static void end_cycle_wake(void *data)
{
	struct wakeup_source *ws = data;

	__pm_relax(ws);
	wakeup_source_unregister(ws);
}

static int get_pmic_level_irq(struct platform_device *pdev, unsigned int usb_irq,
			      const char *name, unsigned int hwirq)
{
	struct irq_data *valid = irq_get_irq_data(usb_irq);
	struct irq_fwspec spec = {
		.param_count = 2,
		.param = { hwirq, IRQ_TYPE_NONE },
	};
	unsigned int mapped;
	int irq = platform_get_irq_byname_optional(pdev, name);

	if (irq >= 0 || irq == -EPROBE_DEFER)
		return irq;
	/* Older V500 DTBs name USBIN_VALID. Map a fixed PM8921 sibling
	 * in the same IRQ domain for read-only level access.
	 */
	if (!valid || !valid->domain || valid->hwirq != PM8921_USBIN_VALID ||
	    !of_device_is_compatible(pdev->dev.parent->of_node, "qcom,pm8921"))
		return -EINVAL;
	spec.fwnode = valid->domain->fwnode;
	mapped = irq_create_fwspec_mapping(&spec);
	return mapped ? (int)mapped : -ENXIO;
}

static int v500_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct v500_battery *b;
	struct power_supply_config cfg = {};
	struct clk *clk;
	unsigned long flags;
	int i, ret;

	b = devm_kzalloc(dev, sizeof(*b), GFP_KERNEL);
	if (!b)
		return -ENOMEM;
	b->dev = dev;
	b->map = dev_get_regmap(dev->parent, NULL);
	if (!b->map)
		return -ENODEV;
	if (IS_ENABLED(CONFIG_SUSPEND) && of_machine_is_compatible("lg,v500") &&
	    of_property_read_bool(dev->of_node, "lge,v500-charger-mem-auto-clock")) {
		b->tcxo = devm_clk_get(dev, NULL);
		if (IS_ERR(b->tcxo))
			return dev_err_probe(dev, PTR_ERR(b->tcxo), "charger TCXO\n");
		ret = v500_enable_charger_tcxo(b);
		if (ret)
			return dev_err_probe(dev, ret, "enable charger TCXO\n");
		ret = devm_add_action_or_reset(dev, v500_release_charger_tcxo, b);
		if (ret)
			return ret;
	} else {
		clk = devm_clk_get_enabled(dev, NULL);
		if (IS_ERR(clk))
			return dev_err_probe(dev, PTR_ERR(clk), "charger TCXO\n");
	}
	b->active = of_property_read_bool(dev->of_node, "lge,enable-usb-charging");
	b->bl_t10 = of_property_read_bool(dev->of_node, "lge,bl-t10-charging");
	if (b->bl_t10 && (!b->active ||
	    of_property_match_string(dev->of_node, "io-channel-names", "pa_therm0") < 0))
		return -EINVAL;
	if (IS_ENABLED(CONFIG_PM_SLEEP) && b->bl_t10) {
		b->charge_monitor = wakeup_source_register(dev, "v500-charge-monitor");
		if (!b->charge_monitor)
			return -ENOMEM;
		ret = devm_add_action_or_reset(dev, end_cycle_wake, b->charge_monitor);
		if (ret)
			return ret;
	}
	b->test_cdp_1500 = of_property_read_bool(dev->of_node, "lge,test-cdp-1500ma");
	b->test_sdp_edge = of_property_read_bool(dev->of_node, "lge,test-sdp-input-edge");
	b->test_cdp_edge = of_property_read_bool(dev->of_node, "lge,test-cdp-input-edge");
	b->hold_to_ten = of_property_read_bool(dev->of_node, "lge,test-hold-to-ten");
	if (b->hold_to_ten && (!b->active || !b->test_sdp_edge || b->test_cdp_1500))
		return -EINVAL;
	if (IS_ENABLED(CONFIG_PM_SLEEP) && of_property_read_bool(dev->of_node, "lge,test-cycle-awake")) {
		struct wakeup_source *ws;

		if (!b->hold_to_ten && !(of_property_read_bool(dev->of_node, "lge,test-direct-charge") &&
					  b->active && b->test_sdp_edge && !b->test_cdp_1500))
			return -EINVAL;
		ws = wakeup_source_register(dev, "v500-cycle-logger");
		if (!ws)
			return -ENOMEM;
		__pm_stay_awake(ws);
		ret = devm_add_action_or_reset(dev, end_cycle_wake, ws);
		if (ret)
			return ret;
	}
	if ((b->test_sdp_edge || b->test_cdp_edge || b->bl_t10) &&
	    (!b->active || b->test_cdp_1500 != b->test_cdp_edge))
		return -EINVAL;
	if (b->bl_t10) {
		b->vcp_irq = platform_get_irq_byname(pdev, "vcp");
		if (b->vcp_irq < 0)
			return b->vcp_irq;
		b->vbatdet_irq = platform_get_irq_byname(pdev, "vbatdet-low");
		if (b->vbatdet_irq < 0)
			return b->vbatdet_irq;
	}
	ret = start_pmic(b);
	if (ret)
		return dev_err_probe(dev, ret, "charger initialization\n");
	b->therm = devm_iio_channel_get(dev, "thermistor");
	if (IS_ERR(b->therm))
		return dev_err_probe(dev, PTR_ERR(b->therm), "thermistor\n");
	if (of_property_match_string(dev->of_node, "io-channel-names", "pa_therm0") >= 0) {
		b->board_therm = devm_iio_channel_get(dev, "pa_therm0");
		if (IS_ERR(b->board_therm))
			return dev_err_probe(dev, PTR_ERR(b->board_therm), "pa_therm0\n");
		b->therm_supply = devm_regulator_get(dev, "apq-therm");
		if (IS_ERR(b->therm_supply))
			return dev_err_probe(dev, PTR_ERR(b->therm_supply), "pa_therm0 supply\n");
	}
	b->vbat = devm_iio_channel_get(dev, "vbat");
	if (IS_ERR(b->vbat))
		return dev_err_probe(dev, PTR_ERR(b->vbat), "cell voltage\n");
	if (of_property_match_string(dev->of_node, "io-channel-names", "usbin") >= 0) {
		b->usbin = devm_iio_channel_get(dev, "usbin");
		if (IS_ERR(b->usbin))
			return dev_err_probe(dev, PTR_ERR(b->usbin), "USB input voltage\n");
	}
	b->ref625 = devm_iio_channel_get(dev, "ref625");
	if (IS_ERR(b->ref625))
		return dev_err_probe(dev, PTR_ERR(b->ref625), "625 mV reference\n");
	b->ref1250 = devm_iio_channel_get(dev, "ref1250");
	if (IS_ERR(b->ref1250))
		return dev_err_probe(dev, PTR_ERR(b->ref1250), "1250 mV reference\n");
	/* The BMS latches OCV until its next rest interval. Apply the same
	 * calibration throughout the boot so ADC noise cannot move that OCV.
	 */
	ret = iio_read_channel_raw(b->ref625, &b->ref_low);
	if (ret < 0)
		return ret;
	ret = iio_read_channel_raw(b->ref1250, &b->ref_high);
	if (ret < 0)
		return ret;
	if (b->ref_high <= b->ref_low)
		return -ERANGE;
	for (i = 0; i < IRQ_COUNT; i++) {
		b->irq[i] = platform_get_irq_byname(pdev, irq_names[i]);
		if (b->irq[i] < 0)
			return b->irq[i];
	}
	b->usbin_ov_irq = get_pmic_level_irq(pdev, b->irq[USB], "usbin-ov", PM8921_USBIN_OV);
	if (b->usbin_ov_irq < 0)
		return dev_err_probe(dev, b->usbin_ov_irq, "USBIN_OV level\n");
	if (b->bl_t10) {
		b->bms_batfet_irq = get_pmic_level_irq(pdev, b->irq[USB], "batfet", PM8921_BATFET);
		if (b->bms_batfet_irq < 0)
			return dev_err_probe(dev, b->bms_batfet_irq, "BATFET level\n");
		b->bms_usb_delta_uv = 1800;
		ret = irq_set_irqchip_state(b->irq[ATC_FAILED], IRQCHIP_STATE_MASKED, true);
		if (ret)
			return dev_err_probe(dev, ret, "mask ATCFAIL in PM8921\n");
	}
	ret = irq_set_irqchip_state(b->irq[VREG_OV], IRQCHIP_STATE_MASKED, true);
	if (ret)
		return dev_err_probe(dev, ret, "mask VREG_OV in PM8921\n");
	dev_info(dev, "V500 VREG_OV IRQ physically masked, realtime sense enabled\n");
	ret = read_gain(b);
	if (ret)
		return dev_err_probe(dev, ret, "CCADC gain trim\n");
	mutex_init(&b->lock);
	INIT_DELAYED_WORK(&b->work, sample_work);
	b->next_charge_heartbeat = jiffies + msecs_to_jiffies(STOCK_HEARTBEAT_MS);
	b->error = -ENODATA;
	cfg.drv_data = b;
	b->battery = devm_power_supply_register(dev, &battery_desc, &cfg);
	if (IS_ERR(b->battery))
		return PTR_ERR(b->battery);
	b->usb = devm_power_supply_register(dev, &usb_desc, &cfg);
	if (IS_ERR(b->usb))
		return PTR_ERR(b->usb);
	platform_set_drvdata(pdev, b);
	b->trace_usb = b->active && !v500_is_charger_boot() && of_machine_is_compatible("lg,v500") &&
		of_device_is_compatible(dev->parent->of_node, "qcom,pm8921") &&
		of_property_read_bool(dev->of_node, "lge,v500-pm8921-buck-clock-witness");
	for (i = 0; i < IRQ_COUNT; i++) {
		if (!b->bl_t10 || (i != DONE && i != FAILED))
			continue;
		ret = devm_request_threaded_irq(dev, b->irq[i], NULL, v500_charge_irq,
						IRQF_ONESHOT, irq_names[i], b);
		if (ret)
			return dev_err_probe(dev, ret, "%s interrupt\n", irq_names[i]);
	}
	/* Probe has settled and the charge worker has not started. */
	if (b->trace_usb) {
		b->buck_clock_probe = V500_BUCK_CLOCK_WAIT_USB;
		v500_read_buck_clock(b, "probe");
	}
	spin_lock_irqsave(&budget_lock, flags);
	controller = b;
	mod_delayed_work(system_wq, &b->work, 0);
	spin_unlock_irqrestore(&budget_lock, flags);
	return 0;
}

static void v500_shutdown(struct platform_device *pdev)
{
	struct v500_battery *b = platform_get_drvdata(pdev);
	unsigned int raw_soc;

	if (v500_restore_charger_clock(b)) {
		dev_err(b->dev, "Could not restore charger clock at shutdown\n");
		return;
	}

	/* Only store a fresh, healthy gauge on orderly shutdown. Keep the
	 * original unscaled format consumed by 14.1, TWRP and the next boot.
	 */
	mutex_lock(&b->lock);
	if (!b->bl_t10 && !b->error && b->sample.health == POWER_SUPPLY_HEALTH_GOOD &&
	    time_before(jiffies, b->stamp + msecs_to_jiffies(3 * POLL_MS))) {
		raw_soc = DIV_ROUND_CLOSEST(b->sample.uah, PACK_UAH / 100);
		if (regmap_write(b->map, LG_SHUTDOWN_SOC, raw_soc ?: 0xff))
			dev_warn(b->dev, "Could not save SOC at shutdown\n");
	}
	mutex_unlock(&b->lock);
	if (pause_charger(&pdev->dev))
		dev_err(&pdev->dev, "Cannot confirm charger inhibited at shutdown\n");
}

static int v500_remove(struct platform_device *pdev)
{
	unsigned long flags;

	v500_shutdown(pdev);
	spin_lock_irqsave(&budget_lock, flags);
	controller = NULL;
	spin_unlock_irqrestore(&budget_lock, flags);
	return 0;
}

static const struct dev_pm_ops v500_pm = {
	SYSTEM_SLEEP_PM_OPS(suspend_charger, resume_charger)
	.complete = complete_charger,
};
static const struct of_device_id v500_match[] = {
	{ .compatible = "lge,v500-pm8921-battery" }, {}
};
static struct platform_driver v500_driver = {
	.probe = v500_probe, .remove = v500_remove, .shutdown = v500_shutdown,
	.driver = { .name = "v500-battery", .of_match_table = v500_match,
			.pm = pm_sleep_ptr(&v500_pm), .dev_groups = v500_gauge_groups },
};
module_platform_driver(v500_driver);
MODULE_LICENSE("GPL");
